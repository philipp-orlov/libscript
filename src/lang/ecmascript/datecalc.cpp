// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The calendar arithmetic and the date parser of ECMAScript's section 21.4, over time values: what the vm core's
// Date is built on.
#include "script/internal/ecmascript/datecalc.hpp"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <limits>
#include <mutex>
#include <string>

#include "script/config.hpp"
#include "script/internal/ecmascript/numconv.hpp"
#include "script/zone.hpp"

namespace script {

namespace {
/// A zone the host gave, kept for good: a date on another thread may still read the one before. The records are one
/// list, newest first, so that none is lost to a leak check, and a zone given again is the record it already has: what
/// a host that sets zones over and over (as the system's changes) holds is one record for each zone it has ever named.
struct ZoneRecord
{
    LocalZone zone;
    const ZoneRecord* older;
};
ZoneRecord* g_zoneRecords = nullptr;  // (only under `g_zoneWriters`)
std::mutex g_zoneWriters;
/// The host's zone, or null for the C library's.
std::atomic<const LocalZone*> g_zone{nullptr};
/// Counts what makes an offset kept by a thread stale (`localZoneChanged`).
std::atomic<std::uint32_t> g_zoneEpoch{1};
}  // namespace

void localZoneChanged() noexcept { g_zoneEpoch.fetch_add(1, std::memory_order_relaxed); }

void setLocalZone(const LocalZone& zone)
{
    std::lock_guard<std::mutex> lock(g_zoneWriters);
    localZoneChanged();
    if (!zone.offset && !zone.name) {
        g_zone.store(nullptr, std::memory_order_release);
        return;
    }
    for (const ZoneRecord* r = g_zoneRecords; r; r = r->older)
        if (r->zone.offset == zone.offset && r->zone.name == zone.name && r->zone.data == zone.data) {
            g_zone.store(&r->zone, std::memory_order_release);
            return;
        }
    g_zoneRecords = new ZoneRecord{zone, g_zoneRecords};
    g_zone.store(&g_zoneRecords->zone, std::memory_order_release);
}

#if !(SCRIPT_VM && SCRIPT_INTL)
// (With Intl these are of src/vm/intl/natives.cpp.)
std::string icuZoneName(double utc, const void*)
{
#if defined(_WIN32)
    (void)utc;
    return std::string();
#else
    const std::time_t seconds = std::time_t(std::floor(utc / 1000));
    std::tm local{};
    return localtime_r(&seconds, &local) && local.tm_zone ? std::string(local.tm_zone) : std::string();
#endif
}

bool icuLoaded() { return false; }
#endif

namespace internal {
namespace ecmascript {
namespace datecalc {

namespace {

const char* const kWeekDays[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
const char* const kMonths[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};

}  // namespace


const std::atomic<std::uint32_t>& zoneEpoch() noexcept { return g_zoneEpoch; }

double positiveMod(double a, double b)
{
    // (Whole numbers an int64 holds, as time values are: `fmod` takes ten times as long.)
    if (std::fabs(a) < 9e15 && std::fabs(b) < 9e15) {
        const auto n = std::int64_t(a), m = std::int64_t(b);
        if (double(n) == a && double(m) == b && m > 0) {
            const std::int64_t left = n % m;
            return double(left < 0 ? left + m : left);
        }
    }
    const double r = std::fmod(a, b);
    return r < 0 ? r + b : r + 0.0;  // never -0, which prints as "-0"
}

double integerOrInfinity(double v)
{
    if (std::isnan(v))
        return 0;
    return std::trunc(v) + 0.0;
}

double day(double t) { return std::floor(t / kMsPerDay); }
double timeWithinDay(double t)
{
    constexpr std::int64_t kDay = 86400000;
    if (const auto v = std::fabs(t) < 9e15 ? std::int64_t(t) : 0; double(v) == t) {
        const std::int64_t left = v % kDay;
        return double(left < 0 ? left + kDay : left);
    }
    return positiveMod(t, kMsPerDay);
}

/// Days from 1970-01-01 to the first day of `month` (0-based) of `year`, proleptic Gregorian: Howard Hinnant's
/// days_from_civil. (`year` and `month` are whole numbers, and no year is past the 400,000 of `makeDay`.)
double daysFromCivil(double year, double month, double dayOfMonth)
{
    const std::int64_t y = std::int64_t(year) - (month <= 1);
    const std::int64_t era = (y >= 0 ? y : y - 399) / 400;
    const std::int64_t yoe = y - era * 400;
    const int m = int(month) + 1;  // 1..12
    const std::int64_t doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5;
    return double(era * 146097 + yoe * 365 + yoe / 4 - yoe / 100 + doy - 719468) + (dayOfMonth - 1);
}

/// The days in `month` (0-based) of `year`.
double daysInMonth(double year, double month)
{
    year = std::fmod(year, 400);  // (they are the same every 400 years, and a text can say any year)
    return daysFromCivil(month >= 11 ? year + 1 : year, month >= 11 ? 0 : month + 1, 1) - daysFromCivil(year, month, 1);
}

struct Civil
{
    double year, month, date;  // month 0-based, date 1-based
};

/// (In whole numbers: a time value has no more than 1e8 days, with what a zone adds.)
Civil civilFromDays(double days)
{
    const std::int64_t z = std::int64_t(days) + 719468;
    const std::int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const auto doe = unsigned(z - era * 146097);
    const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const unsigned mp = (5 * doy + 2) / 153;
    const unsigned m = mp < 10 ? mp + 3 : mp - 9;  // 1..12
    return {double(era * 400 + yoe + (m <= 2)), double(m - 1), double(doy - (153 * mp + 2) / 5 + 1)};
}

double yearFromTime(double t) { return civilFromDays(day(t)).year; }
double monthFromTime(double t) { return civilFromDays(day(t)).month; }
double dateFromTime(double t) { return civilFromDays(day(t)).date; }
double weekDay(double t) { return positiveMod(day(t) + 4, 7); }
double hourFromTime(double t) { return positiveMod(std::floor(t / kMsPerHour), 24); }
double minFromTime(double t) { return positiveMod(std::floor(t / kMsPerMinute), 60); }
double secFromTime(double t) { return positiveMod(std::floor(t / kMsPerSecond), 60); }
double msFromTime(double t) { return positiveMod(t, kMsPerSecond); }

double makeTime(double hour, double min, double sec, double ms)
{
    if (!std::isfinite(hour) || !std::isfinite(min) || !std::isfinite(sec) || !std::isfinite(ms))
        return kNaN;
    return integerOrInfinity(hour) * kMsPerHour + integerOrInfinity(min) * kMsPerMinute + integerOrInfinity(sec) * kMsPerSecond +
           integerOrInfinity(ms);
}

double makeDay(double year, double month, double date)
{
    if (!std::isfinite(year) || !std::isfinite(month) || !std::isfinite(date))
        return kNaN;
    const double dt = integerOrInfinity(date);
    if (std::fabs(year) < 1e15 && std::fabs(month) < 1e15) {
        const auto m = std::int64_t(month);
        const std::int64_t over = m / 12 - (m % 12 < 0), ym = std::int64_t(year) + over;
        return ym > 400000 || ym < -400000 ? kNaN : daysFromCivil(double(ym), double(m - over * 12), 1) + dt - 1;
    }
    const double y = integerOrInfinity(year);
    const double m = integerOrInfinity(month);
    const double ym = y + std::floor(m / 12);
    if (std::fabs(ym) > 400000)  // far past any time value TimeClip lets through
        return kNaN;
    const double mn = positiveMod(m, 12);
    return daysFromCivil(ym, mn, 1) + dt - 1;
}

double makeDate(double dayCount, double time)
{
    if (!std::isfinite(dayCount) || !std::isfinite(time))
        return kNaN;
    const double tv = dayCount * kMsPerDay + time;
    return std::isfinite(tv) ? tv : kNaN;
}

double timeClip(double time)
{
    if (!std::isfinite(time) || std::fabs(time) > 8.64e15)
        return kNaN;
    return integerOrInfinity(time);
}

namespace {

/// The C library's offset at the finite instant `utc`.
double systemOffsetAt(double utc)
{
    double probe = utc;
#if defined(_WIN32)
    // The C library knows no years far from now: the offset of the same day of a year near 1970 with the same calendar
    // stands in. (Elsewhere it knows every time value, those before the zones' standard times too.)
    const double year = yearFromTime(utc);
    if (year < 1900 || year > 9999) {
        const double near = year < 1900 ? 1972 + positiveMod(year, 28) : 2000 + positiveMod(year, 28);
        probe = makeDate(makeDay(near, monthFromTime(utc), dateFromTime(utc)), timeWithinDay(utc));
    }
#endif
    const std::time_t seconds = std::time_t(std::floor(probe / 1000));
    std::tm local{};
#if defined(_WIN32)
    if (localtime_s(&local, &seconds) != 0)
        return 0;
    long bias = 0;
    _get_timezone(&bias);
    return double(-bias + (local.tm_isdst > 0 ? 3600 : 0)) * 1000;
#else
    if (!localtime_r(&seconds, &local))
        return 0;
    return double(local.tm_gmtoff) * 1000;
#endif
}

/// No zone changes its offset twice within this time (V8 takes the same).
constexpr double kOneChange = 19 * kMsPerDay;

/// The offsets of the `kOneChange` of number `at`, in seconds, as a thread has found them.
struct OffsetSpan
{
    std::int32_t at = 0;
    std::int32_t first = 0, second = 0, change = 0;  ///< `first` to `change`, a time in the span, from there on `second`
    std::uint32_t epoch = 0;
    std::uint32_t uses = 0;  ///< left before the C library is asked again
};
constexpr std::int32_t kSpans = 512;  // (some twenty years)

const OffsetSpan& spanAt(std::int32_t at)
{
    thread_local OffsetSpan spans[kSpans];
    const std::uint32_t epoch = g_zoneEpoch.load(std::memory_order_relaxed);
    auto place = [&](std::int32_t k) -> OffsetSpan& { return spans[std::uint32_t(k) % kSpans]; };
    auto known = [&](std::int32_t k) { return place(k).at == k && place(k).epoch == epoch && place(k).uses != 0; };
    OffsetSpan& s = place(at);
    if (!known(at)) {
        auto offset = [&](std::int32_t second) { return std::int32_t(systemOffsetAt(double(at) * kOneChange + second * 1000.0) / 1000); };
        std::int32_t from = 0, to = std::int32_t(kOneChange / 1000);
        const std::int32_t first = known(at - 1) ? place(at - 1).second : offset(from), second = known(at + 1) ? place(at + 1).first : offset(to);
        if (first == second)
            to = 0;
        // Where it changes: at a whole hour, mostly.
        for (std::int32_t unit : {3600, 1})
            while (to - from > unit && !(unit == 1 && offset(to - 1) == first)) {
                const std::int32_t middle = from + (to - from) / unit / 2 * unit;
                (offset(middle) == first ? from : to) = middle;
            }
        s = {at, first, second, to, epoch, 500};
    }
    --s.uses;
    return s;
}

/// The time around the last one asked for in which the offset stays as it is.
struct Steady
{
    double from = 0, to = 0, offset = 0;
    std::uint32_t epoch = 0;
    std::uint32_t uses = 0;  ///< (as in `OffsetSpan`)

    bool holds(double first, double last) noexcept
    {
        if (!(first >= from && last < to) || !uses || epoch != g_zoneEpoch.load(std::memory_order_relaxed))
            return false;
        --uses;
        return true;
    }
};
thread_local Steady t_steady;

/// The steady time that has `utc`, by the C library's zone.
const Steady& steadyAt(double utc)
{
    if (t_steady.holds(utc, utc))
        return t_steady;
    const double at = std::floor(utc / kOneChange);
    const OffsetSpan& s = spanAt(std::int32_t(at));
    const double from = at * kOneChange, change = from + 1000.0 * s.change;
    const bool before = utc < change;
    return t_steady = {before ? from : change, before ? change : from + kOneChange, 1000.0 * (before ? s.first : s.second), s.epoch, s.uses};
}

}  // namespace

/// The host's offset from UTC at the instant `utc`, in milliseconds.
double offsetAt(double utc)
{
    if (!(std::fabs(utc) < 8.7e15))  // (nor of what no time value can be)
        return 0;
    if (const LocalZone* zone = g_zone.load(std::memory_order_acquire); zone && zone->offset)
        return zone->offset(utc, zone->data);
    return steadyAt(utc).offset;
}

double localTime(double t) { return t + offsetAt(t); }

/// UTC(t) for a local time `t`. A time that a change of the offset repeats is the first of the two, and one that it
/// skips is read with the offset before the change (ECMA-262, GetNamedTimeZoneEpochNanoseconds and UTC).
double utcOf(double local)
{
    if (!std::isfinite(local))
        return kNaN;
    if (!g_zone.load(std::memory_order_acquire) && std::fabs(local) < 8.6e15)
        if (const Steady& s = steadyAt(local); local - kMsPerDay >= s.from && local + kMsPerDay < s.to)
            return local - s.offset;
    const double before = offsetAt(local - kMsPerDay), after = offsetAt(local + kMsPerDay);
    if (before == after || offsetAt(local - before) == before || offsetAt(local - after) != after)
        return local - before;
    return local - after;
}

std::string zoneName(double utc)
{
    if (const LocalZone* zone = g_zone.load(std::memory_order_acquire))
        return zone->name && std::isfinite(utc) ? zone->name(utc, zone->data) : std::string();
#if defined(_WIN32)
    (void)utc;
    return std::string();
#else
    const std::time_t seconds = std::time_t(std::floor(utc / 1000));
    std::tm local{};
    if (!localtime_r(&seconds, &local) || !local.tm_zone)
        return std::string();
    return local.tm_zone;
#endif
}

double nowMillis()
{
    using namespace std::chrono;
    return double(duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count());
}

// ---- formatting ----
//
// A time value is split once, in integers (it is a whole number of milliseconds within +-8.64e15, which an int64 holds
// with room), and the text is written digit by digit into a buffer the caller owns: no printf, no allocation.

namespace {

struct Split
{
    std::int64_t year;
    int month, date, hour, minute, second, ms, weekDay;  // month 0-based, date 1-based, weekDay 0 = Sunday
};

std::int64_t floorDiv(std::int64_t a, std::int64_t b)
{
    const std::int64_t q = a / b;
    return (a % b != 0 && (a < 0) != (b < 0)) ? q - 1 : q;
}

Split split(double t)
{
    const std::int64_t v = std::int64_t(std::floor(t));
    const std::int64_t days = floorDiv(v, 86400000);
    const std::int64_t inDay = v - days * 86400000;
    Split f;
    f.hour = int(inDay / 3600000);
    f.minute = int(inDay / 60000 % 60);
    f.second = int(inDay / 1000 % 60);
    f.ms = int(inDay % 1000);
    f.weekDay = int(((days + 4) % 7 + 7) % 7);
    // (Mostly the day of the one before.)
    thread_local std::int64_t lastDay = INT64_MIN;
    thread_local Split last;
    if (days == lastDay) {
        f.year = last.year;
        f.month = last.month;
        f.date = last.date;
        return f;
    }
    // Howard Hinnant's civil_from_days, in integers.
    const std::int64_t z = days + 719468;
    const std::int64_t era = floorDiv(z, 146097);
    const std::int64_t doe = z - era * 146097;
    const std::int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const std::int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const std::int64_t mp = (5 * doy + 2) / 153;
    f.date = int(doy - (153 * mp + 2) / 5 + 1);
    const int m = int(mp < 10 ? mp + 3 : mp - 9);  // 1..12
    f.month = m - 1;
    f.year = yoe + era * 400 + (m <= 2 ? 1 : 0);
    last = f;
    lastDay = days;
    return f;
}

}  // namespace

void localParts(double t, std::int32_t* parts)
{
    const Split f = split(localTime(t));
    const std::int64_t all[8] = {f.year, f.month, f.date, f.weekDay, f.hour, f.minute, f.second, f.ms};
    std::copy(all, all + 8, parts);
}

double partOf(double t, bool local, unsigned part)
{
    // The parts of one date are mostly asked for one after the other: a time is split once for all of them.
    thread_local double last = kNaN;
    thread_local Split f;
    const double at = local ? localTime(t) : t;
    if (at != last && part > 2) {
        // The day of the week and the time in the day want no calendar.
        const std::int64_t v = std::int64_t(std::floor(at)), days = floorDiv(v, 86400000), inDay = v - days * 86400000;
        return double(part == 3 ? ((days + 4) % 7 + 7) % 7 : part == 4 ? inDay / 3600000 : part == 5 ? inDay / 60000 % 60 : part == 6 ? inDay / 1000 % 60 : inDay % 1000);
    }
    if (at != last) {
        f = split(at);
        last = at;
    }
    switch (part) {
        case 0: return double(f.year);
        case 1: return f.month;
        case 2: return f.date;
        case 3: return f.weekDay;
        case 4: return f.hour;
        case 5: return f.minute;
        case 6: return f.second;
        default: return f.ms;
    }
}

namespace {

inline char* put2(char* p, unsigned v)
{
    p[0] = char('0' + v / 10);
    p[1] = char('0' + v % 10);
    return p + 2;
}

inline char* put3(char* p, unsigned v)
{
    p[0] = char('0' + v / 100);
    return put2(p + 1, v % 100);
}

/// `v` in decimal, at least `width` digits.
char* putUint(char* p, std::uint64_t v, int width)
{
    char tmp[24];
    int n = 0;
    do {
        tmp[n++] = char('0' + v % 10);
        v /= 10;
    } while (v);
    while (n < width)
        tmp[n++] = '0';
    while (n)
        *p++ = tmp[--n];
    return p;
}

char* putText(char* p, const char* s)
{
    while (*s)
        *p++ = *s++;
    return p;
}

/// The year as toISOString writes it (`expanded`: six digits and a sign outside 0..9999) or as toString does.
char* putYear(char* p, std::int64_t year, bool expanded)
{
    if (expanded && (year < 0 || year > 9999)) {
        *p++ = year < 0 ? '-' : '+';
        return putUint(p, std::uint64_t(year < 0 ? -year : year), 6);
    }
    if (year < 0) {
        *p++ = '-';
        return putUint(p, std::uint64_t(-year), 4);
    }
    return putUint(p, std::uint64_t(year), 4);
}

/// `Tue Feb 01 2022`
char* putDate(char* p, const Split& f)
{
    p = putText(p, kWeekDays[f.weekDay]);
    *p++ = ' ';
    p = putText(p, kMonths[f.month]);
    *p++ = ' ';
    p = put2(p, unsigned(f.date));
    *p++ = ' ';
    return putYear(p, f.year, false);
}

/// `12:00:00 GMT`
char* putTime(char* p, const Split& f)
{
    p = put2(p, unsigned(f.hour));
    *p++ = ':';
    p = put2(p, unsigned(f.minute));
    *p++ = ':';
    p = put2(p, unsigned(f.second));
    return putText(p, " GMT");
}

/// `+0100`
char* putZone(char* p, double utc)
{
    const double offset = offsetAt(utc);
    const std::int64_t minutes = std::int64_t(std::fabs(offset) / kMsPerMinute);
    *p++ = offset >= 0 ? '+' : '-';
    p = putUint(p, std::uint64_t(minutes / 60), 2);
    return put2(p, unsigned(minutes % 60));
}

/// `2/1/2022`
char* putLocaleDate(char* p, const Split& f)
{
    p = putUint(p, unsigned(f.month + 1), 1);
    *p++ = '/';
    p = putUint(p, unsigned(f.date), 1);
    *p++ = '/';
    if (f.year < 0)
        *p++ = '-';
    return putUint(p, std::uint64_t(f.year < 0 ? -f.year : f.year), 1);
}

/// `12:00:00 AM`
char* putLocaleTime(char* p, const Split& f)
{
    const int h = f.hour;
    p = putUint(p, unsigned(h == 0 ? 12 : h > 12 ? h - 12 : h), 1);
    *p++ = ':';
    p = put2(p, unsigned(f.minute));
    *p++ = ':';
    p = put2(p, unsigned(f.second));
    return putText(p, h < 12 ? " AM" : " PM");
}

std::string zoneSuffix(double utc)
{
    const std::string name = zoneName(utc);
    return name.empty() ? name : " (" + name + ")";
}

}  // namespace

std::size_t formatDate(double tv, DateForm form, char* out)
{
    char* p = out;
    switch (form) {
    case DateForm::Iso: {
        const Split f = split(tv);
        p = putYear(p, f.year, true);
        *p++ = '-';
        p = put2(p, unsigned(f.month + 1));
        *p++ = '-';
        p = put2(p, unsigned(f.date));
        *p++ = 'T';
        p = put2(p, unsigned(f.hour));
        *p++ = ':';
        p = put2(p, unsigned(f.minute));
        *p++ = ':';
        p = put2(p, unsigned(f.second));
        *p++ = '.';
        p = put3(p, unsigned(f.ms));
        *p++ = 'Z';
        break;
    }
    case DateForm::Utc: {
        const Split f = split(tv);
        p = putText(p, kWeekDays[f.weekDay]);
        *p++ = ',';
        *p++ = ' ';
        p = put2(p, unsigned(f.date));
        *p++ = ' ';
        p = putText(p, kMonths[f.month]);
        *p++ = ' ';
        p = putYear(p, f.year, false);
        *p++ = ' ';
        p = putTime(p, f);
        break;
    }
    case DateForm::Text:
    case DateForm::Date:
    case DateForm::Time: {
        const Split f = split(localTime(tv));
        if (form != DateForm::Time)
            p = putDate(p, f);
        if (form == DateForm::Date)
            break;
        if (form == DateForm::Text)
            *p++ = ' ';
        p = putTime(p, f);
        p = putZone(p, tv);
        break;
    }
    case DateForm::Locale:
    case DateForm::LocaleDate:
    case DateForm::LocaleTime: {
        const Split f = split(localTime(tv));
        if (form != DateForm::LocaleTime)
            p = putLocaleDate(p, f);
        if (form == DateForm::Locale) {
            *p++ = ',';
            *p++ = ' ';
        }
        if (form != DateForm::LocaleDate)
            p = putLocaleTime(p, f);
        break;
    }
    }
    return std::size_t(p - out);
}

namespace {
std::string formatted(double tv, DateForm form)
{
    char buf[kDateTextMax];
    return std::string(buf, formatDate(tv, form, buf));
}
}  // namespace

std::string dateString(double tv)
{
    char buf[kDateTextMax];
    return std::string(buf, std::size_t(putDate(buf, split(tv)) - buf));
}

std::string timeString(double tv)
{
    char buf[kDateTextMax];
    return std::string(buf, std::size_t(putTime(buf, split(tv)) - buf));
}

std::string timeZoneString(double utc)
{
    char buf[16];
    return std::string(buf, std::size_t(putZone(buf, utc) - buf)) + zoneSuffix(utc);
}

std::string toDateText(double tv)
{
    if (std::isnan(tv))
        return "Invalid Date";
    return formatted(tv, DateForm::Text) + zoneSuffix(tv);
}

std::string isoString(double tv) { return formatted(tv, DateForm::Iso); }
std::string utcString(double tv) { return formatted(tv, DateForm::Utc); }

std::string localeDate(double t)
{
    char buf[kDateTextMax];
    return std::string(buf, std::size_t(putLocaleDate(buf, split(t)) - buf));
}

std::string localeTime(double t)
{
    char buf[kDateTextMax];
    return std::string(buf, std::size_t(putLocaleTime(buf, split(t)) - buf));
}

// ---- parsing ----

/// What `Date.parse` accepts: the date-time string format of 21.4.1.32 and its date-only forms, and what toString and
/// toUTCString write, which have to round-trip; and, beyond what the specification asks, the common shapes those lead
/// to: a month name with a day and a year in either order, an optional time with AM or PM, a zone as GMT/UTC/Z or ±hhmm.
struct DateParser
{
    StringView s;
    std::size_t at = 0;

    bool end() const { return at >= s.size(); }
    Char peek(std::size_t k = 0) const { return at + k < s.size() ? s[at + k] : Char(0); }
    static bool digit(Char c) { return c >= u'0' && c <= u'9'; }
    static bool alpha(Char c) { return (c >= u'a' && c <= u'z') || (c >= u'A' && c <= u'Z'); }

    bool digits(int count, double& out)
    {
        std::int32_t v = 0;  // (at most six digits)
        for (int i = 0; i < count; ++i) {
            if (!digit(peek()))
                return false;
            v = v * 10 + (peek() - u'0');
            ++at;
        }
        out = v;
        return true;
    }

    double iso()
    {
        at = 0;
        double year = 0, month = 1, dayOfMonth = 1, hour = 0, minute = 0, second = 0, ms = 0;
        if (peek() == u'+' || peek() == u'-') {
            const bool negative = peek() == u'-';
            ++at;
            if (!digits(6, year))
                return kNaN;
            if (negative && year == 0)
                return kNaN;  // -000000 is not a year
            if (negative)
                year = -year;
        } else if (!digits(4, year)) {
            return kNaN;
        }
        bool dateOnly = true;
        if (peek() == u'-') {
            ++at;
            if (!digits(2, month) || month < 1 || month > 12)
                return kNaN;
            if (peek() == u'-') {
                ++at;
                if (!digits(2, dayOfMonth) || dayOfMonth < 1 || dayOfMonth > 31)
                    return kNaN;
            }
        }
        bool hasZone = false;
        double offset = 0;
        if (peek() == u'T' || peek() == u't') {
            dateOnly = false;
            ++at;
            if (!digits(2, hour) || peek() != u':')
                return kNaN;
            ++at;
            if (!digits(2, minute))
                return kNaN;
            if (peek() == u':') {
                ++at;
                if (!digits(2, second))
                    return kNaN;
                if (peek() == u'.' || peek() == u',') {
                    ++at;
                    if (!digit(peek()))
                        return kNaN;
                    double scale = 100;
                    while (digit(peek())) {
                        ms += double(peek() - u'0') * scale;
                        scale /= 10;
                        ++at;
                    }
                    ms = std::floor(ms);
                }
            }
            if (hour > 24 || minute > 59 || second > 59 || (hour == 24 && (minute != 0 || second != 0 || ms != 0)))
                return kNaN;
            if (peek() == u'Z' || peek() == u'z') {
                ++at;
                hasZone = true;
            } else if (peek() == u'+' || peek() == u'-') {
                const double sign = peek() == u'-' ? -1 : 1;
                ++at;
                double oh = 0, om = 0;
                if (!digits(2, oh))
                    return kNaN;
                if (peek() == u':')  // (`+0530` too, as other engines take it)
                    ++at;
                if (!digits(2, om) || oh > 23 || om > 59)
                    return kNaN;
                offset = sign * (oh * kMsPerHour + om * kMsPerMinute);
                hasZone = true;
            }
        }
        if (!end())
            return kNaN;
        if (dayOfMonth > 28 && dayOfMonth > daysInMonth(year, month - 1))
            return kNaN;
        // (`makeDay` and `makeTime` of whole numbers that are in their ranges.)
        const double tv = daysFromCivil(year, month - 1, dayOfMonth) * kMsPerDay + (hour * kMsPerHour + minute * kMsPerMinute + second * 1000 + ms);
        // A date alone is UTC; a date and a time with no zone are local.
        if (dateOnly || hasZone)
            return timeClip(tv - offset);
        return timeClip(utcOf(tv));
    }

    double loose()
    {
        at = 0;
        double year = kNaN, month = kNaN, dayOfMonth = kNaN, hour = 0, minute = 0, second = 0, ms = 0;
        double offset = 0;
        bool hasZone = false, hasTime = false;
        bool pm = false, am = false;
        std::vector<double> numbers;
        if ((peek() == u'+' || peek() == u'-') && digit(peek(1))) {
            // A year of six digits with its sign, as the date-time format writes it: `+001997-3-8 11:19:20`.
            const bool negative = peek() == u'-';
            ++at;
            double v = 0;
            if (!digits(6, v) || peek() != u'-')
                return kNaN;
            numbers.push_back(negative ? -v : v);
        }
        while (!end()) {
            const Char c = peek();
            if (c == u' ' || c == u',' || c == u'\t' || c == u'/' || c == u'-' || c == u'.') {
                // A sign directly after GMT/UTC or a time belongs to a zone; elsewhere these only separate.
                if ((c == u'-') && (hasZone || hasTime) && digit(peek(1)) && offset == 0) {
                    // handled below with '+'
                } else {
                    ++at;
                    continue;
                }
            }
            if (c == u'(') {  // a zone's name, which says nothing the offset does not
                while (!end() && peek() != u')')
                    ++at;
                ++at;
                continue;
            }
            if ((c == u'+' || c == u'-') && digit(peek(1))) {
                const double sign = c == u'-' ? -1 : 1;
                ++at;
                double v = 0;
                int n = 0;
                while (digit(peek())) {
                    v = v * 10 + double(peek() - u'0');
                    ++at;
                    ++n;
                }
                if (peek() == u':') {
                    ++at;
                    double m = 0;
                    if (!digits(2, m))
                        return kNaN;
                    offset = sign * (v * kMsPerHour + m * kMsPerMinute);
                } else {
                    offset = n <= 2 ? sign * v * kMsPerHour : sign * (std::floor(v / 100) * kMsPerHour + positiveMod(v, 100) * kMsPerMinute);
                }
                hasZone = true;
                continue;
            }
            if (digit(c)) {
                double v = 0;
                while (digit(peek())) {
                    v = v * 10 + double(peek() - u'0');
                    ++at;
                }
                if (peek() == u':') {
                    hour = v;
                    hasTime = true;
                    ++at;
                    if (!digits(digit(peek(1)) ? 2 : 1, minute))  // (one digit or two, as for the hour)
                        return kNaN;
                    if (peek() == u':') {
                        ++at;
                        if (!digits(digit(peek(1)) ? 2 : 1, second))
                            return kNaN;
                        if (peek() == u'.') {
                            ++at;
                            double scale = 100;
                            while (digit(peek())) {
                                ms += double(peek() - u'0') * scale;
                                scale /= 10;
                                ++at;
                            }
                            ms = std::floor(ms);
                        }
                    }
                    continue;
                }
                numbers.push_back(v);
                continue;
            }
            if (alpha(c)) {
                std::string word;
                while (alpha(peek())) {
                    word += char(peek() | 0x20);
                    ++at;
                }
                if (word == "am" || word == "pm") {
                    (word == "am" ? am : pm) = true;
                    continue;
                }
                if (word == "z" || word == "gmt" || word == "utc" || word == "ut") {
                    hasZone = true;
                    continue;
                }
                // The zones of North America that RFC 822 names: `est`, `edt`, ... `pdt`.
                if (const size_t zone = std::string_view("ecmp").find(word[0]); zone != std::string_view::npos && (word.compare(1, 2, "st") == 0 || word.compare(1, 2, "dt") == 0) && word.size() == 3) {
                    offset = -double(5 + zone - (word[1] == 'd')) * kMsPerHour;
                    hasZone = true;
                    continue;
                }
                bool known = false;
                for (int m = 0; m < 12; ++m) {
                    std::string name = kMonths[m];
                    name[0] = char(name[0] | 0x20);
                    if (word.size() >= 3 && word.compare(0, 3, name) == 0) {
                        month = m;
                        known = true;
                    }
                }
                for (const char* wd : kWeekDays) {
                    std::string name = wd;
                    name[0] = char(name[0] | 0x20);
                    if (word.size() >= 3 && word.compare(0, 3, name) == 0)
                        known = true;
                }
                if (!known)
                    return kNaN;
                continue;
            }
            return kNaN;
        }
        if (!std::isnan(month)) {
            // `Feb 01 2022` or `01 Feb 2022`: the day and the year, a year being what does not fit a day.
            if (numbers.size() < 2)
                return kNaN;
            if (numbers[0] > 31) {
                year = numbers[0];
                dayOfMonth = numbers[1];
            } else {
                dayOfMonth = numbers[0];
                year = numbers[1];
            }
        } else if (numbers.size() == 3) {
            if (numbers[0] > 31) {  // 2022/02/01
                year = numbers[0];
                month = numbers[1] - 1;
                dayOfMonth = numbers[2];
            } else {  // 02/01/2022, as en-US writes it
                month = numbers[0] - 1;
                dayOfMonth = numbers[1];
                year = numbers[2];
            }
        } else {
            return kNaN;
        }
        if (year < 50)
            year += 2000;
        else if (year < 100)
            year += 1900;
        if (pm && hour < 12)
            hour += 12;
        if (am && hour == 12)
            hour = 0;
        if (month < 0 || month > 11 || dayOfMonth < 1 || dayOfMonth > daysInMonth(year, month) || hour > 24 || minute > 59 ||
            second > 59)
            return kNaN;
        const double tv = makeDate(makeDay(year, month, dayOfMonth), makeTime(hour, minute, second, ms));
        return timeClip(hasZone ? tv - offset : utcOf(tv));
    }
};

double parseDate(StringView text)
{
    DateParser p{text};
    const double iso = p.iso();
    if (!std::isnan(iso))
        return iso;
    return p.loose();
}


}  // namespace datecalc
}  // namespace ecmascript
}  // namespace internal
}  // namespace script
