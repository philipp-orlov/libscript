// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Lua as a configuration language: the file is a Lua chunk that returns a
// table, with loops and functions where plain data is not enough. The host
// reads the table back into C++ structs.
//
//   ./lua_config

#include <cstdio>
#include <string>
#include <vector>

#include "script/script.hpp"

namespace {

struct Backend
{
    std::string host;
    int port = 0;
    int weight = 1;
};

struct Config
{
    std::string name;
    int workers = 1;
    std::vector<std::string> tags;
    std::vector<Backend> backends;
};

const char* kConfig = R"(
-- service.lua
local base_port = 9000

local function backend(n, weight)
  return { host = 'app-' .. n .. '.internal', port = base_port + n, weight = weight or 1 }
end

local backends = {}
for n = 1, 3 do
  backends[#backends + 1] = backend(n, n == 1 and 2 or 1)
end

return {
  name     = 'checkout',
  workers  = cpu_count() * 2,
  tags     = { 'prod', 'eu-west' },
  backends = backends,
}
)";

}  // namespace

int main()
{
    script::Context::Options options;
    options.language = script::Language::Lua;
    script::Context ctx(options);
    // The configuration sees only what the host gives it.
    ctx.global().set("cpu_count", ctx.fn("cpu_count", [] { return 4; }));

    script::Value table = ctx.eval(kConfig, "service.lua");
    Config config;
    config.name = table.get("name").toString();
    config.workers = table.get("workers").toInt();
    config.tags = ctx.as<std::vector<std::string>>(table.get("tags"));
    script::Value backends = table.get("backends");
    for (std::uint32_t i = 0; i < backends.length(); ++i) {
        script::Value b = backends.get(i);
        config.backends.push_back({b.get("host").toString(), b.get("port").toInt(), b.get("weight").toInt()});
    }

    std::printf("%s: %d workers, tags", config.name.c_str(), config.workers);
    for (const std::string& tag : config.tags)
        std::printf(" %s", tag.c_str());
    std::printf("\n");
    for (const Backend& b : config.backends)
        std::printf("  %s:%d weight %d\n", b.host.c_str(), b.port, b.weight);

    // A mistake in the file names the file and the line.
    try {
        ctx.eval("return { workers = cpu_count() + nil }", "broken.lua");
    } catch (const script::Exception& e) {
        std::printf("rejected: %s\n", e.what());
    }
    return 0;
}
