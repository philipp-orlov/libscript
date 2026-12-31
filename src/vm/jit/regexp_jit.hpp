// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Native matchers for regular expressions: the instructions of a program (ecmascript/regexp_program.hpp) as machine code, with
// the same stack of choices the matcher keeps.
#pragma once

#include <string_view>

#include "script/internal/ecmascript/regexp_program.hpp"

namespace script {
namespace internal {
namespace vm {
namespace jit {

/// `regex::exec`, by the program's native matcher once it has run hot and where this build can make one. `helpers`: a helper
/// thread may make it, and matches go on without it for as long.
bool regexExec(const ecmascript::regex::Program& program, std::u16string_view input, std::size_t start, ecmascript::regex::Matcher& matcher,
               bool helpers);

/// The same by the native matcher alone, for a caller with no `CodeLimit`: 1 a match, 0 none, -1 when there is no such
/// matcher (yet) or no memory for its stack. `at` is no more than the length.
[[gnu::always_inline]] inline int regexRunAt(const ecmascript::regex::Program& program, std::u16string_view input, std::uint32_t at,
                                             ecmascript::regex::Matcher& matcher)
{
    const ecmascript::regex::NativeMatcher* const m = program.native.load(std::memory_order_acquire);
    if (BASE_UNLIKELY(!m || matcher.poll || matcher.room < program.registers))
        return -1;
    const std::uint32_t r = m->run(&matcher.frame, input.data(), std::uint32_t(input.size()), at);
    return r > 1 ? -1 : int(r);
}
/// `regexRunAt` for a caller that has not looked at the first unit.
inline int regexRun(const ecmascript::regex::Program& program, std::u16string_view input, std::uint32_t at, ecmascript::regex::Matcher& matcher)
{
    return program.refuses(input, at) ? 0 : regexRunAt(program, input, at, matcher);
}

}  // namespace jit
}  // namespace vm
}  // namespace internal
}  // namespace script
