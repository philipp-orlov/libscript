// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The image of a JavaScript program: `Assembly::serialize` in one context, `Context::loadImage` in another.

#include <string>
#include <vector>

#include "lang.hpp"
#include "tests/test_util.hpp"

namespace {

/// A program with what an image holds: closures, a class, a generator, an async function, handlers, a regular
/// expression, numbers, long and short strings, a BigInt, and (with the padding) functions left to compile.
std::string programText()
{
    std::string s = R"js(
        const pad = [];
        function counter(start) { let n = start; return { next() { return ++n; }, get value() { return n; } }; }
        class Shape { #sides; static made = 0; constructor(sides) { this.#sides = sides; Shape.made++; }
            get sides() { return this.#sides; } describe() { return `shape of ${this.#sides} sides`; } }
        class Square extends Shape { constructor() { super(4); } describe() { return 'square: ' + super.describe(); } }
        function* evens(limit) { for (let i = 0; i < limit; i += 2) yield i; }
        async function later(v) { return (await v) * 2; }
        function risky(x) { try { if (x > 2) throw new RangeError('too big: ' + x); return x; } catch (e) { return e.message; } finally { pad.push(x); } }
        const big = 12345678901234567890123n * 3n;
        const longText = 'a long string that is not interned because it has more than thirty-two characters in it';
        const c = counter(40); c.next(); c.next();
        let fromPromise = 0; later(Promise.resolve(21)).then((v) => { fromPromise = v; });
        const out = { count: c.value, square: new Square().describe(), made: Shape.made, evens: [...evens(7)].join(','),
            risky: [risky(1), risky(5)].join('|'), pad: pad.length, big: String(big), words: 'one two  three'.split(/\s+/).length,
            longText: longText.length, half: 0.5 + 1e21, neg: -0, get promised() { return fromPromise; } };
    )js";
    // Enough text that the program's functions are left to compile (`lazyEligible`), each with a variable it captures.
    for (int i = 0; i < 60; ++i)
        s += "function filler" + std::to_string(i) + "(a, b) { const local = a * " + std::to_string(i) +
             " + b; pad.length; return function inner() { return local + pad.length + " + std::to_string(i) + "; }; }\n";
    s += "out.filler = filler7(2, 3)() + filler59(1, 1)();\n";
    return s;
}

}  // namespace

TEST(imageRunsAsTheSourceDoes)
{
    js::Context a;
    const std::string source = programText();
    // The source run as compiled, and the image run in a context that never saw the source's syntax tree.
    const std::string wrapper = source + "\nreturn out;";
    script::ModuleInfo info2;
    const script::Assembly withReturn = a.compileModule(wrapper, "image-test.js", info2, {"exports"});
    const std::vector<std::uint8_t> image2 = withReturn.serialize();
    js::Value expected = a.run(withReturn).call({a.object()});
    a.runJobs();

    js::Context b;
    script::Assembly loaded = b.loadImage(image2.data(), image2.size(), wrapper, "image-test.js");
    CHECK(bool(loaded));
    js::Value got = b.run(loaded).call({b.object()});
    b.runJobs();
    CHECK_EQ(got.toJson(), expected.toJson());
    CHECK_EQ(got.get("promised").toInt(), 42);
    CHECK_EQ(got.get("square").toString(), std::string("square: shape of 4 sides"));
    CHECK_EQ(got.get("big").toString(), std::string("37037036703703703670369"));
    // pad holds the two calls of risky: (2 * 7 + 3) + 2 + 7 and (1 * 59 + 1) + 2 + 59.
    CHECK_EQ(got.get("filler").toInt(), 26 + 121);

    // An image loads many times, and each load is a program of its own.
    script::Assembly again = b.loadImage(image2.data(), image2.size(), wrapper, "image-test.js");
    CHECK(bool(again));
    CHECK_EQ(b.run(again).call({b.object()}).get("count").toInt(), 42);
}

TEST(imageOfAnotherSourceOrBuildIsRefused)
{
    js::Context a;
    const std::string source = programText() + "return out;";
    script::ModuleInfo info;
    std::vector<std::uint8_t> image = a.compileModule(source, "image-test.js", info, {"exports"}).serialize();

    js::Context b;
    // Not the text the image was made from.
    CHECK(!b.loadImage(image.data(), image.size(), source + " ", "image-test.js"));
    std::string changed = source;
    changed[changed.size() / 2] ^= 1;
    CHECK(!b.loadImage(image.data(), image.size(), changed, "image-test.js"));
    // Not an image, and an image cut short at every length: refused, with nothing kept.
    CHECK(!b.loadImage("not an image at all", 19, source, "image-test.js"));
    CHECK(!b.loadImage(nullptr, 0, source, "image-test.js"));
    for (std::size_t cut = 0; cut < image.size(); cut += 1 + cut / 16)
        CHECK(!b.loadImage(image.data(), cut, source, "image-test.js"));
    // Damaged bytes after the header never crash: the image is refused, or loads as some program that is not run.
    for (std::size_t at = 40; at < image.size(); at += 97) {
        std::vector<std::uint8_t> damaged = image;
        damaged[at] ^= 0x5A;
        (void)b.loadImage(damaged.data(), damaged.size(), source, "image-test.js");
    }
    // The image itself still loads after all that.
    CHECK(bool(b.loadImage(image.data(), image.size(), source, "image-test.js")));
}

TEST(imageRefusesWhatItCannotHold)
{
    js::Context a;
    script::ModuleInfo info;
    // A direct eval reads the variables around it by name.
    CHECK_THROWS(a.compileModule("let x = 1; return eval('x');", "eval.js", info, {"exports"}).serialize(), script::ErrorCode::NotSupported);
}

TEST(imageHoldsTaggedTemplatesAndEagerCode)
{
    js::Context a;
    // Every function compiled at once (lazy false), tagged templates among them: one frozen object for each place, with
    // cooked pieces and raw ones.
    const std::string source = programText() + R"js(
        const tag = (s, ...v) => s;
        const site = () => tag`a${1}b\n${2}c`;
        const s1 = site(), s2 = site();
        out.tagged = [s1 === s2, Object.isFrozen(s1), Object.isFrozen(s1.raw), s1.length, s1[0], s1[1], s1[2],
            s1.raw.join('|'), tag`x` !== s1].join(',');
        (async () => { let sum = 0; for await (const v of [1, 2]) for (const w of new Set([v])) sum += w; out.sum = sum; })();
        return out;
    )js" + "/*" + std::string(70 * 1024, '.') + "*/";  // past the size from which functions are left to compile
    script::ModuleInfo info;
    const script::Assembly eager = a.compileModule(source, "eager.js", info, {"exports"}, script::Language::JavaScript, false);
    const std::vector<std::uint8_t> image = eager.serialize();
    const script::Assembly lazy = a.compileModule(source, "eager.js", info, {"exports"});
    // The whole program is in the eager image: more than the lazy one holds.
    CHECK(image.size() > lazy.serialize().size());
    js::Value expected = a.run(lazy).call({a.object()});
    a.runJobs();

    js::Context b;
    script::Assembly loaded = b.loadImage(image.data(), image.size(), source, "eager.js");
    CHECK(bool(loaded));
    js::Value got = b.run(loaded).call({b.object()});
    b.runJobs();
    CHECK_EQ(got.toJson(), expected.toJson());
    CHECK_EQ(got.get("tagged").toString(), std::string("true,true,true,3,a,b\n,c,a|b\\n|c,true"));
}

TEST(lazyFunctionsOnOneLongLineKeepTheirColumns)
{
    js::Context a;
    // A minified program: everything on one line, functions compiled at their first call. The later ones find where
    // the line starts from the earlier ones (`VM::lazyLines`); their columns are those of a compile of the whole.
    std::string line;
    for (int i = 0; i < 600; ++i)
        line += "function f" + std::to_string(i) + "(a){if(a)throw new Error('e'+a);return a+" + std::to_string(i) +
                "+'                                                                                                    ';}";
    line += "const at=[];for(const k of [3,200,399,5]){try{this['f'+k]?0:0;eval;}catch(e){}}";
    line += "for(const f of [f3,f200,f399,f5]){try{f(1)}catch(e){at.push(e.stack.split('\\n')[1].trim())}}return at.join(';');";
    script::ModuleInfo info;
    const std::string lazyColumns = a.run(a.compileModule(line, "long.js", info, {"exports"})).call({a.object()}).toString();
    js::Context b;
    const std::string eagerColumns =
        b.run(b.compileModule(line, "long.js", info, {"exports"}, script::Language::JavaScript, false)).call({b.object()}).toString();
    CHECK_EQ(lazyColumns, eagerColumns);
    CHECK(line.size() > 64 * 1024);  // functions are left to compile from that size (`lazyEligible`)
    CHECK(lazyColumns.find("long.js:1:") != std::string::npos);
}

TEST(imageReadAtFirstCallRunsAsTheSourceDoes)
{
    js::Context a;
    // Every function compiled, so each one is in the image; read with `bytesStay`, each is read at its first call.
    const std::string source = programText() + "\nreturn out;";
    script::ModuleInfo info;
    const script::Assembly compiled = a.compileModule(source, "lazy-image.js", info, {"exports"}, script::Language::Auto,
                                                      /*lazy=*/false);
    const std::vector<std::uint8_t> image = compiled.serialize();
    CHECK(!image.empty());
    js::Value expected = a.run(compiled).call({a.object()});
    a.runJobs();

    js::Context b;
    script::Assembly loaded = b.loadImage(image.data(), image.size(), source, "lazy-image.js", /*bytesStay=*/true);
    CHECK(bool(loaded));
    js::Value got = b.run(loaded).call({b.object()});
    b.runJobs();
    CHECK_EQ(got.toJson(), expected.toJson());
    CHECK_EQ(got.get("filler").toInt(), 26 + 121);
    // A program whose functions are not all read yet writes the same image again.
    CHECK(loaded.serialize() == image);

    // Each load reads the same bytes again, as a program of its own.
    script::Assembly again = b.loadImage(image.data(), image.size(), source, "lazy-image.js", /*bytesStay=*/true);
    CHECK_EQ(b.run(again).call({b.object()}).get("count").toInt(), 42);
}

TEST(imageHoldsANameOnceAndThePositionsOfTheSource)
{
    js::Context a;
    // Functions that read one name and fail on the line after, each at its own place.
    std::string source;
    for (int i = 0; i < 40; ++i)
        source += "function g" + std::to_string(i) + "(o) {" + std::string(std::size_t(i), ' ') +
                  "return o.aNameThatEveryFunctionReads\n.length + " + std::to_string(i) + "; }\n";
    source += "const at = []; for (const f of [g0, g7, g39]) { try { f({}); } catch (e) { at.push(e.stack.split('\\n')[1].trim()); } }\n";
    source += "return at.join(';') + '|' + g7.toString();";
    script::ModuleInfo info;
    const script::Assembly compiled = a.compileModule(source, "names.js", info, {"exports"}, script::Language::JavaScript, false);
    const std::vector<std::uint8_t> image = compiled.serialize();
    const std::string expected = a.run(compiled).call({a.object()}).toString();
    CHECK_EQ(expected.substr(0, expected.find('|')), std::string("at g0 (names.js:1:24);at g7 (names.js:15:31);at g39 (names.js:79:64)"));
    CHECK(expected.find("function g7(o)") != std::string::npos);

    // The image has the name once, for all the functions.
    const std::string bytes(image.begin(), image.end());
    const std::size_t first = bytes.find("aNameThatEveryFunctionReads");
    CHECK(first != std::string::npos);
    CHECK(bytes.find("aNameThatEveryFunctionReads", first + 1) == std::string::npos);

    // Read at once, and read at the first calls from bytes and a source that stay: the same lines, columns and text.
    js::Context b;
    CHECK_EQ(b.run(b.loadImage(image.data(), image.size(), source, "names.js")).call({b.object()}).toString(), expected);
    js::Context c;
    CHECK_EQ(c.run(c.loadImage(image.data(), image.size(), source, "names.js", /*bytesStay=*/true)).call({c.object()}).toString(),
             expected);
}

TEST(imageGivesTheNameOfAFunctionNotYetCalled)
{
    js::Context a;
    // A stub reads its name with its body; what asks before the first call gets it all the same.
    const std::string source = R"js(
        function named() {}
        const anon = function () {};
        const obj = { m() {}, f: function inner() {}, g: () => 1 };
        class K { constructor() { this.x = 1; } static s() {} }
        let message = '';
        try { K(); } catch (e) { message = e.message; }
        const bound = named.bind(null);
        return [named.name, anon.name, obj.m.name, obj.f.name, obj.g.name, K.name, K.s.name, bound.name, message,
            String(named), named.length].join(',');
    )js";
    script::ModuleInfo info;
    const script::Assembly compiled = a.compileModule(source, "stub-names.js", info, {"exports"}, script::Language::JavaScript, false);
    const std::vector<std::uint8_t> image = compiled.serialize();
    const std::string expected = a.run(compiled).call({a.object()}).toString();
    CHECK_EQ(expected, std::string("named,anon,m,inner,g,K,s,bound named,Cannot call a class constructor K without |new|,function named() {},0"));
    js::Context b;
    CHECK_EQ(b.run(b.loadImage(image.data(), image.size(), source, "stub-names.js", /*bytesStay=*/true)).call({b.object()}).toString(),
             expected);
}

TEST(aStubOfAnImageBecomesAWholeBlockInPlace)
{
    js::Context a;
    // A function not yet called is a small stub with one function at most. A whole block takes its place when a second
    // function is made of it (here from compiled code too, in the loop), at its first call, and after the program that
    // made it has let go of its code.
    const std::string source = R"js(
        function outer(k) { function inner(a) { return a + k; } return inner; }
        const made = [];
        for (let i = 0; i < 600; i++) made.push(outer(i));
        let sum = 0;
        for (const f of made) sum += f(1);
        class Late { constructor(v) { this.v = v; } get twice() { return this.v * 2; } static of(v) { return new Late(v); } }
        function never() { return 'never'; }
        function once(x) { return function deep(y) { return x + y; }; }
        const single = once(40);
        return { sum, late: () => Late.of(21).twice, never, single, name: never.name + '/' + single.name + '/' + inner0() };
        function inner0() { return outer.name; }
    )js";
    script::ModuleInfo info;
    const script::Assembly compiled = a.compileModule(source, "stubs.js", info, {"exports"}, script::Language::JavaScript, false);
    const std::vector<std::uint8_t> image = compiled.serialize();

    js::Context b;
    js::Value got;
    {
        script::Assembly loaded = b.loadImage(image.data(), image.size(), source, "stubs.js", /*bytesStay=*/true);
        CHECK(bool(loaded));
        got = b.run(loaded).call({b.object()});
        // What is not read yet is read to be written: the same image.
        CHECK(loaded.serialize() == image);
    }
    // The assembly is gone; the functions it left are called for the first time now.
    CHECK_EQ(got.get("sum").toInt(), 600 + 599 * 600 / 2);
    CHECK_EQ(got.get("name").toString(), std::string("never/deep/outer"));
    CHECK_EQ(got.get("late").call({}).toInt(), 42);
    CHECK_EQ(got.get("never").call({}).toString(), std::string("never"));
    CHECK_EQ(got.get("single").call({js::Value(2)}).toInt(), 42);
    CHECK_EQ(got.get("never").call({}).toString(), std::string("never"));
}

TEST(aLazyStubOfAnImageKeepsTheMappingOfItsParameters)
{
    js::Context a;
    // A closure made lazily over a mapped parameter of a sloppy function: through the image it still writes the parameter
    // and the arguments object alike.
    const std::string source =
        "function outer(a, b) { var set = function (v) { a = v; }; set(7); var get = function () { return arguments.length + a; };"
        " arguments[1] = 9; return [a, arguments[0], b, get()].join(); }\n"
        "return outer(1, 2);";
    script::ModuleInfo info;
    const script::Assembly compiled = a.compileModule(source, "mapped-image.js", info, {"exports"}, script::Language::Auto, /*lazy=*/true);
    const std::vector<std::uint8_t> image = compiled.serialize();
    if (image.empty())
        return;  // (a build without images)
    const std::string expected = a.run(compiled).call({a.object()}).toString();
    CHECK_EQ(expected, std::string("7,7,9,7"));
    js::Context b;
    script::Assembly loaded = b.loadImage(image.data(), image.size(), source, "mapped-image.js");
    CHECK(bool(loaded));
    CHECK_EQ(b.run(loaded).call({b.object()}).toString(), expected);
}

TEST(imageWrittenAfterARunRunsInAnotherRealm)
{
    // A program remembers the realm it ran in; its image does not, so each realm reads and runs the image.
    js::Context a;
    const std::string source = "var made = [1, 2, 3].map((x) => x * 2); made instanceof Array ? made.join() : 'other'";
    script::Assembly code = a.compile(source, "image-realm.js");
    CHECK_EQ(a.run(code).toString(), std::string("2,4,6"));
    const std::vector<std::uint8_t> image = code.serialize();

    js::Context b;
    b.eval("0");
    for (int i = 0; i < 2; ++i) {
        const script::Context::Realm realm = b.createRealm();
        script::Context::RealmScope scope(b, realm);
        script::Assembly loaded = b.loadImage(image.data(), image.size(), source, "image-realm.js");
        CHECK(bool(loaded));
        CHECK_EQ(b.run(loaded).toString(), std::string("2,4,6"));
    }
}

TEST(theCodeOfTheHostKeepsItsGlobals)
{
    js::Context ctx;
    ctx.global().set("own", 1);
    ctx.eval("Object.defineProperty(globalThis, 'made', { configurable: true, get: function get() { return this === globalThis ? 'made' : 'not'; }, set(v) {} });");
    script::ModuleInfo info;
    info.hostScope = true;
    const auto host = [&](const char* source) {
        script::ModuleInfo each = info;
        return ctx.run(ctx.compileModule(source, "host.js", each, {}));
    };
    const js::Value read = host("return function read() { return [own, typeof Map, typeof Object, made, typeof later, typeof Intl].join(); };").call({});
    const std::string intl = ctx.eval("typeof Intl").toString();
    CHECK_EQ(read.call({}).toString(), "1,function,function,made,undefined," + intl);
    ctx.keepHostGlobals();
    // Stores, definitions, declarations and a delete of a program: its code sees them, the host's does not.
    ctx.eval("own = 2; globalThis.Map = undefined; Object.defineProperty(globalThis, 'made', { value: 5 });"
             "var later = 3; delete globalThis.Object;");
    ctx.eval("let own = 7;");
    CHECK_EQ(read.call({}).toString(), "1,function,function,made,number," + intl);
    CHECK_EQ(ctx.eval("[own, globalThis.own, typeof Map, typeof Object, made, Reflect.ownKeys(globalThis).filter((k) => typeof k === 'symbol').length].join()").toString(),
             std::string("7,2,undefined,undefined,5,0"));
    // Code that the compilers have made reads the same.
    CHECK_EQ(host("return function hot() { let n = 0; for (let i = 0; i < 20000; i++) n += own + (Map ? 1 : 0); return n; };").call({}).call({}).toInt(), 40000);
    ctx.setHostGlobal("made", js::Value(9));
    CHECK_EQ(read.call({}).toString(), "1,function,function,9,number," + intl);
    CHECK_EQ(ctx.eval("made").toInt(), 5);
    CHECK_EQ(host("return function store() { own = 4; return own; };").call({}).call({}).toInt(), 4);
    CHECK_EQ(ctx.eval("globalThis.own").toInt(), 2);
}
