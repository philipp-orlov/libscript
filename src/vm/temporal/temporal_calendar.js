// Temporal: the calendars other than ISO 8601. The build puts this file after temporal.js.
//
// A date of a calendar is { year, month, day }: the arithmetic year, the ordinal month from 1 and the day. All that a
// calendar gives is `year(y)`, the layout of one of its years: { start, months, length }, with the days from
// 1970-01-01 to its first day, the code and the days of each month, and the days of the year. The rest (the fields,
// the eras, adding and the difference) works on those.
//
// gregory, buddhist, roc and japanese have the months of ISO 8601 and need no data. hebrew and indian are arithmetic,
// here. (ICU 74 has a year of the Hebrew calendar one day too long, 5806, and is one day off for the Indian calendar
// far in the past.) The other calendars come from the system's ICU: two natives of Intl give the first day of a year
// and the calendar's date of a day.

// The eras of each calendar, the newest first. `first` is the arithmetic year of the era's year 1. The years of an
// era with `reverse` count back. `from` is the ISO date at which a Japanese era starts.
const CE_ERAS = [{ code: 'ce', alias: 'ad', first: 1 }, { code: 'bce', alias: 'bc', first: 0, reverse: true }];
const AH_ERAS = [{ code: 'ah', first: 1 }, { code: 'bh', first: 0, reverse: true }];
const CALENDARS = {
    __proto__: null,
    gregory: { iso: 0, eras: CE_ERAS, leapDays: 366 },
    buddhist: { iso: 543, eras: [{ code: 'be', first: 1 }], leapDays: 366 },
    roc: { iso: -1911, leapDays: 366, eras: [{ code: 'roc', alias: 'minguo', first: 1 }, { code: 'broc', alias: 'minguo-qian', first: 0, reverse: true }] },
    japanese: {
        iso: 0,
        leapDays: 366,
        eras: [
            { code: 'reiwa', first: 2019, from: { year: 2019, month: 5, day: 1 } },
            { code: 'heisei', first: 1989, from: { year: 1989, month: 1, day: 8 } },
            { code: 'showa', first: 1926, from: { year: 1926, month: 12, day: 25 } },
            { code: 'taisho', first: 1912, from: { year: 1912, month: 7, day: 30 } },
            { code: 'meiji', first: 1868, from: { year: 1873, month: 1, day: 1 } },
            CE_ERAS[0], CE_ERAS[1],
        ],
    },
    coptic: { icu: 'coptic', eras: [{ code: 'am', first: 1 }], leapDays: 366 },
    ethiopic: { icu: 'ethiopic', eras: [{ code: 'am', first: 1 }, { code: 'aa', first: -5499 }], leapDays: 366 },
    ethioaa: { icu: 'ethiopic', offset: -5500, eras: [{ code: 'aa', first: 1 }], leapDays: 366 },
    indian: { layout: indianYearLayout, guess: days => dateOfDays(days).year - 78, eras: [{ code: 'shaka', first: 1 }], leapDays: 366 },
    'islamic-civil': { icu: 'islamic-civil', eras: AH_ERAS, leapDays: 355 },
    'islamic-tbla': { icu: 'islamic-tbla', eras: AH_ERAS, leapDays: 355 },
    'islamic-umalqura': { icu: 'islamic-umalqura', eras: AH_ERAS, leapDays: 355 },
    persian: { icu: 'persian', eras: [{ code: 'ap', first: 1 }], leapDays: 366 },
    hebrew: { layout: hebrewYearLayout, guess: days => floorDiv(days + 2092591, 365.2468) + 1, eras: [{ code: 'am', first: 1 }], leapMonths: true },
    chinese: { icu: 'chinese', relatedYear: true, leapMonths: true },
    dangi: { icu: 'dangi', relatedYear: true, leapMonths: true },
};
const CALENDAR_ALIASES = { __proto__: null, islamicc: 'islamic-civil', 'ethiopic-amete-alem': 'ethioaa' };
const calendarCache = ObjectCreate(null);

/// The identifier of a calendar other than 'iso8601' for its lower-case name, or undefined.
function otherCalendar(id) {
    if (CALENDAR_ALIASES[id] !== undefined) id = CALENDAR_ALIASES[id];
    const c = CALENDARS[id];
    if (c === undefined || (c.icu !== undefined && icu() === null)) return undefined;
    return id;
}

function monthCodeText(n, leap) {
    return 'M' + pad(n, 2) + (leap ? 'L' : '');
}

/// The layout of ISO year y for the calendars with the months of ISO 8601.
function isoYearLayout(y) {
    const months = [];
    for (let m = 1; m <= 12; m++) months[m - 1] = { code: monthCodeText(m, false), days: isoDaysInMonth(y, m) };
    return { start: epochDays(y, 1, 1), months, length: isLeapYear(y) ? 366 : 365 };
}

/// The layout of year y of the Indian national calendar: it starts on March 22, or on March 21 in a leap year.
function indianYearLayout(y) {
    const leap = isLeapYear(y + 78);
    const months = [];
    for (let m = 1; m <= 12; m++) months[m - 1] = { code: monthCodeText(m, false), days: m === 1 ? (leap ? 31 : 30) : m <= 6 ? 31 : 30 };
    return { start: epochDays(y + 78, 3, leap ? 21 : 22), months, length: leap ? 366 : 365 };
}

/// The days from the epoch of the Hebrew calendar to the new year of year y, before the corrections.
function hebrewElapsedDays(y) {
    const months = floorDiv(235 * y - 234, 19);
    const day = 29 * months + floorDiv(12084 + 13753 * months, 25920);
    return mod(3 * (day + 1), 7) < 3 ? day + 1 : day;
}

/// The days from 1970-01-01 to the new year of year y of the Hebrew calendar.
function hebrewNewYear(y) {
    const before = hebrewElapsedDays(y - 1), at = hebrewElapsedDays(y), after = hebrewElapsedDays(y + 1);
    return -2092590 + at + (after - at === 356 ? 2 : at - before === 382 ? 1 : 0);
}

function hebrewYearLayout(y) {
    const start = hebrewNewYear(y);
    const length = hebrewNewYear(y + 1) - start;
    const leap = mod(7 * y + 1, 19) < 7;
    const months = [];
    const add = (code, days) => { months[months.length] = { code, days }; };
    for (let m = 1; m <= 12; m++) {
        add(monthCodeText(m, false), m === 2 ? (length % 10 === 5 ? 30 : 29) : m === 3 ? (length % 10 === 3 ? 29 : 30) : m % 2 === 1 ? 30 : 29);
        if (m === 5 && leap) add('M05L', 30);
    }
    return { start, months, length };
}

/// The layout of ICU's extended year y of an ICU calendar type.
function icuYearLayout(type, y) {
    const I = icu();
    const start = I.calendarYear(type, y);
    const months = [];
    let d = start;
    for (let k = 0; k < 14; k++) {
        const f = I.calendarDay(type, d);
        if (f[0] !== y) break;
        // ICU's length of a month can be a day off: the next month starts where ICU's day of the month is 1.
        let days = f[4];
        for (let n = 0; n < 3; n++) {
            const g = I.calendarDay(type, d + days);
            if (g[3] === 1) break;
            days += g[1] === f[1] && g[2] === f[2] && g[0] === y ? 1 : 1 - g[3];
        }
        months[k] = { code: monthCodeText(f[1] + 1, f[2] === 1), days };
        d += days;
    }
    return { start, months, length: d - start };
}

function calendarOf(id) {
    let cal = calendarCache[id];
    if (cal !== undefined) return cal;
    const c = CALENDARS[id];
    let layoutOf = c.layout, guess = c.guess;
    if (c.iso !== undefined) {
        layoutOf = y => isoYearLayout(y - c.iso);
        guess = days => dateOfDays(days).year + c.iso;
    } else if (c.icu !== undefined) {
        // ICU's year of the Chinese and the Dangi calendar counts from an epoch. Temporal's is the ISO year that the
        // calendar's year starts in.
        const offset = c.relatedYear ? icu().calendarDay(c.icu, epochDays(2000, 6, 1))[0] - 2000 : c.offset === undefined ? 0 : c.offset;
        layoutOf = y => icuYearLayout(c.icu, y + offset);
        guess = days => icu().calendarDay(c.icu, days)[0] - offset;
    }
    let layouts = ObjectCreate(null), count = 0;
    cal = {
        id,
        eras: c.eras,
        leapMonths: c.leapMonths === true,
        leapDays: c.leapDays,
        monthsInYear: c.leapMonths ? undefined : id === 'coptic' || id === 'ethiopic' || id === 'ethioaa' ? 13 : 12,
        /// The layout of arithmetic year y.
        year(y) {
            if (!(y >= -400000 && y <= 400000)) throw new RangeError('the year is outside of the supported range');
            let layout = layouts[y];
            if (layout === undefined) {
                layout = layoutOf(y);
                if (count++ > 400) {
                    layouts = ObjectCreate(null);
                    count = 0;
                }
                layouts[y] = layout;
            }
            return layout;
        },
        /// The date of the calendar for the days from 1970-01-01.
        dateOf(days) {
            let y = guess(days);
            let layout = cal.year(y);
            while (days < layout.start) layout = cal.year(--y);
            while (days >= layout.start + layout.length) layout = cal.year(++y);
            let rest = days - layout.start, month = 0;
            while (month < layout.months.length - 1 && rest >= layout.months[month].days) rest -= layout.months[month++].days;
            return { year: y, month: month + 1, day: rest + 1 };
        },
        dateFromFields(fields, overflow) {
            return calendarDateToISO(cal, fields, overflow, 'date');
        },
        yearMonthFromFields(fields, overflow) {
            return calendarDateToISO(cal, fields, overflow, 'year-month');
        },
        monthDayFromFields(fields, overflow) {
            return calendarMonthDayToISO(cal, fields, overflow);
        },
        fieldKeysToIgnore(additional) {
            const ignore = [];
            const keys = ownKeys(additional);
            for (let i = 0; i < keys.length; i++) {
                const k = keys[i];
                if (additional[k] === undefined) continue;
                ignore[ignore.length] = k;
                if (k === 'month') ignore[ignore.length] = 'monthCode';
                if (k === 'monthCode') ignore[ignore.length] = 'month';
                if (c.eras !== undefined && (k === 'era' || k === 'eraYear' || k === 'year')) {
                    ignore[ignore.length] = 'era';
                    ignore[ignore.length] = 'eraYear';
                    ignore[ignore.length] = 'year';
                }
            }
            return ignore;
        },
        get(date, field) {
            return calendarField(cal, date, field);
        },
        dateAdd(date, duration, overflow) {
            return nonISODateAdd(cal, date, duration, overflow);
        },
        dateUntil(one, two, largestUnit) {
            return nonISODateUntil(cal, one, two, largestUnit);
        },
    };
    calendarCache[id] = cal;
    return cal;
}

/// The days from 1970-01-01 to a date of the calendar.
function calendarDays(cal, year, month, day) {
    const layout = cal.year(year);
    let days = layout.start + day - 1;
    for (let m = 0; m < month - 1; m++) days += layout.months[m].days;
    return days;
}

/// The era of a date: [era, eraYear].
function eraOf(cal, date, year) {
    const eras = cal.eras;
    for (let i = 0; i < eras.length; i++) {
        const e = eras[i];
        if (e.from !== undefined ? compareISODate(date, e.from) >= 0 : e.reverse || year >= e.first || i === eras.length - 1)
            return [e.code, e.reverse ? e.first - year + 1 : year - e.first + 1];
    }
    return undefined;
}

function calendarField(cal, date, field) {
    switch (field) {
        case 'dayOfWeek': return isoDayOfWeek(date);
        case 'daysInWeek': return 7;
        case 'weekOfYear': case 'yearOfWeek': return undefined;
    }
    const days = dateDays(date);
    const d = cal.dateOf(days);
    const layout = cal.year(d.year);
    switch (field) {
        case 'era': return cal.eras === undefined ? undefined : eraOf(cal, date, d.year)[0];
        case 'eraYear': return cal.eras === undefined ? undefined : eraOf(cal, date, d.year)[1];
        case 'year': return d.year;
        case 'month': return d.month;
        case 'monthCode': return layout.months[d.month - 1].code;
        case 'day': return d.day;
        case 'dayOfYear': return days - layout.start + 1;
        case 'daysInMonth': return layout.months[d.month - 1].days;
        case 'daysInYear': return layout.length;
        case 'monthsInYear': return layout.months.length;
        case 'inLeapYear': return cal.leapMonths ? layout.months.length === 13 : layout.length === cal.leapDays;
    }
    return undefined;
}

/// The ordinal month of a month code in a year's layout, or 0.
function monthOfCode(layout, code) {
    for (let m = 0; m < layout.months.length; m++) if (layout.months[m].code === code) return m + 1;
    return 0;
}

/// Whether a calendar has a month code in any year.
function isCalendarMonthCode(cal, code) {
    const n = digits(code, 1, 2);
    if (code.length === 4) {
        if (!cal.leapMonths) return false;
        return cal.id === 'hebrew' ? n === 5 : n >= 1 && n <= 12;
    }
    return n >= 1 && n <= (cal.leapMonths ? 12 : cal.monthsInYear);
}

/// The ordinal month of a month code in a year. A leap month that the year does not have gives the month that takes
/// its place (Adar for Adar I, else the month of the same number), or a RangeError for 'reject'.
function resolveMonthCode(cal, layout, code, overflow) {
    let month = monthOfCode(layout, code);
    if (month === 0) {
        if (overflow === 'reject') throw new RangeError('the year does not have the month ' + code);
        month = monthOfCode(layout, cal.id === 'hebrew' ? 'M06' : slice(code, 0, 3));
    }
    return month;
}

/// CalendarResolveFields for a calendar other than ISO 8601: checks the fields and sets fields.year from the era.
function resolveFields(cal, fields, type) {
    const eras = cal.eras;
    const hasEra = eras !== undefined && (fields.era !== undefined || fields.eraYear !== undefined);
    if (hasEra && (fields.era === undefined || fields.eraYear === undefined)) throw new TypeError('era and eraYear go together');
    if (type !== 'month-day' && fields.year === undefined && !hasEra) throw new TypeError('the property year, or era and eraYear, is required');
    if (type !== 'year-month' && fields.day === undefined) throw new TypeError('the property day is required');
    if (fields.month === undefined && fields.monthCode === undefined) throw new TypeError('the property month or monthCode is required');
    if (type === 'month-day' && fields.month !== undefined && fields.year === undefined && !hasEra) throw new TypeError('a month by its number needs a year');
    if (hasEra) {
        let era;
        for (let i = 0; i < eras.length; i++) if (eras[i].code === fields.era || eras[i].alias === fields.era) era = eras[i];
        if (era === undefined) throw new RangeError('the calendar does not have the era');
        const year = era.reverse ? era.first - fields.eraYear + 1 : era.first + fields.eraYear - 1;
        if (fields.year !== undefined && fields.year !== year) throw new RangeError('year does not agree with era and eraYear');
        fields.year = year;
    }
    if (fields.monthCode !== undefined && !isCalendarMonthCode(cal, fields.monthCode)) throw new RangeError('the month code is not valid in the calendar');
}

/// The date of the calendar that the fields give in their year: { year, month, day }.
function resolveDate(cal, fields, overflow, day) {
    const layout = cal.year(fields.year);
    let month = fields.month;
    if (fields.monthCode !== undefined) {
        const m = resolveMonthCode(cal, layout, fields.monthCode, overflow);
        if (month !== undefined && month !== m) throw new RangeError('month and monthCode do not agree');
        month = m;
    } else if (month > layout.months.length) {
        if (overflow === 'reject') throw new RangeError('the year does not have the month');
        month = layout.months.length;
    }
    if (day > layout.months[month - 1].days) {
        if (overflow === 'reject') throw new RangeError('the month does not have the day');
        day = layout.months[month - 1].days;
    }
    return { year: fields.year, month, day };
}

function calendarDateToISO(cal, fields, overflow, type) {
    resolveFields(cal, fields, type);
    const d = resolveDate(cal, fields, overflow, type === 'date' ? fields.day : 1);
    return dateOfDays(calendarDays(cal, d.year, d.month, d.day));
}

/// The ISO date of a month code and a day in a year of the calendar near 1972: the latest that is not after
/// 1972-12-31, else the first after it. The years looked at are those of 1900 to 2100. `most` takes the longest that
/// the month is in them.
function referenceDate(cal, code, day, most) {
    const last = epochDays(1972, 12, 31);
    const lastYear = cal.dateOf(last).year;
    for (let i = 0; i < 201; i++) {
        const y = i <= 72 ? lastYear - i : lastYear + i - 72;
        const layout = cal.year(y);
        const month = monthOfCode(layout, code);
        if (month === 0) continue;
        const length = layout.months[month - 1].days;
        if (length > most.days) most.days = length;
        if (day > length) continue;
        const days = calendarDays(cal, y, month, day);
        if (days <= last || i > 72) return dateOfDays(days);
    }
    return undefined;
}

function calendarMonthDayToISO(cal, fields, overflow) {
    resolveFields(cal, fields, 'month-day');
    let code = fields.monthCode, day = fields.day;
    if (fields.year !== undefined) {
        // With a year, the month and the day are the ones of that year.
        const d = resolveDate(cal, fields, overflow, day);
        code = cal.year(d.year).months[d.month - 1].code;
        day = d.day;
    }
    // In the Chinese and the Dangi calendar, only these leap months have a day 30 in the years of 1900 to 2100.
    const rare = code.length === 4 && cal.id !== 'hebrew' && day >= 30 && !includes(['M03L', 'M04L', 'M05L', 'M06L', 'M07L'], code);
    let most = { days: 0 };
    let date = rare || (cal.leapMonths && day > 30) ? undefined : referenceDate(cal, code, day, most);
    if (date !== undefined) return date;
    if (overflow === 'reject') throw new RangeError('the calendar has no such month and day');
    if (cal.leapMonths && day > 30) day = 30;
    if (!rare) date = referenceDate(cal, code, day, most);
    if (date === undefined && code.length === 4) {
        // No year has the day in the leap month, or the leap month: the month of the same number takes its place.
        code = slice(code, 0, 3);
        most = { days: 0 };
        date = referenceDate(cal, code, day, most);
    }
    return date !== undefined ? date : referenceDate(cal, code, most.days, most);
}

/// The year and the ordinal month `months` after a year and month.
function addMonths(cal, year, month, months) {
    if (cal.monthsInYear !== undefined) {
        const n = cal.monthsInYear;
        const index = month - 1 + months;
        return { year: year + floorDiv(index, n), month: mod(index, n) + 1 };
    }
    if (MathAbs(months) > 13 * 800000) throw new RangeError('the date is outside of the supported range');
    month += months;
    while (month < 1) month += cal.year(--year).months.length;
    while (month > cal.year(year).months.length) month -= cal.year(year++).months.length;
    return { year, month };
}

function nonISODateAdd(cal, date, duration, overflow) {
    let days = dateDays(date);
    if (duration.years !== 0 || duration.months !== 0) {
        const d = cal.dateOf(days);
        const code = cal.year(d.year).months[d.month - 1].code;
        const year = d.year + duration.years;
        const ym = addMonths(cal, year, resolveMonthCode(cal, cal.year(year), code, overflow), duration.months);
        const length = cal.year(ym.year).months[ym.month - 1].days;
        if (d.day > length && overflow === 'reject') throw new RangeError('the month does not have the day');
        days = calendarDays(cal, ym.year, ym.month, MathMin(d.day, length));
    }
    days += duration.weeks * 7 + duration.days;
    if (MathAbs(days) > 100000001) throw new RangeError('the date is outside of the supported range');
    return dateOfDays(days);
}

/// The months from a year and month to another.
function monthsBetween(cal, y1, m1, y2, m2) {
    if (cal.monthsInYear !== undefined) return (y2 - y1) * cal.monthsInYear + m2 - m1;
    let n = m2 - m1;
    for (let y = y1; y < y2; y++) n += cal.year(y).months.length;
    for (let y = y2; y < y1; y++) n -= cal.year(y).months.length;
    return n;
}

function nonISODateUntil(cal, one, two, largestUnit) {
    const days1 = dateDays(one), days2 = dateDays(two);
    const sign = days1 < days2 ? 1 : days1 > days2 ? -1 : 0;
    let years = 0, months = 0, weeks = 0, start = days1;
    if (sign !== 0 && (largestUnit === 'year' || largestUnit === 'month')) {
        const a = cal.dateOf(days1), b = cal.dateOf(days2);
        const code = cal.year(a.year).months[a.month - 1].code;
        let year = a.year, month = a.month;
        if (largestUnit === 'year') {
            // The whole years from `one` that do not go past `two`. In the year of `two`, the month codes say which
            // is later: a leap month is after the month of its number, also in a year that does not have it. The
            // month that the year has for the month code of `one` must not be later either.
            const code2 = cal.year(b.year).months[b.month - 1].code;
            const later = c => sign * (c < code2 ? -1 : c > code2 ? 1 : a.day - b.day) > 0;
            for (years = b.year - a.year; years !== 0; years -= sign) {
                year = a.year + years;
                const layout = cal.year(year);
                month = resolveMonthCode(cal, layout, code, 'constrain');
                if (year !== b.year || !(later(code) || later(layout.months[month - 1].code))) break;
            }
            if (years === 0) {
                year = a.year;
                month = a.month;
            }
        }
        // The whole months after them.
        months = monthsBetween(cal, year, month, b.year, b.month);
        if (sign * (a.day - b.day) > 0) months -= sign;
        const ym = addMonths(cal, year, month, months);
        start = calendarDays(cal, ym.year, ym.month, MathMin(a.day, cal.year(ym.year).months[ym.month - 1].days));
    }
    let days = days2 - start;
    if (largestUnit === 'week') {
        weeks = MathTrunc(days / 7);
        days -= weeks * 7;
    }
    return { years: years + 0, months: months + 0, weeks: weeks + 0, days: days + 0 };
}
