// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// What every optimizing pass asks about an instruction: what it reads and writes, whether a generator stops at it, whether a
// guard leaves the code there. And sets of registers.
#pragma once

#include <cstdint>
#include <vector>

#include "script/internal/vm/bytecode.hpp"
#include "opt_analysis.hpp"

namespace script {
namespace internal {
namespace vm {
namespace ssa {

inline constexpr std::uint32_t kNone = ~0u;

using Bits = opt::SmallList<std::uint64_t, 2>;  ///< a set of registers, 64 to a word
inline bool bitTest(const Bits& b, std::size_t i) { return (b[i >> 6] >> (i & 63)) & 1; }
inline bool bitTest(const std::uint64_t* b, std::size_t i) { return (b[i >> 6] >> (i & 63)) & 1; }
inline void bitSet(std::uint64_t* b, std::size_t i) { b[i >> 6] |= std::uint64_t(1) << (i & 63); }
inline void bitClear(std::uint64_t* b, std::size_t i) { b[i >> 6] &= ~(std::uint64_t(1) << (i & 63)); }
inline void bitSet(Bits& b, std::size_t i) { b[i >> 6] |= std::uint64_t(1) << (i & 63); }
inline void bitClear(Bits& b, std::size_t i) { b[i >> 6] &= ~(std::uint64_t(1) << (i & 63)); }

/// Whether a generator (or an async function) stops at the instruction, to be resumed at the one after it.
bool stops(Op op) noexcept;

/// The registers instruction `i` reads and writes, as `opt::effectsOf` says, and also those it reads that it does not
/// name (`JNotCode` looks at the `this` after the callee).
opt::Effects effects(const CodeBlock& code, std::uint32_t i);

/// Whether `JNotCode` at `i` leaves the code when the function is another: the call it guards is the plain call that follows
/// the callee's code run in place, and the guard has not failed before. That call is then not in the graph.
/// The same of `JNotGen` and the step it guards.
bool guardExits(const CodeBlock& code, std::uint32_t i);

/// Whether frames that `new` made run the function often: its returns look at `this` then.
bool constructs(const CodeBlock& code);

}  // namespace ssa
}  // namespace vm
}  // namespace internal
}  // namespace script
