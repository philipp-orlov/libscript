// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Language semantics: scoping, closures, classes, control flow, exceptions.

#include <limits>

#include "lang.hpp"
#include "tests/test_util.hpp"

namespace {

std::string run(const char* source)
{
    js::Context ctx;
    return ctx.eval(source, "<test>").toString();
}

double num(const char* source)
{
    js::Context ctx;
    return ctx.eval(source, "<test>").toDouble();
}

}  // namespace

TEST(arithmeticFollowsTheSpec)
{
    CHECK_EQ(num("1 + 2 * 3"), 7.0);
    CHECK_EQ(num("2 ** 3 ** 2"), 512.0);
    CHECK_EQ(num("7 % 3"), 1.0);
    CHECK_EQ(num("-7 % 3"), -1.0);
    CHECK_EQ(num("1 / 0"), std::numeric_limits<double>::infinity());
    CHECK_EQ(run("0.1 + 0.2"), std::string("0.30000000000000004"));
    CHECK_EQ(run("1e21"), std::string("1e+21"));
    CHECK_EQ(run("1e-7"), std::string("1e-7"));
    CHECK_EQ(run("(255).toString(16)"), std::string("ff"));
    CHECK_EQ(num("5 | 0"), 5.0);
    CHECK_EQ(num("-1 >>> 28"), 15.0);
}

TEST(stringsConcatenateAndCoerce)
{
    CHECK_EQ(run("'a' + 1"), std::string("a1"));
    CHECK_EQ(run("1 + '1'"), std::string("11"));
    CHECK_EQ(run("`x${1 + 1}y${'z'}`"), std::string("x2yz"));
    CHECK_EQ(run("[1,2,3] + ''"), std::string("1,2,3"));
    CHECK_EQ(run("({}) + ''"), std::string("[object Object]"));
    CHECK_EQ(num("'12' * 2"), 24.0);
}

TEST(equalityAndTruthiness)
{
    CHECK_EQ(run("1 == '1'"), std::string("true"));
    CHECK_EQ(run("1 === '1'"), std::string("false"));
    CHECK_EQ(run("null == undefined"), std::string("true"));
    CHECK_EQ(run("null === undefined"), std::string("false"));
    CHECK_EQ(run("NaN === NaN"), std::string("false"));
    CHECK_EQ(run("0 ? 'y' : 'n'"), std::string("n"));
    CHECK_EQ(run("'' || 'fallback'"), std::string("fallback"));
    CHECK_EQ(run("0 ?? 'fallback'"), std::string("0"));
    CHECK_EQ(run("null ?? 'fallback'"), std::string("fallback"));
}

TEST(closuresCaptureVariables)
{
    CHECK_EQ(num("function counter() { let n = 0; return () => ++n; }\n"
                 "const c = counter(); c(); c(); c()"),
             3.0);
    CHECK_EQ(num("const fns = []; for (let i = 0; i < 3; i++) fns.push(() => i);\n"
                 "fns[0]() + fns[1]() + fns[2]()"),
             3.0);
    CHECK_EQ(num("const fns = []; for (var i = 0; i < 3; i++) fns.push(() => i);\n"
                 "fns[0]() + fns[1]() + fns[2]()"),
             9.0);
}

TEST(closuresSeeBindingsDeclaredBelowThem)
{
    // Every binding of a scope exists before the first closure in it is
    // compiled, so a reference from inside the closure to a `let`, `const`,
    // `class` or sibling function declared further down is not a global.
    CHECK_EQ(num("function f() { function g() { return x; } const x = 1; return g(); } f()"),
             1.0);
    CHECK_EQ(num("function f() { const g = () => y; let y = 2; return g(); } f()"), 2.0);
    CHECK_EQ(num("function f() { const set = v => { n = v; }; let n = 0; set(3); return n; } f()"),
             3.0);
    CHECK_EQ(num("function f() { function mk() { return new K(4).v; }"
                 " class K { constructor(v) { this.v = v; } } return mk(); } f()"),
             4.0);
    CHECK_EQ(num("function f() { function g() { return a + c; }"
                 " const { a, b: [c] } = { a: 1, b: [4] }; return g(); } f()"),
             5.0);
    CHECK_EQ(run("function f() { function even(n) { return n === 0 || odd(n - 1); }"
                 " function odd(n) { return n !== 0 && even(n - 1); }"
                 " return `${even(10)}${odd(7)}`; } f()"),
             std::string("truetrue"));
    CHECK_EQ(run("function f() { const r = a(); function a() { return b(); }"
                 " function b() { return 'B'; } return r; } f()"),
             std::string("B"));
    // The same holds inside blocks, switch bodies and loop bodies, where each
    // run of the block gets a fresh binding.
    CHECK_EQ(num("function f() { { const g = () => z; const z = 6; return g(); } } f()"), 6.0);
    CHECK_EQ(run("function f(k) { switch (k) { case 1: const g = () => s;"
                 " case 2: let s = 'S'; return g(); } } f(1)"),
             std::string("S"));
    CHECK_EQ(run("const fs = []; for (let i = 0; i < 3; i++) { const g = () => z;"
                 " const z = i * 10; fs.push(g); } fs.map(g => g()).join(',')"),
             std::string("0,10,20"));
    CHECK_EQ(run("const fs = []; let i = 0; while (i < 2) { fs.push(() => v); let v = i++; }"
                 " fs.map(g => g()).join(',')"),
             std::string("0,1"));
    CHECK_EQ(run("let r = []; { const g = () => x; const x = 1; r.push(g()); }"
                 " { const g = () => x; const x = 2; r.push(g()); } r.join(',')"),
             std::string("1,2"));
    // A `const` is enforced even for a closure compiled above its declaration: a TypeError when the assignment runs, and
    // nothing when it does not.
    CHECK_EQ(run("function f() { const g = () => { c = 2; }; const c = 1; try { g(); } catch (e) { return e.name + c; } } f()"),
             std::string("TypeError1"));
    CHECK_EQ(run("function f(x) { const c = 1; if (x) c = 2; return c; } String(f(false))"), std::string("1"));
}

TEST(blockFunctionsShadowInsideTheirBlock)
{
    // Block-level function declarations hoist to the enclosing function, but
    // one that shares a name with a top-level declaration still takes effect
    // where it is written.
    CHECK_EQ(num("function f() { function g() { return 1; } { function g() { return 2; }"
                 " return g(); } } f()"),
             2.0);
}

TEST(argumentsObjectCanBeCaptured)
{
    CHECK_EQ(num("function f() { const g = () => arguments[0]; const q = 1; return g() + q; }"
                 " f(41)"),
             42.0);
    CHECK_EQ(num("function f() { return (() => arguments.length)(); } f(1, 2, 3)"), 3.0);
    CHECK_EQ(num("function f(a) { 'use strict'; arguments[0] = 9; return a; } f(1)"), 1.0);
}

TEST(argumentsLengthIsAnOrdinaryProperty)
{
    // A write of `length` keeps the elements; an index at or past it leaves `length` be (strict code too).
    CHECK_EQ(run("function f(a, b) { arguments.length = 0; return [arguments.length, arguments[0], arguments[1], 0 in arguments].join(); } f(1, 2)"),
             std::string("0,1,2,true"));
    CHECK_EQ(num("function f(a) { 'use strict'; arguments[5] = 1; return arguments.length; } f(1)"), 1.0);
    CHECK_EQ(run("function f() { arguments[arguments.length] = 'c'; arguments.length++; return Array.prototype.join.call(arguments); } f('a', 'b')"),
             std::string("a,b,c"));
    CHECK_EQ(run("function f() { arguments.length = 5; return arguments.length + ',' + (3 in arguments); } f(1)"), std::string("5,false"));
    CHECK_EQ(run("function f() { var d = Object.getOwnPropertyDescriptor(arguments, 'length'); return [d.writable, d.enumerable, d.configurable].join(); } f()"),
             std::string("true,false,true"));
    CHECK_EQ(run("function f() { delete arguments.length; return ('length' in arguments) + ',' + Object.prototype.toString.call(arguments); } f(1)"),
             std::string("false,[object Arguments]"));
    CHECK_EQ(run("function f() { Object.defineProperty(arguments, 'length', {value: 7}); return [arguments.length, arguments[1], [].slice.call(arguments).length].join(); } f(1, 2)"),
             std::string("7,2,7"));
    CHECK_EQ(num("var s = 0; for (var i = 0; i < 3000; i++) s += (function (x, y) { if (i % 3 == 0) arguments.length = 1; arguments[5] = i; return arguments.length + x; })(i, 2); s"),
             4503500.0);
}

TEST(sloppyArgumentsMapTheirParameters)
{
    // A closure left to compile later (a lazy stub) reads and stores the parameter through the object too.
    CHECK_EQ(run("function f(a) { var g = function () { a = a + 'x'; return arguments.length + a; }; arguments[0] = 'w'; return g() + arguments[0]; } f(1)"),
             std::string("0wxwx"));
    CHECK_EQ(run("function f(a) { return function (b) { return function () { return a + b; }; }; } f(1)(2)()"), std::string("3"));
    CHECK_EQ(run("function f(a) { arguments[0] = 4; return function (b) { arguments[0] = 5; return function () { return a + b; }; }; } f(1)(2)()"),
             std::string("9"));
    CHECK_EQ(num("function f(a) { arguments[0] = 9; return a; } f(1)"), 9.0);
    CHECK_EQ(num("function f(a) { a = 5; return arguments[0]; } f(1)"), 5.0);
    // Past the arguments given, a parameter maps nothing.
    CHECK_EQ(run("function f(a, b) { b = 5; return arguments[1] + ',' + arguments.length; } f(1)"), std::string("undefined,1"));
    // A delete ends the mapping: the parameter keeps what the element last held.
    CHECK_EQ(run("function f(a, b) { arguments[0] = 7; delete arguments[0]; return a + ',' + arguments[0]; } f(1, 2)"),
             std::string("7,undefined"));
    CHECK_EQ(run("function f(a) { delete arguments[0]; a = 3; arguments[0] = 4; return a + ',' + arguments[0]; } f(1)"),
             std::string("3,4"));
    // A plain define goes to the parameter; a read-only or accessor one ends the mapping.
    CHECK_EQ(run("function f(a) { Object.defineProperty(arguments, '0', { value: 3 }); var x = a;"
                 " Object.defineProperty(arguments, '0', { writable: false }); a = 4; return x + ',' + a + ',' + arguments[0]; } f(1)"),
             std::string("3,4,3"));
    CHECK_EQ(run("function f(a) { Object.defineProperty(arguments, '0', { get: function () { return 'g'; } }); a = 2;"
                 " return a + ',' + arguments[0]; } f(1)"),
             std::string("2,g"));
    CHECK_EQ(run("function f(a, b) { Object.freeze(arguments); a = 9; return a + ',' + arguments[0]; } f(1, 2)"), std::string("9,1"));
    // Closures, a callee that writes the object, arrows, updates, patterns and `for`-`in` heads.
    CHECK_EQ(run("function f(a) { (function () { a = 'c'; })(); return arguments[0]; } f(1)"), std::string("c"));
    CHECK_EQ(run("function f(a) { var g = function () { return a; }; arguments[0] = 'w'; return g(); } f(1)"), std::string("w"));
    CHECK_EQ(run("function f(a) { (function (args) { args[0] = 'x'; })(arguments); return a; } f(1)"), std::string("x"));
    CHECK_EQ(run("function f(a) { (() => arguments)()[0] = 'arrow'; return a; } f(1)"), std::string("arrow"));
    CHECK_EQ(num("function f(a) { a++; arguments[0] += 10; return a; } f(1)"), 12.0);
    CHECK_EQ(run("function f(a, b) { [a, b] = [8, 9]; return arguments[0] + ',' + arguments[1]; } f(1, 2)"), std::string("8,9"));
    CHECK_EQ(run("function f(a) { for (a in { q: 1 }); return arguments[0]; } f(1)"), std::string("q"));
    CHECK_EQ(run("function f(a, b) { Array.prototype.shift.call(arguments); return a + ',' + b + ',' + arguments.length; } f(1, 2)"),
             std::string("2,2,1"));
    // Duplicate names: the last one maps.
    CHECK_EQ(run("function f(a, a) { a = 'd'; return arguments[0] + ',' + arguments[1]; } f(1, 2)"), std::string("1,d"));
    // In a loop long enough for compiled code.
    CHECK_EQ(num("function f(a, b) { a = a + 1; arguments[1] = arguments[0] * 2; return a + b; }"
                 " var s = 0; for (var i = 0; i < 5000; i++) s += f(i, 0); s"),
             37507500.0);
}

TEST(argumentsThatAreOnlyPassedOnNeedNoObject)
{
    // `f.apply(that, arguments)` in a function with no parameter: the call takes the registers (`CodeBlock::kRestRegs`). A
    // count that is not the usual one, more than fit in registers, an `apply` of the program's own and a function that
    // cannot be called take the long way.
    js::Context ctx;
    CHECK_EQ(ctx.eval(R"JS(
        const log = [];
        function show(...a) { return (this === undefined ? 'u' : typeof this) + ':' + a.join('|'); }
        function pass() { return show.apply(this, arguments); }
        function strict() { 'use strict'; return show.apply(this, arguments); }
        function twice() { return show.apply(1, arguments) + show.apply(this, arguments); }
        function most() { return Math.max.apply(null, arguments); }
        const calls = [() => pass(), () => pass(1), () => pass(1, 2), () => pass(1, 2, 3, 4), () => pass(1, 2, 3, 4, 5), () => pass(1, 2, 3, 4, 5, 6, 7),
                       () => strict(), () => strict.call(7, 'x'), () => strict('x', 'y', 'z', 'v', 'w'), () => twice(1), () => twice(1, 2, 3, 4, 5, 6),
                       () => most(3, 9, 4), () => most(), () => pass.call('s', 8), () => pass.apply(null, [1, , 3])];
        const first = calls.map(f => f()).join(';');
        let same = true;
        for (let i = 0; i < 9000; i++) { const k = i % 7 ? 2 : i % calls.length; if (String(calls[k]()) !== first.split(';')[k]) same = false; }
        log.push(first, same, calls.map(f => f()).join(';') === first);

        // The object, where somebody sees it.
        const seen = [];
        const own = { apply(that, a) { seen.push(a); return Object.prototype.toString.call(a) + a.length + Array.isArray(a) + [...a].join('') + (that === 5); } };
        function other() { return own.apply(5, arguments) + own.apply(6, arguments); }
        function otherStrict() { 'use strict'; return own.apply(5, arguments); }
        for (let i = 0; i < 300; i++) { other(1, 2); other(1, 2, 3, 4, 5, 6); otherStrict(7); seen.length = 0; }
        log.push(other(1, 2), seen[0] === seen[1], seen[0].callee === other, other(1, 2, 3, 4, 5, 6), seen[2] === seen[3], seen[2].callee === other, otherStrict(7));
        try { seen[4].callee; log.push('no'); } catch (e) { log.push(e instanceof TypeError); }

        // Constructors that pass theirs on, as compilers of classes write them.
        function Base(x, y) { this.x = x; this.y = y; }
        function Sub() { Sub.base.apply(this, arguments); if (this.constructor === Sub) this.more.apply(this, arguments); }
        Sub.base = Base; Sub.prototype.more = function (x, y) { this.z = x + y; };
        let sum = 0;
        for (let i = 0; i < 9000; i++) { const s = new Sub(i, 1); sum += s.x + s.y + s.z; }
        const few = new Sub(4); log.push(sum, few.x, few.y, few.z);
        class A { constructor(a, b) { this.s = a + b; } }
        class B extends A { constructor() { const early = () => { try { show.apply(this, arguments); } catch (e) { return e.name; } }; super(1, 2); } }
        class C extends A { constructor() { show.apply(this, arguments); super(1, 2); } }
        log.push(new B(1).s); try { new C(1); } catch (e) { log.push(e.name); }

        // What is applied is no function, or a bound one, or a proxy; and the receiver is read before the arguments.
        function bad() { return Object.create(Function.prototype).apply(this, arguments); }
        try { bad(1); } catch (e) { log.push(e.name); }
        const bound = show.bind('b', 0), px = new Proxy(show, {});
        function toBound() { return bound.apply(this, arguments); } function toProxy() { return px.apply(3, arguments); }
        for (let i = 0; i < 300; i++) { toBound(1); toProxy(1, 2); }
        log.push(toBound(1), toProxy(1, 2));
        const order = [];
        function inOrder() { return (order.push('f'), show).apply((order.push('this'), this), arguments); }
        inOrder(1); log.push(order.join());
        function shadow() { return (function (arguments) { return show.apply(1, arguments); })([4, 5]); }
        log.push(shadow(9));
        const saved = Function.prototype.apply;
        Function.prototype.apply = function (that, a) { return 'mine' + a.length; };
        log.push(pass(1, 2), pass(1, 2, 3, 4, 5, 6));
        Function.prototype.apply = saved;
        log.push(pass(1, 2), pass.length, pass.toString().length > 20);
        log.join(' ')
    )JS").toString(),
             std::string("object:;object:1;object:1|2;object:1|2|3|4;object:1|2|3|4|5;object:1|2|3|4|5|6|7;object:;object:x;object:x|y|z|v|w;object:1object:1;object:1|2|3|4|5|6object:1|2|3|4|5|6;9;-Infinity;object:8;object:1||3 true true [object Arguments]2false12true[object Argum"
                         "ents]2false12false true true [object Arguments]6false123456true[object Arguments]6false123456false true true [object Arguments]1false7true true 81009000 4  NaN 3 ReferenceError TypeError object:0|1 object:1|2 f,this object:4|5 mine2 mine6 object:1|2 0 true"));
}

TEST(functionsThatPassTheirArgumentsOnRunInPlace)
{
    // The same in the copy a loop makes of such a function (merge_inline.cpp): `apply`, the iterator of arrays and the function
    // called change in the middle of a run.
    js::Context ctx;
    CHECK_EQ(ctx.eval(R"JS(
        const log = [];
        // Each loop takes the function in; then what the copy rests on changes in the middle of a run.
        const o = { f(x, y, z) { return x + y + (z || 0); } };
        const saw = [];
        function pass() { return o.f.apply(o, arguments); }
        function rest(...a) { return o.f(...a); }
        function restAfter(p, ...a) { return o.f(p, ...a); }
        function both(p, ...a) { return o.f(p, ...a) + o.f(...a, p); }
        function none(...a) { return o.f(...a, 1); }
        function New(...a) { return new Pt(...a).x; }
        function Pt(x, y) { this.x = x + (y || 0); }
        const loops = {
            pass(n, at) { let s = 0; for (let i = 0; i < n; i++) { if (i === at) change(); s += +pass(i, 1); } return s; },
            pass6(n, at) { let s = 0; for (let i = 0; i < n; i++) { if (i === at) change(); s += +pass(i, 1, 2, 3, 4, 5); } return s; },
            rest(n, at) { let s = 0; for (let i = 0; i < n; i++) { if (i === at) change(); s += +rest(i, 1); } return s; },
            rest6(n, at) { let s = 0; for (let i = 0; i < n; i++) { if (i === at) change(); s += +rest(i, 1, 2, 3, 4, 5); } return s; },
            restAfter(n, at) { let s = 0; for (let i = 0; i < n; i++) { if (i === at) change(); s += +restAfter(i, 1, 2); } return s; },
            restNone(n, at) { let s = 0; for (let i = 0; i < n; i++) { if (i === at) change(); s += restAfter(i) !== restAfter(i) ? 1 : 0; } return s; },
            both(n, at) { let s = 0; for (let i = 0; i < n; i++) { if (i === at) change(); s += +both(i, 1, 2); } return s; },
            none(n, at) { let s = 0; for (let i = 0; i < n; i++) { if (i === at) change(); s += +none(i); } return s; },
            news(n, at) { let s = 0; for (let i = 0; i < n; i++) { if (i === at) change(); s += +New(i, 1); } return s; },
        };
        let change = () => {};
        const all = () => Object.keys(loops).map(k => loops[k](9000, 5000)).join();
        const plain = all(); log.push(plain, all() === plain);
        // `apply` is another function: it gets an arguments object, of the function that ran.
        const apply = Function.prototype.apply;
        change = () => { Function.prototype.apply = function (that, a) { if (saw.length < 3) saw.push(Object.prototype.toString.call(a) + a.length, a.callee === pass); return this.call(that, a[0], 2); }; };
        log.push(loops.pass(9000, 8000)); Function.prototype.apply = apply;
        log.push(loops.pass6(9000, 8000)); Function.prototype.apply = apply;
        log.push(saw.join());
        // An `apply` of the object's own, and one that keeps the object.
        const f = o.f, kept = [];
        change = () => { o.f = { apply(that, a) { if (kept.length < 2) kept.push(a); a[0] = 1; return a.length + a[0]; } }; };
        log.push(loops.pass(9000, 8000), kept[0] !== kept[1], kept[0].length, kept[1][1]); o.f = f;
        // The iterator of arrays is another: what it gives is what the call gets.
        const proto = Object.getPrototypeOf([][Symbol.iterator]()), next = proto.next;
        change = () => { proto.next = function () { const r = next.call(this); return r.done ? r : { done: false, value: r.value * 2 }; }; };
        for (const k of ['rest', 'rest6', 'restAfter', 'both', 'none', 'news']) { log.push(loops[k](9000, 8000)); proto.next = next; }
        const iterator = Array.prototype[Symbol.iterator];
        change = () => { Array.prototype[Symbol.iterator] = function* () { yield 3; yield 4; }; };
        for (const k of ['rest', 'rest6', 'restAfter', 'both', 'none', 'news']) { log.push(loops[k](9000, 8000)); Array.prototype[Symbol.iterator] = iterator; }
        // Another function in the property, a bound one, none at all.
        change = () => { o.f = (x, y) => x - y; }; log.push(loops.pass(9000, 8000)); o.f = f; log.push(loops.rest(9000, 8000)); o.f = f;
        change = () => { o.f = f.bind(o, 5); }; log.push(loops.pass(9000, 8000)); o.f = f; log.push(loops.rest6(9000, 8000)); o.f = f;
        change = () => { o.f = 1; };
        for (const k of ['pass', 'pass6', 'rest', 'rest6', 'restAfter']) { try { loops[k](9000, 8000); log.push('no'); } catch (e) { log.push(e.name); } o.f = f; }
        change = () => {}; log.push(all() === plain);
        log.join(' ')
    )JS").toString(),
             std::string("40504500,40522500,40504500,40522500,40522500,9000,81045000,40504500,40504500 true 40505500 40521500 [object Arguments]2,true,[object Arguments]2,true 32007000 true 2 1 49005000 49025000 40525500 81051000 49004000 49005000 32011000 32027000 40526500 8"
                         "1053000 32012000 32011000 40502500 40502500 40509500 40525500 TypeError TypeError TypeError TypeError TypeError true"));
}

TEST(anEntryFoundLastIsNoAnswerOnceItIsGone)
{
    // Map, Set and an object of many names look at the entry they found last, and the one after it, before their index:
    // entries that went, came again elsewhere or moved when the table was packed.
    js::Context ctx;
    CHECK_EQ(ctx.eval(R"JS(
        const log = [], keys = [];
        for (let i = 0; i < 200; i++) keys.push(i % 3 === 0 ? i : i % 3 === 1 ? 'k' + i : { i });
        const m = new Map(keys.map((k, i) => [k, i])), w = new WeakMap(keys.filter(k => typeof k === 'object').map(k => [k, k.i]));
        let bad = 0;
        for (let round = 0; round < 3; round++)
            for (let i = 0; i < 200; i++) if (m.get(keys[i]) !== i || !m.has(keys[i])) bad++;
        for (let i = 0; i < 200; i += 2) { m.get(keys[i]); if (!m.delete(keys[i]) || m.has(keys[i]) || m.get(keys[i]) !== undefined || m.delete(keys[i])) bad++; }
        for (let i = 0; i < 200; i++) if (m.get(keys[i]) !== (i % 2 ? i : undefined)) bad++;
        for (let i = 0; i < 200; i += 2) { m.set(keys[i], -i); if (m.get(keys[i]) !== -i) bad++; }
        for (let i = 0; i < 200; i++) if (m.get(keys[i]) !== (i % 2 ? i : -i)) bad++;
        m.clear(); if (m.has(keys[199]) || m.has(keys[198])) bad++;
        for (const k of keys) if (typeof k === 'object') { if (w.get(k) !== k.i) bad++; w.delete(k); if (w.has(k)) bad++; }
        const z = new Map([[NaN, 1], [0, 2]]);
        log.push(z.get(NaN), z.get(NaN), z.get(-0), z.get(-0), z.get(0));
        const o = {}, name = i => i % 2 ? 'n' + i : i * 3;
        for (let i = 0; i < 1000; i++) o[name(i)] = i;
        const read = (o, k) => o[k];
        for (let round = 0; round < 3; round++) for (let i = 0; i < 1000; i++) if (read(o, name(i)) !== i) bad++;
        for (let i = 0; i < 1000; i += 5) { read(o, name(i)); delete o[name(i)]; if (read(o, name(i)) !== undefined || name(i) in o) bad++; }
        for (let i = 0; i < 1000; i += 5) { o[name(i)] = -i; if (read(o, name(i)) !== -i) bad++; }
        Object.defineProperty(o, 6, { get() { return 'got'; }, configurable: true });
        log.push(read(o, 6), read(o, 6), read(o, -1), read(o, 70000)); Object.setPrototypeOf(o, { 70000: 'far', 1: 'one' });
        log.push(read(o, 70000), read(o, 1));
        log.push(bad); log.join()
    )JS").toString(), std::string("1,1,2,2,2,got,got,,,far,one,0"));
}

TEST(functionsInsideAFunctionLeftToCompileAreSteppedOver)
{
    // The text of `all` is parsed again at its first call, and not that of the functions in it: what the code around a
    // function takes from it is as if it had been read. Each `/*P*/` makes a function large enough to be left to compile.
    std::string text = R"js(
function all(a, b) {
/*P*//*P*//*P*//*P*//*P*//*P*//*P*//*P*//*P*//*P*//*P*//*P*/
  const out = [], t = (name, f) => { /*P*/ let r; try { r = f(); } catch (e) { r = e.name + ':' + e.message; } out.push(name + ' ' + r); };
  let x = 1; const c = 5; var v = 'v';
  t('write', function () { /*P*/ function inc(by) { /*P*/ x += by; return function () { /*P*/ return x++; }; } return inc(2)() + ',' + x; });
  t('arrow', () => { /*P*/ const g = (q, w = 3, ...r) => { /*P*/ return [q, w, r.length, g.length, x].join(); }; return g(1) + g(1, 2, 3, 4); });
  t('const', () => { /*P*/ const h = () => { /*P*/ c = 6; }; h(); return c; });
  t('tdz', () => { /*P*/ const h = () => { /*P*/ return late; }; const r = []; try { h(); } catch (e) { r.push(e.name); } let late = 4; r.push(h()); return r.join(); });
  t('this', function () { /*P*/ const h = () => { /*P*/ return typeof this; }; return h() + (() => { /*P*/ return this === undefined; })(); });
  t('mapped', () => { /*P*/ function m(p, q) { /*P*/ const s = () => { /*P*/ p = 'n'; }; s(); (function () { /*P*/ q = 'o'; })(); return [].join.call(arguments); } return m(1, 2); });
  t('own args', () => { /*P*/ function m() { /*P*/ const s = (z) => { /*P*/ return arguments.length + z; }; return s(10); } return m(1, 2); });
  t('rest', () => { /*P*/ function m(p, ...q) { /*P*/ return function () { /*P*/ return p + q.join('-'); }; } return m(1, 2, 3)() + m.length; });
  t('named', () => { /*P*/ const f = function fact(n) { /*P*/ return n < 2 ? 1 : n * fact(n - 1); }; return f(5) + f.name + typeof fact; });
  t('generator', () => { /*P*/ function* g(n) { /*P*/ const h = function* () { /*P*/ yield n; yield* [x, v]; }; yield* h(); } return [...g(7)].join(); });
  t('async', () => { /*P*/ const g = async (n) => { /*P*/ await n; }; async function h() { /*P*/ await 1; } return String(g(1)) + h() + g.length; });
  t('class', () => { /*P*/ class K { #p = 2; m() { /*P*/ return () => { /*P*/ return this.#p + super.toString().length; }; } static s = () => { /*P*/ return this.name; }; } return new K().m()() + K.s(); });
  t('object', () => { /*P*/ const o = { k: 3, m() { /*P*/ return function () { /*P*/ return o.k; }; }, get g() { /*P*/ return () => { /*P*/ return o.k + 1; }; }, f: function () { /*P*/ return this.k; } }; return [o.m()(), o.g(), o.f(), o.f.name].join(); });
  t('with', () => { /*P*/ return new Function('o', 'with (o) { return (function () { /*P*/ return (() => { /*P*/ return k; })(); })(); }')({ k: 8 }); });
  t('executor', () => { /*P*/ let got; new Promise((resolve, reject) => { /*P*/ got = [typeof resolve, typeof reject]; const l = () => { /*P*/ resolve(1); }; l(); }); return got.join(); });
  t('defaults', () => { /*P*/ function m(p = function () { /*P*/ return x; }, { q = () => { /*P*/ return p() + 1; } } = {}) { /*P*/ return q(); } return m() + ',' + m.length; });
  t('patterns', () => { /*P*/ let s, r; const w = () => { /*P*/ ({ s, z: [r = 4] = [] } = { s: 1 }); for (v of ['w']) ; }; w(); return [s, r, v].join(); });
  t('text', () => { /*P*/ function  odd ( p , q ) { /*P*/ return /[/]}/.test('/}') + `${p}}`; } const k = odd.toString(); return k.length + k.slice(0, 22) + k.slice(-3) + odd(1); });
  t('hoist', () => { /*P*/ const r = [typeof f1, typeof g1]; { function f1() { /*P*/ } } var g1 = () => { /*P*/ }; return r.concat(typeof f1).join(); });
  t('lines', () => { /*P*/ const f = () => {
      /*P*/ return new Error('e'); }, g = function () { /*P*/

    return f(); }; return g().stack.split('\n').slice(0, 3).map(l => l.replace(/^.*?(:\d+:\d+).*$/, '$1')).join(); });
  t('block', () => { /*P*/ const fs = []; for (let i = 0; i < 3; i++) fs.push(() => { /*P*/ return i * 10; }); return fs.map(f => f()).join(); });
  return out.join('; ') + a + b;
}
all('A', 'B') + all(1, 2);
)js";
    const std::string mark = "/*P*/";
    for (std::size_t at = 0; (at = text.find(mark, at)) != std::string::npos;)
        text.replace(at, mark.size(), "/*" + std::string(200, '-') + "*/");
    const std::string whole = run(text.c_str());  // a small program: every function compiled with it
    CHECK(whole.find("write 3,4; ") != std::string::npos);
    CHECK_EQ(run((text + "//" + std::string(70000, '-') + "\n").c_str()), whole);
}

TEST(parametersSurviveACapturedThis)
{
    // The `this` box used by inner arrows must not take a parameter's slot.
    CHECK_EQ(num("function f(a, b) { return (() => this.x + a + b)(); } f.call({ x: 1 }, 2, 3)"),
             6.0);
    CHECK_EQ(num("class A { constructor(v) { this.v = v; this.g = () => this.v; } }"
                 " new A(5).g()"),
             5.0);
    CHECK_EQ(run("function f(a, ...r) { return (() => `${this.x}${a}${r}`)(); }"
                 " f.call({ x: 1 }, 2, 3, 4)"),
             std::string("123,4"));
    CHECK_EQ(num("function f(a = () => this.x) { return a(); } f.call({ x: 7 })"), 7.0);
}

TEST(namedFunctionExpressionsBindTheirName)
{
    CHECK_EQ(num("(function fact(n) { return n <= 1 ? 1 : n * fact(n - 1); })(5)"), 120.0);
    CHECK_EQ(run("const f = function g() { return typeof g; }; `${f()}|${typeof g}`"),
             std::string("function|undefined"));
    CHECK_EQ(num("const f = function g(g) { return g; }; f(3)"), 3.0);
    CHECK_EQ(num("const f = function g() { var g = 4; return g; }; f()"), 4.0);
    CHECK_EQ(num("const f = function g() { return (() => g)() === f; }; f() ? 1 : 0"), 1.0);
    // Methods are not named function expressions.
    CHECK_EQ(run("const o = { m() { return typeof m; } }; o.m()"), std::string("undefined"));
}

TEST(templateLiteralsUseToString)
{
    CHECK_EQ(run("const o = { toString() { return 'S'; }, valueOf() { return 42; } };"
                 " `${o}|${o + ''}|${[1, 2]}|${null}|${undefined}`"),
             std::string("S|42|1,2|null|undefined"));
}

TEST(templateLiteralsNestToAnyDepth)
{
    // The text of a template in a substitution in a substitution is text: its quotes and braces are not code.
    CHECK_EQ(run("`a${`x${`' }`}`}b`"), std::string("ax' }b"));
    CHECK_EQ(run("`a${`x${`{ \"\"; }`}`}b`"), std::string("ax{ \"\"; }b"));
    CHECK_EQ(run("const c = (s, ...v) => s.raw.join('|') + v.length;"
                 " c`a${({ t }) => c`x${t && c`&::after { content: ''; }`};`}b`"),
             std::string("a|b1"));
    CHECK_EQ(run("`1${`2${`3${`4${'}'}`}`}`}5`"), std::string("1234}5"));
}

TEST(aFinallyBlockSeesTheNamesOfItsTryStatement)
{
    // A return, break or continue in the try block runs the finally block: a `let` of the try block does not hide the
    // outer name there.
    CHECK_EQ(run("let out = []; function f() { let a = 1; try { let a = 2; return a; } finally { out.push(a); } }"
                 " out.push(f()); out.join()"),
             std::string("1,2"));
    CHECK_EQ(run("let out = []; let a = 'outer';"
                 " for (let i = 0; i < 2; ++i) { try { let a = i; if (i) break; continue; } finally { out.push(a); } }"
                 " out.join()"),
             std::string("outer,outer"));
    CHECK_EQ(run("function g() { let a = 1; try { const a = 3; try { let a = 4; return a; } finally { if (a !== 3) throw a; } }"
                 " finally { if (a !== 1) throw a; } } g()"),
             std::string("4"));
}

TEST(aClosureOfMoreVariablesThanItsCellHoldsKeepsThemOutside)
{
    // A function that names more variables around it than a cell holds (JSFunction::kInlineUpvals): they are in an array
    // of their own. It reads and writes them, a closure of it made in a hot loop is right, and a class or an arrow
    // takes them too.
    std::string vars, sum;
    for (int i = 0; i < 1100; ++i) {
        vars += "var v" + std::to_string(i) + " = " + std::to_string(i % 7) + "; ";
        sum += (i ? " + v" : "v") + std::to_string(i);
    }
    const std::string outer = "function outer(k) { " + vars + "function g() { v1099 += k; return " + sum + "; }"
                              " class C { m() { return v0 + v1099 + v550; } }"
                              " return [g(), g(), new C().m(), (() => v3 + v1098)(), v1099]; } ";
    CHECK_EQ(run((outer + "outer(1).join()").c_str()), std::string("3298,3299,6,9,2"));
    CHECK_EQ(run((outer + "let t = 0; for (let i = 0; i < 3000; ++i) t += outer(i % 3)[1]; t").c_str()),
             std::string("9897000"));
}

TEST(numberFormatRangeErrorsUseOneWording)
{
    // Scripts tell engines apart by these messages: they are those of JavaScriptCore.
    CHECK_EQ(run("const m = []; for (const f of [() => (1).toFixed(-1), () => (1).toPrecision(0), () => (1).toExponential(-1)])"
                 " { try { f(); } catch (e) { m.push(e.message); } } m.join('|')"),
             std::string("toFixed() argument must be between 0 and 100|toPrecision() argument must be between 1 and 100|"
                         "toExponential() argument must be between 0 and 100"));
}

TEST(forInWithoutADeclaration)
{
    CHECK_EQ(run("var k, r = ''; for (k in { a: 1, b: 2 }) r += k; r"), std::string("ab"));
    CHECK_EQ(run("const o = {}; for (o.k in { z: 1 }) {} o.k"), std::string("z"));
    CHECK_EQ(run("var k, r = ''; for (k in { a: 1 }) r += ('a' in { a: 1 }); r"),
             std::string("true"));
    CHECK_EQ(run("let r = 0; for (r = ('x' in { x: 1 }) ? 1 : 0; r < 3; r++) {} r"),
             std::string("3"));
}

TEST(callDepthOverflowIsARangeError)
{
    CHECK_EQ(run("function f(n) { return f(n + 1); }"
                 " try { f(0); } catch (e) { `${e instanceof RangeError}|${e.name}`; }"),
             std::string("true|RangeError"));
}

TEST(classAndStrictCodeEarlyAndRuntimeErrors)
{
    script::Context::Options options;
    options.runtimeCode = true;  // eval, for the early errors
    script::Context on(options);
    const auto run = [&](const char* source) { return on.eval(source, "<test>.js", script::Language::JavaScript).toString(); };
    // Strict code binds none of the reserved words, nor eval and arguments.
    CHECK_EQ(run("var r = []; ['var yield', 'let eval = 1', 'for (var let in {});', 'try {} catch (arguments) {}', "
                 "'var {a: [b, private]} = {a: []}', 'function implements() {}', 'class C { m() { (function () { var yield; }); } }']"
                 ".forEach(function (src) { try { eval('\"use strict\"; ' + src); r.push('ok'); } catch (e) { r.push(e.name); } }); "
                 "try { eval('class let {}'); } catch (e) { r.push(e.name); } r.join()"),
             std::string("SyntaxError,SyntaxError,SyntaxError,SyntaxError,SyntaxError,SyntaxError,SyntaxError,SyntaxError"));
    CHECK_EQ(run("var yield = 1, let = 2; function arguments() {} yield + let"), std::string("3"));
    // `{}` still refuses null and undefined, at the call of a generator too.
    CHECK_EQ(run("var r = []; function* g({}) {} [function () { var {} = null; }, function () { g(undefined); }, function () { ({} = 1); }]"
                 ".forEach(function (f) { try { f(); r.push('ok'); } catch (e) { r.push(e.name); } }); r.join()"),
             std::string("TypeError,TypeError,ok"));
    // `super` in direct eval looks up from the method's home object.
    CHECK_EQ(run("class A { get q() { return 'q'; } } class C extends A { x = eval('super.q'); m() { return eval('super.q'); } } "
                 "var o = { __proto__: { z: 'z' }, f() { return (() => eval('super.z'))(); } }; new C().x + new C().m() + o.f()"),
             std::string("qqz"));
    // What CreateDataPropertyOrThrow refuses; the class name in its dead zone.
    CHECK_EQ(run("var r = []; [function () { class C { static ['prototype']() {} } }, function () { class C { static ['prototype'] = 1; } }, "
                 "function () { class T { f = Object.freeze(this); g = 1; } new T(); }, function () { class x extends x {} }, "
                 "function () { class C { [C]() {} } }].forEach(function (f) { try { f(); r.push('ok'); } catch (e) { r.push(e.name); } }); r.join()"),
             std::string("TypeError,TypeError,TypeError,ReferenceError,ReferenceError"));
    CHECK_EQ(run("class P {} class C extends P { static make() { return new C(); } } C.make() instanceof C"), std::string("true"));
    // caller and arguments: undefined for a sloppy function (the engine keeps no such thing), a TypeError for the rest.
    CHECK_EQ(run("function t(f) { try { return String(f()); } catch (e) { return e.name; } } function s() {} class B {} "
                 "[t(function () { return s.caller; }), t(function () { return B.caller; }), t(function () { return Math.max.arguments; })].join()"),
             std::string("undefined,TypeError,TypeError"));
}

TEST(aTopLevelConstCannotBeAssigned)
{
    CHECK_EQ(run("const c = 1; function g() { c = 2; } var r = []; [function () { c = 2; }, g, function () { c++; }, function () { [c] = [2]; }, "
                 "function () { ({ c } = { c: 2 }); }, function () { for ([c] of [[2]]); }, function () { c += 1; }]"
                 ".forEach(function (f) { try { f(); r.push('ok'); } catch (e) { r.push(e.name); } }); r.join() + ' ' + c"),
             std::string("TypeError,TypeError,TypeError,TypeError,TypeError,TypeError,TypeError 1"));
    CHECK_EQ(run("const k = 5; function f(k) { k = 6; return k; } let e = 3; e = 4; { let k = 7; k = 8; } f(1) + ',' + k + ',' + e"), std::string("6,5,4"));
    // A space past ASCII may follow a number.
    CHECK_EQ(run("1 +　1"), std::string("2"));
}

TEST(aSloppyFunctionGetsAnObjectForAPrimitiveThis)
{
    CHECK_EQ(run("var f = function () { this.touched = true; return this; }; var r = f.apply(1); typeof r + r.touched"), std::string("objecttrue"));
    CHECK_EQ(run("String.prototype.kind = function () { return typeof this + (this instanceof String); }; 'ab'.kind()"), std::string("objecttrue"));
    CHECK_EQ(num("Number.prototype.twice = function () { return this * 2; }; var s = 0; for (var i = 0; i < 5000; i++) s += (i).twice(); s"),
             24995000.0);
    CHECK_EQ(run("function g() { return typeof this; } [g.call(true), g.call(Symbol()), [1].map(g, 3)[0], g.bind(9)()].join()"),
             std::string("object,object,object,object"));
    CHECK_EQ(run("Object.defineProperty(Number.prototype, 'me', { get: function () { return typeof this; }, configurable: true }); (5).me"),
             std::string("object"));
    CHECK_EQ(run("function* gen() { yield typeof this; } gen.call(7).next().value"), std::string("object"));
    // Strict code and arrows see the value as it is.
    CHECK_EQ(run("(function () { 'use strict'; return typeof this; }).call(5)"), std::string("number"));
}

TEST(arrowsInheritThis)
{
    CHECK_EQ(num("const o = { n: 41, run() { return [1].map(() => this.n + 1)[0]; } }; o.run()"),
             42.0);
}

TEST(destructuringUnpacks)
{
    CHECK_EQ(run("const [a, , b = 9, ...c] = [1, 2]; `${a}|${b}|${c.length}`"),
             std::string("1|9|0"));
    CHECK_EQ(run("const { x, y: { z }, ...rest } = { x: 1, y: { z: 2 }, w: 3, v: 4 };"
                 "`${x}${z}${Object.keys(rest).join('')}`"),
             std::string("12wv"));
    CHECK_EQ(num("function f({ a = 1, b = 2 } = {}) { return a + b; } f() + f({ a: 10 })"),
             15.0);
    CHECK_EQ(run("let a = 1, b = 2; [a, b] = [b, a]; `${a}${b}`"), std::string("21"));
}

TEST(spreadAndRest)
{
    CHECK_EQ(num("function sum(...n) { return n.reduce((a, b) => a + b, 0); } sum(...[1,2,3], 4)"),
             10.0);
    CHECK_EQ(run("JSON.stringify({ ...{ a: 1 }, b: 2 })"), std::string("{\"a\":1,\"b\":2}"));
    CHECK_EQ(run("[...'abc'].join('-')"), std::string("a-b-c"));
}

TEST(classesAndInheritance)
{
    CHECK_EQ(run(R"(
        class Shape {
            constructor(name) { this.name = name; }
            describe() { return `a ${this.name}`; }
            get label() { return this.name.toUpperCase(); }
            static of(name) { return new Shape(name); }
        }
        class Circle extends Shape {
            radius = 2;
            constructor() { super('circle'); }
            describe() { return super.describe() + ` of radius ${this.radius}`; }
        }
        const c = new Circle();
        `${c.describe()}|${c.label}|${Shape.of('box').name}|${c instanceof Shape}`
    )"),
             std::string("a circle of radius 2|CIRCLE|box|true"));
}

TEST(controlFlow)
{
    CHECK_EQ(num("let n = 0; outer: for (let i = 0; i < 5; i++) "
                 "{ for (let j = 0; j < 5; j++) { if (j === 2) continue outer; n++; } } n"),
             10.0);
    CHECK_EQ(num("let n = 0; for (const k in { a: 1, b: 2 }) n++; n"), 2.0);
    CHECK_EQ(num("let n = 0; for (const v of [1, 2, 3]) n += v; n"), 6.0);
    CHECK_EQ(run("function grade(n) { switch (true) { case n > 8: return 'A'; "
                 "case n > 5: return 'B'; default: return 'C'; } } grade(9) + grade(6) + grade(1)"),
             std::string("ABC"));
}

TEST(exceptionsUnwindAndRunFinally)
{
    CHECK_EQ(run("let log = ''; try { log += 'a'; throw new Error('x'); } "
                 "catch (e) { log += 'b' + e.message; } finally { log += 'c'; } log"),
             std::string("abxc"));
    CHECK_EQ(num("function f() { try { return 1; } finally { } } f()"), 1.0);
    CHECK_EQ(run("let log = ''; function f() { try { return 'r'; } finally { log += 'f'; } } "
                 "const r = f(); log + r"),
             std::string("fr"));
    CHECK_EQ(run("let log = ''; for (let i = 0; i < 3; i++) { try { if (i === 1) continue; "
                 "log += i; } finally { log += '.'; } } log"),
             std::string("0..2."));
    CHECK_EQ(run("try { null.x } catch (e) { e instanceof TypeError ? 'typeerror' : 'other' }"),
             std::string("typeerror"));
}

TEST(uncaughtExceptionsReachCpp)
{
    js::Context ctx;
    bool caught = false;
    try {
        ctx.eval("throw new RangeError('too big')");
    } catch (const js::Exception& e) {
        caught = true;
        CHECK_EQ(e.value().get("message").toString(), std::string("too big"));
        CHECK(std::string(e.what()).find("too big") != std::string::npos);
    }
    CHECK(caught);
}

TEST(deepRecursionIsCaughtNotCrashed)
{
    js::Context::Options options;
    options.stackLimit = 64;
    js::Context ctx(options);
    bool caught = false;
    try {
        ctx.eval("function f(n) { return f(n + 1); } f(0)");
    } catch (const js::Exception&) {
        caught = true;
    }
    CHECK(caught);
}

TEST(interruptHandlerStopsRunawayLoops)
{
    js::Context ctx;
    int ticks = 0;
    ctx.setInterruptHandler([&ticks] { return ++ticks > 4; });
    bool caught = false;
    try {
        ctx.eval("while (true) {}");
    } catch (const js::Exception&) {
        caught = true;
    }
    CHECK(caught);
}

TEST(anInterruptHandlerSetAfterALoopWasCompiledStopsIt)
{
    // Optimized loops look at whether a handler is set, not at a count, while there is none: one set afterwards (or
    // taken away and set again) must still stop the same code, in every tier.
    for (int mode = 0; mode < 3; ++mode) {
        script::Context::Options options;
        if (mode == 0)
            options.jit.mode = script::JitOptions::Mode::Off;
        else if (mode == 1)
            options.jit.threshold = 1;
        else
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        ctx.eval("function spin(n) { var s = 0; for (var i = 0; i < n; i++) s = (s + i) | 0; return s; }"
                 "for (var k = 0; k < 50; k++) spin(100000);");
        for (int round = 0; round < 2; ++round) {
            int asked = 0;
            ctx.setInterruptHandler([&asked] { return ++asked > 3; });
            bool caught = false;
            try {
                ctx.eval("spin(1e15)");
            } catch (const js::Exception&) {
                caught = true;
            }
            CHECK(caught);
            CHECK(asked > 3);
            ctx.setInterruptHandler(nullptr);
            CHECK_EQ(ctx.eval("spin(1000)").toString(), std::string("499500"));
        }
    }
}

TEST(evalKeepsGlobalStateBetweenCalls)
{
    js::Context ctx;
    ctx.eval("var total = 0; function add(n) { total += n; }");
    ctx.eval("add(2); add(3)");
    CHECK_EQ(ctx.eval("total").toDouble(), 5.0);
}

// ---- found by the comparison with JavaScriptCore; each of these used to hang or crash the host ----

namespace {

std::string messageOf(const char* source)
{
    js::Context ctx;
    try {
        ctx.eval(source, "<test>");
    } catch (const std::exception& e) {
        return e.what();
    }
    return "<no exception>";
}

}  // namespace

TEST(aPrototypeCycleIsRefused)
{
    CHECK(messageOf("var a = {}, b = Object.create(a); Object.setPrototypeOf(a, b); a.nope").find("cyclic") !=
          std::string::npos);
    CHECK(messageOf("var a = {}; Object.setPrototypeOf(a, a)").find("cyclic") != std::string::npos);
    CHECK_EQ(num("var a = {x: 1}, b = {}; Object.setPrototypeOf(b, a); b.x"), 1.0);
}

TEST(functionPrototypeIsCallableButNotAConstructor)
{
    CHECK(messageOf("new Function.prototype").find("not a constructor") != std::string::npos);
    CHECK_EQ(run("String(Function.prototype())"), "undefined");
    CHECK_EQ(run("typeof Function.prototype"), "function");
}

TEST(superCallsWithNothingToCallAreErrors)
{
    CHECK(messageOf("class C extends null { constructor() { super(); } } new C()").find("super") != std::string::npos);
    CHECK(messageOf("class A {} class B extends A { constructor() { var f = () => super(); f(); f(); } } new B()")
              .find("super") != std::string::npos);
    CHECK(messageOf("class A {} class B extends A { constructor() { } } new B()").find("super") != std::string::npos);
}

TEST(aHugeArrayLengthMakesASparseArray)
{
    CHECK_EQ(num("var x = []; x.length = 4294967295; x.length"), 4294967295.0);
    CHECK_EQ(num("new Array(4294967295).length"), 4294967295.0);
    // A write far past the end keeps the value.
    CHECK_EQ(num("var x = []; x[2 ** 25] = 1; x.length + x[2 ** 25]"), 33554434.0);
    CHECK_EQ(num("var x = []; Object.defineProperty(x, 2 ** 25, { value: 1 }); x.length + x[2 ** 25]"), 33554434.0);
    CHECK_EQ(num("var x = []; x[2 ** 24] = 1; x.length"), 16777217.0);
}

TEST(frozenArraysStayFrozen)
{
    CHECK_EQ(num("var a = Object.freeze([1, 2]); a[0] = 9; a[0]"), 1.0);
    CHECK_EQ(num("var a = Object.freeze([1, 2]); a[5] = 9; a.length = 0; a.length"), 2.0);
    for (const char* mutation : {"a.push(3)", "a.pop()", "a.shift()", "a.unshift(0)", "a.splice(0, 1)", "a.reverse()",
                                 "a.fill(0)", "a.sort()"}) {
        const std::string source = std::string("var a = Object.freeze([1, 2]); ") + mutation;
        CHECK(messageOf(source.c_str()).find("frozen") != std::string::npos);
    }
}

TEST(thisInAPlainCallFollowsStrictness)
{
    CHECK_EQ(run("function f() { return this; } String(f() === globalThis)"), "true");
    CHECK_EQ(run("function f() { 'use strict'; return this; } String(f())"), "undefined");
    CHECK_EQ(run("'use strict'; function f() { return this; } String(f())"), "undefined");
    CHECK_EQ(run("class K { m() { return this; } } var m = new K().m; String(m())"), "undefined");
    CHECK_EQ(run("function f() { return () => this; } String(f()() === globalThis)"), "true");
}

TEST(aPropertyCacheSeesThroughNeitherShapesNorArrays)
{
    // One site, several shapes: the remembered index must never answer for the wrong key.
    CHECK_EQ(num("function get(o) { return o.x; } get({x: 1}); get({y: 5, x: 2}); get({x: 3}) + get({z: 0, x: 4})"), 7.0);
    // An array's `length` is not a table entry, even when it shares a site with an object that has one.
    CHECK_EQ(num("function len(o) { return o.length; } len({length: 7}); len([1, 2, 3])"), 3.0);
    CHECK_EQ(num("function set(o, v) { o.length = v; } var a = [1, 2, 3]; set({length: 0}, 1); set(a, 1); a.length"), 1.0);
    // Writes respect read-only properties and frozen objects on the fast path too.
    CHECK_EQ(num("function set(o) { o.x = 9; } var a = {x: 1}; set(a); var b = Object.freeze({x: 1}); set(b); b.x"), 1.0);
}

TEST(appendingToAStringLeavesEveryOtherHolderAlone)
{
    // Native code grows a string in place when only the local holds it; anything else that sees it keeps the old text.
    const char* body = "function f(n) { var s = 'abcdefghijklmnopqrstuvwxyz0123456789'; var keep = [];"
                       " for (var i = 0; i < n; i++) { var t = s; s += 'x'; keep.push(t.length); }"
                       " var u = s; s += 'y'; return keep[n - 1] + ':' + u.length + ':' + s.length; }"
                       " var r; for (var j = 0; j < 400; j++) r = f(50); r";
    CHECK_EQ(run(body), std::string("85:86:87"));
    CHECK_EQ(run("function g(a, b) { return a.length + ':' + b.length; }"
                 " function f() { var s = 'abcdefghijklmnopqrstuvwxyz0123456789'; var r = '';"
                 " for (var i = 0; i < 3; i++) r = g(s, s += 'z'); return r; }"
                 " var r; for (var j = 0; j < 400; j++) r = f(); r"),
             std::string("38:39"));
    CHECK_EQ(run("function f() { var s = 'abcdefghijklmnopqrstuvwxyz0123456789'; for (var i = 0; i < 40; i++) s += s.length;"
                 " return s.length; } var r; for (var j = 0; j < 400; j++) r = f(); r"),
             std::string("124"));
}

TEST(aVarReadBeforeItsFirstNumberIsUndefined)
{
    // Native code keeps such a local as a bare number once nothing can read it before a number is stored.
    CHECK_EQ(run("function f(n) { var s; var r = typeof s; for (var i = 0; i < n; i++) s = i; return r + s; }"
                 " var r; for (var j = 0; j < 400; j++) r = f(3); r"),
             std::string("undefined2"));
    CHECK_EQ(run("function f(n) { var s = 5; s = undefined; var r = String(s); for (var i = 0; i < n; i++) s = i; return r + s; }"
                 " var r; for (var j = 0; j < 400; j++) r = f(3); r"),
             std::string("undefined2"));
    CHECK_EQ(run("function f(n) { var s = 1; if (n > 5) s = undefined; return String(s); }"
                 " var r = ''; for (var j = 0; j < 400; j++) r = f(j % 10); r"),
             std::string("undefined"));
}

TEST(callbacksFromBuiltInsUnwindAndRecurse)
{
    // A built-in enters a compiled callback directly; throwing out of it, or calling back in, has to behave the same.
    CHECK_EQ(run("var hit = 0; function f(x) { if (x === 250) throw new Error('at ' + x); hit++; return x * 2; }"
                 " var a = []; for (var i = 0; i < 300; i++) a.push(i); var r = '';"
                 " for (var k = 0; k < 3; k++) { try { a.map(f); } catch (e) { r = e.message; } } r + ':' + hit"),
             std::string("at 250:750"));
    CHECK_EQ(run("function inner(x) { return [x, x + 1].reduce(function (p, q) { return p + q; }, 0); }"
                 " var a = []; for (var i = 0; i < 300; i++) a.push(i);"
                 " var s = 0; for (var k = 0; k < 3; k++) s = a.map(inner).reduce(function (p, q) { return p + q; }, 0); s"),
             std::string("90000"));
    CHECK_EQ(run("var a = []; for (var i = 0; i < 500; i++) a.push((i * 7919) % 500);"
                 " a.sort(function (p, q) { return p - q; }); a[0] + ',' + a[250] + ',' + a[499]"),
             std::string("0,250,499"));
    CHECK_EQ(run("function deep(n) { return n === 0 ? 0 : [n].map(function (x) { return deep(x - 1) + 1; })[0]; }"
                 " try { deep(100000); 'no' } catch (e) { e instanceof RangeError ? 'range' : String(e) }"),
             std::string("range"));
}

TEST(objectLiteralsKeepTheirKeysInOrder)
{
    // Native code lays a literal's plain keys straight into its table; anything else in the literal must still land right.
    CHECK_EQ(run("function f(i) { var o = {a: i, b: 2, ...{c: 3, a: 9}, d: 4, ['e' + i]: 5, get g() { return 6; }, h: 7, a: 8};"
                 " return Object.keys(o).join() + '|' + o.a + o.b + o.c + o.d + o['e' + i] + o.g + o.h; }"
                 " var r; for (var j = 0; j < 400; j++) r = f(1); r"),
             std::string("a,b,c,d,e1,g,h|8234567"));
    CHECK_EQ(run("function f(i) { var o = {x: i, y: i + 1, x: i + 2}; return Object.keys(o).join() + o.x + o.y; }"
                 " var r; for (var j = 0; j < 400; j++) r = f(1); r"),
             std::string("x,y32"));
    CHECK_EQ(run("function f(i) { var o = {p0: 0, p1: 1, p2: 2, p3: 3, p4: 4, p5: 5, p6: 6, p7: 7, p8: 8, p9: i};"
                 " return o.p9 + o.p8 + o.p0 + Object.keys(o).length; } var r; for (var j = 0; j < 400; j++) r = f(5); r"),
             std::string("23"));
}

TEST(nativeCodeHandsBackWhatItDidNotExpect)
{
    // Native code assumes the one shape a site has seen and that a field holding numbers keeps doing so; when that stops
    // being true the interpreter carries on from the same instruction, with every local and stack entry as it was.
    CHECK_EQ(run("function f(o) { return o.x + 1; } var r = 0; for (var i = 0; i < 600; i++) r += f({x: i});"
                 " r + ':' + f({y: 1, x: 5}) + ':' + f({x: 'a'}) + ':' + f({get x() { return 7; }})"),
             std::string("180300:6:a1:8"));
    CHECK_EQ(run("function f(o, a, b) { var s = 'k'; var n = a * 2; return n + (b + o.x * (a - o.y)) + s; }"
                 " var r; for (var i = 0; i < 600; i++) r = f({x: 2, y: 1}, 3, 4); r + ':' + f({x: 2, y: 'z'}, 3, 4)"
                 " + ':' + f({y: 1, x: 2}, 3, 4)"),
             std::string("14k:NaNk:14k"));
    CHECK_EQ(run("function sum(list) { var t = 0; for (var i = 0; i < list.length; i++) t += list[i].v; return t; }"
                 " var xs = []; for (var i = 0; i < 3000; i++) xs.push(i % 1000 == 999 ? {w: 0, v: 1} : {v: 1});"
                 " var r = 0; for (var k = 0; k < 20; k++) r += sum(xs); r"),
             std::string("60000"));
    CHECK_EQ(run("function f(o) { var g = function() { return o.x; }; return o.x + g(); }"
                 " var r = ''; for (var i = 0; i < 2000; i++) r = f(i % 3 ? {x: 1} : {z: 0, x: 2}); r"),
             std::string("2"));
    CHECK_EQ(run("function P() {} P.prototype.get = function() { return this.a + this.b; };"
                 " function f(p) { return p.get(); } var r = 0; for (var i = 0; i < 600; i++) { var p = new P(); p.a = 1; p.b = 2;"
                 " r += f(p); } var q = new P(); q.b = 2; q.a = 1; r + ':' + f(q) + ':' + P.prototype.get.call({a: 'x', b: 1})"),
             std::string("1800:3:x1"));
    CHECK_EQ(run("function B(x) { this.x = x; this.y = x * 2; } var r = 0; for (var i = 0; i < 600; i++) r += new B(i).y;"
                 " Object.defineProperty(B.prototype, 'y', { set: function(v) { this.z = v + 1; }, get: function() {"
                 " return this.z; } }); r + ':' + new B(3).y"),
             std::string("359400:7"));
    CHECK_EQ(run("function f(o) { var t = o.x; if (o.y) throw new Error('y' + t); return t; } var r = 0;"
                 " for (var i = 0; i < 600; i++) r += f({x: 1, y: 0});"
                 " try { f({x: 5, y: 1, z: 0}); } catch (e) { r = r + e.message; } r"),
             std::string("600y5"));
    // A parameter only ever given numbers is taken to be one, on entry and on entering a loop part way through.
    CHECK_EQ(run("function k(n, m) { var s = 0; for (var i = 0; i < n; i++) s += m; return s; }"
                 " k(5000, 1) + ':' + k(3, 'a') + ':' + k(4000, 2) + ':' + k(2) + ':' + k(5000, 1)"),
             std::string("5000:0aaa:8000:NaN:5000"));
    CHECK_EQ(run("function g(n, m) { var s = ''; for (var i = 0; i < n; i++) s = s + m; return s.length; }"
                 " var r = 0; for (var j = 0; j < 20; j++) r += g(2, 1); r + ':' + g(5000, 'ab') + ':' + g(3000, 7)"),
             std::string("40:10000:3000"));
    CHECK_EQ(run("function h(a, b) { return a < b ? a - b : b * a; } var r = 0; for (var i = 0; i < 3000; i++) r += h(i, 50);"
                 " r + ':' + h('b', 'a') + ':' + h('2', 3) + ':' + h({valueOf: function() { return 9; }}, 4)"),
             std::string("224862475:NaN:-1:36"));
    // A local native code keeps as a number, which the interpreter makes a string after a bail, then enters the loop.
    CHECK_EQ(run("var out = []; function run(a, b) { var v = 0; v += (7 - {x: b, y: 870}) ? 5 : {x: 1, y: v};"
                 " for (var k = 0; k < 500; k++) out.push(Math.sqrt(String(v).length)); return a; }"
                 " for (var i = 0; i < 300; i++) run(i, i * 2); out.length + ':' + out.every(function(x) { return x === 4; })"),
             std::string("150000:true"));
    // Whole numbers in native code: a remainder by a constant is a multiply, and an answer that is no int32 -- an
    // overflow, minus zero -- is the interpreter's to give.
    CHECK_EQ(run("function f(x) { var t = 0; for (var i = x; i < x + 3000; i++) t = (t + i % 7 + i % 10 + i % 3 + i % 1000"
                 " + i % 65536 + i % 641 + i % 2147483647) | 0; return t; }"
                 " var r = []; for (var k = 0; k < 6; k++) r.push(f([0, 1, 99991, 2147480000, 1234567, 65530][k])); r.join()"),
             std::string("11436304,11442744,414775341,186181523,-415072550,208466060"));
    CHECK_EQ(run("function f(b) { return 1 / ((-b) % String(0).length); } var r; for (var i = 0; i < 400; i++) r = f(i * 2);"
                 " r + ':' + f(0)"),
             std::string("-Infinity:-Infinity"));
    CHECK_EQ(run("function g(n) { var a = 1, z = 0; for (var i = 0; i < n; i++) { a = a * 3; z = i * -1; } return a + ':' + (1 / z); }"
                 " var r; for (var j = 0; j < 300; j++) r = g(1); r + '|' + g(30) + '|' + g(1)"),
             std::string("3:-Infinity|205891132094649:-0.034482758620689655|3:-Infinity"));
    CHECK_EQ(run("'use strict'; function A() { this.n = 1; } A.prototype.inc = function(k) { this.n += k.d; return this; };"
                 " var a = new A(); for (var i = 0; i < 3000; i++) a.inc(i < 2500 ? {d: 1} : {e: 0, d: 2}); a.n"),
             std::string("3501"));
}

TEST(smallMethodsRunInPlaceOfTheirCalls)
{
    // A small method of a known receiver is inlined where it is called, behind a check that it is still that method.
    CHECK_EQ(run("function P(x) { this.x = x; } P.prototype.get = function() { return this.x; };"
                 " function sum(list) { var t = 0; for (var i = 0; i < list.length; i++) t += list[i].get(); return t; }"
                 " var xs = []; for (var i = 0; i < 500; i++) xs.push(new P(i)); var r = 0; for (var k = 0; k < 20; k++)"
                 " r += sum(xs); xs[7] = {get: function() { return 'a'; }}; var q = new P(1); q.y = 2; xs[8] = q;"
                 " r + ':' + sum(xs).slice(0, 8)"),
             std::string("2495000:21a19101"));
    // The method replaced, its field turning into a string, a getter in its place: each the interpreter's, or the call's.
    CHECK_EQ(run("function P(x) { this.x = x; } P.prototype.get = function() { return this.x * 2; };"
                 " function f(p) { return p.get(); } var r = 0; for (var i = 0; i < 600; i++) r += f(new P(i));"
                 " var s = r + ':' + f(new P('3')); P.prototype.get = function() { return -1; };"
                 " s + ':' + f(new P(4)) + ':' + f({get: function() { return 9; }})"),
             std::string("359400:6:-1:9"));
    // Missing arguments read as undefined, an assigned parameter is the callee's own, and two levels nest.
    CHECK_EQ(run("var o = { a: function(x, y) { y = y || 10; return x + y; }, b: function(x) { return this.a(x) * 2; } };"
                 " function f(i) { return o.b(i); } var r = 0; for (var i = 0; i < 600; i++) r += f(i); r"),
             std::string("371400"));
    // An exception from inlined code unwinds the caller too, and the trace names both.
    CHECK_EQ(run("function P() { this.n = 0; } P.prototype.check = function check(v) { if (v > 500) throw new Error('big ' + v);"
                 " return v; }; function outer(p, v) { return p.check(v) + 1; } var p = new P(), r = 0;"
                 " try { for (var i = 0; i < 1000; i++) r += outer(p, i); } catch (e) {"
                 " r = r + ':' + e.message + ':' + (e.stack.indexOf('check') >= 0) + (e.stack.indexOf('outer') >= 0); } r"),
             std::string("125751:big 501:truetrue"));
}

TEST(globalsAreReadWhereTheyAreWhileNothingMovesThem)
{
    // Native code reads and writes a global in place while the global object's table stays as it was compiled against.
    CHECK_EQ(run("globalThis.g = 1, h = 0; function f() { h = h + g; return h; } for (var i = 0; i < 600; i++) f();"
                 " for (var j = 0; j < 300; j++) globalThis['extra' + j] = j; var a = f();"
                 " delete globalThis.extra5; var b = f(); g = 'x'; var c = f();"
                 " Object.defineProperty(globalThis, 'g', {get: function() { return 100; }, configurable: true}); var d = f();"
                 " a + ':' + b + ':' + c + ':' + d"),
             std::string("601:602:602x:602x100"));
    CHECK_EQ(run("var count = 0; function bump() { count = count + 1; } for (var i = 0; i < 600; i++) bump();"
                 " Object.freeze(globalThis); for (var i = 0; i < 600; i++) bump(); count"),
             std::string("600"));
}

TEST(calledFunctionsAreTheOnesTheCodeExpects)
{
    // Native code takes a global or a method to be the function it was when compiled, and keeps that one alive: replacing
    // it, even from inside a call to it, hands the call back, and the old function runs to its end.
    CHECK_EQ(run("function rec(n) { if (n === 3) { rec = function (m) { return -m; }; } return n <= 0 ? 0 : n + rec(n - 1); }"
                 " var s = 0; for (var j = 0; j < 500; j++) s += rec(2); var before = rec(5); s + ':' + before + ':' + rec(4)"),
             std::string("1500:10:-4"));
    CHECK_EQ(run("function P() { this.v = 1; } P.prototype.get = function () { return this.v; };"
                 " function sum(o, n) { var s = 0; for (var i = 0; i < n; i++) s += o.get(); return s; }"
                 " var o = new P(); var a = sum(o, 1000); P.prototype.get = function () { return 10; }; var b = sum(o, 1000);"
                 " o.get = function () { return 100; }; var c = sum(o, 10);"
                 " var x = 0; function f() { g = null; return 5; } function g() { return f(); }"
                 " for (var i = 0; i < 600; i++) { g = function () { return 1; }; x += g(); }"
                 " var h = function () { h = 0; return 7; }; var y = 0; for (var i = 0; i < 300; i++) { var t = h; y += t(); h = t; }"
                 " a + ':' + b + ':' + c + ':' + x + ':' + y"),
             std::string("1000:10000:1000:600:2100"));
}

TEST(integersAndParametersKeepTheirMeaningInNativeCode)
{
    // Native code keeps integers unchecked in 64 bits and parameters unboxed. Expected values are from JavaScriptCore.
    CHECK_EQ(run(R"JS(var out=[];
function a1(x,y){return (x+y)|0;}
function a2(x,y){return x+y;}
function a3(x){return x*31+7;}
function a4(x){return (x*31)|0;}
function a5(x,y){return x*y;}
function a6(x){return x>>>0;}
function a7(x){return (x>>>1)+1;}
function a8(x){var s=0;for(var i=0;i<3;i++){s=s+x;}return s;}
function a9(x){x=x+1;return x;}
function a10(x){x="s"+x;return x;}
function a11(x,y){return arguments.length+(y===undefined?100:y);}
function a12(a,i){var t=0;for(var k=0;k<2;k++){t+=a[i+k];}return t;}
function a13(x){return (x&0xffff)*(x&0xffff);}
function a14(x){return ((x&0xffffff)*(x&0xffffff))|0;}
function a15(x){return -x*0;}
function a16(x,y){return (x%y)*x;}
function a17(x){var i=x;i++;return i;}
function a18(x){return 1/(x*0);}
function a19(x){return 1/((x&3)*(x>>31));}
function a20(n){if(n>1000)n=1000;var s=0;while(--n>=0){s=(s*33+n)|0;}return s;}
function a21(x){var r=x>>>0;return r>2147483647?'big':r;}
function a22(x){return (x-1)>=0;}
function a23(x){return [x+1,x-1,x*2,x>>>0];}
var A=[1,2,3,4,5,6];
var cases=[[1,2],[2147483647,1],[-2147483648,-1],[0.5,1.5],[-0,0],[1e20,1],['a',1],[3],[],[NaN,1],[4294967295,1],[-1,3],[null,2],[true,true]];
var fns=[a1,a2,a3,a4,a5,a6,a7,a8,a9,a10,a11,a13,a14,a15,a16,a17,a18,a19,a20,a21,a22,a23];
function show(v){ if(typeof v==='number'&&v===0&&1/v<0)return '-0'; if(Array.isArray(v))return '['+v.map(show).join()+']'; return String(v); }
for(var f=0;f<fns.length;f++){ var fn=fns[f];
 for(var rep=0;rep<400;rep++) fn(rep%50,rep%7+1);
 var row=[]; for(var c=0;c<cases.length;c++){ row.push(show(fn.apply(null,cases[c]))); }
 for(var rep=0;rep<400;rep++) fn(rep,rep+1);
 for(var c=0;c<cases.length;c++){ row.push(show(fn.apply(null,cases[c]))); }
 out.push(row.join(' '));
}
for(var rep=0;rep<400;rep++) a12(A,rep%3);
out.push(a12(A,4)+' '+a12(A,5)+' '+a12(A,1.5)+' '+a12(A,'1'));
var big=0;for(var i=0;i<3000;i++){big=(big+2147483647)|0;big=(big*1)|0;} out.push(big);
var u=0;for(var i=0;i<1000;i++){u=(u+4000000000)>>>0;} out.push(u);
var v=1;for(var i=0;i<1000;i++){v=v*3;if(v>1e15)v=v%1000003;} out.push(v);
var w=0;for(var i=0;i<1000;i++){var q=i*65536*65536;w+=q&1;w+=(q>>>0);} out.push(w);
out.join('\n'))JS"),
             std::string(R"JS(3 -2147483648 2147483647 2 0 1661992960 0 0 0 0 0 2 2 2 3 -2147483648 2147483647 2 0 1661992960 0 0 0 0 0 2 2 2
3 2147483648 -2147483649 2 0 100000000000000000000 a1 NaN NaN NaN 4294967296 2 2 2 3 2147483648 -2147483649 2 0 100000000000000000000 a1 NaN NaN NaN 4294967296 2 2 2
38 66571993064 -66571993081 22.5 7 3.1e+21 NaN 100 NaN NaN 133143986152 -24 7 38 38 66571993064 -66571993081 22.5 7 3.1e+21 NaN 100 NaN NaN 133143986152 -24 7 38
31 2147483617 -2147483648 15 0 -17825792 0 93 0 0 -31 -31 0 31 31 2147483617 -2147483648 15 0 -17825792 0 93 0 0 -31 -31 0 31
2 2147483647 2147483648 0.75 -0 100000000000000000000 NaN NaN NaN NaN 4294967295 -3 0 1 2 2147483647 2147483648 0.75 -0 100000000000000000000 NaN NaN NaN NaN 4294967295 -3 0 1
1 2147483647 2147483648 0 0 1661992960 0 3 0 0 4294967295 4294967295 0 1 1 2147483647 2147483648 0 0 1661992960 0 3 0 0 4294967295 4294967295 0 1
1 1073741824 1073741825 1 1 830996481 1 2 1 1 2147483648 2147483648 1 1 1 1073741824 1073741825 1 1 830996481 1 2 1 1 2147483648 2147483648 1 1
3 6442450941 -6442450944 1.5 0 300000000000000000000 0aaa 9 NaN NaN 12884901885 -3 0 3 3 6442450941 -6442450944 1.5 0 300000000000000000000 0aaa 9 NaN NaN 12884901885 -3 0 3
2 2147483648 -2147483647 1.5 1 100000000000000000000 a1 4 NaN NaN 4294967296 0 1 2 2 2147483648 -2147483647 1.5 1 100000000000000000000 a1 4 NaN NaN 4294967296 0 1 2
s1 s2147483647 s-2147483648 s0.5 s0 s100000000000000000000 sa s3 sundefined sNaN s4294967295 s-1 snull strue s1 s2147483647 s-2147483648 s0.5 s0 s100000000000000000000 sa s3 sundefined sNaN s4294967295 s-1 snull strue
4 3 1 3.5 2 3 3 101 100 3 3 5 4 3 4 3 1 3.5 2 3 3 101 100 3 3 5 4 3
1 4294836225 0 0 0 0 0 9 0 0 4294836225 4294836225 0 1 1 4294836225 0 0 0 0 0 9 0 0 4294836225 4294836225 0 1
1 -33554431 0 0 0 0 0 9 0 0 -33554431 -33554431 0 1 1 -33554431 0 0 0 0 0 9 0 0 -33554431 -33554431 0 1
-0 -0 0 -0 0 -0 NaN -0 NaN NaN -0 0 -0 -0 -0 -0 0 -0 0 -0 NaN -0 NaN NaN -0 0 -0 -0
1 0 0 0.25 NaN 0 NaN NaN NaN NaN 0 1 0 0 1 0 0 0.25 NaN 0 NaN NaN NaN NaN 0 1 0 0
2 2147483648 -2147483647 1.5 1 100000000000000000000 NaN 4 NaN NaN 4294967296 0 1 2 2 2147483648 -2147483647 1.5 1 100000000000000000000 NaN 4 NaN NaN 4294967296 0 1 2
Infinity Infinity -Infinity Infinity -Infinity Infinity NaN Infinity NaN NaN Infinity -Infinity Infinity Infinity Infinity Infinity -Infinity Infinity -Infinity Infinity NaN Infinity NaN NaN Infinity -Infinity Infinity Infinity
Infinity Infinity -Infinity Infinity Infinity Infinity Infinity Infinity Infinity Infinity -0.3333333333333333 -0.3333333333333333 Infinity Infinity Infinity Infinity -Infinity Infinity Infinity Infinity Infinity Infinity Infinity Infinity -0.3333333333333333 -0.3333333333333333 Infinity Infinity
0 -1338350932 0 0 0 -1338350932 0 2211 0 0 -1338350932 0 0 0 0 -1338350932 0 0 0 -1338350932 0 2211 0 0 -1338350932 0 0 0
1 2147483647 big 0 0 1661992960 0 3 0 0 big big 0 1 1 2147483647 big 0 0 1661992960 0 3 0 0 big big 0 1
true true false false false true false true false false true false false true true true false false false true false true false false true false false true
[2,0,2,1] [2147483648,2147483646,4294967294,2147483647] [-2147483647,-2147483649,-4294967296,2147483648] [1.5,-0.5,1,0] [1,-1,-0,0] [100000000000000000000,100000000000000000000,200000000000000000000,1661992960] [a1,NaN,NaN,0] [4,2,6,3] [NaN,NaN,NaN,0] [NaN,NaN,NaN,0] [4294967296,4294967294,8589934590,4294967295] [0,-2,-2,4294967295] [1,-1,0,0] [2,0,2,1] [2,0,2,1] [2147483648,2147483646,4294967294,2147483647] [-2147483647,-2147483649,-4294967296,2147483648] [1.5,-0.5,1,0] [1,-1,-0,0] [100000000000000000000,100000000000000000000,200000000000000000000,1661992960] [a1,NaN,NaN,0] [4,2,6,3] [NaN,NaN,NaN,0] [NaN,NaN,NaN,0] [4294967296,4294967294,8589934590,4294967295] [0,-2,-2,4294967295] [1,-1,0,0] [2,0,2,1]
11 NaN NaN NaN
-3000
1385447424
2073222
0)JS"));
}

TEST(jsonSeesElementsAndKeysAsItShould)
{
    CHECK_EQ(run("var seen = []; JSON.stringify([5, {toJSON: function (k) { seen.push(typeof k + k); return 1; }}],"
                 " function (k, v) { seen.push(typeof k + ':' + k); return v; }); seen.join()"),
             std::string("string:,string:0,string1,string:1"));
    CHECK_EQ(run("JSON.stringify({a: 1, b: undefined, c: function () {}, d: [undefined, 2], e: {f: -3, g: 1.5}})"),
             std::string("{\"a\":1,\"d\":[null,2],\"e\":{\"f\":-3,\"g\":1.5}}"));
    CHECK_EQ(run("var r = []; ['01', '-', '1.', '1e', '-01', '.5'].forEach(function (t) { try { JSON.parse(t); r.push('ok'); }"
                 " catch (e) { r.push(e.name); } }); r.join() + JSON.parse('[0,-0.5,1e2,12]').join()"),
             std::string("SyntaxError,SyntaxError,SyntaxError,SyntaxError,SyntaxError,SyntaxError0,-0.5,100,12"));
}

TEST(instanceofWalksTheChainInPlaceWhileNothingChanges)
{
    // Expected values are from JavaScriptCore.
    CHECK_EQ(run(R"JS(function A(){} function B(){} B.prototype=Object.create(A.prototype); function C(){}
function t(x){return (x instanceof A)+':'+(x instanceof B);}
var xs=[new A,new B,new C,1,'s',null,undefined,{},[],function(){}]; var r='';
for(var i=0;i<600;i++) for(var j=0;j<xs.length;j++) r=t(xs[j]);
var o=[];for(var j=0;j<xs.length;j++)o.push(t(xs[j]));
B.prototype=new C; o.push(t(new B)); o.push(t(xs[1]));
Object.defineProperty(A,Symbol.hasInstance,{value:function(v){return v===1;}}); o.push(t(1)); o.push(t(xs[0]));
A.prototype=3; try{ o.push(new C instanceof C); o.push(xs[2] instanceof B);}catch(e){o.push(e.name)}
o.join(' '))JS"),
             std::string("true:false true:true false:false false:false false:false false:false false:false false:false false:false false:false false:true true:false true:false false:false true false"));
}

TEST(constructorsRunInPlaceAsTheyWouldAnywhere)
{
    // Expected values are from JavaScriptCore.
    CHECK_EQ(run(R"JS(var out=[];
function P(a,b){this.a=a;this.b=b;}
P.prototype.sum=function(){return this.a+this.b;};
function R(x){this.x=x;return {other:x};}
function Q(x){this.x=x;return 5;}
function Nope(x){if(x>600)throw new Error('big'+x);this.x=x;}
function Self(){this.me=this;this.n=1;}
function Few(a,b,c){this.a=a;this.b=b;this.c=c;}
function Cond(f){if(f)this.y=1;else this.z=2;this.w=3;}
function run(i){var p=new P(i,2),r=new R(i),q=new Q(i),s=new Self(),f=new Few(i),c=new Cond(i%2);
 return p.sum()+':'+r.other+':'+r.x+':'+q.x+':'+s.me.n+':'+f.a+':'+f.c+':'+Object.keys(c).join('')+':'+(p instanceof P)+':'+(p.constructor===P);}
var r;for(var i=0;i<800;i++)r=run(i);out.push(r);
for(var i=590;i<610;i++){try{var n=new Nope(i);r=n.x;}catch(e){r=e.message;}}out.push(r);
var oldProto=P.prototype;
P.prototype={sum:function(){return -1;}};out.push(new P(1,2).sum());out.push(run(1));
P.prototype=oldProto;out.push(new P(1,2).sum());
P.prototype=3;var w=new P(1,2);out.push(Object.getPrototypeOf(w)===Object.prototype);
P=function(){this.k=9;};out.push(new P().k);
function G(v){this.v=v;} Object.defineProperty(G.prototype,'v',{set:function(x){this._v=x+1;},get:function(){return this._v;}});
for(var i=0;i<600;i++){r=new G(i).v;}out.push(r);
function H(v){this.v=v;} for(var i=0;i<600;i++){r=new H(i).v;} Object.defineProperty(H.prototype,'v',{set:function(x){this._v=x*2;},get:function(){return this._v;}});out.push(new H(4).v);
function F2(v){this.v=v;} for(var i=0;i<600;i++){r=new F2(i);} Object.freeze(F2.prototype); out.push(new F2(4).v);
var total=0;function Cnt(){total++;this.a=total;}for(var i=0;i<700;i++){new Cnt();}out.push(total);
out.join('\n'))JS"),
             std::string(R"JS(801:799:undefined:799:1:799:undefined:yw:true:true
big609
-1
-1:1:undefined:1:1:1:undefined:yw:true:false
3
true
9
600
8
4
700)JS"));
}

TEST(argumentsForwardedWithoutAnArrayAreStillArguments)
{
    // Expected values are from JavaScriptCore.
    CHECK_EQ(run(R"JS(var out=[];
function tgt(a,b,c){return [this.v,a,b,c,arguments.length].join();}
var o={v:1,f:function(){return tgt.apply(this,arguments);},g:function(){return this.h.apply(this,arguments);},h:function(a){return 'h'+a+arguments.length;}};
var r;for(var i=0;i<500;i++){r=o.f(i,2);r=o.g(i);}out.push(r,o.f(),o.f(1,2,3,4));
function viaOther(){return Math.max.apply(null,arguments);}for(var i=0;i<500;i++)r=viaOther(i,2,9);out.push(r);
function notApply(f){return f(1,arguments);}
out.push(notApply(function(a,b){return a+':'+b.length+':'+b[0].name;}));
for(var i=0;i<500;i++)r=notApply(function(a,b){return a+':'+b.length;});out.push(r);
var ap=Function.prototype.apply;function sw(){return this.m.apply(this,arguments);}var s={m:function(){return arguments.length;}};
for(var i=0;i<500;i++)r=sw.call(s,1,2);out.push(r);
s.m={apply:function(t,a){return 'custom'+a.length+a[1];}};out.push(sw.call(s,1,2));
function th(){return thrower.apply(this,arguments);}function thrower(a){if(a>400)throw new Error('e'+a);return a;}
for(var i=398;i<403;i++){try{r=th(i);}catch(e){r=e.message;}out.push(r);}
function bindy(){var f=function(){return arguments.length;};return f.apply(null,arguments);}for(var i=0;i<500;i++)r=bindy(1,2,3);out.push(r);
out.join('\n'))JS"),
             std::string(R"JS(h4991
1,,,,0
1,1,2,3,4
499
1:1:
1:1
2
custom22
398
399
400
e401
e402
3)JS"));
}

TEST(applyPassesAnArrayItsElements)
{
    // Native code calls straight through `apply` with an array nothing else holds; a shared one must still be copied.
    CHECK_EQ(run("function C(a, b) { this.s = a + ':' + b + ':' + arguments.length; }"
                 " function make() { var o = Object.create(C.prototype); C.apply(o, arguments); return o.s; }"
                 " var r; for (var i = 0; i < 400; i++) r = make(i, 2, 3); r"),
             std::string("399:2:3"));
    CHECK_EQ(run("var shared = [1, 2, 3]; function f(a, b, c) { shared.length = 0; shared.push(9); return a + b + c; }"
                 " function g() { shared = [1, 2, 3]; return f.apply(null, shared); }"
                 " var r; for (var i = 0; i < 400; i++) r = g(); r"),
             std::string("6"));
    CHECK_EQ(run("function f() { return this.v + arguments.length; } function g(n) { return f.apply({v: n}, [1, 2]); }"
                 " var r; for (var i = 0; i < 400; i++) r = g(i); r"),
             std::string("401"));
    CHECK_EQ(run("class K { constructor() {} } function g() { try { K.apply(null, []); return 'no'; } catch (e) { return e.name; } }"
                 " var r; for (var i = 0; i < 400; i++) r = g(); r"),
             std::string("TypeError"));
}

TEST(arraysOfNumbersBehaveLikeAnyOtherArray)
{
    // What they turn into, and when, is not for a program to see.
    CHECK_EQ(run("var a = [1, 2]; a.push('x'); a.push(3); a.join()"), std::string("1,2,x,3"));
    CHECK_EQ(run("var u = new Array(3); u[1] = 2; String(u[0]) + u[1] + u.length"), std::string("undefined23"));
    CHECK_EQ(run("var u = [1, 2]; u[0] = undefined; u[1] = null; String(u[0]) + String(u[1])"), std::string("undefinednull"));
    CHECK_EQ(run("[undefined].includes(undefined) + ':' + [undefined].indexOf(undefined) + ':' + [NaN].includes(NaN) + ':' + [NaN].indexOf(NaN)"),
             std::string("true:0:true:-1"));
    CHECK_EQ(run("var m = [1, 2, 3, 4, 5]; var r = m.splice(1, 2, 'a'); r.join() + '/' + m.join()"), std::string("2,3/1,a,4,5"));
    CHECK_EQ(run("var s = [1, 2]; s.unshift(0); s.unshift('z'); s.shift() + s.join()"), std::string("z0,1,2"));
    CHECK_EQ(run("var l = [1, 2, 3]; l.length = 1; l.length = 2; String(l[1]) + l.length"), std::string("undefined2"));
    CHECK_EQ(run("var c = [1].concat([2], ['x'], 3); c.join() + c.length"), std::string("1,2,x,34"));
    CHECK_EQ(run("JSON.stringify([1, undefined, 2.5])"), std::string("[1,null,2.5]"));
    CHECK_EQ(run("Math.max.apply(null, [1, 5, 3]) + ':' + Math.max(...[2, 8])"), std::string("5:8"));
    // In a cell that has room for them, and past it.
    CHECK_EQ(run("var o = []; for (var i = 0; i < 40; i++) { var a = [i, i + 1, i + 2]; a.push({}); a.push(i); o = a; } o[0] + ':' + o[4] + ':' + o.length"),
             std::string("39:39:5"));
    // Hot code that met only numbers, when something else arrives.
    CHECK_EQ(run("function get(a, i) { return a[i]; } var n = [1, 2, 3, 4], t = 0; for (var i = 0; i < 2000; i++) t += get(n, i & 3);"
                 " t + ':' + get(n, 9) + ':' + get(['s'], 0) + ':' + get({0: 'o'}, 0)"),
             std::string("5000:undefined:s:o"));
    CHECK_EQ(run("function set(a, i, v) { a[i] = v; } var n = [0, 0, 0, 0]; for (var i = 0; i < 2000; i++) set(n, i & 3, i);"
                 " set(n, 1, 'x'); for (i = 0; i < 2000; i++) set(n, i & 1 ? 2 : 3, i); n.join()"),
             std::string("1996,x,1999,1998"));
    CHECK_EQ(run("var w = new Array(4), t = 0; w[0] = 1; for (var i = 0; i < 2000; i++) { var x = w[i & 3]; t += x === undefined ? 1 : x; } t"),
             std::string("2000"));
    CHECK_EQ(run("var q = []; for (var i = 0; i < 2000; i++) { q.push(i % 2 ? 's' : i); if (q.length > 9) { q.pop(); q.pop(); } } q.join()"),
             std::string("0,s,2,s,4,s,6,s"));
    CHECK_EQ(run("var p = [], bad = 0; for (var i = 0; i < 2000; i++) { p.push(undefined); if (p.pop() !== undefined) bad++; } bad + ':' + p.length"),
             std::string("0:0"));
    // What holds a reference is seen by the collector, and what does not, freed.
    CHECK_EQ(run("var c = [1]; c[0] = c; c[0] === c"), std::string("true"));
}

TEST(whatALoopKnowsAheadOfItStaysTrue)
{
    // Asked once ahead of the loop; these change it inside, each in a way a loop could be caught out by.
    CHECK_EQ(run("function f(o) { var t = 0; for (var i = 0; i < 3000; i++) { t += o.x; if (i == 2500) o.y = 1; } return t + o.y; } f({x: 1})"),
             std::string("3001"));
    CHECK_EQ(run("function f(o, g) { var t = 0; for (var i = 0; i < 3000; i++) { t += o.x; if (i == 2500) g(o); } return t; }"
                 " f({x: 1}, function (o) { delete o.x; o.x = 2; })"),
             std::string("3499"));
    CHECK_EQ(run("function f(a) { var t = 0; for (var i = 0; i < 3000; i++) { t += a[i & 1]; if (i == 2500) a[0] = 'z'; } return t; }"
                 " typeof f([1, 2])"),
             std::string("string"));
    CHECK_EQ(run("function f(a) { for (var i = 0; i < 3000; i++) { a[i & 1] = i; if (i == 2500) a.push(0); } return a.length; } f([1, 2])"),
             std::string("3"));
    CHECK_EQ(run("function f(a) { var t = 0; for (var i = 0; i < 3000; i++) { if (i == 2500) a.length = 0; t += a[0] === undefined ? 1 : 0; } return t; } f([1, 2])"),
             std::string("500"));
    CHECK_EQ(run("function f(a, b) { var t = 0; for (var i = 0; i < 3000; i++) t += b[i & 1]; a.push('x'); for (i = 0; i < 3000; i++) t += i & 1 ? 0 : 1; return t + ':' + a[2]; }"
                 " var s = [1, 2]; f(s, s)"),
             std::string("6000:x"));
    // Not what the loop was told to expect at all, on the way in.
    CHECK_EQ(run("function f(o, n) { var t = 0; for (var i = 0; i < n; i++) t += o.x; return t; }"
                 " for (var k = 0; k < 2000; k++) f({x: 1}, 2); f(null, 0) + f({y: 1, x: 2}, 3) + f('s', 0)"),
             std::string("6"));
    CHECK_EQ(run("function f(a, n) { var t = 0; for (var i = 0; i < n; i++) t += a[i]; return t; }"
                 " for (var k = 0; k < 2000; k++) f([1, 2], 2); f(null, 0) + f(['1'], 1) + f({0: 5}, 1)"),
             std::string("0015"));
    CHECK_EQ(run("var d = 0; for (var i = 0; i < 3000; i++) d += Math.sqrt(4); var s = Math.sqrt; Math.sqrt = function () { return 1; };"
                 " for (i = 0; i < 3000; i++) d += Math.sqrt(4); Math.sqrt = s; d + Math.sqrt('9')"),
             std::string("9003"));
}

TEST(whatALoopStoresInItsColdPathsCounts)
{
    // A field read ahead of the loop as one thing, turned into a number by the out-of-the-way store of a number over it.
    CHECK_EQ(run("function f(o) { var k = o.x, t = 0; for (var i = 0; i < 3000; i++) { o.x = i; t = o.x; } return typeof k + ':' + t; }"
                 " var r; for (var c = 0; c < 400; c++) r = f({x: {}}); r"),
             std::string("object:2999"));
    CHECK_EQ(run("function f(o) { var k = o.x, t = 0; for (var i = 0; i < 3000; i++) { t += typeof o.x === 'number' ? 1 : 0; o.x = i; } return t; }"
                 " var r; for (var c = 0; c < 400; c++) r = f({x: 's'}); r"),
             std::string("2999"));
}

TEST(parseIntOfANumberIsWhatItsTextWouldGive)
{
    CHECK_EQ(run("parseInt(3.9) + ',' + parseInt(-3.9) + ',' + parseInt(0) + ',' + (1 / parseInt(-0))"), std::string("3,-3,0,Infinity"));
    CHECK_EQ(run("1 / parseInt(-0.5)"), std::string("-Infinity"));
    // Below a millionth and from 1e21 up the text has an exponent, and stops at it.
    CHECK_EQ(run("parseInt(0.0000005) + ',' + parseInt(1e21) + ',' + parseInt(-1.5e300)"), std::string("5,1,-1"));
    CHECK_EQ(run("parseInt(1e20) + ',' + parseInt(9007199254740993)"), std::string("100000000000000000000,9007199254740992"));
    CHECK_EQ(run("String(parseInt(NaN)) + ',' + parseInt(Infinity) + ',' + parseInt(10, 2) + ',' + parseInt(15.9, 8)"), std::string("NaN,NaN,2,13"));
    CHECK_EQ(run("parseInt('1' + '0'.repeat(400)) + ',' + parseInt('-1' + '0'.repeat(400)) + ',' + parseInt('541421576552814340') + ',' + parseInt('99999999999999999999999')"),
             std::string("Infinity,-Infinity,541421576552814340,1e+23"));
    // Whatever the number, the same as parsing what it prints as.
    CHECK_EQ(run("var bad = 0, x = 1.7;"
                 "for (var i = 0; i < 20000; i++) { x = (x * 1103.515245 + 12345.678) % 1e7; var e = (i % 90) - 45;"
                 " var d = (i & 1 ? -1 : 1) * x * Math.pow(10, e); var a = parseInt(d), b = parseInt(String(d));"
                 " if (a !== a ? b === b : (a !== b || 1 / a !== 1 / b)) bad++; }"
                 "[9.999999999999999e22, 1e21, 5e-7, -9.5e-7, 1e-6, 0.000001, 123456789012345680000, -1e300, 2e-323]"
                 ".forEach(function (d) { if (parseInt(d) !== parseInt(String(d))) bad++; }); bad"),
             std::string("0"));
}

TEST(mathOnBareNumbersAnswersWhatTheStandardSays)
{
    const auto at = [](const std::string& expr, const std::string& a, const std::string& b) {
        const std::string source = "function f(a, b) { return " + expr + "; } var y; for (var i = 0; i < 3000; i++) f(i, i + 1); y = f(" + a + ", " + b + "); 1 / y === -Infinity ? '-0' : String(y)";
        return run(source.c_str());
    };
    CHECK_EQ(at("Math.max(a, b)", "0", "-0"), std::string("0"));
    CHECK_EQ(at("Math.max(a, b)", "-0", "0"), std::string("0"));
    CHECK_EQ(at("Math.max(a, b)", "-0", "-0"), std::string("-0"));
    CHECK_EQ(at("Math.min(a, b)", "0", "-0"), std::string("-0"));
    CHECK_EQ(at("Math.min(a, b)", "-0", "0"), std::string("-0"));
    CHECK_EQ(at("Math.max(a, b)", "NaN", "1"), std::string("NaN"));
    CHECK_EQ(at("Math.max(a, b)", "1", "NaN"), std::string("NaN"));
    CHECK_EQ(at("Math.min(a, b)", "NaN", "1"), std::string("NaN"));
    CHECK_EQ(at("Math.min(a, b)", "2", "1"), std::string("1"));
    CHECK_EQ(at("Math.max(a, b)", "2", "'7'"), std::string("7"));
    CHECK_EQ(at("Math.pow(a, b)", "1", "Infinity"), std::string("NaN"));
    CHECK_EQ(at("Math.pow(a, b)", "-1", "-Infinity"), std::string("NaN"));
    CHECK_EQ(at("Math.pow(a, b)", "1", "NaN"), std::string("NaN"));
    CHECK_EQ(at("Math.pow(a, b)", "NaN", "0"), std::string("1"));
    CHECK_EQ(at("a ** b", "1", "Infinity"), std::string("NaN"));
    CHECK_EQ(at("Math.pow(a, b)", "2", "10"), std::string("1024"));
    CHECK_EQ(at("Math.round(a)", "-0.2", "0"), std::string("-0"));
    CHECK_EQ(at("Math.round(a)", "0.49999999999999994", "0"), std::string("0"));
    CHECK_EQ(at("Math.round(a)", "2.5", "0"), std::string("3"));
    CHECK_EQ(at("Math.round(a)", "-2.5", "0"), std::string("-2"));
    CHECK_EQ(at("Math.atan2(a, b)", "0", "1"), std::string("0"));
    CHECK_EQ(at("parseInt(a)", "'12px'", "0"), std::string("12"));
    CHECK_EQ(at("parseInt(a)", "1e21", "0"), std::string("1"));
    CHECK_EQ(at("parseInt(a)", "-0.5", "0"), std::string("-0"));
    // A program's own `max` is no business of the built-in's.
    CHECK_EQ(run("function f(a, b) { return Math.max(a, b); } for (var i = 0; i < 3000; i++) f(i, 1);"
                 "Math.max = function () { return 'mine'; }; f(1, 2)"),
             std::string("mine"));
}

TEST(aMethodOfAStringFollowingAnOverflowStaysAMethodOfAString)
{
    // The check on the product is left until the read of `charCodeAt`, and is what fails.
    CHECK_EQ(run("function f(s) { var h = 0; for (var i = 0; i < s.length; i++) h = (h * 31 + s.charCodeAt(i)) | 0; return h; }"
                 "var s = ''; for (var i = 0; i < 300; i++) s += String.fromCharCode(97 + i % 26);"
                 "var y; for (var r = 0; r < 50; r++) y = f(s); y"),
             std::string("-2071830186"));
    // And with it blamed, something other than a string, or a method changed under it, still does what it should.
    CHECK_EQ(run("function f(o, a) { return ((a * 2147483647) + o.m(1)) | 0; }"
                 "String.prototype.m = function (x) { return x + 1; };"
                 "var y; for (var i = 0; i < 2000; i++) y = f('s', i);"
                 "var z = f({ m: function () { return 5; } }, 1); String.prototype.m = function () { return 9; };"
                 "y + ',' + z + ',' + f('s', 1)"),
             std::string("2147481651,-2147483644,-2147483640"));
}

TEST(mapsAndSetsCalledFromNativeCode)
{
    CHECK_EQ(run("function f(m, k, v) { m.set(k, v); return m.get(k) + ':' + m.has(k) + ':' + m.has('nope') + ':' + m.get('nope'); }"
                 "var m = new Map(), y; for (var i = 0; i < 3000; i++) y = f(m, 'k' + (i & 7), i);"
                 "y + ',' + m.size + ',' + f(m, 0, 'z') + ',' + m.get(-0) + ',' + f(m, NaN, 1) + ',' + f(m, {}, 2) + ',' + m.size"),
             std::string("2999:true:false:undefined,8,z:true:false:undefined,z,1:true:false:undefined,2:true:false:undefined,11"));
    // A key that compares by what it says, however it was made; and a chain of `set`, which answers with the map.
    CHECK_EQ(run("function f(m, a, b) { return m.set(a + b, 1).set(a + b, 2).get(a + b); }"
                 "var m = new Map(), y; for (var i = 0; i < 3000; i++) y = f(m, 'x', i & 1); y + ',' + m.size"),
             std::string("2,2"));
    CHECK_EQ(run("function f(s, k) { return s.add(k).has(k) && s.has(k); } var s = new Set(), y; for (var i = 0; i < 3000; i++) y = f(s, i & 3);"
                 "y + ',' + s.size + ',' + s.has(4) + ',' + Array.from(s).join()"),
             std::string("true,4,false,0,1,2,3"));
    // Anything else that has these methods; the wrong kind of table; methods replaced.
    CHECK_EQ(run("function f(m, k) { return m.get(k); } for (var i = 0; i < 3000; i++) f(new Map(), i);"
                 "var r = f({ get: function (k) { return k + 1; } }, 1); try { f(Object.create(Map.prototype), 1); } catch (e) { r += ',' + e.name; }"
                 "try { Map.prototype.get.call(new Set(), 1); } catch (e) { r += ',' + e.name; }"
                 "Map.prototype.get = function () { return 'mine'; }; r + ',' + f(new Map(), 1)"),
             std::string("2,TypeError,TypeError,mine"));
    // What the table holds lives as long as it does, and comes back with a count of its own.
    CHECK_EQ(run("function f(m, i) { m.set(i & 15, { n: i }); return m.get(i & 15); } var m = new Map(), y; for (var i = 0; i < 5000; i++) y = f(m, i);"
                 "y.n + m.get(0).n"),
             std::string("9991"));
}

TEST(arrayCallbacksGoAsFarAsTheArrayReachedAtTheStart)
{
    CHECK_EQ(run("var big = []; for (var i = 0; i < 20; i++) big.push(i);"
                 "big.filter(function (x, i, arr) { arr[i + 1] = 'z'; return true; }).join('') + ',' + big.length"),
             std::string("0zzzzzzzzzzzzzzzzzzz,21"));
    CHECK_EQ(run("[1, 2, 3, 4, 5].map(function (x, i, arr) { if (i == 1) arr.pop(); return x * 2 + arr.length; }).join()"),
             std::string("7,8,10,12,"));
    CHECK_EQ(run("var q = [1, 2, 3, 4]; var seen = [];"
                 "String(q.find(function (x, i, arr) { if (i == 0) arr.length = 2; seen.push(String(x)); return false; })) + ',' + seen.join(':') +"
                 "',' + [1, 2, 3].map(function (x, i, arr) { arr.length = 1; return x; }).length"),
             std::string("undefined,1:2:undefined:undefined,3"));
    CHECK_EQ(run("[3, 'x', {}, null, 0, NaN, '', []].filter(function (x) { return x; }).length + ',' +"
                 "[1, 2, 3].reduce(function (p, x, i, arr) { return p + x * i + arr.length; }, 10)"),
             std::string("4,27"));
}

TEST(newOfAConstructorThatOnlyForwardsItsArguments)
{
    // Not small enough to go in place, so called; its object is made before it is.
    CHECK_EQ(run("function V() { this.init.apply(this, arguments); } V.prototype.init = function (x, y) { this.x = x; this.y = y; };"
                 "function mk(i) { return new V(i, i + 1); } var s = 0; for (var i = 0; i < 3000; i++) { var v = mk(i); s += v.x + v.y; }"
                 "var before = mk(1); V.prototype = { init: function (x) { this.x = -x; }, tag: 'new' }; var after = mk(5);"
                 "s + ',' + (before instanceof V) + ',' + (after instanceof V) + ',' + after.x + ',' + after.tag + ',' + before.tag"),
             std::string("9000000,false,true,-5,new,undefined"));
    // A prototype that is not an object, a constructor that returns one of its own, and a function given a property.
    CHECK_EQ(run("function V() { this.a = 1; for (var i = 0; i < 2; i++) this.a += i; } function mk() { return new V(); }"
                 "for (var i = 0; i < 3000; i++) mk(); V.prototype = 5; var p = mk(); V.extra = 1; V.prototype = { k: 2 }; var q = mk();"
                 "(Object.getPrototypeOf(p) === Object.prototype) + ',' + q.k + ',' + q.a"),
             std::string("true,2,2"));
    CHECK_EQ(run("function V(o) { this.a = 1; for (var i = 0; i < 2; i++) this.a += i; if (o) return o; } function mk(o) { return new V(o); }"
                 "for (var i = 0; i < 3000; i++) mk(); var mine = { m: 1 }; (mk(mine) === mine) + ',' + mk(5).a"),
             std::string("true,2"));
}

TEST(whatWasLearnedAboutAPrototypeThatIsGoneIsForgotten)
{
    // Each call makes a constructor whose prototype is replaced, and the old one freed, while a read of `init` through
    // the code they share remembers where it was found.
    CHECK_EQ(run("function run() {"
                 " function N(a) { var r = this.init(a); if (r) return r; } N.prototype.init = function (x) { this.x = x; }; var s = '';"
                 " var m = function (i) { return new N(i); };"
                 " for (var i = 0; i < 300; i++) { if (i === 75) N.prototype = { tag: 'late', init: function (x) { this.x = 'L' + x; } };"
                 "  try { var o = m(i); s = String(o.x) + ':' + o.tag + ':' + (o instanceof N); } catch (e) { s = e.name; } }"
                 " return s; }"
                 "var r = []; for (var k = 0; k < 40; k++) r.push(run()); r[39] + ',' + r.length"),
             std::string("L299:late:true,40"));
}

TEST(capturedVariablesOfEveryKindMadeInNativeCode)
{
    // A captured variable lives in a box, made as the function starts or the loop goes round, whatever it holds.
    CHECK_EQ(run("function mk(v, w) { var u; var n = null; var o = { k: v }; var f = function () { return [String(v), String(w), String(u), String(n), o.k]; };"
                 " v = w; return f; }"
                 "var all = []; var kinds = [1.5, 'str', true, null, undefined, { x: 1 }, [2], -0];"
                 "for (var i = 0; i < 4000; i++) { var f = mk(kinds[i & 7], kinds[(i + 3) & 7]); if (i >= 3992) all.push(f().join(':')); }"
                 "all.join('|')"),
             std::string("null:null:undefined:null:1.5|undefined:undefined:undefined:null:str|"
                         "[object Object]:[object Object]:undefined:null:true|2:2:undefined:null:|0:0:undefined:null:|"
                         "1.5:1.5:undefined:null:[object Object]|str:str:undefined:null:2|true:true:undefined:null:0"));
    CHECK_EQ(run("function counters() { var fs = []; for (var i = 0; i < 3; i++) { let j = i; fs.push(function () { return j++; }); } return fs; }"
                 "var t = 0; for (var r = 0; r < 3000; r++) { var fs = counters(); t += fs[0]() + fs[1]() + fs[2]() + fs[2](); } t"),
             std::string("18000"));
}

TEST(aLoopThatKeepsFieldsInRegistersPutsThemBackOnEveryWayOut)
{
    // Leaving for the interpreter part way round: the counter overflows after the last pass has changed both fields.
    CHECK_EQ(run("function P() { this.a = 1; this.b = 2; }"
                 "function k(o, s, n) { for (var i = s; i <= n; i++) { o.a = o.b + 1; o.b = o.a + 1; } return o.a + ',' + o.b; }"
                 "var r; for (var m = 0; m < 500; m++) r = k(new P(), 0, 1);"
                 "r + '|' + k(new P(), 2147483643, 2147483647)"),
             std::string("5,6|11,12"));
    // A field that held a string is released the first time round, and the loop carries on with it in a register.
    CHECK_EQ(run("function Q() { this.a = 's'; this.b = 2; }"
                 "function k(o, n) { for (var i = 0; i < n; i++) { o.b = o.b + 1; o.a = o.b * 2; } return o.a + ',' + o.b; }"
                 "var u; for (var m = 0; m < 300; m++) u = k(new Q(), 50); u"),
             std::string("104,52"));
    // Leaving through a value that stops being a number.
    CHECK_EQ(run("function P() { this.a = 1; this.b = 2; }"
                 "function k(o, xs) { for (var i = 0; i < xs.length; i++) { o.a = o.b + xs[i]; o.b = o.a - 1; } return o.a + ',' + o.b; }"
                 "var r; for (var m = 0; m < 300; m++) r = k(new P(), [1, 2, 3, 4, 5, 6, 7, 8]);"
                 "r + '|' + k(new P(), [1, 2, 3, 'x'])"),
             std::string("31,30|5x,NaN"));
}

TEST(aCounterCapturedByAClosureCountsExactly)
{
    // Two closures of one function, inlined; then one of them reached through a function that returns a string.
    CHECK_EQ(run("function mk() { var c = 0; return function (d) { c += d; return c; }; }"
                 "function k(n, f, g) { var s = 0; for (var i = 0; i < n; i++) s = f(i & 1) + g(1); return s; }"
                 "var v; for (var j = 0; j < 50; j++) v = k(1000, mk(), mk());"
                 "var f = mk(), g = mk(); k(100, f, g);"
                 "v + '|' + k(10, function (d) { return f(d) + '!'; }, g)"),
             std::string("1500|55!110"));
}

TEST(whatALoopReadsThroughAGlobalIsCheckedBeforeItAndStillHolds)
{
    // An array in a global, read in a loop; then another array; then something that is not one.
    CHECK_EQ(run("var os = [{ x: 1 }, { y: 0, x: 2 }];"
                 "function k(n) { var s = 0; for (var i = 0; i < n; i++) s += os[i & 1].x; return s; }"
                 "var r = 0; for (var m = 0; m < 200; m++) r += k(100);"
                 "os = [{ x: 10 }, { x: 20 }]; r += k(10);"
                 "os = { length: 0 }; try { r += k(2); } catch (e) { r += 'E'; } r"),
             std::string("30150E"));
    // A method of a global object, replaced once the loop is compiled.
    CHECK_EQ(run("function h(n) { var s = 0; for (var i = 0; i < n; i++) s += Math.sqrt(i); return Math.round(s); }"
                 "var a = 0; for (var m = 0; m < 100; m++) a = h(100);"
                 "var keep = Math.sqrt; Math.sqrt = function (x) { return 1; }; var b = h(100); Math.sqrt = keep; a + '|' + b"),
             std::string("661|100"));
    // A constructor made in place, then a setter on its prototype for a field it adds.
    CHECK_EQ(run("function T(l, r) { this.l = l; this.r = r; }"
                 "function mk(d) { return d === 0 ? new T(null, null) : new T(mk(d - 1), mk(d - 1)); }"
                 "function chk(t) { return t.l === null ? 1 : 1 + chk(t.l) + chk(t.r); }"
                 "var c = 0; for (var m = 0; m < 50; m++) c += chk(mk(6));"
                 "Object.defineProperty(T.prototype, 'r', { set: function (v) { this.rr = v; }, get: function () { return this.rr; } });"
                 "c + '|' + Object.keys(new T(1, 2)).join()"),
             std::string("6350|l,rr"));
    // The same, where native code made every object of that prototype: it is a prototype all the same.
    CHECK_EQ(run("function T(l, r) { this.l = l; this.r = r; } function f() { return new T(1, 2); }"
                 "var c = 0; for (var m = 0; m < 500; m++) c += f().l;"
                 "Object.defineProperty(T.prototype, 'r', { set: function (v) { this.rr = v; }, get: function () { return this.rr; } });"
                 "c + '|' + Object.keys(f()).join()"),
             std::string("500|l,rr"));
}

TEST(aSortOfNumbersAsksTheComparatorWhatItWouldSay)
{
    // A difference either way needs no call; anything else is called, its answer made a number, its throw let through
    // with the array as it was. Several rounds, so that the comparators are compiled for the later ones.
    CHECK_EQ(run("var xs = [3, -0, 0, Infinity, -Infinity, 2, 1e300, -1e300, 5, 0.5, -2];"
                 "function show(a) { return a.map(function (x) { return Object.is(x, -0) ? '-0' : String(x); }).join(); }"
                 "var r = [];"
                 "for (var k = 0; k < 30; k++) {"
                 " r.push(show(xs.slice().sort(function (p, q) { return p - q; })));"
                 " r.push(show(xs.slice().sort(function (p, q) { return q - p; })));"
                 " r.push(show(xs.slice().sort(function (p, q) { return String(p - q); })));"
                 " var ys = xs.slice();"
                 " try { ys.sort(function (p, q) { if (p === 5 || q === 5) throw 'x'; return p - q + 0; }); } catch (e) { r.push(e + show(ys)); } }"
                 "r.slice(-4).join('|')"),
             std::string("-Infinity,-1e+300,-2,-0,0,0.5,2,3,5,1e+300,Infinity|Infinity,1e+300,5,3,2,0.5,-0,0,-2,-1e+300,-Infinity|"
                         "-Infinity,-1e+300,-2,-0,0,0.5,2,3,5,1e+300,Infinity|x3,-0,0,Infinity,-Infinity,2,1e+300,-1e+300,5,0.5,-2"));
}

TEST(whatEveryWayIntoAJoinKnowsOfATagStaysKnown)
{
    // Numbers, booleans, strings and objects from both arms of a choice, and from every return of an inlined function:
    // known to be what they are, and counted, or not, as such.
    CHECK_EQ(run("function f(i, x) { var d = (i & 1 ? -1 : 1) * x; return d; }"
                 "function g(i) { return (i & 4) != 0 || i == 3; }"
                 "function h(i) { return i & 1 ? 'a' + i : 'b'; }"
                 "function k(i) { return i & 1 ? { v: i } : { v: -i }; }"
                 "var s = 0, t = 0, u = '', w = 0;"
                 "for (var i = 0; i < 3000; i++) { s += f(i, 1.5); if (g(i)) t++; u = h(i); w += k(i).v; }"
                 "s + '|' + t + '|' + u + '|' + w"),
             std::string("0|1501|a2999|1500"));
}

TEST(callbacksOfArrayMethodsCalledFromNativeCode)
{
    // What `forEach`, `map`, `filter` and `reduce` do when the callback changes the array, drops what it was given, throws
    // or is no function: the same from the first round, interpreted, to the last, in native code.
    CHECK_EQ(run(
                 "function show(a){return JSON.stringify(a);}\n"
                 "function run(k){\n"
                 " var r=[];\n"
                 " // numbers, objects, strings, undefined\n"
                 " r.push(show([1,2,3].map(function(x,i,a){return x*2+i+a.length;})));\n"
                 " r.push(show([{v:1},{v:2}].map(function(o){return o.v;})));\n"
                 " r.push(show(['a','b'].map(function(s){return s+s;})));\n"
                 " r.push(show([1,undefined,3].map(function(x){return x===undefined?'u':x;})));\n"
                 " r.push(show([1,2,3,4].filter(function(x){return x&1;})));\n"
                 " r.push(show([{v:1},{v:0},{v:2}].filter(function(o){return o.v;}).map(function(o){return o.v;})));\n"
                 " r.push(show(['',\"x\",0,null,NaN,{},[]].filter(function(x){return x;})));\n"
                 " r.push(String([1,2,3].reduce(function(p,x){return p+x;},10)));\n"
                 " r.push(String([1,2,3].reduce(function(p,x,i,a){return p+'/'+x+i+a.length;},'s')));\n"
                 " r.push(show([{v:1},{v:2}].reduce(function(p,o){return {v:p.v+o.v};},{v:0})));\n"
                 " var seen=0; [5,6].forEach(function(x,i){seen+=x*i;}); r.push(String(seen));\n"
                 " var t={m:3}; r.push(show([1,2].map(function(x){return x*this.m;},t)));\n"
                 " var u=0; [1].forEach(function(){u=this.q;},{q:7}); r.push(String(u));\n"
                 " var w; [1].forEach(function(){'use strict';w=this;}); r.push(String(w));\n"
                 " // the callback changes the array\n"
                 " var a=[1,2,3,4]; var seen2=[]; a.forEach(function(x){seen2.push(x); if(x==1){a.pop();a.pop();}}); r.push(show(seen2)+show(a));\n"
                 " a=[1,2]; seen2=[]; a.forEach(function(x){seen2.push(x); if(a.length<5)a.push(x+10);}); r.push(show(seen2)+show(a));\n"
                 " a=[1,2,3]; r.push(String(a.map(function(x){a.length=1;return x;}).length));\n"
                 " a=[1,2,3]; r.push(show(a.filter(function(x){a[2]='s';return true;})));\n"
                 " a=[{v:1},{v:2}]; r.push(String(a.map(function(o,i){a[0]=null;a[1]=null;return o?o.v:'n';}).join()));\n"
                 " a=[1,2,3]; r.push(String(a.reduce(function(p,x){a.length=2;return p+x;},0)));\n"
                 " a=[[1],[2]]; r.push(String(a.reduce(function(p,x){a.pop();return p+x[0];},0)));\n"
                 " // thrown through\n"
                 " try { [1,2,3].map(function(x){if(x==2)throw 'e'+x;return x;}); } catch(e){ r.push(e); }\n"
                 " try { [{},{}].filter(function(o){throw o===null?'n':'f';}); } catch(e){ r.push(e); }\n"
                 " try { [1].reduce(function(p,x){throw 'r';},{}); } catch(e){ r.push(e); }\n"
                 " // not what was guessed\n"
                 " try { [1].map(3); } catch(e){ r.push(e.name); }\n"
                 " try { [1].forEach(undefined); } catch(e){ r.push(e.name); }\n"
                 " try { r.push(String(Array.prototype.map.call({length:2,0:'a',1:'b'},function(x){return x;}).length)); } catch(e){ r.push(e.name); }\n"
                 " r.push(String([3,4].map(Math.sqrt).length));\n"
                 " r.push(show([1,4].map(Number)));\n"
                 " // grown past a cell's room, and mixed kinds in the result\n"
                 " var big=[]; for(var i=0;i<40;i++) big.push(i);\n"
                 " r.push(String(big.map(function(x){return x&1?x:'s'+x;}).length));\n"
                 " r.push(String(big.filter(function(x){return x%3==0;}).reduce(function(p,x){return p+x;},0)));\n"
                 " return r.join('|');\n"
                 "}\n"
                 "var last=''; var bad=0;\n"
                 "for (var k=0;k<400;k++){ var now; try { now=run(k); } catch(e){ now='threw '+e; } if(k&&now!==last) bad++; last=now; }\n"
                 "bad + ' ' + last;\n"),
             std::string("0 [5,8,11]|[1,2]|[\"aa\",\"bb\"]|[1,\"u\",3]|[1,3]|[1,2]|[\"x\",{},[]]|16|s/103/213/323|{\"v\":3}|6|[3,6]|7|undefined|"
                         "[1,2][1,2]|[1,2][1,2,11,12]|3|[1,2,\"s\"]|1,n|3|1|e2|f|r|TypeError|TypeError|2|2|[1,4]|40|273"));
}

TEST(classesAsTheLanguageHasThem)
{
    CHECK_EQ(run("var log = [];"
                 "class A { #x = 1; y = 2; static s = 3; static #p = 4; #m() { return this.#x; } get #g() { return 10; } set #g(v) { this.#x = v; } static #sm() { return 5; }"
                 " static get P() { return A.#p + A.#sm(); } t() { this.#g = 7; return [this.#x, this.#m(), this.#g, #x in this, #x in {}].join(); }"
                 " ['comp' + 1] = 9; get ['acc']() { return 'A'; } static { log.push('block', this.s); } }"
                 "log.push(new A().t(), A.P, JSON.stringify(new A()), new A().acc, Object.keys(new A()).join());"
                 "try { A.prototype.t.call({}); } catch (e) { log.push(e.name); }"
                 "class B extends A { constructor() { try { this; } catch (e) { log.push(e.name); } super(); this.z = 1; log.push(new.target === B); } }"
                 "log.push(new B().z, new B().y);"
                 "class Arr extends Array { sum() { return this.reduce(function (a, b) { return a + b; }, 0); } }"
                 "var ar = new Arr(); ar.push(1, 2); log.push(ar.sum(), ar instanceof Arr, Array.isArray(ar), ar.length);"
                 "class E1 extends Error { constructor(m) { super(m); this.k = 1; } } var e1 = new E1('hi'); log.push(e1.message, e1 instanceof E1, e1 instanceof Error);"
                 "class C1 extends A { constructor() { var f = () => super(); f(); try { f(); } catch (e) { log.push(e.name); } } } log.push(new C1().y);"
                 "class D1 extends A { constructor() { return { o: 1 }; } } log.push(new D1().o);"
                 "class D2 extends A { constructor() { } } try { new D2(); } catch (e) { log.push(e.name); }"
                 "class F1 { a = this; b = () => this; static x = this; } var f1 = new F1(); log.push(f1.a === f1, f1.b() === f1, F1.x === F1);"
                 "function Old() { log.push(new.target === Old, new.target === undefined); } new Old(); Old();"
                 "var o = { get ['x' + 1]() { return 1; }, set ['x' + 1](v) { } }; log.push(o.x1);"
                 "log.join('|')"),
             std::string("block|3|7,7,10,true,false|9|{\"y\":2,\"comp1\":9}|A|y,comp1|TypeError|ReferenceError|true|ReferenceError|true|1|2|3|true|true|2|hi|true|true|"
                         "ReferenceError|2|1|ReferenceError|true|true|true|true|false|false|true|1"));
    CHECK(messageOf("class A { m() { return this.#nope; } }").find("#nope") != std::string::npos);
    CHECK(messageOf("class A { #x; #x; }").find("#x") != std::string::npos);
}

TEST(generatorsStopAndCarryOn)
{
    CHECK_EQ(run("var log = [];"
                 "function* g(a) { var x = yield a; try { var y = yield x + 1; return y * 2; } finally { log.push('fin'); } }"
                 "var i = g(1); log.push(JSON.stringify([i.next(), i.next(10), i.next(21), i.next()]));"
                 "var j = g(1); j.next(); j.next(5); log.push(JSON.stringify(j.return(9)));"
                 "var k = g(1); k.next(); k.next(5); try { k.throw('boom'); } catch (e) { log.push(e); }"
                 "function* d() { var s = yield* g(7); log.push('s' + s); yield* [1, 2]; return 'end'; }"
                 "log.push([...d()].join());"
                 "log.join('|')"),
             std::string("fin|[{\"value\":1,\"done\":false},{\"value\":11,\"done\":false},{\"value\":42,\"done\":true},{\"done\":true}]|"
                         "fin|{\"value\":9,\"done\":true}|fin|boom|fin|sNaN|7,NaN,1,2"));
    // A `for-of` closes its iterator on the way out however it leaves, and not when it runs out.
    CHECK_EQ(run("var log = [];"
                 "function* it(n) { try { yield 1; yield 2; } finally { log.push(n); } }"
                 "for (var v of it('break')) break;"
                 "(function () { for (var v of it('return')) return v; })();"
                 "try { for (var v of it('throw')) throw 'x'; } catch (e) { log.push(e); }"
                 "outer: for (var a of [1]) { for (var v of it('outer')) continue outer; }"
                 "for (var v of it('out')) ;"
                 "var plain = 0; function sum(a) { var s = 0; for (var v of a) s += v; return s; }"
                 "for (var n = 0; n < 2000; n++) plain = sum([1, 2, 3]);"
                 "log.join() + '|' + sum(it('notArray')) + '|' + log.length"),
             std::string("break,return,throw,x,outer,out|3|7"));
    CHECK_EQ(run("function* g() {} var e = ''; try { new g(); } catch (x) { e = x.name; }"
                 "Object.prototype.toString.call(g()) + e + (Object.getPrototypeOf(g()) === g.prototype)"),
             std::string("[object Generator]TypeErrortrue"));
}

TEST(asyncFunctionsWaitAndComeBack)
{
    // What the jobs do is seen from a global, read once the host has run them.
    script::Context ctx;
    ctx.eval("var log = [];"
             "async function af(x) { var a = await x; var b = await new Promise(function (r) { r(a + 1); });"
             " try { await Promise.reject('rj'); } catch (e) { b += e; } return b; }"
             "af(1).then(function (v) { log.push('af' + v); });"
             "async function bad() { throw 'no'; } bad().catch(function (e) { log.push(e); });"
             "async function* ag() { var s = yield 1; log.push('sent' + s); return 4; }"
             "var it = ag(); it.next().then(function (r) { log.push(r.value); return it.next('S'); })"
             " .then(function (r) { log.push(r.value + '' + r.done); });"
             "(async () => { for await (var y of [Promise.resolve(5), 6]) log.push(y); })();"
             "log.push('sync');",
             "<t>.js", script::Language::JavaScript);
    ctx.runJobs();
    const std::string all = ctx.eval("log.slice().sort().join()", "<t>.js", script::Language::JavaScript).toString();
    CHECK_EQ(all, std::string("1,4true,5,6,af2rj,no,sentS,sync"));
}

TEST(aClassOverATypedArrayIsWalkedAsTheArrayUnlessItHasAnIterator)
{
    // Made hot first, then changed: the class, the kind's prototype and one array get an iterator of their own.
    js::Context ctx;
    ctx.eval("class B extends Uint8Array {}; class C extends B { get [Symbol.toStringTag]() { return 'C'; } };"
             "const sum = (a) => { let s = 0; for (const v of a) s += v; return s; };"
             "const all = (a) => [sum(a), Array.from(a).length, [...a].length].join();"
             "const b = new B([1, 2, 3]), c = new C([4, 5]), u = new Uint8Array([6]), own = new B([7, 8]); own.name = 'x'; var log = [];"
             "for (let i = 0; i < 20000; i++) if (all(b) !== '6,3,3' || all(c) !== '9,2,2' || all(u) !== '6,1,1' || all(own) !== '15,2,2') { log.push('hot ' + i); break; }");
    const auto next = [&](const char* change) { return ctx.eval(std::string(change) + "; [all(b), all(c), all(u), all(own)].join(' ')").toString(); };
    CHECK_EQ(next("0"), std::string("6,3,3 9,2,2 6,1,1 15,2,2"));
    CHECK_EQ(next("own[Symbol.iterator] = function* () { yield 100; }"), std::string("6,3,3 9,2,2 6,1,1 100,1,1"));
    CHECK_EQ(next("C.prototype[Symbol.iterator] = function* () { yield 50; yield 1; yield 1; }"), std::string("6,3,3 52,3,3 6,1,1 100,1,1"));
    CHECK_EQ(next("B.prototype[Symbol.iterator] = () => [9, 9][Symbol.iterator]()"), std::string("18,2,2 52,3,3 6,1,1 100,1,1"));
    CHECK_EQ(next("delete B.prototype[Symbol.iterator]"), std::string("6,3,3 52,3,3 6,1,1 100,1,1"));
    CHECK_EQ(next("Object.setPrototypeOf(b, { __proto__: Uint8Array.prototype, [Symbol.iterator]: C.prototype[Symbol.iterator] })"), std::string("52,3,3 52,3,3 6,1,1 100,1,1"));
    CHECK_EQ(next("{ const p = Object.getPrototypeOf([][Symbol.iterator]()), old = p.next; let n = 0; p.next = function () { const r = old.call(this); if (!r.done) r.value = 1; return r; }; }"), std::string("52,3,3 52,3,3 1,1,1 100,1,1"));
    CHECK_EQ(ctx.eval("log.join()").toString(), std::string(""));
}

TEST(aTypedArrayIsFilledBetweenPlaces)
{
    js::Context ctx;
    CHECK_EQ(ctx.eval("const fill = (a, ...r) => a.fill(...r); const at = (a, v, f, t) => a.fill(v, f, t), from = (a, v, f) => a.fill(v, f); let bad = 0;"
                      "for (let i = 0; i < 9000; i++) for (const T of [Uint8Array, Int16Array, Uint32Array, Uint8ClampedArray]) {"
                      " const f = i % 7 - (i % 11 === 0 ? 5 : 0), t = i % 9 - (i % 13 === 0 ? 4 : 0), n = 5 + i % 3, v = i * 37 - 900, plain = new Array(n).fill(0).fill(v, f, t), rest = new Array(n).fill(0).fill(v, f);"
                      " if (String(at(new T(n), v, f, t)) !== String(new T(plain)) || String(from(new T(n), v, f)) !== String(new T(rest)) || String(fill(new T(n), v, f, t)) !== String(new T(plain))) bad++; }"
                      "bad + ' ' + at(new Uint8Array(4), 1, 1.9, undefined) + ' ' + at(new Uint8Array(4), 1, NaN, 2 ** 40) + ' ' + at(new Float64Array(3), 1, 1, 2) + ' ' + at(new Uint8Array(0), 1, 0, 9)").toString(),
             std::string("0 0,1,1,1 1,1,1,1 0,1,0 "));
}

TEST(theViewsOfABufferFollowItWhicheverDied)
{
    js::Context ctx;
    // Thousands of views die between the ones that stay: what stays has the size and the bytes that the buffer has.
    CHECK_EQ(ctx.eval("const b = new ArrayBuffer(64, { maxByteLength: 4096 }), other = new ArrayBuffer(32), keep = []; let sum = 0;"
                      "for (let i = 0; i < 60000; i++) { const v = new Uint8Array(b, i % 60, 2), w = i % 3 ? new Uint8Array(other) : new Uint16Array(b); sum += v.length + w.byteLength;"
                      " if (i % 9001 === 0) keep.push(v, w); }"
                      "b.resize(40); const small = keep.map((v) => v.length).join(); b.resize(4096); const large = keep.map((v) => v.length).join();"
                      "keep[0][0] = 7; const moved = b.transfer(), gone = keep.map((v) => v.byteLength + v.byteOffset).join();"
                      "[sum, small, large, new Uint8Array(moved)[0], gone].join('|')").toString(),
             std::string("2680000|2,20,2,32,2,32,2,20,2,32,2,32,2,20|2,2048,2,32,2,32,2,2048,2,32,2,32,2,2048|7|0,0,0,32,0,32,0,0,0,32,0,32,0,0"));
}

TEST(theGettersOfATypedArrayAreReadInOptimizedCode)
{
    js::Context ctx;
    CHECK_EQ(ctx.eval("class Sub extends Uint8Array {} const r = new ArrayBuffer(16, { maxByteLength: 32 }), f = new Float64Array(new ArrayBuffer(48), 8, 3), d = new Uint8Array(new ArrayBuffer(8), 3), e = new Uint8Array(new ArrayBuffer(8), 5, 0);"
                      "const of = (t) => t.byteLength * 100 + t.byteOffset; const whose = (t) => t.buffer; let bad = 0, fresh = 0;"
                      "for (let i = 0; i < 30000; i++) { if (of(f) !== 2408 || of(d) !== 503 || of(e) !== 5 || whose(f).byteLength !== 48) bad++; const s = new Sub(i % 5); if (whose(s) !== s.buffer || whose(s).byteLength !== i % 5) bad++; }"
                      "const t = new Uint8Array(r, 4), two = (t) => t.byteLength * 100 + t.byteOffset; for (let i = 0; i < 30000; i++) { if (i === 20000) r.resize(8); if (i === 25000) r.resize(2); if (two(t) !== (i < 20000 ? 1204 : i < 25000 ? 404 : 0)) bad++; }"
                      "for (let i = 0; i < 30000; i++) { if (i === 20000) structuredCloneLike(d.buffer); if (of(d) !== (i < 20000 ? 503 : 0)) bad++; } function structuredCloneLike(b) { b.transfer(); }"
                      "for (const x of [{}, new DataView(r), Uint8Array.prototype]) for (const g of [of, whose]) try { if (g(x) !== undefined) fresh++; } catch (e) { fresh += e instanceof TypeError ? 100 : 1000; }"
                      "[bad, fresh].join()").toString(),
             std::string("0,203"));
}

TEST(anEvalOrAScriptThatComesAgainIsAsNew)
{
    js::Context::Options options;
    options.runtimeCode = true;  // (`eval`)
    js::Context ctx(options);
    ctx.eval("globalThis.out = []; const again = (n, f) => { for (let i = 0; i < n; i++) out.push(f(i)); };");
    ctx.eval("again(5, () => (0, eval)('1 + 1')); again(4, () => (0, eval)('var made = (globalThis.made || 0) + 1; made'));"
             "again(4, () => (0, eval)('let own = 0; own++; (() => ++own)')()); again(3, () => (0, eval)('({})') === (0, eval)('({})'));"
             "again(3, () => { try { (0, eval)('let y = 1; throw new Error(y)'); } catch (e) { return e.message + /<eval>:1:22/.test(e.stack); } });"
             "again(3, () => { try { (0, eval)('1 +'); } catch (e) { return e.name; } }); again(3, (i) => { globalThis.v = i; return (0, eval)('v * 2'); });"
             "again(3, () => { const a = (0, eval)('(t => t`x`)'), b = (0, eval)('(t => t`x`)'); return a((s) => s) === b((s) => s); }); again(3, () => (0, eval)('/a/g').lastIndex++);"
             "again(3, () => (0, eval)('function fresh() {} fresh') === (0, eval)('function fresh() {} fresh'));");
    CHECK_EQ(ctx.eval("out.splice(0).join()").toString(),
             std::string("2,2,2,2,2,1,2,3,4,2,2,2,2,false,false,false,1true,1true,1true,SyntaxError,SyntaxError,SyntaxError,0,2,4,false,false,false,0,0,0,false,false,false"));
    // A direct eval sees the variables of the call it is in, and what it declares goes with that call.
    CHECK_EQ(ctx.eval("const at = (a, text) => { let b = a * 2; return (() => eval(text))(); }; function args(p) { eval('p = 7; var q = p + 1'); return [arguments[0], q].join('/'); }"
                      "class Base { who() { return 'base'; } } class Sub extends Base { who() { return eval('super.who() + this.n'); } constructor(n) { super(); this.n = n; } }"
                      "function count(n) { return n ? eval('var d = n; count(n - 1) + d') : 0; } const strict = (function () { 'use strict'; return () => { eval('var hidden = 1'); return typeof hidden; }; })();"
                      "again(4, (i) => at(i, 'b + a')); again(3, (i) => at(i, 'b - a')); again(3, args); again(3, (i) => new Sub(i).who()); again(3, () => count(4)); again(3, strict);"
                      "again(3, (i) => { const f = eval('() => i++'); f(); return f() + i; }); again(3, () => { try { return at(1, 'c'); } catch (e) { return e.name; } });"
                      "again(3, (i) => { let s = 0; for (const w of [1, 2, 3]) s += eval('w * i'); return s; }); again(3, () => eval('var z = 5; delete z') + typeof z); again(3, () => eval('eval(\"1 + 2\")'));"
                      "again(3, () => eval('(s => s`x`)')((s) => s) === eval('(s => s`x`)')((s) => s)); out.splice(0).join()").toString(),
             std::string("0,3,6,9,0,1,2,7/8,7/8,7/8,base0,base1,base2,10,10,10,undefined,undefined,undefined,3,5,7,ReferenceError,ReferenceError,ReferenceError,0,6,12,trueundefined,trueundefined,trueundefined,3,3,3,false,false,false"));
    ctx.eval("again(40000, (i) => (0, eval)('var s = 0; for (let k = 0; k < 5; k++) s += k; s')); out = [out.length, new Set(out).size, out[39999]];");
    CHECK_EQ(ctx.eval("out.join()").toString(), std::string("40000,1,10"));
}

TEST(theMethodsOfTypedArraysThatCallBackAreLoops)
{
    // Each of them hot, in calls of their own and in place, over kinds of numbers and of BigInts, and over a Buffer-like class.
    js::Context ctx;
    CHECK_EQ(ctx.eval(R"JS(
        class Sub extends Uint8Array {}
        const kinds = [new Uint8Array([3, 1, 200, 7, 0, 9, 8, 5, 2]), new Float64Array([1.5, -0, 2, 3, 4, 5, 6, 7, 8]), new BigInt64Array([1n, -2n, 3n, 4n, 5n, 6n, 7n, 8n, 9n]), new Sub([1, 2, 3, 4, 5, 6, 7, 8, 9])];
        const all = (a) => {
            let n = 0;
            a.forEach((v, i, o) => { n += Number(v) * i + (o === a ? 1 : 0); });
            const m = a.map((v, i) => typeof v === 'bigint' ? v * 2n : v * 100 + i), f = a.filter((v, i) => v > 2 && i !== 3);
            return [n, m.constructor.name, m.join(' '), f.constructor.name, f.join(' '), a.some((v) => v > 8), a.every((v) => v >= 0), a.find((v) => v > 4), a.findIndex((v) => v > 4), a.findLast((v) => v < 5), a.findLastIndex((v) => v < 5),
                    a.reduce((x, y) => x + y), a.reduce((x, y) => x + String(y), ''), a.reduceRight((x, y) => x + '' + y), a.reduceRight((x, y, i) => x + i, ''), a.map(function () { return this.k; }, { k: typeof a[0] === 'bigint' ? 4n : 4 }).join('')].join();
        };
        const first = kinds.map(all); let bad = 0;
        for (let i = 0; i < 3000; i++) kinds.forEach((a, k) => { if (all(a) !== first[k]) bad++; });
        const errors = [];
        for (const f of [() => kinds[0].map(5), () => new Uint8Array(0).reduce((a, b) => a), () => Uint8Array.prototype.forEach.call([1], () => {}), () => kinds[2].map(() => 1), () => kinds[0].map(() => { throw new RangeError('mine'); })])
            try { f(); errors.push('none'); } catch (e) { errors.push(e.name); }
        // The buffer goes shorter under the walk: the rest is undefined.
        const under = []; for (const m of ['map', 'filter', 'reduce', 'findLast']) { const r = new ArrayBuffer(12, { maxByteLength: 12 }), a = new Uint8Array(r).fill(1); let k = 0; const seen = []; a[m]((x, y) => { const v = m === 'reduce' ? y : x; if (k++ === 4) r.resize(6); seen.push(v); return m === 'filter'; }, 0); under.push(seen.map(v => v === undefined ? '-' : v).join('')); }
        // The species changes once the loops are made.
        class Other extends Uint8Array {} Object.defineProperty(Uint8Array, Symbol.species, { value: Other });
        errors.push(kinds[0].map((v) => v).constructor.name, kinds[0].filter((v) => v).constructor.name);
        [bad, first.join('|'), errors, under].join('\n')
    )JS").toString(),
             std::string("0\n575,Uint8Array,44 101 34 191 4 137 38 251 208,Uint8Array,3 200 9 8 5,true,true,200,2,2,8,235,31200709852,25890720013,876543210,444444444"
                         "|212,Float64Array,150 1 202 303 404 505 606 707 808,Float64Array,4 5 6 7 8,false,true,5,5,4,4,36.5,1.502345678,876543201.5,876543210,444444444|245,BigInt64Array,2 -4 6 8 10 12 14 16 18,BigInt64Array,3 5 6 7 8 9,true,false,5,4,4,3,41,1-23456789,9876543-21,876543210,444444444"
                         "|249,Sub,100 201 46 147 248 93 194 39 140,Sub,3 5 6 7 8 9,true,true,5,4,4,3,45,123456789,987654321,876543210,444444444\nTypeError,TypeError,TypeError,TypeError,RangeError,Other,Other\n111111------,111111------,111111------,11111-111111"));
    CHECK_EQ(ctx.eval("const u = Uint8Array.from({ length: 300 }, (_, i) => i * 7), g = Float32Array.of(1.5, NaN, -0, 1e10), h = new Uint32Array([1, 4294967295]);"
                      "[[...u].length, [...u][299], [0, ...g, ...h].join(), Array.from(h).join(), u.slice().reverse()[0], g.toReversed().join(), u.toHex().slice(-6), u.slice().sort().join('').length, h.join('--'), g.join(), u.indexOf(7), u.lastIndexOf(7), u.includes(1.5), g.includes(NaN), g.indexOf(NaN), g.indexOf(0),"
                      "h.indexOf(-1), h.with(-1, 5).join(), u.at(-1), Int8Array.from([5, -3, 127, -128]).sort().join(), new Int8Array(100).map((_, i) => 50 - i).sort().subarray(0, 3).join()].join(' ')").toString(),
             std::string("300 45 0,1.5,NaN,0,10000000000,1,4294967295 1,4294967295 45 10000000000,0,NaN,1.5 1f262d 765 1--4294967295 1.5,NaN,0,10000000000 1 257 false true -1 2 -1 1,5 45 -128,-3,5,127 -49,-48,-47"));
}

TEST(typedArraysThatGoShorterUnderACallback)
{
    // What `filter` keeps past the end is undefined: NaN, 0, or no BigInt, which is told after all calls. The species is that of the end.
    js::Context ctx;
    CHECK_EQ(ctx.eval(R"JS(
        const one = (T, v, cut, way) => {
            const b = new ArrayBuffer(32, { maxByteLength: 64 }), t = new T(b).fill(v); let calls = 0;
            const f = (x, k) => { calls++; if (k === 1) cut(b, t); return true; };
            try { return '0:' + (way ? t.filter(f, 1) : t.filter(f)).join(' ') + ':' + calls; } catch (e) { return e.name + calls; }
        };
        const small = (b) => b.resize(8), gone = (b) => b.transfer();
        const kinds = () => [0, 1].map((way) => [one(Float64Array, 1.5, small, way), one(Int32Array, 7, small, way), one(BigInt64Array, 3n, small, way), one(Float32Array, 2, gone, way), one(BigUint64Array, 3n, gone, way)].join()).join('|');
        const first = kinds(); let bad = 0;
        for (let i = 0; i < 4000; i++) bad += kinds() !== first;
        class Mine extends Uint8Array {}
        const other = (n) => { const t = new Uint8Array([1, 2, 3]); return t.filter((v) => { t.constructor = Mine; return v <= n; }); };
        const names = []; for (let i = 0; i < 3000; i++) names.push(other(3).constructor.name + other(2).constructor.name);
        let w = 0;
        for (let i = 0; i < 4000; i++) w += new Float64Array([0, 1, 2]).with(-0.5, 123)[0] + new Uint8Array([5, 6]).with(-0, 7)[0] + new Int8Array([5, 6]).at(-0.9);
        [bad, first, [...new Set(names)], w].join('\n')
    )JS").toString(),
             std::string("0\n0:1.5 1.5 NaN NaN:4,0:7 7 0 0 0 0 0 0:8,TypeError4,0:2 2 NaN NaN NaN NaN NaN NaN:8,TypeError4|0:1.5 1.5 NaN NaN:4,0:7 7 0 0 0 0 0 0:8,TypeError4,0:2 2 NaN NaN NaN NaN NaN NaN:8,TypeError4\nMineMine\n540000"));
}

TEST(breakAndContinueInAFinallyThatAJumpRuns)
{
    // The `finally` runs where the jump is: its own `break` leaves the loop around the try statement, not one within it.
    js::Context ctx;
    CHECK_EQ(ctx.eval(R"JS(
        function a() { let n = 0; for (let i = 0; i < 3; i++) { try { for (;;) { return 1; } } finally { n++; continue; } } return n; }
        function b() { let n = 0; for (let i = 0; i < 3; i++) { try { for (let k = 0; k < 2; k++) { return 1; } } finally { n++; break; } } return n; }
        function c() { let n = 0; o: for (let i = 0; i < 3; i++) { try { switch (1) { case 1: continue o; } } finally { n++; if (n === 2) break; } } return n; }
        function d() { let n = 0; L: { for (let i = 0; i < 3; i++) { try { for (;;) { break L; } } finally { n++; continue; } } } return n; }
        // One with labels and loops of its own moves the list of what a jump can leave, while the jump is made.
        function e(m) { let n = 0; for (let i = 0; i < 3; i++) { try { break; } finally { A: { B: { C: for (const x of [1, 2]) { D: for (;;) { n += x; if (m) break B; break; } } } } } } return n; }
        function f(m) { let n = 0; for (let i = 0; i < 3; i++) { try { if (m) continue; n += 10; } finally { for (;;) { L: { for (const x of [1, 2]) { if (x === 2) break L; n++; } } break; } } } return n; }
        [a(), b(), c(), d(), e(0), e(1), f(0), f(1)].join();
    )JS").toString(),
             std::string("3,1,2,3,3,1,33,3"));
}

TEST(aParameterReadInItsOwnDefaultBehindAFunction)
{
    js::Context ctx;
    CHECK_EQ(ctx.eval(R"JS(
        const says = (f) => { try { return f(1); } catch (e) { return e.message; } }, id = (x) => x;
        const f = (p, q = (function () { return 5; })(q)) => q, g = (p, q = id((x) => x) && r, r = 1) => q, h = (p, q = (() => p)() + p) => q;
        // Within one pattern, by a function called there, and by one called later.
        const k = ({ a = b, b } = {}) => a, m = ({ a = (() => b)(), b } = {}) => a, n = (...[a = b, b]) => a, o = ({ b, [b]: a = b, c = () => d, d = 4 }) => b + a + c();
        // By a function called in a default: what comes later, and what is its own.
        const u = (p = (() => q)(), q) => p, v = (p, q = (() => q)()) => q, w = (p = () => q, q = 5, r = (() => q)()) => p() + q + r, x = (p, q = (() => { q = 1; })()) => q;
        [says(f), says(g), says(h), says(k), says(m), n(1), says(() => n()), o({ b: 'b' })].join() + [says(() => u(undefined, 2)), u(1, 2), says(v), v(1, 4), w(), w(undefined, 7, 1), says(x)];
    )JS").toString(),
             std::string("Cannot access 'q' before initialization,Cannot access 'r' before initialization,2,Cannot access 'b' before initialization,"
                         "Cannot access 'b' before initialization,1,Cannot access 'b' before initialization,bb4"
                         "Cannot access 'q' before initialization,1,Cannot access 'q' before initialization,4,15,15,Cannot access 'q' before initialization"));
}

TEST(expressionsInATemplateAreJavaScript)
{
    // No type arguments, and no type of an arrow function.
    js::Context ctx;
    CHECK_EQ(ctx.eval(R"JS(
        const f = (x) => 5, a = 7, b = 2, c = 0;
        `${1 < f(/\d+/)} ${c ? (a) : /[']\d/} ${a < b > (c)} ${a < b}`;
    )JS").toString(),
             std::string("true /[']\\d/ false false"));
}

TEST(privateMembersOfClassesThatOthersExtend)
{
    // The objects of each class have shapes of their own at the place that adds the member; a second time it is an error.
    js::Context ctx;
    CHECK_EQ(ctx.eval(R"JS(
        const out = [];
        class Base { constructor(o) { return o; } }
        class Marks extends Base { #m() { return this.v; } #x = 1; static has(o) { return (#m in o) + '' + (#x in o); } static ask(o) { return o.#m() + o.#x; } }
        class Plain { #lists = null; #ask() { return this.v; } v = 7; ask() { return this.#ask(); } }
        const kinds = Array.from({ length: 6 }, (_, i) => i % 2 ? class extends Plain { #own = i; #more() { return this.#own; } get all() { return this.ask() * 10 + this.#more(); } } : class extends Plain { w = i; get all() { return this.ask() * 10 + this.w; } });
        let sum = 0, twice = 0, wrong = 0;
        for (let i = 0; i < 6000; i++) {
            sum += new kinds[i % 6]().all;
            const o = i % 3 === 0 ? { v: i } : i % 3 === 1 ? { a: 1, v: i } : Object.create({ v: i });
            new Marks(o);
            if (Marks.ask(o) !== i + 1 || Marks.has(o) !== 'truetrue') wrong++;
            try { new Marks(o); } catch (e) { twice += e instanceof TypeError; }
        }
        out.push(sum, wrong, twice);
        for (const o of [new Proxy({ v: 3 }, {}), Marks.prototype, Object.fromEntries(Array.from({ length: 2000 }, (_, i) => ['k' + i, i])), [1], function () {}]) { new Marks(o); try { new Marks(o); out.push('no'); } catch (e) { out.push(e.name); } out.push(Marks.has(o)); }
        for (const o of [Object.preventExtensions({ v: 1 }), Object.freeze({ a: 1, v: 1 })]) try { new Marks(o); out.push(Marks.has(o)); } catch (e) { out.push(e.name, Marks.has(o)); }
        out.join();
    )JS").toString(),
             std::string("435000,0,6000,TypeError,truetrue,TypeError,truetrue,TypeError,truetrue,TypeError,truetrue,TypeError,truetrue,TypeError,falsefalse,TypeError,falsefalse"));
}

TEST(codeMadeForAsWasPrototypesSeesTheirChange)
{
    // Each in a context of its own: a function made hot, then a change of a prototype, then the answer.
    const auto after = [](const char* f, const char* change) {
        js::Context ctx;
        ctx.eval("class K extends Uint8Array {} const k = new K(5), u = new Uint8Array(new ArrayBuffer(16), 4, 4), a = [1, 2, 3], m = new Map([[1, 2]]), TA = Object.getPrototypeOf(Uint8Array.prototype); let closed = 0;"
                 "const Arrays = Object.getPrototypeOf([].values()), Maps = Object.getPrototypeOf(m.keys()), All = Object.getPrototypeOf(Arrays);"
                 "const get = (o, k) => Object.defineProperty(o, k, { get: () => 77 }), nine = function () { return { done: this.was, value: this.was = 9 }; }, own = function* () { yield 9; }; class Other extends Array {}"
                 "const walk = (it) => { let s = 0; for (const v of it) s = s * 10 + v; return s; }, pairs = (it) => { let s = 0; for (const [i, v] of it) s = s * 100 + i * 10 + v; return s; };");
        ctx.eval((std::string("const f = () => ") + f + "; for (let i = 0; i < 20000; i++) f(); " + change).c_str());
        return ctx.eval("f() + ' ' + closed").toString();
    };
    for (const char* read : {"u.byteLength", "u.byteOffset", "u.length", "u.buffer"}) {
        const std::string change = std::string(", '") + (read + 2) + "')";
        CHECK_EQ(after(read, ("get(TA" + change).c_str()), std::string("77 0"));
        CHECK_EQ(after(read, ("get(Uint8Array.prototype" + change).c_str()), std::string("77 0"));
    }
    CHECK_EQ(after("k.byteLength", "get(K.prototype, 'byteLength')"), std::string("77 0"));
    CHECK_EQ(after("walk(k)", "K.prototype[Symbol.iterator] = own"), std::string("9 0"));
    CHECK_EQ(after("walk(u)", "TA[Symbol.iterator] = own"), std::string("9 0"));
    for (const char* walk : {"walk(a.keys())", "walk(a.values())", "walk(u.values())"}) {
        CHECK_EQ(after(walk, "Arrays.next = nine"), std::string("9 0"));
        CHECK_EQ(after(walk, "All[Symbol.iterator] = own"), std::string("9 0"));
    }
    CHECK_EQ(after("walk(m.keys())", "Maps.next = nine"), std::string("9 0"));
    CHECK_EQ(after("walk(m.values())", "All[Symbol.iterator] = own"), std::string("9 0"));
    CHECK_EQ(after("pairs(a.entries())", "a.__proto__.entries = function* () { yield [1, 2]; }"), std::string("12 0"));
    CHECK_EQ(after("pairs(a.entries())", "a.__proto__[Symbol.iterator] = function* () { yield 1; yield 2; }"), std::string("121212 0"));
    CHECK_EQ(after("a.map((x) => x) instanceof Other", "Object.defineProperty(Array, Symbol.species, { value: Other })"), std::string("true 0"));
    // (The pattern reads two of what iterates and closes it.)
    CHECK_EQ(after("pairs(u.entries())", "All.return = () => { closed++; return {}; }"), std::string("102030 4"));
}

TEST(theIteratorsOfArraysStepInOptimizedCode)
{
    js::Context ctx;
    // Keys, values and entries of arrays, typed arrays, tables and strings, by iterators that the loop is given.
    CHECK_EQ(ctx.eval("const sum = (it) => { let s = 0; for (const v of it) s = s * 31 + v | 0; return s; }, pairs = (it) => { let s = 0; for (const [k, v] of it) s = s * 31 + k * 7 + Number(v) | 0; return s; };"
                      "const text = (it) => { let s = ''; for (const v of it) s += v; return s; }, whole = (it) => { let s = 0; for (const e of it) s += e.length * 10 + e[0]; return s; };"
                      "const a = [5, 6, 7, 8], u = new Uint8Array([1, 2, 3]), f = new Float64Array([1.5, 2.5]), b = new BigInt64Array([4n, 5n]), m = new Map([[1, 2], [3, 4]]), holes = [1, , 3]; let bad = 0, first;"
                      "for (let i = 0; i < 20000; i++) { const got = [sum(a.keys()), sum(a.values()), sum(u.keys()), sum(u.values()), sum(f.values()), sum(m.keys()), sum(m.values()), pairs(a.entries()), pairs(u.entries()), pairs(f.entries()),"
                      "pairs(b.entries()), pairs(m.entries()), text('a\\u{1f600}b'[Symbol.iterator]()), whole(a.entries()), whole(u.entries()), sum([].values()), sum(holes.keys()), text(holes.values())].join(); if (first === undefined) first = got; if (got !== first) bad++; }"
                      "[bad, first].join('|')").toString(),
             std::string("0|1026,154946,33,1026,33,34,66,162128,1257,40,136,304,a\xF0\x9F\x98\x80" "b,86,63,0,33,1undefined3"));
    // A loop left in the middle goes on where it was; a length that changes, a buffer that goes, a `next` of the program's own.
    CHECK_EQ(ctx.eval("const some = (it, n) => { let s = 0; for (const v of it) { s += v; if (--n === 0) break; } return s; }; for (let i = 0; i < 20000; i++) some(u.values(), 2);"
                      "const it = [1, 2, 3, 4, 5].values(), out = [some(it, 2), some(it, 1), some(it, 9), some(it, 9)]; const grows = [1, 2]; let c = 0; for (const v of grows.values()) { if (c++ < 5) grows.push(v); } out.push(c);"
                      "const r = new ArrayBuffer(8, { maxByteLength: 16 }), w = new Uint8Array(r); w.fill(1); const walk = (n, how) => { let s = 0, k = 0; for (const [i, v] of w.entries()) { s += v * 10 + i; if (k++ === n) how(); } return s; };"
                      "for (let i = 0; i < 20000; i++) walk(-1); out.push(walk(3, () => r.resize(6)), walk(3, () => r.resize(16)), walk(-1)); try { walk(3, () => r.transfer()); } catch (e) { out.push(e.name); }"
                      "const own = u.values(); own.next = () => ({ done: true }); out.push(sum(own)); const proto = Object.getPrototypeOf([].values()), was = proto.next; proto.next = function () { const r = was.call(this); if (!r.done) r.value = 9; return r; };"
                      "out.push(sum(u.values()), sum(a.keys())); proto.next = was; out.push(sum(u.values())); out.join()").toString(),
             std::string("3,3,9,0,7,75,180,180,TypeError,0,8937,277056,1026"));
}

TEST(aDateTextNamesItsZone)
{
    js::Context ctx;
    CHECK_EQ(ctx.eval("['GMT', 'EST', 'edt', 'CST', 'CDT', 'MST', 'MDT', 'PST', 'PDT', 'XST', 'ESTX']"
                      ".map((zone) => (Date.parse('Wed, 21 Oct 2015 07:28:00 ' + zone) - Date.UTC(2015, 9, 21, 7, 28)) / 36e5).join()").toString(),
             std::string("0,5,4,6,5,7,6,8,7,NaN,NaN"));
}

TEST(aTemplateOfOnePieceIsItsText)
{
    js::Context ctx;
    CHECK_EQ(ctx.eval("const one = (x) => `${x}`, first = (x, y) => `${x}-${y}`, two = (x, y) => `${x}${y}`, last = (x) => `a${x}`; let bad = 0;"
                      "const o = { toString: () => 'O', valueOf: () => 7 }, all = [1, -5, 1.5, NaN, 1e21, 2 ** 31, 'x', '', 'a long text of more than a few characters', o, null, undefined, true, 12n, [1, 2]];"
                      "for (let i = 0; i < 40000; i++) { const x = i < 20000 ? 't' + i % 3 : all[i % all.length], y = i < 30000 ? 'u' : all[i % 7], s = String(x);"
                      " if (one(x) !== s || typeof one(x) !== 'string' || first(x, y) !== s + '-' + String(y) || two(x, y) !== s.concat(String(y)) || last(x) !== 'a'.concat(s)) bad++; }"
                      "let log = ''; const say = (n) => ({ toString() { log += n; return n; } }); `${say('1')}${(log += '(', say('2'))}${say('3')}`;"
                      "let threw = 0; for (const f of [() => `${Symbol('x')}`, () => `a${Symbol('x')}`]) try { f(); } catch (e) { threw += e instanceof TypeError; }"
                      "const many = `${1}${2}${3}${4}${5}${6}${7}${8}${9}${10}${11}${12}${13}${14}${15}${16}${17}${18}x${19}`;"
                      "[bad, log, threw, many, ``, `${''}`, `${'q'}` + `${`${5}`}`].join('|')").toString(),
             std::string("0|1(23|2|123456789101112131415161718x19|||q5"));
}

TEST(theLastPlaceOfAStringIsFoundWhereverItIs)
{
    js::Context ctx;
    CHECK_EQ(ctx.eval("const plain = (s, w, at) => { for (let i = Math.min(at, s.length - w.length); i >= 0; i--) if (s.slice(i, i + w.length) === w) return i; return -1; };"
                      "let bad = 0, r = 1; const rnd = (n) => (r = Math.imul(r, 48271) >>> 0) % n;"
                      "for (let i = 0; i < 20000; i++) { let s = '', w = ''; for (let n = rnd(40); n > 0; n--) s += 'ab\\u4e2d'[rnd(3)]; for (let n = rnd(5); n > 0; n--) w += 'ab\\u4e2d'[rnd(3)];"
                      " const at = rnd(45); if (s.lastIndexOf(w) !== plain(s, w, s.length) || s.lastIndexOf(w, at) !== plain(s, w, at)) bad++; }"
                      "[bad, 'abc'.lastIndexOf(''), 'abc'.lastIndexOf('', 1), ''.lastIndexOf(''), ''.lastIndexOf('a'), 'abcabcabcabc'.lastIndexOf('abc', -3), 'xbcabcabcabc'.lastIndexOf('abc', -3)].join()").toString(),
             std::string("0,3,1,0,-1,0,-1"));
}

TEST(anISODateIsParsedToTheMillisecondOrNotAtAll)
{
    js::Context ctx;
    CHECK_EQ(ctx.eval("['2024-02-29T12:34:56.789Z', '2023-02-29T00:00:00Z', '2000-02-29', '1900-02-29', '2024-12-31T23:59:59.999+14:30', '-000001-01-01T00:00:00Z', '-000000-01-01T00:00:00Z', '+275760-09-13T00:00:00.000Z', '+275760-09-13T00:00:00.001Z',"
                      " '-271821-04-20T00:00:00Z', '-271821-04-19T23:59:59.999Z', '0001-01-01T00:00:00Z', '1969-12-31T23:59:59.999Z', '2024-04-31T00:00:00Z', '2024-01-01T24:00:00Z', '2024-01-01T24:00:01Z', '2024-01-01T00:00:00.1234Z', '2024-01'].map(Date.parse).join()").toString(),
             std::string("1709210096789,NaN,951782400000,NaN,1735637399999,-62198755200000,NaN,8640000000000000,NaN,-8640000000000000,NaN,-62135596800000,-1,NaN,1704153600000,NaN,1704067200123,1704067200000"));
}

TEST(aBigIntOfOneDigitIsTheNearestNumber)
{
    js::Context ctx;
    CHECK_EQ(ctx.eval("[0n, 1n, -1n, 2n ** 53n + 1n, -(2n ** 53n) - 1n, 2n ** 53n + 3n, 2n ** 64n - 1n, 2n ** 64n - 1025n, 2n ** 63n + 1024n, 2n ** 64n, 2n ** 64n + 4097n, 12345678901234567890n].map(Number).join()").toString(),
             std::string("0,1,-1,9007199254740992,-9007199254740992,9007199254740996,18446744073709552000,18446744073709550000,9223372036854776000,18446744073709552000,18446744073709556000,12345678901234567000"));
}

TEST(theOrderOfACollatorIsThatOfItsLanguageForAnyTwoValues)
{
    js::Context ctx;
    if (ctx.eval("typeof Intl").toString() != "object")
        return;
    CHECK_EQ(ctx.eval("const c = new Intl.Collator().compare, words = ['a', 'B', 'b', 'A', '', 'a b', 'ab', 'a-b', '\\u00e4', 'z', '10', '9', '_', 'e\\u0301', '\\u00e9'];"
                      "let bad = 0; for (const x of words) for (const y of words) if (Math.sign(c(x, y)) !== Math.sign(x.localeCompare(y)) || Math.sign(c(x, y)) !== -Math.sign(c(y, x))) bad++;"
                      "[bad, c(1, '1'), c(undefined, 'undefined'), c({ toString() { return 'q'; } }, 'q'), Math.sign(c(10, 9)), words.sort(c).join('|')].join()").toString(),
             ctx.eval("[0, 0, 0, 0, -1, ['a', 'B', 'b', 'A', '', 'a b', 'ab', 'a-b', '\\u00e4', 'z', '10', '9', '_', 'e\\u0301', '\\u00e9'].sort((x, y) => x.localeCompare(y)).join('|')].join()").toString());
}

TEST(aForAwaitWaitsForTheReturnOfItsIterator)
{
    // What `return` gives is waited for where a jump, an exception or the end of a generator leaves the loop; an exception keeps its own error.
    js::Context ctx;
    ctx.eval("var log = [];"
             "const later = (v, no) => new Promise((ok, fail) => { let p = Promise.resolve(); for (let i = 0; i < 5; i++) p = p.then(() => {}); p.then(() => { log.push('settled'); no ? fail(v) : ok(v); }); });"
             "const given = [() => later({}), () => later('no', true), () => { throw 'thrown'; }, () => later(5), undefined];"
             "const over = (r) => ({ [Symbol.asyncIterator]() { return this; }, next() { return Promise.resolve({ value: 1, done: false }); }, return: r });"
             "async function leaves(r) { for await (const v of over(r)) break; return 'end'; }"
             "async function returns(r) { for await (const v of over(r)) return 'value'; }"
             "async function throws(r) { for await (const v of over(r)) throw 'own'; }"
             "async function outer(r) { a: for (const w of [1, 2]) { try { for await (const v of over(r)) continue a; } finally { log.push('finally' + w); } } return 'end'; }"
             "async function* made(r) { for await (const v of over(r)) yield v; }"
             "async function stops(r) { const g = made(r); await g.next(); return (await g.return('stop')).value; }"
             "async function sync() { const it = { [Symbol.iterator]() { return this; }, next: () => ({ value: 1, done: false }), return: () => ({ value: later(1), done: true }) }; for await (const v of it) break; return 'end'; }"
             "var out = []; (async () => { for (const f of [leaves, returns, throws, outer, stops]) for (const r of given) {"
             " try { log.push(f.name + ' ' + await f(r)); } catch (e) { log.push(f.name + ' threw ' + (e.message ?? e)); } out.push(log.join()); log = []; }"
             " out.push(await sync() + log); })();");
    ctx.runJobs();
    const std::string object = "iterator.return() did not return an object";
    CHECK_EQ(ctx.eval("out.join('; ')").toString(),
             "settled,leaves end; settled,leaves threw no; leaves threw thrown; settled,leaves threw " + object + "; leaves end; "
             "settled,returns value; settled,returns threw no; returns threw thrown; settled,returns threw " + object + "; returns value; "
             "settled,throws threw own; settled,throws threw own; throws threw own; settled,throws threw own; throws threw own; "
             "settled,finally1,settled,finally2,outer end; settled,finally1,outer threw no; finally1,outer threw thrown; settled,finally1,outer threw " + object + "; finally1,finally2,outer end; "
             "settled,stops stop; settled,stops threw no; stops threw thrown; settled,stops threw " + object + "; stops stop; endsettled");
}

TEST(regularExpressionsMatchAsTheLanguageSaysTheyDo)
{
    js::Context ctx;
    const auto text = [&](const char* source) { return ctx.eval(source, "<test>").toString(); };
    CHECK_EQ(text("String(/a(b+)c/.exec('xabbbc'))"), std::string("abbbc,bbb"));
    CHECK_EQ(text("String(/(z)((a+)?(b+)?(c))*/.exec('zaacbbbcac'))"), std::string("zaacbbbcac,z,ac,a,,c"));
    CHECK_EQ(text("/(?<y>\\d{4})-(?<m>\\d\\d)/.exec('on 2026-11').groups.m"), std::string("11"));
    CHECK_EQ(text("/(?<=\\$)\\d+/.exec('cost $42')[0]"), std::string("42"));
    CHECK_EQ(text("String(/(?=(a+))a*b\\1/.exec('baaabac'))"), std::string("aba,a"));
    CHECK_EQ(text("'aBc'.replace(/b/i, '[$&]')"), std::string("a[B]c"));
    CHECK_EQ(text("'a1b22'.replace(/\\d+/g, m => m.length)"), std::string("a1b2"));
    CHECK_EQ(text("'a-b_c'.split(/[-_]/).join('+')"), std::string("a+b+c"));
    CHECK_EQ(text("'abc'.split(/(?:)/).length + ''"), std::string("3"));
    CHECK_EQ(text("[...'a1b2'.matchAll(/\\d/g)].map(m => m.index).join()"), std::string("1,3"));
    CHECK_EQ(text("/^.$/u.test('\\u{1F600}') + ',' + /^.$/.test('\\u{1F600}')"), std::string("true,false"));
#if SCRIPT_UNICODE_PROPERTIES
    CHECK_EQ(text("/[\\p{L}--[a-z]]/v.test('a') + ',' + /[\\p{L}&&[a-z]]/v.test('a')"), std::string("false,true"));
#endif
    CHECK_EQ(text("/(?i:a)b/.test('Ab') + ',' + /(?i:a)b/.test('AB')"), std::string("true,false"));
    CHECK_EQ(text("var r = /a/g; r.exec('aa'); r.lastIndex + ',' + r.flags + ',' + r"), std::string("1,g,/a/g"));
    CHECK_EQ(text("var x = 4, g = 2; String(x / 2 / g) + (x /g/ 1)"), std::string("12"));
    CHECK_EQ(text("var hit = 0; if (x) /re/.test('re') && hit++; {}/re/.test('re') && hit++; hit + ''"), std::string("2"));
}

TEST(aBackslashBeforeACharacterBeyondAsciiOrALineSeparator)
{
    script::Context::Options options;
    options.runtimeCode = true;
    script::Context ctx(options);
    const auto text = [&](const char* source) { return ctx.eval(source, "<test>.js", script::Language::JavaScript).toString(); };
    // A backslash before a character of more than one byte gives that character.
    CHECK_EQ(text("'\\Я\\é'.length + ',' + ('\\Я' === '\\u042f') + ',' + `\\Я`.length"), std::string("2,true,1"));
    // U+2028 and U+2029 after a backslash continue the line in a string and in a template, and end a regular
    // expression literal.
    CHECK_EQ(text("'a\\\xe2\x80\xa8" "b\\\xe2\x80\xa9" "c' + \"\\\xe2\x80\xa8\".length + `x\\\xe2\x80\xa9y` + String.raw`\\\xe2\x80\xa8`.length"),
             std::string("abc0xy2"));
    CHECK_EQ(text("['/\\\\\\u2028/', '/a\\\\\\u2029/', '/[\\\\\\u2028]/'].map(t => { try { eval(t); return 'ok'; } catch (e) { return e.name; } }).join()"),
             std::string("SyntaxError,SyntaxError,SyntaxError"));
}

TEST(regularExpressionsTheProgramHasInterferedWithDoWhatItAsks)
{
    js::Context ctx;
    CHECK_EQ(ctx.eval("var r = /a/g; r.exec = function () { return null; }; 'aaa'.replace(r, 'b')", "<test>").toString(), std::string("aaa"));
    CHECK_EQ(ctx.eval("class Upper extends RegExp { exec(s) { var m = super.exec(s); if (m) m[0] = m[0].toUpperCase(); return m; } }"
                      "'xay'.match(new Upper('a'))[0]", "<test>").toString(), std::string("A"));
    CHECK_EQ(ctx.eval("var o = /a/; Object.defineProperty(o, 'lastIndex', { writable: false }); var threw = false;"
                      "try { 'a'.match(/a/g); /a/g.exec('a'); var f = /a/g; Object.freeze(f); f.exec('a'); } catch (e) { threw = e instanceof TypeError; } threw + ''", "<test>").toString(), std::string("true"));
    CHECK_EQ(ctx.eval("var saved = RegExp.prototype.exec; var calls = 0;"
                      "RegExp.prototype.exec = function (s) { calls++; return saved.call(this, s); };"
                      "/a/.test('a'); 'a'.replace(/a/, 'b'); 'a'.split(/a/); RegExp.prototype.exec = saved; String(calls > 2)", "<test>").toString(), std::string("true"));
    CHECK_EQ(ctx.eval("try { new RegExp('('); } catch (e) { e.name }", "<test>").toString(), std::string("SyntaxError"));
}

TEST(typedArraysAreViewsOfOneBuffer)
{
    js::Context ctx;
    const auto text = [&](const char* source) { return ctx.eval(source, "<test>").toString(); };
    CHECK_EQ(text("var b = new ArrayBuffer(8); var i = new Int32Array(b); i[1] = -1; var u = new Uint8Array(b, 4, 2); u[0] + ',' + u.length + ',' + new DataView(b).getInt32(4, true)"), std::string("255,2,-1"));
    CHECK_EQ(text("String(new Uint8ClampedArray([300, -1, 1.5, 2.5]))"), std::string("255,0,2,2"));
    CHECK_EQ(text("var f = new Float64Array(2); f[5] = 1; f[1] = 0.5; [f[5], f.join('|'), 5 in f].join()"), std::string(",0|0.5,false"));
    CHECK_EQ(text("var r = new ArrayBuffer(4, { maxByteLength: 16 }); var t = new Uint8Array(r); r.resize(8); var n = r.transfer(); [t.length, r.detached, n.byteLength].join()"), std::string("0,true,8"));
    CHECK_EQ(text("String(new BigInt64Array([1n, -2n])) + new Uint8Array([72, 105]).toHex()"), std::string("1,-24869"));
    // Native code reads and writes each kind, and finds a buffer that shrank or went away.
    CHECK_EQ(text("function rd(x, i) { return x[i]; } function wr(x, i, v) { x[i] = v; }"
                  "var kinds = [Int8Array, Uint8Array, Int16Array, Uint16Array, Int32Array, Uint32Array, Float32Array, Float64Array];"
                  "var out = []; for (var k of kinds) { var a = new k(4); for (var r = 0; r < 3000; r++) { wr(a, r & 3, r - 1500.5); rd(a, r & 3); } out.push(rd(a, 3)); } out.join()"),
             std::string("-38,218,1498,1498,1498,1498,1498.5,1498.5"));
    CHECK_EQ(text("var rb = new ArrayBuffer(16, { maxByteLength: 32 }); var iv = new Int32Array(rb); iv[3] = 9;"
                  "for (var r = 0; r < 3000; r++) rd(iv, 3); rb.resize(4); String(rd(iv, 3)) + iv.length"), std::string("undefined1"));
    CHECK_EQ(text("function sum(x) { var s = 0; for (var k = 0; k < x.length; k++) s += x[k]; return s; }"
                  "var big = new Float64Array(100).fill(2); for (var q = 0; q < 3000; q++) sum(big); sum(big) + ',' + sum([4, 5])"), std::string("200,9"));
}

TEST(bigIntsAreIntegersOfAnySize)
{
    js::Context ctx;
    const auto text = [&](const char* source) { return ctx.eval(source, "<test>").toString(); };
    CHECK_EQ(text("String(2n ** 64n)"), std::string("18446744073709551616"));
    CHECK_EQ(text("[-7n / 2n, -7n % 2n, (-5n) >> 1n, ~5n, 5n & -2n, BigInt.asIntN(8, 255n)].join()"), std::string("-3,-1,-3,-6,4,-1"));
    CHECK_EQ(text("[1n == 1, 2n > 1, '3' == 3n, typeof 1n].join()"), std::string("true,true,true,bigint"));
    CHECK_EQ(text("var e; try { 1n + 1; } catch (x) { e = x.name; } e"), std::string("TypeError"));
    CHECK_EQ(text("function m(a, b) { return a * b; } for (var i = 0; i < 20000; i++) m(i, 2); String(m(3n, 4n))"), std::string("12"));
}

TEST(evalIsOffUnlessTheHostTurnsItOn)
{
    js::Context off;
    CHECK_EQ(off.eval("var name; try { eval('1'); } catch (e) { name = e.name; } name", "<test>").toString(), std::string("EvalError"));
    CHECK_EQ(off.eval("var name2; try { new Function('return 1'); } catch (e) { name2 = e.name; } name2", "<test>").toString(), std::string("EvalError"));

    script::Context::Options options;
    options.runtimeCode = true;
    script::Context on(options);
    const auto text = [&](const char* source) { return on.eval(source, "<test>.js", script::Language::JavaScript).toString(); };
    CHECK_EQ(text("function f(a) { var b = 10; return eval('a + b'); } String(f(5))"), std::string("15"));
    CHECK_EQ(text("function g() { var x = 1; eval('x = 42'); return x; } String(g())"), std::string("42"));
    CHECK_EQ(text("function h() { var x = 3; return function () { return eval('x * 2'); }; } String(h()())"), std::string("6"));
    CHECK_EQ(text("function t() { return eval('this.k + arguments.length'); } t.call({ k: 'k' }, 1, 2)"), std::string("k2"));
    CHECK_EQ(text("var indirect = eval; function l() { var q = 1; try { return indirect('q'); } catch (e) { return e.name; } } l()"), std::string("ReferenceError"));
    CHECK_EQ(text("String(new Function('a', 'b', 'return a * b')(6, 7))"), std::string("42"));
    CHECK_EQ(text("var n; try { eval('1 +'); } catch (e) { n = e.name; } n"), std::string("SyntaxError"));
}

TEST(aProxyAnswersThroughItsHandler)
{
    js::Context ctx;
    const auto text = [&](const char* source) { return ctx.eval(source, "<test>").toString(); };
    CHECK_EQ(text("var p = new Proxy({ a: 1 }, { get(t, k) { return k in t ? t[k] : 42; }, set(t, k, v) { t[k] = v * 2; return true; } }); p.b = 5; [p.a, p.x, p.b].join()"), std::string("1,42,10"));
    CHECK_EQ(text("var f = new Proxy(function (a, b) { return a + b; }, { apply(t, self, args) { return t(...args) * 10; } }); typeof f + f(1, 2)"), std::string("function30"));
    CHECK_EQ(text("var r = Proxy.revocable({}, {}); r.revoke(); var n; try { r.proxy.x; } catch (e) { n = e.name; } n"), std::string("TypeError"));
    CHECK_EQ(text("var fixed = {}; Object.defineProperty(fixed, 'k', { value: 1 }); var m; try { new Proxy(fixed, { get() { return 2; } }).k; } catch (e) { m = e.name; } m"), std::string("TypeError"));
    CHECK_EQ(text("Object.keys(new Proxy({}, { ownKeys() { return ['x', 'y']; }, getOwnPropertyDescriptor() { return { value: 0, enumerable: true, configurable: true }; } })).join()"), std::string("x,y"));
    CHECK_EQ(text("var inherits = Object.create(new Proxy({}, { get(t, k) { return 'up ' + String(k); } })); inherits.here"), std::string("up here"));
}

TEST(arraysHaveHolesAndPropertiesAtIndices)
{
    js::Context ctx;
    const auto text = [&](const char* source) { return ctx.eval(source, "<test>").toString(); };
    CHECK_EQ(text("var a = [1, , 3]; [1 in a, a.indexOf(undefined), a.includes(undefined), Object.keys(a).join('')].join()"), std::string("false,-1,true,02"));
    CHECK_EQ(text("var c = []; c[5] = 1; var n = 0; c.forEach(() => n++); [4 in c, n, c.length].join()"), std::string("false,1,6"));
    CHECK_EQ(text("var u = [1, 2]; u[1] = undefined; String(1 in u)"), std::string("true"));
    CHECK_EQ(text("var g = [1, 2, 3]; Object.defineProperty(g, '1', { get() { return 'got'; } }); g[1] + g.length"), std::string("got3"));
    CHECK_EQ(text("String([3, , 1, undefined].sort().length)"), std::string("4"));
}

TEST(aFunctionsPrototypeIsMadeWhenFirstAskedFor)
{
    js::Context ctx;
    const auto text = [&](const char* source) { return ctx.eval(source, "<test>").toString(); };
    CHECK_EQ(text("function F(a) { this.a = a; } var f = new F(1); [f instanceof F, F.prototype.constructor === F, f.a].join()"), std::string("true,true,1"));
    CHECK_EQ(text("Object.getOwnPropertyNames(function g() {}).join()"), std::string("length,name,prototype"));
    CHECK_EQ(text("String((function () {}).hasOwnProperty('prototype'))"), std::string("true"));
    CHECK_EQ(text("Object.defineProperty(Function.prototype, 'prototype', { get() { return 100; }, configurable: true });"
                  "var p = (function () {}).prototype; delete Function.prototype.prototype; String(p !== 100)"), std::string("true"));
    CHECK_EQ(text("function H() {} H.prototype.m = function () { return 7; }; String(new H().m())"), std::string("7"));
}

TEST(aClosureThatCallsItselfKeepsNoCycle)
{
    js::Context ctx;
    ctx.eval("function run() { var out = 0; for (var i = 0; i < 3; i++) { var loop = function (n) { return n ? loop(n - 1) + 1 : i; }; out += loop(2); } return out; }"
             "for (var r = 0; r < 20000; r++) run();", "<test>");
    CHECK_EQ(ctx.eval("String(run())", "<test>").toString(), std::string("9"));
    // Kept past its loop, it is still itself.
    CHECK_EQ(ctx.eval("function keep() { var kept = []; for (var i = 0; i < 3; i++) { var q = function () { return q; }; kept.push(q); } return kept[0]() === kept[2]; } String(keep())", "<test>").toString(),
             std::string("true"));
}

TEST(aDelegateOfAnAsyncGeneratorThatThrowsIsTheGeneratorsToCatch)
{
    script::Context ctx;
    ctx.eval("var log = [];"
             "var it = { [Symbol.asyncIterator]() { return this; }, next() { return { get value() { throw 'vt'; }, done: false }; } };"
             "async function* g() { try { yield* it; } catch (e) { log.push('c' + e); yield 'after'; } }"
             "var i = g(); i.next().then(function (r) { log.push(r.value); return i.next(); }).then(function (r) { log.push(r.done); });"
             "async function* h() { yield* it; } h().next().catch(function (e) { log.push('rej' + e); });",
             "<t>.js", script::Language::JavaScript);
    ctx.runJobs();
    CHECK_EQ(ctx.eval("log.slice().sort().join()", "<t>.js", script::Language::JavaScript).toString(), std::string("after,cvt,rejvt,true"));
}

TEST(aConstructorKnownOnEveryWayIntoAJoinIsKnownAfterIt)
{
    CHECK_EQ(run("function P(a, d) { this.a = a; this.d = d; }"
                 "function build(n) { return n === 0 ? null : new P(n, n & 1 ? new P(-n, null) : build(n - 1)); }"
                 "function count(p) { var c = 0; while (p) { c += p.a; p = p.d; } return c; }"
                 "var t = 0; for (var i = 0; i < 3000; i++) t += count(build(i & 15));"
                 "var Q = P; P = function (a, d) { this.a = 2 * a; this.d = d; }; P.prototype = Q.prototype;"
                 "t + ',' + count(build(4)) + ',' + (build(3) instanceof Q)"),
             std::string("10484,8,true"));
}

TEST(callingThroughCallIsCalling)
{
    CHECK_EQ(run("function g(a, b) { return this.k + a * b; } function f(o, a) { return g.call(o, a, 2); }"
                 "var y; for (var i = 0; i < 3000; i++) y = f({ k: 1 }, i); y"),
             std::string("5999"));
    // No arguments, too few, too many, and `this` left to the callee to make sense of.
    CHECK_EQ(run("function g(a, b) { return String(this === globalThis) + a + b + arguments.length; }"
                 "function f(x) { return g.call(undefined, x) + g.call(null) + g.call(undefined, 1, 2, 3); }"
                 "var y; for (var i = 0; i < 3000; i++) y = f(i); y"),
             std::string("true2999undefined1trueundefinedundefined0true123"));
    CHECK_EQ(run("function g() { return this === globalThis; } function f(t) { return g.call(t); } var y; for (var i = 0; i < 3000; i++) y = f(null); y + ',' + f(undefined) + ',' + f({})"),
             std::string("true,true,false"));
    // Not a function, or a `call` that is not the built-in; and a built-in called through it.
    CHECK_EQ(run("function f(o) { return o.call(1, 2); } function g(a) { return a; } for (var i = 0; i < 3000; i++) f(g);"
                 "var r = f({ call: function (x, y) { return x + y; } }); try { f({ call: 5 }); } catch (e) { r += ':' + e.name; } r"),
             std::string("3:TypeError"));
    // A function called through `call` and put in place of it, then `call` itself replaced.
    CHECK_EQ(run("function run() { var v = function (a, b) { return String(a) + String(b) + arguments.length; };"
                 " var c = function () { return v.call(null, {}, 2.5); }; var y; for (var i = 0; i < 300; i++) y = c();"
                 " v.call = function () { return 'own'; }; return y + ',' + c(); }"
                 "var r; for (var i = 0; i < 40; i++) r = run(); r"),
             std::string("[object Object]2.52,own"));
    CHECK_EQ(run("function f(s) { return String.prototype.toUpperCase.call(s); } var y; for (var i = 0; i < 3000; i++) y = f('ab'); y"),
             std::string("AB"));
    CHECK_EQ(run("function g() { return arguments.length; } function f() { return g.call(this, arguments); } var y; for (var i = 0; i < 3000; i++) y = f(1, 2); y"),
             std::string("1"));
    CHECK_EQ(run("function g(a) { throw new Error(String(a)); } function f(a) { try { g.call(null, a); } catch (e) { return e.message; } } var y; for (var i = 0; i < 3000; i++) y = f(i); y"),
             std::string("2999"));
}

TEST(pushGrowingOrChangingAnArrayInPlace)
{
    CHECK_EQ(run("function f(a, v) { return a.push(v); } var s = 0;"
                 "for (var i = 0; i < 3000; i++) { var a = []; for (var j = 0; j < 20; j++) s += f(a, j & 1 ? j : 'x' + j); }"
                 "var b = [1, 2]; f(b, 3); f(b, 'four'); f(b, null); f(b, undefined); s + ',' + b.join() + ',' + b.length"),
             std::string("630000,1,2,3,four,,,6"));
    CHECK_EQ(run("function f(a, v) { return a.push(v); } for (var i = 0; i < 3000; i++) f([], {});"
                 "var r = ''; try { f(Object.freeze([]), 1); } catch (e) { r = e.name; } r"),
             std::string("TypeError"));
    // A value pushed by way of the path that grows the array, in each form the compiler may have it.
    CHECK_EQ(run("function f(a, x) { a.push(x * 2); a.push(7); a.push(x | 0); a.push(true); return a; }"
                 "var y; for (var i = 0; i < 3000; i++) y = f([], i); y.join() + ',' + f(new Array(), 1.5).join()"),
             std::string("5998,7,2999,true,3,7,1,true"));
    // What it holds keeps it alive; what it replaces in a full array does not go.
    CHECK_EQ(run("function f(a, v) { a.push(v); } var a = []; for (var i = 0; i < 5000; i++) f(a, { n: i }); a[4999].n + a[17].n"),
             std::string("5016"));
}

TEST(aStoreMayAddAPropertyToObjectsOfSeveralShapes)
{
    // Fields that arrive in either order, through one store each, and objects that have them already.
    CHECK_EQ(run("function N() {} N.prototype.l = null; N.prototype.r = null;"
                 "function setL(n, v) { n.l = v; } function setR(n, v) { n.r = v; }"
                 "var s = 0; for (var i = 0; i < 6000; i++) { var a = new N();"
                 " if (i & 1) { setL(a, 1); setR(a, 2); } else { setR(a, 3); setL(a, 4); }"
                 " if (i & 2) { setL(a, 5); setR(a, 6); }"
                 " s += a.l * 10 + a.r; if (Object.keys(a).length != 2) s = -1e9; }"
                 "s + ',' + Object.keys((function () { var b = new N(); setR(b, 1); setL(b, 1); return b; })()).join()"),
             std::string("250500,r,l"));
    // Something on the prototype chain that changes what a store does: what the site learnt no longer holds.
    CHECK_EQ(run("function N() {} function set(n, v) { n.x = v; return n; }"
                 "var seen = 0; var s = 0; for (var i = 0; i < 4000; i++) { var a = new N(); if (i & 1) a.y = 1; set(a, 2); s += a.x; }"
                 "Object.defineProperty(N.prototype, 'x', { set: function (v) { seen = v; }, get: function () { return 7; } });"
                 "var a = new N(); set(a, 9); var b = new N(); b.y = 1; set(b, 8);"
                 "s + ',' + seen + ',' + a.x + ',' + Object.keys(a).length + ',' + Object.keys(b).length"),
             std::string("8000,8,7,0,1"));
    // More shapes than a site keeps, and one of them frozen.
    CHECK_EQ(run("function set(n, v) { n.z = v; return n; }"
                 "var s = 0; for (var i = 0; i < 4000; i++) { var a = {}; a['p' + (i & 7)] = 1; set(a, i & 1); s += a.z; }"
                 "var f = Object.freeze({ a: 1 }); try { set(f, 1); } catch (e) {}"
                 "s + ',' + f.z"),
             std::string("2000,undefined"));
}

TEST(aProgramMayHaveAnyNumberOfWaysToGrowAnObject)
{
    // More classes with statics, and literals starting differently, than a shape's limit for names worked out at run time.
    std::string source = "var all = [], lits = [];";
    for (int i = 0; i < 200; ++i) {
        const std::string n = std::to_string(i);
        source += "function C" + n + "() {} C" + n + ".first" + n + " = " + n + "; C" + n + ".common = " + n + "; all.push(C" + n + ");";
        source += "lits.push({ a" + n + ": " + n + ", b: 1 });";
    }
    source += "function read(c) { return c.common; } function lit(o) { return o.b; }"
              "var s = 0; for (var r = 0; r < 200; r++) for (var i = 0; i < 200; i++) s += read(all[i]) + lit(lits[i]);"
              "s + ',' + C7.first7 + ',' + C199.first199 + ',' + lits[150].a150 + ',' + Object.keys(C3).join();";
    CHECK_EQ(run(source.c_str()), std::string("4020000,7,199,150,first3,common"));
    // Keys worked out at run time still make dictionaries that behave.
    CHECK_EQ(run("var ds = []; for (var i = 0; i < 500; i++) { var d = {}; d['k' + i] = i; d.common = 1; ds.push(d); }"
                 "var s = 0; for (var i = 0; i < 500; i++) { s += ds[i]['k' + i] + ds[i].common; delete ds[i].common; }"
                 "s + ',' + ds[9].common + ',' + Object.keys(ds[499]).join()"),
             std::string("125250,undefined,k499"));
}

TEST(aCheckWithAWayRoundItProvesNothingAfterwards)
{
    // Read as a string the long way, then read again: the second is not to take it for an array.
    CHECK_EQ(run("function h(n) { var t = '0123456789ABCDEF'; return t[n & 15] + t[n & 15]; }"
                 " var y; for (var c = 0; c < 4000; c++) y = h(c & 127); y"),
             std::string("FF"));
    CHECK_EQ(run("function h(n) { var t = '0123456789ABCDEF'; return '%' + t[(n >> 4) & 15] + t[n & 15]; }"
                 " var y; for (var c = 0; c < 4000; c++) y = h(c & 255); y"),
             std::string("%9F"));
    CHECK_EQ(run("function h(o, n) { return o[n] + ':' + o[n]; }"
                 " var y; for (var c = 0; c < 4000; c++) y = h(c & 1 ? 'ab' : {0: 'p', 1: 'q'}, c & 1); y"),
             std::string("b:b"));
    CHECK_EQ(run("function h(o, n) { o[n] = 1; o[n] = 2; return o[n]; }"
                 " var y; for (var c = 0; c < 4000; c++) y = h(c & 1 ? {} : [0, 0], c & 1); y"),
             std::string("2"));
    CHECK_EQ(run("function h(o, v) { o.push(v); o.push(v); return o.length; }"
                 " var y, s = { n: 0, push: function () { this.n++; }, length: 7 }; for (var c = 0; c < 4000; c++) y = h(c & 1 ? s : [], c); y"),
             std::string("7"));
}

TEST(aJumpOutOfASwitchLeavesNothingOfItBehind)
{
    // The value a `switch` tests, and what a `for-in` walks, stay on the stack while they run: a `break` or `continue` that
    // goes past them takes them off, in the interpreter and in native code alike.
    const char* program =
        "function f(n) { var out = [];"
        "  outer: for (var i = 0; i < n; i++) { for (var k in { a: 1, b: 2 }) { switch (i % 4) {"
        "    case 0: out.push('c' + k); continue outer;"
        "    case 1: out.push('b' + k); break outer;"
        "    case 2: try { switch (k) { case 'a': return out.join() + 'r'; } } finally { out.push('f'); } } } }"
        "  return out.join(); }"
        "function g(it) { for (var x of it) { switch (x) { case 2: for (var y of [7]) { switch (y) { case 7: return x * y; } } } } return -1; }"
        "var s = 0, t = 0; for (var j = 0; j < 3000; j++) { s += f(j % 3).length; t += g([1, 2, 3]); }"
        "[f(1), f(2), f(3), s, t].join(' ')";
    CHECK_EQ(run(program), std::string("ca ca,ba ca,ba 7000 42000"));
}

TEST(aLargeFunctionCompiledElsewhereGivesTheSameAnswers)
{
    // Long enough that its compile goes to the other thread, while the calls go on being interpreted.
    std::string body = "function big(n) { var s = n | 0;";
    for (int i = 0; i < 800; ++i)
        body += " s = (s * 31 + " + std::to_string(i) + " + (n & " + std::to_string(i & 15) + ")) | 0;";
    body += " return s; } var total = 0; function batch() { for (var i = 0; i < 500; i++) total = (total + big(i)) | 0; return total; }";
    script::Context::Options off;
    off.jit.mode = script::JitOptions::Mode::Off;
    js::Context interpreted(off);
    interpreted.eval(body.c_str(), "<test>");
    js::Context ctx;
    ctx.eval(body.c_str(), "<test>");
    bool same = true;
    for (int round = 0; round < 200 && same; ++round) {
        same = interpreted.eval("String(batch())", "<test>").toString() == ctx.eval("String(batch())", "<test>").toString();
        if (ctx.stats().methodsCompiled > 0 && round > 20)
            break;
    }
    CHECK(same);
    // A context can go while its compile is still under way.
    for (int i = 0; i < 4; ++i) {
        js::Context brief;
        brief.eval(body.c_str(), "<test>");
        brief.eval("batch()", "<test>");
    }
}

TEST(aFunctionInlinedByIdentityStaysThatFunction)
{
    // `init` is read through a prototype that goes away when `N.prototype` is replaced, and native code for `N` has a
    // copy of the first one in it. Another function made later must not come to be at its address and pass for it.
    const char* program =
        "var out = [];"
        "function run() { function N(a) { this.init(a); } N.prototype.init = function (x) { this.x = x; }; var o;"
        "  for (var v = 0; v < 300; v++) { if (v === 24) N.prototype = { init: function (x) { this.x = 'L' + x; } }; o = new N(v); }"
        "  out.push(o.x); }"
        "for (var i = 0; i < 40; i++) run(); out.every(function (x) { return x === 'L299'; }) ? 'same' : out.join()";
    for (std::uint32_t threshold : {2u, 50u}) {
        script::Context::Options options;
        options.jit.threshold = threshold;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("same"));
    }
}

TEST(aRegisteredSymbolOutlivesACollection)
{
    // The registry holds a count of its own: a collection that drops the registry's does not drop the program's.
    js::Context ctx;
    ctx.eval("const BRAND = Symbol.for('brand'); var tagged = {}; tagged[BRAND] = 1;", "<test>");
    ctx.collectGarbage();
    ctx.eval("for (var i = 0; i < 1000; i++) ({ junk: [i] });", "<test>");
    ctx.collectGarbage();
    CHECK_EQ(ctx.eval("String(tagged[BRAND] === 1 && BRAND === Symbol.for('brand') && Symbol.keyFor(BRAND) === 'brand')", "<test>").toString(),
             std::string("true"));
}

TEST(aSpreadInsideAClosureSeesTheVariablesAroundIt)
{
    // `{ ...o }` in an arrow: `o` and `this` are captured like any other mention.
    CHECK_EQ(run("class L { constructor(p) { this.r = 5; this.v = p.map(x => typeof x === 'object' ? { ...x, ...x.prep(this.r) } : x); } }"
                 " function f() { const o = { a: 1 }; return () => ({ ...o, b: 2 }); }"
                 " JSON.stringify([new L([{ prep: r => ({ r }) }, 3]).v, f()()])"),
             std::string("[[{\"r\":5},3],{\"a\":1,\"b\":2}]"));
}

TEST(aFunctionIsItsSourceText)
{
    CHECK_EQ(run("function add(a, b) { return a + b; } class K { m() { return 1; } } const o = { get p() { return 1; } };"
                 " [add, K, K.prototype.m, x => x * 2, Object.getOwnPropertyDescriptor(o, 'p').get, Math.max].map(String).join('|')"),
             std::string("function add(a, b) { return a + b; }|class K { m() { return 1; } }|m() { return 1; }|x => x * 2|get p() { return 1; }|"
                         "function max() { [native code] }"));
}

TEST(argumentsIsAnArgumentsObject)
{
    CHECK_EQ(run("function f() { return [Object.prototype.toString.call(arguments), Array.isArray(arguments), typeof arguments.push,"
                 " [...arguments].join(), JSON.stringify(arguments)].join(' '); } f(1, 2)"),
             std::string("[object Arguments] false undefined 1,2 {\"0\":1,\"1\":2}"));
}

TEST(weakCollectionsHoldWhatTheirKeysHold)
{
    js::Context ctx;
    CHECK_EQ(ctx.eval("var wm = new WeakMap(), ws = new WeakSet(), k = {}; wm.set(k, 1); ws.add(k);"
                      " [wm.get(k), wm.has({}), ws.has(k), wm.delete(k), wm.has(k), wm.getOrInsert(k, 7)].join()", "<test>").toString(),
             std::string("1,false,true,true,false,7"));
    // A value that refers back to its key goes with it.
    ctx.eval("for (var i = 0; i < 20000; i++) { var key = { i: i }; wm.set(key, { back: key, pad: [1, 2, 3] }); } key = null;", "<test>");
    ctx.collectGarbage();
    CHECK(ctx.stats().liveObjects < 5000);
}

TEST(aDateHasItsCalendar)
{
    CHECK_EQ(run("var d = new Date(Date.UTC(2024, 1, 29, 13, 5, 9, 7)); d.setUTCDate(d.getUTCDate() + 1);"
                 " [d.toISOString(), d.getUTCDay(), Date.parse('2020-01-01'), Date.UTC(2020, 0, 1), new Date(NaN) + '',"
                 " new Date(8.64e15 + 1).getTime(), d.toUTCString()].join('|')"),
             std::string("2024-03-01T13:05:09.007Z|5|1577836800000|1577836800000|Invalid Date|NaN|Fri, 01 Mar 2024 13:05:09 GMT"));
}

TEST(anIsoDateTakesAnOffsetWithOrWithoutItsColon)
{
    CHECK_EQ(run("['2026-12-17T10:30:00-08:00', '2026-12-17T10:30:00-0800', '2026-12-17T10:30:00.000+0530', '2026-12-17T10:30:00+05:3',"
                 " '2026-12-17T10:30:00+2400'].map(Date.parse).join()"),
             std::string("1797532200000,1797532200000,1797483600000,NaN,NaN"));
}

TEST(objectLiteralProtoSetsThePrototype)
{
    CHECK_EQ(run("var base = { hi() { return 'hi'; } }; var a = { __proto__: base, x: 1 }, c = { ['__proto__']: base };"
                 " [a.hi(), Object.keys(a).join(), Object.keys(c).join(), ({}).__proto__ === Object.prototype].join()"),
             std::string("hi,x,__proto__,true"));
}

TEST(superPropertiesCanBeAssigned)
{
    CHECK_EQ(run("var log = []; class B { set x(v) { log.push(v); this._x = v; } get x() { return this._x || 10; } }"
                 " class A extends B { m() { super.x = 1; super.x += 5; super['y'] = 2; return [this._x, this.y, log.join()].join(); } }"
                 " new A().m()"),
             std::string("6,2,1,6"));
}

TEST(aComputedKeyCacheStaysRight)
{
    // `o[k]` and `#x` learn one key and one shape; another key, another shape, a frozen object or one that has become a
    // prototype goes the long way, and the answers stay those of the language.
    CHECK_EQ(run("const s1 = Symbol('a'), s2 = Symbol('b');"
                 " function get(o, k) { return o[k]; } function put(o, k, v) { o[k] = v; return o[k]; }"
                 " const a = { [s1]: 1, [s2]: 2 }, b = { x: 0, [s1]: 3, [s2]: 4 }; let t = 0;"
                 " for (let i = 0; i < 3000; i++) t += get(a, s1) + get(i & 1 ? a : b, i & 2 ? s1 : s2) + put(a, s1, i) - i;"
                 " const f = Object.freeze({ [s1]: 5 }); for (let i = 0; i < 10; i++) put(f, s1, 9);"
                 " const p = { [s1]: 1 }; const child = Object.create(p); put(p, s1, 7);"
                 " [t, get(f, s1), child[s1]].join()"),
             std::string("5627252,5,7"));
    CHECK_EQ(run("class C { #x = 1; static has(o) { return #x in o; } get(o) { return o.#x; } set(o, v) { o.#x = v; } }"
                 " class D { #x = 2; get(o) { return o.#x; } } const c = new C(), d = new D(); let t = 0;"
                 " for (let i = 0; i < 3000; i++) { c.set(c, i); t += c.get(c) + d.get(d); }"
                 " let threw = false; try { c.get(d); } catch (e) { threw = e instanceof TypeError; } [t, threw, C.has(d)].join()"),
             std::string("4504500,true,false"));
}

TEST(anAnchoredPatternTriesOnlyTheStart)
{
    // `/^#/` on a long input that does not start with `#`: one try, not a scan of the input for a `#` further on, which
    // made a lexer that slices its input a token at a time quadratic. The answers are the same either way.
    CHECK_EQ(run("var s = 'x'.repeat(1000) + '#'; [/^#/.test(s), /^x+#/.test(s), /^#/m.test('a\\n#'), s.match(/^(x+)#/)[1].length,"
                 " /^a|^b/.test('cab')].join()"),
             std::string("false,true,true,1000,false"));
}

TEST(typeofAndStringEqualityAgreeEverywhere)
{
    // typeof gives shared strings and short constants are interned, so native code compares many strings by pointer;
    // strings made at run time, which are not interned, still compare by their text.
    CHECK_EQ(run("function kind(x) { return typeof x === 'number' ? 'n' : typeof x === 'string' ? 's' : typeof x == 'boolean' ? 'b' :"
                 " typeof x === 'undefined' ? 'u' : typeof x === 'function' ? 'f' : typeof x; }"
                 " function same(a, b) { return a === b; } let out = '', n = 0;"
                 " for (let i = 0; i < 3000; i++) { out = [1, 'a', true, undefined, kind, null, {}, 2n].map(kind).join('');"
                 " if (same('ab', 'a' + (i >= 0 ? 'b' : 'c')) && !same('ab', 'abc'.slice(0, 1)) && same(typeof i, 'num' + 'ber')) n++; }"
                 " out + ',' + n"),
             std::string("nsbufobjectobjectbigint,3000"));
}

TEST(nativeCodeCatchesWhatItsTryThrows)
{
    // A `try`/`catch` is native code: what a call or a `throw` in it raises lands in the `catch`, with the locals and
    // whatever a `switch` or a loop around it keeps on the stack as they were; what the `catch` itself throws goes on out.
    const char* program =
        "function parse(s) { try { return JSON.parse(s).v; } catch (e) { return 'bad:' + e.name; } }"
        "function nested(i) { let r = 0; try { try { if (i % 3 === 0) throw new Error('a' + i); r += 1; } catch (e) { r += 10;"
        "  if (i % 6 === 0) throw e; } r += 100; } catch (e2) { r += 1000 + e2.message.length; } return r; }"
        "function sw(k) { switch (k) { case 1: try { throw k; } catch (e) { return 'c' + e; } default: return 'd'; } }"
        "function keeps() { let a = 'x', b = [1]; try { a = a + 'y'; b.push(2); undefinedFn(); } catch (e) { return a + b.length + (e instanceof ReferenceError); } }"
        "function rethrows() { try { throw { w: null }; } catch ({ w: { x, y } }) {} }"
        "let out; for (let k = 0; k < 2000; k++) { let r; try { rethrows(); } catch (e) { r = e.name; }"
        "  out = [parse('{\"v\":1}'), parse('{'), nested(k), sw(1), sw(2), keeps(), r]; } out.join(' ')";
    for (const char* mode : {"tiered", "eager"}) {
        script::Context::Options options;
        if (std::string(mode) == "eager")
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("1 bad:SyntaxError 101 c1 d xy2true TypeError"));
    }
}

TEST(nativeCodeRunsFinallyEveryWayOut)
{
    // A `finally` is native code: entered from the end of its `try`, a `return`, `break` or `continue` through it, or an
    // exception, it ends going where that way was going; one entered by an exception raises it again.
    const char* program =
        "var log = [];"
        "function a(i) { try { if (i & 1) throw new Error('e'); return 'r' + i; } finally { log.push('f' + i); } }"
        "function b() { let s = 0; for (let k = 0; k < 4; k++) { try { if (k === 2) continue; if (k === 3) break; s += k; } finally { s += 10; } } return s; }"
        "function c(i) { try { try { throw i; } finally { log.push('in'); } } catch (e) { return 'caught' + e; } finally { log.push('out'); } }"
        "function d() { try { return 1; } finally { return 2; } }"
        "function g(i) { try { try { return 'x'; } finally { if (i % 2) throw new TypeError('t'); } } catch (z) { return z.name; } }"
        "let out; for (let k = 0; k < 2000; k++) { log = []; let ra; try { ra = a(k); } catch (err) { ra = err.message; }"
        "  out = [ra, b(), c(k), d(), g(k), log.join('.')]; } out.join(' ')";
    for (bool eager : {false, true}) {
        script::Context::Options options;
        if (eager)
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("e 41 caught1999 2 TypeError f1999.in.out"));
    }
}

TEST(nativeForOfClosesWhatItLeaves)
{
    // A for-of over anything is native code: a `break` or `return` out of it calls the iterator's return(), and an
    // exception closes it on the way out.
    const char* program =
        "var log = [];"
        "function* gen(n) { try { for (let i = 0; i < n; i++) yield i; } finally { log.push('c' + n); } }"
        "function sum(it) { let s = 0; for (const x of it) s += x; return s; }"
        "function firstOver(it, k) { for (const x of it) if (x > k) return x; return -1; }"
        "function brk(it) { let s = 0; for (const x of it) { if (x === 2) break; s += x; } return s; }"
        "function thr(it) { try { for (const x of it) { if (x === 1) throw new Error('boom'); } } catch (e) { return e.message; } }"
        "let out; for (let k = 0; k < 2000; k++) { log = []; out = [sum([1, 2, 3]), sum(new Set([4, 5])), sum(gen(4)), firstOver(gen(5), 1),"
        "  brk(gen(6)), thr(gen(7)), log.join(',')]; } out.join(' ')";
    for (bool eager : {false, true}) {
        script::Context::Options options;
        if (eager)
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("6 9 6 2 1 boom c4,c5,c6,c7"));
    }
}

TEST(classFieldsGoOnEveryShapeTheyMeet)
{
    // A base class's fields go on objects of each class derived from it, so their sites see several shapes; `new` of a
    // class with fields is made in place, its fields first. A class called without `new` still throws.
    const char* program =
        "class Vec { #x = 0; #y = 0; z = 1; constructor(x, y) { this.#x = x; this.#y = y; } get x() { return this.#x; }"
        "  add(v) { return new Vec(this.#x + v.#x, this.#y + v.#y); } }"
        "class Base { #pos = null; tag = 'b'; constructor(p) { this.#pos = p; } get pos() { return this.#pos; } }"
        "class A extends Base { #r = 0; constructor(p, r) { super(p); this.#r = r; } get r() { return this.#r; } }"
        "class B extends Base { n = null; constructor(p, n) { super(p); this.n = n; } }"
        "function bare() { try { return Vec(1, 2); } catch (e) { return e.name; } }"
        "let s = 0, v = new Vec(0, 0), last = '';"
        "for (let i = 0; i < 3000; i++) { v = v.add(new Vec(1, 2)); const a = new A(v, i); const b = new B(a, i);"
        "  s += a.r + b.pos.pos.x + b.n + v.z + (b.tag === 'b' ? 1 : 0); last = bare(); }"
        "[s, v.x, Object.keys(new B(1, 2)).join(), last].join(' ')";
    for (bool eager : {false, true}) {
        script::Context::Options options;
        if (eager)
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("13504500 3000 tag,n TypeError"));
    }
}

TEST(nativeCodeDoesBigIntArithmetic)
{
    // A function with bigint constants is compiled, and its operators go through the interpreter's own arithmetic; mixing
    // a bigint with a number, or `>>>` on one, is still a TypeError.
    const char* program =
        "function f(n) { let a = 1n, b = 0n; for (let i = 0; i < n; i++) { const t = a; a = a + b; b = t; a = a * 3n - 2n;"
        "  a = a % 1000000007n; b = -b; b = ~b; b++; } return [a, b, a === 1n, a < 5n, typeof a, 7n ** 3n, 100n >> 2n, 5n & 3n].join(); }"
        "function g(x) { return x - 1; }"
        "function h(x) { return x >>> 1n; }"
        "let r, s = 0, e1 = '', e2 = ''; for (let k = 0; k < 300; k++) { r = f(50); s += g(k); }"
        "try { g(10n); } catch (e) { e1 = e.name; } try { h(4n); } catch (e) { e2 = e.name; }"
        "[r, s, e1, e2].join(' ')";
    for (bool eager : {false, true}) {
        script::Context::Options options;
        if (eager)
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("392460006,800087529,false,false,bigint,343,25,1 44550 TypeError TypeError"));
    }
}

TEST(bigIntsOfManySizesAgreeWithTheirDigits)
{
    // The runtime's entries that compiled code calls for BigInts (src/vm/bigint_fast.cpp) and the arithmetic behind them:
    // every operator on random values, checked by remainders of the hexadecimal digits by small primes, or digit by digit.
    js::Context ctx;
    CHECK_EQ(ctx.eval(R"js(
let st=88172645;function r32(){st^=st<<13;st^=st>>>17;st^=st<<5;return st>>>0}
function mag(most){let x=0n;for(let i=r32()%(most+1);i>0;i--){const k=r32()%8;x=(x<<64n)|(k<2?0n:k<4?0xffffffffffffffffn:k===4?1n:(BigInt(r32())<<32n)|BigInt(r32()))}return r32()%4?x:x>>BigInt(r32()%64)}
// an integer's remainder by small primes, from its text: what is checked is not used to check it
const primes=[33554393,33554383,16777213];
function rests(x){const s=x.toString(16),neg=s[0]==="-";return primes.map(p=>{let h=0;for(let i=neg?1:0;i<s.length;i++)h=(h*16+parseInt(s[i],16))%p;return neg&&h?p-h:h})}
const F={add:(a,b)=>a+b,sub:(a,b)=>a-b,mul:(a,b)=>a*b,sq:(a,b)=>a**2n,inc:(a,b)=>{let x=a;x++;return x},dec:(a,b)=>{let x=a;x--;return x},neg:(a,b)=>-a,div:(a,b)=>a/b,mod:(a,b)=>a%b,
 and:(a,b)=>a&b,or:(a,b)=>a|b,xor:(a,b)=>a^b,shl:(a,b)=>a<<(b&255n),shr:(a,b)=>a>>(b&255n),
 order:(a,b)=>(a<b?1:0)+(a<=b?2:0)+(a>b?4:0)+(a>=b?8:0)+(a===b?16:0)+(a==b?32:0),jumps:(a,b)=>{let r=0;if(a<b)r+=1;if(a<=b)r+=2;if(a>b)r+=4;if(a>=b)r+=8;if(a===b)r+=16;if(a==b)r+=32;return r},
 zero:(a,b)=>{let r=0;if(a<0)r+=1;if(a<=0n)r+=2;if(a>0)r+=4;if(a>=0n)r+=8;if(a===0n)r+=16;if(!a)r+=32;return r}};
const P={add:(x,y,p)=>(x+y)%p,sub:(x,y,p)=>(x+p-y)%p,mul:(x,y,p)=>x*y%p,sq:(x,y,p)=>x*x%p,inc:(x,y,p)=>(x+1)%p,dec:(x,y,p)=>(x+p-1)%p,neg:(x,y,p)=>(p-x)%p};
const bad=[];function check(ok,name,a,b){if(!ok&&bad.length<5)bad.push(name+" "+a.toString(16)+" "+b.toString(16))}
function bits(x,n){return x.toString(16).padStart(n,"0")}
function one(a,b){
 const ra=rests(a),rb=rests(b);
 for(const k in P){const r=rests(F[k](a,b));check(primes.every((p,i)=>r[i]===P[k](ra[i],rb[i],p)),k,a,b)}
 if(b){const q=F.div(a,b),r=F.mod(a,b),rq=rests(q),rr=rests(r),neg=r<0n;check(primes.every((p,i)=>(rq[i]*rb[i]+rr[i])%p===ra[i]),"div",a,b);
  const m=(neg?-r:r).toString(16),d=(b<0n?-b:b).toString(16);check(m.length<d.length||m.length===d.length&&m<d,"rest",a,b);check(!r||neg===a<0n,"sign",a,b)}
 const x=a<0n?-a:a,y=b<0n?-b:b,s=Math.max(x.toString(16).length,y.toString(16).length),xs=bits(x,s),ys=bits(y,s);
 for(const [k,f] of [["and",(u,v)=>u&v],["or",(u,v)=>u|v],["xor",(u,v)=>u^v]]){let t="";for(let i=0;i<s;i++)t+=f(parseInt(xs[i],16),parseInt(ys[i],16)).toString(16);check(bits(F[k](x,y),s)===t,k,x,y)}
 const by=Number(BigInt.asUintN(8,y)),two=x.toString(2);check(F.shl(x,y).toString(2)===(x?two+"0".repeat(by):"0"),"shl",x,y);check(F.shr(x,y).toString(2)===(two.slice(0,-by||two.length)||"0"),"shr",x,y);
 const c=(a<0n)!==(b<0n)?(a<0n?-1:1):xs===ys?0:(xs<ys)===(a<0n)?1:-1,w=c<0?3:c>0?12:58;check(F.order(a,b)===w&&F.jumps(a,b)===w,"order",a,b);
 check(F.zero(a,b)===(!a?58:a<0n?3:12),"zero",a,b)}
const mods=[(1n<<255n)-19n,(1n<<256n)-(1n<<32n)-977n,(1n<<128n)-1n,(1n<<130n)-5n,1n<<192n,(1n<<191n)+1n,10n,1n<<40n,(1n<<64n)-59n];for(let i=0;i<20;i++)mods.push(mag(20)+1n);
for(let i=0;i<9000;i++){
 let a=mag(i%40?6:70),b=mag(i%40?6:70);const k=i%8;
 if(k===0)b=a;if(k===1)b=a+BigInt(r32()%3)-1n;if(k===2)b=a/(BigInt(r32()%50)+1n)+1n;
 if(k>4){b=mods[r32()%(i<3000?6:mods.length)];const n=b.toString(16).length*4;a=k===5?b*(mag(20)%b)+BigInt(r32()%3)-1n:k===6?b*b-BigInt(r32()%5):BigInt.asUintN(2*n,mag(40))}
 one(r32()%3?a:-a,r32()%4?b:-b)}
bad.join("; ")||"ok"
)js", "<test>").toString(), std::string("ok"));
    // Powers of one limb, of which compiled code keeps the last ones: against the products one by one. And BigInts against
    // numbers, small ones and others.
    CHECK_EQ(ctx.eval(R"js(
{const pow=(b,e)=>b**e,less=(a,b)=>a<b,wrong=[];
for(let round=0;round<60;round++)for(const b of [0n,1n,-1n,2n,-3n,10n,-10n,0xffffffffffffffffn,-0xffffffffffffffffn,1n<<64n]){
 let want=1n;for(let e=0;e<(round%20?30:300);e++){const got=pow(b,BigInt(e));if(got!==want)wrong.push(b+"**"+e);want*=b}}
for(let i=0;i<3000;i++)for(const a of [-(1n<<70n),-5n,0n,5n,1n<<70n])for(const b of [-2147483648,-5,0,5,2147483647,1.5,"7",null])
 if(less(a,b)!==(Number(a)<Number(b)))wrong.push(a+"<"+b);
try{pow(2n,-1n);wrong.push("no error")}catch(e){if(!(e instanceof RangeError))wrong.push(String(e))}
wrong.slice(0,5).join("; ")||"ok"}
)js", "<test>").toString(), std::string("ok"));
}

TEST(aCoroutinesLoopsRunInNativeCodeInItsOwnFrame)
{
    // A loop in a generator or an async function that does not suspend is compiled; native code hands the coroutine back
    // to the interpreter where it suspends, with every local it has, as `yield*` in a loop needs.
    const char* program =
        "function* fill() { let c = 1; while (true) { let s = 0; for (let i = 0; i < 3000; i++) s += (i + c) % 7; c++;"
        "  const got = yield s; if (got === 'stop') { for (let j = 0; j < 3000; j++) s -= 1; return s; } } }"
        "const g = fill(); let t = 0; for (let k = 0; k < 50; k++) t += g.next().value; const last = g.next('stop').value;"
        "const step = { *process(st) { st.n++; let w = 0; for (let i = 0; i < 2000; i++) w += i; if (st.n % 3 == 0) yield w; } };"
        "function* program(st) { let max = 40; while (st.line != null) { if (st.line > max) { st.line = null; continue; }"
        "  st.line++; let x = 0; for (let i = 0; i < 2000; i++) x ^= i; yield* step.process(st); } }"
        "let u = 0; for (let r = 0; r < 5; r++) { const st = { line: 1, n: 0 }; for (const v of program(st)) u += v; u += st.n; }"
        "function* thrower() { let a = 0; for (let i = 0; i < 5000; i++) { a += i; if (i == 4000) throw new Error('at ' + a); } yield a; }"
        "let caught = ''; try { thrower().next(); } catch (e) { caught = e.message; }"
        "async function af(n) { let s = 0; for (let i = 0; i < n; i++) s += i; await null; for (let i = 0; i < n; i++) s -= 2 * i; return s; }"
        "let fromAsync = 0; (async () => { for (let k = 0; k < 20; k++) fromAsync += await af(3000); })();"
        "[t, last, u, caught].join(' ')";
    for (bool eager : {false, true}) {
        script::Context::Options options;
        if (eager)
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        const std::string got = ctx.eval(program, "<test>").toString();
        ctx.runJobs();
        CHECK_EQ(got + " " + ctx.eval("String(fromAsync)", "<test>").toString(), std::string("449998 5998 129935200 at 8002000 -89970000"));
    }
}

TEST(aPromiseResolvedWithAPromiseTakesItsTicks)
{
    // Resolving with a promise of the engine's own, whose `then` is the built-in one, is a reaction made by a job: the
    // same ticks as calling `then` with resolving functions, which a subclass still gets.
    js::Context ctx;
    ctx.eval("var log = []; const a = Promise.resolve(1); const b = new Promise(r => r(a)); b.then(v => log.push('b' + v));"
             "a.then(v => log.push('a1')).then(() => log.push('a2')).then(() => log.push('a3'));"
             "const c = Promise.reject(new Error('x')); const d = new Promise(r => r(c)); d.catch(e => log.push('d:' + e.message));"
             "class P2 extends Promise {} const e = P2.resolve(5); const f = new Promise(r => r(e)); f.then(v => log.push('f' + v));"
             "(async () => { const v = await new Promise(r => r(Promise.resolve(7))); log.push('w' + v); })();", "<test>");
    ctx.runJobs();
    CHECK_EQ(ctx.eval("log.join(' ')", "<test>").toString(), std::string("a1 a2 b1 a3 d:x f5 w7"));
}

TEST(aStringBuiltPieceByPieceIsJoinedOnce)
{
    // A long `+` makes a rope; reading it, from the interpreter or native code, as a key or in a comparison joins it.
    js::Context ctx;
    ctx.eval("var o = { out: '' }; function emit(t) { o.out = o.out + t; }"
             "for (var i = 0; i < 30000; i++) emit('<li>' + i + '</li>');"
             "function sum(s) { var h = 0; for (var i = 0; i < s.length; i++) h = (h * 31 + s.charCodeAt(i)) | 0; return h; }"
             "var a = 'x'.repeat(40), b = a + 'y'.repeat(40), c = b + b, m = {}; m[c] = 1;"
             "var r = [o.out.length, sum(o.out), sum(c), c === b + b, m['x'.repeat(40) + 'y'.repeat(40) + b],"
             "         o.out.slice(-11), c[79] + c[80]].join(' ');", "<test>");
    CHECK_EQ(ctx.eval("r", "<test>").toString(), std::string("408890 1705946264 1838404864 true 1 >29999</li> yx"));
}

TEST(nativeCodeOfAFunctionThatIsGoneIsFreed)
{
    // A function no one can call any more gives its code back: a small cache keeps taking new code for as long as the
    // functions made before are dropped, here 400 of them in a cache that holds about 120.
    script::Context::Options options;
    options.jit.mode = script::JitOptions::Mode::Eager;
    options.jit.codeCacheLimit = 256u << 10;
    options.runtimeCode = true;
    js::Context ctx(options);
    ctx.eval("var total = 0;"
             "for (var k = 0; k < 400; k++) {"
             "  var f = new Function('x', 'var s = 0; for (var i = 0; i < 40; i++) s += x * i + ' + k + '; return s;');"
             "  for (var j = 0; j < 3; j++) total += f(j); }", "<test>");
    CHECK_EQ(ctx.eval("total", "<test>").toString(), std::string("10512000"));
    // The stack is read conservatively, so a word left over in a frame can keep some code a while longer. Nothing
    // compiled at all is a build or a run with no native code.
    if (ctx.stats().methodsCompiled > 0)
        CHECK(ctx.stats().methodsCompiled >= 380);
}

TEST(nativeHigherOrderLoopsSkipHoles)
{
    // `map`, `forEach`, `filter` and `reduce` in native code do not call the callback for a hole, in an array of numbers
    // or of values, and `map` leaves the hole in its result: the first element as much as any.
    const char* program =
        "function f(a) { var seen = []; var m = a.map(function (x, i) { seen.push(i); return x * 2; });"
        "  a.forEach(function (x, i) { seen.push('e' + i); }); var fl = a.filter(function (x) { return x > 1; });"
        "  var r = a.reduce(function (s, x) { return s + x; }, 0);"
        "  return [seen.join(''), m.length, 0 in m, 3 in m, m.join(':'), fl.join(':'), r].join(' '); }"
        "var out; for (var k = 0; k < 3000; k++) { var a = new Array(3); a.push(1, 2);"
        "  if (k & 1) a.push({ valueOf: function () { return 5; } }); a[6] = 4; out = f(a) + ' ' + f([7, , 8]); } out";
    for (bool eager : {false, true}) {
        script::Context::Options options;
        if (eager)
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(),
                 std::string("3456e3e4e5e6 7 false true :::2:4:10:8 2:[object Object]:4 12 02e0e2 3 true false 14::16 7:8 15"));
    }
}

TEST(anInlinedFunctionGivesItsCallerAnInt32)
{
    // A small function inlined whose every return is an int32 gives the caller that int32, with no double in between;
    // a bail in its body that comes back with anything else, an overflow, minus zero, a string, an exception, has the
    // interpreter carry on from after the call. Parameters it never writes take numbers as the caller has them.
    const char* program =
        "function add(a, b) { return a + b; } function half(a) { return a / 2; } function neg(a) { return -a; }"
        "function pick(a, b) { if (a > 1000) throw new Error('big ' + a); return a - b; }"
        "function run(n, big) { var t = 0, h = 0, s = '', z = 0, caught = 0, objs = 0;"
        "  for (var i = 0; i < n; i++) { t = add(t, i) & 1023; h += add(i, big) | 0; if (i === n - 3) s = add('x', i);"
        "    z = neg(i & 1 ? 0 : 0); try { objs += pick(i & 2047, 1); } catch (e) { caught++; } h += half(i) & 3; }"
        "  return [t, h, s, 1 / z, caught, objs, add(2147483647, 1), add(1.5, 2), add({ valueOf() { return 7; } }, 1)].join(','); }"
        "var out = []; for (var k = 0; k < 6; k++) out.push(run(3000, k < 3 ? 1 : 2147483000)); out.join(' | ')";
    const std::string a = "68,4506000,x2997,-Infinity,1047,951223,2147483648,3.5,8";
    const std::string b = "68,-3659309577192,x2997,-Infinity,1047,951223,2147483648,3.5,8";
    for (bool eager : {false, true}) {
        script::Context::Options options;
        if (eager)
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(), a + " | " + a + " | " + a + " | " + b + " | " + b + " | " + b);
    }
}

TEST(theInterpreterRunsCallsInItsOwnLoop)
{
    // A call from interpreted code to interpreted code is entered by the same loop, and so is `new` of a plain function:
    // the function called may live only on the caller's stack, an exception goes back through the frames until one has
    // a handler, deep recursion uses no native stack, a loop counter in a local steps in place, and a constructor that
    // returns no object gives the one it made.
    const char* program =
        "function d(v) { return (() => v)(); }"
        "function thrower(n) { if (n === 0) throw new Error('deep'); return thrower(n - 1) + 1; }"
        "function catcher(n) { try { return thrower(n); } catch (e) { return e.message + n; } }"
        "function depth(n) { return n === 0 ? 0 : 1 + depth(n - 1); }"
        "function count(n) { var t = 0; for (var i = 0; i < n; i++) t++; for (var j = n; j > 0; j--) t--; return t; }"
        "function self() { return this === undefined ? 'u' : typeof this; }"
        "function A(x) { this.x = x; } function B(x) { this.x = x; return { y: x }; } function C(x) { this.x = x; return 5; }"
        "function D() { this.t = new.target === D; } function E(n) { if (n > 2) throw new Error('E' + n); this.n = n; }"
        "function F(n) { this.v = n ? new F(n - 1).v + 1 : 0; } A.prototype.get = function () { return this.x; };"
        "function newE(n) { try { return new E(n).n; } catch (e) { return e.message; } }"
        "[d(7), catcher(20), depth(400), count(50), self(), [1, 2, 3].map(x => d(x * 2)).join(''), new A(3).get(),"
        " new B(4).y, new C(5).x, new D().t, new F(10).v, newE(1), newE(3), new E(1) instanceof E,"
        " (2 ** 40 + 7) & 15, (2 ** 53 + 2) >> 0, -1e19 | 0].join(',')";
    for (bool off : {true, false}) {
        script::Context::Options options;
        if (off)
            options.jit.mode = script::JitOptions::Mode::Off;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(),
                 std::string("7,deep20,400,0,object,246,3,4,5,true,10,1,E3,true,7,2,1981284352"));
    }
}

TEST(aLongPieceOfAStringSharesItsCharacters)
{
    // Cutting the front off a long text over and over shares the characters that are left instead of copying them; a
    // short piece is a string of its own, and a piece of a piece points into the first string.
    const char* program =
        "var src = ''; for (var i = 0; i < 20000; i++) src += 'token' + (i % 10) + ' ';"
        "var n = 0, s = src; while (s.length) { var m = s.indexOf(' '); n += s.slice(0, m).length; s = s.slice(m + 1); }"
        "var a = src.slice(100, 300), b = a.slice(10, 150), c = b.substring(5, 100) + '|' + src.substr(src.length - 70);"
        "[n, s.length, a.length, b.length, c.length, c.slice(0, 20), c.charCodeAt(3), b === src.slice(110, 250),"
        " JSON.stringify(c).length, src.slice(7).slice(7).slice(7).length, ({ [src.slice(1, 200)]: 1 })[src.substring(1, 200)]].join(',')";
    for (bool eager : {false, true}) {
        script::Context::Options options;
        if (eager)
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("120000,0,200,140,166,en6 token7 token8 to,32,true,168,139979,1"));
    }
}

TEST(theNameOfAFunctionExpressionIsReadOnly)
{
    // The binding is immutable: a write is ignored in sloppy code and throws in strict code; a declaration is no
    // such binding, and a parameter or a var of the same name hides it.
    const char* program =
        "var out = [];"
        "var a = function me() { me = 1; me += 2; me++; return typeof me; }; out.push(a());"
        "var b = function me() { 'use strict'; try { me = 1; return 'no'; } catch (e) { return e.constructor.name; } }; out.push(b());"
        "var c = function me() { return (() => { me = 1; return typeof me; })(); }; out.push(c());"
        "function decl() { decl = 1; return typeof decl; } out.push(decl());"
        "var d = function me(me) { me = 1; return typeof me; }; out.push(d(0));"
        "var e = function me() { var me = 1; me = 2; return me; }; out.push(e());"
        "var f = function me(n) { return n ? me(n - 1) + 1 : 0; }; out.push(f(3));"
        "out.join(' ')";
    for (auto mode : {script::JitOptions::Mode::Off, script::JitOptions::Mode::Eager}) {
        script::Context::Options options;
        options.jit.mode = mode;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("function TypeError function number number 2 3"));
    }
}

TEST(htmlLikeCommentsAreComments)
{
    // Annex B.1.1: `<!--` comments to the end of the line anywhere; `-->` does so only at the start of a line, after
    // space or comments, so `x --> 0` is still a decrement and a comparison.
    CHECK_EQ(run("var z = 1 <!-- 5\n; z"), std::string("1"));
    CHECK_EQ(run("-->first line\nvar a = 2;\n  --> after space\n/* a\n comment */ --> after a comment\na"), std::string("2"));
    CHECK_EQ(run("var x = 3; var r = x --> 2; [r, x].join()"), std::string("true,2"));
    CHECK_EQ(run("var y = 5; var t = y<!--y\n; t"), std::string("5"));
    CHECK_EQ(run("var s = '<!-- not a comment'; var u = '-->'; s.length + u.length"), std::string("21"));
}

TEST(aUnaryOperatorBeforeExponentiationIsASyntaxError)
{
    // `-2 ** 2` is an early error; parentheses, an update expression or a unary operator on the right are fine.
    CHECK_EQ(run("var a = 1; [(-2) ** 2, 2 ** -1, ++a ** 2, -(2 ** 2), 2 ** 3 ** 2, (typeof 2) ** 2, a-- ** 2].join()"),
             std::string("4,0.5,4,-4,512,NaN,4"));
    for (const char* source : {"-2 ** 2", "typeof 2 ** 2", "!1 ** 2", "~1 ** 2", "+1 ** 2", "void 0 ** 2",
                               "delete a.b ** 2", "2 * -3 ** 0", "1 + -2 ** 2", "(async () => await 1 ** 2)"}) {
        bool refused = false;
        try {
            js::Context ctx;
            ctx.eval(source, "<test>");
        } catch (const std::exception&) {
            refused = true;
        }
        CHECK_EQ(refused, true);
    }
}

TEST(aStackCapturedFromCompiledCodeNamesTheFunctionsInOrder)
{
    // The frames of compiled code are found by address among all the compiled functions: with a limit of 16 frames,
    // innermost first, 12 functions and the one that makes the Error fit in a stack.
    const char* program =
        "Error.stackTraceLimit = 16; var fns = [];"
        "for (var n = 0; n < 12; n++) fns.push(new Function('next', 'return function f' + n + '(k) { return next(k); }'));"
        "function leaf() { return new Error('x').stack; }"
        "var chain = leaf;"
        "for (var n = 0; n < 12; n++) chain = fns[n](chain);"
        "var stack = ''; for (var i = 0; i < 60; i++) stack = chain(i);"
        "var at = [stack.indexOf(' leaf ')]; for (var n = 0; n < 12; n++) at.push(stack.indexOf(' f' + n + ' '));"
        "var ordered = at[0] >= 0; for (var n = 1; n < at.length; n++) if (at[n] <= at[n - 1]) ordered = false;"
        "ordered";
    for (auto mode : {script::JitOptions::Mode::Off, script::JitOptions::Mode::Eager}) {
        script::Context::Options options;
        options.jit.mode = mode;
        options.runtimeCode = true;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("true"));
    }
}

TEST(tokensReadOneAfterAnotherKeepNothingOfTheLastOne)
{
    // The parser reads every token into the one it has: a template's chunks, a string's value, a number's value and a
    // regular expression's text must not show in the token after, and a slash after `)` or `}` is a division or a
    // regular expression by what the parser wants.
    const char* program =
        "var a = 8, b = 2, g = 2, out = [];"
        "out.push(`x${a}y${`in${b}ner`}z`, 'str' + 1, 0x10 + 1.5e1, 017 + 1);"
        "out.push((a) / b / g, (a)\n/ 2 /g);"
        "if (true) { out.push(1) }\n/b/g.test('b') && out.push('re-after-brace');"
        "var r = /[/]=/.test('/=') + '|' + 'a=b'.replace(/=/, '-') + '|' + (a /= 2) + '|' + a;"
        "out.push(r, `${'a'}${'b'}`.length, `line\nbreak`.length, String.raw`\\n${1}`);"
        "var tag = (s, ...v) => s.raw.join('|') + v.join(',');"
        "out.push(tag`a${1}b${2}c`, tag`x`, tag`${a}`);"
        "out.join(' ')";
    CHECK_EQ(run(program), std::string("x8yin2nerz str1 31 16 2 2 1 re-after-brace true|a-b|4|4 2 10 \\n1 a|b|c1,2 x |4"));
}

TEST(aCallOfEvalAnywhereInAFunctionMakesItsVariablesVisibleToEval)
{
    // The parser tells the compiler which functions hold an `eval` call, in a parameter default, an arrow's body, a
    // method, a field initializer or a class heritage as much as in a statement; one that has none is not slowed.
    const char* program =
        "var out = [];"
        "function inArrow() { var x = 1; var g = () => eval('x + 1'); return g(); } out.push(inArrow());"
        "function inDefault() { var y = 2; function h(a = eval('y * 3')) { return a; } return h(); } out.push(inDefault());"
        "function inArrowDefault() { var z = 4; var g = (a = eval('z + 1')) => a; return g(); } out.push(inArrowDefault());"
        "function inMethod() { var m = 5; var o = { f() { return eval('m'); } }; return o.f(); } out.push(inMethod());"
        "function inClass() { var c = 6; class K { static v = eval('c * 2'); get g() { return eval('c'); } } return K.v + ':' + new K().g; } out.push(inClass());"
        "function inHeritage() { var b = 7; class B { constructor() { this.q = 1; } } class D extends (eval('b'), B) {} return new D().q; } out.push(inHeritage());"
        "function nested() { var n = 8; return (() => () => eval('n'))()(); } out.push(nested());"
        "function noEval() { var w = 9; var g = () => w; return g() + (function () { return 1; })(); } out.push(noEval());"
        "function shadowed() { var e = 1; { var eval2 = 2; } return [1, 2].map(i => i + e).join(''); } out.push(shadowed());"
        "out.join(' ')";
    for (auto mode : {script::JitOptions::Mode::Off, script::JitOptions::Mode::Eager}) {
        script::Context::Options options;
        options.jit.mode = mode;
        options.runtimeCode = true;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("2 6 5 5 12:6 1 8 10 23"));
    }
}

TEST(aBindingUsedAboveItsDeclarationInTheSameFunctionIsAReferenceError)
{
    // The dead zone of `let`, `const` and `class`, for what the compiler can see: a use above the declaration in one
    // function, in a read, a write, a typeof, an initializer or a default of the same pattern. A closure's use is a
    // different function's, and a later use is no use in the zone.
    const char* program =
        "var out = [];"
        "function t(f) { try { out.push(String(f())); } catch (e) { out.push(e.constructor.name); } }"
        "t(function () { x; let x = 1; });"
        "t(function () { let q = q + 1; });"
        "t(function () { const k = k; });"
        "t(function () { typeof z; let z; });"
        "t(function () { w = 1; let w; });"
        "t(function () { w2++; let w2 = 0; });"
        "t(function () { return new C(); class C {} });"
        "t(function () { let { m = n, n } = {}; return m; });"
        "t(function () { { let a = 1; a += 1; return a; } });"
        "t(function () { let { m, n = m } = { m: 3 }; return n; });"
        "t(function () { for (var i = 0; i < 2; i++) { let y = i; if (i) return y; } });"
        "t(function () { function f() { return v; } let v = 2; return f(); });"
        "t(function () { let c = 1; { let c2 = c; return c2; } });"
        "t(function () { { let b = 1; } return typeof b; });"
        "t(function () { const o = 1; try { o = 2; } catch (e) { return e.constructor.name; } });"
        "out.join(' ')";
    for (auto mode : {script::JitOptions::Mode::Off, script::JitOptions::Mode::Eager}) {
        script::Context::Options options;
        options.jit.mode = mode;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(),
                 std::string("ReferenceError ReferenceError ReferenceError ReferenceError ReferenceError ReferenceError "
                             "ReferenceError ReferenceError 2 3 1 2 1 undefined TypeError"));
    }
}

TEST(aGeneratorIsSteppedWithoutAResultObject)
{
    // for-of over a generator whose next is the one generators start with resumes it directly; a next replaced on the
    // generators' prototype, on the function's or on the generator itself is called as it should be, and yield*,
    // break, throw and destructuring behave as ever.
    const char* program =
        "var out = []; function* g(n) { for (let i = 0; i < n; i++) yield i; return 'r'; }"
        "function* d() { yield 'a'; const r = yield* g(2); yield r; } out.push([...d()].join());"
        "function* h() { try { yield 1; yield 2; } finally { out.push('fin'); } } for (const x of h()) { out.push(x); break; }"
        "function* t() { yield 1; throw new Error('boom'); } try { for (const x of t()) out.push(x); } catch (e) { out.push(e.message); }"
        "var gp = Object.getPrototypeOf(g).prototype, saved = gp.next;"
        "gp.next = function () { var r = saved.call(this); if (!r.done) r.value *= 10; return r; };"
        "out.push([...g(3)].join()); gp.next = saved; out.push([...g(3)].join());"
        "g.prototype.next = function () { return { done: true }; }; out.push([...g(3)].join() + '|'); delete g.prototype.next;"
        "var inst = g(3); inst.next = function () { return { done: true }; }; out.push([...inst].join() + '|', [...g(2)].join());"
        "const [p, q, ...rest] = g(5); out.push(p, q, rest.join('')); out.join(' ')";
    for (bool off : {true, false}) {
        script::Context::Options options;
        if (off)
            options.jit.mode = script::JitOptions::Mode::Off;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("a,0,1,r 1 fin 1 boom 0,10,20 0,1,2 | | 0,1 0 1 234"));
    }
}

TEST(nativeCodeConstructsAClassDirectly)
{
    // new of a class from native code makes the object, runs the field initializers and enters the constructor's native
    // code; a derived class, a generator, a method and a call without new still take the long way, which refuses or
    // throws as it should, and an initializer that throws lets the object go.
    const char* program =
        "var out = []; class V { #x; y = 2; constructor(x) { this.#x = x; } get x() { return this.#x; } }"
        "class W extends V { z = 3; constructor(x) { super(x * 2); } }"
        "class T { a = (() => { if (T.boom) throw new Error('init'); return 1; })(); } function* G() { yield 1; }"
        "var s = 0; for (var i = 0; i < 3000; i++) { var v = new V(i); s += v.x + v.y; var w = new W(i); s += w.x + w.z; }"
        "out.push(s); T.boom = false; for (var i = 0; i < 500; i++) new T();"
        "T.boom = true; try { for (var i = 0; i < 500; i++) new T(); } catch (e) { out.push(e.message); }"
        "try { for (var i = 0; i < 500; i++) new G(); } catch (e) { out.push(e.constructor.name); }"
        "var m = { f() {} }; try { for (var i = 0; i < 500; i++) new m.f(); } catch (e) { out.push(e.constructor.name); }"
        "try { for (var i = 0; i < 500; i++) V(1); } catch (e) { out.push(e.constructor.name); } out.join(' ')";
    for (bool eager : {false, true}) {
        script::Context::Options options;
        if (eager)
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("13510500 init TypeError TypeError TypeError"));
    }
}

TEST(aPropertyAbsentFromTheWholeChainIsCachedAndForgottenWhenItAppears)
{
    // A read of a property no object on the chain has is learned by its site; whatever gives the receiver or anything
    // on its chain the property, or changes the chain, is seen by the interpreter and by native code alike.
    const char* program =
        "var out = [], k; function S(v) { out.push(String(v)); }"
        "function ra(o) { return o.missing; } var a = {p: 1}; for (k = 0; k < 400; k++) ra(a); S(ra(a)); a.missing = 1; S(ra(a));"
        "function rb(o) { return o.missing; } function P() {} var b = new P(); for (k = 0; k < 400; k++) rb(b);"
        "Object.getPrototypeOf(b).missing = 2; S(rb(b));"
        "function rc(o) { return o.missing; } var c = {q: 1}; for (k = 0; k < 400; k++) rc(c);"
        "Object.prototype.missing = 3; S(rc(c)); delete Object.prototype.missing; S(rc(c));"
        "function rd(o) { return o.missing; } var d = {r: 1}; for (k = 0; k < 400; k++) rd(d);"
        "Object.setPrototypeOf(d, {missing: 4}); S(rd(d));"
        "function re(o) { return o.missing; } var m2 = {}, m1 = Object.create(m2), e = Object.create(m1);"
        "for (k = 0; k < 400; k++) re(e); Object.setPrototypeOf(m1, {missing: 5}); S(re(e));"
        "function rf(o) { return o.missing; } var fp = {}, f = Object.create(fp); for (k = 0; k < 400; k++) rf(f);"
        "Object.defineProperty(fp, 'missing', {get() { return 6; }, configurable: true}); S(rf(f));"
        "function rg(o) { return o.missing; } var hits = 0, px = new Proxy({}, {get() { hits++; return undefined; }}),"
        "  g = Object.create(px); for (k = 0; k < 400; k++) rg(g); S(rg(g)); S(hits);"
        "function rl(o) { return o.length; } function r3(o) { return o['3']; } var arr = [0, 1, 2];"
        "for (k = 0; k < 400; k++) { rl(arr); r3(arr); } S(rl(arr)); S(r3(arr)); arr.push(9); S(rl(arr)); S(r3(arr));"
        "function ri(o) { return o.missing; } var five = [{missing: 'i1'}, {a: 1}, {b: 1}, {missing: 'i2', c: 1}, {d: 1}];"
        "for (k = 0; k < 400; k++) ri(five[k % 5]); for (k = 0; k < 5; k++) S(ri(five[k]));"
        "class A {} class B extends A {} class C extends B {} class D extends C { m() { return super.missing; } }"
        "function rj(o) { return o.missing; } var j = new C(), dd = new D();"
        "for (k = 0; k < 400; k++) { rj(j); dd.m(); } S(rj(j)); S(dd.m());"
        "A.prototype.missing = 'j'; S(rj(j)); S(dd.m()); B.prototype.missing = 'js'; S(rj(j)); S(dd.m());"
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
        CHECK_EQ(ctx.eval(program, "<test>").toString(),
                 std::string("undefined 1 2 3 undefined 4 5 6 undefined 401 3 undefined 4 9 i1 undefined undefined i2 "
                             "undefined undefined undefined j j js js"));
    }
}

TEST(aReadSiteThatMeetsTooManyShapesKeepsWhatItKnows)
{
    // Six shapes in turn at one read, then one with the property up the chain, one with a getter there, and one without
    // it, all in turn: a site past its room stops starting again, and every answer is still right, before and after
    // a prototype gains the property.
    const char* program =
        "var out = [], k, s = 0; function S(v) { out.push(String(v)); }"
        "function rx(o) { return o.x; }"
        "var objs = [{x: 1}, {x: 2, a: 0}, {x: 3, b: 0}, {x: 4, c: 0}, {x: 5, d: 0}, {x: 6, e: 0}];"
        "for (k = 0; k < 2400; k++) s += rx(objs[k % 6]); S(s);"
        "var o7 = Object.create({x: 7}); S(rx(o7)); objs.push(o7);"
        "var o8 = Object.create({get x() { return 8; }}); S(rx(o8)); objs.push(o8);"
        "var o9 = Object.create({y: 1}); objs.push(o9);"
        "s = 0; for (k = 0; k < 900; k++) { var v = rx(objs[k % 9]); s += v === undefined ? 100 : v; } S(s);"
        "Object.getPrototypeOf(o9).x = 9; s = 0; for (k = 0; k < 900; k++) s += rx(objs[k % 9]); S(s);"
        "objs[0].x = 10; S(rx(objs[0]));"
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
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("8400 7 8 13600 4500 10"));
    }
}

TEST(nativeCodeReadsWhatASiteLearnedAfterItWasCompiled)
{
    // Code compiled before its read site had learned anything reads what the site learns later, a first shape, a second
    // one, a shape changed by a delete and an add; anything else, up the chain, a getter, a string, still reads right.
    const char* program =
        "var out = [], k, s = 0, t = 0; function S(v) { out.push(String(v)); }"
        "function f(o) { return o === null ? -1 : o.x; }"
        "for (k = 0; k < 400; k++) s += f(null);"
        "var a = {x: 2}; for (k = 0; k < 400; k++) s += f(a);"
        "var b = {y: 0, x: 3}; for (k = 0; k < 400; k++) s += f(b);"
        "S(s); S(f({x: 'str'})); S(f(Object.create({x: 'up'}))); S(f({get x() { return 'got'; }})); S(f('abc'));"
        "function g(o) { return o === null ? 0 : o.x; }"
        "for (k = 0; k < 400; k++) g(null);"
        "var c = {x: 1, z: 2};"
        "for (k = 0; k < 400; k++) { t += g(c); if (k % 50 === 49) { delete c.x; t += g(c) === undefined ? 100 : 0; c.x = k; } }"
        "S(t); out.join(' ')";
    for (int mode = 0; mode < 3; ++mode) {
        script::Context::Options options;
        if (mode == 0)
            options.jit.mode = script::JitOptions::Mode::Off;
        else if (mode == 1)
            options.jit.threshold = 1;
        else
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("1600 str up got undefined 70500"));
    }
}

TEST(nativeCodeReadsAPrototypesPropertyASiteLearnedAfterItWasCompiled)
{
    // The same for a property up the chain: read while the prototypes stay as they were when the site learned it, and
    // whatever changes them, a new value, a getter, a delete, a property higher up, a new prototype, is seen.
    const char* program =
        "var out = [], k, s = 0; function S(v) { out.push(String(v)); }"
        "function f(o) { return o === null ? 0 : o.v; }"
        "for (k = 0; k < 400; k++) f(null);"
        "function P() {} P.prototype.v = 2; var p = new P();"
        "for (k = 0; k < 400; k++) s += f(p); S(s);"
        "P.prototype.v = 3; S(f(p)); Object.defineProperty(P.prototype, 'v', {get() { return 'g'; }, configurable: true}); S(f(p));"
        "delete P.prototype.v; S(f(p)); for (k = 0; k < 400; k++) f(p); S(f(p));"
        "Object.prototype.v = 'top'; S(f(p)); delete Object.prototype.v; S(f(p));"
        "p.v = 'own'; S(f(p)); Object.setPrototypeOf(p, {v: 'other'}); delete p.v; S(f(p));"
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
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("800 3 g undefined undefined top undefined own other"));
    }
}

TEST(nativeCodeCallsTheGetterItsSiteKnowsNow)
{
    // A getter on a prototype, read from native code after the prototypes changed and the site learned it again, a getter
    // replaced, turned into a value, deleted, and one that throws.
    const char* program =
        "var out = [], k, s = 0; function S(v) { out.push(String(v)); }"
        "class A { get v() { return this.k; } } function f(o) { return o.v; }"
        "var a = new A(); a.k = 1; for (k = 0; k < 400; k++) s += f(a); S(s);"
        "A.prototype.other = 1; s = 0; for (k = 0; k < 400; k++) s += f(a); S(s);"
        "Object.defineProperty(A.prototype, 'v', {get() { return 'new'; }, configurable: true}); S(f(a)); S(f(a));"
        "Object.defineProperty(A.prototype, 'v', {value: 'data', configurable: true}); S(f(a)); S(f(a));"
        "delete A.prototype.v; S(f(a)); S(f(a));"
        "Object.defineProperty(A.prototype, 'v', {get() { throw new Error('boom'); }, configurable: true});"
        "try { f(a); } catch (e) { S(e.message); } out.join(' ')";
    for (int mode = 0; mode < 3; ++mode) {
        script::Context::Options options;
        if (mode == 0)
            options.jit.mode = script::JitOptions::Mode::Off;
        else if (mode == 1)
            options.jit.threshold = 1;
        else
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("400 400 new new data data undefined undefined boom"));
    }
}

TEST(retiredCodeIsSweptWithoutReadingTheStackAtEveryCompile)
{
    // Two hundred functions compiled for numbers and again for strings, all of it under a recursion 2,000 frames deep:
    // the answers are right and the retired code that no frame is in still goes back, with the stack read only every
    // megabyte of retired code.
    script::Context::Options options;
    options.jit.mode = script::JitOptions::Mode::Eager;
    options.runtimeCode = true;
    options.stackLimit = 4000;
    js::Context ctx(options);
    ctx.eval("var fs = [];"
             "for (var k = 0; k < 200; k++)"
             "  fs.push(new Function('x', 'var s = 0; for (var i = 0; i < 40; i++) s = s + x + (i + ' + k + '); return s;'));"
             "function work() { var total = 0;"
             "  for (var k = 0; k < fs.length; k++) { for (var j = 0; j < 30; j++) total += fs[k](j);"
             "    var r = fs[k]('a'); total += r.length; } return total; }"
             "function deep(n) { return n > 0 ? deep(n - 1) : work(); }", "<test>");
    CHECK_EQ(ctx.eval("deep(2000)", "<test>").toString(), std::string("32068925"));
    CHECK_EQ(ctx.eval("work()", "<test>").toString(), std::string("32068925"));
    CHECK(ctx.stats().nativeCodeBytes < (std::uint64_t(4) << 20));
}

TEST(privateMethodsAreCalledThroughWhatTheirSiteKnows)
{
    // Private fields read and written and private methods called in hot loops, from a class made twice so that two private
    // names of the same spelling exist, #x in o, and a private method called on an object of the other class, which has
    // to throw a TypeError from native code as from the interpreter.
    const char* program =
        "var out = [], k; function S(v) { out.push(String(v)); }"
        "function make(tag) {"
        "  return class P {"
        "    #a = 1; #b = 2; #c = tag;"
        "    #sum() { return this.#a + this.#b; }"
        "    #scale(f) { this.#a *= f; return this; }"
        "    step() { this.#b += 1; return this.#sum(); }"
        "    grow(f) { return this.#scale(f).#sum(); }"
        "    static has(o) { return #a in o; }"
        "    static peek(o) { return o.#c; }"
        "    static callSum(o) { return o.#sum(); }"
        "  };"
        "}"
        "var A = make('A'), B = make('B'), a = new A(), b = new B(), t = 0;"
        "for (k = 0; k < 3000; k++) { t += a.step(); t += b.step(); if (k % 1000 === 999) t += a.grow(2); }"
        "S(t); S(A.has(a)); S(A.has(b)); S(A.peek(a)); S(B.peek(b));"
        "var errs = 0; for (k = 0; k < 600; k++) { try { A.callSum(k < 590 ? a : b); } catch (e) { if (e instanceof TypeError) errs++; } }"
        "S(errs); try { A.peek({}); } catch (e) { S(e.constructor.name); }"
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
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("9031020 true false A B 10 TypeError"));
    }
}

TEST(keyedReadsWithNamesNumbersAndOddKeys)
{
    // o[k] with k undefined, null, a boolean or the same words as strings, a symbol, names made at run time on an object
    // used as a dictionary, an index into an array, a typed array and a string, numbers as keys, -0, and a proxy.
    const char* program =
        "var out = []; function S(v) { out.push(String(v)); }"
        "var o = {}; o[undefined] = 'u'; o[null] = 'n'; o[true] = 't'; o[false] = 'f';"
        "var keys = [undefined, null, true, false, 'undefined', 'null', 'true', 'false'];"
        "function g(o, k) { return o[k]; } var s = '';"
        "for (var i = 0; i < 4000; i++) s = g(o, keys[i % 8]) + s.slice(0, 15); S(s);"
        "S(Object.keys(o).join()); var sym = Symbol('s'); o[sym] = 'sym'; S(g(o, sym));"
        "var d = {}; for (i = 0; i < 40; i++) d['k' + i] = i; var t = 0; for (i = 0; i < 4000; i++) t += g(d, 'k' + (i % 40)); S(t);"
        "S(g([1, 2, 3], 1)); S(g(new Uint8Array([4, 5]), 1)); S(g('str', 2)); S(g({7: 'seven'}, 7)); S(g({'7': 'x'}, '7')); S(g({7.5: 'f'}, 7.5)); S(g({0: 'z'}, -0));"
        "S(g(new Proxy({}, {get(t, k) { return typeof k + ':' + String(k); }}), undefined));"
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
        CHECK_EQ(ctx.eval(program, "<test>").toString(),
                 std::string("ftnuftnuftnuftnu undefined,null,true,false sym 78000 2 5 r seven x f z string:undefined"));
    }
}

TEST(fieldInitializersRunAsNativeCodeWhenNewIsDoneByTheHelper)
{
    // Objects made by new on a class known only at run time: six fields, two calling a function, one reading this, one
    // that throws on a late construction; a derived class whose base has fields, a private one among them.
    const char* program =
        "var out = [], k, calls = 0; function S(v) { out.push(String(v)); }"
        "function next() { return ++calls; } function build(C, x) { return new C(x); }"
        "class F {"
        "  a = 1; b = next(); c = 'c'; d = this.a + 10; e = next() * 2;"
        "  f = (() => { if (F.boom && calls > F.boom) throw new Error('init ' + calls); return 0; })();"
        "  constructor(x) { this.x = x; }"
        "}"
        "var s = 0; for (k = 0; k < 3000; k++) { var o = build(F, k); s += o.a + o.b + o.d + o.e + o.x + o.f; } S(s); S(calls);"
        "class Base { #p = 5; q = this.#p * 2; get p() { return this.#p; } }"
        "class Derived extends Base { r = this.q + 1; constructor() { super(); this.t = this.r + this.p; } }"
        "var u = 0; for (k = 0; k < 3000; k++) { var d = build(Derived); u += d.q + d.r + d.t + d.p; } S(u);"
        "F.boom = calls + 2; var made = 0;"
        "try { for (k = 0; k < 10; k++) { build(F, k); made++; } } catch (e) { S(e.message); } S(made);"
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
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("31540500 6000 126000 init 6004 1"));
    }
}

TEST(aBuiltInCalledThroughCallTakesAnyReceiver)
{
    // f.call(x, a) with f a built-in done in place, Array.prototype.push here: x is the receiver, whatever native code
    // holds it as, a number in a register included, and the code done in place reads its tag.
    const char* program =
        "var P = Array.prototype.push; function h(o, i) { return P.call(o, i); }"
        "var g = [], like = {length: 2}, r = [], k;"
        "for (k = 0; k < 3000; k++) h(k % 2 ? g : like, k);"
        "for (k = 0; k < 300; k++) { try { r.push(h(k % 3 ? 5 : [], k)); } catch (e) { r.push(e.constructor.name); } }"
        "[g.length, like.length, r.slice(0, 6).join()].join(' ')";
    for (int mode = 0; mode < 3; ++mode) {
        script::Context::Options options;
        if (mode == 0)
            options.jit.mode = script::JitOptions::Mode::Off;
        else if (mode == 1)
            options.jit.threshold = 1;
        else
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("1500 1502 1,1,1,1,1,1"));
    }
}

TEST(derivedClassConstructorsRunAsNativeCode)
{
    // Derived class constructors in native code: fields, super calls up two levels, new.target, returning an object, a
    // number or nothing before super(), this read before super(), super() twice, from an arrow function, a loop after it,
    // Reflect.construct with another new.target, extending Array, and an exception in the arguments of super().
    const char* program =
        "var out = [], k; function S(v) { out.push(String(v)); }"
        "class A { constructor(x) { this.x = x; } sum() { return this.x; } }"
        "class B extends A { y = 2; constructor(x) { super(x + 1); this.z = this.x * 10; } sum() { return super.sum() + this.y + this.z; } }"
        "class C extends B { constructor() { const before = new.target === C; super(3); this.w = before ? 1 : 0; } }"
        "var s = 0; for (k = 0; k < 3000; k++) { var b = new B(k % 7), c = new C(); s += b.sum() + c.sum() + c.w; } S(s);"
        "class D extends A { constructor(v) { if (v === 1) return {plain: true}; if (v === 2) return 5; if (v === 3) return; super(v); } }"
        "for (k = 0; k < 600; k++) new D(10); S(JSON.stringify(new D(1)));"
        "try { new D(2); } catch (e) { S(e.constructor.name); }"
        "try { new D(3); } catch (e) { S(e.constructor.name); }"
        "class E extends A { constructor(early) { if (early) this.q = 1; super(7); } }"
        "for (k = 0; k < 600; k++) new E(false);"
        "try { new E(true); } catch (e) { S(e.constructor.name); }"
        "class F extends A { constructor() { super(1); super(2); } }"
        "try { for (k = 0; k < 600; k++) new F(); } catch (e) { S(e.constructor.name); }"
        "class G extends A { constructor(...xs) { const f = () => super(xs.length); f(); this.t = new.target.name; } }"
        "var g; for (k = 0; k < 600; k++) g = new G(1, 2, 3); S(g.x + g.t);"
        "class H extends A { constructor() { super(5); for (let i = 0; i < 50; i++) this.x += i; } }"
        "var h; for (k = 0; k < 300; k++) h = new H(); S(h.x);"
        "class I extends C {} var i1 = Reflect.construct(B, [4], C); S(Object.getPrototypeOf(i1) === C.prototype); S(new I().w);"
        "class J extends Array { constructor(n) { super(n); this.tag = 'j'; } } var j; for (k = 0; k < 600; k++) j = new J(3); S(j.length + j.tag + Array.isArray(j));"
        "class K extends A { constructor(o) { super(o.v); } } var bad = 0; for (k = 0; k < 600; k++) { try { new K(k === 500 ? null : {v: k}); } catch (e) { bad++; } } S(bad);"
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
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("278934 {\"plain\":true} TypeError ReferenceError ReferenceError ReferenceError 3G 1230 true 0 3jtrue 1"));
    }
}

TEST(superWithSpreadArgumentsInNativeCode)
{
    // super(...xs), super(...arguments) and two spreads in a derived constructor that runs as native code.
    const char* program =
        "var out = [], k; function S(v) { out.push(String(v)); }"
        "class A { constructor(...xs) { this.n = xs.length; this.s = xs.reduce((a, b) => a + b, 0); } }"
        "class B extends A { constructor(...xs) { super(...xs, 1); } }"
        "class C extends A { constructor() { super(...arguments); } }"
        "class D extends B { constructor(a, b) { super(...[a, b], ...'xy'); } }"
        "var t = 0; for (k = 0; k < 3000; k++) { var b = new B(k, 2), c = new C(1, 2, 3), d = new D(1, 2); t += b.n + b.s + c.n + c.s + d.n; }"
        "S(t); S(new D(5, 6).s); out.join(' ')";
    for (int mode = 0; mode < 3; ++mode) {
        script::Context::Options options;
        if (mode == 0)
            options.jit.mode = script::JitOptions::Mode::Off;
        else if (mode == 1)
            options.jit.threshold = 1;
        else
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("4558500 11xy1"));
    }
}

TEST(superCalledTwiceIsAReferenceErrorOnceTheSuperConstructorReturns)
{
    // super(super()) and a second super() caught in the constructor: the binding of this is checked after the super
    // constructor has run, and the first object stays this.
    const char* program =
        "class Base {}"
        "var r = [];"
        "for (var k = 0; k < 600; k++) {"
        "  try { new (class C extends Base { constructor() { super(super()); } })(); r.push('none'); } catch (e) { r.push(e.constructor.name); }"
        "}"
        "class T extends Base { constructor() { super(); try { super(); } catch (e) { this.caught = e.constructor.name; } } }"
        "var t; for (k = 0; k < 600; k++) t = new T();"
        "[r[0], r[599], t.caught, t instanceof T].join(' ')";
    for (int mode = 0; mode < 3; ++mode) {
        script::Context::Options options;
        if (mode == 0)
            options.jit.mode = script::JitOptions::Mode::Off;
        else if (mode == 1)
            options.jit.threshold = 1;
        else
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("ReferenceError ReferenceError ReferenceError true"));
    }
}

TEST(namesAreFoundAmongManyLocalsAndScopes)
{
    // A function with more locals than are looked at one by one: the innermost of a name is found, shadowing in blocks and
    // loops, in a top level of forty variables and in a function of fourteen.
    const char* program =
        "var src = 'var out = [];';"
        "for (var i = 0; i < 40; i++) src += 'var v' + i + ' = ' + i + ';';"
        "src += '{ let v3 = \"inner\"; { let v3 = \"deeper\"; out.push(v3); } out.push(v3); } out.push(v3);';"
        "src += 'function f(v5) { let v7 = v5 * 2; { const v7 = \"c\"; out.push(v7); } return v7 + v39; } out.push(f(4));';"
        "src += 'for (let v0 = 100; v0 < 102; v0++) out.push(v0); out.push(v0); out.join(\",\")';"
        "var r = (0, eval)(src);"
        "var many = function () { var a0 = 0, a1 = 1, a2 = 2, a3 = 3, a4 = 4, a5 = 5, a6 = 6, a7 = 7, a8 = 8, a9 = 9, a10 = 10, a11 = 11, a12 = 12, a13 = 13;"
        "  { let a13 = 'x'; { let a0 = 'y'; r += a0 + a13; } r += a0; } return a13 + a12; };"
        "r + '|' + many()";
    script::Context::Options options;
    options.runtimeCode = true;
    js::Context ctx(options);
    CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("deeper,inner,3,c,47,100,101,0|25"));
}

TEST(whatNestedFunctionsMentionIsKeptInCellsByEveryRule)
{
    // Which locals nested functions mention, and so live in cells: through closures, arrows (this, super, new.target,
    // arguments), classes and fields, parameter defaults, shadowing blocks, loops, and names that are only property keys.
    const char* program =
        "var out = []; function S(v) { out.push(String(v)); }"
        "function counter() { var n = 0; return function () { return ++n; }; } var c = counter(); c(); S(c());"
        "function arrowThis() { var f = () => this.v; return f; } S(arrowThis.call({v: 'at'})());"
        "function nested() { var x = 1; function inner() { return () => x + 1; } x = 5; return inner()(); } S(nested());"
        "class B { m() { return 'Bm'; } } class D extends B { m() { var f = () => super.m() + '!'; return f(); } } S(new D().m());"
        "function NT() { var g = () => new.target === NT; return g(); } S(new NT() instanceof NT);"
        "class F { x = 1; y = () => this.x + 1; static s = (() => 'st')(); } S(new F().y() + F.s);"
        "function params(a, b = () => a) { a = 9; return b(); } S(params(3));"
        "function shadow() { var v = 'outer'; { let v = 'inner'; var g = () => v; } return g() + v; } S(shadow());"
        "var obj = { k: 1, m() { return [1, 2].map(x => x + this.k); } }; S(obj.m());"
        "function loop() { var fs = []; for (let i = 0; i < 3; i++) fs.push(() => i); return fs.map(f => f()).join(''); } S(loop());"
        "function arrowInFn() { return function () { return (() => this)(); }.call('t2'); } S(arrowInFn());"
        "function classInArrow() { return (() => class { z = this; })(); } S(typeof new (classInArrow.call({}))().z);"
        "function deep() { var a = 1; return () => () => () => a++; } var d3 = deep()()(); d3(); S(d3());"
        "function prop() { var q = 7; return { q, r: q, [q]: 'c' }; } S(JSON.stringify(prop()));"
        "function mem() { var key = 'k'; var o = {k: 'mk'}; return () => o[key] + o.key; } S(mem()());"
        "function argsCap() { return () => arguments[0]; } S(argsCap('ar')());"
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
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("2 at 6 Bm! true 2st 9 innerouter 2,3 012 t2 object 2 {\"7\":\"c\",\"q\":7,\"r\":7} mkundefined ar"));
    }
}

TEST(closuresOfOneFunctionShareTheirNameButEachKeepsItsOwnProperty)
{
    // Every closure of a function is named by the same string, made once; its name property is still its own to change.
    const char* program =
        "var out = [];"
        "function mk(i) { return function inner() { return i; }; }"
        "var fs = []; for (var k = 0; k < 5000; k++) fs.push(mk(k));"
        "out.push(fs[3].name, fs[4999].name, fs[10](), (() => 1).name, (function () {}).name);"
        "class K { static name2() {} } out.push(K.name, K.name2.name);"
        "var anon = function () {}; out.push(anon.name); var f2 = function named() {}; out.push(f2.name);"
        "fs[0].name = 'x'; out.push(fs[0].name, fs[1].name, Object.getOwnPropertyDescriptor(fs[1], 'name').configurable);"
        "Object.defineProperty(fs[2], 'name', {value: 'changed'}); out.push(fs[2].name, fs[5].name);"
        "async function af() {} function* gf() {} out.push(af.name, gf.name);"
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
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("inner inner 10   K name2 anon named inner inner true changed inner af gf"));
    }
}

TEST(functionsTakeTheNameOfAComputedKeyOrAnAccessor)
{
    // SetFunctionName: a method, accessor or anonymous function under a computed key is named by the key (a symbol's in
    // brackets, an accessor's after get or set); a class with a static name method keeps that.
    const char* program =
        "var s = Symbol('q'), e = Symbol(), out = [];"
        "var o = {['a' + 1]() {}, [s]() {}, [e]() {}, ['f']: function () {}, ['ar']: () => 1, ['n']: function named() {}, get ['g' + 1]() {}, set ['g' + 1](v) {}, [2]: class {}, ['k']: class { static name() {} }};"
        "var d = Object.getOwnPropertyDescriptor(o, 'g1');"
        "out.push(o.a1.name, o[s].name, o[e].name, o.f.name, o.ar.name, o.n.name, d.get.name, d.set.name, o[2].name, typeof o.k.name);"
        "class C { ['m' + 2]() {} static get ['s' + 3]() {} ['x'] = function () {}; static ['y'] = () => 0; }"
        "out.push(C.prototype.m2.name, Object.getOwnPropertyDescriptor(C, 's3').get.name, new C().x.name, C.y.name);"
        "out.join(\",\")";
    for (int mode = 0; mode < 3; ++mode) {
        script::Context::Options options;
        if (mode == 0)
            options.jit.mode = script::JitOptions::Mode::Off;
        else if (mode == 1)
            options.jit.threshold = 1;
        else
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("a1,[q],,f,ar,named,get g1,set g1,2,function,m2,get s3,x,y"));
    }
}

TEST(aFinallyWithValuesUnderItRunsInNativeCode)
{
    // A try/finally inside a switch or a for-in has values under it on the stack: each way into the finally brings them
    // and each way back finds them; a JumpSub after a throw is never taken.
    const char* program =
        "var out = [], log = [];"
        "function sw(x) { switch (x) { case 1: try { log.push('t1'); return 'r1'; } finally { log.push('f1'); } case 2: try { log.push('t2'); break; } finally { log.push('f2'); } default: try { if (x > 5) throw new Error('big'); } catch (e) { log.push('c'); } finally { log.push('fd'); } } return 'end' + x; }"
        "function forin(o) { var s = ''; for (var k in o) { try { if (k === 'b') continue; if (k === 'd') break; s += k; } finally { s += '.'; } } return s; }"
        "function nested(n) { var t = 0; for (var i = 0; i < n; i++) { switch (i % 3) { case 0: try { t += 1; } finally { t += 10; } break; case 1: try { try { t += 2; if (i % 7 == 1) throw i; } finally { t += 20; } } catch (e) { t += 100; } break; default: t += 3; } } return t; }"
        "function dead(x) { switch (x) { case 1: try { throw \"d\"; } finally { log.push(\"fd2\"); } case 2: return 2; } }"
        "function throwsThrough(x) { switch (x) { case 1: try { throw 'boom'; } finally { log.push('ft'); } } }"
        "for (var k = 0; k < 3000; k++) { out[0] = sw(k % 8); out[1] = forin({a: 1, b: 2, c: 3, d: 4, e: 5}); out[2] = nested(50); out[4] = dead(2); try { dead(1); } catch (e) { out[5] = e; } try { throwsThrough(1); } catch (e) { out[3] = e; } }"
        "out.push(log.slice(-6).join(''), log.length);"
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
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("end7 a..c.. 909 boom 2 d fd2ftcfdfd2ft 10500"));
    }
}

TEST(aForOfWithReturnAndContinueKeepsItsIteratorInNativeCode)
{
    // A for-of's continue polls inside its try, before the loop head's join moves the iterator to registers of its own.
    const char* program =
        "function verify(nodes, set) {"
        "    let preps = [];"
        "    for (let n of nodes) { if (n > 2) preps.push(n); }"
        "    for (let p of preps) { if (p > 100) return {result: false}; }"
        "    let c = 0;"
        "    for (let a of set) { if (a < 0) return {result: false, why: 'neg'}; if (a & 1) continue; c++; }"
        "    return {result: true, c};"
        "}"
        "var r, s = new Set([1, 2, 3, 4]); for (var i = 0; i < 5000; i++) r = verify([1, 2, 3, 4, 5], s);"
        "JSON.stringify(r)";
    for (int mode = 0; mode < 3; ++mode) {
        script::Context::Options options;
        if (mode == 0)
            options.jit.mode = script::JitOptions::Mode::Off;
        else if (mode == 1)
            options.jit.threshold = 1;
        else
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("{\"result\":true,\"c\":2}"));
    }
}

TEST(aLoopChecksItsTypedArraysOnceAndStillSeesThemReplaced)
{
    // A loop over global typed arrays checks each once ahead of it; replaced by another kind, a plain array or from a
    // call inside the loop, the access finds out.
    const char* program =
        "var out = [];"
        "var buf = new ArrayBuffer(4096), heapU16 = new Uint16Array(buf), heap16 = new Int16Array(buf);"
        "for (var i = 0; i < 2048; i++) heapU16[i] = i;"
        "function sum(n) { var s = 0; for (var k = 0; k < n; k++) { s = (s + heapU16[k & 1023]) | 0; heap16[(k & 511) + 1024] = k; } return s; }"
        "function swap() { heapU16 = new Uint8Array(4096); }"
        "function mixed(n) { var s = 0; for (var k = 0; k < n; k++) { if (k == 500) swap(); s = (s + heapU16[k & 1023]) | 0; } return s; }"
        "var t = 0; for (var r = 0; r < 300; r++) t = (t + sum(2000)) | 0; out.push(t);"
        "var saved = heapU16; heapU16 = new Float64Array(2048); heapU16[3] = 0.5; out.push(sum(4));"
        "heapU16 = [10, 20, 30, 40]; out.push(sum(4)); heapU16 = saved;"
        "out.push(mixed(1000)); heapU16 = saved;"
        "var det = new ArrayBuffer(64), view = new Uint16Array(det); heapU16 = view; out.push(sum(8));"
        "if (typeof structuredClone === 'function') { try { structuredClone(det, { transfer: [det] }); } catch (e) {} }"
        "out.push(sum(3)); heapU16 = saved;"
        "for (var r = 0; r < 200; r++) t = (t + sum(1500)) | 0; out.push(t, heap16[1100]);"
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
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("299872800 0 100 124750 0 0 427238000 1100"));
    }
}

TEST(smallFunctionsRunInPlaceAndGiveWayWhenTheirGuessesFail)
{
    // Small callees run inside their caller's optimized code; another callee, an overflow, a string or a missing argument
    // sends the call back to the interpreter, with the caller as it was.
    const char* program =
        "var out=[];"
        "function mk(){var c=0;return function(d){c+=d;return c;};}"
        "function k1(n,f){var s=0;for(var i=0;i<n;i++){s=f(i&1);}return s;}"
        "var f=mk(); out.push(k1(5000,f));"
        "out.push(k1(10, function(d){ return \"x\"+d; }));"
        "var g=mk(); out.push(k1(5000,g));"
        "var h=mk(); h(2147483000); out.push(k1(3000,h));"
        "var s=mk(); s(\"str\"); out.push(k1(5,s));"
        "class P{constructor(x){this.x=x;} get2(o){return this.x*o.x;} }"
        "function k2(n,a,b){var t=0;for(var i=0;i<n;i++) t+=a.get2(b); return t;}"
        "var a=new P(3), b=new P(4); out.push(k2(5000,a,b));"
        "out.push(k2(3,a,{x:0.5})); out.push(k2(3,a,{y:1,x:\"7\"})); out.push(k2(2,a,{x:-0}).toString());"
        "out.push(1/k2(1,new P(0),new P(-5)));"
        "var big=new P(1<<20); out.push(k2(2,big,big));"
        "function sl(){ return this === undefined ? \"u\" : typeof this; }"
        "function k3(n){ var r; for (var i=0;i<n;i++) r=sl(); return r; }"
        "out.push(k3(5000));"
        "function add3(a,b,c){ return a+b+(c===undefined?100:c); }"
        "function k4(n){ var t=0; for (var i=0;i<n;i++) t+=add3(i,1); return t; }"
        "out.push(k4(5000));"
        "function id(x){ return x; }"
        "function k5(n,v){ var r; for (var i=0;i<n;i++) r=id(v); return r; }"
        "out.push(k5(5000,{q:1}).q, k5(10,\"s\"), k5(10,1.5));"
        "var o2={v:1, inc(){ this.v = this.v + 1; return this.v; }};"
        "function k6(n){ var t=0; for (var i=0;i<n;i++) t+=o2.inc(); return t; }"
        "out.push(k6(5000), o2.v);"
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
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("2500 x1 2500 2147484500 0str01010 60000 4.5 63 0 Infinity 2199023255552 object 13002500 1 s 1.5 12507500 5001"));
    }
}

TEST(gettersAndSuperReadsFromCompiledCode)
{
    // Getters are called straight from compiled code and `super.x` reads are cached by slot: throwing getters, getters that
    // replace themselves, changed prototypes and deep recursion behave as in the interpreter.
    const char* program =
        "var out=[];"
        "class A{constructor(v){this.v=v;} get g(){ if (this.v===7) throw new Error(\"seven\"); return this.v*2; }}"
        "function run(o){ var s=0; for (var i=0;i<20;i++) s+=o.g; return s; }"
        "var a=new A(3); for (var k=0;k<300;k++) run(a);"
        "out.push(run(a));"
        "try { run(new A(7)); } catch(e){ out.push(e.message); }"
        "Object.defineProperty(A.prototype, \"g\", {get(){ return 100; }, configurable:true});"
        "out.push(run(a));"
        "var deep = { get d(){ return this.d + 1; } };"
        "function rd(o){ return o.d; }"
        "try { rd(deep); } catch(e) { out.push(e instanceof RangeError); }"
        "class B{ get h(){ var x = 1; Object.defineProperty(B.prototype, \"h\", {value: 5}); return x; } }"
        "function rh(o){ var s=0; for (var i=0;i<3;i++) s+=o.h; return s; }"
        "for (var k=0;k<200;k++) rh(new B());"
        "out.push(rh(new B()));"
        "class P{ m(){ return 1; } } class Q extends P{ m(){ return super.m()+10; } }"
        "var q=new Q(); var t=0; for (var k=0;k<5000;k++) t+=q.m();"
        "P.prototype.m = function(){ return 2; }; t += q.m();"
        "Object.setPrototypeOf(Q.prototype, { m(){ return 3; } }); t += q.m();"
        "out.push(t);"
        "var obj = { __proto__: { x: 1 }, f(){ return super.x; } }; var u=0; for (var k=0;k<3000;k++) u+=obj.f();"
        "Object.getPrototypeOf(obj).x = 5; u+=obj.f(); out.push(u);"
        "out.join()";
    for (int mode = 0; mode < 3; ++mode) {
        script::Context::Options options;
        if (mode == 0)
            options.jit.mode = script::JitOptions::Mode::Off;
        else if (mode == 1)
            options.jit.threshold = 1;
        else
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("120,seven,2000,true,15,55025,3005"));
    }
}

TEST(methodsGettersAndSuperCallsInlineInsideEachOther)
{
    // A method that calls `super.add` and a getter run inside their caller, the one inside the other; replacing the getter,
    // the method on the prototype or the prototype itself is noticed.
    const char* program =
        "var out=[];"
        "class V{constructor(x,y){this.x=x;this.y=y;}add(o){return this.x*o.x+this.y*o.y;}get m(){return this.x;}}"
        "class W extends V{add(o){return super.add(o)+1;}}"
        "function kernel(n,a,b){var s=0;for(var i=0;i<n;i++){s+=a.add(b);s+=b.add(a);s+=a.m;}return s;}"
        "var a=new V(1,2), b=new W(3,4);"
        "out.push(kernel(5000,a,b));"
        "Object.defineProperty(V.prototype,\"m\",{get(){return 1000;},configurable:true}); out.push(kernel(2,a,b));"
        "V.prototype.add=function(o){return -1;}; out.push(kernel(2,a,b));"
        "Object.setPrototypeOf(W.prototype,{add(o){return 50;}}); out.push(kernel(2,a,b));"
        "class X{ get p(){ return this.q * 2; } constructor(){ this.q = 1; } }"
        "function kx(n,o){ var s=0; for (var i=0;i<n;i++) s+=o.p; return s; }"
        "var xo=new X(); out.push(kx(5000,xo)); xo.q=1.5; out.push(kx(3,xo)); xo.q=\"s\"; out.push(kx(2,xo));"
        "var yo=Object.create(xo); yo.q=7; out.push(kx(3,yo));"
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
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("120000 2046 1998 2100 10000 9 NaN 42"));
    }
}

TEST(callsOfGlobalFunctionsFromOptimizedCode)
{
    // A global function called from optimized code is checked at the call and its frame pushed from constants; replacing
    // the function, a throw, running out of stack and an exit between the read of the global and the call all behave.
    const char* program =
        "var out=[];"
        "function sq(x){ return x*x; }"
        "function k1(n){ var s=0; for (var i=0;i<n;i++){ s=(s+sq(i&7))|0; if (i===3000) sq=function(x){return -x;}; } return s; }"
        "out.push(k1(6000));"
        "function thr(x){ if (x===777) throw new Error(\"e\"+x); return x; }"
        "function k2(n){ var s=0; for (var i=0;i<n;i++) s+=thr(i); return s; }"
        "try { k2(1000); } catch(e){ out.push(e.message); }"
        "function rec(n){ return n===0?0:1+rec(n-1); }"
        "try { out.push(rec(1e6)); } catch(e){ out.push(e instanceof RangeError); }"
        "out.push(rec(400));"
        "function ov(x){ return x; }"
        "function k3(n){ var s=0, b=2147483000; for (var i=0;i<n;i++){ s+=ov(b+i); } return s; }"
        "out.push(k3(3000));"
        "var cnt=0; function g(){ cnt++; if (cnt===2000) { globalThis.g = function(){ return 100; }; } return 1; }"
        "function k4(n){ var s=0; for (var i=0;i<n;i++) s+=g(); return s; }"
        "out.push(k4(4000));"
        "function self(){ return this === undefined ? 1 : 2; }"
        "function k5(n){ var s=0; for (var i=0;i<n;i++) s+=self(); return s; }"
        "out.push(k5(3000));"
        "function one(x){ return 1; } var fn = one;"
        "function k6(n){ var s=0, b=2147482000; for (var i=0;i<n;i++){ if (i===1000) fn=function(x){return 2;}; s+=fn(b+i); } return s; }"
        "out.push(k6(3000));"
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
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("42000 e777 true 400 6442453498500 202000 6000 5000"));
    }
}

TEST(constructorCallsFromCompiledCode)
{
    // `new` of a compiled function pushes its frame from compiled code: results that are objects or not, derived classes,
    // `new.target`, a prototype that is not an object, a throw, an arrow and `arguments` all behave.
    const char* program =
        "var out=[];"
        "function P(x){ this.x=x; }"
        "function R(x){ this.x=x; return {y:x}; }"
        "function Q(x){ this.x=x; return 5; }"
        "function NT(){ this.t = new.target === NT; }"
        "class A{ constructor(v){ this.v=v; } }"
        "class B extends A{ constructor(v){ super(v*2); this.w=1; } }"
        "function T(x){ if (x===99999) throw new Error(\"bad\"+x); this.x=x; }"
        "function k(n){ var s=0; for (var i=0;i<n;i++){ s+=new P(i).x + new R(i).y + new Q(i).x + (new NT().t?1:0) + new A(i).v + new B(i).v + new T(i).x; } return s; }"
        "out.push(k(3000));"
        "P.prototype = 7; out.push(Object.getPrototypeOf(new P(1)) === Object.prototype);"
        "P.prototype = {z:3}; out.push(new P(1).z);"
        "try { k(1000); for (var i=0;i<1000;i++) new T(i===500?99999:i); } catch(e){ out.push(e.message); }"
        "function Sloppy(){ this.g = (this instanceof Sloppy); }"
        "var c=0; for (var i=0;i<3000;i++) if (new Sloppy().g) c++; out.push(c);"
        "var arrow = () => 1; try { for (var i=0;i<3000;i++) new arrow(); } catch(e){ out.push(e instanceof TypeError); }"
        "function Args(){ this.n = arguments.length; } var an=0; for (var i=0;i<3000;i++) an+=new Args(1,2).n; out.push(an);"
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
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("31492500 true 3 bad99999 3000 true 6000"));
    }
}

TEST(stringLengthsMethodsAndCharacterCodesFromCompiledCode)
{
    // Compiled code reads a string's length, the methods of String.prototype and `charCodeAt` itself: ropes, slices, wrong
    // indices, String objects and replaced or added methods behave.
    const char* program =
        "var out=[];"
        "function h(s){ var x=0; for (var i=0;i<s.length;i++) x=(x*31+s.charCodeAt(i))|0; return x; }"
        "var base=\"abcdefghij\"; var rope=\"\"; for (var i=0;i<50;i++) rope+=base;"
        "for (var k=0;k<200;k++) h(base);"
        "out.push(h(base), h(rope), h(rope.slice(3,40)), h(rope.substring(7)), h(\"\"));"
        "function at(s,i){ return s.charCodeAt(i); }"
        "for (var k=0;k<3000;k++) at(\"xyz\",1);"
        "out.push(at(\"xyz\",5), at(\"xyz\",-1), at(\"xyz\",1.5), at(new String(\"abc\"),1), at(\"é☃\",1));"
        "var sp=String.prototype.charCodeAt; String.prototype.charCodeAt=function(){ return 42; }; out.push(at(\"abc\",0)); String.prototype.charCodeAt=sp;"
        "function len(s){ return s.length; } for (var k=0;k<3000;k++) len(\"abcd\"); out.push(len(\"hello\"), len([1,2,3]), len({length:9}), len(new String(\"ab\")));"
        "function up(s){ return s.toUpperCase(); } for (var k=0;k<3000;k++) up(\"a\"); String.prototype.toUpperCase=function(){return \"Z\";}; out.push(up(\"q\"));"
        "String.prototype.newm = function(){ return this.length*2; }; function nm(s){ return s.newm(); } for (var k=0;k<3000;k++) nm(\"ab\"); out.push(nm(\"abc\"));"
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
        CHECK_EQ(ctx.eval(program, "<test>").toString(),
                 std::string("-634317659 1473919994 -362063818 -798229026 0 NaN NaN 121 98 9731 42 5 3 9 2 Z 6"));
    }
}

TEST(chainsOfReadsFromOptimizedCode)
{
    // `os[i & 3].x` and `a.b.c.d` pass their objects along without registers; a new shape, a missing element, a getter
    // for the global or an overflow beside the chain sends it back to the interpreter from its start.
    const char* program =
        "var out=[];"
        "var os=[{x:1},{y:0,x:2},{z:0,y:0,x:3},{w:0,z:0,y:0,x:4}];"
        "function k1(n){var s=0;for(var i=0;i<n;i++){s+=os[i&3].x;}return s;}"
        "out.push(k1(5000));"
        "os[2]={q:1,x:30}; out.push(k1(8));"
        "os[1]=undefined; try { k1(8); } catch(e){ out.push(e.constructor.name); }"
        "os=[{x:5}]; out.push(k1(1));"
        "var arr=[1,,3]; os=[{x:1},{x:2},{x:3},{x:4}];"
        "Object.defineProperty(globalThis, \"os2\", { get(){ return [{x:7},{x:7},{x:7},{x:7}]; }, configurable:true });"
        "function k2(n){var s=0;for(var i=0;i<n;i++){s+=os2[i&3].x;}return s;} out.push(k2(3000));"
        "var deep={a:{b:{c:{d:5}}}}; function k3(n){var s=0;for(var i=0;i<n;i++) s+=deep.a.b.c.d; return s;} out.push(k3(5000)); deep.a.b={c:{d:1}}; out.push(k3(3)); deep.a.b.c.d=\"z\"; out.push(k3(2));"
        "var big=[{x:2147483647}]; function k4(n){var s=0; for (var i=0;i<n;i++){ var j=(i+2147483640)|0; s+=big[0].x; } return s;} out.push(k4(5000));"
        "function k5(n,o){var s=0;for(var i=0;i<n;i++){ var t=i+2147483000; s+=o[0].x; } return s;} out.push(k5(3000,[{x:1}]));"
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
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("12500 74 TypeError 5 21000 25000 3 0zz 10737418235000 3000"));
    }
}

TEST(smallConstructorsRunInPlace)
{
    // `new T(a, b)` of a constructor that only stores into `this` makes the object in place; a new prototype, a setter on
    // it, a replaced constructor, constants, missing arguments and a constructor returning an object all behave.
    const char* program =
        "var out=[];"
        "function T(l,r){this.l=l;this.r=r;}"
        "function mk(n){ var t=null; for (var i=0;i<n;i++) t=new T(t,i); return t; }"
        "function len(t){ var c=0; while (t) { c+=t.r; t=t.l; } return c; }"
        "out.push(len(mk(5000)));"
        "T.prototype.sum=function(){ return this.r; }; out.push(mk(3).sum());"
        "T.prototype={kind:\"new\"}; out.push(mk(2).kind, Object.getPrototypeOf(mk(1))===T.prototype);"
        "Object.defineProperty(T.prototype, \"l\", {set(v){ out.push(\"setter\"); }, configurable:true}); var x=mk(1); out.push(x.hasOwnProperty(\"l\"));"
        "T.prototype={}; "
        "function U(a){ this.a=a; this.b=7; this.c=undefined; }"
        "function mku(n){ var s=0; for (var i=0;i<n;i++){ var u=new U(i); s+=u.a+u.b; } return s; } out.push(mku(5000), mku(3));"
        "function V(a,b){ this.a=a; this.b=b; } function mkv(n){ var r; for (var i=0;i<n;i++) r=new V(i); return r; } out.push(mkv(3000).b, \"b\" in mkv(2));"
        "var keep=T; function mkt(n){ var r; for (var i=0;i<n;i++) r=new T(i,i); return r; } mkt(3000); T=function(l,r){ this.z=1; }; out.push(mkt(2).z);"
        "function W(x){ this.x=x; return {w:1}; } function mkw(n){ var r; for (var i=0;i<n;i++) r=new W(i); return r; } out.push(mkw(3000).w);"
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
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("12497500 2 new true setter false 12532500 24  true 1 1"));
    }
}

TEST(aCopyWithCallsRunInPlaceKeepsWhatItsCalleesNotedOfTheirElementReads)
{
    // A method with no element read of its own takes in one that reads o[k] by name, and then one that reads a[i] of
    // an array. The copy keeps what each read noted (without the note, its loop checked that o is an array, left the
    // code each time, and was compiled again).
    js::Context ctx;
    const char* program =
        "class W { constructor() { this.n = 0; }"
        "  val(x) { if (typeof x === 'number') this.n += x & 3; else this.keys(x); }"
        "  keys(v) { const keys = Object.keys(v);"
        "    for (let i = 0; i < keys.length; i++) { const k = keys[i]; this.n += v[k] === 7 ? 2 : 1; } } }"
        "var w = new W(); for (var i = 0; i < 30000; i++) w.val({ v: i, s: 'payload' });"
        "w.n";
    CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("60001"));
    CHECK_EQ(ctx.eval("for (var i = 0; i < 30000; i++) w.val([i, 7, 'x']); w.n", "<test>").toString(), std::string("180002"));
}

TEST(aLoopDoesNotTakeItsObjectForAStringBecauseOfAReadThatHasNotRun)
{
    // A loop with a read of `this.at` on a path that has not run: String.prototype has an `at` too, but the loop does
    // not check on the way in that `this` is a string (the check failed every time, and the code was compiled again).
    // A loop that reads `s.at` of a string, and the path once it runs, give what they should.
    js::Context ctx;
    const char* program =
        "class W { constructor() { this.at = 0; this.size = 1e9; }"
        "  put(list) { for (let i = 0; i < list.length; i++) {"
        "    if (list[i] > this.size) this.size = this.at + list[i]; this.at = (list[i] + i) & 1023; } return this.at; } }"
        "function chars(s) { let t = 0; for (let i = 0; i < s.length; i++) t += s.at(i).charCodeAt(0); return t; }"
        "var w = new W(), t = 0; for (var k = 0; k < 20000; k++) t += w.put([k, 2, 3]) + chars('abc');"
        "t";
    CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("5980000"));
    CHECK_EQ(ctx.eval("w.size = 1; w.put([5, 2, 3]) + ',' + w.size", "<test>").toString(), std::string("5,10"));
}

TEST(inlinedCallsReadTheirArgumentsWhereTheyAre)
{
    // The callee, `this` and the arguments of an inlined call are not copied into its registers; another callee, a
    // replaced method, another receiver or argument, and `this` read after the call all behave.
    const char* program =
        "var out=[];"
        "function mk(){var c=0;return function(d){c+=d;return c;};}"
        "function k1(n,f,g){var s=0;for(var i=0;i<n;i++){s=f(i&1)+g(1);}return s;}"
        "out.push(k1(5000,mk(),mk())); out.push(k1(3,mk(),function(d){return \"s\"+d;}));"
        "class P{constructor(x){this.x=x;} m(o){return this.x+o;}}"
        "function k2(n,a){var t=0;for(var i=0;i<n;i++){t+=a.m(i);}return t;}"
        "var a=new P(2); out.push(k2(5000,a)); P.prototype.m=function(o){return -o;}; out.push(k2(3,a));"
        "out.push(k2(3,{x:1,m(o){return 100;}}), k2(2,new P(1.5)));"
        "function k3(n,a){var t=0;for(var i=0;i<n;i++){t+=a.m(i); t+=a.x;}return t;} P.prototype.m=function(o){return this.x*o;};"
        "out.push(k3(4000,new P(3)), k3(2,new P(\"q\")));"
        "function k4(n,o){ var r=0; for (var i=0;i<n;i++){ var self=o; r+=self.m(1); r+=self.x; } return r; } out.push(k4(3000,new P(2)));"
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
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("7500 1s1 12507500 -3 300 -1 24006000 NaNqNaNq 12000"));
    }
}

TEST(pushAndPopFromCompiledCode)
{
    // `push` and `pop` on a plain array are done by compiled code; frozen and non-extensible arrays, holes, array-likes,
    // a replaced `push` and arrays of objects behave as in the interpreter.
    const char* program =
        "var out=[];"
        "function k(n){ var a=[]; for (var i=0;i<n;i++) a.push(i%3?i:\"s\"+i); var s=0; while (a.length){ var v=a.pop(); s+= typeof v===\"number\"? v : v.length; } return s; }"
        "out.push(k(5000));"
        "var fr=Object.freeze([1,2]); try { fr.push(3); } catch(e){ out.push(e.constructor.name); } try { fr.pop(); } catch(e){ out.push(e.constructor.name); }"
        "var ne=[1,2]; Object.preventExtensions(ne); try { ne.push(3); } catch(e){ out.push(e.constructor.name); } out.push(ne.pop(), ne.length);"
        "var h=[1,,3]; out.push(h.pop(), h.pop(), h.pop(), h.length);"
        "Array.prototype[1]=\"P\"; var h2=[1,,3]; h2.pop(); out.push(h2.pop()); delete Array.prototype[1];"  // (a hole read through the prototype)
        "var al={length:2,0:\"a\",1:\"b\"}; out.push(Array.prototype.pop.call(al), al.length);"
        "var nums=[]; for (var i=0;i<3000;i++) nums.push(i*0.5); out.push(nums.length, nums[2999]);"
        "function p2(a,v){ return a.push(v); } var arr=[]; for (var i=0;i<3000;i++) p2(arr,i); out.push(p2(arr,\"x\"), arr.length);"
        "var saved=Array.prototype.push; Array.prototype.push=function(){ return -1; }; out.push(p2([],1)); Array.prototype.push=saved;"
        "var t=[]; for (var i=0;i<100;i++) t.push({i:i}); var c=0; while (t.length) c+=t.pop().i; out.push(c);"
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
        CHECK_EQ(ctx.eval(program, "<test>").toString(),
                 std::string("8339630 TypeError TypeError TypeError 2 1 3  1 0 P b 1 3000 1499.5 3001 3001 4950"));
    }
}

TEST(aProductOfInt32sThatIsANegativeZeroLeavesTheInt32s)
{
    // `a * b` of int32s that is zero is -0 when either operand is negative, whether the operands are in registers or not.
    const char* program =
        "function f(a,b){ var s=0; for (var i=0;i<3000;i++){ var x = a*b; s += 1/x; } return s; }"
        "var r1 = [f(-5,0), f(5,0), f(0,-5), f(-3,2)].join(\" \");"
        "function g(n){ var s=0; var a=-1,b=0,c=0,d=0,e=0,f1=0,g1=0,h=0,j=0; for (var i=0;i<n;i++){ a=-((i&3)+1); b+=a; c+=b; d+=c; e+=d; f1+=e; g1+=f1; h+=g1; var z = a*j; s += 1/z; } return [s, h]; }"
        "r1 + \" \" + g(100).join(\",\")";
    for (int mode = 0; mode < 3; ++mode) {
        script::Context::Options options;
        if (mode == 0)
            options.jit.mode = script::JitOptions::Mode::Off;
        else if (mode == 1)
            options.jit.threshold = 1;
        else
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(),
                 std::string("-Infinity Infinity -Infinity -500.0000000000219 -Infinity,-58855775225"));
    }
}

TEST(storesIntoHolesAndTypedArraysFromCompiledCode)
{
    // A store into a hole of a plain array skips the prototype chain only while no prototype has an index property; typed
    // array stores convert, wrap and ignore what is out of range.
    const char* program =
        "var log = [];"
        "var b = new Array(5); function fill(a) { for (var i = 0; i < a.length; i++) a[i] = i; return a; }"
        "for (var k = 0; k < 3000; k++) fill(new Array(8));"
        "Object.defineProperty(Object.prototype, 2, { set(v) { log.push(\"o\" + v); }, configurable: true });"
        "var r1 = fill(new Array(5)).join();"
        "delete Object.prototype[2];"
        "Object.defineProperty(Array.prototype, 3, { set(v) { log.push(\"a\" + v); }, configurable: true });"
        "var r2 = fill(new Array(5)).join();"
        "delete Array.prototype[3]; Array.prototype.length = 0;"
        "var r3 = fill(new Array(5)).join();"
        "var e = new Float64Array(4), u = new Uint8Array(4), q = new Int32Array(4);"
        "function put(t, v) { for (var i = -1; i <= t.length; i++) t[i] = v; var s = 0; for (var i = 0; i < t.length; i++) s += t[i]; return s; }"
        "for (var k = 0; k < 3000; k++) { put(e, 1.5); put(u, 300); put(q, 7); }"
        "[r1, r2, r3, log.join(), put(e, 0.25), put(u, 257), put(q, 2.5e9), put(q, -3)].join(\" \")";
    for (int mode = 0; mode < 3; ++mode) {
        script::Context::Options options;
        if (mode == 0)
            options.jit.mode = script::JitOptions::Mode::Off;
        else if (mode == 1)
            options.jit.threshold = 1;
        else
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("0,1,,3,4 0,1,2,,4 0,1,2,3,4 o2,a3 1 4 -7179869184 -12"));
    }
}

TEST(aLocalGivenOnlyNumbersStaysANumberAndFindsOutOtherwise)
{
    // A local the interpreter has only ever given numbers is a number in native code even where what is stored has no
    // known kind: a string, an object, -0, a fraction or one too large for an int32 later bails, and is right.
    const char* program =
        "var out = [], arr = [1, 2, 3, {}, 'x', 2.5, -0, 1e10, NaN];"
        "function f(a, n) { var r, s = 0, z; for (var i = 0; i < n; i++) { r = a[i % 3]; s = (s + r) | 0; } z = a[(n % 9)]; r = z; return [s, typeof r, 1 / r]; }"
        "for (var k = 0; k < 3000; k++) out[0] = f(arr, 50).join();"
        "for (var k = 4; k < 9; k++) out.push(f(arr, k + 9 * 3).join());"
        "var t = 0; function g(o) { var x, y = 0; for (var i = 0; i < 100; i++) { x = o.v; y = (y + x) | 0; } return y + '/' + x; }"
        "for (var k = 0; k < 2000; k++) t = g({v: k & 7}); out.push(t, g({v: 'q'}), g({v: 1.5}), g({v: -0}), g({}));"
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
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("99,number,0.4 61,string,NaN 63,number,0.4 66,number,-Infinity 67,number,1e-10 69,number,NaN 700/7 0/q 100/1.5 0/0 0/undefined"));
    }
}

TEST(typeofAndNamesCompareByPointerInNativeCode)
{
    // Strict equality with a string constant: another interned string is equal only if it is the same; no string at all
    // is not equal; a string made at run time is compared by its text.
    const char* program =
        "var out = [];"
        "function kind(x) { switch (typeof x) { case 'undefined': return 0; case 'object': return x ? 1 : 2; case 'number': return 3; case 'string': return 4; case 'boolean': return 5; case 'function': return 6; default: return 7; } }"
        "function nm(s) { if (s === 'alpha') return 1; if (s !== 'beta') return 2; return 3; }"
        "var t = 0; for (var i = 0; i < 20000; i++) t += kind([1, 'a', null, {}, undefined, true, kind, Symbol()][i & 7]) + nm(['alpha', 'beta', 'gam' + 'ma', 'al' + 'pha', 5, null][i % 6]);"
        "out.push(t, nm('al' + 'pha'), nm('be' + 'ta'), nm(1), kind(1n));"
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
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("106667 1 3 2 7"));
    }
}

TEST(polymorphicReadsAndPrototypeMethodsFromCompiledCode)
{
    // Objects of one shape with different numbers of inline slots, a prototype that grows and whose method and getter are
    // replaced under compiled callers, receivers of a few shapes, and a receiver register written after its method read.
    const char* program =
        "var out = [];"
        "function P(x, y) { this.x = x; this.y = y; }"
        "function mkLit(x, y) { var o = {}; o.x = x; o.y = y; return o; }"
        "function sum(o) { return o.x + o.y; }"
        "var s = 0; for (var i = 0; i < 20000; i++) s += sum(new P(i, 1));"
        "for (var i = 0; i < 20000; i++) s += sum(i & 1 ? new P(i, 2) : mkLit(i, 3)); out.push(s);"
        "class A { constructor(v) { this.v = v; } f() { return this.v + 1; } get g() { return this.v * 2; } }"
        "class B extends A { f() { return super.f() + 10; } }"
        "function run(a, b, n) { var t = 0; for (var i = 0; i < n; i++) t += a.f() + b.f() + a.g; return t; }"
        "var a = new A(1), b = new B(2); out.push(run(a, b, 50000));"
        "for (var k = 0; k < 20; k++) A.prototype['p' + k] = k; out.push(run(a, b, 50000));"
        "A.prototype.f = function () { return 100; }; out.push(run(a, b, 50000));"
        "Object.defineProperty(A.prototype, 'g', { get() { return -1; }, configurable: true }); out.push(run(a, b, 50000));"
        "function Q(a) { this.a = a; this.b = a; } function R(a) { this.z = 0; this.a = a; this.b = a; }"
        "function dot(p, q) { return p.a * q.a + p.b * q.b + p.a; }"
        "var qs = [new Q(1), new R(2), new Q(3), new R(4)], u = 0;"
        "for (var i = 0; i < 100000; i++) u += dot(qs[i & 3], qs[(i + 1) & 3]); out.push(u);"
        "qs.push({ a: 5, b: 6 }); qs.push({ b: 7, a: 8 });"
        "for (var i = 0; i < 100000; i++) u += dot(qs[i % 6], qs[(i + 1) % 6]); out.push(u);"
        "function W() { this.k = 1; } W.prototype.m = function () { return this.k; };"
        "function sk(n) { var w = new W(), t = 0; for (var i = 0; i < n; i++) { t += w.m(); if (i == n - 2) w = { k: 5, m: function () { return this.k * 2; } }; } return t; }"
        "out.push(sk(30000), sk(30000));"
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
        CHECK_EQ(ctx.eval(program, "<test>").toString(),
                 std::string("400050000 850000 850000 10600000 10450000 1450000 4849958 30009 30009"));
    }
}

TEST(logicalOperatorsInTestsAreControlFlow)
{
    // `&&`, `||` and `!` in the test of a loop (made at its top and its bottom), an `if`, and a conditional: what is
    // evaluated, in which order, and where it goes.
    const char* program =
        "var out = [];"
        "function f(a, b, c) { var n = 0; while (a < 10 && (b > 0 || c)) { a++; if (!(a & 1) || !c) n += a; else if (!(b && c)) n -= 1; b--; } return n; }"
        "out.push(f(0, 5, 0), f(0, 5, 1), f(0, 0, 1), f(3, 2, ''), f(0, 20, 'x'));"
        "var k = 0; do { k++; } while (!(k >= 5) && k !== 3 || k < 2); out.push(k);"
        "for (var i = 0, s = 0; i < 10 && !(s > 20) || i == 0; i++) s += i; out.push(i, s);"
        "var side = []; function t(v) { side.push(v); return v; }"
        "if (t(0) || t(null) || !t(1) && t(2)) out.push('y'); else out.push('n');"
        "while (t(1) && !t(0) && t(false)) {}"
        "out.push(side.join(','), (0 || !1) ? 1 : 2, !(1 && 0) ? 3 : 4);"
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
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("15 30 29 9 30 3 7 21 n 0,,1,1,0,false 2 3"));
    }
}

TEST(arrayLiteralsMadeInCompiledCode)
{
    // Literals of a few elements made in place (numbers, strings, objects, holes, spread), then grown, sorted and kept.
    const char* program =
        "var out=[]; "
        "function mk(i){ return [i, i+0.5, 'x'+i, [i], {v:i}, null, undefined, i]; } "
        "function sm(i){ return [i]; } "
        "function two(a,b){ return [a,b]; } "
        "function holes(i){ return [i,,i]; } "
        "function sp(a){ return [0, ...a, 9]; } "
        "var t=0, keep=[]; "
        "for (var i=0;i<30000;i++){ var a=mk(i), b=sm(i), c=two(i,'s'), d=holes(i), e=sp(b); t+=a.length+b[0]+c.length+d.length+(1 in d?1:0)+e.length; if(i%5000==0) keep.push(a,b,c,d,e); } "
        "out.push(t, JSON.stringify(keep.slice(0,5))); "
        "var n=two(3,1); n.sort(); var m=two('b',2); m.sort(); var q=two(10,9); q.sort(function(x,y){return x-y;}); "
        "out.push(n.join(), m.join(), q.join()); "
        "var w=two(1,{}); w.sort(function(x,y){return 0;}); out.push(typeof w[1]); "
        "var big=[]; for (var i=0;i<20000;i++){ var z=sm(i); z.push(i,i,i,i,i); big.push(z); } out.push(big[19999].length, big[123][5]); "
        "out.join(' | ') ";
    for (int mode = 0; mode < 3; ++mode) {
        script::Context::Options options;
        if (mode == 0)
            options.jit.mode = script::JitOptions::Mode::Off;
        else if (mode == 1)
            options.jit.threshold = 1;
        else
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("450465000 | [[0,0.5,\"x0\",[0],{\"v\":0},null,null,0],[0],[0,\"s\"],[0,null,0],[0,0,9]] | 1,3 | 2,b | 9,10 | object | 6 | 123"));
    }
}

TEST(stringsAppendedInPlaceAndCharactersMadeInCompiledCode)
{
    // `s += t` copies into a string only its register holds; a string kept elsewhere, interned or appended to itself is
    // left as it was. `String.fromCharCode` of a character below 256 is the string the VM keeps for it.
    const char* program =
        "var out=[]; "
        "function f(n){var s=\"\", keep=[]; for(var i=0;i<n;i++){ s+=String.fromCharCode(97+i%26); if(i%50==0){ keep.push(s); } if(i%77==0) s+=s.length; if(i%91==0){ var t=s; s+=\"!\"; keep.push(t); } } return [s.length, keep.length, keep[3], keep[keep.length-1].length, s.slice(-10)];} "
        "out.push(f(3000).join(',')); "
        "function g(){ var a=\"ab\", b=a; for (var i=0;i<100;i++){ a+=\"c\"; } return [a.length, b, a===b]; } "
        "out.push(g().join(',')); "
        "function h(){ var s=\"x\"; for (var i=0;i<12;i++) s+=s; return s.length; } out.push(h()); "
        "function k(){ var s=\"pre\"; var o={}; for (var i=0;i<300;i++){ s+=(i&1?\"y\":String.fromCharCode(i)); o[s.slice(0,4)]=1; } return [s.length, Object.keys(o).length, s.charCodeAt(100)]; } "
        "out.push(k().join(',')); "
        "function m(){ var s=\"\"; for (var i=0;i<1000;i++){ s+=String.fromCharCode(i*7); } var c=0; for (var i=0;i<s.length;i++) c=(c*31+s.charCodeAt(i))|0; return c; } "
        "out.push(m()); "
        "var lit=\"hello\"; function q(){ var s=lit; for (var i=0;i<40;i++) s+=\"!\"; return [s.length, lit]; } out.push(q().join(',')); "
        "out.join(' | ') ";
    for (int mode = 0; mode < 3; ++mode) {
        script::Context::Options options;
        if (mode == 0)
            options.jit.mode = script::JitOptions::Mode::Off;
        else if (mode == 1)
            options.jit.threshold = 1;
        else
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("3173,93,a1!bcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyz80abcdefghijklmn,3124,abcdefghij | 102,ab,false | 4096 | 303,1,121 | -356477524 | 45,hello"));
    }
}

TEST(jsonParseMakesObjectsAlongKnownShapesAndReadsShortDecimalsExactly)
{
    // Repeated names, names that are array indexes, `__proto__` as an own name, objects of many and few properties; and
    // decimals read without the library that must be what it would read.
    const char* program =
        "var out=[]; "
        "var docs=['{\"a\":1,\"b\":2,\"a\":3}','{\"b\":1,\"a\":2,\"1\":3,\"0\":4,\"01\":5,\"x\":{\"a\":1,\"b\":2,\"a\":5}}','{\"__proto__\":{\"p\":1},\"q\":2}','[{\"a\":1,\"b\":2,\"c\":3,\"d\":4,\"e\":5,\"f\":6,\"g\":7,\"h\":8,\"i\":9,\"j\":10},{\"a\":1},{}]','{\"a\":-0.0,\"b\":1.25e2,\"c\":\"\\\\u0041\\\\n\",\"d\":[1,2,{\"z\":null}],\"e\":true,\"f\":false}']; "
        "for (var r=0;r<3;r++) for (var k=0;k<docs.length;k++){ var v=JSON.parse(docs[k]); out.push(JSON.stringify(v), Object.keys(v).join(','), Object.getPrototypeOf(v)===Object.prototype); if (v.__proto__ && v.q) out.push(v.p===undefined, Object.getOwnPropertyNames(v).join(',')); } "
        "var big='['; for (var i=0;i<300;i++) big+=(i?',':'')+'{\"id\":'+i+',\"k'+(i%7)+'\":'+(i*0.25)+',\"s\":\"'+i+'\"}'; big+=']'; "
        "var a=JSON.parse(big), t=0; for (var i=0;i<a.length;i++) t+=a[i].id+(a[i]['k'+(i%7)]||0); out.push(t, JSON.stringify(a[299])); "
        "out.join(' | ') ";
    const char* numbers =
        "var xs=[\"0.1\",\"0.5\",\"-0.0\",\"12.5\",\"3.14159265358979\",\"123456789012345\",\"1234567890123456\",\"0.000000000000001\",\"99999.99999\",\"1e5\",\"-1.5e-3\",\"0.30000000000000004\",\"9007199254740993\",\"1.7976931348623157e308\",\"5e-324\",\"-12345.678901234\",\"100.0\",\"0\",\"-0\",\"4294967296.5\"]; "
        "var out=[]; for (var k=0;k<xs.length;k++){ var v=JSON.parse(xs[k]); out.push(String(v), Object.is(v,-0)); } "
        "var r=0; for (var i=0;i<20000;i++){ r+=JSON.parse((i*0.37).toFixed(5)) } out.push(r); "
        "out.join(' ') ";
    for (int mode = 0; mode < 2; ++mode) {
        script::Context::Options options;
        if (mode == 0)
            options.jit.mode = script::JitOptions::Mode::Off;
        else
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("{\"a\":3,\"b\":2} | a,b | true | {\"0\":4,\"1\":3,\"b\":1,\"a\":2,\"01\":5,\"x\":{\"a\":5,\"b\":2}} | 0,1,b,a,01,x | true | {\"__proto__\":{\"p\":1},\"q\":2} | __proto__,q | true | true | __proto__,q | [{\"a\":1,\"b\":2,\"c\":3,\"d\":4,\"e\":5,\"f\":6,\"g\":7,\"h\":8,\"i\":9,\"j\":10},{\"a\":1},{}] | 0,1,2 | false | {\"a\":0,\"b\":125,\"c\":\"A\\n\",\"d\":[1,2,{\"z\":null}],\"e\":true,\"f\":false} | a,b,c,d,e,f | true | {\"a\":3,\"b\":2} | a,b | true | {\"0\":4,\"1\":3,\"b\":1,\"a\":2,\"01\":5,\"x\":{\"a\":5,\"b\":2}} | 0,1,b,a,01,x | true | {\"__proto__\":{\"p\":1},\"q\":2} | __proto__,q | true | true | __proto__,q | [{\"a\":1,\"b\":2,\"c\":3,\"d\":4,\"e\":5,\"f\":6,\"g\":7,\"h\":8,\"i\":9,\"j\":10},{\"a\":1},{}] | 0,1,2 | false | {\"a\":0,\"b\":125,\"c\":\"A\\n\",\"d\":[1,2,{\"z\":null}],\"e\":true,\"f\":false} | a,b,c,d,e,f | true | {\"a\":3,\"b\":2} | a,b | true | {\"0\":4,\"1\":3,\"b\":1,\"a\":2,\"01\":5,\"x\":{\"a\":5,\"b\":2}} | 0,1,b,a,01,x | true | {\"__proto__\":{\"p\":1},\"q\":2} | __proto__,q | true | true | __proto__,q | [{\"a\":1,\"b\":2,\"c\":3,\"d\":4,\"e\":5,\"f\":6,\"g\":7,\"h\":8,\"i\":9,\"j\":10},{\"a\":1},{}] | 0,1,2 | false | {\"a\":0,\"b\":125,\"c\":\"A\\n\",\"d\":[1,2,{\"z\":null}],\"e\":true,\"f\":false} | a,b,c,d,e,f | true | 56062.5 | {\"id\":299,\"k5\":74.75,\"s\":\"299\"}"));
        CHECK_EQ(ctx.eval(numbers, "<test>").toString(), std::string("0.1 false 0.5 false 0 true 12.5 false 3.14159265358979 false 123456789012345 false 1234567890123456 false 1e-15 false 99999.99999 false 100000 false -0.0015 false 0.30000000000000004 false 9007199254740992 false 1.7976931348623157e+308 false 5e-324 false -12345.678901234 false 100 false 0 false 0 true 4294967296.5 false 73996300"));
    }
}

TEST(jsonStringifyKeepsTheNamesOfShapesWhileNoScriptRuns)
{
    // A toJSON that changes objects of a shape already written, a getter, replacers, indentation, nesting.
    const char* program =
        "var out=[]; "
        "function P(a,b){this.a=a;this.b=b;} "
        "var arr=[]; for (var i=0;i<6;i++) arr.push({a:i,b:'s'+i,c:{a:i,b:[i]}}); "
        "out.push(JSON.stringify(arr)); "
        "out.push(JSON.stringify(arr,null,2).length, JSON.stringify(arr,['a','c']), JSON.stringify(arr,function(k,v){ return k==='b'? undefined : v; })); "
        "var x={a:1,b:2}, y={a:3,b:4}, z={a:5,b:6}; "
        "y.toJSON=function(){ x.c=9; delete z.a; z.q=7; return {a:'y'}; }; "
        "out.push(JSON.stringify([x,y,x,z,{a:1,b:2}])); "
        "var g={a:1,b:2}; Object.defineProperty(g,'b',{get:function(){ return 'got'; },enumerable:true}); "
        "out.push(JSON.stringify([{a:0,b:1},g,{a:2,b:3}])); "
        "var m={a:1,b:2}; var n={a:{toJSON:function(){ m.a=100; m.b=200; return 'T'; }},b:m}; "
        "out.push(JSON.stringify([m,n,m])); "
        "var deep={a:1,b:2}; for (var i=0;i<20;i++) deep={a:deep,b:i}; "
        "out.push(JSON.stringify(deep).length); "
        "var w={a:1,b:2}; var nested={a:w,b:{a:w,b:{a:w,b:w}}}; out.push(JSON.stringify(nested)); "
        "out.push(JSON.stringify({a:new Number(3),b:new String('x'),c:new Boolean(false)}), JSON.stringify({b:1,a:2,1:3})); "
        "out.join(' | ') ";
    js::Context ctx;
    CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("[{\"a\":0,\"b\":\"s0\",\"c\":{\"a\":0,\"b\":[0]}},{\"a\":1,\"b\":\"s1\",\"c\":{\"a\":1,\"b\":[1]}},{\"a\":2,\"b\":\"s2\",\"c\":{\"a\":2,\"b\":[2]}},{\"a\":3,\"b\":\"s3\",\"c\":{\"a\":3,\"b\":[3]}},{\"a\":4,\"b\":\"s4\",\"c\":{\"a\":4,\"b\":[4]}},{\"a\":5,\"b\":\"s5\",\"c\":{\"a\":5,\"b\":[5]}}] | 590 | [{\"a\":0,\"c\":{\"a\":0}},{\"a\":1,\"c\":{\"a\":1}},{\"a\":2,\"c\":{\"a\":2}},{\"a\":3,\"c\":{\"a\":3}},{\"a\":4,\"c\":{\"a\":4}},{\"a\":5,\"c\":{\"a\":5}}] | [{\"a\":0,\"c\":{\"a\":0}},{\"a\":1,\"c\":{\"a\":1}},{\"a\":2,\"c\":{\"a\":2}},{\"a\":3,\"c\":{\"a\":3}},{\"a\":4,\"c\":{\"a\":4}},{\"a\":5,\"c\":{\"a\":5}}] | [{\"a\":1,\"b\":2},{\"a\":\"y\"},{\"a\":1,\"b\":2,\"c\":9},{\"b\":6,\"q\":7},{\"a\":1,\"b\":2}] | [{\"a\":0,\"b\":1},{\"a\":1,\"b\":\"got\"},{\"a\":2,\"b\":3}] | [{\"a\":1,\"b\":2},{\"a\":\"T\",\"b\":{\"a\":100,\"b\":200}},{\"a\":100,\"b\":200}] | 263 | {\"a\":{\"a\":1,\"b\":2},\"b\":{\"a\":{\"a\":1,\"b\":2},\"b\":{\"a\":{\"a\":1,\"b\":2},\"b\":{\"a\":1,\"b\":2}}}} | {\"a\":3,\"b\":\"x\",\"c\":false} | {\"1\":3,\"b\":1,\"a\":2}"));
}

TEST(callsOfALoopsUnchangedFunctionsAreCheckedBeforeIt)
{
    // Closures called in loops whose registers the loop does not write: checked once before the loop, also on the way in
    // from the baseline code, and a closure of other code there leaves; a register the loop writes is checked each time.
    // An upvalue seen to hold a number is stored over without letting go of it, and one that becomes a string is let go.
    const char* program =
        "var out=[]; "
        "function mk(k){var c=0;return function(d){c+=d*k;return c;};} "
        "function mk2(){var c=\"\";return function(d){c+=d;return c.length;};} "
        "function run(f,g,n){var s=0;for(var i=0;i<n;i++){s=f(i&1)+g(1);}return s;} "
        "for (var r=0;r<30;r++) run(mk(1),mk(2),1000); "
        "out.push(run(mk(1),mk(3),5000), run(mk2(),mk(1),3000), run(mk(2),mk2(),3000)); "
        "function swap(n){var f=mk(1),s=0;for(var i=0;i<n;i++){s+=f(1); if(i==n>>1) f=mk2();}return s;} "
        "for (var r=0;r<20;r++) swap(200); out.push(swap(4001)); "
        "function nest(n){var f=mk(1),g=mk(5),s=0;for(var i=0;i<n;i++){for(var j=0;j<3;j++){s+=f(j)+g(1);} if(i%100==99) g=mk(7);}return s;} "
        "out.push(nest(2000), nest(10)); "
        "function once(){var f=mk(3),s=0;for(var i=0;i<200000;i++){s=(s+f(1))|0;}return s;} out.push(once()); "
        "function up(){var c=0;function add(d){c+=d;return c;} var s=0; for(var i=0;i<5000;i++){ s=add(1); if(i==2500){ c=\"x\"; } } return [typeof s, s.length, c.length]; } "
        "out.push(up().join('/')); "
        "out.join(' ') ";
    for (int mode = 0; mode < 3; ++mode) {
        script::Context::Options options;
        if (mode == 0)
            options.jit.mode = script::JitOptions::Mode::Off;
        else if (mode == 1)
            options.jit.threshold = 1;
        else
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("17500 6000 6000 4004001 24229700 2770 -129242144 string/2500/2500"));
    }
}

TEST(shapesAndChainsALoopTakesAsKnownHoldOrTheLoopIsCompiledWithout)
{
    // Loops whose objects' shapes and prototype chains are checked before them: a call, a getter, a delete, an accessor, a
    // new prototype or a property added inside the loop, and objects of other shapes on the way in.
    const char* program =
        "var out=[]; "
        "function P(){this.a=1;this.b=2;} "
        "function grow(o,i){ if(i==500) o.z=9; } "
        "function k1(o,n){var s=0;for(var i=0;i<n;i++){ s+=o.a+o.b; grow(o,i); o.a=o.b+1; }return s;} "
        "for (var r=0;r<20;r++) k1(new P(),100); out.push(k1(new P(),2000)); "
        "var gp={get g(){ this.q=1; return 3; }}; "
        "function k2(o,n){var s=0;for(var i=0;i<n;i++){ s+=o.a; if(i==700) s+=o.g; o.a=i&7; }return s;} "
        "for (var r=0;r<20;r++) k2(Object.assign(Object.create(gp),{a:1}),100); out.push(k2(Object.assign(Object.create(gp),{a:1}),2000)); "
        "function A(v){this.v=v;} A.prototype.f=function(){return this.v;}; "
        "function k3(o,n){var s=0;for(var i=0;i<n;i++){ s+=o.f(); if(i==600) swapf(); }return s;} "
        "function swapf(){ A.prototype.f=function(){return 100;}; } "
        "for (var r=0;r<20;r++) k3(new A(1),100); A.prototype.f=function(){return this.v;}; out.push(k3(new A(2),2000)); "
        "function k4(o,n){var s=0;for(var i=0;i<n;i++){ s+=o.a+(o.b|0); if(i==800) delete o.b; }return s;} "
        "for (var r=0;r<20;r++) k4(new P(),100); out.push(k4(new P(),2000)); "
        "function k5(o,n){var s=0;for(var i=0;i<n;i++){ s+=o.a; o.a=i; if(i==900) Object.defineProperty(o,'a',{get:function(){return 5;},set:function(v){},configurable:true}); }return s;} "
        "for (var r=0;r<20;r++) k5(new P(),100); out.push(k5(new P(),2000)); "
        "function Q(){this.b=2;this.a=1;} "
        "function k6(o,n){var s=0;for(var i=0;i<n;i++){ s+=o.a*2+o.b; o.b=i&3; }return s;} "
        "for (var r=0;r<30;r++) k6(new P(),200); out.push(k6(new Q(),3000), k6(new P(),3000), k6({a:5,b:6},3000)); "
        "function k7(){var o=new P(),s=0;for(var i=0;i<300000;i++){ s=(s+o.a+o.b)|0; o.b=(o.b+1)&15; if(i==150000) o.c=1; }return s;} "
        "out.push(k7()); "
        "function B(){} B.prototype.m=function(){return 1;}; "
        "function k8(o,n){var s=0;for(var i=0;i<n;i++){ s+=o.m(); if(i==400) Object.setPrototypeOf(o,{m:function(){return 10;}}); }return s;} "
        "for (var r=0;r<20;r++) k8(new B(),100); out.push(k8(new B(),2000)); "
        "out.join(' ') ";
    for (int mode = 0; mode < 3; ++mode) {
        script::Context::Options options;
        if (mode == 0)
            options.jit.mode = script::JitOptions::Mode::Off;
        else if (mode == 1)
            options.jit.threshold = 1;
        else
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("9998 6997 141102 3602 410046 10499 10499 34503 2550000 16391"));
    }
}

TEST(aSlotSeenHoldingANumberIsStoredOverWithoutALookAtTheOldValue)
{
    // Slots read and stored as numbers, then given an object through another register, a call, the same object under two
    // names, or holding a string or an object when the loop begins.
    const char* program =
        "var out=[]; "
        "function P(){this.a=1;this.b=2;} "
        "function setObj(o){ o.a={v:1}; } "
        "function k1(o,p,n){var s=0;for(var i=0;i<n;i++){ s+=o.b; o.a=i; p.a=i*2; if(i==300) setObj(p); s+= (typeof o.a=='object')?100:o.a; o.a=7; }return s;} "
        "for (var r=0;r<20;r++){ var x=new P(); k1(x,new P(),50); k1(x,x,50); } "
        "var x=new P(); out.push(k1(x,x,1000), JSON.stringify(x)); var y=new P(); out.push(k1(y,new P(),1000), JSON.stringify(y)); "
        "function k2(o,n){var s=0;for(var i=0;i<n;i++){ s+=o.a+o.b; o.b=o.a+1; o.a=o.b-1; }return s;} "
        "for (var r=0;r<20;r++) k2(new P(),100); "
        "var z=new P(); z.b={q:1}; try { out.push(k2(z,20)); } catch(e) { out.push('E'); } out.push(JSON.stringify(z)); "
        "var w=new P(); w.a='s'; out.push(k2(w,10), JSON.stringify(w)); "
        "function k3(o,n){var t=0;for(var i=0;i<n;i++){ o.a=i; t+=o.a; o.a=o; t+= (o.a===o)?1:0; o.a=3; }return t;} "
        "for (var r=0;r<20;r++) k3(new P(),100); var v=new P(); out.push(k3(v,1000), v.a); "
        "function N(){this.x=1;this.y={k:2};} "
        "function k4(o,n){var s=0;for(var i=0;i<n;i++){ s+=o.x; o.x=i; s+=o.y.k; }return s;} "
        "for (var r=0;r<20;r++) k4(new N(),100); out.push(k4(new N(),1000)); "
        "out.join(' ') ";
    for (int mode = 0; mode < 3; ++mode) {
        script::Context::Options options;
        if (mode == 0)
            options.jit.mode = script::JitOptions::Mode::Off;
        else if (mode == 1)
            options.jit.threshold = 1;
        else
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("1000500 {\"a\":7,\"b\":2} 501500 {\"a\":7,\"b\":2} 01[object Object]3333333333333333333 {\"a\":1,\"b\":2} 0s2NaNs1NaNNaNNaNNaNNaNNaNNaNNaN {\"a\":null,\"b\":null} 500500 3 500502"));
    }
}

TEST(objectsReadFromPropertiesAndComparedWithLiteralsInCompiledCode)
{
    // Objects read from data properties into registers and into a direct call's arguments, then a getter or another shape
    // there, and the called global replaced; strict comparisons with null, undefined, true and false loaded just before.
    const char* program =
        "var out=[]; "
        "function T(l,r){this.l=l;this.r=r;} "
        "function chk(t){return t.l===null?1:1+chk(t.l)+chk(t.r);} "
        "function mk(d){return d===0?new T(null,null):new T(mk(d-1),mk(d-1));} "
        "for (var r=0;r<30;r++) chk(mk(6)); "
        "out.push(chk(mk(10))); "
        "var odd=new T(null,null); Object.defineProperty(odd,'l',{get:function(){ out.push('g'); return null; }}); out.push(chk(new T(odd,new T(null,null)))); "
        "var other={r:null,l:null}; out.push(chk(new T(other,odd))); "
        "var saved=chk; chk=function(t){ return 1000; }; out.push(saved(new T(new T(null,null),null))); "
        "chk=saved; "
        "function eqs(a){ var n=0; if (a===null) n+=1; if (a!==undefined) n+=2; if (a===true) n+=4; if (a!==false) n+=8; return n; } "
        "for (var r=0;r<500;r++) eqs(r&1?null:true); "
        "out.push([null,undefined,true,false,0,'',{},NaN].map(eqs).join(',')); "
        "function first(o){ return o.a; } var objs=[{a:{v:1}},{a:'s'},{b:1,a:[2]},{a:null}]; "
        "for (var r=0;r<400;r++) first(objs[r&1]); "
        "out.push(objs.map(function(o){ var v=first(o); return typeof v; }).join(',')); "
        "out.join(' ') ";
    for (int mode = 0; mode < 3; ++mode) {
        script::Context::Options options;
        if (mode == 0)
            options.jit.mode = script::JitOptions::Mode::Off;
        else if (mode == 1)
            options.jit.threshold = 1;
        else
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("2047 g 3 g 3 2001 11,8,14,2,10,10,10,10 object,string,object,object"));
    }
}

TEST(globalsAndMathFunctionsALoopReadAreReadBeforeItWhileNothingChangesThem)
{
    // A global array and Math.sqrt read once before loops that call nothing; a loop that replaces either through a call,
    // through globalThis, or through a store to Math under another name.
    const char* program =
        "var out=[]; "
        "var os=[{x:1},{y:0,x:2},{z:0,y:0,x:3},{w:0,z:0,y:0,x:4}]; "
        "function k1(n){var s=0;for(var i=0;i<n;i++){s+=os[i&3].x;}return s;} "
        "for (var r=0;r<20;r++) k1(1000); out.push(k1(20000)); "
        "function swapOs(){ os=[{x:10},{x:20},{x:30},{x:40}]; } "
        "function k2(n){var s=0;for(var i=0;i<n;i++){s+=os[i&3].x; if(i==5000) swapOs();}return s;} "
        "for (var r=0;r<20;r++) { k2(100); os=[{x:1},{y:0,x:2},{z:0,y:0,x:3},{w:0,z:0,y:0,x:4}]; } out.push(k2(10000)); "
        "function k3(n){var s=0;for(var i=0;i<n;i++){s+=os[i&3].x; if(i==3000) globalThis.os=[{x:7},{x:7},{x:7},{x:7}];}return s;} "
        "for (var r=0;r<20;r++) { k3(100); } out.push(k3(10000)); "
        "var M=Math; var realSqrt=Math.sqrt; "
        "function k4(n){var s=0;for(var i=0;i<n;i++){ s+=Math.sqrt(i*1.0); if(i==4000) M.sqrt=function(x){return 1;}; }return Math.round(s);} "
        "for (var r=0;r<20;r++) { k4(100); Math.sqrt=realSqrt; } out.push(k4(8000)); Math.sqrt=realSqrt; "
        "var O={sqrt:Math.sqrt}; "
        "function k5(n,o){var s=0;for(var i=0;i<n;i++){ s+=Math.sqrt(4.0); o.v=i; }return s;} "
        "for (var r=0;r<20;r++) k5(100,{v:0}); out.push(k5(1000,{v:0})); "
        "function k6(n){var s=0;for(var i=0;i<n;i++){ s+=Math.sqrt(9.0); if(i==500){ var m=Math; m.sqrt=4; } } return s;} "
        "for (var r=0;r<20;r++) { try{ k6(100);}catch(e){} Math.sqrt=realSqrt; } "
        "try { out.push(k6(1000)); } catch(e) { out.push(e instanceof TypeError); } Math.sqrt=realSqrt; "
        "out.join(' ') ";
    for (int mode = 0; mode < 3; ++mode) {
        script::Context::Options options;
        if (mode == 0)
            options.jit.mode = script::JitOptions::Mode::Off;
        else if (mode == 1)
            options.jit.threshold = 1;
        else
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("50000 137491 124003 172685 2000 true"));
    }
}

TEST(numberReadsALoopNeverStoresOverAreReadOnceBeforeIt)
{
    // A property read in a loop that stores only to others, the same object under another name stored to, other kinds of
    // number or a string on the way in, and a store through a call.
    const char* program =
        "var out=[]; "
        "function B(x,v){this.x=x;this.v=v;} "
        "function k1(a,bs,n){var s=0;for(var i=0;i<n;i++){var b=bs[i&1]; s+=a.x*b.x; b.v+=a.x;}return s;} "
        "for (var r=0;r<20;r++){ var a=new B(1.5,0); k1(a,[new B(2.5,0),new B(3.5,0)],100); } "
        "var a=new B(1.5,0), bs=[new B(2.5,0),a]; out.push(k1(a,bs,1000), a.v, bs[0].v); "
        "function k2(a,bs,n){var s=0;for(var i=0;i<n;i++){var b=bs[i&1]; s+=a.x; b.x=i*0.5;}return s;} "
        "for (var r=0;r<20;r++){ k2(new B(1.5,0),[new B(2.5,0),new B(3.5,0)],100); } "
        "var c=new B(1.5,0); out.push(k2(c,[new B(0,0),c],1000), c.x); "
        "function k3(a,n){var s=0;for(var i=0;i<n;i++){ s+=a.x; }return s;} "
        "for (var r=0;r<20;r++) k3(new B(2,0),100); out.push(k3(new B(2,0),1000), k3(new B(2.5,0),1000), k3(new B('s',0),3)); "
        "function setx(o){ o.x=100; } "
        "function k4(a,n){var s=0;for(var i=0;i<n;i++){ s+=a.x; if(i==500) setx(a); }return s;} "
        "for (var r=0;r<20;r++) k4(new B(1,0),100); out.push(k4(new B(1,0),1000)); "
        "out.join(' ') ";
    for (int mode = 0; mode < 3; ++mode) {
        script::Context::Options options;
        if (mode == 0)
            options.jit.mode = script::JitOptions::Mode::Off;
        else if (mode == 1)
            options.jit.threshold = 1;
        else
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("3000 750 750 249004 499.5 2000 2500 0sss 50401"));
    }
}

TEST(arrayCallbackMethodsReadAndWriteInPlaceAsTheSpecSays)
{
    // map, filter and their kin over holes, a source that grows or shrinks, a subclass, an index setter added to
    // Array.prototype meanwhile, array-likes, typed arrays, and a species that gives a frozen array (same as JSC).
    const char* program =
        "var out=[]; "
        "var a=[1,,3,4,,6]; "
        "out.push(JSON.stringify(a.map(function(x){return x*2;})), JSON.stringify(a.filter(function(x){return x>2;}))); "
        "var b=[1,2,3,4,5]; out.push(JSON.stringify(b.map(function(x,i,arr){ if(i==1) arr.push(9); if(i==2) arr.pop(); return x+i; })), b.length); "
        "var c=[1,2,3,4,5,6]; out.push(JSON.stringify(c.filter(function(x,i,arr){ if(i==2) arr.length=4; return true; }))); "
        "class MyArr extends Array {} var m=MyArr.from([1,2,3]); var mm=m.map(function(x){return x+1;}); out.push(mm instanceof MyArr, JSON.stringify(mm)); "
        "var log=[]; var d=[1,2,3,4]; var r=d.map(function(x,i){ if(i==1) Object.defineProperty(Array.prototype, 3, {set:function(v){log.push('set'+v);}, get:function(){return 'g';}, configurable:true}); return x*10; }); "
        "out.push(JSON.stringify(r), log.join()); delete Array.prototype[3]; "
        "var e=[1,,3]; var f=e.map(function(x){return x;}); out.push(1 in f, f.length); "
        "out.push(JSON.stringify(Array.prototype.map.call({length:3,0:'a',2:'c'},function(x){return x+'!';}))); "
        "out.push(JSON.stringify(Array.prototype.filter.call(new Int8Array([1,-2,3]),function(x){return x>0;}))); "
        "var g=[3,1,2]; out.push(g.every(function(x){return x>0;}), g.some(function(x){return x>2;}), g.find(function(x){return x<3;}), g.findIndex(function(x){return x==2;}), g.findLast(function(x){return x>1;}), g.findLastIndex(function(x){return x>5;})); "
        "var cnt=0; [1,2,3].forEach(function(){cnt++;}); out.push(cnt); "
        "var big=[]; for (var i=0;i<1000;i++) big.push(i); var t=0; for (var r2=0;r2<50;r2++) t+=big.map(function(x){return x*2;}).filter(function(x){return x%3===0;}).reduce(function(p,x){return p+x;},0); out.push(t); "
        "var objs=[{v:1},{v:2}]; var mapped=objs.map(function(o){return o;}); out.push(mapped[0]===objs[0], JSON.stringify(objs.filter(function(o){return o.v>1;}))); "
        "Object.defineProperty(Array, Symbol.species, {get:function(){ return function(n){ var x=[]; Object.freeze(x); return x; }; }, configurable:true}); "
        "try { [1,2].map(function(x){return x;}); out.push('nofail'); } catch(err) { out.push(err instanceof TypeError); } "
        "delete Array[Symbol.species]; "
        "out.join(' | ') ";
    for (int mode = 0; mode < 2; ++mode) {
        script::Context::Options options;
        if (mode == 0)
            options.jit.mode = script::JitOptions::Mode::Off;
        else
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("[2,null,6,8,null,12] | [3,4,6] | [1,3,5,7,9] | 5 | [1,2,3,4] | true | [2,3,4] | [10,20,30,40] |  | false | 3 | [\"a!\",null,\"c!\"] | [1,3] | true | true | 1 | 2 | 2 | -1 | 3 | 16683300 | true | [{\"v\":2}] | true"));
    }
}

TEST(numbersOfAFewDecimalsPrintAsTheShortestFormSays)
{
    // Whole numbers and numbers of up to four decimals take a short way to their digits; the rest the general one. The
    // expected text is JavaScriptCore's for the same program.
    const char* program =
        "var xs=[0.1,0.5,12.5,0.05,1.25,-3.75,100,1e15,123456789.0625,0.0001,0.00015,1.5e-5,0.3,0.30000000000000004,2.675,1/3,-0.0025,999999999999.9999,1099511.6277,4.35,0.07,7e-7,1e21,123e-20,5e-324,2**31+0.5,-1234.5678,0.1+0.2,1.0000000000000002,65.53500000000001]; "
        "var out=[]; for (var i=0;i<xs.length;i++) out.push(String(xs[i])); "
        "for (var i=0;i<20000;i++){ var v=(i*0.37-500)/((i%7)+1); out.push(String(v)); } "
        "var s=out.join(','); var h=0; for (var i=0;i<s.length;i++) h=(h*31+s.charCodeAt(i))|0; out.slice(0,30).join(' ') + ' ' + h + ' ' + s.length ";
    js::Context ctx;
    CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("0.1 0.5 12.5 0.05 1.25 -3.75 100 1000000000000000 123456789.0625 0.0001 0.00015 0.000015 0.3 0.30000000000000004 2.675 0.3333333333333333 -0.0025 999999999999.9999 1099511.6277 4.35 0.07 7e-7 1e+21 1.23e-18 5e-324 2147483648.5 -1234.5678 0.30000000000000004 1.0000000000000002 65.53500000000001 1977904470 268958"));
}

TEST(aProductByAConstantThatOnlyFeedsATruncationWraps)
{
    // Hash loops of the form (h * k + x) | 0: the product wraps in 32 bits as the truncation would make it; a product used
    // whole, and one that would be -0, are left exact. The expected text is JavaScriptCore's for the same program.
    const char* program =
        "var out=[]; "
        "function h1(s){var h=0;for(var i=0;i<s.length;i++)h=(h*31+s.charCodeAt(i))|0;return h;} "
        "function h2(a){var h=7;for(var i=0;i<a.length;i++)h=(h*-1000003 ^ a[i])|0;return h;} "
        "function h3(a){var h=0;for(var i=0;i<a.length;i++){h=(h*33+a[i])|0;}return h;} "
        "function h4(a){var h=1;for(var i=0;i<a.length;i++){var t=h*31; h=(t+a[i])|0; if(i==5) out.push(t);}return h;} "
        "function h5(a){var h=0, z=[];for(var i=0;i<a.length;i++){ z.push(1/((a[i]*-5)|0)); h=(h*-7+a[i])|0;}return [h,z.slice(0,3).join()];} "
        "var s=''; for (var i=0;i<5000;i++) s+=String.fromCharCode(32+(i*7)%90); "
        "var arr=[]; for (var i=0;i<5000;i++) arr.push((i*2654435761)%1000003 - 500000); "
        "for (var r=0;r<10;r++){ h1(s); h2(arr); h3(arr); h4(arr); h5([0,1,2,3]); } "
        "out.push(h1(s), h2(arr), h3(arr), h4(arr), h5([0,1,-2,3]).join('/'), h1('hello world'), h3([2147483647,2147483647,-2147483648])); "
        "out.join(' ') ";
    for (int mode = 0; mode < 3; ++mode) {
        script::Context::Options options;
        if (mode == 0)
            options.jit.mode = script::JitOptions::Mode::Off;
        else if (mode == 1)
            options.jit.threshold = 1;
        else
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("9575379603 9575379603 9575379603 9575379603 9575379603 9575379603 9575379603 9575379603 9575379603 9575379603 9575379603 -1411265306 1697116766 1944858387 1862405418 66/Infinity,-0.2,0.1 1794106052 2147482526"));
    }
}

TEST(aMethodALoopCallsIsReadOnceBeforeItWhileNothingStoresThere)
{
    // Methods read from a prototype for inlined calls in loops: one that stores a number over the method through another
    // name, one that replaces it through a call.
    const char* program =
        "var out=[]; "
        "function P(v){this.v=v;} P.prototype.f=function(){return this.v;}; "
        "function k(o,pr,n){var s=0;for(var i=0;i<n;i++){ s+=o.f(); if(i==n-3) pr.f=7; }return s;} "
        "for (var r=0;r<20;r++){ k(new P(1),{f:0},100); } "
        "try { out.push(k(new P(2),P.prototype,500)); } catch(e) { out.push(e instanceof TypeError); } "
        "P.prototype.f=function(){return this.v*10;}; "
        "function k2(o,n){var s=0;for(var i=0;i<n;i++){ s+=o.f(); }return s;} "
        "for (var r=0;r<20;r++) k2(new P(1),100); out.push(k2(new P(3),1000)); "
        "function swap(){ P.prototype.f=function(){return -1;}; } "
        "function k3(o,n){var s=0;for(var i=0;i<n;i++){ s+=o.f(); if(i==300) swap(); }return s;} "
        "for (var r=0;r<20;r++){ P.prototype.f=function(){return this.v;}; k3(new P(1),100); } "
        "P.prototype.f=function(){return this.v;}; out.push(k3(new P(4),1000)); "
        "out.join(' ') ";
    for (int mode = 0; mode < 3; ++mode) {
        script::Context::Options options;
        if (mode == 0)
            options.jit.mode = script::JitOptions::Mode::Off;
        else if (mode == 1)
            options.jit.threshold = 1;
        else
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("true 30000 505"));
    }
}

TEST(aSlotSeenHoldingAnInt32IsReadWithoutALookUntilADoubleMayGoThere)
{
    // Int32 slots read without a check after an int32 store or read; a double stored to the same object under another name,
    // inside and outside loops, and a double there when the loop begins.
    const char* program =
        "var out=[]; "
        "function P(){this.a=1;this.b=2;} "
        "function k1(o,p,n){var s=0;for(var i=0;i<n;i++){ o.a=o.b+1; s+=o.a; p.a=(i==n-5)?1.5:i; s+=o.a; o.b=o.a|0; }return s;} "
        "for (var r=0;r<20;r++) k1(new P(),new P(),100); "
        "var x=new P(); out.push(k1(x,x,1000), x.a, x.b); var y=new P(); out.push(k1(y,new P(),1000), y.a); "
        "function k2(o,p){ var s=o.a; o.a=s+1; p.a=0.25; return o.a+s; } "
        "for (var r=0;r<200;r++) k2(new P(), new P()); "
        "var z=new P(); out.push(k2(z,z), k2(new P(), new P())); "
        "function k3(o,n){var s=0;for(var i=0;i<n;i++){ s+=o.a; o.a=s&7; }return s;} "
        "for (var r=0;r<20;r++) k3(new P(),100); var w=new P(); w.a=2.5; out.push(k3(w,1000)); "
        "out.join(' ') ";
    for (int mode = 0; mode < 3; ++mode) {
        script::Context::Options options;
        if (mode == 0)
            options.jit.mode = script::JitOptions::Mode::Off;
        else if (mode == 1)
            options.jit.threshold = 1;
        else
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("997015.5 999 999 1005000 1002 1.25 3 8.5"));
    }
}

TEST(selfRecursionRunsInPlace)
{
    // A function calling itself by its global name runs those calls in place one level deep (self_inline.cpp): results,
    // guards (the global reassigned), missing arguments, uninitialised variables, strict this, exceptions, overflow, doubles.
    const char* program =
        "var out = [];"
        "function fib(n) { return n < 2 ? n : fib(n - 1) + fib(n - 2); }"
        "var s = 0;"
        "for (var i = 0; i < 300; i++) s += fib(12);"
        "out.push(s);"
        "function deep(n) { if (n == 0) throw new Error(\"bottom\"); return deep(n - 1) + 1; }"
        "for (var i = 0; i < 3000; i++) { try { deep(i % 7 + 1); } catch (e) { if (i == 2999) out.push(e.stack.split(\"\\n\").length); } }"
        "function cnt(n) { return n <= 0 ? 0 : cnt(n - 1) + 1; }"
        "for (var i = 0; i < 3000; i++) cnt(5);"
        "var keep = cnt;"
        "cnt = function (n) { return 100; };"
        "out.push(keep(5));"
        "function miss(a, b) { if (a <= 0) return b === undefined ? 1 : 2; return miss(a - 1) * 10 + (b === undefined ? 3 : 4); }"
        "for (var i = 0; i < 3000; i++) miss(3, 1);"
        "out.push(miss(3, 1));"
        "function un(n) { var x; if (n > 0) { x = un(n - 1); } return x === undefined ? 0 : x + 1; }"
        "for (var i = 0; i < 3000; i++) un(4);"
        "out.push(un(6));"
        "function st(n) { \"use strict\"; return n == 0 ? typeof this : st(n - 1); }"
        "for (var i = 0; i < 3000; i++) st(3);"
        "out.push(st(3));"
        "function T(l, r) { this.l = l; this.r = r; }"
        "function mk(d) { return d === 0 ? new T(null, null) : new T(mk(d - 1), mk(d - 1)); }"
        "function chk(t) { return t.l === null ? 1 : 1 + chk(t.l) + chk(t.r); }"
        "var c = 0;"
        "for (var i = 0; i < 400; i++) c += chk(mk(i % 6));"
        "out.push(c);"
        "function thrower(n) { if (n == 3) throw n; return thrower(n + 1); }"
        "var caught = 0;"
        "for (var i = 0; i < 3000; i++) { try { thrower(0); } catch (e) { caught += e; } }"
        "out.push(caught);"
        "function dbl(n) { return n < 1 ? 0.5 : dbl(n - 1) + dbl(n - 1); }"
        "var d = 0;"
        "for (var i = 0; i < 2000; i++) d += dbl(4);"
        "out.push(d);"
        "function big(n) { return n == 0 ? 2147483647 : big(n - 1) + 1; }"
        "for (var i = 0; i < 3000; i++) big(1);"
        "out.push(big(3));"
        "function strs(n) { return n == 0 ? \"\" : strs(n - 1) + n; }"
        "for (var i = 0; i < 3000; i++) strs(3);"
        "out.push(strs(9));"
        "out.join(\",\");";
    for (int mode = 0; mode < 3; ++mode) {
        script::Context::Options options;
        if (mode == 0)
            options.jit.mode = script::JitOptions::Mode::Off;
        else if (mode == 1)
            options.jit.threshold = 1;
        else
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("43200,7,101,1334,6,undefined,7946,9000,16000,2147483650,123456789"));
    }
}

TEST(selfRecursionRunInPlaceKeepsItsFramesInTraces)
{
    // A call run in place has no frame of its own: the trace shows it with its own line and column, then the call's.
    const char* program =
        "function deep2(n) {\n"
        "  if (n == 0)\n"
        "    throw new Error(\"b\");\n"
        "  var r = deep2(n - 1);\n"
        "  return r + 1;\n"
        "}\n"
        "var last;\n"
        "for (var i = 0; i < 3000; i++) { try { deep2(i % 5); } catch (e) { last = e.stack; } }\n"
        "last;\n";
    for (int mode = 0; mode < 3; ++mode) {
        script::Context::Options options;
        if (mode == 0)
            options.jit.mode = script::JitOptions::Mode::Off;
        else if (mode == 1)
            options.jit.threshold = 1;
        else
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("Error: b\n    at deep2 (<test>:3:15)\n    at deep2 (<test>:4:11)\n    at deep2 (<test>:4:11)\n    at deep2 (<test>:4:11)\n    at deep2 (<test>:4:11)\n    at <program> (<test>:8:40)"));
    }
}

TEST(aReturnedRegisterGivesItsCountToTheResult)
{
    // The optimized code returns a register the frame clears with that register's count: with many registers holding
    // cells the clear is a call into the runtime, which must not let the result go.
    const char* program =
        "function many(a) {"
        "    var o1 = { x: a }, o2 = { x: 2 }, o3 = { x: 3 }, o4 = { x: 4 }, o5 = { x: 5 }, o6 = { x: 6 };"
        "    var o7 = { x: 7 }, o8 = { x: 8 }, o9 = { x: 9 }, o10 = { x: 10 }, o11 = { x: 11 };"
        "    var r = { s: o1.x + o2.x + o3.x + o4.x + o5.x + o6.x + o7.x + o8.x + o9.x + o10.x + o11.x, k: o5 };"
        "    return r;"
        "}"
        "var keep = [], t = 0;"
        "for (var i = 0; i < 5000; i++) { var r = many(i); t += r.s + r.k.x; if (i % 1000 == 0) keep.push(r); }"
        "for (var j = 0; j < 100000; j++) ({ y: j });"
        "keep.map(function (r) { return r.s + \":\" + r.k.x; }).join(\",\") + \"|\" + t;";
    for (int mode = 0; mode < 3; ++mode) {
        script::Context::Options options;
        if (mode == 0)
            options.jit.mode = script::JitOptions::Mode::Off;
        else if (mode == 1)
            options.jit.threshold = 1;
        else
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("65:5,1065:5,2065:5,3065:5,4065:5|12847500"));
    }
}

TEST(aFunctionRunInPlaceThatReplacesItselfLeavesTheCopy)
{
    // A function run in place that assigns its global name a new function part way down: the calls after see the new one.
    const char* program =
        "function rf(n) { if (n == 30) rf = function (m) { return 1000; }; return n <= 0 ? 0 : rf(n - 1) + 1; }"
        "var orig = rf, s = 0;"
        "for (var i = 0; i < 3000; i++) s += rf(i % 20);"
        "var r1 = orig(35);"
        "var r2 = rf(5);"
        "function sw(n) { return n <= 0 ? 0 : (n == 7 ? (sw = function (m) { return -100; }, 0) : 0) + sw(n - 1) + 1; }"
        "var orig2 = sw, t = 0;"
        "for (var i = 0; i < 3000; i++) t += sw(i % 6);"
        "s + \",\" + r1 + \",\" + r2 + \",\" + t + \",\" + orig2(10) + \",\" + sw(3);";
    for (int mode = 0; mode < 3; ++mode) {
        script::Context::Options options;
        if (mode == 0)
            options.jit.mode = script::JitOptions::Mode::Off;
        else if (mode == 1)
            options.jit.threshold = 1;
        else
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("28500,1006,1000,7500,-96,-100"));
    }
}

TEST(aPropertyReadAgainSeesStoresThroughOtherNames)
{
    // A number read of a property again in the block takes the first read's value only while nothing between can have
    // changed it: a store to the property through another name of the object, the register reassigned, a setter.
    const char* program =
        "function P(x, m) { this.x = x; this.m = m; }"
        "function f(a, b, k) { var s = a.m * 2; b.m = k; s += a.m; var c = a; a = b; s += a.m * 3 + c.m; return s; }"
        "var p = new P(1, 1.5), q = new P(2, 2.5), t = 0;"
        "for (var i = 0; i < 20000; i++) { t += f(p, q, i * 0.5); t += f(p, p, 0.25); p.m = 1.5; }"
        "var o = { m: 1.25 };"
        "var w = { set m(v) { o.m = v * 2; }, get m() { return 7; } };"
        "function g(a, b) { var s = a.m; b.m = 3; return s + a.m; }"
        "for (var i = 0; i < 20000; i++) { t += g(o, w); o.m = 1.25; }"
        "t;";
    for (int mode = 0; mode < 3; ++mode) {
        script::Context::Options options;
        if (mode == 0)
            options.jit.mode = script::JitOptions::Mode::Off;
        else if (mode == 1)
            options.jit.threshold = 1;
        else
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("300335000"));
    }
}

TEST(aLoopReadingAFieldAndAGlobalKeepsBoth)
{
    // A loop that reads a property it never stores to and a global array keeps each in a stack slot of its own before it.
    const char* program =
        "var G = [1, 2, 3, 4, 5, 6, 7, 8];"
        "function f(o, n) { var s = 0; for (var i = 0; i < n; i++) { s += o.x + G[i & 7]; } return s; }"
        "var o = { x: 0.5, y: 2 }, r = 0;"
        "for (var k = 0; k < 3000; k++) r += f(o, 100);"
        "r;";
    for (int mode = 0; mode < 3; ++mode) {
        script::Context::Options options;
        if (mode == 0)
            options.jit.mode = script::JitOptions::Mode::Off;
        else if (mode == 1)
            options.jit.threshold = 1;
        else
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("1476000"));
    }
}

TEST(optimizedNumbersNaNsCountersAndNestedLoopChecks)
{
    // Doubles boxed without the NaN test only when they cannot hold an odd NaN (a typed array's can), a counter stepped in place
    // that overflows, the checks of an inner loop that leave out the outer loop's (entered part way, Math.sqrt replaced), and
    // a property known to hold a number that later does not.
    const char* program =
        "var buf = new ArrayBuffer(8), dv = new DataView(buf), f64 = new Float64Array(buf);"
        "dv.setUint32(0, 0xffffffff); dv.setUint32(4, 0xffffffff);"
        "function P() { this.v = 0.5; this.w = 1.5; }"
        "function nanStore(o, n, k) { for (var i = 0; i < n; i++) { o.v = f64[0] + k; o.w = (o.w - o.w) * Infinity; } return o; }"
        "var o = new P(), out = [];"
        "for (var r = 0; r < 300; r++) nanStore(o, 50, r);"
        "var m = new Map(); m.set(o.v, 1); m.set(o.w, 2);"
        "out.push(typeof o.v, o.v !== o.v, Object.is(o.w, NaN), m.size, m.get(NaN), [o.v].includes(NaN), String(o.w + 1));"
        "function count(from, n) { var s = 0; for (var i = from; i < from + n; i++) s += i & 7; return s; }"
        "var c = 0; for (var r = 0; r < 300; r++) c += count(2147483600, 40) + count(2147483640, 10);"
        "out.push(c);"
        "function nest(bs, n) { var t = 0; for (var i = 0; i < n; i++) { var a = bs[i % bs.length]; for (var j = 0; j < 30; j++) t += Math.sqrt(a.x + j) + a.y; } return t; }"
        "var bs = [{ x: 1, y: 2.5 }, { x: 4, y: 0.25 }], t = 0;"
        "for (var r = 0; r < 200; r++) t += nest(bs, 20);"
        "var keep = Math.sqrt; Math.sqrt = function (x) { return x; }; t += nest(bs, 20); Math.sqrt = keep; t += nest(bs, 20);"
        "bs[1].y = 'z'; out.push(String(nest(bs, 3)).slice(0, 12)); bs[1].y = 0.25;"
        "out.push(Math.round(t * 1000));"
        "function field(q, n) { var s = 0; for (var i = 0; i < n; i++) { s += q.a * 2; q.a = q.a + 1; } return s; }"
        "var q = { a: 1.5 }, fs = 0; for (var r = 0; r < 400; r++) { q.a = 1.5; fs += field(q, 20); }"
        "q.a = 'x'; out.push(field(q, 2)); out.push(fs);"
        "out.join(',');";
    for (int mode = 0; mode < 3; ++mode) {
        script::Context::Options options;
        if (mode == 0)
            options.jit.mode = script::JitOptions::Mode::Off;
        else if (mode == 1)
            options.jit.threshold = 1;
        else
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("number,true,true,1,2,true,NaN,50700,187.08284521,653197101,NaN,176000"));
    }
}

TEST(loopElementsHeldWithoutACount)
{
    // A loop that only reads elements of arrays it does not change, and only uses them as objects of properties, holds them
    // without a count: counted again on the way out of the loop (the last one outlives the array), on a way out to the
    // interpreter (a getter that throws, an element of another shape), in nested loops and in a loop entered part way.
    const char* program =
        "function B(x) { this.x = x; this.y = x * 0.5; }"
        "var out = [];"
        "function scan(arr, n) { var s = 0, b; for (var j = 0; j < n; j++) { b = arr[j]; s += b.x * b.y; b.y = s * 0.001; } return b; }"
        "var arr = []; for (var k = 0; k < 64; k++) arr.push(new B(k + 0.5));"
        "var last; for (var r = 0; r < 400; r++) last = scan(arr, 64);"
        "arr.length = 0; arr = null;"
        "out.push(Math.round(last.x * 1000), Math.round(last.y * 1000));"
        "var arr2 = []; for (var k = 0; k < 64; k++) arr2.push(new B(k + 0.25));"
        "arr2[40] = { x: 2, get y() { if (this.t++ > 3) throw new Error('stop'); return 1.5; }, t: 0 };"
        "var caught = 0;"
        "for (var r = 0; r < 20; r++) { try { scan(arr2, 64); } catch (e) { caught++; } }"
        "out.push(caught);"
        "arr2[40] = new B(3);"
        "arr2[50] = { y: 2.5, x: 'str' };"
        "out.push(String(scan(arr2, 64).y).slice(0, 10));"
        "function nest(bs, m) { var t = 0; for (var i = 0; i < bs.length; i++) { var a = bs[i]; for (var j = i + 1; j < bs.length; j++) { var b = bs[j]; t += a.x * b.x; b.y += m; } } return t; }"
        "var bs = []; for (var k = 0; k < 8; k++) bs.push(new B(k));"
        "var tt = 0; for (var r = 0; r < 3000; r++) tt += nest(bs, 0.5);"
        "out.push(tt, Math.round(bs[7].y));"
        "function longRun(arr, n) { var s = 0; for (var j = 0; j < n; j++) { var b = arr[j & 63]; s += b.x; } return s; }"
        "var arr3 = []; for (var k = 0; k < 64; k++) arr3.push(new B(k));"
        "out.push(longRun(arr3, 3000000));"
        "out.join(',');";
    for (int mode = 0; mode < 3; ++mode) {
        script::Context::Options options;
        if (mode == 0)
            options.jit.mode = script::JitOptions::Mode::Off;
        else if (mode == 1)
            options.jit.threshold = 1;
        else
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("63500,0,16,NaN,966000,10504,94500000"));
    }
}

TEST(callsNewAndReturnsInOptimizedCode)
{
    // Optimized code runs calls only (`new` and its loops stay in the baseline code), a return reached by a jump clears only what its
    // path wrote (a parameter given no argument is undefined in the next call), and globals added after the code was made move
    // the slots it reads.
    const char* program =
        "var out = [];"
        "function P(x) { this.v = x; return x * 2; }"
        "var s = 0, objs = 0;"
        "for (var i = 0; i < 30000; i++) { s += P(i & 7); var o = new P(i & 3); objs += o.v; }"
        "out.push(s, objs);"
        "function L(n) { var t = 0; for (var k = 0; k < n; k++) t += k; this.t = t; return t; }"
        "var lt = 0; for (var i = 0; i < 300; i++) lt += L(10) + new L(5000).t;"
        "out.push(lt);"
        "function f(a, b) { if (a < 3) return a; var c = a - 1; if (b === undefined) { b = c; return b; } return a + b; }"
        "var fs = 0; for (var i = 0; i < 30000; i++) fs += f(i & 7) + f(i & 7, 1) + f(1);"
        "out.push(fs);"
        "function g(n, m) { m = n * 2; if (n < 1) return m; return g(n - 1) + m; }"
        "var gs = 0; for (var i = 0; i < 3000; i++) gs += g(i & 15);"
        "out.push(gs);"
        "function h(a, b, c) { return typeof b + typeof c; }"
        "var hs = ''; for (var i = 0; i < 3000; i++) { h(1, 2, 3); hs = h(1); } out.push(hs);"
        "var G0 = 1; function readG() { return G0 + (typeof G150 === 'number' ? G150 : 0); }"
        "var rs = 0; for (var i = 0; i < 20000; i++) rs += readG();"
        "for (var k = 1; k < 300; k++) this['G' + k] = k;"
        "for (var i = 0; i < 20000; i++) rs += readG();"
        "G0 = 5; for (var i = 0; i < 2000; i++) rs += readG();"
        "out.push(rs);"
        "function fib(n) { return n < 2 ? n : fib(n - 1) + fib(n - 2); }"
        "var fb = fib(24); var keep = fib; fib = function (n) { return 1; }; out.push(fb, keep(10)); fib = keep; out.push(fib(20));"
        "out.join(',');";
    for (int mode = 0; mode < 3; ++mode) {
        script::Context::Options options;
        if (mode == 0)
            options.jit.mode = script::JitOptions::Mode::Off;
        else if (mode == 1)
            options.jit.threshold = 1;
        else
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("210000,45000,3749263500,240000,254488,undefinedundefined,3350000,46368,2,6765"));
    }
}

TEST(recursionByClosureOrOwnNameRunsInPlace)
{
    // Calls of a function by a variable of an enclosing function (a module or a CommonJS wrapper) or by the name of a function
    // expression are run in place too; each site's guard sends the call the long way when the variable holds another
    // function, or when two closures of one code hold different ones.
    const char* program =
        "var out = [];"
        "(function () { function fib(n) { return n < 2 ? n : fib(n - 1) + fib(n - 2); }"
        "  var a = 0; for (var i = 0; i < 300; i++) a += fib(12);"
        "  var keep = fib; fib = function (n) { return 1; }; out.push(a, keep(10)); fib = keep; out.push(fib(20)); })();"
        "function mk(useSelf) { var g; var f = function (n) { return n < 1 ? 0 : g(n - 1) + 1; }; g = useSelf ? f : function (n) { return 100; }; return f; }"
        "var s = mk(true), o = mk(false), t1 = 0; for (var i = 0; i < 500; i++) t1 += o(20) + s(20); out.push(t1);"
        "var nf = function fact(n) { return n < 2 ? 1 : n * fact(n - 1); }; var nt = 0; for (var i = 0; i < 300; i++) nt += nf(10); out.push(nt);"
        "var mkR = function () { return function r(n) { return n ? r(n - 1) + 1 : 0; }; }; var r1 = mkR(), r2 = mkR(), rt = 0;"
        "for (var i = 0; i < 300; i++) rt += r1(30) + r2(i & 7); out.push(rt);"
        "out.join(',');";
    for (int mode = 0; mode < 4; ++mode) {
        script::Context::Options options;
        if (mode == 0)
            options.jit.mode = script::JitOptions::Mode::Off;
        else if (mode == 1)
            options.jit.threshold = 1;
        else if (mode == 2)
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("43200,2,6765,60500,1088640000,10042"));
    }
}

TEST(directCallsSetNewTargetOnlyForCalleesThatReadIt)
{
    // A direct call leaves the frame's new.target unset for a callee that never reads it; one that does sees undefined.
    const char* program =
        "function nt(x) { return new.target === undefined ? x : -x; }"
        "function plain(x) { return x + 1; }"
        "function caller(n) { var s = 0; for (var i = 0; i < n; i++) { s += nt(i) + plain(i); } return s; }"
        "var t = 0; for (var r = 0; r < 300; r++) t += caller(100);"
        "var o = new nt(3); t += (o instanceof nt) ? 1 : 0;"
        "for (var r = 0; r < 300; r++) { t += caller(10); new nt(1); }"
        "t;";
    for (int mode = 0; mode < 3; ++mode) {
        script::Context::Options options;
        if (mode == 0)
            options.jit.mode = script::JitOptions::Mode::Off;
        else if (mode == 1)
            options.jit.threshold = 1;
        else
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("3030001"));
    }
}

TEST(treesComparedFreedAndBuiltInPlace)
{
    // A property compared with null or undefined and then dead is read by the jump itself (a getter, other shapes, exits),
    // trees and chains are freed without recursion (with strings, arrays and properties out of line among the values), and
    // a `new` whose window registers are unwritten fills them when it takes the long way.
    const char* program =
        "var out = [];"
        "function T(l, r) { this.l = l; this.r = r; }"
        "function mk(d) { return d === 0 ? new T(null, null) : new T(mk(d - 1), mk(d - 1)); }"
        "function chk(t) { return t.l === null ? 1 : 1 + chk(t.l) + chk(t.r); }"
        "var s = 0; for (var i = 0; i < 200; i++) s += chk(mk(6));"
        "out.push(s);"
        "var odd = new T(null, null); Object.defineProperty(odd, 'l', { get: function () { return null; } });"
        "out.push(chk(new T(new T(null, null), odd)));"
        "function isU(o) { return o.v === undefined ? 'u' : o.v !== true ? 'n' : 't'; }"
        "var marks = ''; var objs = [{ v: undefined }, { v: true }, { v: 3 }, { w: 1, v: true }];"
        "for (var i = 0; i < 4000; i++) marks = isU(objs[i & 3]) + marks.slice(0, 7);"
        "out.push(marks);"
        "function N(a, b, c) { this.a = a; this.b = b; this.c = c; }"
        "function mix(n) { var keep = null; for (var i = 0; i < n; i++) { var x = new N('s' + i, [i, i + 1], keep); if (i % 7 === 0) x.extra = { k: i }; keep = (i % 3) ? x : null; } return keep; }"
        "var m = null; for (var r = 0; r < 200; r++) m = mix(500);"
        "out.push(m.a, m.b[1], m.c === null ? 'null' : m.c.a);"
        "function L(prev, v) { this.p = prev; this.v = v; }"
        "function chain(n) { var t = null; for (var i = 0; i < n; i++) t = new L(t, i); return t; }"
        "var sum = 0; for (var r = 0; r < 50; r++) { var c = chain(20000); while (c) { sum += c.v; c = c.p; } }"
        "out.push(sum);"
        "out.join(',');";
    for (int mode = 0; mode < 3; ++mode) {
        script::Context::Options options;
        if (mode == 0)
            options.jit.mode = script::JitOptions::Mode::Off;
        else if (mode == 1)
            options.jit.threshold = 1;
        else
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("25400,3,tntutntu,s499,500,null,9999500000"));
    }
}

TEST(aMathCallRunAgainAfterItsResultChangedKindHasItsArgument)
{
    // `Math.round(a)` whose results were all int32s is compiled with an int32 result and, `Math` being a global nothing
    // else reads, without writing the registers of `Math` and its method. A result of another kind (-0) leaves the code
    // from before those reads and runs the call again: with the argument it was given, which no one reads after the call.
    const char* program =
        "function r(a) { return Math.round(a); }"
        "var out = [];"
        "for (var k = 0; k < 6; k++) {"
        "  for (var i = 0; i < 4000; i++) r(i * 0.25);"
        "  out.push(1 / r(-0), 1 / r(-0.2), 1 / r(0.4), 1 / r(-0.5), r(2.5), r(-7.5));"
        "}"
        "out.join(',')";
    std::string want;
    for (int k = 0; k < 6; ++k)
        want += std::string(k ? "," : "") + "-Infinity,-Infinity,Infinity,-Infinity,3,-7";
    for (int mode = 0; mode < 3; ++mode) {
        script::Context::Options options;
        if (mode == 0)
            options.jit.mode = script::JitOptions::Mode::Off;
        else if (mode == 1)
            options.jit.threshold = 1;
        else
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(), want);
    }
}

TEST(aFrameEnteredFromANativeStartsWithUndefinedRegisters)
{
    // `f.call(undefined)` from a function whose frame began inside its caller's: the frame of `f` sits where that caller
    // had temporaries (an object literal's values). Its parameters given no argument are undefined all the same, in
    // optimized code too, which reads them without a look; and its arguments object is let go of when it returns.
    const char* program =
        "var out = [];"
        "function run(a, b) {"
        "  var v5 = [1, String([({x: 1, y: b}), a, ({x: ({x: a, y: 1}), y: ({x: b, y: b})})].reduce(function (p, x, i) { return p + b; }, b)), 3];"
        "  var v6 = function (a, b) { return String(a) + String(b) + arguments.length; }, v8 = 0;"
        "  var cv6 = function () { return v6.call(undefined); };"
        "  for (var v7 = 0; v7 < 300; v7++) v8 = String(cv6());"
        "  out.push(v8); v6 = {}; try { out.push(String(cv6())); } catch (e) { out.push(e.name); }"
        "}"
        "for (var i = 0; i < 40; i++) run(i, i * 2);"
        "out.filter(function (x) { return x !== 'undefinedundefined0' && x !== 'TypeError'; }).length + ':' + out.length";
    for (int mode = 0; mode < 3; ++mode) {
        script::Context::Options options;
        if (mode == 0)
            options.jit.mode = script::JitOptions::Mode::Off;
        else if (mode == 1)
            options.jit.threshold = 1;
        else
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("0:80"));
    }
}

TEST(int32SlotsALoopKeepsInRegisters)
{
    // A loop that reads and stores int32 properties of an object it holds keeps them in registers where the assembler
    // has spare ones, loads them before the loop and writes them back on every way out: at its end, an early return,
    // an overflow into a double, a store of a fraction, another name for the same object (an element read), an
    // accessor or a string in the slot.
    const char* program =
        "var out = []; "
        "function P() { this.a = 1; this.b = 2; this.c = 3; this.d = 4; } "
        "function spin(o, n) { for (var i = 0; i < n; i++) { o.a = o.b + 1; o.b = o.c + 1; o.c = o.d - 1; o.d = o.a - 1; } return o.a + o.b + o.c + o.d; } "
        "out.push(spin(new P(), 30000)); "
        "function grow(o, n) { for (var i = 0; i < n; i++) { o.a = o.a + o.b; o.b = o.b + 1; } return o.a; } "
        "var g = new P(); out.push(grow(g, 20000), grow(g, 70000), g.b); "
        "function alias(o, os, n) { var s = 0; for (var i = 0; i < n; i++) { o.a = o.a + 1; var q = os[i & 1]; q.b = q.b + 2; s += o.b; } return s + o.a; } "
        "var x = new P(), y = new P(); out.push(alias(x, [y, y], 20000), alias(x, [y, x], 20000), x.a, x.b, y.b); "
        "function early(o, n) { for (var i = 0; i < n; i++) { o.c = o.c + 3; if (o.c > 50000) return i; } return -1; } "
        "var e = new P(); out.push(early(e, 100000), e.c); "
        "function frac(o, n) { for (var i = 0; i < n; i++) { o.d = o.d + 1; if (i === n - 5) o.d = 0.5; } return o.d; } "
        "out.push(frac(new P(), 20000), frac(new P(), 20000)); "
        "function acc(o, n) { for (var i = 0; i < n; i++) o.a = o.a + 1; return o.a; } "
        "var h = new P(); acc(h, 20000); Object.defineProperty(h, 'a', { get: function () { return 7; }, set: function (v) { out.push('set'); }, configurable: true }); out.push(acc(h, 2)); "
        "var z = new P(); z.a = 'x'; out.push(acc(z, 3), acc(new P(), 20000)); "
        "out.join(',');";
    for (int mode = 0; mode < 3; ++mode) {
        script::Context::Options options;
        if (mode == 0)
            options.jit.mode = script::JitOptions::Mode::Off;
        else if (mode == 1)
            options.jit.threshold = 1;
        else
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(),
                 std::string("14,200030001,4050135001,90002,60001,200080001,40001,20002,60002,16665,50001,4.5,4.5,set,set,7,x111,20001"));
    }
}

TEST(looseEqualityInCompiledCode)
{
    // `==` and `!=` are decided in compiled code for int32s, numbers, null and undefined, booleans and two objects; a
    // string, a symbol, a bigint or two kinds that convert go the long way. Every pair agrees in every tier.
    const char* program =
        "var o = {}, p = {}, s1 = 'ab', s2 = 'a' + 'b', sym = Symbol(), big = 10n;"
        "var vals = [0, -0, 1, 1.5, NaN, Infinity, -1, null, undefined, true, false, o, p, s1, s2, '', '1', '0', sym, big,"
        "            1n, [], [1], 2147483647, 4294967296];"
        "function eq(a, b) { return a == b; } function ne(a, b) { return a != b; }"
        "var first = '', last = '';"
        "for (var rep = 0; rep < 300; rep++) {"
        "  var s = '';"
        "  for (var i = 0; i < vals.length; i++) for (var j = 0; j < vals.length; j++)"
        "    s += (eq(vals[i], vals[j]) ? 1 : 0) + (ne(vals[i], vals[j]) ? 2 : 0);"
        "  if (rep === 0) first = s; else last = s;"
        "}"
        "var ones = 0; for (var k = 0; k < first.length; k++) ones += first[k] === '1' ? 1 : 0;"
        "(first === last) + ':' + ones + ':' + first.length";
    for (int mode = 0; mode < 3; ++mode) {
        script::Context::Options options;
        if (mode == 0)
            options.jit.mode = script::JitOptions::Mode::Off;
        else if (mode == 1)
            options.jit.threshold = 1;
        else
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("true:74:625"));
    }
}

TEST(typeofNotAndTruthInCompiledCode)
{
    // `typeof`, `!`, a jump on any value and `x++` (ToNumeric) have templates in compiled code; every kind of value,
    // proxies and bigints included, gives what the interpreter gives, in every tier.
    const char* program =
        "var vals = [0, -0, 1, 1.5, NaN, Infinity, -1, null, undefined, true, false, {}, [], function () {}, '', 'x', Symbol(), 0n, 1n, new Proxy(function () {}, {}), new Proxy({}, {}), 2147483647, 1e300, -1e-300]; "
        "function t(v) { return typeof v; } "
        "function n(v) { return !v; } "
        "function j(v) { if (v) return 1; return 0; } "
        "function k(v) { var x = v; x++; return x; } "
        "var first = '', last = ''; "
        "for (var rep = 0; rep < 2000; rep++) { "
        "  var s = ''; "
        "  for (var i = 0; i < vals.length; i++) { "
        "    s += t(vals[i]) + (n(vals[i]) ? 'T' : 'F') + j(vals[i]); "
        "    if (typeof vals[i] !== 'symbol' && typeof vals[i] !== 'bigint') { try { s += String(k(vals[i])); } catch (e) { s += 'E'; } } "
        "  } "
        "  if (rep === 0) first = s; else last = s; "
        "} "
        "'' + (first === last) + ' ' + first";
    for (int mode = 0; mode < 3; ++mode) {
        script::Context::Options options;
        if (mode == 0)
            options.jit.mode = script::JitOptions::Mode::Off;
        else if (mode == 1)
            options.jit.threshold = 1;
        else
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("true numberT01numberT01numberF12numberF12.5numberT0NaNnumberF1InfinitynumberF10objectT01undefinedT0NaNbooleanF12booleanT01objectF1NaNobjectF11functionF1NaNstringT01stringF1NaNsymbolF1bigintT0bigintF1functionF1NaNobjectF1NaNnumberF12147483648numberF11e+300numberF11"));
    }
}

TEST(aClassOfTheProgramsTopLevelIsReadByCompiledCodeThatCreatesItsInstances)
{
    // A class is a lexical binding of the global scope, not a property of the global object under its name: the read of it
    // by a `new` that is made in place (a static method making an instance of its own class, called from a loop) is of that
    // binding, in every tier, and the native code does not look for a property that is not there.
    const char* program =
        "class V { static add(a, b) { return new V(a.x + b.x); } constructor(x) { this.x = x; } } "
        "function run(n) { var s = 0; for (var i = 0; i < n; i++) { var v = V.add(new V(i), new V(1)); s += v.x; } return s; } "
        "run(3000) + ',' + run(5)";
    for (int mode = 0; mode < 3; ++mode) {
        script::Context::Options options;
        if (mode == 0)
            options.jit.mode = script::JitOptions::Mode::Off;
        else if (mode == 1)
            options.jit.threshold = 1;
        else
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("4501500,15"));
    }
}

TEST(newOfClassesAndFunctionsInCompiledCode)
{
    // `new` finds `prototype` in slot 2 of any function whose shape says so (classes with statics, fields, derived
    // classes, a constructor returning an object, new.target, a primitive or read-only `prototype`), and a class with no
    // field initialiser starts without the interpreter. Every tier gives node's answers.
    const char* program =
        "var out = []; "
        "class V { static add(a, b) { return new V(a.x + b.x); } constructor(x) { this.x = x; } get twice() { return this.x * 2; } } "
        "class F { y = 7; static s = 1; constructor(x) { this.x = x; } } "
        "class B { constructor(x) { this.b = x; } } "
        "class D extends B { z = 3; constructor(x) { super(x + 1); this.d = x; } } "
        "class R { constructor() { return { made: 'other' }; } } "
        "class T { constructor() { this.t = new.target === T; } } "
        "function P(a) { this.a = a; } "
        "function Q(a) { this.q = a; } Q.prototype = 5; "
        "function W(a) { this.w = a; } Object.defineProperty(W, 'prototype', { writable: false }); "
        "function mk(n) { "
        "  var s = 0, t = ''; "
        "  for (var i = 0; i < n; i++) { "
        "    var v = V.add(new V(i), new V(1)); s += v.x + v.twice; "
        "    var f = new F(i); s += f.x + f.y; "
        "    var d = new D(i); s += d.b + d.d + d.z; "
        "    var r = new R(); t = r.made; "
        "    var tt = new T(); if (!tt.t) t = 'bad'; "
        "    var p = new P(i); s += p.a; "
        "    var q = new Q(i); s += q.q + (Object.getPrototypeOf(q) === Object.prototype ? 1 : 100); "
        "    var w = new W(i); s += w.w + (Object.getPrototypeOf(w) === W.prototype ? 1 : 100); "
        "  } "
        "  return s + t; "
        "} "
        "out.push(mk(3000), mk(5)); "
        "V.prototype.extra = function () { return 1; }; out.push(new V(2).extra()); "
        "F.prototype = null; out.push(Object.getPrototypeOf(new F(1)) === F.prototype); "
        "try { V(1); } catch (e) { out.push(e.name); } "
        "out.join(',');";
    for (int mode = 0; mode < 3; ++mode) {
        script::Context::Options options;
        if (mode == 0)
            options.jit.mode = script::JitOptions::Mode::Off;
        else if (mode == 1)
            options.jit.threshold = 1;
        else
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("40534500other,170other,1,true,TypeError"));
    }
}

TEST(instanceofWithoutALookForHasInstance)
{
    // `instanceof` skips the look for `Symbol.hasInstance` while no object has had one and no proxy is on the right
    // side's chain; one defined later (a static method, defineProperty), a proxy's trap, a bound function, a primitive
    // and a non-object `prototype` still behave, in every tier.
    const char* program =
        "var out = []; "
        "class A {} class B extends A {} function F() {} var bound = F.bind(null); "
        "var pf = new Proxy(function () {}, { get: function (t, k) { return k === Symbol.hasInstance ? function () { return true; } : t[k]; } }); "
        "function chk(n) { "
        "  var s = ''; "
        "  for (var i = 0; i < n; i++) { "
        "    var b = new B(), f = new F(); "
        "    s = '' + (b instanceof A) + (b instanceof B) + (f instanceof A) + (f instanceof F) + (f instanceof bound) + (1 instanceof F) + "
        "        (null instanceof Object) + ([] instanceof Array) + ({} instanceof pf) + (b instanceof Object); "
        "  } "
        "  return s; "
        "} "
        "out.push(chk(3000)); "
        "function G() {} G.prototype = 3; "
        "try { ({}) instanceof G; out.push('no'); } catch (e) { out.push(e.name); } "
        "try { ({}) instanceof {}; out.push('no'); } catch (e) { out.push(e.name); } "
        "class Even { static [Symbol.hasInstance](x) { return x % 2 === 0; } } "
        "out.push(chk(3000), 2 instanceof Even, 3 instanceof Even); "
        "Object.defineProperty(A, Symbol.hasInstance, { value: function () { return false; } }); "
        "out.push(chk(10)); "
        "out.join(',');";
    for (int mode = 0; mode < 3; ++mode) {
        script::Context::Options options;
        if (mode == 0)
            options.jit.mode = script::JitOptions::Mode::Off;
        else if (mode == 1)
            options.jit.threshold = 1;
        else
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("truetruefalsetruetruefalsefalsetruetruetrue,TypeError,TypeError,truetruefalsetruetruefalsefalsetruetruetrue,true,false,falsefalsefalsetruetruefalsefalsetruetruetrue"));
    }
}

TEST(holeReadsOfPlainArraysAreUndefined)
{
    // A read of a hole, or past the end, of an array with no properties of its own and the usual prototypes, which have
    // no elements, is undefined without a look; elements put on Array.prototype or Object.prototype, an accessor at an
    // index, a named property, a subclass and another prototype are still seen, in every tier.
    const char* program =
        "var out = []; "
        "function rd(a, n) { var s = ''; for (var r = 0; r < n; r++) { s = ''; for (var i = 0; i < 6; i++) s += String(a[i]) + '|'; } return s; } "
        "var a = new Array(5); a[1] = 1; a[3] = null; "
        "out.push(rd(a, 3000)); "
        "var b = [0, 1, 2, 3]; delete b[2]; out.push(rd(b, 3000)); "
        "var c = new Array(4); c.foo = 1; out.push(rd(c, 3000)); "
        "var d = new Array(4); Object.defineProperty(d, 2, { get: function () { return 'got'; }, configurable: true }); out.push(rd(d, 3000)); "
        "class MyArr extends Array {} var e = new MyArr(4); out.push(rd(e, 3000)); "
        "Array.prototype[2] = 'ap'; out.push(rd(a, 3000), rd(b, 10)); "
        "delete Array.prototype[2]; Object.prototype[4] = 'op'; out.push(rd(a, 3000)); "
        "delete Object.prototype[4]; out.push(rd(a, 3000)); "
        "var f = new Array(3); Object.setPrototypeOf(f, { 1: 'own proto' }); out.push(rd(f, 3000)); "
        "out.join(' ');";
    for (int mode = 0; mode < 3; ++mode) {
        script::Context::Options options;
        if (mode == 0)
            options.jit.mode = script::JitOptions::Mode::Off;
        else if (mode == 1)
            options.jit.threshold = 1;
        else
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("undefined|1|undefined|null|undefined|undefined| 0|1|undefined|3|undefined|undefined| undefined|undefined|undefined|undefined|undefined|undefined| undefined|undefined|got|undefined|undefined|undefined| undefined|undefined|undefined|undefined|undefined|undefined| undefined|1|ap|null|undefined|undefined| 0|1|ap|3|undefined|undefined| undefined|1|undefined|null|op|undefined| undefined|1|undefined|null|undefined|undefined| undefined|own proto|undefined|undefined|undefined|undefined|"));
    }
}

TEST(int32VariablesTakeDoublesThatHoldInt32s)
{
    // `x++` (ToNumeric) keeps an int32 variable an int32; a read into an int32 variable takes a double that holds an int32
    // exactly (optimized code boxes what a double variable holds as a double) and leaves for -0, a fraction or a value
    // past 32 bits. In every tier, node's answers.
    const char* program =
        "var out = []; "
        "function fill(a, n, k) { for (var i = 0; i < n; i++) a[i] = (i * k) / 2; return a; } "
        "function sum(a, w, n) { var c = 0, j = 0; for (var i = 0; i < n; ) { var l = a[i++] & 0x3fff; c = (c + l + (w[j++] | 0)) | 0; } return c; } "
        "function mix(a, n) { var s = 0; for (var i = 0; i < n; i++) { var x = a[i]; s += x; } return s; } "
        "var a = fill([], 1000, 2), w = fill([], 1000, 4); "
        "var r = 0; for (var k = 0; k < 50; k++) r = sum(a, w, 1000); "
        "out.push(r, mix(a, 1000)); "
        "a[3] = -0; a[4] = 0.5; a[5] = 1e10; a[6] = -7; "
        "out.push(sum(a, w, 1000), mix(a, 1000), 1 / mix([-0], 1)); "
        "for (var k = 0; k < 50; k++) r = sum(a, w, 1000); "
        "out.push(r, mix(fill([], 1000, 3), 1000)); "
        "out.join(',');";
    for (int mode = 0; mode < 3; ++mode) {
        script::Context::Options options;
        if (mode == 0)
            options.jit.mode = script::JitOptions::Mode::Off;
        else if (mode == 1)
            options.jit.threshold = 1;
        else
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("1498500,499500,1524075,10000499475.5,Infinity,1524075,749250"));
    }
}

TEST(callsOverDeadTemporariesKeepCounts)
{
    // A call's frame sits on the caller's registers above its arguments; dead temporaries there that hold objects are let
    // go of by compiled code (or the long way, for a last count). Nothing leaks and nothing is freed early, in every tier.
    const char* program =
        "function P(v) { this.v = v; } P.prototype.get = function () { return this.v; };"
        "P.prototype.add = function (o) { return new P(this.v + o.get()); };"
        "function id(x) { return x; }"
        "function round(n) { var s = 0, acc = new P(0); for (var i = 0; i < n; i++) {"
        "  var a = new P(i), b = { w: a }, c = [b, a];"
        "  acc = acc.add(id(c[1])); s += b.w.get() + id(a).get(); } return s + acc.get(); }";
    for (int mode = 0; mode < 3; ++mode) {
        script::Context::Options options;
        if (mode == 0)
            options.jit.mode = script::JitOptions::Mode::Off;
        else if (mode == 1)
            options.jit.threshold = 1;
        else
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        ctx.eval(program, "<test>");
        CHECK_EQ(ctx.eval("round(5000)").toString(), std::string("37492500"));
        ctx.collectGarbage();
        const auto before = ctx.stats().liveObjects;
        for (int k = 0; k < 5; ++k)
            CHECK_EQ(ctx.eval("round(5000)").toString(), std::string("37492500"));
        ctx.collectGarbage();
        CHECK(ctx.stats().liveObjects <= before + 16);
    }
}

TEST(strictEqualityOfCellsAndDoublesInCompiledCode)
{
    // `===` decides two objects, two symbols, a string against a string of another length or another interned one, and
    // doubles (NaN, -0) in compiled code; strings of one length not both interned, and bigints, go the long way.
    const char* program =
        "var strs = ['abc', 'ab' + 'c', String.fromCharCode(97, 98, 99), 'abd', 'ab', '', 'x'.repeat(100),"
        "            'x'.repeat(99) + 'x', Symbol.iterator, Symbol('s'), 1n, 2n - 1n, {}, [], 1.5, 3 / 2, NaN, 0, -0, null];"
        "function js(a, b) { if (a === b) return 1; return 0; }"
        "function jv(a, b) { return a !== b; }"
        "var r = '';"
        "for (var rep = 0; rep < 300; rep++) { r = '';"
        "  for (var i = 0; i < strs.length; i++) for (var j = 0; j < strs.length; j++) r += js(strs[i], strs[j]) + (jv(strs[i], strs[j]) ? 2 : 0); }"
        "r";
    std::string want;
    {
        script::Context::Options options;
        options.jit.mode = script::JitOptions::Mode::Off;
        js::Context ctx(options);
        want = ctx.eval(program, "<test>").toString();
    }
    CHECK_EQ(want.size(), std::size_t(400));
    for (int mode = 1; mode < 3; ++mode) {
        script::Context::Options options;
        if (mode == 1)
            options.jit.threshold = 1;
        else
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(), want);
    }
}

TEST(anAddedPropertyGoesInPlaceOnlyWhereTheObjectHasRoom)
{
    // Objects of one shape can have different numbers of inline slots: `new G` (a constructor that stores four or more
    // properties on `this`) has eight, Object.create three. A store site that learned to add a property in place on
    // one must not write past the end of the other: it takes the long way there, in every tier.
    const char* program =
        "function G() { this.a = 1; this.b = 2; this.c = 3; this.d = 4; } "
        "function abcd(o) { o.a = 1; o.b = 2; o.c = 3; o.d = 4; return o; } "
        "function grow(o, n) { o.e = n; o.f = n + 1; o.g = n + 2; return o; } "
        "var out = [], s = 0, keep = []; "
        "for (var i = 0; i < 3000; i++) { "
        "  var y = grow(new G(), i), x = grow(abcd(Object.create(G.prototype)), i); "
        "  s += x.e + x.f + x.g + y.g + x.a + x.d; "
        "  if (i % 100 === 0) keep.push(x, y, { pad: i, q: [i] }); "
        "} "
        "var t = 0; for (var i = 0; i < keep.length; i++) t += (keep[i].g | 0) + (keep[i].pad | 0) + (keep[i].q ? keep[i].q[0] : 0); "
        "out.push(s, t, JSON.stringify(keep[0]), Object.keys(keep[1]).join('')); "
        "out.join(' ');";
    for (int mode = 0; mode < 3; ++mode) {
        script::Context::Options options;
        if (mode == 0)
            options.jit.mode = script::JitOptions::Mode::Off;
        else if (mode == 1)
            options.jit.threshold = 1;
        else
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("18024000 174120 {\"a\":1,\"b\":2,\"c\":3,\"d\":4,\"e\":0,\"f\":1,\"g\":2} abcdefg"));
    }
}

TEST(aFunctionWithMoreThan65535NamesAndConstants)
{
    // LoadK names its constant with 32 bits, and an object literal whose function has used up its 65535 names stores the
    // rest by a key held in a register: a literal of 70,000 properties with 70,000 different double values compiles and
    // runs, in every tier.
    std::string program = "function make() { return {";
    for (int i = 0; i < 70000; ++i)
        program += "k" + std::to_string(i) + ": " + std::to_string(i) + ".5,";
    program += "}; } var o = make(); var s = 0; for (var k in o) s += o[k];"
               "Object.keys(o).length + ',' + o.k0 + ',' + o.k65534 + ',' + o.k65535 + ',' + o.k69999 + ',' + s";
    for (int mode = 0; mode < 3; ++mode) {
        script::Context::Options options;
        if (mode == 0)
            options.jit.mode = script::JitOptions::Mode::Off;
        else if (mode == 1)
            options.jit.threshold = 1;
        else
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("70000,0.5,65534.5,65535.5,69999.5,2450000000"));
    }
}

TEST(aCallFindsUndefinedPastItsCallersEnd)
{
    // A frame sits on the caller's registers above its arguments, and a call it makes in turn can reach past its end into
    // the registers of the caller's caller. Those must be undefined there: a parameter given no argument read a dead
    // temporary of a frame further down (Babel's _arrayLikeToArray, `function n(l, n)`, called with one argument from an
    // inner function, made an array of a function).
    const char* program =
        "var mods = { 966: function (l) { function n(l, n) { (null == n || n > l.length) && (n = l.length);"
        "  for (var u = 0, e = Array(n); u < n; u++) e[u] = l[u]; return e }"
        "  var u, e = [{ a: 1 }].concat(function (l) { if (Array.isArray(l)) return n(l) }"
        "    (u = Array.from({ length: 3 }, function (l, n) { return { i: n } })) || function () { throw new TypeError('x') }());"
        "  l.exports = { W: e } } };"
        "var m = { exports: {} }; mods[966](m); JSON.stringify(m.exports.W)";
    for (int mode = 0; mode < 3; ++mode) {
        script::Context::Options options;
        if (mode == 0)
            options.jit.mode = script::JitOptions::Mode::Off;
        else if (mode == 1)
            options.jit.threshold = 1;
        else
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("[{\"a\":1},{\"i\":0},{\"i\":1},{\"i\":2}]"));
    }
}

TEST(numbersPackedAtTheStartOfAnArrayStayKnown)
{
    // An array knows how many of its first elements are numbers (`JSArray::packed`), and compiled code stores a number
    // over one of them without a look at what was there. Everything that puts something else there, makes a hole,
    // moves elements, shortens or freezes the array must be seen: objects and strings among the numbers, delete,
    // length, push and pop, shift and unshift, splice, reverse, sort, copyWithin, an accessor at an index, and objects
    // overwritten by numbers (which are let go of: the soak tests count them).
    const char* program =
        "var out = []; "
        "function fill(a, n, v) { for (var i = 0; i < n; i++) a[i] = v; } "
        "function sum(a) { var s = 0; for (var i = 0; i < a.length; i++) { var x = a[i]; if (typeof x === 'number') s += x; else if (x) s += 1000; } return s; } "
        "function bump(a, k) { for (var r = 0; r < k; r++) for (var i = 0; i < a.length; i++) a[i] = a[i] + 1; } "
        "function put(a, i, v) { a[i] = v; } "
        "var a = new Array(3000); fill(a, 3000, 1); bump(a, 3); out.push(sum(a)); "
        "var o = { n: 7 }; for (var i = 0; i < 3000; i++) put(a, i % 3000, i % 7 === 0 ? o : i); "
        "out.push(sum(a)); fill(a, 3000, 0.5); out.push(sum(a)); "
        "for (var i = 0; i < 3000; i += 2) put(a, i, 'str' + i); fill(a, 3000, 2); out.push(sum(a)); "
        "a[10] = o; delete a[20]; bump(a, 1); out.push(String(a[10]).slice(0, 15), a[20] !== a[20], a[21]); "
        "fill(a, 3000, 3); a.length = 1000; a.push(o); a.pop(); a.pop(); fill(a, a.length, 4); out.push(sum(a), a.length); "
        "a.shift(); a.unshift(o, 1); fill(a, a.length, 5); out.push(sum(a)); "
        "a.splice(5, 2, o, o, o); bump(a, 1); fill(a, a.length, 6); a.reverse(); fill(a, a.length, 6); out.push(sum(a)); "
        "var b = [3, 1, o, 2]; b.sort(function (x, y) { return (typeof x === 'number' ? x : 9) - (typeof y === 'number' ? y : 9); }); fill(b, 4, 1); out.push(sum(b)); "
        "var f = [1, 2, 3, 4, 5, 6]; fill(f, 6, 9); Object.freeze(f); try { fill(f, 6, 7); } catch (e) { out.push('thrown'); } for (var r = 0; r < 3000; r++) put(f, r % 6, 7); out.push(f.join('')); "
        "var g = []; for (var i = 0; i < 3000; i++) g.push(i); fill(g, 3000, 1.5); g.copyWithin(0, 10, 20); g[5] = [g.length]; fill(g, 3000, 2.5); out.push(sum(g)); "
        "var h = [0, 1, 2, 3]; Object.defineProperty(h, 1, { get: function () { return 42; }, set: function (v) { out.push('set' + v); }, configurable: true }); fill(h, 4, 8); out.push(h[0], h[1], h[2]); "
        "var keep = []; for (var r = 0; r < 200; r++) { var t = []; for (var i = 0; i < 50; i++) t.push({ k: i }); fill(t, 50, r); keep = t; } out.push(sum(keep)); "
        "out.join(',');";
    for (int mode = 0; mode < 3; ++mode) {
        script::Context::Options options;
        if (mode == 0)
            options.jit.mode = script::JitOptions::Mode::Off;
        else if (mode == 1)
            options.jit.threshold = 1;
        else
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(),
                 std::string("12000,4284858,1500,6000,[object Object],true,3,3996,999,5000,6006,4,999999,7500,set8,8,42,8,9950"));
    }
}

TEST(anInlinedNewTakesTheCountOfArgumentsThatDie)
{
    // An inlined `new` moves an argument's count into the object only when its register dies there: not for one passed
    // twice, nor one still used after.
    const char* program =
        "function P(a, b) { this.a = a; this.b = b; }"
        "function twice(n) { var r, s = 0; for (var i = 0; i < n; i++) { var x = { v: i }; r = new P(x, x); s += r.a.v + r.b.v; } return s; }"
        "function after(n) { var s = 0; for (var i = 0; i < n; i++) { var x = { v: i }; var r = new P(x, null); x.v = -1; s += r.a.v; } return s; }"
        "function chainP(n) { var t = null; for (var i = 0; i < n; i++) t = new P(t, i); var c = 0; while (t) { c += t.b; t = t.a; } return c; }"
        "var out = 0; for (var k = 0; k < 50; k++) out += twice(200) + after(200) + chainP(300);"
        "out;";
    for (int mode = 0; mode < 3; ++mode) {
        script::Context::Options options;
        if (mode == 0)
            options.jit.mode = script::JitOptions::Mode::Off;
        else if (mode == 1)
            options.jit.threshold = 1;
        else
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("4222500"));
    }
}

TEST(loopPromotedSlotsSeeEveryOtherWayToTheObject)
{
    // A number slot a loop reads and stores through a register it does not write is kept in a stack slot: an element read
    // that turns out to be the same object leaves the code (writing it back), as does an element of another shape, and a
    // loop entered part way loads it first.
    const char* program =
        "function B(x, v) { this.x = x; this.v = v; this.m = 1.5; }"
        "function step(bs, dt) { var n = bs.length; for (var i = 0; i < n; i++) { var a = bs[i]; for (var j = 0; j < n; j++) { var b = bs[j]; var d = a.x - b.x; a.v -= d * b.m * dt; b.v += d * a.m * dt; } } }"
        "function sum(bs) { var s = 0; for (var i = 0; i < bs.length; i++) s += bs[i].v; return Math.round(s * 1e6); }"
        "var out = [];"
        "var bs = []; for (var k = 0; k < 6; k++) bs.push(new B(k * 1.25, 0.5 * k));"
        "for (var r = 0; r < 3000; r++) step(bs, 0.01);"
        "out.push(sum(bs), Math.round(bs[2].v * 1e6));"
        "var odd = { x: 3, v: 1, m: 2, extra: 1 }; bs[3] = odd;"
        "for (var r = 0; r < 50; r++) step(bs, 0.01);"
        "out.push(sum(bs));"
        "bs[3] = new B(1, 2); bs[4].v = 'str';"
        "try { step(bs, 0.01); out.push(typeof bs[4].v, String(bs[0].v).slice(0, 6)); } catch (e) { out.push(e.name); }"
        "var big = []; for (var k = 0; k < 400; k++) big.push(new B(k * 0.5, k));"
        "step(big, 0.001); out.push(sum(big));"
        "function self(bs) { for (var i = 0; i < bs.length; i++) { var a = bs[i]; for (var j = 0; j < bs.length; j++) { var b = bs[i]; a.v += b.m; } } }"
        "var ss = [new B(1, 0), new B(2, 0)]; for (var r = 0; r < 2000; r++) self(ss); out.push(ss[0].v, ss[1].v);"
        "out.join(',');";
    for (int mode = 0; mode < 3; ++mode) {
        script::Context::Options options;
        if (mode == 0)
            options.jit.mode = script::JitOptions::Mode::Off;
        else if (mode == 1)
            options.jit.threshold = 1;
        else
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("7500000,338500000,344500000,number,1716.4,79800000000,6000,6000"));
    }
}

TEST(recursionThatChangesNoGlobalChecksItOnce)
{
    // A function that calls itself and can change no global checks its global and its function once, at the entry: called
    // under another name after the global changed, as one of two closures of one code, or one that does write a global.
    const char* program =
        "var out = [];"
        "function fib(n) { return n < 2 ? n : fib(n - 1) + fib(n - 2); }"
        "for (var r = 0; r < 30; r++) fib(15);"
        "var g = fib; var orig = fib; fib = function (n) { return 100; }; out.push(g(5));"
        "fib = orig; out.push(fib(20));"
        "function f2(n) { return n < 2 ? n : f2(n - 1) + f2(n - 2); }"
        "var other = function (n) { return n < 2 ? n : f2(n - 1) + f2(n - 2); };"
        "for (var r = 0; r < 30; r++) f2(15);"
        "var mk = function () { return function self(n) { return n < 2 ? n : self(n - 1) + self(n - 2); }; };"
        "var s1 = mk(), s2 = mk(); out.push(s1(18), s2(18));"
        "function h(n) { if (n < 2) return n; if (n === 9) G = 1; return h(n - 1) + h(n - 2); }"
        "var G = 0; for (var r = 0; r < 30; r++) h(14); out.push(h(16), G);"
        "function big(n) { return n < 2 ? n : big(n - 1) + big(n - 2) + 1073741823; }"
        "out.push(big(8));"
        "out.join(',');";
    for (int mode = 0; mode < 3; ++mode) {
        script::Context::Options options;
        if (mode == 0)
            options.jit.mode = script::JitOptions::Mode::Off;
        else if (mode == 1)
            options.jit.threshold = 1;
        else
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("200,6765,2584,2584,987,1,35433480180"));
    }
}

TEST(newInPlaceChecksItsConstructorOncePerPath)
{
    // A `new` made in place after another of the same constructor in a function that can change neither does not check it
    // again: a new prototype, a setter on it, a replaced constructor between calls are still seen.
    const char* program =
        "var out = [];"
        "function T(l, r) { this.l = l; this.r = r; }"
        "function mk(d) { return d === 0 ? new T(null, null) : new T(mk(d - 1), mk(d - 1)); }"
        "function count(t) { return t === null ? 0 : 1 + count(t.l) + count(t.r); }"
        "var s = 0; for (var i = 0; i < 300; i++) s += count(mk(5));"
        "out.push(s);"
        "T.prototype.kind = 'tree'; out.push(mk(3).l.r.kind, count(mk(6)));"
        "T.prototype = { other: 1 }; var m = mk(4); out.push(m.other, m.l.other, Object.getPrototypeOf(m.r) === T.prototype);"
        "var seen = 0; Object.defineProperty(T.prototype, 'r', { set: function (v) { seen++; }, configurable: true });"
        "var m2 = mk(3); out.push(seen, m2.hasOwnProperty('r'), m2.hasOwnProperty('l'));"
        "var Old = T; T = function (l, r) { this.z = 1; this.l = l; this.r = r; }; var m3 = mk(3); out.push(m3.z, m3.l.z, count(m3));"
        "T = Old; delete T.prototype.r; out.push(count(mk(7)));"
        "out.join(',');";
    for (int mode = 0; mode < 3; ++mode) {
        script::Context::Options options;
        if (mode == 0)
            options.jit.mode = script::JitOptions::Mode::Off;
        else if (mode == 1)
            options.jit.threshold = 1;
        else
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("18900,tree,127,1,1,true,15,false,true,1,1,15,255"));
    }
}

TEST(recursionThatHoldsReadsWithoutCountsKeepsThemWhenAGetterRuns)
{
    // A function that changes nothing and calls only itself holds what it reads from its parameters without a count, and passes
    // it on so; a getter met deep down (the code has left) replaces what the frames above still read after their calls.
    const char* program =
        "function N(l,r,v){this.l=l;this.r=r;this.v=v;}"
        "function mk(d,v){return d===0?new N(null,null,v):new N(mk(d-1,v*2),mk(d-1,v*2+1),v);}"
        "function f(t){var a=t.l; return a===null?1:f(a)+f(t.r)+a.v;}"
        "var s=0; for (var i=0;i<20000;i++) s+=f(mk(4,1));"
        "var res=[s];"
        "for (var depth=1; depth<8; depth++) {"
        "  var b=mk(8,1), parent=b; for (var k=0;k<depth;k++) parent=parent.l;"
        "  var X=parent.l, once=true;"
        "  Object.defineProperty(X,'r',{get:function(){ if(once){once=false; parent.l=mk(1,7); X=null;} var junk=[]; for(var q=0;q<200;q++) junk.push(new N(q,q,q)); keep.push(junk); return mk(1,5);}});"
        "  X=null;"
        "  var keep=[];"
        "  res.push(f(b));"
        "}"
        "res.join(' ')";
    for (int mode = 0; mode < 3; ++mode) {
        script::Context::Options options;
        if (mode == 0)
            options.jit.mode = script::JitOptions::Mode::Off;
        else if (mode == 1)
            options.jit.threshold = 1;
        else
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("5120000 59068 62572 64140 64892 65288 65547 65536"));
    }
}

TEST(recursionThatHoldsReadsWithoutCountsKeepsAParameterAGetterDrops)
{
    // The node a frame was given, held without a count all the way up, is dropped by a getter of its own: the frame goes on with it.
    const char* program =
        "function T(l,r){this.l=l;this.r=r;}"
        "function mk(d){return d===0?new T(null,null):new T(mk(d-1),mk(d-1));}"
        "function chk(t){return t.l===null?1:1+chk(t.l)+chk(t.r);}"
        "var s=0; for (var i=0;i<20000;i++) s+=chk(mk(4));"
        "var res=[], keep=[];"
        "for (var depth=1; depth<8; depth++) {"
        "  var b=mk(9), parent=b; for (var k=0;k<depth;k++) parent=parent.l;"
        "  var P=parent.l, once=true;"
        "  Object.defineProperty(P,'l',{get:function(){ if(once){once=false; parent.l=null; P=null;} for(var q=0;q<50;q++) keep.push(new T('x','x')); return mk(1);}});"
        "  P=null;"
        "  res.push(chk(b));"
        "}"
        "s + \" \" + res.join(\" \")";
    for (int mode = 0; mode < 3; ++mode) {
        script::Context::Options options;
        if (mode == 0)
            options.jit.mode = script::JitOptions::Mode::Off;
        else if (mode == 1)
            options.jit.threshold = 1;
        else
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("620000 899 963 995 1011 1019 1023 1025"));
    }
}

TEST(newOfAGlobalConstructorReadBeforeItsArgumentsKeepsWhatWasRead)
{
    // A recursive function whose `new` reads its constructor from a global, then calls itself for the arguments: the read is
    // left out while nothing else can run; a `valueOf` met in the arguments replaces the global, and the `new` still uses the old.
    const char* program =
        "function T(l,r){this.l=l;this.r=r;}"
        "function U(l,r){this.l=l;this.r=r;this.u=1;}"
        "function mk(d){return d===0?new T(null,null):new T(mk(d-1),mk(d-1));}"
        "function count(t){return t.l===null?1:1+count(t.l)+count(t.r);}"
        "var s=0; for (var i=0;i<3000;i++) s+=count(mk(4));"
        "var Old=T, calls=0;"
        "var o={valueOf:function(){ calls++; if(calls===1) T=U; return 3; }};"
        "var t=mk(o);"
        "var out=[s, t instanceof Old, t.l instanceof U, t.r instanceof U, count(t), calls];"
        "T=Old; out.push(count(mk(5)), mk(2) instanceof Old);"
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
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("93000 true true true 15 2 63 true"));
    }
}

TEST(aDoubleReadFromAFieldTellsAnInt32AndWhatIsNoNumber)
{
    // Fields read as doubles in a loop: then an int32 in one (converted out of line), the largest int32, NaN, a string, undefined.
    const char* program =
        "function P(x,y){this.x=x;this.y=y;}"
        "function k(ps,n){var s=0.5;for(var i=0;i<n;i++){var p=ps[i&3];s+=p.x*0.5+p.y;}return s;}"
        "var ps=[new P(1.5,2.25),new P(3.5,0.125),new P(5.25,1.5),new P(7.5,2.5)];"
        "var r=0; for (var m=0;m<300;m++) r=k(ps,400);"
        "var out=[r];"
        "ps[1].x=3; out.push(k(ps,40));"
        "ps[2].y=-7; ps[3].x=2147483647; out.push(k(ps,40));"
        "ps[0].x=NaN; out.push(String(k(ps,8)));"
        "ps[0].x='s'; out.push(String(k(ps,8)));"
        "ps[0].x=undefined; out.push(String(k(ps,8)));"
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
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("1525.5 150.5 10737418263 NaN NaN NaN"));
    }
}

TEST(aCounterBelowAnInt32StepsWithoutAnOverflowCheck)
{
    // A loop counter just found below an int32 steps by one with no overflow test; below or at the largest int32, below a
    // double past it, or stepped in the body too, it still turns into a double.
    const char* program =
        "function f(n){var c=0;for(var j=2147483640;j<n;j++)c++;return c;}"
        "function g(n){var c=0;for(var j=2147483640;j<=n;j++){c++;if(c>20)break;}return c+':'+j;}"
        "function h(n){var c=0;for(var j=2147483640;j<n;j++){c++;if(c>20)break;}return c+':'+j;}"
        "function w(n){var c=0;for(var j=2147483630;j<n;j++){c++;j+=3;if(c>20)break;}return c+':'+j;}"
        "function z(n){var c=0,j=0;while(j<n){j++;c+=j&1;}return c+':'+j;}"
        "var r=[]; for (var m=0;m<3000;m++){ r[0]=f(2147483647); r[1]=g(2147483647); r[2]=h(2147483648.5); r[3]=w(2147483647); r[4]=z(100); }"
        "r.push(f(10), g(10), h(-5), w(2147483647.5), z(2147483647 > 1 ? 7 : 0));"
        "r.join(' ')";
    for (int mode = 0; mode < 3; ++mode) {
        script::Context::Options options;
        if (mode == 0)
            options.jit.mode = script::JitOptions::Mode::Off;
        else if (mode == 1)
            options.jit.threshold = 1;
        else
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("7 8:2147483648 9:2147483649 5:2147483650 50:100 0 0:2147483640 0:2147483640 5:2147483650 4:7"));
    }
}

TEST(aMethodReadOfAnInlinedCallInAChainStillFillsItsReceiver)
{
    // `this.a.b.get()` after a join: the read of the receiver both ends a chain of reads and fills the inlined call's
    // `this`; it must still put the receiver where the inlined body reads it.
    const char* program =
        "function Rep(n){this.captured=[];for(var i=0;i<n;i++)this.captured.push(i);}"
        "Rep.prototype.get=function(){return this.captured;};"
        "function St(c){this.checker=c;this.h=false;}"
        "St.prototype.f=function(tc){this.h=this.h||(tc.p&&(this.checker.rep.get().length));"
        "return this.checker.rep.captured.length;};"
        "var s=0,t=0,sts=[];"
        "for(var r=0;r<200;r++){var st=new St({rep:new Rep(r%3)});sts.push(st);"
        "for(var k=0;k<50;k++)s+=st.f({p:k&1});t+=st.h?1:0;}"
        "s+' '+t+' '+sts.length";
    for (int mode = 0; mode < 3; ++mode) {
        script::Context::Options options;
        if (mode == 0)
            options.jit.mode = script::JitOptions::Mode::Off;
        else if (mode == 1)
            options.jit.threshold = 1;
        else
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("9950 133 200"));
    }
}

TEST(dictionaryReadsStoresOfManyShapesAndObjectsGivenMoreSlotsKeepTheirMeaning)
{
    // A dictionary read and written through caches, then a key deleted, re-added, made an accessor or read-only, and its
    // prototype replaced; a store site that sees many shapes, adding and writing, then a setter on a prototype; objects of
    // one shape made with different numbers of slots in place (a base constructor that adds many fields).
    const char* program =
        "var out=[];"
        "var d={}; for(var i=0;i<200;i++) d['k'+i]=i;"
        "function rd(o){return o.k5+o.k150;}"
        "var s=0; for(var i=0;i<300;i++) s+=rd(d);"
        "out.push(s);"
        "delete d.k5; out.push(rd(d));"
        "d.k5=7; out.push(rd(d));"
        "Object.defineProperty(d,'k150',{get:function(){return 1000;},configurable:true}); out.push(rd(d));"
        "var p={k5:-1,k150:-2}; Object.setPrototypeOf(d,p); delete d.k5; out.push(rd(d));"
        "for(var i=0;i<300;i++) s+=rd(d); out.push(s);"
        "function wr(o,v){o.k7=v;return o.k7;}"
        "for(var i=0;i<300;i++) wr(d,i); out.push(d.k7);"
        "Object.defineProperty(d,'k7',{writable:false}); out.push(wr(d,5));"
        "function P(){} function Q(){}"
        "function put(o,v){o.x=v;return o;}"
        "var objs=[]; for(var i=0;i<400;i++){var o=i%3==0?new P():i%3==1?new Q():{a:i}; if(i%5==0)o.y=1; objs.push(put(o,i));}"
        "for(var i=0;i<400;i++) put(objs[i],objs[i].x+1);"
        "var t=0; for(var i=0;i<400;i++) t+=objs[i].x; out.push(t);"
        "var seen=0; Object.defineProperty(P.prototype,'x',{set:function(v){seen+=v;},configurable:true});"
        "put(new P(),5); put(new P(),6); out.push(seen);"
        "function Base(){this.a=1;this.b=2;this.c=3;this.d=4;this.e=5;this.f=6;this.g=7;this.h=8;this.i=9;this.j=10;}"
        "function Sub(){Base.call(this);this.k=11;}"
        "Sub.prototype=Object.create(Base.prototype);"
        "function sum(o){return o.a+o.c+o.e+o.g+o.j+o.k;}"
        "var u=0,early=[]; for(var i=0;i<5;i++) early.push(new Sub());"
        "for(var i=0;i<3000;i++){var o=new Sub(); u+=sum(o)+sum(early[i%5]);}"
        "out.push(u);"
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
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("46500 NaN 157 1007 999 346200 299 299 80200 11 222000"));
    }
}

TEST(privateMembersThroughSiteCachesAndFieldInitialisersCalledAsFunctions)
{
    // Private reads, writes and definitions cached by site (one shape, then many; an object without the field; a field
    // defined twice; a private method written to); field initialisers run as an ordinary call of the class's initialiser,
    // in base and derived classes, from an arrow that calls super, and one that throws.
    const char* program =
        "var out=[];"
        "class V { #x; #y=2; static #n=0; constructor(x){ this.#x=x; V.#n++; } get x(){return this.#x;} set x(v){this.#x=v;}"
        "  add(o){ return new V(this.#x+o.#x); } sum(){ return this.#x+this.#y; } static count(){ return V.#n; }"
        "  #secret(){ return this.#y*10; } reveal(){ return this.#secret(); } has(o){ return #x in o; } }"
        "var s=0; for(var i=0;i<3000;i++){ var a=new V(i), b=new V(1); s+=a.add(b).sum(); a.x=a.x+1; s+=a.x; }"
        "out.push(s, V.count(), new V(3).reveal(), new V(1).has({}), new V(1).has(new V(2)));"
        "function rd(o){ return o.sum(); }"
        "try { rd.call(null, Object.create(V.prototype)); } catch(e){ out.push(e.constructor.name); }"
        "class Base { constructor(o){ return o; } }"
        "class Stamp extends Base { #tag='t'; static tag(o){ return o.#tag; } }"
        "var obj={}; new Stamp(obj); out.push(Stamp.tag(obj));"
        "try { new Stamp(obj); } catch(e){ out.push(e.constructor.name); }"
        "class M { #m(){} tryWrite(){ try { this.#m = 1; return 'no'; } catch(e){ return e.constructor.name; } } }"
        "out.push(new M().tryWrite());"
        "class P { a=1; b=this.a+1; constructor(){ this.c=this.b+1; } }"
        "class Q extends P { #d=this.c+1; e=this.#d+1; constructor(){ var f=()=>super(); f(); } get d(){return this.#d;} }"
        "var t=0; for(var i=0;i<2000;i++){ var q=new Q(); t+=q.a+q.b+q.c+q.d+q.e; } out.push(t);"
        "class R { x=(()=>{ throw new RangeError('no'); })(); }"
        "try { new R(); } catch(e){ out.push(e.constructor.name); }"
        "class F extends Base { #f=5; static get(o){ return o.#f; } }"
        // (A private name is not added to an object that is not extensible.)
        "var fr=Object.freeze({}); try { new F(fr); } catch(e){ out.push(e.constructor.name === 'TypeError' ? 5 : 0); }"
        "var many=[]; for(var i=0;i<20;i++){ var o={}; o['p'+i]=i; new F(o); many.push(o); }"
        "var u=0; for(var k=0;k<200;k++) for(var i=0;i<20;i++) u+=F.get(many[i]); out.push(u);"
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
        CHECK_EQ(ctx.eval(program, "<test>").toString(),
                 std::string("9009000 9000 20 false true TypeError t TypeError TypeError 30000 RangeError 5 20000"));
    }
}

TEST(nestedLoopsOverObjectsOfOneShapeWithDifferentSlotsInPlace)
{
    // Objects of one shape, some made before the tree grew past its slots in place and some after: a loop over them whose
    // inner loop's bound is a property of each. A way into the inner loop (from the baseline code) checks the object's
    // shape and slots before it reads a property the loop's own checks read.
    const char* program =
        "function C(){ this.m=0; this.src=0; this.k=0; }"
        "var olds=[]; for(var i=0;i<40;i++) olds.push(new C());"
        "function fill(c,n){ c.m={pts:[]}; c.src=[]; c.count=n; for(var j=0;j<n;j++){ c.m.pts.push({x:0,y:0}); c.src.push({x:j,y:2*j}); } return c; }"
        "for(var i=0;i<olds.length;i++) fill(olds[i],5);"
        "var news=[]; for(var i=0;i<40;i++) news.push(fill(new C(),5));"
        "function step(list){ var s=0; for(var i=0;i<list.length;i++){ var c=list[i]; var m=c.m; for(var j=0;j<c.count;j++){ var a=m.pts[j]; var b=c.src[j]; a.x=b.x; a.y=b.y; s+=a.y; } } return s; }"
        "var all=[]; for(var r=0;r<200;r++){ all.push(olds[r%40]); } for(var r=0;r<200;r++){ all.push(r%2?news[r%40]:olds[r%40]); }"
        "var t=0; for(var k=0;k<20;k++) t+=step(all);"
        "t";
    for (int mode = 0; mode < 3; ++mode) {
        script::Context::Options options;
        if (mode == 0)
            options.jit.mode = script::JitOptions::Mode::Off;
        else if (mode == 1)
            options.jit.threshold = 1;
        else
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("160000"));
    }
}

TEST(promisesKeepTheirStateInTheirCellSubclassedAndInCycles)
{
    // A promise's state lives in its own cell: a subclass's constructor gets one through super(), with its own fields; a
    // promise with properties of its own; a promise held by its own reaction (a cycle the collector breaks); chains, all.
    for (int mode = 0; mode < 3; ++mode) {
        script::Context::Options options;
        if (mode == 0)
            options.jit.mode = script::JitOptions::Mode::Off;
        else if (mode == 1)
            options.jit.threshold = 1;
        else
            options.jit.mode = script::JitOptions::Mode::Eager;
        script::Context ctx(options);
        ctx.eval(
            "var out=[];"
            "class P extends Promise { constructor(e){ super(e); this.tag='p'; } get kind(){ return this.tag + '!'; } }"
            "var p=new P(function(res){ res(5); });"
            "out.push(p instanceof P, p instanceof Promise, p.kind, Object.getPrototypeOf(p)===P.prototype);"
            "var q=p.then(function(v){ return v*2; });"
            "out.push(q instanceof P, q.tag);"
            "var plain=new Promise(function(){}); plain.a=1; plain.b=2; plain.c=3; plain.d=4; plain.e=5; out.push(Object.keys(plain).join(''));"
            "try { Promise.call({}, function(){}); } catch(e){ out.push(e.constructor.name); }"
            "var held=[]; for(var i=0;i<2000;i++){ var a=new Promise(function(){}); a.self=a; a.then(function(){ return a; }); held.push(i); }"
            "var sum=0, chain=Promise.resolve(0);"
            "for(var i=1;i<=200;i++){ (function(k){ chain=chain.then(function(v){ return new Promise(function(r){ r(v+k); }); }); })(i); }"
            "chain.then(function(v){ sum=v; });"
            "Promise.all([P.resolve(1), new P(function(r){ r(2); }), 3]).then(function(v){ out.push(v.join(',')); });"
            "var log=[]; var rej=new Promise(function(_, r){ r(new Error('x')); }); rej.catch(function(e){ log.push(e.message); });"
            "globalThis.__done=function(){ return out.concat([sum, log.join('')]).join(' '); };",
            "<t>.js", script::Language::JavaScript);
        ctx.runJobs();
        CHECK_EQ(ctx.eval("__done()", "<t>.js", script::Language::JavaScript).toString(),
                 std::string("true true p! true true p abcde TypeError 1,2,3 20100 x"));
    }
}

TEST(readsAndStoresFollowWhatTheirSiteCacheHoldsAsTheCodeRuns)
{
    // Baseline code made before a site ran, or for shapes its objects left (one become a dictionary), reads the site's cache
    // as it runs; a shape found in the PolyCache takes the inline cache's place. Deletes, read-only and accessor properties
    // and a property moved to a prototype under such a site.
    const char* program =
        "var out=[];"
        "function get(o){ return o.v; } function set(o,x){ o.v=x; return o; }"
        "function warm(){ var s=0; for(var i=0;i<50;i++) s+=i; return s; }"
        "for(var i=0;i<5;i++) warm();"
        "var a={v:1}, b={w:0,v:2}, c={x:0,y:0,v:3};"
        "var t=0; for(var i=0;i<3000;i++){ t+=get(i%3==0?a:i%3==1?b:c); set(i%2?a:b, i); } out.push(t, a.v, b.v);"
        "var big={v:0}; for(var i=0;i<1000;i++){ big.v=i; t+=get(big); }"
        "for(var k=0;k<300;k++) big['p'+k]=k;"
        "for(var i=0;i<1000;i++){ set(big,i); t+=get(big); } out.push(t, big.v);"
        "delete big.v; out.push(get(big)); big.v=9; out.push(get(big));"
        "Object.defineProperty(big,'v',{writable:false}); set(big,100); out.push(big.v);"
        "Object.defineProperty(big,'v',{get:function(){return 'g';},configurable:true}); out.push(get(big));"
        "var p1={v:'own'}, proto={v:'inh'}, p2=Object.create(proto);"
        "var u=''; for(var i=0;i<400;i++){ u=get(i%2?p1:p2); } out.push(u, get(p1));"
        "delete p1.v; Object.setPrototypeOf(p1, proto); out.push(get(p1));"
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
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("2998002 2999 2998 3997002 999  9 9 g own own inh"));
    }
}

TEST(theMegamorphicReadCacheFollowsPrototypesDictionariesAndGetters)
{
    // Reads compiled code finds in the VM's table by shape and key: methods of a prototype that is a dictionary (replaced,
    // deleted and added again, hidden by a receiver's own), a dictionary receiver that gains the key itself and loses it,
    // a site of many shapes, a getter on a prototype, and typed arrays' length beside arrays' and strings'.
    const char* program =
        "var out=[];"
        "function Core(){ this.a=1; } for(var i=0;i<200;i++) Core.prototype['m'+i]=(function(k){ return function(){ return k+this.a; }; })(i);"
        "function call(o){ return o.m7() + o.m150(); }"
        "var objs=[]; for(var i=0;i<12;i++){ var o=new Core(); o['x'+i]=i; objs.push(o); }"
        "var t=0; for(var r=0;r<3000;r++) t+=call(objs[r%12]); out.push(t);"
        "Core.prototype.m7=function(){ return 1000; }; out.push(call(objs[0]));"
        "delete Core.prototype.m150; Core.prototype.m150=function(){ return -1; }; out.push(call(objs[1]));"
        "objs[2].m7=function(){ return 5; }; out.push(call(objs[2]), call(objs[3]));"
        "var proto={ f:function(){ return 'proto'; } }; var d=Object.create(proto); for(var i=0;i<300;i++) d['k'+i]=i;"
        "function cf(o){ return o.f(); } var u=''; for(var r=0;r<3000;r++) u=cf(d); out.push(u);"
        "d.f=function(){ return 'own'; }; out.push(cf(d)); delete d.f; out.push(cf(d));"
        "function px(o){ return o.p; } var many=[]; for(var i=0;i<40;i++){ var o={}; o['q'+i]=0; o.p=i; many.push(o); }"
        "var w=0; for(var r=0;r<4000;r++) w+=px(many[r%40]); out.push(w);"
        "var base={}; Object.defineProperty(base,'p',{get:function(){ return 7; }}); var g=Object.create(base); g.z=1;"
        "for(var r=0;r<100;r++) w+=px(g); out.push(w);"
        "function len(x){ return x.length; } var ta=new Float64Array(9), l=0; for(var r=0;r<3000;r++) l+=len(r%3==0?ta:r%3==1?[1,2]:'abcd'); out.push(l);"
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
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("477000 1151 999 4 999 proto own proto 78000 78700 15000"));
    }
}

TEST(aScopeOfManyNamesFindsEachAndChecksReadsBeforeTheirDeclaration)
{
    // More than sixteen names in one scope are looked up through an index; a `let` read before its declaration (directly,
    // through a hoisted function, or through a closure made earlier) is still caught, and one read only after is not.
    std::string decls, sum;
    for (int i = 0; i < 40; ++i) {
        decls += "let v" + std::to_string(i) + " = " + std::to_string(i) + ";";
        sum += (i ? "+v" : "v") + std::to_string(i);
    }
    const std::string program =
        "var out=[];"
        "(function(){ var early=function(){ return v39; }; try{ early(); out.push('no'); }catch(e){ out.push(e.name); }"
        + decls +
        " function hoisted(){ return v5 + v38; }"
        " out.push(" + sum + ", hoisted(), early());"
        " { let inner = 1; let v3 = 100; out.push(v3 + inner + v4); }"
        " try{ late; out.push('no'); }catch(e){ out.push(e.name); } let late = 2;"
        " const after = () => v0 + 1; out.push(after()); })();"
        "out.join(' ')";
    CHECK_EQ(run(program.c_str()), std::string("ReferenceError 780 43 39 105 ReferenceError 1"));
}

TEST(aPlainRegExpSkipsItsFlagGettersUntilOneChangesAndALongSliceSharesItsText)
{
    // A match of a plain RegExp reads its flags and exec without the property protocol; a changed getter, a changed exec, a
    // property of the RegExp's own or a subclass are each heard again. A long piece cut off a long text shares its characters,
    // and the text and piece read as they should after the original goes.
    const char* program =
        "var out=[];"
        "var re=/a(b)?/g; out.push('abab'.match(re).length, re.flags);"
        "var desc=Object.getOwnPropertyDescriptor(RegExp.prototype,'global');"
        "Object.defineProperty(RegExp.prototype,'global',{get:function(){ return false; },configurable:true});"
        "out.push(typeof 'abab'.match(/a/g)[0], 'abab'.match(/a/g).index);"
        "Object.defineProperty(RegExp.prototype,'global',desc); out.push('abab'.match(/a/g).length);"
        "var saved=RegExp.prototype.exec; RegExp.prototype.exec=function(s){ return null; };"
        "out.push(String('abc'.match(/b/)), /b/.test('abc')); RegExp.prototype.exec=saved; out.push(/b/.test('abc'));"
        "var own=/x/g; Object.defineProperty(own,'flags',{value:''}); out.push('xx'.replace(own,'y'));"
        "class R extends RegExp { get flags(){ return ''; } } out.push('xx'.replace(new R('x','g'),'z'));"
        "var text=''; for(var i=0;i<500;i++) text+=String.fromCharCode(97+i%26);"
        "var rest=text, n=0; while(rest.length){ var m=/^[a-m]+|^[n-z]+/.exec(rest); n++; rest=rest.slice(m[0].length); }"
        "var tail=text.slice(100); text=null; out.push(n, tail.length, tail.charCodeAt(0), tail.slice(300,305), tail.substring(390)+'|', tail.substr(-3));"
        "out.join(' ')";
    CHECK_EQ(run(program),
             std::string("2 g string 0 2 null false true yx zx 39 400 119 klmno wxyzabcdef| def"));
}

TEST(typedArraysOfEveryKindAreReadAndWrittenInPlaceThroughGlobalsInHotLoops)
{
    // Every kind of typed array read and written through global variables in loops hot enough for the optimizing compiler:
    // signed and unsigned narrow kinds, Uint32 past int32, Float32 rounding, stores past the end, a global given a new
    // array while a loop runs, a site that meets a typed array only after it was compiled, and loops on constant tests.
    const char* program =
        "var buf = new ArrayBuffer(4096);"
        "var i8 = new Int8Array(buf), u8 = new Uint8Array(buf), c8 = new Uint8ClampedArray(buf), i16 = new Int16Array(buf), u16 = new Uint16Array(buf);"
        "var i32 = new Int32Array(buf), u32 = new Uint32Array(buf), f32 = new Float32Array(buf), f64 = new Float64Array(buf);"
        "var out = [];"
        "function fill(n) { var i = 0; while (true) { i16[i] = (i * 977 - 30000) | 0; i = (i + 1) | 0; if (i >= n) break; } return i; }"
        "function sum(n) { var s = 0, i = 0; while (1) { s = (s + i8[i] + u8[i] + c8[i] + i16[i >> 1] + u16[i >> 1]) | 0; i = (i + 1) | 0; if (i >= n) break; } return s; }"
        "function words(n) { var s = 0; for (var i = 0; i < n; i++) { u32[i + 512] = (i - 5) | 0; s += u32[i + 512] > 4e9 ? 1 : 0; i32[i + 600] = u32[i + 512] | 0; } return s; }"
        "function floats(n) { var s = 0; for (var i = 0; i < n; i++) { f32[i + 800] = i / 3; s += f32[i + 800]; f64[i + 300] = f32[i + 800] * 2; } return s; }"
        "function past(n) { var s = 0; for (var i = 0; i < n; i++) { i16[i + 2040] = i; s = (s + (i16[i + 2040] | 0)) | 0; } return s; }"
        "function swap(n) { var s = 0; for (var i = 0; i < n; i++) { if (i == n >> 1) u8 = new Uint8Array(16).fill(7); s = (s + u8[i & 15]) | 0; } return s; }"
        "function late(a, n) { var s = 0; for (var i = 0; i < n; i++) s = (s + a[i & 7]) | 0; return s; }"
        "var r = [];"
        "for (var k = 0; k < 30; k++) { r = [fill(1500), sum(1500), words(200), Math.round(floats(150) * 1000), past(30), swap(400)]; u8 = new Uint8Array(buf); }"
        "for (var k = 0; k < 3000; k++) late([1, 2, 3, 4, 5, 6, 7, 8], 4);"
        "r.push(late(new Int16Array([-1, -2, -3, -4, -5, -6, -7, -8]), 100), late(new Float32Array(8).fill(0.5), 10));"
        "var z = 0; while (false) z = 1; do { z += 2; } while (0);"
        "r.push(z, i16[3], u16[3], i8[5], c8[5], f64[301]);"
        "r.join(' ')";
    for (int mode = 0; mode < 3; ++mode) {
        script::Context::Options options;
        if (mode == 0)
            options.jit.mode = script::JitOptions::Mode::Off;
        else if (mode == 1)
            options.jit.threshold = 1;
        else
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(),
                 std::string("1500 49118140 5 3725000 28 30474 -442 0 2 -27069 38467 -110 146 0.6666666865348816"));
    }
}

TEST(aSmallFunctionWithATestIsInlinedAlongTheWayItFallsThrough)
{
    // `if (v >= 0) return v;` and kin: the optimizing compiler runs the body in place the way the test falls through and
    // leaves for the call itself the other way; a site that then sees the other way often gets the call back.
    const char* program =
        "function uint(v) { if (v >= 0) return v; return 4294967296 + v; }"
        "function clampTo(v, k) { if (v > k) return k; return v; }"
        "function same(a, b) { if (a === b) return 1; return 0; }"
        "function run(n, neg) { var s = 0, t = 0, e = 0;"
        "  for (var i = 0; i < n; i++) { var x = neg && (i % 7 == 0) ? -i : i; s += uint(x) % 1000;"
        "    t = (t + clampTo(i & 255, 100)) | 0; e = (e + same(i & 3, 2)) | 0; }"
        "  return [s, t, e].join(','); }"
        "var r = []; for (var k = 0; k < 20; k++) r = [run(3000, false)]; for (var k = 0; k < 20; k++) r[1] = run(3000, true);"
        "r.join(' ')";
    for (int mode = 0; mode < 3; ++mode) {
        script::Context::Options options;
        if (mode == 0)
            options.jit.mode = script::JitOptions::Mode::Off;
        else if (mode == 1)
            options.jit.threshold = 1;
        else
            options.jit.mode = script::JitOptions::Mode::Eager;
        js::Context ctx(options);
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("1498500,239400,750 1497904,239400,750"));
    }
}

TEST(aSwitchComparesEachCaseInOneJumpAndAGlobalDeletedInAHotLoopIsReadAgain)
{
    // Cases are compare-and-jumps: in order, each case expression run until one matches, NaN matching nothing and -0 matching
    // 0. A global a hot loop reads is deleted and made again inside it: the code leaves and reads the new one.
    const char* program =
        "const A = Symbol('a'), B = Symbol('b');"
        "var log = [];"
        "function k(v) { log.push(v); return v; }"
        "function f(x) {"
        "  switch (x) {"
        "    case 1: return 'one';"
        "    case k(2): return 'two';"
        "    case NaN: return 'nan';"
        "    default: return 'def';"
        "    case 0: return 'zero';"
        "    case 's': return 'str';"
        "    case A: return 'A';"
        "    case B: return 'B';"
        "  }"
        "}"
        "var out = [];"
        "for (var i = 0; i < 3000; i++) out = [f(1), f(2), f(NaN), f(-0), f('s'), f(A), f(B), f(3), f({})];"
        "var g = 0;"
        "globalThis.tmp = new Int32Array(8).fill(3);"
        "function h(n) { var s = 0; for (var i = 0; i < n; i++) { s = (s + tmp[i & 7]) | 0; if (i == 500) { delete globalThis.tmp; globalThis.tmp = new Int32Array(8).fill(5); } } return s; }"
        "var hs = 0; for (var r = 0; r < 20; r++) { globalThis.tmp = new Int32Array(8).fill(3); hs = h(1000); }"
        "out.push(log.length, hs);"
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
        CHECK_EQ(ctx.eval(program, "<test>").toString(), std::string("one two def zero str A B def def 24000 3998"));
    }
}

TEST(directEvalInsideWithSeesTheObject)
{
    // Eval code is in the `with` bodies around its call: names are looked up on their objects first (vm's sandbox).
    script::Context::Options options;
    options.runtimeCode = true;
    js::Context ctx(options);
    const char* program =
        "var out = []; var o = { a: 1 };"
        "with (o) { out.push(eval('a')); }"
        "function f(s, code) { with (s) { return eval(code); } }"
        "var sb = { a: 1, b: 2 };"
        "out.push(f(sb, 'var c = a + b; c * 2'), sb.c, typeof c);"
        "function g(s) { let a = 'local'; with (s) { { let a = 'inner'; out.push(eval('a')); } out.push(eval('a')); } }"
        "g({ a: 'object' });"
        "with ({ x: 1 }) { with ({ y: 2 }) { out.push(eval('x + y')); } }"
        "var p = new Proxy({ k: 7 }, { has: (t, k) => k !== 'eval', get: (t, k) => (k in t ? t[k] : globalThis[k]) });"
        "out.push(f(p, 'k + Math.max(1, 2)'));"
        "function h(s) { with (s) { return eval('this.tag'); } }"
        "out.push(h.call({ tag: 'this' }, new Proxy({}, { has: (t, k) => k !== 'eval', get: () => 'proxy' })));"
        "out.join('|')";
    CHECK_EQ(ctx.eval(program).toString(), std::string("1|6||undefined|inner|object|3||this"));
}

TEST(withStatementLooksUpTheObjectFirst)
{
    js::Context ctx;
    const char* program =
        "var out = [];"
        "var o = { a: 1, b: 2 }; var a = 'outer a', c = 'outer c';"
        "with (o) { out.push(a, b, c); a = 10; c = 'set c'; var d = 4; }"
        "out.push(o.a, a, c, d, 'd' in o);"
        "function tmpl(obj) { var __p = ''; with (obj || {}) { __p += 'hi ' + name + (typeof missing) + '!'; } return __p; }"
        "out.push(tmpl({ name: 'x' }), tmpl({ name: 'y', __p: 'shadow' }));"
        "var p = Object.create({ inherited: 'inh' }); with (p) { out.push(inherited); }"
        "var g = { get val() { return 'getter'; } }; with (g) { out.push(val); var f = function () { return val; }; }"
        "out.push(f());"
        "with ({ x: 1 }) { with ({ y: 2 }) { out.push(x + y); } }"
        "var n = 0; with ({ n: 5 }) { n++; } out.push(n);"
        "out.join('|')";
    CHECK_EQ(ctx.eval(program).toString(),
             std::string("1|2|outer c|10|outer a|set c|4|false|hi xundefined!||inh|getter|getter|3|0"));
    bool threw = false;
    try {
        // Called: a function compiled when it is first called (SCRIPT_VM_LAZY=1) reports the error then.
        ctx.eval("(function () { 'use strict'; with ({}) {} })()");
    } catch (const js::Error& e) {
        threw = e.code() == js::ErrorCode::SyntaxError;
    }
    CHECK(threw);
    // A primitive is its wrapper object; undefined and null are a TypeError.
    CHECK_EQ(ctx.eval("var r; with (1) { r = typeof toFixed + valueOf(); } with ('ab') { r += length; } r").toString(),
             std::string("function12"));
    CHECK_EQ(ctx.eval("try { with (null) {} } catch (e) { r = e instanceof TypeError; } r").toString(), std::string("true"));
    // A function found on the object is called on it; one found past it is not.
    CHECK_EQ(ctx.eval("var w = { f() { return this === w; } }; function g() { return this === w; }"
                      "with (w) { r = [f(), g()].join(); } r").toString(), std::string("true,false"));
    // Symbol.unscopables hides a name.
    CHECK_EQ(ctx.eval("var keys = 'outer'; with ([]) { r = keys + typeof push; }"
                      "with ({ keys: 1, [Symbol.unscopables]: { keys: true } }) { r += keys; keys = 'set'; } r + keys").toString(),
             std::string("outerfunctionouterset"));
}

TEST(typeErrorsQuoteTheSourceAsJavaScriptCore)
{
    // A call of a non-function and a read from null or undefined name the expression as the source writes it.
    js::Context ctx;
    auto message = [&](const char* src) {
        return ctx.eval(std::string("(function () { try { ") + src + " } catch (e) { return e.message; } })()", "<test>").toString();
    };
    CHECK_EQ(message("const o = {}; o.f(1, \"x\");"), std::string("o.f is not a function. (In 'o.f(1, \"x\")', 'o.f' is undefined)"));
    CHECK_EQ(message("let n = null; n();"), std::string("n is not a function. (In 'n()', 'n' is null)"));
    CHECK_EQ(message("const o = {x:{}}; o.x();"), std::string("o.x is not a function. (In 'o.x()', 'o.x' is an instance of Object)"));
    CHECK_EQ(message("let x; x.y;"), std::string("undefined is not an object (evaluating 'x.y')"));
    CHECK_EQ(message("const a = [1]; a.f.g();"), std::string("undefined is not an object (evaluating 'a.f.g')"));
    CHECK_EQ(message("const o = {p:{}}; return o.p.q.r;"), std::string("undefined is not an object (evaluating 'o.p.q.r')"));
}

// The three results below are Bun 1.3.0's for the same programs.
TEST(aStoreByASymbolOrANameThroughTheSiteCacheKeepsEveryRule)
{
    // Adds and writes by a computed key, 300 rounds (so the compiled helper and its cache run): frozen, sealed and
    // non-extensible objects, setters and read-only properties on the chain, a proxy, an array, a function, a dictionary
    // object, a property deleted and added again, primitives. Every round gives the same line.
    js::Context ctx;
    CHECK_EQ(ctx.eval(R"js((function () {
const out = [];
const k = Symbol('k'), k2 = Symbol('k2');
function put(o, key, v) { 'use strict'; try { o[key] = v; return 'ok'; } catch (e) { return e.constructor.name; } }
for (let round = 0; round < 300; round++) {
    const plain = {}; put(plain, k, round); put(plain, k, round + 1); put(plain, 'name', round); put(plain, k2, 7);
    const frozen = Object.freeze({ [k]: 1 }); const sealed = Object.seal({ [k]: 1 }); const noExt = Object.preventExtensions({});
    let hit = 0; const withSetter = { set [k](v) { hit = v; } }; const child = Object.create(withSetter);
    const ro = Object.create(Object.defineProperty({}, k, { value: 1, writable: false }));
    const arr = [1, 2]; const p = new Proxy({}, { set(t, key, v) { t[key] = v * 2; return true; } });
    const fn = function () {}; class C { constructor() { this[k] = round; this[k2] = 1; } }
    const c = new C(); const d = new C(); delete d[k]; put(d, k, 5);
    const r = [plain[k] - round, plain.name - round, plain[k2], put(frozen, k, 9), frozen[k], put(sealed, k, 9), sealed[k], put(sealed, k2, 1), sealed[k2],
        put(noExt, k, 1), noExt[k], put(child, k, 33), hit, Object.getOwnPropertySymbols(child).length, put(ro, k, 2), ro[k],
        put(arr, 'length', 1), arr.length, put(arr, '5', 9), arr.length, put(arr, k, 3), arr[k], put(p, k, 4), p[k], put(fn, 'name', 1), put(fn, k, 2), fn[k],
        c[k] - round, d[k], Object.getOwnPropertySymbols(d).map(String).join('|'), put('str', k, 1), put(5, 'x', 1), put(null, k, 1)];
    const dict = {}; for (let i = 0; i < 40; i++) put(dict, 'p' + i, i); for (let i = 0; i < 40; i += 2) delete dict['p' + i]; put(dict, k, 1); put(dict, 'p3', 'x'); r.push(dict[k], dict.p3, Object.keys(dict).length);
    const proto = {}; const kid = Object.create(proto); put(kid, k, 1); Object.defineProperty(proto, k2, { set(v) { hit = 'proto' + v; } }); put(kid, k2, 8); r.push(hit, Object.getOwnPropertySymbols(kid).length);
    const line = r.join(',');
    if (out.indexOf(line) < 0) out.push(line);
}
return out.join(' / ');
})())js", "<test>").toString(),
             std::string("1,0,7,TypeError,1,ok,9,TypeError,,TypeError,,ok,33,0,TypeError,1,ok,1,ok,6,ok,3,ok,8,TypeError,ok,2,0,5,Symbol(k2)|Symbol(k),TypeError,TypeError,TypeError,1,x,20,proto8,1"));
}

TEST(aShortStringJoinedWithAnIntegerOrAnEmptyString)
{
    js::Context ctx;
    CHECK_EQ(ctx.eval(R"js((function () {
const out = [];
function join(a, b) { return a + b; }
for (let i = 0; i < 300; i++) { join('k', i); join(i, 'k'); join('', i); join(i, ''); }
out.push(join('a', 0), join('a', -2147483648), join(2147483647, 'b'), join(-5, 'x'), join('é', 12), join('', 7), join(7, ''), join('', ''), join('', -0),
    join('x'.repeat(21), 1234567890), join('x'.repeat(22), -1234567890).length, join('x'.repeat(40), 123456), join('k', 1.5), join('k', 4294967296), join('k', null), join(1, 2),
    typeof join('', 5), join('', 'same'), join('k', 3).length);
return out.join(',');
})())js", "<test>").toString(),
             std::string("a0,a-2147483648,2147483647b,-5x,é12,7,7,,0,xxxxxxxxxxxxxxxxxxxxx1234567890,33,xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx123456,k1.5,k4294967296,knull,3,string,same,2"));
}

TEST(bigIntOperatorsOnValuesOfOneLimb)
{
    js::Context ctx;
    CHECK_EQ(ctx.eval(R"js((function () {
const vals = [0n, 1n, -1n, 5n, -5n, 0xffffffffffffffffn, -0xffffffffffffffffn, 0x8000000000000000n, -0x8000000000000000n, 0x7fffffffffffffffn, 123456789012345678n, -987654321n, 0x10000000000000000n, -0x10000000000000001n];
function ops(a, b) { return [a + b, a - b, a * b, a & b, a | b, a ^ b]; }
let sum = 0n, n = 0;
for (let round = 0; round < 4; round++)
    for (const a of vals) for (const b of vals) for (const v of ops(a, b)) { sum = (sum * 1000003n + v) % 0xfffffffffffffffffffffffffffffff1n; n++; }
return [n, sum, ops(-0xffffffffffffffffn, 0xffffffffffffffffn).join(','), ops(0xffffffffffffffffn, 0xffffffffffffffffn).join(','), ops(-0xffffffffffffffffn, -1n).join(',')].join(' ');
})())js", "<test>").toString(),
             std::string("4704 174261206141290265817486879889724771720 0,-36893488147419103230,-340282366920938463426481119284349108225,1,-1,-2 36893488147419103230,0,340282366920938463426481119284349108225,18446744073709551615,18446744073709551615,0 -18446744073709551616,-18446744073709551614,18446744073709551615,-18446744073709551615,-1,18446744073709551614"));
}

TEST(aClassCalledWithoutNewSaysWhatJavaScriptCoreSays)
{
    js::Context ctx;
    // With the name the class itself has; none for a class that got its name from what it was assigned to.
    CHECK_EQ(ctx.eval(R"js((function () {
class K {}
const A = class {};
const anon = (() => class {})();
class D extends K {}
const out = [];
for (const f of [() => K(), () => A(), () => anon(), () => D(), () => K.call({}), () => Reflect.apply(anon, null, []), () => K.bind(null)()]) {
    try { f(); } catch (e) { out.push(e.constructor.name + ': ' + e.message); }
}
for (let i = 0; i < 300; i++) { try { K(); } catch (e) { if (i === 299) out.push(e.message); } }
return out.join('; ') + '; ' + A.name;
})())js", "<test>").toString(),
             std::string("TypeError: Cannot call a class constructor K without |new|; TypeError: Cannot call a class constructor without |new|; "
                         "TypeError: Cannot call a class constructor without |new|; TypeError: Cannot call a class constructor D without |new|; "
                         "TypeError: Cannot call a class constructor K without |new|; TypeError: Cannot call a class constructor without |new|; "
                         "TypeError: Cannot call a class constructor K without |new|; Cannot call a class constructor K without |new|; A"));
}

TEST(aGlobalMatchOfOneCharacterGivesWhatTheGeneralWayGives)
{
    js::Context ctx;
    CHECK_EQ(ctx.eval(R"js(
var out = [];
// The same pattern as a class takes the general way.
function same(text, one, general) {
  one.lastIndex = 3; general.lastIndex = 3;
  var a = text.match(one), left = [RegExp.lastMatch, RegExp.leftContext.length, RegExp.rightContext.length].join();
  var b = text.match(general), want = [RegExp.lastMatch, RegExp.leftContext.length, RegExp.rightContext.length].join();
  if (one.lastIndex !== 0 || general.lastIndex !== 0) return 'lastIndex';
  if (a === null || b === null) return a === b ? 'null' : 'differ';
  if (left !== want) return left + ' for ' + want;
  if (a.length !== b.length || !Array.isArray(a) || 'index' in a) return 'length';
  for (var i = 0; i < b.length; i++) if (a[i] !== b[i]) return 'element ' + i;
  a.push('x'); a[0] = 1.5;
  return a.length - 1;
}
var latin = '', wide = '', rope = '';
for (var i = 0; i < 3000; i++) { latin += i % 7 ? 'ab\xe9' : 'a\n'; wide += i % 5 ? '\u0142b' : '\n\ud83d\ude00'; }
for (var size of [0, 1, 7, 8, 9, 15, 16, 17, 100, 4095, 4096, 4097, 8000]) {
  out.push(size + ':' + same(latin.slice(0, size), /\n/g, /[\n]/g) + ' ' + same(wide.slice(1, size), /\n/g, /[\n]/g) + ' ' + same(latin.slice(3, size), /a/g, /[a]/g));
}
out.push(same(latin, /z/g, /[z]/g), same('', /a/g, /[a]/g), same('Aa.a', /\./g, /[.]/g));
out.push(same('AaAa', /a/gi, /[a]/gi), same('AaAa', /a/gu, /[a]/gu), same('AaAa', /a/gv, /[a]/gv), same('aaba', /a/gy, /[a]/gy), same('a\u0142\u0142', /\u0142/g, /[\u0142]/g));
out.push(same('\ud83d\ude00', /\ud83d/g, /[\ud83d]/g), String('\ud83d\ude00'.match(/\ud83d/gu)));
for (var n of [1, 2, 3, 4, 5, 1023, 1024, 1025, 40000]) out.push(same('q'.repeat(n) + '-'.repeat(5000), /q/g, /[q]/g));
function joined(k) { rope = 'x'; for (var i = 0; i < k; i++) rope = (i & 1 ? 'n' : 'm\n') + rope + 'n'; return rope; }
out.push(joined(400).match(/n/g).length, joined(400).match(/\n/g).length, same(joined(400), /n/g, /[n]/g));
var bytes = JSON.stringify([latin]);  // (the engine keeps it as bytes)
out.push(same(bytes, /n/g, /[n]/g), same(bytes, /\xe9/g, /[\xe9]/g));
var frozen = /a/g; Object.defineProperty(frozen, 'lastIndex', { writable: false });
try { 'aaa'.match(frozen); out.push('none'); } catch (e) { out.push(e.name); }
var kept = []; for (var i = 0; i < 300; i++) kept.push('a,b,,c'.repeat(i).match(/,/g));
out.push(kept[0], kept[299].length, kept.reduce(function (n, a) { return n + (a ? a.join('').length : 0); }, 0));
out.join('|');
)js").toString(),
             std::string("0:null null null|1:null null null|7:1 null 1|8:1 null 1|9:1 null 2|15:1 1 4|16:1 1 4|17:1 1 4|100:5 9 33|4095:205 372 1432|4096:205 372 1432|4097:205 372 1432|8000:400 599 2798|null|null|1|4|2|2|2|2|1|null|1|2|3|4|5|1023|1024|1025|40000|600|200|600|429|2571|TypeError||897|134550"));
}

TEST(aRegExpLiteralIsCompiledWhenItIsFirstUsed)
{
    js::Context ctx;
    // What does not match reads the literal as written; each way of matching compiles it then, once for all its objects.
    CHECK_EQ(ctx.eval(R"js((function () {
const make = () => /(?<year>\d{4})-(\d\d)/gy;
const a = make(), b = make();
const out = [a.source, a.flags, a.lastIndex, String(a), a.global, a.sticky, a === b, a instanceof RegExp];
out.push(b.exec('2026-11')?.groups.year, b.lastIndex, a.test('x2026-11'), '2026-11 2025-01'.replace(/(\d+)-(\d+)/g, '$2/$1'));
out.push('a1b22c'.split(/\d+/y).join('|'), 'aXbxc'.match(/x/gi).length, [...'k1k22'.matchAll(/k(\d+)/g)].map((m) => m[1]).join('+'), 'abc'.search(/c/));
const copy = new RegExp(/[a-c]+/i);
out.push(copy.exec('xxABCx')[0], /never used/.source.length);
return out.join(',');
})())js", "<test>").toString(),
             std::string("(?<year>\\d{4})-(\\d\\d),gy,0,/(?<year>\\d{4})-(\\d\\d)/gy,true,true,false,true,2026,7,false,11/2026 01/2025,a|b|c,2,1+22,2,ABC,10"));
}

TEST(arrayDestructuringClosesItsIteratorWhenItEndsEarly)
{
    js::Context ctx;
    const char* program =
        "var log = [];"
        "function mk(n, throwAt) { let i = 0; return { [Symbol.iterator]() { return this; },"
        "  next() { if (i === throwAt) throw new Error('next'); return { done: i >= n, value: i++ }; },"
        "  return() { log.push('return'); return {}; } }; }"
        // A default that throws once the iterator is done: nothing to close.
        "try { var [a = (() => { throw 1; })()] = mk(0); } catch (e) { log.push('c' + e); }"
        // A target that throws, and one whose reference cannot be made.
        "try { var o = { set x(v) { throw 2; } }; [o.x] = mk(3); } catch (e) { log.push('c' + e); }"
        "try { [{}.x.y] = mk(5); } catch (e) { log.push('c' + e.constructor.name); }"
        // An iterator whose next throws is done, and is not closed.
        "try { var [p, q] = mk(5, 1); } catch (e) { log.push('c' + e.message); }"
        // A generator returned from while a default waits.
        "function* g() { var [x = yield] = mk(3); }"
        "var it = g(); it.next(); log.push(JSON.stringify(it.return(7)));"
        // The plain ways still close an iterator the pattern did not use up, once.
        "var [m, n] = mk(5); log.push(m + n);"
        "let s1 = 1, s2 = 2; [s1, s2] = [s2, s1]; log.push(s1, s2);"
        "log.join(' ')";
    CHECK_EQ(ctx.eval(program).toString(),
             std::string("c1 return c2 return cTypeError cnext return {\"value\":7,\"done\":true} return 1 2 1"));
    // The `return` of a generator suspended in a pattern closes the iterator as a `return` statement would: what the
    // iterator's `return` throws, or gives back that is no object, is the result. An iterator with no `next` is closed too.
    CHECK_EQ(run("var r = []; function src(ret) { var it = { next() { return { done: false }; }, return: ret };"
                 "  return { [Symbol.iterator]() { return it; } }; }"
                 "function* g(s) { var x; [x = yield] = s; } function* h(s) { for (var [a = yield] of [s]) {} }"
                 "[g, h].forEach(function (f) { [function () { throw new RangeError('r'); }, function () { return null; }, function () { return {}; }]"
                 "  .forEach(function (ret) { var i = f(src(ret)); i.next(); try { i.return(); r.push('ok'); } catch (e) { r.push(e.name); } }); });"
                 "var closed = 0, bare = { [Symbol.iterator]() { return { return() { closed++; return {}; } }; } }; var [] = bare;"
                 "try { var [k] = bare; } catch (e) { r.push(e.name); } r.push(closed); r.join()"),
             std::string("RangeError,TypeError,ok,RangeError,TypeError,ok,TypeError,1"));
}

TEST(statementsHaveTheValuesTheLanguageGivesThem)
{
    js::Context::Options options;
    options.runtimeCode = true;
    js::Context ctx(options);
    const char* program =
        "[eval('1; for (var x of [2]) { break; }'), eval('2; while (true) { break; }'), eval('3; do { 4; break; } while (0)'),"
        " eval('5; if (true) {}'), eval('6; try { 7; } finally { 8; }'), eval('9; switch (1) { case 1: }'),"
        " eval('a: { 10; break a; }'), eval('11; var z = 1;'), eval('12; for (var i = 0; i < 2; i++) { if (i) continue; 13; }'),"
        " eval('do { try { 1; break; } finally { 2; } } while (0)'), eval('do { try { 1; } finally { 2; break; } } while (0)'),"
        " eval('14; with ({}) {}'), eval('15; try { throw 1; } catch (e) {}'), eval('16; function q() {}'),"
        " eval('17; do { 18; continue; } while (0)')].map(String).join()";
    CHECK_EQ(ctx.eval(program).toString(),
             std::string("undefined,undefined,4,undefined,7,undefined,10,11,undefined,1,2,undefined,undefined,16,18"));
    // A program's value is its last statement's in the same way.
    CHECK(ctx.eval("1; if (true) {}").isUndefined());
    CHECK_EQ(ctx.eval("1; if (true) { 2; }").toDouble(), 2.0);
}

TEST(usingDeclarationsDisposeOfTheirValues)
{
    // Last declared, first disposed of; at the end of the block, of the function, of each pass of a for-of, of a for.
    CHECK_EQ(run("const log = []; const res = (n) => ({ [Symbol.dispose]() { log.push('d' + n); } });"
                 "{ using a = res(1), b = res(2); log.push('body'); }"
                 "function f() { using a = res(3); return log.push('ret'); } f();"
                 "for (using x of [res(4), res(5)]) { log.push('it'); continue; }"
                 "for (using y = res(6); ;) { break; }"
                 "function* g() { using a = res(7); yield 1; yield 2; } for (const v of g()) { break; }"
                 "L: for (using x of [res(8)]) { for (;;) { break L; } }"
                 "{ using n = null, u = undefined; }"
                 "log.join()"),
             std::string("body,d2,d1,ret,d3,it,d4,it,d5,d6,d7,d8"));
    // The error of the block is under the error of a disposer.
    CHECK_EQ(run("var out; try { { using a = { [Symbol.dispose]() { throw 'late'; } }; throw 'early'; } }"
                 "catch (e) { out = [e instanceof SuppressedError, Error.isError(e), e.error, e.suppressed].join(); } out"),
             std::string("true,true,late,early"));
    CHECK_EQ(run("try { { using a = 5; } } catch (e) { e instanceof TypeError }"), std::string("true"));
    CHECK_EQ(run("try { { using a = {}; } } catch (e) { e instanceof TypeError }"), std::string("true"));
    CHECK_EQ(run("var using = [1], x = 0; { using[x] = 7; } using[0]"), std::string("7"));
    CHECK_THROWS(run("using a = null;"), script::ErrorCode::SyntaxError);
    CHECK_THROWS(run("{ using a; }"), script::ErrorCode::SyntaxError);
    CHECK_THROWS(run("{ using a = null, [b] = null; }"), script::ErrorCode::SyntaxError);
    CHECK_THROWS(run("switch (1) { case 1: using a = null; }"), script::ErrorCode::SyntaxError);
    CHECK_THROWS(run("if (1) using a = null;"), script::ErrorCode::SyntaxError);
    CHECK_THROWS(run("{ using a = null; a = 1; }"), script::ErrorCode::TypeError);

    js::Context ctx;
    ctx.eval("var out; (async function () { const l = [];"
             "{ await using a = { async [Symbol.asyncDispose]() { l.push('async'); } }, b = { [Symbol.dispose]() { l.push('sync'); } };"
             "  using c = { [Symbol.dispose]() { l.push('c'); } }; l.push('body'); }"
             "l.push('after');"
             "try { { await using a = { [Symbol.asyncDispose]() { return Promise.reject('rejected'); } }; throw 'thrown'; } }"
             "catch (e) { l.push(e.error, e.suppressed); }"
             "for await (await using x of [{ async [Symbol.asyncDispose]() { l.push('pass end'); } }]) { l.push('pass'); }"
             "return l.join(); })().then((v) => { out = v; });");
    ctx.runJobs();
    CHECK_EQ(ctx.eval("out").toString(), std::string("body,c,sync,async,after,rejected,thrown,pass,pass end"));
}

TEST(disposableStacks)
{
    CHECK_EQ(run("const log = []; const s = new DisposableStack();"
                 "s.use({ [Symbol.dispose]() { log.push('use'); } }); s.adopt(5, (v) => log.push('adopt' + v)); s.defer(() => log.push('defer'));"
                 "const t = s.move(); log.push(s.disposed, t.disposed); t.dispose(); t.dispose(); log.push(t.disposed);"
                 "{ using u = new DisposableStack(); u.defer(() => log.push('by using')); }"
                 "log.join()"),
             std::string("true,false,defer,adopt5,use,true,by using"));
    CHECK_EQ(run("try { const s = new DisposableStack(); s.dispose(); s.defer(() => 1); } catch (e) { e instanceof ReferenceError }"), std::string("true"));
    CHECK_EQ(run("const e = new SuppressedError(1, 2, 'm'); [e.error, e.suppressed, e.message, e.name, e instanceof Error].join()"),
             std::string("1,2,m,SuppressedError,true"));
    CHECK_EQ(run("var closed = 0; const it = { __proto__: Iterator.prototype, return() { closed++; return {}; } }; { using i = it; } closed"), std::string("1"));
    js::Context ctx;
    ctx.eval("var out = []; const s = new AsyncDisposableStack();"
             "s.use({ async [Symbol.asyncDispose]() { out.push('use'); } }); s.defer(async () => { out.push('defer'); });"
             "s.disposeAsync().then(() => out.push('done', s.disposed));");
    ctx.runJobs();
    CHECK_EQ(ctx.eval("out.join()").toString(), std::string("defer,use,done,true"));
}

TEST(patternTargetsAreEvaluatedBeforeTheirValues)
{
    // The object and the key of a member target come first: the iterator is not stepped, and is closed, when they throw.
    CHECK_EQ(run("var n = 0, r = 0; var iterator = { next() { n++; return { done: true }; }, return() { r++; return {}; } };"
                 "var iterable = { [Symbol.iterator]() { return iterator; } };"
                 "try { [{}[(() => { throw 1; })()]] = iterable; } catch (e) {} [n, r].join()"),
             std::string("0,1"));
    CHECK_EQ(run("var o = {}; [o.x, o['y'] = 5, ...o.z] = [1, undefined, 3, 4]; ({ p: o.p, ...o.q } = { p: 7, w: 8 }); JSON.stringify(o)"),
             std::string("{\"x\":1,\"y\":5,\"z\":[3,4],\"p\":7,\"q\":{\"w\":8}}"));
    // A computed key is evaluated and made a key once, with a rest element too.
    CHECK_EQ(run("var c = 0; const k = { toString() { c++; return 'a'; } }; var a, r; ({ [k]: a, ...r } = { a: 1, b: 2 }); [c, a, JSON.stringify(r)].join()"),
             std::string("1,1,{\"b\":2}"));
}

TEST(earlyErrorsOfPatternsAndLexicalNames)
{
    for (const char* source : {"var x; [...x,] = [];", "var x; [...x = 1] = [];", "var a, b; ({...a, b} = {});", "var a; ({...{a}} = {});",
                               "let let = 1;", "const let = 1;", "for (let let of []) ;", "let [let] = [];",
                               "for (let x of []) { var x; }", "for (const x in {}) { var x; }", "for (let x;;) { var x; break; }",
                               "for (let [a, a] of []) ;", "try {} catch ([e]) { var e; }",
                               "'use strict'; eval = 1;", "'use strict'; function f() { arguments = 1; }", "'use strict'; eval++;",
                               "'use strict'; [eval] = [];", "'use strict'; for (arguments in {}) ;",
                               "class C { static { class await {} } }", "class C { static { (await => 0); } }"})
        CHECK_THROWS(run(source), script::ErrorCode::SyntaxError);
    CHECK_EQ(run("var let = 1; let = 2; let"), std::string("2"));
    CHECK_EQ(run("for (let x of []) { function f() { var x; } } try {} catch (e) { var e; } 'fine'"), std::string("fine"));
    CHECK_EQ(run("class C { static { (() => { let await = 3; C.v = await; })(); } } C.v"), std::string("3"));
}

TEST(parenthesizedPatternsAndEvalInParameterDefaults)
{
    for (const char* source : {"var a; ([a]) = [];", "var a; ({a}) = {};", "var a; [(a = 1)] = [];", "var a; [([a])] = [];", "var a; (a = 1) = 2;"})
        CHECK_THROWS(run(source), script::ErrorCode::SyntaxError);
    CHECK_EQ(run("var a, b, o = {}; [(a)] = [1]; ({ x: (b) } = { x: 2 }); [(o.p)] = [3]; const f = ([x], {y}) => x + y; [a, b, o.p, f([1], { y: 2 })].join()"),
             std::string("1,2,3,3"));
    // A var of eval code in a default value cannot have the name of a parameter, or of the function's arguments.
    script::Context::Options options;
    options.runtimeCode = true;
    js::Context ctx(options);
    CHECK_THROWS(ctx.eval("function f1(a, b = eval('var a')) {} f1();"), script::ErrorCode::SyntaxError);
    CHECK_THROWS(ctx.eval("function f2(p = eval('var arguments')) {} f2();"), script::ErrorCode::SyntaxError);
    CHECK_EQ(ctx.eval("function f3(p = eval('var q = 5'), r = q) { return r; } const g = (p = eval('var arguments = 9')) => arguments; [f3(), g()].join()").toString(),
             std::string("5,9"));
}

TEST(earlyErrorsOfNamesTargetsLabelsAndLiterals)
{
    for (const char* source : {"var x = ({ bre\\u0061k }) => {};", "var x = ({ default }) => {};", "var af = ()\n=> {};", "var import = 123;",
                               "var o = {}; o.\"\";", "x: x: 0;", "var async; for (async of [1]) ;", "var g = function* yield() {};",
                               "(async function* await() {});", ".0_e1", "0 && 0 ?? true;", "0 ?? 0 || true;", "var a = { fn() {} }; a?.fn`x`;",
                               "var a = {}; a?.b = 1;", "var a = {}; a?.b++;", "var x = {}; [x?.y = 42] = [23];", "({ a = 1 });",
                               "({ __proto__: null, '__proto__': null });", "({ get a(p) {} });", "({ set a(...p) {} });", "import.meta;",
                               "function f() { try {} catch (e) { function e() {} } }", "function f() { try {} catch (e) { let e; } }",
                               "for (;false;) l1: l2: function f() {}", "if (0) l: function f() {}", "'use strict'; l: function g() {}",
                               "'use strict'; yield: 1;", "(function* () { ({ yield } = {}); });", "class C { static { return; } }"})
        CHECK_THROWS(run(source), script::ErrorCode::SyntaxError);
    CHECK_EQ(run("var a, r = [], o = { p: { q: 1 } }; ({ a = 1 } = {}); ({ __proto__: r[0], __proto__: r[1] } = { __proto__: 5 });"
                 "x: { y: { break x; } } l: function lf() {} for (async in { k: 1 }) ; (o?.p).q = 2;"
                 "[a, r.length, (0 && 0) ?? 3, 1 || (null ?? 2), 1_0.5_0e1_0, async, o.p.q, try_()].join();"
                 "function try_() { try { throw 1; } catch (e) { var e = 2; return e; } }"),
             std::string("1,2,0,1,105000000000,k,2,2"));
}

TEST(aFunctionOfABlockIsAVarOnlyWhereThatMakesNoClash)
{
    // The name of catch (f) is no obstacle: the var outside gets the function.
    CHECK_EQ(run("(function () { var before = f; try { throw null; } catch (f) { { function f() { return 123; } } } return [before, typeof f, f()].join(); })()"),
             std::string(",function,123"));
    // The names of a catch pattern, a parameter and a let of the program are.
    CHECK_EQ(run("(function () { try { throw {}; } catch ({ f }) { { function f() {} } } return typeof f; })()"), std::string("undefined"));
    CHECK_EQ(run("(function (f = 123) { var first = f; { function f() {} } return [first, f].join(); })()"), std::string("123,123"));
    CHECK_EQ(run("let f = 123; { function f() {} } f"), std::string("123"));
}

TEST(aNameInAWithIsLookedUpOnceForAnAssignment)
{
    // The object that had the name gets the value, even when reading or the right side took the name off it.
    CHECK_EQ(run("function f() { var x = 0; var scope = { get x() { delete this.x; return 6; } }; with (scope) { x /= 3; } return [scope.x, x].join(); } f()"),
             std::string("2,0"));
    CHECK_EQ(run("function f() { var x = 0; var scope = { x: 1 }; with (scope) { x = (delete scope.x, 2); } return [scope.x, x].join(); } f()"),
             std::string("2,0"));
    CHECK_EQ(run("function f() { var x = 0; var scope = { get x() { delete this.x; return 1; } }; with (scope) { x++; } return [scope.x, x].join(); } f()"),
             std::string("2,0"));
    CHECK_THROWS(run("var scope = { get x() { delete this.x; return 2; } }; with (scope) { (function () { 'use strict'; x--; })(); }"),
                 script::ErrorCode::ReferenceError);
    // delete of a name the object has takes it off the object; delete of a super property is a ReferenceError.
    CHECK_EQ(run("var p3 = 3; var o = { p3: 'c' }; with (o) { var del = delete p3; } [del, o.p3, p3].join()"), std::string("true,,3"));
    CHECK_THROWS(run("class C { static m() { delete super.x; } } C.m();"), script::ErrorCode::ReferenceError);
    // A typed array on the prototype chain takes a numeric name it has no element for.
    CHECK_EQ(run("const r = Object.create(new Int8Array(1)); r[1.5] = 1; r[-1] = 1; r[0] = 7; [Object.keys(r).join(), r[0]].join()"), std::string("0,7"));
}

TEST(earlyErrorsOfImportCallsAccessorsAndPrivateNames)
{
    for (const char* source : {"new import('x');", "import(...['x']);", "im\\u0070ort('x');", "function f() { new.t\\u0061rget; }",
                               "class C { get a(p) {} }", "class C { set a(p, q) {} }", "var r; ({...r,} = {});", "({ #m() {} });",
                               "class C { #x; m() { const { #x: x } = this; } }", "class C { #m; f() { return super.#m; } }",
                               "'use strict'; public = 42;", "({ get x() { 'use strict'; return static; } });"})
        CHECK_THROWS(run(source), script::ErrorCode::SyntaxError);
    CHECK_EQ(run("var public = 1, r; ({ ...r } = { a: 2 }); class C { get a() { return 3; } set a(v) {} } [public, r.a, new C().a].join()"),
             std::string("1,2,3"));
}

TEST(aLoopHeadNameIsNotReadableInItsCollection)
{
    CHECK_THROWS(run("let x = 1; for (let x of [x]) {}"), script::ErrorCode::ReferenceError);
    CHECK_THROWS(run("function f() { let x = 1; for (const x in { [x]: 1 }) {} } f();"), script::ErrorCode::ReferenceError);
    CHECK_EQ(run("var s = 0; let x = [1, 2]; for (let y of x) s += y; for (const [a, b] of new Map([[3, 4]])) s += a + b; s"), std::string("10"));
}

TEST(aStoreThroughSuperStartsAtTheHomeObjectsPrototype)
{
    // The setter of the prototype runs with `this` as the receiver; with none, `this` gets the property.
    CHECK_EQ(run("var proto = { _x: 0, set x(v) { this._x = v; }, y: 5 };"
                 "var o = { __proto__: proto, set x(v) { super.x = v; }, m() { super.y = 7; return super.y; },"
                 "          n(k) { super[k] += 1; return this[k]; }, d() { [super.p, super['q']] = [1, 2]; return this.p + this.q; } };"
                 "o.x = 3; [o._x, proto._x, o.m(), o.y, proto.y, o.n('y'), o.d()].join()"),
             std::string("3,0,5,7,5,6,3"));
    CHECK_EQ(run("class A { set v(x) { this.got = x; } } class B extends A { set v(x) { super.v = x * 2; } }"
                 "var b = new B(); for (var i = 0; i < 3000; i++) b.v = i;"
                 "var none = { f() { 'use strict'; super.x = 1; } }; Object.setPrototypeOf(none, null); var threw = false;"
                 "try { none.f(); } catch (e) { threw = e instanceof TypeError; } [b.got, threw].join()"),
             std::string("5998,true"));
    // A class field and a store through `super` on a proxy go through its traps.
    CHECK_EQ(run("var log = []; var p = new Proxy({}, { defineProperty(t, k, d) { log.push('define ' + k); return Reflect.defineProperty(t, k, d); },"
                 "  getOwnPropertyDescriptor(t, k) { log.push('get ' + k); return Reflect.getOwnPropertyDescriptor(t, k); } });"
                 "class A { constructor() { return p; } } class B extends A { f = 1; constructor() { super(); super.g = 2; } }"
                 "new B(); log.join() + ':' + p.f + p.g"),
             std::string("define f,get g,define g:12"));
}

TEST(lexicalDeclarationsOfAScriptAreNoPropertiesOfTheGlobalObject)
{
    CHECK_EQ(run("let a = 1; const b = 2; class C {} [typeof globalThis.a, typeof globalThis.b, typeof globalThis.C, a + b, typeof C,"
                 " delete a, Object.keys(globalThis).indexOf('a'), Reflect.ownKeys(globalThis).some(k => typeof k == 'symbol' && k.description == 'a')].join()"),
             std::string("undefined,undefined,undefined,3,function,false,-1,false"));
    // The dead zone: a read, a typeof, a store and a call from a function made before the declaration ran.
    CHECK_EQ(run("var r = []; function get() { return x; } function t(f) { try { f(); r.push('ok'); } catch (e) { r.push(e.name); } }"
                 "t(get); t(function () { typeof x; }); t(function () { x = 1; }); t(function () { C; });"
                 "let x = 5; class C {} t(get); x = 6; r.push(get()); r.join()"),
             std::string("ReferenceError,ReferenceError,ReferenceError,ReferenceError,ok,6"));
    // A `const` is read-only from every function, also from code that ran before with another global of that name.
    CHECK_EQ(run("function set() { k = 2; } const k = 1; var r = []; try { set(); } catch (e) { r.push(e.name); }"
                 "for (var i = 0; i < 3000; i++) { try { set(); } catch (e) {} } r.push(k); r.join()"),
             std::string("TypeError,1"));
    // A lexical binding hides a property of the global object, which stays, also from code that read the property before.
    // What a script cannot declare: a name that is a `var` or a fixed property of the global object.
    js::Context on;
    const auto each = [&](const char* source) {
        try {
            return on.eval(source, "<test>.js", script::Language::JavaScript).toString();
        } catch (const script::Error& e) {
            return std::string(e.what()).substr(0, 11);
        }
    };
    CHECK_EQ(each("function read() { return Array; } for (var i = 0; i < 3000; i++) read(); typeof read()"), std::string("function"));
    CHECK_EQ(each("let Array = 7; [read(), typeof globalThis.Array].join()"), std::string("7,function"));
    CHECK_EQ(each("var v = 1; let l = 2; l"), std::string("2"));
    CHECK_EQ(each("var early = 1; let v = 3;"), std::string("SyntaxError"));
    CHECK_EQ(each("typeof early"), std::string("undefined"));  // a script that cannot declare all its names declares none
    CHECK_EQ(each("var l;"), std::string("SyntaxError"));
    CHECK_EQ(each("let undefined;"), std::string("SyntaxError"));
    CHECK_EQ(each("function NaN() {}"), std::string("TypeError: "));
    // A later script sees the binding, and may declare the name again (Context::Options::redeclare).
    CHECK_EQ(each("l + 1"), std::string("3"));
    CHECK_EQ(each("let l = 10; l"), std::string("10"));
    js::Context::Options strict;
    strict.redeclare = false;
    js::Context once(strict);
    CHECK_EQ(once.eval("let q = 1; q", "<test>.js", script::Language::JavaScript).toString(), std::string("1"));
    bool threw = false;
    try {
        once.eval("let q = 2;", "<test>.js", script::Language::JavaScript);
    } catch (const script::Error&) {
        threw = true;
    }
    CHECK(threw);
    // Eval code: an indirect eval has lexical declarations of its own, and its `var` does not take the name of a lexical
    // binding of the global scope or pass one of its caller; a strict eval has variables of its own.
    js::Context::Options options;
    options.runtimeCode = true;
    js::Context ev(options);
    const auto evaluate = [&](const char* source) { return ev.eval(source, "<test>.js", script::Language::JavaScript).toString(); };
    CHECK_EQ(evaluate("let g = 1; var r = []; (0, eval)('let inner = 2; r.push(inner + g)'); r.push(typeof inner);"
                      "try { (0, eval)('var g;'); r.push('ok'); } catch (e) { r.push(e.name); }"
                      "try { (function () { { let z; { eval('var z;'); } } })(); r.push('ok'); } catch (e) { r.push(e.name); }"
                      "(function () { 'use strict'; var s = 0; (function () { eval('var s = 1'); r.push(s); })(); })();"
                      "(0, eval)('var made = 1'); r.push(Object.getOwnPropertyDescriptor(globalThis, 'made').configurable); r.join()"),
             std::string("3,undefined,SyntaxError,SyntaxError,0,true"));
}

TEST(whatSloppyCodeMayWriteThatStrictCodeMayNot)
{
    // (`Function` makes the code that must not compile.)
    const auto ev = [](const char* source) {
        js::Context::Options options;
        options.runtimeCode = true;
        js::Context ctx(options);
        return ctx.eval(source, "<test>").toString();
    };
    // A word that is reserved only in some code is a name elsewhere, written with an escape or not.
    CHECK_EQ(ev("var impl\\u0065ments = 1, l\\u0065t = 2, yi\\u0065ld = 3, \\u0061wait = 4, \\u0061sync = 5;"
                 "var r = []; for (\\u0061sync of [7]) r.push(async); [implements + let + yield + await, r[0]].join()"),
             std::string("10,7"));
    CHECK_EQ(ev("var r = []; ['\"use strict\"; var impl\\\\u0065ments;', 'var v\\\\u0061r;', 'function* g() { var yi\\\\u0065ld; }',"
                 " 'async function f() { var \\\\u0061wait; }', 'class l\\\\u0065t {}']"
                 ".forEach(function (s) { try { Function(s); r.push('ok'); } catch (e) { r.push(e.name); } }); r.join()"),
             std::string("SyntaxError,SyntaxError,SyntaxError,SyntaxError,SyntaxError"));
    // `let` as a variable: the body of a statement, and the head of a `for`.
    CHECK_EQ(ev("var let = 0, o = { k: 1 }, r = []; if (true) let\n{ r.push('block'); }\n"
                 "for (let; ;) break; for (let = 3; ;) break; r.push(let); for (let in o) ; r.push(let); r.join()"),
             std::string("block,3,k"));
    // A call as a target: the call is made, then a ReferenceError; an early error in strict code and in a pattern.
    CHECK_EQ(ev("var n = 0, r = []; function f() { n++; return {}; }"
                 "[function () { f() = r.push('rhs'); }, function () { f() += 1; }, function () { f()++; }, function () { --f(); },"
                 " function () { for (f() in { a: 1 }) ; }, function () { for (f() of [1]) ; }]"
                 ".forEach(function (t) { try { t(); r.push('ok'); } catch (e) { r.push(e.name); } }); r.push(n);"
                 "['\"use strict\"; f() = 1;', '[f()] = [];', 'f() &&= 1;', 'f?.() = 1;', 'new f() = 1;', 'f()`` = 1;']"
                 ".forEach(function (s) { try { Function(s); r.push('ok'); } catch (e) { r.push(e.name); } }); r.join()"),
             std::string("ReferenceError,ReferenceError,ReferenceError,ReferenceError,ReferenceError,ReferenceError,6,"
                         "SyntaxError,SyntaxError,SyntaxError,SyntaxError,SyntaxError,SyntaxError"));
    // `for (var a = 1 in o)`, an `in` between `?` and `:` in a `for` head, and a field named get before a generator.
    CHECK_EQ(ev("var r = []; for (var a = (r.push('init'), 5) in {}) ; r.push(a); for (var b = 0 in { k: 1 }) r.push(b);"
                 "for (var c = true ? 'k' in { k: 1 } : 0; c; c = false) r.push(c);"
                 "class C { get\n*g() { yield 1; } } r.push('get' in new C(), typeof C.prototype.g);"
                 "try { Function('\"use strict\"; for (var a = 1 in {}) ;'); } catch (e) { r.push(e.name); } r.join()"),
             std::string("init,5,k,true,true,function,SyntaxError"));
    // A tagged template may have an escape that is none: the chunk is undefined, and its raw form is as written.
    CHECK_EQ(ev("function tag(s) { return s.map(String).join('/') + '|' + s.raw.join('/'); }"
                 "var r = [tag`\\xg${0}ok\\n${1}\\01`, tag`\\u{110000}`]; try { Function('`\\\\xg`'); } catch (e) { r.push(e.name); } r.join()"),
             std::string("undefined/ok\n/undefined|\\xg/ok\\n/\\01,undefined|\\u{110000},SyntaxError"));
    // A member that one expression reads and then stores has its key made once, in compiled code too.
    CHECK_EQ(ev("var n = 0, key = { toString() { n++; return 'p'; } }, o = { p: 1 };"
                "o[key] += 1; o[key]++; ++o[key]; o[key] ||= 5; o[key] &&= 7; o[key] ?\?= 1; o[key] **= 2;"
                "function hot() { var c = 0, k = { toString() { c++; return 'q'; } }, t = { q: 0 };"
                "  for (var i = 0; i < 30000; i++) { t[k] += 1; t[k]++; } return [c, t.q]; }"
                "var m = 0, two = { toString() { m++; return 'z'; } }, w = {}; var read = w[two]; w[two] = 1; [n, o.p, hot(), m].join()"),
             std::string("7,49,60000,60000,2"));
    // An anonymous class takes the name of the variable it is assigned to; a target in parentheses gives no name.
    CHECK_EQ(ev("var cls, fn, keeps; cls = class {}; (fn) = function () {}; keeps = class { static name() {} };"
                "[cls.name, JSON.stringify(fn.name), typeof keeps.name].join()"),
             std::string("cls,\"\",function"));
    // A hashbang line ends at a line separator, and `-->` after comments at the start of the source is a comment.
    CHECK_EQ(ev("#! hashbang\xe2\x80\xa8" "var h = 1; h"), std::string("1"));
    CHECK_EQ(ev("/* a */ /* b */ --> comment\n2"), std::string("2"));
}

TEST(classScopesOfPrivateNamesStaticBlocksAndLoopVariables)
{
    // A class with very many private names (one array holds them, not a variable each).
    std::string big = "class C {";
    for (int i = 0; i < 1500; ++i)
        big += " #p" + std::to_string(i) + " = " + std::to_string(i) + ";";
    big += " #m() { return this.#p7 + this.#p1499; } static has(o) { return #p300 in o; }"
           " sum() { let s = 0; for (let i = 0; i < 1000; i++) s += this.#p1 + this.#m(); return s; }"
           " inner() { return class { #p5 = 'in'; get() { return this.#p5; } }; } set(v) { this.#p1499 = v; return (() => this.#p1499)(); } }"
           "var c = new C(), r = [c.sum(), C.has(c), C.has({}), new (c.inner())().get(), c.set(9)];"
           "try { C.prototype.sum.call({}); } catch (e) { r.push(e.name); } r.join()";
    CHECK_EQ(run(big.c_str()), std::string("1507000,true,false,in,9,TypeError"));
    // The heritage of a class does not see the private names of the class; it sees those of a class around it.
    bool threw = false;
    try {
        run("class C extends class { x = this.#foo; } { #foo; }");
    } catch (const script::Error&) {
        threw = true;
    }
    CHECK(threw);
    CHECK_EQ(run("class Outer { #foo = 4; make() { return class extends class { constructor(o) { this.x = o.#foo; } } { #foo = 1; }; } }"
                 "var o = new Outer(); new (o.make())(o).x"),
             std::string("4"));
    // The `var`s of a static block are its own.
    CHECK_EQ(run("var t = 'outer', probe, inner, f;"
                 "class C { static { var t = 'first'; inner = t; f = () => t; } static { probe = t; }"
                 "          static { var u = 1; function g() { return u; } probe += g(); } } [probe, inner, f(), t, typeof u].join()"),
             std::string("outer1,first,first,outer,undefined"));
    // A closure made by an initializer of a `for` keeps the variable as the initializers left it.
    CHECK_EQ(run("var before, test, body, incr, go = true;"
                 "for (let x = 'outside', _ = before = function () { return x; }; go && (x = 'inside', test = function () { return x; });"
                 "     incr = function () { return x; }) body = function () { return x; }, go = false;"
                 "[before(), test(), body(), incr()].join()"),
             std::string("outside,inside,inside,inside"));
}

TEST(aNameOfAWithObjectIsLookedForAgainBeforeItIsReadOrStored)
{
    // The object is asked whether it has the name (and its unscopables), then asked again before the read or the store.
    CHECK_EQ(run("var log = [], p = new Proxy({ a: 1, f() { return 2; } }, {"
                 "  has(t, k) { log.push('has:' + String(k)); return Reflect.has(t, k); },"
                 "  get(t, k, r) { if (typeof k == 'string') log.push('get:' + k); return Reflect.get(t, k, r); },"
                 "  set(t, k, v, r) { log.push('set:' + k); return Reflect.set(t, k, v, r); } });"
                 "with (p) { a; a = 5; a += 1; f(); } log.join()"),
             std::string("has:a,has:a,get:a,has:a,has:a,set:a,has:a,has:a,get:a,has:a,set:a,has:f,has:f,get:f"));
    // A `var` with an initializer finds its object before the initializer runs; strict code does not read a name that left.
    CHECK_EQ(run("var o = { v: 1 }; with (o) { var v = delete o.v; }"
                 "var gone = { x: 1, get [Symbol.unscopables]() { delete this.x; return undefined; } }, r;"
                 "with (gone) { r = (function () { 'use strict'; try { return x; } catch (e) { return e.name; } })(); } [o.v, v, r].join()"),
             std::string("true,,ReferenceError"));
}

TEST(aVarOfEvalCodeHidesAVariableOfAFunctionAroundTheCaller)
{
    script::Context::Options options;
    options.runtimeCode = true;
    script::Context context(options);
    const auto js = [&](const char* source) { return context.eval(source, "<test>.js", script::Language::JavaScript).toString(); };
    // The `var` is a new variable of the function that called eval; the target of an assignment is found before its
    // right side runs.
    CHECK_EQ(js("function a() { var x = 3; var i = (function () { x *= (eval('var x = 2;'), 4); return x; })(); return [i, x]; }"
                "function b() { var x = 0; var i = (function () { x = (eval('var x;'), 1); return x; })(); return [i, x]; }"
                "a() + ' ' + b()"),
             std::string("2,12 ,1"));
    // Reads, stores, closures and delete see the new variable; the outer one comes back after the delete.
    CHECK_EQ(js("function c() { var x = 1; return (function () { eval('var x = 5; function g() { return x; }'); x++;"
                "  return [x, g(), typeof x, delete x, (() => x)()]; })().concat(x); } c().join()"),
             std::string("6,6,number,true,1,1"));
    // Eval code in eval code declares in the same function; a variable of the caller itself is that variable.
    CHECK_EQ(js("function d() { var x = 1; (function () { eval(\"eval('var x = 7')\"); x = 8; })(); return x; }"
                "function e() { var x = 1; eval('var x = 2'); return x; }"
                "function f() { var x = 1; return (() => { eval('var x = 2'); return x; })() + x; }"
                "var gx = 1; function g() { gx = (eval('var gx = 5'), 2); return gx; } [d(), e(), f(), g(), gx].join()"),
             std::string("1,2,3,5,2"));
}

TEST(evalCodeKnowsTheKindOfTheCallersNamesAndOtherSmallRules)
{
    script::Context::Options options;
    options.runtimeCode = true;
    script::Context context(options);
    const auto js = [&](const char* source) { return context.eval(source, "<test>.js", script::Language::JavaScript).toString(); };
    // Eval code cannot store to a constant of its caller or read a variable in its dead zone; the own name of a function
    // expression takes no store.
    CHECK_EQ(js("function a() { const c = 1; try { eval('c = 2'); } catch (e) { return e.name + c; } }"
                "function b() { try { eval('x'); } catch (e) { return e.name; } let x = 1; }"
                "var f = function B() { eval('B = 1'); return B === f; };"
                "var g = function B() { 'use strict'; try { eval('B = 1'); } catch (e) { return e.name; } };"
                "function h() { let x = 1; const k = 2; return eval('x = 5; x + k + eval(\"x + k\")'); } [a(), b(), f(), g(), h()].join()"),
             std::string("TypeError1,ReferenceError,true,TypeError,14"));
    // A rest parameter of a function whose `arguments` a function inside or eval code can reach.
    CHECK_EQ(js("function r1(...[a]) { eval('1'); return a; }"
                "function r2(q, ...[a, b = eval('a + 1')]) { return [a, b, arguments.length, (() => arguments[0])()]; }"
                "var x = 'outside', p1, p2;"
                "function r3(_ = p1 = function () { return x; }, ...[__ = (eval('var x = \"inside\";'), p2 = function () { return x; })]) {}"
                "r3(); [r1(4), r2(4, 5), p1(), p2(), x].join()"),
             std::string("4,5,6,2,4,inside,inside,outside"));
    // `super` in the default value of a parameter.
    CHECK_EQ(js("var o = { m(x = super.toString) { return x; }, n() { return ((y = super.toString) => y)(); } }; o.toString = null;"
                "[o.m() === Object.prototype.toString, o.n() === Object.prototype.toString].join()"),
             std::string("true,true"));
    // A store to a property of a primitive: a setter or a proxy of its prototypes takes it.
    CHECK_EQ(js("var n = 0, kinds = [];"
                "Object.defineProperty(String.prototype, 't', { set(v) { 'use strict'; n += v; kinds.push(typeof this); }, configurable: true });"
                "''.t = 3; ''['t'] = 4; delete String.prototype.t;"
                "Object.setPrototypeOf(Number.prototype, new Proxy({}, { set(t, k, v, r) { n += 10; kinds.push(typeof r); return true; } }));"
                "0..t = null; (1)['u'] = 2; Object.setPrototypeOf(Number.prototype, Object.prototype);"
                "var strict = (function () { 'use strict'; try { 'abc'.x = 1; } catch (e) { return e.name; } })();"
                "'abc'.x = 1; [n, kinds, strict].join()"),
             std::string("27,string,string,number,number,TypeError"));
    // Early errors: a private name that is not the left side of `in`, an optional chain in parentheses as a target, a
    // lone `super`. A string with a line continuation is no directive.
    CHECK_EQ(js("var r = []; for (const s of ['class C { #f; m() { #f in #f in this; } }', 'class C { #f; m() { for (#f in []) ; } }',"
                "  '(x?.y) = 1', 'super;', 'class C { #f; static m(o) { return [#f in o, 1 + (#f in o)]; } }', 'var a = { b: {} }; (a?.b).c = 1']) {"
                "  try { eval(s); r.push('ok'); } catch (e) { r.push(e.name); } }"
                "function d() { 'use str\\\nict'; return this !== undefined; } r.push(d.call(undefined)); r.join()"),
             std::string("SyntaxError,SyntaxError,SyntaxError,SyntaxError,ok,ok,true"));
}

TEST(completionOfFinallyOptionalEvalAndTargetsInWith)
{
    script::Context::Options options;
    options.runtimeCode = true;
    script::Context context(options);
    const auto js = [&](const char* source) { return context.eval(source, "<test>.js", script::Language::JavaScript).toString(); };
    // A finally block that leaves early gives its own value, or undefined; one that ends keeps the value of the try.
    CHECK_EQ(js("[eval('99; do { -99; try { 39 } catch (e) { -1 } finally { break; -2 }; } while (false);'),"
                " eval('1; do { 2; try { 3 } finally { 4; break; } } while (false)'), eval('1; try { 3 } finally { 4 }')].join()"),
             std::string(",4,3"));
    // `eval?.()` is no direct eval.
    CHECK_EQ(js("var a = 'global'; function fn() { const a = 'local'; return eval?.('a') + eval('a'); } fn()"), std::string("globallocal"));
    // A function in a block named `arguments` is no variable of the function around it.
    CHECK_EQ(js("(function () { var r; { r = arguments(); function arguments() {} } return String(r) + arguments.toString(); })()"),
             std::string("undefined[object Arguments]"));
    // The target of an object pattern property is looked for in a `with` object before the property is read.
    CHECK_EQ(js("var log = [], key = { toString() { log.push('key'); return 'p'; } }, src = { get p() { log.push('get'); } }, dflt = 0, t;"
                "with (new Proxy({}, { has(o, k) { log.push('has:' + String(k)); return false; } })) { var { [key]: t = dflt } = src; }"
                "log.join()"),
             std::string("has:src,has:key,key,has:t,get,has:dflt"));
}

TEST(theCodeOfAnIndirectEvalCompilesItsFunctionsAtTheirFirstCall)
{
    script::Context::Options options;
    options.runtimeCode = true;
    script::Context context(options);
    const auto js = [&](const char* source) { return context.eval(source, "<test>.js", script::Language::JavaScript).toString(); };
    // A declaration, an arrow (its `this` is the global object), a function expression and a method, each with a body long
    // enough to be left for its first call; strict code; an arrow of a direct `eval` that reads `this`.
    CHECK_EQ(js("var pad = '/*' + 'x'.repeat(300) + '*/'; "
                "var r = (0, eval)('var gx = 1; let lx = 2; const cx = 3; function big(a) { ' + pad + ' return a + gx + lx + cx; }' "
                " + 'var arr = () => { ' + pad + ' return this === globalThis; }; var fe = function () { ' + pad + ' lx++; return typeof arguments + lx; };' "
                " + 'class K { m() { ' + pad + ' return lx; } } [big(1), arr(), fe(), new K().m(), (() => typeof this)()].join()'); "
                "var s = (0, eval)('\"use strict\"; var sx = 5; function sf() { ' + pad + ' return sx + (this === undefined ? 1 : 0); } sf()'); "
                "var d = eval('(() => this === globalThis)()'); "
                "[r, typeof gx, typeof lx, typeof big, s, typeof sx, d].join(' ')"),
             std::string("7,true,object3,3,object number undefined function 6 undefined true"));
}

TEST(aTailCallOfStrictCodeDoesNotGrowTheStack)
{
    // The call is what the function returns: directly, or as the last operand of ?:, &&, ||, ?? and the comma, also in a
    // catch block.
    CHECK_EQ(run("'use strict';"
                 "function sum(n, acc) { if (n === 0) return acc; return sum(n - 1, acc + n); }"
                 "function even(n) { return n === 0 ? true : odd(n - 1); } function odd(n) { return n === 0 ? false : even(n - 1); }"
                 "var o = { m(n) { return n ? this.m(n - 1) : this === o; } };"
                 "function h(n) { function getH() { return h; } try { throw 1; } catch (e) { return n && (0, getH()(n - 1)); } }"
                 "[sum(300000, 0), even(300001), o.m(200000), h(100000)].join()"),
             std::string("45000150000,false,true,0"));
    // No tail call: sloppy code, a call in a try block, a call whose result is used.
    CHECK_EQ(run("function sloppy(n) { return n ? sloppy(n - 1) : 1; }"
                 "function guarded(n) { 'use strict'; try { return n ? guarded(n - 1) : 0; } finally { } }"
                 "function used(n) { 'use strict'; return n ? used(n - 1) + 1 : 0; }"
                 "var r = []; for (const f of [sloppy, guarded]) try { f(3000000); r.push('no'); } catch (e) { r.push(e.name); }"
                 "r.push(used(500)); r.join()"),
             std::string("RangeError,RangeError,500"));
}

TEST(aDerivedConstructorDoesNotCatchTheErrorOfWhatItReturns)
{
    // The check of the returned value is outside the try blocks of the constructor.
    CHECK_EQ(run("var caught = 0; class C extends class {} { constructor() { super(); try { return 0; } catch (e) { caught++; return; } } }"
                 "class D extends class {} { constructor(v) { super(); try { return v; } finally { caught += 10; } } }"
                 "var r = []; try { new C(); r.push('no'); } catch (e) { r.push(e.name); }"
                 "var o = {}; r.push(new D(o) === o, new D() instanceof D, caught); r.join()"),
             std::string("TypeError,true,true,20"));
    // A `return` with no value in an async generator awaits nothing: it takes as many turns as the end of the body.
    js::Context ctx;
    ctx.eval("var log = []; async function* a() { return; } async function* b() {}"
             "a().next().then(() => log.push('a')); b().next().then(() => log.push('b'));"
             "Promise.resolve().then(() => log.push(1)).then(() => log.push(2));");
    ctx.runJobs();
    CHECK_EQ(ctx.eval("log.join()").toString(), std::string("a,b,1,2"));
}

TEST(sourceNestedTooDeeplyIsRefused)
{
    script::Context::Options options;
    options.runtimeCode = true;
    script::Context context(options);
    // Each opens a level of the parser's recursion without parentheses or brackets of an expression. A little of it is a
    // program, very much of it an error: with every function compiled at once, and in one that is read ahead only.
    const char* const source =
        "const kinds = [['2 ** ', '2', ''], ['`${', '1', '}`'], ['new ', 'Object', ''], ['let [', 'x', ']', ' = 1']];"
        "const wrap = [s => '(function () { ' + s + ' })', s => 'function f() { ' + s + ' } /*' + 'x'.repeat(70000) + '*/'];"
        "const r = []; for (const [a, b, c, d = ''] of kinds) for (const w of wrap) for (const n of [100, 200000]) {"
        "  const text = a.startsWith('let') ? 'let ' + '['.repeat(n) + b + c.repeat(n) + d : a.repeat(n) + b + c.repeat(n);"
        "  try { (0, eval)(w(text)); r.push('ok'); } catch (e) { r.push(e.name); } } r.join()";
    std::string expected;
    for (int i = 0; i < 8; ++i)
        expected += i ? ",ok,SyntaxError" : "ok,SyntaxError";
    CHECK_EQ(context.eval(source, "<test>.js", script::Language::JavaScript).toString(), expected);
}

TEST(deleteOfAnOptionalChainAndEvalThroughALocalName)
{
    // A chain that stops at a `?.` deletes nothing and gives true.
    CHECK_EQ(run("var o = { a: { b: 1 }, n: null };"
                 "[delete undefined?.x, delete null?.['x'], delete null?.(), delete o.n?.b.c, delete o?.a.b, 'b' in o.a, delete o.a?.['c']].join()"),
             std::string("true,true,true,true,true,false,true"));
    CHECK_EQ(run("'use strict'; var o = Object.freeze({ b: 1 }); var r; try { delete o?.b; r = 'no'; } catch (e) { r = e.name; } r"), std::string("TypeError"));
    // A call of a local variable named `eval` is a direct eval when the variable holds the eval function.
    script::Context::Options options;
    options.runtimeCode = true;
    script::Context context(options);
    const auto js = [&](const char* source) { return context.eval(source, "<test>.js", script::Language::JavaScript).toString(); };
    CHECK_EQ(js("function f(eval) { var q = 5; return eval('q'); } [f(eval), f(x => x + '!')].join()"), std::string("5,q!"));
    // `Array.prototype.toString` calls the `join` the array has now.
    CHECK_EQ(run("Array.prototype.join = function () { return 'mine'; }; Array.prototype.toString.call([1, 2])"), std::string("mine"));
#if !defined(__SANITIZE_ADDRESS__)
    // A source that the parser has no memory for is a RangeError that the program can catch. (Under the address
    // sanitizer a node is an allocation of its own, as `Node::operator new` has it, so the pool of the parser does not fill.)
    CHECK_EQ(js("var s = '{}'; for (var i = 0; i < 24; i++) s += s; var r; try { eval(s); r = 'no'; } catch (e) { r = e.name; } r"),
             std::string("RangeError"));
#endif
}

TEST(aStoreBehindAnArraysLastElementAsksThePrototypes)
{
    // An index right behind the last element is no element yet: a setter of a prototype at that index takes the store,
    // from `a[i] = v` and from `push`, in code that has run often as in code that has not, for each kind of array.
    const char* program =
        "var n = 0, out = '';"
        "function makeStore() { return function (a, i, v) { a[i] = v; }; } function makePush() { return function (a, v) { a.push(v); }; }"
        "function mk(kind) { if (kind == 3) { var t = [1]; t.tag = 1; return t; } return kind == 0 ? [1] : kind == 1 ? [1.5] : ['s']; }"
        "for (var kind = 0; kind < 4; kind++) for (const N of [30, 3000]) {"
        "  delete Array.prototype[1];"
        "  var S = makeStore(), P = makePush();"
        "  var val = kind == 1 ? 2.5 : kind == 2 ? 'x' : 2;"
        "  for (var k = 0; k < N; k++) { var a = mk(kind), b = mk(kind); S(a, 1, val); P(b, val); if (a[1] !== val || b[1] !== val) out += 'lost '; }"
        "  Object.defineProperty(Array.prototype, 1, { set(v) { n++; }, configurable: true });"
        "  n = 0; for (var k = 0; k < N; k++) S(mk(kind), 1, val); if (n != N) out += 'store ' + kind + '/' + N + ' ';"
        "  n = 0; for (var k = 0; k < N; k++) P(mk(kind), val); if (n != N) out += 'push ' + kind + '/' + N + ' ';"
        "}"
        "delete Array.prototype[1];"
        "Object.defineProperty(Object.prototype, 1, { set(v) { n++; }, configurable: true });"
        "n = 0; var x = [5]; x[1] = 7; out += n + ',' + x.length; delete Object.prototype[1];"
        "var let_, value; Object.defineProperty(Array.prototype, 1, { set(v) { value = v; }, configurable: true });"
        "for ([let_][1] in { key: 1 }) ; delete Array.prototype[1]; out + ',' + value";
    CHECK_EQ(run(program), std::string("1,1,key"));
    // `splice` sets the length, as the other methods that change it do: a read-only one is a TypeError.
    CHECK_EQ(run("var a = [0, 1, 2]; Object.defineProperty(a, 'length', { writable: false });"
                 "var r = []; for (const f of [() => a.splice(1, 2, 4), () => a.splice(1, 1, 4), () => Object.freeze([1]).splice(0, 0)])"
                 "  try { f(); r.push('ok'); } catch (e) { r.push(e.name); } r.join() + ':' + a.length"),
             std::string("TypeError,TypeError,TypeError:3"));
}

TEST(aStrictAssignmentLooksForItsNameBeforeItsRightSideRuns)
{
    // Strict code: a name that is no binding when the assignment starts is a ReferenceError after the right side has
    // run, also when the right side made a property of the global object by that name. A name the program declares, or
    // one that is there already, is assigned as ever.
    CHECK_EQ(run("'use strict'; var g = globalThis, r = [], declared = 1; g.there = 1;"
                 "function mk() { return 3; }"
                 "try { made = (g.made = 5); r.push('no'); } catch (e) { r.push(e.name, g.made); }"
                 "made = mk(); there = mk(); declared = mk(); r.push(made, there, declared);"
                 "function f(k) { try { late = k == 4000 ? (g.late = 1) : mk(); return 1; } catch (e) { return 0; } }"
                 "var ok = 0; for (var k = 0; k < 5000; k++) ok += f(k); r.push(ok, g.late); r.join()"),
             std::string("ReferenceError,5,3,3,3,999,3"));
}

TEST(anArrayWithAnIndexOrALengthFarPastItsElementsIsSparse)
{
    // An index or a `length` further past the end than an array keeps in a row: the array is one still, and holds
    // only what it was given.
    CHECK_EQ(run("var a = [1, 2, 3]; a[4294967294] = 9;"
                 "[a.length, a[0], a[4294967294], Array.isArray(a), Object.prototype.toString.call(a), Object.keys(a).join('|'),"
                 " Object.getOwnPropertyNames(a).join('|'), JSON.stringify(Object.getOwnPropertyDescriptor(a, 'length'))].join()"),
             std::string("4294967295,1,9,true,[object Array],0|1|2|4294967294,0|1|2|4294967294|length,"
                         "{\"value\":4294967295,\"writable\":true,\"enumerable\":false,\"configurable\":false}"));
    CHECK_EQ(run("var a = new Array(4294967295); a[3] = 'x'; var b = []; b.length = 4294967295; var c = [1];"
                 "Object.defineProperty(c, 'length', { value: 4294967295 });"
                 "[a.length, a.indexOf('x'), a.lastIndexOf('x', 10), 5 in a, b.length, c.length, c[0]].join()"),
             std::string("4294967295,3,3,false,4294967295,4294967295,1"));
    // A shorter `length` takes the elements past it, down to one that is not configurable.
    CHECK_EQ(run("var a = [1, 2, 3]; a[2147483648] = 4; a.length = 2; var b = [1]; b[2147483648] = 2;"
                 "Object.defineProperty(b, 5, { value: 'kept', configurable: false }); b[9] = 3; b.length = 0;"
                 "[a.length, a.join(), 2147483648 in a, JSON.stringify(a), b.length, b[5], 9 in b].join()"),
             std::string("2,1,2,false,[1,2],6,kept,false"));
    // `push` at the largest length stores its element and then fails on the length, as the language has it; a `length`
    // that is read-only takes no index at or past it.
    CHECK_EQ(run("var a = []; a.length = 4294967295; var r; try { a.push(1); r = 'no'; } catch (e) { r = e.name; }"
                 "var b = [1]; b[2147483648] = 2; Object.defineProperty(b, 'length', { writable: false }); b[2147483649] = 3; b[7] = 'in';"
                 "[r, a[4294967295], a.length, b.length, 2147483649 in b, b[7]].join()"),
             std::string("RangeError,1,4294967295,2147483649,false,in"));
    // The methods read it as the language says, and what they make of a few elements is an array as any other.
    CHECK_EQ(run("var a = [1, 2, 3]; a[33554432] = 4;"
                 "[a.filter(function () { return true; }).join(), a.reduce(function (x, y) { return x + y; }), a.slice(1, 3).join(),"
                 " a.includes(4), a.at(-1), [0].concat(a).length, a.pop(), a.length].join()"),
             std::string("1,2,3,4,10,2,3,true,4,33554434,4,33554432"));
    // Code compiled for arrays leaves when one becomes sparse while it runs: by the array itself under another name.
    CHECK_EQ(run("function sum(a, b, n) { var s = 0; for (var i = 0; i < n; i++) { s += a.length + a[0]; if (i === n - 2) b[2147483648] = 1; } return s; }"
                 "for (var r = 0; r < 30; r++) sum([1, 2, 3], [], 20000); var x = [1, 2, 3]; sum(x, x, 20000)"),
             std::string("2147563646"));
    CHECK_EQ(run("function fill(a, b, n) { for (var i = 0; i < n; i++) { a[i] = i; if (i === 10) b[2147483648] = 1; } }"
                 "for (var r = 0; r < 30; r++) fill([], [], 20000); var z = []; fill(z, z, 20000);"
                 "var seen = []; var g = [1, 2, 3]; for (var v of g) { seen.push(v); if (v === 1) g[2147483648] = 1; if (seen.length > 4) break; }"
                 "[z.length, z[5], z[19999], seen.join()].join()"),
             std::string("2147483649,5,19999,1,2,3,,"));
    // `Array.prototype` is an array too: an element far out is read through a hole of any array.
    CHECK_EQ(run("Array.prototype[2147483648] = 'far'; Array.prototype[1] = 'near'; var r = [[][2147483648], [1, , 3][1]];"
                 "Array.prototype.length = 0; r.concat([[][2147483648], [1, , 3][1], [3, 1, 2].sort().join('')]).join()"),
             std::string("far,near,,,123"));
}

TEST(evalCodeOfADerivedConstructorCallsSuperAndOtherRulesOfTheStagingTests)
{
    script::Context::Options options;
    options.runtimeCode = true;
    script::Context context(options);
    const auto js = [&](const char* source) { return context.eval(source, "<test>.js", script::Language::JavaScript).toString(); };
    // Eval code of a derived constructor, or of an arrow function in one, can call `super()`; `this` is not there before.
    CHECK_EQ(js("class B { constructor(v) { this.v = v; } }"
                "var a = new class extends B { constructor() { var t = eval('super(5); this'); this.same = t === this; } }();"
                "var b = new class extends B { constructor() { (() => eval('super(6)'))(); } }();"
                "function name(f) { try { f(); return 'no'; } catch (e) { return e.name; } }"
                "[a.v, a.same, b.v, name(() => new class extends B { constructor() { eval('this'); } }()),"
                " name(() => new class extends B { constructor() { super(); eval('super()'); } }()),"
                " name(function () { eval('super()'); })].join()"),
             std::string("5,true,6,ReferenceError,ReferenceError,SyntaxError"));
    // A parameter that has no value yet takes no store and no compound assignment.
    CHECK_EQ(js("function name(f) { try { f(); return 'no'; } catch (e) { return e.name; } }"
                "[name((a = (b ||= 0), b) => {}), name((a = (b = 1), b) => {}), name((a = (b += 1), b) => {})].join()"),
             std::string("ReferenceError,ReferenceError,ReferenceError"));
    // The value of a try statement whose catch clause ran is that of the catch clause.
    CHECK_EQ(js("String(eval(\"try { 'try'; throw 1; } catch (e) { } finally { 'finally'; }\"))"), std::string("undefined"));
    // A function declaration with a label is hoisted in sloppy code, and is an error in strict code.
    CHECK_EQ(js("var r = [f1()]; L: function f1() { return 7; } { M: function f2() { return 8; } } r.push(f2()); r.join()"), std::string("7,8"));
    const auto syntaxError = [&](const char* source) {
        return js(("var r; try { eval(" + std::string(source) + "); r = 'no'; } catch (e) { r = e.name; } r").c_str()) == "SyntaxError";
    };
    CHECK(syntaxError("\"'use strict'; L: function f() {}\""));
    CHECK(syntaxError("'async function* f() { for await (;;) ; }'"));
    CHECK(syntaxError("'async function* f() { for await (var a = 0 in null) ; }'"));
    CHECK(syntaxError("'(function export() {})'"));
    CHECK(syntaxError("'async await => 1'"));
    CHECK(syntaxError("'var o = {}; new o?.C()'"));
    // A `var` of eval code with the name of a catch parameter is also a variable of the function; the store goes to the parameter.
    CHECK_EQ(js("var x = 'global'; function g() { var log = ''; try { throw 8; } catch (x) { eval('var x = 42;'); log += x; } x = 'g'; return log + x; }"
                "g() + x"),
             std::string("42gglobal"));
    // A function of a block in eval code is copied to the variable of the function, not to the object of a `with`.
    CHECK_EQ(js("function w() { function g() { return 'outer'; } var o = { g() { return 'with'; } };"
                " with (o) { eval('{ function g() { return \\'eval\\'; } }'); } return g() + o.g(); } w()"),
             std::string("evalwith"));
}

TEST(argumentsCalleeIteratorAndMappedAttributes)
{
    // `callee` and `Symbol.iterator` are own properties; the prototype is `Object.prototype`.
    CHECK_EQ(run("function f(a) { return arguments; } const x = f(1);"
                 "[x.callee === f, Object.getOwnPropertyNames(x).join('+'), Object.getPrototypeOf(x) === Object.prototype,"
                 " x.hasOwnProperty(Symbol.iterator), [...x].length, delete x.callee, x.callee, delete x[Symbol.iterator], Symbol.iterator in x].join()"),
             std::string("true,0+length+callee,true,true,1,true,,true,false"));
    // A function that is not sloppy: `callee` is the accessor that throws, %ThrowTypeError%, which is frozen.
    CHECK_EQ(run("function g() { 'use strict'; return arguments; } const d = Object.getOwnPropertyDescriptor(g(), 'callee');"
                 "let threw = false; try { g().callee; } catch (e) { threw = e instanceof TypeError; }"
                 "[d.get === d.set, d.configurable, Object.isFrozen(d.get), d.get === Object.getOwnPropertyDescriptor(Function.prototype, 'caller').get,"
                 " threw, 'callee' in (function (a = 1) { return arguments; })()].join()"),
             std::string("true,false,true,true,true,true"));
    // An element that maps a parameter keeps the mapping when it becomes non-configurable, and loses it when it becomes read-only.
    CHECK_EQ(run("(function (a) { const r = []; Object.defineProperty(arguments, '0', { configurable: false }); a = 2; r.push(arguments[0]);"
                 " arguments[0] = 3; r.push(a); Object.defineProperty(arguments, '0', { writable: false }); a = 4; r.push(a, arguments[0]);"
                 " return r.join(); })(1)"),
             std::string("2,3,4,3"));
    // A shorter length stops at an element that is not configurable.
    CHECK_EQ(run("const a = [0, 1, 2]; Object.defineProperty(a, '1', { configurable: false }); a.length = 0; let threw = false;"
                 "try { Object.defineProperty(a, 'length', { value: 0, writable: false }); } catch (e) { threw = e instanceof TypeError; }"
                 "[a.length, threw, Object.getOwnPropertyDescriptor(a, 'length').writable].join()"),
             std::string("2,true,false"));
}

TEST(accessorFields)
{
    // A private slot, with a getter and a setter on the prototype, or on the class for a static one.
    CHECK_EQ(run("class C { accessor x = 1; static accessor y = 2; accessor #p = 3; accessor ['z'] = 4; get p() { return this.#p; } set p(v) { this.#p = v; } }"
                 "const c = new C(), d = Object.getOwnPropertyDescriptor(C.prototype, 'x'); const r = [c.x, C.y, c.p, c.z]; c.x = 5; C.y = 6; c.p = 7; c.z = 8;"
                 "r.concat([c.x, C.y, c.p, c.z, Object.keys(c).length, d.get.name, d.set.name, d.enumerable, d.configurable, 'y' in Object.getOwnPropertyDescriptor(C, 'y')]).join()"),
             std::string("1,2,3,4,5,6,7,8,0,get x,set x,false,true,false"));
    // The getter needs an object of the class.
    CHECK_EQ(run("class C { accessor x; } let n; try { Object.getOwnPropertyDescriptor(C.prototype, 'x').get.call({}); } catch (e) { n = e.name; } n"),
             std::string("TypeError"));
    // `accessor` before a line end, `=`, `;` or `(` is a name.
    CHECK_EQ(run("class C { accessor\n x = 1; static accessor = 2; } class D { accessor() { return 3; } static accessor accessor = 4; }"
                 "[Object.hasOwn(new C(), 'accessor'), new C().x, C.accessor, new D().accessor(), D.accessor].join()"),
             std::string("true,1,2,3,4"));
    script::Context::Options options;
    options.runtimeCode = true;  // eval, for the early errors
    script::Context on(options);
    const auto run = [&](const char* source) { return on.eval(source, "<test>.js", script::Language::JavaScript).toString(); };
    CHECK_EQ(run("const r = []; for (const s of ['class C { accessor x() {} }', 'class C { accessor constructor; }', 'class C { accessor #x; get #x() {} }',"
                 " 'class C { acc\\\\u0065ssor x; }', 'class C { accessor static x; }'])"
                 " try { eval(s); r.push('ok'); } catch (e) { r.push(e.name); } r.join()"),
             std::string("SyntaxError,SyntaxError,SyntaxError,SyntaxError,SyntaxError"));
}

TEST(decoratorsAreEvaluatedInOrderAndAppliedLastFirst)
{
    // The decorators and the computed keys in the order written; then the static methods, the other methods, the static
    // fields, the other fields and the class.
    CHECK_EQ(run("const log = []; const d = (n) => (log.push('e' + n), (v, c) => { log.push(n + c.kind[0]); }); const k = (n) => (log.push('k' + n), n);"
                 "@d(0) class C { @d(1) @d(2) [k('a')]() {} @d(3) static [k('b')] = 1; @d(4) c; @d(5) static s() {} @d(6) accessor e; @d(7) get g() { return 1; } @d(8) set g(v) {} }"
                 "log.join()"),
             std::string("e0,e1,e2,ka,e3,kb,e4,e5,e6,e7,e8,5m,2m,1m,6a,7g,8s,3f,4f,0c"));
    // What a decorator gets: the value and the context.
    CHECK_EQ(run("const r = []; const d = (v, c) => { r.push([typeof v, c.kind, String(c.name), c.static, c.private, Object.keys(c.access || {}).join('+'), typeof c.addInitializer, typeof c.metadata].join(':')); };"
                 "@d class C { @d m() {} @d static #f = 1; @d accessor a; @d get g() { return 1; } @d set [Symbol.iterator](v) {} } r.join()"),
             std::string("function:method:m:false:false:get+has:function:object,object:accessor:a:false:false:get+set+has:function:object,"
                         "function:getter:g:false:false:get+has:function:object,function:setter:Symbol(Symbol.iterator):false:false:set+has:function:object,"
                         "undefined:field:#f:true:true:get+set+has:function:object,function:class:C::::function:object"));
    // `@a.b` calls b on a.
    CHECK_EQ(run("const o = { d(v, c) { o.self = this === o; } }; const f = function () { 'use strict'; o.none = this === undefined; };"
                 "class C { @o.d @f m() {} } [o.self, o.none].join()"),
             std::string("true,true"));
    CHECK_EQ(run("class C { static #d(v, c) { C.seen = c.name; } static f() { return class { @C.#d m() {} }; } } C.f(); C.seen"), std::string("m"));
}

TEST(decoratorsReplaceWhatTheyDecorate)
{
    CHECK_EQ(run("const w = (t) => (v) => function () { return t + '(' + v.call(this) + ')'; };"
                 "class C { @w('a') @w('b') m() { return 'm'; } @w('p') #p() { return 'p'; } p() { return this.#p(); } @w('s') static s() { return 's'; }"
                 " @w('g') get g() { return 'g'; } } const c = new C(); [c.m(), c.p(), C.s(), c.g].join()"),
             std::string("a(b(m)),p(p),s(s),g(g)"));
    // The initializers of a field run in the order of its decorators; an accessor's getter, setter and initializer.
    CHECK_EQ(run("const i = (t) => () => function (v) { return v + t; }; class C { @i('a') @i('b') x = 'x'; @i('s') static y = 'y'; @i('p') #z = 'z'; z() { return this.#z; } }"
                 "[new C().x, C.y, new C().z()].join()"),
             std::string("xab,ys,zp"));
    CHECK_EQ(run("const d = (v) => ({ get() { return v.get.call(this) * 2; }, set(x) { v.set.call(this, x + 1); }, init(x) { return x * 10; } });"
                 "class C { @d accessor x = 1; @d static accessor #p = 2; static p(v) { if (v) C.#p = v; return C.#p; } }"
                 "const c = new C(), r = [c.x]; c.x = 4; r.concat([c.x, C.p(), C.p(1)]).join()"),
             std::string("20,10,40,4"));
    // The class, with its name; the name inside the class is the new class.
    CHECK_EQ(run("const d = (v, c) => { d.name_ = v.name + c.name; return class extends v { static tag = 1; }; };"
                 "@d class C { static self() { return C; } static f = this; } const E = @d class {};"
                 "[d.name_, C.tag, C.self() === C, C.f === C, E.tag].join()"),
             std::string("EE,1,true,true,1"));
    // A later method of the same name wins, decorated or not.
    CHECK_EQ(run("const d = () => () => 'd'; class C { @d m() { return 1; } m() { return 2; } } class D { m() { return 2; } @d m() { return 1; } }"
                 "[new C().m(), new D().m()].join()"),
             std::string("2,d"));
    script::Context::Options options;
    options.runtimeCode = true;  // eval, for the early errors
    script::Context on(options);
    const auto run = [&](const char* source) { return on.eval(source, "<test>.js", script::Language::JavaScript).toString(); };
    CHECK_EQ(run("const r = []; for (const s of ['class C { @(() => 1) m() {} }', 'class C { @(() => 1) f; }', 'class C { @(() => 1) accessor f; }',"
                 " 'class C { @(() => ({ set: 1 })) accessor f; }', '@(() => 1) class C {}', '@(1) class C {}', 'class C { @((v, c) => c.addInitializer(1)) m() {} }',"
                 " 'class C { @(() => C) m() {} }', '@dec function f() {}', 'class C { @(() => {}) constructor() {} }', 'class C { static @(() => {}) x; }'])"
                 " try { eval(s); r.push('ok'); } catch (e) { r.push(e.name); } r.join()"),
             std::string("TypeError,TypeError,TypeError,TypeError,TypeError,TypeError,TypeError,ReferenceError,SyntaxError,SyntaxError,SyntaxError"));
}

TEST(decoratorAccessInitializersAndMetadata)
{
    CHECK_EQ(run("const a = {}; const g = (v, c) => { a[c.name] = c.access; };"
                 "class C { @g x = 1; @g #y = 2; @g m() { return 3; } @g #n() { return 4; } @g set s(v) { this.t = v; } @g accessor #b = 5; }"
                 "const c = new C(), r = [a.x.get(c), a['#y'].get(c), a.m.get(c)(), a['#n'].get(c)(), a['#b'].get(c), a.x.has(c), a.x.has({}), a['#y'].has(c), a['#y'].has({})];"
                 "a.x.set(c, 6); a['#y'].set(c, 7); a.s.set(c, 8); a['#b'].set(c, 9); let n; try { a['#y'].get({}); } catch (e) { n = e.name; }"
                 "r.concat([c.x, a['#y'].get(c), c.t, a['#b'].get(c), n, a.x.get.name]).join()"),
             std::string("1,2,3,4,5,true,false,true,false,6,7,8,9,TypeError,get"));
    // The initializers that addInitializer takes: of static methods before the static fields, of a field after the field,
    // of the class last; of the methods of an instance before its fields.
    CHECK_EQ(run("const log = []; const a = (t) => (v, c) => { c.addInitializer(function () { log.push(t + (typeof this)[0]); }); a.late = c.addInitializer; };"
                 "@a('c') class C { @a('m') m() {} @a('s') static s() {} @a('f') f = log.push('f'); @a('g') static g = log.push('g'); static { log.push('b'); }"
                 " constructor() { log.push('k'); } } log.push('|'); new C(); let n; try { a.late(() => {}); } catch (e) { n = e.name; } log.join('') + n"),
             std::string("sfggfbcf|moffokTypeError"));
    CHECK_EQ(run("const m = (v, c) => { c.metadata[c.name] = c.kind; }; @m class A { @m x; } class B extends A { @m y() {} } class N extends A {}"
                 "const d = Object.getOwnPropertyDescriptor(A, Symbol.metadata);"
                 "[A[Symbol.metadata].x, A[Symbol.metadata].A, Object.getPrototypeOf(A[Symbol.metadata]), Object.getPrototypeOf(B[Symbol.metadata]) === A[Symbol.metadata],"
                 " B[Symbol.metadata].y, Object.hasOwn(N, Symbol.metadata), d.writable, d.enumerable, d.configurable, typeof Symbol.metadata].join()"),
             std::string("field,class,,true,method,false,false,false,true,symbol"));
}

TEST(anObjectWithTheIsHTMLDDASlotIsUndefinedToTypeofFalseAsABooleanAndLooselyEqualToNull)
{
    script::Context::Options options;
    options.htmlDDA = true;
    script::Context context(options);
    context.global().set("dda", context.newHtmlDDA());
    const auto js = [&](const char* source) { return context.eval(source, "<test>.js", script::Language::JavaScript).toString(); };
    CHECK_EQ(js("[typeof dda, !dda, Boolean(dda), dda ? 1 : 2, dda || 3, (dda && 4) === dda].join()"), std::string("undefined,true,false,2,3,true"));
    CHECK_EQ(js("[dda == null, dda == undefined, null == dda, dda != null, dda != undefined, dda === undefined, dda === null, dda === dda, dda == dda, dda == 0, dda == ''].join()"),
             std::string("true,true,true,false,false,false,false,true,true,false,false"));
    // A branch on the comparison with null, which the compiler makes one instruction of in other contexts.
    CHECK_EQ(js("var r = []; if (dda == null) r.push(1); if (dda != undefined) r.push(2); if (!(dda == null)) r.push(3); while (dda != null) { r.push(4); break; } r.join()"),
             std::string("1"));
    // It is an object: not nullish for `??`, `?.`, a default of a parameter or of a pattern, and it has properties.
    CHECK_EQ(js("function f(a = 1) { return a === dda; } var [x = 2] = [dda]; var {y = 3} = {y: dda};"
                "[(dda ?? 5) === dda, dda?.length, f(dda), x === dda, y === dda, Object(dda) === dda, dda instanceof Function, Object.prototype.toString.call(dda)].join()"),
             std::string("true,0,true,true,true,true,true,[object Function]"));
    CHECK_EQ(js("[dda(), dda(''), [dda].filter(Boolean).length, [1, dda].findIndex(v => v == null), JSON.stringify([dda])].join()"), std::string(",,0,1,[null]"));
    // The same in a function that runs long enough for native code in any other context.
    CHECK_EQ(js("function hot(v) { var n = 0; for (var i = 0; i < 200000; ++i) { if (v) n += 1; if (v == null) n += 2; if (typeof v === 'undefined') n += 4; if (!v) n += 8; } return n; }"
                "[hot(dda), hot({}), hot(null), hot(function () {})].join()"),
             std::string("2800000,200000,2000000,200000"));
    // A context without the option has no such object.
    script::Context plain;
    bool refused = false;
    try {
        plain.newHtmlDDA();
    } catch (const script::Error&) {
        refused = true;
    }
    CHECK(refused);
}

TEST(aHoleOfAnArrayOfDoublesIsReadInBaselineCode)
{
    // The code that all functions share for an element read has the hole's bits where the array was.
    script::Context context;
    CHECK_EQ(context.eval(R"JS(
function at(a, i) { return a[i]; }
const made = new Array(8); made[0] = 0.5; made[1] = 1.5;
const grown = []; grown[0] = 0.5; grown[1] = 1.5; grown[4] = 2.5;
const ints = []; ints[0] = 1; ints[1] = 2; ints[4] = 3;
let n = 0, s = 0;
for (let i = 0; i < 300; i++) {
    for (const a of [made, grown, ints]) if (at(a, 2) === undefined && at(a, 9) === undefined) n++;
    s += at(made, i & 1);
}
Object.prototype[2] = 'proto';
const p = [at(made, 2), at(grown, 2), at(ints, 2), at(grown, 4)].join();
delete Object.prototype[2];
[n, s, p, at(made, 2)].join())JS", "<test>.js", script::Language::JavaScript).toString(),
             std::string("900,300,proto,proto,proto,2.5,"));
}

TEST(aFailedGuardFindsWhatTheOtherWayReads)
{
    // The optimized code decides `typeof p === "number"`, or a string in a global, a captured variable or a property, by what
    // it has seen, and leaves when it is something else: the other way then reads variables nothing else needed.
    script::Context context;
    const auto js = [&](const char* source) { return context.eval(source, "<test>.js", script::Language::JavaScript).toString(); };
    CHECK_EQ(js(R"JS(
let bad = '';
const T = (name, want, got) => { if (String(want) !== String(got)) bad += name + ': ' + got + '; '; };
var mode = 'a';
function viaGlobal(p) { const o = p + 1, q = [p, 4]; if (mode === 'a') return p; return o + ':' + q[1]; }
for (let i = 0; i < 1e5; i++) viaGlobal(i); mode = 'b'; T('global', '6:4', viaGlobal(5));
let um = 'a'; function viaUp(p) { const o = p + 1, q = { z: 4 }; if (um === 'a') return p; return o + ':' + q.z; }
for (let i = 0; i < 1e5; i++) viaUp(i); um = 'b'; T('upvalue', '6:4', viaUp(5));
const cfg = { mode: 'a' }; function viaProp(p) { const o = p + 1, q = { z: 4 }; if (cfg.mode === 'a') return p; return o + ':' + q.z; }
for (let i = 0; i < 1e5; i++) viaProp(i); cfg.mode = 'b'; T('property', '6:4', viaProp(5));
class K { kind() { return 'k' } } K.prototype.tag = 'a'; function viaProto(k, p) { const o = p + 1, q = { z: 4 }; if (k.tag === 'a') return p; return o + ':' + q.z; }
const k = new K(); for (let i = 0; i < 1e5; i++) viaProto(k, i); K.prototype.tag = 'b'; T('prototype', '6:4', viaProto(k, 5));
let g = (a, b) => a; function callee(p) { const x = p + 1, y = { z: p }; return g(x, y); }
for (let i = 0; i < 1e5; i++) callee(i); g = (a, b) => a + ':' + b.z; T('unused argument', '6:5', callee(5));
let h = (a) => a; function callee2(p) { const x = p + 1; return h(p, x, 'lit'); }
for (let i = 0; i < 1e5; i++) callee2(i); h = function (a) { return arguments.length + ':' + arguments[1] + arguments[2] }; T('extra argument', '3:6lit', callee2(5));
class M { m(a, b) { return a } } const m = new M(); function method(p) { const x = p + 1, y = { z: p }; return m.m(x, y); }
for (let i = 0; i < 1e5; i++) method(i); M.prototype.m = (a, b) => a + ':' + b.z; T('method argument', '6:5', method(5));
function loop(arr) { let s = ''; for (let i = 0; i < arr.length; i++) { const x = arr[i], half = { v: i }; if (typeof x === 'number') { s = x; continue; } s += '|' + x + half.v; } return s; }
const nums = Array.from({ length: 1000 }, (_, i) => i); for (let i = 0; i < 200; i++) loop(nums); T('loop', '1|z2', loop([0, 1, 'z']));
function sw(p, q) { const o = q * 2; switch (typeof p) { case 'number': return 1; case 'string': return p + o; default: return 'd' + o; } }
for (let i = 0; i < 1e5; i++) sw(i, 3); T('switch', 'x6 d6 1', [sw('x', 3), sw(null, 3), sw(1.5, 3)].join(' '));
function neg(p) { const o = { z: 4 }; if (typeof p !== 'number') return p + o.z; return 1; }
for (let i = 0; i < 1e5; i++) neg(i); T('not equal', 'x4', neg('x'));
function inner(v, d) { return typeof v === 'number' ? v : d.z + v; } function outer(p) { const d = { z: 4 }; const r = inner(p, d); return r; }
for (let i = 0; i < 1e5; i++) outer(i); T('inlined', '4x', outer('x'));
function tr(p) { const o = p; let r = 0; try { if (typeof p === 'number') return 1; r = o.length; throw r; } catch (e) { return 'c' + e + r; } finally { r = 0; } }
for (let i = 0; i < 1e5; i++) tr(i); T('try', 'c22', tr('xy'));
bad;
)JS"),
             std::string());
}

TEST(aKeyedReadOfAnAbsentKeyWithoutAPrototypeSeesWhatComesLater)
{
    // The keyed read remembers that a key is absent. It must see a key that comes later, and a prototype that does.
    CHECK_EQ(run(R"JS(
let bad = '';
const T = (name, want, got) => { if (String(want) !== String(got)) bad += name + ': ' + got + '; '; };
const read = (o, k) => o[k];
const keys = ['a', 'b', 'c', 'd', 'e', 'f', 'g', 'h'];
const o = Object.create(null); o.x = 1; o.y = 2;
let n = 0; for (let i = 0; i < 2e4; i++) if (read(o, keys[i & 7]) !== undefined) n++; T('absent', 0, n);
o.c = 3; T('added', '3,undefined,1', [read(o, 'c'), String(read(o, 'd')), read(o, 'x')]);
delete o.c; T('deleted', 'undefined', read(o, 'c'));
const p = Object.create(null); p.x = 1; for (let i = 0; i < 2e4; i++) read(p, keys[i & 7]);
Object.setPrototypeOf(p, { d: 4 }); T('prototype', '4,undefined', [read(p, 'd'), String(read(p, 'e'))]);
const q = Object.create(null); q.x = 1; for (let i = 0; i < 2e4; i++) read(q, keys[i & 7]);
Object.prototype.a = 'leak'; T('not from Object.prototype', 'undefined', read(q, 'a')); T('ordinary', 'leak', read({ x: 1 }, 'a')); delete Object.prototype.a;
Object.defineProperty(q, 'b', { get() { return 'got'; } }); T('getter', 'got', read(q, 'b'));
bad;
)JS"),
             std::string());
}

TEST(aProgramOfMegabytesCompilesAndASyntaxErrorInOneIsReported)
{
    // The tree of a source of a megabyte or more comes from blocks of its own size.
    std::string source = "let sum = 0;\n";
    for (int i = 0; source.size() < (std::size_t(3) << 20); ++i)
        source += "function f" + std::to_string(i) + "(a) { return a + " + std::to_string(i) + "; } sum += f" + std::to_string(i) + "(1);\n";
    CHECK_EQ(run((source + "f0(1) + ':' + f9(1) + ':' + (sum > 0);").c_str()), std::string("1:10:true"));
    bool threw = false;
    try {
        (void)run((source + "let = = 1;").c_str());
    } catch (const script::Error&) {
        threw = true;
    }
    CHECK(threw);
    CHECK_EQ(run("[1, 2, 3].map(x => x * 2).join();"), std::string("2,4,6"));
}

TEST(storesOnManyShapesGoTheMegamorphicWay)
{
    // One store site and objects of more shapes than its cache holds: adds and writes, then what the prototypes and the
    // objects say otherwise (a setter, a read-only property, an object that takes no more).
    CHECK_EQ(run(R"js(
"use strict";
class Base{constructor(v){this.one=v;this.two=v+1;this.three={v};this.four=null;this.five=v+4;}}
const kinds=[];
for(let k=0;k<12;k++)kinds.push(class extends Base{constructor(v){super(v);this["own"+k]=k;}});
function set(o,v){o.one=v;}
function add(o,v){o.extra=v;}
let bad=0;const kept=[];
for(let round=0;round<400;round++)for(let k=0;k<12;k++){
  const o=new kinds[k](round);
  if(round%50===0)kept.push(o);
  set(o,{round});
  if(o.one.round!==round||o.two!==round+1||o.three.v!==round||o.four!==null||o.five!==round+4||o["own"+k]!==k)bad++;
  set(o,round);add(o,[round]);
  if(o.one!==round||o.extra[0]!==round||Object.keys(o).join()!=="one,two,three,four,five,own"+k+",extra")bad++;
}
for(const o of kept)set(o,"kept");
for(const o of kept)if(o.one!=="kept"||o.three.v!==o.two-1)bad++;
let said=[];
const fresh=()=>new kinds[3](7);
const frozen=Object.freeze(fresh());
try{set(frozen,1);said.push("no")}catch(e){said.push(e.name+frozen.one)}
try{add(frozen,1);said.push("no")}catch(e){said.push(e.name+("extra" in frozen))}
const sealed=Object.preventExtensions(fresh());
set(sealed,5);said.push(sealed.one);
try{add(sealed,1);said.push("no")}catch(e){said.push(e.name)}
const before=fresh();let got=0;
Object.defineProperty(kinds[3].prototype,"extra",{set(v){got+=v},configurable:true});
add(before,2);add(fresh(),3);said.push(got,Object.hasOwn(before,"extra"));
Object.defineProperty(Base.prototype,"extra",{value:0,writable:false,configurable:true});
try{add(new kinds[5](1),1);said.push("no")}catch(e){said.push(e.name)}
delete Base.prototype.extra;delete kinds[3].prototype.extra;
const last=new kinds[5](1);add(last,9);add(before,8);said.push(last.extra,before.extra);
const ro=fresh();Object.defineProperty(ro,"one",{writable:false});
try{set(ro,1);said.push("no")}catch(e){said.push(e.name+ro.one)}
const acc=fresh();let seen=0;Object.defineProperty(acc,"one",{set(v){seen=v}});set(acc,4);said.push(seen);
bad+":"+said.join();
)js"),
             std::string("0:TypeError7,TypeErrorfalse,5,TypeError,5,false,TypeError,9,8,TypeError7,4"));
}

TEST(eachFunctionLeavesWhenWhatItRestsOnChanges)
{
    // Optimized code takes globals, variables and methods that stay as they are for constants, and leaves once the one it
    // rests on changes (`VM::epochMoved`), not when another does. Then a function whose callees are its closure's own, and
    // `parseInt` of what is no string.
    CHECK_EQ(run(R"js(
// Each function rests on something of its own that stays as it is, until it does not.
const said=[];
var plain=3;let lexical=4;class Kept{constructor(v){this.v=v}twice(){return this.v*2}get half(){return this.v/2}}
class Other{constructor(v){this.v=v}twice(){return this.v*3}}
let {read,write}=(()=>{let box=5;return {read:i=>i+box,write:v=>{box=v}}})();
const typed=new Float64Array(8);function Old(v){this.v=v}
const fs={
 plain:i=>i+plain, lexical:i=>i+lexical, box:i=>read(i),
 method:(()=>{const k=new Kept(7);return i=>i+k.twice()})(), getter:(()=>{const k=new Kept(8);return i=>i+k.half})(),
 other:(()=>{const k=new Other(7);return i=>i+k.twice()})(),
 iterate:(()=>{const a=[1,2,3];return i=>{let s=i;for(const x of a)s+=x;return s}})(),
 length:i=>i+typed.length, instance:(()=>{const o=new Old(1);return i=>i+(o instanceof Old?1:0)})(),
 absent:i=>{const o={a:i};return o.missing===undefined?i:-1},
 test:(()=>{const re=new RegExp("b+");return i=>i+(re.test("abc")?1:0)})(),
};
const names=Object.keys(fs);
function all(){let out="";for(let q=0;q<names.length;q++){const n=names[q],f=fs[n];let s=0;for(let i=0;i<3000;i++)s+=f(i);out+=n+(s-4498500)/3000+" "}return out}
let last=all();said.push(last);
function step(what,change){change();for(let k=0;k<3;k++){const now=all();if(k===0){const a=last.split(" "),b=now.split(" ");said.push(what+":"+b.filter((x,i)=>x!==a[i]).join())}else if(now!==last)said.push("unsteady "+what);last=now}}
step("plain",()=>{plain=13});
step("lexical",()=>{lexical=14});
step("box",()=>{write(15)});
step("method",()=>{Kept.prototype.twice=function(){return 100}});
step("other",()=>{Other.prototype.twice=function(){return 200}});
step("getter",()=>{Object.defineProperty(Kept.prototype,"half",{get(){return 300},configurable:true})});
step("absent",()=>{Object.prototype.missing=1});
step("absent back",()=>{delete Object.prototype.missing});
step("instance",()=>{Object.defineProperty(Old,Symbol.hasInstance,{value:()=>false})});
const next=Object.getPrototypeOf([][Symbol.iterator]()).next;
step("iterate",()=>{const p=Object.getPrototypeOf([][Symbol.iterator]());p.next=function(){const r=next.call(this);if(!r.done)r.value*=10;return r}});
step("iterate back",()=>{Object.getPrototypeOf([][Symbol.iterator]()).next=next});
step("length",()=>{Object.defineProperty(Object.getPrototypeOf(Float64Array.prototype),"length",{get(){return 1000}})});
step("test",()=>{RegExp.prototype.exec=()=>null});
step("plain again",()=>{plain=23});step("method again",()=>{Kept.prototype.twice=()=>1});
said.push(delete globalThis.nothing);
// A function whose callees are those of its closure.
function field(k){return{add:(a,b)=>a+b+k,mul:(a,b)=>a*b+k,neg:a=>k-a,sq:a=>a*a-k}}
function point(F){return class{constructor(x,y){this.x=x;this.y=y}step(o){const a=F.mul(this.x,o.y),b=F.add(this.y,o.x),c=F.neg(F.sq(a%100)),d=F.add(F.mul(b%10,c%7),F.sq(b%5));return (a+b+c+d)%1000}}}
const A=point(field(1)),B=point(field(2)),C=point(field(3));let sum=0;
for(let i=0;i<9000;i++)sum+=new A(i%50,3).step(new A(2,i%9));
for(let i=0;i<9000;i++)sum+=new B(i%50,3).step(new B(2,i%9))+new C(i%40,5).step(new C(1,i%7))-new A(i%50,3).step(new A(2,i%9));
said.push(sum);
// `parseInt` of what is no string.
let p=0;function whole(v,r){return r===undefined?parseInt(v):parseInt(v,r)}
const vs=[7,-3.9,"12px",1e21,"0x1f",null,undefined,0.0000005,-0,{toString(){return "42"}}];let bad=0;
for(let i=0;i<9000;i++){const x=whole(vs[i%10]);if(x!==x)bad++;else p+=x}
said.push(p,bad,whole("zz",36),whole(255,16));
said.join("; ");
)js"),
             std::string("plain3 lexical4 box5 method14 getter4 other21 iterate6 length8 instance1 absent0 test1 ; plain:plain13; lexical:lexical14; box:box15; method:method100; other:other200; getter:getter300; absent:absent-1500.5; absent back:absent0; instance:instance0; iterate:iterate60; iterate back:iterate6; length:length1000; test:test0; plain again:plain23; method again:method1; true; -6284170; 85500; 1800; 1295; 597"));
}

TEST(whatOptimizedCodeRestsOnChangesWhileItRuns)
{
    // A global (written, made an accessor, deleted), a method, a getter, a variable and others change in the middle of a loop
    // that is optimized with them, by a call, a getter, a `valueOf`, a trap or a callback. The interpreter tells what is right.
    const char* const program = R"js(
// Each `use` is optimized with something constant in it; `hook` changes that thing in the middle of the loop.
const said=[];let when=-1,change=null;
function hook(i){if(i===when){when=-1;change()}return 0}
const viaGetter={get x(){return hook(cur)}},viaValue={valueOf(){return hook(cur)}};let cur=0;
const viaProxy=new Proxy({},{get(){return hook(cur)}});
const ways={call:i=>hook(i),getter:i=>{cur=i;return viaGetter.x},value:i=>{cur=i;return +viaValue},proxy:i=>{cur=i;return viaProxy.y},
 sort:i=>{let r=0;[2,1].sort((a,b)=>{r=hook(i);return a-b});return r},replace:i=>{let r=0;"a".replace(/a/,()=>{r=hook(i);return ""});return r},
 json:i=>{let r=0;JSON.stringify({toJSON(){r=hook(i);return 1}});return r}};
function make(name){
  const way=ways[name];
  globalThis.gv=3;
  class P{constructor(v){this.v=v}m(){return this.v}get g(){return this.v}}
  class Q extends P{}
  let box=5;const setBox=v=>{box=v},readBox=()=>box;const q=new Q(7);
  const arr=[1,2,3];const typed=new Float64Array(4);
  return {
    global:[n=>{let s=0;for(let i=0;i<n;i++){s+=gv;way(i);s+=gv}return s},()=>{gv=11},()=>{gv=3}],
    accessor:[n=>{let s=0;for(let i=0;i<n;i++){s+=gv;way(i);s+=gv}return s},()=>{let k=0;Object.defineProperty(globalThis,"gv",{get(){return ++k%5},set(){},configurable:true})},()=>{delete globalThis.gv;globalThis.gv=3}],
    gone:[n=>{let s=0;for(let i=0;i<n;i++){s+=gv;way(i);s+=typeof gv==="undefined"?100:gv;if(typeof gv==="undefined")globalThis.gv=4}return s},()=>{delete globalThis.gv},()=>{globalThis.gv=3}],
    method:[n=>{let s=0;for(let i=0;i<n;i++){s+=q.m();way(i);s+=q.m()}return s},()=>{P.prototype.m=()=>1000},()=>{P.prototype.m=function(){return this.v}}],
    shadow:[n=>{let s=0;for(let i=0;i<n;i++){s+=q.m();way(i);s+=q.m()}return s},()=>{Q.prototype.m=()=>2000},()=>{delete Q.prototype.m}],
    proto:[n=>{let s=0;for(let i=0;i<n;i++){s+=q.m();way(i);s+=q.m()}return s},()=>{Object.setPrototypeOf(Q.prototype,{m(){return 3000}})},()=>{Object.setPrototypeOf(Q.prototype,P.prototype)}],
    getter:[n=>{let s=0;for(let i=0;i<n;i++){s+=q.g;way(i);s+=q.g}return s},()=>{Object.defineProperty(P.prototype,"g",{get(){return 77},configurable:true})},()=>{Object.defineProperty(P.prototype,"g",{get(){return this.v},configurable:true})}],
    box:[n=>{let s=0;for(let i=0;i<n;i++){s+=box;way(i);s+=box}return s},()=>{setBox(50)},()=>{setBox(5)}],
    boxCall:[n=>{let s=0;for(let i=0;i<n;i++){s+=readBox();way(i);s+=readBox()}return s},()=>{setBox(51)},()=>{setBox(5)}],
    iterate:[n=>{let s=0;for(let i=0;i<n;i++){for(const x of arr)s+=x;way(i);for(const x of arr)s+=x}return s},()=>{Array.prototype[Symbol.iterator]=function*(){yield 9}},()=>{Object.defineProperty(Array.prototype,Symbol.iterator,{value:Array.prototype.values,writable:true,configurable:true})}],
    length:[n=>{let s=0;for(let i=0;i<n;i++){s+=typed.length;way(i);s+=typed.length}return s},()=>{Object.defineProperty(Float64Array.prototype,"length",{get(){return 123},configurable:true})},()=>{delete Float64Array.prototype.length}],
    // several optimized frames of the same code on the stack when it changes
    deep:[n=>{const down=(d,i)=>{const a=gv+q.m()+box;const r=d?down(d-1,i):way(i);return a+r+gv+q.m()+box};let s=0;for(let i=0;i<n/8;i++)s+=down(6,i);return s},()=>{gv=9;P.prototype.m=()=>10;setBox(11)},()=>{gv=3;P.prototype.m=function(){return this.v};setBox(5)}],
  };
}
for(const name of Object.keys(ways)){
  const all=make(name);
  for(const k of Object.keys(all)){
    const [use,brk,fix]=all[k],n=k==="iterate"||name==="replace"||name==="json"||name==="sort"?1500:4000,out=[];
    for(let r=0;r<4;r++)use(n);
    for(let r=0;r<3;r++){change=brk;when=k==="deep"?n>>4:(n>>1)+r;out.push(use(n));out.push(use(n));fix();out.push(use(n))}
    said.push(name+"/"+k+":"+out.join());
  }
}
said.join("\n");
)js";
    std::string got[2];
    for (int k = 0; k < 2; ++k) {
        js::Context::Options options;
        if (k == 0)
            options.jit.mode = script::JitOptions::Mode::Off;
        js::Context ctx(options);
        got[k] = ctx.eval(program, "<test>").toString();
    }
    CHECK(got[0].size() > 4000);
    CHECK_EQ(got[1], got[0]);
}

TEST(aProxyTrapRunInPlaceMakesACall)
{
    // The frame of a call that the trap makes lies over the registers past the trap's own.
    CHECK_EQ(run(R"js(
// A trap that makes a call which is not run in place, in optimized code.
function far(i){try{return i<0?far(i+1):i&3}finally{}}
const p=new Proxy({z:1},{get(t,k){return far(-2)+far(cur)}});let cur=0;
const use=n=>{let s=0,q=p;for(let i=0;i<n;i++){cur=i;s+=p.y;q=p;q=q.y;s+=q}return s};
let out=0;for(let r=0;r<30;r++)out+=use(4000);
const f=new Proxy(Object.freeze({y:1}),{get(){return far(1)+k}});let k=0;
const chk=n=>{let s=0;for(let i=0;i<n;i++)s+=f.y;return s};
let e="";for(let r=0;r<20;r++)out+=chk(3000);k=1;try{chk(5)}catch(x){e=x.name}
out+e;
)js"),
             std::string("420000TypeError"));
}

TEST(topLevelNamesHideTheGlobalsOfCompiledGenerators)
{
    // A `const` of the program that hides a function of the global object, read and written in a loop of a generator.
    CHECK_EQ(run(R"js(
const parseInt=i=>i+5;let print=10,s=0;
function* g(n){for(let i=0;i<n;i++){s+=parseInt(i);print=i;if(i%1000===999)yield print}}
let t=0;for(let r=0;r<30;r++)for(const v of g(3000))t+=v;
[s,t,print,globalThis.parseInt("12")].join();
)js"),
             std::string("135405000,179910,2999,12"));
}

TEST(evalReadsALiteralThatIsJson)
{
    // The text of an array or an object, in parentheses or not, is read as JSON; what only starts like one is a program.
    js::Context::Options options;
    options.runtimeCode = true;  // (`eval`)
    js::Context ctx(options);
    CHECK_EQ(ctx.eval(R"js(
const r=[];for(const s of ['([1])','(','()','([1]','([1]));','([1]);;',' ( [1 , 2 ] ) ; ','({"a":1}) ','{"a":1}','[1];','[1]\n;\n','({"__proto__":null})','([1])[0]','([1],[2])','[1][0]','({"a":1}).a','([1]+[2])','(([1]))',';','[','([)])','({"a":1,"a":2})','[1,]',"([1])//x",'[1]\u2028'])
{let v;try{v=eval(s);v=JSON.stringify(v)+(v&&typeof v==="object"?Object.getPrototypeOf(v)===null:"")}catch(e){v=e.name}r.push(v)}
r.join(" ")
)js", "<test>").toString(),
             std::string("[1]false SyntaxError SyntaxError SyntaxError SyntaxError [1]false [1,2]false {\"a\":1}false SyntaxError [1]false [1]false {}true 1 [2]false 1 1 \"12\" [1]false undefined SyntaxError SyntaxError {\"a\":2}false [1]false [1]false [1]false"));
}

TEST(aLargeScriptThatComesAgainIsTheSameProgram)
{
    // The functions of a large script that the scripts before it had are stepped over (`FunctionTexts`): each evaluation gives
    // what the first one gave, lines and columns too, and a known text is refused where a function cannot stand.
    js::Context::Options options;
    options.runtimeCode = true;  // (`eval`)
    js::Context ctx(options);
    CHECK_EQ(ctx.eval(R"js(
let pad = "/* " + "wide ".repeat(30) + "*/", more = "";
function program(salt) {
  let s = more + "var salt" + salt + " = " + salt + "; var out = [];\n";
  s += "function declared(a, b, c) { " + pad + "\n\n return a + (b || 0) + salt" + salt + " - " + salt + " }\n";
  s += "function same(a, b = 2, ...rest) { " + pad + "\n return [a, b, rest.length, same.length, typeof outer].join() }\n";
  s += "var expr = function named(n) { " + pad + " return n ? n * named(n - 1) : 1 }; out.push(expr(5), expr.name, expr.length);\n";
  s += "var anon = function (x) {\r\n" + pad + "\r\n return new Error(x).stack.split('\\n')[1] };\n out.push(anon('e').replace(/^.*?:(\\d+:\\d+).*$/, '$1'));\n";
  s += "function mapped(p, q) { var f = function () { " + pad + " p = 'stored' }; f(); return arguments[0] + q } out.push(mapped(1, 2));\n";
  s += "function kept(p, q) { var f = function () { " + pad + " return p }; arguments[0] = 9; return f() + q } out.push(kept(1, 2));\n";
  s += "function* gen(n) { " + pad + " for (let i = 0; i < n; i++) yield i } out.push([...gen(4)].join());\n";
  s += "async function later(n) { " + pad + " await n; return n } out.push(later(1) instanceof Promise, later.name);\n";
  s += "function counter() { var n = 0; return function () { " + pad + " return ++n } } var c1 = counter(), c2 = counter(); c1(); out.push(c1(), c2());\n";
  s += "function strict() { 'use strict'; return (function () { " + pad + " return this === undefined }) } out.push(strict()());\n";
  s += "function sloppy() { return (function () { " + pad + " return this === undefined }) } out.push(sloppy()());\n";
  s += "class K { m() { return (function () { " + pad + " return this === undefined })() } } out.push(new K().m());\n";
  s += "out.push((function () { " + pad + " return this === undefined })());\n";
  s += "var o = { f: function () { " + pad + " return this === o } }; out.push(o.f(), o.f.name);\n";
  s += "{ function inner() { " + pad + " return 'block' } } out.push(inner());\n";
  s += "var d = function () { " + pad + " return 1 } / 2; out.push(d !== d);\n";
  s += "var e = function () { " + pad + " return 7 }\n(3); out.push(e);\n";
  s += "function text() { " + pad + " return 8 } out.push(text.toString().length, String(text).slice(-12));\n";
  s += "with ({ hidden: 5 }) { var w = function () { " + pad + " return hidden } } out.push(w());\n";
  s += "function shadow(q) { var r = [q].map(function (q) { " + pad + " q = q + 1; return q }); return arguments[0] + r[0] } out.push(shadow(3));\n";
  for (let i = 0; i < 330; i++) s += "function f" + i + "(a) { " + pad + " return a + " + i + " }\n";
  s += "out.push(declared(1), declared(1, 2), same(1), f7(1), f329(1), new Error().stack.split('\\n')[1].replace(/^.*?:(\\d+:\\d+).*$/, '$1'));\n";
  return s + "out.join('|')";
}
const seen = [];
let bad = 0;
function again() {
  const now = [];
  for (let salt = 1; salt <= 6; salt++) now.push((0, eval)(program(salt)));
  for (const s of now) if (s !== now[0]) bad++;
  seen.push(now[0]);
}
again();
// Smaller functions, which are known only once a program came again: 330 of them in one line.
const wide = pad;
pad = "/* small */"; more = "/* " + "wide ".repeat(16000) + "*/";
again();
if (seen[1].replace("40|/ return 8 }", "184|/ return 8 }") !== seen[0]) bad += "; " + seen[1];
pad = wide; more = "";
// A text that is known where a function of it cannot stand, or stands for something else.
const known = "(function () { " + pad + " return this === undefined })";
let errors = [];
for (const s of [known.slice(1, -1), "class A { static { " + known.slice(1, -1) + " } }", "for (;;) label: " + known.slice(1, -1), known + known.slice(1, -2)])
  try { (0, eval)(program(9) + ";" + s); errors.push("none") } catch (e) { errors.push(e.name) }
[seen[0], bad, errors.join()].join("\n");
)js", "<test>").toString(),
             std::string("120|named|1|10:13|stored2|11|0,1,2,3|true|later|2|1|true|false|true|false|true|f|block|true|7|184|/ return 8 }|5|7|1|3|1,2,0,1,undefined|8|330|359:68\n0\nSyntaxError,SyntaxError,SyntaxError,SyntaxError"));
}

TEST(restParametersThatAreOnlyPassedOn)
{
    // Such a parameter has no array (`CodeBlock::kRestRegs`): each function against one that reads the parameter another way
    // too, with more and fewer arguments than there are registers for, and an array iterator of the program's own.
    js::Context::Options options;
    options.runtimeCode = true;  // (`eval`)
    js::Context ctx(options);
    CHECK_EQ(ctx.eval(R"js(
function n(){ return arguments.length+':'+Array.prototype.join.call(arguments,',') }
class T { constructor(...a){ this.a=a } }
class D extends T { constructor(x,...r){ super(...r); this.x=x } }
class S extends T { constructor(...r){ super(1,2,...r) } }
const o={x:42,g:n,m(...r){return this.x+n(7,...r)},u(i,g,...r){return g.call(this,this.x+i,...r)}};
const text=[
 '(...r)=>n(...r)','(...r)=>n(1,...r)','(...r)=>o.g(...r)','(...r)=>o?.g(1,2,...r)','(...r)=>new T(...r).a','(...r)=>new T(0,0,...r).a',
 '(...r)=>new D(...r).x+"/"+new D(...r).a','(...r)=>new S(...r).a','(...r)=>o.m(...r)','(...r)=>o.u(3,function(...z){return this.x+n(...z)},...r)',
 '(a=5,...r)=>n(a,...r)','({length:a}=[9],...r)=>n(a,...r)','(a,...r)=>{let s="";for(let i=0;i<3;i++)s+=n(i,...r);return s}','(...r)=>n(...r)+n(1,...r)+n(...r)',
 '(...r)=>n.bind(null,9)(...r)','(...r)=>Math.max(...r)','(...r)=>String.fromCharCode(65,...r).length','function f(k,...r){return k>0&&k<9?f(k-1,...r):n(...r)}',
 '(...r)=>{try{(void 0)(...r)}catch(e){return e instanceof TypeError}}','(...r)=>{try{return n(1,...r)}finally{n(...r)}}',
 '(...r)=>{r;return n(...r)}','(...r)=>(()=>n(...r))()','(...r)=>{r=[1];return n(...r)}','(...r)=>{let s=n(...r);{let r=[8,9];s+=n(...r)}return s}',
 '(...r)=>n(...r,1)','(...r)=>n(...r,...r)','(...r)=>{var r;return n(...r)}','(...r)=>{function r(){}return typeof r+n(1)}','(...r)=>n({r}.r.length,...r)',
 '(a,b,...r)=>n(b,a,...r)','(...r)=>{let v=0;for(const a of [1,2])v+=n(a,...r).length;return v}'];
const sets=[[],[1],[1,2],[1,2,3],[1,2,3,4],[1,2,3,4,5],[1,2,3,4,5,6,7,8,9]];
const bad=[];
for(const s of text)for(const k of [0,1]){
  // the same function, and one that also reads the parameter another way
  const f=eval('('+s+')'), g=eval('('+(s.includes('=>{')?s.replace('=>{','=>{typeof '+(s.includes('function r')?'0':'r')+';'):s.replace('=>','=>(typeof r,')+(s.includes('=>')?')':''))+')');
  for(const a of k?sets:sets.slice().reverse()){let v;for(let i=0;i<150;i++)v=f(...a);if(String(v)!==String(g(...a)))bad.push(s+' '+a+': '+v+' for '+g(...a))}
}
const one=(...r)=>n(...r),two=(a,...r)=>n(a,...r);
let h=0;for(let i=0;i<5000;i++)h+=one(i,1).length+two(i,1,2,3,4,5,6,7).length+two().length;
const orig=Array.prototype[Symbol.iterator];let seen=[];
function twice(...r){return n(...r)+' '+n(0,...r)}
Array.prototype[Symbol.iterator]=function*(){if(!seen.includes(this))seen.push(this);for(let i=0;i<this.length;i++)yield this[i]+1};
const p=twice(1,2)+' '+twice(1,2,3,4,5,6)+' '+seen.length;
Array.prototype[Symbol.iterator]=function(){this.push('z');return orig.call(this)};
function mended(...r){const a=n(...r);Array.prototype[Symbol.iterator]=orig;return a+' '+n(...r)}
const q=mended(1,2);
[bad.join('; '),h,p,q,one.length,two.length,twice.length,(function(a,b,...c){n(...c)}).length].join('|');
)js", "<test>").toString(),
             std::string("|147780|2:2,3 3:0,2,3 6:2,3,4,5,6,7 7:0,2,3,4,5,6,7 2|3:1,2,z 3:1,2,z|0|1|0|2"));
}

TEST(directEvalStoresToMappedParameters)
{
    // The parameters of a sloppy function that its arguments object maps, stored to and read by eval code, also by eval code in
    // a template.
    js::Context::Options options;
    options.runtimeCode = true;  // (`eval`)
    js::Context ctx(options);
    CHECK_EQ(ctx.eval(R"js(
const out=[];const t=(n,f)=>{let v;try{v=f()}catch(e){v=e.message}out.push(n+" "+v)};
t("arrow template",()=>{function g(a){const h=()=>`${eval("a=7")}`;h();return a}return g(1)});
t("arrow plain",()=>{function g(a){const h=()=>eval("a=7");h();return a}return g(1)});
t("own template",()=>{function g(a){`${eval("a=7")}`;return a}return g(1)});
t("own plain",()=>{function g(a){eval("a=7");return a}return g(1)});
t("let",()=>{function g(){let a=1;`${eval("a=7")}`;return a}return g()});
t("fn",()=>{function g(a){const h=function(){eval("a=7")};h();return a}return g(1)});
t("used template",()=>{function g(a){const q=`${eval("a=7")}`;return a+q}return g(1)});
t("var",()=>{function g(){`${eval("var zz=7")}`;return zz}return g()});
t("leak",()=>typeof zz);
t("two maps",()=>{function g(a){return (function(b){eval("a=a+10;b=b+20;a+=b");return [a,b,arguments[0]]})(2).concat(a,arguments[0])}return g(1).join()});
t("nested eval",()=>{function g(a){eval("eval('a=5');a+=1");return [a,arguments[0]].join()}return g(1)});
t("closure in eval",()=>{function g(a){var f=eval("(function(){return ++a})");f();arguments[0]+=5;return [a,f(),a].join()}return g(1)});
t("strict",()=>{function g(a){"use strict";eval("a=5");return [a,arguments[0]].join()}return g(1)});
t("var again",()=>{function g(a){eval("var a=5");return [a,arguments[0]].join()}return g(1)});
t("missing",()=>{function g(a,b){eval("b=5");return [a,b,arguments.length,arguments[1]].join()}return g(1)});
out.join("; ")
)js", "<test>").toString(),
             std::string("arrow template 7; arrow plain 7; own template 7; own plain 7; let 7; fn 7; used template 77; var 7; leak undefined; two maps 33,22,22,33,33; nested eval 6,6; closure in eval 7,8,8; strict 5,1; var again 5,5; missing 1,5,1,"));
}
