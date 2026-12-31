// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The check of one script before it runs.
#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "script/diagnostic.hpp"

namespace script {
namespace internal {
namespace tsc {

/// Checks one script with TypeScript's library for ES (no DOM): its errors, as they are in `source`. `ambientDeclarations`:
/// what the host has declared. `hostGlobals`: the names on the global object; one that nothing declares is `any`.
/// True without errors.
bool checkSingleSource(std::string_view source, std::string_view fileName, const script::CheckOptions& options,
                       const std::vector<std::string>& hostGlobals, std::string_view ambientDeclarations,
                       std::vector<script::Diagnostic>& diagnostics);

}  // namespace tsc
}  // namespace internal
}  // namespace script
