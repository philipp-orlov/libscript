// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// JavaScript and TypeScript (with JSX) source to plain JavaScript source, for tools: a bundler, a transpiler. The
// source is parsed as `Context::compileModule` parses it (types erased, JSX made into calls), and the tree is printed
// again. The printed code does what the engine would do with the source.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "script/context.hpp"

namespace script {

struct TranspileOptions
{
    enum class Form : std::uint8_t
    {
        /// An ES module again: `import` and `export` declarations, `import()` and `import.meta`. A source without
        /// module syntax is printed as it is.
        Module,
        /// The module as one function expression, as the engine runs it. With module syntax it is
        /// `function(__$module, <one name per import binding>)`; each binding is the namespace object of its module,
        /// and a read of an imported name reads its property (so the binding stays live). It first calls
        /// `__$module.export([name, getter, ...])` for its local exports. `import(x)` is `__$module.import(x)` and
        /// `import.meta` is `__$module.meta`. Without module syntax it is a sloppy function of `scriptParams` and
        /// then `__$module`: a CommonJS wrapper. A name the engine makes (`%default`, `%jsx`) is printed `__$name`.
        Function,
    };
    Form form = Form::Module;
    bool typescript = false;
    /// Without spaces and line breaks the code does not need.
    bool minify = false;
    /// Function form: the names a CommonJS module gets (`exports`, `require`, `module`, `__filename`, `__dirname`).
    std::vector<std::string> scriptParams;
    /// Reads of these names print as the given source text instead: a global name, or a dotted chain of property reads
    /// on one (`process.env.NODE_ENV` -> `"production"`). Not where the name is a local, nor as an assignment's target.
    std::vector<std::pair<std::string, std::string>> defines;
    /// Calls of these names, or of a property under one, print as `void 0`, with none of their arguments run
    /// (`console` -> every `console.log(...)`). Not where the name is a local.
    std::vector<std::string> drop;
    /// The level the printer's own line breaks start at, two spaces each: for code that goes inside other code (a
    /// bundle's list of modules). Line breaks inside literals stay as they are. Not used with `minify`. -1: the code of
    /// the function form starts at the left margin, as the function does.
    int indent = 0;
    /// False: `info.exports` does not say which local exports never change (`fixed` is false for all). To find them
    /// takes one more walk of the whole tree.
    bool fixedExports = true;
    /// Whether the imports whose names no code reads go, and with them the modules nothing else asks for. Not set: in
    /// TypeScript only, where they are types.
    std::optional<bool> dropUnreadImports;
};

struct TranspileResult
{
    std::string code;
    /// What `Context::compileModule` reports: requests, imports, exports.
    ModuleInfo info;
    /// The specifiers of `require("literal")` calls where `require` is not a local name, in source order, once each.
    std::vector<std::string> requireCalls;
    /// Of `requireCalls`, those made only inside a `try` or a `catch` block (not `finally`): a bundler may leave one it
    /// cannot resolve for the run, as Bun does (an optional package).
    std::vector<std::string> optionalRequires;
    /// The specifiers of `import("literal")` calls, in source order, once each.
    std::vector<std::string> dynamicImports;
    /// Function form: what the code does with each import binding, in the order of `info.imports`. `names` are the
    /// properties it reads as `binding.name`, once each; `whole` says that it also uses the binding's value some other
    /// way (passes it on, calls it, reads a computed property; every binding when the code calls `eval`). A binding
    /// with neither is never read. A bundler may leave out what a namespace that is not `whole` never reads.
    struct ImportUse
    {
        bool whole = false;
        std::vector<std::string> names;
    };
    std::vector<ImportUse> importUses;
    /// Function form of an ES module: its code in parts, in order, for a bundler that leaves out what nothing uses
    /// (tree shaking by the statement). The parts together are `code`. Empty when the code cannot be taken apart: a
    /// source without module syntax, a module that names a script parameter, a call of `eval`.
    struct Part
    {
        enum class Kind : std::uint8_t
        {
            Fixed,        ///< stays: the function's head and its end
            Effect,       ///< stays: a statement with an effect
            Declaration,  ///< only declares `declares`: needed only when a part that stays reads one of them
            Export,       ///< the entry of the local export `info.exports[exported]`: needed only when that is used
        };
        Kind kind = Kind::Fixed;
        std::uint32_t begin = 0, end = 0;  ///< its text in `code`
        std::uint32_t exported = 0;
        /// A declaration `export default binding;` of an import binding: the binding's place in `info.imports`, or
        /// -1. Its read of the binding is not in `imports` (it is in `importUses`): the default export is that
        /// binding's value, and who reads only properties of the default export reads only those of the binding.
        std::int32_t alias = -1;
        /// The names of the module's top level that it declares, and then those that it reads, as numbers below
        /// `topLevelNames`: `declares` and then `reads` of them in `partNames`, from `names` on.
        std::uint32_t names = 0, declares = 0, reads = 0;
        /// What it reads of the import bindings: as `importUses`, for this part alone.
        struct Import
        {
            std::uint32_t import = 0;
            bool whole = false;
            std::vector<std::string> names;
        };
        std::vector<Import> imports;
    };
    std::vector<Part> parts;
    std::vector<std::uint32_t> partNames;
    std::uint32_t topLevelNames = 0;};

/// Throws `script::Error` with `ErrorCode::SyntaxError` on a source that does not parse. `name` chooses JSX (a name
/// that ends in `.jsx` or `.tsx`) and appears in the error.
TranspileResult transpile(std::string_view source, std::string_view name, const TranspileOptions& options);
/// The same for a source that the caller gives away: it is freed once it is parsed, so a large source and its printed
/// code are not in memory together.
TranspileResult transpileOwned(std::string source, std::string_view name, const TranspileOptions& options);

}  // namespace script
