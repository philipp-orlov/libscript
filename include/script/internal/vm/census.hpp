// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Why the vm core leaves its fast paths: counters, compiled only in a build with SCRIPT_JIT_ENV_OVERRIDE and printed at
// exit as `vmcensus <name> <count>` when SCRIPT_CENSUS is set. Elsewhere SCRIPT_VM_CENSUS(id) is nothing.
#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>

namespace script {
namespace internal {
namespace vm {

#if defined(SCRIPT_JIT_ENV_OVERRIDE)

enum class Census : std::uint8_t
{
    SlowGetProp,
    SlowPutProp,
    SlowCall,
    SlowElem,
    IcMiss,
    IcMonoToPoly,
    IcToMega,
    ChainInvalidated,
    Tier1Compiled,
    Tier2Compiled,
    Tier2Exit,
    Tier2Invalidated,
    ThrowCount,
    MergedSites,  ///< calls put in place by `mergeInline`
    ScriptCalls,  ///< calls of script functions made by the interpreter (run with SCRIPT_VM_TIER1=0 to count them all)
    CycleMinor,
    CycleOld,
    CycleFull,
    FreeDeferred,
    CycleCells,    ///< cells a cycle collection of the vm core looked at
    CycleGarbage,  ///< cells it found dead
    Scans,         ///< scans of the zero-count table
    YoungCells,    ///< young cells a scan looked at
    YoungKept,     ///< young cells that lived
    OldCells,      ///< cells that `allocCell` made
    Tier1Nanos,    ///< time in the baseline compiler
    Tier2Nanos,    ///< time in `scriptVmJitTier2`: merging, the copy's baseline code, the optimizing compiler
    Tier1Bytes,    ///< machine code the baseline compiler made
    Tier2Bytes,    ///< machine code the optimizing compilers made
    Count,
};

/// One count per `Census`; always present in such a build, printed at exit only when SCRIPT_CENSUS is set.
std::atomic<std::uint64_t>* censusCounts() noexcept;
/// The name of a counter, as printed.
const char* censusName(Census id) noexcept;

#define SCRIPT_VM_CENSUS(id) \
    (void)(script::internal::vm::censusCounts()[std::size_t(script::internal::vm::Census::id)].fetch_add(1, std::memory_order_relaxed))
#define SCRIPT_VM_CENSUS_ADD(id, n) \
    (void)(script::internal::vm::censusCounts()[std::size_t(script::internal::vm::Census::id)].fetch_add(std::uint64_t(n), std::memory_order_relaxed))

/// Adds the nanoseconds its scope takes to a counter.
struct CensusTimer
{
    Census id;
    std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
    ~CensusTimer()
    {
        censusCounts()[std::size_t(id)].fetch_add(
            std::uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count()),
            std::memory_order_relaxed);
    }
};
#define SCRIPT_VM_CENSUS_TIME(id) script::internal::vm::CensusTimer censusTimer_{script::internal::vm::Census::id}

#else

#define SCRIPT_VM_CENSUS(id) (void)0
#define SCRIPT_VM_CENSUS_ADD(id, n) (void)0
#define SCRIPT_VM_CENSUS_TIME(id) (void)0

#endif

}  // namespace vm
}  // namespace internal
}  // namespace script
