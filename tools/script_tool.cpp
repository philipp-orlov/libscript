// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// libscript -- run, check, compile and inspect a program in any language the
// build contains. The language comes from the file's extension or `--lang`.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#if defined(__GLIBC__)
#include <malloc.h>
#endif

#include "base/status.hpp"
#include "script/script.hpp"
#include "script/transpile.hpp"
#if SCRIPT_TYPECHECK
#include "script/typecheck.hpp"
#endif
#include "sys/file.hpp"
#include "sys/vm.hpp"
#if SCRIPT_ENGINE_TYPED
#include "script/internal/typed/bytecode.hpp"
#include "script/internal/typed/metadata.hpp"
#endif

namespace {

void usage()
{
    std::printf("libscript %s -- one engine, several languages (%s)\n\n", script::version(),
                [] {
                    std::string names;
                    for (script::Language l : script::supportedLanguages())
                        names += (names.empty() ? "" : ", ") + std::string(script::toString(l));
                    return names;
                }()
                    .c_str());
    std::puts("usage: libscript [options] <file> [args...]");
    std::puts("       libscript [options] -e <source>");
    std::puts("       libscript --lang <l>            a REPL for a dynamic language (Ctrl-D to leave)");
#if SCRIPT_TYPECHECK
    std::puts("       libscript typecheck [options] [files]   type check a TypeScript project (--help for its options)");
#endif
    std::puts("");
    std::puts("  --lang <cs|ts|js|py|c|cpp|lua>  the language, when the file name does not say");
    std::puts("  -e <source>        run the source given on the command line");
    std::puts("  --check            compile and report diagnostics, run nothing");
    std::puts("  -c <out.sxa>       compile a C#, C or C++ program to an assembly image");
    std::puts("  -r <in.sxa>        run a previously written image");
    std::puts("  --dump             disassemble every method of a C# assembly");
    std::puts("  --stats            print heap statistics when the program ends");
    std::puts("  --strict           TypeScript: strictNullChecks and noImplicitAny");
    std::puts("  --no-check         TypeScript: skip type checking");
    std::puts("  --no-eval          JavaScript: eval and new Function are errors, as in an embedding by default");
    std::puts("  --module           JavaScript, TypeScript: the file is an ES module (the default for .mjs and .mts)");
    std::puts("  --test262          JavaScript: the global $262 that test262 asks of its host");
    std::puts("  --no-block         JavaScript: Atomics.wait is a TypeError, as in an agent that cannot block");
    std::puts("  --htmldda          JavaScript: with --test262, $262.IsHTMLDDA (the context then interprets everything)");
    std::puts("  --load <file>      JavaScript: run this script first, in the global scope (may repeat)");
    std::puts("  --transpile        JavaScript, TypeScript: print the source as plain JavaScript (--transpile-min: minified)");
    std::puts("  --interpret        C#: no native code at all");
    std::puts("  --jit              C#: compile a method to native code once it gets hot (the default)");
    std::puts("  --native           C#: compile every method it can up front");
    std::puts("  --dump-native      with --jit or --native: print the machine code of what gets compiled");
    std::puts("  --stack <n>        maximum call depth (default 512)");
    std::puts("  --memory <mb>      heap ceiling in megabytes");
    std::puts("  --version          print the library version");
}

std::string readFile(const std::string& path)
{
    try {
        return sys::readWholeFile(path);
    } catch (const base::Error&) {
        std::fprintf(stderr, "libscript: cannot open '%s'\n", path.c_str());
        std::exit(2);
    }
}

void report(const script::CompileError& error)
{
    for (const script::Diagnostic& diagnostic : error.diagnostics())
        std::fprintf(stderr, "%s\n", diagnostic.toString().c_str());
}

void report(const script::Exception& error)
{
    std::fprintf(stderr, "Unhandled exception: %s\n", error.what());
    if (!error.stack().empty())
        std::fputs(error.stack().c_str(), stderr);
}

void printStats(script::Context& ctx)
{
    const script::Context::Stats s = ctx.stats();
    std::fprintf(stderr,
                 "heap %llu bytes, %llu objects, %llu strings, %llu gc runs, %llu pooled, "
                 "backend %s, %llu methods native (%llu bytes), %llu jobs pending\n",
                 (unsigned long long)s.heapBytes, (unsigned long long)s.liveObjects,
                 (unsigned long long)s.liveStrings, (unsigned long long)s.gcRuns,
                 (unsigned long long)s.reservedBytes, ctx.jitBackend(),
                 (unsigned long long)s.methodsCompiled, (unsigned long long)s.nativeCodeBytes,
                 (unsigned long long)s.pendingJobs);
}

void printResult(const script::Value& result)
{
    if (!result.isNullish())
        std::printf("%s\n", result.inspect().c_str());
}

int repl(script::Context& ctx, script::Language language)
{
    std::printf("libscript %s (%s) -- Ctrl-D to exit\n", script::version(),
                script::toString(language));
    std::string line;
    while (std::fputs("> ", stdout), std::fflush(stdout), std::getline(std::cin, line)) {
        if (line.empty())
            continue;
        try {
            printResult(ctx.eval(line, "<repl>", language));
            ctx.runJobs();
        } catch (const script::CompileError& e) {
            report(e);
        } catch (const script::Exception& e) {
            report(e);
        } catch (const script::Error& e) {
            std::fprintf(stderr, "%s\n", e.what());
        }
    }
    std::printf("\n");
    return 0;
}

}  // namespace

/// `setTimeout`'s queue: run once the program and its promise jobs are done, earliest first, each followed by the jobs it
/// makes, as an event loop would.
struct Timer
{
    double due;
    std::uint64_t id;
    script::Value fn;
    std::vector<script::Value> args;
};
thread_local std::vector<Timer> gTimers;
std::uint64_t gNextTimer = 1;

/// What the agents of `$262.agent` share: each agent is a context on a thread of its own.
struct Agents
{
    std::mutex mutex;
    std::condition_variable changed;
    bool started = false;              ///< an agent was started: timers keep real time, and the process ends without them
    int ready = 0;                     ///< agents whose context is made
    int alive = 0;                     ///< agents whose thread runs
    std::deque<std::string> reports;   ///< what agents reported and the main agent did not read yet
    std::uint64_t broadcasts = 0;      ///< how many broadcasts were made
    std::shared_ptr<void> memory;      ///< the bytes of the last one
    int awaited = 0;                   ///< agents that have not received the last one yet
};
Agents gAgents;
thread_local std::uint64_t gBroadcastsSeen = 0;  ///< of an agent: the last broadcast it received, or that was not for it

double nowMs()
{
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

void runTimers(script::Context& ctx)
{
    for (;;) {
        // Atomics.waitAsync: the promises of the waits that ended, and how long until the next one runs out of time.
        const double nextWait = ctx.settleAsyncWaits();
        if (ctx.runJobs() > 0)
            continue;
        if (gTimers.empty()) {
            // (A wait without a timeout ends only when an agent notifies it.)
            if (nextWait < 0 || (std::isinf(nextWait) && !gAgents.started))
                break;
            ctx.settleAsyncWaits(nextWait);
            continue;
        }
        std::size_t next = 0;
        for (std::size_t i = 1; i < gTimers.size(); ++i) {
            if (gTimers[i].due < gTimers[next].due || (gTimers[i].due == gTimers[next].due && gTimers[i].id < gTimers[next].id))
                next = i;
        }
        // Timers keep no real time (the earliest runs at once), but with a wait or an agent that may end before it.
        const double early = gTimers[next].due - nowMs();
        if (early > 0 && (nextWait >= 0 || gAgents.started)) {
            if (nextWait >= 0)
                ctx.settleAsyncWaits(std::min(early, nextWait));
            else
                std::this_thread::sleep_for(std::chrono::duration<double, std::milli>(early));
            continue;
        }
        Timer timer = std::move(gTimers[next]);
        gTimers.erase(gTimers.begin() + std::ptrdiff_t(next));
        timer.fn.call(timer.args);
        ctx.runJobs();
    }
}

/// What a JavaScript shell such as JavaScriptCore's `jsc` has, which programs made for shells look for: `read(path)`, a
/// file's text, or with "binary" its bytes as a string of char codes 0 to 255; `load(path)` and `loadString(source)`,
/// each run as a script of its own in the global scope; `print`, `printErr`, `preciseTime()` in seconds, and `gc()`.
void installShell(script::Context& ctx, script::Language language)
{
    const auto fileText = [](script::CallInfo& ci, const std::string& path) {
        std::ifstream in(path, std::ios::binary);
        if (!in)
            ci.fail(script::ErrorCode::TypeError, "cannot read " + path);
        return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    };
    ctx.global().set("read", ctx.function("read", [fileText](script::CallInfo& ci) -> script::Value {
        const std::string text = fileText(ci, ci.arg(0).toString());
        if (ci.size() > 1 && ci.arg(1).toString() == "binary") {
            // Each byte a character of its own: Latin-1, spelled in UTF-8.
            std::string latin1;
            latin1.reserve(text.size() * 2);
            for (const char c : text) {
                const auto b = static_cast<unsigned char>(c);
                if (b < 0x80) {
                    latin1 += char(b);
                } else {
                    latin1 += char(0xC0 | (b >> 6));
                    latin1 += char(0x80 | (b & 0x3F));
                }
            }
            return ci.context().str(latin1);
        }
        return ci.context().str(text);
    }, 1));
    ctx.global().set("readFile", ctx.function("readFile", [fileText](script::CallInfo& ci) -> script::Value {
        return ci.context().str(fileText(ci, ci.arg(0).toString()));
    }, 1));
    if (language != script::Language::JavaScript)
        return;
    ctx.global().set("load", ctx.function("load", [fileText](script::CallInfo& ci) -> script::Value {
        const std::string path = ci.arg(0).toString();
        return ci.context().eval(fileText(ci, path), path, script::Language::JavaScript);
    }, 1));
    ctx.global().set("loadString", ctx.function("loadString", [](script::CallInfo& ci) -> script::Value {
        return ci.context().eval(ci.arg(0).toString(), "<loadString>", script::Language::JavaScript);
    }, 1));
    // `createRealm(shim)`: a new realm with this shell in it. With `shim` (a script that makes `$262`, for test262):
    // the script runs in the new realm, and the answer is that realm's `$262`; else it is the realm's global object.
    ctx.global().set("createRealm", ctx.function("createRealm", [language](script::CallInfo& ci) -> script::Value {
        script::Context& c = ci.context();
        const script::Context::Realm realm = c.createRealm();
        if (!realm)
            ci.fail(script::ErrorCode::RangeError, "no room for one more realm");
        script::Context::RealmScope scope(c, realm);
        installShell(c, language);
        if (ci.size() == 0)
            return c.global();
        c.eval(ci.arg(0).toString(), "<realm>", script::Language::JavaScript);
        script::Value host = c.global().get("$262");
        host.set("shim", ci.arg(0));
        return host;
    }, 1));
    ctx.global().set("print", ctx.function("print", [](script::CallInfo& ci) -> script::Value {
        std::string line;
        for (std::size_t i = 0; i < ci.size(); ++i)
            line += (i ? " " : "") + ci.arg(i).toString();
        std::printf("%s\n", line.c_str());
        return script::Value();
    }, 0));
    ctx.global().set("printErr", ctx.function("printErr", [](script::CallInfo& ci) -> script::Value {
        std::string line;
        for (std::size_t i = 0; i < ci.size(); ++i)
            line += (i ? " " : "") + ci.arg(i).toString();
        std::fprintf(stderr, "%s\n", line.c_str());
        return script::Value();
    }, 0));
    ctx.global().set("preciseTime", ctx.function("preciseTime", [](script::CallInfo&) -> script::Value {
        const auto now = std::chrono::steady_clock::now().time_since_epoch();
        return script::Value(std::chrono::duration<double>(now).count());
    }, 0));
    ctx.global().set("setTimeout", ctx.function("setTimeout", [](script::CallInfo& ci) -> script::Value {
        if (!ci.arg(0).isFunction())
            ci.fail(script::ErrorCode::TypeError, "setTimeout: not a function");
        const double delay = ci.size() > 1 ? ci.arg(1).toDouble() : 0;
        std::vector<script::Value> rest(ci.args().begin() + std::min<std::size_t>(ci.size(), 2), ci.args().end());
        const std::uint64_t id = gNextTimer++;
        gTimers.push_back({nowMs() + (delay > 0 ? delay : 0), id, ci.arg(0), std::move(rest)});
        return script::Value(double(id));
    }, 2));
    ctx.global().set("clearTimeout", ctx.function("clearTimeout", [](script::CallInfo& ci) -> script::Value {
        const auto id = std::uint64_t(ci.arg(0).isNumber() ? ci.arg(0).toDouble() : 0);
        gTimers.erase(std::remove_if(gTimers.begin(), gTimers.end(), [id](const Timer& t) { return t.id == id; }), gTimers.end());
        return script::Value();
    }, 1));
    ctx.global().set("gc", ctx.function("gc", [](script::CallInfo& ci) -> script::Value {
        ci.context().collectGarbage();
        return script::Value();
    }, 0));
    // One line of memory figures on stderr, for a soak (tools/perf/soak.sh): the resident size and what `stats()` counts.
    ctx.global().set("memoryReport", ctx.function("memoryReport", [](script::CallInfo& ci) -> script::Value {
        unsigned long long pages = 0, resident = 0;
        if (std::FILE* f = std::fopen("/proc/self/statm", "r")) {
            if (std::fscanf(f, "%llu %llu", &pages, &resident) != 2)
                resident = 0;
            std::fclose(f);
        }
        const script::Context::Stats s = ci.context().stats();
        unsigned long long mallocUsed = 0, mallocFree = 0;
#if defined(__GLIBC__)
#if __GLIBC_PREREQ(2, 33)
        const struct mallinfo2 mi = mallinfo2();
        mallocUsed = mi.uordblks + mi.hblkhd;  // in use: from the arenas, and mapped blocks
        mallocFree = mi.fordblks;              // free inside the arenas, not given back
#endif
#endif
        std::fprintf(stderr,
                     "MEM %s rss %llu heap %llu objects %llu strings %llu reserved %llu code %llu malloc %llu mfree %llu "
                     "shapes %llu shapeids %llu retired %llu codeholes %llu codelost %llu coderetired %llu payload %llu "
                     "payloadidle %llu tables %llu\n",
                     ci.size() ? ci.arg(0).toString().c_str() : "-", resident * 4096ull, (unsigned long long)s.heapBytes,
                     (unsigned long long)s.liveObjects, (unsigned long long)s.liveStrings,
                     (unsigned long long)s.reservedBytes, (unsigned long long)s.nativeCodeBytes, mallocUsed, mallocFree,
                     (unsigned long long)s.shapesAlive, (unsigned long long)s.shapeIdsUsed, (unsigned long long)s.shapeIdsRetired,
                     (unsigned long long)s.codeHoleBytes, (unsigned long long)s.codeLostBytes,
                     (unsigned long long)s.codeRetiredBytes, (unsigned long long)s.payloadMappedBytes,
                     (unsigned long long)s.payloadRetainedBytes, (unsigned long long)s.tableBytes);
        return script::Value();
    }, 1));
}

/// The module loader of the command line, in JavaScript: the engine compiles a module to a function
/// (`Context::compileModule`) and leaves the rest to its host. `host` has `compile(path)`, `read(path)` and
/// `resolve(specifier, referrer)`. This links modules as the specification's source text module records are linked
/// (ResolveExport, the namespace objects) and evaluates them as its cyclic module records are, with top-level await.
/// Gives `[main(path), importFrom(referrer)]`.
const char* const kModuleLoader = R"JS((function (host) {
'use strict';
const apply = Reflect.apply, defineProperty = Object.defineProperty, create = Object.create;
// (The first Promise: a script may put another in the global object.)
const PromiseCtor = Promise, then = PromiseCtor.prototype.then, makeResolvers = PromiseCtor.withResolvers;
const withResolvers = () => apply(makeResolvers, PromiseCtor, []);
const promiseReject = PromiseCtor.reject;
const genNext = (function* () {})().next, asyncGenNext = (async function* () {})().next;
const registry = new Map();
const kNamespace = { namespace: true }, kAmbiguous = { ambiguous: true };
const kDeferred = { deferred: true }, kSource = { source: true };
let asyncOrder = 0;

// %AbstractModuleSource%: what the source of a module inherits from. No module of source text has a source.
class AbstractModuleSource {
    constructor() { throw new TypeError('AbstractModuleSource is not a constructor to call'); }
    get [Symbol.toStringTag]() { return undefined; }
}
let sourceModule = null;

// The module behind `import source x from specifier` and `import.source(specifier)`: its `source` is the value.
function sourceOf(specifier, referrer) {
    if (host.test262 && specifier === '<module source>') {
        // (test262's name for a module that has a source. The prototype of its prototype is %AbstractModuleSource%.prototype,
        // as the language says of every module source object.)
        if (!sourceModule) {
            sourceModule = { path: specifier, status: 'evaluated', getters: create(null), deps: [], asyncParents: [], hasError: false,
                             info: { requests: [], imports: [], exports: [], stars: [], isAsync: false },
                             source: create(create(AbstractModuleSource.prototype)) };
            sourceModule.cycleRoot = sourceModule;
        }
        return sourceModule;
    }
    const path = host.resolve(specifier, referrer);
    host.read(path);
    throw new SyntaxError(path + ': a module of source text has no source to import');
}
const phaseOf = (m, request) => m.info.requests[request].phase;

function fetch(path, type) {
    const key = type + ':' + path;
    let m = registry.get(key);
    if (m) return m;
    m = { path, status: 'unlinked', getters: create(null), deps: [], asyncParents: [], cycleRoot: null, hasError: false };
    if (type === 'json' || type === 'text' || type === 'bytes') {
        // A module with one export, `default`: the value of the JSON text, the text, or the bytes (which do not change).
        const value = type === 'json' ? JSON.parse(host.read(path)) : type === 'text' ? host.read(path)
                    : new Uint8Array(Uint8Array.from(host.readBytes(path), c => c.charCodeAt(0)).buffer.transferToImmutable());
        m.info = { requests: [], imports: [], exports: [{ name: 'default', request: -1 }], stars: [], isAsync: false };
        m.getters.default = () => value;
        m.fn = () => {};
    } else if (type === '') {
        m.info = host.compile(path);
        m.fn = m.info.fn;
    } else {
        throw new SyntaxError('import attribute type "' + type + '" is not supported');
    }
    registry.set(key, m);
    try {
        m.deps = m.info.requests.map(r => r.phase === 'source' ? sourceOf(r.specifier, path) : fetch(host.resolve(r.specifier, path), r.type));
    } catch (e) {
        registry.delete(key);
        throw e;
    }
    return m;
}

// ResolveExport: the module and the name of the binding behind an export, null when there is none, kAmbiguous when
// `export *` gives two.
function resolveExport(m, name, seen) {
    for (const s of seen) if (s.m === m && s.name === name) return null;
    seen.push({ m, name });
    for (const e of m.info.exports) {
        if (e.name !== name) continue;
        if (e.request < 0) return { m, name };
        const dep = m.deps[e.request];
        if (e.importName === '*') {
            const phase = phaseOf(m, e.request);
            return { m: dep, name: phase === 'source' ? kSource : phase === 'defer' ? kDeferred : kNamespace };
        }
        return resolveExport(dep, e.importName, seen);
    }
    if (name === 'default') return null;
    let star = null;
    for (const s of m.info.stars) {
        const r = resolveExport(m.deps[s], name, seen);
        if (r === kAmbiguous) return r;
        if (r === null) continue;
        if (star === null) star = r;
        else if (r.m !== star.m || r.name !== star.name) return kAmbiguous;
    }
    return star;
}

function read(binding) {
    if (binding.name === kNamespace) return namespaceOf(binding.m);
    if (binding.name === kDeferred) return deferredOf(binding.m);
    if (binding.name === kSource) return binding.m.source;
    const getter = binding.m.getters[binding.name];
    if (!getter) throw new ReferenceError("Cannot access '" + binding.name + "' before initialization");
    return getter();
}

function exportedNames(m, seen) {
    if (seen.has(m)) return [];
    seen.add(m);
    const out = m.info.exports.map(e => e.name);
    for (const s of m.info.stars)
        for (const n of exportedNames(m.deps[s], seen)) if (n !== 'default' && !out.includes(n)) out.push(n);
    return out;
}

// A module namespace exotic object: a proxy on an object that has the names, sorted, as data properties. `deferred`:
// the one of `import defer`, which has no `then` and evaluates the module when a name is asked for.
function namespaceOf(m, deferred) {
    if (deferred ? m.deferredNs : m.ns) return deferred ? m.deferredNs : m.ns;
    const bindings = create(null), target = create(null);
    for (const name of exportedNames(m, new Set()).sort()) {
        const r = resolveExport(m, name, []);
        if (r === null || r === kAmbiguous || (deferred && name === 'then')) continue;
        bindings[name] = r;
        defineProperty(target, name, { value: undefined, writable: true, enumerable: true, configurable: false });
    }
    defineProperty(target, Symbol.toStringTag, { value: deferred ? 'Deferred Module' : 'Module' });
    Object.preventExtensions(target);
    const own = (key) => typeof key === 'string' && key in bindings;
    // (Not for a symbol, and not for `then`, so that a promise can be resolved with the namespace.)
    const ask = (key) => { if (deferred && typeof key === 'string' && key !== 'then') evaluateNow(m); };
    const handler = {
        get(t, key) { ask(key); return own(key) ? read(bindings[key]) : t[key]; },
        set() { return false; },
        getOwnPropertyDescriptor(t, key) {
            ask(key);
            if (!own(key)) return Reflect.getOwnPropertyDescriptor(t, key);
            return { value: read(bindings[key]), writable: true, enumerable: true, configurable: false };
        },
        defineProperty(t, key, d) {
            ask(key);
            if (!own(key)) return Reflect.defineProperty(t, key, d);
            if (d.configurable === true || d.enumerable === false || 'get' in d || 'set' in d || d.writable === false) return false;
            return 'value' in d ? Object.is(d.value, read(bindings[key])) : true;
        },
    };
    if (deferred) {
        handler.has = (t, key) => { ask(key); return key in t; };
        handler.deleteProperty = (t, key) => { ask(key); return Reflect.deleteProperty(t, key); };
        handler.ownKeys = (t) => { evaluateNow(m); return Reflect.ownKeys(t); };
        return m.deferredNs = new Proxy(target, handler);
    }
    return m.ns = new Proxy(target, handler);
}
const deferredOf = (m) => namespaceOf(m, true);

// IsModuleSCCEvaluated: a module of a cycle has run only when the whole cycle has.
const sccEvaluated = (m) => (m.cycleRoot || m).status === 'evaluated';

// Whether `m` can run to its end now: nothing of it runs or waits, and nothing of it has a top-level await.
function readyNow(m, seen) {
    if (seen.includes(m)) return true;
    seen.push(m);
    if (sccEvaluated(m)) return true;
    return m.status === 'linked' && !m.info.isAsync && m.deps.every(d => readyNow(d, seen));
}

// A name of a deferred namespace is asked for: the module runs now, and what it throws is thrown each time.
function evaluateNow(m) {
    if (m.status !== 'evaluated') {
        if (!readyNow(m, [])) throw new TypeError(m.path + ': the deferred module cannot be evaluated now');
        apply(then, evaluate(m), [undefined, () => {}]);
    }
    if (m.hasError) throw m.error;
    if (m.cycleRoot && m.cycleRoot.hasError) throw m.cycleRoot.error;
}

// The modules of `m` that have a top-level await and have not started: `import defer` evaluates those at once.
function asyncOf(m, seen) {
    if (seen.includes(m)) return [];
    seen.push(m);
    if (m.status === 'evaluating' || sccEvaluated(m)) return [];
    if (m.info.isAsync) return [m];
    const out = [];
    for (const d of m.deps) out.push(...asyncOf(d, seen));
    return out;
}

// Link: every import and every export from another module has a binding; the arguments of each module's function.
function link(m) {
    if (m.status !== 'unlinked') return;
    const all = [];
    (function collect(x) { if (x.status === 'unlinked' && !all.includes(x)) { all.push(x); x.deps.forEach(collect); } })(m);
    for (const x of all) {
        for (const e of x.info.exports) {
            if (e.request < 0 || e.importName === '*') continue;
            const r = resolveExport(x, e.name, []);
            if (r === null || r === kAmbiguous)
                throw new SyntaxError(x.path + ": export '" + e.name + "' " + (r ? 'is ambiguous' : 'was not found'));
        }
        const links = x.deps.map(() => create(null));
        x.args = x.info.imports.map(i => {
            const dep = x.deps[i.request];
            if (i.name === '*') {
                const phase = phaseOf(x, i.request);
                return phase === 'source' ? dep.source : phase === 'defer' ? deferredOf(dep) : namespaceOf(dep);
            }
            const r = resolveExport(dep, i.name, []);
            if (r === null || r === kAmbiguous)
                throw new SyntaxError(x.path + ": import '" + i.name + "' " + (r ? 'is ambiguous' : 'was not found') + ' in ' + dep.path);
            defineProperty(links[i.request], i.name, { get: () => read(r), configurable: true });
            return links[i.request];
        });
        x.host = {
            export(list) { for (let i = 0; i < list.length; i += 2) x.getters[list[i]] = list[i + 1]; },
            import: importFrom(x.path, ''),
            importDefer: importFrom(x.path, 'defer'),
            importSource: importFrom(x.path, 'source'),
            meta: Object.assign(create(null), { url: 'file://' + x.path }),
        };
    }
    // InitializeEnvironment: the call of a module's function makes its function declarations and its exports, and gives
    // the generator that runs the module (`ModuleInfo::twoStep`).
    for (const x of all) {
        x.gen = apply(x.fn, undefined, [x.host, ...x.args]);
        x.status = 'linked';
    }
}

const run = (m) => m.gen && apply(m.info.isAsync ? asyncGenNext : genNext, m.gen, []);

// Evaluate, InnerModuleEvaluation and the rest of the specification's cyclic module records.
function evaluate(m) {
    if (m.status === 'evaluating-async' || m.status === 'evaluated') m = m.cycleRoot;
    if (m.top) return m.top.promise;
    const stack = [], top = m.top = withResolvers();
    try {
        innerEvaluate(m, stack, 0);
        if (!m.pending) top.resolve(undefined);
    } catch (e) {
        for (const x of stack) { x.status = 'evaluated'; x.hasError = true; x.error = e; x.cycleRoot = x; }
        top.reject(e);
    }
    return top.promise;
}

function innerEvaluate(m, stack, index) {
    if (m.status === 'evaluating-async' || m.status === 'evaluated') {
        if (m.hasError) throw m.error;
        return index;
    }
    if (m.status === 'evaluating') return index;
    m.status = 'evaluating';
    m.dfsIndex = m.dfsAncestor = index++;
    m.pendingDeps = 0;
    stack.push(m);
    const list = [];
    m.deps.forEach((dep, i) => {
        const phase = phaseOf(m, i);
        if (phase === 'source') return;
        for (const d of phase === 'defer' ? asyncOf(dep, []) : [dep]) if (!list.includes(d)) list.push(d);
    });
    for (let dep of list) {
        index = innerEvaluate(dep, stack, index);
        if (dep.status === 'evaluating') {
            if (dep.dfsAncestor < m.dfsAncestor) m.dfsAncestor = dep.dfsAncestor;
        } else {
            dep = dep.cycleRoot;
            if (dep.hasError) throw dep.error;
        }
        if (dep.pending) { m.pendingDeps++; dep.asyncParents.push(m); }
    }
    if (m.pendingDeps > 0 || m.info.isAsync) {
        m.pending = true;
        m.asyncOrder = asyncOrder++;
        if (m.pendingDeps === 0) executeAsync(m);
    } else {
        run(m);
    }
    if (m.dfsAncestor === m.dfsIndex) {
        for (;;) {
            const x = stack.pop();
            x.status = x.pending ? 'evaluating-async' : 'evaluated';
            x.cycleRoot = m;
            if (x === m) break;
        }
    }
    return index;
}

function executeAsync(m) {
    let p;
    try { p = run(m); } catch (e) { return asyncRejected(m, e); }
    apply(then, p, [() => asyncFulfilled(m), e => asyncRejected(m, e)]);
}

function gather(m, list) {
    for (const p of m.asyncParents) {
        if (list.includes(p) || p.cycleRoot.hasError) continue;
        if (--p.pendingDeps === 0) {
            list.push(p);
            if (!p.info.isAsync) gather(p, list);
        }
    }
}

function asyncFulfilled(m) {
    if (m.status === 'evaluated') return;
    m.pending = false;
    m.status = 'evaluated';
    if (m.top) m.top.resolve(undefined);
    const list = [];
    gather(m, list);
    list.sort((a, b) => a.asyncOrder - b.asyncOrder);
    for (const a of list) {
        if (a.status === 'evaluated') continue;
        if (a.info.isAsync) { executeAsync(a); continue; }
        try { run(a); } catch (e) { asyncRejected(a, e); continue; }
        a.pending = false;
        a.status = 'evaluated';
        if (a.top) a.top.resolve(undefined);
    }
}

function asyncRejected(m, e) {
    if (m.status === 'evaluated') return;
    m.hasError = true;
    m.error = e;
    m.status = 'evaluated';
    m.pending = false;
    if (m.top) m.top.reject(e);
    for (const p of m.asyncParents) asyncRejected(p, e);
}

const isObject = (v) => (typeof v === 'object' && v !== null) || typeof v === 'function';

// SafePerformPromiseAll: a promise for all of `promises`, which are the loader's own, with no look at a `then` the
// program may have put on them.
function safeAll(promises) {
    const cap = withResolvers();
    let remaining = promises.length;
    if (!remaining) cap.resolve([]);
    for (const p of promises) apply(then, p, [() => { if (--remaining === 0) cap.resolve([]); }, cap.reject]);
    return cap.promise;
}

// import(specifier, options) of the code at `referrer`; `phase`: 'defer' for import.defer, 'source' for import.source.
function importFrom(referrer, phase) {
    return function (specifier, options) {
        const cap = withResolvers();
        try {
            const s = `${specifier}`;
            let type = '';
            if (options !== undefined) {
                if (!isObject(options)) throw new TypeError('the second argument of import() must be an object');
                const attributes = options.with;
                if (attributes !== undefined) {
                    if (!isObject(attributes)) throw new TypeError('the import attributes must be an object');
                    const keys = Object.keys(attributes), values = keys.map(k => attributes[k]);
                    for (const v of values) if (typeof v !== 'string') throw new TypeError('an import attribute must be a string');
                    for (const k of keys) if (k !== 'type') throw new SyntaxError('import attribute "' + k + '" is not supported');
                    if (keys.length) type = values[0];
                }
            }
            if (phase === 'source') {
                cap.resolve(sourceOf(s, referrer).source);
                return cap.promise;
            }
            const m = fetch(host.resolve(s, referrer), type);
            // ContinueDynamicImport: the module is linked and run in a job of its own, not inside the code that asked.
            const loaded = withResolvers();
            loaded.resolve(undefined);
            apply(then, loaded.promise, [() => {
                try {
                    link(m);
                    if (phase === 'defer')
                        apply(then, safeAll(asyncOf(m, []).map(evaluate)), [() => cap.resolve(deferredOf(m)), cap.reject]);
                    else
                        apply(then, evaluate(m), [() => cap.resolve(namespaceOf(m)), cap.reject]);
                } catch (e) {
                    cap.reject(e);
                }
            }]);
        } catch (e) {
            cap.reject(e);
        }
        return cap.promise;
    };
}

// The main module; `failed` is called with what it throws. (By the first `then`: the module may have put another on the
// prototype.)
function main(path, failed) {
    let done;
    try {
        const m = fetch(path, '');
        link(m);
        done = evaluate(m);
    } catch (e) {
        done = apply(promiseReject, PromiseCtor, [e]);
    }
    apply(then, done, [undefined, failed]);
}

return [main, importFrom, AbstractModuleSource];
}))JS";

/// What the module loader keeps alive, and the result of the main module.
struct Modules
{
    std::vector<script::Assembly> assemblies;
    bool failed = false;
    std::string error;
};
Modules gModules;

/// Installs the module loader: `import()` in scripts (relative to `scriptPath`), and with `mainModule` the start of that
/// module, whose failure `gModules` records.
/// `shadow`: for a realm that `new ShadowRealm` made, which gets the loader for its `importValue` and its `import()`, as a
/// property that can be deleted, and nothing else of the shell.
void installModules(script::Context& ctx, const std::string& scriptPath, const std::string* mainModule, bool test262,
                    bool htmlDDA, bool shadow = false)
{
    namespace fs = std::filesystem;
    script::Value host = ctx.object();
    host.set("test262", script::Value(test262));
    const auto fileText = [](script::CallInfo& ci, const std::string& path) {
        std::ifstream in(path, std::ios::binary);
        if (!in)
            ci.fail(script::ErrorCode::Exception, "cannot find module '" + path + "'");
        return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    };
    host.set("read", ctx.function("read", [fileText](script::CallInfo& ci) -> script::Value {
        return ci.context().str(fileText(ci, ci.arg(0).toString()));
    }, 1));
    host.set("readBytes", ctx.function("readBytes", [fileText](script::CallInfo& ci) -> script::Value {
        // Each byte a character of its own: Latin-1, spelled in UTF-8.
        const std::string text = fileText(ci, ci.arg(0).toString());
        std::string latin1;
        latin1.reserve(text.size() * 2);
        for (const char c : text) {
            const auto b = static_cast<unsigned char>(c);
            if (b < 0x80) {
                latin1 += char(b);
            } else {
                latin1 += char(0xC0 | (b >> 6));
                latin1 += char(0x80 | (b & 0x3F));
            }
        }
        return ci.context().str(latin1);
    }, 1));
    host.set("resolve", ctx.function("resolve", [](script::CallInfo& ci) -> script::Value {
        const fs::path specifier = ci.arg(0).toString();
        const fs::path base = fs::path(ci.arg(1).toString()).parent_path();
        return ci.context().str((specifier.is_absolute() ? specifier : base / specifier).lexically_normal().string());
    }, 2));
    host.set("compile", ctx.function("compile", [fileText](script::CallInfo& ci) -> script::Value {
        script::Context& c = ci.context();
        const std::string path = ci.arg(0).toString();
        // A file loaded as a module is one, with or without an `import` or an `export` of its own.
        const std::string source = fileText(ci, path) + "\nexport {};";
        script::ModuleInfo info;
        info.twoStep = true;
        script::Assembly assembly = c.compileModule(source, path, info, {}, script::languageOfFile(path) == script::Language::TypeScript
                                                                                  ? script::Language::TypeScript
                                                                                  : script::Language::JavaScript);
        script::Value out = c.object();
        out.set("fn", c.run(assembly));
        gModules.assemblies.push_back(std::move(assembly));
        script::Value requests = c.array();
        for (const auto& r : info.requests) {
            script::Value o = c.object();
            o.set("specifier", c.str(r.specifier));
            o.set("type", c.str(r.type));
            o.set("phase", c.str(r.phase));
            requests.push(o);
        }
        out.set("requests", requests);
        script::Value imports = c.array();
        for (const auto& i : info.imports) {
            script::Value o = c.object();
            o.set("request", script::Value(i.request));
            o.set("name", c.str(i.name));
            imports.push(o);
        }
        out.set("imports", imports);
        script::Value exports = c.array();
        for (const auto& e : info.exports) {
            script::Value o = c.object();
            o.set("name", c.str(e.name));
            o.set("request", e.request == script::ModuleInfo::kLocal ? script::Value(-1) : script::Value(e.request));
            o.set("importName", c.str(e.importName));
            exports.push(o);
        }
        out.set("exports", exports);
        script::Value stars = c.array();
        for (std::uint32_t star : info.starExports)
            stars.push(script::Value(star));
        out.set("stars", stars);
        out.set("isAsync", script::Value(info.isAsync));
        return out;
    }, 1));
    const script::Value loader = ctx.eval(kModuleLoader, "<module loader>", script::Language::JavaScript).call({host});
    // A script's `import(x)` is `%module.import(x)`, as a module's is.
    script::Value scriptModule = ctx.object();
    const script::Value referrer = ctx.str(fs::absolute(scriptPath).lexically_normal().string());
    scriptModule.set("import", loader.get(1u).call({referrer, ctx.str("")}));
    scriptModule.set("importDefer", loader.get(1u).call({referrer, ctx.str("defer")}));
    scriptModule.set("importSource", loader.get(1u).call({referrer, ctx.str("source")}));
    if (test262 && !shadow) {
        // `$262`: what test262 asks of its host and JavaScript cannot give.
        // (A file loaded before may have made one: this adds to it.)
        script::Value host262 = ctx.global().get("$262");
        if (!host262.isObject()) {
            host262 = ctx.object();
            ctx.global().set("$262", host262);
        }
        host262.set("AbstractModuleSource", loader.get(2u));
        if (htmlDDA)
            host262.set("IsHTMLDDA", ctx.newHtmlDDA());
    }
    script::Value hidden = ctx.object();
    hidden.set("value", scriptModule);
    hidden.set("configurable", script::Value(shadow));
    ctx.global().get("Object").get("defineProperty").call({ctx.global(), ctx.str("%module"), hidden});
    if (!mainModule)
        return;
    loader.get(0u).call({ctx.str(fs::absolute(*mainModule).lexically_normal().string()), ctx.function("failed", [](script::CallInfo& ci) -> script::Value {
        gModules.failed = true;
        const script::Value& e = ci.arg(0);
        // An error's stack starts with its name and message.
        const script::Value stack = e.isObject() ? e.get("stack") : script::Value::undefined();
        gModules.error = stack.isString() ? stack.toString() : e.toString();
        return script::Value();
    }, 1)});
}

/// `$262.agent` for an agent (`main` false) or for the main agent: test262's INTERPRETING.md has what each function does.
void installAgent(script::Context& ctx, const script::Context::Options& options, bool main);

/// The thread of an agent: runs `source` in a context of its own, then that context's jobs. `seen`: the broadcasts made
/// before it started, which are not for it.
void runAgent(script::Context::Options options, std::string source, std::uint64_t seen)
{
    gBroadcastsSeen = seen;
    {
        script::Context ctx(options);
        {
            std::lock_guard<std::mutex> lock(gAgents.mutex);
            ++gAgents.ready;  // `start` waited for this
            gAgents.changed.notify_all();
        }
        try {
            installAgent(ctx, options, false);
            ctx.eval(source, "<agent>", script::Language::JavaScript);
            runTimers(ctx);
        } catch (const script::Error& error) {
            std::fprintf(stderr, "agent: %s\n", error.what());
        }
    }
    std::lock_guard<std::mutex> lock(gAgents.mutex);
    --gAgents.alive;
    if (gBroadcastsSeen < gAgents.broadcasts)
        --gAgents.awaited;  // a broadcast does not wait for an agent that is gone
    gAgents.changed.notify_all();
}

void installAgent(script::Context& ctx, const script::Context::Options& options, bool main)
{
    script::Value host262 = ctx.global().get("$262");
    if (!host262.isObject()) {
        host262 = ctx.object();
        ctx.global().set("$262", host262);
    }
    script::Value agent = ctx.object();
    host262.set("agent", agent);
    agent.set("sleep", ctx.function("sleep", [](script::CallInfo& ci) -> script::Value {
        std::this_thread::sleep_for(std::chrono::duration<double, std::milli>(ci.arg(0).toDouble()));
        return script::Value();
    }, 1));
    agent.set("monotonicNow", ctx.function("monotonicNow", [](script::CallInfo&) -> script::Value {
        return script::Value(nowMs());
    }, 0));
    if (!main) {
        agent.set("receiveBroadcast", ctx.function("receiveBroadcast", [](script::CallInfo& ci) -> script::Value {
            std::shared_ptr<void> memory;
            {
                std::unique_lock<std::mutex> lock(gAgents.mutex);
                gAgents.changed.wait(lock, [] { return gAgents.broadcasts > gBroadcastsSeen; });
                memory = gAgents.memory;
                gBroadcastsSeen = gAgents.broadcasts;
                --gAgents.awaited;
                gAgents.changed.notify_all();
            }
            return ci.arg(0).call({ci.context().newSharedArrayBuffer(memory)});
        }, 1));
        agent.set("report", ctx.function("report", [](script::CallInfo& ci) -> script::Value {
            std::string text = ci.arg(0).toString();
            std::lock_guard<std::mutex> lock(gAgents.mutex);
            gAgents.reports.push_back(std::move(text));
            return script::Value();
        }, 1));
        agent.set("leaving", ctx.function("leaving", [](script::CallInfo&) -> script::Value { return script::Value(); }, 0));
        return;
    }
    agent.set("start", ctx.function("start", [options](script::CallInfo& ci) -> script::Value {
        std::string source = ci.arg(0).toString();
        std::unique_lock<std::mutex> lock(gAgents.mutex);
        gAgents.started = true;
        ++gAgents.alive;
        const int ready = gAgents.ready;
        std::thread(runAgent, options, std::move(source), gAgents.broadcasts).detach();
        gAgents.changed.wait(lock, [ready] { return gAgents.ready > ready; });  // until its context is there
        return script::Value();
    }, 1));
    agent.set("broadcast", ctx.function("broadcast", [](script::CallInfo& ci) -> script::Value {
        std::shared_ptr<void> memory = ci.arg(0).shareBytes();
        std::unique_lock<std::mutex> lock(gAgents.mutex);
        gAgents.memory = std::move(memory);
        ++gAgents.broadcasts;
        gAgents.awaited = gAgents.alive;
        gAgents.changed.notify_all();
        gAgents.changed.wait(lock, [] { return gAgents.awaited <= 0; });
        return script::Value();
    }, 1));
    agent.set("getReport", ctx.function("getReport", [](script::CallInfo& ci) -> script::Value {
        std::lock_guard<std::mutex> lock(gAgents.mutex);
        if (gAgents.reports.empty())
            return script::Value::null();
        std::string text = std::move(gAgents.reports.front());
        gAgents.reports.pop_front();
        return ci.context().str(text);
    }, 0));
}

int runTool(int argc, char** argv)
{
    script::Context::Options options;
    // A command line runs the source it is given, and whatever that source makes of strings.
    options.runtimeCode = true;
    script::Language language = script::Language::Auto;
    std::string source;
    std::string sourceName;
    std::string compileTo;
    std::string imagePath;
    std::vector<std::string> args;
    bool checkOnly = false;
    bool dump = false;
    bool stats = false;
    bool haveSource = false;
    bool module = false;
    bool test262 = false;
    std::vector<std::string> preload;
    int transpileMode = 0;  // 1: --transpile, 2: --transpile-min

#if SCRIPT_TYPECHECK
    if (argc > 1 && std::strcmp(argv[1], "typecheck") == 0) {
        script::TypeCheckHost host;
        host.commandName = "libscript typecheck";
        host.version = script::version();
        host.processEnds = true;
        return script::typeCheckCommand(std::vector<std::string>(argv + 2, argv + argc), host);
    }
#endif
    // Options may come in any order; everything after the program's file name
    // belongs to the program.
    bool fileGiven = false;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (fileGiven) {
            args.push_back(arg);
            continue;
        }
        if (arg == "-h" || arg == "--help") {
            usage();
            return 0;
        }
        if (arg == "--version") {
            std::printf("libscript %s\n", script::version());
            return 0;
        }
        if (arg == "--lang" && i + 1 < argc) {
            language = script::languageNamed(argv[++i]);
            if (language == script::Language::Auto) {
                std::fprintf(stderr, "libscript: unknown language '%s'\n", argv[i]);
                return 2;
            }
            continue;
        }
        if (arg == "-e" && i + 1 < argc) {
            source = argv[++i];
            sourceName = "<command line>";
            haveSource = true;
            continue;
        }
        if (arg == "-c" && i + 1 < argc) {
            compileTo = argv[++i];
            continue;
        }
        if (arg == "-r" && i + 1 < argc) {
            imagePath = argv[++i];
            continue;
        }
        if (arg == "--transpile" || arg == "--transpile-min") {
            transpileMode = arg == "--transpile" ? 1 : 2;
            continue;
        }
        if (arg == "--check") {
            checkOnly = true;
            continue;
        }
        if (arg == "--dump") {
            dump = true;
            continue;
        }
        if (arg == "--stats") {
            stats = true;
            continue;
        }
        if (arg == "--strict") {
            options.check = script::CheckOptions::strict();
            continue;
        }
        if (arg == "--no-check") {
            options.check.enabled = false;
            continue;
        }
        if (arg == "--no-eval") {
            options.runtimeCode = false;
            continue;
        }
        if (arg == "--test262") {
            test262 = true;
            options.redeclare = false;
            continue;
        }
        if (arg == "--no-block") {
            options.canBlock = false;
            continue;
        }
        if (arg == "--htmldda") {
            options.htmlDDA = true;
            continue;
        }
        if (arg == "--module") {
            module = true;
            continue;
        }
        if (arg == "--load" && i + 1 < argc) {
            preload.push_back(argv[++i]);
            continue;
        }
        if (arg == "--interpret") {
            options.jit.mode = script::JitOptions::Mode::Off;
            continue;
        }
        if (arg == "--jit") {
            options.jit.mode = script::JitOptions::Mode::Tiered;
            continue;
        }
        if (arg == "--dump-native") {
            options.jit.dumpCode = true;
            continue;
        }
        if (arg == "--native") {
            options.compile.native = true;
            options.jit.mode = script::JitOptions::Mode::Eager;
            continue;
        }
        if (arg == "--stack" && i + 1 < argc) {
            options.stackLimit = std::size_t(std::strtoul(argv[++i], nullptr, 10));
            continue;
        }
        if (arg == "--memory" && i + 1 < argc) {
            options.memoryLimit = std::size_t(std::strtoul(argv[++i], nullptr, 10)) << 20;
            continue;
        }
        if (!arg.empty() && arg[0] == '-') {
            std::fprintf(stderr, "libscript: unknown option '%s'\n", arg.c_str());
            return 2;
        }
        sourceName = arg;
        source = readFile(arg);
        haveSource = true;
        fileGiven = true;
    }

    if (language == script::Language::Auto && haveSource)
        language = script::languageOfFile(sourceName);
    if (transpileMode && haveSource) {
        try {
            script::TranspileOptions o;
            o.typescript = language == script::Language::TypeScript;
            o.minify = transpileMode == 2;
            std::fputs(script::transpile(source, sourceName, o).code.c_str(), stdout);
            return 0;
        } catch (const script::Error& e) {
            std::fprintf(stderr, "%s\n", e.what());
            return 1;
        }
    }
    if (language != script::Language::Auto && !script::supported(language)) {
        std::fprintf(stderr, "libscript: this build has no %s support\n",
                     script::toString(language));
        return 2;
    }
    options.language = language;
    script::Context ctx(options);
    ctx.setReadLineHandler([](std::string& line) { return bool(std::getline(std::cin, line)); });

    try {
        if (!haveSource && imagePath.empty()) {
            if (language == script::Language::Auto || language == script::Language::CSharp ||
                language == script::Language::C || language == script::Language::Cpp) {
                usage();
                return 2;
            }
            return repl(ctx, language);
        }

        std::vector<script::Value> argv2;
        for (const std::string& a : args)
            argv2.push_back(ctx.str(a));
        if (script::supported(script::Language::JavaScript) ||
            script::supported(script::Language::TypeScript) ||
            script::supported(script::Language::Python)) {
            try {
                ctx.global().set("argv", ctx.array(argv2));
                installShell(ctx, language);
            } catch (const script::Error&) {
            }
        }

        const bool ecmascript = language == script::Language::JavaScript || language == script::Language::TypeScript;
        if (ecmascript && fileGiven && compileTo.empty() && !checkOnly && !dump) {
            const auto dot = sourceName.rfind('.');
            const std::string extension = dot == std::string::npos ? std::string() : sourceName.substr(dot);
            module = module || extension == ".mjs" || extension == ".mts";
            for (const std::string& path : preload)
                ctx.eval(readFile(path), path, script::Language::JavaScript);
            ctx.setShadowRealmHandler([&ctx, sourceName, test262](script::Context::Realm) {
                installModules(ctx, sourceName, nullptr, test262, false, true);
            });
            installModules(ctx, sourceName, module ? &sourceName : nullptr, test262, options.htmlDDA);
            if (test262) {
                script::Context::Options agentOptions = options;
                agentOptions.canBlock = true;
                installAgent(ctx, agentOptions, true);
            }
            if (module) {
                ctx.runJobs();
                runTimers(ctx);
                gTimers.clear();
                gModules.assemblies.clear();
                if (gModules.failed) {
                    std::fprintf(stderr, "Unhandled exception: %s\n", gModules.error.c_str());
                    return 1;
                }
                if (stats)
                    printStats(ctx);
                return 0;
            }
        }

        script::Assembly assembly;
        if (!imagePath.empty()) {
            const std::string bytes = readFile(imagePath);
            assembly = ctx.load(bytes.data(), bytes.size());
        } else {
            assembly = ctx.compile(source, sourceName, language);
        }

        if (dump) {
#if SCRIPT_ENGINE_TYPED
            if (auto* image = dynamic_cast<script::internal::typed::AssemblyImpl*>(assembly.impl())) {
                for (const auto& method : image->methodTable) {
                    if (!method->body.code.empty())
                        std::fputs(script::internal::typed::disassemble(*method).c_str(), stdout);
                }
            } else
#endif
            {
                for (const std::string& name : assembly.methods())
                    std::printf("%s\n", name.c_str());
            }
        }
        if (!compileTo.empty()) {
            const std::vector<std::uint8_t> image = assembly.serialize();
            std::ofstream out(compileTo, std::ios::binary);
            out.write(reinterpret_cast<const char*>(image.data()), std::streamsize(image.size()));
            std::printf("wrote %s (%zu bytes, %zu methods)\n", compileTo.c_str(), image.size(),
                        assembly.methods().size());
            return 0;
        }
        if (checkOnly) {
            std::puts("ok");
            return 0;
        }

        printResult(ctx.run(assembly, argv2));
        ctx.runJobs();
        runTimers(ctx);
        gTimers.clear();
        gModules.assemblies.clear();
        if (stats)
            printStats(ctx);
        return 0;
    } catch (const script::CompileError& error) {
        report(error);
        return 1;
    } catch (const script::Exception& error) {
        report(error);
        return 1;
    } catch (const script::Error& error) {
        std::fprintf(stderr, "libscript: %s\n", error.what());
        return 1;
    }
}

/// The heap of `malloc` grows by huge pages, and keeps them: a program that starts takes some megabytes page by page, and
/// each of these faults costs as much as a thousand instructions.
void roomyHeap()
{
#if defined(__GLIBC__) && !defined(__SANITIZE_ADDRESS__)
    constexpr std::size_t kRoom = std::size_t(32) << 20, kHuge = std::size_t(2) << 20;
    mallopt(M_TOP_PAD, int(kRoom));
    mallopt(M_TRIM_THRESHOLD, int(kRoom) * 8);
    mallopt(M_MMAP_THRESHOLD, int(kRoom));  // (large blocks come from there too, not each from a mapping of its own)
    // What is left of the first huge page's place is passed over but for its last page: a block nobody uses, never written to.
    // (`malloc` writes past that block, and a small page there would keep the first huge one out.)
    constexpr std::size_t kPage = 4096;
    const std::uintptr_t at = reinterpret_cast<std::uintptr_t>(std::malloc(64)), from = (at + kPage + kHuge - 1) & ~(kHuge - 1);
    [[maybe_unused]] static void* volatile passed = nullptr;  // (volatile: a compiler leaves out a block that nobody sees)
    passed = std::malloc(from - at - kPage);
    sys::vmAdviseHuge(reinterpret_cast<void*>(from), kRoom - kHuge);
#endif
}

#if SCRIPT_TOOL_IMAGES
/// The engine's own texts, compiled when this tool was built (make_images.cpp).
#include "images.inc"
#endif

int main(int argc, char** argv)
{
    roomyHeap();
#if SCRIPT_TOOL_IMAGES
    for (const auto& image : kImages)
        if (image.name)
            script::setBuiltinImage(image.name, image.data, image.size);
#endif
    const int code = runTool(argc, argv);
    if (gAgents.started) {
        // An agent's thread may still run, or wait for good: the process ends without it.
        std::fflush(stdout);
        std::fflush(stderr);
        std::_Exit(code);
    }
    return code;
}
