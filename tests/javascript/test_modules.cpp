// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// ES modules: `Context::compileModule` and a small loader written in JavaScript, as a host would write one. JSX
// (sources named .jsx and .tsx) is here too: its automatic runtime is an import.

#include <map>
#include <string>
#include <thread>
#include <vector>

#include "lang.hpp"
#include "script/internal/common.hpp"
#include "script/parsed_module.hpp"
#include "script/transpile.hpp"
#include "tests/test_util.hpp"

namespace {

/// How the tests compile a module: 0 the engine itself; 1 through `script::transpile` (the function form, printed and
/// evaluated); 2 the same, minified. The last test runs all the others in modes 1 and 2.
int g_printed = 0;

/// A context with modules from `sources` and `load(name)`, which runs a module and gives its namespace object.
struct Modules
{
    js::Context ctx;
    std::map<std::string, std::string> sources;
    std::vector<script::Assembly> keep;

    explicit Modules(std::map<std::string, std::string> s) : sources(std::move(s))
    {
        ctx.global().set("compileModule", ctx.function("compileModule", [this](js::CallInfo& ci) -> js::Value {
            const std::string name = ci.arg(0).toString();
            const auto it = sources.find(name);
            if (it == sources.end())
                ci.fail(js::ErrorCode::Exception, "no module " + name);
            script::ModuleInfo info;
            const bool typescript = (name.size() > 3 && name.compare(name.size() - 3, 3, ".ts") == 0) ||
                                    (name.size() > 4 && name.compare(name.size() - 4, 4, ".tsx") == 0);
            js::Value fn;
            if (g_printed) {
                script::TranspileOptions o;
                o.form = script::TranspileOptions::Form::Function;
                o.typescript = typescript;
                o.minify = g_printed == 2;
                o.scriptParams = {"exports", "require"};
                script::TranspileResult r = script::transpile(it->second, name, o);
                info = r.info;
                fn = ctx.eval("(" + r.code + ")", name.substr(0, name.rfind('.')) + ".printed.js");
                // The module form printed again from its own output is the same text.
                script::TranspileOptions m;
                m.typescript = typescript;
                m.minify = o.minify;
                const std::string once = script::transpile(it->second, name, m).code;
                m.typescript = false;
                const std::string twice = script::transpile(once, name.substr(0, name.rfind('.')) + ".jsx", m).code;
                if (once != twice)
                    ci.fail(js::ErrorCode::Exception, "printing " + name + " again changed it:\n" + once + "\n---\n" + twice);
            } else {
                script::Assembly a = ctx.compileModule(it->second, name, info, {"exports", "require"},
                                                       typescript ? script::Language::TypeScript : script::Language::JavaScript);
                fn = ctx.run(a);
                keep.push_back(std::move(a));
            }
            js::Value out = ctx.object();
            out.set("fn", fn);
            js::Value requests = ctx.array();
            for (const auto& r : info.requests)
                requests.push(ctx.str(r.specifier));
            out.set("requests", requests);
            js::Value imports = ctx.array();
            for (const auto& i : info.imports) {
                js::Value o = ctx.object();
                o.set("request", js::Value(i.request));
                o.set("name", ctx.str(i.name));
                imports.push(o);
            }
            out.set("imports", imports);
            js::Value exports = ctx.array();
            for (const auto& e : info.exports) {
                js::Value o = ctx.object();
                o.set("name", ctx.str(e.name));
                o.set("request", e.request == script::ModuleInfo::kLocal ? js::Value(-1) : js::Value(e.request));
                o.set("importName", ctx.str(e.importName));
                o.set("fixed", js::Value(e.fixed));
                exports.push(o);
            }
            out.set("exports", exports);
            js::Value stars = ctx.array();
            for (std::uint32_t star : info.starExports)
                stars.push(js::Value(star));
            out.set("stars", stars);
            out.set("isModule", js::Value(info.isModule));
            out.set("isAsync", js::Value(info.isAsync));
            return out;
        }));
        ctx.eval(R"(
            var registry = new Map();
            function link(name) {
                let rec = registry.get(name);
                if (rec) return rec;
                const info = compileModule(name);
                const ns = Object.create(null);
                rec = { ns, info, done: null };
                registry.set(name, rec);
                const deps = info.requests.map(link);
                for (const e of info.exports) {
                    if (e.request < 0) continue;
                    const from = deps[e.request].ns;
                    Object.defineProperty(ns, e.name, e.importName === '*' ? { value: from, enumerable: true }
                        : { get: () => from[e.importName], enumerable: true });
                }
                // `export *`: the names are known before anything runs, from what each module says it exports.
                const names = (r, seen = new Set()) => {
                    if (seen.has(r)) return [];
                    seen.add(r);
                    const out = r.info.exports.map(e => e.name);
                    for (const s of r.info.stars) out.push(...names(r.deps[s], seen).filter(n => n !== 'default'));
                    return out;
                };
                rec.deps = deps;
                for (const s of info.stars) {
                    const from = deps[s].ns;
                    for (const k of names(deps[s]))
                        if (k !== 'default' && !(k in ns))
                            Object.defineProperty(ns, k, { get: () => from[k], enumerable: true });
                }
                const module = {
                    export(list) {
                        for (let i = 0; i < list.length; i += 2)
                            Object.defineProperty(ns, list[i], { get: list[i + 1], enumerable: true, configurable: true });
                    },
                    meta: { url: 'file:///' + name },
                    require: (s) => 'required:' + s,
                    import: (s) => Promise.resolve().then(() => evaluate(s)),
                };
                const fn = info.fn;
                rec.run = () => fn(module, ...info.imports.map(i => deps[i.request].ns));
                return rec;
            }
            function evaluate(name) {
                const rec = link(name);
                if (rec.done) return rec.done;
                rec.evaluating = true;
                rec.done = (async () => {
                    // A module of the cycle being evaluated is not waited for: it is further up this chain.
                    for (const d of rec.deps) if (!d.evaluating) await evaluate([...registry].find(([k, v]) => v === d)[0]);
                    await rec.run();
                    return rec.ns;
                })();
                return rec.done;
            }
            var result;
            function load(name) { evaluate(name).then(ns => { result = ns; }, e => { result = e; }); }
        )");
    }

    /// Run module `name` to the end; its namespace object, or what it threw.
    js::Value load(const std::string& name)
    {
        ctx.global().set("result", js::Value::undefined());
        ctx.global().get("load").call({ctx.str(name)});
        ctx.runJobs();
        return ctx.global().get("result");
    }
};

}  // namespace

TEST(namedDefaultAndNamespaceImports)
{
    Modules m({
        {"lib.js", "export const a = 1; export let b = 2; export function f() { return 'f'; } export default 42;"
                   "export class C { get x() { return 7; } } export { b as renamed };"},
        {"main.js", "import d, { a, b as bee, f, C, renamed } from 'lib.js'; import * as all from 'lib.js';"
                    "export const out = [d, a, bee, f(), new C().x, renamed, all.a, Object.keys(all).sort().join()].join();"},
    });
    js::Value ns = m.load("main.js");
    CHECK_EQ(ns.get("out").toString(), std::string("42,1,2,f,7,2,1,C,a,b,default,f,renamed"));
}

TEST(liveBindingsAndAssignmentToAnImport)
{
    Modules m({
        {"counter.js", "export let count = 0; export function inc() { count++; }"},
        {"main.js", "import { count, inc } from 'counter.js';"
                    "const seen = [count]; inc(); seen.push(count); inc(); seen.push((() => count)());"
                    "let threw = ''; try { count = 5; } catch (e) { threw = e.constructor.name; }"
                    "export const out = seen.join() + ':' + threw;"},
    });
    CHECK_EQ(m.load("main.js").get("out").toString(), std::string("0,1,2:TypeError"));
}

TEST(importsAreShadowedByInnerBindings)
{
    Modules m({
        {"lib.js", "export const x = 'outer';"},
        {"main.js", "import { x } from 'lib.js';"
                    "function f(x) { return x; } function g() { let x = 'block'; return x; }"
                    "function h() { return typeof x; } const k = () => { { const x = 1; } return x; };"
                    "export const out = [f('param'), g(), h(), k()].join();"},
    });
    CHECK_EQ(m.load("main.js").get("out").toString(), std::string("param,block,string,outer"));
}

TEST(aCycleReadsTheOthersFunctionAfterLoad)
{
    Modules m({
        {"a.js", "import { b } from 'b.js'; export function a(n) { return n ? 'a' + b(n - 1) : 'a'; }"},
        {"b.js", "import { a } from 'a.js'; export function b(n) { return n ? 'b' + a(n - 1) : 'b'; }"},
        {"main.js", "import { a } from 'a.js'; export const out = a(4);"},
    });
    CHECK_EQ(m.load("main.js").get("out").toString(), std::string("ababa"));
}

TEST(reexportsAndDefaultForms)
{
    Modules m({
        {"x.js", "export const one = 1, two = 2; export default function () { return 'anon'; }"},
        {"y.js", "export default class { static k() { return 'cls'; } }"},
        {"z.js", "const v = 3; export { v as default };"},
        {"w.js", "export default function named() { return named.name; }"},
        {"hub.js", "export * from 'x.js'; export * as xs from 'x.js'; export { default as Y } from 'y.js';"
                   "export { default as zed } from 'z.js'; import w from 'w.js'; export { w };"},
        {"main.js", "import * as hub from 'hub.js'; import anon from 'x.js';"
                    "export const out = [hub.one, hub.two, 'default' in hub, hub.xs.one, hub.Y.k(), hub.zed, hub.w(),"
                    "anon(), anon.name].join();"},
    });
    CHECK_EQ(m.load("main.js").get("out").toString(), std::string("1,2,false,1,cls,3,named,anon,default"));
}

TEST(topLevelAwait)
{
    Modules m({
        {"leaf.js", "export const v = await Promise.resolve(5); export let late = 1; late = await 2;"},
        {"p1.js", "import { v } from 'leaf.js'; export const p1 = v + 1;"},
        {"p2.js", "import { v, late } from 'leaf.js'; export const p2 = v + late;"},
        {"main.js", "import { p1 } from 'p1.js'; import { p2 } from 'p2.js'; export const out = p1 + ',' + p2;"},
    });
    script::ModuleInfo info;
    m.ctx.compileModule("await 1;", "t.js", info);
    CHECK(info.isModule && info.isAsync);
    m.ctx.compileModule("async function f() { await 1; } export {};", "t.js", info);
    CHECK(info.isModule && !info.isAsync);
    CHECK_EQ(m.load("main.js").get("out").toString(), std::string("6,7"));
}

TEST(aTwoStepModuleMakesItsFunctionsBeforeItRuns)
{
    // `ModuleInfo::twoStep`: the function is a generator function. Its call makes the function declarations and the
    // exports and runs nothing; the first `next()` runs the module. With a top-level await it is an async generator.
    js::Context ctx;
    script::ModuleInfo info;
    info.twoStep = true;
    script::Assembly sync = ctx.compileModule("globalThis.ran = (globalThis.ran || 0) + 1; export function f() { return v; } export let v = 7;",
                                              "sync.js", info);
    CHECK(info.isModule && !info.isAsync && info.twoStep);
    ctx.global().set("fn", ctx.run(sync));
    CHECK_EQ(ctx.eval("var got = {}; var g = fn({ export(list) { for (let i = 0; i < list.length; i += 2) got[list[i]] = list[i + 1]; } });"
                      "var r = [typeof ran, typeof got.f(), Object.keys(got).join('|')];"
                      "try { got.f()(); } catch (e) { r.push(e.name); }"
                      "var step = g.next(); r.push(ran, got.f()(), got.v(), step.done, g.next().done); r.join()").toString(),
             std::string("undefined,function,f|v,ReferenceError,1,7,7,true,true"));
    info = script::ModuleInfo{};
    info.twoStep = true;
    script::Assembly async = ctx.compileModule("export function f() { return v; } log.push('start'); export const v = await 5; log.push('end');",
                                               "async.js", info);
    CHECK(info.isModule && info.isAsync);
    ctx.global().set("fn", ctx.run(async));
    CHECK_EQ(ctx.eval("var log = [], got = {}; var g = fn({ export(list) { for (let i = 0; i < list.length; i += 2) got[list[i]] = list[i + 1]; } });"
                      "log.push(typeof got.f()); var p = g.next(); log.push(p instanceof Promise); p.then(s => log.push(s.done, got.f()()));"
                      "log.join()").toString(),
             std::string("function,start,true"));
    ctx.runJobs();
    CHECK_EQ(ctx.eval("log.join()").toString(), std::string("function,start,true,end,true,5"));
    // Without it the function runs the module when it is called, as before.
    info = script::ModuleInfo{};
    script::Assembly plain = ctx.compileModule("export function f() { return 1; } globalThis.plain = 1;", "plain.js", info);
    ctx.global().set("fn", ctx.run(plain));
    CHECK_EQ(ctx.eval("[fn({ export() {} }), plain].join()").toString(), std::string(",1"));
}

TEST(importMetaAndDynamicImport)
{
    Modules m({
        {"dyn.js", "export const d = 'dynamic';"},
        {"main.js", "export const url = import.meta.url; export const later = import('dyn.js').then(ns => ns.d);"
                    "function inner() { return import.meta.url.length; } export const len = inner();"},
    });
    js::Value ns = m.load("main.js");
    CHECK_EQ(ns.get("url").toString(), std::string("file:///main.js"));
    CHECK_EQ(ns.get("len").toDouble(), 15.0);
    m.ctx.global().set("later", ns.get("later"));
    m.ctx.eval("var got; later.then(v => { got = v; });");
    m.ctx.runJobs();
    CHECK_EQ(m.ctx.eval("got").toString(), std::string("dynamic"));
}

TEST(importPhases)
{
    js::Context ctx;
    script::ModuleInfo info;
    ctx.compileModule("import defer * as ns from 'a'; import source s from 'b'; import x from 'a';"
                      "import defer from 'c'; import source from 'd';"
                      "export const later = () => [import.defer('e'), import.source('f')];", "t.js", info);
    CHECK_EQ(info.requests.size(), std::size_t(5));
    CHECK_EQ(info.requests[0].specifier + ":" + info.requests[0].phase, std::string("a:defer"));
    CHECK_EQ(info.requests[1].specifier + ":" + info.requests[1].phase, std::string("b:source"));
    CHECK_EQ(info.requests[2].specifier + ":" + info.requests[2].phase, std::string("a:"));
    // (`defer` and `source` are names of default imports there.)
    CHECK_EQ(info.requests[3].specifier + ":" + info.requests[3].phase, std::string("c:"));
    CHECK_EQ(info.requests[4].specifier + ":" + info.requests[4].phase, std::string("d:"));
    CHECK_EQ(info.imports[0].name + info.imports[1].name + info.imports[2].name, std::string("**default"));

    // A namespace import is a binding no code assigns; an anonymous default export is named "default".
    Modules m(std::map<std::string, std::string>{
        {"dep.js", "export default (function () {}); export const k = 1;"},
        {"main.js", "import * as ns from 'dep.js'; import f from 'dep.js'; let threw = false;"
                    "try { ns = 1; } catch (e) { threw = e instanceof TypeError; } export const out = [threw, f.name].join();"},
    });
    // (The engine's own: the printed form keeps neither.)
    if (!g_printed)
        CHECK_EQ(m.load("main.js").get("out").toString(), std::string("true,default"));
}

TEST(moduleCodeIsStrictAndLocal)
{
    Modules m(std::map<std::string, std::string>{
        {"main.js", "var g = 1; let threw = false; try { undeclared = 1; } catch (e) { threw = e instanceof ReferenceError; }"
                    "export const out = [typeof globalThis.g, threw, this === undefined].join();"},
    });
    CHECK_EQ(m.load("main.js").get("out").toString(), std::string("undefined,true,true"));
}

TEST(scriptWithoutModuleSyntaxIsAFunction)
{
    js::Context ctx;
    script::ModuleInfo info;
    script::Assembly a = ctx.compileModule("#!/usr/bin/env node\nexports.x = require + 1; if (exports.x) return 7; x = 3;",
                                           "cjs.js", info, {"exports", "require"});
    CHECK(!info.isModule);
    js::Value fn = ctx.run(a);
    js::Value exports = ctx.object();
    CHECK_EQ(fn.call({exports, js::Value(41)}).toDouble(), 7.0);
    CHECK_EQ(exports.get("x").toDouble(), 42.0);
}

TEST(typeScriptModulesEraseTypeImports)
{
    Modules m({
        {"types.ts", "export interface P { x: number } export type Q = string; export const k: number = 3;"
                     "export enum E { A = 1, B } export abstract class Base { abstract f(): number; }"},
        {"main.ts", "import type { P } from 'types.ts'; import { type Q, k, E } from 'types.ts';"
                    "const p: P = { x: k }; const q: Q = 'q'; export const out: string = [p.x, q, E.B].join();"},
    });
    script::ModuleInfo info;
    m.ctx.compileModule("import type { P } from 'types.ts'; export type R = P;", "t.ts", info, {}, script::Language::TypeScript);
    CHECK(info.requests.empty());
    CHECK(info.exports.empty());
    CHECK_EQ(m.load("main.ts").get("out").toString(), std::string("3,q,2"));
}

TEST(moduleSyntaxErrors)
{
    js::Context ctx;
    for (const char* bad : {"import { a } from 'x'; import { a } from 'y';", "import a from;", "export { a as };",
                            "function f() { import x from 'y'; }",
                            // What a script in a function allows and a module does not.
                            "return; export {};", "new.target; export {};", "<!-- a comment\nexport {};",
                            "var f; function f() {} export {};", "function f() {} async function f() {} export {};",
                            "export { notDeclared };", "export { 'a' as b }; var a;", "var a; export { a as '\\uD800' };",
                            "import x from 'y' with { type: 'json', type: 'json' };",
                            // Only a namespace is deferred, and only a default binding takes a source.
                            "import defer x from 'y';", "import defer { x } from 'y';", "import source { x } from 'y';",
                            "new import.defer('y'); export {};"}) {
        bool threw = false;
        try {
            script::ModuleInfo info;
            ctx.compileModule(bad, "bad.js", info);
        } catch (const js::Error& e) {
            threw = e.code() == js::ErrorCode::SyntaxError;
        }
        CHECK(threw);
    }
}

TEST(modulesSoak)
{
    js::Context ctx;
    js::Value mod = ctx.eval("({ export(list) { this.n = list.length; }, meta: {} })");
    auto once = [&](int i) {
        script::ModuleInfo info;
        script::Assembly a = ctx.compileModule("import { x } from 'y'; export const v = x + " + std::to_string(i % 10) + ";",
                                               "soak.js", info);
        ctx.run(a).call({mod, ctx.eval("({ x: 1 })")});
    };
    for (int i = 0; i < 2000; ++i)
        once(i);
    ctx.collectGarbage();
    const auto mid = ctx.stats();
    for (int i = 0; i < 20000; ++i)
        once(i);
    ctx.collectGarbage();
    const auto end = ctx.stats();
    CHECK_EQ(end.liveObjects, mid.liveObjects);
}

TEST(jsxAutomaticRuntimeImportsWhatItCalls)
{
    // Elements, fragments, keys (apart, unless after a spread), member tags, entities, the JSX text whitespace rules,
    // children in braces, a spread child, lazily compiled functions with JSX, and JSX in a template.
    Modules m({
        {"react/jsx-runtime", "export const Fragment = 'F';"
                              "export const jsx = (t, p, k) => ({ f: 'jsx', t: typeof t === 'string' ? t : t.name || t, p, k });"
                              "export const jsxs = (t, p, k) => ({ f: 'jsxs', t: typeof t === 'string' ? t : t.name || t, p, k });"},
        {"main.jsx", "const UI = { Box: function Box() {} };\n"
                     "function later(x) { return <i key={x}>{x}</i>; }\n"
                     "const a = <div id=\"d\" hidden {...{ s: 1 }} key=\"after\">\n"
                     "    Hello,   &amp; &#x41;\n"
                     "    world  <UI.Box/>\n"
                     "  {/* empty */}{later(1)}<>x</>{...[1, 2]}</div>;\n"
                     "const b = <my-el key=\"k\" data-x='&lt;'/>;\n"
                     "export const out = JSON.stringify([a, b, `${<br/>}`.length]);"},
    });
    js::Value ns = m.load("main.jsx");
    CHECK_EQ(ns.get("out").toString(),
             std::string(R"([{"f":"jsxs","t":"div","p":{"id":"d","hidden":true,"s":1,"key":"after","children":)"
                         R"(["Hello,   & A world  ",{"f":"jsx","t":"Box","p":{}},{"f":"jsx","t":"i","p":{"children":1},"k":1},)"
                         R"({"f":"jsx","t":"F","p":{"children":"x"}},1,2]}},{"f":"jsx","t":"my-el","p":{"data-x":"<"},"k":"k"},15])"));
}

TEST(jsxDevelopmentForm)
{
    // @jsxDev: jsxDEV from jsx-dev-runtime with the key (or undefined), whether the children are static, no source,
    // and `this`; Fragment from the same module.
    Modules m({
        {"react/jsx-dev-runtime", "export const Fragment = 'F';"
                                  "export const jsxDEV = (t, p, k, s, src, self) => [t, p, k === undefined ? 'nokey' : k, s, src, typeof self];"},
        {"dev.jsx", "/* @jsxDev */\n"
                    "export const out = JSON.stringify([<a key=\"k\">x</a>, <><b/>{1}</>]);"},
    });
    CHECK_EQ(m.load("dev.jsx").get("out").toString(),
             std::string(R"([["a",{"children":"x"},"k",false,null,"undefined"],["F",{"children":[["b",{},"nokey",false,null,"undefined"],1]},"nokey",true,null,"undefined"]])"));
}

TEST(jsxClassicPragmasAndTsx)
{
    Modules m({
        {"classic.jsx", "/** @jsx h */ /** @jsxFrag Frag */\n"
                        "const Frag = 'frag';\n"
                        "function h(t, p, ...c) { return [t, p, c]; }\n"
                        "export const out = JSON.stringify(<a href='x' key='k'>one<>two</><b/></a>);"},
        {"generic.tsx", "/** @jsxRuntime classic */\n"
                        "const React = { createElement: (t: unknown, p: unknown, ...c: unknown[]) => [t, p, c] };\n"
                        "const id = <T,>(x: T): T => x;\n"
                        "interface P { n: number }\n"
                        "const Show = ({ n }: P) => <b>{id<number>(n)}</b>;\n"
                        "export const out = JSON.stringify(Show({ n: 3 }));"},
    });
    CHECK_EQ(m.load("classic.jsx").get("out").toString(),
             std::string(R"(["a",{"href":"x","key":"k"},["one",["frag",null,["two"]],["b",null,[]]]])"));
    CHECK_EQ(m.load("generic.tsx").get("out").toString(), std::string(R"(["b",null,[3]])"));
}

TEST(jsxErrors)
{
    Modules m({
        {"ns.jsx", "export const x = <svg:rect/>;"},
        {"close.jsx", "export const x = <a><b></a></b>;"},
        {"brace.jsx", "export const x = <a>}</a>;"},
        {"plain.js", "export const x = <a/>;"},
    });
    for (const char* name : {"ns.jsx", "close.jsx", "brace.jsx", "plain.js"}) {
        bool threw = false;
        try {
            m.load(name);
        } catch (const script::Error&) {
            threw = true;
        }
        CHECK(threw);
    }
}

TEST(scriptNamesInAnEsModuleComeFromTheModuleObject)
{
    // An ES module may name `require` (and the other script parameters), as in Bun: it reads %module's. A module that
    // declares the name itself keeps its own; one that awaits at the top level still works; one that names none is
    // compiled as before.
    Modules m({
        {"lib.js", "export const x = 1;"},
        {"uses.js", "import { x } from 'lib.js'; export const out = [x, require('fs'), typeof exports, `${require('t')}`].join();"},
        {"own.js", "import { x } from 'lib.js'; const require = (s) => 'own:' + s; export function f() { return require('y'); }"
                   "export const out = [x, require('a'), f()].join();"},
        {"awaits.js", "import { x } from 'lib.js'; await null; export const out = x + ':' + require('after-await');"},
    });
    CHECK_EQ(m.load("uses.js").get("out").toString(), std::string("1,required:fs,undefined,required:t"));
    CHECK_EQ(m.load("own.js").get("out").toString(), std::string("1,own:a,own:y"));
    CHECK_EQ(m.load("awaits.js").get("out").toString(), std::string("1:required:after-await"));
}

TEST(largeTypeScriptModuleCompilesItsFunctionsLater)
{
    // Past 64 KiB a function is compiled when first called, from its text: as TypeScript again, its types erased.
    std::string big = "// " + std::string(70 * 1024, 'x') + "\n";
    big += "export function typed(a: number, b: string = 'b'): string { const list: Array<number> = [a, a * 2];"
           " return list.map((n: number): string => `${n}${b}`).join(',') + ('padding to pass 128 bytes' as string); }";
    Modules m({{"big.ts", big}, {"main.js", "import { typed } from 'big.ts'; export const out = typed(2);"}});
    CHECK_EQ(m.load("main.js").get("out").toString(), std::string("2b,4bpadding to pass 128 bytes"));
}

TEST(syntaxThatThePrinterMustKeep)
{
    // Each line is a case where printing without care changes the meaning; the test runs again printed and minified.
    Modules m({
        {"lib.ts", R"(
            export enum Color { Red, Green = 5, Blue }
            export const enum Flag { A = 1, B = 2 }
            export namespace Geo { export const pi = 3; export function twice(x: number) { return x * 2; } }
            export class Point { constructor(public x: number, private y: number = 2) {} get sum(): number { return this.x + this.y; } }
            export abstract class Shape<T> { abstract area(): number; name(): string { return 'shape'; } }
            export default function (a: number, b?: number): number { return a + (b ?? 10); }
        )"},
        {"main.js", R"(
            import add, { Color, Flag, Geo, Point, Shape } from 'lib.ts';
            const out = [];
            out.push(Color.Green, Color[6], Flag.B, Geo.twice(Geo.pi), new Point(1).sum, add(1), add.name);
            out.push((-2) ** 2, 2 ** -1, (a => ({ a }))(4).a, typeof (() => {}), void 0 === undefined);
            out.push((1, 2), [1, , 3].length, [, ].length, -(-1), +(+'3'), - -1, 1 - -1, 2 + +'2');
            let s = ''; for (let i = ('x' in { x: 1 }) ? 0 : 5; i < 2; i++) s += i; out.push(s);
            out.push((null ?? 1) || 2, null ?? (0 || 3), (1 && null) ?? 'n');
            const o = { f() { return this; } }; out.push((0, o.f)() === undefined, o.f() === o);
            out.push(new (function () { return function () { this.v = 9; }; }())().v);
            class A { #p = 7; static s = 'st'; get p() { return this.#p; } has(o) { return #p in o; } static { A.t = A.s + '!'; } }
            out.push(new A().p, new A().has(new A()), A.t);
            const tag = (strs, ...v) => strs.raw.join('|') + v.join();
            out.push(tag`a\n${1}b${2}`, `x\`y${'$'}{z}`, String.raw`\d+`);
            out.push(/[/]\//g.source, /a/.flags + /b/gi.flags, 10n ** 3n, 0.5 + .25, 1e21, 1.5e-7, 0x10, (5).toString(2));
            out.push(`multi
line`.length, "q\"uo'te", ' '.length, '\ud800'.length, 'é'.length, '😀'.length);
            out.push(((a = 1, { b } = { b: 2 }, ...r) => a + b + r.length)(undefined, undefined, 3, 4));
            const { x = 5, ...rest } = { y: 1, z: 2 }; out.push(x, Object.keys(rest).join(''));
            label: for (const k of [1, 2]) { for (;;) { if (k) continue label; } }
            async function* gen() { yield* [1, 2]; yield await 3; }
            if (true) if (false) out.push('no'); else out.push('inner-else');
            let n = 0; do n++; while (n < 3); out.push(n);
            switch (n) { case 3: { let k = 'three'; out.push(k); } default: out.push('d'); }
            try { throw 1; } catch { out.push('caught'); } finally { out.push('fin'); }
            out.push(typeof Shape, Object.getPrototypeOf(Point) === Function.prototype);
            const gotten = []; for await (const v of gen()) gotten.push(v); out.push(gotten.join(''));
            out.push(JSON.stringify({ '#': 1, 'a-b': 2, 3: 4, if: 5 }), Object.keys({ '\u2028': 1, é: 2 }).join('').length);
            export const result = out.join(',');
        )"},
    });
    CHECK_EQ(m.load("main.js").get("result").toString(),
             std::string("5,Blue,2,6,3,11,default,4,0.5,4,function,true,2,3,1,1,3,1,2,4,01,1,3,n,true,true,9,7,true,st!,"
                         "a\\n|b|1,2,x`y${z},\\d+,[/]\\/,gi,1000,0.75,1e+21,1.5e-7,16,101,10,q\"uo'te,1,1,1,2,5,5,yz,"
                         "inner-else,3,three,d,caught,fin,function,true,123,{\"3\":4,\"#\":1,\"a-b\":2,\"if\":5},2"));
}

TEST(definesReplaceGlobalReads)
{
    // A define replaces a read of a global name or a chain on one; not a local, not an assignment's target.
    script::TranspileOptions o;
    o.defines = {{"process.env.NODE_ENV", "\"production\""}, {"DEBUG", "false"}, {"BUILD.stamp", "1 + 1"}};
    const std::string src = "const a = process.env.NODE_ENV; let b = DEBUG && 1; const c = BUILD.stamp * 2;"
                            "function f(process) { return process.env.NODE_ENV; }"
                            "process.env.NODE_ENV = 'x'; const d = process.env.OTHER; export { a, b, c, d, f };";
    const std::string out = script::transpile(src, "d.js", o).code;
    CHECK(out.find("const a = \"production\";") != std::string::npos);
    CHECK(out.find("let b = false && 1;") != std::string::npos);
    CHECK(out.find("const c = (1 + 1) * 2;") != std::string::npos);
    CHECK(out.find("return process.env.NODE_ENV;") != std::string::npos);
    CHECK(out.find("process.env.NODE_ENV = \"x\";") != std::string::npos);
    CHECK(out.find("const d = process.env.OTHER;") != std::string::npos);
    // A module that declares the name itself keeps its reads.
    const std::string own = script::transpile("const DEBUG = true; export const x = DEBUG;", "o.js", o).code;
    CHECK(own.find("const x = DEBUG;") != std::string::npos);
}

TEST(aModuleCompilesWithReplacements)
{
    // The compiler reads the replaced names; what is a local, and the lines, stay.
    script::SourceReplacements what;
    what.defines = {{"XX", "5"}, {"process.env.MODE", "\"on\""}, {"LIST", "[1, 2]"}};
    what.drop = {"trace", "log.debug"};
    const auto run = [&](const std::string& body) {
        js::Context ctx;
        script::ModuleInfo info;
        info.replace = &what;
        ctx.global().set("compiled", ctx.run(ctx.compileModule(body, "r.js", info, {"module"}, script::Language::JavaScript)));
        return ctx.eval("var out = { exports: 0 }; compiled(out); String(out.exports)").toString();
    };
    CHECK_EQ(run("module.exports = XX + LIST.length;"), std::string("7"));
    CHECK_EQ(run("module.exports = [process.env.MODE, typeof XX, { XX }.XX];"), std::string("on,number,5"));
    CHECK_EQ(run("function f(XX) { return () => XX; } module.exports = f(9)() + (() => XX)();"), std::string("14"));
    CHECK_EQ(run("var n = 0; const log = 1; trace(n++); trace.deep.er(n++); module.exports = n + ',' + trace(1);"), std::string("0,undefined"));
    CHECK_EQ(run("var hit = 0; { let trace = () => hit++; trace(); } module.exports = hit;"), std::string("1"));
    CHECK_EQ(run("\n\nfunction late() { return XX; }\nmodule.exports = late() + ',' + new Error('x').stack.includes('r.js:4');"), std::string("5,true"));
}

TEST(jsxIsReadWhenTheHostAsks)
{
    js::Context ctx;
    script::ModuleInfo info;
    info.jsx = true;
    const std::string src = "/* @jsx h */ const h = (t, p, ...c) => t + c.join(); module.exports = <b>x</b>;";
    ctx.global().set("compiled", ctx.run(ctx.compileModule(src, "j.js", info, {"module"}, script::Language::JavaScript)));
    CHECK_EQ(ctx.eval("var out = {}; compiled(out); out.exports").toString(), std::string("bx"));
}

TEST(thePrinterKeepsDecoratorsAndAccessorFields)
{
    const std::string src = "const d = (v) => v; @d export class C { @d.x() m() {} @d static accessor #a = 1; accessor b; }";
    const std::string out = script::transpile(src, "c.js", script::TranspileOptions()).code;
    CHECK(out.find("@(d) class C {") != std::string::npos);
    CHECK(out.find("@(d.x()) m() {}") != std::string::npos);
    CHECK(out.find("@(d) static accessor #a = 1;") != std::string::npos);
    CHECK(out.find("accessor b;") != std::string::npos);
}

TEST(anIndentMovesThePrintersLinesNotThoseInLiterals)
{
    // `indent` starts each line the printer breaks two spaces further in; a line break inside a template literal is
    // part of its value and stays as it is.
    script::TranspileOptions o;
    o.indent = 1;
    const std::string src = "function f() {\n  return String.raw`a\nb` + `c\nd`;\n}\nexport { f };";
    const std::string out = script::transpile(src, "i.js", o).code;
    // (A cooked template's line break is printed as an escape; a raw one cannot be.)
    CHECK(out.find("function f() {\n    return String.raw`a\nb` + `c\\nd`;\n  }") != std::string::npos);
    const std::string flat = script::transpile(src, "i.js", script::TranspileOptions()).code;
    CHECK(flat.find("function f() {\n  return String.raw`a\nb` + `c\\nd`;\n}") != std::string::npos);
}

TEST(thePrinterSaysWhatTheCodeReadsOfEachImport)
{
    script::TranspileOptions o;
    o.form = script::TranspileOptions::Form::Function;
    const auto uses = [&](const std::string& source) {
        const script::TranspileResult r = script::transpile(source, "m.js", o);
        std::string out;
        for (const script::TranspileResult::ImportUse& use : r.importUses) {
            out += use.whole ? "[whole" : "[";
            for (const std::string& n : use.names)
                out += " " + n;
            out += "]";
        }
        return out;
    };
    // Property reads of a namespace, once each; a binding that is never read; a read of the value.
    CHECK_EQ(uses("import * as ns from 'a'; import { x, y } from 'b'; ns.one(ns.two, ns.one); y();"), std::string("[ one two][][whole]"));
    // The namespace itself: passed on, a computed read, a short property, a default export.
    CHECK_EQ(uses("import * as ns from 'a'; f(ns);"), std::string("[whole]"));
    CHECK_EQ(uses("import * as ns from 'a'; ns[k];"), std::string("[whole]"));
    CHECK_EQ(uses("import * as ns from 'a'; export const o = { ns };"), std::string("[whole]"));
    CHECK_EQ(uses("import * as ns from 'a'; export default ns;"), std::string("[whole]"));
    // A local of the same name hides the binding; eval may read anything.
    CHECK_EQ(uses("import * as ns from 'a'; function f(ns) { return ns.inner; } ns.outer;"), std::string("[ outer]"));
    CHECK_EQ(uses("import * as ns from 'a'; import { x } from 'b'; eval('ns');"), std::string("[whole][whole]"));
    // A source without imports has none.
    CHECK_EQ(uses("exports.a = 1;"), std::string());
}

TEST(thePrinterGivesAnEsModuleInParts)
{
    using Part = script::TranspileResult::Part;
    script::TranspileOptions o;
    o.form = script::TranspileOptions::Form::Function;
    const auto kinds = [](const script::TranspileResult& r) {
        std::string out, joined;
        for (const Part& p : r.parts) {
            out += "FEDX"[int(p.kind)];
            joined += r.code.substr(p.begin, p.end - p.begin);
        }
        CHECK_EQ(joined, r.parts.empty() ? std::string() : r.code);
        return out;
    };
    for (const bool minify : {false, true}) {
        o.minify = minify;
        const script::TranspileResult r = script::transpile(
            "import * as ns from 'a'; import { x } from 'b';\n"
            "const used = 1; const unused = { a: [1, 'two'], m() {} };\n"
            "function f() { return used + x; }\n"
            "class C extends Error { static n = 1; }\n"
            "class D { static { g(0); } }\n"
            "const made = /* @__PURE__ */ g(1), cond = typeof Object.create === 'function' ? null : void 0;\n"
            "const eff = g(2);\n"
            "console.log(f());\n"
            "export { f, used as u }; export default ns;\n",
            "m.js", o);
        // The head with the start of the exports' list, its three entries, its end, nine statements, the end.
        CHECK_EQ(kinds(r), std::string("FXXXFDDDDEDEEDF"));
        if (r.parts.size() != 15)
            continue;
        // `f` reads `used` and the import `x`; its export's entry reads `f`.
        const Part& f = r.parts[7];
        CHECK(f.declares == 1 && f.reads == 1);
        CHECK(r.partNames[f.names + 1] == r.partNames[r.parts[5].names]);
        CHECK_EQ(f.imports.size(), std::size_t(1));
        CHECK(f.imports[0].import == 1 && f.imports[0].whole);
        CHECK(r.parts[1].declares == 0 && r.parts[1].reads == 1 && r.partNames[r.parts[1].names] == r.partNames[f.names]);
        CHECK_EQ(r.info.exports[r.parts[1].exported].name, std::string("f"));
        // `export default ns` is another name for the import: its read of it is not counted.
        CHECK_EQ(r.parts[13].alias, 0);
        CHECK(r.parts[13].imports.empty());
        CHECK(r.importUses[0].whole);
    }
    o.minify = false;
    // Not in parts: what `eval` reads is not known; a source without module syntax; a module that names a script parameter.
    CHECK_EQ(kinds(script::transpile("export const a = 1; const b = 2; eval('b');", "m.js", o)), std::string());
    CHECK_EQ(kinds(script::transpile("exports.a = 1;", "m.js", o)), std::string());
    o.scriptParams = {"exports", "require"};
    CHECK_EQ(kinds(script::transpile("export const a = require('x');", "m.js", o)), std::string());
}

TEST(aScriptThatDeclaresItsParameterIsPrintedWithAnotherOne)
{
    script::TranspileOptions o;
    o.form = script::TranspileOptions::Form::Function;
    o.scriptParams = {"exports", "require", "module"};
    for (const bool minify : {false, true}) {
        o.minify = minify;
        const auto run = [&](const std::string& source) {
            js::Context ctx;
            return ctx.eval("var e = {}; (" + script::transpile(source, "m.js", o).code + ")(e, 1, 2, 4); String(e.a)", "run.js").toString();
        };
        CHECK_EQ(run("const module = 3; exports.a = module + require;"), std::string("4"));
        CHECK_EQ(run("let { x: module, ...require } = { x: 5, y: 6 }; exports.a = module + require.y;"), std::string("11"));
        CHECK_EQ(run("class module {} exports.a = typeof module;"), std::string("function"));
        CHECK_EQ(run("{ const module = 3; } var require; function f() { const exports = 1; } exports.a = module + require;"), std::string("3"));
    }
}

TEST(aSourceGivenAwayPrintsTheSame)
{
    // The source is freed once it is parsed: the printed names and literals are the tree's own.
    const std::string source = "import { a } from 'x'; export const longNameOfTheExport = `template ${a} text` + 'a string literal';";
    script::TranspileOptions o;
    o.form = script::TranspileOptions::Form::Function;
    CHECK_EQ(script::transpileOwned(source, "m.js", o).code, script::transpile(source, "m.js", o).code);
}

#if !defined(__SANITIZE_ADDRESS__)  // (there every buffer comes from the system)
TEST(aTreesTextsComeFromARegionThatStartsAgain)
{
    using script::internal::String;
    namespace cache = script::internal::payload_cache;
    cache::treeArena(true);
    auto* first = new String(u"a name of a tree, longer than what a string holds inside");
    const void* at = first->data();
    {
        // What the thread frees meanwhile, it takes again.
        const void* dropped = String(u"a text that the parser makes and drops").data();
        CHECK(String(u"another text of the same size ........").data() == dropped);
    }
    cache::treeArena(false);
    // A text made now is from the pool as always.
    const String other(u"a text of the same length, when no tree is being made...");
    CHECK(other.data() != at);
    // The tree goes (on any thread, at any time): nothing is left in the region, and the next tree starts it again.
    delete first;
    cache::treeArena(true);
    const auto* second = new String(u"a name of the next tree, as long as the first one was...");
    CHECK(second->data() == at);
    cache::treeArena(false);
    delete second;
}
#endif

// Parsed by another thread and with no context, then compiled in one: the same module, and its functions are compiled later.
TEST(aModuleIsParsedAheadByAnotherThread)
{
    const std::vector<std::string> params = {"exports", "require", "module"};
    std::string many = "const a = require('./a'), { b } = require(\"b\"); if (a) require('../c'); function f() { return require('./later'); }\n";
    for (int i = 0; i < 300; ++i)
        many += "exports.f" + std::to_string(i) + " = function (x) { const name" + std::to_string(i) + " = 'text " + std::to_string(i) + "'; return name" +
                std::to_string(i) + " + x + a; };\n";
    std::vector<script::ParsedModule> modules;
    std::thread([&] {
        modules.emplace_back(many, "many.js", params);
        modules.emplace_back("import d, { x } from './d.js'; export * from 'e'; export const y = x + d;", "esm.js", params);
        modules.emplace_back("let let = 1 +;", "bad.js", params);
        modules.emplace_back("export function never() { return `not ${'taken'}`; }", "unused.js", params);
    }).join();
    CHECK_EQ(modules[0].needs().size(), std::size_t(3));
    CHECK_EQ(modules[0].needs()[2], std::string("../c"));
    CHECK_EQ(modules[1].needs().size(), std::size_t(2));
    CHECK(bool(modules[0]) && bool(modules[1]) && !modules[2]);
    CHECK_EQ(modules[0].source(), std::string_view(many));

    js::Context ctx;
    script::ModuleInfo info;
    js::Value run = ctx.run(ctx.compileModule(std::move(modules[0]), info));
    CHECK(!info.isModule);
    CHECK(!modules[0]);
    js::Value exports = ctx.object();
    run.call({exports, ctx.eval("(name) => name === './a' ? 7 : {}"), ctx.object()});
    CHECK_EQ(exports.get("f12").call({js::Value(1)}).toString(), std::string("text 1217"));
    CHECK_EQ(exports.get("f299").call({js::Value(1)}).toString(), std::string("text 29917"));
    ctx.compileModule(std::move(modules[1]), info);
    CHECK(info.isModule);
    CHECK_EQ(info.requests.size(), std::size_t(2));
    CHECK_EQ(info.exports.size(), std::size_t(1));
}

// The functions of a source this large are read by helper threads too (skim_ahead.hpp): what each of them does stays the same.
TEST(aLargeModuleIsReadFromItsEndTooByOtherThreads)
{
    std::string source = "'use strict'; const kind = 'module'; var made = 0;\nexports.all = {};\n";
    for (int i = 0; source.size() < 1200000; ++i) {
        const std::string n = std::to_string(i);
        source += "function plain" + n + "(a, b = 2, ...rest) {\n  // } not the end {\n  const re = /[/}]\\/function x() {/, t = `}${a + `${b}`}{`;\n"
                  "  function inner(x) {\n    return x + " + n + ";\n  }\n  made++;\n  return inner(a) + b + rest.length + (re.test('/function x() {') ? 1 : 0);\n}\n";
        source += "exports.all.plain" + n + " = plain" + n + ";\n";
        source += "exports.all.object" + n + " = {\n  method(a) {\n    return super.toString === undefined ? 0 : this.own + a;\n  },\n"
                  "  own: " + n + ",\n  value: function named" + n + "() { return typeof named" + n + "; },\n  async later() { return await 1; },\n"
                  "  *each() { yield " + n + "; },\n  get two() { return 2; }\n};\n";
        source += "/*\nfunction plain" + n + "() { return 'of a comment'; }\n*/\nexports.all.text" + n + " = `\nfunction plain" + n + "() { return 'of a text'; }\n`;\n";
        source += "exports.all.Class" + n + " = class {\n  #x = " + n + ";\n  read() {\n    return this.#x + kind.length;\n  }\n"
                  "  nested() {\n    return [1, 2].map((v) => v + this.#x);\n  }\n};\n";
        if (i % 50 == 0)
            source += "exports.all.where" + n + " = function () { return new Error('here').stack; };\n";
    }
    source += "exports.last = i => plain7(i);\n";
    std::string whole;
    for (int round = 0; round < 4; ++round) {
        js::Context ctx;
        script::ModuleInfo info;
        js::Value run;
        if (round % 2) {
            script::ParsedModule module(source, "large.js", {"exports"});
            CHECK(bool(module));
            run = ctx.run(ctx.compileModule(std::move(module), info));
        } else {
            run = ctx.run(ctx.compileModule(source, "large.js", info, {"exports"}));
        }
        js::Value exports = ctx.object();
        run.call({exports, ctx.object()});
        ctx.global().set("m", exports);
        const std::string got = ctx.eval(R"((() => {
            const out = [];
            for (const [name, v] of Object.entries(m.all)) {
                if (name.startsWith('plain')) out.push(v(1), v(1, 5, 6, 7), v.length, v.name, String(v).length);
                else if (name.startsWith('object')) out.push(v.method(3), v.value(), [...v.each()][0], v.two, v.method.name, String(v.value));
                else if (name.startsWith('Class')) out.push(new v().read(), new v().nested().join());
                else if (name.startsWith('where')) out.push(v().split('\n').filter((l) => l.includes('large.js')).slice(0, 1).join());
                else out.push(v);
            }
            return out.join() + m.last(1);
        })())").toString();
        CHECK(got.find("of a comment") == std::string::npos);
        CHECK(got.find("large.js:") != std::string::npos);
        if (round == 0)
            whole = got;
        CHECK(got == whole);
    }
    // An error near the end of the source is the program's error, as if one thread had read it.
    js::Context ctx;
    script::ModuleInfo info;
    try {
        ctx.compileModule(source + "function wrong() {\n  return 1 + ;\n}\n", "large.js", info, {"exports"});
        CHECK(false);
    } catch (const script::Error& e) {
        CHECK(std::string(e.what()).find("unexpected ';'") != std::string::npos);
    }
}

// A source nested too deeply is an error on any thread, not the end of the process.
TEST(aModuleNestedTooDeeplyIsAnErrorOnAnyThread)
{
    for (const auto& [open, close] : {std::pair<std::string, std::string>{"[", "]"}, {"(", ")"}, {"function f() {", "}"}, {"x = {a: ", "}"}, {"{", "}"}, {"() => ", "1"}, {"-", "1"}}) {
        std::string source;
        for (int i = 0; i < 200000; ++i)
            source += open;
        for (int i = 0; i < (close == "1" ? 1 : 200000); ++i)
            source += close;
        std::thread([&] {
            script::ParsedModule module(source, "deep.js", {});
            CHECK(!module);
        }).join();
    }
}

TEST(everyTestAgainThroughThePrinter)
{
    for (int mode : {1, 2}) {
        g_printed = mode;
        for (const tst::TestCase& test : tst::registry()) {
            if (std::string(test.name) == "everyTestAgainThroughThePrinter")
                continue;
            const int before = tst::failures();
            try {
                test.run();
            } catch (const std::exception& e) {
                tst::report(test.name, 0, std::string("threw: ") + e.what());
            }
            if (tst::failures() != before)
                std::fprintf(stderr, "  (printed%s: %s)\n", mode == 2 ? ", minified" : "", test.name);
        }
    }
    g_printed = 0;
}
