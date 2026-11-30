// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The image of a compiled JavaScript program: its code blocks as bytes, so that another process of the same build runs
// the program without the parser and the compiler. The functions left to compile stay stubs, and read the program's text
// when they are first called.
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "script/internal/vm/bytecode.hpp"

namespace script {
namespace internal {
namespace vm {

struct VM;

/// Append the image of `code` (a block `compileProgram` made in `vm`, not yet run) to `out`. False, with `out` as it
/// was, when the code holds what an image cannot: a direct `eval`.
bool writeImage(VM& vm, const CodeBlock& code, std::vector<std::uint8_t>& out);

/// The block of an image, with one count the caller owns. Null when the bytes are not an image of this build, or not of
/// `source` (the text `writeImage`'s program was compiled from). With `lazy`, the functions inside are read at their
/// first call (`readImageBody`): the bytes must stay as they are for as long as `vm` lives.
CodeBlock* readImage(VM& vm, const std::uint8_t* data, std::size_t size, std::string_view file,
                     std::shared_ptr<const std::string> source, bool lazy = false);

/// The body of a stub `readImage` left (`CodeBlock::imageBody`), read in place. False when the bytes do not make sense.
bool readImageBody(VM& vm, CodeBlock* stub);

}  // namespace vm
}  // namespace internal
}  // namespace script
