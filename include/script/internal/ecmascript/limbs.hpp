// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Arithmetic on runs of 64-bit limbs, the low one first: what BigInts are made of. No memory is taken here and nothing
// fails.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace script {
namespace internal {
namespace ecmascript {
namespace limbs {

using Limb = std::uint64_t;
__extension__ typedef unsigned __int128 Wide;  // __extension__: GCC and Clang have it, ISO C++ does not

/// -1, 0 or 1: `a` against `b`, both of `n` limbs.
[[gnu::always_inline]] inline int compare(const Limb* a, const Limb* b, std::size_t n) noexcept
{
    while (n-- > 0)
        if (a[n] != b[n])
            return a[n] < b[n] ? -1 : 1;
    return 0;
}

/// `out` = `a` + `b`, of `n` limbs, not zero, and `m` limbs, at most `n`: the carry out. `out` may be `a`.
[[gnu::always_inline]] inline Limb add(Limb* out, const Limb* a, std::size_t n, const Limb* b, std::size_t m) noexcept
{
    std::size_t i = 0;
#if defined(__aarch64__)
    // The carry stays in the flag, which the compiler does not do for a loop. (Volatile: the result is in memory.)
    Limb carry = 0;
    if (m) {
        Limb *to = out, x, y, u, v, pairs = m >> 1;
        const Limb *p = a, *q = b;
        __asm__ __volatile__("adds xzr, xzr, xzr\n"
                "cbz %[pairs], 2f\n"
                "1: ldp %[x], %[u], [%[p]], #16\n"
                "ldp %[y], %[v], [%[q]], #16\n"
                "sub %[pairs], %[pairs], #1\n"
                "adcs %[x], %[x], %[y]\n"
                "adcs %[u], %[u], %[v]\n"
                "stp %[x], %[u], [%[to]], #16\n"
                "cbnz %[pairs], 1b\n"
                "2: tbz %[m], #0, 3f\n"
                "ldr %[x], [%[p]]\n"
                "ldr %[y], [%[q]]\n"
                "adcs %[x], %[x], %[y]\n"
                "str %[x], [%[to]]\n"
                "3: cset %[carry], cs"
                : [p] "+&r"(p), [q] "+&r"(q), [to] "+&r"(to), [pairs] "+&r"(pairs), [x] "=&r"(x), [y] "=&r"(y), [u] "=&r"(u), [v] "=&r"(v),
                  [carry] "=&r"(carry)
                : [m] "r"(m)
                : "cc", "memory");
        i = m;
    }
#else
    Limb carry = 0;
    for (; i < m; ++i) {
        const Wide sum = Wide(a[i]) + b[i] + carry;
        out[i] = Limb(sum);
        carry = Limb(sum >> 64);
    }
#endif
    for (; i < n; ++i) {
        const Limb x = a[i] + carry;
        carry = x < carry;
        out[i] = x;
    }
    return carry;
}

/// `out` = `a` - `b`, as `add`: 1 when it is below zero (the result is then 2^(64 n) too large).
[[gnu::always_inline]] inline Limb sub(Limb* out, const Limb* a, std::size_t n, const Limb* b, std::size_t m) noexcept
{
    std::size_t i = 0;
    Limb borrow = 0;
#if defined(__aarch64__)
    if (m) {
        Limb *to = out, x, y, u, v, pairs = m >> 1;
        const Limb *p = a, *q = b;
        __asm__ __volatile__("subs xzr, xzr, xzr\n"
                "cbz %[pairs], 2f\n"
                "1: ldp %[x], %[u], [%[p]], #16\n"
                "ldp %[y], %[v], [%[q]], #16\n"
                "sub %[pairs], %[pairs], #1\n"
                "sbcs %[x], %[x], %[y]\n"
                "sbcs %[u], %[u], %[v]\n"
                "stp %[x], %[u], [%[to]], #16\n"
                "cbnz %[pairs], 1b\n"
                "2: tbz %[m], #0, 3f\n"
                "ldr %[x], [%[p]]\n"
                "ldr %[y], [%[q]]\n"
                "sbcs %[x], %[x], %[y]\n"
                "str %[x], [%[to]]\n"
                "3: cset %[borrow], cc"
                : [p] "+&r"(p), [q] "+&r"(q), [to] "+&r"(to), [pairs] "+&r"(pairs), [x] "=&r"(x), [y] "=&r"(y), [u] "=&r"(u), [v] "=&r"(v),
                  [borrow] "=&r"(borrow)
                : [m] "r"(m)
                : "cc", "memory");
        i = m;
    }
#else
    for (; i < m; ++i) {
        const Limb x = a[i] - b[i];
        const Limb under = a[i] < b[i];
        out[i] = x - borrow;
        borrow = under | (x < borrow);
    }
#endif
    for (; i < n; ++i) {
        const Limb x = a[i];
        out[i] = x - borrow;
        borrow = x < borrow;
    }
    return borrow;
}

/// `out` = `out` * `keep` + `y` * `by`, of `n` limbs, with `keep` 0 or 1 (known when this is compiled): the limb carried out.
template <bool keep>
[[gnu::always_inline]] inline Limb mulRow(Limb* out, const Limb* y, std::size_t n, Limb by) noexcept
{
    Limb carry = 0;
#if defined(__aarch64__)
    // Four limbs at a time, then two, in two chains of carries: the compiler makes one of both, which waits on itself at
    // each limb.
    for (; n >= 4; n -= 4, y += 4, out += 4) {
        Limb y0, y1, y2, y3, h0, h1, h2, h3;
        __asm__("ldp %[y0], %[y1], [%[y]]\n"
                "ldp %[y2], %[y3], [%[y], #16]\n"
                "umulh %[h0], %[y0], %[by]\n"
                "mul %[y0], %[y0], %[by]\n"
                "umulh %[h1], %[y1], %[by]\n"
                "mul %[y1], %[y1], %[by]\n"
                "umulh %[h2], %[y2], %[by]\n"
                "mul %[y2], %[y2], %[by]\n"
                "umulh %[h3], %[y3], %[by]\n"
                "mul %[y3], %[y3], %[by]\n"
                "adds %[y0], %[y0], %[carry]\n"
                "adcs %[y1], %[y1], %[h0]\n"
                "adcs %[y2], %[y2], %[h1]\n"
                "adcs %[y3], %[y3], %[h2]\n"
                "adc %[carry], %[h3], xzr\n"
                : [y0] "=&r"(y0), [y1] "=&r"(y1), [y2] "=&r"(y2), [y3] "=&r"(y3), [h0] "=&r"(h0), [h1] "=&r"(h1), [h2] "=&r"(h2),
                  [h3] "=&r"(h3), [carry] "+&r"(carry)
                : [by] "r"(by), [y] "r"(y), "m"(*reinterpret_cast<const Limb(*)[4]>(y))
                : "cc");
        if constexpr (keep)
            __asm__("ldp %[h0], %[h1], [%[out]]\n"
                    "ldp %[h2], %[h3], [%[out], #16]\n"
                    "adds %[y0], %[y0], %[h0]\n"
                    "adcs %[y1], %[y1], %[h1]\n"
                    "adcs %[y2], %[y2], %[h2]\n"
                    "adcs %[y3], %[y3], %[h3]\n"
                    "adc %[carry], %[carry], xzr\n"
                    : [y0] "+&r"(y0), [y1] "+&r"(y1), [y2] "+&r"(y2), [y3] "+&r"(y3), [h0] "=&r"(h0), [h1] "=&r"(h1), [h2] "=&r"(h2),
                      [h3] "=&r"(h3), [carry] "+&r"(carry)
                    : [out] "r"(out), "m"(*reinterpret_cast<const Limb(*)[4]>(out))
                    : "cc");
        out[0] = y0, out[1] = y1, out[2] = y2, out[3] = y3;
    }
    if (n >= 2) {
        Limb y0, y1, h0, h1;
        __asm__("ldp %[y0], %[y1], [%[y]]\n"
                "umulh %[h0], %[y0], %[by]\n"
                "mul %[y0], %[y0], %[by]\n"
                "umulh %[h1], %[y1], %[by]\n"
                "mul %[y1], %[y1], %[by]\n"
                "adds %[y0], %[y0], %[carry]\n"
                "adcs %[y1], %[y1], %[h0]\n"
                "adc %[carry], %[h1], xzr\n"
                : [y0] "=&r"(y0), [y1] "=&r"(y1), [h0] "=&r"(h0), [h1] "=&r"(h1), [carry] "+&r"(carry)
                : [by] "r"(by), [y] "r"(y), "m"(*reinterpret_cast<const Limb(*)[2]>(y))
                : "cc");
        if constexpr (keep)
            __asm__("ldp %[h0], %[h1], [%[out]]\n"
                    "adds %[y0], %[y0], %[h0]\n"
                    "adcs %[y1], %[y1], %[h1]\n"
                    "adc %[carry], %[carry], xzr\n"
                    : [y0] "+&r"(y0), [y1] "+&r"(y1), [h0] "=&r"(h0), [h1] "=&r"(h1), [carry] "+&r"(carry)
                    : [out] "r"(out), "m"(*reinterpret_cast<const Limb(*)[2]>(out))
                    : "cc");
        out[0] = y0, out[1] = y1;
        n -= 2, y += 2, out += 2;
    }
#endif
    for (std::size_t i = 0; i < n; ++i) {
        const Wide sum = Wide(by) * y[i] + (keep ? out[i] : 0) + carry;
        out[i] = Limb(sum);
        carry = Limb(sum >> 64);
    }
    return carry;
}

/// `out` = `out` * `keep` + `y` * `x`, of `m` limbs and four: `out` has m + 4, of which the last four are only written. What
/// is not yet finished stays in registers, so that no limb is read back right after it was written.
template <bool keep>
[[gnu::always_inline]] inline void mulBlock(Limb* out, const Limb* y, std::size_t m, const Limb* x) noexcept
{
    const Limb x0 = x[0], x1 = x[1], x2 = x[2], x3 = x[3];
    Limb a0 = 0, a1 = 0, a2 = 0, a3 = 0;
    for (std::size_t j = 0; j < m; ++j) {
        const Limb by = y[j], was = keep ? out[j] : 0;
        const Limb l0 = x0 * by, l1 = x1 * by, l2 = x2 * by, l3 = x3 * by;
        const Limb h0 = Limb((Wide(x0) * by) >> 64), h1 = Limb((Wide(x1) * by) >> 64), h2 = Limb((Wide(x2) * by) >> 64),
                   h3 = Limb((Wide(x3) * by) >> 64);
        Limb a4;
#if defined(__aarch64__)
        __asm__("adds %[a0], %[a0], %[was]\n"
                "adcs %[a1], %[a1], %[h0]\n"
                "adcs %[a2], %[a2], %[h1]\n"
                "adcs %[a3], %[a3], %[h2]\n"
                "adc %[a4], %[h3], xzr\n"
                "adds %[a0], %[a0], %[l0]\n"
                "adcs %[a1], %[a1], %[l1]\n"
                "adcs %[a2], %[a2], %[l2]\n"
                "adcs %[a3], %[a3], %[l3]\n"
                "adc %[a4], %[a4], xzr"
                : [a0] "+&r"(a0), [a1] "+&r"(a1), [a2] "+&r"(a2), [a3] "+&r"(a3), [a4] "=&r"(a4)
                : [was] "rZ"(was), [h0] "r"(h0), [h1] "r"(h1), [h2] "r"(h2), [h3] "r"(h3), [l0] "r"(l0), [l1] "r"(l1), [l2] "r"(l2),
                  [l3] "r"(l3)
                : "cc");
#else
        Wide s = Wide(a0) + was + l0;
        a0 = Limb(s);
        s = Wide(a1) + h0 + l1 + Limb(s >> 64);
        a1 = Limb(s);
        s = Wide(a2) + h1 + l2 + Limb(s >> 64);
        a2 = Limb(s);
        s = Wide(a3) + h2 + l3 + Limb(s >> 64);
        a3 = Limb(s);
        a4 = h3 + Limb(s >> 64);
#endif
        out[j] = a0;
        a0 = a1, a1 = a2, a2 = a3, a3 = a4;
    }
    out[m] = a0, out[m + 1] = a1, out[m + 2] = a2, out[m + 3] = a3;
}

/// `out` = `x` * `y`, of `n` and `m` limbs, neither zero; `out` has n + m, and is neither of them.
[[gnu::always_inline]] inline void mul(Limb* out, const Limb* x, std::size_t n, const Limb* y, std::size_t m) noexcept
{
    std::size_t i = 0;
    if (n >= 4) {
        mulBlock<false>(out, y, m, x);
        for (i = 4; i + 4 <= n; i += 4)
            mulBlock<true>(out + i, y, m, x + i);
    } else {
        out[m] = mulRow<false>(out, y, m, x[0]);
        i = 1;
    }
    for (; i < n; ++i)
        out[i + m] = mulRow<true>(out + i, y, m, x[i]);
}

/// The high `n` limbs of `x` * `y`, both of `n` limbs, 4 at least, or one less: most of what lies below them is left out.
/// They are written behind the first `n` of `out`, which has 2 n.
[[gnu::always_inline]] inline void mulHigh(Limb* out, const Limb* x, const Limb* y, std::size_t n) noexcept
{
    // Every product of a column from the (n - 2)th on is there: those before add less than n of the (n - 1)th.
    const std::size_t base = n > 5 ? n - 5 : 0;
    mulBlock<false>(out + base, y + base, n - base, x);
    std::size_t i = 4;
    for (; i + 4 <= n; i += 4) {
        const std::size_t from = i < base ? base - i : 0;
        mulBlock<true>(out + i + from, y + from, n - from, x + i);
    }
    for (; i < n; ++i) {
        const std::size_t from = i < base ? base - i : 0;
        out[i + n] = mulRow<true>(out + i + from, y + from, n - from, x[i]);
    }
}

/// The low n + 1 limbs of `x` * `y`, both of `n` limbs, 4 at least; `out` has room for n + 5.
[[gnu::always_inline]] inline void mulLow(Limb* out, const Limb* x, const Limb* y, std::size_t n) noexcept
{
    mulBlock<false>(out, y, n, x);
    std::size_t i = 4;
    for (; i + 4 <= n; i += 4)
        mulBlock<true>(out + i, y, n + 1 - i, x + i);
    for (; i < n; ++i)
        mulRow<true>(out + i, y, n + 1 - i, x[i]);
}

/// `out` = `x` * `x`, of `n` limbs, not zero; `out` has 2 n, and is not `x`.
[[gnu::always_inline]] inline void square(Limb* out, const Limb* x, std::size_t n) noexcept
{
    // The products of two different limbs once, then twice their sum and the squares.
    if (n > 1) {
        out[n] = mulRow<false>(out + 1, x + 1, n - 1, x[0]);
        for (std::size_t i = 1; i + 1 < n; ++i)
            out[n + i] = mulRow<true>(out + 2 * i + 1, x + i + 1, n - 1 - i, x[i]);
    }
    out[0] = 0;
    out[2 * n - 1] = 0;
    Limb carry = 0, shifted = 0;
    for (std::size_t i = 0; i < n; ++i) {
        const Wide s = Wide(x[i]) * x[i];
        const Limb low = out[2 * i], high = out[2 * i + 1];
        const Wide a = Wide((low << 1) | shifted) + Limb(s) + carry;
        const Wide b = Wide((high << 1) | (low >> 63)) + Limb(s >> 64) + Limb(a >> 64);
        shifted = high >> 63;
        out[2 * i] = Limb(a);
        out[2 * i + 1] = Limb(b);
        carry = Limb(b >> 64);
    }
}

/// `w` += `y` * `x`: `y` of N limbs, 2, 4, 6, 8 or 10, and `w`, of N + 2, all in registers.
template <std::size_t N>
[[gnu::always_inline]] inline void addRow(Limb* w, const Limb* y, Limb x) noexcept
{
#if defined(__aarch64__)
    // The low halves of the products in one chain of carries, then the high ones, a limb up.
#define SCRIPT_ROW_A0 "ldp x6, x7, [%[y]]\n"
#define SCRIPT_ROW_A1 "ldp x8, x9, [%[y], #16]\n"
#define SCRIPT_ROW_A2 "ldp x10, x11, [%[y], #32]\n"
#define SCRIPT_ROW_A3 "ldp x12, x13, [%[y], #48]\n"
#define SCRIPT_ROW_A4 "ldp x14, x15, [%[y], #64]\n"
#define SCRIPT_ROW_B0(op) op " x6, x6, %[x]\n" op " x7, x7, %[x]\n"
#define SCRIPT_ROW_B1(op) op " x8, x8, %[x]\n" op " x9, x9, %[x]\n"
#define SCRIPT_ROW_B2(op) op " x10, x10, %[x]\n" op " x11, x11, %[x]\n"
#define SCRIPT_ROW_B3(op) op " x12, x12, %[x]\n" op " x13, x13, %[x]\n"
#define SCRIPT_ROW_B4(op) op " x14, x14, %[x]\n" op " x15, x15, %[x]\n"
    if constexpr (N == 2)
        __asm__(SCRIPT_ROW_A0 SCRIPT_ROW_B0("mul")
                "adds %[w0], %[w0], x6\nadcs %[w1], %[w1], x7\nadcs %[w2], %[w2], xzr\nadc %[w3], %[w3], xzr\n"
                SCRIPT_ROW_A0 SCRIPT_ROW_B0("umulh")
                "adds %[w1], %[w1], x6\nadcs %[w2], %[w2], x7\nadc %[w3], %[w3], xzr"
                : [w0] "+&r"(w[0]), [w1] "+&r"(w[1]), [w2] "+&r"(w[2]), [w3] "+&r"(w[3])
                : [y] "r"(y), [x] "r"(x), "m"(*reinterpret_cast<const Limb(*)[N]>(y)) : "cc", "x6", "x7");
    if constexpr (N == 4)
        __asm__(SCRIPT_ROW_A0 SCRIPT_ROW_A1 SCRIPT_ROW_B0("mul") SCRIPT_ROW_B1("mul")
                "adds %[w0], %[w0], x6\nadcs %[w1], %[w1], x7\nadcs %[w2], %[w2], x8\nadcs %[w3], %[w3], x9\n"
                "adcs %[w4], %[w4], xzr\nadc %[w5], %[w5], xzr\n"
                SCRIPT_ROW_A0 SCRIPT_ROW_A1 SCRIPT_ROW_B0("umulh") SCRIPT_ROW_B1("umulh")
                "adds %[w1], %[w1], x6\nadcs %[w2], %[w2], x7\nadcs %[w3], %[w3], x8\nadcs %[w4], %[w4], x9\n"
                "adc %[w5], %[w5], xzr"
                : [w0] "+&r"(w[0]), [w1] "+&r"(w[1]), [w2] "+&r"(w[2]), [w3] "+&r"(w[3]), [w4] "+&r"(w[4]), [w5] "+&r"(w[5])
                : [y] "r"(y), [x] "r"(x), "m"(*reinterpret_cast<const Limb(*)[N]>(y)) : "cc", "x6", "x7", "x8", "x9");
    if constexpr (N == 6)
        __asm__(SCRIPT_ROW_A0 SCRIPT_ROW_A1 SCRIPT_ROW_A2 SCRIPT_ROW_B0("mul") SCRIPT_ROW_B1("mul") SCRIPT_ROW_B2("mul")
                "adds %[w0], %[w0], x6\nadcs %[w1], %[w1], x7\nadcs %[w2], %[w2], x8\nadcs %[w3], %[w3], x9\n"
                "adcs %[w4], %[w4], x10\nadcs %[w5], %[w5], x11\nadcs %[w6], %[w6], xzr\nadc %[w7], %[w7], xzr\n"
                SCRIPT_ROW_A0 SCRIPT_ROW_A1 SCRIPT_ROW_A2 SCRIPT_ROW_B0("umulh") SCRIPT_ROW_B1("umulh") SCRIPT_ROW_B2("umulh")
                "adds %[w1], %[w1], x6\nadcs %[w2], %[w2], x7\nadcs %[w3], %[w3], x8\nadcs %[w4], %[w4], x9\n"
                "adcs %[w5], %[w5], x10\nadcs %[w6], %[w6], x11\nadc %[w7], %[w7], xzr"
                : [w0] "+&r"(w[0]), [w1] "+&r"(w[1]), [w2] "+&r"(w[2]), [w3] "+&r"(w[3]), [w4] "+&r"(w[4]), [w5] "+&r"(w[5]),
                  [w6] "+&r"(w[6]), [w7] "+&r"(w[7])
                : [y] "r"(y), [x] "r"(x), "m"(*reinterpret_cast<const Limb(*)[N]>(y)) : "cc", "x6", "x7", "x8", "x9", "x10", "x11");
    if constexpr (N == 8)
        __asm__(SCRIPT_ROW_A0 SCRIPT_ROW_A1 SCRIPT_ROW_A2 SCRIPT_ROW_A3
                SCRIPT_ROW_B0("mul") SCRIPT_ROW_B1("mul") SCRIPT_ROW_B2("mul") SCRIPT_ROW_B3("mul")
                "adds %[w0], %[w0], x6\nadcs %[w1], %[w1], x7\nadcs %[w2], %[w2], x8\nadcs %[w3], %[w3], x9\n"
                "adcs %[w4], %[w4], x10\nadcs %[w5], %[w5], x11\nadcs %[w6], %[w6], x12\nadcs %[w7], %[w7], x13\n"
                "adcs %[w8], %[w8], xzr\nadc %[w9], %[w9], xzr\n"
                SCRIPT_ROW_A0 SCRIPT_ROW_A1 SCRIPT_ROW_A2 SCRIPT_ROW_A3
                SCRIPT_ROW_B0("umulh") SCRIPT_ROW_B1("umulh") SCRIPT_ROW_B2("umulh") SCRIPT_ROW_B3("umulh")
                "adds %[w1], %[w1], x6\nadcs %[w2], %[w2], x7\nadcs %[w3], %[w3], x8\nadcs %[w4], %[w4], x9\n"
                "adcs %[w5], %[w5], x10\nadcs %[w6], %[w6], x11\nadcs %[w7], %[w7], x12\nadcs %[w8], %[w8], x13\n"
                "adc %[w9], %[w9], xzr"
                : [w0] "+&r"(w[0]), [w1] "+&r"(w[1]), [w2] "+&r"(w[2]), [w3] "+&r"(w[3]), [w4] "+&r"(w[4]), [w5] "+&r"(w[5]),
                  [w6] "+&r"(w[6]), [w7] "+&r"(w[7]), [w8] "+&r"(w[8]), [w9] "+&r"(w[9])
                : [y] "r"(y), [x] "r"(x), "m"(*reinterpret_cast<const Limb(*)[N]>(y)) : "cc", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13");
    if constexpr (N == 10)
        __asm__(SCRIPT_ROW_A0 SCRIPT_ROW_A1 SCRIPT_ROW_A2 SCRIPT_ROW_A3 SCRIPT_ROW_A4
                SCRIPT_ROW_B0("mul") SCRIPT_ROW_B1("mul") SCRIPT_ROW_B2("mul") SCRIPT_ROW_B3("mul") SCRIPT_ROW_B4("mul")
                "adds %[w0], %[w0], x6\nadcs %[w1], %[w1], x7\nadcs %[w2], %[w2], x8\nadcs %[w3], %[w3], x9\n"
                "adcs %[w4], %[w4], x10\nadcs %[w5], %[w5], x11\nadcs %[w6], %[w6], x12\nadcs %[w7], %[w7], x13\n"
                "adcs %[w8], %[w8], x14\nadcs %[w9], %[w9], x15\nadcs %[wa], %[wa], xzr\nadc %[wb], %[wb], xzr\n"
                SCRIPT_ROW_A0 SCRIPT_ROW_A1 SCRIPT_ROW_A2 SCRIPT_ROW_A3 SCRIPT_ROW_A4
                SCRIPT_ROW_B0("umulh") SCRIPT_ROW_B1("umulh") SCRIPT_ROW_B2("umulh") SCRIPT_ROW_B3("umulh") SCRIPT_ROW_B4("umulh")
                "adds %[w1], %[w1], x6\nadcs %[w2], %[w2], x7\nadcs %[w3], %[w3], x8\nadcs %[w4], %[w4], x9\n"
                "adcs %[w5], %[w5], x10\nadcs %[w6], %[w6], x11\nadcs %[w7], %[w7], x12\nadcs %[w8], %[w8], x13\n"
                "adcs %[w9], %[w9], x14\nadcs %[wa], %[wa], x15\nadc %[wb], %[wb], xzr"
                : [w0] "+&r"(w[0]), [w1] "+&r"(w[1]), [w2] "+&r"(w[2]), [w3] "+&r"(w[3]), [w4] "+&r"(w[4]), [w5] "+&r"(w[5]),
                  [w6] "+&r"(w[6]), [w7] "+&r"(w[7]), [w8] "+&r"(w[8]), [w9] "+&r"(w[9]), [wa] "+&r"(w[10]), [wb] "+&r"(w[11])
                : [y] "r"(y), [x] "r"(x), "m"(*reinterpret_cast<const Limb(*)[N]>(y)) : "cc", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15");
#else
    Limb carry = 0;
    for (std::size_t i = 0; i < N; ++i) {
        const Wide sum = Wide(y[i]) * x + w[i] + carry;
        w[i] = Limb(sum);
        carry = Limb(sum >> 64);
    }
    w[N] += carry;
    w[N + 1] += w[N] < carry;
#endif
}

/// What makes remainders by one modulus of n limbs, 2 to 10, quick.
struct Folds
{
    static constexpr std::size_t kMost = 10;
    int shift = 0;                     ///< the zero bits above the modulus
    Limb inverse = 0;                  ///< 2^127 / (the first 64 bits of the modulus + 1)
    Limb m[kMost] = {};                ///< the modulus
    Limb less[kMost + 1] = {};         ///< 2^(64 (n + 1)) less the modulus
    Limb less32[kMost + 1] = {};       ///< the same, less 32 times the modulus
    Limb powers[kMost][kMost] = {};    ///< 2^(64 (n + i)) mod the modulus
};

/// `w`, of n + 2 limbs and below (n + 2) 2^64 times the modulus, mod the modulus into its first n limbs.
template <std::size_t n>
[[gnu::always_inline]] inline void foldEnd(const Folds& k, Limb* w) noexcept
{
    constexpr std::size_t N = (n + 1) & ~std::size_t(1);
    // A quotient from the first 64 bits `w` can have: at most 256 too low (a multiple of 32, for one limb to hold it).
    const int s = k.shift;
    const Limb head = s <= 4 ? (w[n] >> (4 - s)) | (w[n + 1] << 1 << (59 + s)) : (w[n - 1] >> (68 - s)) | (w[n] << (s - 4));
    const Limb q = Limb((Wide(head) * k.inverse) >> 64);
    addRow<N>(w, k.less32, q);
    if (N == n)
        w[n] += q * k.less32[n];
    // The same again, for what is below 256 times the modulus: exact, or one too low.
    const Limb next = s <= 8 ? (w[n - 1] >> (8 - s)) | (w[n] << 1 << (55 + s)) : (w[n - 2] >> (72 - s)) | (w[n - 1] << (s - 8));
    const Limb r = Limb((Wide(next) * k.inverse) >> 64) >> 55;
    addRow<N>(w, k.less, r);
    if (N == n)
        w[n] += r * k.less[n];
    Limb t[n];
    const Limb under = sub(t, w, n, k.m, n);
    const bool keep = under > w[n];
    for (std::size_t i = 0; i < n; ++i)
        w[i] = keep ? w[i] : t[i];
}

/// `out` = `x` mod the modulus, `x` of `len` limbs, more than n and at most 2 n.
template <std::size_t n>
[[gnu::always_inline]] inline void fold(const Folds& k, const Limb* x, std::size_t len, Limb* out) noexcept
{
    constexpr std::size_t N = (n + 1) & ~std::size_t(1);
    Limb w[N + 2];
#pragma GCC unroll 12
    for (std::size_t i = 0; i < N + 2; ++i)
        w[i] = i < n ? x[i] : 0;
    if (len == 2 * n) {
#pragma GCC unroll 12
        for (std::size_t i = 0; i < n; ++i)
            addRow<N>(w, k.powers[i], x[n + i]);
    } else {
        for (std::size_t i = 0; i < len - n; ++i)
            addRow<N>(w, k.powers[i], x[n + i]);
    }
    foldEnd<n>(k, w);
#pragma GCC unroll 12
    for (std::size_t i = 0; i < n; ++i)
        out[i] = w[i];
}
/// `k` for the modulus `m`, of n limbs, whose last is not zero.
template <std::size_t n>
inline void foldsOf(Folds& k, const Limb* m) noexcept
{
    constexpr std::size_t N = (n + 1) & ~std::size_t(1);
    k.shift = __builtin_clzll(m[n - 1]);
    const Limb first = (m[n - 1] << k.shift) | (m[n - 2] >> 1 >> (63 - k.shift));
    k.inverse = Limb((Wide(1) << 127) / (Wide(first) + 1));
    const Limb zero[n + 1] = {};
    Limb by32[n + 1] = {};
    for (std::size_t i = 0; i < n; ++i) {
        k.m[i] = m[i];
        by32[i] |= m[i] << 5;
        by32[i + 1] = m[i] >> 59;
    }
    sub(k.less, zero, n + 1, m, n);
    sub(k.less32, zero, n + 1, by32, n + 1);
    Limb w[N + 2] = {};
    w[n] = 1;
    for (std::size_t i = 0; i < n; ++i) {
        foldEnd<n>(k, w);
        w[n] = 0;
        for (std::size_t j = 0; j < N; ++j)
            k.powers[i][j] = j < n ? w[j] : 0;
        for (std::size_t j = N + 1; j > 0; --j)
            w[j] = j <= n ? w[j - 1] : 0;
        w[0] = 0;
    }
}

/// `out` = `x` * `y`, both of n limbs, an even number up to 10, with what is not finished in registers.
template <std::size_t n>
[[gnu::always_inline]] inline void mulRows(Limb* out, const Limb* x, const Limb* y) noexcept
{
    Limb w[n + 2] = {};
#pragma GCC unroll 12
    for (std::size_t i = 0; i < n; ++i) {
        addRow<n>(w, y, x[i]);
        out[i] = w[0];
#pragma GCC unroll 12
        for (std::size_t j = 0; j <= n; ++j)
            w[j] = w[j + 1];
    }
#pragma GCC unroll 12
    for (std::size_t i = 0; i < n; ++i)
        out[n + i] = w[i];
}

}  // namespace limbs
}  // namespace ecmascript
}  // namespace internal
}  // namespace script
