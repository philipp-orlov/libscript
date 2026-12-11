// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The standard library: the basic functions, string (with patterns and format), table, math, utf8, os and io.

#include "lang.hpp"
#include "tests/test_util.hpp"

using lua::num;
using lua::output;
using lua::text;

TEST(basicFunctions)
{
    CHECK_EQ(output("print(type(nil), type(1), type('s'), type({}), type(print), type(true))"),
             std::string("nil\tnumber\tstring\ttable\tfunction\tboolean\n"));
    CHECK_EQ(output("print(tonumber('42'), tonumber(' 0x1F '), tonumber('1e2'), tonumber('ff', 16), tonumber('z', 36), "
                    "tonumber('8', 8), tonumber('abc'), tonumber(''))"),
             std::string("42\t31\t100\t255\t35\tnil\tnil\tnil\n"));
    CHECK_EQ(output("print(select('#', 1, 2, 3), select(2, 'a', 'b', 'c'), select(-1, 'a', 'b'))"),
             std::string("3\tb\tb\n"));
    CHECK_EQ(output("print(rawequal({}, {}), rawlen({1, 2}), rawlen('abc'), rawget({5}, 1))"),
             std::string("false\t2\t3\t5\n"));
    CHECK_EQ(output("local t = {} print(next(t)) t.a = 1 print(next(t))"), std::string("nil\na\t1\n"));
    CHECK_EQ(output("print(tostring(nil), tostring(true), tostring(12), tostring('x'))"),
             std::string("nil\ttrue\t12\tx\n"));
    CHECK(text("return tostring({})").rfind("table: 0x", 0) == 0);
    CHECK_EQ(text("return _VERSION"), std::string("Lua 5.4"));
    CHECK_THROWS(lua::run("load('return 1')"), lua::ErrorCode::Exception);
    CHECK_THROWS(lua::run("require('socket')"), lua::ErrorCode::Exception);
}

TEST(stringFunctions)
{
    CHECK_EQ(output("print(('hello'):len(), ('hello'):sub(2, 3), ('hello'):sub(-3), ('hello'):upper(), ('HeLLo'):lower())"),
             std::string("5\tel\tllo\tHELLO\thello\n"));
    CHECK_EQ(output("print(('ab'):rep(3), ('ab'):rep(3, ','), ('abc'):reverse(), ('ABC'):byte(1, -1))"),
             std::string("ababab\tab,ab,ab\tcba\t65\t66\t67\n"));
    CHECK_EQ(text("return string.char(76, 117, 97)"), std::string("Lua"));
    CHECK_EQ(text("local s = 'x' return s:len() .. #s"), std::string("11"));
}

TEST(patterns)
{
    CHECK_EQ(output("print(('hello world'):find('o w'), ('hello'):find('l+'), ('a.b'):find('.', 1, true), ('abc'):find('x'))"),
             std::string("5\t3\t2\tnil\n"));
    CHECK_EQ(output("print(('key = value'):match('(%w+)%s*=%s*(%w+)'))"), std::string("key\tvalue\n"));
    CHECK_EQ(output("print(('  trim  '):match('^%s*(.-)%s*$'))"), std::string("trim\n"));
    CHECK_EQ(output("print(('2024-01-15'):match('(%d+)-(%d+)-(%d+)'))"), std::string("2024\t01\t15\n"));
    CHECK_EQ(output("print(('hello'):match('()ll()'))"), std::string("3\t5\n"));
    CHECK_EQ(output("print(('f(a(b)c)d'):match('%b()'))"), std::string("(a(b)c)\n"));
    CHECK_EQ(output("print(('THE (quick) fox'):find('%f[%a]%a+%f[%A]'))"), std::string("1\t3\n"));
    CHECK_EQ(output("print(('abcabc'):match('(a)(b)c%1%2'))"), std::string("a\tb\n"));
    CHECK_EQ(output("print(('[x]'):match('[%[](.)[%]]'), ('a-b'):match('[a-c%-]+'), ('x1y2'):gsub('[^%d]', ''))"),
             std::string("x\ta-b\t12\t2\n"));
    CHECK_EQ(output("for k, v in ('a=1, b=2'):gmatch('(%w+)=(%w+)') do io.write(k, v, ';') end print()"),
             std::string("a1;b2;\n"));
    CHECK_EQ(output("print(('hello world'):gsub('o', '0'))"), std::string("hell0 w0rld\t2\n"));
    CHECK_EQ(output("print(('hello world'):gsub('(%w+)', '<%1>'))"), std::string("<hello> <world>\t2\n"));
    CHECK_EQ(output("print(('abc'):gsub('%w', '%0%0', 2))"), std::string("aabbc\t2\n"));
    CHECK_EQ(output("print(('$name is $age'):gsub('%$(%w+)', {name = 'Ann', age = 30}))"),
             std::string("Ann is 30\t2\n"));
    CHECK_EQ(output("print(('a b c'):gsub('%w', function(c) return c:upper() end))"), std::string("A B C\t3\n"));
    CHECK_EQ(output("print(('abc'):gsub('', '-'))"), std::string("-a-b-c-\t4\n"));
    CHECK_THROWS(lua::run("return ('x'):find('[a')"), lua::ErrorCode::Exception);
    CHECK_THROWS(lua::run("return ('x'):gsub('x', '%2')"), lua::ErrorCode::Exception);
}

TEST(format)
{
    CHECK_EQ(text("return string.format('%d %5d %-5d| %05d %+d', 1, 2, 3, 4, 5)"), std::string("1     2 3    | 00004 +5"));
    CHECK_EQ(text("return string.format('%.2f %10.3f %e %g %g %g', 3.14159, 2.5, 12345.678, 0.0001, 1e20, 100)"),
             std::string("3.14      2.500 1.234568e+04 0.0001 1e+20 100"));
    CHECK_EQ(text("return string.format('%x %X %o %#x %c', 255, 255, 8, 255, 65)"), std::string("ff FF 10 0xff A"));
    CHECK_EQ(text("return string.format('%s %s %s %.3s %5s|%-5s|', 'a', 1.5, nil, 'abcdef', 'r', 'l')"),
             std::string("a 1.5 nil abc     r|l    |"));
    CHECK_EQ(text("return string.format('%q', 'a\"b\\\\c')"), std::string("\"a\\\"b\\\\c\""));
    CHECK_EQ(text("return string.format('%.0f %.0f %.0f', 0.5, 1.5, 2.5)"), std::string("0 2 2"));
    CHECK_EQ(text("return string.format('%a', 1)"), std::string("0x1p+0"));
    CHECK_EQ(text("return string.format('100%%')"), std::string("100%"));
    CHECK_THROWS(lua::run("return string.format('%d', 1.5)"), lua::ErrorCode::Exception);
    CHECK_THROWS(lua::run("return string.format('%d')"), lua::ErrorCode::Exception);
}

TEST(tableFunctions)
{
    CHECK_EQ(output("local t = {1, 2, 3} table.insert(t, 4) table.insert(t, 1, 0) print(table.concat(t, ','))"),
             std::string("0,1,2,3,4\n"));
    CHECK_EQ(output("local t = {1, 2, 3} print(table.remove(t), table.remove(t, 1), table.concat(t, ','), #t)"),
             std::string("3\t1\t2\t1\n"));
    CHECK_EQ(output("local t = {5, 2, 8, 1} table.sort(t) print(table.concat(t, ' '))"), std::string("1 2 5 8\n"));
    CHECK_EQ(output("local t = {'b', 'a', 'c'} table.sort(t, function(a, b) return a > b end) print(table.concat(t))"),
             std::string("cba\n"));
    CHECK_EQ(output("local p = table.pack(1, nil, 3) print(p.n, p[1], p[3])"), std::string("3\t1\t3\n"));
    CHECK_EQ(output("print(table.unpack({1, 2, 3}, 2))"), std::string("2\t3\n"));
    CHECK_EQ(output("print(table.concat(table.move({1, 2, 3}, 1, 3, 2), ','))"), std::string("1,1,2,3\n"));
    CHECK_EQ(output("print(table.concat({1, 2.5, 'x'}, '-', 2))"), std::string("2.5-x\n"));
    CHECK_THROWS(lua::run("return table.concat({{}})"), lua::ErrorCode::Exception);
    CHECK_THROWS(lua::run("table.insert({}, 5, 1)"), lua::ErrorCode::Exception);
}

TEST(mathFunctions)
{
    CHECK_EQ(output("print(math.floor(3.7), math.ceil(3.2), math.abs(-4), math.max(1, 9, 3), math.min(4, -2))"),
             std::string("3\t4\t4\t9\t-2\n"));
    CHECK_EQ(output("print(math.sqrt(16), math.fmod(7, 3), math.fmod(-7, 3), math.modf(3.5), math.tointeger(3.0), "
                    "math.tointeger(3.5))"),
             std::string("4\t1\t-1\t3\t3\tnil\n"));
    CHECK_EQ(output("print(math.type(1), math.type(1.5), math.type('1'), math.ult(1, -1), math.pi > 3.14, math.huge)"),
             std::string("integer\tfloat\tnil\ttrue\ttrue\tinf\n"));
    CHECK_EQ(num("return math.log(8, 2) + math.log(100, 10)"), 5.0);
    CHECK_EQ(text("math.randomseed(42) local a = {} for i = 1, 5 do a[i] = math.random(100) end "
                  "math.randomseed(42) for i = 1, 5 do if a[i] ~= math.random(100) then return 'differs' end end return 'same'"),
             std::string("same"));
    CHECK_EQ(text("for i = 1, 200 do local r = math.random(3, 5) if r < 3 or r > 5 or r % 1 ~= 0 then return 'bad' end end "
                  "for i = 1, 200 do local r = math.random() if r < 0 or r >= 1 then return 'bad' end end return 'ok'"),
             std::string("ok"));
    CHECK_THROWS(lua::run("return math.random(5, 1)"), lua::ErrorCode::Exception);
}

TEST(utf8AndOs)
{
    CHECK_EQ(output("print(utf8.char(72, 228, 8364), utf8.len('häh'), utf8.codepoint('ä'))"),
             std::string("Hä€\t3\t228\n"));
    CHECK_EQ(output("for p, c in utf8.codes('aé') do io.write(p, ':', c, ' ') end print()"), std::string("1:97 2:233 \n"));
    CHECK(num("return os.time()") > 1.7e9);
    CHECK_EQ(num("return os.time({year = 2000, month = 1, day = 1, hour = 0}) - os.time({year = 2000, month = 1, day = 2, hour = 0})"),
             -86400.0);
    CHECK_EQ(text("return os.date('!%Y-%m-%d %H:%M:%S', 0)"), std::string("1970-01-01 00:00:00"));
    CHECK_EQ(num("return os.date('!*t', 86400).day"), 2.0);
    CHECK(lua::run("return os.getenv('HOME')").isUndefined());
}

TEST(io)
{
    CHECK_EQ(output("io.write('a', 1, 2.5, '\\n') io.stdout:write('b'):write('c')"), std::string("a12.5\nbc"));
    lua::Context ctx;
    std::vector<std::string> lines = {"first", "42"};
    std::size_t at = 0;
    ctx.setReadLineHandler([&](std::string& line) {
        if (at == lines.size())
            return false;
        line = lines[at++];
        return true;
    });
    CHECK_EQ(ctx.eval("return io.read()").toString(), std::string("first"));
    CHECK_EQ(ctx.eval("return io.read('n') + 1").toInt(), 43);
    CHECK(ctx.eval("return io.read()").isUndefined());
    CHECK_THROWS(ctx.eval("io.lines('/etc/passwd')"), lua::ErrorCode::Exception);
}
