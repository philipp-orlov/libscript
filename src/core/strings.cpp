// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// UTF-8 <-> UTF-16, the string hash, and the language-neutral number spelling.
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <cstring>

#include "base/hash.hpp"
#include "base/number.hpp"
#include "base/utf16.hpp"
#include "json/escape.hpp"
#include "script/internal/common.hpp"
#include "script/internal/decimal.hpp"

namespace script {
namespace internal {

std::string toUtf8(StringView s)
{
    std::string out;
    base::appendUtf8FromUtf16(s, out);
    return out;
}

String fromUtf8(std::string_view s)
{
    String out;
    base::appendUtf16FromUtf8(s, out);
    return out;
}

String ascii(std::string_view s)
{
    String out;
    out.reserve(s.size());
    for (char c : s)
        out.push_back(Char(std::uint8_t(c)));
    return out;
}

namespace {

/// The 128-bit product of two words, its halves folded: every bit of each input reaches the middle bits.
[[gnu::always_inline]] inline std::uint64_t fold(std::uint64_t a, std::uint64_t b) noexcept
{
    __extension__ typedef unsigned __int128 U128;
    const U128 r = static_cast<U128>(a) * b;
    return std::uint64_t(r) ^ std::uint64_t(r >> 64);
}

[[gnu::always_inline]] inline std::uint64_t word(const char* p) noexcept
{
    std::uint64_t w;
    std::memcpy(&w, p, 8);
    return w;
}

}  // namespace

std::size_t hashString(StringView s) noexcept
{
    // Up to 32 units (a name, a short string being interned): words from both ends, overlapping where the length is not a
    // multiple of eight bytes, and folded in pairs side by side; the length is mixed in. Longer: the general hash.
    const std::size_t n = s.size() * sizeof(Char);
    if (n > 64)
        return std::size_t(base::hashBytes64(s.data(), n));
    constexpr std::uint64_t k0 = 0xA0761D6478BD642Full, k1 = 0xE7037ED1A0B428DBull, k2 = 0x8EBC6AF09C88C6E3ull,
                            k3 = 0x589965CC75374CC3ull;
    const char* p = reinterpret_cast<const char*>(s.data());
    const std::uint64_t seed = n * k1;
    std::uint64_t h;
    if (n >= 8) {
        h = fold(word(p) ^ k0, word(p + n - 8) ^ seed);
        if (n > 16) {
            h ^= fold(word(p + 8) ^ k2, word(p + n - 16) ^ k3);
            if (n > 32)
                h ^= fold(word(p + 16) ^ k1, word(p + n - 24) ^ k0) ^ fold(word(p + 24) ^ k3, word(p + n - 32) ^ k2);
        }
    } else {
        std::uint64_t w = 0;
        if (n >= 4) {
            std::uint32_t a, b;
            std::memcpy(&a, p, 4);
            std::memcpy(&b, p + n - 4, 4);
            w = std::uint64_t(a) | std::uint64_t(b) << 32;
        } else if (n) {
            std::uint16_t a;
            std::memcpy(&a, p, 2);
            w = a;
        }
        h = fold(w ^ k0, seed ^ k2);
    }
    return std::size_t(fold(h ^ k3, seed ^ k0));
}

std::size_t hashLatin1(const std::uint8_t* p, std::size_t len) noexcept
{
    constexpr std::size_t kShort = 32;  // (up to here `hashString` has a way of its own)
    if (len <= kShort) {
        Char units[kShort];
        for (std::size_t i = 0; i < len; ++i)
            units[i] = p[i];
        return hashString(StringView(units, len));
    }
    // `base::hashBytes64` over the widened units, four at a time, with nothing widened in memory.
    constexpr std::uint64_t k1 = base::kGoldenRatio64, k2 = 0xC2B2AE3D27D4EB4Full;
    const auto units = [p](std::size_t i) {
        return std::uint64_t(p[i]) | std::uint64_t(p[i + 1]) << 16 | std::uint64_t(p[i + 2]) << 32 | std::uint64_t(p[i + 3]) << 48;
    };
    std::uint64_t h = k2 ^ (len * sizeof(Char) * k1);
    for (std::size_t i = 0; i < len - 4; i += 4) {
        h = (h ^ (units(i) * k1)) * k2;
        h ^= h >> 29;
    }
    h = (h ^ (units(len - 4) * k1)) * k2;
    h ^= h >> 33;
    h *= 0xFF51AFD7ED558CCDull;
    h ^= h >> 33;
    h *= 0xC4CEB9FE1A85EC53ull;
    h ^= h >> 33;
    return std::size_t(h);
}

AsciiText::AsciiText(StringView s)
{
    char* out = small_;
    if (s.size() > sizeof small_) {
        large_.resize(s.size());
        out = large_.data();
    }
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] > 0x7f) {
            ascii_ = false;
            return;
        }
        out[i] = char(s[i]);
    }
    view_ = std::string_view(out, s.size());
}

void appendJsonQuoted(StringView s, String& out)
{
    struct Sink
    {
        String& out;
        void put(const Char* p, std::size_t n) { out.append(p, n); }
        void put(const char* p, std::size_t n)
        {
            for (std::size_t i = 0; i < n; ++i)
                out.push_back(Char(std::uint8_t(p[i])));
        }
    } sink{out};
    out.push_back(u'"');
    json::escapeUnitsTo<Sink, Char>(sink, s);
    out.push_back(u'"');
}

void appendPlainDecimal(const char* digits, int count, int pointPosition, String& out)
{
    const auto put = [&](const char* text, int n) {
        for (int i = 0; i < n; ++i)
            out.push_back(Char(std::uint8_t(text[i])));
    };
    if (pointPosition <= 0) {
        out.append(u"0.");
        out.append(std::size_t(-pointPosition), u'0');
        put(digits, count);
    } else if (count <= pointPosition) {
        put(digits, count);
        out.append(std::size_t(pointPosition - count), u'0');
    } else {
        put(digits, pointPosition);
        out.push_back(u'.');
        put(digits + pointPosition, count - pointPosition);
    }
}

base::ShortestDigits shortestDigits(double value) noexcept
{
    base::ShortestDigits out;  // (made where the caller has it: no copy waits for the digits just written)
    int exponent;
    if (const std::uint64_t n = decimal::shortest(value, &exponent)) {
        out.count = decimal::length(n);
        out.pointPosition = out.count + exponent;
        decimal::writeDigits(out.digits, n, out.count);
    } else {
        out = base::shortestDigits(value);
    }
    return out;
}

std::size_t formatNumber(double d, Char* out) noexcept
{
    Char* p = out;
    const auto text = [&](const char* s) {
        while (*s)
            *p++ = Char(std::uint8_t(*s++));
        return std::size_t(p - out);
    };
    if (std::isnan(d))
        return text("NaN");
    if (d == 0)
        return text("0");
    if (std::isinf(d))
        return text(d < 0 ? "-Infinity" : "Infinity");
    if (d < 0)
        *p++ = u'-';
    const double a = std::fabs(d);

    if (a < 9007199254740992.0 && a == std::trunc(a)) {
        const std::uint64_t whole = std::uint64_t(a);
        const int count = decimal::length(whole);
        decimal::writeDigits(p, whole, count);
        return std::size_t(p + count - out);
    }
    // The usual fraction.
    if (a >= 1e-6 && a < 9007199254740992.0) {
        std::uint8_t bytes[decimal::kFractionRoom];
        const std::size_t n = std::size_t(decimal::writeFraction(bytes, a, std::uint64_t(a)) - bytes);
        for (std::size_t i = 0; i < n; ++i)
            p[i] = Char(bytes[i]);
        return std::size_t(p + n - out);
    }

    const base::ShortestDigits shortest = shortestDigits(a);
    const int n = shortest.pointPosition;
    const int k = shortest.count;
    const auto put = [&](const char* s, int count) {
        for (int i = 0; i < count; ++i)
            *p++ = Char(std::uint8_t(s[i]));
    };
    if (-6 < n && n <= 21) {
        // (As `appendPlainDecimal`.)
        if (n <= 0) {
            *p++ = u'0';
            *p++ = u'.';
            for (int i = 0; i < -n; ++i)
                *p++ = u'0';
            put(shortest.digits, k);
        } else if (k <= n) {
            put(shortest.digits, k);
            for (int i = 0; i < n - k; ++i)
                *p++ = u'0';
        } else {
            put(shortest.digits, n);
            *p++ = u'.';
            put(shortest.digits + n, k - n);
        }
        return std::size_t(p - out);
    }
    *p++ = Char(std::uint8_t(shortest.digits[0]));
    if (k > 1) {
        *p++ = u'.';
        put(shortest.digits + 1, k - 1);
    }
    int e = n - 1;
    *p++ = u'e';
    *p++ = e >= 0 ? u'+' : u'-';
    e = std::abs(e);
    if (e >= 100)
        *p++ = Char(u'0' + e / 100);
    if (e >= 10)
        *p++ = Char(u'0' + e / 10 % 10);
    *p++ = Char(u'0' + e % 10);
    return std::size_t(p - out);
}

String numberToString(double d)
{
    Char text[kMaxNumberText];
    return String(text, formatNumber(d, text));
}

}  // namespace internal
}  // namespace script
