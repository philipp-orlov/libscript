// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The bytecode compiler: the syntax tree of the shared ECMAScript parser in, a `CodeBlock` out.
#pragma once

#include "script/internal/ecmascript/ast.hpp"
#include "script/internal/vm/bytecode.hpp"

namespace script {
namespace internal {
namespace vm {

/// Compile a whole program. The block has one count, which the caller owns. Throws `Error(SyntaxError)` for what the
/// language forbids and `Error(NotSupported)` for what this core does not compile yet.
/// `typescript`: the tree came from TypeScript source (its types erased), so a stub's text is parsed again as TypeScript.
/// `captures`: what `captureNames` gave for the tree.
struct CaptureCache;
CodeBlock* compileProgram(VM& vm, const ecmascript::Node& program, std::string_view file,
                          std::shared_ptr<const std::string_view> source = nullptr, bool lazy = false, bool typescript = false,
                          CaptureCache* captures = nullptr);

/// The part of the compile that reads only the tree: which names each nested function takes from the code around it. It may
/// run on any thread. The result has views of the tree's names.
std::shared_ptr<CaptureCache> captureNames(const ecmascript::Node& program);

/// Compile the body of a stub (`CodeBlock::kLazy`) in place: the text is parsed again from `source` (as TypeScript, its
/// types erased, when the program was TypeScript). Throws what `compileProgram` throws. `lazy` false compiles the functions
/// inside it too, for an image of the whole text.
void compileLazy(VM& vm, CodeBlock* stub, bool lazy = true);

/// A stub (`CodeBlock::kLazy`, `kBuiltin`) for a function of the engine written in JavaScript: `text`, which must
/// outlive the VM, is one strict function expression, compiled at the first call. A function made of the stub is given
/// one box for each name in `upvalNames`, in that order. The caller owns the one count.
CodeBlock* lazyBuiltin(VM& vm, std::string_view text, std::shared_ptr<const String> file, std::string_view name,
                       std::uint32_t length, std::uint16_t nparams, const std::vector<std::u16string>& upvalNames);

/// Compile the text of a direct `eval` as a function that reads the caller's variables `names` through upvalues: upvalue `i`
/// is the box of `names[i]`, and it keeps the caller's `this`. Its result is the program's completion value.
/// `depths[i]` is the caller's scope of `names[i]` (EvalVar::depth); empty: all in one scope. `flags[i]` is
/// EvalVar::flags of `names[i]`. `home`: 1 when the caller is in a method (`super.x` is allowed), 2 when it is in a derived
/// constructor (`super()` is allowed). `lazy`: the code of an indirect `eval`, which has no caller's variables; its
/// functions that qualify are left as stubs, as a program's are.
CodeBlock* compileEval(VM& vm, const ecmascript::Node& program, std::string_view file, std::shared_ptr<const std::string_view> source,
                       const std::vector<String>& names, bool strict, std::uint8_t home = 0,
                       const std::vector<std::uint16_t>& depths = {}, const std::vector<String>& params = {},
                       const std::vector<std::uint8_t>& flags = {}, bool lazy = false);

}  // namespace vm
}  // namespace internal
}  // namespace script
