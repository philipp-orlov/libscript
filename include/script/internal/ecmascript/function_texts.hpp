// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// What the compiler needs to know of a function that it leaves to compile at its first call, kept by the function's text: a
// program that comes again with small changes (a bundle loaded anew, a template with other values) has most of its
// functions as they were, and the parser steps over those.
#pragma once

#include "script/internal/ecmascript/ast.hpp"

#include <cstdint>
#include <deque>
#include <memory>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace script {
namespace internal {
namespace ecmascript {

/// A name that functions of a program mention: one for each text.
struct MentionedName
{
    const String text;
    std::uint32_t mark = 0;  ///< the last list that took it (`CaptureCache::unique`)
};
using MentionedNames = std::vector<MentionedName*>;
using NameTable = std::deque<MentionedName>;  ///< (a name stays where it is)

/// What the code around a function needs to know of it, for a parser that steps over its text: a function of a program in
/// JavaScript, outside classes and with no direct `eval` inside.
struct FunctionSummary
{
    std::uint32_t start = 0, size = 0;  ///< where its text is
    std::uint32_t lines = 0;            ///< the line breaks in it
    String name;
    bool isArrow = false, isDeclaration = false, namedExpr = false, isAsync = false, isGenerator = false;
    std::uint16_t nparams = 0;  ///< the parameters before a rest parameter
    std::uint16_t length = 0;   ///< the function's `length`
    /// The names it mentions and does not declare, and those that code in it binds or stores to.
    MentionedNames mentioned, stored;
};

/// The functions inside the functions of a program that are left to compile, by where they start: the text of a function is
/// parsed again when it is first called, and those inside it are not.
struct InnerFunctions
{
    std::shared_ptr<NameTable> names;  ///< those of the summaries
    std::unordered_map<std::uint32_t, FunctionSummary> functions;
};

/// A function that a later program may have too.
struct FunctionText : FunctionSummary
{
    std::shared_ptr<const std::string_view> source;  ///< a program that has it
    std::shared_ptr<NameTable> names;                ///< those of the summary
    std::uint32_t used = 0;  ///< the last program that had it (`FunctionTexts::begin`)

    std::string_view text() const noexcept { return source->substr(start, size); }
};

class FunctionTexts
{
public:
    static constexpr std::size_t kProgramBytes = 64 * 1024;  ///< a smaller program is compiled at once
    static constexpr std::size_t kFunctionBytes = 128;       ///< likewise a smaller function

    /// A program of at least `kProgramBytes` is about to be parsed. Forgets what the last few programs did not have.
    void begin();
    /// It is compiled: other programs (another language, a part of one) are not to be kept.
    void end() noexcept { open_ = false; }
    /// The function that `rest`, the text from a `function` or `async function` on, starts with, if it is known.
    const FunctionText* find(std::string_view rest, bool isDeclaration);
    /// Whether to keep the function of `text`: the program before this one had one that starts like it. (Most programs
    /// come once: those cost a bit for each function.)
    bool wanted(std::string_view text);
    void add(std::unique_ptr<FunctionText> function);

private:
    static constexpr std::size_t kHashed = 64;     ///< the bytes of a text that name its list
    static constexpr std::size_t kAlike = 16;      ///< the longest list
    static constexpr std::size_t kMost = 1 << 15;  ///< the most functions kept
    static constexpr std::uint32_t kKept = 4;      ///< the programs without it that a function outlives
    static constexpr std::size_t kSeenWords = 1024;

    static std::uint64_t hashOf(std::string_view text) noexcept;

    std::unordered_map<std::uint64_t, std::vector<std::unique_ptr<FunctionText>>> functions_;
    std::size_t count_ = 0;
    std::uint32_t program_ = 0;
    bool open_ = false;
    /// A bit for each start of a function in this program and in the one before.
    std::vector<std::uint64_t> seen_, seenBefore_;
};

}  // namespace ecmascript
}  // namespace internal
}  // namespace script
