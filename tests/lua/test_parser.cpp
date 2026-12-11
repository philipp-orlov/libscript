// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// What the grammar accepts and, just as importantly, what it refuses.

#include "lang.hpp"
#include "tests/test_util.hpp"

namespace {

void accepts(const char* source)
{
    lua::Context ctx;
    ctx.compile(source, "<accepts>");
}

void rejects(const char* source, const char* fragment = nullptr)
{
    lua::Context ctx;
    try {
        ctx.compile(source, "<rejects>");
    } catch (const lua::Error& e) {
        if (e.code() != lua::ErrorCode::SyntaxError)
            ::tst::fail(__FILE__, __LINE__, std::string("wrong error from: ") + source + "\n  " + e.what());
        if (fragment && std::string(e.what()).find(fragment) == std::string::npos)
            ::tst::fail(__FILE__, __LINE__,
                        std::string("message '") + e.what() + "' does not mention '" + fragment + "'");
        return;
    }
    ::tst::fail(__FILE__, __LINE__, std::string("expected a syntax error from: ") + source);
}

}  // namespace

TEST(literals)
{
    accepts("return 1, 1.5, .5, 3., 1e10, 1E-3, 0xff, 0XA.8p1, 0x.1p4");
    accepts("return 'a', \"b\", [[long]], [==[with ]] inside]==], '\\x41\\65\\u{48}\\z   \n  x'");
    accepts("return nil, true, false, ...");
    accepts("return {}, {1, 2, 3,}, {x = 1; y = 2}, {[1 + 1] = 'two', f = function() end}");
    CHECK_EQ(lua::text("return '\\x41\\66\\u{43}'"), std::string("ABC"));
    CHECK_EQ(lua::text("return [[\nfirst\nsecond]]"), std::string("first\nsecond"));
    CHECK_EQ(lua::text("return 'a\\z\n     b'"), std::string("ab"));
    CHECK_EQ(lua::num("return 0x10 + 0xA.8p0"), 26.5);
}

TEST(comments)
{
    accepts("-- a line\nlocal x = 1 --[[ a block ]] local y = 2\n--[==[\nlong\n]==]");
    accepts("#!/usr/bin/env lua\nprint(1)");
}

TEST(operatorsAndPrecedence)
{
    CHECK_EQ(lua::num("return 2 + 3 * 4 ^ 2 / 8"), 8.0);
    CHECK_EQ(lua::num("return -2 ^ 2"), -4.0);
    CHECK_EQ(lua::num("return 2 ^ 3 ^ 2"), 512.0);
    CHECK_EQ(lua::text("return 1 .. 2 .. 3"), std::string("123"));
    CHECK_EQ(lua::num("return 1 + 2 << 1"), 6.0);
    CHECK_EQ(lua::text("return tostring(1 < 2 == true)"), std::string("true"));
    CHECK_EQ(lua::text("return tostring(not nil == true)"), std::string("true"));
    CHECK_EQ(lua::num("return #'abc' + 1"), 4.0);
}

TEST(statements)
{
    accepts("local a <const>, b = 1, 2");
    accepts("do local x end; while false do end; repeat until true; if a then elseif b then else end");
    accepts("for i = 1, 10 do end for i = 10, 1, -1 do end for k, v in pairs({}) do end");
    accepts("function a.b.c:d(x, ...) return ... end");
    accepts("local function f() return end");
    accepts("goto done; ::done::");
    accepts("f{1, 2} f'str' f[[long]] obj:m{} obj:m'x'");
    accepts("a, b.c, d[1] = 1, 2, 3");
}

TEST(errorsNameTheLine)
{
    rejects("x = ", "<rejects>:1:");
    rejects("local x = 1\nif x then\n", "'end' expected (to close 'if' at line 2)");
    rejects("x = (1 + 2", "')' expected");
    rejects("for i = 1 do end", "',' expected");
    rejects("x y", "syntax error");
    rejects("return 1\nx = 2", "'<eof>' expected");
    rejects("break", "break outside a loop");
    rejects("goto nowhere", "no visible label 'nowhere'");
    rejects("local x <magic> = 1", "unknown attribute 'magic'");
    rejects("local function f() return ... end", "cannot use '...' outside a vararg function");
    rejects("x = 'unfinished", "unfinished string");
    rejects("x = [[unfinished", "unfinished long string");
    rejects("x = '\\q'", "invalid escape sequence");
    rejects("x = 3x", "malformed number");
    rejects("x = @", "unexpected symbol");
}

TEST(anExpressionEvaluates)
{
    CHECK_EQ(lua::num("6 * 7"), 42.0);
    CHECK_EQ(lua::text("'a' .. 'b'"), std::string("ab"));
    CHECK(lua::run("x = 1").isUndefined());
}
