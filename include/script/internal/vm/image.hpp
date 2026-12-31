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
/// first call (`readImageBody`): the bytes must stay as they are for as long as `vm` lives, and only the length of
/// `source` is checked.
CodeBlock* readImage(VM& vm, const std::uint8_t* data, std::size_t size, std::string_view file,
                     std::shared_ptr<const std::string_view> source, bool lazy = false);

/// The engine's own JavaScript texts that a host can give an image of (`script::setBuiltinImage`).
enum class BuiltinText : std::uint8_t { Intl, Temporal, Python, Lua, Count };
/// The image of `which` for every VM of the process from now on. The bytes stay for the rest of the process.
void setBuiltinImage(BuiltinText which, const std::uint8_t* data, std::size_t size);
/// The function block of the text `which`, with one count the caller owns. It is read from an image: the host's when it
/// gave one of this build and of `text`, else one the process makes at the first use and keeps. `text` must last as long
/// as the process.
CodeBlock* builtinModule(VM& vm, BuiltinText which, std::string_view text, std::string_view file, std::string_view name);
/// Append the image of that block, compiled now, to `out` (`Context::builtinImage`).
bool builtinModuleImage(VM& vm, std::string_view text, std::string_view file, std::string_view name,
                        std::vector<std::uint8_t>& out);
/// The same two for a text that is a program (the preludes of Python and Lua).
CodeBlock* builtinProgram(VM& vm, BuiltinText which, std::string_view text, std::string_view file);
bool builtinProgramImage(VM& vm, std::string_view text, std::string_view file, std::vector<std::uint8_t>& out);

/// The names and string constants of an image read with `lazy`: a block names one by its number, and each is made a key
/// at its first use. The VM keeps it (`VM::imageStrings`) for the stubs.
struct ImageStrings
{
    const std::uint8_t* image = nullptr;  ///< the image from its start: its bodies are between this and `table`
    const std::uint8_t* table = nullptr;  ///< in the image: where each string starts, then the strings; and where it ends
    const std::uint8_t* end = nullptr;
    internal::Vec<Key> keys;  ///< null until asked for
};

/// Let go of every `ImageStrings` of `vm`, at its teardown.
void releaseImageStrings(VM& vm) noexcept;

/// The name of a stub `readImage` left, for what asks before the first call (the stub's body has it; a class constructor
/// has its name from the start). Nothing for any other block.
void readImageName(VM& vm, CodeBlock* stub);

/// The body of a stub `readImage` left (`CodeBlock::imageBody`), read in place. False when the bytes do not make sense.
bool readImageBody(VM& vm, CodeBlock* stub);

}  // namespace vm
}  // namespace internal
}  // namespace script
