// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The constants that arm64's logical instructions hold.
#pragma once

#include <cstdint>

namespace script {
namespace internal {
namespace vm {
namespace jit {

/// The N:immr:imms field (already in place, bits 22..10) of `v` as a logical immediate, if it is one.
inline bool logicalImm(std::uint64_t v, bool wide, std::uint32_t* field) noexcept
{
    if (!wide) {
        v &= 0xFFFFFFFFull;
        v |= v << 32;
    }
    if (v == 0 || v == ~std::uint64_t(0))
        return false;
    unsigned size = 64;
    while (size > 2) {
        const unsigned half = size / 2;
        const std::uint64_t mask = (std::uint64_t(1) << half) - 1;
        if ((v & mask) != ((v >> half) & mask))
            break;
        size = half;
    }
    const std::uint64_t emask = size == 64 ? ~std::uint64_t(0) : (std::uint64_t(1) << size) - 1;
    const std::uint64_t elem = v & emask;
    const unsigned ones = unsigned(__builtin_popcountll(elem));
    const std::uint64_t run = ones == 64 ? ~std::uint64_t(0) : (std::uint64_t(1) << ones) - 1;
    for (unsigned r = 0; r < size; ++r) {
        const std::uint64_t rot = r == 0 ? elem : ((elem >> r) | (elem << (size - r))) & emask;
        if (rot != run)
            continue;
        const std::uint32_t immr = (size - r) % size;
        const std::uint32_t imms = ((~(size * 2 - 1)) & 0x3F) | (ones - 1);
        *field = (std::uint32_t(size == 64) << 22) | (immr << 16) | (imms << 10);
        return true;
    }
    return false;
}

}  // namespace jit
}  // namespace vm
}  // namespace internal
}  // namespace script
