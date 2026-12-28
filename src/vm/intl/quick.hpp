// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The usual numbers and dates of a formatter, written with no call of ICU. A formatter that is used again learns from what
// ICU gives: the signs around a number and between its groups, and for a date the pattern with the locale's names. It
// keeps this only when it writes a list of samples just as ICU does; for the rest (`write` gives 0) ICU is asked.
// natives.cpp includes this.
#pragma once

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <initializer_list>
#include <iterator>
#include <string>
#include <string_view>
#include <vector>

#include "script/internal/decimal.hpp"

namespace script {
namespace internal {

/// Room for every text of `write`.
constexpr std::size_t kQuickText = 192;

/// A pointer that writes text up to `kQuickText` units and drops the rest.
struct QuickOut
{
    char16_t* const begin;
    std::size_t size = 0;
    void put(char16_t c)
    {
        if (size < kQuickText)
            begin[size] = c;
        ++size;
    }
    void put(std::u16string_view s)
    {
        for (char16_t c : s)
            put(c);
    }
    std::size_t done() const { return size <= kQuickText ? size : 0; }
};

/// Counts the uses of a formatter: the second one learns.
struct QuickUse
{
    enum State : unsigned char { Off, First, Second, On };
    State state = Off;
    template <class F>
    bool on(F&& learn)
    {
        if (state == On)
            return true;
        if (state == First)
            state = Second;
        else if (state == Second)
            state = learn() ? On : Off;
        return state == On;
    }
};

/// Numbers with a fixed range of fraction digits, rounded half away from zero, in a plain notation.
class QuickNumber
{
public:
    QuickUse use;

    void set(int minFraction, int maxFraction, bool percent)
    {
        minFraction_ = minFraction;
        maxFraction_ = maxFraction;
        scale_ = percent ? 2 : 0;
        use.state = QuickUse::First;
    }

    /// `text(x)`: what ICU writes.
    template <class F>
    bool learn(F&& text)
    {
        const double unit = scale_ ? 0.01 : 1;
        if (!shape(text(1234567 * unit), 7, around_[0]) || !shape(text(-1234567 * unit), 7, around_[1]))
            return false;
        if (maxFraction_ && !minFraction_) {
            // The decimal sign: between the digits of 1.5.
            const std::u16string s = text(1.5 * unit);
            const std::size_t one = s.find(char16_t(zero_ + 1)), five = s.find(char16_t(zero_ + 5), one == s.npos ? 0 : one);
            if (one == s.npos || five == s.npos)
                return false;
            point_ = s.substr(one + 1, five - one - 1);
        }
        // The shortest number that has a group: 1,234 or (as in Spanish) 12,345.
        Around some;
        least_ = 99;
        for (const auto [x, n] : {std::pair(1234567.0, 7), std::pair(12345.0, 5), std::pair(1234.0, 4)}) {
            if (!shape(text(x * unit), n, some))
                return false;
            if (!some.groups.empty())
                least_ = n;
        }
        for (const double x : {0.0, -0.0, 1.0, -1.0, 0.5, 1.5, 2.5, 0.05, 1.005, -0.0004, 0.994, 9.995, 99.5, 999.0, 999.9995, 1000.0, -1234.5, 9999.99,
                               12345.678, 100000.0, 999999.5, 1e6, 23456789.0, 987654321.123, -1234567890.12, 1e14, 123456789012345.0, 1e-7, 0.1 + 0.2}) {
            char16_t out[kQuickText];
            const std::size_t n = write(x, out);
            if (n && std::u16string_view(out, n) != text(x))
                return false;
        }
        return true;
    }

    /// How many units it is, or 0 for a number that ICU has to write.
    std::size_t write(double x, char16_t* text) const
    {
        const double size = std::fabs(x);
        if (!(size < 1e15))
            return 0;
        // The shortest digits that name the number: 0.d1 d2 d3... * 10^point.
        char digits[40];
        int count = 0, point = 0;
        if (size != 0) {
            int power = 0;
            if (size != std::trunc(size) && size < 1e-6)
                return 0;
            const std::uint64_t whole = size == std::trunc(size) ? std::uint64_t(size) : decimal::shortest(size, &power);
            count = int(std::to_chars(digits, digits + 20, whole).ptr - digits);
            point = count + power;
        }
        if (count)
            point += scale_;
        const int kept = point + maxFraction_;
        if (kept < count) {
            const bool up = kept >= 0 && digits[kept] >= '5';
            count = std::max(kept, 0);
            if (up) {
                while (count > 0 && digits[count - 1] == '9')
                    --count;
                if (count > 0) {
                    ++digits[count - 1];
                } else {
                    digits[count++] = '1';
                    ++point;
                }
            }
        }
        while (count > 0 && digits[count - 1] == '0')
            --count;
        const auto digit = [&](int i) { return char16_t(zero_ + (i >= 0 && i < count ? digits[i] - '0' : 0)); };

        const Around& a = around_[std::signbit(x) ? 1 : 0];
        QuickOut out{text};
        out.put(a.before);
        const int whole = count == 0 ? 1 : std::max(point, 1), first = count == 0 ? 0 : point - whole;
        for (int i = 0; i < whole; ++i) {
            const int left = whole - i;  // digits from this one to the point
            if (i && whole >= least_ && (left == primary_ || (left > primary_ && (left - primary_) % secondary_ == 0)))
                out.put(a.groups);
            out.put(digit(first + i));
        }
        const int fraction = std::max(minFraction_, count == 0 ? 0 : count - point);
        if (fraction) {
            out.put(point_);
            for (int i = 0; i < fraction; ++i)
                out.put(count == 0 ? zero_ : digit(point + i));
        }
        out.put(a.after);
        return out.done();
    }

private:
    /// The text before and after the digits, and what is between two groups (nothing: no groups).
    struct Around
    {
        std::u16string before, after, groups;
    };

    /// Takes apart the text of the whole number 1234... of `n` digits.
    bool shape(const std::u16string& s, int n, Around& a)
    {
        // The digits 1 to n follow each other, with at most a few units between two of them.
        for (std::size_t at = 0; at < s.size(); ++at) {
            const char16_t zero = char16_t(s[at] - 1);
            if (s[at] == 0 || zero < u'0')
                continue;
            int places[8] = {}, groups = 0;
            std::size_t i = at + 1;
            std::u16string between;
            int k = 2;
            for (; k <= n; ++k) {
                const std::size_t next = s.find(char16_t(zero + k), i);
                if (next == s.npos || next - i > 4)
                    break;
                if (next != i) {
                    const std::u16string_view gap(s.data() + i, next - i);
                    if (!between.empty() && between != gap)
                        break;
                    between = gap;
                    places[groups++] = n - k + 1;  // digits from here to the point
                }
                i = next + 1;
            }
            if (k <= n)
                continue;
            zero_ = zero;
            if (n == 7) {
                primary_ = groups ? places[groups - 1] : 99;
                secondary_ = groups > 1 ? places[groups - 2] - primary_ : primary_;
            }
            if (minFraction_) {
                std::size_t end = i;
                while (end < s.size() && s[end] != zero && end - i < 4)
                    ++end;
                point_ = s.substr(i, end - i);
                i = end + std::size_t(minFraction_);
                if (i > s.size() || point_.empty())
                    return false;
            }
            a.before = s.substr(0, at);
            a.after = s.substr(i);
            a.groups = between;
            return true;
        }
        return false;
    }

    Around around_[2];  ///< of a number and of a negative one
    std::u16string point_;
    char16_t zero_ = u'0';
    int minFraction_ = 0, maxFraction_ = 0, scale_ = 0;
    int primary_ = 3, secondary_ = 3, least_ = 4;
};

/// Dates of the years 1 to 9999 of the Gregorian calendar by a pattern of numbers and names.
class QuickDate
{
public:
    QuickUse use;
    std::u16string pattern, zone;

    /// `names(type, index)`: a name out of ICU's table of the type. `offset`, `text`: as for `write` and ICU's text.
    template <class Names, class Offset, class Text>
    bool learn(Names&& names, Offset&& offset, Text&& text)
    {
        if (!compile(names))
            return false;
        // Every month and weekday, and hours on both sides of noon and midnight.
        for (int i = 0; i < 26; ++i) {
            const double time = 1704067200000.0 + i * 1261440061001.0 / 40 + i * 3723000.0;
            const std::u16string want = text(time);
            if (i == 0)
                digitsOf(want);
            char16_t out[kQuickText];
            const std::size_t n = write(time, offset, out);
            if (!n || std::u16string_view(out, n) != want)
                return false;
        }
        return true;
    }

    /// How many units it is, or 0. `offset(time)`: the zone's offset from UTC in milliseconds.
    template <class Offset>
    std::size_t write(double time, Offset&& offset, char16_t* text) const
    {
        // (From the second day of the year 1 to the day before the last of 9999: with the offset, still in these years.)
        if (!(time > -62135510400000.0 && time < 253402214400000.0))
            return 0;
        const std::int64_t local = std::int64_t(std::floor(time)) + offset(time);
        constexpr std::int64_t kDay = 86400000;
        const std::int64_t days = (local >= 0 ? local : local - kDay + 1) / kDay;
        const int rest = int(local - days * kDay);
        // The date of a day number (the era of 400 years starts on a first of March).
        const std::int64_t z = days + 719468, era = z / 146097;
        const unsigned day = unsigned(z - era * 146097), yearOfEra = (day - day / 1460 + day / 36524 - day / 146096) / 365;
        const unsigned dayOfYear = day - (365 * yearOfEra + yearOfEra / 4 - yearOfEra / 100), mp = (5 * dayOfYear + 2) / 153;
        const int date = int(dayOfYear - (153 * mp + 2) / 5 + 1), month = int(mp < 10 ? mp + 2 : mp - 10);  // (January is 0)
        const int year = int(std::int64_t(yearOfEra) + era * 400) + (month < 2);
        const int hour = rest / 3600000;

        QuickOut out{text};
        const auto number = [&](int v, int width) {
            char16_t d[12];
            int n = 0;
            for (; v || n < width || n == 0; v /= 10)
                d[n++] = char16_t(zero_ + v % 10);
            while (n)
                out.put(d[--n]);
        };
        for (const Item& item : items_) {
            switch (item.field) {
            case 0: out.put(item.text); break;
            case u'y': item.width == 2 ? number(year % 100, 2) : number(year, item.width); break;
            case u'M': item.width > 2 ? out.put(names_[item.width - 3][month]) : number(month + 1, item.width); break;
            case u'd': number(date, item.width); break;
            case u'E': out.put(names_[item.width - 3][12 + (days % 7 + 11) % 7]); break;
            case u'a': out.put(names_[0][19 + (hour >= 12)]); break;
            case u'H': number(hour, item.width); break;
            case u'k': number(hour ? hour : 24, item.width); break;
            case u'h': number(hour % 12 ? hour % 12 : 12, item.width); break;
            case u'K': number(hour % 12, item.width); break;
            case u'm': number(rest / 60000 % 60, item.width); break;
            case u's': number(rest / 1000 % 60, item.width); break;
            case u'S': number(rest % 1000 / (item.width == 1 ? 100 : item.width == 2 ? 10 : 1), item.width); break;
            }
        }
        return out.done();
    }

private:
    struct Item
    {
        char16_t field = 0;  ///< a letter of the pattern, or 0 for the text
        int width = 0;       ///< how many letters
        std::u16string text;
    };

    template <class Names>
    bool compile(Names&& names)
    {
        items_.clear();
        for (std::vector<std::u16string>& n : names_)
            n.assign(21, std::u16string());
        const auto literal = [&](char16_t c) {
            if (items_.empty() || items_.back().field)
                items_.emplace_back();
            // (The narrow and the thin space are shown as a plain one, as JavaScriptCore does.)
            items_.back().text += c == u'\u202f' || c == u'\u2009' ? u' ' : c;
        };
        for (std::size_t i = 0; i < pattern.size();) {
            const char16_t c = pattern[i];
            if (c == u'\'') {
                if (i + 1 < pattern.size() && pattern[i + 1] == u'\'') {
                    literal(c);
                    i += 2;
                    continue;
                }
                for (++i; i < pattern.size(); ++i) {
                    if (pattern[i] == u'\'') {
                        if (i + 1 == pattern.size() || pattern[i + 1] != u'\'')
                            break;
                        ++i;
                    }
                    literal(pattern[i]);
                }
                ++i;
                continue;
            }
            if (!((c >= u'a' && c <= u'z') || (c >= u'A' && c <= u'Z'))) {
                literal(c);
                ++i;
                continue;
            }
            int width = 0;
            for (; i < pattern.size() && pattern[i] == c; ++i)
                ++width;
            const char16_t field = c == u'L' ? u'M' : c;
            // ICU's tables: months 1, 2 short, 10 and 11 when they stand alone; weekdays 3, 4 short; 5 the halves of a day.
            const auto table = [&](int which, int type, int first, int count, int at) {
                for (int k = 0; k < count; ++k) {
                    const std::u16string name = names(type, first + k);
                    std::u16string& kept = names_[which][std::size_t(at + k)];
                    if (name.empty() || (!kept.empty() && kept != name))
                        return false;
                    kept = name;
                }
                return true;
            };
            bool good = false;
            switch (field) {
            case u'y': good = width == 1 || width == 2 || width == 4; break;
            case u'M':
                good = width <= 2 || (width == 3 && table(0, c == u'L' ? 11 : 2, 0, 12, 0)) || (width == 4 && table(1, c == u'L' ? 10 : 1, 0, 12, 0));
                break;
            case u'E':
                good = (width <= 3 && table(0, 4, 1, 7, 12)) || (width == 4 && table(1, 3, 1, 7, 12));
                width = std::max(width, 3);
                break;
            case u'a': good = width <= 3 && table(0, 5, 0, 2, 19); break;
            case u'd': case u'H': case u'k': case u'h': case u'K': case u'm': case u's': good = width <= 2; break;
            case u'S': good = width <= 3; break;
            }
            if (!good)
                return false;
            items_.push_back(Item{field, width, {}});
        }
        return true;
    }

    /// The digits of the numbering system are those in `s`.
    void digitsOf(const std::u16string& s)
    {
        zero_ = u'0';
        for (const char16_t c : s) {
            if (c >= u'0' && c <= u'9')
                return;
            for (const char16_t zero : {u'\u0660', u'\u06f0', u'\u0966', u'\u09e6', u'\u0a66', u'\u0ae6', u'\u0b66', u'\u0be6', u'\u0c66', u'\u0ce6',
                                        u'\u0d66', u'\u0e50', u'\u0ed0', u'\u0f20', u'\u1040', u'\u17e0', u'\uff10'})
                if (c >= zero && c <= zero + 9) {
                    zero_ = zero;
                    return;
                }
        }
    }

    std::vector<Item> items_;
    std::vector<std::u16string> names_[2];  ///< short and long: 12 months, 7 weekdays from Sunday, and the halves of a day
    char16_t zero_ = u'0';
};

}  // namespace internal
}  // namespace script
