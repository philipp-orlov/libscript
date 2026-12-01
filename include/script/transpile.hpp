// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// JavaScript and TypeScript (with JSX) source to plain JavaScript source, for tools: a bundler, a transpiler. The
// source is parsed as `Context::compileModule` parses it (types erased, JSX made into calls), and the tree is printed
// again. The printed code does what the engine would do with the source.
#pragma once

#include <cstdint>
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
    /// The level the printer's own line breaks start at, two spaces each: for code that goes inside other code (a
    /// bundle's list of modules). Line breaks inside literals stay as they are. Not used with `minify`.
    int indent = 0;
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
    std::vector<ImportUse> importUses;};

/// Throws `script::Error` with `ErrorCode::SyntaxError` on a source that does not parse. `name` chooses JSX (a name
/// that ends in `.jsx` or `.tsx`) and appears in the error.
TranspileResult transpile(std::string_view source, std::string_view name, const TranspileOptions& options);
/// The same for a source that the caller gives away: it is freed once it is parsed, so a large source and its printed
/// code are not in memory together.
TranspileResult transpileOwned(std::string source, std::string_view name, const TranspileOptions& options);

}  // namespace script
