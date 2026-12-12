// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Number <-> string conversion following the ECMAScript rules.
#pragma once

#include <cmath>
#include <cstdint>
#include <limits>

#include <string>

#include "script/internal/common.hpp"

namespace script {
namespace internal {
namespace ecmascript {

/// `String(number)` is `internal::numberToString`.
String numberToStringRadix(double d, int radix);
/// How a digit string is cut when the cut falls on an exact tie: JavaScript
/// takes the larger number, Python's formatting the even one.
enum class RoundTies { AwayFromZero, ToEven };
String numberToFixed(double d, int digits, RoundTies ties = RoundTies::AwayFromZero);
String numberToPrecision(double d, int digits, RoundTies ties = RoundTies::AwayFromZero);
String numberToExponential(double d, int digits, RoundTies ties = RoundTies::AwayFromZero);

/// `Number(string)`: full literal grammar, NaN when the text is not a number.
double stringToNumber(StringView s);
/// The white space and the line ends of the language: what `Number`, `parseInt` and `parseFloat` skip.
bool isWhiteSpace(Char c) noexcept;

/// The digits of a decimal number that comes a piece at a time. A double is decided by its first significant digits
/// and by whether anything but zeros follows them, so those are kept and the rest counted: the memory is the same
/// however many digits there are.
struct KeptDigits
{
    static constexpr std::size_t kKept = 800;  ///< (768 decide a double; some to spare)
    char kept[kKept];
    std::size_t count = 0;    ///< the significant digits kept
    std::int64_t scale = 0;   ///< the kept digits as a whole number, times ten to this, are the digits read
    bool more = false;        ///< a digit that is not kept is not zero
    /// The next digit, before the point or behind it.
    void digit(int d, bool fraction) noexcept
    {
        if (!count && !d) {  // a zero in front: it only moves the point
            scale -= fraction;
            return;
        }
        if (count < kKept) {
            kept[count++] = char('0' + d);
            scale -= fraction;
            return;
        }
        more = more || d != 0;
        scale += !fraction;
    }
    /// The digits at the front of `p`, once no more are kept (a text of thousands of digits is nearly all such): how
    /// many there are. They only say whether one is not zero, and before the point each moves it.
    template <class Unit>
    std::size_t run(const Unit* p, std::size_t n, bool fraction) noexcept
    {
        if (count < kKept)
            return 0;
        std::size_t i = 0;
        unsigned any = 0;
        for (; i < n; ++i) {
            const unsigned d = unsigned(p[i]) - unsigned('0');
            if (d > 9)
                break;
            any |= d;
        }
        more = more || any != 0;
        if (!fraction)
            scale += std::int64_t(i);
        return i;
    }
    /// The number, times ten to `exponent`.
    double value(bool negative, std::int64_t exponent) const noexcept;
};

/// The digits of a whole number in a radix other than ten, a digit at a time. In a radix that is a power of two the
/// answer is the nearest double, rounded once (adding digit by digit in a double rounds at every step, and comes out
/// one off past 2^53); in any other the language leaves it to the implementation, and this adds up as V8 does.
struct RadixDigits
{
    explicit RadixDigits(int radix = 16) noexcept { reset(radix); }
    void reset(int radix) noexcept
    {
        *this = RadixDigits(Raw());
        radix_ = radix;
        shift_ = radix == 2 ? 1 : radix == 4 ? 2 : radix == 8 ? 3 : radix == 16 ? 4 : radix == 32 ? 5 : 0;
    }
    void digit(int d) noexcept
    {
        if (!shift_) {
            if (!d && multiplier_ == 1)
                return;  // (a zero in front is no digit of a part)
            // Parts of as many digits as keep the part and its multiplier in 32 bits, each added in one step.
            std::uint32_t m = multiplier_ * std::uint32_t(radix_);
            if (m > 0xFFFFFFFFu / 36) {
                sum_ = sum_ * multiplier_ + part_;
                part_ = 0;
                m = std::uint32_t(radix_);
            }
            part_ = part_ * std::uint32_t(radix_) + std::uint32_t(d);
            multiplier_ = m;
            return;
        }
        if (over_) {
            exponent_ += shift_;
            zeroTail_ = zeroTail_ && d == 0;
            return;
        }
        number_ = (number_ << shift_) | std::uint64_t(d);
        if (const std::uint64_t overflow = number_ >> 53) {
            droppedBits_ = overflow >= 16 ? 5 : overflow >= 8 ? 4 : overflow >= 4 ? 3 : overflow >= 2 ? 2 : 1;
            dropped_ = number_ & ((std::uint64_t(1) << droppedBits_) - 1);
            number_ >>= droppedBits_;
            exponent_ = droppedBits_;
            over_ = true;
        }
    }
    double value() const noexcept
    {
        if (!shift_)
            return sum_ * multiplier_ + part_;
        if (!over_)
            return double(number_);
        std::uint64_t n = number_;
        const std::uint64_t middle = std::uint64_t(1) << (droppedBits_ - 1);
        if (dropped_ > middle || (dropped_ == middle && ((n & 1) || !zeroTail_)))
            ++n;
        std::int64_t e = exponent_;
        if (n & (std::uint64_t(1) << 53)) {
            ++e;
            n >>= 1;
        }
        return std::ldexp(double(n), e > 4000 ? 4000 : int(e));
    }

private:
    struct Raw
    {};
    explicit RadixDigits(Raw) noexcept {}
    int radix_ = 16;
    int shift_ = 4;  ///< the bits of a digit when the radix is a power of two, else 0
    std::uint64_t number_ = 0;   ///< the first 53 bits
    std::uint64_t dropped_ = 0;  ///< the bits of the digit that went past them
    std::int64_t exponent_ = 0;  ///< the bits behind `number_`
    int droppedBits_ = 0;
    bool over_ = false;
    bool zeroTail_ = true;  ///< every digit after that one was zero
    double sum_ = 0;
    std::uint32_t part_ = 0;
    std::uint32_t multiplier_ = 1;
};

/// `Number(string)`, or `parseFloat(string)`, of text that comes a piece at a time: a rope is not joined to be read
/// as a number.
class NumberScanner
{
public:
    enum class Mode : std::uint8_t
    {
        Number,  ///< the whole text is a number, or the answer is NaN
        Prefix,  ///< `parseFloat`: as much of the front as is a decimal number
    };
    explicit NumberScanner(Mode mode = Mode::Number) noexcept : prefix_(mode == Mode::Prefix) {}
    /// The next units, or bytes that are units below 256. False once nothing that follows changes the answer.
    bool feed(const Char* units, std::size_t count) noexcept;
    bool feed(const std::uint8_t* bytes, std::size_t count) noexcept;
    double finish() const noexcept;

private:
    enum class At : std::uint8_t
    {
        Start,     ///< nothing but white space so far
        Sign,      ///< after `+` or `-`
        Zero,      ///< after a first `0`, which `x`, `o` or `b` may follow
        Int,       ///< in the digits before the point
        Dot,       ///< after a point that no digit came before
        Frac,      ///< after the point
        ExpStart,  ///< after `e`
        ExpSign,   ///< after the sign of the exponent
        Exp,       ///< in the digits of the exponent
        Radix,     ///< in the digits behind `0x`, `0o`, `0b`
        Word,      ///< in `Infinity`
        WordEnd,   ///< after `Infinity`
        Trailing,  ///< in the white space behind the number
        Bad,
    };
    template <class Unit>
    bool scan(const Unit* p, std::size_t count) noexcept;

    KeptDigits digits_;
    std::int64_t exponent_ = 0;  ///< what follows `e`, without its sign; no more than 10^17
    RadixDigits radix_;
    int radixBase_ = 0;
    bool radixDigits_ = false;
    std::uint8_t word_ = 0;  ///< how much of `Infinity` was read
    At at_ = At::Start;
    At body_ = At::Start;  ///< where the number ended, once past it
    bool negative_ = false;
    bool exponentNegative_ = false;
    bool prefix_ = false;
};

/// `parseInt(string, radix)` of text that comes a piece at a time. `radix` is 2 to 36; with `prefixed`, `0x` in front
/// makes it 16.
class IntegerScanner
{
public:
    IntegerScanner(int radix, bool prefixed) noexcept : other_(radix), radix_(radix), prefixed_(prefixed) {}
    bool feed(const Char* units, std::size_t count) noexcept;
    bool feed(const std::uint8_t* bytes, std::size_t count) noexcept;
    double finish() const noexcept;

private:
    enum class At : std::uint8_t { Start, Sign, Zero, Digits, Done };
    template <class Unit>
    bool scan(const Unit* p, std::size_t count) noexcept;

    KeptDigits digits_;
    RadixDigits other_;
    int radix_;
    At at_ = At::Start;
    bool prefixed_;
    bool negative_ = false;
    bool any_ = false;
};

/// `parseInt` / `parseFloat`, which stop at the first character they cannot use.
double parseIntPrefix(StringView s, int radix);
double parseFloatPrefix(StringView s);
/// `parseInt(d)` for a number: what its text would give, usually without making the text.
double parseIntOfNumber(double d) noexcept;

/// What `Math.pow` and `**`, `Math.max`, `Math.min` and `Math.round` answer where C's functions say otherwise.
inline double numberPow(double x, double y) noexcept
{
    if (y == 0)
        return 1;
    if (std::isnan(y) || (std::isinf(y) && std::fabs(x) == 1))
        return std::numeric_limits<double>::quiet_NaN();
    return std::pow(x, y);
}
inline double numberMax(double a, double b) noexcept
{
    if (std::isnan(a) || std::isnan(b))
        return std::numeric_limits<double>::quiet_NaN();
    if (a == b)
        return std::signbit(a) ? b : a;
    return a > b ? a : b;
}
inline double numberMin(double a, double b) noexcept
{
    if (std::isnan(a) || std::isnan(b))
        return std::numeric_limits<double>::quiet_NaN();
    if (a == b)
        return std::signbit(a) ? a : b;
    return a < b ? a : b;
}
inline double numberRound(double d) noexcept
{
    if (!std::isfinite(d) || d == 0)
        return d;
    double r = std::floor(d);
    if (d - r >= 0.5)
        r += 1;
    return std::copysign(r, d);
}

}  // namespace ecmascript
}  // namespace internal
}  // namespace script
