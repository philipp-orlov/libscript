// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Executable memory for compiled code, of the vm core and of the typed engine: one reservation with two views of the same pages, one read-write
// for the compiler and one read-execute for running, so no page is ever writable and executable through the same mapping
// and a compile never changes the protection of code that is running. Process-wide; thread-safe.
#pragma once

#include <cstddef>
#include <cstdint>
#include <utility>

namespace script {
namespace internal {
namespace jit {

struct CodeSpan
{
    std::uint8_t* rw = nullptr;
    std::uint8_t* rx = nullptr;
    std::size_t bytes = 0;
    explicit operator bool() const noexcept { return rx != nullptr; }
};

/// The most code (bytes, all contexts together) the compiler that runs on this thread may leave in use, 0 for no limit:
/// each compile sets it from its context's `JitOptions::codeCacheLimit` (`CodeLimit`), and `allocateCode` keeps to it.
inline thread_local std::size_t codeLimit = 0;
/// Set while one compile runs; the previous limit comes back after it.
struct CodeLimit
{
    std::size_t saved;
    explicit CodeLimit(std::size_t bytes) noexcept : saved(codeLimit) { codeLimit = bytes; }
    ~CodeLimit() { codeLimit = saved; }
    CodeLimit(const CodeLimit&) = delete;
    CodeLimit& operator=(const CodeLimit&) = delete;
};
/// Whether the last `allocateCode` on this thread was refused for lack of room (the limit, or the region full): such a
/// compile is not refused for good, and is tried again later. Reading it clears it.
bool codeRoomRefused() noexcept;

/// Space for `bytes` of code, or an empty span when the region is full or this host cannot make one.
CodeSpan allocateCode(std::size_t bytes) noexcept;
void releaseCode(const CodeSpan& span) noexcept;
/// Put `bytes` of code into `span` and make it ready to run (where instructions are cached apart from data, the cache
/// is told).
/// Writes the instruction at `rx`, in code committed before.
void patchCode(std::uint8_t* rx, std::uint32_t word) noexcept;
/// Writes over the place `at` (`Asm::patchSite`), in code committed before, a jump to `to`.
void patchJump(std::uint8_t* at, const std::uint8_t* to) noexcept;
void patchJumps(std::uint8_t* rx, const std::pair<std::uint32_t, std::uint32_t>* sites, std::size_t count) noexcept;
void commitCode(const CodeSpan& span, const void* code, std::size_t bytes) noexcept;
/// Has a helper thread give memory to the pages the next code will go to (the region fills up from its start). The first
/// touch of a page is much of what it costs to put code there: the system clears the page, and maps it twice.
void prepareCode() noexcept;
/// Bytes of code space in use.
std::size_t codeInUse() noexcept;

struct CodeRegionStats
{
    std::size_t used = 0;       ///< bytes of code in use
    std::size_t holes = 0;      ///< free bytes between pieces in use (their whole pages given back to the system)
    std::size_t lost = 0;       ///< freed bytes not remembered: none, the free ranges keep themselves
    std::size_t highWater = 0;  ///< the end of the last piece in use
};
CodeRegionStats codeRegionStats() noexcept;

}  // namespace jit
/// (The vm core's code names them as its own.)
namespace vm {
namespace jit {
using namespace ::script::internal::jit;
}  // namespace jit
}  // namespace vm
}  // namespace internal
}  // namespace script
