// Temporal: the abstract operations. temporal_types.js, which the build puts after this file, has the classes. The
// engine runs the two as the body of one function of N (the natives of src/vm/builtins_temporal.cpp) and module, at
// the first read of `Temporal` or the first call of Date.prototype.toTemporalInstant. The ISO 8601 calendar, UTC and
// the offset time zones need nothing else. The named time zones and the other calendars come from the system's ICU
// through intl.js (`icu()`), which is loaded at their first use.
//
// The program can change the built-in prototypes before and after this text runs. So the text captures what it uses
// here, calls a captured method through `uncurryThis`, and walks an array by index (`for...of` reads
// Array.prototype[Symbol.iterator]).
'use strict';

const Object = globalThis.Object, Reflect = globalThis.Reflect, Number = globalThis.Number;
const BigInt = globalThis.BigInt, Symbol = globalThis.Symbol, Date = globalThis.Date;
const RangeError = globalThis.RangeError, TypeError = globalThis.TypeError;
const uncurryThis = Function.prototype.bind.bind(Function.prototype.call);
const ObjectCreate = Object.create;
const defineProperty = Object.defineProperty;
const getOwnPropertyDescriptor = Object.getOwnPropertyDescriptor;
const ownKeys = Reflect.ownKeys;
const DateNow = Date.now;
const dateGetTime = uncurryThis(Date.prototype.getTime);
const code = uncurryThis(String.prototype.charCodeAt);
const slice = uncurryThis(String.prototype.slice);
const indexOf = uncurryThis(String.prototype.indexOf);
const padStart = uncurryThis(String.prototype.padStart);
const toLowerCase = uncurryThis(String.prototype.toLowerCase);
const toUpperCase = uncurryThis(String.prototype.toUpperCase);
const arraySort = uncurryThis(Array.prototype.sort);
const bigToString = uncurryThis(BigInt.prototype.toString);
const symToPrimitive = Symbol.toPrimitive;
const slots = new WeakMap();
const slotGet = uncurryThis(WeakMap.prototype.get);
const slotSet = uncurryThis(WeakMap.prototype.set);

// ---- numbers ----

// (Not Math's and Number's functions: the program can change them before this text runs.)

function NumberIsFinite(v) {
    return typeof v === 'number' && v - v === 0;
}

function MathTrunc(v) {
    return v - v % 1;
}

function NumberIsInteger(v) {
    return NumberIsFinite(v) && v % 1 === 0;
}

function MathFloor(v) {
    const t = v - v % 1;
    return t > v ? t - 1 : t;
}

function MathAbs(v) {
    return v < 0 ? -v : v + 0;
}

function MathSign(v) {
    return v < 0 ? -1 : v > 0 ? 1 : 0;
}

function MathMin(a, b) {
    return a < b ? a : b;
}

function MathMax(a, b) {
    return a > b ? a : b;
}

// ---- conversions ----

function isObject(v) {
    return (typeof v === 'object' && v !== null) || typeof v === 'function';
}

/// ToPrimitive of an object.
function toPrimitive(v, hint) {
    if (!isObject(v)) return v;
    const exotic = v[symToPrimitive];
    if (exotic !== undefined && exotic !== null) {
        if (typeof exotic !== 'function') throw new TypeError('Symbol.toPrimitive is not a function');
        const r = Reflect.apply(exotic, v, [hint]);
        if (isObject(r)) throw new TypeError('Symbol.toPrimitive returned an object');
        return r;
    }
    for (let i = 0; i < 2; i++) {
        const f = v[(hint === 'string') === (i === 0) ? 'toString' : 'valueOf'];
        if (typeof f === 'function') {
            const r = Reflect.apply(f, v, []);
            if (!isObject(r)) return r;
        }
    }
    throw new TypeError('cannot convert the object to a primitive value');
}

function toBigInt(v) {
    v = toPrimitive(v, 'number');
    if (typeof v === 'number') throw new TypeError('cannot convert a number to a BigInt');
    return BigInt(v);
}

function toIntegerWithTruncation(v) {
    const n = +v;
    if (!NumberIsFinite(n)) throw new RangeError('the value must be a finite number');
    return MathTrunc(n) + 0;
}

function toPositiveIntegerWithTruncation(v) {
    const n = toIntegerWithTruncation(v);
    if (n <= 0) throw new RangeError('the value must be a positive integer');
    return n;
}

function toIntegerIfIntegral(v) {
    const n = +v;
    if (!NumberIsInteger(n)) throw new RangeError('the value must be an integer');
    return n + 0;
}

function includes(list, v) {
    for (let i = 0; i < list.length; i++) if (list[i] === v) return true;
    return false;
}

function pad(n, width) {
    return padStart(`${n}`, width, '0');
}

function floorDiv(a, b) {
    return MathFloor(a / b);
}

/// a mod b, not negative for b > 0.
function mod(a, b) {
    const r = a % b;
    return r < 0 ? r + b : r + 0;
}

function bigFloorDiv(a, b) {
    const q = a / b;
    return a % b < 0n ? q - 1n : q;
}

function bigMod(a, b) {
    const r = a % b;
    return r < 0n ? r + b : r;
}

function bigAbs(a) {
    return a < 0n ? -a : a;
}

function bigSign(a) {
    return a < 0n ? -1 : a > 0n ? 1 : 0;
}

/// The Number nearest to n / d, for BigInts. (The decimal text has more digits than a Number holds.)
function bigDivide(n, d) {
    const negative = (n < 0n) !== (d < 0n);
    n = bigAbs(n);
    d = bigAbs(d);
    let text = bigToString(n / d) + '.';
    let r = n % d;
    for (let i = 0; i < 40 && r !== 0n; i++) {
        r *= 10n;
        text += bigToString(r / d);
        r %= d;
    }
    // A digit that is not zero after the ones shown keeps a tie from rounding to even.
    if (r !== 0n) text += '1';
    const v = +text;
    return negative ? -v : v;
}

// ---- constants ----

const NS_DAY = 86400000000000;
const BIG_DAY = 86400000000000n;
const NS_MAX = 8640000000000000000000n;
const MAX_TIME_DURATION = 9007199254740992000000000n - 1n;
const UNITS = ['year', 'month', 'week', 'day', 'hour', 'minute', 'second', 'millisecond', 'microsecond', 'nanosecond'];
const DURATION_KEYS = ['years', 'months', 'weeks', 'days', 'hours', 'minutes', 'seconds', 'milliseconds', 'microseconds', 'nanoseconds'];
// The rank of each unit (0 for year), and the singular of each name an option takes.
const unitRank = ObjectCreate(null);
const unitNames = ObjectCreate(null);
const unitNs = ObjectCreate(null);
for (let i = 0; i < 10; i++) {
    unitRank[UNITS[i]] = i;
    unitNames[UNITS[i]] = unitNames[DURATION_KEYS[i]] = UNITS[i];
}
unitNames.auto = 'auto';
unitNs.day = NS_DAY;
unitNs.hour = 3600000000000;
unitNs.minute = 60000000000;
unitNs.second = 1000000000;
unitNs.millisecond = 1000000;
unitNs.microsecond = 1000;
unitNs.nanosecond = 1;

function largerUnit(a, b) {
    return unitRank[a] <= unitRank[b] ? a : b;
}

function isCalendarUnit(u) {
    return unitRank[u] <= 2;
}

function isDateUnit(u) {
    return unitRank[u] <= 3;
}

// ---- rounding ----

// The unsigned rounding modes: 0 zero, 1 infinity, 2 half-zero, 3 half-infinity, 4 half-even.
function unsignedMode(mode, negative) {
    switch (mode) {
        case 'ceil': return negative ? 0 : 1;
        case 'floor': return negative ? 1 : 0;
        case 'expand': return 1;
        case 'trunc': return 0;
        case 'halfCeil': return negative ? 2 : 3;
        case 'halfFloor': return negative ? 3 : 2;
        case 'halfExpand': return 3;
        case 'halfTrunc': return 2;
    }
    return 4;
}

/// Whether a value between r1 and r2 goes to r2 (away from zero). cmp is the value against the middle of the two.
function roundsUp(unsigned, cmp, r1Even) {
    switch (unsigned) {
        case 0: return false;
        case 1: return true;
        case 2: return cmp > 0;
        case 3: return cmp >= 0;
    }
    return cmp > 0 || (cmp === 0 && !r1Even);
}

/// RoundNumberToIncrement for BigInts, and RoundNumberToIncrementAsIfPositive.
function roundBig(x, inc, mode, asIfPositive) {
    let q = x / inc, r = x % inc;
    if (r === 0n) return x;
    let negative = x < 0n;
    if (asIfPositive && negative) {
        q -= 1n;
        r += inc;
        negative = false;
    }
    if (negative) r = -r;
    const cmp = r * 2n < inc ? -1 : r * 2n > inc ? 1 : 0;
    if (roundsUp(unsignedMode(mode, negative), cmp, q % 2n === 0n)) q += negative ? -1n : 1n;
    return q * inc;
}

/// RoundNumberToIncrement for integers that a Number holds.
function roundNumber(x, inc, mode) {
    return Number(roundBig(BigInt(x), BigInt(inc), mode, false));
}

function negateRoundingMode(mode) {
    switch (mode) {
        case 'ceil': return 'floor';
        case 'floor': return 'ceil';
        case 'halfCeil': return 'halfFloor';
        case 'halfFloor': return 'halfCeil';
    }
    return mode;
}

// ---- the ISO 8601 calendar's arithmetic ----

function isLeapYear(y) {
    return y % 4 === 0 && (y % 100 !== 0 || y % 400 === 0);
}

const MONTH_DAYS = [31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31];
function isoDaysInMonth(y, m) {
    return m === 2 && isLeapYear(y) ? 29 : MONTH_DAYS[m - 1];
}

/// The days from 1970-01-01 to the date. The month and the day can be out of range.
function epochDays(y, m, d) {
    y += floorDiv(m - 1, 12);
    m = mod(m - 1, 12) + 1;
    if (m <= 2) y--;
    const era = floorDiv(y, 400);
    const yoe = y - era * 400;
    const doy = floorDiv(153 * (m + (m > 2 ? -3 : 9)) + 2, 5) + d - 1;
    const doe = yoe * 365 + floorDiv(yoe, 4) - floorDiv(yoe, 100) + doy;
    return era * 146097 + doe - 719468;
}

function dateDays(date) {
    return epochDays(date.year, date.month, date.day);
}

function dateOfDays(z) {
    z += 719468;
    const era = floorDiv(z, 146097);
    const doe = z - era * 146097;
    const yoe = floorDiv(doe - floorDiv(doe, 1460) + floorDiv(doe, 36524) - floorDiv(doe, 146096), 365);
    const doy = doe - (365 * yoe + floorDiv(yoe, 4) - floorDiv(yoe, 100));
    const mp = floorDiv(5 * doy + 2, 153);
    const day = doy - floorDiv(153 * mp + 2, 5) + 1;
    const month = mp < 10 ? mp + 3 : mp - 9;
    return { year: yoe + era * 400 + (month <= 2 ? 1 : 0), month, day };
}

function balanceISODate(y, m, d) {
    return dateOfDays(epochDays(y, m, d));
}

function balanceISOYearMonth(y, m) {
    return { year: y + floorDiv(m - 1, 12), month: mod(m - 1, 12) + 1 };
}

function isValidISODate(y, m, d) {
    return m >= 1 && m <= 12 && d >= 1 && d <= isoDaysInMonth(y, m);
}

function regulateISODate(y, m, d, overflow) {
    if (overflow === 'constrain') {
        m = MathMin(MathMax(m, 1), 12);
        d = MathMin(MathMax(d, 1), isoDaysInMonth(y, m));
    } else if (!isValidISODate(y, m, d)) throw new RangeError('the date is not valid');
    return { year: y, month: m, day: d };
}

function compareISODate(a, b) {
    if (a.year !== b.year) return a.year < b.year ? -1 : 1;
    if (a.month !== b.month) return a.month < b.month ? -1 : 1;
    if (a.day !== b.day) return a.day < b.day ? -1 : 1;
    return 0;
}

function isoDateWithinLimits(date) {
    const days = dateDays(date);
    return days >= -100000001 && days <= 100000000;
}

function isoYearMonthWithinLimits(date) {
    if (date.year < -271821 || date.year > 275760) return false;
    if (date.year === -271821 && date.month < 4) return false;
    return !(date.year === 275760 && date.month > 9);
}

function checkISODaysRange(date) {
    if (MathAbs(dateDays(date)) > 100000000) throw new RangeError('the date is outside of the supported range');
}

function isoDayOfWeek(date) {
    return mod(dateDays(date) + 3, 7) + 1;
}

function isoDayOfYear(date) {
    return dateDays(date) - epochDays(date.year, 1, 1) + 1;
}

function isoWeeksInYear(y) {
    const jan1 = mod(epochDays(y, 1, 1) + 3, 7) + 1;
    return jan1 === 4 || (jan1 === 3 && isLeapYear(y)) ? 53 : 52;
}

function isoWeekOfYear(date) {
    const week = floorDiv(isoDayOfYear(date) - isoDayOfWeek(date) + 10, 7);
    if (week < 1) return { week: isoWeeksInYear(date.year - 1), year: date.year - 1 };
    if (week > isoWeeksInYear(date.year)) return { week: 1, year: date.year + 1 };
    return { week, year: date.year };
}

// ---- time of day ----

const MIDNIGHT = { hour: 0, minute: 0, second: 0, millisecond: 0, microsecond: 0, nanosecond: 0 };

function timeNs(t) {
    return ((t.hour * 60 + t.minute) * 60 + t.second) * 1e9 + t.millisecond * 1e6 + t.microsecond * 1e3 + t.nanosecond;
}

/// The time of day for 0 <= ns < NS_DAY.
function timeOfNs(ns) {
    const nanosecond = ns % 1000;
    ns = (ns - nanosecond) / 1000;
    const microsecond = ns % 1000;
    ns = (ns - microsecond) / 1000;
    const millisecond = ns % 1000;
    ns = (ns - millisecond) / 1000;
    const second = ns % 60;
    ns = (ns - second) / 60;
    const minute = ns % 60;
    return { hour: (ns - minute) / 60, minute, second, millisecond, microsecond, nanosecond };
}

function isValidTime(h, mi, s, ms, us, ns) {
    return h >= 0 && h <= 23 && mi >= 0 && mi <= 59 && s >= 0 && s <= 59 && ms >= 0 && ms <= 999 && us >= 0 && us <= 999 && ns >= 0 && ns <= 999;
}

function regulateTime(h, mi, s, ms, us, ns, overflow) {
    if (overflow === 'constrain') {
        const clamp = (v, max) => MathMin(MathMax(v, 0), max);
        return { hour: clamp(h, 23), minute: clamp(mi, 59), second: clamp(s, 59), millisecond: clamp(ms, 999), microsecond: clamp(us, 999), nanosecond: clamp(ns, 999) };
    }
    if (!isValidTime(h, mi, s, ms, us, ns)) throw new RangeError('the time is not valid');
    return { hour: h, minute: mi, second: s, millisecond: ms, microsecond: us, nanosecond: ns };
}

/// AddTime for a time duration (BigInt): the days that overflow and the time of day.
function addTime(time, duration) {
    const total = BigInt(timeNs(time)) + duration;
    return { days: Number(bigFloorDiv(total, BIG_DAY)), time: timeOfNs(Number(bigMod(total, BIG_DAY))) };
}

/// RoundTime: the days that overflow and the time of day.
function roundTime(time, increment, unit, mode) {
    const r = roundNumber(timeNs(time), increment * unitNs[unit], mode);
    return { days: floorDiv(r, NS_DAY), time: timeOfNs(mod(r, NS_DAY)) };
}

function compareTime(a, b) {
    const x = timeNs(a), y = timeNs(b);
    return x < y ? -1 : x > y ? 1 : 0;
}

// ---- date and time together: { date, time } ----

function compareISODateTime(a, b) {
    return compareISODate(a.date, b.date) || compareTime(a.time, b.time);
}

function isoDateTimeWithinLimits(dt) {
    const days = dateDays(dt.date);
    return (days > -100000001 || (days === -100000001 && timeNs(dt.time) > 0)) && days <= 100000000;
}

function utcEpochNs(dt) {
    return BigInt(dateDays(dt.date)) * BIG_DAY + BigInt(timeNs(dt.time));
}

/// The date and time of epoch nanoseconds plus an offset (a Number of nanoseconds).
function isoDateTimeOfNs(ns, offsetNs) {
    ns += BigInt(offsetNs);
    return { date: dateOfDays(Number(bigFloorDiv(ns, BIG_DAY))), time: timeOfNs(Number(bigMod(ns, BIG_DAY))) };
}

function roundISODateTime(dt, increment, unit, mode) {
    const r = roundTime(dt.time, increment, unit, mode);
    return { date: balanceISODate(dt.date.year, dt.date.month, dt.date.day + r.days), time: r.time };
}

function isValidEpochNs(ns) {
    return ns >= -NS_MAX && ns <= NS_MAX;
}

// ---- text ----

function yearText(y) {
    if (y >= 0 && y <= 9999) return pad(y, 4);
    return (y < 0 ? '-' : '+') + pad(MathAbs(y), 6);
}

function dateText(date) {
    return yearText(date.year) + '-' + pad(date.month, 2) + '-' + pad(date.day, 2);
}

/// The fraction of a second for 0 <= ns < 1e9: all its digits without the zeros at the end (precision 'auto'), or
/// `precision` digits.
function fractionText(ns, precision) {
    if (precision === 'auto') {
        if (ns === 0) return '';
        let text = pad(ns, 9);
        let end = 9;
        while (code(text, end - 1) === 48) end--;
        return '.' + slice(text, 0, end);
    }
    return precision === 0 ? '' : '.' + slice(pad(ns, 9), 0, precision);
}

function timeText(t, precision) {
    const head = pad(t.hour, 2) + ':' + pad(t.minute, 2);
    if (precision === 'minute') return head;
    return head + ':' + pad(t.second, 2) + fractionText(t.millisecond * 1e6 + t.microsecond * 1e3 + t.nanosecond, precision);
}

function calendarAnnotation(calendar, show) {
    if (show === 'never' || (show === 'auto' && calendar === 'iso8601')) return '';
    return '[' + (show === 'critical' ? '!' : '') + 'u-ca=' + calendar + ']';
}

function isoDateTimeText(dt, calendar, precision, showCalendar) {
    return dateText(dt.date) + 'T' + timeText(dt.time, precision) + calendarAnnotation(calendar, showCalendar);
}

/// "+01:00" for an offset in minutes.
function offsetMinutesText(minutes) {
    const a = MathAbs(minutes);
    return (minutes < 0 ? '-' : '+') + pad(floorDiv(a, 60), 2) + ':' + pad(a % 60, 2);
}

/// FormatUTCOffsetNanoseconds: with the seconds and their fraction when they are not zero.
function offsetNsText(ns) {
    const a = MathAbs(ns);
    const sub = a % 60e9;
    let text = offsetMinutesText((ns < 0 ? -1 : 1) * (a - sub) / 60e9);
    if (ns < 0 && a < 60e9) text = '-' + slice(text, 1);
    if (sub !== 0) text += ':' + pad(floorDiv(sub, 1e9), 2) + fractionText(sub % 1e9, 'auto');
    return text;
}

function roundedOffsetText(ns) {
    return offsetMinutesText(roundNumber(ns, 60e9, 'halfExpand') / 60e9);
}

// ---- the grammar of the ISO 8601 strings ----

function digit(s, i) {
    const c = code(s, i);
    return c >= 48 && c <= 57 ? c - 48 : -1;
}

/// The number that the n digits at i give, or -1.
function digits(s, i, n) {
    let v = 0;
    for (let k = 0; k < n; k++) {
        const d = digit(s, i + k);
        if (d < 0) return -1;
        v = v * 10 + d;
    }
    return v;
}

/// The fraction after i as nanoseconds of the unit into out.fraction: the index after it, i when there is none, or -1.
function parseFraction(s, i, out) {
    const c = code(s, i);
    if (c !== 46 && c !== 44) return i;
    let n = 0, v = 0;
    while (digit(s, i + 1 + n) >= 0) {
        if (n === 9) return -1;
        v = v * 10 + digit(s, i + 1 + n);
        n++;
    }
    if (n === 0) return -1;
    for (let k = n; k < 9; k++) v *= 10;
    out.fraction = v;
    return i + 1 + n;
}

function parseYear(s, i, out) {
    const c = code(s, i);
    let y;
    if (c === 43 || c === 45) {
        y = digits(s, i + 1, 6);
        if (y < 0 || (c === 45 && y === 0)) return -1;
        if (c === 45) y = -y;
        i += 7;
    } else {
        y = digits(s, i, 4);
        if (y < 0) return -1;
        i += 4;
    }
    out.year = y;
    return i;
}

function parseDatePart(s, i, out) {
    i = parseYear(s, i, out);
    if (i < 0) return -1;
    const extended = code(s, i) === 45;
    if (extended) i++;
    out.month = digits(s, i, 2);
    i += 2;
    if (extended) {
        if (code(s, i) !== 45) return -1;
        i++;
    }
    out.day = digits(s, i, 2);
    if (out.month < 0 || out.day < 0) return -1;
    return i + 2;
}

/// Hours, minutes, seconds and a fraction of the seconds into out, as h, m, s and fraction.
function parseClock(s, i, out) {
    out.h = digits(s, i, 2);
    out.m = out.s = out.fraction = 0;
    out.hasSeconds = false;
    if (out.h < 0 || out.h > 23) return -1;
    i += 2;
    const extended = code(s, i) === 58;
    if (!extended && digit(s, i) < 0) return i;
    if (extended) i++;
    out.m = digits(s, i, 2);
    if (out.m < 0 || out.m > 59) return -1;
    i += 2;
    if (extended ? code(s, i) !== 58 : digit(s, i) < 0) return i;
    if (extended) i++;
    out.s = digits(s, i, 2);
    if (out.s < 0 || out.s > 60) return -1;
    out.hasSeconds = true;
    return parseFraction(s, i + 2, out);
}

function parseTimePart(s, i, out) {
    const t = {};
    i = parseClock(s, i, t);
    if (i < 0) return -1;
    const f = t.fraction;
    out.time = {
        hour: t.h, minute: t.m, second: t.s === 60 ? 59 : t.s,
        millisecond: floorDiv(f, 1e6), microsecond: floorDiv(f, 1e3) % 1e3, nanosecond: f % 1e3,
    };
    return i;
}

/// A UTC offset into out: offsetNs, and offsetSeconds when the text has seconds.
function parseOffsetPart(s, i, out) {
    const c = code(s, i);
    if (c !== 43 && c !== 45) return -1;
    const t = {};
    i = parseClock(s, i + 1, t);
    if (i < 0 || t.s > 59) return -1;
    out.offsetNs = (c === 45 ? -1 : 1) * ((t.h * 60 + t.m) * 60e9 + t.s * 1e9 + t.fraction) + 0;
    out.offsetSeconds = t.hasSeconds;
    return i;
}

function isLetter(c) {
    return (c >= 97 && c <= 122) || (c >= 65 && c <= 90);
}

/// The minutes of an offset time zone identifier ("+01", "+0100", "+01:00"), or undefined.
function offsetIdMinutes(id) {
    const out = {};
    const end = parseOffsetPart(id, 0, out);
    if (end !== id.length || out.offsetSeconds) return undefined;
    return out.offsetNs / 60e9;
}

/// Whether id has the form of a named time zone.
function isZoneName(id) {
    let start = true;
    if (id.length === 0) return false;
    for (let i = 0; i < id.length; i++) {
        const c = code(id, i);
        if (c === 47) {
            if (start) return false;
            start = true;
            continue;
        }
        if (!(isLetter(c) || c === 46 || c === 95 || (!start && ((c >= 48 && c <= 57) || c === 45 || c === 43)))) return false;
        start = false;
    }
    return !start;
}

function isAnnotationKey(key) {
    if (key.length === 0) return false;
    for (let i = 0; i < key.length; i++) {
        const c = code(key, i);
        if (!((c >= 97 && c <= 122) || c === 95 || (i > 0 && ((c >= 48 && c <= 57) || c === 45)))) return false;
    }
    return true;
}

function isAnnotationValue(value) {
    let start = true;
    for (let i = 0; i < value.length; i++) {
        const c = code(value, i);
        if (c === 45) {
            if (start) return false;
            start = true;
            continue;
        }
        if (!(isLetter(c) || (c >= 48 && c <= 57))) return false;
        start = false;
    }
    return !start;
}

/// The annotations from i to the end of s into out, as zone and calendar: the index after them, or -1.
function parseAnnotations(s, i, out) {
    let first = true, calendars = 0, criticalCalendar = false;
    while (code(s, i) === 91) {
        let j = i + 1;
        const critical = code(s, j) === 33;
        if (critical) j++;
        const end = indexOf(s, ']', j);
        if (end < 0) return -1;
        const body = slice(s, j, end);
        const eq = indexOf(body, '=');
        if (eq < 0) {
            if (!first || (offsetIdMinutes(body) === undefined && !isZoneName(body))) return -1;
            out.zone = body;
        } else {
            const key = slice(body, 0, eq), value = slice(body, eq + 1);
            if (!isAnnotationKey(key) || !isAnnotationValue(value)) return -1;
            if (key === 'u-ca') {
                if (calendars++ === 0) out.calendar = value;
                if (critical) criticalCalendar = true;
            } else if (critical) return -1;
        }
        first = false;
        i = end + 1;
    }
    return calendars > 1 && criticalCalendar ? -1 : i;
}

function newParse() {
    return {
        year: undefined, month: undefined, day: undefined, time: undefined, z: false, offsetNs: undefined, offsetSeconds: false,
        zone: undefined, calendar: undefined,
    };
}

/// A date, with a time and an offset or not, and annotations: the parts, or null.
function parseDateTime(s) {
    const out = newParse();
    let i = parseDatePart(s, 0, out);
    if (i < 0) return null;
    let c = code(s, i);
    if (c === 84 || c === 116 || c === 32) {
        i = parseTimePart(s, i + 1, out);
        if (i < 0) return null;
        c = code(s, i);
        if (c === 90 || c === 122) {
            out.z = true;
            i++;
        } else if (c === 43 || c === 45) {
            i = parseOffsetPart(s, i, out);
            if (i < 0) return null;
        }
    }
    if (parseAnnotations(s, i, out) !== s.length || !isValidISODate(out.year, out.month, out.day)) return null;
    return out;
}

/// A time of day, with an offset or not, and annotations: the parts, or null.
function parseTimeOnly(s) {
    const out = newParse();
    let i = 0;
    const c = code(s, 0);
    const designator = c === 84 || c === 116;
    if (designator) i++;
    i = parseTimePart(s, i, out);
    if (i < 0) return null;
    const sign = code(s, i);
    if (sign === 43 || sign === 45) {
        i = parseOffsetPart(s, i, out);
        if (i < 0) return null;
    }
    const bare = slice(s, 0, i);
    if (parseAnnotations(s, i, out) !== s.length) return null;
    // Without the T, the text must not read as a month and day or as a year and month.
    if (!designator && (parseMonthDay(bare) !== null || parseYearMonth(bare) !== null)) return null;
    return out;
}

function parseYearMonth(s) {
    const out = newParse();
    let i = parseYear(s, 0, out);
    if (i < 0) return null;
    if (code(s, i) === 45) i++;
    out.month = digits(s, i, 2);
    if (out.month < 1 || out.month > 12 || parseAnnotations(s, i + 2, out) !== s.length) return null;
    return out;
}

function parseMonthDay(s) {
    const out = newParse();
    let i = 0;
    if (code(s, 0) === 45 && code(s, 1) === 45) i = 2;
    out.month = digits(s, i, 2);
    i += 2;
    if (code(s, i) === 45) i++;
    out.day = digits(s, i, 2);
    if (!isValidISODate(1972, out.month, out.day) || parseAnnotations(s, i + 2, out) !== s.length) return null;
    return out;
}

function invalidString(s, what) {
    // (The text of the program is not shown: it can have any length.)
    void s;
    return new RangeError('the string is not a valid ' + what);
}

/// TemporalDateTimeString without a UTC designator.
function parsePlainDateTimeString(s) {
    const r = parseDateTime(s);
    if (r === null || r.z) throw invalidString(s, 'date and time');
    return r;
}

function parseTimeString(s) {
    let r = parseDateTime(s);
    if (r !== null && r.time === undefined) r = null;
    if (r === null) r = parseTimeOnly(s);
    if (r === null || r.z) throw invalidString(s, 'time');
    return r;
}

function parseYearMonthString(s) {
    let r = parseYearMonth(s);
    if (r !== null) {
        if (r.calendar !== undefined && toLowerCase(r.calendar) !== 'iso8601') throw invalidString(s, 'year and month');
        r.day = 1;
        return r;
    }
    return parsePlainDateTimeString(s);
}

function parseMonthDayString(s) {
    let r = parseMonthDay(s);
    if (r !== null) {
        if (r.calendar !== undefined && toLowerCase(r.calendar) !== 'iso8601') throw invalidString(s, 'month and day');
        return r;
    }
    return parsePlainDateTimeString(s);
}

function parseInstantString(s) {
    const r = parseDateTime(s);
    if (r === null || r.time === undefined || (!r.z && r.offsetNs === undefined)) throw invalidString(s, 'instant');
    return r;
}

function parseZonedString(s) {
    const r = parseDateTime(s);
    if (r === null || r.zone === undefined) throw invalidString(s, 'date and time with a time zone');
    return r;
}

/// ParseTemporalTimeZoneString: the identifier in the text, not yet looked up.
function parseTimeZoneString(s) {
    if (offsetIdMinutes(s) !== undefined || isZoneName(s)) return s;
    let r = parseDateTime(s);
    if (r === null) r = parseTimeOnly(s) || parseYearMonth(s) || parseMonthDay(s);
    if (r !== null) {
        if (r.zone !== undefined) return r.zone;
        if (r.z) return 'UTC';
        if (r.offsetNs !== undefined && !r.offsetSeconds) return offsetMinutesText(r.offsetNs / 60e9);
    }
    throw invalidString(s, 'time zone');
}

/// ParseTemporalCalendarString: the identifier in the text, not yet looked up.
function parseCalendarString(s) {
    let r = parseDateTime(s);
    if (r === null) r = parseTimeOnly(s) || parseYearMonth(s) || parseMonthDay(s);
    if (r === null) return s;
    return r.calendar === undefined ? 'iso8601' : r.calendar;
}

/// The offset in nanoseconds of an offset string ("+01:00", "-08:00:00.5").
function parseOffsetString(s) {
    const out = {};
    if (parseOffsetPart(s, 0, out) !== s.length) throw new RangeError('the UTC offset is not valid');
    return out.offsetNs;
}

/// ParseTemporalDurationString: the ten values.
function parseDurationString(s) {
    const bad = () => new RangeError('the string is not a valid duration');
    let i = 0, sign = 1;
    let c = code(s, 0);
    if (c === 43 || c === 45) {
        if (c === 45) sign = -1;
        i++;
    }
    if ((code(s, i) | 32) !== 112) throw bad();
    i++;
    const v = [0, 0, 0, 0, 0, 0, 0, 0, 0, 0];
    let inTime = false, last = -1, any = false, fractionSeen = false;
    while (i < s.length) {
        if ((code(s, i) | 32) === 116) {
            if (inTime) throw bad();
            inTime = true;
            last = 3;
            i++;
            if (i === s.length) throw bad();
            continue;
        }
        let n = 0, text = '';
        while (digit(s, i + n) >= 0) n++;
        if (n === 0 || fractionSeen) throw bad();
        text = slice(s, i, i + n);
        i += n;
        const f = { fraction: undefined };
        i = parseFraction(s, i, f);
        if (i < 0) throw bad();
        const d = code(s, i) | 32;
        let unit;
        if (!inTime) unit = d === 121 ? 0 : d === 109 ? 1 : d === 119 ? 2 : d === 100 ? 3 : -1;
        else unit = d === 104 ? 4 : d === 109 ? 5 : d === 115 ? 6 : -1;
        if (unit <= last) throw bad();
        last = unit;
        i++;
        any = true;
        v[unit] = +text;
        if (f.fraction !== undefined) {
            if (unit < 4) throw bad();
            fractionSeen = true;
            // The fraction as nanoseconds: of an hour, of a minute or of a second.
            let ns = f.fraction * (unit === 4 ? 3600 : unit === 5 ? 60 : 1);
            if (unit < 5) {
                v[5] = floorDiv(ns, 60e9);
                ns %= 60e9;
            }
            if (unit < 6) {
                v[6] = floorDiv(ns, 1e9);
                ns %= 1e9;
            }
            v[7] = floorDiv(ns, 1e6);
            v[8] = floorDiv(ns, 1e3) % 1e3;
            v[9] = ns % 1e3;
        }
    }
    if (!any) throw bad();
    for (let k = 0; k < 10; k++) v[k] = v[k] * sign + 0;
    return v;
}

// ---- options ----

function getOptionsObject(options) {
    if (options === undefined) return ObjectCreate(null);
    if (isObject(options)) return options;
    throw new TypeError('the options must be an object or undefined');
}

const REQUIRED = Symbol('required');

/// GetOption for a string: one of `allowed`.
function getStringOption(options, name, allowed, fallback) {
    const v = options[name];
    if (v === undefined) {
        if (fallback === REQUIRED) throw new RangeError('the option ' + name + ' is required');
        return fallback;
    }
    const s = `${v}`;
    if (!includes(allowed, s)) throw new RangeError('the value of the option ' + name + ' is not valid');
    return s;
}

const OVERFLOW = ['constrain', 'reject'];
const DISAMBIGUATION = ['compatible', 'earlier', 'later', 'reject'];
const OFFSET = ['prefer', 'use', 'ignore', 'reject'];
const ROUNDING_MODES = ['ceil', 'floor', 'expand', 'trunc', 'halfCeil', 'halfFloor', 'halfExpand', 'halfTrunc', 'halfEven'];
const CALENDAR_NAME = ['auto', 'always', 'never', 'critical'];

function getOverflowOption(options) {
    return getStringOption(options, 'overflow', OVERFLOW, 'constrain');
}

function getDisambiguationOption(options) {
    return getStringOption(options, 'disambiguation', DISAMBIGUATION, 'compatible');
}

function getOffsetOption(options, fallback) {
    return getStringOption(options, 'offset', OFFSET, fallback);
}

function getRoundingModeOption(options, fallback) {
    return getStringOption(options, 'roundingMode', ROUNDING_MODES, fallback);
}

function getShowCalendarOption(options) {
    return getStringOption(options, 'calendarName', CALENDAR_NAME, 'auto');
}

function getRoundingIncrementOption(options) {
    const v = options.roundingIncrement;
    if (v === undefined) return 1;
    const n = toIntegerWithTruncation(v);
    if (n < 1 || n > 1e9) throw new RangeError('the rounding increment is out of range');
    return n;
}

function getFractionalSecondDigitsOption(options) {
    const v = options.fractionalSecondDigits;
    if (v === undefined) return 'auto';
    if (typeof v !== 'number') {
        if (`${v}` !== 'auto') throw new RangeError('fractionalSecondDigits must be "auto" or a number from 0 to 9');
        return 'auto';
    }
    if (!NumberIsFinite(v)) throw new RangeError('fractionalSecondDigits must be "auto" or a number from 0 to 9');
    const n = MathFloor(v);
    if (n < 0 || n > 9) throw new RangeError('fractionalSecondDigits must be "auto" or a number from 0 to 9');
    return n;
}

/// GetTemporalUnitValuedOption: the singular name, 'auto', or undefined.
function getUnitOption(options, name, fallback) {
    const v = options[name];
    if (v === undefined) {
        if (fallback === REQUIRED) throw new RangeError('the option ' + name + ' is required');
        return fallback;
    }
    const unit = unitNames[`${v}`];
    if (unit === undefined) throw new RangeError('the value of the option ' + name + ' is not a unit');
    return unit;
}

/// ValidateTemporalUnitValue: group is 'date', 'time' or 'datetime'; extra lists more values to take.
function validateUnit(unit, group, extra) {
    if (unit === undefined || (extra !== undefined && includes(extra, unit))) return;
    if (unit === 'auto' || (group === 'date' && !isDateUnit(unit)) || (group === 'time' && isDateUnit(unit)))
        throw new RangeError('the unit ' + unit + ' is not valid here');
}

function maximumRoundingIncrement(unit) {
    switch (unit) {
        case 'hour': return 24;
        case 'minute': case 'second': return 60;
        case 'millisecond': case 'microsecond': case 'nanosecond': return 1000;
    }
    return undefined;
}

function validateRoundingIncrement(increment, dividend, inclusive) {
    const maximum = inclusive ? dividend : dividend - 1;
    if (increment > maximum || dividend % increment !== 0) throw new RangeError('the rounding increment is not valid for the unit');
}

/// ToSecondsStringPrecisionRecord.
function secondsPrecision(smallestUnit, digits) {
    switch (smallestUnit) {
        case 'minute': return { precision: 'minute', unit: 'minute', increment: 1 };
        case 'second': return { precision: 0, unit: 'second', increment: 1 };
        case 'millisecond': return { precision: 3, unit: 'millisecond', increment: 1 };
        case 'microsecond': return { precision: 6, unit: 'microsecond', increment: 1 };
        case 'nanosecond': return { precision: 9, unit: 'nanosecond', increment: 1 };
    }
    if (digits === 'auto') return { precision: 'auto', unit: 'nanosecond', increment: 1 };
    if (digits === 0) return { precision: 0, unit: 'second', increment: 1 };
    if (digits <= 3) return { precision: digits, unit: 'millisecond', increment: 10 ** (3 - digits) };
    if (digits <= 6) return { precision: digits, unit: 'microsecond', increment: 10 ** (6 - digits) };
    return { precision: digits, unit: 'nanosecond', increment: 10 ** (9 - digits) };
}

/// GetDifferenceSettings. `disallowed` lists the units that the operation does not take.
function getDifferenceSettings(since, options, group, disallowed, fallbackSmallest, smallestLargestDefault) {
    let largestUnit = getUnitOption(options, 'largestUnit', undefined);
    const increment = getRoundingIncrementOption(options);
    let roundingMode = getRoundingModeOption(options, 'trunc');
    let smallestUnit = getUnitOption(options, 'smallestUnit', undefined);
    validateUnit(largestUnit, group, ['auto']);
    if (largestUnit === undefined) largestUnit = 'auto';
    if (includes(disallowed, largestUnit)) throw new RangeError('the unit ' + largestUnit + ' is not valid here');
    if (since) roundingMode = negateRoundingMode(roundingMode);
    validateUnit(smallestUnit, group);
    if (smallestUnit === undefined) smallestUnit = fallbackSmallest;
    if (includes(disallowed, smallestUnit)) throw new RangeError('the unit ' + smallestUnit + ' is not valid here');
    if (largestUnit === 'auto') largestUnit = largerUnit(smallestLargestDefault, smallestUnit);
    if (largerUnit(largestUnit, smallestUnit) !== largestUnit) throw new RangeError('largestUnit must not be smaller than smallestUnit');
    const maximum = maximumRoundingIncrement(smallestUnit);
    if (maximum !== undefined) validateRoundingIncrement(increment, maximum, false);
    return { smallestUnit, largestUnit, roundingMode, increment };
}

// ---- time zones ----

// A time zone is its identifier: 'UTC', an offset as "+01:00", or a name that ICU knows, in ICU's letter case.

let intl;
/// What intl.js gives Temporal (its export `temporal`), or null with no ICU on the system.
function icu() {
    if (intl === undefined) intl = N.intl();
    return intl;
}

// The names for UTC that need no data.
const UTC_NAMES = ['UTC', 'Etc/UTC', 'Etc/GMT', 'GMT'];

/// The identifier of a named time zone in its usual letter case, or undefined when there is no such zone.
function availableZone(name) {
    const upper = toUpperCase(name);
    for (let i = 0; i < UTC_NAMES.length; i++) if (toUpperCase(UTC_NAMES[i]) === upper) return UTC_NAMES[i];
    const I = icu();
    return I === null ? undefined : I.zone(name);
}

function isUtcName(id) {
    return includes(UTC_NAMES, id);
}

/// The identifier for a time zone identifier in any accepted form, or a RangeError.
function zoneOfIdentifier(id) {
    const minutes = offsetIdMinutes(id);
    if (minutes !== undefined) return offsetMinutesText(minutes);
    const zone = isZoneName(id) ? availableZone(id) : undefined;
    if (zone === undefined) throw new RangeError('the time zone is not valid or not known');
    return zone;
}

function toTimeZoneIdentifier(v) {
    if (isObject(v)) {
        const s = slotGet(slots, v);
        if (s !== undefined && s.kind === 'ZonedDateTime') return s.zone;
    }
    if (typeof v !== 'string') throw new TypeError('the time zone must be a string or a Temporal.ZonedDateTime');
    return zoneOfIdentifier(parseTimeZoneString(v));
}

function isOffsetZone(zone) {
    const c = code(zone, 0);
    return c === 43 || c === 45;
}

function primaryZone(zone) {
    return isUtcName(zone) ? 'UTC' : icu().primaryZone(zone);
}

function timeZoneEquals(a, b) {
    if (a === b) return true;
    if (isOffsetZone(a) || isOffsetZone(b)) return false;
    return primaryZone(a) === primaryZone(b);
}

/// GetOffsetNanosecondsFor, as a Number.
function offsetNsFor(zone, epochNs) {
    if (isOffsetZone(zone)) return offsetIdMinutes(zone) * 60e9;
    if (isUtcName(zone)) return 0;
    return icu().zoneOffset(zone, Number(bigFloorDiv(epochNs, 1000000n))) * 1e6;
}

function isoDateTimeFor(zone, epochNs) {
    return isoDateTimeOfNs(epochNs, offsetNsFor(zone, epochNs));
}

function checkEpochNs(ns) {
    if (!isValidEpochNs(ns)) throw new RangeError('the instant is outside of the supported range');
    return ns;
}

/// GetPossibleEpochNanoseconds: none, one or two instants, in their order.
function possibleEpochNs(zone, dt) {
    const utc = utcEpochNs(dt);
    if (isOffsetZone(zone) || isUtcName(zone)) {
        const ns = utc - BigInt(offsetNsFor(zone, 0n));
        checkISODaysRange(isoDateTimeOfNs(ns, 0).date);
        return [checkEpochNs(ns)];
    }
    // (The first and the last instant have a wall time, in a named zone, on a date one day outside of the range.)
    if (MathAbs(dateDays(dt.date)) > 100000001) checkISODaysRange(dt.date);
    // The offsets a day before and a day after are the ones that the wall time can have.
    const before = offsetNsFor(zone, utc - BIG_DAY), after = offsetNsFor(zone, utc + BIG_DAY);
    const out = [];
    for (let i = 0; i < (before === after ? 1 : 2); i++) {
        const offset = i === 0 ? before : after;
        const ns = utc - BigInt(offset);
        if (offsetNsFor(zone, ns) === offset) out[out.length] = checkEpochNs(ns);
    }
    return out;
}

function disambiguate(possible, zone, dt, disambiguation) {
    const n = possible.length;
    if (n === 1) return possible[0];
    if (disambiguation === 'reject') throw new RangeError('the time zone has more than one instant, or none, for the date and time');
    if (n !== 0) return disambiguation === 'later' ? possible[n - 1] : possible[0];
    // The wall time is in a gap: go by the length of the gap, back or forward.
    const utc = utcEpochNs(dt);
    const gap = offsetNsFor(zone, utc + BIG_DAY) - offsetNsFor(zone, utc - BIG_DAY);
    const earlier = disambiguation === 'earlier';
    const moved = addTime(dt.time, BigInt(earlier ? -gap : gap));
    const date = balanceISODate(dt.date.year, dt.date.month, dt.date.day + moved.days);
    const again = possibleEpochNs(zone, { date, time: moved.time });
    if (again.length === 0) throw new RangeError('the time zone has no instant for the date and time');
    return earlier ? again[0] : again[again.length - 1];
}

function epochNsFor(zone, dt, disambiguation) {
    return disambiguate(possibleEpochNs(zone, dt), zone, dt, disambiguation);
}

/// The next or the previous instant at which the offset of a named zone changes, or null.
function zoneTransition(zone, epochNs, next) {
    if (isOffsetZone(zone) || isUtcName(zone)) return null;
    const I = icu();
    let ms = Number(next ? bigFloorDiv(epochNs, 1000000n) : -bigFloorDiv(-epochNs, 1000000n));
    for (;;) {
        // ICU also gives the changes of a rule that keep the offset.
        const t = I.zoneTransition(zone, ms, next);
        if (t === undefined || MathAbs(t) > 8.64e15) return null;
        if (I.zoneOffset(zone, t) !== I.zoneOffset(zone, t - 1)) return BigInt(t) * 1000000n;
        ms = t;
    }
}

function startOfDay(zone, date) {
    const dt = { date, time: MIDNIGHT };
    const possible = possibleEpochNs(zone, dt);
    if (possible.length !== 0) return possible[0];
    // Midnight is in a gap: the day starts at the transition.
    const t = zoneTransition(zone, utcEpochNs(dt) - BIG_DAY, true);
    if (t === null) throw new RangeError('the time zone has no start of the day');
    return checkEpochNs(t);
}

/// InterpretISODateTimeOffset. time is undefined for the start of the day; behavior is 'wall', 'exact' or 'option'.
function interpretOffset(date, time, behavior, offsetNs, zone, disambiguation, offsetOption, matchMinutes) {
    if (time === undefined) return startOfDay(zone, date);
    const dt = { date, time };
    if (behavior === 'wall' || (behavior === 'option' && offsetOption === 'ignore')) return epochNsFor(zone, dt, disambiguation);
    if (behavior === 'exact' || offsetOption === 'use') {
        const ns = utcEpochNs(dt) - BigInt(offsetNs);
        checkISODaysRange(isoDateTimeOfNs(ns, 0).date);
        return checkEpochNs(ns);
    }
    checkISODaysRange(date);
    const utc = utcEpochNs(dt);
    const possible = possibleEpochNs(zone, dt);
    for (let i = 0; i < possible.length; i++) {
        const candidateOffset = Number(utc - possible[i]);
        if (candidateOffset === offsetNs) return possible[i];
        if (matchMinutes && roundNumber(candidateOffset, 60e9, 'halfExpand') === offsetNs) return possible[i];
    }
    if (offsetOption === 'reject') throw new RangeError('the offset does not match the time zone');
    return disambiguate(possible, zone, dt, disambiguation);
}

// ---- calendars ----

// A calendar is its identifier. 'iso8601' is here; the others are in temporal_calendar.js (`calendarOf`).

function canonicalizeCalendar(id) {
    const lower = toLowerCase(id);
    if (lower === 'iso8601') return lower;
    const c = otherCalendar(lower);
    if (c === undefined) throw new RangeError('the calendar is not known');
    return c;
}

function toCalendarIdentifier(v) {
    if (isObject(v)) {
        const s = slotGet(slots, v);
        if (s !== undefined && s.calendar !== undefined) return s.calendar;
    }
    if (typeof v !== 'string') throw new TypeError('the calendar must be a string');
    return canonicalizeCalendar(parseCalendarString(v));
}

/// GetTemporalCalendarIdentifierWithISODefault.
function calendarOfItem(item) {
    const s = slotGet(slots, item);
    if (s !== undefined && s.calendar !== undefined) return s.calendar;
    const v = item.calendar;
    return v === undefined ? 'iso8601' : toCalendarIdentifier(v);
}

function calendarMismatch() {
    return new RangeError('the two dates have different calendars');
}

/// ToMonthCode: the text of a month code that has the right form.
function toMonthCode(v) {
    v = toPrimitive(v, 'string');
    if (typeof v !== 'string') throw new TypeError('the month code must be a string');
    const n = digits(v, 1, 2);
    const leap = v.length === 4 && code(v, 3) === 76;
    if (code(v, 0) !== 77 || n < 0 || !(v.length === 3 || leap) || (n === 0 && !leap)) throw new RangeError('the month code is not valid');
    return v;
}

function toOffsetString(v) {
    v = toPrimitive(v, 'string');
    if (typeof v !== 'string') throw new TypeError('the offset must be a string');
    parseOffsetString(v);
    return v;
}

const TIME_FIELDS = ['hour', 'microsecond', 'millisecond', 'minute', 'nanosecond', 'second'];
const DATE_FIELDS = ['day', 'month', 'monthCode', 'year'];
const YEAR_MONTH_FIELDS = ['month', 'monthCode', 'year'];
const DATE_TIME_FIELDS = ['day', 'hour', 'microsecond', 'millisecond', 'minute', 'month', 'monthCode', 'nanosecond', 'second', 'year'];
const ZONED_FIELDS = ['day', 'hour', 'microsecond', 'millisecond', 'minute', 'month', 'monthCode', 'nanosecond', 'offset', 'second', 'timeZone', 'year'];
const ZONED_WITH_FIELDS = ['day', 'hour', 'microsecond', 'millisecond', 'minute', 'month', 'monthCode', 'nanosecond', 'offset', 'second', 'year'];
const NO_FIELDS = [];

/// PrepareCalendarFields. names is in the order of the code units; required is a list of names or 'partial'.
function prepareCalendarFields(calendar, object, names, required) {
    if (calendar !== 'iso8601' && includes(names, 'year') && calendarOf(calendar).eras !== undefined) {
        const all = [];
        for (let i = 0; i < names.length; i++) all[i] = names[i];
        all[all.length] = 'era';
        all[all.length] = 'eraYear';
        names = arraySort(all);
    }
    const fields = ObjectCreate(null);
    let any = false;
    for (let i = 0; i < names.length; i++) {
        const name = names[i];
        let v = object[name];
        if (v === undefined) {
            if (required === 'partial') continue;
            if (includes(required, name)) throw new TypeError('the property ' + name + ' is required');
            if (includes(TIME_FIELDS, name)) fields[name] = 0;
            continue;
        }
        any = true;
        switch (name) {
            case 'month': case 'day': v = toPositiveIntegerWithTruncation(v); break;
            case 'monthCode': v = toMonthCode(v); break;
            case 'offset': v = toOffsetString(v); break;
            case 'era': v = `${v}`; break;
            case 'timeZone': v = toTimeZoneIdentifier(v); break;
            default: v = toIntegerWithTruncation(v);
        }
        fields[name] = v;
    }
    if (required === 'partial' && !any) throw new TypeError('the object has none of the properties that this takes');
    return fields;
}

/// CalendarResolveFields for the ISO 8601 calendar. type is 'date', 'year-month' or 'month-day'.
function isoResolveFields(fields, type) {
    if (type !== 'month-day' && fields.year === undefined) throw new TypeError('the property year is required');
    if (type !== 'year-month' && fields.day === undefined) throw new TypeError('the property day is required');
    const monthCode = fields.monthCode;
    if (monthCode === undefined) {
        if (fields.month === undefined) throw new TypeError('the property month or monthCode is required');
        return;
    }
    const n = digits(monthCode, 1, 2);
    if (monthCode.length !== 3 || n < 1 || n > 12) throw new RangeError('the month code is not valid in the calendar');
    if (fields.month !== undefined && fields.month !== n) throw new RangeError('month and monthCode do not agree');
    fields.month = n;
}

function calendarDateFromFields(calendar, fields, overflow) {
    let date;
    if (calendar === 'iso8601') {
        isoResolveFields(fields, 'date');
        date = regulateISODate(fields.year, fields.month, fields.day, overflow);
    } else date = calendarOf(calendar).dateFromFields(fields, overflow);
    if (!isoDateWithinLimits(date)) throw new RangeError('the date is outside of the supported range');
    return date;
}

function calendarYearMonthFromFields(calendar, fields, overflow) {
    let date;
    if (calendar === 'iso8601') {
        isoResolveFields(fields, 'year-month');
        date = regulateISODate(fields.year, fields.month, 1, overflow);
    } else date = calendarOf(calendar).yearMonthFromFields(fields, overflow);
    if (!isoYearMonthWithinLimits(date)) throw new RangeError('the year and month are outside of the supported range');
    return date;
}

function calendarMonthDayFromFields(calendar, fields, overflow) {
    if (calendar !== 'iso8601') return calendarOf(calendar).monthDayFromFields(fields, overflow);
    isoResolveFields(fields, 'month-day');
    const date = regulateISODate(fields.year === undefined ? 1972 : fields.year, fields.month, fields.day, overflow);
    date.year = 1972;
    return date;
}

/// CalendarMergeFields: `fields` with the set fields of `additional` over them.
function calendarMergeFields(calendar, fields, additional) {
    const merged = ObjectCreate(null);
    const ignore = calendar === 'iso8601' ? null : calendarOf(calendar).fieldKeysToIgnore(additional);
    const keys = ownKeys(fields);
    for (let i = 0; i < keys.length; i++) {
        const k = keys[i];
        if (ignore === null ? (k === 'month' && additional.monthCode !== undefined) || (k === 'monthCode' && additional.month !== undefined) : includes(ignore, k)) continue;
        merged[k] = fields[k];
    }
    const more = ownKeys(additional);
    for (let i = 0; i < more.length; i++) if (additional[more[i]] !== undefined) merged[more[i]] = additional[more[i]];
    return merged;
}

/// One value of CalendarISOToDate.
function calendarGet(calendar, date, field) {
    if (calendar !== 'iso8601') return calendarOf(calendar).get(date, field);
    switch (field) {
        case 'year': return date.year;
        case 'month': return date.month;
        case 'monthCode': return 'M' + pad(date.month, 2);
        case 'day': return date.day;
        case 'dayOfWeek': return isoDayOfWeek(date);
        case 'dayOfYear': return isoDayOfYear(date);
        case 'weekOfYear': return isoWeekOfYear(date).week;
        case 'yearOfWeek': return isoWeekOfYear(date).year;
        case 'daysInWeek': return 7;
        case 'daysInMonth': return isoDaysInMonth(date.year, date.month);
        case 'daysInYear': return isLeapYear(date.year) ? 366 : 365;
        case 'monthsInYear': return 12;
        case 'inLeapYear': return isLeapYear(date.year);
    }
    return undefined;
}

/// ISODateToFields. type is 'date', 'year-month' or 'month-day'.
function isoDateToFields(calendar, date, type) {
    const fields = ObjectCreate(null);
    fields.monthCode = calendarGet(calendar, date, 'monthCode');
    if (type !== 'year-month') fields.day = calendarGet(calendar, date, 'day');
    if (type !== 'month-day') fields.year = calendarGet(calendar, date, 'year');
    return fields;
}

/// CalendarDateAdd. duration is { years, months, weeks, days }.
function calendarDateAdd(calendar, date, duration, overflow) {
    let result;
    if (calendar === 'iso8601') {
        const ym = balanceISOYearMonth(date.year + duration.years, date.month + duration.months);
        const r = regulateISODate(ym.year, ym.month, date.day, overflow);
        result = balanceISODate(r.year, r.month, r.day + duration.days + 7 * duration.weeks);
    } else result = calendarOf(calendar).dateAdd(date, duration, overflow);
    if (!isoDateWithinLimits(result)) throw new RangeError('the date is outside of the supported range');
    return result;
}

/// CalendarDateUntil: { years, months, weeks, days }.
function calendarDateUntil(calendar, one, two, largestUnit) {
    if (calendar !== 'iso8601') return calendarOf(calendar).dateUntil(one, two, largestUnit);
    const sign = -compareISODate(one, two);
    let years = 0, months = 0, weeks = 0;
    let start = one;
    if (sign !== 0 && (largestUnit === 'year' || largestUnit === 'month')) {
        // The whole months from `one` that do not go past `two`.
        months = (two.year - one.year) * 12 + two.month - one.month;
        if (sign * (one.day - two.day) > 0) months -= sign;
        if (largestUnit === 'year') {
            years = MathTrunc(months / 12);
            months -= years * 12;
        }
        const ym = balanceISOYearMonth(one.year + years, one.month + months);
        start = regulateISODate(ym.year, ym.month, one.day, 'constrain');
    }
    let days = dateDays(two) - dateDays(start);
    if (largestUnit === 'week') {
        weeks = MathTrunc(days / 7);
        days -= weeks * 7;
    }
    return { years: years + 0, months: months + 0, weeks: weeks + 0, days: days + 0 };
}

// ---- durations ----

// A duration inside is { date: { years, months, weeks, days }, time }, with the time as a BigInt of nanoseconds.

const ZERO_DATE_DURATION = { years: 0, months: 0, weeks: 0, days: 0 };

function isValidDuration(y, mo, w, d, h, mi, s, ms, us, ns) {
    let sign = 0;
    for (let i = 0; i < 10; i++) {
        const v = arguments[i];
        if (!NumberIsFinite(v)) return false;
        if (v !== 0) {
            if (sign !== 0 && (v < 0) !== (sign < 0)) return false;
            sign = v < 0 ? -1 : 1;
        }
    }
    if (MathAbs(y) >= 4294967296 || MathAbs(mo) >= 4294967296 || MathAbs(w) >= 4294967296) return false;
    return bigAbs(timeDurationOf(h, mi, s, ms, us, ns) + BigInt(d) * BIG_DAY) <= MAX_TIME_DURATION;
}

function timeDurationOf(h, mi, s, ms, us, ns) {
    return BigInt(h) * 3600000000000n + BigInt(mi) * 60000000000n + BigInt(s) * 1000000000n + BigInt(ms) * 1000000n + BigInt(us) * 1000n + BigInt(ns);
}

function checkTimeDuration(d) {
    if (bigAbs(d) > MAX_TIME_DURATION) throw new RangeError('the duration is out of range');
    return d;
}

function add24HourDays(time, days) {
    return checkTimeDuration(time + BigInt(days) * BIG_DAY);
}

/// ToInternalDurationRecord of the slots of a Duration.
function internalDuration(d) {
    return { date: { years: d.years, months: d.months, weeks: d.weeks, days: d.days }, time: timeDurationOf(d.hours, d.minutes, d.seconds, d.milliseconds, d.microseconds, d.nanoseconds) };
}

function internalDurationWith24HourDays(d) {
    return {
        date: { years: d.years, months: d.months, weeks: d.weeks, days: 0 },
        time: add24HourDays(timeDurationOf(d.hours, d.minutes, d.seconds, d.milliseconds, d.microseconds, d.nanoseconds), d.days),
    };
}

/// ToDateDurationRecordWithoutTime.
function dateDurationWithoutTime(d) {
    const internal = internalDurationWith24HourDays(d);
    return { years: d.years, months: d.months, weeks: d.weeks, days: Number(internal.time / BIG_DAY) };
}

function dateDurationSign(d) {
    return MathSign(d.years) || MathSign(d.months) || MathSign(d.weeks) || MathSign(d.days);
}

function internalDurationSign(d) {
    return dateDurationSign(d.date) || bigSign(d.time);
}

function checkDateDuration(d) {
    if (!isValidDuration(d.years, d.months, d.weeks, d.days, 0, 0, 0, 0, 0, 0)) throw new RangeError('the duration is out of range');
    return d;
}

function adjustDateDuration(d, days, weeks, months) {
    return checkDateDuration({ years: d.years, months: months === undefined ? d.months : months, weeks: weeks === undefined ? d.weeks : weeks, days });
}

function defaultLargestUnit(d) {
    for (let i = 0; i < 9; i++) if (d[DURATION_KEYS[i]] !== 0) return UNITS[i];
    return 'nanosecond';
}

/// TemporalDurationFromInternal: the ten values, for `createDuration`.
function durationFromInternal(internal, largestUnit) {
    const sign = internal.time < 0n ? -1 : 1;
    let ns = bigAbs(internal.time);
    let days = 0n, h = 0n, mi = 0n, s = 0n, ms = 0n, us = 0n;
    const rank = unitRank[largestUnit];
    if (rank <= 8) { us = ns / 1000n; ns %= 1000n; }
    if (rank <= 7) { ms = us / 1000n; us %= 1000n; }
    if (rank <= 6) { s = ms / 1000n; ms %= 1000n; }
    if (rank <= 5) { mi = s / 60n; s %= 60n; }
    if (rank <= 4) { h = mi / 60n; mi %= 60n; }
    if (rank <= 3) { days = h / 24n; h %= 24n; }
    const d = internal.date;
    return createDuration(d.years, d.months, d.weeks, d.days + sign * Number(days), sign * Number(h), sign * Number(mi), sign * Number(s),
        sign * Number(ms), sign * Number(us), sign * Number(ns));
}

function roundTimeDuration(time, increment, unit, mode) {
    return checkTimeDuration(roundBig(time, BigInt(increment) * BigInt(unitNs[unit]), mode, false));
}

function totalTimeDuration(time, unit) {
    return bigDivide(time, BigInt(unitNs[unit]));
}

function differenceTime(a, b) {
    return BigInt(timeNs(b) - timeNs(a));
}

/// DifferenceISODateTime.
function differenceISODateTime(one, two, calendar, largestUnit) {
    let time = differenceTime(one.time, two.time);
    const timeSign = bigSign(time);
    const dateSign = compareISODate(one.date, two.date);
    let adjusted = two.date;
    if (timeSign === dateSign) {
        adjusted = balanceISODate(adjusted.year, adjusted.month, adjusted.day + timeSign);
        time = add24HourDays(time, -timeSign);
    }
    const dateLargestUnit = largerUnit('day', largestUnit);
    const date = calendarDateUntil(calendar, one.date, adjusted, dateLargestUnit);
    if (largestUnit !== dateLargestUnit) {
        time = add24HourDays(time, date.days);
        date.days = 0;
    }
    return { date, time };
}

/// DifferenceZonedDateTime.
function differenceZonedDateTime(ns1, ns2, zone, calendar, largestUnit) {
    if (ns1 === ns2) return { date: ZERO_DATE_DURATION, time: 0n };
    const start = isoDateTimeFor(zone, ns1), end = isoDateTimeFor(zone, ns2);
    const sign = ns2 < ns1 ? -1 : 1;
    const maxDayCorrection = sign === 1 ? 2 : 1;
    let dayCorrection = 0;
    let time = differenceTime(start.time, end.time);
    if (bigSign(time) === -sign) dayCorrection++;
    let intermediate;
    for (;; dayCorrection++) {
        if (dayCorrection > maxDayCorrection) throw new RangeError('the time zone gives no difference of the two instants');
        intermediate = balanceISODate(end.date.year, end.date.month, end.date.day - dayCorrection * sign);
        // On the date of the start, the instant is the start: its wall time can be there twice. The correction does
        // not go past that date.
        if (compareISODate(intermediate, start.date) * sign <= 0) {
            intermediate = start.date;
            time = ns2 - ns1;
            break;
        }
        time = ns2 - epochNsFor(zone, { date: intermediate, time: start.time }, 'compatible');
        if (bigSign(time) !== -sign) break;
    }
    return { date: calendarDateUntil(calendar, start.date, intermediate, largerUnit(largestUnit, 'day')), time };
}

function epochNsOf(zone, dt) {
    return zone === undefined ? utcEpochNs(dt) : epochNsFor(zone, dt, 'compatible');
}

/// NudgeToCalendarUnit: { duration, nudgedEpochNs, didExpand, total }. originEpochNs is the instant of `dt`: a wall
/// time that the zone has twice does not say which.
function nudgeToCalendarUnit(sign, duration, originEpochNs, destEpochNs, dt, zone, calendar, increment, unit, mode) {
    const date = duration.date;
    // The date duration for `r` of the unit.
    let durationOf, r1;
    if (unit === 'year') {
        r1 = roundNumber(date.years, increment, 'trunc');
        durationOf = r => checkDateDuration({ years: r, months: 0, weeks: 0, days: 0 });
    } else if (unit === 'month') {
        r1 = roundNumber(date.months, increment, 'trunc');
        durationOf = r => adjustDateDuration(date, 0, 0, r);
    } else if (unit === 'week') {
        const weeksStart = calendarDateAdd(calendar, dt.date, adjustDateDuration(date, 0, 0), 'constrain');
        const weeksEnd = balanceISODate(weeksStart.year, weeksStart.month, weeksStart.day + date.days);
        r1 = roundNumber(date.weeks + calendarDateUntil(calendar, weeksStart, weeksEnd, 'week').weeks, increment, 'trunc');
        durationOf = r => adjustDateDuration(date, 0, r);
    } else {
        r1 = roundNumber(date.days, increment, 'trunc');
        durationOf = r => adjustDateDuration(date, r);
    }
    const epochNsAfter = d => (dateDurationSign(d) === 0 ? originEpochNs : epochNsOf(zone, { date: calendarDateAdd(calendar, dt.date, d, 'constrain'), time: dt.time }));
    let r2 = r1 + increment * sign;
    let startDuration = durationOf(r1), endDuration = durationOf(r2);
    let startEpochNs = epochNsAfter(startDuration), endEpochNs = epochNsAfter(endDuration);
    // A date that the calendar constrained can put the destination after the end: then the next window has it.
    if (bigSign(destEpochNs - endEpochNs) === sign && destEpochNs !== endEpochNs) {
        r1 = r2;
        r2 = r1 + increment * sign;
        startDuration = endDuration;
        startEpochNs = endEpochNs;
        endDuration = durationOf(r2);
        endEpochNs = epochNsAfter(endDuration);
    }
    const numerator = destEpochNs - startEpochNs, denominator = endEpochNs - startEpochNs;
    if (denominator === 0n) throw new RangeError('the calendar unit has no length at the date');
    const total = bigDivide(denominator * BigInt(r1) + numerator * BigInt(increment * sign), denominator);
    let expand;
    if (numerator === denominator) expand = true;
    else if (numerator === 0n) expand = false;
    else {
        const twice = bigAbs(numerator) * 2n, whole = bigAbs(denominator);
        expand = roundsUp(unsignedMode(mode, sign < 0), twice < whole ? -1 : twice > whole ? 1 : 0, (MathAbs(r1) / increment) % 2 === 0);
    }
    return {
        duration: { date: expand ? endDuration : startDuration, time: 0n },
        nudgedEpochNs: expand ? endEpochNs : startEpochNs,
        didExpand: expand,
        total,
    };
}

function nudgeToZonedTime(sign, duration, originEpochNs, dt, zone, calendar, increment, unit, mode) {
    const start = calendarDateAdd(calendar, dt.date, duration.date, 'constrain');
    const end = balanceISODate(start.year, start.month, start.day + sign);
    const startEpochNs = dateDurationSign(duration.date) === 0 ? originEpochNs : epochNsFor(zone, { date: start, time: dt.time }, 'compatible');
    const endEpochNs = epochNsFor(zone, { date: end, time: dt.time }, 'compatible');
    const daySpan = endEpochNs - startEpochNs;
    const unitLength = BigInt(increment) * BigInt(unitNs[unit]);
    let rounded = roundBig(duration.time, unitLength, mode, false);
    const beyond = rounded - daySpan;
    const didRoundBeyondDay = bigSign(beyond) !== -sign;
    let nudgedEpochNs;
    if (didRoundBeyondDay) {
        rounded = roundBig(beyond, unitLength, mode, false);
        nudgedEpochNs = rounded + endEpochNs;
    } else nudgedEpochNs = rounded + startEpochNs;
    return {
        duration: { date: adjustDateDuration(duration.date, duration.date.days + (didRoundBeyondDay ? sign : 0)), time: rounded },
        nudgedEpochNs,
        didExpand: didRoundBeyondDay,
    };
}

function nudgeToDayOrTime(duration, destEpochNs, largestUnit, increment, smallestUnit, mode) {
    const time = add24HourDays(duration.time, duration.date.days);
    const rounded = roundBig(time, BigInt(increment) * BigInt(unitNs[smallestUnit]), mode, false);
    const wholeDays = time / BIG_DAY, roundedWholeDays = rounded / BIG_DAY;
    const dayDelta = roundedWholeDays - wholeDays;
    const didExpand = bigSign(dayDelta) === bigSign(time);
    let days = 0, remainder = rounded;
    if (isDateUnit(largestUnit)) {
        days = Number(roundedWholeDays);
        remainder = rounded - roundedWholeDays * BIG_DAY;
    }
    return {
        duration: { date: adjustDateDuration(duration.date, days), time: checkTimeDuration(remainder) },
        nudgedEpochNs: rounded - time + destEpochNs,
        didExpand,
    };
}

function bubbleRelativeDuration(sign, duration, nudgedEpochNs, dt, zone, calendar, largestUnit, smallestUnit) {
    if (smallestUnit === largestUnit) return duration;
    for (let i = unitRank[smallestUnit] - 1; i >= unitRank[largestUnit]; i--) {
        const unit = UNITS[i];
        if (unit === 'week' && largestUnit !== 'week') continue;
        const date = duration.date;
        let endDuration;
        if (unit === 'year') endDuration = checkDateDuration({ years: date.years + sign, months: 0, weeks: 0, days: 0 });
        else if (unit === 'month') endDuration = adjustDateDuration(date, 0, 0, date.months + sign);
        else endDuration = adjustDateDuration(date, 0, date.weeks + sign);
        const end = calendarDateAdd(calendar, dt.date, endDuration, 'constrain');
        const endEpochNs = epochNsOf(zone, { date: end, time: dt.time });
        if (bigSign(nudgedEpochNs - endEpochNs) === -sign) break;
        duration = { date: endDuration, time: 0n };
    }
    return duration;
}

function roundRelativeDuration(duration, originEpochNs, destEpochNs, dt, zone, calendar, largestUnit, increment, smallestUnit, mode) {
    const irregular = isCalendarUnit(smallestUnit) || (zone !== undefined && smallestUnit === 'day');
    const sign = internalDurationSign(duration) < 0 ? -1 : 1;
    let nudge;
    if (irregular) nudge = nudgeToCalendarUnit(sign, duration, originEpochNs, destEpochNs, dt, zone, calendar, increment, smallestUnit, mode);
    else if (zone !== undefined) nudge = nudgeToZonedTime(sign, duration, originEpochNs, dt, zone, calendar, increment, smallestUnit, mode);
    else nudge = nudgeToDayOrTime(duration, destEpochNs, largestUnit, increment, smallestUnit, mode);
    duration = nudge.duration;
    if (nudge.didExpand && smallestUnit !== 'week')
        duration = bubbleRelativeDuration(sign, duration, nudge.nudgedEpochNs, dt, zone, calendar, largestUnit, largerUnit(smallestUnit, 'day'));
    return duration;
}

function totalRelativeDuration(duration, originEpochNs, destEpochNs, dt, zone, calendar, unit) {
    if (isCalendarUnit(unit) || (zone !== undefined && unit === 'day')) {
        const sign = internalDurationSign(duration) < 0 ? -1 : 1;
        return nudgeToCalendarUnit(sign, duration, originEpochNs, destEpochNs, dt, zone, calendar, 1, unit, 'trunc').total;
    }
    return totalTimeDuration(add24HourDays(duration.time, duration.date.days), unit);
}

function differenceInstant(ns1, ns2, increment, smallestUnit, mode) {
    return { date: ZERO_DATE_DURATION, time: roundTimeDuration(ns2 - ns1, increment, smallestUnit, mode) };
}

function differencePlainDateTimeWithRounding(one, two, calendar, largestUnit, increment, smallestUnit, mode) {
    if (compareISODateTime(one, two) === 0) return { date: ZERO_DATE_DURATION, time: 0n };
    if (!isoDateTimeWithinLimits(one) || !isoDateTimeWithinLimits(two)) throw new RangeError('the date and time are outside of the supported range');
    const diff = differenceISODateTime(one, two, calendar, largestUnit);
    if (smallestUnit === 'nanosecond' && increment === 1) return diff;
    return roundRelativeDuration(diff, utcEpochNs(one), utcEpochNs(two), one, undefined, calendar, largestUnit, increment, smallestUnit, mode);
}

function differencePlainDateTimeWithTotal(one, two, calendar, unit) {
    if (compareISODateTime(one, two) === 0) return 0;
    if (!isoDateTimeWithinLimits(one) || !isoDateTimeWithinLimits(two)) throw new RangeError('the date and time are outside of the supported range');
    const diff = differenceISODateTime(one, two, calendar, unit);
    if (unit === 'nanosecond') return Number(diff.time);
    return totalRelativeDuration(diff, utcEpochNs(one), utcEpochNs(two), one, undefined, calendar, unit);
}

function differenceZonedDateTimeWithRounding(ns1, ns2, zone, calendar, largestUnit, increment, smallestUnit, mode) {
    if (!isDateUnit(largestUnit)) return differenceInstant(ns1, ns2, increment, smallestUnit, mode);
    const diff = differenceZonedDateTime(ns1, ns2, zone, calendar, largestUnit);
    if (smallestUnit === 'nanosecond' && increment === 1) return diff;
    return roundRelativeDuration(diff, ns1, ns2, isoDateTimeFor(zone, ns1), zone, calendar, largestUnit, increment, smallestUnit, mode);
}

function differenceZonedDateTimeWithTotal(ns1, ns2, zone, calendar, unit) {
    if (!isDateUnit(unit)) return totalTimeDuration(ns2 - ns1, unit);
    const diff = differenceZonedDateTime(ns1, ns2, zone, calendar, unit);
    return totalRelativeDuration(diff, ns1, ns2, isoDateTimeFor(zone, ns1), zone, calendar, unit);
}

function addInstant(ns, time) {
    return checkEpochNs(ns + time);
}

/// AddZonedDateTime, for an internal duration.
function addZonedDateTime(ns, zone, calendar, duration, overflow) {
    if (dateDurationSign(duration.date) === 0) return addInstant(ns, duration.time);
    const dt = isoDateTimeFor(zone, ns);
    const intermediate = { date: calendarDateAdd(calendar, dt.date, duration.date, overflow), time: dt.time };
    if (!isoDateTimeWithinLimits(intermediate)) throw new RangeError('the date and time are outside of the supported range');
    return addInstant(epochNsFor(zone, intermediate, 'compatible'), duration.time);
}
