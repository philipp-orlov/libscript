// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Doubles from and to decimal digits, for the numbers of usual size. For the others the caller asks libcore.
#pragma once

#include <cstdint>
#include <cstring>

#if defined(__aarch64__)
#include <arm_neon.h>
#endif

#include "base/platform.hpp"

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

/// For the doubles c * 2^q with 53 bits in `c`, by q + 1075 in [kLeast, kMost]: `power`, the greatest power of ten that is
/// not above 2^q, and 2^q / 10^(power + 1) as a fraction of 128 bits.
struct Scales
{
    static constexpr int kLeast = 1023 - 60, kMost = 1023 + 60;
    struct Scale
    {
        std::uint64_t high = 0, low = 0;
        std::int64_t power = 0;
    };
    Scale of[kMost - kLeast + 1] = {};
    constexpr Scales()
    {
        for (int i = kLeast; i <= kMost; ++i) {
            const int q = i - 1075, power = (q * 1262611) >> 22, t = -(power + 1);
            const int least = -(q + ((t * 1741647) >> 19) + 1);  // (0 to 4)
            const U128 v = (U128(kPowers.high[t - Powers::kLeast]) << 64 | kPowers.low[t - Powers::kLeast]) >> least;
            of[i - kLeast].high = std::uint64_t(v >> 64);
            of[i - kLeast].low = std::uint64_t(v);
            of[i - kLeast].power = power;
        }
    }
};
inline constexpr Scales kScales;

/// `digits` * 10^`exponent`. There may be zeros at the end of the digits: one at least when `zero`.
struct Decimal
{
    std::uint64_t digits;
    int exponent;
    bool zero = false;
};
/// The shortest decimal that reads back as `value`, in the range of `kScales` (R. Giulietti, "The Schubfach way to render
/// doubles").
[[gnu::noinline, gnu::cold]] inline Decimal shortestExact(double value) noexcept
{
    std::uint64_t bits;
    std::memcpy(&bits, &value, sizeof bits);
    const std::uint64_t fraction = bits & ((std::uint64_t(1) << 52) - 1);
    const std::uint64_t c = fraction | std::uint64_t(1) << 52;
    const int q = int(bits >> 52) - 1075;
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
    const bool downTens = lower <= 40 * tens, upTens = 40 * tens + 40 <= upper;
    const bool down = lower <= 4 * s, up = 4 * s + 4 <= upper;
    if (downTens != upTens)
        return {tens + upTens, k + 1};
    if (down != up)
        return {s + up, k};
    const std::uint64_t half = 4 * s + 2;
    return {s + (middle > half || (middle == half && (s & 1))), k};
}
/// The same, in few steps. With p the power of ten next above the distance of `value` to its neighbors, value / p is a
/// whole part of 16 digits and a rest. The whole part, or one more, is the answer if it is nearer to `value` than half that
/// distance; else it takes one more digit, the nearest one. What is too close to call here goes the exact way.
[[gnu::always_inline]] inline Decimal shortestPadded(double value) noexcept
{
    std::uint64_t bits;
    std::memcpy(&bits, &value, sizeof bits);
    const std::uint64_t fraction = bits & ((std::uint64_t(1) << 52) - 1);
    const Scales::Scale& scale = kScales.of[int(bits >> 52) - Scales::kLeast];
    const std::uint64_t c = fraction | std::uint64_t(1) << 52;
    const U128 quotient = U128(c) * scale.high + std::uint64_t(U128(c) * scale.low >> 64);
    const std::uint64_t rest = std::uint64_t(quotient), half = scale.high >> 1;
    // From `value` to the nearer one of the whole part and one more.
    const std::uint64_t upper = std::uint64_t(std::int64_t(rest) >> 63), away = rest ^ upper;
    // The next digit in the four highest bits, rounded.
    const std::uint64_t next = (rest >> 4) * 10 + (std::uint64_t(1) << 59);
    if (BASE_UNLIKELY(!fraction || away - half + 32 < 64 || (next << 4) + 4096 < 8192))
        return shortestExact(value);
    const std::uint64_t whole = std::uint64_t(quotient >> 64) * 10;
    return {away < half ? whole + (upper & 10) : whole + (next >> 60), int(scale.power), away < half};
}
/// The same with no zero at the end, for any `value` above zero: digits, and a power of ten in `exponent`. Zero when it is
/// out of the range of `kScales`.
inline std::uint64_t shortest(double value, int* exponent) noexcept
{
    if (!(value >= 0x1p-60 && value < 0x1p61))
        return 0;
    Decimal d = shortestPadded(value);
    for (; d.digits % 10 == 0; ++d.exponent)
        d.digits /= 10;
    *exponent = d.exponent;
    return d.digits;
}

/// The eight digits of `n`, below 10^8, one in each byte: the first digit in the lowest (little endian, as every target).
[[gnu::always_inline]] inline std::uint64_t eightDigits(std::uint32_t n) noexcept
{
    // Halves of the digits at each step: the upper one stays below, the lower one goes above it.
    const std::uint64_t fours = (std::uint64_t(n) << 32) - (std::uint64_t(n) * 109951163 >> 40) * ((std::uint64_t(10000) << 32) - 1);
    const std::uint64_t twos = (fours << 16) - ((fours * 5243 >> 19) & 0x0000007F0000007Full) * ((100 << 16) - 1);
    return (twos << 8) - ((twos * 103 >> 10) & 0x000F000F000F000Full) * ((10 << 8) - 1);
}

/// The powers of ten.
inline constexpr std::uint64_t kTens[] = {1,
                                          10,
                                          100,
                                          1000,
                                          10000,
                                          100000,
                                          1000000,
                                          10000000,
                                          100000000,
                                          1000000000,
                                          10000000000,
                                          100000000000,
                                          1000000000000,
                                          10000000000000,
                                          100000000000000,
                                          1000000000000000,
                                          10000000000000000,
                                          100000000000000000,
                                          1000000000000000000};
/// The number of decimal digits of `n`, which is below 10^19.
[[gnu::always_inline]] inline int length(std::uint64_t n) noexcept
{
    const int guess = (64 - __builtin_clzll(n | 1)) * 1233 >> 12;
    return guess + ((n | 1) >= kTens[guess] ? 1 : 0);
}

inline constexpr char kPairs[] = "0001020304050607080910111213141516171819202122232425262728293031323334353637383940414243444546474849"
                                 "5051525354555657585960616263646566676869707172737475767778798081828384858687888990919293949596979899";
/// The `count` digits of `n` at `at`, bytes.
template <class Byte>
[[gnu::always_inline]] inline void writeDigits(Byte* at, std::uint64_t n, int count) noexcept
{
    // (Two stores: a copy of two bytes into an array of a known size becomes a call of the checked `memcpy`.)
    Byte* p = at + count;
    const auto pair = [&p](std::uint32_t v) {
        p -= 2;
        p[0] = Byte(kPairs[2 * v]);
        p[1] = Byte(kPairs[2 * v + 1]);
    };
    while (n >= 100000000) {
        std::uint32_t low = std::uint32_t(n % 100000000);
        n /= 100000000;
        for (int i = 0; i < 4; ++i, low /= 100)
            pair(low % 100);
    }
    std::uint32_t m = std::uint32_t(n);
    for (; m >= 100; m /= 100)
        pair(m % 100);
    if (m >= 10)
        pair(m);
    else
        p[-1] = Byte('0' + m);
}
/// The digits of `n`, below 10^19, at `p`, with room for 8 more bytes; the end.
[[gnu::always_inline]] inline std::uint8_t* writeWhole(std::uint8_t* p, std::uint64_t n) noexcept
{
    if (n < 10) {
        *p = std::uint8_t('0' + n);
        return p + 1;
    }
    if (n < 100) {
        std::memcpy(p, kPairs + 2 * n, 2);
        return p + 2;
    }
    const int count = length(n);
    if (n < 100000000) {
        const std::uint64_t digits = (eightDigits(std::uint32_t(n)) | 0x3030303030303030ull) >> (64 - 8 * count);
        std::memcpy(p, &digits, 8);
    } else {
        writeDigits(p, n, count);
    }
    return p + count;
}
/// The sixteen digits of `n`, below 10^16, at `p`; how many there are without the zeros that end them.
[[gnu::always_inline]] inline int writeSixteen(std::uint8_t* p, std::uint64_t n) noexcept
{
    const std::uint64_t upper = n / 100000000, lower = n - upper * 100000000;
#if defined(__aarch64__)
    // As `eightDigits`, all sixteen at once.
    const uint32x2_t eights = vcreate_u32(upper | lower << 32);
    const uint32x2_t high4 = vshr_n_u32(vshrn_n_u64(vmull_n_u32(eights, 3518437209u), 32), 13);
    const uint16x4_t fours = vreinterpret_u16_u32(vsli_n_u32(high4, vmls_n_u32(eights, high4, 10000), 16));
    const uint16x4_t high2 = vshrn_n_u32(vmull_n_u16(fours, 5243), 16);
    const uint16x4_t tens = vshr_n_u16(high2, 3);
    const uint16x8_t twos = vreinterpretq_u16_u32(vaddw_u16(vshll_n_u16(vmls_n_u16(fours, tens, 100), 16), tens));
    const uint16x8_t high1 = vshrq_n_u16(vmulq_n_u16(twos, 103), 10);
    const uint8x16_t ones = vreinterpretq_u8_u16(vsliq_n_u16(high1, vmlsq_n_u16(twos, high1, 10), 8));
    vst1q_u8(p, vorrq_u8(ones, vdupq_n_u8('0')));
    const std::uint64_t some = vget_lane_u64(vreinterpret_u64_u8(vshrn_n_u16(vreinterpretq_u16_u8(vtstq_u8(ones, ones)), 4)), 0);
    return some ? 16 - (__builtin_clzll(some) >> 2) : 0;
#else
    const std::uint64_t ones[2] = {eightDigits(std::uint32_t(upper)), eightDigits(std::uint32_t(lower))};
    const std::uint64_t text[2] = {ones[0] | 0x3030303030303030ull, ones[1] | 0x3030303030303030ull};
    std::memcpy(p, text, 16);
    return ones[1] ? 16 - (__builtin_clzll(ones[1]) >> 3) : ones[0] ? 8 - (__builtin_clzll(ones[0]) >> 3) : 0;
#endif
}
/// The shortest decimal that reads back as `value`, a number in [1e-6, 2^53) that is no integer, at `p`, with room for
/// `kFractionRoom`; the end. `whole` is its integer part.
constexpr std::size_t kFractionRoom = 48;
inline std::uint8_t* writeFraction(std::uint8_t* p, double value, std::uint64_t whole) noexcept
{
    // What is before the point is `whole`: there is no integer among the decimals that read back as `value`. After it are
    // `places` digits: more than 16 only below 1.
    const Decimal d = shortestPadded(value);
    std::uint64_t n = d.digits;
    int places = -d.exponent;
    std::uint8_t* const point = writeWhole(p, whole);
    p = point + 1;
    if (places <= 16) {
        n = (n - whole * kTens[places]) * kTens[16 - places];
    } else {
        places -= 16;  // (8 at most)
        std::memset(p, '0', 8);
        p[places - 1] = std::uint8_t('0' + n / kTens[16]);
        n %= kTens[16];
        p += places;
        places = 16;
    }
    *point = '.';
    // The end is mostly known long before the digits are, and what comes next need not wait for them.
    const int used = writeSixteen(p, n), most = places - d.zero;
    if (BASE_UNLIKELY(used < most)) {
        __asm__("" : "+r"(p));  // (a jump, no choice between two numbers)
        return p + used;
    }
    return p + most;
}

}  // namespace decimal
}  // namespace internal
}  // namespace script
