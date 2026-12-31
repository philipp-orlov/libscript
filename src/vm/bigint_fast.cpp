// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// `a op b` of BigInts as compiled code calls it: an entry for each operator, which takes the two values and writes the
// result into a register of a deferred frame. Nothing runs, nothing is thrown and nothing is collected: what is not for here
// (another type, a large value, a collection that is due) is left to `jitArith` as a whole.

#include <memory>
#include <type_traits>

#include "script/internal/ecmascript/bigint.hpp"
#include "script/internal/ecmascript/limbs.hpp"
#include "script/internal/vm/convert.hpp"
#include "script/internal/vm/jit.hpp"
#include "script/internal/vm/operators.hpp"
#include "script/internal/vm/vm.hpp"

namespace script {
namespace internal {
namespace vm {

namespace {

using ecmascript::BigIntCell;
using ecmascript::limbs::Limb;
using ecmascript::limbs::Wide;
namespace limbs = ecmascript::limbs;

constexpr std::uint32_t kMaxLimbs = 64;  ///< of an operand
constexpr std::uint32_t kMaxModulus = 32;

/// A function with buffers on the stack that no text or length of a program's reaches: without the compiler's guard of them.
#if defined(__clang__) || __GNUC__ >= 11
#define SCRIPT_KERNEL [[gnu::noinline, gnu::no_stack_protector]]
#else
#define SCRIPT_KERNEL [[gnu::noinline]]
#endif

/// The BigInt in `v`, or null.
[[gnu::always_inline]] inline const BigIntCell* bigIn(JSValue v) noexcept
{
    return isBigInt(v) ? static_cast<const BigIntCell*>(v.asCell()) : nullptr;
}
[[gnu::always_inline]] inline const Limb* limbsOf(const BigIntCell* c) noexcept { return reinterpret_cast<const Limb*>(c + 1); }

/// A new BigInt with room for `n` limbs, which are to be written. Null when the current run of cells has no room: then it
/// has to go the long way, where a collection may come first.
[[gnu::always_inline]] inline BigIntCell* make(VM& vm, std::uint32_t n) noexcept
{
    ContextImpl& ctx = vm.ctx;
    const std::uint32_t bytes = std::uint32_t(sizeof(BigIntCell) + n * sizeof(Limb));
    static_assert(sizeof(BigIntCell) + (2 * kMaxLimbs + 1) * sizeof(Limb) <= TraceHeap::kMaxSmall, "a product is a small cell");
    void* const memory = ctx.traced->tryAllocate(TraceHeap::Space::Leaves, bytes);
    if (BASE_UNLIKELY(!memory))
        return nullptr;
    // (As `ContextImpl::newTraced`.)
    auto* cell = ::new (memory) BigIntCell(n);
    cell->rc = 0;
    cell->traced = 1;
    cell->young = 0;
    cell->rt = &ctx;
    cell->cellBytes = cell->gcBytes = bytes;
    return cell;
}

/// `cell` into `slot`: its first `n` limbs are written, and `top` is the last of them.
[[gnu::always_inline]] inline std::uint64_t done(BigIntCell* cell, std::uint32_t n, Limb top, bool negative, JSValue* slot) noexcept
{
    if (top == 0) {
        const Limb* const at = cell->limbs();
        while (n && at[n - 1] == 0)
            --n;
    }
    cell->count = n;
    cell->negative = negative && n;
    *slot = JSValue::cell(cell);
    return 1;
}

[[gnu::always_inline]] inline void copy(Limb* to, const Limb* from, std::uint32_t n) noexcept
{
    for (std::uint32_t i = 0; i < n; ++i)
        to[i] = from[i];
}

/// The sum of what is larger than one limb each.
SCRIPT_KERNEL std::uint64_t addLarge(VM& vm, const BigIntCell* a, const BigIntCell* b, bool minus, JSValue* slot) noexcept
{
    const Limb *x = limbsOf(a), *y = limbsOf(b);
    std::uint32_t n = a->count, m = b->count;
    bool negative = a->negative;
    const bool other = b->negative != minus;
    if (BASE_UNLIKELY(n > kMaxLimbs || m > kMaxLimbs))
        return 0;
    if (negative == other) {
        if (n < m) {
            std::swap(n, m);
            std::swap(x, y);
        }
        BigIntCell* const cell = make(vm, n + 1);
        if (BASE_UNLIKELY(!cell))
            return 0;
        const Limb carry = limbs::add(cell->limbs(), x, n, y, m);
        cell->limbs()[n] = carry;
        return done(cell, n + 1, carry, negative, slot);
    }
    if (n < m || (n == m && x[n - 1] < y[n - 1])) {
        std::swap(n, m);
        std::swap(x, y);
        negative = other;
    }
    BigIntCell* const cell = make(vm, n);
    if (BASE_UNLIKELY(!cell))
        return 0;
    if (limbs::sub(cell->limbs(), x, n, y, m)) {  // (of one length, with the same limb at the top)
        limbs::sub(cell->limbs(), y, n, x, m);
        negative = !negative;
    }
    return done(cell, n, cell->limbs()[n - 1], negative, slot);
}

/// `x` + `y` of one limb or none.
[[gnu::always_inline]] inline std::uint64_t addSmall(VM& vm, Limb p, bool negative, Limb q, bool other, JSValue* slot) noexcept
{
    if (negative != other) {
        const Limb rest = p >= q ? p - q : q - p;
        BigIntCell* const cell = make(vm, 1);
        if (BASE_UNLIKELY(!cell))
            return 0;
        cell->limbs()[0] = rest;
        cell->count = rest != 0;
        cell->negative = p >= q ? negative && rest : other;
        *slot = JSValue::cell(cell);
        return 1;
    }
    const Limb sum = p + q;
    const bool carry = sum < p;
    BigIntCell* const cell = make(vm, 1 + carry);
    if (BASE_UNLIKELY(!cell))
        return 0;
    cell->limbs()[0] = sum;
    if (BASE_UNLIKELY(carry))
        cell->limbs()[1] = 1;
    cell->count = carry ? 2 : sum != 0;
    cell->negative = negative && (sum || carry);
    *slot = JSValue::cell(cell);
    return 1;
}

template <bool minus>
SCRIPT_JIT_ABI std::uint64_t bigAdd(VM* vm, std::uint64_t aBits, std::uint64_t bBits, JSValue* slot) noexcept
{
    const BigIntCell *a = bigIn(JSValue::raw(aBits)), *b = bigIn(JSValue::raw(bBits));
    if (BASE_UNLIKELY(!a || !b))
        return 0;
    if (a->count > 1 || b->count > 1)
        return addLarge(*vm, a, b, minus, slot);
    return addSmall(*vm, a->count ? limbsOf(a)[0] : 0, a->negative, b->count ? limbsOf(b)[0] : 0, b->negative != minus, slot);
}

/// x + 1 and x - 1.
template <bool minus>
SCRIPT_JIT_ABI std::uint64_t bigStep(VM* vm, std::uint64_t aBits, std::uint64_t, JSValue* slot) noexcept
{
    const BigIntCell* const a = bigIn(JSValue::raw(aBits));
    if (BASE_UNLIKELY(!a || a->count > 1))
        return 0;
    return addSmall(*vm, a->count ? limbsOf(a)[0] : 0, a->negative, 1, minus, slot);
}

SCRIPT_JIT_ABI std::uint64_t bigNeg(VM* vm, std::uint64_t aBits, std::uint64_t, JSValue* slot) noexcept
{
    const BigIntCell* const a = bigIn(JSValue::raw(aBits));
    if (BASE_UNLIKELY(!a || a->count > kMaxLimbs))
        return 0;
    const std::uint32_t n = a->count;
    BigIntCell* const cell = make(*vm, n);
    if (BASE_UNLIKELY(!cell))
        return 0;
    copy(cell->limbs(), limbsOf(a), n);
    return done(cell, n, 1, !a->negative, slot);
}

SCRIPT_KERNEL std::uint64_t mulLarge(VM& vm, const BigIntCell* a, const BigIntCell* b, JSValue* slot) noexcept
{
    const Limb *x = limbsOf(a), *y = limbsOf(b);
    const std::uint32_t n = a->count, m = b->count;
    if (BASE_UNLIKELY(n > kMaxLimbs || m > kMaxLimbs))
        return 0;
    if (!n || !m) {
        BigIntCell* const cell = make(vm, 0);
        return cell ? done(cell, 0, 0, false, slot) : 0;
    }
    BigIntCell* const cell = make(vm, n + m);
    if (BASE_UNLIKELY(!cell))
        return 0;
    Limb* const out = cell->limbs();
    if (n == 4 && m == 4)
        limbs::mul(out, x, 4, y, 4);
    else if (n == 6 && m == 6 && x != y)
        limbs::mulRows<6>(out, x, y);
    else if (x == y && n >= 6)
        limbs::square(out, x, n);
    else if (n >= m)
        limbs::mul(out, x, n, y, m);
    else
        limbs::mul(out, y, m, x, n);
    return done(cell, n + m, out[n + m - 1], a->negative != b->negative, slot);
}

SCRIPT_JIT_ABI std::uint64_t bigMul(VM* vm, std::uint64_t aBits, std::uint64_t bBits, JSValue* slot) noexcept
{
    const BigIntCell *a = bigIn(JSValue::raw(aBits)), *b = bigIn(JSValue::raw(bBits));
    if (BASE_UNLIKELY(!a || !b))
        return 0;
    if (a->count > 1 || b->count > 1)
        return mulLarge(*vm, a, b, slot);
    const Wide p = Wide(a->count ? limbsOf(a)[0] : 0) * (b->count ? limbsOf(b)[0] : 0);
    const Limb low = Limb(p), high = Limb(p >> 64);
    BigIntCell* const cell = make(*vm, 1 + (high != 0));
    if (BASE_UNLIKELY(!cell))
        return 0;
    cell->limbs()[0] = low;
    if (high)
        cell->limbs()[1] = high;
    cell->count = high ? 2 : low != 0;
    cell->negative = a->negative != b->negative && p;
    *slot = JSValue::cell(cell);
    return 1;
}

/// What is known of a modulus `m` of `n` limbs that remainders are taken by again and again.
struct Modulus
{
    std::uint32_t n = 0;
    enum Way : std::uint8_t
    {
        Unknown,     ///< seen once
        NearPower,   ///< 2^(64 n) is `c` more than a multiple of m, and `c` is one limb
        Fold,        ///< up to `Folds::kMost` limbs
        Reciprocal,  ///< by `inverse`
    } way = Unknown;
    Limb m[kMaxModulus] = {};
    int shift = 0;  ///< that brings the first bit of `m` to the top of its limb
    Limb c = 0;
    limbs::Folds folds;
    Limb shifted[kMaxModulus] = {};  ///< `m` << `shift`
    Limb inverse[kMaxModulus] = {};  ///< floor((2^(128 n) - 1) / `shifted`) - 2^(64 n)
};

[[gnu::always_inline]] inline void shiftLeft(Limb* out, const Limb* a, std::uint32_t n, int by) noexcept
{
    Limb below = 0;
    for (std::uint32_t i = 0; i < n; ++i) {
        const Limb x = a[i];
        out[i] = (x << by) | (below >> 1 >> (63 - by));
        below = x;
    }
}

/// `out` = `x` mod `k.m` when 2^(64 n) is `c` more than a multiple of the modulus: what is above n limbs counts `c` for
/// each. `x` has `len` limbs, more than n and at most 2 n.
inline void foldNearPower(const Modulus& k, const Limb* x, std::uint32_t len, Limb* out) noexcept
{
    const std::uint32_t n = k.n, above = len - n;
    Limb high[kMaxModulus];
    const Limb carry = limbs::mulRow<false>(high, x + n, above, k.c);
    Limb over;
    if (above == n) {
        over = carry + limbs::add(out, high, n, x, n);
    } else {
        high[above] = carry;
        over = limbs::add(out, x, n, high, above + 1);
    }
    while (BASE_UNLIKELY(over)) {
        const Wide more = Wide(over) * k.c;
        const Limb two[2] = {Limb(more), Limb(more >> 64)};
        over = limbs::add(out, out, n, two, 2);
    }
    // Now below 2^(64 n): `q` times 2^L plus the rest, with 2^L the power of two above the modulus, `d` more than it.
    const Limb d = k.c >> k.shift, mask = ~Limb(0) >> k.shift;
    while (const Limb q = k.shift ? out[n - 1] >> (64 - k.shift) : 0) {
        out[n - 1] &= mask;
        const Limb by = q * d;  // (below `c`)
        limbs::add(out, out, n, &by, 1);
    }
    // At most one more: when the sum with `d` reaches 2^L.
    if (out[n - 1] == mask) {
        Limb sum[kMaxModulus];
        const Limb all = limbs::add(sum, out, n, &d, 1);
        if (all || (k.shift && sum[n - 1] >> (64 - k.shift))) {
            sum[n - 1] &= mask;
            copy(out, sum, n);
        }
    }
}

/// `foldNearPower` of 8 limbs for a modulus of 4 (the fields of the common elliptic curves), in registers.
[[gnu::always_inline]] inline void foldNearPower4(const Modulus& k, const Limb* x, Limb* out) noexcept
{
    const auto plus = [](Limb* w, Limb low, Limb high) {
        Wide s = Wide(w[0]) + low;
        w[0] = Limb(s);
        s = Wide(w[1]) + high + Limb(s >> 64);
        w[1] = Limb(s);
        s = Wide(w[2]) + Limb(s >> 64);
        w[2] = Limb(s);
        s = Wide(w[3]) + Limb(s >> 64);
        w[3] = Limb(s);
        return Limb(s >> 64);
    };
    Limb w[6] = {x[0], x[1], x[2], x[3], 0, 0};
    limbs::addRow<4>(w, x + 4, k.c);
    Limb over = w[4];
    do {
        const Wide more = Wide(over) * k.c;
        over = plus(w, Limb(more), Limb(more >> 64));
    } while (over);
    // (As in `foldNearPower` from here.)
    const Limb mask = ~Limb(0) >> k.shift, d = k.c >> k.shift;
    if (k.shift)
        do {
            const Limb q = w[3] >> (64 - k.shift);
            w[3] &= mask;
            plus(w, q * d, 0);
        } while (w[3] > mask);
    if (BASE_UNLIKELY(w[3] == mask)) {
        Limb sum[4] = {w[0], w[1], w[2], w[3]};
        const Limb all = plus(sum, d, 0);
        if (all || sum[3] > mask) {
            sum[3] &= mask;
            copy(w, sum, 4);
        }
    }
    copy(out, w, 4);
}

/// The same by the reciprocal, after N. Moeller and T. Granlund, "Improved division by invariant integers", with "words" of n
/// limbs. The upper half of `x` << `shift` is below the modulus (`false` when it is not).
[[gnu::always_inline]] inline bool byReciprocal(const Modulus& k, const Limb* x, std::uint32_t len, Limb* out) noexcept
{
    const std::uint32_t n = k.n;
    Limb u[2 * kMaxModulus + 1];
    shiftLeft(u, x, len, k.shift);
    const Limb top = x[len - 1] >> 1 >> (63 - k.shift);
    if (len < 2 * n) {
        u[len] = top;
        for (std::uint32_t i = len + 1; i < 2 * n; ++i)
            u[i] = 0;
    } else if (top) {
        return false;
    }
    if (BASE_UNLIKELY(u[2 * n - 1] >= k.shifted[n - 1] && limbs::compare(u + n, k.shifted, n) >= 0))
        return false;
    // The quotient, or up to three less: high * (2^(64 n) + inverse) >> (64 n), the lowest products left out.
    Limb q[2 * kMaxModulus], p[kMaxModulus + 5], r[2][kMaxModulus + 1];
    limbs::mulHigh(q, k.inverse, u + n, n);
    limbs::add(q + n, q + n, n, u + n, n);
    // What is left, of n + 1 limbs, then less the modulus once more when it is not below it.
    limbs::mulLow(p, q + n, k.shifted, n);
    limbs::sub(r[0], u, n + 1, p, n + 1);
    const Limb* rest = r[0];
    rest = r[limbs::sub(r[1], r[0], n + 1, k.shifted, n) == 0];
    while (BASE_UNLIKELY(rest[n] || (rest[n - 1] >= k.shifted[n - 1] && limbs::compare(rest, k.shifted, n) >= 0))) {
        limbs::sub(r[0], rest, n + 1, k.shifted, n);
        rest = r[0];
    }
    for (std::uint32_t i = 0; i + 1 < n; ++i)
        out[i] = (rest[i] >> k.shift) | (rest[i + 1] << 1 << (63 - k.shift));
    out[n - 1] = rest[n - 1] >> k.shift;
    return true;
}

}  // namespace

/// The moduli met lately, by their low limbs.
struct BigModuli
{
    static constexpr std::size_t kCount = 16;
    Modulus known[kCount];
    /// Divisors of one limb.
    struct One
    {
        Limb by = 0;
        Limb inverse = 0;  ///< floor((2^128 - 1) / (`by` << `shift`)) - 2^64
        int shift = 0;
    } ones[kCount];
    /// Powers of one limb: `by` to the `to`, of `count` limbs.
    struct Power
    {
        Limb by = 0;
        std::uint32_t to = 0;
        std::uint32_t count = 0;
        Limb limbs[4] = {};
    } powers[kCount];
};

namespace {

bool moduliThere(VM& vm) noexcept
{
    if (BASE_UNLIKELY(!vm.bigModuli)) {
        try {
            vm.bigModuli = std::make_shared<BigModuli>();
        } catch (...) {
            return false;
        }
    }
    return true;
}

/// `x`, of `n` limbs, by one limb `d` that is no power of two: the remainder; the quotient, of n limbs, to `out` unless that
/// is null. (N. Moeller and T. Granlund, "Improved division by invariant integers", algorithm 4.)
template <bool quotient>
[[gnu::always_inline]] inline Limb byOne(const BigModuli::One& k, const Limb* x, std::uint32_t n, Limb* out) noexcept
{
    const Limb d = k.by << k.shift;
    Limb rest = x[n - 1] >> 1 >> (63 - k.shift);
    for (std::uint32_t i = n; i-- > 0;) {
        const Limb low = (x[i] << k.shift) | (i ? x[i - 1] >> 1 >> (63 - k.shift) : 0);
        const Wide guess = Wide(rest) * k.inverse + ((Wide(rest) << 64) | low);
        Limb q = Limb(guess >> 64) + 1;
        rest = low - q * d;
        const bool over = rest > Limb(guess);
        q -= over;
        rest += over ? d : 0;
        if (BASE_UNLIKELY(rest >= d)) {
            rest -= d;
            ++q;
        }
        if (quotient)
            out[i] = q;
    }
    return rest >> k.shift;
}

/// A square, or a power of one limb that has room in `BigModuli::Power`: programs take those of ten again and again.
SCRIPT_JIT_ABI std::uint64_t bigPow(VM* vm, std::uint64_t aBits, std::uint64_t bBits, JSValue* slot) noexcept
{
    const BigIntCell *a = bigIn(JSValue::raw(aBits)), *b = bigIn(JSValue::raw(bBits));
    if (BASE_UNLIKELY(!a || !b || b->count > 1 || b->negative))
        return 0;
    const Limb to = b->count ? limbsOf(b)[0] : 0;
    if (to == 2)
        return bigMul(vm, aBits, aBits, slot);
    if (a->count != 1 || to >= 256 || !moduliThere(*vm))
        return 0;
    const Limb by = limbsOf(a)[0];
    BigModuli::Power& k = vm->bigModuli->powers[(by * base::kGoldenRatio64 + to) & 15];
    if (BASE_UNLIKELY(k.by != by || k.to != to)) {
        Limb p[5] = {1};
        std::uint32_t n = 1;
        for (Limb i = 0; i < to; ++i) {
            const Limb carry = limbs::mulRow<false>(p, p, n, by);
            if (carry)
                p[n++] = carry;
            if (n > 4)
                return 0;
        }
        k.by = by;
        k.to = std::uint32_t(to);
        k.count = n;
        copy(k.limbs, p, n);
    }
    BigIntCell* const cell = make(*vm, k.count);
    if (BASE_UNLIKELY(!cell))
        return 0;
    copy(cell->limbs(), k.limbs, k.count);
    cell->count = k.count;
    cell->negative = a->negative && (to & 1);
    *slot = JSValue::cell(cell);
    return 1;
}

/// A quotient or a remainder that takes a long division.
SCRIPT_KERNEL std::uint64_t divideLarge(VM& vm, ecmascript::bigint::BinaryOp op, const BigIntCell* a, const BigIntCell* b, JSValue* slot) noexcept
{
    Limb out[ecmascript::bigint::kQuickOut];
    bool negative;
    const std::size_t n = ecmascript::bigint::quick(op, a, b, out, &negative);
    if (BASE_UNLIKELY(n >= ecmascript::bigint::kSameAsFirst))
        return 0;
    BigIntCell* const cell = make(vm, std::uint32_t(n));
    if (BASE_UNLIKELY(!cell))
        return 0;
    copy(cell->limbs(), out, std::uint32_t(n));
    return done(cell, std::uint32_t(n), n ? out[n - 1] : 0, negative, slot);
}

const BigModuli::One* oneOf(VM& vm, Limb d) noexcept
{
    if (!moduliThere(vm))
        return nullptr;
    BigModuli::One& k = vm.bigModuli->ones[(d * base::kGoldenRatio64) >> 60];
    if (BASE_UNLIKELY(k.by != d)) {
        k.by = d;
        k.shift = __builtin_clzll(d);
        k.inverse = Limb(~Wide(0) / (d << k.shift));  // (its limb above is a one)
    }
    return &k;
}

/// `f` with `n`, from 2 to `Folds::kMost`, as a constant.
template <class F>
[[gnu::always_inline]] inline void withLimbs(std::uint32_t n, F f) noexcept
{
    static_assert(limbs::Folds::kMost == 10);
    switch (n) {
        case 2: return f(std::integral_constant<std::size_t, 2>{});
        case 3: return f(std::integral_constant<std::size_t, 3>{});
        case 4: return f(std::integral_constant<std::size_t, 4>{});
        case 5: return f(std::integral_constant<std::size_t, 5>{});
        case 6: return f(std::integral_constant<std::size_t, 6>{});
        case 7: return f(std::integral_constant<std::size_t, 7>{});
        case 8: return f(std::integral_constant<std::size_t, 8>{});
        case 9: return f(std::integral_constant<std::size_t, 9>{});
        default: return f(std::integral_constant<std::size_t, 10>{});
    }
}

/// The entry of modulus `m`; null when it is not worth to be prepared yet.
Modulus* modulusOf(VM& vm, const Limb* m, std::uint32_t n) noexcept
{
    if (!moduliThere(vm))
        return nullptr;
    Modulus& k = vm.bigModuli->known[((m[0] ^ n) * base::kGoldenRatio64) >> 60];
    static_assert(BigModuli::kCount == 16);
    if (BASE_LIKELY(k.n == n && limbs::compare(k.m, m, n) == 0)) {
        if (BASE_LIKELY(k.way != Modulus::Unknown))
            return &k;
        // Seen again: worth to be prepared.
        k.shift = __builtin_clzll(m[n - 1]);
        shiftLeft(k.shifted, m, n, k.shift);
        bool near = k.shift < 32 && k.shifted[0] != 0;
        for (std::uint32_t i = 1; i < n; ++i)
            near = near && k.shifted[i] == ~Limb(0);
        if (near) {
            k.c = Limb(0) - k.shifted[0];
            k.way = Modulus::NearPower;
            return &k;
        }
        if (n <= limbs::Folds::kMost) {
            withLimbs(n, [&](auto of) { limbs::foldsOf<of.value>(k.folds, m); });
            k.way = Modulus::Fold;
            return &k;
        }
        // (2^(128 n) - 1 - shifted * 2^(64 n)) / shifted
        Limb over[2 * kMaxModulus];
        for (std::uint32_t i = 0; i < n; ++i) {
            over[i] = ~Limb(0);
            over[n + i] = ~k.shifted[i];
        }
        ecmascript::bigint::divideShifted(over, k.shifted, n, k.inverse);
        k.way = Modulus::Reciprocal;
        return &k;
    }
    k.n = n;
    k.way = Modulus::Unknown;
    copy(k.m, m, n);
    return nullptr;
}

/// `a` / `b` of one number of limbs, or one more in `a`, when the quotient is small: it, with the remainder in `rest` (of n
/// limbs). False when it is not. The quotients of Euclid's algorithm are.
[[gnu::always_inline]] inline bool smallQuotient(const Limb* x, const Limb* y, std::uint32_t n, Limb* rest, Limb* quotient) noexcept
{
    const int shift = __builtin_clzll(y[n - 1]);
    const Limb below = n > 1 ? y[n - 2] >> 1 >> (63 - shift) : 0;
    const Limb lead = (y[n - 1] << shift) | below;
    const Wide head = (Wide(x[n - 1]) << shift) | (n > 1 ? x[n - 2] >> 1 >> (63 - shift) : 0);
    // Less than the quotient, by one or two: then what is left tells.
    if (head >> 64 >= (std::uint64_t(1) << 31))
        return false;
    Limb q = Limb(head >> 32) / ((lead >> 32) + 1);
    const Limb carry = limbs::mulRow<false>(rest, y, n, q);
    if (carry)
        return false;
    limbs::sub(rest, x, n, rest, n);
    for (int k = 0; rest[n - 1] > y[n - 1] || (rest[n - 1] == y[n - 1] && limbs::compare(rest, y, n) >= 0); ++k) {
        if (k == 8)
            return false;
        limbs::sub(rest, rest, n, y, n);
        ++q;
    }
    *quotient = q;
    return true;
}

/// `a` mod the modulus, for `a` of more limbs than it has, up to twice as many. Each way in a function of its own: they need
/// much more of the stack than the rest of `bigMod`.
template <class F>
[[gnu::always_inline]] inline std::uint64_t modInto(VM& vm, std::uint32_t n, bool negative, JSValue* slot, F f) noexcept
{
    BigIntCell* const cell = make(vm, n);
    if (BASE_UNLIKELY(!cell))
        return 0;
    if (BASE_UNLIKELY(!f(cell->limbs()))) {
        cell->count = 0;
        return 0;
    }
    return done(cell, n, cell->limbs()[n - 1], negative, slot);
}
SCRIPT_KERNEL std::uint64_t modNearPower(VM& vm, const Modulus& k, const BigIntCell* a, JSValue* slot) noexcept
{
    return modInto(vm, k.n, a->negative, slot, [&](Limb* out) {
        if (k.n == 4 && a->count == 8)
            foldNearPower4(k, limbsOf(a), out);
        else
            foldNearPower(k, limbsOf(a), a->count, out);
        return true;
    });
}
SCRIPT_KERNEL std::uint64_t modReciprocal(VM& vm, const Modulus& k, const BigIntCell* a, JSValue* slot) noexcept
{
    return modInto(vm, k.n, a->negative, slot, [&](Limb* out) { return byReciprocal(k, limbsOf(a), a->count, out); });
}
SCRIPT_KERNEL std::uint64_t modFold(VM& vm, const Modulus& k, const BigIntCell* a, JSValue* slot) noexcept
{
    return modInto(vm, k.n, a->negative, slot, [&](Limb* out) {
        withLimbs(k.n, [&](auto of) { limbs::fold<of.value>(k.folds, limbsOf(a), a->count, out); });
        return true;
    });
}

SCRIPT_JIT_ABI std::uint64_t bigMod(VM* vm, std::uint64_t aBits, std::uint64_t bBits, JSValue* slot) noexcept
{
    const BigIntCell *a = bigIn(JSValue::raw(aBits)), *b = bigIn(JSValue::raw(bBits));
    if (BASE_UNLIKELY(!a || !b))
        return 0;
    const Limb *x = limbsOf(a), *y = limbsOf(b);
    const std::uint32_t len = a->count, n = b->count;
    if (BASE_UNLIKELY(!n))
        return 0;
    // Smaller already?
    if (len < n || (len == n && x[n - 1] < y[n - 1])) {
        *slot = JSValue::raw(aBits);
        return 1;
    }
    if (n == 1) {
        const Limb d = y[0];
        Limb rest;
        if ((d & (d - 1)) == 0) {
            rest = x[0] & (d - 1);
        } else if (len == 1) {
            rest = x[0] % d;
        } else {
            const BigModuli::One* const k = oneOf(*vm, d);
            if (!k)
                return 0;
            rest = byOne<false>(*k, x, len, nullptr);
        }
        BigIntCell* const cell = make(*vm, 1);
        if (BASE_UNLIKELY(!cell))
            return 0;
        cell->limbs()[0] = rest;
        cell->count = rest != 0;
        cell->negative = a->negative && rest;
        *slot = JSValue::cell(cell);
        return 1;
    }
    if (n > kMaxModulus || len > 2 * n)
        return divideLarge(*vm, ecmascript::bigint::BinaryOp::Mod, a, b, slot);
    if (len == n) {
        BigIntCell* const cell = make(*vm, n);
        if (BASE_UNLIKELY(!cell))
            return 0;
        Limb* const out = cell->limbs();
        // Most often a sum: less than twice the modulus.
        if (limbs::sub(out, x, n, y, n)) {
            *slot = JSValue::raw(aBits);  // (the new cell goes with the table)
            cell->count = 0;
            return 1;
        }
        Limb q;
        if (out[n - 1] < y[n - 1] || limbs::compare(out, y, n) < 0 || smallQuotient(x, y, n, out, &q))
            return done(cell, n, out[n - 1], a->negative, slot);
        cell->count = 0;
        return 0;
    }
    const Modulus* const k = modulusOf(*vm, y, n);
    if (!k)
        return 0;
    return k->way == Modulus::Reciprocal ? modReciprocal(*vm, *k, a, slot) : k->way == Modulus::Fold ? modFold(*vm, *k, a, slot) : modNearPower(*vm, *k, a, slot);
}

SCRIPT_JIT_ABI std::uint64_t bigDiv(VM* vm, std::uint64_t aBits, std::uint64_t bBits, JSValue* slot) noexcept
{
    const BigIntCell *a = bigIn(JSValue::raw(aBits)), *b = bigIn(JSValue::raw(bBits));
    if (BASE_UNLIKELY(!a || !b))
        return 0;
    const Limb *x = limbsOf(a), *y = limbsOf(b);
    const std::uint32_t len = a->count, n = b->count;
    const bool negative = a->negative != b->negative;
    if (BASE_UNLIKELY(!n || len > kMaxLimbs))
        return 0;
    if (n > 1) {
        Limb q = 0, rest[kMaxModulus];
        if (len > n || (len == n && (n > kMaxModulus || !smallQuotient(x, y, n, rest, &q))))
            return divideLarge(*vm, ecmascript::bigint::BinaryOp::Div, a, b, slot);
        BigIntCell* const cell = make(*vm, 1);
        if (BASE_UNLIKELY(!cell))
            return 0;
        cell->limbs()[0] = q;
        return done(cell, 1, q, negative, slot);
    }
    const Limb d = y[0];
    const bool power = (d & (d - 1)) == 0;
    const BigModuli::One* const k = power || len <= 1 ? nullptr : oneOf(*vm, d);
    if (!power && len > 1 && !k)
        return 0;
    BigIntCell* const cell = make(*vm, len ? len : 1);
    if (BASE_UNLIKELY(!cell))
        return 0;
    Limb* const out = cell->limbs();
    if (len <= 1) {
        out[0] = len ? x[0] / d : 0;
        return done(cell, 1, out[0], negative, slot);
    }
    if (power) {
        const int by = __builtin_ctzll(d);
        for (std::uint32_t i = 0; i + 1 < len; ++i)
            out[i] = (x[i] >> by) | (x[i + 1] << 1 << (63 - by));
        out[len - 1] = x[len - 1] >> by;
    } else {
        byOne<true>(*k, x, len, out);
    }
    return done(cell, len, out[len - 1], negative, slot);
}

/// And, Or, Xor of values that are not below zero.
template <Op op>
SCRIPT_JIT_ABI std::uint64_t bigBits(VM* vm, std::uint64_t aBits, std::uint64_t bBits, JSValue* slot) noexcept
{
    const BigIntCell *a = bigIn(JSValue::raw(aBits)), *b = bigIn(JSValue::raw(bBits));
    if (BASE_UNLIKELY(!a || !b || a->negative || b->negative))
        return 0;
    if (a->count < b->count)
        std::swap(a, b);
    const Limb *x = limbsOf(a), *y = limbsOf(b);
    const std::uint32_t m = b->count, n = op == Op::BitAnd ? m : a->count;
    if (BASE_UNLIKELY(n > kMaxLimbs))
        return 0;
    BigIntCell* const cell = make(*vm, n);
    if (BASE_UNLIKELY(!cell))
        return 0;
    Limb* const out = cell->limbs();
    for (std::uint32_t i = 0; i < m; ++i)
        out[i] = op == Op::BitAnd ? x[i] & y[i] : op == Op::BitOr ? x[i] | y[i] : x[i] ^ y[i];
    if (op != Op::BitAnd)
        copy(out + m, x + m, n - m);
    return done(cell, n, n ? out[n - 1] : 0, false, slot);
}

template <bool left>
SCRIPT_JIT_ABI std::uint64_t bigShift(VM* vm, std::uint64_t aBits, std::uint64_t bBits, JSValue* slot) noexcept
{
    const BigIntCell *a = bigIn(JSValue::raw(aBits)), *b = bigIn(JSValue::raw(bBits));
    if (BASE_UNLIKELY(!a || !b || b->count > 1 || b->negative || (!left && a->negative)))
        return 0;
    const Limb by = b->count ? limbsOf(b)[0] : 0;
    const std::uint32_t n = a->count;
    if (BASE_UNLIKELY(n > kMaxLimbs || (left && by >= kMaxLimbs * 64)))
        return 0;
    const Limb* const x = limbsOf(a);
    const int bits = int(by & 63);
    if (left) {
        const std::uint32_t words = n ? std::uint32_t(by >> 6) : 0;
        const Limb top = n ? x[n - 1] >> 1 >> (63 - bits) : 0;
        const std::uint32_t size = words + n + (top != 0);
        BigIntCell* const cell = make(*vm, size);
        if (BASE_UNLIKELY(!cell))
            return 0;
        Limb* const out = cell->limbs();
        for (std::uint32_t i = 0; i < words; ++i)
            out[i] = 0;
        shiftLeft(out + words, x, n, bits);
        if (top)
            out[size - 1] = top;
        return done(cell, size, 1, a->negative, slot);
    }
    const std::uint32_t words = by >> 6 < n ? std::uint32_t(by >> 6) : n, size = n - words;
    BigIntCell* const cell = make(*vm, size);
    if (BASE_UNLIKELY(!cell))
        return 0;
    Limb* const out = cell->limbs();
    for (std::uint32_t i = 0; i < size; ++i)
        out[i] = (x[words + i] >> bits) | (words + i + 1 < n ? x[words + i + 1] << 1 << (63 - bits) : 0);
    return done(cell, size, size ? out[size - 1] : 0, false, slot);
}

}  // namespace

BigEntry bigEntry(Op op) noexcept
{
    switch (op) {
        case Op::Add: return &bigAdd<false>;
        case Op::Sub: return &bigAdd<true>;
        case Op::Mul: return &bigMul;
        case Op::Exp: return &bigPow;
        case Op::Inc: return &bigStep<false>;
        case Op::Dec: return &bigStep<true>;
        case Op::Neg: return &bigNeg;
        case Op::Div: return &bigDiv;
        case Op::Mod: return &bigMod;
        case Op::BitAnd: return &bigBits<Op::BitAnd>;
        case Op::BitOr: return &bigBits<Op::BitOr>;
        case Op::BitXor: return &bigBits<Op::BitXor>;
        case Op::Shl: return &bigShift<true>;
        case Op::Shr: return &bigShift<false>;
        default: return nullptr;
    }
}

}  // namespace vm
}  // namespace internal
}  // namespace script
