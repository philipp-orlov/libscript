// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Run by the build: writes the images of the engine's own texts (docs/compilation.md) as data for the libscript tool.
#include <cstdio>
#include <string>
#include <vector>

#include "script/script.hpp"

int main(int argc, char** argv)
{
    std::FILE* const f = argc == 2 ? std::fopen(argv[1], "wb") : nullptr;
    if (!f)
        return 1;
    script::Context ctx;
    std::string text, table = "constexpr struct { const char* name; const unsigned char* data; std::size_t size; } kImages[] = {\n";
    for (const std::string name : {"intl", "temporal", "python", "lua"}) {
        const std::vector<std::uint8_t> image = ctx.builtinImage(name);
        if (image.empty())  // (a build without the text)
            continue;
        text += "constexpr unsigned char " + name + "Image[] = {";
        for (std::size_t i = 0; i < image.size(); ++i)
            text += (i % 32 ? "" : "\n") + std::to_string(image[i]) + ",";
        text += "};\n";
        table += "    {\"" + name + "\", " + name + "Image, sizeof " + name + "Image},\n";
    }
    text += table + "    {nullptr, nullptr, 0}};\n";
    const bool whole = std::fwrite(text.data(), 1, text.size(), f) == text.size();
    return std::fclose(f) || !whole ? 1 : 0;
}
