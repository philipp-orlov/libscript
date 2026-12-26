// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Doubles from and to decimal digits, for the numbers of usual size. For the others the caller asks libcore.
#pragma once

#include <cstdint>
#include <cstring>

namespace script {
namespace internal {
namespace decimal {

__extension__ typedef unsigned __int128 U128;

/// 10^e for e in [kLeast, kMost], as 128 bits with the first one set. Rounded up where they do not hold it.
struct Powers
{
    static constexpr int kLeast = -54, kMost = 55;
    std::uint64_t high[kMost - kLeast + 1] = {}, low[kMost - kLeast + 1] = {};
    constexpr Powers()
    {
        // (A power of five and one of ten have the same bits.)
        U128 five = 1;
        for (int e = 0; e <= kMost; ++e, five *= 5) {
            U128 v = five;
            while (!(v >> 127))
                v <<= 1;
            set(e, v);
            if (e == 0 || -e < kLeast)
                continue;
            // 2^b / five, the bits from the first one set: a long division, rounded up (it is never exact).
            U128 rest = 1, quotient = 0;
            while (!(quotient >> 127)) {
                rest <<= 1;
                quotient <<= 1;
                if (rest >= five) {
                    rest -= five;
                    quotient |= 1;
                }
            }
            set(-e, quotient + 1);
        }
    }
    constexpr void set(int e, U128 v)
    {
        high[e - kLeast] = std::uint64_t(v >> 64);
        low[e - kLeast] = std::uint64_t(v);
    }
};
inline constexpr Powers kPowers;

/// The double next to `w` * 10^`q`, with `w` not zero and `q` in [-27, 55] (D. Lemire, "Number parsing at a gigabyte per
/// second"; in this range the 128 bits of a power always decide).
inline double toDouble(std::uint64_t w, int q) noexcept
{
    const int lead = __builtin_clzll(w);
    w <<= lead;
    const U128 first = U128(w) * kPowers.high[q - Powers::kLeast];
    std::uint64_t high = std::uint64_t(first >> 64), low = std::uint64_t(first);
    if ((high & 0x1FF) == 0x1FF) {
        const std::uint64_t more = std::uint64_t(U128(w) * kPowers.low[q - Powers::kLeast] >> 64);
        low += more;
        high += low < more;
    }
    const int upper = int(high >> 63);
    std::uint64_t mantissa = high >> (upper + 9);
    int exponent = ((217706 * q) >> 16) + 63 + upper - lead + 1023;
    if (low <= 1 && q >= -4 && q <= 23 && (mantissa & 3) == 1 && (mantissa << (upper + 9)) == high)
        mantissa &= ~std::uint64_t(1);  // halfway between two doubles: to the even one
    mantissa = (mantissa + (mantissa & 1)) >> 1;
    if (mantissa >> 53) {
        mantissa = std::uint64_t(1) << 52;
        ++exponent;
    }
    const std::uint64_t bits = (mantissa & ((std::uint64_t(1) << 52) - 1)) | std::uint64_t(exponent) << 52;
    double d;
    std::memcpy(&d, &bits, sizeof d);
    return d;
}

/// The shortest decimal that reads back as `value`, above zero: digits, and a power of ten in
/// `exponent` (R. Giulietti, "The Schubfach way to render doubles"). Zero when the powers here do not reach.
inline std::uint64_t shortest(double value, int* exponent) noexcept
{
    std::uint64_t bits;
    std::memcpy(&bits, &value, sizeof bits);
    const std::uint64_t fraction = bits & ((std::uint64_t(1) << 52) - 1);
    const int biased = int(bits >> 52);
    if (biased < 1023 - 60 || biased > 1023 + 60)
        return 0;
    const std::uint64_t c = fraction | std::uint64_t(1) << 52;
    const int q = biased - 1075;
    const std::uint64_t odd = c & 1;
    const bool closerBelow = fraction == 0;  // a power of two: the double below it is at half the distance
    const int k = closerBelow ? (q * 1262611 - 524031) >> 22 : (q * 1262611) >> 22;
    const int h = q + ((-k * 1741647) >> 19) + 1;
    const std::uint64_t gHigh = kPowers.high[-k - Powers::kLeast], gLow = kPowers.low[-k - Powers::kLeast];
    // The upper 64 bits of the product, the last one set when anything below them is not zero.
    const auto roundToOdd = [&](std::uint64_t n) {
        const U128 y = U128(gHigh) * n + std::uint64_t(U128(gLow) * n >> 64);
        return std::uint64_t(y >> 64) | (std::uint64_t(y) > 1);
    };
    const std::uint64_t lower = roundToOdd((4 * c - 2 + closerBelow) << h) + odd;
    const std::uint64_t middle = roundToOdd((4 * c) << h);
    const std::uint64_t upper = roundToOdd((4 * c + 2) << h) - odd;
    const std::uint64_t s = middle / 4, tens = s / 10;
    std::uint64_t digits;
    *exponent = k;
    const bool downTens = lower <= 40 * tens, upTens = 40 * tens + 40 <= upper;
    const bool down = lower <= 4 * s, up = 4 * s + 4 <= upper;
    if (downTens != upTens) {
        digits = tens + upTens;
        ++*exponent;
    } else if (down != up) {
        digits = s + up;
    } else {
        const std::uint64_t half = 4 * s + 2;
        digits = s + (middle > half || (middle == half && (s & 1)));
    }
    while (digits % 10 == 0) {
        digits /= 10;
        ++*exponent;
    }
    return digits;
}

/// The number of decimal digits of `n`, which is below 10^18.
inline int length(std::uint64_t n) noexcept
{
    int count = 1;
    for (std::uint64_t next = 10; n >= next; next *= 10)
        ++count;
    return count;
}

}  // namespace decimal
}  // namespace internal
}  // namespace script
