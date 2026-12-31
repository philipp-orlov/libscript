// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Between the API's `Value` and the vm core's `JSValue`, and the string glue the core shares with the typed engine
// (strings, symbols and bigints stay the old family's cells).
#pragma once

#include <cstring>
#include <cmath>

#include "script/internal/vm/object.hpp"

namespace script {
namespace internal {
namespace vm {

/// An owned `JSValue` for a `Value`. `Int`, `Char` and `Float` become numbers; `Long` the nearest double (exact up to
/// 2^53); a cell of the old family is shared as it is. A typed-engine cell is kept as a cell and keeps its kind.
JSValue fromValueSlow(const Value& v);
/// The API type a cell is seen as.
Type typeOfCell(const detail::GCObject* cell) noexcept;
/// (In line for what a native is called with and answers: a number, an object of this core, undefined.)
[[gnu::always_inline]] inline JSValue fromValue(VM&, const Value& v)
{
    if (v.type() == Type::Double)
        return JSValue::boxNumber(detail::Access::r8(v));
    if (v.type() == Type::Undefined)
        return JSValue::undefined();
    return fromValueSlow(v);
}
/// A counted `Value` for a `JSValue` (which keeps its own count): a number is a `Double` (a script's numbers are doubles
/// to the host); a cell takes its tag from its kind.
[[gnu::always_inline]] inline Value toValue(VM&, JSValue v)
{
    if (v.isInt32())
        return Value(double(v.asInt32()));
    if (v.isDouble())
        return Value(v.asDouble());
    if (v.isCell())
        return detail::Access::make(isVmCell(v.asCell()) ? Type::Object : typeOfCell(v.asCell()), v.asCell());
    if (v.isBool())
        return Value(v.asBool());
    if (v.isNull())
        return Value::null();
    return Value::undefined();
}

/// `x % y` of two numbers: what `std::fmod` gives. The quotient cut to a whole number q < 2^53 is the right one or, when the
/// division rounded up to it, one too many; x - q * y has a double of its own then, and the fused operation gives it.
inline double remainderOf(double x, double y) noexcept
{
#if defined(__aarch64__) || defined(_M_ARM64)
    const double a = std::fabs(x), b = std::fabs(y), q = std::trunc(a / b);
    if (BASE_LIKELY(q < 9007199254740992.0)) {
        const double r = std::fma(-q, b, a);
        if (BASE_LIKELY(r == r))  // (not a % Infinity)
            return std::copysign(r < 0 ? r + b : r, x);
    }
#endif
    return std::fmod(x, y);
}

inline bool isString(JSValue v) noexcept
{
    return v.isCell() && !isVmCell(v.asCell()) && cellKind(v.asCell()) == detail::CellKind::String;
}
inline StringCell* asString(JSValue v) noexcept
{
    return asStringCell(v.asCell());
}
inline bool isSymbol(JSValue v) noexcept
{
    return v.isCell() && !isVmCell(v.asCell()) && cellKind(v.asCell()) == detail::CellKind::Symbol;
}
inline bool isBigInt(JSValue v) noexcept
{
    return v.isCell() && !isVmCell(v.asCell()) && cellKind(v.asCell()) == detail::CellKind::BigInt;
}

/// `n` units from `from` to `to`: short pieces (most of a template's) without a call, as two parts of one size that may
/// lie over each other.
[[gnu::always_inline]] inline void copyUnits(Char* to, const Char* from, std::size_t n) noexcept
{
    const auto ends = [&](auto part) {
        decltype(part) a, b;
        std::memcpy(&a, from, sizeof a);
        std::memcpy(&b, from + n - sizeof b / sizeof(Char), sizeof b);
        std::memcpy(to, &a, sizeof a);
        std::memcpy(to + n - sizeof b / sizeof(Char), &b, sizeof b);
    };
    struct Eight
    {
        std::uint64_t v[2];
    };
    struct Sixteen
    {
        std::uint64_t v[4];
    };
    if (n >= 8) {
        if (n <= 16)
            ends(Eight{});
        else if (n <= 32)
            ends(Sixteen{});
        else
            std::memcpy(to, from, n * sizeof(Char));
    } else if (n >= 4) {
        ends(std::uint64_t(0));
    } else if (n >= 2) {
        ends(std::uint32_t(0));
    } else if (n) {
        *to = *from;
    }
}

/// The property key a value names: an interned string or a symbol. Int32 values go through a table of the first
/// thousand index names. The result is owned. Null, with `vm.exception` set, for what cannot be a key (an object: the
/// caller converts it to a primitive first).
Key toPropertyKey(VM& vm, JSValue v);
/// Compiled code writes a small number by its name (`ropeStubs`, `joinTexts`): a program that writes many gets one of each, all
/// at once.
void nameSmallNumbers(VM& vm);
inline void nameSmall(VM& vm, JSValue v)
{
    if (const std::uint32_t k = std::uint32_t(v.asInt32()); k < VM::kSmallIndexKeys && !vm.smallIndexKeys[k] && ++vm.smallNumberTexts > 256)
        nameSmallNumbers(vm);
}
/// `a + b` on strings, owned; a rope when long.
JSValue concatStrings(VM& vm, JSValue a, JSValue b);
/// `((v[0] + v[1]) + v[2]) ...` for `n` values, strings and numbers (`Op::StrCat`; a number that comes first is made a string): one string of the whole length when
/// that is short, the sums one after another when a piece is long (a long sum is a rope, not a copy). Owned, or the
/// exception sentinel. `code`, `index`: the instruction. Of strings only, it makes a rope of them until a program looks at
/// the characters of one made there.
JSValue concatAll(VM& vm, const JSValue* v, std::uint32_t n, CodeBlock* code = nullptr, std::uint32_t index = 0);
/// `slot += concatAll(v)` for a register that owns its string as in `Op::Append` (`Op::AppendAll`): undefined when the pieces
/// were written after the string's text, or else the sum, owned, for the caller to put there; or the exception sentinel.
JSValue appendAll(VM& vm, JSValue& slot, const JSValue* v, std::uint32_t n);
/// The text of number `v` as `String(v)` spells it, into `out` (room for `kMaxNumberText`); its length. Asks for nothing.
std::size_t formatNumberInto(JSValue v, Char* out) noexcept;
/// The length of that text, without writing it.
std::size_t numberTextLength(JSValue v) noexcept;
/// Code-unit order, as `<` on strings.
int compareStrings(JSValue a, JSValue b) noexcept;
/// The order of ICU's collator for en-US, where the first unit that differs settles it: two letters or digits (ASCII) that are
/// not the same letter, or the end of one string before a printable ASCII unit of the other. False when that is not so.
bool compareLetters(JSValue a, JSValue b, int* order) noexcept;
bool stringsEqual(JSValue a, JSValue b) noexcept;

}  // namespace vm
}  // namespace internal
}  // namespace script
