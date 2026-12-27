// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Intl.RelativeTimeFormat's formatter. ICU formats the first number of each kind (unit, before or after now, plural
// category), and the text around the number is kept. The numbers that follow are put into that text here: a number of at
// most three decimals with the locale's digits and separators, its plural category from CLDR's rules. The words for
// "yesterday" and "now" are kept too. ICU still formats what this does not know: very large numbers, a locale whose
// numbers are of another form.

#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "../builtins_util.hpp"
#include "icu.hpp"
#include "script/internal/decimal.hpp"
#include "script/internal/vm/vm.hpp"

namespace script {
namespace internal {
namespace vm {
namespace bi {

namespace {

using namespace icu;

// ---------------------------------------------------------------- plural rules ---

enum Plural : std::uint8_t { kZero, kOne, kTwo, kFew, kMany, kOther, kPlurals };

/// A number as the rules see it: |n| cut to a whole number, and the digits after the point without zeros at the end.
struct Operands
{
    std::uint64_t whole = 0;
    std::uint32_t fraction = 0;
    int places = 0;
};

/// CLDR's plural rules of a locale ("i = 1 and v = 0", ...), read from ICU's bundle "plurals".
class PluralRules
{
public:
    /// False when the system's ICU does not have them, or has some that are not understood here.
    bool load(std::string locale)
    {
        const Api& u = api();
        if (!u.ures_openDirect || !u.ures_getByKey || !u.ures_getStringByKey || !u.ures_close)
            return false;
        UErrorCode st = U_ZERO_ERROR;
        UResourceBundle* data = u.ures_openDirect(nullptr, "plurals", &st);
        UResourceBundle* locales = u.ures_getByKey(data, "locales", nullptr, &st);
        UResourceBundle* all = u.ures_getByKey(data, "rules", nullptr, &st);
        UResourceBundle* rules = nullptr;
        bool known = !failed(st);
        locale.resize(std::min(locale.size(), locale.find('@')));
        while (known && !rules) {
            UErrorCode none = U_ZERO_ERROR;
            std::int32_t n = 0;
            const UChar* set = u.ures_getStringByKey(locales, locale.c_str(), &n, &none);
            if (!failed(none) && set)
                rules = u.ures_getByKey(all, std::string(set, set + n).c_str(), nullptr, &st);
            else if (const std::size_t cut = locale.rfind('_'); cut != std::string::npos)
                locale.resize(cut);
            else
                break;
            known = !failed(st);
        }
        static constexpr const char* kNames[] = {"zero", "one", "two", "few", "many"};
        for (int k = 0; known && rules && k < kOther; ++k) {
            UErrorCode none = U_ZERO_ERROR;
            std::int32_t n = 0;
            const UChar* text = u.ures_getStringByKey(rules, kNames[k], &n, &none);
            if (!failed(none) && text)
                known = parse(Plural(k), std::u16string_view(reinterpret_cast<const char16_t*>(text), std::size_t(n)));
        }
        for (UResourceBundle* r : {rules, all, locales, data})
            if (r)
                u.ures_close(r);
        return known;
    }

    Plural select(const Operands& x) const noexcept
    {
        for (const Rule& rule : rules_) {
            bool holds = false;
            for (const Test& t : rule.tests) {
                if (t.starts) {
                    if (holds)
                        break;
                    holds = true;
                }
                holds = holds && t.holds(x);
            }
            if (holds)
                return rule.category;
        }
        return kOther;
    }

private:
    /// "n % 100 != 11..14,71": one of the terms that `and` joins.
    struct Test
    {
        char operand = 'n';
        bool negated = false;
        bool starts = false;  ///< the first one of its `and`s, so of a term of the `or`s
        std::uint32_t modulus = 0;
        std::vector<std::pair<std::uint64_t, std::uint64_t>> ranges;

        bool holds(const Operands& x) const noexcept
        {
            std::uint64_t v = 0;
            switch (operand) {
                case 'n':
                    if (x.places)
                        return negated;  // (no number with decimals is in a range)
                    v = x.whole;
                    break;
                case 'i': v = x.whole; break;
                case 'v':
                case 'w': v = std::uint64_t(x.places); break;
                case 'f':
                case 't': v = x.fraction; break;
                default: break;  // c, e: the exponent of a compact number
            }
            if (modulus)
                v %= modulus;
            bool in = false;
            for (const auto& [from, to] : ranges)
                in = in || (v >= from && v <= to);
            return in != negated;
        }
    };
    struct Rule
    {
        Plural category;
        std::vector<Test> tests;
    };

    bool parse(Plural category, std::u16string_view text)
    {
        std::size_t p = 0;
        const auto blanks = [&] {
            while (p < text.size() && text[p] == u' ')
                ++p;
        };
        const auto take = [&](std::u16string_view word) {
            blanks();
            if (text.substr(p, word.size()) != word)
                return false;
            p += word.size();
            return true;
        };
        const auto number = [&](std::uint64_t* out) {
            blanks();
            const std::size_t from = p;
            for (*out = 0; p < text.size() && text[p] >= u'0' && text[p] <= u'9' && p - from < 9; ++p)
                *out = *out * 10 + (text[p] - u'0');
            return p > from;
        };
        Rule rule{category, {}};
        bool starts = true;
        for (;;) {
            blanks();
            if (p == text.size() || text[p] == u'@')  // (examples follow)
                break;
            if (!starts || !rule.tests.empty()) {
                if (take(u"and"))
                    starts = false;
                else if (take(u"or"))
                    starts = true;
                else
                    return false;
            }
            blanks();
            Test t;
            t.starts = starts;
            if (p == text.size() || std::u16string_view(u"nivwftce").find(text[p]) == std::u16string_view::npos)
                return false;
            t.operand = char(text[p++]);
            if (take(u"%")) {
                std::uint64_t m;
                if (!number(&m) || !m)
                    return false;
                t.modulus = std::uint32_t(m);
            }
            if (take(u"!="))
                t.negated = true;
            else if (!take(u"="))
                return false;
            do {
                std::uint64_t from, to;
                if (!number(&from))
                    return false;
                to = from;
                if (take(u"..") && !number(&to))
                    return false;
                t.ranges.emplace_back(from, to);
            } while (take(u","));
            rule.tests.push_back(std::move(t));
            starts = false;
        }
        if (!rule.tests.empty())
            rules_.push_back(std::move(rule));
        return true;
    }

    std::vector<Rule> rules_;
};

// ------------------------------------------------------------------- the parts ---

enum Part : std::uint8_t { kLiteral, kInteger, kFraction, kDecimal, kGroup, kPlus, kMinus, kParts };
constexpr const char* kPartNames[] = {"literal", "integer", "fraction", "decimal", "group", "plusSign", "minusSign"};
struct Span
{
    Part part;
    std::uint32_t begin, end;
};

/// Text being made, and its spans when they are asked for.
struct Text
{
    char16_t units[160];
    std::uint32_t size = 0;
    Span spans[48];
    std::uint32_t count = 0;

    std::u16string_view view() const noexcept { return {units, size}; }
    void put(std::u16string_view s)
    {
        std::memcpy(units + size, s.data(), s.size() * sizeof(char16_t));
        size += std::uint32_t(s.size());
    }
    void put(Part part, std::u16string_view s)
    {
        if (s.empty())
            return;
        spans[count++] = Span{part, size, size + std::uint32_t(s.size())};
        put(s);
    }
};

constexpr const char* kUnits[] = {"year", "quarter", "month", "week", "day", "hour", "minute", "second"};  // (as ICU numbers them)
constexpr int kUnitCount = 8;

/// The number of the unit named by `name`, singular or plural. -1 for another text.
int unitOf(StringView name) noexcept
{
    if (!name.empty() && name.back() == u's')
        name.remove_suffix(1);
    for (int k = 0; k < kUnitCount; ++k) {
        const std::string_view unit = kUnits[k];
        if (unit.size() == name.size() && std::equal(unit.begin(), unit.end(), name.begin(), [](char a, char16_t b) { return char16_t(a) == b; }))
            return k;
    }
    return -1;
}

/// How a locale writes numbers, which is the same in each style.
struct Numbers
{
    PluralRules rules;
    char16_t digits[10] = {};
    std::u16string group, point;
    int primary = 0, secondary = 0;  ///< the digits of the last group and of the others; no groups when zero
    int minimum = 1;                 ///< the digits there are before the first separator at least
};

// ---------------------------------------------------------------- the formatter ---

class RelativeFormat : public NativeState
{
public:
    /// Null with ICU's error in `*st`. `id` is ICU's id of the locale.
    static std::unique_ptr<RelativeFormat> open(VM& vm, const std::string& id, int style, UErrorCode* st)
    {
        const Api& u = api();
        auto f = std::make_unique<RelativeFormat>();
        UNumberFormat* number = u.unum_open(UNUM_DECIMAL, nullptr, 0, id.c_str(), nullptr, st);
        // The locale's minimum grouping digits, as in NumberFormat ("1000" in Spanish).
        if (number)
            u.unum_setAttribute(number, UNUM_MINIMUM_GROUPING_DIGITS, UNUM_MINIMUM_GROUPING_DIGITS_AUTO);
        f->formatter_ = u.ureldatefmt_open(id.c_str(), number, style, UDISPCTX_CAPITALIZATION_FOR_STANDALONE, st);
        f->result_ = u.ureldatefmt_openResult(st);
        f->position_ = u.ucfpos_open(st);
        if (failed(*st))
            return nullptr;
        f->short_ = f->knowNumbers(id, number);
        f->makeObjects(vm);
        return f;
    }
    ~RelativeFormat() override
    {
        const Api& u = api();
        if (position_)
            u.ucfpos_close(position_);
        if (result_)
            u.ureldatefmt_closeResult(result_);
        if (formatter_)
            u.ureldatefmt_close(formatter_);
        clear();
    }
    void values(Vec<JSValue>& out) const override
    {
        for (const JSValue v : objects_)
            out.push_back(v);
        for (const auto& unit : frames_)
            for (const auto& side : unit)
                for (const Frame& f : side)
                    out.insert(out.end(), {f.texts[0], f.texts[1]});
    }
    void clear(VM&) noexcept override { clear(); }

    /// The text, or with `parts` the array of its parts. Owned.
    JSValue format(VM& vm, double value, int unit, bool always, bool parts)
    {
        // A text with no number in it.
        const auto literal = [&](Frame& frame) {
            const Span all{kLiteral, 0, std::uint32_t(frame.before.size())};
            return parts ? list(vm, frame.before, &all, 1, unit, &frame) : around(vm, frame, 0);
        };
        const bool past = std::signbit(value);
        bool here = short_ && std::fabs(value) < 1e15;
        // "yesterday": at a whole number of units, at most two, when rounded to the hundredth as ICU does.
        if (here && !always && std::fabs(value) < 2.1 && int(std::fabs(value) * 100 + 0.5) % 100 == 0) {
            Frame& word = frames_[unit][past][kPlurals + int(std::fabs(value) + 0.5)];
            here = word.known || learnWord(word, value, unit);
            if (here && !word.number)
                return literal(word);
        }
        if (here) {
            Operands x;
            Text text;
            char digits[24];
            const int whole = decimalOf(std::fabs(value), digits, &x);
            Frame& frame = frames_[unit][past][n_.rules.select(x)];
            if (frame.known || learn(frame, value, unit)) {
                if (!frame.number)
                    return literal(frame);
                write(text, frame, digits, whole, x.places);
                // (Hardly ever a text that was made before: not looked for in the table of names.)
                return parts ? list(vm, StringView(text.units, text.size), text.spans, text.count, unit, &frame)
                             : JSValue::cell(vm.ctx.newString(StringView(text.units, text.size)));
            }
        }
        std::u16string_view text;
        std::vector<Span> spans;
        UErrorCode st = U_ZERO_ERROR;
        if (!ask(value, unit, always, &text, parts ? &spans : nullptr, &st))
            return vm.throwError(ErrorCode::RangeError, "ureldatefmt_format failed (ICU error " + std::to_string(st) + ")");
        return parts ? list(vm, text, spans.data(), spans.size(), unit, nullptr) : makeString(vm, text);
    }

private:
    /// The text around the number for one unit, side of now and plural category.
    struct Frame
    {
        bool known = false;
        bool number = false;  ///< there is a number between `before` and `after`; else `before` is all
        std::u16string before, after;
        JSValue texts[2] = {JSValue::undefined(), JSValue::undefined()};  ///< those two as strings, once a list of parts had them
    };

    /// `frame.before`, or with `k` 1 `frame.after`. Owned.
    static JSValue around(VM& vm, Frame& frame, int k)
    {
        JSValue& text = frame.texts[k];
        if (text.isUndefined())
            text = makeString(vm, StringView(k ? frame.after : frame.before));
        retain(text);
        return text;
    }

    void clear() noexcept
    {
        for (auto& unit : frames_)
            for (auto& side : unit)
                for (Frame& f : side)
                    for (JSValue& v : f.texts) {
                        release(v);
                        v = JSValue::undefined();
                    }
        for (JSValue& v : objects_) {
            release(v);
            v = JSValue::undefined();
        }
    }

    /// ICU's text for `value`, in its result object, and its spans.
    bool ask(double value, int unit, bool always, std::u16string_view* text, std::vector<Span>* spans, UErrorCode* st)
    {
        const Api& u = api();
        (always ? u.ureldatefmt_formatNumericToResult : u.ureldatefmt_formatToResult)(formatter_, value, unit, result_, st);
        const UFormattedValue* formatted = u.ureldatefmt_resultAsValue(result_, st);
        std::int32_t size = 0;
        const UChar* units = failed(*st) ? nullptr : u.ufmtval_getString(formatted, &size, st);
        if (failed(*st))
            return false;
        *text = std::u16string_view(reinterpret_cast<const char16_t*>(units), std::size_t(size));
        if (!spans)
            return true;
        static constexpr Part kFields[] = {kInteger, kFraction, kDecimal, kLiteral, kLiteral, kLiteral, kGroup};
        std::vector<Span> fields;
        u.ucfpos_close(position_);
        position_ = u.ucfpos_open(st);
        while (!failed(*st) && u.ufmtval_nextPosition(formatted, position_, st) && !failed(*st)) {
            if (u.ucfpos_getCategory(position_, st) != UFIELD_CATEGORY_NUMBER)
                continue;
            const std::int32_t field = u.ucfpos_getField(position_, st);
            std::int32_t begin = 0, end = 0;
            u.ucfpos_getIndexes(position_, &begin, &end, st);
            Part part = field >= 0 && field < 7 ? kFields[field] : kLiteral;
            if (field == 10)
                part = (*text)[std::size_t(begin)] == u'+' ? kPlus : kMinus;
            fields.push_back(Span{part, std::uint32_t(begin), std::uint32_t(end)});
        }
        // A field in another one (a separator in an integer) is what counts.
        std::stable_sort(fields.begin(), fields.end(), [](const Span& a, const Span& b) { return a.begin != b.begin ? a.begin < b.begin : a.end > b.end; });
        std::vector<Part> parts(text->size(), kLiteral);
        for (const Span& f : fields)
            std::fill(parts.begin() + f.begin, parts.begin() + f.end, f.part);
        for (std::size_t k = 0; k < parts.size(); ++k)
            if (spans->empty() || spans->back().part != parts[k])
                spans->push_back(Span{parts[k], std::uint32_t(k), std::uint32_t(k + 1)});
            else
                ++spans->back().end;
        return !failed(*st);
    }

    /// |value|, at most 10^15, rounded to three decimals (a half to the even digit): its digits, of which the first ones,
    /// as many as this returns, are before the point.
    static int decimalOf(double value, char* digits, Operands* x)
    {
        std::uint64_t n;
        int exponent = 0;
        if (value == std::floor(value)) {
            n = std::uint64_t(value);
        } else if (value < 1e-9) {
            n = 0;
        } else {
            n = decimal::shortest(value, &exponent);  // (of a value in this range it is never zero)
            std::uint64_t unit = 1;
            for (; exponent < -3 && unit < 1000000000000000000u; ++exponent)
                unit *= 10;
            if (exponent < -3) {
                n = 0;
            } else if (unit > 1) {
                const std::uint64_t cut = n / unit, rest = n % unit;
                n = cut + (rest > unit / 2 || (rest == unit / 2 && (cut & 1)));
            }
            if (!n)
                exponent = 0;
            for (; exponent < 0 && n % 10 == 0; ++exponent)
                n /= 10;
            for (; exponent > 0; --exponent)
                n *= 10;
        }
        static constexpr std::uint32_t kTens[] = {1, 10, 100, 1000};
        x->places = -exponent;
        x->whole = n / kTens[x->places];
        x->fraction = std::uint32_t(n % kTens[x->places]);
        const int whole = decimal::length(x->whole);
        std::uint64_t left = x->whole;
        for (int k = whole; k-- > 0; left /= 10)
            digits[k] = char(left % 10);
        std::uint32_t rest = x->fraction;
        for (int k = whole + x->places; k-- > whole; rest /= 10)
            digits[k] = char(rest % 10);
        return whole;
    }

    void write(Text& text, const Frame& frame, const char* digits, int whole, int places) const
    {
        text.put(kLiteral, frame.before);
        const auto run = [&](Part part, int from, int to) {
            char16_t units[24];
            for (int k = from; k < to; ++k)
                units[k - from] = n_.digits[int(digits[k])];
            text.put(part, std::u16string_view(units, std::size_t(to - from)));
        };
        const bool grouped = n_.primary && whole >= n_.primary + n_.minimum;
        for (int from = 0; from < whole;) {
            const int left = whole - from;
            const int size = !grouped ? left : left <= n_.primary ? left : left == n_.primary ? n_.primary : (left - n_.primary - 1) % n_.secondary + 1;
            run(kInteger, from, from + size);
            from += size;
            if (from < whole)
                text.put(kGroup, n_.group);
        }
        if (places) {
            text.put(kDecimal, n_.point);
            run(kFraction, whole, whole + places);
        }
        text.put(kLiteral, frame.after);
    }

    /// |value| as it is written here, with nothing around it.
    Text numberOf(double value) const
    {
        Operands x;
        Text text;
        char digits[24];
        const int whole = decimalOf(std::fabs(value), digits, &x);
        write(text, Frame(), digits, whole, x.places);
        return text;
    }

    /// The numbers of ICU's locale `id`, learned by the first formatter of it in the process. False when they are not for here.
    bool knowNumbers(const std::string& id, const UNumberFormat* number)
    {
        static std::mutex mutex;
        static std::unordered_map<std::string, std::unique_ptr<const Numbers>>& known = *new std::unordered_map<std::string, std::unique_ptr<const Numbers>>;
        {
            const std::lock_guard<std::mutex> lock(mutex);
            if (const auto it = known.find(id); it != known.end()) {
                if (it->second)
                    n_ = *it->second;
                return it->second != nullptr;
            }
        }
        const bool good = n_.rules.load(id) && learnNumbers(number) && agrees();
        const std::lock_guard<std::mutex> lock(mutex);
        if (known.size() >= 100)
            known.clear();
        known[id] = good ? std::make_unique<const Numbers>(n_) : nullptr;
        return good;
    }

    /// The locale's digits, separators and sizes of groups. False when they are of a form that is not for here.
    bool learnNumbers(const UNumberFormat* number)
    {
        const Api& u = api();
        UErrorCode st = U_ZERO_ERROR;
        const auto symbol = [&](int which) {
            char16_t units[8];
            const std::int32_t n = u.unum_getSymbol(number, which, reinterpret_cast<UChar*>(units), 8, &st);
            return failed(st) || n > 2 ? std::u16string() : std::u16string(units, std::size_t(n));
        };
        for (int k = 0; k < 10; ++k) {
            const std::u16string digit = symbol(k ? UNUM_ONE_DIGIT_SYMBOL + k - 1 : UNUM_ZERO_DIGIT_SYMBOL);
            if (digit.size() != 1)
                return false;
            n_.digits[k] = digit[0];
        }
        n_.point = symbol(UNUM_DECIMAL_SEPARATOR_SYMBOL);
        n_.group = symbol(UNUM_GROUPING_SEPARATOR_SYMBOL);
        if (n_.point.empty() || n_.group.empty())
            return false;
        if (!u.unum_getAttribute(number, UNUM_GROUPING_USED) || u.unum_getAttribute(number, UNUM_GROUPING_SIZE) <= 0)
            return true;
        n_.primary = u.unum_getAttribute(number, UNUM_GROUPING_SIZE);
        n_.secondary = u.unum_getAttribute(number, UNUM_SECONDARY_GROUPING_SIZE);
        if (n_.secondary <= 0)
            n_.secondary = n_.primary;
        if (n_.primary != 3)
            return false;
        // How many digits there are before the first separator at least.
        for (double v = 1234; n_.minimum < 4; v *= 10, ++n_.minimum) {
            std::u16string_view text;
            if (!ask(v, 4, true, &text, nullptr, &st))
                return false;
            if (text.find(numberOf(v).view()) != text.npos)
                break;
        }
        return true;
    }

    /// Keep the text around the number of `value`. False when the text written here is not ICU's.
    bool learn(Frame& frame, double value, int unit)
    {
        std::u16string_view text;
        UErrorCode st = U_ZERO_ERROR;
        if (!ask(value, unit, true, &text, nullptr, &st))
            return false;
        // The number stands in the text as it is written here, once. Or there is none ("in two days", in Arabic): no digit.
        const Text mine = numberOf(value);
        std::size_t from = text.find(mine.view()), size = mine.size;
        if (from == text.npos) {
            if (text.find_first_of(std::u16string_view(n_.digits, 10)) != text.npos)
                return false;
            from = text.size();
            size = 0;
        } else if (text.find(mine.view(), from + 1) != text.npos) {
            return false;
        }
        if (text.size() - size > 100)
            return false;
        frame.number = size != 0;
        frame.before = text.substr(0, from);
        frame.after = text.substr(from + size);
        frame.known = true;
        return true;
    }

    /// Keep ICU's word for the whole number of units that `value` is near; with `frame.number` there is none. A word is the same
    /// for all numbers of a hundredth, and a text with a number is not.
    bool learnWord(Frame& frame, double value, int unit)
    {
        const double whole = std::floor(std::fabs(value) + 0.5);
        std::u16string_view text;
        UErrorCode st = U_ZERO_ERROR;
        if (!ask(std::copysign(whole + 0.003, value), unit, false, &text, nullptr, &st))
            return false;
        frame.before = text;
        if (!ask(std::copysign(whole + 0.004, value), unit, false, &text, nullptr, &st))
            return false;
        frame.number = text != frame.before;
        frame.known = true;
        return true;
    }

    /// Whether what is written here is what ICU writes, for numbers of each plural category and form.
    bool agrees()
    {
        for (const double v : {0.0, 1.0, 2.0, 3.0, 5.0, 11.0, 12.0, 21.0, 22.0, 100.0, 101.0, 1000.0, 1234.0, 123456.0, 1e6, 12345678.0, 1234567890.5,
                               0.1, 1.5, 2.25, 21.1, 3.0005, 3.0015, 10.9996, 1234.0625, 999.99951}) {
            std::u16string_view text;
            UErrorCode st = U_ZERO_ERROR;
            Operands x;
            char digits[24];
            const int whole = decimalOf(v, digits, &x);
            Frame& frame = frames_[4][0][n_.rules.select(x)];
            if ((!frame.known && !learn(frame, v, 4)) || !ask(v, 4, true, &text, nullptr, &st))
                return false;
            Text mine;
            if (frame.number)
                write(mine, frame, digits, whole, x.places);
            if (text != (frame.number ? mine.view() : std::u16string_view(frame.before)))
                return false;
        }
        return true;
    }

    // Two objects made once, `{type, value}` and `{type, value, unit}`, for their shapes; the names of the types and the units.
    enum : int { kBare = 0, kWithUnit = 1, kFirstPart = 2, kFirstUnit = kFirstPart + kParts, kObjects = kFirstUnit + kUnitCount };
    static constexpr std::uint8_t kSlots = 3;

    void makeObjects(VM& vm)
    {
        const auto text = [&](const char* s) {
            const Key k = vm.internKey(std::string_view(s));
            return JSValue::cell(k);  // (with the count)
        };
        for (int k = 0; k < kParts; ++k)
            objects_[kFirstPart + k] = text(kPartNames[k]);
        for (int k = 0; k < kUnitCount; ++k)
            objects_[kFirstUnit + k] = text(kUnits[k]);
        for (const int k : {kBare, kWithUnit}) {
            JSObject* o = vm.newObject(vm.protos.object, kSlots);
            for (const char* name : {"type", "value", "unit"}) {
                if (k == kBare && *name == 'u')
                    break;
                value(vm, o, name, JSValue::undefined(), attr::kDefault);
            }
            objects_[k] = toJSValue(o);
        }
    }

    /// `frame`: the one that `text` was written into, or null.
    JSValue list(VM& vm, StringView text, const Span* spans, std::size_t count, int unit, Frame* frame)
    {
        JSArray* out = vm.newArray(vm.protos.array, 0, std::uint32_t(count));
        Handle keep = Handle::adopt(toJSValue(out));
        for (std::size_t k = 0; k < count; ++k) {
            const Span& s = spans[k];
            const bool bare = s.part == kLiteral;
            const JSValue piece = bare && frame ? around(vm, *frame, s.begin != 0) : makeString(vm, text.substr(s.begin, s.end - s.begin));
            auto* o = static_cast<JSObject*>(vm.allocCell(JSObject::bytesFor(kSlots), Kind::Object, ObjClass::Plain, kSlots));
            o->h.shape = asObject(objects_[bare ? kBare : kWithUnit])->h.shape;
            o->slots = nullptr;
            JSValue* slots = o->inl();
            slots[0] = objects_[kFirstPart + s.part];
            slots[1] = piece;
            slots[2] = bare ? JSValue::undefined() : objects_[kFirstUnit + unit];
            retain(slots[0]);
            retain(slots[2]);
            out->append(vm, toJSValue(o));
        }
        return keep.take();
    }

    URelativeDateTimeFormatter* formatter_ = nullptr;
    UFormattedRelativeDateTime* result_ = nullptr;
    UConstrainedFieldPosition* position_ = nullptr;
    bool short_ = false;  ///< numbers are written here
    Numbers n_;
    Frame frames_[kUnitCount][2][kPlurals + 3];  ///< by plural category, and the words for 0, 1 and 2
    JSValue objects_[kObjects] = {};
};

/// rtf(tag, style) -> the formatter (style: "long", "short" or "narrow")
NATIVE(rtfOpen)
{
    UNUSED();
    const auto ascii = [&](std::uint32_t i) {
        std::string out;
        for (const char16_t c : asString(args[i])->text())
            out += char(c);
        return out;
    };
    const std::string tag = ascii(0), style = ascii(1);
    char id[160] = {};
    std::int32_t parsed = 0;
    UErrorCode st = U_ZERO_ERROR;
    api().uloc_forLanguageTag(tag.c_str(), id, std::int32_t(sizeof id - 1), &parsed, &st);
    const VM::NoCollect noCollect(vm.ctx);  // (the formatter's values are in nothing the collector sees until an object has it)
    auto f = failed(st) ? nullptr : RelativeFormat::open(vm, id, style == "short" ? 1 : style == "narrow" ? 2 : 0, &st);
    if (!f)
        return vm.throwError(ErrorCode::RangeError, "ureldatefmt_open failed (ICU error " + std::to_string(st) + ")");
    JSObject* o = newPlain(vm, nullptr);
    o->rareOf(vm).ext = f.release();
    return toJSValue(o);
}

/// rtfFormat(formatter, value, unit, always numeric, parts) -> the text or the parts; undefined when `value` is not a finite
/// number or `unit` is not the name of a unit.
NATIVE(rtfFormat)
{
    UNUSED();
    const JSValue value = args[1];
    if (!value.isNumber() || !std::isfinite(value.asNumber()) || !isString(args[2]))
        return JSValue::undefined();
    const int unit = unitOf(asString(args[2])->text());
    if (unit < 0)
        return JSValue::undefined();
    auto* f = static_cast<RelativeFormat*>(asObject(args[0])->rare()->ext);
    return f->format(vm, value.asNumber(), unit, args[3].asBool(), args[4].asBool());
}

}  // namespace

void installRelativeNatives(VM& vm, JSObject* natives)
{
    method(vm, natives, "rtf", rtfOpen, 2);
    method(vm, natives, "rtfFormat", rtfFormat, 5);
}

}  // namespace bi
}  // namespace vm
}  // namespace internal
}  // namespace script
