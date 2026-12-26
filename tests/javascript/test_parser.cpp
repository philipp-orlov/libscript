// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// What the grammar accepts and, just as importantly, what it rejects.

#include "lang.hpp"
#include "tests/test_util.hpp"

namespace {

void accepts(const char* source)
{
    js::Context ctx;
    ctx.compile(source, "<accepts>");
}

void rejects(const char* source)
{
    js::Context ctx;
    bool threw = false;
    try {
        ctx.compile(source, "<rejects>");
    } catch (const js::Error& e) {
        threw = e.code() == js::ErrorCode::SyntaxError;
    }
    if (!threw)
        ::tst::fail(__FILE__, __LINE__, std::string("expected a syntax error from: ") + source);
}

}  // namespace

TEST(checksTheLiteralsOfRegularExpressions)
{
    for (const char* good : {"/[a-z]/i", "/[\\u00c0-\\uffff]/i", "/[a--b]/iv", "/(?<n>a)\\k<n>/iu", "/[\\w-a]/i"})
        accepts(good);
    for (const char* bad : {"/[b-a]/i", "/[\\w-a]/iu", "/(?<n>a)(?<n>b)/i", "/\\k<x>/iu", "/(a/i", "/a/ii", "/[^\\p{RGI_Emoji}]/iv", "/a**/"})
        rejects(bad);
}

TEST(readsWordsAndMarksInAnyCompany)
{
    accepts("var a\\u0062c = 1, \\u{61}b = abc, \xC3\xA9t\xC3\xA9 = ab, x\xC3\x9F = \xC3\xA9t\xC3\xA9;");
    accepts("var a_name_that_goes_past_forty_eight_characters_in_all = 1, a23456789012345678901234567890123456789012345678 = 2;");
    accepts("var a = 1\nvar b = a\n--> a comment after a line break\n++a\nb");
    accepts("var instanceofx = 1, in1 = 2, iffy = instanceofx in {} ? in1 : 3;");
    rejects("var a = 1 var b");
    rejects("var i\\u0066 = 1; if (1) {} \\u0069f (1) {}");
    rejects("a --> b --> ;");
}

TEST(literalsAndOperators)
{
    accepts("1 + 2 * 3 ** 4 % 5");
    accepts("0x1f + 0b1010 + 0o17 + 1_000_000 + 1e-7 + .5");
    accepts("'a' + \"b\" + `c${1 + 2}d`");
    accepts("a ?? b, c?.d, e?.[f], g?.()");
    accepts("x = y ||= z &&= w ?" "?= 1");
    accepts("a < b <= c > d >= e == f != g === h !== i");
    accepts("~a & b | c ^ d << e >> f >>> g");
    accepts("typeof a, void b, delete c.d, !e, -f, +g, ++h, i--");
}

TEST(statements)
{
    accepts("if (a) b(); else { c(); }");
    accepts("for (let i = 0; i < 10; i++) continue;");
    accepts("for (const k in o) {} for (const v of a) {}");
    accepts("while (a) { break; } do { x(); } while (b)");
    accepts("switch (a) { case 1: case 2: b(); break; default: c(); }");
    accepts("try { a(); } catch (e) { b(); } finally { c(); }");
    accepts("try { a(); } catch { b(); }");
    accepts("try { a(); } finally { c(); }");
    accepts("outer: for (;;) { inner: for (;;) { break outer; } }");
    accepts("throw new Error('x')");
}

TEST(functionsAndClasses)
{
    accepts("function f(a, b = 1, ...rest) { return a; }");
    accepts("const g = (a, b) => a + b; const h = x => x; const k = () => ({ a: 1 });");
    accepts("class A { constructor(x) { this.x = x; } get y() { return 1; } set y(v) {} "
            "static make() {} field = 2; static shared = 3; }");
    accepts("class B extends A { constructor() { super(); } m() { return super.m(); } }");
    accepts("({ a, b: 1, [c]: 2, d() {}, get e() { return 1; }, ...f })");
    accepts("const { a, b: { c }, ...rest } = o; const [x, , y = 1, ...z] = arr;");
}

TEST(automaticSemicolons)
{
    accepts("var a = 1\nvar b = 2\na + b");
    accepts("function f() { return\n1 }");
    accepts("let x = 1; { let y = 2 }");
}

TEST(syntaxErrorsAreReported)
{
    rejects("var = 1");
    rejects("function () {}");
    rejects("if (a");
    rejects("class {}");
    rejects("a b c");
    rejects("const x");
    rejects("try { }");
    rejects("/(/g");
}

TEST(errorMessagesCarryPositions)
{
    js::Context ctx;
    try {
        ctx.compile("var a = 1;\nvar b = ;\n", "script.js");
        CHECK(false);
    } catch (const js::Error& e) {
        const std::string what = e.what();
        CHECK(what.find("script.js:2") != std::string::npos);
    }
}

TEST(hashbangLine)
{
    accepts("#!/usr/bin/env node\nlet a = 1;");
    accepts("#!/usr/bin/env node");
    js::Context ctx;
    CHECK_EQ(ctx.eval("#!/usr/bin/env node\r\n40 + 2").toDouble(), 42.0);
}

TEST(charactersBeyondAsciiInNames)
{
    js::Context ctx;
    // A no-break space, an em quad and an ideographic space separate tokens.
    CHECK_EQ(ctx.eval("var\xc2\xa0x = 1; x").toDouble(), 1.0);
    CHECK_EQ(ctx.eval("var\xe2\x80\x81y\xe3\x80\x80= 2; y").toDouble(), 2.0);
    // Letters, and ZWJ after the first character, are part of a name.
    CHECK_EQ(ctx.eval("var \xc3\xa4\xe2\x80\x8d" "b = 3; \\u00e4\xe2\x80\x8d" "b").toDouble(), 3.0);
    rejects("a\xc3\x97" "b");                   // U+00D7 MULTIPLICATION SIGN
    rejects("var a\xf0\x9f\x98\x80 = 1");       // an emoji
    rejects("class A { #\xe2\x80\x8dx; }");     // ZWJ at the start of a private name
    rejects("var \\u00d7");
    rejects("3\xc3\xa4");
}
