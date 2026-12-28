// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Number formatting and parsing, following ECMA-262 section 7.1.

#include <charconv>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>
#include <string_view>
#include <system_error>

#include "base/ascii.hpp"
#include "base/classic_locale.hpp"
#include "base/number.hpp"
#include "script/internal/ecmascript/numconv.hpp"

namespace script {
namespace internal {
namespace ecmascript {

namespace {

bool isSpace(Char c) noexcept
{
    if (c < 0x80)
        return c == u' ' || (c >= u'\t' && c <= u'\r');
    // The white space and the line ends of the language: every space separator of Unicode is one.
    return c == 0x00a0 || c == 0xfeff || c == 0x2028 || c == 0x2029 || c == 0x1680 || (c >= 0x2000 && c <= 0x200a) ||
           c == 0x202f || c == 0x205f || c == 0x3000;
}

/// The grammar of a decimal literal has digits or a point up front; the words a
/// C library would also read as numbers (`inf`, `nan`) are not numbers here.
bool startsLikeANumber(std::string_view text) noexcept
{
    const std::size_t at = !text.empty() && (text[0] == '+' || text[0] == '-') ? 1 : 0;
    return at < text.size() && (text[at] == '.' || (text[at] >= '0' && text[at] <= '9'));
}

}  // namespace

bool isWhiteSpace(Char c) noexcept
{
    return isSpace(c);
}

String numberToStringRadix(double d, int radix)
{
    if (radix == 10)
        return numberToString(d);
    if (std::isnan(d))
        return ascii("NaN");
    if (std::isinf(d))
        return ascii(d > 0 ? "Infinity" : "-Infinity");

    const bool negative = d < 0;
    d = std::fabs(d);
    static const char* kDigits = "0123456789abcdefghijklmnopqrstuvwxyz";

    double integral = std::floor(d);
    double fraction = d - integral;
    if (fraction == 0 && integral < 9007199254740992.0) {
        Char text[56];
        Char* const end = text + sizeof text / sizeof *text;
        Char* p = end;
        std::uint64_t n = std::uint64_t(integral);
        const std::uint64_t base = std::uint64_t(radix);
        if ((base & (base - 1)) == 0) {
            const int shift = __builtin_ctzll(base);
            do {
                *--p = Char(kDigits[n & (base - 1)]);
                n >>= shift;
            } while (n);
        } else {
            do {
                *--p = Char(kDigits[n % base]);
                n /= base;
            } while (n);
        }
        if (negative)
            *--p = u'-';
        return String(p, std::size_t(end - p));
    }

    // The digits after the point, as few as tell this double from the next one: `delta` is half the way to it, and the
    // last digit is rounded (a carry goes as far as it has to, into the whole part too). V8 and JavaScriptCore do the same.
    std::string after;
    double delta = std::max(0.5 * (std::nextafter(d, HUGE_VAL) - d), std::numeric_limits<double>::denorm_min());
    while (fraction >= delta) {
        fraction *= radix;
        delta *= radix;
        const int digit = int(fraction);
        after.push_back(kDigits[digit]);
        fraction -= digit;
        if ((fraction > 0.5 || (fraction == 0.5 && (digit & 1))) && fraction + delta > 1) {
            while (!after.empty() && after.back() == kDigits[radix - 1])
                after.pop_back();
            if (after.empty())
                integral += 1;
            else
                after.back() = *(std::strchr(kDigits, after.back()) + 1);
            break;
        }
    }

    std::string whole;
    if (integral == 0) {
        whole = "0";
    } else {
        // The digits below what a double holds are 0. The rest come from an exact remainder: a remainder from a
        // rounded quotient can be out of range.
        while (integral / radix >= 9007199254740992.0) {
            integral /= radix;
            whole.push_back('0');
        }
        while (integral >= 1) {
            const double r = std::fmod(integral, radix);
            whole.push_back(kDigits[int(r)]);
            integral = (integral - r) / radix;
        }
        std::reverse(whole.begin(), whole.end());
    }

    if (!after.empty())
        whole += "." + after;
    return ascii(negative ? "-" + whole : whole);
}

namespace {

/// Adds one to a string of decimal digits; a carry out of the first digit
/// grows the string by a leading 1.
void incrementDigits(std::string& digits)
{
    for (std::size_t i = digits.size(); i-- > 0;) {
        if (digits[i] != '9') {
            ++digits[i];
            return;
        }
        digits[i] = '0';
    }
    digits.insert(digits.begin(), '1');
}

/// Whether the exact digits `rest` that follow a cut round the kept digits up.
/// glibc prints the exact binary value, so `rest` is an exact tie only when it
/// is a 5 followed by zeros.
bool roundsUp(std::string_view rest, char lastKept, RoundTies ties)
{
    if (rest.empty() || rest[0] < '5')
        return false;
    if (rest[0] > '5' || ties == RoundTies::AwayFromZero)
        return true;
    for (std::size_t i = 1; i < rest.size(); ++i)
        if (rest[i] != '0')
            return true;
    return (lastKept - '0') % 2 != 0;
}

__extension__ typedef unsigned __int128 U128;

/// |d| * 10^fraction rounded to a whole number: |d| is m / 2^s exactly, and m * 10^fraction fits in 128 bits. False when it
/// does not fit (a long fraction, a very large or a very small number).
bool scaledExact(double d, int fraction, RoundTies ties, U128& out)
{
    int exp = 0;
    const double f = std::frexp(std::fabs(d), &exp);
    if (fraction > 22 || exp > 53 || exp < -60)
        return false;
    const unsigned s = unsigned(53 - exp);
    U128 n = std::uint64_t(std::ldexp(f, 53));
    for (int k = 0; k < fraction; ++k)
        n *= 10;
    out = n >> s;
    if (s > 0) {
        const U128 rest = n - (out << s), half = static_cast<U128>(1) << (s - 1);
        if (rest > half || (rest == half && (ties == RoundTies::AwayFromZero || (out & 1))))
            ++out;
    }
    return true;
}

/// The decimal digits of |d| rounded to `count` significant digits. `exp10` is
/// the exponent of the first digit.
std::string significantDigits(double d, int count, int& exp10, RoundTies ties)
{
    // By whole numbers, where they fit: the first digit's place is guessed, and is one off at most.
    if (count <= 17) {
        std::uint64_t least = 1;  // of `count` digits
        for (int k = 1; k < count; ++k)
            least *= 10;
        int first = int(std::floor(std::log10(std::fabs(d))));
        U128 q;
        for (int k = 0; k < 3 && count - 1 - first >= 0 && scaledExact(d, count - 1 - first, ties, q); ++k) {
            if (q < least) {
                --first;
            } else if (q >= static_cast<U128>(least) * 10) {
                ++first;  // (also when it was rounded up to one digit more)
            } else {
                // (A 1 and zeros may be a number below that, rounded up: its digits begin one place later.)
                U128 finer;
                if (q == least && !scaledExact(d, count - first, ties, finer))
                    break;
                if (q == least && finer < static_cast<U128>(least) * 10) {
                    q = finer;
                    --first;
                }
                exp10 = first;
                std::string digits(std::size_t(count), '0');
                std::uint64_t left = std::uint64_t(q);
                for (std::size_t at = digits.size(); at-- > 0; left /= 10)
                    digits[at] = char('0' + int(left % 10));
                return digits;
            }
        }
    }
    // From the shortest digits that read back as |d|: a cut in them rounds as one in the exact value does, unless what is
    // cut off is a 5 alone (the exact value may be on either side); and 15 digits or fewer that read back are the exact
    // value's, zeros after them.
    const base::ShortestDigits shortest = base::shortestDigits(std::fabs(d));
    const bool cut = shortest.count > count;
    if (cut ? shortest.count > count + 1 || shortest.digits[count] != '5' : count <= 15 && std::fabs(d) >= 1e-300) {
        exp10 = shortest.pointPosition - 1;
        std::string digits(shortest.digits, std::size_t(cut ? count : shortest.count));
        digits.resize(std::size_t(count), '0');
        if (cut && shortest.digits[count] >= '5') {
            incrementDigits(digits);
            if (digits.size() > std::size_t(count)) {
                digits.pop_back();
                ++exp10;
            }
        }
        return digits;
    }
    base::ClassicLocale classic;
    char buf[1024];
    std::snprintf(buf, sizeof buf, "%.800e", std::fabs(d));
    std::string digits(1, buf[0]);
    const char* p = buf + 2;
    for (; *p != 'e'; ++p)
        digits += *p;
    exp10 = std::atoi(p + 1);
    const std::size_t n = std::size_t(count);
    const bool up = n < digits.size() && roundsUp(std::string_view(digits).substr(n), digits[n - 1], ties);
    digits.resize(n, '0');
    if (up) {
        incrementDigits(digits);
        if (digits.size() > n) {
            digits.pop_back();
            ++exp10;
        }
    }
    return digits;
}

String exponentialForm(const std::string& digits, int exp10, bool negative)
{
    std::string out = negative ? "-" : "";
    out += digits[0];
    if (digits.size() > 1) {
        out += '.';
        out.append(digits, 1, std::string::npos);
    }
    out += exp10 < 0 ? "e-" : "e+";
    out += std::to_string(std::abs(exp10));
    return ascii(out.c_str());
}

/// |d| with `fraction` digits after the point, by whole numbers (`scaledExact`). False when it does not fit.
bool fixedDigitsExact(double d, int fraction, RoundTies ties, std::string& out)
{
    U128 q;
    if (!scaledExact(d, fraction, ties, q))
        return false;
    char buf[48];
    char* p = buf + sizeof buf;
    int count = 0;
    // (Digits by 128-bit division only while the number needs it.)
    for (; q >> 64 != 0; ++count) {
        if (count == fraction && fraction != 0)
            *--p = '.';
        *--p = char('0' + int(q % 10));
        q /= 10;
    }
    for (std::uint64_t low = std::uint64_t(q); low != 0 || count <= fraction; ++count) {
        if (count == fraction && fraction != 0)
            *--p = '.';
        *--p = char('0' + int(low % 10));
        low /= 10;
    }
    out.assign(p, std::size_t(buf + sizeof buf - p));
    return true;
}

/// |d| with `fraction` digits after the point.
std::string fixedDigits(double d, int fraction, RoundTies ties)
{
    std::string exact;
    if (fixedDigitsExact(d, fraction, ties, exact))
        return exact;
    base::ClassicLocale classic;
    char buf[1500];
    std::snprintf(buf, sizeof buf, "%.1100f", std::fabs(d));
    const char* point = std::strchr(buf, '.');
    std::string digits(buf, std::size_t(point - buf));
    digits.append(point + 1, std::size_t(fraction));
    if (roundsUp(point + 1 + fraction, digits.back(), ties))
        incrementDigits(digits);
    const std::size_t intLength = digits.size() - std::size_t(fraction);
    if (fraction == 0)
        return digits;
    return digits.substr(0, intLength) + '.' + digits.substr(intLength);
}

}  // namespace

String numberToFixed(double d, int digits, RoundTies ties)
{
    if (std::isnan(d))
        return ascii("NaN");
    if (std::fabs(d) >= 1e21 || std::isinf(d))
        return numberToString(d);
    std::string out = fixedDigits(d, digits, ties);
    if (d < 0)
        out.insert(out.begin(), '-');
    return ascii(out.c_str());
}

String numberToExponential(double d, int digits, RoundTies ties)
{
    if (std::isnan(d))
        return ascii("NaN");
    if (std::isinf(d))
        return numberToString(d);
    if (d == 0)
        return exponentialForm(std::string(std::size_t(digits) + 1, '0'), 0, false);
    int exp10 = 0;
    const std::string sig = significantDigits(d, digits + 1, exp10, ties);
    return exponentialForm(sig, exp10, d < 0);
}

String numberToPrecision(double d, int digits, RoundTies ties)
{
    if (std::isnan(d))
        return ascii("NaN");
    if (std::isinf(d))
        return numberToString(d);
    if (d == 0)
        return numberToFixed(0.0, digits - 1);
    int exp10 = 0;
    const std::string sig = significantDigits(d, digits, exp10, ties);
    if (exp10 < -6 || exp10 >= digits)
        return exponentialForm(sig, exp10, d < 0);
    std::string out = d < 0 ? "-" : "";
    if (exp10 >= 0) {
        out.append(sig, 0, std::size_t(exp10) + 1);
        if (std::size_t(exp10) + 1 < sig.size()) {
            out += '.';
            out.append(sig, std::size_t(exp10) + 1, std::string::npos);
        }
    } else {
        out += "0.";
        out.append(std::size_t(-exp10 - 1), '0');
        out += sig;
    }
    return ascii(out.c_str());
}

double stringToNumber(StringView s)
{
    // Up to fifteen decimal digits, with a sign and a point perhaps, and nothing else (an id, a count, a price): a double holds the
    // number they spell exactly, and the power of ten, so one division rounds as the decimal text does.
    if (s.size() - 1 < 16) {
        static constexpr double kTen[] = {1e0, 1e1, 1e2, 1e3, 1e4, 1e5, 1e6, 1e7, 1e8, 1e9, 1e10, 1e11, 1e12, 1e13, 1e14, 1e15};
        const bool negative = s[0] == u'-';
        std::uint64_t n = 0;
        std::size_t i = negative, digits = 0, point = 0;
        for (; i < s.size() && s[i] >= u'0' && s[i] <= u'9'; ++i, ++digits)
            n = n * 10 + std::uint64_t(s[i] - u'0');
        if (i < s.size() && s[i] == u'.')
            for (++i, point = digits; i < s.size() && s[i] >= u'0' && s[i] <= u'9'; ++i, ++digits)
                n = n * 10 + std::uint64_t(s[i] - u'0');
        else
            point = digits;
        if (i == s.size() && digits - 1 < 15) {
            const double value = double(n) / kTen[digits - point];
            return negative ? -value : value;
        }
    }
    // A text of thousands of characters, seldom a number at all: read where it lies, with no copy of it made.
    if (s.size() > 1024) {
        NumberScanner scan(NumberScanner::Mode::Number);
        scan.feed(s.data(), s.size());
        return scan.finish();
    }
    std::size_t begin = 0;
    std::size_t end = s.size();
    while (begin < end && isSpace(s[begin]))
        ++begin;
    while (end > begin && isSpace(s[end - 1]))
        --end;
    if (begin == end)
        return 0;

    StringView body = s.substr(begin, end - begin);
    if (body.size() > 2 && body[0] == u'0') {
        int radix = 0;
        if (body[1] == u'x' || body[1] == u'X')
            radix = 16;
        else if (body[1] == u'o' || body[1] == u'O')
            radix = 8;
        else if (body[1] == u'b' || body[1] == u'B')
            radix = 2;
        if (radix) {
            RadixDigits acc(radix);
            for (std::size_t i = 2; i < body.size(); ++i) {
                const int v = base::digitValue(body[i]);
                if (v < 0 || v >= radix)
                    return std::nan("");
                acc.digit(v);
            }
            return acc.value();
        }
    }

    const AsciiText text(body);
    if (!text.isAscii())
        return std::nan("");
    const std::string_view narrow = text.view();
    if (narrow == "Infinity" || narrow == "+Infinity")
        return std::numeric_limits<double>::infinity();
    if (narrow == "-Infinity")
        return -std::numeric_limits<double>::infinity();
    if (!startsLikeANumber(narrow))
        return std::nan("");
    const base::ParsedDouble parsed = base::parseDouble(narrow);
    return parsed.consumed == narrow.size() ? parsed.value : std::nan("");
}

double KeptDigits::value(bool negative, std::int64_t exponent) const noexcept
{
    if (!count)
        return negative ? -0.0 : 0.0;
    // The digits kept, one more when something that is not zero was left out (it is past every digit that decides
    // the rounding, and only says that the number is above the kept digits), and the power of ten.
    char text[kKept + 32];
    std::size_t length = 0;
    if (negative)
        text[length++] = '-';
    std::memcpy(text + length, kept, count);
    length += count;
    std::int64_t power = scale + exponent;
    if (more) {
        text[length++] = '1';
        --power;
    }
    // (Past these the number is zero or infinite whatever its digits: there are 801 of them at most.)
    power = std::max<std::int64_t>(-4000, std::min<std::int64_t>(4000, power));
    length += std::size_t(std::snprintf(text + length, 16, "e%d", int(power)));
    return base::parseDouble(std::string_view(text, length)).value;
}

template <class Unit>
bool NumberScanner::scan(const Unit* p, std::size_t count) noexcept
{
    static const char kWord[] = "Infinity";
    for (std::size_t i = 0; i < count; ++i) {
        const Char c = Char(p[i]);
        const bool isDigit = c >= u'0' && c <= u'9';
        const At from = at_;
        // What ends the number: in the whole text white space may follow and nothing else; a prefix ends anywhere.
        const auto end = [&](bool space) {
            if (prefix_ || space)
                body_ = from;
            at_ = prefix_ || !space ? At::Bad : At::Trailing;
        };
        switch (at_) {
            case At::Start:
                if (isSpace(c))
                    continue;
                if (c == u'+' || c == u'-') {
                    negative_ = c == u'-';
                    at_ = At::Sign;
                    continue;
                }
                if (c == u'0') {
                    at_ = At::Zero;
                    continue;
                }
                [[fallthrough]];
            case At::Sign:
                if (isDigit) {
                    digits_.digit(c - u'0', false);
                    at_ = At::Int;
                } else if (c == u'.') {
                    at_ = At::Dot;
                } else if (c == u'I') {
                    word_ = 1;
                    at_ = At::Word;
                } else {
                    end(false);
                }
                continue;
            case At::Zero:
                if (!prefix_ && (c == u'x' || c == u'X' || c == u'o' || c == u'O' || c == u'b' || c == u'B')) {
                    radixBase_ = c == u'x' || c == u'X' ? 16 : c == u'o' || c == u'O' ? 8 : 2;
                    radix_.reset(radixBase_);
                    at_ = At::Radix;
                    continue;
                }
                at_ = At::Int;
                [[fallthrough]];
            case At::Int:
                if (isDigit) {
                    digits_.digit(c - u'0', false);
                    i += digits_.run(p + i + 1, count - i - 1, false);
                } else if (c == u'.')
                    at_ = At::Frac;
                else if (c == u'e' || c == u'E')
                    at_ = At::ExpStart;
                else
                    end(isSpace(c));
                continue;
            case At::Dot:
                if (isDigit) {
                    digits_.digit(c - u'0', true);
                    at_ = At::Frac;
                } else {
                    end(false);
                }
                continue;
            case At::Frac:
                if (isDigit) {
                    digits_.digit(c - u'0', true);
                    i += digits_.run(p + i + 1, count - i - 1, true);
                } else if (c == u'e' || c == u'E')
                    at_ = At::ExpStart;
                else
                    end(isSpace(c));
                continue;
            case At::ExpStart:
                if (c == u'+' || c == u'-') {
                    exponentNegative_ = c == u'-';
                    at_ = At::ExpSign;
                    continue;
                }
                [[fallthrough]];
            case At::ExpSign:
                if (!isDigit) {
                    end(false);
                    continue;
                }
                at_ = At::Exp;
                [[fallthrough]];
            case At::Exp:
                if (isDigit) {
                    if (exponent_ < 100000000000000000ll)
                        exponent_ = exponent_ * 10 + (c - u'0');
                } else {
                    end(isSpace(c));
                }
                continue;
            case At::Radix: {
                const int v = base::digitValue(c);
                if (v >= 0 && v < radixBase_) {
                    radix_.digit(v);
                    radixDigits_ = true;
                } else {
                    end(isSpace(c) && radixDigits_);
                }
                continue;
            }
            case At::Word:
                if (c == Char(kWord[word_])) {
                    if (++word_ == 8)
                        at_ = At::WordEnd;
                } else {
                    end(false);
                }
                continue;
            case At::WordEnd:
                end(isSpace(c));
                continue;
            case At::Trailing:
                if (!isSpace(c))
                    at_ = At::Bad;
                continue;
            case At::Bad: return false;
        }
    }
    return at_ != At::Bad;
}

bool NumberScanner::feed(const Char* units, std::size_t count) noexcept
{
    return scan(units, count);
}

bool NumberScanner::feed(const std::uint8_t* bytes, std::size_t count) noexcept
{
    return scan(bytes, count);
}

double NumberScanner::finish() const noexcept
{
    At last = at_ == At::Trailing || (prefix_ && at_ == At::Bad) ? body_ : at_;
    bool exponent = true;
    if (prefix_) {
        if (last == At::Start)
            return std::nan("");  // (no text is no number here, where `Number` reads it as zero)
        if (last == At::ExpStart || last == At::ExpSign) {  // `1e`, `1e+`: the number before the `e`
            last = At::Int;
            exponent = false;
        }
    }
    switch (last) {
        case At::Start: return 0;
        case At::Zero:
        case At::Int:
        case At::Frac:
        case At::Exp: return digits_.value(negative_, !exponent ? 0 : exponentNegative_ ? -exponent_ : exponent_);
        case At::Radix: return radixDigits_ ? radix_.value() : std::nan("");
        case At::WordEnd: return negative_ ? -std::numeric_limits<double>::infinity() : std::numeric_limits<double>::infinity();
        default: return std::nan("");
    }
}

template <class Unit>
bool IntegerScanner::scan(const Unit* p, std::size_t count) noexcept
{
    for (std::size_t i = 0; i < count; ++i) {
        const Char c = Char(p[i]);
        switch (at_) {
            case At::Start:
                if (isSpace(c))
                    continue;
                if (c == u'+' || c == u'-') {
                    negative_ = c == u'-';
                    at_ = At::Sign;
                    continue;
                }
                [[fallthrough]];
            case At::Sign:
                if (prefixed_ && c == u'0') {
                    any_ = true;
                    at_ = At::Zero;
                    continue;
                }
                at_ = At::Digits;
                [[fallthrough]];
            case At::Digits: break;
            case At::Zero:
                at_ = At::Digits;
                if (c == u'x' || c == u'X') {
                    radix_ = 16;
                    other_.reset(16);
                    any_ = false;
                    continue;
                }
                break;
            case At::Done: return false;
        }
        const int v = base::digitValue(c);
        if (v < 0 || v >= radix_) {
            at_ = At::Done;
            return false;
        }
        any_ = true;
        if (radix_ == 10)
            digits_.digit(v, false);
        else
            other_.digit(v);
    }
    return true;
}

bool IntegerScanner::feed(const Char* units, std::size_t count) noexcept
{
    return scan(units, count);
}

bool IntegerScanner::feed(const std::uint8_t* bytes, std::size_t count) noexcept
{
    return scan(bytes, count);
}

double IntegerScanner::finish() const noexcept
{
    if (!any_)
        return std::nan("");
    if (radix_ == 10)
        return digits_.value(negative_, 0);
    return negative_ ? -other_.value() : other_.value();
}

double parseIntOfNumber(double d) noexcept
{
    if (std::isnan(d) || std::isinf(d))
        return std::numeric_limits<double>::quiet_NaN();  // "NaN", "Infinity"
    if (d == 0)
        return 0;
    // Below 2^53 a number prints its whole part exactly, and that is the answer.
    const double size = std::fabs(d);
    if (size >= 1e-6 && size < 9007199254740992.0)
        return std::trunc(d);
    const base::ShortestDigits shortest = base::shortestDigits(size);
    if (size >= 1e-6 && size < 1e21) {
        // Up to 1e21 it prints its shortest digits padded with zeros (a whole number here: at least 2^53), which need not
        // read back as the number.
        char text[32];
        std::size_t length = 0;
        for (int k = 0; k < shortest.count; ++k)
            text[length++] = shortest.digits[k];
        for (int k = shortest.count; k < shortest.pointPosition && length < sizeof text; ++k)
            text[length++] = '0';
        const double back = base::parseDouble(std::string_view(text, length)).value;
        return d < 0 ? -back : back;
    }
    // One that prints with an exponent stops at its first digit, which is the first of its shortest digits.
    const double digit = double(shortest.digits[0] - '0');
    return d < 0 ? -digit : digit;
}

double parseIntPrefix(StringView s, int radix)
{
    std::size_t i = 0;
    while (i < s.size() && isSpace(s[i]))
        ++i;
    int sign = 1;
    if (i < s.size() && (s[i] == u'+' || s[i] == u'-')) {
        sign = s[i] == u'-' ? -1 : 1;
        ++i;
    }
    if (radix == 0) {
        if (i + 1 < s.size() && s[i] == u'0' && (s[i + 1] == u'x' || s[i + 1] == u'X')) {
            radix = 16;
            i += 2;
        } else {
            radix = 10;
        }
    } else if (radix == 16 && i + 1 < s.size() && s[i] == u'0' &&
               (s[i + 1] == u'x' || s[i + 1] == u'X')) {
        i += 2;
    }
    if (radix < 2 || radix > 36)
        return std::nan("");

    if (radix == 10) {
        // Correctly rounded, as the standard asks up to 20 significant digits: adding digit by digit in a double is not.
        std::string digits;
        for (; i < s.size() && s[i] >= u'0' && s[i] <= u'9'; ++i)
            digits.push_back(char(s[i]));
        if (digits.empty())
            return std::nan("");
        // A whole number can only be too large, never too small: infinity then.
        return sign * base::parseDouble(digits).value;
    }
    RadixDigits acc(radix);
    bool any = false;
    for (; i < s.size(); ++i) {
        const int v = base::digitValue(s[i]);
        if (v < 0 || v >= radix)
            break;
        acc.digit(v);
        any = true;
    }
    return any ? sign * acc.value() : std::nan("");
}

double parseFloatPrefix(StringView s)
{
    std::size_t i = 0;
    while (i < s.size() && isSpace(s[i]))
        ++i;
    std::size_t end = i;
    while (end < s.size() && s[end] < 0x80)
        ++end;
    const AsciiText text(s.substr(i, end - i));
    const std::string_view narrow = text.view();
    if (narrow.substr(0, 8) == "Infinity" || narrow.substr(0, 9) == "+Infinity")
        return std::numeric_limits<double>::infinity();
    if (narrow.substr(0, 9) == "-Infinity")
        return -std::numeric_limits<double>::infinity();
    if (!startsLikeANumber(narrow))
        return std::nan("");
    const base::ParsedDouble parsed = base::parseDouble(narrow);
    return parsed.consumed ? parsed.value : std::nan("");
}

}  // namespace ecmascript
}  // namespace internal
}  // namespace script
