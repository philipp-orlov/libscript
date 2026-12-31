// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// What the compiler needs to know of a function that it leaves to compile at its first call, kept by the function's text: a
// program that comes again with small changes (a bundle loaded anew, a template with other values) has most of its
// functions as they were, and the parser steps over those.
#pragma once

#include "script/internal/ecmascript/ast.hpp"

#include <cstdint>
#include <list>
#include <memory>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace script {
namespace internal {
namespace ecmascript {

/// What the code around a function needs to know of it: its text is stepped over, or its tree dropped, until it is first
/// called. A function or a method (no constructor) of a program in JavaScript with no direct `eval` inside.
struct FunctionSummary
{
    const NameTable* names = nullptr;  ///< the table of its names
    std::uint32_t start = 0, size = 0;  ///< where its text is
    std::uint32_t lines = 0;            ///< the line breaks in it
    Name* name = nullptr;
    bool isArrow = false, isDeclaration = false, namedExpr = false, isAsync = false, isGenerator = false;
    bool isMethod = false;      ///< a method or accessor: its text starts with `async`, `get`, `*` or its key
    bool strict = false;        ///< it starts with "use strict" (one after another directive is not looked for)
    bool usesSuper = false;     ///< `super` is in it, outside the functions inside it that have their own
    bool checked = false;       ///< it has no error that compiling it would find
    bool known = false;         ///< an earlier program has it too, and `FunctionTexts` knows it from there
    std::uint16_t nparams = 0;  ///< the parameters before a rest parameter
    std::uint16_t length = 0;   ///< the function's `length`
    /// The names it mentions and does not declare (private ones, as `#x`, too), and those that code in it binds or stores to.
    Names mentioned, stored;
};

class SkimAhead;

/// The functions of a program that are left to compile, by where they start. The text of one is parsed again when it is first
/// called, and those inside it are not.
struct ProgramFunctions
{
    NameTable names;
    std::unordered_map<std::uint32_t, FunctionSummary> functions;
    std::size_t least = 0;  ///< the bytes of a function that is left to compile
    std::shared_ptr<SkimAhead> ahead;  ///< has functions besides (skim_ahead.hpp), when the source is large
};

/// Told of each function that a parser has read and that may be left to compile (`Parser::useSink`).
class FunctionSink
{
public:
    /// The summary of `n`, whose tree the parser then drops. Null: the tree stays.
    virtual const FunctionSummary* functionRead(const Node& n) = 0;

protected:
    ~FunctionSink() = default;
};

/// The functions of the last few large programs, by their text.
class FunctionTexts
{
public:
    static constexpr std::size_t kProgramBytes = 4 * 1024;   ///< a smaller program is compiled at once
    /// So is a smaller script that the host loads: it comes once, and its functions mostly run. One from here on reports some errors
    /// when the function that has them is called.
    static constexpr std::size_t kLateBytes = 64 * 1024;
    static constexpr std::size_t kFunctionBytes = 32;        ///< likewise a smaller function
    static constexpr std::size_t kMaxSourceBytes = std::size_t(16) << 20;  ///< the most program text kept

    /// A program of `bytes`, at least `kProgramBytes`, is about to be parsed: looks through the one before it. (Most programs
    /// come once: those cost nothing.) Forgets the programs that the last few had nothing of.
    void begin(std::size_t bytes);
    /// The function that `rest`, the text from a `function` or `async function` on, starts with, if it is known.
    const FunctionSummary* find(std::string_view rest, bool isDeclaration);
    /// The program that `begin` was called for is compiled, of these functions besides those that were found.
    void keep(std::shared_ptr<const std::string_view> source, std::shared_ptr<const ProgramFunctions> functions);
    /// Forgets every program.
    void clear() noexcept;
    /// Around the parse and the compile of a program: what `find` gave stays valid between them.
    void enter() noexcept { ++users_; }
    void leave() noexcept { --users_; }
    /// A collection: the programs go once a few have passed with no new program.
    void idle() noexcept
    {
        if (!users_ && ++idle_ > 2)
            clear();
    }

private:
    static constexpr std::size_t kHashed = kFunctionBytes;  ///< the bytes of a text that name its list
    static constexpr std::size_t kAlike = 16;            ///< the longest list
    static constexpr std::size_t kMost = 1 << 15;        ///< the most functions kept
    static constexpr std::uint32_t kKept = 4;            ///< the programs that a program they have nothing of outlives

    struct Program
    {
        std::shared_ptr<const std::string_view> source;
        std::shared_ptr<const ProgramFunctions> functions;
        std::uint32_t used = 0;  ///< the last program that had something of it (`begin`)
        bool listed = false;     ///< its functions are in `functions_`
    };
    struct Known
    {
        const FunctionSummary* function;
        Program* program;
    };

    static std::uint64_t hashOf(std::string_view text) noexcept;
    void list(Program& program);
    std::list<Program>::iterator drop(std::list<Program>::iterator program) noexcept;

    std::unordered_map<std::uint64_t, std::vector<Known>> functions_;
    std::size_t count_ = 0;
    std::list<Program> programs_;
    std::uint32_t program_ = 0;
    bool late_ = false;  ///< it is one of `kLateBytes`
    std::size_t retainedBytes_ = 0;  ///< the text of `programs_`
    unsigned users_ = 0;             ///< programs being parsed and compiled
    unsigned idle_ = 0;              ///< collections since the last program
};

}  // namespace ecmascript
}  // namespace internal
}  // namespace script
