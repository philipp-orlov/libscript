// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// TypeScript's own library files (third_party/typescript/lib), as part of the program.

#include <string>
#include <string_view>

#include "script/typecheck.hpp"

namespace script {
namespace {

/// A file as pieces: no compiler takes a string of two megabytes.
struct TsLib
{
    const char* name;
    const char* const* pieces;
};
#include "ts_libs.inc"

}  // namespace

std::string typecheckLibrary(std::string_view name)
{
    std::string text;
    for (const TsLib& lib : kTsLibs)
        if (name == lib.name)
            for (const char* const* piece = lib.pieces; *piece; ++piece)
                text += *piece;
    return text;
}

}  // namespace script
