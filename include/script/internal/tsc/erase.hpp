// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// TypeScript made into what the engine's own parser reads: the types become blanks. The engine's parser does not know all
// of TypeScript's type syntax; the checker's parser does.
#pragma once

#include <optional>
#include <string>
#include <string_view>

namespace script {
namespace internal {
namespace tsc {

/// The source without its types. Lines stay lines, and columns stay but where parentheses had to be added. What makes code
/// stays as it is: enums, namespaces with values, parameter properties, "import x = y". Nothing when the source has a
/// syntax error.
///
/// With "@emitDecoratorMetadata */" in the source (`legacyDecorators`), each decorated declaration gets the decorators
/// `@__legacyMetadataTS("design:type", String)` and so on, which say what its types were.
std::optional<std::string> eraseTypes(std::string_view source, std::string_view fileName);

/// Whether the source asks for TypeScript's old decorators: with a comment, "/* @experimentalDecorators */" or
/// "/* @experimentalDecorators @emitDecoratorMetadata */", which stands for the settings of tsconfig.json. Such a source
/// goes through `eraseTypes` first, which adds the functions that the decorators need at its end.
bool legacyDecorators(std::string_view source);

}  // namespace tsc
}  // namespace internal
}  // namespace script
