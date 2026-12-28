// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Date over the calendar arithmetic of (src/lang/ecmascript/datecalc.cpp).
#include <algorithm>
#include <cmath>

#include "script/internal/ecmascript/datecalc.hpp"
#include "builtins_util.hpp"
#include "parts.hpp"
#include "script/internal/vm/jit.hpp"

namespace script {
namespace internal {
namespace vm {
namespace bi {

namespace dc = ecmascript::datecalc;

namespace {

struct DateState : NativeState
{
    double tv = dc::kNaN;
    std::size_t cellBytes() const override { return sizeof *this; }  // (when in its object's cell: `newNativeThis`)
};

DateState* stateOf(JSValue v)
{
    // In the object's own cell when `new Date` made it (`newNativeThis`), on the side for an instance of a subclass.
    if (isObject(v) && asObject(v)->cls() == ObjClass::Date) {
        JSObject* o = asObject(v);
        Rare* r = o->rare();
        return static_cast<DateState*>(r && r->ext ? r->ext : o->embeddedState());
    }
    return nullptr;
}

}  // namespace

double dateTime(JSObject* date) noexcept { return stateOf(toJSValue(date))->tv; }

namespace {

DateState* thisDate(VM& vm, JSValue self)
{
    if (DateState* d = stateOf(self))
        return d;
    typeError(vm, "this is not a Date object.");
    return nullptr;
}

JSValue text(VM& vm, const std::string& ascii) { return makeString(vm, std::string_view(ascii)); }

bool numberOf(VM& vm, const JSValue* args, std::uint32_t argc, std::uint32_t i, double* out)
{
    return toNumber(vm, arg(args, argc, i), out);
}

/// The time value of `new Date(y, m, ...)` and `Date.UTC(...)`, before the zone: false with an exception pending.
bool fromComponents(VM& vm, const JSValue* args, std::uint32_t argc, double* out)
{
    double parts[7] = {dc::kNaN, 0, 1, 0, 0, 0, 0};
    for (std::uint32_t i = 0; i < 7; ++i)
        if (i < argc && !toNumber(vm, args[i], &parts[i]))
            return false;
    double year = parts[0];
    if (!std::isnan(year)) {
        const double yi = dc::integerOrInfinity(year);
        if (yi >= 0 && yi <= 99)
            year = 1900 + yi;
    }
    *out = dc::makeDate(dc::makeDay(year, parts[1], parts[2]), dc::makeTime(parts[3], parts[4], parts[5], parts[6]));
    return true;
}

NATIVE(dateCtor)
{
    UNUSED();
    if (vm.newTarget.isUndefined() || !isObject(self))
        return text(vm, dc::toDateText(dc::nowMillis()));
    JSObject* o = asObject(self);
    DateState* state = stateOf(self);  // (made with the object by `new Date`)
    if (!state) {
        state = new DateState();
        Rare& rare = o->rareOf(vm);
        delete rare.ext;
        rare.ext = state;
        o->h.cls = std::uint8_t(ObjClass::Date);  // (after the state is there: a Date with none has it in its cell)
    }
    if (argc == 0) {
        state->tv = dc::timeClip(dc::nowMillis());
    } else if (argc == 1) {
        if (DateState* other = stateOf(args[0])) {
            state->tv = other->tv;
        } else {
            JSValue prim = toPrimitiveHint(vm, args[0], 0);
            if (prim.isException())
                return prim;
            if (isString(prim)) {
                state->tv = dc::parseDate(asString(prim)->text());
            } else {
                double d;
                const bool ok = toNumber(vm, prim, &d);
                if (!ok) {
                    release(prim);
                    return JSValue::exception();
                }
                state->tv = dc::timeClip(d);
            }
            release(prim);
        }
    } else {
        double local;
        if (!fromComponents(vm, args, argc, &local))
            return JSValue::exception();
        state->tv = dc::timeClip(dc::utcOf(local));
    }
    retain(self);
    return self;
}

NATIVE(dateNowFn)
{
    UNUSED();
    return JSValue::boxNumber(dc::nowMillis());
}

NATIVE(dateParse)
{
    UNUSED();
    JSValue s = toStringValue(vm, arg(args, argc, 0));
    if (s.isException())
        return s;
    const double d = dc::parseDate(asString(s)->text());
    release(s);
    return JSValue::boxNumber(d);
}

NATIVE(dateUTC)
{
    UNUSED();
    double tv;
    if (!fromComponents(vm, args, argc, &tv))
        return JSValue::exception();
    return JSValue::boxNumber(dc::timeClip(tv));
}

NATIVE(dateGetTime)
{
    UNUSED();
    DateState* d = thisDate(vm, self);
    if (!d)
        return JSValue::exception();
    return JSValue::boxNumber(d->tv);
}

NATIVE(dateTimezoneOffset)
{
    UNUSED();
    DateState* d = thisDate(vm, self);
    if (!d)
        return JSValue::exception();
    // In whole minutes, as the other engines give it: the local mean times before the standard ones have seconds. (+0: never -0.)
    return JSValue::boxNumber(std::isnan(d->tv) ? dc::kNaN : std::trunc((d->tv - dc::localTime(d->tv)) / dc::kMsPerMinute) + 0.0);
}

NATIVE(dateGetter)
{
    UNUSED();
    DateState* d = thisDate(vm, self);
    if (!d)
        return JSValue::exception();
    if (std::isnan(d->tv))
        return JSValue::boxNumber(dc::kNaN);
    // data: the part (`datecalc::partOf`), times two, plus one for local time.
    const auto bits = reinterpret_cast<std::uintptr_t>(data);
    return JSValue::boxNumber(dc::partOf(d->tv, bits & 1, unsigned(bits >> 1)));
}

NATIVE(dateGetYear)
{
    UNUSED();
    DateState* d = thisDate(vm, self);
    if (!d)
        return JSValue::exception();
    return JSValue::boxNumber(std::isnan(d->tv) ? dc::kNaN : dc::yearFromTime(dc::localTime(d->tv)) - 1900);
}

NATIVE(dateSetter)
{
    UNUSED();
    DateState* d = thisDate(vm, self);
    if (!d)
        return JSValue::exception();
    // data: first field (0 ms .. 6 year) | most arguments << 4 | local << 8
    const auto bits = reinterpret_cast<std::uintptr_t>(data);
    const int first = int(bits & 15), most = int((bits >> 4) & 15);
    const bool local = (bits >> 8) & 1;
    double tv = d->tv;
    double given[4] = {0, 0, 0, 0};
    const int count = int(std::min<std::uint32_t>(std::max<std::uint32_t>(argc, 1), std::uint32_t(most)));
    for (int i = 0; i < count; ++i)
        if (!numberOf(vm, args, argc, std::uint32_t(i), &given[i]))
            return JSValue::exception();
    const bool invalid = std::isnan(tv);
    if (invalid && first != 6)
        return JSValue::boxNumber(dc::kNaN);
    // (setFullYear of an invalid date starts from the time +0 as it is, not from its local time.)
    const double t = invalid ? 0 : local ? dc::localTime(tv) : tv;
    double fields[7];  // (the day's or the time's: `datecalc::partOf` has the day of the week between them)
    for (unsigned k = first >= 4 ? 0 : 3; k < (first >= 4 ? 3u : 7u); ++k)
        fields[k] = dc::partOf(t, false, k < 3 ? k : k + 1);
    const int start = 6 - first;
    for (int i = 0; i < count; ++i)
        fields[start + i] = given[i];
    double result;
    if (first >= 4)
        result = dc::makeDate(dc::makeDay(fields[0], fields[1], fields[2]), dc::timeWithinDay(t));
    else
        result = dc::makeDate(dc::day(t), dc::makeTime(fields[3], fields[4], fields[5], fields[6]));
    d->tv = dc::timeClip(local ? dc::utcOf(result) : result);
    return JSValue::boxNumber(d->tv);
}

NATIVE(dateSetYear)
{
    UNUSED();
    DateState* d = thisDate(vm, self);
    if (!d)
        return JSValue::exception();
    double y;
    if (!numberOf(vm, args, argc, 0, &y))
        return JSValue::exception();
    if (std::isnan(y)) {
        d->tv = dc::kNaN;
        return JSValue::boxNumber(d->tv);
    }
    const double yi = std::trunc(y);
    const double year = yi >= 0 && yi <= 99 ? yi + 1900 : y;
    const double t = std::isnan(d->tv) ? 0 : dc::localTime(d->tv);
    const double day = dc::makeDay(year, dc::monthFromTime(t), dc::dateFromTime(t));
    d->tv = dc::timeClip(dc::utcOf(dc::makeDate(day, dc::timeWithinDay(t))));
    return JSValue::boxNumber(d->tv);
}

NATIVE(dateSetTime)
{
    UNUSED();
    DateState* d = thisDate(vm, self);
    if (!d)
        return JSValue::exception();
    double v;
    if (!numberOf(vm, args, argc, 0, &v))
        return JSValue::exception();
    d->tv = dc::timeClip(v);
    return JSValue::boxNumber(d->tv);
}

NATIVE(dateFormat)
{
    UNUSED();
    DateState* d = thisDate(vm, self);
    if (!d)
        return JSValue::exception();
    const int which = int(reinterpret_cast<std::intptr_t>(data));
    // 0 toString, 1 toDateString, 2 toTimeString, 3 toUTCString, 4 toISOString, 5 toLocaleString, 6 toLocaleDateString,
    // 7 toLocaleTimeString
    const double tv = d->tv;
    if (which == 4) {
        if (!std::isfinite(tv))
            return vm.throwError(ErrorCode::RangeError, "Invalid time value");
    } else if (std::isnan(tv)) {
        return text(vm, "Invalid Date");
    }
    if (which >= 5) {
        // Intl's text, when the system has ICU: what a DateTimeFormat of the locales and options gives.
        const char* const required = which == 5 ? "any" : which == 6 ? "date" : "time";
        const Handle need = Handle::adopt(text(vm, required));
        const Handle defaults = Handle::adopt(text(vm, which == 5 ? "all" : required));
        const JSValue forIntl[] = {JSValue::boxNumber(tv), arg(args, argc, 0), arg(args, argc, 1), need.get(), defaults.get()};
        if (JSValue out; intlCall(vm, "dateToLocaleString", forIntl, 5, &out))
            return out;
    }
    char buf[dc::kDateTextMax];
    const std::size_t n = dc::formatDate(tv, dc::DateForm(which), buf);
    char16_t units[dc::kDateTextMax + 64];
    char16_t* to = std::copy(buf, buf + n, units);
    if (which == 0 || which == 2) {
        const std::string name = dc::zoneName(tv);  // (empty for a zone the host names none)
        if (name.size() > 60 || !std::all_of(name.begin(), name.end(), [](char c) { return c > 0; }))
            return text(vm, std::string(buf, n) + " (" + name + ")");
        if (!name.empty()) {
            *to++ = u' ';
            *to++ = u'(';
            to = std::copy(name.begin(), name.end(), to);
            *to++ = u')';
        }
    }
    // (A text of a time is made for one use: not entered in the table of strings.)
    return textOnce(vm, std::u16string_view(units, std::size_t(to - units)));
}

NATIVE(dateToJSON)
{
    UNUSED();
    JSValue tv = toPrimitive(vm, self, false);
    if (tv.isException())
        return tv;
    const bool bad = tv.isNumber() && !std::isfinite(tv.asNumber());
    release(tv);
    if (bad)
        return JSValue::null();
    Key k = vm.internKey(std::string_view("toISOString"));
    JSValue f = getProperty(vm, self, k);
    detail::decRef(k);
    if (f.isException())
        return f;
    Handle keep = Handle::adopt(f);
    return vm.call(f, self, nullptr, 0);
}

NATIVE(dateToPrimitive)
{
    UNUSED();
    if (!isObject(self))
        return typeError(vm, "Date.prototype[Symbol.toPrimitive] called on something not an object");
    const JSValue hint = arg(args, argc, 0);
    bool asNumber;
    if (isString(hint) && asString(hint)->text() == u"number")
        asNumber = true;
    else if (isString(hint) && (asString(hint)->text() == u"string" || asString(hint)->text() == u"default"))
        asNumber = false;
    else
        return typeError(vm, "invalid hint for Date.prototype[Symbol.toPrimitive]");
    for (const char* name : {asNumber ? "valueOf" : "toString", asNumber ? "toString" : "valueOf"}) {
        Key k = vm.internKey(std::string_view(name));
        JSValue f = getProperty(vm, self, k);
        detail::decRef(k);
        if (f.isException())
            return f;
        Handle keep = Handle::adopt(f);
        if (!isFunction(f))
            continue;
        JSValue r = vm.call(f, self, nullptr, 0);
        if (r.isException() || !isObject(r))
            return r;
        release(r);
    }
    return typeError(vm, "cannot convert the date to a primitive value");
}

#if SCRIPT_TEMPORAL
NATIVE(dateToTemporalInstant)
{
    UNUSED();
    DateState* d = thisDate(vm, self);
    if (!d)
        return JSValue::exception();
    const JSValue tv = JSValue::boxNumber(d->tv);
    return temporalCall(vm, "dateToTemporalInstant", &tv, 1);
}
#endif

}  // namespace

void installDate(VM& vm)
{
    JSObject* proto = vm.newObject(vm.protos.object);
    vm.setIntrinsic(&vm.protos.date, proto);
    JSFunction* ctor = constructor(vm, "Date", dateCtor, 7, proto);
    method(vm, ctor, "now", dateNowFn, 0)->flags |= JSFunction::kLeaf;
    method(vm, ctor, "parse", dateParse, 1);
    method(vm, ctor, "UTC", dateUTC, 7);
    method(vm, proto, "getTime", dateGetTime, 0);
    method(vm, proto, "valueOf", dateGetTime, 0);
    method(vm, proto, "getTimezoneOffset", dateTimezoneOffset, 0);
    method(vm, proto, "getYear", dateGetYear, 0);
    method(vm, proto, "setYear", dateSetYear, 1);
    // In the order of `datecalc::partOf`.
    static const char* const kGetNames[] = {"FullYear", "Month", "Date", "Day", "Hours", "Minutes", "Seconds", "Milliseconds"};
    for (std::uintptr_t i = 0; i < sizeof(kGetNames) / sizeof(kGetNames[0]); ++i) {
        method(vm, proto, (std::string("get") + kGetNames[i]).c_str(), dateGetter, 0, reinterpret_cast<void*>(i * 2 + 1));
        method(vm, proto, (std::string("getUTC") + kGetNames[i]).c_str(), dateGetter, 0, reinterpret_cast<void*>(i * 2));
    }
    struct Set
    {
        const char* name;
        int first, most;
    };
    for (const Set& s : {Set{"Milliseconds", 0, 1}, Set{"Seconds", 1, 2}, Set{"Minutes", 2, 3}, Set{"Hours", 3, 4},
                         Set{"Date", 4, 1}, Set{"Month", 5, 2}, Set{"FullYear", 6, 3}}) {
        method(vm, proto, (std::string("set") + s.name).c_str(), dateSetter, s.most,
               reinterpret_cast<void*>(std::uintptr_t(s.first | (s.most << 4) | (1 << 8))));
        method(vm, proto, (std::string("setUTC") + s.name).c_str(), dateSetter, s.most,
               reinterpret_cast<void*>(std::uintptr_t(s.first | (s.most << 4))));
    }
    method(vm, proto, "setTime", dateSetTime, 1);
    struct Fmt
    {
        const char* name;
        int which;
    };
    for (const Fmt& f : {Fmt{"toString", 0}, Fmt{"toDateString", 1}, Fmt{"toTimeString", 2}, Fmt{"toUTCString", 3},
                         Fmt{"toISOString", 4}, Fmt{"toLocaleString", 5}, Fmt{"toLocaleDateString", 6},
                         Fmt{"toLocaleTimeString", 7}})
        method(vm, proto, f.name, dateFormat, 0, reinterpret_cast<void*>(std::intptr_t(f.which)));
    {
        Key from = vm.internKey(std::string_view("toUTCString"));
        Key to = vm.internKey(std::string_view("toGMTString"));
        if (JSValue* f = proto->findOwn(vm, from)) {
            retain(*f);
            proto->putOwn(vm, to, *f, attr::kWritable | attr::kConfigurable);
        }
        detail::decRef(from);
        detail::decRef(to);
    }
    method(vm, proto, "toJSON", dateToJSON, 1);
#if SCRIPT_TEMPORAL
    method(vm, proto, "toTemporalInstant", dateToTemporalInstant, 0);
#endif
    symbolMethod(vm, proto, vm.atoms.symToPrimitive, "[Symbol.toPrimitive]", dateToPrimitive, 1);
    proto->setAttrs(vm, vm.atoms.symToPrimitive, attr::kConfigurable);
    release(toJSValue(proto));
}

namespace {

/// A Date with its time value in its own cell, where `stateOf` finds it.
JSObject* newDateCell(VM& vm, Shape* root)
{
    auto* o = static_cast<JSObject*>(vm.allocCell(JSObject::bytesFor(3) + sizeof(DateState), Kind::Object, ObjClass::Date, 3));
    o->h.shape = root->id;
    o->slots = nullptr;
    ::new (static_cast<void*>(o->embeddedState())) DateState();
    return o;
}

}  // namespace

JSObject* cloneDate(VM& vm, JSObject* from)
{
    JSObject* o = newDateCell(vm, vm.rootShapeFor(vm.protos.date, 3));
    stateOf(toJSValue(o))->tv = stateOf(toJSValue(from))->tv;
    return o;
}

}  // namespace bi

JSObject* newNativeThis(VM& vm, JSFunction* f, Shape* root)
{
    const Rare* r = f->rare();
    if (r && r->native == tableCtorNative())
        return newTableObject(vm, f, root);
    if (!r || r->native != bi::dateCtor)
        return vm.newObject(root, 3);
    return bi::newDateCell(vm, root);
}

FastNative dateCtorNative() noexcept { return bi::dateCtor; }
FastNative dateGetTimeNative() noexcept { return bi::dateGetTime; }
FastNative dateGetterNative() noexcept { return bi::dateGetter; }

JSObject* newDateQuick(VM& vm, JSValue from, std::uint32_t argc)
{
    double tv;
    if (argc == 0)
        tv = bi::dc::timeClip(bi::dc::nowMillis());
    else if (from.isNumber())
        tv = bi::dc::timeClip(from.asNumber());
    else if (const bi::DateState* other = bi::stateOf(from))
        tv = other->tv;
    else
        return nullptr;
    JSObject* o = bi::newDateCell(vm, vm.rootShapeFor(vm.protos.date, 3));
    static_cast<bi::DateState*>(o->embeddedState())->tv = tv;
    return o;
}

JSObject* newDateOf(VM& vm, const JSValue* args, std::uint32_t argc)
{
    for (std::uint32_t i = 0; i < argc; ++i)
        if (!args[i].isNumber())
            return nullptr;
    double local;
    bi::fromComponents(vm, args, argc, &local);
    JSObject* const o = bi::newDateCell(vm, vm.rootShapeFor(vm.protos.date, 3));
    static_cast<bi::DateState*>(o->embeddedState())->tv = bi::dc::timeClip(bi::dc::utcOf(local));
    return o;
}

bool datePartQuick(JSValue self, std::uintptr_t part, JSValue* out)
{
    const bi::DateState* d = bi::stateOf(self);
    if (!d)
        return false;
    if (std::isnan(d->tv)) {
        *out = JSValue::boxNumber(bi::dc::kNaN);
        return true;
    }
    if (part & 1) {
        VM::DateParts& p = vmOf(asObject(self)).dateParts;
        std::uint64_t time;
        std::memcpy(&time, &d->tv, sizeof time);
        if (p.asked == time) {
            for (unsigned k = 0; k < 8; ++k)
                p.at[k] = std::int32_t(bi::dc::partOf(d->tv, true, k));
            p.time = time;
            p.epoch = bi::dc::zoneEpoch().load(std::memory_order_relaxed);
            p.uses = 500;
        }
        p.asked = time;
    }
    *out = JSValue::boxNumber(bi::dc::partOf(d->tv, part & 1, unsigned(part >> 1)));
    return true;
}

std::int32_t dateTimeOffset() noexcept
{
    static const bi::DateState state;
    return std::int32_t(JSObject::bytesFor(3)) + std::int32_t(reinterpret_cast<const char*>(&state.tv) - reinterpret_cast<const char*>(&state));
}

bool dateTimeQuick(JSValue self, JSValue* out) noexcept
{
    const bi::DateState* d = bi::stateOf(self);
    if (d)
        *out = JSValue::boxNumber(d->tv);
    return d != nullptr;
}

bool dateNumber(VM& vm, JSObject* o, double* out)
{
    const bi::DateState* const d = bi::stateOf(toJSValue(o));
    if (!d)
        return false;
    const Shape* const shape = o->shapeOf(vm);
    JSObject* const proto = vm.protos.date;
    if (shape->count || shape->isDictionary() || shape->proto != proto || !proto)
        return false;
    if (vm.dateEpoch != vm.globalEpoch || vm.dateProto != proto) {
        const auto has = [&](Key name, auto made) {
            std::uint8_t attrs = 0;
            const JSValue* const slot = proto->findOwn(vm, name, &attrs);
            const Rare* const r = slot && !(attrs & attr::kAccessor) && isFunction(*slot) ? asObject(*slot)->rare() : nullptr;
            return r && r->native == made;
        };
        if (!has(vm.atoms.symToPrimitive, bi::dateToPrimitive) || !has(vm.atoms.valueOf_, bi::dateGetTime) || !vm.watchMethod(proto, proto))
            return false;
        vm.dateEpoch = vm.globalEpoch;
        vm.dateProto = proto;
    }
    *out = d->tv;
    return true;
}

}  // namespace vm
}  // namespace internal
}  // namespace script
