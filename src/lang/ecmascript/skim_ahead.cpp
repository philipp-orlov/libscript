// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

#include "script/internal/ecmascript/skim_ahead.hpp"

#include "script/internal/ecmascript/preparser.hpp"
#include "script/internal/helpers.hpp"

#include <algorithm>
#include <new>
#include <string>
#include <utility>

namespace script {
namespace internal {
namespace ecmascript {

namespace {

/// Where a function may start, for a guess.
struct Guess
{
    std::size_t start = 0;
    std::size_t cursor = 0;  ///< the token that the reader starts at: a method's parameters
    enum : std::uint8_t
    {
        Nothing,
        Expression,
        Declaration,
        Method,
    } kind = Nothing;
};

bool space(char c) noexcept { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }
bool inWord(char c) noexcept
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '$';
}

/// `name(` with nothing but the indentation before it on its line, where `name` is no word of a statement.
Guess methodAt(std::string_view text, std::size_t at) noexcept
{
    while (at < text.size() && (text[at] == ' ' || text[at] == '\t'))
        ++at;
    std::size_t end = at;
    while (end < text.size() && inWord(text[end]))
        ++end;
    if (end == at || end == text.size() || text[end] != '(')
        return {};
    const std::string_view name = text.substr(at, end - at);
    for (const std::string_view word : {"if", "for", "while", "switch", "catch", "with", "return", "function", "super", "constructor"})
        if (name == word)
            return {};
    // (A call, more often than not, when the line does not end as the head of a method does.)
    const std::size_t line = std::min(text.find('\n', end), text.size());
    std::size_t last = line;
    while (last > end && space(text[last - 1]))
        --last;
    if (text[last - 1] != '{' && text[last - 1] != '}' && !(text[last - 1] == ',' && text[last - 2] == '}'))
        return {};
    return {at, end, Guess::Method};
}

/// The next `function` in [at, to) that starts an expression after `=`, `:` or `,`, or a statement.
Guess functionFrom(std::string_view text, std::size_t at, std::size_t to) noexcept
{
    constexpr std::string_view kWord = "function", kAsync = "async ";
    for (std::size_t f = text.find(kWord, at); f < to; f = text.find(kWord, f + kWord.size())) {
        if ((f && inWord(text[f - 1])) || (f + kWord.size() < text.size() && inWord(text[f + kWord.size()])))
            continue;
        std::size_t start = f;
        if (f >= at + kAsync.size() && text.compare(f - kAsync.size(), kAsync.size(), kAsync) == 0)
            start = f - kAsync.size();
        std::size_t before = start;
        while (before && space(text[before - 1]))
            --before;
        const char c = before ? text[before - 1] : ';';
        if (c == '=' || c == ':' || c == ',')
            return {start, start, Guess::Expression};
        if (c == ';' || c == '}' || c == '{' || c == '/' || c == ')')
            return {start, start, Guess::Declaration};
    }
    return {};
}

}  // namespace

SkimAhead::SkimAhead(std::shared_ptr<const std::string_view> source, std::size_t least, bool checkRegExps)
    : source_(std::move(source)), least_(least), checkRegExps_(checkRegExps), count_(source_->size() / kPart + 1),
      parts_(std::make_unique<Part[]>(count_)), next_(count_)
{}

std::shared_ptr<SkimAhead> SkimAhead::start(std::shared_ptr<const std::string_view> source, std::size_t least, bool checkRegExps)
{
    if (source->size() < kLeast)
        return nullptr;
    auto self = std::make_shared<SkimAhead>(std::move(source), least, checkRegExps);
    for (std::size_t helpers = 0; helpers < (self->source_->size() >= kLeast * 4 ? 2 : 1); ++helpers)
        give(std::make_unique<std::shared_ptr<SkimAhead>>(self));
    return self;
}

/// (One part at a time: what else the helpers are given has its turn.)
void SkimAhead::give(std::unique_ptr<std::shared_ptr<SkimAhead>> self) noexcept
{
    const auto work = [](void* context) {
        std::unique_ptr<std::shared_ptr<SkimAhead>> mine(static_cast<std::shared_ptr<SkimAhead>*>(context));
        if ((*mine)->readOne())
            give(std::move(mine));
    };
    if (giveHelper(work, self.get()))
        self.release();
}

const FunctionSummary* SkimAhead::find(std::uint32_t start) noexcept
{
    Part& part = parts_[start / kPart];
    State state = part.state.load(std::memory_order_acquire);
    if (state == Waiting && part.state.compare_exchange_strong(state, Left, std::memory_order_acq_rel, std::memory_order_acquire))
        return nullptr;
    if (state != Read)
        return nullptr;
    const auto it = part.functions->functions.find(start);
    return it != part.functions->functions.end() ? &it->second : nullptr;
}

void SkimAhead::end() noexcept
{
    next_.store(0, std::memory_order_relaxed);
}

bool SkimAhead::readOne()
{
    // (The parser is in the first part from the start.)
    std::size_t i = next_.load(std::memory_order_relaxed);
    do {
        if (i <= 1)
            return false;
    } while (!next_.compare_exchange_weak(i, i - 1, std::memory_order_relaxed));
    Part& part = parts_[--i];
    State state = Waiting;
    if (!part.state.compare_exchange_strong(state, Reading, std::memory_order_acq_rel))
        return false;
    try {
        auto functions = std::make_unique<ProgramFunctions>();
        functions->least = least_;
        // (Those inside a function that starts in this part and ends in a later one. No count: it is this that has them.)
        functions->ahead = std::shared_ptr<SkimAhead>(std::shared_ptr<void>(), this);
        read(i * kPart, std::min((i + 1) * kPart, source_->size()), *functions);
        part.functions = std::move(functions);
        part.state.store(Read, std::memory_order_release);
    } catch (const std::bad_alloc&) {
        part.state.store(Left, std::memory_order_release);
    }
    return true;
}

void SkimAhead::read(std::size_t from, std::size_t to, ProgramFunctions& functions)
{
    const std::string_view text = *source_;
    TreeMemory tree(&functions.names);
    const std::string name;
    TokenReader tokens{Lexer(text, name)};
    PreParser skim(tokens, functions, nullptr, checkRegExps_);
    std::size_t at = text.find('\n', from - 1);
    at = at < to ? at + 1 : from;
    Guess function{at, at, Guess::Expression};
    while (at < to) {
        const std::size_t line = text[at - 1] == '\n' ? at : text.find('\n', at) + 1;  // (0: none)
        if (function.kind != Guess::Nothing && function.start <= at)
            function = functionFrom(text, at, to);
        Guess guess = function;
        for (std::size_t l = line; l && l < to && (guess.kind == Guess::Nothing || l < guess.start); l = text.find('\n', l) + 1)
            if (const Guess method = methodAt(text, l); method.kind != Guess::Nothing) {
                guess = method;
                break;
            }
        if (guess.kind == Guess::Nothing)
            return;
        const FunctionSummary* known = nullptr;
        const TreeMemory::Mark before = tree.mark();
        try {
            tokens.seek(guess.cursor, 1);
            tokens.read();
            known = guess.kind == Guess::Method ? skim.readMethod(tokens, std::uint32_t(guess.start), false, false, -1, false, 0, 0)
                                                : skim.read(tokens, false, guess.kind == Guess::Declaration, false, 0, 0);
        } catch (const Error&) {
            // (of the lexer: the guess was wrong)
        }
        tree.rewind(before);
        at = known ? guess.start + known->size : guess.cursor + 1;
    }
}

}  // namespace ecmascript
}  // namespace internal
}  // namespace script
