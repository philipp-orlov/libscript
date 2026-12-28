// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The functions of a large source, read by helper threads (helpers.hpp) from its end toward its start while its parser comes
// from the start. What `PreParser` says of a function goes by the text of it alone, so it does not matter that a helper only
// guesses where one starts: the parser asks at the places where one does.
#pragma once

#include "script/internal/ecmascript/function_texts.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string_view>

namespace script {
namespace internal {
namespace ecmascript {

class SkimAhead
{
public:
    static constexpr std::size_t kLeast = std::size_t(512) << 10;  ///< a smaller source is not worth a thread

    /// Null: the source is small, or there is no helper. `least`: `ProgramFunctions::least`.
    static std::shared_ptr<SkimAhead> start(std::shared_ptr<const std::string_view> source, std::size_t least, bool checkRegExps);
    SkimAhead(std::shared_ptr<const std::string_view> source, std::size_t least, bool checkRegExps);

    /// The function that starts at this byte, if a helper has read it. The parser is there: no helper begins with that part now.
    const FunctionSummary* find(std::uint32_t start) noexcept;
    /// The parser is done: the helpers read no other part.
    void end() noexcept;

private:
    static constexpr std::size_t kPart = std::size_t(64) << 10;
    enum State : std::uint8_t
    {
        Waiting,
        Reading,
        Read,
        Left,  ///< to the parser
    };
    struct Part
    {
        std::atomic<State> state{Waiting};
        std::unique_ptr<ProgramFunctions> functions;
    };

    static void give(std::unique_ptr<std::shared_ptr<SkimAhead>> self) noexcept;
    /// Reads one part. False: there is none left.
    bool readOne();
    void read(std::size_t from, std::size_t to, ProgramFunctions& functions);

    const std::shared_ptr<const std::string_view> source_;
    const std::size_t least_;
    const bool checkRegExps_;
    const std::size_t count_;
    const std::unique_ptr<Part[]> parts_;
    std::atomic<std::size_t> next_;  ///< the parts from here on are taken
};

}  // namespace ecmascript
}  // namespace internal
}  // namespace script
