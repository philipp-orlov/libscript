// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// TypeScript's own library files (third_party/typescript/lib), as part of the program.

#include <algorithm>
#include <cstddef>
#include <iterator>
#include <string>
#include <string_view>

#include "script/typecheck.hpp"

namespace script {
namespace {

struct TsLib
{
    const char* name;
    const unsigned char* data;
    std::size_t size;
};
#include "ts_libs.inc"

}  // namespace

std::string_view typecheckLibraryView(std::string_view name) noexcept
{
    // (The table is in the order of the names.)
    const TsLib* const at = std::lower_bound(std::begin(kTsLibs), std::end(kTsLibs), name,
                                             [](const TsLib& lib, std::string_view n) { return std::string_view(lib.name) < n; });
    if (at == std::end(kTsLibs) || name != at->name)
        return {};
    return {reinterpret_cast<const char*>(at->data), at->size};
}

std::string typecheckLibrary(std::string_view name)
{
    return std::string(typecheckLibraryView(name));
}

}  // namespace script
