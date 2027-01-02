// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The bytecode compiler: the syntax tree of the shared ECMAScript parser in, a `CodeBlock` out.
#pragma once

#include "script/internal/ecmascript/ast.hpp"
#include "script/internal/ecmascript/function_texts.hpp"
#include "script/internal/language.hpp"
#include "script/internal/vm/bytecode.hpp"

namespace script {
namespace internal {
namespace ecmascript {
class Parser;
}
namespace vm {

/// Makes a summary of each function that a parser reads and that is to be left to compile: its tree is dropped at once, so
/// the parser of a large program works in little memory. `functions()` goes to `compileProgram` or `compileEval`.
class FunctionNotes final : public ecmascript::FunctionSink
{
public:
    /// For `source`; there are none when it is smaller than `from`.
    explicit FunctionNotes(std::string_view source, std::size_t from = ecmascript::FunctionTexts::kLateBytes);
    explicit FunctionNotes(std::shared_ptr<ecmascript::ProgramFunctions> functions) : functions_(std::move(functions)) {}
    /// The table for the names of the program's tree (`TreeMemory`), as its functions are parsed again later. Null: any.
    ecmascript::NameTable* names() const noexcept { return functions_ ? &functions_->names : nullptr; }
    /// Watches `parser`, about to read the source.
    void watch(ecmascript::Parser& parser);
    const ecmascript::FunctionSummary* functionRead(const ecmascript::Node& n) override;
    const std::shared_ptr<ecmascript::ProgramFunctions>& functions() const noexcept { return functions_; }

private:
    std::shared_ptr<ecmascript::ProgramFunctions> functions_;  ///< null: there is nothing to note
};

/// Compile a whole program. The block has one count, which the caller owns. Throws `Error(SyntaxError)` for what the
/// language forbids and `Error(NotSupported)` for what this core does not compile yet.
/// `typescript`: the tree came from TypeScript source (its types erased), so a stub's text is parsed again as TypeScript.
CodeBlock* compileProgram(VM& vm, const ecmascript::Node& program, std::string_view file,
                          std::shared_ptr<const std::string_view> source = nullptr, bool lazy = false, bool typescript = false, bool hostScope = false,
                          std::shared_ptr<ecmascript::ProgramFunctions> functions = nullptr);

/// A source, or a function compiled by itself, from here on has its tree in blocks of huge pages (`TreeMemory::large`).
inline constexpr std::size_t kLargeSourceBytes = std::size_t(1) << 20;

/// Compile the body of a stub (`CodeBlock::kLazy`) in place: the text is parsed again from `source` (as TypeScript, its
/// types erased, when the program was TypeScript). Throws what `compileProgram` throws. `lazy` false compiles the functions
/// inside it too, for an image of the whole text.
void compileLazy(VM& vm, CodeBlock* stub, bool lazy = true);

/// A stub (`CodeBlock::kLazy`, `kBuiltin`) for a function of the engine written in JavaScript: `text`, which must
/// outlive the VM, is one strict function expression, compiled at the first call. A function made of the stub is given
/// one box for each name in `upvalNames`, in that order. The caller owns the one count.
CodeBlock* lazyBuiltin(VM& vm, std::string_view text, std::shared_ptr<const String> file, std::string_view name,
                       std::uint32_t length, std::uint16_t nparams, const Vec<String>& upvalNames);

/// A caller's variable that is a parameter its arguments object maps (EvalVar::mapIndex, -1: none), and the name of the
/// variable with that object.
struct EvalMapped
{
    std::int16_t index = -1;
    String margs;
};

/// Compile the text of a direct `eval` as a function that reads the caller's variables `names` through upvalues: upvalue `i`
/// is the box of `names[i]`, and it keeps the caller's `this`. Its result is the program's completion value.
/// `depths[i]` is the caller's scope of `names[i]` (EvalVar::depth); empty: all in one scope. `flags[i]` is
/// EvalVar::flags of `names[i]`. `home`: 1 when the caller is in a method (`super.x` is allowed), 2 when it is in a derived
/// constructor (`super()` is allowed). `lazy`: the code of an indirect `eval`, which has no caller's variables; its
/// functions that qualify are left as stubs, as a program's are. `mapped[i]` is of `names[i]`; it may end before them.
CodeBlock* compileEval(VM& vm, const ecmascript::Node& program, std::string_view file, std::shared_ptr<const std::string_view> source,
                       const Vec<String>& names, bool strict, std::uint8_t home = 0,
                       const Vec<std::uint16_t>& depths = {}, const Vec<String>& params = {},
                       const Vec<std::uint8_t>& flags = {}, bool lazy = false, const Vec<EvalMapped>& mapped = {},
                       std::shared_ptr<ecmascript::ProgramFunctions> functions = nullptr);

/// Compiled program unit shared by JavaScript, TypeScript, Python and Lua.
struct VmProgram : CompiledUnit
{
    CodeBlock* code = nullptr;
    VM* vm = nullptr;
    bool supportsImage = false;

    ~VmProgram() override;
    std::size_t imageSize() const noexcept override { return code ? code->code.size() * sizeof(Ins) : 0; }
    bool writeImage(std::vector<std::uint8_t>& out) const override;

    static std::shared_ptr<VmProgram> make(ContextImpl& ctx, VM& vm, Language lang, std::string_view unitName,
                                           CodeBlock* block, bool withImage = false);
};

}  // namespace vm
}  // namespace internal
}  // namespace script
