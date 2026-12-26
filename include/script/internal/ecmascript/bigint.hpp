// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Arithmetic on integers of any size, in sign and magnitude.
#pragma once

#include "script/internal/context.hpp"
#include "script/internal/ecmascript/object.hpp"

namespace script {
namespace internal {
namespace ecmascript {
namespace bigint {

/// What the arithmetic needs of its host: where cells come from, and how a failure is raised (it does not return).
struct Env
{
    ContextImpl& ctx;
    void (*failure)(void* owner, ErrorCode code, const char* message);
    void* owner;
    void (*loopCheck)(void* owner, std::size_t tempBytes) = nullptr;  ///< every 1024th pass of a long loop
    void checkLoop(std::size_t iteration, std::size_t tempBytes)
    {
        if ((iteration & 1023) == 0 && loopCheck)
            loopCheck(owner, tempBytes);
    }
    [[noreturn]] void fail(ErrorCode code, const char* message) { failure(owner, code, message); __builtin_unreachable(); }
};

enum class BinaryOp : std::uint8_t
{
    Add,
    Sub,
    Mul,
    Div,
    Mod,
    Pow,
    And,
    Or,
    Xor,
    Shl,
    Shr,
};

/// `a op b` of BigInts of at most `kQuickLimbs` limbs each, none of them zero: the limbs of the result go into `out` (room
/// for `kQuickOut`), and their number comes back. Nothing is made and nothing fails: `kNotQuick` for what `binary` is to do;
/// `kSameAsFirst` when the result is `a`.
constexpr std::size_t kQuickLimbs = 64, kQuickOut = 2 * kQuickLimbs + 1;
constexpr std::size_t kNotQuick = ~std::size_t(0), kSameAsFirst = kNotQuick - 1;
std::size_t quick(BinaryOp op, const BigIntCell* a, const BigIntCell* b, std::uint64_t* out, bool* negative) noexcept;

/// The `n` limbs of the quotient of `u`, of 2 `n`, by `v`, of `n` (from 2 to 64): the first bit of `v` is set, and the upper
/// half of `u`, which is not kept, is below it.
void divideShifted(std::uint64_t* u, const std::uint64_t* v, std::size_t n, std::uint64_t* quotient) noexcept;

inline BigIntCell* cellOf(const Value& v) noexcept { return static_cast<BigIntCell*>(detail::Access::ptr(v)); }

Value fromInt64(Env& rt, std::int64_t value);
Value fromUint64(Env& rt, std::uint64_t value);
/// Of a number with no fraction, which the caller has checked.
Value fromDouble(Env& rt, double value);
/// Digits in the radix, with nothing else in them. False, leaving `out` alone, when they are not.
bool parseDigits(Env& rt, StringView digits, int radix, bool negative, Value& out);
/// StringToBigInt: a string as `BigInt(s)` and comparisons read it. False when it is no integer.
bool parseString(Env& rt, StringView text, Value& out);
String toString(const BigIntCell* a, int radix = 10);
/// The digits of a literal in decimal, as a property name spelled that way is.
String literalToDecimal(StringView text);
double toDouble(const BigIntCell* a) noexcept;
/// The low 64 bits, in two's complement.
std::uint64_t toUint64(const BigIntCell* a) noexcept;

Value binary(Env& rt, BinaryOp op, const BigIntCell* a, const BigIntCell* b);
Value negate(Env& rt, const BigIntCell* a);
Value bitNot(Env& rt, const BigIntCell* a);
Value increment(Env& rt, const BigIntCell* a, int by);
Value asIntN(Env& rt, std::uint64_t bits, const BigIntCell* a, bool isSigned);

/// -1, 0 or 1.
int compare(const BigIntCell* a, const BigIntCell* b) noexcept;
/// -1, 0 or 1, or 2 when `d` is NaN.
int compareDouble(const BigIntCell* a, double d) noexcept;
bool equal(const BigIntCell* a, const BigIntCell* b) noexcept;


}  // namespace bigint
}  // namespace ecmascript
}  // namespace internal
}  // namespace script
