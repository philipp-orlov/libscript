// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The five-minute tour, in Lua: run a script, read a result, expose a
// function and a class, call back into script.
//
//   ./lua_quickstart

#include <cctype>
#include <cstdio>
#include <string>
#include <vector>

#include "script/script.hpp"

namespace {

struct Thermostat
{
    double target = 20;
    void set(double t) { target = t; }
    double get() const { return target; }
};

script::Context::Options languageOptions()
{
    script::Context::Options options;
    options.language = script::Language::Lua;
    return options;
}

}  // namespace

int main()
{
    script::Context ctx(languageOptions());

    // 1. Run some Lua and take what the chunk returns. A single expression is returned as it is.
    std::printf("6 * 7 = %d\n", ctx.eval("6 * 7").toInt());

    // 2. `print` and `io.write` go wherever the host says.
    ctx.setPrintHandler([](std::string_view text, bool) { std::fwrite(text.data(), 1, text.size(), stdout); });
    ctx.eval("for n = 1, 3 do\n"
             "  print(string.format('%d squared is %d', n, n * n))\n"
             "end\n");

    // 3. Expose a C++ function and a C++ class. Lua makes an instance with `Class.new` and calls methods with `:`.
    ctx.global().set("slugify", ctx.fn("slugify", [](std::string text) {
        for (char& c : text)
            c = c == ' ' ? '-' : char(std::tolower(static_cast<unsigned char>(c)));
        return text;
    }));
    script::Class<Thermostat>(ctx, "Thermostat")
        .constructor<>()
        .method("set", &Thermostat::set)
        .method("get", &Thermostat::get)
        .install();
    ctx.eval("thermo = Thermostat.new()\n"
             "thermo:set(21.5)\n"
             "print(slugify('Hello Embedded World'), thermo:get())\n");

    // 4. Globals persist between evaluations, so call a Lua function from C++.
    ctx.eval("function describe(readings)\n"
             "  local lo, hi = math.min(table.unpack(readings)), math.max(table.unpack(readings))\n"
             "  return #readings .. ' readings between ' .. lo .. ' and ' .. hi\n"
             "end\n");
    script::Value describe = ctx.global().get("describe");
    std::printf("%s\n", describe.call({ctx.value(std::vector<double>{19.5, 21, 22.5})}).toString().c_str());

    // 5. Errors cross the boundary with the chunk name and the line.
    try {
        ctx.eval("local function check(v)\n"
                 "  if v < 0 then error('negative reading') end\n"
                 "end\n"
                 "check(-1)\n",
                 "readings.lua");
    } catch (const script::Exception& e) {
        std::printf("caught %s\n", e.what());
    }
    return 0;
}
