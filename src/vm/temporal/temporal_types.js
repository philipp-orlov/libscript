// Temporal: the classes, on the abstract operations of temporal.js. The build puts this file after that one.
//
// The slots of each object are a record in the WeakMap `slots`, with `kind` as the brand:
//   Instant { ns }, ZonedDateTime { ns, zone, calendar }, PlainDate / PlainYearMonth / PlainMonthDay { date, calendar },
//   PlainDateTime { date, time, calendar }, PlainTime { time }, Duration { years, ..., nanoseconds }.
// Each record has `calendar` (undefined for a kind without one), so that no read goes to Object.prototype.

function slotsOf(v) {
    return isObject(v) ? slotGet(slots, v) : undefined;
}

function need(self, kind) {
    const s = slotsOf(self);
    if (s === undefined || s.kind !== kind) throw new TypeError('the receiver is not a Temporal.' + kind);
    return s;
}

function make(proto, s) {
    const o = ObjectCreate(proto);
    slotSet(slots, o, s);
    return o;
}

/// The prototype for a new object: of new.target in a constructor, else the class's own.
function protoOf(newTarget, fallback) {
    if (newTarget === undefined) return fallback;
    const p = newTarget.prototype;
    return isObject(p) ? p : fallback;
}

function needNew(newTarget, name) {
    if (newTarget === undefined) throw new TypeError('Temporal.' + name + ' must be called with new');
}

/// Methods and getters of a class or a prototype, all non-enumerable as built-ins are.
function methods(target, table) {
    const keys = ownKeys(table);
    for (let i = 0; i < keys.length; i++) {
        const d = getOwnPropertyDescriptor(table, keys[i]);
        d.enumerable = false;
        defineProperty(target, keys[i], d);
    }
}

/// A getter `name` on proto that gives of(slots).
function getter(proto, kind, name, of) {
    const get = getOwnPropertyDescriptor({ get v() { return of(need(this, kind)); } }, 'v').get;
    defineProperty(get, 'name', { value: 'get ' + name, configurable: true });
    defineProperty(proto, name, { get, set: undefined, enumerable: false, configurable: true });
}

function finishClass(C, length, tag) {
    defineProperty(C, 'length', { value: length, configurable: true });
    defineProperty(C, 'prototype', { writable: false, enumerable: false, configurable: false });
    defineProperty(C.prototype, Symbol.toStringTag, { value: tag, configurable: true });
}

function noValueOf(kind) {
    return new TypeError('a Temporal.' + kind + ' has no primitive value: compare with its compare() or equals()');
}

const CALENDAR_GETTERS = ['era', 'eraYear', 'year', 'month', 'monthCode', 'day', 'dayOfWeek', 'dayOfYear', 'weekOfYear', 'yearOfWeek',
    'daysInWeek', 'daysInMonth', 'daysInYear', 'monthsInYear', 'inLeapYear'];
const YEAR_MONTH_GETTERS = ['era', 'eraYear', 'year', 'month', 'monthCode', 'daysInYear', 'daysInMonth', 'monthsInYear', 'inLeapYear'];
const TIME_GETTERS = ['hour', 'minute', 'second', 'millisecond', 'microsecond', 'nanosecond'];

function calendarGetters(proto, kind, names, dateOf) {
    for (let i = 0; i < names.length; i++) {
        const name = names[i];
        getter(proto, kind, name, s => calendarGet(s.calendar, dateOf(s), name));
    }
}

function timeGetters(proto, kind, timeOf) {
    for (let i = 0; i < 6; i++) {
        const name = TIME_GETTERS[i];
        getter(proto, kind, name, s => timeOf(s)[name]);
    }
}

function optionsOfRoundTo(roundTo, key) {
    if (roundTo === undefined) throw new TypeError('the argument is required');
    if (typeof roundTo !== 'string') return getOptionsObject(roundTo);
    const o = ObjectCreate(null);
    o[key] = roundTo;
    return o;
}

/// IsPartialTemporalObject, as a check.
function needPartial(v) {
    if (!isObject(v)) throw new TypeError('the argument must be an object');
    const s = slotGet(slots, v);
    if (s !== undefined && s.kind !== 'Instant' && s.kind !== 'Duration') throw new TypeError('the argument must not be a Temporal object');
    if (v.calendar !== undefined) throw new TypeError('the argument must not have a calendar property');
    if (v.timeZone !== undefined) throw new TypeError('the argument must not have a timeZone property');
}

/// What toLocaleString gives: Intl's text when the system has ICU, else the ISO 8601 text.
function localeText(self, kind, locales, options, plain) {
    const s = need(self, kind);
    const I = icu();
    return I === null ? plain(s) : I.toLocaleString(self, locales, options);
}

// ---- Duration ----

const DURATION_KEYS_SORTED = ['days', 'hours', 'microseconds', 'milliseconds', 'minutes', 'months', 'nanoseconds', 'seconds', 'weeks', 'years'];

/// The slots of a Duration for the ten values, or a RangeError.
function createDuration(y, mo, w, d, h, mi, s, ms, us, ns) {
    if (!isValidDuration(y, mo, w, d, h, mi, s, ms, us, ns)) throw new RangeError('the duration is not valid');
    return {
        kind: 'Duration', calendar: undefined, years: y + 0, months: mo + 0, weeks: w + 0, days: d + 0, hours: h + 0, minutes: mi + 0, seconds: s + 0,
        milliseconds: ms + 0, microseconds: us + 0, nanoseconds: ns + 0,
    };
}

function durationObject(s, newTarget) {
    return make(protoOf(newTarget, DurationProto), s);
}

function zeroDuration() {
    return durationObject(createDuration(0, 0, 0, 0, 0, 0, 0, 0, 0, 0));
}

function negatedDuration(d) {
    return createDuration(-d.years, -d.months, -d.weeks, -d.days, -d.hours, -d.minutes, -d.seconds, -d.milliseconds, -d.microseconds, -d.nanoseconds);
}

function durationSign(d) {
    for (let i = 0; i < 10; i++) {
        const v = d[DURATION_KEYS[i]];
        if (v !== 0) return v < 0 ? -1 : 1;
    }
    return 0;
}

/// ToTemporalPartialDurationRecord: the values that the object has.
function partialDuration(item) {
    if (!isObject(item)) throw new TypeError('the duration must be an object');
    const r = ObjectCreate(null);
    let any = false;
    for (let i = 0; i < 10; i++) {
        const key = DURATION_KEYS_SORTED[i];
        const v = item[key];
        if (v === undefined) continue;
        r[key] = toIntegerIfIntegral(v);
        any = true;
    }
    if (!any) throw new TypeError('the object has none of the properties of a duration');
    return r;
}

/// ToTemporalDuration: the slots of a Duration.
function toDuration(item) {
    if (isObject(item)) {
        const s = slotGet(slots, item);
        if (s !== undefined && s.kind === 'Duration') return s;
        const r = partialDuration(item);
        const or0 = v => (v === undefined ? 0 : v);
        return createDuration(or0(r.years), or0(r.months), or0(r.weeks), or0(r.days), or0(r.hours), or0(r.minutes), or0(r.seconds),
            or0(r.milliseconds), or0(r.microseconds), or0(r.nanoseconds));
    }
    if (typeof item !== 'string') throw new TypeError('the duration must be a string or an object');
    const v = parseDurationString(item);
    return createDuration(v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7], v[8], v[9]);
}

/// The Duration of a difference: negated for since().
function differenceResult(internal, largestUnit, since) {
    const d = durationFromInternal(internal, largestUnit);
    return durationObject(since ? negatedDuration(d) : d);
}

function integerText(n) {
    return bigToString(BigInt(n));
}

function durationText(d, precision) {
    let date = '', time = '';
    if (d.years !== 0) date += integerText(MathAbs(d.years)) + 'Y';
    if (d.months !== 0) date += integerText(MathAbs(d.months)) + 'M';
    if (d.weeks !== 0) date += integerText(MathAbs(d.weeks)) + 'W';
    if (d.days !== 0) date += integerText(MathAbs(d.days)) + 'D';
    if (d.hours !== 0) time += integerText(MathAbs(d.hours)) + 'H';
    if (d.minutes !== 0) time += integerText(MathAbs(d.minutes)) + 'M';
    const seconds = bigAbs(timeDurationOf(0, 0, d.seconds, d.milliseconds, d.microseconds, d.nanoseconds));
    if (seconds !== 0n || unitRank[defaultLargestUnit(d)] >= 6 || precision !== 'auto')
        time += bigToString(seconds / 1000000000n) + fractionText(Number(seconds % 1000000000n), precision) + 'S';
    return (durationSign(d) < 0 ? '-' : '') + 'P' + date + (time === '' ? '' : 'T' + time);
}

/// GetTemporalRelativeToOption: { plain: { date, calendar } or undefined, zoned: { ns, zone, calendar } or undefined }.
function getRelativeToOption(options) {
    const value = options.relativeTo;
    if (value === undefined) return { plain: undefined, zoned: undefined };
    let behavior = 'option', matchMinutes = false;
    let date, time, zone, calendar, offsetNs;
    if (isObject(value)) {
        const s = slotGet(slots, value);
        if (s !== undefined) {
            if (s.kind === 'ZonedDateTime') return { plain: undefined, zoned: s };
            if (s.kind === 'PlainDate') return { plain: s, zoned: undefined };
            if (s.kind === 'PlainDateTime') {
                if (!isoDateWithinLimits(s.date)) throw new RangeError('the date is outside of the supported range');
                return { plain: s, zoned: undefined };
            }
        }
        calendar = calendarOfItem(value);
        const fields = prepareCalendarFields(calendar, value, ZONED_FIELDS, NO_FIELDS);
        const r = interpretDateTimeFields(calendar, fields, 'constrain');
        date = r.date;
        time = r.time;
        zone = fields.timeZone;
        if (fields.offset === undefined) behavior = 'wall';
        else offsetNs = parseOffsetString(fields.offset);
    } else {
        if (typeof value !== 'string') throw new TypeError('relativeTo must be a string or an object');
        const r = parseDateTime(value);
        if (r === null || (r.z && r.zone === undefined)) throw invalidString(value, 'date and time');
        if (r.zone !== undefined) {
            zone = zoneOfIdentifier(r.zone);
            if (r.z) behavior = 'exact';
            else if (r.offsetNs === undefined) behavior = 'wall';
            matchMinutes = !r.offsetSeconds;
        }
        offsetNs = r.offsetNs;
        calendar = canonicalizeCalendar(r.calendar === undefined ? 'iso8601' : r.calendar);
        date = { year: r.year, month: r.month, day: r.day };
        time = r.time;
    }
    if (zone === undefined) {
        if (!isoDateWithinLimits(date)) throw new RangeError('the date is outside of the supported range');
        return { plain: { date, calendar }, zoned: undefined };
    }
    const ns = interpretOffset(date, time, behavior, behavior === 'option' ? offsetNs : 0, zone, 'compatible', 'reject', matchMinutes);
    return { plain: undefined, zoned: { ns, zone, calendar } };
}

function Duration(years, months, weeks, days, hours, minutes, seconds, milliseconds, microseconds, nanoseconds) {
    needNew(new.target, 'Duration');
    const of = v => (v === undefined ? 0 : toIntegerIfIntegral(v));
    const y = of(years), mo = of(months), w = of(weeks), d = of(days), h = of(hours), mi = of(minutes), s = of(seconds);
    const ms = of(milliseconds), us = of(microseconds), ns = of(nanoseconds);
    return durationObject(createDuration(y, mo, w, d, h, mi, s, ms, us, ns), new.target);
}
const DurationProto = Duration.prototype;
finishClass(Duration, 0, 'Temporal.Duration');

/// AddDurations.
function addDurations(self, other, sign) {
    const d = need(self, 'Duration');
    let o = toDuration(other);
    if (sign < 0) o = negatedDuration(o);
    const largestUnit = largerUnit(defaultLargestUnit(d), defaultLargestUnit(o));
    if (isCalendarUnit(largestUnit)) throw new RangeError('durations with years, months or weeks cannot be added without a date');
    const time = checkTimeDuration(internalDurationWith24HourDays(d).time + internalDurationWith24HourDays(o).time);
    return durationObject(durationFromInternal({ date: ZERO_DATE_DURATION, time }, largestUnit));
}

methods(Duration, {
    from(item) {
        const s = toDuration(item);
        return durationObject(createDuration(s.years, s.months, s.weeks, s.days, s.hours, s.minutes, s.seconds, s.milliseconds, s.microseconds, s.nanoseconds));
    },
    compare(one, two, options = undefined) {
        const a = toDuration(one), b = toDuration(two);
        const relativeTo = getRelativeToOption(getOptionsObject(options));
        let same = true;
        for (let i = 0; i < 10; i++) if (a[DURATION_KEYS[i]] !== b[DURATION_KEYS[i]]) same = false;
        if (same) return 0;
        const unit1 = defaultLargestUnit(a), unit2 = defaultLargestUnit(b);
        const d1 = internalDuration(a), d2 = internalDuration(b);
        const zoned = relativeTo.zoned, plain = relativeTo.plain;
        if (zoned !== undefined && (isDateUnit(unit1) || isDateUnit(unit2))) {
            const after1 = addZonedDateTime(zoned.ns, zoned.zone, zoned.calendar, d1, 'constrain');
            const after2 = addZonedDateTime(zoned.ns, zoned.zone, zoned.calendar, d2, 'constrain');
            return after1 < after2 ? -1 : after1 > after2 ? 1 : 0;
        }
        let days1 = d1.date.days, days2 = d2.date.days;
        if (isCalendarUnit(unit1) || isCalendarUnit(unit2)) {
            if (plain === undefined) throw new RangeError('durations with years, months or weeks need relativeTo to be compared');
            const daysOf = date => {
                const ymw = adjustDateDuration(date, 0);
                if (dateDurationSign(ymw) === 0) return date.days;
                return date.days + dateDays(calendarDateAdd(plain.calendar, plain.date, ymw, 'constrain')) - dateDays(plain.date);
            };
            days1 = daysOf(d1.date);
            days2 = daysOf(d2.date);
        }
        const t1 = add24HourDays(d1.time, days1), t2 = add24HourDays(d2.time, days2);
        return t1 < t2 ? -1 : t1 > t2 ? 1 : 0;
    },
});
for (let i = 0; i < 10; i++) {
    const key = DURATION_KEYS[i];
    getter(DurationProto, 'Duration', key, s => s[key]);
}
getter(DurationProto, 'Duration', 'sign', durationSign);
getter(DurationProto, 'Duration', 'blank', s => durationSign(s) === 0);
methods(DurationProto, {
    with(temporalDurationLike) {
        const d = need(this, 'Duration');
        const p = partialDuration(temporalDurationLike);
        const of = key => (p[key] === undefined ? d[key] : p[key]);
        return durationObject(createDuration(of('years'), of('months'), of('weeks'), of('days'), of('hours'), of('minutes'), of('seconds'),
            of('milliseconds'), of('microseconds'), of('nanoseconds')));
    },
    negated() {
        return durationObject(negatedDuration(need(this, 'Duration')));
    },
    abs() {
        const d = need(this, 'Duration');
        return durationObject(durationSign(d) < 0 ? negatedDuration(d) : negatedDuration(negatedDuration(d)));
    },
    add(other) {
        return addDurations(this, other, 1);
    },
    subtract(other) {
        return addDurations(this, other, -1);
    },
    round(roundTo) {
        const d = need(this, 'Duration');
        const options = optionsOfRoundTo(roundTo, 'smallestUnit');
        let smallestUnitPresent = true, largestUnitPresent = true;
        let largestUnit = getUnitOption(options, 'largestUnit', undefined);
        const relativeTo = getRelativeToOption(options);
        const increment = getRoundingIncrementOption(options);
        const mode = getRoundingModeOption(options, 'halfExpand');
        let smallestUnit = getUnitOption(options, 'smallestUnit', undefined);
        validateUnit(smallestUnit, 'datetime');
        if (smallestUnit === undefined) {
            smallestUnitPresent = false;
            smallestUnit = 'nanosecond';
        }
        const existingLargestUnit = defaultLargestUnit(d);
        const defaultLargest = largerUnit(existingLargestUnit, smallestUnit);
        if (largestUnit === undefined) {
            largestUnitPresent = false;
            largestUnit = defaultLargest;
        } else if (largestUnit === 'auto') largestUnit = defaultLargest;
        if (!smallestUnitPresent && !largestUnitPresent) throw new RangeError('smallestUnit or largestUnit is required');
        if (largerUnit(largestUnit, smallestUnit) !== largestUnit) throw new RangeError('largestUnit must not be smaller than smallestUnit');
        const maximum = maximumRoundingIncrement(smallestUnit);
        if (maximum !== undefined) validateRoundingIncrement(increment, maximum, false);
        if (increment > 1 && largestUnit !== smallestUnit && isDateUnit(smallestUnit))
            throw new RangeError('a rounding increment for a date unit needs largestUnit to be the same unit');
        const zoned = relativeTo.zoned, plain = relativeTo.plain;
        if (zoned !== undefined) {
            const target = addZonedDateTime(zoned.ns, zoned.zone, zoned.calendar, internalDuration(d), 'constrain');
            const internal = differenceZonedDateTimeWithRounding(zoned.ns, target, zoned.zone, zoned.calendar, largestUnit, increment, smallestUnit, mode);
            return durationObject(durationFromInternal(internal, isDateUnit(largestUnit) ? 'hour' : largestUnit));
        }
        if (plain !== undefined) {
            const internal = internalDurationWith24HourDays(d);
            const targetTime = addTime(MIDNIGHT, internal.time);
            const targetDate = calendarDateAdd(plain.calendar, plain.date, adjustDateDuration(internal.date, targetTime.days), 'constrain');
            const rounded = differencePlainDateTimeWithRounding({ date: plain.date, time: MIDNIGHT }, { date: targetDate, time: targetTime.time },
                plain.calendar, largestUnit, increment, smallestUnit, mode);
            return durationObject(durationFromInternal(rounded, largestUnit));
        }
        if (isCalendarUnit(existingLargestUnit) || isCalendarUnit(largestUnit))
            throw new RangeError('durations with years, months or weeks need relativeTo to be rounded');
        const internal = internalDurationWith24HourDays(d);
        const time = roundTimeDuration(internal.time, increment, smallestUnit, mode);
        return durationObject(durationFromInternal({ date: ZERO_DATE_DURATION, time }, largestUnit));
    },
    total(totalOf) {
        const d = need(this, 'Duration');
        const options = optionsOfRoundTo(totalOf, 'unit');
        const relativeTo = getRelativeToOption(options);
        const unit = getUnitOption(options, 'unit', REQUIRED);
        validateUnit(unit, 'datetime');
        const zoned = relativeTo.zoned, plain = relativeTo.plain;
        if (zoned !== undefined) {
            const target = addZonedDateTime(zoned.ns, zoned.zone, zoned.calendar, internalDuration(d), 'constrain');
            return differenceZonedDateTimeWithTotal(zoned.ns, target, zoned.zone, zoned.calendar, unit);
        }
        if (plain !== undefined) {
            const internal = internalDurationWith24HourDays(d);
            const targetTime = addTime(MIDNIGHT, internal.time);
            const targetDate = calendarDateAdd(plain.calendar, plain.date, adjustDateDuration(internal.date, targetTime.days), 'constrain');
            return differencePlainDateTimeWithTotal({ date: plain.date, time: MIDNIGHT }, { date: targetDate, time: targetTime.time }, plain.calendar, unit);
        }
        if (isCalendarUnit(defaultLargestUnit(d)) || isCalendarUnit(unit))
            throw new RangeError('durations with years, months or weeks need relativeTo for a total');
        return totalTimeDuration(internalDurationWith24HourDays(d).time, unit);
    },
    toString(options = undefined) {
        const d = need(this, 'Duration');
        options = getOptionsObject(options);
        const digits = getFractionalSecondDigitsOption(options);
        const mode = getRoundingModeOption(options, 'trunc');
        const smallestUnit = getUnitOption(options, 'smallestUnit', undefined);
        validateUnit(smallestUnit, 'time');
        if (smallestUnit === 'hour' || smallestUnit === 'minute') throw new RangeError('smallestUnit must be a second or smaller');
        const p = secondsPrecision(smallestUnit, digits);
        if (p.unit === 'nanosecond' && p.increment === 1) return durationText(d, p.precision);
        const internal = internalDuration(d);
        const time = roundTimeDuration(internal.time, p.increment, p.unit, mode);
        return durationText(durationFromInternal({ date: internal.date, time }, largerUnit(defaultLargestUnit(d), 'second')), p.precision);
    },
    toJSON() {
        return durationText(need(this, 'Duration'), 'auto');
    },
    toLocaleString(locales = undefined, options = undefined) {
        return localeText(this, 'Duration', locales, options, s => durationText(s, 'auto'));
    },
    valueOf() {
        throw noValueOf('Duration');
    },
});

// ---- Instant ----

function instantObject(ns, newTarget) {
    return make(protoOf(newTarget, InstantProto), { kind: 'Instant', calendar: undefined, ns });
}

/// ToTemporalInstant: the epoch nanoseconds.
function toInstant(item) {
    if (isObject(item)) {
        const s = slotGet(slots, item);
        if (s !== undefined && (s.kind === 'Instant' || s.kind === 'ZonedDateTime')) return s.ns;
        item = toPrimitive(item, 'string');
    }
    if (typeof item !== 'string') throw new TypeError('the instant must be a string, a Temporal.Instant or a Temporal.ZonedDateTime');
    const r = parseInstantString(item);
    return checkEpochNs(utcEpochNs({ date: r, time: r.time }) - BigInt(r.z ? 0 : r.offsetNs));
}

function instantText(ns, zone, precision) {
    const offset = zone === undefined ? 0 : offsetNsFor(zone, ns);
    return isoDateTimeText(isoDateTimeOfNs(ns, offset), 'iso8601', precision, 'never') + (zone === undefined ? 'Z' : roundedOffsetText(offset));
}

function Instant(epochNanoseconds) {
    needNew(new.target, 'Instant');
    return instantObject(checkEpochNs(toBigInt(epochNanoseconds)), new.target);
}
const InstantProto = Instant.prototype;
finishClass(Instant, 1, 'Temporal.Instant');

function addDurationToInstant(self, like, sign) {
    const s = need(self, 'Instant');
    let d = toDuration(like);
    if (sign < 0) d = negatedDuration(d);
    if (isDateUnit(defaultLargestUnit(d))) throw new RangeError('an instant takes no years, months, weeks or days');
    return instantObject(addInstant(s.ns, internalDurationWith24HourDays(d).time));
}

function differenceInstants(self, other, options, since) {
    const s = need(self, 'Instant');
    const o = toInstant(other);
    const st = getDifferenceSettings(since, getOptionsObject(options), 'time', NO_FIELDS, 'nanosecond', 'second');
    return differenceResult(differenceInstant(s.ns, o, st.increment, st.smallestUnit, st.roundingMode), st.largestUnit, since);
}

methods(Instant, {
    from(item) {
        return instantObject(toInstant(item));
    },
    fromEpochMilliseconds(epochMilliseconds) {
        const n = +epochMilliseconds;
        if (!NumberIsInteger(n)) throw new RangeError('the epoch milliseconds must be an integer');
        return instantObject(checkEpochNs(BigInt(n) * 1000000n));
    },
    fromEpochNanoseconds(epochNanoseconds) {
        return instantObject(checkEpochNs(toBigInt(epochNanoseconds)));
    },
    compare(one, two) {
        const a = toInstant(one), b = toInstant(two);
        return a < b ? -1 : a > b ? 1 : 0;
    },
});
getter(InstantProto, 'Instant', 'epochMilliseconds', s => Number(bigFloorDiv(s.ns, 1000000n)));
getter(InstantProto, 'Instant', 'epochNanoseconds', s => s.ns);
methods(InstantProto, {
    add(temporalDurationLike) {
        return addDurationToInstant(this, temporalDurationLike, 1);
    },
    subtract(temporalDurationLike) {
        return addDurationToInstant(this, temporalDurationLike, -1);
    },
    until(other, options = undefined) {
        return differenceInstants(this, other, options, false);
    },
    since(other, options = undefined) {
        return differenceInstants(this, other, options, true);
    },
    round(roundTo) {
        const s = need(this, 'Instant');
        const options = optionsOfRoundTo(roundTo, 'smallestUnit');
        const increment = getRoundingIncrementOption(options);
        const mode = getRoundingModeOption(options, 'halfExpand');
        const smallestUnit = getUnitOption(options, 'smallestUnit', REQUIRED);
        validateUnit(smallestUnit, 'time');
        validateRoundingIncrement(increment, NS_DAY / unitNs[smallestUnit], true);
        return instantObject(roundBig(s.ns, BigInt(increment * unitNs[smallestUnit]), mode, true));
    },
    equals(other) {
        const s = need(this, 'Instant');
        return s.ns === toInstant(other);
    },
    toString(options = undefined) {
        const s = need(this, 'Instant');
        options = getOptionsObject(options);
        const digits = getFractionalSecondDigitsOption(options);
        const mode = getRoundingModeOption(options, 'trunc');
        const smallestUnit = getUnitOption(options, 'smallestUnit', undefined);
        let zone = options.timeZone;
        validateUnit(smallestUnit, 'time');
        if (smallestUnit === 'hour') throw new RangeError('smallestUnit must be a minute or smaller');
        if (zone !== undefined) zone = toTimeZoneIdentifier(zone);
        const p = secondsPrecision(smallestUnit, digits);
        return instantText(roundBig(s.ns, BigInt(p.increment * unitNs[p.unit]), mode, true), zone, p.precision);
    },
    toJSON() {
        return instantText(need(this, 'Instant').ns, undefined, 'auto');
    },
    toLocaleString(locales = undefined, options = undefined) {
        return localeText(this, 'Instant', locales, options, s => instantText(s.ns, undefined, 'auto'));
    },
    valueOf() {
        throw noValueOf('Instant');
    },
    toZonedDateTimeISO(timeZone) {
        const s = need(this, 'Instant');
        return zonedObject(s.ns, toTimeZoneIdentifier(timeZone), 'iso8601');
    },
});

// ---- PlainTime ----

function timeObject(time, newTarget) {
    return make(protoOf(newTarget, PlainTimeProto), { kind: 'PlainTime', calendar: undefined, time });
}

/// ToTemporalTimeRecord: the six values, undefined for one that the object does not have when `partial`.
function toTimeRecord(item, partial) {
    const r = { hour: undefined, minute: undefined, second: undefined, millisecond: undefined, microsecond: undefined, nanosecond: undefined };
    let any = false;
    for (let i = 0; i < 6; i++) {
        const v = item[TIME_FIELDS[i]];
        if (v !== undefined) {
            r[TIME_FIELDS[i]] = toIntegerWithTruncation(v);
            any = true;
        } else if (!partial) r[TIME_FIELDS[i]] = 0;
    }
    if (!any) throw new TypeError('the object has none of the properties of a time');
    return r;
}

/// ToTemporalTime: the time of day.
function toTime(item, options) {
    if (isObject(item)) {
        const s = slotGet(slots, item);
        if (s !== undefined && (s.kind === 'PlainTime' || s.kind === 'PlainDateTime' || s.kind === 'ZonedDateTime')) {
            const time = s.kind === 'ZonedDateTime' ? isoDateTimeFor(s.zone, s.ns).time : s.time;
            getOverflowOption(getOptionsObject(options));
            return time;
        }
        const r = toTimeRecord(item, false);
        const overflow = getOverflowOption(getOptionsObject(options));
        return regulateTime(r.hour, r.minute, r.second, r.millisecond, r.microsecond, r.nanosecond, overflow);
    }
    if (typeof item !== 'string') throw new TypeError('the time must be a string or an object');
    const r = parseTimeString(item);
    getOverflowOption(getOptionsObject(options));
    return r.time;
}

function PlainTime(hour, minute, second, millisecond, microsecond, nanosecond) {
    needNew(new.target, 'PlainTime');
    const of = v => (v === undefined ? 0 : toIntegerWithTruncation(v));
    const h = of(hour), mi = of(minute), s = of(second), ms = of(millisecond), us = of(microsecond), ns = of(nanosecond);
    return timeObject(regulateTime(h, mi, s, ms, us, ns, 'reject'), new.target);
}
const PlainTimeProto = PlainTime.prototype;
finishClass(PlainTime, 0, 'Temporal.PlainTime');

function addDurationToTime(self, like, sign) {
    const s = need(self, 'PlainTime');
    let d = toDuration(like);
    if (sign < 0) d = negatedDuration(d);
    return timeObject(addTime(s.time, internalDurationWith24HourDays(d).time).time);
}

function differenceTimes(self, other, options, since) {
    const s = need(self, 'PlainTime');
    const o = toTime(other);
    const st = getDifferenceSettings(since, getOptionsObject(options), 'time', NO_FIELDS, 'nanosecond', 'hour');
    const time = roundTimeDuration(differenceTime(s.time, o), st.increment, st.smallestUnit, st.roundingMode);
    return differenceResult({ date: ZERO_DATE_DURATION, time }, st.largestUnit, since);
}

/// The options of toString for a time: { precision, unit, increment, mode }.
function timeStringOptions(options) {
    const digits = getFractionalSecondDigitsOption(options);
    const mode = getRoundingModeOption(options, 'trunc');
    const smallestUnit = getUnitOption(options, 'smallestUnit', undefined);
    validateUnit(smallestUnit, 'time');
    if (smallestUnit === 'hour') throw new RangeError('smallestUnit must be a minute or smaller');
    const p = secondsPrecision(smallestUnit, digits);
    p.mode = mode;
    return p;
}

methods(PlainTime, {
    from(item, options = undefined) {
        return timeObject(toTime(item, options));
    },
    compare(one, two) {
        const a = toTime(one), b = toTime(two);
        return compareTime(a, b);
    },
});
timeGetters(PlainTimeProto, 'PlainTime', s => s.time);
methods(PlainTimeProto, {
    add(temporalDurationLike) {
        return addDurationToTime(this, temporalDurationLike, 1);
    },
    subtract(temporalDurationLike) {
        return addDurationToTime(this, temporalDurationLike, -1);
    },
    with(temporalTimeLike, options = undefined) {
        const s = need(this, 'PlainTime');
        needPartial(temporalTimeLike);
        const p = toTimeRecord(temporalTimeLike, true);
        const of = key => (p[key] === undefined ? s.time[key] : p[key]);
        const overflow = getOverflowOption(getOptionsObject(options));
        return timeObject(regulateTime(of('hour'), of('minute'), of('second'), of('millisecond'), of('microsecond'), of('nanosecond'), overflow));
    },
    until(other, options = undefined) {
        return differenceTimes(this, other, options, false);
    },
    since(other, options = undefined) {
        return differenceTimes(this, other, options, true);
    },
    round(roundTo) {
        const s = need(this, 'PlainTime');
        const options = optionsOfRoundTo(roundTo, 'smallestUnit');
        const increment = getRoundingIncrementOption(options);
        const mode = getRoundingModeOption(options, 'halfExpand');
        const smallestUnit = getUnitOption(options, 'smallestUnit', REQUIRED);
        validateUnit(smallestUnit, 'time');
        validateRoundingIncrement(increment, maximumRoundingIncrement(smallestUnit), false);
        return timeObject(roundTime(s.time, increment, smallestUnit, mode).time);
    },
    equals(other) {
        const s = need(this, 'PlainTime');
        return compareTime(s.time, toTime(other)) === 0;
    },
    toString(options = undefined) {
        const s = need(this, 'PlainTime');
        const p = timeStringOptions(getOptionsObject(options));
        return timeText(roundTime(s.time, p.increment, p.unit, p.mode).time, p.precision);
    },
    toLocaleString(locales = undefined, options = undefined) {
        return localeText(this, 'PlainTime', locales, options, s => timeText(s.time, 'auto'));
    },
    toJSON() {
        return timeText(need(this, 'PlainTime').time, 'auto');
    },
    valueOf() {
        throw noValueOf('PlainTime');
    },
});

// ---- PlainDate ----

function dateObject(date, calendar, newTarget) {
    if (!isoDateWithinLimits(date)) throw new RangeError('the date is outside of the supported range');
    return make(protoOf(newTarget, PlainDateProto), { kind: 'PlainDate', calendar, date });
}

/// The calendar argument of a constructor.
function calendarArgument(calendar) {
    if (calendar === undefined) return 'iso8601';
    if (typeof calendar !== 'string') throw new TypeError('the calendar must be a string');
    return canonicalizeCalendar(calendar);
}

/// ToTemporalDate: { date, calendar }.
function toDate(item, options) {
    if (isObject(item)) {
        const s = slotGet(slots, item);
        if (s !== undefined && (s.kind === 'PlainDate' || s.kind === 'PlainDateTime' || s.kind === 'ZonedDateTime')) {
            const date = s.kind === 'ZonedDateTime' ? isoDateTimeFor(s.zone, s.ns).date : s.date;
            getOverflowOption(getOptionsObject(options));
            return { date, calendar: s.calendar };
        }
        const calendar = calendarOfItem(item);
        const fields = prepareCalendarFields(calendar, item, DATE_FIELDS, NO_FIELDS);
        const overflow = getOverflowOption(getOptionsObject(options));
        return { date: calendarDateFromFields(calendar, fields, overflow), calendar };
    }
    if (typeof item !== 'string') throw new TypeError('the date must be a string or an object');
    const r = parsePlainDateTimeString(item);
    const calendar = canonicalizeCalendar(r.calendar === undefined ? 'iso8601' : r.calendar);
    getOverflowOption(getOptionsObject(options));
    const date = { year: r.year, month: r.month, day: r.day };
    if (!isoDateWithinLimits(date)) throw new RangeError('the date is outside of the supported range');
    return { date, calendar };
}

function PlainDate(isoYear, isoMonth, isoDay, calendar) {
    needNew(new.target, 'PlainDate');
    const y = toIntegerWithTruncation(isoYear), m = toIntegerWithTruncation(isoMonth), d = toIntegerWithTruncation(isoDay);
    calendar = calendarArgument(calendar);
    if (!isValidISODate(y, m, d)) throw new RangeError('the date is not valid');
    return dateObject({ year: y, month: m, day: d }, calendar, new.target);
}
const PlainDateProto = PlainDate.prototype;
finishClass(PlainDate, 3, 'Temporal.PlainDate');

function addDurationToDate(self, like, options, sign) {
    const s = need(self, 'PlainDate');
    let d = toDuration(like);
    if (sign < 0) d = negatedDuration(d);
    const duration = dateDurationWithoutTime(d);
    const overflow = getOverflowOption(getOptionsObject(options));
    return dateObject(calendarDateAdd(s.calendar, s.date, duration, overflow), s.calendar);
}

function differenceDates(self, other, options, since) {
    const s = need(self, 'PlainDate');
    const o = toDate(other);
    if (s.calendar !== o.calendar) throw calendarMismatch();
    const st = getDifferenceSettings(since, getOptionsObject(options), 'date', NO_FIELDS, 'day', 'day');
    if (compareISODate(s.date, o.date) === 0) return zeroDuration();
    let duration = { date: calendarDateUntil(s.calendar, s.date, o.date, st.largestUnit), time: 0n };
    if (st.smallestUnit !== 'day' || st.increment !== 1) {
        duration = roundRelativeDuration(duration, 0n, utcEpochNs({ date: o.date, time: MIDNIGHT }), { date: s.date, time: MIDNIGHT }, undefined, s.calendar,
            st.largestUnit, st.increment, st.smallestUnit, st.roundingMode);
    }
    return differenceResult(duration, 'day', since);
}

/// The time zone and the time of the argument of toZonedDateTime of a date: the epoch nanoseconds.
function dateInZone(date, item) {
    let zone, time;
    if (isObject(item)) {
        const zoneLike = item.timeZone;
        if (zoneLike === undefined) zone = toTimeZoneIdentifier(item);
        else {
            zone = toTimeZoneIdentifier(zoneLike);
            time = item.plainTime;
        }
    } else zone = toTimeZoneIdentifier(item);
    if (time === undefined) return { ns: startOfDay(zone, date), zone };
    const dt = { date, time: toTime(time) };
    if (!isoDateTimeWithinLimits(dt)) throw new RangeError('the date and time are outside of the supported range');
    return { ns: epochNsFor(zone, dt, 'compatible'), zone };
}

methods(PlainDate, {
    from(item, options = undefined) {
        const r = toDate(item, options);
        return dateObject(r.date, r.calendar);
    },
    compare(one, two) {
        const a = toDate(one), b = toDate(two);
        return compareISODate(a.date, b.date);
    },
});
getter(PlainDateProto, 'PlainDate', 'calendarId', s => s.calendar);
calendarGetters(PlainDateProto, 'PlainDate', CALENDAR_GETTERS, s => s.date);
methods(PlainDateProto, {
    toPlainYearMonth() {
        const s = need(this, 'PlainDate');
        const fields = isoDateToFields(s.calendar, s.date, 'date');
        return yearMonthObject(calendarYearMonthFromFields(s.calendar, fields, 'constrain'), s.calendar);
    },
    toPlainMonthDay() {
        const s = need(this, 'PlainDate');
        const fields = isoDateToFields(s.calendar, s.date, 'date');
        return monthDayObject(calendarMonthDayFromFields(s.calendar, fields, 'constrain'), s.calendar);
    },
    add(temporalDurationLike, options = undefined) {
        return addDurationToDate(this, temporalDurationLike, options, 1);
    },
    subtract(temporalDurationLike, options = undefined) {
        return addDurationToDate(this, temporalDurationLike, options, -1);
    },
    with(temporalDateLike, options = undefined) {
        const s = need(this, 'PlainDate');
        needPartial(temporalDateLike);
        let fields = isoDateToFields(s.calendar, s.date, 'date');
        const partial = prepareCalendarFields(s.calendar, temporalDateLike, DATE_FIELDS, 'partial');
        fields = calendarMergeFields(s.calendar, fields, partial);
        const overflow = getOverflowOption(getOptionsObject(options));
        return dateObject(calendarDateFromFields(s.calendar, fields, overflow), s.calendar);
    },
    withCalendar(calendarLike) {
        const s = need(this, 'PlainDate');
        return dateObject(s.date, toCalendarIdentifier(calendarLike));
    },
    until(other, options = undefined) {
        return differenceDates(this, other, options, false);
    },
    since(other, options = undefined) {
        return differenceDates(this, other, options, true);
    },
    equals(other) {
        const s = need(this, 'PlainDate');
        const o = toDate(other);
        return compareISODate(s.date, o.date) === 0 && s.calendar === o.calendar;
    },
    toPlainDateTime(temporalTime = undefined) {
        const s = need(this, 'PlainDate');
        return dateTimeObject(s.date, temporalTime === undefined ? MIDNIGHT : toTime(temporalTime), s.calendar);
    },
    toZonedDateTime(item) {
        const s = need(this, 'PlainDate');
        const r = dateInZone(s.date, item);
        return zonedObject(r.ns, r.zone, s.calendar);
    },
    toString(options = undefined) {
        const s = need(this, 'PlainDate');
        const show = getShowCalendarOption(getOptionsObject(options));
        return dateText(s.date) + calendarAnnotation(s.calendar, show);
    },
    toLocaleString(locales = undefined, options = undefined) {
        return localeText(this, 'PlainDate', locales, options, s => dateText(s.date) + calendarAnnotation(s.calendar, 'auto'));
    },
    toJSON() {
        const s = need(this, 'PlainDate');
        return dateText(s.date) + calendarAnnotation(s.calendar, 'auto');
    },
    valueOf() {
        throw noValueOf('PlainDate');
    },
});

// ---- PlainDateTime ----

function dateTimeObject(date, time, calendar, newTarget) {
    if (!isoDateTimeWithinLimits({ date, time })) throw new RangeError('the date and time are outside of the supported range');
    return make(protoOf(newTarget, PlainDateTimeProto), { kind: 'PlainDateTime', calendar, date, time });
}

/// InterpretTemporalDateTimeFields: { date, time }.
function interpretDateTimeFields(calendar, fields, overflow) {
    const date = calendarDateFromFields(calendar, fields, overflow);
    return { date, time: regulateTime(fields.hour, fields.minute, fields.second, fields.millisecond, fields.microsecond, fields.nanosecond, overflow) };
}

/// ToTemporalDateTime: { date, time, calendar }.
function toDateTime(item, options) {
    if (isObject(item)) {
        const s = slotGet(slots, item);
        if (s !== undefined && (s.kind === 'PlainDateTime' || s.kind === 'ZonedDateTime' || s.kind === 'PlainDate')) {
            let date = s.date, time = s.time;
            if (s.kind === 'ZonedDateTime') {
                const dt = isoDateTimeFor(s.zone, s.ns);
                date = dt.date;
                time = dt.time;
            } else if (s.kind === 'PlainDate') time = MIDNIGHT;
            getOverflowOption(getOptionsObject(options));
            return { date, time, calendar: s.calendar };
        }
        const calendar = calendarOfItem(item);
        const fields = prepareCalendarFields(calendar, item, DATE_TIME_FIELDS, NO_FIELDS);
        const overflow = getOverflowOption(getOptionsObject(options));
        const r = interpretDateTimeFields(calendar, fields, overflow);
        if (!isoDateTimeWithinLimits(r)) throw new RangeError('the date and time are outside of the supported range');
        return { date: r.date, time: r.time, calendar };
    }
    if (typeof item !== 'string') throw new TypeError('the date and time must be a string or an object');
    const r = parsePlainDateTimeString(item);
    const calendar = canonicalizeCalendar(r.calendar === undefined ? 'iso8601' : r.calendar);
    getOverflowOption(getOptionsObject(options));
    const dt = { date: { year: r.year, month: r.month, day: r.day }, time: r.time === undefined ? MIDNIGHT : r.time, calendar };
    if (!isoDateTimeWithinLimits(dt)) throw new RangeError('the date and time are outside of the supported range');
    return dt;
}

function dateTimeOf(r) {
    return dateTimeObject(r.date, r.time, r.calendar);
}

function PlainDateTime(isoYear, isoMonth, isoDay, hour, minute, second, millisecond, microsecond, nanosecond, calendar) {
    needNew(new.target, 'PlainDateTime');
    const of = v => (v === undefined ? 0 : toIntegerWithTruncation(v));
    const y = toIntegerWithTruncation(isoYear), m = toIntegerWithTruncation(isoMonth), d = toIntegerWithTruncation(isoDay);
    const h = of(hour), mi = of(minute), s = of(second), ms = of(millisecond), us = of(microsecond), ns = of(nanosecond);
    calendar = calendarArgument(calendar);
    if (!isValidISODate(y, m, d)) throw new RangeError('the date is not valid');
    return dateTimeObject({ year: y, month: m, day: d }, regulateTime(h, mi, s, ms, us, ns, 'reject'), calendar, new.target);
}
const PlainDateTimeProto = PlainDateTime.prototype;
finishClass(PlainDateTime, 3, 'Temporal.PlainDateTime');

function addDurationToDateTime(self, like, options, sign) {
    const s = need(self, 'PlainDateTime');
    let d = toDuration(like);
    if (sign < 0) d = negatedDuration(d);
    const overflow = getOverflowOption(getOptionsObject(options));
    const internal = internalDurationWith24HourDays(d);
    const t = addTime(s.time, internal.time);
    const date = calendarDateAdd(s.calendar, s.date, adjustDateDuration(internal.date, t.days), overflow);
    return dateTimeObject(date, t.time, s.calendar);
}

function differenceDateTimes(self, other, options, since) {
    const s = need(self, 'PlainDateTime');
    const o = toDateTime(other);
    if (s.calendar !== o.calendar) throw calendarMismatch();
    const st = getDifferenceSettings(since, getOptionsObject(options), 'datetime', NO_FIELDS, 'nanosecond', 'day');
    if (compareISODateTime(s, o) === 0) return zeroDuration();
    const internal = differencePlainDateTimeWithRounding(s, o, s.calendar, st.largestUnit, st.increment, st.smallestUnit, st.roundingMode);
    return differenceResult(internal, st.largestUnit, since);
}

/// The options of round() for a date and time: { increment, mode, smallestUnit }.
function dateTimeRoundOptions(roundTo) {
    const options = optionsOfRoundTo(roundTo, 'smallestUnit');
    const increment = getRoundingIncrementOption(options);
    const mode = getRoundingModeOption(options, 'halfExpand');
    const smallestUnit = getUnitOption(options, 'smallestUnit', REQUIRED);
    validateUnit(smallestUnit, 'time', ['day']);
    if (smallestUnit === 'day') validateRoundingIncrement(increment, 1, true);
    else validateRoundingIncrement(increment, maximumRoundingIncrement(smallestUnit), false);
    return { increment, mode, smallestUnit };
}

function dateTimeFields(s, date, time) {
    const fields = isoDateToFields(s.calendar, date, 'date');
    for (let i = 0; i < 6; i++) fields[TIME_GETTERS[i]] = time[TIME_GETTERS[i]];
    return fields;
}

methods(PlainDateTime, {
    from(item, options = undefined) {
        return dateTimeOf(toDateTime(item, options));
    },
    compare(one, two) {
        const a = toDateTime(one), b = toDateTime(two);
        return compareISODateTime(a, b);
    },
});
getter(PlainDateTimeProto, 'PlainDateTime', 'calendarId', s => s.calendar);
calendarGetters(PlainDateTimeProto, 'PlainDateTime', CALENDAR_GETTERS, s => s.date);
timeGetters(PlainDateTimeProto, 'PlainDateTime', s => s.time);
methods(PlainDateTimeProto, {
    with(temporalDateTimeLike, options = undefined) {
        const s = need(this, 'PlainDateTime');
        needPartial(temporalDateTimeLike);
        let fields = dateTimeFields(s, s.date, s.time);
        const partial = prepareCalendarFields(s.calendar, temporalDateTimeLike, DATE_TIME_FIELDS, 'partial');
        fields = calendarMergeFields(s.calendar, fields, partial);
        const overflow = getOverflowOption(getOptionsObject(options));
        const r = interpretDateTimeFields(s.calendar, fields, overflow);
        return dateTimeObject(r.date, r.time, s.calendar);
    },
    withPlainTime(plainTimeLike = undefined) {
        const s = need(this, 'PlainDateTime');
        return dateTimeObject(s.date, plainTimeLike === undefined ? MIDNIGHT : toTime(plainTimeLike), s.calendar);
    },
    withCalendar(calendarLike) {
        const s = need(this, 'PlainDateTime');
        return dateTimeObject(s.date, s.time, toCalendarIdentifier(calendarLike));
    },
    add(temporalDurationLike, options = undefined) {
        return addDurationToDateTime(this, temporalDurationLike, options, 1);
    },
    subtract(temporalDurationLike, options = undefined) {
        return addDurationToDateTime(this, temporalDurationLike, options, -1);
    },
    until(other, options = undefined) {
        return differenceDateTimes(this, other, options, false);
    },
    since(other, options = undefined) {
        return differenceDateTimes(this, other, options, true);
    },
    round(roundTo) {
        const s = need(this, 'PlainDateTime');
        const o = dateTimeRoundOptions(roundTo);
        if (o.smallestUnit === 'nanosecond' && o.increment === 1) return dateTimeObject(s.date, s.time, s.calendar);
        const r = roundISODateTime(s, o.increment, o.smallestUnit, o.mode);
        return dateTimeObject(r.date, r.time, s.calendar);
    },
    equals(other) {
        const s = need(this, 'PlainDateTime');
        const o = toDateTime(other);
        return compareISODateTime(s, o) === 0 && s.calendar === o.calendar;
    },
    toString(options = undefined) {
        const s = need(this, 'PlainDateTime');
        options = getOptionsObject(options);
        const show = getShowCalendarOption(options);
        const p = timeStringOptions(options);
        const r = roundISODateTime(s, p.increment, p.unit, p.mode);
        if (!isoDateTimeWithinLimits(r)) throw new RangeError('the date and time are outside of the supported range');
        return isoDateTimeText(r, s.calendar, p.precision, show);
    },
    toLocaleString(locales = undefined, options = undefined) {
        return localeText(this, 'PlainDateTime', locales, options, s => isoDateTimeText(s, s.calendar, 'auto', 'auto'));
    },
    toJSON() {
        const s = need(this, 'PlainDateTime');
        return isoDateTimeText(s, s.calendar, 'auto', 'auto');
    },
    valueOf() {
        throw noValueOf('PlainDateTime');
    },
    toZonedDateTime(temporalTimeZoneLike, options = undefined) {
        const s = need(this, 'PlainDateTime');
        const zone = toTimeZoneIdentifier(temporalTimeZoneLike);
        const disambiguation = getDisambiguationOption(getOptionsObject(options));
        return zonedObject(epochNsFor(zone, s, disambiguation), zone, s.calendar);
    },
    toPlainDate() {
        const s = need(this, 'PlainDateTime');
        return dateObject(s.date, s.calendar);
    },
    toPlainTime() {
        return timeObject(need(this, 'PlainDateTime').time);
    },
});

// ---- PlainYearMonth ----

function yearMonthObject(date, calendar, newTarget) {
    if (!isoYearMonthWithinLimits(date)) throw new RangeError('the year and month are outside of the supported range');
    return make(protoOf(newTarget, PlainYearMonthProto), { kind: 'PlainYearMonth', calendar, date });
}

/// ToTemporalYearMonth: { date, calendar }.
function toYearMonth(item, options) {
    if (isObject(item)) {
        const s = slotGet(slots, item);
        if (s !== undefined && s.kind === 'PlainYearMonth') {
            getOverflowOption(getOptionsObject(options));
            return s;
        }
        const calendar = calendarOfItem(item);
        const fields = prepareCalendarFields(calendar, item, YEAR_MONTH_FIELDS, NO_FIELDS);
        const overflow = getOverflowOption(getOptionsObject(options));
        return { date: calendarYearMonthFromFields(calendar, fields, overflow), calendar };
    }
    if (typeof item !== 'string') throw new TypeError('the year and month must be a string or an object');
    const r = parseYearMonthString(item);
    const calendar = canonicalizeCalendar(r.calendar === undefined ? 'iso8601' : r.calendar);
    getOverflowOption(getOptionsObject(options));
    let date = { year: r.year, month: r.month, day: r.day };
    if (!isoYearMonthWithinLimits(date)) throw new RangeError('the year and month are outside of the supported range');
    date = calendarYearMonthFromFields(calendar, isoDateToFields(calendar, date, 'year-month'), 'constrain');
    return { date, calendar };
}

function PlainYearMonth(isoYear, isoMonth, calendar, referenceISODay) {
    needNew(new.target, 'PlainYearMonth');
    if (referenceISODay === undefined) referenceISODay = 1;
    const y = toIntegerWithTruncation(isoYear), m = toIntegerWithTruncation(isoMonth);
    calendar = calendarArgument(calendar);
    const d = toIntegerWithTruncation(referenceISODay);
    if (!isValidISODate(y, m, d)) throw new RangeError('the date is not valid');
    return yearMonthObject({ year: y, month: m, day: d }, calendar, new.target);
}
const PlainYearMonthProto = PlainYearMonth.prototype;
finishClass(PlainYearMonth, 2, 'Temporal.PlainYearMonth');

/// The first day of the month of a PlainYearMonth, as an ISO date.
function firstDayOf(s) {
    const fields = isoDateToFields(s.calendar, s.date, 'year-month');
    fields.day = 1;
    return calendarDateFromFields(s.calendar, fields, 'constrain');
}

function addDurationToYearMonth(self, like, options, sign) {
    const s = need(self, 'PlainYearMonth');
    let d = toDuration(like);
    if (sign < 0) d = negatedDuration(d);
    const overflow = getOverflowOption(getOptionsObject(options));
    if (d.weeks !== 0 || d.days !== 0 || d.hours !== 0 || d.minutes !== 0 || d.seconds !== 0 || d.milliseconds !== 0 || d.microseconds !== 0 || d.nanoseconds !== 0)
        throw new RangeError('a year and month takes only years and months');
    const date = firstDayOf(s);
    const added = calendarDateAdd(s.calendar, date, { years: d.years, months: d.months, weeks: 0, days: 0 }, overflow);
    const fields = isoDateToFields(s.calendar, added, 'year-month');
    return yearMonthObject(calendarYearMonthFromFields(s.calendar, fields, overflow), s.calendar);
}

function differenceYearMonths(self, other, options, since) {
    const s = need(self, 'PlainYearMonth');
    const o = toYearMonth(other);
    if (s.calendar !== o.calendar) throw calendarMismatch();
    const st = getDifferenceSettings(since, getOptionsObject(options), 'date', ['week', 'day'], 'month', 'year');
    if (compareISODate(s.date, o.date) === 0) return zeroDuration();
    const thisDate = firstDayOf(s), otherDate = firstDayOf(o);
    const until = calendarDateUntil(s.calendar, thisDate, otherDate, st.largestUnit);
    let duration = { date: adjustDateDuration(until, 0, 0), time: 0n };
    if (st.smallestUnit !== 'month' || st.increment !== 1) {
        duration = roundRelativeDuration(duration, 0n, utcEpochNs({ date: otherDate, time: MIDNIGHT }), { date: thisDate, time: MIDNIGHT }, undefined, s.calendar,
            st.largestUnit, st.increment, st.smallestUnit, st.roundingMode);
    }
    return differenceResult(duration, 'day', since);
}

function yearMonthText(s, show) {
    let text = yearText(s.date.year) + '-' + pad(s.date.month, 2);
    if (show === 'always' || show === 'critical' || s.calendar !== 'iso8601') text += '-' + pad(s.date.day, 2);
    return text + calendarAnnotation(s.calendar, show);
}

methods(PlainYearMonth, {
    from(item, options = undefined) {
        const r = toYearMonth(item, options);
        return yearMonthObject(r.date, r.calendar);
    },
    compare(one, two) {
        const a = toYearMonth(one), b = toYearMonth(two);
        return compareISODate(a.date, b.date);
    },
});
getter(PlainYearMonthProto, 'PlainYearMonth', 'calendarId', s => s.calendar);
calendarGetters(PlainYearMonthProto, 'PlainYearMonth', YEAR_MONTH_GETTERS, s => s.date);
methods(PlainYearMonthProto, {
    with(temporalYearMonthLike, options = undefined) {
        const s = need(this, 'PlainYearMonth');
        needPartial(temporalYearMonthLike);
        let fields = isoDateToFields(s.calendar, s.date, 'year-month');
        const partial = prepareCalendarFields(s.calendar, temporalYearMonthLike, YEAR_MONTH_FIELDS, 'partial');
        fields = calendarMergeFields(s.calendar, fields, partial);
        const overflow = getOverflowOption(getOptionsObject(options));
        return yearMonthObject(calendarYearMonthFromFields(s.calendar, fields, overflow), s.calendar);
    },
    add(temporalDurationLike, options = undefined) {
        return addDurationToYearMonth(this, temporalDurationLike, options, 1);
    },
    subtract(temporalDurationLike, options = undefined) {
        return addDurationToYearMonth(this, temporalDurationLike, options, -1);
    },
    until(other, options = undefined) {
        return differenceYearMonths(this, other, options, false);
    },
    since(other, options = undefined) {
        return differenceYearMonths(this, other, options, true);
    },
    equals(other) {
        const s = need(this, 'PlainYearMonth');
        const o = toYearMonth(other);
        return compareISODate(s.date, o.date) === 0 && s.calendar === o.calendar;
    },
    toString(options = undefined) {
        const s = need(this, 'PlainYearMonth');
        return yearMonthText(s, getShowCalendarOption(getOptionsObject(options)));
    },
    toLocaleString(locales = undefined, options = undefined) {
        return localeText(this, 'PlainYearMonth', locales, options, s => yearMonthText(s, 'auto'));
    },
    toJSON() {
        return yearMonthText(need(this, 'PlainYearMonth'), 'auto');
    },
    valueOf() {
        throw noValueOf('PlainYearMonth');
    },
    toPlainDate(item) {
        const s = need(this, 'PlainYearMonth');
        if (!isObject(item)) throw new TypeError('the argument must be an object');
        const fields = isoDateToFields(s.calendar, s.date, 'year-month');
        const input = prepareCalendarFields(s.calendar, item, ['day'], NO_FIELDS);
        return dateObject(calendarDateFromFields(s.calendar, calendarMergeFields(s.calendar, fields, input), 'constrain'), s.calendar);
    },
});

// ---- PlainMonthDay ----

function monthDayObject(date, calendar, newTarget) {
    if (!isoDateWithinLimits(date)) throw new RangeError('the date is outside of the supported range');
    return make(protoOf(newTarget, PlainMonthDayProto), { kind: 'PlainMonthDay', calendar, date });
}

/// ToTemporalMonthDay: { date, calendar }.
function toMonthDay(item, options) {
    if (isObject(item)) {
        const s = slotGet(slots, item);
        if (s !== undefined && s.kind === 'PlainMonthDay') {
            getOverflowOption(getOptionsObject(options));
            return s;
        }
        const calendar = calendarOfItem(item);
        const fields = prepareCalendarFields(calendar, item, DATE_FIELDS, NO_FIELDS);
        const overflow = getOverflowOption(getOptionsObject(options));
        return { date: calendarMonthDayFromFields(calendar, fields, overflow), calendar };
    }
    if (typeof item !== 'string') throw new TypeError('the month and day must be a string or an object');
    const r = parseMonthDayString(item);
    const calendar = canonicalizeCalendar(r.calendar === undefined ? 'iso8601' : r.calendar);
    getOverflowOption(getOptionsObject(options));
    if (calendar === 'iso8601') return { date: { year: 1972, month: r.month, day: r.day }, calendar };
    let date = { year: r.year, month: r.month, day: r.day };
    if (!isoDateWithinLimits(date)) throw new RangeError('the date is outside of the supported range');
    date = calendarMonthDayFromFields(calendar, isoDateToFields(calendar, date, 'month-day'), 'constrain');
    return { date, calendar };
}

function PlainMonthDay(isoMonth, isoDay, calendar, referenceISOYear) {
    needNew(new.target, 'PlainMonthDay');
    if (referenceISOYear === undefined) referenceISOYear = 1972;
    const m = toIntegerWithTruncation(isoMonth), d = toIntegerWithTruncation(isoDay);
    calendar = calendarArgument(calendar);
    const y = toIntegerWithTruncation(referenceISOYear);
    if (!isValidISODate(y, m, d)) throw new RangeError('the date is not valid');
    return monthDayObject({ year: y, month: m, day: d }, calendar, new.target);
}
const PlainMonthDayProto = PlainMonthDay.prototype;
finishClass(PlainMonthDay, 2, 'Temporal.PlainMonthDay');

function monthDayText(s, show) {
    let text = pad(s.date.month, 2) + '-' + pad(s.date.day, 2);
    if (show === 'always' || show === 'critical' || s.calendar !== 'iso8601') text = yearText(s.date.year) + '-' + text;
    return text + calendarAnnotation(s.calendar, show);
}

methods(PlainMonthDay, {
    from(item, options = undefined) {
        const r = toMonthDay(item, options);
        return monthDayObject(r.date, r.calendar);
    },
});
getter(PlainMonthDayProto, 'PlainMonthDay', 'calendarId', s => s.calendar);
calendarGetters(PlainMonthDayProto, 'PlainMonthDay', ['monthCode', 'day'], s => s.date);
methods(PlainMonthDayProto, {
    with(temporalMonthDayLike, options = undefined) {
        const s = need(this, 'PlainMonthDay');
        needPartial(temporalMonthDayLike);
        let fields = isoDateToFields(s.calendar, s.date, 'month-day');
        const partial = prepareCalendarFields(s.calendar, temporalMonthDayLike, DATE_FIELDS, 'partial');
        fields = calendarMergeFields(s.calendar, fields, partial);
        const overflow = getOverflowOption(getOptionsObject(options));
        return monthDayObject(calendarMonthDayFromFields(s.calendar, fields, overflow), s.calendar);
    },
    equals(other) {
        const s = need(this, 'PlainMonthDay');
        const o = toMonthDay(other);
        return compareISODate(s.date, o.date) === 0 && s.calendar === o.calendar;
    },
    toString(options = undefined) {
        const s = need(this, 'PlainMonthDay');
        return monthDayText(s, getShowCalendarOption(getOptionsObject(options)));
    },
    toLocaleString(locales = undefined, options = undefined) {
        return localeText(this, 'PlainMonthDay', locales, options, s => monthDayText(s, 'auto'));
    },
    toJSON() {
        return monthDayText(need(this, 'PlainMonthDay'), 'auto');
    },
    valueOf() {
        throw noValueOf('PlainMonthDay');
    },
    toPlainDate(item) {
        const s = need(this, 'PlainMonthDay');
        if (!isObject(item)) throw new TypeError('the argument must be an object');
        const fields = isoDateToFields(s.calendar, s.date, 'month-day');
        const input = prepareCalendarFields(s.calendar, item, ['year'], NO_FIELDS);
        return dateObject(calendarDateFromFields(s.calendar, calendarMergeFields(s.calendar, fields, input), 'constrain'), s.calendar);
    },
});

// ---- ZonedDateTime ----

function zonedObject(ns, zone, calendar, newTarget) {
    return make(protoOf(newTarget, ZonedDateTimeProto), { kind: 'ZonedDateTime', calendar, ns, zone });
}

/// ToTemporalZonedDateTime: { ns, zone, calendar }.
function toZoned(item, options) {
    let behavior = 'option', matchMinutes = false;
    let date, time, zone, calendar, offsetNs, disambiguation, offsetOption;
    if (isObject(item)) {
        const s = slotGet(slots, item);
        if (s !== undefined && s.kind === 'ZonedDateTime') {
            options = getOptionsObject(options);
            getDisambiguationOption(options);
            getOffsetOption(options, 'reject');
            getOverflowOption(options);
            return s;
        }
        calendar = calendarOfItem(item);
        const fields = prepareCalendarFields(calendar, item, ZONED_FIELDS, ['timeZone']);
        zone = fields.timeZone;
        options = getOptionsObject(options);
        disambiguation = getDisambiguationOption(options);
        offsetOption = getOffsetOption(options, 'reject');
        const overflow = getOverflowOption(options);
        const r = interpretDateTimeFields(calendar, fields, overflow);
        date = r.date;
        time = r.time;
        if (fields.offset === undefined) behavior = 'wall';
        else offsetNs = parseOffsetString(fields.offset);
    } else {
        if (typeof item !== 'string') throw new TypeError('the date and time with a time zone must be a string or an object');
        const r = parseZonedString(item);
        zone = zoneOfIdentifier(r.zone);
        if (r.z) behavior = 'exact';
        else if (r.offsetNs === undefined) behavior = 'wall';
        offsetNs = r.offsetNs;
        calendar = canonicalizeCalendar(r.calendar === undefined ? 'iso8601' : r.calendar);
        matchMinutes = !r.offsetSeconds;
        options = getOptionsObject(options);
        disambiguation = getDisambiguationOption(options);
        offsetOption = getOffsetOption(options, 'reject');
        getOverflowOption(options);
        date = { year: r.year, month: r.month, day: r.day };
        time = r.time;
    }
    const ns = interpretOffset(date, time, behavior, behavior === 'option' ? offsetNs : 0, zone, disambiguation, offsetOption, matchMinutes);
    return { ns, zone, calendar };
}

function ZonedDateTime(epochNanoseconds, timeZone, calendar) {
    needNew(new.target, 'ZonedDateTime');
    const ns = checkEpochNs(toBigInt(epochNanoseconds));
    if (typeof timeZone !== 'string') throw new TypeError('the time zone must be a string');
    const zone = zoneOfIdentifier(timeZone);
    return zonedObject(ns, zone, calendarArgument(calendar), new.target);
}
const ZonedDateTimeProto = ZonedDateTime.prototype;
finishClass(ZonedDateTime, 2, 'Temporal.ZonedDateTime');

function addDurationToZoned(self, like, options, sign) {
    const s = need(self, 'ZonedDateTime');
    let d = toDuration(like);
    if (sign < 0) d = negatedDuration(d);
    const overflow = getOverflowOption(getOptionsObject(options));
    return zonedObject(addZonedDateTime(s.ns, s.zone, s.calendar, internalDuration(d), overflow), s.zone, s.calendar);
}

function differenceZoned(self, other, options, since) {
    const s = need(self, 'ZonedDateTime');
    const o = toZoned(other);
    if (s.calendar !== o.calendar) throw calendarMismatch();
    const st = getDifferenceSettings(since, getOptionsObject(options), 'datetime', NO_FIELDS, 'nanosecond', 'hour');
    if (!isDateUnit(st.largestUnit))
        return differenceResult(differenceInstant(s.ns, o.ns, st.increment, st.smallestUnit, st.roundingMode), st.largestUnit, since);
    if (!timeZoneEquals(s.zone, o.zone)) throw new RangeError('the difference in days or larger units needs the same time zone on both sides');
    if (s.ns === o.ns) return zeroDuration();
    const internal = differenceZonedDateTimeWithRounding(s.ns, o.ns, s.zone, s.calendar, st.largestUnit, st.increment, st.smallestUnit, st.roundingMode);
    return differenceResult(internal, 'hour', since);
}

function zonedText(s, precision, showCalendar, showZone, showOffset, increment, unit, mode) {
    const ns = increment === undefined ? s.ns : roundBig(s.ns, BigInt(increment * unitNs[unit]), mode, true);
    const offset = offsetNsFor(s.zone, ns);
    let text = isoDateTimeText(isoDateTimeOfNs(ns, offset), 'iso8601', precision, 'never');
    if (showOffset !== 'never') text += roundedOffsetText(offset);
    if (showZone !== 'never') text += '[' + (showZone === 'critical' ? '!' : '') + s.zone + ']';
    return text + calendarAnnotation(s.calendar, showCalendar);
}

function zonedDateTimeOf(s) {
    return isoDateTimeFor(s.zone, s.ns);
}

methods(ZonedDateTime, {
    from(item, options = undefined) {
        const r = toZoned(item, options);
        return zonedObject(r.ns, r.zone, r.calendar);
    },
    compare(one, two) {
        const a = toZoned(one), b = toZoned(two);
        return a.ns < b.ns ? -1 : a.ns > b.ns ? 1 : 0;
    },
});
getter(ZonedDateTimeProto, 'ZonedDateTime', 'calendarId', s => s.calendar);
getter(ZonedDateTimeProto, 'ZonedDateTime', 'timeZoneId', s => s.zone);
calendarGetters(ZonedDateTimeProto, 'ZonedDateTime', CALENDAR_GETTERS, s => zonedDateTimeOf(s).date);
timeGetters(ZonedDateTimeProto, 'ZonedDateTime', s => zonedDateTimeOf(s).time);
getter(ZonedDateTimeProto, 'ZonedDateTime', 'epochMilliseconds', s => Number(bigFloorDiv(s.ns, 1000000n)));
getter(ZonedDateTimeProto, 'ZonedDateTime', 'epochNanoseconds', s => s.ns);
getter(ZonedDateTimeProto, 'ZonedDateTime', 'hoursInDay', s => {
    const today = zonedDateTimeOf(s).date;
    const tomorrow = balanceISODate(today.year, today.month, today.day + 1);
    return totalTimeDuration(startOfDay(s.zone, tomorrow) - startOfDay(s.zone, today), 'hour');
});
getter(ZonedDateTimeProto, 'ZonedDateTime', 'offsetNanoseconds', s => offsetNsFor(s.zone, s.ns));
getter(ZonedDateTimeProto, 'ZonedDateTime', 'offset', s => offsetNsText(offsetNsFor(s.zone, s.ns)));
methods(ZonedDateTimeProto, {
    with(temporalZonedDateTimeLike, options = undefined) {
        const s = need(this, 'ZonedDateTime');
        needPartial(temporalZonedDateTimeLike);
        const offset = offsetNsFor(s.zone, s.ns);
        const dt = isoDateTimeOfNs(s.ns, offset);
        let fields = dateTimeFields(s, dt.date, dt.time);
        fields.offset = offsetNsText(offset);
        const partial = prepareCalendarFields(s.calendar, temporalZonedDateTimeLike, ZONED_WITH_FIELDS, 'partial');
        fields = calendarMergeFields(s.calendar, fields, partial);
        options = getOptionsObject(options);
        const disambiguation = getDisambiguationOption(options);
        const offsetOption = getOffsetOption(options, 'prefer');
        const overflow = getOverflowOption(options);
        const r = interpretDateTimeFields(s.calendar, fields, overflow);
        const ns = interpretOffset(r.date, r.time, 'option', parseOffsetString(fields.offset), s.zone, disambiguation, offsetOption, false);
        return zonedObject(ns, s.zone, s.calendar);
    },
    withPlainTime(plainTimeLike = undefined) {
        const s = need(this, 'ZonedDateTime');
        const date = zonedDateTimeOf(s).date;
        if (plainTimeLike === undefined) return zonedObject(startOfDay(s.zone, date), s.zone, s.calendar);
        return zonedObject(epochNsFor(s.zone, { date, time: toTime(plainTimeLike) }, 'compatible'), s.zone, s.calendar);
    },
    withTimeZone(timeZoneLike) {
        const s = need(this, 'ZonedDateTime');
        return zonedObject(s.ns, toTimeZoneIdentifier(timeZoneLike), s.calendar);
    },
    withCalendar(calendarLike) {
        const s = need(this, 'ZonedDateTime');
        return zonedObject(s.ns, s.zone, toCalendarIdentifier(calendarLike));
    },
    add(temporalDurationLike, options = undefined) {
        return addDurationToZoned(this, temporalDurationLike, options, 1);
    },
    subtract(temporalDurationLike, options = undefined) {
        return addDurationToZoned(this, temporalDurationLike, options, -1);
    },
    until(other, options = undefined) {
        return differenceZoned(this, other, options, false);
    },
    since(other, options = undefined) {
        return differenceZoned(this, other, options, true);
    },
    round(roundTo) {
        const s = need(this, 'ZonedDateTime');
        const o = dateTimeRoundOptions(roundTo);
        if (o.smallestUnit === 'nanosecond' && o.increment === 1) return zonedObject(s.ns, s.zone, s.calendar);
        const dt = zonedDateTimeOf(s);
        let ns;
        if (o.smallestUnit === 'day') {
            const start = startOfDay(s.zone, dt.date);
            const end = startOfDay(s.zone, balanceISODate(dt.date.year, dt.date.month, dt.date.day + 1));
            // The result is the start of this day or of the next one. (A zone can have a part of a day twice: the
            // instant can then be after the start of the next day.)
            const twice = (s.ns - start) * 2n, length = end - start;
            ns = twice !== 0n && roundsUp(unsignedMode(o.mode, false), twice < length ? -1 : twice > length ? 1 : 0, true) ? end : start;
        } else {
            const r = roundISODateTime(dt, o.increment, o.smallestUnit, o.mode);
            ns = interpretOffset(r.date, r.time, 'option', offsetNsFor(s.zone, s.ns), s.zone, 'compatible', 'prefer', false);
        }
        return zonedObject(checkEpochNs(ns), s.zone, s.calendar);
    },
    equals(other) {
        const s = need(this, 'ZonedDateTime');
        const o = toZoned(other);
        return s.ns === o.ns && timeZoneEquals(s.zone, o.zone) && s.calendar === o.calendar;
    },
    toString(options = undefined) {
        const s = need(this, 'ZonedDateTime');
        options = getOptionsObject(options);
        const showCalendar = getShowCalendarOption(options);
        const digits = getFractionalSecondDigitsOption(options);
        const showOffset = getStringOption(options, 'offset', ['auto', 'never'], 'auto');
        const mode = getRoundingModeOption(options, 'trunc');
        const smallestUnit = getUnitOption(options, 'smallestUnit', undefined);
        const showZone = getStringOption(options, 'timeZoneName', ['auto', 'never', 'critical'], 'auto');
        validateUnit(smallestUnit, 'time');
        if (smallestUnit === 'hour') throw new RangeError('smallestUnit must be a minute or smaller');
        const p = secondsPrecision(smallestUnit, digits);
        return zonedText(s, p.precision, showCalendar, showZone, showOffset, p.increment, p.unit, mode);
    },
    toLocaleString(locales = undefined, options = undefined) {
        return localeText(this, 'ZonedDateTime', locales, options, s => zonedText(s, 'auto', 'auto', 'auto', 'auto'));
    },
    toJSON() {
        return zonedText(need(this, 'ZonedDateTime'), 'auto', 'auto', 'auto', 'auto');
    },
    valueOf() {
        throw noValueOf('ZonedDateTime');
    },
    startOfDay() {
        const s = need(this, 'ZonedDateTime');
        return zonedObject(startOfDay(s.zone, zonedDateTimeOf(s).date), s.zone, s.calendar);
    },
    getTimeZoneTransition(directionParam) {
        const s = need(this, 'ZonedDateTime');
        const options = optionsOfRoundTo(directionParam, 'direction');
        const direction = getStringOption(options, 'direction', ['next', 'previous'], REQUIRED);
        const t = zoneTransition(s.zone, s.ns, direction === 'next');
        return t === null ? null : zonedObject(t, s.zone, s.calendar);
    },
    toInstant() {
        return instantObject(need(this, 'ZonedDateTime').ns);
    },
    toPlainDate() {
        const s = need(this, 'ZonedDateTime');
        return dateObject(zonedDateTimeOf(s).date, s.calendar);
    },
    toPlainTime() {
        return timeObject(zonedDateTimeOf(need(this, 'ZonedDateTime')).time);
    },
    toPlainDateTime() {
        const s = need(this, 'ZonedDateTime');
        const dt = zonedDateTimeOf(s);
        return dateTimeObject(dt.date, dt.time, s.calendar);
    },
});

// ---- Temporal.Now and the Temporal object ----

function systemNs() {
    return BigInt(DateNow()) * 1000000n;
}

function systemZone() {
    const I = icu();
    return I === null ? 'UTC' : I.hostZone();
}

function nowIn(temporalTimeZoneLike) {
    return isoDateTimeFor(temporalTimeZoneLike === undefined ? systemZone() : toTimeZoneIdentifier(temporalTimeZoneLike), systemNs());
}

const Now = {};
methods(Now, {
    timeZoneId() {
        return systemZone();
    },
    instant() {
        return instantObject(systemNs());
    },
    plainDateTimeISO(temporalTimeZoneLike = undefined) {
        const dt = nowIn(temporalTimeZoneLike);
        return dateTimeObject(dt.date, dt.time, 'iso8601');
    },
    zonedDateTimeISO(temporalTimeZoneLike = undefined) {
        const zone = temporalTimeZoneLike === undefined ? systemZone() : toTimeZoneIdentifier(temporalTimeZoneLike);
        return zonedObject(systemNs(), zone, 'iso8601');
    },
    plainDateISO(temporalTimeZoneLike = undefined) {
        return dateObject(nowIn(temporalTimeZoneLike).date, 'iso8601');
    },
    plainTimeISO(temporalTimeZoneLike = undefined) {
        return timeObject(nowIn(temporalTimeZoneLike).time);
    },
});
defineProperty(Now, Symbol.toStringTag, { value: 'Temporal.Now', configurable: true });

const Temporal = {};
{
    const classes = { Instant, PlainDateTime, PlainDate, PlainTime, PlainYearMonth, PlainMonthDay, Duration, ZonedDateTime, Now };
    const names = ownKeys(classes);
    for (let i = 0; i < names.length; i++)
        defineProperty(Temporal, names[i], { value: classes[names[i]], writable: true, enumerable: false, configurable: true });
}
defineProperty(Temporal, Symbol.toStringTag, { value: 'Temporal', configurable: true });

/// Date.prototype.toTemporalInstant, for the time value of the date.
function dateToTemporalInstant(t) {
    if (!NumberIsInteger(t)) throw new RangeError('the date is not valid');
    return instantObject(BigInt(t) * 1000000n);
}

/// For Intl: what a Temporal object is, or undefined for another value. A Duration gives its slots. Each other kind
/// gives { kind, calendar, zone, ms }: `ms` is the time value, and for a kind without a time zone it is the wall time
/// as if in UTC.
function describe(v) {
    const s = slotsOf(v);
    if (s === undefined || s.kind === 'Duration') return s;
    const kind = s.kind;
    const zoned = kind === 'ZonedDateTime';
    let ns;
    if (zoned || kind === 'Instant') ns = s.ns;
    else if (kind === 'PlainTime') ns = BigInt(timeNs(s.time));
    else ns = utcEpochNs({ date: s.date, time: kind === 'PlainDateTime' ? s.time : MIDNIGHT });
    return { kind, calendar: s.calendar, zone: zoned ? s.zone : undefined, ms: Number(bigFloorDiv(ns, 1000000n)) };
}

module.exports = { Temporal, dateToTemporalInstant, describe };
