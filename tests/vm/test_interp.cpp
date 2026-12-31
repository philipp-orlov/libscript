// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The interpreter and the compiled code against what each program of snippets.inc, snippets_jit.inc and
// snippets_async.inc gives: the value it ends with, or the kind of error. The values were recorded from the old dynamic
// engine before it was retired.
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "fixture.hpp"
#include "script/script.hpp"
#include "tests/test_util.hpp"

namespace {

struct Outcome
{
    bool threw = false;
    std::string text;
    std::string type;
    script::ErrorCode code = script::ErrorCode::Ok;
};

/// What a program must give. A long text is kept as its length and its FNV-1a hash.
struct Expected
{
    bool threw;
    const char* text;
    const char* type;
    script::ErrorCode code;
    std::size_t length;
    std::uint64_t hash;
};

struct Snippet
{
    const char* source;
    Expected want;
};

#define V(type, text) Expected{false, text, type, script::ErrorCode::Ok, 0, 0}
#define H(type, length, hash) Expected{false, nullptr, type, script::ErrorCode::Ok, length, hash}
#define E(code, text) Expected{true, text, "", script::ErrorCode::code, 0, 0}
#define S(text, want) Snippet{text, want},

const Snippet kSnippets[] = {
#include "snippets.inc"
};

const Snippet kJitSnippets[] = {
#include "snippets_jit.inc"
};

/// Programs that leave their result in `out` once the jobs have run.
const Snippet kAsyncSnippets[] = {
#include "snippets_async.inc"
};

#undef S
#undef E
#undef H
#undef V

std::uint64_t fnv1a(const std::string& text)
{
    std::uint64_t h = 0xcbf29ce484222325ull;
    for (unsigned char c : text) {
        h ^= c;
        h *= 0x100000001b3ull;
    }
    return h;
}

bool matches(const Expected& want, const Outcome& got, bool checkType = true)
{
    if (want.threw != got.threw || (checkType && got.type != want.type) || (want.threw && want.code != got.code))
        return false;
    if (want.text)
        return got.text == want.text;
    return got.text.size() == want.length && fnv1a(got.text) == want.hash;
}

std::string describe(const Expected& want)
{
    std::string s = want.threw ? "THROW " : "";
    s += want.text ? want.text : "(" + std::to_string(want.length) + " characters, hash " + std::to_string(want.hash) + ")";
    return s + " [" + want.type + "]";
}

Outcome runOn(const char* source, bool runtimeCode = false, bool compiled = false, bool tiered = false)
{
    script::Context::Options options;
    options.runtimeCode = runtimeCode;
    if (compiled) {
        // Every function compiled when first called, and loops entered in the middle: the vm core's baseline code.
        options.jit.mode = script::JitOptions::Mode::Eager;
    } else if (tiered) {
        options.jit.mode = script::JitOptions::Mode::Tiered;
        options.jit.threshold = 3;
    }
    options.language = script::Language::JavaScript;
    script::Context ctx(options);
    Outcome out;
    try {
        script::Value v = ctx.eval(source);
        out.text = v.toString();
        out.type = script::toString(v.type());
        // An int and a double that print alike are the same number to a program.
        if (out.type == "int" || out.type == "double" || out.type == "long" || out.type == "float")
            out.type = "number";
    } catch (const script::Error& e) {
        out.threw = true;
        out.code = e.code();
        out.text = e.what();
    }
    return out;
}

Outcome runAsync(const char* source)
{
    script::Context::Options options;
    options.language = script::Language::JavaScript;
    script::Context ctx(options);
    Outcome out;
    try {
        ctx.eval(source);
        ctx.runJobs();
        out.text = ctx.eval("String(out)").toString();
    } catch (const script::Error& e) {
        out.threw = true;
        out.code = e.code();
        out.text = e.what();
    }
    return out;
}

bool sameOutcome(const Outcome& want, const Outcome& got)
{
    return want.threw == got.threw && want.text == got.text && want.type == got.type && want.code == got.code;
}

/// Methods, and what is or is not an error of the language in one (each in a function that is not called).
const char* const kMethodPrograms[] = {
    R"js(class A { constructor(x) { this.x = x; } get y() { return this.x + 1; } set y(v) { this.x = v; } m(a, b = 2, ...c) { return a + b + c.length + this.x; } static s() { return 'A.s ' + this.name; } } class B extends A { m(a) { return super.m(a) * 2; } get y() { return super.y * 10; } set y(v) { super.y = v; } static s() { return 'B.s ' + super.s(); } } var b = new B(3); [b.m(1), b.y, (b.y = 4, b.y), B.s()].join())js",
    R"js(class A { m(x) { return x + 1; } } class B extends A { constructor(...a) { const f = () => super(...a); f(); this.f = () => { return super.m(1) + this.v; }; this.v = 2; } } String(new B().f()))js",
    R"js(class D extends Object { constructor() { const f = () => { return this; }; var r; try { f(); } catch (e) { r = e.name; } super(); this.r = r + (f() === this); } } new D().r)js",
    R"js(class B { #p = 5; static #n = 0; #q() { return this.#p * 2; } get #g() { return this.#p; } set #g(v) { this.#p = v; } m() { B.#n++; this.#g = 7; return [this.#q(), this.#g, B.#n].join(); } has(o) { return #p in o; } opt(o) { return o?.#p; } inc() { this.#p++; this.#p += 2; ({ a: this.#p } = { a: this.#p + 1 }); return this.#p; } inner() { class C { #p = 1; both(o) { return this.#p + o.plain(); } } return new C().both(this); } plain() { return this.#p; } } var b = new B(); [b.m(), b.has(b), b.has({}), b.opt(b), b.opt(null), b.inc(), b.inner()].join())js",
    R"js(class A { #a() {} f() { this.#a = 2; } } var r; try { new A().f(); } catch (e) { r = e.name + e.message; } r)js",
    R"js(class A { get #a() { return 1; } f() { this.#a = 2; } } var r; try { new A().f(); } catch (e) { r = e.name + e.message; } r)js",
    R"js(class A { #a = 1; f() { return this.#a; } } var r; try { new A().f.call({}); } catch (e) { r = e.name + e.message; } r)js",
    R"js(var o = { __proto__: { z() { return 'proto'; } }, z() { return 'own ' + super.z(); }, get g() { return 'g' + this.z(); }, set g(v) { this._ = v; }, arrow() { return () => { return super.z(); }; }, *it() { yield* [1, 2]; } }; [o.z(), o.g, (o.g = 3, o._), o.arrow()(), ...o.it()].join())js",
    R"js(var o = { async() { return 'async'; }, get() { return 'get'; }, set() { return 'set'; }, static() { return 1; }, if() { return 'if'; }, 'q r'() { return 'q'; }, 1.5() { return 1.5; }, ["c" + 1]() { return 'c1'; }, async *ag() {}, async af() {}, *g() {}, get x() { return 1; }, set x(v) {} }; Reflect.ownKeys(o).map((k) => { var d = Object.getOwnPropertyDescriptor(o, k); return [d.value, d.get, d.set].filter((f) => f).map((f) => k + '|' + f.name + '|' + f.length + '|' + f + '|' + f.hasOwnProperty('prototype')).join(); }).join('\n'))js",
    R"js(class G { static async *#x() { yield 1; } static y() { return typeof G.#x().next; } async() { return 'a'; } static() { return 's'; } get() { return 'g'; } static static() { return 'ss'; } static get get() { return 'gg'; } static async() { return 'as'; } } [G.y(), new G().async(), new G().static(), new G().get(), G.static(), G.get, G.async(), G.async].join())js",
    R"js(class F { a = 1; b = () => { return this.a; }; static { this.t = (() => { return this.name; })(); } static c = 5; #h = 3; f = () => { return this.#h; }; static g = class { m() { return F.c; } }; } [new F().b(), F.t, new F().f(), new F.g().m()].join())js",
    R"js(var o = { m() { try { new o.m(); } catch (e) { return e.name; } } }; o.m() + ('prototype' in o.m))js",
    R"js(var o = { m() { return arguments.length + (() => { return arguments[1]; })() + typeof new.target; } }; o.m(7, 8))js",
    R"js(var o = { m() { return typeof this; } }; o.m.call(1) + (class { static m() { return typeof this; } }).m.call(1))js",
    R"js(function f() { let i = 0; class A { m() { return i++; } get g() { return A.name + i; } } const a = new A(); a.m(); a.m(); return a.g + i; } f())js",
    R"js(var o = { m(a) { a = 2; return arguments[0]; } }; o.m(1) + (class { static m(a) { a = 2; return arguments[0]; } }).m(1))js",
    R"js(var f, r; { let x = 'outside'; for (let x in { i: f = function () { return typeof x; } }); } try { r = f(); } catch (e) { r = e.name; } r)js",
    R"js(var f = function () { 'use strict'; return typeof this; }, r = f(); try { f.caller; } catch (e) { r += e.name; } r)js",
    R"js(function F() { this.v = 1; this.f = () => { return [1, 2].map((x) => { return x + this.v; }).join(); }; } new F().f())js",
    R"js(class A { v = 1; m() { return () => { return () => { return this.v + super.toString().length; }; }; } } String(new A().m()()()))js",
};
const char* const kMethodSyntax[] = {
    R"js(({m(a,a){}}))js",
    R"js(({m(){super()}}))js",
    R"js(({get g(a){return 1}}))js",
    R"js(({set s(){}}))js",
    R"js(({set s(...a){}}))js",
    R"js(({m(){"use strict";with(a){}}}))js",
    R"js(({m(a=1){"use strict"}}))js",
    R"js(class A{m(){super()}})js",
    R"js(class A{constructor(){super()}})js",
    R"js(class A extends B{m(){super()}})js",
    R"js(class A extends B{constructor(){function f(){super()}}})js",
    R"js(class A extends B{constructor(){function f(){super.x}}})js",
    R"js(class A extends B{constructor(){(()=>{super()})()}})js",
    R"js(class A{m(){this.#x}})js",
    R"js(class A{#x;m(){class B{n(){return this.#x+this.#y}}}})js",
    R"js(class A{#x;m(){delete this.#x}})js",
    R"js(class A{#x;m(){delete (this.#x)}})js",
    R"js(class A{#x;m(){delete ((this?.a.#x))}})js",
    R"js(class A{#x;#x})js",
    R"js(class A{get #x(){return 1}get #x(){return 1}})js",
    R"js(class A{get #x(){return 1}set #x(v){}})js",
    R"js(class A{get #x(){return 1}static set #x(v){}})js",
    R"js(class A{#constructor})js",
    R"js(class A{constructor(){}constructor(){}})js",
    R"js(class A{get constructor(){return 1}})js",
    R"js(class A{*constructor(){}})js",
    R"js(class A{async constructor(){}})js",
    R"js(class A{static constructor(){}})js",
    R"js(class A{static prototype(){}})js",
    R"js(class A{static prototype})js",
    R"js(class A{constructor})js",
    R"js(class A{'constructor'})js",
    R"js(class A{'constructor'(){} constructor(){}})js",
    R"js(class A{x=arguments})js",
    R"js(class A{x=()=>{return arguments}})js",
    R"js(class A{x=()=>arguments})js",
    R"js(class A{x=function(){return arguments}})js",
    R"js(class A{static{arguments}})js",
    R"js(class A{static{return}})js",
    R"js(class A{static{await}})js",
    R"js(class A{static{(()=>{await})}})js",
    R"js(class A{static{var a;let a}})js",
    R"js(class A{static{(()=>{return arguments})}})js",
    R"js(class A{m(){let x;var x}})js",
    R"js(class A{m(){let x;let x}})js",
    R"js(class A{m(x){let x}})js",
    R"js(class A{m(){yield}})js",
    R"js(class A{m(){let yield}})js",
    R"js(class A{*m(){function f(){yield}}})js",
    R"js(class A{*m(a=yield){}})js",
    R"js(class A{async m(a=await 1){}})js",
    R"js(class A{async *m(){await 1;yield 2}})js",
    R"js(class A{m(){010}})js",
    R"js(class A{m(){"\01"}})js",
    R"js(class A{m(){delete x}})js",
    R"js(class A{m(){arguments=1}})js",
    R"js(class A{m(){eval=1}})js",
    R"js(class A{m(eval){}})js",
    R"js(class A{m(){break}})js",
    R"js(class A{m(){a:for(;;){continue b}}})js",
    R"js(class A{m(){a:a:;}})js",
    R"js(class A{m(){super}})js",
    R"js(class A{m(){super.#x}})js",
    R"js(class A{#x;m(){super.#x}})js",
    R"js(class A{m(){new super()}})js",
    R"js(class A{m(){new super.x()}})js",
    R"js(class A{m(){return super?.x}})js",
    R"js(class A{m(){super.x=1;super[y]=2;super.x++;({a:super.x}={});}})js",
    R"js(class A{m(){new.target}})js",
    R"js(({m(){new.target}}))js",
    R"js(class A extends (()=>{}){})js",
    R"js(class A extends ()=>{}{})js",
    R"js(class A extends B.c(){})js",
    R"js(class A extends a=b{})js",
    R"js(class A{#x;m(){#x in this}})js",
    R"js(class A{#x;m(){#x}})js",
    R"js(class A{#x;m(){#x+1}})js",
    R"js(class A{#x;m(){1+#x in this}})js",
    R"js(class A{#x;m(){(#x) in this}})js",
    R"js(class A{#x;m(){#x in #x in this}})js",
    R"js(class A{#x;m(){for(#x in this;;);}})js",
    R"js(class A{#x;m(){return this.#x`a`}})js",
    R"js(class A{#x;m(){return this?.#x`a`}})js",
    R"js(class A{#x;m(){this?.#x=1}})js",
    R"js(class A{#x;m(){this.#x=1;this.#x++;[this.#x]=[1]}})js",
    R"js(class A{m(){return{#x:1}}})js",
    R"js(class A{m(){class A{};class A{}}})js",
    R"js(class A{m(){let B;class B{}}})js",
    R"js(class A{m(){if(1)class B{}}})js",
    R"js(class A{m(){class let{}}})js",
    R"js(class A{m(){class yield{}}})js",
    R"js(class A{m(){class arguments{}}})js",
    R"js(class A{async m(){class await{}}})js",
    R"js(class A{m(){class await{}}})js",
    R"js(class A{m(){(class{static async *#m(){}})}})js",
    R"js(class A{get
x(){return 1}})js",
    R"js(class A{async
x(){return 1}})js",
    R"js(class A{static
x(){return 1}})js",
    R"js(class A{get x;set y;static;async;get;set})js",
    R"js(class A{get x})js",
    R"js(class A{static async})js",
    R"js(class A{static static static})js",
    R"js(class A{x y})js",
    R"js(class A{x=1 y=2})js",
    R"js(class A{x
y})js",
    R"js(class A{x
*y(){}})js",
    R"js(class A{get
*y(){}})js",
    R"js(class A{;;;m(){};;})js",
    R"js(class A{m(){}n(){})js",
    R"js(class A{m(){/(/}})js",
    R"js(class A{m(){/(?<a>.)(?<a>.)/}})js",
    R"js(class A{m(){`${}`}})js",
    R"js(class A{static accessor x})js",
    R"js(class A{accessor(){}accessor=1})js",
    R"js(class A{@d m(){}})js",
    R"js(({async m(){await}}))js",
    R"js(({async *m(){yield await 1}}))js",
    R"js(({*m(){yield\n*2}}))js",
    R"js(({m(){}n(){}}))js",
    R"js(({m(){},async n(){},get:1,set:2,async:3,static:4}))js",
    R"js(({get:function(){},set(){} ,async(){}}))js",
    R"js(({get m(){},set m(a){}}))js",
    R"js(({__proto__(){},__proto__:1}))js",
    R"js(({__proto__:1,__proto__:2}))js",
    R"js(({"use strict"(){}}))js",
    R"js(({async get x(){}}))js",
    R"js(({get async x(){}}))js",
    R"js(({*get x(){}}))js",
    R"js(({async*x(){}}))js",
    R"js(({async
x(){}}))js",
    R"js(({m(){let a;{var a}}}))js",
    R"js(({m(a){let [a]=1}}))js",
    R"js(({m(){for(let x of []){var x}}}))js",
    R"js(({m(){try{}catch(e){let e}}}))js",
    R"js(class A{'a\u0062'(){}})js",
    R"js(class A{'constr\u0075ctor'(){}constructor(){}})js",
    R"js(class A{constr\u0075ctor(){}constructor(){}})js",
    R"js(class A{static prot\u006ftype(){}})js",
    R"js(class A{#\u0061;m(){this.#a}})js",
    R"js(class A{1(){}0x10(){}1n(){}.5(){}})js",
    R"js(class A{m(){if(1)function f(){}}})js",
    R"js(class A{m(){a:function f(){}}})js",
    R"js(class A{m(){implements}})js",
    R"js(class A{m(){var package}})js",
    R"js(class A{m(){static=1}})js",
    R"js(class A{m(){({implements})}})js",
    R"js(class A{m(){({a:1}={})}})js",
    R"js(class A{m(){({a=1})}})js",
    R"js(class A{m(){return class extends A{constructor(){super()}m(){super.m()}}}})js",
    R"js(class A{m(){return class{constructor(){super()}}}})js",
    R"js(class A{m(){return class{[super.x](){}}}})js",
    R"js(class A{m(){return class extends super.x{}}})js",
    R"js(class A{m(){return class{[super()](){}}}})js",
    R"js(class A{m(){return class{x=super.x;static y=super.y;static{super.z}}}})js",
    R"js(class A{m(){return class{x=super()}}})js",
    R"js(function f(){super.x})js",
    R"js(()=>{super.x})js",
    R"js(function f(){this.#x})js",
    R"js(function f(){class A{m(){this.#x}}})js",
    R"js(function f(){class A{#x;m(){this.#x}}})js",
    R"js(function f(){class A{m(){this.#x}#x}})js",
    R"js(function f(){class A extends A.#x{#x}})js",
    R"js(function f(){class A{[A.#x];#x}})js",
};

}  // namespace

/// Whether this build, on this system, has what a program asks for: Intl, and the tables of Unicode.
bool available(const char* source)
{
    static const bool intl = runOn("typeof Intl === 'object'").text == "true";
    if (!intl && std::strstr(source, "Intl"))
        return false;
#if !SCRIPT_UNICODE_PROPERTIES
    if (std::strstr(source, "\\p{") || std::strstr(source, "normalize("))
        return false;
#endif
    return true;
}

TEST(everySnippetGivesItsValue)
{
    int checked = 0, failed = 0;
    for (const Snippet& s : kSnippets) {
        if (!available(s.source))
            continue;
        const Outcome got = runOn(s.source);
        ++checked;
        if (!matches(s.want, got)) {
            ++failed;
            std::fprintf(stderr, "MISMATCH: %s\n  want: %s\n   got: %s%s [%s]\n", s.source, describe(s.want).c_str(),
                         got.threw ? "THROW " : "", got.text.c_str(), got.type.c_str());
        }
    }
    std::fprintf(stderr, "%d snippets, %d differ\n", checked, failed);
    CHECK_EQ(failed, 0);
}

// The same programs with the baseline compiler on from the first call (Eager) and after a few calls (Tiered, threshold 3),
// and the programs of snippets_jit.inc that only compiled code could get wrong.
TEST(everySnippetGivesItsValueInCompiledCode)
{
    int failed = 0;
    auto check = [&](const Snippet& s, bool eager, bool runtimeCode = false) {
        if (!available(s.source))
            return;
        const Outcome got = runOn(s.source, runtimeCode, eager, !eager);
        if (!matches(s.want, got)) {
            ++failed;
            std::fprintf(stderr, "MISMATCH (%s): %s\n  want: %s\n   got: %s%s [%s]\n", eager ? "eager" : "tiered", s.source,
                         describe(s.want).c_str(), got.threw ? "THROW " : "", got.text.c_str(), got.type.c_str());
        }
    };
    for (const Snippet& s : kSnippets) {
        check(s, true);
        check(s, false);
    }
    for (const Snippet& s : kJitSnippets) {
        check(s, true, true);
        check(s, false, true);
    }
    CHECK_EQ(failed, 0);
}

// Every function that qualifies is left to compile on its first call (SCRIPT_VM_LAZY, whatever the sizes): the same programs
// give the same answers, except that an error of the language found while compiling shows when the function is first called.
TEST(everySnippetAgreesWhenFunctionsAreCompiledOnTheirFirstCall)
{
    int failed = 0;
    auto run = [](const char* source, const char* lazy) {
#if defined(_WIN32)
        if (lazy)
            _putenv_s("SCRIPT_VM_LAZY", lazy);
        const Outcome out = runOn(source);
        _putenv_s("SCRIPT_VM_LAZY", "");  // (which removes it)
#else
        if (lazy)
            setenv("SCRIPT_VM_LAZY", lazy, 1);
        const Outcome out = runOn(source);
        unsetenv("SCRIPT_VM_LAZY");
#endif
        return out;
    };
    auto check = [&](const char* source) {
        const Outcome want = run(source, nullptr);
        // (2: with those that the parser reads without a tree, which have no error of the language.)
        for (const char* lazy : {"1", "2"}) {
            if (*lazy == '1' && want.threw && want.code == script::ErrorCode::SyntaxError)
                continue;
            const Outcome got = run(source, lazy);
            if (!sameOutcome(want, got)) {
                ++failed;
                std::fprintf(stderr, "MISMATCH (lazy): %s\n   eager: %s%s\n    lazy: %s%s\n", source, want.threw ? "THROW " : "",
                             want.text.c_str(), got.threw ? "THROW " : "", got.text.c_str());
            }
        }
    };
    for (const Snippet& s : kSnippets)
        check(s.source);
    for (const Snippet& s : kJitSnippets)
        check(s.source);
    // Closures over what is around them, at several levels, in generators and async functions, in a function called at once.
    check("function mk(n) { var c = 0; const s = n; let t = 1; function inc() { c += s; return c; } "
          "var f = function named(k) { return k <= 0 ? 0 : k + named(k - 1) + c + s + t; }; return { inc: inc, f: f }; } "
          "var m = mk(3); m.inc(); m.inc(); String(m.f(4))");
    check("function run() { var v = 5; function* g(n) { for (var i = 0; i < n; i++) { yield i * (function (q) { return q + v; })(i); } } "
          "return [...g(4)].join(); } run()");
    check("function outer() { var v = 1; function mid() { var w = 2; function inner() { return v + w; } return inner(); } return mid(); } String(outer())");
    check("function f() { return x; } var r; try { f(); } catch (e) { r = e.name; } let x = 1; r + f()");
    // A name a nested function declares for itself is not the variable around it; one it only declares in an inner block is.
    check("function f() { var e = 1, t = 2; var g = function (e) { var t = e + 1; return function () { return e + t; }; }; "
          "e++; t++; return g(10)() + ',' + e + t; } f()");
    check("function f() { var x = 1; function g() { { let x = 5; } return x; } x = 2; return g(); } String(f())");
    check("function f(n) { var r = function r(k) { return k ? k + r(k - 1) : 0; }; return r(n); } String(f(4))");
    check("function f() { var a = 1; function g(b) { return function () { return function () { return a + b; }; }; } a = 5; return g(2)()(); } String(f())");
    check("function f() { var v = 1; function g(p = function () { return v; }) { var v = 2; return p(); } v = 3; return g(); } String(f())");
    // Arrow functions: the `this`, `arguments` and `new.target` of the function around them, nesting, defaults, async.
    check("function F() { this.v = 7; this.f = () => { return this.v + arguments.length; }; } var o = new F(1, 2); String(o.f())");
    check("function G() { var h = () => { return () => { return new.target === G; }; }; return h()(); } String(new G() instanceof G) + String(G())");
    check("var f = (a, b = 5) => { var c = a + b; return () => { return c * 2; }; }; String(f(1)())");
    check("var r = []; var g = async (x) => { var y = await x; r.push(y); return y; }; g(3); r.length");
    check("var o = { v: 4, m() { return [1, 2].map(x => { return x + this.v; }).join(); } }; o.m()");
    check("var t = this; var f = () => { return this === t; }; String(f())");
    CHECK_EQ(failed, 0);
}

// An evaluated text of 4 KB has its functions and methods read without a tree and left to compile. The same text without the
// comment that makes it that long gives the same value, or the same error, and that at once.
TEST(aMethodLeftToCompileIsAsOneCompiledAtOnce)
{
    const auto quoted = [](const std::string& text) {
        std::string out = "\"";
        for (const char c : text)
            out += c == '\n' ? std::string("\\n") : c == '"' || c == '\\' ? std::string("\\") + c : std::string(1, c);
        return out + "\"";
    };
    int failed = 0;
    const auto check = [&](const std::string& text) {
        const Outcome got = runOn(("var text = " + quoted(text) + "; function of(text) { try { return String((0, eval)(text)); } catch (e) { return e.name + ': ' + e.message; } } "
                                   "var once = of(text), late = of(text + '\\n/*' + 'x'.repeat(4096) + '*/'); once === late ? 'same' : once + '\\n    late: ' + late").c_str());
        if (got.text != "same") {
            ++failed;
            std::fprintf(stderr, "MISMATCH: %s\n    once: %s\n", text.c_str(), got.text.c_str());
        }
    };
    for (const char* text : kMethodPrograms)
        check(text);
    for (const char* text : kMethodSyntax)
        check("function never(B, D, x, y, z, a, b) {" + std::string(text) + "\n}");
    CHECK_EQ(failed, 0);
}

TEST(everyAsyncSnippetGivesItsValue)
{
    int failed = 0;
    for (const Snippet& s : kAsyncSnippets) {
        const Outcome got = runAsync(s.source);
        if (!matches(s.want, got, false)) {
            ++failed;
            std::fprintf(stderr, "MISMATCH: %s\n  want: %s\n   got: %s%s\n", s.source, describe(s.want).c_str(), got.threw ? "THROW " : "",
                         got.text.c_str());
        }
    }
    CHECK_EQ(failed, 0);
}

// What the language says where the retired dynamic engine did not: these values come from the language, not from
// that engine.
TEST(whereTheRetiredEngineDeviatedFromTheLanguage)
{
    struct Expect
    {
        const char* source;
        const char* value;
    };
    const Expect expected[] = {
        // hasOwnProperty of a string's length and indices, on the primitive and on a String object, and an array's length, called
        // through `call` from compiled code (the retired engine says no to some).
        {"var hop = Object.prototype.hasOwnProperty, out = []; for (var r = 0; r < 300; r++) out = [hop.call('str', 'length'), hop.call('str', '0'), hop.call('str', 1), hop.call('str', 3), hop.call(new String('ab'), 'length'), hop.call(new String('ab'), 1), hop.call(new String('ab'), 2), 'str'.hasOwnProperty('2'), hop.call([1, 2], 'length')]; JSON.stringify(out)",
         "[true,true,true,false,true,true,false,true,true]"},
        // `for (const [k, v] of map)` a pair at a time while the loop adds to the map and deletes from it, and with the map
        // iterator's next replaced (the retired engine stops at the entries the map had and ignores the replaced next).
        {"const out = []; const m = new Map([[1, 'a'], [2, 'b'], ['k', 3]]); function run() { const mm = new Map([[1, 1], [2, 2]]); for (const [k, v] of mm) { if (k < 5) mm.set(k + 2, v * 10); out.push(k + '=' + v); } for (const [k, v] of mm) mm.delete(k + 1); out.push([...mm.keys()].join()); const ip = Object.getPrototypeOf(new Map().entries()); const sn = ip.next; ip.next = function () { const r = sn.call(this); if (!r.done) r.value = ['w', r.value[1]]; return r; }; for (const [k, v] of m) out.push(k + v); ip.next = sn; } for (let r = 0; r < 300; r++) { out.length = 0; run(); } JSON.stringify(out)",
         "[\"1=1\",\"2=2\",\"3=10\",\"4=20\",\"5=100\",\"6=200\",\"1,3,5\",\"wa\",\"wb\",\"w3\"]"},
        // `f(...src)` with the source spread as it is: a plain array, one with a hole, a string, a Set, a generator, a number
        // (not iterable); Array.prototype[Symbol.iterator] and the array iterator's next replaced and put back while the
        // site is hot (the retired engine spreads an array as made whatever they are); an array with its own iterator.
        {"function add3(a, b, c) { return [a, b, c].join(); } function f(a) { return add3(...a); } var a = [1, 2, 3], out = []; for (var k = 0; k < 2000; k++) f(a); out.push(f(a)); var saved = Array.prototype[Symbol.iterator]; Array.prototype[Symbol.iterator] = function* () { yield 'x'; yield 'y'; }; out.push(f(a)); Array.prototype[Symbol.iterator] = saved; out.push(f(a)); var it = Object.getPrototypeOf([][Symbol.iterator]()); var savedNext = it.next; var n = 0; it.next = function () { n++; return savedNext.call(this); }; out.push(f(a), n); it.next = savedNext; out.push(f(a)); var b = [1, , 3]; out.push(f(b)); out.push(f('ab'), f(new Set([7, 8])), f((function* () { yield 4; yield 5; })())); try { f(5); } catch (e) { out.push(e.constructor.name); } var own = [1, 2, 3]; own[Symbol.iterator] = function* () { yield 'o'; }; out.push(f(own)); var s = 0; for (var k = 0; k < 3000; k++) s += Math.max(...[k, 2, 3]); out.push(s); JSON.stringify(out)",
         "[\"1,2,3\",\"x,y,\",\"1,2,3\",\"1,2,3\",4,\"1,2,3\",\"1,,3\",\"a,b,\",\"7,8,\",\"4,5,\",\"TypeError\",\"o,,\",4498506]"},
        // `for (var [k, v] of x)` a pair at a time as `let` and `const` are: at the top level (globals) and in a function, the
        // names read after the loop and captured by closures (one binding for the function), over a Map changed while it
        // runs, a Set, `entries()`, an array of pairs and strings (the retired engine binds the names per step, hoists
        // none, and stops at the entries the map had).
        {"var out = []; var m = new Map([['a', 1], ['b', 2], ['c', 3]]); var s1 = 0, ks = ''; for (var [gk, gv] of m) { ks += gk; s1 += gv; if (gk === 'a') m.set('d', 4); if (gk === 'b') m.delete('c'); } out.push(ks, s1, gk, gv); function f(x) { var t = 0, fs = []; for (var [k, v] of x) { t += typeof v === 'number' ? v : v.length; fs.push(function () { return k; }); } return t + ':' + fs.map(function (g) { return g(); }).join('') + ':' + k + ':' + v; } var acc = ''; for (var r = 0; r < 300; r++) acc = f(m) + '|' + f(new Set([[5, 'zz'], [6, 7]])) + '|' + f(new Set([5, 6]).entries()) + '|' + f([7, 8, 9].entries()) + '|' + f([[1, 'x'], [2, 'yy']]) + '|' + f(['pq', 'rs']); out.push(acc); out.join(',')",
         "abd,7,d,4,7:ddd:d:4|9:66:6:7|11:66:6:6|24:222:2:9|3:22:2:yy|2:rr:r:s"},
        // `arguments` and a rest parameter read only for their length and elements, kept in registers when run in place:
        // an index past the end, a string, 1.0, -0, -1, Array.prototype[3] set while hot; a sloppy function that writes its
        // parameter (the retired engine does not map `arguments` to it).
        {"function sum() { var s = 0; for (var i = 0; i < arguments.length; i++) s += arguments[i]; return s; } function "
         "past() { var s = 0; for (var i = 0; i <= arguments.length; i++) s += arguments[i] === undefined ? 100 : "
         "arguments[i]; return s; } function keys(k) { return arguments[k]; } function rs(x, ...r) { var s = x; for (var "
         "i = 0; i < r.length; i++) s += r[i] * (i + 1); return s + r.length + (r[r.length] === undefined ? 1 : 0); } "
         "function mp(a, b) { a = 10; return arguments[0] + arguments.length; } function hand(a) { return "
         "sum.apply(null, arguments); } function s1(k) { var t = 0; for (var j = 0; j < 30; j++) t += sum(k, 2, j) + "
         "sum(k) + sum() + past(k, j) + past(); return t; } function s2(k) { var t = 0; for (var j = 0; j < 30; j++) t "
         "+= keys(1, 5, j) + keys(1.0, 5, 6) + keys(-0, j, 6) + (keys('1', 5, 6) | 0) + (keys(7, 5, 6) | 0); return t; } "
         "function s3(k) { var t = 0; for (var j = 0; j < 30; j++) t += (keys(3, 5, 6) | 0) + (keys(-1, 5, 6) | 0) + "
         "(keys(j & 3, 5, 6, 7) | 0) + (keys(j % 5 == 4 ? 'x' : j % 5 == 3 ? 1.5 : j & 1, 8, 9) | 0); return t; } "
         "function s4(k) { var t = 0; for (var j = 0; j < 30; j++) t += rs(k) + rs(1, j) + rs(1, 2, 3, j) + mp(1, 2) + "
         "mp(j) + hand(k, j); return t; } var out = []; for (var k = 0; k < 400; k++) { if (k == 300) Array.prototype[3] "
         "= 1000; out.push(s1(k) + s2(k) * 3 + s3(k) * 7 + s4(k) * 11); } delete Array.prototype[3]; var h = 0; for (var "
         "q = 0; q < out.length; q++) h = (h * 31 + out[q]) % 1000000007; h",
         "934469463"},
        // A read-only property on a prototype stops a store from creating an own property of the same name, even at a site
        // that learned to add.
        {"var P = {}; function mk() { var o = Object.create(P); o.x = 1; return o; } mk(); mk(); "
         "Object.defineProperty(P, 'x', {value: 7, writable: false}); var o = mk(); String(o.x)",
         "7"},
        // A read of a `let` in its dead zone from a function that compiled code runs.
        {"function outer(k) { function g() { return x; } if (k) return g(); let x = 1; return g(); } var s = 0; "
         "for (var i = 0; i < 600; i++) s += outer(0); var r; try { outer(1); } catch (e) { r = e.name; } s + ' ' + r",
         "600 ReferenceError"},
        // The same where the property is not among the object's slots in place.
        {"var P = {}; function mk(i) { var o = Object.create(P); o.a = 1; o.b = 2; o.c = 3; o.d = 4; o.e = 5; o.f = i; return o; } "
         "var r = []; for (var i = 0; i < 5; i++) r.push(mk(i).f); Object.defineProperty(P, 'f', { value: 7, writable: false }); "
         "var o = mk(9); r.push(o.f); r.push(Object.keys(o).join()); r.join()",
         "0,1,2,3,4,7,a,b,c,d,e"},
        // A property that is not enumerable hides an enumerable one of the same name further up the chain.
        {"var P = { a: 1, b: 2, shared: 3 }; var C = Object.create(P); C.c = 1; C.shared = 4; "
         "Object.defineProperty(C, 'b', { value: 9, enumerable: false }); C[2] = 'x'; C[1] = 'y'; var r = []; "
         "for (var k in C) r.push(k); r.join()",
         "1,2,c,shared,a"},
        // `instanceof` of the runtime's constructors in compiled code, of a bound function (asked of its target), of a proxy,
        // and with a `Symbol.hasInstance` that comes and goes.
        {"function t(a, F) { var n = 0; for (var i = 0; i < a.length; i++) if (a[i] instanceof F) n++; return n; } var m = []; for (var i = 0; i < 2000; i++) m.push(i % 4 === 0 ? new Uint8Array(1) : i % 4 === 1 ? [] : i % 4 === 2 ? new RangeError('r') : i); var B = function () { }.bind(null); Object.defineProperty(B, 'prototype', { value: Array.prototype }); function Tg() { } var P = new Proxy(Tg, { get: function (o, k) { return k === 'prototype' ? Error.prototype : o[k]; } }); var out = []; for (var r = 0; r < 30; r++) out = [t(m, Uint8Array), t(m, Array), t(m, Error), t(m, Object), t(m, B), t(m, Array.bind(null)), t(m, P)]; Object.setPrototypeOf(m[1], Uint8Array.prototype); out.push(t(m, Uint8Array), t(m, Array)); Object.defineProperty(Array, Symbol.hasInstance, { value: function (x) { return typeof x === 'number'; }, configurable: true }); out.push(t(m, Array), t(m, Uint8Array)); delete Array[Symbol.hasInstance]; out.push(t(m, Array)); out.join()",
         "500,500,500,1500,0,500,500,501,499,500,501,499"},
        // A string joined with itself again and again is a RangeError before it is too long to have (the join is a rope:
        // nothing else would stop it), in compiled code as well; the last one made stays good.
        {"var caught = 0, total = 0; for (var r = 0; r < 300; r++) { var s = 'abcdefgh'; try { for (var i = 0; i < (r === 299 ? 40 : 10); i++) s = s + s; } catch (e) { caught += e instanceof RangeError && e.message === 'Invalid string length' ? 1 : 100; } total += s.length; } "
         "var t = 'xy'; try { for (;;) t = 1 + t + t; } catch (e) { caught += e instanceof RangeError ? 10 : 100; } caught + ' ' + total + ' ' + (t.length <= 536870888)",
         "11 270884864 true"},
        // A long text in pieces is read as a number where it is, with nothing joined: the digits that decide the double
        // are kept and the rest counted. The whole text for `Number`, the front of it for `parseFloat` and `parseInt`.
        {"function rope(t) { var s = ''; for (var i = 0; i < t.length; i += 4099) s = s + t.slice(i, i + 4099); return s; } "
         "var N = 1100000, z = '0'.repeat(N), sp = ' '.repeat(N); "
         "[+rope(sp + '42'), +rope('1' + z + 'e-' + N), +rope('0.' + z + '1e' + (N + 1)), +rope('9007199254740993' + z + '1e-' + (N + 1)), "
         "+rope('9007199254740993' + z + 'e-' + N), "
         "+rope('0x' + z + 'ff'), +rope(sp + '-Infinity' + sp), +rope(sp + '1e'), +rope(sp), +rope(z + 'x'), 1 / +rope(sp + '-0'), +rope('1' + z), "
         "parseFloat(rope(sp + '-.5e3x' + z)), parseFloat(rope(z + '1e+')), parseFloat(rope(sp + 'x')), parseFloat(rope('0x1' + z)), "
         "parseInt(rope(sp + '-' + z + '12.5')), parseInt(rope('0x' + z + 'fg')), parseInt(rope(z + '777'), 8), parseInt(rope(sp + '0x')), "
         // (The same joined: a long text of one piece is read where it lies too.)
         "+('9007199254740993' + z + '1e-' + (N + 1)).trim(), +(sp + '0x1f' + sp), +('1' + z.slice(0, 2000) + '.' + z.slice(0, 2000) + 'e-2000 ')].join()",
         "42,1,1,9007199254740994,9007199254740992,255,-Infinity,NaN,0,NaN,-Infinity,Infinity,-500,1,NaN,0,-12,15,511,NaN,9007199254740994,31,1"},
        // A rope past kJoinedToAppend stays a rope when it is appended to (joined, with room for the next append, it
        // would cost twice its length): each append adds a piece, and the text is the same.
        {"var m = 'ab'; for (var i = 0; i < 22; i++) m = m + m; m += 'tail'; for (var i = 0; i < 2000; i++) m += i; var x = 'x' + m; "
         "[m.length, m.charAt(0) + m.charAt(8388607) + m.charAt(8388608) + m.slice(-9), m.indexOf('tail'), x.length, x.charAt(1)].join()",
         "8395502,abt719981999,8388608,8395503,a"},
        // What `slice`, `subarray`, `map` and `filter` of a typed array make: for a class with no constructor of its own
        // over a typed array's (found with no script run, and made at once), for a species that is a property, another
        // kind, taken away, or no constructor; with places that are whole numbers and others; a view a class makes on
        // a buffer, with places that fit and that do not; and `set` between byte arrays in compiled code, with what
        // leaves it. (Node's results.)
        {"class B extends Uint8Array {} var b = new B([1,2,3,4,5,6]); var s = b.slice(1,4), u = b.subarray(2), m = b.map(function(x){return x*2}), f = "
         "b.filter(function(x){return x&1}); [s instanceof B, s.join(), u instanceof B, u.join(), u.buffer === b.buffer, m instanceof B, m.join(), f instanceof "
         "B, f.join(), Object.getPrototypeOf(s) === "
         "B.prototype].join()",
         "true,2,3,4,true,3,4,5,6,true,true,2,4,6,8,10,12,true,1,3,5,true"},
        {"class F extends Uint8Array {} function Buf() {} Object.setPrototypeOf(Buf, Uint8Array); Buf.prototype = F.prototype; F.prototype.constructor = Buf; "
         "Object.defineProperty(Buf, Symbol.species, {value: F, configurable: true}); var b = new F([9,8,7,6,5]); var n = 0, last; for (var i = 0; i < 30000; "
         "i++) { last = Uint8Array.prototype.slice.call(b, i & 1, 4); n += last.length + b.subarray(i & 3).length; } [n, last.join(), last instanceof F, "
         "last.constructor === Buf, Object.getPrototypeOf(b.subarray(1)) === "
         "F.prototype].join()",
         "210000,8,7,6,true,true,true"},
        {"class O extends Uint8Array { static get [Symbol.species]() { return Uint16Array; } } var o = new O([1,2,3,4,5,6,7,8]); class W extends Uint8Array { "
         "extra = 5; } var w = new W([1,2,3]); class T extends W {} var t = new T([4,5,6]); class C extends Uint8Array {} class D extends C {} var d = new D([7,"
         "8,9]); var u = new Uint8Array([1,2,3,4,5,6,7,8]); u.constructor = Float32Array; [o.slice(1).constructor.name, o.subarray(2,4).constructor.name, "
         "o.subarray(2,4).length, w.slice(1).extra, w.subarray(1).extra, t.slice(1).extra, t.slice(1) instanceof T, d.slice(1) instanceof D, d.subarray(1) "
         "instanceof D, d.slice(1).join(), u.slice(1).constructor.name, u.subarray(4,"
         "5).constructor.name].join()",
         "Uint16Array,Uint16Array,2,5,5,5,true,true,true,8,9,Float32Array,Float32Array"},
        {"class E extends Uint8Array {} var e = new E([1,2,3,4]); var r = []; r.push(e.slice(1) instanceof E); Object.defineProperty(E, Symbol.species, {value: "
         "Int8Array, configurable: true}); r.push(e.slice(1).constructor.name); delete E[Symbol.species]; r.push(e.slice(1).constructor.name); "
         "E.prototype.constructor = undefined; r.push(e.slice(1).constructor.name); E.prototype.constructor = {}; r.push(e.slice(1).constructor.name); "
         "E.prototype.constructor = 5; try { e.slice(1); r.push('no'); } catch (x) { r.push(x.constructor.name); } E.prototype.constructor = {[Symbol.species]: "
         "null}; r.push(e.subarray(1).constructor.name); "
         "r.join()",
         "true,Int8Array,E,Uint8Array,Uint8Array,TypeError,Uint8Array"},
        {"var u = new Uint8Array([0,1,2,3,4,5,6,7]); var f = new Float64Array([1.5,2.5,3.5]); var r = []; var ps = [[], [2], [2,5], [-3], [-3,-1], [5,2], [0,"
         "99], [-99,3], [1.9,4.2], ['2','4'], [undefined,3], [null,2], [NaN,2], [2,Infinity], [-0,1], [{valueOf(){return 3}}]]; for (var i = 0; i < ps.length; "
         "i++) { r.push(u.slice(ps[i][0], ps[i][1]).join('')); r.push(u.subarray(ps[i][0], ps[i][1]).join('')); r.push(f.slice(ps[i][0], ps[i][1]).length); } "
         "r.join()",
         "01234567,01234567,3,234567,234567,1,234,234,1,567,567,3,56,56,2,,,0,01234567,01234567,3,012,012,3,123,123,2,23,23,1,012,012,3,01,01,2,01,01,2,234567,234567,1,0,0,1,34567,34567,0"},
        {"class V extends Uint16Array {} var r = []; function mk(o, n) { try { var v = new V(new ArrayBuffer(8), o, n); return v.byteOffset + ':' + v.length + "
         "':' + (v instanceof V); } catch (x) { return x.constructor.name; } } var as = [[2,3],[1,2],[4,3],[0,4],[8,0],[10,0],[-2,1],[2,-1],[2.5,1],['2','1'],[0,"
         "5]]; for (var i = 0; i < as.length; i++) r.push(mk(as[i][0], as[i][1])); var n = 0; for (var i = 0; i < 30000; i++) n += new V(new ArrayBuffer(16), (i "
         "& 3) * 2, 2).byteOffset; r.push(n); var g = new ArrayBuffer(8); g.transfer(); try { new V(g, 0, 0); r.push('made'); } catch (x) { "
         "r.push(x.constructor.name); } "
         "r.join()",
         "2:3:true,RangeError,RangeError,0:4:true,8:0:true,RangeError,RangeError,RangeError,2:1:true,2:1:true,RangeError,90000,TypeError"},
        {"function put(to, from, at) { to.set(from, at); return to[at] + to[at + from.length - 1]; } var a = new Uint8Array(64), d = new Uint8Array(256); for "
         "(var i = 0; i < 64; i++) a[i] = i + 1; var s = 0; for (var i = 0; i < 60000; i++) s += put(d, a, i & 127); var o = new Uint8Array(32); for (var i = 0; "
         "i < 32; i++) o[i] = i; for (var i = 0; i < 30000; i++) { put(o, o.subarray(0, 8), 4); put(o, o.subarray(8, 16), 2); } var r = [s, o.join('')]; "
         "function t(f) { try { r.push(String(f())); } catch (x) { r.push(x.constructor.name); } } t(function(){return put(d, a, 200)}); t(function(){return "
         "put(d, a, -1)}); t(function(){return put(d, a, 1.5)}); t(function(){return put(d, new Uint16Array([258, 3]), 0) + ':' + d[0]}); t(function(){d.set(new "
         "Uint8Array(0), 256); return 'ok'}); t(function(){d.set(new Uint8Array(0), 257); return 'no'}); t(function(){return put(d, [9,8,7], 3)}); "
         "t(function(){return put(new Int8Array(8), a.subarray(0, 4), 2)}); t(function(){return put(d, new Float32Array([1.5, 300]), 0)}); var gone = new "
         "Uint8Array(new ArrayBuffer(8)); gone.buffer.transfer(); t(function(){d.set(gone, 0); return 'empty'}); t(function(){gone.set(a.subarray(0, 0), 0); "
         "return 'gone'}); for (var i = 0; i < 30000; i++) s += put(d, a, 3); r.push(s); "
         "r.join()",
         "3900000,01121312131213141512131213141516171819202122232425262728293031,RangeError,RangeError,NaN,5:2,ok,RangeError,16,5,45,TypeError,TypeError,5850000"},
        // The species answer kept for a shape, and everything that must make it be asked again: the species property
        // given, changed, taken away; `constructor` changed, shadowed, taken away; what the class or its prototype
        // inherits from changed; the language's own constructor and species changed and put back; an object given the
        // prototype of another kind; a function whose species is a class; more shapes than answers kept; and an object
        // whose shape is its own, given another prototype with no property of it read in between. (Node's results.)
        {"function tag(v) { return Object.prototype.toString.call(v).slice(8, -1) + '/' + (v.constructor && v.constructor.name) + '/' + v.length; } function "
         "warm(b) { var n = 0; for (var i = 0; i < 50; i++) n += b.slice(1).length + b.subarray(1).length; return n; } var R; try { R = (function () { class A "
         "extends Uint8Array {} var b = new A([1, 2, 3, 4]); var o = [warm(b), tag(b.slice(1))]; Object.defineProperty(A, Symbol.species, { value: Int8Array, "
         "configurable: true, writable: true }); o.push(tag(b.slice(1)), tag(b.subarray(1)), warm(b)); A[Symbol.species] = Uint8Array; o.push(tag(b.slice(1))); "
         "A[Symbol.species] = undefined; o.push(tag(b.slice(1))); delete A[Symbol.species]; o.push(tag(b.slice(1)), tag(b.subarray(2))); return o.join(); })(); "
         "} catch (x) { R = x.constructor.name; } "
         "R",
         "300,Uint8Array/A/3,Int8Array/Int8Array/3,Int8Array/Int8Array/3,300,Uint8Array/Uint8Array/3,Uint8Array/Uint8Array/3,Uint8Array/A/3,Uint8Array/A/2"},
        {"function tag(v) { return Object.prototype.toString.call(v).slice(8, -1) + '/' + (v.constructor && v.constructor.name) + '/' + v.length; } function "
         "warm(b) { var n = 0; for (var i = 0; i < 50; i++) n += b.slice(1).length + b.subarray(1).length; return n; } var R; try { R = (function () { class A "
         "extends Uint8Array {} class B extends Uint8Array {} var b = new A([1, 2, 3, 4]); var o = [warm(b), tag(b.slice(1))]; A.prototype.constructor = B; "
         "o.push(tag(b.slice(1)), b.slice(1) instanceof B, warm(b)); A.prototype.constructor = Float32Array; o.push(tag(b.slice(1))); delete "
         "A.prototype.constructor; o.push(tag(b.slice(1)), warm(b)); var c = new A([5, 6, 7]); c.constructor = B; o.push(tag(c.slice(1)), tag(b.slice(1)), "
         "c.slice(1) instanceof B); return o.join(); })(); } catch (x) { R = x.constructor.name; } "
         "R",
         "300,Uint8Array/A/3,Uint8Array/B/3,true,300,Float32Array/Float32Array/3,Uint8Array/Uint8Array/3,300,Uint8Array/B/2,Uint8Array/Uint8Array/3,true"},
        {"function tag(v) { return Object.prototype.toString.call(v).slice(8, -1) + '/' + (v.constructor && v.constructor.name) + '/' + v.length; } function "
         "warm(b) { var n = 0; for (var i = 0; i < 50; i++) n += b.slice(1).length + b.subarray(1).length; return n; } var R; try { R = (function () { class A "
         "extends Uint8Array {} var b = new A([1, 2, 3, 4]); var o = [warm(b), tag(b.slice(1))]; Object.setPrototypeOf(A, Int8Array); o.push(tag(b.slice(1)), "
         "tag(b.subarray(1)), tag(new A(3))); Object.setPrototypeOf(A, Uint8Array); o.push(tag(b.slice(1)), warm(b)); return o.join(); })(); } catch (x) { R = "
         "x.constructor.name; } "
         "R",
         "300,Uint8Array/A/3,Int8Array/A/3,Int8Array/A/3,Int8Array/A/3,Uint8Array/A/3,300"},
        {"function tag(v) { return Object.prototype.toString.call(v).slice(8, -1) + '/' + (v.constructor && v.constructor.name) + '/' + v.length; } function "
         "warm(b) { var n = 0; for (var i = 0; i < 50; i++) n += b.slice(1).length + b.subarray(1).length; return n; } var R; try { R = (function () { class A "
         "extends Uint8Array {} class B extends A {} var b = new B([1, 2, 3, 4]); var o = [warm(b), tag(b.slice(1))]; var mid = "
         "Object.create(Uint8Array.prototype); mid.constructor = Uint8Array; Object.setPrototypeOf(B.prototype, mid); o.push(tag(b.slice(1)), tag(b.subarray(1)),"
         " warm(b)); delete B.prototype.constructor; o.push(tag(b.slice(1)), b.slice(1) instanceof B, warm(b)); mid.constructor = Int16Array; "
         "o.push(tag(b.slice(1))); return o.join(); })(); } catch (x) { R = x.constructor.name; } "
         "R",
         "300,Uint8Array/B/3,Uint8Array/B/3,Uint8Array/B/3,300,Uint8Array/Uint8Array/3,false,300,Int16Array/Int16Array/3"},
        {"function tag(v) { return Object.prototype.toString.call(v).slice(8, -1) + '/' + (v.constructor && v.constructor.name) + '/' + v.length; } function "
         "warm(b) { var n = 0; for (var i = 0; i < 50; i++) n += b.slice(1).length + b.subarray(1).length; return n; } var R; try { R = (function () { var u = "
         "new Uint8Array([1, 2, 3, 4]); var o = [warm(u), tag(u.slice(1))]; var keep = Uint8Array.prototype.constructor; Uint8Array.prototype.constructor = "
         "Int8Array; o.push(tag(u.slice(1)), tag(u.subarray(1))); Uint8Array.prototype.constructor = keep; o.push(tag(u.slice(1)), warm(u)); var TA = "
         "Object.getPrototypeOf(Uint8Array), d = Object.getOwnPropertyDescriptor(TA, Symbol.species); Object.defineProperty(TA, Symbol.species, { get: function "
         "() { return Float64Array; }, configurable: true }); o.push(tag(u.slice(1)), tag(new Int8Array(2).slice(1))); Object.defineProperty(TA, Symbol.species, "
         "d); o.push(tag(u.slice(1)), warm(u)); Object.defineProperty(Uint8Array, Symbol.species, { value: Uint16Array, configurable: true }); "
         "o.push(tag(u.slice(1))); delete Uint8Array[Symbol.species]; o.push(tag(u.slice(1)), warm(u)); return o.join(); })(); } catch (x) { R = "
         "x.constructor.name; } "
         "R",
         "300,Uint8Array/Uint8Array/3,Int8Array/Int8Array/3,Int8Array/Int8Array/3,Uint8Array/Uint8Array/3,300,Float64Array/Float64Array/3,Float64Array/Float64Array/1,Uint8Array/Uint8Array/3,300,Uint16Array/Uint16Array/3,Uint8Array/Uint8Array/3,300"},
        {"function tag(v) { return Object.prototype.toString.call(v).slice(8, -1) + '/' + (v.constructor && v.constructor.name) + '/' + v.length; } function "
         "warm(b) { var n = 0; for (var i = 0; i < 50; i++) n += b.slice(1).length + b.subarray(1).length; return n; } var R; try { R = (function () { class A "
         "extends Uint8Array {} var b = new A([1, 2, 3, 4]), i = new Int8Array([1, 2, 3]); var o = [warm(b), warm(i)]; Object.setPrototypeOf(i, A.prototype); "
         "o.push(tag(i.slice(1)), tag(b.slice(1)), tag(i.subarray(1))); var u = new Uint8Array([7, 8, 9]); Object.setPrototypeOf(u, A.prototype); "
         "o.push(tag(u.slice(1)), u.slice(1) instanceof A, warm(u)); Object.setPrototypeOf(b, Uint8Array.prototype); o.push(tag(b.slice(1)), b.slice(1) "
         "instanceof A); return o.join(); })(); } catch (x) { R = x.constructor.name; } "
         "R",
         "300,200,Uint8Array/A/2,Uint8Array/A/3,Uint8Array/A/2,Uint8Array/A/2,true,200,Uint8Array/Uint8Array/3,false"},
        {"function tag(v) { return Object.prototype.toString.call(v).slice(8, -1) + '/' + (v.constructor && v.constructor.name) + '/' + v.length; } function "
         "warm(b) { var n = 0; for (var i = 0; i < 50; i++) n += b.slice(1).length + b.subarray(1).length; return n; } var R; try { R = (function () { class F "
         "extends Uint8Array {} function Buf() {} Object.setPrototypeOf(Buf, Uint8Array); Buf.prototype = F.prototype; F.prototype.constructor = Buf; "
         "Object.defineProperty(Buf, Symbol.species, { value: F, configurable: true, writable: true }); var b = new F([9, 8, 7, 6]); var o = [warm(b), "
         "tag(b.slice(1)), b.slice(1) instanceof F]; class G extends F {} Buf[Symbol.species] = G; o.push(tag(b.slice(1)), b.slice(1) instanceof G, warm(b)); "
         "Object.setPrototypeOf(F, Int8Array); o.push(tag(b.slice(1)), warm(b)); Buf[Symbol.species] = F; o.push(tag(b.slice(1)), warm(b)); "
         "Object.setPrototypeOf(F, Uint8Array); o.push(tag(b.slice(1))); Buf[Symbol.species] = function () { return new Uint8Array(1); }; try { "
         "o.push(tag(b.slice(1))); } catch (x) { o.push(x.constructor.name); } o.push(tag(b.slice(3))); return o.join(); })(); } catch (x) { R = "
         "x.constructor.name; } "
         "R",
         "300,Uint8Array/Buf/3,true,Uint8Array/G/3,true,300,Int8Array/G/3,300,Int8Array/Buf/3,300,Uint8Array/Buf/3,TypeError,Uint8Array/Uint8Array/1"},
        {"function tag(v) { return Object.prototype.toString.call(v).slice(8, -1) + '/' + (v.constructor && v.constructor.name) + '/' + v.length; } function "
         "warm(b) { var n = 0; for (var i = 0; i < 50; i++) n += b.slice(1).length + b.subarray(1).length; return n; } var R; try { R = (function () { var cs = "
         "[], bs = [], o = []; for (var k = 0; k < 20; k++) { cs.push(class extends Uint8Array {}); bs.push(new cs[k]([k, k + 1, k + 2])); } var n = 0; for (var "
         "i = 0; i < 400; i++) { var k = (i * 7) % 20; var s = bs[k].slice(1); n += s[0] + (s instanceof cs[k] ? 1 : 100000) + bs[k].subarray(2)[0]; } o.push(n);"
         " Object.defineProperty(cs[3], Symbol.species, { value: Int8Array }); for (var k = 0; k < 20; k++) "
         "o.push(Object.prototype.toString.call(bs[k].slice(1)).slice(8, 12)); return o.join(); })(); } catch (x) { R = x.constructor.name; } "
         "R",
         "9200,Uint,Uint,Uint,Int8,Uint,Uint,Uint,Uint,Uint,Uint,Uint,Uint,Uint,Uint,Uint,Uint,Uint,Uint,Uint,Uint"},
        {"function tag(v) { return Object.prototype.toString.call(v).slice(8, -1) + '/' + (v.constructor && v.constructor.name) + '/' + v.length; } function "
         "warm(b) { var n = 0; for (var i = 0; i < 50; i++) n += b.slice(1).length + b.subarray(1).length; return n; } var R; try { R = (function () { class A "
         "extends Uint8Array {} class B extends Uint8Array {} var b = new A([1, 2, 3, 4]); for (var k = 0; k < 600; k++) b['p' + k] = k; delete b.p7; var sl = "
         "Uint8Array.prototype.slice, sub = Uint8Array.prototype.subarray, o = []; for (var i = 0; i < 50; i++) sl.call(b, 1); o.push(tag(sl.call(b, 1))); "
         "Object.setPrototypeOf(b, B.prototype); o.push(tag(sl.call(b, 1)), sl.call(b, 1) instanceof B, tag(sub.call(b, 1))); for (var i = 0; i < 50; i++) "
         "sub.call(b, 1); Object.setPrototypeOf(b, Int8Array.prototype); o.push(tag(sl.call(b, 1)), tag(sub.call(b, 1))); Object.setPrototypeOf(b, A.prototype); "
         "o.push(tag(sl.call(b, 1)), sub.call(b, 1) instanceof A); return o.join(); })(); } catch (x) { R = x.constructor.name; } "
         "R",
         "Uint8Array/A/3,Uint8Array/B/3,true,Uint8Array/B/3,Int8Array/Int8Array/3,Int8Array/Int8Array/3,Uint8Array/A/3,true"},
        {"class A extends Uint8Array {} class B extends Uint8Array {} var b = new A([1, 2, 3, 4]); for (var k = 0; k < 600; k++) b['p' + k] = k; delete b.p7; "
         "var sl = Uint8Array.prototype.slice; for (var i = 0; i < 5; i++) sl.call(b, 1); Object.setPrototypeOf(b, B.prototype); var r = [sl.call(b, 1) "
         "instanceof B]; Object.setPrototypeOf(b, Int8Array.prototype); r.push(sl.call(b, 1).constructor.name); Object.setPrototypeOf(b, A.prototype); "
         "r.push(sl.call(b, 1) instanceof A); "
         "r.join()",
         "true,Int8Array,true"},
        // Views on a buffer that die young, and those that live on while thousands more are made: all of them follow
        // a resize, and are empty once the buffer is transferred, whether made by the constructor or by `subarray`.
        {"var ab = new ArrayBuffer(64, {maxByteLength: 128}), keep = [], r = []; for (var i = 0; i < 3000; i++) { var v = new Uint8Array(ab, i % 32, 8); if (i "
         "% 7 == 0) keep.push(v); } var tr = new Uint8Array(ab, 4), late = []; for (var i = 0; i < 40; i++) late.push(new Uint16Array(ab, 2 * (i % 20), 4)); "
         "function sum(a) { var n = 0; for (var i = 0; i < a.length; i++) n += a[i].length; return n; } r.push(sum(keep), sum(late), tr.length); ab.resize(16); "
         "r.push(sum(keep), sum(late), tr.length); ab.resize(128); r.push(sum(keep), sum(late), tr.length); keep.length = 100; var nb = ab.transfer(); "
         "r.push(sum(keep), sum(late), tr.length, nb.byteLength, ab.byteLength); var u = new Uint8Array(256), subs = []; for (var i = 0; i < 5000; i++) { var s "
         "= u.subarray(i & 63, 200); if (i % 9 == 0) subs.push(s); } r.push(sum(subs)); var fresh = u.subarray(1, 5), f2 = fresh.subarray(1); "
         "u.buffer.transfer(); r.push(sum(subs), fresh.length, f2.length, u.length, fresh.byteOffset); var w = new Uint8Array(nb), n = 0; for (var i = 0; i < "
         "4000; i++) n += w.subarray(i & 15, 64).length + new Int8Array(nb, 8, 8).length; r.push(n); subs.length = 3; subs = null; keep = null; for (var i = 0; "
         "i < 3000; i++) n += w.subarray(1, 3).length; r.push(n, late[39].length, new Uint8Array(nb, 120).length); "
         "r.join()",
         "3432,160,60,968,40,12,3432,160,124,0,0,0,128,0,93662,0,0,0,0,0,258000,264000,0,8"},
        // In a radix that is a power of two the digits past 2^53 round once, to the nearest double; in any other they
        // add up in parts (what V8 does, where the language leaves it open). Every white space of the language is skipped.
        {"[parseInt('bce856f08a77042a80b', 16), parseInt('a5443e952a97341', 16), Number('0x69c141d23acbe27823'), Number('0b1011011011001010011100001100100001101010000101110111010000000001'), "
         "parseInt('20000000000003', 16), parseInt('400000000000008000000001', 16), Number('0o400000000000000001'), "
         "parseInt('zzzzzzzzzzzzzzzzzzzz', 36), parseInt('00123456789012345678901234567890'), "
         "parseInt('\\u00a0\\u3000\\ufeff\\v12'), parseFloat('\\u2003\\u1680\\f1.5'), Number('\\u2028 7 \\u205f'), Number('\\u200b7')].join()",
         "5.5755675503994964e+22,744294507816252300,1.9508337704122799e+21,13171464066274130000,9007199254740996,1.9807040628566084e+28,9007199254740992,"
         "1.3367494538843734e+31,1.2345678901234568e+29,12,1.5,7,NaN"},
        // A bound function can be constructed, with its bound arguments in front.
        {"function P(a, b) { this.s = a + b; } var B = P.bind(null, 1); new B(2).s", "3"},
        // A `let` read in its own initialiser is in its dead zone.
        {"var r; try { let v = (function () { return v; })(); } catch (e) { r = e.name; } r", "ReferenceError"},
        // A `let` of one `switch` case is in its dead zone when another case is entered.
        {"function t(k) { switch (k) { case 0: let x = 1; return x; case 1: try { return typeof x; } catch (e) { return e.name; } } } "
         "t(0) + ':' + t(1)",
         "1:ReferenceError"},
        {"function t(k) { switch (k) { case 0: const x = 1; return x; case 1: try { return String(x); } catch (e) { return e.name; } } } t(1)",
         "ReferenceError"},
        // A set's iterator goes on over what was added after it started, and skips what was deleted.
        {"var s = new Set([1, 2, 3]); var it = s[Symbol.iterator](); s.delete(1); String(it.next().value)", "2"},
        {"var s = new Set(); s.add(1); s.add(2); for (var x of s) { if (x < 5) s.add(x + 2); } [...s].join()", "1,2,3,4,5,6"},
        {"var s = new Set([1, 2, 3]); var r = []; for (var x of s) { r.push(x); if (x < 3) s.add(x + 10); } r.join()", "1,2,3,11,12"},
        // Shapes of prototypes that died are used again: a loop that makes a constructor each time outlasts the table.
        {"var n = 0; for (var i = 0; i < 600000; i++) { function C() { this.a = 1; } C.prototype.m = function () {}; var o = new C(); o.b = 2; n += o.a + o.b; } String(n)",
         "1800000"},
        // The stack text starts with the error's own; `trim` takes every space of the language.
        {"var e = new Error('m'); String(e.stack.indexOf('Error: m'))", "0"},
        {"'x'.padEnd(3, 'ab') + ' abc '.trim().length + '\\u2003x\\u3000'.trim().length", "xab31"},
        // Code made at run time, when the host allows it.
        {"var f = new Function('a', 'b', 'return a * b'); String(f(3, 4))", "12"},
        {"String(eval('1 + 2') + eval('var zz = 5; zz * 2'))", "13"},
        // An eval of a literal that is JSON is read as JSON, and means the same; anything near it is compiled.
        {"var r = []; function E(s) { try { var v = eval(s); r.push(typeof v === 'object' ? JSON.stringify(v) : String(v)); } catch (e) { r.push(e.name); } } ['({\"a\":1,\"b\":[1,2,{\"c\":null}]})', '[1,2,3]', ' [ 1 , \"x\" ] ; ', '({\"a\":1}', '({a:1})', '{\"a\":1}', '[-0]', '[1e400]', '[\"\\\\u0041\\\\n\"]', '()', '[', '([\"a\"])[0]', '[1]//c', '[true,false,null]'].forEach(E); r.push(Object.getPrototypeOf(eval('({\"__proto__\":null})')) === null, 1 / eval('[-0]')[0]); r.join('|')",
         "{\"a\":1,\"b\":[1,2,{\"c\":null}]}|[1,2,3]|[1,\"x\"]|SyntaxError|{\"a\":1}|SyntaxError|[0]|[null]|[\"A\\n\"]|SyntaxError|SyntaxError|a|[1]|[true,false,null]|true|-Infinity"},
        // What an array method makes its result with, what makes an object a primitive, and names made at run time: changed
        // after code that relied on them as they were.
        {"var r = []; var a = [1, 2, 3]; function m() { return a.map(function (x) { return x * 2; }); } for (var i = 0; i < 50; i++) m(); r.push(m().join()); class My extends Array {} ; var my = My.from([1, 2]); r.push(my.map(function (x) { return x; }) instanceof My, my.filter(Boolean).constructor === My); a.constructor = { [Symbol.species]: function (n) { this.n = n; } }; r.push(m() instanceof Array, 'n' in m()); delete a.constructor; r.push(Array.isArray(m())); var d = Object.getOwnPropertyDescriptor(Array, Symbol.species); Object.defineProperty(Array, Symbol.species, { configurable: true, get: function () { r.push('S'); return My; } }); r.push(m() instanceof My); Object.defineProperty(Array, Symbol.species, d); r.push(m() instanceof My); var oc = Array.prototype.constructor; Array.prototype.constructor = My; r.push(m() instanceof My); Array.prototype.constructor = oc; r.push(m() instanceof My, [3].concat([4]) instanceof My, [1, 2].slice(1).length); var o = { toString: function () { return 'T'; } }, f = function () { return `${o}` + o + (o == 'T'); }; for (var i = 0; i < 100; i++) f(); r.push(f()); o.valueOf = function () { return 'V'; }; r.push(f()); o[Symbol.toPrimitive] = function (h) { return h; }; r.push(f()); delete o[Symbol.toPrimitive]; r.push(f()); Object.prototype[Symbol.toPrimitive] = function () { return 'P'; }; r.push(f()); delete Object.prototype[Symbol.toPrimitive]; r.push(f(), String({}), {} + '', [1, 2] + ''); var v = { a1: 1, b2: 2 }, g = function (k, n) { var t = 0; for (var i = 0; i < n; i++) t += v[k + (i % 2 + 1)] || 0; return t; }; for (var i = 0; i < 200; i++) g('a', 4); r.push(g('a', 4), g('b', 4)); v.a2 = 10; r.push(g('a', 4)); delete v.a1; r.push(g('a', 4)); Object.defineProperty(v, 'a1', { get: function () { return 100; }, configurable: true }); r.push(g('a', 4)); Object.prototype.b1 = 1000; r.push(g('b', 4)); delete Object.prototype.b1; r.push(g('b', 4)); r.join('|') ",
         "2,4,6|true|true|false|true|true|S|true|false|true|false|false|1|TTtrue|TVfalse|stringdefaultfalse|TVfalse|PPfalse|TVfalse|[object Object]|[object Object]|1,2|2|4|22|20|220|2004|4"},
        // Maps and Sets iterated after code that relied on their iterators as made.
        {"var r = []; var m = new Map([['a', 1], ['b', 2]]), s = new Set([1, 2, 3]); function go(x) { var t = ''; for (var v of x) t += v + ';'; return t; } for (var i = 0; i < 300; i++) { go(m); go(s); } r.push(go(m), go(s), [...m].length, [...s].join(), Array.from(m.keys()).join()); for (var [k, v] of m) { r.push(k + v); if (k === 'a') { m.set('c', 3); m.delete('b'); } } var it = m[Symbol.iterator](); it.next(); r.push(JSON.stringify(it.next()), String(it), Object.prototype.toString.call(it), it[Symbol.iterator]() === it); it.foo = 1; r.push(it.foo, Object.keys(it).join()); var MI = Object.getPrototypeOf(new Map()[Symbol.iterator]()), on = MI.next; MI.next = function () { r.push('N'); return on.call(this); }; r.push(go(m)); MI.next = on; r.push(go(m)); var os = Set.prototype[Symbol.iterator]; Set.prototype[Symbol.iterator] = function () { r.push('I'); return os.call(this); }; r.push(go(s)); Set.prototype[Symbol.iterator] = os; r.push(go(s)); s[Symbol.iterator] = function* () { yield 'own'; }; r.push(go(s)); delete s[Symbol.iterator]; r.push(go(s)); class M2 extends Map { [Symbol.iterator]() { return [9][Symbol.iterator](); } } r.push(go(new M2([[1, 2]]))); try { on.call([][Symbol.iterator]()); } catch (e) { r.push(e.name); } try { on.call({}); } catch (e) { r.push(e.name); } r.push([...'a\\u{1F600}b'].length, [...[1, 2].entries()].join('/'), [...'x1y2'.matchAll(/\\d/g)].join()); var wm = new WeakMap(); try { for (var q of wm); } catch (e) { r.push(e.name); } for (var i = 0; i < 2000; i++) { var z = new Map([[{}, i]]); for (var e of z) if (e[1] !== i) r.push('bad'); var h = z.values(); h.next(); } r.join('|') ",
         "a,1;b,2;|1;2;3;|2|1,2,3|a,b|a1|c3|{\"value\":[\"c\",3],\"done\":false}|[object Map Iterator]|[object Map Iterator]|true|1|foo|N|N|N|a,1;c,3;|a,1;c,3;|I|1;2;3;|1;2;3;|own;|1;2;3;|9;|TypeError|TypeError|3|0,1/1,2|1,2|TypeError"},
        // DataView reads and writes in both byte orders, done in place in optimized code (the retired engine's DataView differs).
        {"var buf = new ArrayBuffer(64), dv = new DataView(buf, 8, 40), u8 = new Uint8Array(buf); for (var i = 0; i < 64; i++) u8[i] = (i * 37 + 11) & 255; var LE = true; function rd(v, i, le) { return [v.getInt8(i), v.getUint8(i), v.getInt16(i, le), v.getUint16(i, le), v.getInt32(i, le), v.getUint32(i, le), v.getFloat32(i, le), v.getFloat64(i, le), v.getInt16(i), v.getUint32(i), v.getFloat64(i, true), v.getInt32(i, LE)].join(','); } function wr(v, i, x, le) { v.setInt8(i, x); v.setUint8(i + 1, x); v.setInt16(i + 2, x, le); v.setUint16(i + 4, x, le); v.setInt32(i + 6, x, le); v.setUint32(i + 10, x, le); v.setFloat32(i + 14, x, le); v.setFloat64(i + 18, x, le); v.setFloat64(i + 26, x); return v.getFloat64(i + 26) + ':' + v.getFloat32(i + 14, le); } function swap(v) { var h = 0; for (var i = 0; i + 8 <= v.byteLength; i += 8) { var d = v.getFloat64(i, LE); v.setFloat64(i, d, !LE); h ^= d | 0; } return h; } var r = []; for (var j = 0; j < 600; j++) { rd(dv, j % 30, j & 1); wr(dv, 0, j * 1.5 - 300, !(j & 1)); swap(dv); } for (var k = 0; k < 33; k += 4) r.push(rd(dv, k, false), rd(dv, k, true)); r.push(wr(dv, 2, -1, true), wr(dv, 0, 70000.25, false), wr(dv, 1, NaN, true), wr(dv, 0, -0, true), wr(dv, 3, 4294967295, false), wr(dv, 0, '12', 1), swap(dv)); try { dv.getFloat64(36); } catch (e) { r.push(e.name); } try { dv.getInt32(-1); } catch (e) { r.push(e.name); } try { dv.setInt16(39, 1); } catch (e) { r.push(e.name); } r.push(dv.getUint8(1.9), dv.getInt8('3'), dv.getInt16(undefined)); try { DataView.prototype.getInt8.call(u8, 0); } catch (e) { r.push(e.name); } var o = DataView.prototype.getInt16; DataView.prototype.getInt16 = function () { return 'mine'; }; r.push(rd(dv, 0, true)); DataView.prototype.getInt16 = o; r.push(rd(dv, 0, true), Array.from(u8).join('')); r.join('|') ",
         "0,0,0,0,22018,22018,3.085378958750382e-41,4.67228162591124e-310,0,22018,8.076463597767417e+107,39190528|0,0,0,0,39190528,39190528,1.5722236942248095e-37,8.076463597767417e+107,0,22018,8.076463597767417e+107,39190528|86,86,22018,22018,1442993750,1442993750,35826830409728,2.1028229921692758e+106,22018,1442993750,2.1278721646858484e-297,1448477270|86,86,598,598,1448477270,1448477270,58826380279808,2.1278721646858484e-297,22018,1442993750,2.1278721646858484e-297,1448477270|21,21,5444,5444,356800002,356800002,3.964973298119432e-26,3.167071214863531e-206,5444,356800002,2.1024562930759106e-297,39207957|21,21,17429,17429,39207957,39207957,1.574177552699587e-37,2.1024562930759106e-297,5444,356800002,2.1024562930759106e-297,39207957|0,0,0,0,22018,22018,3.085378958750382e-41,4.67221033255623e-310,0,22018,-3.1861838499912205e-58,39190528|0,0,0,0,39190528,39190528,1.5722236942248095e-37,-3.1861838499912205e-58,0,22018,-3.1861838499912205e-58,39190528|0,0,0,0,180,180,2.5223372357846707e-43,3.83038890702e-312,0,180,-1.5151613947944364e-154,-1275068416|0,0,0,0,-1275068416,3019898880,-1.1920928955078125e-7,-1.5151613947944364e-154,0,180,-1.5151613947944364e-154,-1275068416|-126,130,-32192,33344,-2109734752,2185232544,-1.4106111576070884e-37,-7.646462142301804e-298,-32192,2185232544,-3.186185721390137e-58,-1610596222|-126,130,16514,16514,-1610596222,2684371074,-1.0863365569598327e-19,-3.186185721390137e-58,-32192,2185232544,-3.186185721390137e-58,-1610596222|0,0,0,0,180,180,2.5223372357846707e-43,3.83038890623e-312,0,180,3.5044130520291e-310,-1275068416|0,0,0,0,-1275068416,3019898880,-1.1920928955078125e-7,3.5044130520291e-310,0,180,3.5044130520291e-310,-1275068416|-126,130,-32192,33344,-2109734912,2185232384,-1.410593220986745e-37,-7.645295562791084e-298,-32192,2185232384,31138512896.062996,16514|-126,130,16514,16514,16514,16514,2.314104283986003e-41,31138512896.062996,-32192,2185232384,31138512896.062996,16514|0,0,0,0,7490,7490,1.049572549779288e-41,1.5894606779146e-310,0,7490,7.6271442730698e-310,1109196800|0,0,0,0,1109196800,1109196800,39.25,7.6271442730698e-310,0,7490,7.6271442730698e-310,1109196800|-1:-1|70000.25:70000.25|NaN:NaN|0:0|4294967295:4294967296|12:12|0|RangeError|RangeError|RangeError|12|12|12|TypeError|0,0,mine,3072,201329664,201329664,9.864372433908374e-32,1.2241597913063638e-250,mine,786444,1.2241597913063638e-250,201329664|0,0,3072,3072,201329664,201329664,9.864372433908374e-32,1.2241597913063638e-250,12,786444,1.2241597913063638e-250,201329664|114885122159196233140120120121212000001200000000656400004064644000140002240025132691061431802172543572109146183220138"},
        // Map and Set iterators and forEach go on from the entry they were at, past deletions and a compaction (the retired engine's iterators do not see deletions).
        {"var r = []; function walk(m, f) { var out = []; for (var [k, v] of m) { out.push(k + '=' + v); f(m, k); } return out.join(','); } var m = new Map(); for (var i = 0; i < 80; i++) m.set(i, i * 2); r.push(walk(m, function (m, k) { if (k < 60) m.delete(k + 1); if (k === 70) for (var j = 100; j < 103; j++) m.set(j, -j); })); var s = new Set([1, 2, 3, 4, 5]); var o = []; for (var x of s) { o.push(x); if (x === 2) { s.delete(3); s.add(3); } if (x === 4) s.clear(), s.add(9); } r.push(o.join()); var m2 = new Map([[1, 'a'], [2, 'b'], [3, 'c']]); var seen = []; m2.forEach(function (v, k) { seen.push(k + v); if (k === 1) { m2.delete(2); m2.set(4, 'd'); } }); r.push(seen.join()); var big = new Map(); for (var i = 0; i < 200; i++) big.set('k' + i, i); var it = big.keys(), first = []; for (var i = 0; i < 3; i++) first.push(it.next().value); for (var i = 0; i < 150; i++) big.delete('k' + i); first.push(it.next().value, it.next().value); r.push(first.join()); r.join('|')",
         "0=0,2=4,4=8,6=12,8=16,10=20,12=24,14=28,16=32,18=36,20=40,22=44,24=48,26=52,28=56,30=60,32=64,34=68,36=72,38=76,40=80,42=84,44=88,46=92,48=96,50=100,52=104,54=108,56=112,58=116,60=120,61=122,62=124,63=126,64=128,65=130,66=132,67=134,68=136,69=138,70=140,71=142,72=144,73=146,74=148,75=150,76=152,77=154,78=156,79=158,100=-100,101=-101,102=-102|1,2,4,9|1a,3c,4d|k0,k1,k2,k150,k151"},
        // codePointAt of a lead surrogate before a character that is no trail one: that character alone (the retired engine combines them)
        {"var s = 'a\\u00e9\\ud83c\\udca1z\\ud800x\\udc00\\ud83d', r = []; function cp(t, i) { return t.codePointAt(i); } function sum(t) { var n = 0; for (var i = 0; i < t.length; i++) n += t.codePointAt(i) | 0; return n; } for (var j = 0; j < 3000; j++) { cp(s, j % 9); sum(s); } for (var i = -1; i <= s.length; i++) r.push(String(cp(s, i))); r.push(sum(s), sum('🂡🂢'), cp('', 0), cp(s, 1.5), cp(s, '2')); var o = String.prototype.codePointAt; String.prototype.codePointAt = function () { return 'own'; }; r.push(cp(s, 0)); String.prototype.codePointAt = o; r.push(cp(s, 2)); r.join('|') ",
         "undefined|97|233|127137|56481|122|55296|120|56320|55357|undefined|351163|367238||233|127137|own|127137"},
        // A setter for an index on a prototype of an array subclass: the retired engine added an own element instead of calling it.
        {"class A extends Array { constructor(n) { super(n); this.rows = n; for (let i = 0; i < n; i++) if (i % 2) this[i] = i; } } function mk(n) { return new A(n); } function rd(a, i) { return a[i]; } function wr(a, i, v) { a[i] = v; } function setx(a) { a.x = 1; return a.x; } var r = [], s = 0; for (var j = 0; j < 3000; j++) { var a = mk(4); wr(a, 0, j); s += a.rows + (rd(a, 2) === undefined ? 1 : 0) + a.length + setx([j, j]); } r.push(s); Object.defineProperty(A.prototype, 2, { get() { return 'p'; }, configurable: true }); var b = mk(4); r.push(rd(b, 2), b[2]); var seen = []; Object.defineProperty(A.prototype, 0, { set(v) { seen.push(v); }, configurable: true }); var c = mk(4); wr(c, 0, 7); r.push(c.hasOwnProperty(0), seen.join(',')); delete A.prototype[0]; delete A.prototype[2]; var d = mk(4); wr(d, 0, 9); r.push(d[0], rd(d, 2)); var z = [1]; Object.preventExtensions(z); r.push(setx(z), Object.keys(mk(2)).join(',')); r.join('|')",
         "30000|p|p|false|7|9|||1,rows"},
        // A parameter's default that names `arguments`: the retired engine found no `arguments` there.
        {"var r = []; function t(f) { try { r.push(String(f())); } catch (e) { r.push('E:' + e.name); } } t(() => (function (a = arguments[1]) { return a + arguments.length; })(undefined, 2, 3)); t(() => (function (a = arguments.length) { return a; })(undefined, 2, 3)); t(() => (function (cb = () => arguments.length) { return cb() + arguments.length; })(undefined, 1)); t(() => (function ({x = arguments[1]} = {}) { return x + arguments.length; })(undefined, 4)); r.join('|')",
         "5|3|4|6"},
        // Names a direct eval may declare are looked up in its scope first, in optimized code too (EnvHas).
        {"function outer(code) { eval(code); function inner(n) { var s = 0; for (var i = 0; i < n; i++) s += typeof maybe === "
         "'undefined' ? i : maybe + i; return s + (typeof Math.max); } var r = []; for (var k = 0; k < 4000; k++) r[0] = inner(20); "
         "eval('var maybe = 100'); r.push(inner(20)); return r.join(); } outer('var x = 1') + '|' + outer('')",
         "190function,2190function|190function,2190function"},
        // concat with `Symbol.isConcatSpreadable` set and taken away on Array.prototype and Object.prototype while the
        // site is hot, on an array itself and on an array-like, and a subclass's species (the retired engine reads none
        // of them).
        {"function run() { const a = [1, 2, 3]; const r = []; r.push(a.concat(a).length); Array.prototype[Symbol.isConcatSpreadable] = false; r.push(a.concat(a).length, a.concat([4, 5]).length); delete Array.prototype[Symbol.isConcatSpreadable]; r.push(a.concat(a).length); Object.prototype[Symbol.isConcatSpreadable] = false; r.push(a.concat(a).length); delete Object.prototype[Symbol.isConcatSpreadable]; r.push(a.concat(a).length); const s = [1, 2]; s[Symbol.isConcatSpreadable] = false; r.push(a.concat(s).length, a.concat({ length: 2, 0: 'p', 1: 'q', [Symbol.isConcatSpreadable]: true }).join()); class X extends Array {} const x = X.from([1, 2]); r.push(a.concat(x).length, x.concat(a) instanceof X, x.concat(a).length); return r.join(); } run() + run()",
         "6,2,2,6,2,6,4,1,2,3,p,q,5,true,56,2,2,6,2,6,4,1,2,3,p,q,5,true,5"},
        // A hole of an array stays a hole in what concat and slice make of it (the retired engine fills it).
        {"function run() { const h = [1, , 3], d = [1.5, , 2.5], big = []; for (let i = 0; i < 40; i++) big.push(i); big.length = 44; const out = []; for (let k = 0; k < 300; k++) out.length = 0, out.push(1 in h.concat(h), 4 in h.concat(h), 2 in h.concat(h), 1 in h.slice(0, 3), 1 in d.concat(d), 1 in d.slice(0), 41 in big.concat(big), 39 in big.concat(h), 85 in big.concat(big), h.concat(d).length, big.slice(38).length, 2 in big.slice(38), 1 in big.slice(38)); return out.join(); } run()",
         "false,false,true,false,false,false,false,true,false,6,6,false,true"},
    };
    for (const Expect& e : expected) {
        const Outcome got = runOn(e.source, true);
        if (got.threw || got.text != e.value)
            std::fprintf(stderr, "wanted %s from %s, got %s%s\n", e.value, e.source, got.threw ? "THROW " : "", got.text.c_str());
        CHECK(!got.threw);
        CHECK_EQ(got.text, std::string(e.value));
    }
}

TEST(anObjectLiteralOfTensOfThousandsOfKeysLeavesNamesForTheCode)
{
    // A data table as JetStream's FlightPlanner has it: its keys stop taking the function's names while a quarter is left,
    // so the globals and properties the code reads after it still get theirs (the program used to fail to compile).
    std::string source = "var big = {";
    for (int i = 0; i < 70000; ++i)
        source += (i ? ",\"k" : "\"k") + std::to_string(i) + "\":" + std::to_string(i);
    source += "}; var g1 = 5; function late() { return big.k69999 + g1 + Math.max(1, 2); } var later = { other: 1, k5: 2 };"
              " [late(), big.k123, later.k5, Object.keys(big).length, typeof JSON.stringify].join(',')";
    const Outcome got = runOn(source.c_str());
    if (got.threw)
        std::fprintf(stderr, "threw %s\n", got.text.c_str());
    CHECK(!got.threw);
    CHECK_EQ(got.text, std::string("70006,123,2,70000,function"));
}

// Two functions that call each other, compiled, then deeper than the memory the value stack has at first: optimized code
// fills the stack itself, and only as far as there is memory (`VM::stackFillLimit`).
TEST(compiledCodeRecursesPastTheFirstMemoryOfTheStack)
{
    script::Context::Options options;
    options.language = script::Language::JavaScript;
    options.stackLimit = 10000;
    script::Context ctx(options);
    CHECK_EQ(ctx.eval("function odd(n, a, b, c) { const p = [n, a, b]; return n === 0 ? c + p.length : even(n - 1, b, a, c + 1); }"
                      "function even(n, a, b, c) { const o = { n, a }; return n === 0 ? c + o.n : odd(n - 1, b, a, c + 1); }"
                      "let t = 0; for (let i = 0; i < 20000; i++) t += even(6, 1, 2, i);"
                      "[t, even(100, 1, 2, 3), even(3000, 1, 2, 3), even(6000, 1, 2, 3)].join()").toString(),
             std::string("200110000,103,3003,6003"));
}

TEST(consoleAssertIsThere)
{
    // (JetStream's validatorjs calls it; a false value writes "Assertion failed: ..." to the error stream, as Node does.)
    const Outcome got = runOn("[typeof console.assert, String(console.assert(1, 'quiet')), console.assert.length].join(',')");
    CHECK(!got.threw);
    CHECK_EQ(got.text, std::string("function,undefined,0"));
}

// Sums, products, quotients and remainders of up to 24 limbs, with limbs of all zeros and all ones for the carries, in
// compiled code: `bad` counts the identities that do not hold, and `h` is what Bun 1.5.0 makes of the same source.
TEST(wideBigIntsKeepTheirCarriesInCompiledCode)
{
    const Outcome got = runOn(R"(let s=88172645463325252n; const M=(1n<<64n)-1n; const rnd=()=>{s^=(s<<13n)&M;s^=s>>7n;s^=(s<<17n)&M;return s};
const wide=n=>{let r=0n;for(let i=0;i<n;i++)r=(r<<64n)|(rnd()%5n==0n?0n:rnd()%7n==0n?M:rnd());return r};
let bad=0,h=0n; const P=[(1n<<255n)-19n,(1n<<256n)-(1n<<32n)-977n,(1n<<64n)-59n,(1n<<128n)-159n];
for(let i=0;i<3000;i++){const a=wide(1+i%23)*(i&1?1n:-1n),b=wide(1+(i*7)%19)+1n,c=wide(1+i%5);
 const q=a/b,r=a%b; if(q*b+r!==a)bad++; if((a+c)*b!==a*b+c*b)bad++; if((a-c)*b!==a*b-c*b)bad++; if((r<0n?-r:r)>=b)bad++;
 for(const p of P){const x=a*c; const m=x%p; if((x-m)%p!==0n||(m<0n?-m:m)>=p)bad++; h=(h*31n+m)&M}
 h=(h^(q&M)^(b<<5n&M)^(a>>9n&M)^((a^b)&M)^((a|c)&M))&M}
[bad,h].join())");
    CHECK(!got.threw);
    CHECK_EQ(got.text, std::string("0,7196720106260451395"));
}

// The body of a function that reads `new.target` is run in place of a call, of `new` and of `super`.
TEST(newTargetOfAFunctionRunInPlace)
{
    const char* const source = R"js(const out = []; const name = (t) => t === undefined ? 'u' : typeof t === 'function' ? t.name : String(t);
function A(k) { this.t = new.target; this.k = k; }
function B(k) { if (new.target === undefined) return new B(k); this.t = new.target; this.k = k; }
function C(k) { if (new.target === undefined && !(this instanceof C)) return new C(k); B2.call(this, k); this.c = new.target; }
function B2(k) { this.b = new.target; this.k = k; }
class D { constructor(k) { this.t = new.target; this.k = k; this.f = (() => new.target)(); } }
class E extends D { constructor(k) { super(k); this.e = new.target; } }
class F extends E { x = 1; }
class G extends F { constructor(k) { const t = new.target; super(k); this.g = t === new.target; } }
class H extends A { constructor(k) { if (k & 1) super(k); else super(-k); this.h = new.target; } }
function plain(a) { return new.target; }
const o = { get g() { return (function () { return new.target; })(); }, m() { return new.target; }, get h() { return new.target; }, set s(v) { this.v = new.target; } };
function* gen() { yield new.target; } const bound = B.bind(null, 7), boundA = A.bind(null, 3);
function many(T, k) { return new T(k); }
function Ret(k) { if (k % 3 === 0) return { r: new.target }; this.r = new.target; }
function Late(k) { let s = 0; for (let i = 0; i < k % 5; i++) s += i; this.s = s; this.t = new.target; }
function Wr(k) { const x = [k]; return new.target === Wr ? undefined : x; }
const Ts = [A, B, D, E, F, G, H];
function round(i) {
  let s = '';
  const a = new A(i); s += name(a.t); s += name(B(i).t) + name(new B(i).t); const c = C(i), c2 = new C(i); s += name(c.b) + name(c.c) + name(c2.c) + name(c2.b);
  s += name(new D(i).t) + name(new D(i).f); const e = new E(i); s += name(e.t) + name(e.e); const f = new F(i); s += name(f.t) + name(f.e) + name(f.f) + f.x; const g = new G(i); s += name(g.t) + g.g;
  const h = new H(i); s += name(h.t) + name(h.h) + h.k; s += name(plain(1)) + name(o.g) + name(o.m()) + name(o.h); o.s = 1; s += name(o.v) + name(plain.call(o)) + name(plain.apply(o, [1])) + name(gen().next().value);
  s += name(many(Ts[i % Ts.length], i).t); s += name(new Ret(i).r) + new Late(i).s + name(new Late(i).t) + (new Wr(i) instanceof Wr) + Array.isArray(Wr(i));
  s += name([1].map(plain)[0]) + name(Reflect.construct(A, [i], D).t) + name(Reflect.construct(D, [i], E).t) + name(new bound().t) + name(bound().t) + name(new boundA().t);
  return s;
}
let last = '', runs = 0; for (let i = 0; i < 4000; i++) { const s = round(i); const k = i % 105; (round.seen ??= {})[k] ??= s; if (round.seen[k].replace(/-?\d+/g, '#') !== s.replace(/-?\d+/g, '#')) { out.push(i, round.seen[k], s); break; } }
out.concat(round.seen[0], round.seen[104]).join())js";
    for (const bool tiered : {false, true}) {
        const Outcome got = runOn(source, false, false, tiered);
        CHECK(!got.threw);
        CHECK_EQ(got.text, std::string("ABBuCCuDDEEFFF1GtrueHH0uuuuuuuuARet0LatetruetrueuDEBBA,ABBuCCuDDEEFFF1GtrueHH-104uuuuuuuuHRet6LatetruetrueuDEBBA"));
    }
}

// A step of a generator and the start of an async function are copies of code that has calls run in place by then: the frames of
// a stack, whose variable a closure reads, and whether a store may fail in silence are still those of the function in place.
TEST(functionsRunInPlaceInAGeneratorKeepTheirFramesTheirVariablesAndTheirStrictness)
{
    const char* program =
        "var stacks = new Set(), sum = 0, failed = 0, silent = 0, frozen = Object.freeze({ a: 1 });\n"
        "var held = 7, other = 2;\n"
        "function inner() { return new Error(\"m\").stack; }\n"
        "function* one() { const q = inner(); yield q; }\n"
        "function outer() { var q; for (q of one()); return q; }\n"
        "function mapped(i) { if (i & 1) other; var e = [1].map(v => { sum += held; return held; }); return e; }\n"
        "function* two() { var q = mapped(); yield q; }\n"
        "function outer2() { return [...two()][0][0]; }\n"
        "function put(o) { 'use strict'; o.a = 5; if (o === frozen) silent++; }\n"
        "function* three(o) { yield put(o); }\n"
        "function outer3(o) { for (var q of three(o)); }\n"
        "async function four(o) { return put(o); }\n"
        "for (var i = 0; i < 20000; i++) {\n"
        "  stacks.add(outer());\n"
        "  sum += outer2();\n"
        "  try { outer3(i % 5000 == 4999 ? frozen : { a: 1 }); } catch (e) { failed++; }\n"
        "  four(i % 5000 == 4999 ? frozen : { a: 1 }).catch(() => {});\n"
        "}\n"
        "[...stacks].join() + sum + ',' + failed + ',' + silent;\n";
    for (std::int32_t threshold : {0, 60, 2000}) {
        vmtest::Fixture f;
        f.vm.tier2Threshold = threshold;  // (at 60 the generator's own code is hot, and has the calls in place, before its first step)
        CHECK_EQ(f.ctx.eval(program, "<test>").toString(),
                 std::string("Error: m\n    at inner (<test>:3:31)\n    at one (<test>:4:29)\n    at outer (<test>:5:37)\n    at <program> (<test>:14:14)140000,4,0"));
    }
}

// A name that goes from String.prototype moves the slots behind it, which the object's shape does not say once it is a dictionary:
// a method read on a string is still the one of its name.
TEST(aMethodOfAStringIsFoundAfterOthersWentFromItsPrototype)
{
    const char* program =
        "const P = String.prototype; for (let i = 0; i < 6; i++) P['b' + i] = () => i; P.m = () => 'M'; P.n = () => 'N';\n"
        "const move = i => { const k = 'b' + i % 6, v = P[k]; delete P[k]; P[k] = v; };\n"
        "const f = () => 'str'.m();\n"
        "for (let i = 0; i < 20; i++) move(i);\n"
        "for (let i = 0; i < 3000; i++) f();\n"
        "let bad = 0; for (let i = 0; i < 400; i++) { move(i); if (f() !== 'M') bad++; }\n"
        "bad;\n";
    vmtest::Fixture f;
    f.vm.tier2Threshold = 60;
    CHECK_EQ(f.ctx.eval(program, "<test>").toString(), std::string("0"));
}

// Compiled code writes the text of a small number over it where the pieces of a text are: an argument that the same number is, in
// the same register, is a number still.
TEST(aNumberInATextIsStillANumberInTheArgumentAfterIt)
{
    const char* program =
        "let seen = '', texts = 0, h = 0; const none = [];\n"
        "const mix = (h, x) => { const t = typeof x === 'string' ? x : String; return h * 31 + t.length | 0; };\n"
        "function run(s, t, u, n, m, on) {\n"
        "  if (typeof n === 'number') seen = 'x';\n"
        "  for (let i = 0; i < 9; i++) if (i === n) seen = 'x';\n"
        "  for (const x of [seen, ...none]) h = mix(h, x);\n"
        "}\n"
        "const once = (n, on) => { seen = 'global'; h = 0; run(1, 't' + n + 'uvw', 'u', n, 0, on); };\n"
        "for (let n = 0; n < 40000; n++) { once(1); if (seen !== 'x') texts++; }\n"
        "texts;\n";
    vmtest::Fixture f;
    CHECK_EQ(f.ctx.eval(program, "<test>").toString(), std::string("0"));
}
