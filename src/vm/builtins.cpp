// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The built-in objects of the vm core: Object, Function, Array, String, Number, Boolean, Math and the error classes.
// The rest of the standard library is in the builtins_*.cpp files beside this one.
#if defined(__aarch64__)
#include <arm_neon.h>
#elif defined(__x86_64__)
#include <emmintrin.h>
#include <immintrin.h>
#endif
#include <algorithm>
#include <charconv>
#include <cmath>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>

#include "base/hash.hpp"
#include "base/number.hpp"
#include "base/utf16.hpp"
#include "script/internal/decimal.hpp"
#include "script/internal/ecmascript/numconv.hpp"
#include "script/internal/stack_guard.hpp"
#include "script/internal/ecmascript/unicode.hpp"
#include "script/internal/ecmascript/object.hpp"
#include "script/internal/vm/convert.hpp"
#include "script/internal/vm/image.hpp"
#include "script/internal/vm/host.hpp"
#include "script/internal/vm/jit.hpp"
#include "script/internal/vm/object.hpp"
#include "script/internal/vm/operators.hpp"
#include "script/internal/vm/typed.hpp"
#include "builtins_util.hpp"
#include "parts.hpp"

namespace script {
namespace internal {
namespace vm {

namespace {

/// Where a stack's text is put together: empty, with the room the last one needed (up to 64 KiB of it kept).
std::string& stackText()
{
    thread_local std::string text;
    if (text.capacity() > (std::size_t(64) << 10))
        std::string().swap(text);
    text.clear();
    return text;
}

}  // namespace

namespace {

using namespace bi;

JSArray* thisArray(VM& vm, JSValue self)
{
    if (!isObject(self) || !hasElems(asObject(self))) {
        typeError(vm, "this is not an array");
        return nullptr;
    }
    return static_cast<JSArray*>(asObject(self));
}

/// The array a read-only method works on: the receiver itself, or, for an array-like (an object with a `length`, a
/// string, a typed array), a copy of its elements that lives as long as this does. With `holes` false the copy has what
/// a read of each index gives and no hole (`join` does not ask whether an index is there).
struct ArrayView
{
    Handle holder;
    JSArray* a = nullptr;

    ArrayView(VM& vm, JSValue self, bool holes = true)
    {
        if (hasElems(self)) {
            a = static_cast<JSArray*>(asObject(self));
            return;
        }
        if (self.isNullish()) {
            typeError(vm, "Array.prototype method called on incompatible receiver " + describe(vm, self));
            return;
        }
        double n = 0;
        if (isString(self)) {
            n = asString(self)->length;
        } else {
            JSValue len = getProperty(vm, self, vm.atoms.length);
            if (len.isException())
                return;
            const bool ok = toNumber(vm, len, &n);
            release(len);
            if (!ok)
                return;
            n = n != n ? 0 : std::max(0.0, std::trunc(n));
            if (n > 4294967295.0) {
                vm.throwError(ErrorCode::RangeError, "Invalid array length");
                return;
            }
        }
        JSArray* copy = vm.newArray(vm.protos.array, 0, std::uint32_t(std::min(n, 1048576.0)));
        holder = Handle::adopt(toJSValue(copy));
        for (std::uint32_t i = 0; i < std::uint32_t(n); ++i) {
            Key k = toPropertyKey(vm, JSValue::boxNumber(double(i)));
            if (!k)
                return;
            const bool has = !holes || isString(self) || hasProperty(vm, self, k);
            JSValue v = has ? getProperty(vm, self, k) : JSValue::hole();
            detail::decRef(k);
            if (v.isException())
                return;
            copy->append(vm, v);
        }
        a = copy;
    }
};

/// A relative index, as `slice` and friends clamp it.
bool relativeIndex(VM& vm, JSValue v, std::int64_t length, std::int64_t fallback, std::int64_t* out)
{
    if (v.isUndefined()) {
        *out = fallback;
        return true;
    }
    if (v.isInt32()) {
        const std::int64_t i = v.asInt32();
        *out = i < 0 ? std::max<std::int64_t>(0, length + i) : std::min<std::int64_t>(i, length);
        return true;
    }
    double d;
    if (!toNumber(vm, v, &d))
        return false;
    if (d != d)
        d = 0;
    d = std::trunc(d);
    if (d < 0)
        d = std::max(0.0, double(length) + d);
    else
        d = std::min(d, double(length));
    *out = std::int64_t(d);
    return true;
}

// ------------------------------------------------------------------- global ---

/// The arguments of a `console` call as one line of text, `log`'s way.
std::string consoleLine(VM& vm, const JSValue* args, std::uint32_t argc)
{
    std::string line;
    for (std::uint32_t i = 0; i < argc; ++i) {
        if (i)
            line += ' ';
        if (isObject(args[i]) && !isFunction(args[i])) {
            line += host::inspectValue(vm, args[i]);
            continue;
        }
        JSValue s = toStringValue(vm, args[i]);
        if (s.isException()) {
            vm.clearException();
            line += "[object]";
            continue;
        }
        line += toUtf8(asString(s)->text());
        release(s);
    }
    return line;
}

NATIVE(consoleLog)
{
    UNUSED();
    std::string line = consoleLine(vm, args, argc);
    line += '\n';
    vm.ctx.write(fromUtf8(line), data != nullptr);
    return JSValue::undefined();
}

/// `console.assert(value, ...message)`: nothing when the value is truthy, else "Assertion failed", the message after a
/// colon, on the error stream (as Node writes it).
NATIVE(consoleAssert)
{
    UNUSED();
    if (argc > 0 && toBoolean(args[0]))
        return JSValue::undefined();
    std::string line = "Assertion failed";
    if (argc > 1)
        line += ": " + consoleLine(vm, args + 1, argc - 1);
    line += '\n';
    vm.ctx.write(fromUtf8(line), true);
    return JSValue::undefined();
}

}  // namespace

/// `parseInt(v, r)` of the usual arguments, without a call that may run script or a frame of the long way: a number in base
/// 10, or a flat string of up to nine decimal digits after an optional '-' in base 10. False for anything else.
bool parseIntQuick(JSValue v, JSValue r, JSValue* out) noexcept
{
    // A number, in base 10: its text has digits, a point and a sign only (no exponent) between 1e-6 and 1e21, and what
    // is before the point is the number with its fraction cut off (`parseInt(-0.5)` is -0, as the cut is).
    if (r.isUndefined()) {
        if (v.isInt32()) {
            *out = v;
            return true;
        }
        if (v.isDouble()) {
            const double d = v.asDouble(), m = std::fabs(d);
            if (m == 0) {
                *out = JSValue::int32(0);
                return true;
            }
            if (m >= 1e-6 && m < 1e21) {
                *out = JSValue::boxNumber(std::trunc(d));
                return true;
            }
        }
    }
    // A flat string of up to nine decimal digits after an optional '-', base 10: the int32 itself, in one pass.
    if (isString(v) && (r.isUndefined() || (r.isInt32() && r.asInt32() == 10)) && !readInPieces(asString(v))) {
        const StringView text = asString(v)->text();
        std::size_t i = 0;
        const bool negative = !text.empty() && text[0] == u'-';
        i += negative;
        const std::size_t first = i;
        std::int32_t n = 0;
        while (i < text.size() && i - first < 9 && text[i] >= u'0' && text[i] <= u'9')
            n = n * 10 + std::int32_t(text[i++] - u'0');
        const bool more = i < text.size() && ((text[i] >= u'0' && text[i] <= u'9') || text[i] == u'x' || text[i] == u'X');
        if (i != first && !more) {
            *out = negative && n == 0 ? JSValue::boxDouble(-0.0) : JSValue::int32(negative ? -n : n);
            return true;
        }
    }
    return false;
}

namespace {

NATIVE(parseIntImpl)
{
    UNUSED();
    if (JSValue quick; parseIntQuick(arg(args, argc, 0), arg(args, argc, 1), &quick))
        return quick;
    JSValue s = toStringValue(vm, arg(args, argc, 0));
    if (s.isException())
        return s;
    double radixD = 10;
    JSValue radixArg = arg(args, argc, 1);
    if (!radixArg.isUndefined() && !toNumber(vm, radixArg, &radixD)) {
        release(s);
        return JSValue::exception();
    }
    int radix = int(toInt32(radixD));
    const bool prefixed = radix == 0 || radix == 16 || radixArg.isUndefined();
    if (radix == 0)
        radix = 10;
    if (readInPieces(asString(s)) && radix >= 2 && radix <= 36) {
        ecmascript::IntegerScanner scanner(radix, prefixed);
        readPieces(asString(s), scanner);
        release(s);
        return JSValue::boxNumber(scanner.finish());
    }
    StringView text = asString(s)->text();
    std::size_t i = 0;
    while (i < text.size() && ecmascript::isWhiteSpace(text[i]))
        ++i;
    bool negative = false;
    if (i < text.size() && (text[i] == u'-' || text[i] == u'+'))
        negative = text[i++] == u'-';
    if (prefixed && i + 1 < text.size() && text[i] == u'0' && (text[i + 1] == u'x' || text[i + 1] == u'X')) {
        radix = 16;
        i += 2;
    }
    JSValue result;
    if (radix < 2 || radix > 36) {
        result = JSValue::boxDouble(std::nan(""));
    } else {
        double n = 0;
        bool any = false;
        if (radix == 10) {
            // Exactly the nearest double of the digits, however many there are.
            // (Fifteen digits or fewer are a whole number that a double holds as it is.)
            const std::size_t first = i;
            std::uint64_t whole = 0;
            for (; i < text.size() && text[i] >= u'0' && text[i] <= u'9'; ++i)
                if (i - first < 15)
                    whole = whole * 10 + std::uint64_t(text[i] - u'0');
            any = i != first;
            if (i - first <= 15) {
                n = double(whole);
            } else {
                ecmascript::KeptDigits digits;
                for (std::size_t k = first; k < i; ++k)
                    digits.digit(int(text[k] - u'0'), false);
                n = digits.value(false, 0);
            }
            i = text.size();
        }
        if (radix != 10) {
            ecmascript::RadixDigits other(radix);
            for (; i < text.size(); ++i) {
                const char16_t c = text[i];
                int digit;
                if (c >= u'0' && c <= u'9')
                    digit = c - u'0';
                else if (c >= u'a' && c <= u'z')
                    digit = c - u'a' + 10;
                else if (c >= u'A' && c <= u'Z')
                    digit = c - u'A' + 10;
                else
                    break;
                if (digit >= radix)
                    break;
                other.digit(digit);
                any = true;
            }
            n = other.value();
        }
        result = any ? JSValue::boxNumber(negative ? -n : n) : JSValue::boxDouble(std::nan(""));
    }
    release(s);
    return result;
}

NATIVE(parseFloatImpl)
{
    UNUSED();
    // Plain decimals (digits, at most one point, at most 15 digits in all, no exponent) of a flat string: the digits as a
    // whole number, divided once by a power of ten. Both are exact in a double, so the quotient is correctly rounded.
    if (const JSValue v = arg(args, argc, 0); isString(v) && !readInPieces(asString(v))) {
        static constexpr double kTens[] = {1e0, 1e1, 1e2, 1e3, 1e4, 1e5, 1e6, 1e7, 1e8, 1e9, 1e10, 1e11, 1e12, 1e13, 1e14, 1e15};
        const StringView text = asString(v)->text();
        std::size_t i = 0;
        const bool negative = !text.empty() && text[0] == u'-';
        i += negative;
        std::uint64_t whole = 0;
        int count = 0, fraction = -1;
        for (; i < text.size() && count <= 15; ++i) {
            const char16_t c = text[i];
            if (c >= u'0' && c <= u'9') {
                whole = whole * 10 + std::uint64_t(c - u'0');
                ++count;
                fraction += fraction >= 0;
            } else if (c == u'.' && fraction < 0) {
                fraction = 0;
            } else {
                break;
            }
        }
        const bool stop = i == text.size() || !(text[i] == u'e' || text[i] == u'E' || (text[i] >= u'0' && text[i] <= u'9'));
        if (count > 0 && count <= 15 && stop) {
            const double d = double(whole) / kTens[fraction > 0 ? fraction : 0];
            return JSValue::boxNumber(negative ? -d : d);
        }
    }
    JSValue s = toStringValue(vm, arg(args, argc, 0));
    if (s.isException())
        return s;
    if (readInPieces(asString(s))) {
        ecmascript::NumberScanner scanner(ecmascript::NumberScanner::Mode::Prefix);
        readPieces(asString(s), scanner);
        release(s);
        return JSValue::boxNumber(scanner.finish());
    }
    StringView text = asString(s)->text();
    std::size_t i = 0;
    while (i < text.size() && ecmascript::isWhiteSpace(text[i]))
        ++i;
    // The longest prefix that reads as a decimal literal.
    std::size_t end = i;
    bool digits = false, dot = false, exp = false;
    if (end < text.size() && (text[end] == u'-' || text[end] == u'+'))
        ++end;
    std::size_t sign = end;
    if (text.substr(end, 8) == u"Infinity") {
        release(s);
        return JSValue::boxDouble(text[i] == u'-' ? -std::numeric_limits<double>::infinity() : std::numeric_limits<double>::infinity());
    }
    std::size_t good = i;
    for (; end < text.size(); ++end) {
        const char16_t c = text[end];
        if (c >= u'0' && c <= u'9') {
            digits = true;
            good = end + 1;
        } else if (c == u'.' && !dot && !exp) {
            dot = true;
        } else if ((c == u'e' || c == u'E') && digits && !exp) {
            exp = true;
            if (end + 1 < text.size() && (text[end + 1] == u'-' || text[end + 1] == u'+'))
                ++end;
        } else {
            break;
        }
    }
    (void)sign;
    JSValue result = digits ? JSValue::boxNumber(ecmascript::stringToNumber(text.substr(i, good - i))) : JSValue::boxDouble(std::nan(""));
    release(s);
    return result;
}

NATIVE(isNaNImpl)
{
    UNUSED();
    double d;
    if (!toNumber(vm, arg(args, argc, 0), &d))
        return JSValue::exception();
    return JSValue::boolean(d != d);
}

NATIVE(isFiniteImpl)
{
    UNUSED();
    double d;
    if (!toNumber(vm, arg(args, argc, 0), &d))
        return JSValue::exception();
    return JSValue::boolean(std::isfinite(d));
}

// ------------------------------------------------------------------- Object ---

NATIVE(objectCtor)
{
    UNUSED();
    const JSValue v = arg(args, argc, 0);
    // A new target that is not Object itself (a class over it, `Reflect.construct`): the object made for it, whatever the argument.
    if (isObject(self) && !vm.newTarget.isUndefined() && vm.newTarget.bits != toJSValue(vm.nativeCallee).bits) {
        retain(self);
        return self;
    }
    if (v.isNullish()) {
        if (isObject(self) && !vm.newTarget.isUndefined()) {
            retain(self);
            return self;
        }
        return toJSValue(newPlain(vm, vm.protos.object));
    }
    return toObject(vm, v);
}

NATIVE(objectKeys)
{
    UNUSED();
    const JSValue target = arg(args, argc, 0);
    const int mode = int(reinterpret_cast<std::intptr_t>(data));  // 0 keys, 1 values, 2 entries
    Handle obj = Handle::adopt(toObject(vm, target));
    if (obj.get().isException())
        return obj.get();
    JSObject* o = asObject(obj.get());
    // EnumerableOwnProperties: the keys are listed first, and each is checked again just before its value is read.
    const bool ordinary = !proxyOf(o) && !hasElems(o) && o->cls() != ObjClass::String && o->cls() != ObjClass::TypedArray;
    if (ordinary && o->cls() == ObjClass::Plain && !(o->shapeOf(vm)->flags & (Shape::kDictionary | Shape::kIndexNames))) {
        // The names a shape lists, none of them an index, are in the order asked for: the array is made from the shape,
        // at its final size, with the values read from their slots when every listed property is data (a getter could
        // change the object between two reads).
        Shape* const shape = o->shapeOf(vm);
        auto listed = [](const Shape* s) { return (s->attrs & attr::kEnumerable) && cellKind(s->key) != detail::CellKind::Symbol; };
        const Shape* order[64];
        std::uint32_t count = 0;
        bool plainData = true;
        for (Shape* s = shape; s->count != 0 && count <= 64; s = s->parent)
            if (listed(s)) {
                if (count < 64)
                    order[count] = s;
                ++count;
                plainData = plainData && !(s->attrs & attr::kAccessor);
            }
        if (count <= 64 && (mode == 0 || plainData)) {
            JSArray* out = vm.newArray(vm.protos.array, 0, count);
            Handle keep = Handle::adopt(toJSValue(out));
            JSValue* const to = out->store;
            for (std::uint32_t k = 0; k < count; ++k) {
                const Shape* s = order[count - 1 - k];
                const JSValue key = JSValue::cell(s->key);
                if (mode == 0) {
                    detail::incRef(s->key);
                    to[k] = key;
                } else {
                    const JSValue value = *o->slotAt(s->count - 1u);
                    if (mode == 1) {
                        retain(value);
                        to[k] = value;
                    } else {
                        JSArray* pair = vm.newArray(vm.protos.array, 0, 2);
                        const JSValue two[2] = {key, value};
                        pair->fillFresh(two, 2);
                        to[k] = toJSValue(pair);
                    }
                }
                out->length = k + 1;  // (each element is the array's as soon as it is in: an exception leaves none behind)
            }
            out->repack(0);
            return keep.take();
        }
    }
    if (const Dictionary* const table = ordinary ? o->numbered(vm) : nullptr) {
        // An object used as a table by number: from its slots, in the order of the numbers.
        const Dictionary& d = *table;
        JSArray* const out = vm.newArray(vm.protos.array, 0, d.live);
        const Handle keep = Handle::adopt(toJSValue(out));
        d.eachInt([&](std::uint32_t slot) {
            const JSValue key = JSValue::cell(d.entries[slot].key), value = *o->slotAt(slot);
            retain(key);
            retain(value);
            if (mode == 2) {
                JSArray* const pair = smallArray(vm, 2);
                pair->store[0] = key;
                pair->store[1] = value;
                out->append(vm, toJSValue(pair));
            } else {
                out->append(vm, mode ? value : key);
            }
        });
        return toJSValue(out);
    }
    Vec<Handle> names;
    if (mode == 0 || !ordinary ? !objOwnKeysFiltered(vm, o, true, false, mode == 0, names) : !ownKeys(vm, o, true, false, false, names))
        return JSValue::exception();
    JSArray* out = vm.newArray(vm.protos.array, 0, std::uint32_t(names.size()));
    Handle keep = Handle::adopt(toJSValue(out));
    for (Handle& name : names) {
        if (mode == 0) {
            retain(name.get());
            out->append(vm, name.get());
            continue;
        }
        const Key k = static_cast<Key>(name.get().asCell());
        Handle value;
        if (ordinary) {
            std::uint8_t attrs = 0;
            JSValue* slot = o->findOwn(vm, k, &attrs);
            if (!slot || !(attrs & attr::kEnumerable))
                continue;
            if (attrs & attr::kAccessor) {
                value = Handle::adopt(getProperty(vm, obj.get(), k));
                if (value.get().isException())
                    return value.get();
            } else {
                value = Handle::retained(*slot);
            }
        } else {
            PropDesc d;
            const int has = objGetOwnProperty(vm, o, k, &d);
            if (has < 0)
                return JSValue::exception();
            if (!has || !d.enumerable)
                continue;
            value = Handle::adopt(getProperty(vm, obj.get(), k));
            if (value.get().isException())
                return value.get();
        }
        if (mode == 1) {
            out->append(vm, value.take());
        } else {
            JSArray* pair = vm.newArray(vm.protos.array, 0, 2);
            Handle pairKeep = Handle::adopt(toJSValue(pair));
            retain(name.get());
            pair->append(vm, name.get());
            pair->append(vm, value.take());
            retain(pairKeep.get());
            out->append(vm, toJSValue(pair));
        }
    }
    return keep.take();
}

NATIVE(objectGetPrototypeOf)
{
    UNUSED();
    JSValue v = arg(args, argc, 0);
    if (v.isNullish())
        return typeError(vm, "Cannot convert undefined or null to object");
    if (isObject(v)) {
        Handle p;
        if (objGetPrototypeOf(vm, asObject(v), &p) < 0)
            return JSValue::exception();
        return p.take();
    }
    JSObject* p = nullptr;
    if (v.isNumber())
        p = vm.protos.number;
    else if (isString(v))
        p = vm.protos.string;
    else if (v.isBool())
        p = vm.protos.boolean;
    else if (isSymbol(v))
        p = vm.protos.symbol;
    else if (isBigInt(v))
        p = vm.protos.bigint;
    if (!p)
        return JSValue::null();
    retain(toJSValue(p));
    return toJSValue(p);
}

NATIVE(objectSetPrototypeOf)
{
    UNUSED();
    JSValue o = arg(args, argc, 0), p = arg(args, argc, 1);
    if (o.isNullish())
        return typeError(vm, "Object.setPrototypeOf called on null or undefined");
    if (!isObject(p) && !p.isNull())
        return typeError(vm, "Object prototype may only be an Object or null");
    if (!isObject(o)) {
        retain(o);
        return o;
    }
    const int status = objSetPrototypeOf(vm, asObject(o), p);
    if (status < 0)
        return JSValue::exception();
    if (!status)
        return typeError(vm, prototypeRefusal(vm, asObject(o)));
    retain(o);
    return o;
}

NATIVE(objectCreate)
{
    UNUSED();
    JSValue p = arg(args, argc, 0);
    if (!isObject(p) && !p.isNull())
        return typeError(vm, "Object prototype may only be an Object or null");
    JSValue made = toJSValue(vm.createObject(isObject(p) ? asObject(p) : nullptr));
    const JSValue props = arg(args, argc, 1);
    if (props.isUndefined())
        return made;
    // The properties go through `Object.defineProperties`.
    Handle keep = Handle::adopt(made);
    Key objectKey = vm.internKey(std::string_view("Object")), definePropsKey = vm.internKey(std::string_view("defineProperties"));
    JSValue ctor = getProperty(vm, toJSValue(vm.global), objectKey);
    detail::decRef(objectKey);
    if (ctor.isException()) {
        detail::decRef(definePropsKey);
        return ctor;
    }
    Handle ctorKeep = Handle::adopt(ctor);
    JSValue fn = getProperty(vm, ctor, definePropsKey);
    detail::decRef(definePropsKey);
    if (fn.isException())
        return fn;
    Handle fnKeep = Handle::adopt(fn);
    const JSValue callArgs[2] = {made, props};
    JSValue r = vm.call(fn, ctor, callArgs, 2);
    if (r.isException())
        return r;
    release(r);
    return keep.take();
}

/// Define `key` on `o` as the descriptor object `d` says. Undefined, or the exception sentinel.
/// A property descriptor object, read the way ToPropertyDescriptor does: in order, noting which fields are there.
bool readPropDesc(VM& vm, JSObject* d, PropDesc* out)
{
    // The usual descriptor, a literal: where its shape has them.
    const VM::DescriptorSlots* const slots = vm.descriptorSlotsOf(d);
    std::size_t next = 0;
    auto field = [&](Key key, bool* has, Handle* keep) -> bool {
        if (slots) {
            const std::int32_t at = slots->at[next++];
            *has = at >= 0;
            if (at >= 0)
                *keep = Handle::retained(*d->slotAt(std::uint32_t(at)));
            return true;
        }
        const bool present = hasProperty(vm, toJSValue(d), key);
        if (present) {
            const JSValue v = getProperty(vm, toJSValue(d), key);
            if (v.isException())
                return false;
            *keep = Handle::adopt(v);
        }
        *has = present;
        return true;
    };
    Handle flag;
    if (!field(vm.atoms.enumerable, &out->hasEnumerable, &flag))
        return false;
    out->enumerable = out->hasEnumerable && toBoolean(flag.get());
    flag = Handle();
    if (!field(vm.atoms.configurable, &out->hasConfigurable, &flag))
        return false;
    out->configurable = out->hasConfigurable && toBoolean(flag.get());
    flag = Handle();
    if (!field(vm.atoms.value, &out->hasValue, &out->value) || !field(vm.atoms.writable, &out->hasWritable, &flag))
        return false;
    out->writable = out->hasWritable && toBoolean(flag.get());
    if (!field(vm.atoms.get, &out->hasGet, &out->get))
        return false;
    if (out->hasGet && !out->get.get().isUndefined() && !isFunction(out->get.get())) {
        typeError(vm, "Getter must be a function: " + describe(vm, out->get.get()));
        return false;
    }
    if (!field(vm.atoms.set, &out->hasSet, &out->set))
        return false;
    if (out->hasSet && !out->set.get().isUndefined() && !isFunction(out->set.get())) {
        typeError(vm, "Setter must be a function: " + describe(vm, out->set.get()));
        return false;
    }
    if (out->isAccessor() && out->isData()) {
        typeError(vm, "Invalid property descriptor. Cannot both specify accessors and a value or writable attribute");
        return false;
    }
    return true;
}

/// A property key as an error message shows it.
std::string keyText(Key key)
{
    if (cellKind(key) == detail::CellKind::Symbol) {
        const auto* sym = static_cast<const ecmascript::SymbolCell*>(key);
        return "Symbol(" + toUtf8(sym->description) + ")";
    }
    return toUtf8(asStringCell(key)->text());
}

bool sameValueOf(JSValue a, JSValue b)
{
    if (a.isNumber() && b.isNumber()) {
        const double x = a.asNumber(), y = b.asNumber();
        if (x != x && y != y)
            return true;
        return x == y && std::signbit(x) == std::signbit(y);
    }
    return strictEquals(a, b);
}

/// ValidateAndApplyPropertyDescriptor on an ordinary or array, string or typed array object. A descriptor the object refuses
/// is a TypeError with `*rejected` set, so a caller that wants a plain false can tell it from an error of the program's own.
JSValue defineOrdinaryImpl(VM& vm, JSObject* o, Key key, const PropDesc& desc, bool* rejected)
{
    o->materialize(vm);
    if (key == vm.atoms.stack)
        vm.finishStack(o);
    const JSValue vv = desc.hasValue ? desc.value.get() : JSValue::undefined();
    auto reject = [&]() {
        *rejected = true;
        return typeError(vm, "Cannot redefine property: " + keyText(key));
    };

    // What an array's own `length` and indices, a typed array's elements and a String's characters allow is their own rule.
    std::uint32_t index;
    const bool indexKey = arrayIndexOf(key, &index);
    if (BASE_UNLIKELY(o->cls() == ObjClass::Arguments && argumentsWriteGoesSlow(vm, static_cast<JSArray*>(o), key)))
        slowArguments(vm, static_cast<JSArray*>(o));
    if (BASE_UNLIKELY(argumentsKeyIsInherited(vm, o, key)))
        ownArgumentsProps(vm, o);
    if (BASE_UNLIKELY(o->cls() == ObjClass::SparseArray && key == vm.atoms.length)) {
        // ArraySetLength, as below, of an array whose `length` is a property by name.
        std::uint32_t wanted = 0;
        if (desc.hasValue && !desc.isAccessor() && !arrayLengthOf(vm, vv, &wanted))
            return JSValue::exception();
        if (desc.isAccessor() || (desc.hasConfigurable && desc.configurable) || (desc.hasEnumerable && desc.enumerable))
            return reject();
        std::uint8_t attrs = 0;
        o->findOwn(vm, key, &attrs);
        const bool writable = (attrs & attr::kWritable) != 0;
        if (desc.hasWritable && desc.writable && !writable)
            return reject();
        bool refused = false;
        if (desc.hasValue && wanted != sparseLength(vm, o)) {
            if (!writable)
                return reject();
            refused = !setSparseLength(vm, o, wanted, false);
        }
        if (desc.hasWritable && !desc.writable && writable)
            o->putOwn(vm, key, *o->findOwn(vm, key), 0);
        return refused ? reject() : JSValue::undefined();
    }
    if (hasElems(o) && key == vm.atoms.length) {
        // ArraySetLength: the value is converted twice and must come out as the same Uint32; nothing else about `length` can change.
        // (The conversion comes first, and may itself change the array.)
        std::uint32_t wanted = 0;
        if (desc.hasValue && !desc.isAccessor() && !arrayLengthOf(vm, vv, &wanted))
            return JSValue::exception();
        if (desc.isAccessor() || (desc.hasConfigurable && desc.configurable) || (desc.hasEnumerable && desc.enumerable))
            return reject();
        const bool writable = !(o->h.flags & cellflags::kFrozen);
        if (desc.hasWritable && desc.writable && !writable)
            return reject();
        bool refused = false;
        if (desc.hasValue && wanted != static_cast<JSArray*>(o)->length) {
            if (!writable)
                return reject();
            // (An element that is not configurable stops a shorter length; `writable: false` still takes effect.)
            if (!setProperty(vm, toJSValue(o), vm.atoms.length, JSValue::boxNumber(double(wanted)), false)) {
                if (!vm.exception.isUndefined())
                    return JSValue::exception();
                refused = true;
            }
        }
        if (desc.hasWritable && !desc.writable && !(o->h.flags & cellflags::kFrozen)) {
            // From here on only the long way touches the array (`kFrozen`), and it knows the elements are not frozen.
            auto* a = static_cast<JSArray*>(o);
            a->vals();
            a->rareOf(vm).lengthFixed = true;
            a->h.flags |= cellflags::kFrozen;
            a->packed = 0;
        }
        return refused ? reject() : JSValue::undefined();
    }
    // An element of a mapped arguments object (`Op::ArgMap`): a plain value keeps the mapping and goes to the parameter too;
    // anything else ends it, the parameter keeping the value given or the one it had.
    if (o->cls() == ObjClass::Arguments && indexKey && index < 31 && (static_cast<JSArray*>(o)->site >> index & 1u)) {
        auto* a = static_cast<JSArray*>(o);
        if (!desc.isAccessor() && (!desc.hasWritable || desc.writable) && (!desc.hasEnumerable || desc.enumerable) &&
            (!desc.hasConfigurable || desc.configurable) && index < a->length && !a->holeAt(index)) {
            if (desc.hasValue) {
                retain(vv);
                a->setAt(vm, index, vv);
            }
            return JSValue::undefined();
        }
        if (desc.hasValue && !desc.isAccessor() && index < a->length && !a->holeAt(index)) {
            retain(vv);
            a->setAt(vm, index, vv);
        }
        vm.unmapArgument(a, index);
    }
    // An array whose `length` is not writable gets no element past it.
    if (indexKey && o->cls() == ObjClass::Array && (o->h.flags & cellflags::kFrozen) && index >= static_cast<JSArray*>(o)->length)
        return reject();
    if (indexKey && o->cls() == ObjClass::SparseArray) {
        std::uint8_t attrs = 0;
        o->findOwn(vm, vm.atoms.length, &attrs);
        if (!(attrs & attr::kWritable) && index >= sparseLength(vm, o))
            return reject();
    }
    // A dense element is enumerable, and writable and configurable unless the array is frozen: a descriptor that agrees with
    // that gives it a value at most.
    if (hasElems(o) && indexKey && index < static_cast<JSArray*>(o)->length && !static_cast<JSArray*>(o)->holeAt(index)) {
        auto* const a = static_cast<JSArray*>(o);
        const bool open = !elementsFrozen(a);
        if (!desc.isAccessor() && (!desc.hasWritable || desc.writable == open) && (!desc.hasEnumerable || desc.enumerable) &&
            (!desc.hasConfigurable || desc.configurable == open) && (open || !desc.hasValue || sameValueOf(vv, a->get(index)))) {
            if (open && desc.hasValue) {
                retain(vv);
                a->setAt(vm, index, vv);
            }
            return JSValue::undefined();
        }
    }
    // An element of an array with attributes to be changed becomes a property of its own, which the generic steps below handle.
    if (hasElems(o) && indexKey && !demoteIndexElement(vm, static_cast<JSArray*>(o), index, key))
        return reject();
    if (o->cls() == ObjClass::TypedArray) {
        // The elements of a typed array: only a plain writable, enumerable, configurable data property, and only in range.
        double n;
        if (canonicalNumericIndex(key, &n)) {
            auto* ta = static_cast<JSTypedArray*>(o);
            if (validTypedIndex(ta, n) && immutableView(o)) {
                // On an immutable buffer the element is neither writable nor configurable: only what it is passes.
                if ((desc.hasConfigurable && desc.configurable) || (desc.hasEnumerable && !desc.enumerable) || desc.isAccessor() ||
                    (desc.hasWritable && desc.writable))
                    return reject();
                if (desc.hasValue) {
                    const Handle current = Handle::adopt(typedGet(vm, ta, std::uint32_t(n)));
                    if (!sameValueOf(current.get(), vv))
                        return reject();
                }
                return JSValue::undefined();
            }
            if (!validTypedIndex(ta, n) || (desc.hasConfigurable && !desc.configurable) || (desc.hasEnumerable && !desc.enumerable) ||
                desc.isAccessor() || (desc.hasWritable && !desc.writable))
                return reject();
            if (desc.hasValue) {
                if (!typedSet(vm, ta, n, vv))
                    return JSValue::exception();
            }
            return JSValue::undefined();
        }
    }
    const bool exotic = o->cls() == ObjClass::String && (indexKey || key == vm.atoms.length);
    if (exotic) {
        const JSValue text = unwrapped(toJSValue(o), ObjClass::String);
        if (isString(text) && (!indexKey || index < asString(text)->length)) {
            // The `length` and the characters of the String cannot change: a descriptor that agrees with them does nothing.
            bool same = !desc.hasValue;
            if (desc.hasValue && indexKey)
                same = isString(vv) && asString(vv)->text() == asString(text)->text().substr(index, 1);
            else if (desc.hasValue)
                same = vv.isNumber() && vv.asNumber() == double(asString(text)->length);
            if (desc.isAccessor() || (desc.hasConfigurable && desc.configurable) || (desc.hasEnumerable && desc.enumerable != indexKey) ||
                (desc.hasWritable && desc.writable) || !same)
                return reject();
            return JSValue::undefined();
        }
        std::uint8_t existing = attr::kDefault;
        bool exists = false;
        if (hasElems(o)) {
            exists = key == vm.atoms.length || (indexKey && !static_cast<JSArray*>(o)->at(index).isHole());
            if (key == vm.atoms.length)
                existing = (o->h.flags & cellflags::kFrozen) ? 0 : attr::kWritable;
        }
        if (!exists)
            exists = o->findOwn(vm, key, &existing) != nullptr;
        std::uint8_t attrs = 0;
        auto bit = [&](bool has, bool value, std::uint8_t mask) {
            if (has ? value : (exists && (existing & mask)))
                attrs |= mask;
        };
        bit(desc.hasWritable, desc.writable, attr::kWritable);
        bit(desc.hasEnumerable, desc.enumerable, attr::kEnumerable);
        bit(desc.hasConfigurable, desc.configurable, attr::kConfigurable);
        bool ok;
        if (desc.isAccessor()) {
            ok = defineAccessor(vm, o, key, desc.get.get(), desc.set.get(), std::uint8_t(attrs & ~attr::kWritable));
        } else {
            JSValue value = vv;
            Handle current;
            if (!desc.hasValue) {
                JSValue got = exists ? getProperty(vm, toJSValue(o), key) : JSValue::undefined();
                if (got.isException())
                    return got;
                current = Handle::adopt(got);
                value = got;
            }
            retain(value);
            ok = defineOwn(vm, o, key, value, attrs);
        }
        return ok ? JSValue::undefined() : reject();
    }

    std::uint8_t cur = 0;
    JSValue* slot = o->findOwn(vm, key, &cur);
    if (!slot) {
        if (o->h.flags & cellflags::kNotExtensible) {
            *rejected = true;
            return typeError(vm, "Cannot define property " + keyText(key) + ", object is not extensible");
        }
        std::uint8_t attrs = 0;
        if (desc.enumerable)
            attrs |= attr::kEnumerable;
        if (desc.configurable)
            attrs |= attr::kConfigurable;
        if (desc.isAccessor()) {
            if (!defineAccessor(vm, o, key, desc.hasGet ? desc.get.get() : JSValue::undefined(),
                                desc.hasSet ? desc.set.get() : JSValue::undefined(), attrs))
                return reject();
        } else {
            if (desc.writable)
                attrs |= attr::kWritable;
            retain(vv);
            if (!defineOwn(vm, o, key, vv, attrs))
                return reject();
        }
        return JSValue::undefined();
    }

    const bool curAccessor = (cur & attr::kAccessor) != 0;
    const bool curConfigurable = (cur & attr::kConfigurable) != 0;
    const bool curEnumerable = (cur & attr::kEnumerable) != 0;
    const bool curWritable = (cur & attr::kWritable) != 0;
    GetterSetter* curPair = curAccessor ? reinterpret_cast<GetterSetter*>(slot->asCell()) : nullptr;
    if (!curConfigurable) {
        if (desc.hasConfigurable && desc.configurable)
            return reject();
        if (desc.hasEnumerable && desc.enumerable != curEnumerable)
            return reject();
        const bool generic = !desc.isAccessor() && !desc.isData();
        if (!generic) {
            if (curAccessor != desc.isAccessor())
                return reject();
            if (curAccessor) {
                if (desc.hasGet && !sameValueOf(desc.get.get(), curPair->getter))
                    return reject();
                if (desc.hasSet && !sameValueOf(desc.set.get(), curPair->setter))
                    return reject();
            } else if (!curWritable) {
                if (desc.hasWritable && desc.writable)
                    return reject();
                if (desc.hasValue && !sameValueOf(vv, *slot))
                    return reject();
            }
        }
    }
    // Apply: what the descriptor does not mention stays, except across a change between data and accessor.
    std::uint8_t attrs = 0;
    if (desc.hasEnumerable ? desc.enumerable : curEnumerable)
        attrs |= attr::kEnumerable;
    if (desc.hasConfigurable ? desc.configurable : curConfigurable)
        attrs |= attr::kConfigurable;
    auto replaceValue = [&](JSValue fresh, std::uint8_t newAttrs) {
        // `fresh` carries a count that the slot takes.
        o->setAttrs(vm, key, newAttrs);
        JSValue* where = o->findOwn(vm, key);
        const JSValue old = *where;
        *where = fresh;
        if (old != fresh)
            vm.slotWritten(o, where);
        release(old);
    };
    if (desc.isAccessor()) {
        const JSValue getter = desc.hasGet ? desc.get.get() : (curAccessor ? curPair->getter : JSValue::undefined());
        const JSValue setter = desc.hasSet ? desc.set.get() : (curAccessor ? curPair->setter : JSValue::undefined());
        retain(getter);
        retain(setter);
        GetterSetter* gs;
        try {
            gs = vm.newGetterSetter(getter, setter);
        } catch (...) {
            release(getter);
            release(setter);
            throw;
        }
        replaceValue(JSValue::cell(reinterpret_cast<CellPtr>(gs)), std::uint8_t(attrs | attr::kAccessor));
        if (o->isProto())
            vm.invalidateChain(o);  // (what the getter answers may be known without it: `megaLearnRead`)
        return JSValue::undefined();
    }
    if (desc.isData() || !curAccessor) {
        std::uint8_t dataAttrs = attrs;
        const bool writable = desc.hasWritable ? desc.writable : (curAccessor ? false : curWritable);
        if (writable)
            dataAttrs |= attr::kWritable;
        JSValue fresh = desc.hasValue ? vv : (curAccessor ? JSValue::undefined() : *slot);
        retain(fresh);
        replaceValue(fresh, dataAttrs);
        return JSValue::undefined();
    }
    // An accessor given only attributes.
    if (std::uint8_t(attrs | attr::kAccessor) != cur) {
        o->setAttrs(vm, key, std::uint8_t(attrs | attr::kAccessor));
    }
    return JSValue::undefined();
}

NATIVE(objectDefineProperty)
{
    UNUSED();
    JSValue target = arg(args, argc, 0), keyValue = arg(args, argc, 1), desc = arg(args, argc, 2);
    if (!isObject(target))
        return typeError(vm, "Object.defineProperty called on non-object");
    if (!isObject(desc))
        return typeError(vm, "Property description must be an object");
    JSValue prim = toPrimitive(vm, keyValue, true);
    if (prim.isException())
        return prim;
    Key key = toPropertyKey(vm, prim);
    release(prim);
    if (!key)
        return JSValue::exception();
    JSValue r = definePropertyFromDescriptor(vm, asObject(target), key, asObject(desc));
    detail::decRef(key);
    if (r.isException())
        return r;
    retain(target);
    return target;
}

NATIVE(objectFreeze)
{
    UNUSED();
    JSValue v = arg(args, argc, 0);
    if (!isObject(v)) {
        retain(v);
        return v;
    }
    JSObject* o = asObject(v);
    if (proxyOf(o) || o->cls() == ObjClass::TypedArray) {
        if (o->cls() == ObjClass::TypedArray && static_cast<JSTypedArray*>(o)->length > 0 && !immutableView(o)) {
            // (It is not extensible after this, as the language does that step first.)
            if (objPreventExtensions(vm, o) < 0)
                return JSValue::exception();
            return typeError(vm, "Cannot freeze array buffer views with elements");
        }
        const int status = setIntegrity(vm, o, true);
        if (status < 0)
            return JSValue::exception();
        if (!status)
            return typeError(vm, "Cannot freeze");
        retain(v);
        return v;
    }
    o->materialize(vm);
    vm.finishStack(o);
    ownArgumentsProps(vm, o);
    if (hasElems(o))
        static_cast<JSArray*>(o)->vals();
    if (o->cls() == ObjClass::Arguments && static_cast<JSArray*>(o)->site)
        vm.unmapArguments(static_cast<JSArray*>(o), 0);  // read-only elements map no parameter
    o->h.flags |= cellflags::kFrozen | cellflags::kNotExtensible;
    if (Rare* r = o->rare())
        r->lengthFixed = false;  // the elements too, now
    if (hasElems(o))
        static_cast<JSArray*>(o)->packed = 0;
    if (o->harden(vm, true)) {
        retain(v);
        return v;
    }
    Vec<Key> keys;
    o->forEachOwn(vm, [&](Key k, std::uint8_t, JSValue) {
        if (cellKind(k) != detail::CellKind::Symbol || !static_cast<ecmascript::SymbolCell*>(k)->isPrivate)
            keys.push_back(k);
    });
    for (Key k : keys) {
        std::uint8_t attrs = 0;
        o->findOwn(vm, k, &attrs);
        std::uint8_t frozen = attrs & ~attr::kConfigurable;
        if (!(attrs & attr::kAccessor))
            frozen &= ~attr::kWritable;
        o->setAttrs(vm, k, frozen);
    }
    retain(v);
    return v;
}

NATIVE(objectIsFrozen)
{
    UNUSED();
    JSValue v = arg(args, argc, 0);
    if (!isObject(v))
        return JSValue::boolean(true);
    const int r = testIntegrity(vm, asObject(v), true);
    return r < 0 ? JSValue::exception() : JSValue::boolean(r == 1);
}

NATIVE(objectAssign)
{
    UNUSED();
    JSValue target = arg(args, argc, 0);
    if (target.isNullish())
        return typeError(vm, "Cannot convert undefined or null to object");
    Handle to = Handle::adopt(toObject(vm, target));
    if (to.get().isException())
        return to.get();
    for (std::uint32_t i = 1; i < argc; ++i) {
        if (args[i].isNullish())
            continue;
        JSValue source = toObject(vm, args[i]);
        if (source.isException())
            return source;
        Handle sourceKeep = Handle::adopt(source);
        const bool viaProxy = proxyOf(asObject(source)) != nullptr;
        // An object of `Object.prototype`, which has no property of its own under one of the source's names (so
        // no setter, and nothing that cannot be written): the source's properties in one step.
        if (JSObject* t = asObject(to.get()); !viaProxy && !proxyOf(t) && t->proto(vm) == vm.protos.object && vm.protos.object &&
                                              !vm.protos.object->proto(vm) && !proxyOf(vm.protos.object)) {
            // (The pair of the last time, while both shapes live: `releaseShapeId` forgets it. A dictionary's shape does
            // not say what names it has, so such an `Object.prototype` is asked each time.)
            Shape* const from = asObject(source)->shapeOf(vm);
            Shape* const top = vm.protos.object->shapeOf(vm);
            bool clear = vm.assignFrom == from->id && vm.assignOver == top->id;
            if (!clear) {
                clear = true;
                for (Shape* s = from; clear && !s->isDictionary() && s->count != 0; s = s->parent)
                    clear = !vm.protos.object->findOwn(vm, s->key);
                if (clear && !from->isDictionary() && !top->isDictionary()) {
                    vm.assignFrom = from->id;
                    vm.assignOver = top->id;
                }
            }
            if (clear && (t->takeAllFrom(vm, asObject(source)) || t->mergeFrom(vm, asObject(source))))
                continue;
        }
        Vec<Handle> keys;
        if (!ownKeys(vm, asObject(source), true, true, !viaProxy, keys))
            return JSValue::exception();
        for (Handle& key : keys) {
            const Key k = static_cast<Key>(key.get().asCell());
            if (viaProxy) {
                PropDesc d;
                const int has = objGetOwnProperty(vm, asObject(source), k, &d);
                if (has < 0)
                    return JSValue::exception();
                if (!has || !d.enumerable)
                    continue;
            }
            JSValue v = getProperty(vm, source, k);
            if (v.isException())
                return v;
            Handle valueKeep = Handle::adopt(v);
            if (!setProperty(vm, to.get(), k, v, true))
                return JSValue::exception();
        }
    }
    return to.take();
}

NATIVE(hasOwnProperty)
{
    UNUSED();
    if (const JSValue k = arg(args, argc, 0); isObject(self) && ((isString(k) && asString(k)->interned) || isSymbol(k))) {
        // A name as it is a key already, on an object whose own properties are all in its shape or dictionary: no
        // conversion, no count taken on the key.
        JSObject* o = asObject(self);
        if (!hasElems(o) && o->cls() != ObjClass::String && o->cls() != ObjClass::TypedArray && !proxyOf(o))
            return JSValue::boolean(o->findOwn(vm, k.asCell()) != nullptr);
    }
    JSValue prim = toPrimitive(vm, arg(args, argc, 0), true);
    if (prim.isException())
        return prim;
    Key key = toPropertyKey(vm, prim);
    release(prim);
    if (!key)
        return JSValue::exception();
    bool has = false;
    if (self.isNullish()) {
        detail::decRef(key);
        return typeError(vm, "Cannot convert undefined or null to object");
    }
    if (isObject(self) && proxyOf(asObject(self))) {
        PropDesc d;
        const int found = objGetOwnProperty(vm, asObject(self), key, &d);
        detail::decRef(key);
        return found < 0 ? JSValue::exception() : JSValue::boolean(found == 1);
    }
    if (isObject(self)) {
        JSObject* o = asObject(self);
        std::uint32_t index;
        if (hasElems(o)) {
            auto* a = static_cast<JSArray*>(o);
            if (key == vm.atoms.length || (arrayIndexOf(key, &index) && !a->at(index).isHole()))
                has = true;
        }
        if (o->cls() == ObjClass::String) {
            JSValue text = unwrapped(self, ObjClass::String);
            if (isString(text) && (key == vm.atoms.length || (arrayIndexOf(key, &index) && index < asString(text)->length)))
                has = true;
        }
        if (o->cls() == ObjClass::TypedArray && arrayIndexOf(key, &index) && index < static_cast<JSTypedArray*>(o)->length)
            has = true;
        has = has || o->findOwn(vm, key) != nullptr;
    } else if (isString(self)) {
        std::uint32_t index;
        has = key == vm.atoms.length || (arrayIndexOf(key, &index) && index < asString(self)->length);
    }
    detail::decRef(key);
    return JSValue::boolean(has);
}

/// The text for the `Symbol.toStringTag` `tag`, or for the kind of value `name` with the number `tag`: borrowed.
static JSValue tagText(VM& vm, JSValue tag, const char* name)
{
    VM::TagText& known = vm.tagTexts[(tag.bits >> 4 ^ tag.bits) % std::size(vm.tagTexts)];
    if (known.tag != tag)
        known = {tag, JSValue::cell(vm.internKey(StringView(String(u"[object ") + (name ? internal::ascii(name) : String(asString(tag)->text())) + u"]")))};
    return known.text;
}

/// The kind of value `self` is to `Object.prototype.toString`: -1 with an exception pending.
static int kindForText(VM& vm, JSValue self)
{
    if (!isObject(self))
        return self.isUndefined() ? 1 : self.isNull() ? 2 : self.isNumber() ? 7 : isString(self) ? 8 : self.isBool() ? 9 : 0;
    switch (asObject(self)->cls()) {
    case ObjClass::Plain: return 0;
    case ObjClass::Arguments: case ObjClass::SlowArguments: return 4;
    case ObjClass::Function: return 5;
    case ObjClass::Error: return 6;
    case ObjClass::Number: return 7;
    case ObjClass::String: return 8;
    case ObjClass::Boolean: return 9;
    case ObjClass::Date: return 10;
    case ObjClass::RegExp: case ObjClass::RegExpCell: return 11;
    default: break;
    }
    const int array = isArrayValue(vm, self);
    return array < 0 ? -1 : array ? 3 : isFunction(self) ? 5 : 0;
}

static JSValue kindText(VM& vm, int kind)
{
    static constexpr const char* kNames[] = {"Object", "Undefined", "Null", "Array", "Arguments", "Function", "Error", "Number", "String", "Boolean", "Date", "RegExp"};
    return tagText(vm, JSValue::int32(kind), kNames[kind]);
}

static JSValue textOfObject(VM& vm, JSValue self)
{
    if (!self.isNullish()) {
        JSObject* from = isObject(self) ? asObject(self) : self.isNumber() ? vm.protos.number : isString(self) ? vm.protos.string : self.isBool() ? vm.protos.boolean : nullptr;
        // (A function whose `name` and `length` nobody asked for has no other properties.)
        if (from && from->cls() == ObjClass::Function && (static_cast<JSFunction*>(from)->flags & JSFunction::kLazyProps))
            from = from->proto(vm);
        JSValue tag;
        if (!from || from->cls() == ObjClass::Proxy || !megaReadPlain(vm, from, vm.atoms.symToStringTag, &tag))
            return JSValue::hole();
        if (isString(tag))
            return tagText(vm, tag, nullptr);
    }
    return kindText(vm, kindForText(vm, self));
}

NATIVE(objectToString)
{
    UNUSED();
    if (const JSValue text = textOfObject(vm, self); !text.isHole()) {
        retain(text);
        return text;
    }
    const int kind = kindForText(vm, self);
    if (kind < 0)
        return JSValue::exception();
    JSValue custom = getProperty(vm, self, vm.atoms.symToStringTag);
    if (custom.isException())
        return custom;
    Handle keep = Handle::adopt(custom);
    const JSValue text = isString(custom) ? tagText(vm, custom, nullptr) : kindText(vm, kind);
    retain(text);
    return text;
}

NATIVE(objectValueOf)
{
    UNUSED();
    return toObject(vm, self);
}

NATIVE(isPrototypeOf)
{
    UNUSED();
    JSValue v = arg(args, argc, 0);
    if (!isObject(v))
        return JSValue::boolean(false);
    Handle target = Handle::adopt(toObject(vm, self));
    if (target.get().isException())
        return target.get();
    Handle cur = Handle::retained(v);
    for (;;) {
        Handle next;
        if (objGetPrototypeOf(vm, asObject(cur.get()), &next) < 0)
            return JSValue::exception();
        if (!isObject(next.get()))
            return JSValue::boolean(false);
        if (next.get() == target.get())
            return JSValue::boolean(true);
        cur = std::move(next);
    }
}

// ----------------------------------------------------------------- Function ---

NATIVE(functionCall)
{
    UNUSED();
    return vm.call(self, arg(args, argc, 0), argc > 1 ? args + 1 : nullptr, argc > 1 ? argc - 1 : 0);
}

/// `f.apply(that, list)` or `f.apply(that)` of the script function `self` made by the `Call` the frame on top stopped at: the function it ran,
/// in that call's profile (`CodeBlock::CallTargets::viaApply`), for the merging inliner to run in place.
void noteApplied(VM& vm, JSValue self) noexcept
{
    if (vm.frameTop <= vm.frameBase)
        return;
    const Frame& fr = vm.frameTop[-1];
    CodeBlock* code = fr.code;
    if (!code || !fr.pc || fr.pc <= code->code.data() || fr.pc > code->code.data() + code->code.size())
        return;
    const std::uint32_t index = std::uint32_t(fr.pc - code->code.data()) - 1;
    const Ins& in = code->code[index];
    if (in.opcode() != Op::Call || in.c < 1 || index >= code->callTargetAt.size() || !code->callTargetAt[index])
        return;
    // (Its callee `apply` itself, on this function: not one a native made from further in.)
    const JSValue callee = fr.R[in.b];
    if (fr.R[in.b + 1].bits != self.bits || !isFunction(callee))
        return;
    auto* applyFn = static_cast<JSFunction*>(asObject(callee));
    if (!(applyFn->flags & JSFunction::kNative) || !applyFn->rare() || applyFn->rare()->native != vm.functionApplyNative)
        return;
    CodeBlock::CallTargets& t = code->callTargets[code->callTargetAt[index] - 1];
    const std::uint64_t uid = static_cast<JSFunction*>(asObject(self))->code->uid;
    t.viaApply = 1;
    t.viaUid = t.viaUid == 0 || t.viaUid == uid ? uid : ~std::uint64_t(0);
}

NATIVE(functionApply)
{
    UNUSED();
    JSValue list = arg(args, argc, 1);
    if (argc == 1 && isFunction(self) && !(static_cast<JSFunction*>(asObject(self))->flags & JSFunction::kNative)) {
        noteApplied(vm, self);
        return vm.call(self, args[0], nullptr, 0);
    }
    if (hasElems(list) && isFunction(self) && !(static_cast<JSFunction*>(asObject(self))->flags & JSFunction::kNative)) {
        // A script function takes its arguments into a frame of its own before it runs anything: the elements are passed
        // where they are (the list is held by the caller's window), when there is no hole to read as undefined.
        auto* a = static_cast<JSArray*>(asObject(list));
        bool holes = false;
        for (std::uint32_t i = 0; i < a->length && !holes; ++i)
            holes = a->holeAt(i);
        if (!holes) {
            noteApplied(vm, self);
            return vm.call(self, arg(args, argc, 0), a->vals(), a->length);
        }
    }
    if (hasElems(list) && static_cast<JSArray*>(asObject(list))->length <= 32) {
        // Up to 32 arguments (`hasOwnProperty.apply(o, [k])`, `Math.max.apply(null, row)`): counted here for the call,
        // since the function may change the list, and kept in this frame, with no vector.
        auto* a = static_cast<JSArray*>(asObject(list));
        JSValue values[32];
        const std::uint32_t n = a->length;
        for (std::uint32_t i = 0; i < n; ++i) {
            // A hole (or past an end a getter moved) is read through the prototypes, as `Get` does.
            const JSValue e = a->at(i);
            if (e.isHole()) {
                values[i] = getIndex(vm, list, i);
                if (values[i].isException()) {
                    for (std::uint32_t k = 0; k < i; ++k)
                        release(values[k]);
                    return JSValue::exception();
                }
            } else {
                values[i] = e;
                retain(values[i]);
            }
        }
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmaybe-uninitialized"  // the first n are written above; the rest are never read
#endif
        const JSValue result = vm.call(self, arg(args, argc, 0), values, n);
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif
        for (std::uint32_t i = 0; i < n; ++i)
            release(values[i]);
        return result;
    }
    // More of them, or numbers of a typed array: from a copy that nothing else has.
    JSArray* copy = nullptr;
    if (isArray(list) && hasElems(list)) {
        const auto* const a = static_cast<JSArray*>(asObject(list));
        bool holes = false;
        for (std::uint32_t i = 0; i < a->length && !holes; ++i)
            holes = a->holeAt(i);
        if (!holes) {
            copy = vm.newArray(vm.protos.array, 0, a->length);
            copy->appendRange(vm, a, 0, a->length);
        }
    } else if (isObject(list) && asObject(list)->cls() == ObjClass::TypedArray) {
        auto* const t = static_cast<JSTypedArray*>(asObject(list));
        JSObject* const proto = t->proto(vm);
        if (!isBigKind(t->kind) && !t->findOwn(vm, vm.atoms.length) && (vm.typedLengthKnown(proto) || vm.typedLengthSlow(proto)))
            copy = numbersOf(vm, t);
    }
    if (copy) {
        const Handle keep = Handle::adopt(toJSValue(copy));
        return vm.call(self, arg(args, argc, 0), copy->vals(), copy->length);
    }
    Vec<Handle> held;
    if (!list.isNullish() && !listFromArrayLike(vm, list, held))
        return JSValue::exception();
    Vec<JSValue> values;
    values.reserve(held.size());
    for (const Handle& h : held)
        values.push_back(h.get());
    return vm.call(self, arg(args, argc, 0), values.data(), std::uint32_t(values.size()));
}

NATIVE(functionToString)
{
    UNUSED();
    if (!isFunction(self))
        return typeError(vm, "Function.prototype.toString requires that 'this' be a Function");
    auto* f = static_cast<JSFunction*>(asObject(self));
    std::string name;
    if (f->flags & JSFunction::kNative) {
        if (Rare* r = f->rare(); r && r->fnName)
            name = toUtf8(asStringCell(r->fnName)->text());
        // A name that is no identifier (`get $&` of RegExp) goes in as a computed name: the text keeps the syntax of a
        // native function.
        const std::size_t start = name.rfind("get ", 0) == 0 || name.rfind("set ", 0) == 0 ? 4 : 0;
        const auto inIdentifier = [](char c) { return (c & 0x80) || c == '$' || c == '_' || (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); };
        if (start < name.size() && name[start] != '[' && !std::all_of(name.begin() + std::ptrdiff_t(start), name.end(), inIdentifier))
            name = name.substr(0, start) + "[\"" + name.substr(start) + "\"]";
        const JSValue text = str(vm, "function " + name + "() { [native code] }");
        if (!text.isException()) {
            vm.functionText = text;
            vm.textFunction = f;
        }
        return text;
    }
    if (!(f->code->flags & CodeBlock::kBuiltin) && f->code->source && f->code->srcEnd > f->code->srcStart &&
        f->code->srcEnd <= f->code->source->size()) {
        // Its text, decoded once.
        if (f->code->sourceText.isUndefined()) {
            const JSValue text = str(vm, std::string_view(*f->code->source).substr(f->code->srcStart, f->code->srcEnd - f->code->srcStart));
            if (text.isException())
                return text;
            f->code->sourceText = text;
            vm.dirtyCode(f->code);
        }
        retain(f->code->sourceText);
        return f->code->sourceText;
    }
    readImageName(vm, f->code);
    if (f->code->name)
        name = toUtf8(asStringCell(f->code->name)->text());
    return str(vm, "function " + name + "() { [native code] }");
}

/// What a bound function runs: `data` is the function itself, which keeps what it is bound to in its rare state.
NATIVE(boundCall)
{
    UNUSED();
    auto* me = static_cast<JSFunction*>(data);
    Rare* r = me->rare();
    const std::uint32_t k = r->boundArgs ? r->boundArgs->length : 0;
    // (A new target that is this function stands for what it is bound to; any other one is passed on.)
    const JSValue target = vm.newTarget.bits == toJSValue(me).bits ? JSValue::undefined() : vm.newTarget;
    if (k == 0) {
        if (!vm.newTarget.isUndefined())
            return vm.construct(r->boundTarget, args, argc, target);
        return vm.call(r->boundTarget, r->boundThis, args, argc);
    }
    // The bound arguments, then the call's: on the C++ stack up to 16 (no allocation), in a `Vec` past that.
    JSValue small[16];
    Vec<JSValue> large;
    const std::uint32_t n = k + argc;
    JSValue* all = small;
    if (n > 16) {
        large.resize(n);
        all = large.data();
    }
    std::copy(r->boundArgs->vals(), r->boundArgs->vals() + k, all);
    std::copy(args, args + argc, all + k);
    if (!vm.newTarget.isUndefined())
        return vm.construct(r->boundTarget, all, n, target);
    return vm.call(r->boundTarget, r->boundThis, all, n);
}

/// `Function.prototype.caller` and `.arguments` (getter and setter alike): the TypeError the language gives for strict
/// functions, classes, methods, arrows, generators, natives and bound functions; undefined for an ordinary sloppy function, which
/// in other engines has properties of its own by these names (undefined says that this one has not).
NATIVE(functionRestricted)
{
    UNUSED();
    if (isObject(self) && asObject(self)->cls() == ObjClass::Function) {
        const auto* f = static_cast<const JSFunction*>(asObject(self));
        constexpr std::uint32_t kNotSloppy = CodeBlock::kStrict | CodeBlock::kArrow | CodeBlock::kClassConstructor |
                                             CodeBlock::kGenerator | CodeBlock::kAsync | CodeBlock::kAsyncGen;
        if (f->code && !(f->flags & JSFunction::kBound) && (f->flags & JSFunction::kConstructor) && !(kindFlags(f->code) & kNotSloppy))
            return JSValue::undefined();
    }
    return typeError(vm, "'caller', 'callee', and 'arguments' properties may not be accessed on strict mode functions or the arguments objects for calls to them");
}

/// `Function.prototype[Symbol.hasInstance](value)`: what `value instanceof this` is by the prototype chain.
NATIVE(functionHasInstance)
{
    UNUSED();
    const int r = ordinaryHasInstance(vm, self, arg(args, argc, 0));
    return r < 0 ? JSValue::exception() : JSValue::boolean(r == 1);
}

NATIVE(functionBind)
{
    UNUSED();
    if (!isFunction(self))
        return typeError(vm, "Bind must be called on a function");
    auto* target = static_cast<JSFunction*>(asObject(self));
    const std::uint32_t bound = argc > 1 ? argc - 1 : 0;
    std::uint32_t length = 0;
    // A function whose properties nobody has touched: its `name` and `length` as they would be made.
    Key given = nullptr;
    if ((target->flags & JSFunction::kLazyProps) && !proxyOf(target)) {
        const Rare* const r = target->rare();
        const bool native = (target->flags & JSFunction::kNative) != 0;
        if (!native)
            readImageName(vm, target->code);
        given = r && r->fnName ? r->fnName : native ? nullptr : target->code->name;
        if (!given && !native) {
            given = vm.internKey(StringView());
            detail::decRef(given);
        }
        if (given && cellKind(given) != detail::CellKind::String)
            given = nullptr;
        const std::uint32_t own = native ? (r ? r->fnLength : 0) : target->code->length;
        length = given && own > bound ? own - bound : 0;
    } else if (!(target->flags & JSFunction::kLazyProps) && !proxyOf(target)) {
        // Touched, but the two are data still.
        std::uint8_t a = 0, b = 0;
        const JSValue *const name = target->findOwn(vm, vm.atoms.name, &a), *const len = target->findOwn(vm, vm.atoms.length, &b);
        if (name && len && !((a | b) & attr::kAccessor) && isString(*name) && asString(*name)->interned && len->isInt32() && len->asInt32() >= 0) {
            given = name->asCell();
            length = std::uint32_t(len->asInt32()) > bound ? std::uint32_t(len->asInt32()) - bound : 0;
        }
    }
    // (Two places for a name, the one asked for last first.)
    VM::BoundName* const known = given ? vm.boundNamesAt(given) : nullptr;
    if (known && known->of != given)
        std::swap(known[0], known[1]);
    // The bound function has the prototype of its target, which a proxy is asked for first.
    Handle proto;
    if (given)
        proto = target->proto(vm) ? Handle::retained(toJSValue(target->proto(vm))) : Handle();
    else if (objGetPrototypeOf(vm, target, &proto) < 0)
        return JSValue::exception();
    Key nameKey;
    if (known && known->of == given) {
        nameKey = known->name;
        detail::incRef(nameKey);
    } else {
        JSValue targetName = given ? JSValue::cell(given) : getProperty(vm, self, vm.atoms.name);
        if (targetName.isException())
            return targetName;
        std::string name = "bound " + (isString(targetName) ? toUtf8(asString(targetName)->text()) : std::string());
        if (!given)
            release(targetName);
        nameKey = vm.internKey(StringView(fromUtf8(name)));
        if (known)
            *known = {given, nameKey};
    }
    double longLength = 0;  // a length past what an int32 holds (or infinite): written as a number once the function is made
    // Only an own `length` counts; what the target inherits does not.
    PropDesc ownLength;
    const int hasLength = given ? 0 : objGetOwnProperty(vm, asObject(self), vm.atoms.length, &ownLength);
    if (hasLength < 0) {
        detail::decRef(nameKey);
        return JSValue::exception();
    }
    if (hasLength) {
        JSValue len = getProperty(vm, self, vm.atoms.length);
        if (len.isException()) {
            detail::decRef(nameKey);
            return len;
        }
        if (len.isNumber()) {
            const double raw = len.asNumber();
            const double d = std::isinf(raw) ? raw : (raw != raw ? 0 : std::trunc(raw)) - bound;
            length = d > 0 ? (d > 4294967295.0 ? 4294967295u : std::uint32_t(d)) : 0;
            if (d > 2147483647.0)
                longLength = d;
        }
        release(len);
    }
    const JSValue none = JSValue::undefined();
    JSFunction* f = vm.newBoundFunction(target, argc ? args : &none, bound, nameKey, length);
    detail::decRef(nameKey);
    Handle keep = Handle::adopt(toJSValue(f));
    if (longLength > 0) {
        f->materialize(vm);
        f->putOwn(vm, vm.atoms.length, JSValue::boxNumber(longLength), attr::kConfigurable);
    }
    if (JSObject* p = isObject(proto.get()) ? asObject(proto.get()) : nullptr; p != vm.protos.function)
        f->setProto(vm, p);
    return keep.take();
}

// -------------------------------------------------------------------- Error ---

NATIVE(errorToString);
JSValue wholeStack(VM& vm, JSObject* o, JSValue frames);

/// The first line `head`, which is taken, and `frames`.
JSValue headed(VM& vm, JSValue head, JSValue frames)
{
    // (A message that leaves no room for the frames.)
    if (std::size_t(asString(head)->length) + asString(frames)->length > ContextImpl::kMaxStringLength) {
        release(head);
        head = makeString(vm, std::string_view("Error"));
    }
    const JSValue whole = fromValue(vm, vm.ctx.concat(asString(head), asString(frames)));
    release(head);
    return whole;
}

/// Whether `Error` has a property `prepareStackTrace` of its own.
bool preparesStacks(VM& vm)
{
    const JSValue* ctor = vm.errorProtos[std::size_t(ErrorCode::Exception)]->findOwn(vm, vm.atoms.constructor);
    Key k = vm.internKey(std::string_view("prepareStackTrace"));
    const bool prepares = ctor && isObject(*ctor) && asObject(*ctor)->findOwn(vm, k);
    detail::decRef(k);
    return prepares;
}

JSValue fillError(VM& vm, JSObject* o, JSValue message, JSValue options = JSValue::undefined())
{
    const JSValue made = vm.newTarget;  // (now: reading the message may run code)
    o->h.cls = std::uint8_t(ObjClass::Error);
    if (!message.isUndefined()) {
        JSValue text = toStringValue(vm, message);
        if (text.isException())
            return text;
        o->putOwn(vm, vm.atoms.message, text, attr::kWritable | attr::kConfigurable);
    }
    if (isObject(options)) {
        Key causeKey = vm.internKey(std::string_view("cause"));
        const bool hasCause = hasProperty(vm, options, causeKey);
        if (!hasCause && !vm.exception.isUndefined()) {
            detail::decRef(causeKey);
            return JSValue::exception();
        }
        if (hasCause) {
            JSValue cause = getProperty(vm, options, causeKey);
            if (cause.isException()) {
                detail::decRef(causeKey);
                return cause;
            }
            o->putOwn(vm, causeKey, cause, attr::kWritable | attr::kConfigurable);
        }
        detail::decRef(causeKey);
    }
    vm.attachStack(o, made);
    // (An error with a `stack` of its own: at its first read, `VM::finishStack`.)
    if (!vm.ctx.options.ownErrorStack && vm.ctx.prepareStack && preparesStacks(vm) && !host::stackPrepared(vm, toJSValue(o)))
        return JSValue::exception();
    return JSValue::undefined();
}

JSValue framesFrom(VM& vm, const JSFunction* skipTo)
{
    std::string& text = stackText();
    vm.appendStack(text, vm.stackTraceLimit(), skipTo);
    return makeString(vm, std::string_view(text));
}

/// `Error.captureStackTrace(target, constructorOpt)`: a `stack` on `target`, as an error made here would have, without the
/// frames from the innermost call of `constructorOpt` up.
NATIVE(errorCaptureStackTrace)
{
    UNUSED();
    const JSValue target = arg(args, argc, 0);
    if (!isObject(target) || proxyOf(asObject(target)))
        return typeError(vm, "Invalid argument");
    const JSValue skip = arg(args, argc, 1);
    const JSFunction* skipTo = isFunction(skip) ? static_cast<const JSFunction*>(asObject(skip)) : nullptr;
    if (asObject(target)->cls() == ObjClass::Error && vm.ctx.options.ownErrorStack) {
        // An error, most often in its constructor, which has yet to set its name.
        asObject(target)->putOwn(vm, vm.atoms.errorStack, framesFrom(vm, skipTo), attr::kConfigurable);
        retain(vm.lazyStack);
        asObject(target)->putOwn(vm, vm.atoms.stack, vm.lazyStack, attr::kAccessor | attr::kConfigurable);
        return JSValue::undefined();
    }
    const JSValue header = errorToString(vm, target, nullptr, 0, nullptr);
    if (header.isException())
        return header;
    const Handle frames = Handle::adopt(framesFrom(vm, skipTo));
    asObject(target)->putOwn(vm, vm.atoms.stack, headed(vm, header, frames.get()), attr::kWritable | attr::kConfigurable);
    return JSValue::undefined();
}

/// `get Error.prototype.stack`: the stack trace of an error, and undefined for any other object.
NATIVE(errorStackGet)
{
    UNUSED();
    if (!isObject(self))
        return typeError(vm, "Error.prototype.stack: this is not an object");
    JSObject* o = asObject(self);
    std::uint8_t attrs = 0;
    const JSValue* text = o->cls() == ObjClass::Error && !proxyOf(o) ? o->findOwn(vm, vm.atoms.errorStack, &attrs) : nullptr;
    if (!text)
        return JSValue::undefined();
    const Handle kept = Handle::retained(*text);
    if (attrs & attr::kWritable) {
        retain(kept.get());
        return kept.get();
    }
    // The first read: until now there are the frames alone.
    const JSValue whole = wholeStack(vm, o, kept.get());
    retain(whole);
    o->putOwn(vm, vm.atoms.errorStack, whole, attr::kWritable | attr::kConfigurable);
    return whole;
}

/// `set Error.prototype.stack`: a `stack` property of the object's own, never one of Error.prototype.
NATIVE(errorStackSet)
{
    UNUSED();
    const JSValue v = arg(args, argc, 0);
    if (!isObject(self))
        return typeError(vm, "Error.prototype.stack: this is not an object");
    if (!isString(v))
        return typeError(vm, "Error.prototype.stack: the value is not a string");
    JSObject* o = asObject(self);
    if (o == vm.errorProtos[std::size_t(ErrorCode::Exception)])
        return typeError(vm, "Error.prototype.stack: Error.prototype has no stack to set");
    Key key = vm.internKey(std::string_view("stack"));
    PropDesc desc;
    int done = objGetOwnProperty(vm, o, key, &desc);
    if (done == 0) {
        desc.value = Handle::retained(v);
        desc.hasValue = desc.hasWritable = desc.hasEnumerable = desc.hasConfigurable = true;
        desc.writable = desc.enumerable = desc.configurable = true;
        done = objDefineOwnProperty(vm, o, key, desc);
    } else if (done > 0) {
        done = objSet(vm, o, key, v, self);
    }
    detail::decRef(key);
    if (done < 0)
        return JSValue::exception();
    return done ? JSValue::undefined() : typeError(vm, "Error.prototype.stack: the property cannot be set");
}

NATIVE(aggregateErrorCtor)
{
    UNUSED();
    JSObject* made;
    if (!vm.newTarget.isUndefined() && isObject(self)) {
        made = asObject(self);
        retain(self);
    } else {
        made = newPlain(vm, reinterpret_cast<JSObject*>(data));
    }
    Handle keep = Handle::adopt(toJSValue(made));
    JSValue r = fillError(vm, made, arg(args, argc, 1), arg(args, argc, 2));
    if (r.isException())
        return r;
    JSArray* errors = vm.newArray(vm.protos.array);
    Handle errorsKeep = Handle::adopt(toJSValue(errors));
    if (!forEachIterated(vm, arg(args, argc, 0), [&](JSValue v) {
            retain(v);
            errors->append(vm, v);
            return Step::Continue;
        }))
        return JSValue::exception();
    Key k = vm.internKey(std::string_view("errors"));
    retain(errorsKeep.get());
    made->putOwn(vm, k, errorsKeep.get(), attr::kWritable | attr::kConfigurable);
    detail::decRef(k);
    return keep.take();
}

NATIVE(errorCtor)
{
    UNUSED();
    JSObject* made;
    if (!vm.newTarget.isUndefined() && isObject(self)) {
        made = asObject(self);
        retain(self);
    } else {
        made = newPlain(vm, reinterpret_cast<JSObject*>(data));
    }
    Handle keep = Handle::adopt(toJSValue(made));
    JSValue r = fillError(vm, made, arg(args, argc, 0), arg(args, argc, 1));
    if (r.isException())
        return r;
    return keep.take();
}

NATIVE(errorToString)
{
    UNUSED();
    if (!isObject(self))
        return typeError(vm, "Error.prototype.toString requires that 'this' be an Object");
    JSValue name = getProperty(vm, self, vm.atoms.name), message = getProperty(vm, self, vm.atoms.message);
    if (name.isException() || message.isException()) {
        release(name.isException() ? JSValue::undefined() : name);
        return JSValue::exception();
    }
    Handle nameKeep = Handle::adopt(name), messageKeep = Handle::adopt(message);
    Handle n = Handle::adopt(name.isUndefined() ? makeString(vm, std::string_view("Error")) : toStringValue(vm, name));
    if (n.get().isException())
        return n.get();
    Handle m = Handle::adopt(message.isUndefined() ? makeString(vm, StringView()) : toStringValue(vm, message));
    if (m.get().isException())
        return m.get();
    const StringView head = asString(n.get())->text(), rest = asString(m.get())->text();
    if (head.empty())
        return m.take();
    if (rest.empty())
        return n.take();
    Char few[64];
    if (head.size() + 2 + rest.size() > std::size(few)) {
        String all(head);
        all += u": ";
        all += rest;
        return makeBuilt(vm, all);
    }
    Char* at = std::copy(head.begin(), head.end(), few);
    *at++ = u':';
    *at++ = u' ';
    at = std::copy(rest.begin(), rest.end(), at);
    return makeString(vm, StringView(few, std::size_t(at - few)));
}

/// The first line of the stack of the error `o`, then `frames`.
JSValue wholeStack(VM& vm, JSObject* o, JSValue frames)
{
    // (`toString` of the language itself, whatever the error has. A getter that throws: as for an error with nothing in it.)
    JSValue head = errorToString(vm, toJSValue(o), nullptr, 0, nullptr);
    if (head.isException()) {
        vm.clearException();
        head = makeString(vm, std::string_view("Error"));
    }
    return headed(vm, head, frames);
}

// -------------------------------------------------------------------- Array ---

NATIVE(arrayCtor)
{
    UNUSED();
    // (The place that calls: the frame's instruction, when this is what it calls.)
    CodeBlock* site = nullptr;
    std::uint32_t at = 0;
    if (vm.frameTop > vm.frameBase)
        if (const Frame& fr = vm.frameTop[-1]; fr.code && fr.pc > fr.code->code.data() && fr.pc <= fr.code->code.data() + fr.code->code.size()) {
            const Ins* call = fr.pc - (fr.pc[-1].opcode() == Op::Cache && fr.pc - 1 > fr.code->code.data() ? 2 : 1);
            if (call->opcode() == Op::New || call->opcode() == Op::Call) {
                site = fr.code;
                at = std::uint32_t(call - fr.code->code.data());
            }
        }
    JSArray* a = vm.newFreshArray(site, at);
    Handle keep = Handle::adopt(toJSValue(a));
    // `Reflect.construct(Array, args, C)`: `this` was made with the prototype of `C`.
    if (!vm.newTarget.isUndefined() && isObject(self)) {
        JSObject* made = asObject(self)->proto(vm);
        if (made && made != vm.protos.array)
            a->setProto(vm, made);
    }
    if (argc == 1 && args[0].isNumber()) {
        const double d = args[0].asNumber();
        if (d < 0 || d != std::floor(d) || d > 4294967295.0)
            return vm.throwError(ErrorCode::RangeError, "Invalid array length");
        if (d > double(JSArray::kMaxDenseGap)) {
            makeSparse(vm, a);
            setSparseLength(vm, a, std::uint32_t(d), false);
        } else {
            a->resize(vm, std::uint32_t(d));
        }
    } else {
        a->appendAll(vm, args, argc);
    }
    return keep.take();
}

NATIVE(arrayIsArray)
{
    UNUSED();
    const int r = isArrayValue(vm, arg(args, argc, 0));
    return r < 0 ? JSValue::exception() : JSValue::boolean(r == 1);
}

/// The array a mutating method works on: frozen arrays refuse.
static JSArray* thisMutableArray(VM& vm, JSValue self)
{
    JSArray* a = thisArray(vm, self);
    if (a && elementsFrozen(a)) {
        vm.throwError(ErrorCode::TypeError, "the array is frozen");
        return nullptr;
    }
    return a;
}

NATIVE(arrayPushImpl)
{
    UNUSED();
    JSArray* a = thisMutableArray(vm, self);
    if (!a)
        return JSValue::exception();
    if (a->h.flags & cellflags::kNotExtensible)
        return typeError(vm, "Cannot add property, object is not extensible");
    if (argc && !vm.plainHoles(a)) {
        // Something above the array has an element: each store is a `Set` that may meet a setter, or an accessor
        // without one, which throws.
        Handle keep = Handle::retained(self);
        const double length = double(a->length);
        for (std::uint32_t i = 0; i < argc; ++i) {
            Key k = toPropertyKey(vm, JSValue::boxNumber(length + i));
            if (!k)
                return JSValue::exception();
            const bool ok = setProperty(vm, self, k, args[i], true);
            detail::decRef(k);
            if (!ok)
                return JSValue::exception();
        }
        const JSValue n = JSValue::boxNumber(length + argc);
        if (!setProperty(vm, self, vm.atoms.length, n, true))
            return JSValue::exception();
        return n;
    }
    a->appendAll(vm, args, argc);
    return JSValue::boxNumber(double(a->length));
}

NATIVE(arrayPopImpl)
{
    UNUSED();
    JSArray* a = thisMutableArray(vm, self);
    if (!a)
        return JSValue::exception();
    JSValue v = a->pop(vm);
    return v.isHole() ? JSValue::undefined() : v;
}

NATIVE(arrayShiftImpl)
{
    UNUSED();
    JSArray* a = thisMutableArray(vm, self);
    if (!a)
        return JSValue::exception();
    if (!a->length)
        return JSValue::undefined();
    JSValue v = a->get(0);
    retain(v);
    a->removeRange(vm, 0, 1);
    return v.isHole() ? JSValue::undefined() : v;
}

NATIVE(arrayUnshiftImpl)
{
    UNUSED();
    JSArray* a = thisMutableArray(vm, self);
    if (!a)
        return JSValue::exception();
    a->insertGap(vm, 0, argc);
    for (std::uint32_t i = 0; i < argc; ++i) {
        retain(args[i]);
        a->vals()[i] = args[i];
    }
    a->repack();
    if (a->packed < a->length)
        vm.writeBarrier(a);
    return JSValue::boxNumber(double(a->length));
}

NATIVE(arrayJoin)
{
    UNUSED();
    const JoinOf joining(vm, self);
    if (joining.inner)
        return makeString(vm, StringView());
    ArrayView view(vm, self, false);
    JSArray* a = view.a;
    if (!a)
        return JSValue::exception();
    static constexpr Char kComma[] = u",";
    StringView sepText(kComma, 1);
    Handle sepKeep;
    JSValue sepArg = arg(args, argc, 0);
    // The length as it was at the start, as the language says: a separator's or an element's `toString` that shortens
    // the array leaves the rest empty, it does not end the text.
    const std::uint32_t length = a->length;
    if (!sepArg.isUndefined()) {
        JSValue s = toStringValue(vm, sepArg);
        if (s.isException())
            return s;
        sepKeep = Handle::adopt(s);
        sepText = asString(s)->text();
        if (isObject(sepArg) && typedArrayOf(self)) {
            // The separator's `toString` ran code, which can resize a typed array's buffer: its elements are read now.
            ArrayView now(vm, self, false);
            if (!now.a)
                return JSValue::exception();
            view.holder = std::move(now.holder);
            a = now.a;
        }
    }
    retain(self);
    Handle keep = Handle::adopt(self);
    // Strings, numbers and nothing else (no element whose text runs code): one pass for the length, one writing every
    // piece -- strings, digits, separators -- straight into the result. No string for any number, no growing buffer.
    if (a->length == length) {
        const std::uint32_t n = a->length;
        std::uint64_t total = n ? std::uint64_t(sepText.size()) * (n - 1) : 0;
        bool plain = true;
        for (std::uint32_t i = 0; i < n && plain; ++i) {
            const JSValue e = a->get(i);
            if (isString(e))
                total += asString(e)->length;
            else if (e.isNumber())
                total += numberTextLength(e);
            else
                plain = e.isNullish() || (e.isHole() && vm.plainHoles(a));
        }
        if (plain && n == 1 && isString(a->get(0))) {  // (also a text of the host's that is longer than a program can make one)
            const JSValue only = a->get(0);
            retain(only);
            return only;
        }
        if (plain && total > ContextImpl::kMaxStringLength)
            return vm.throwError(ErrorCode::RangeError, "Invalid string length");
        if (plain) {
            for (std::uint32_t i = 0; i < n; ++i)
                if (isString(a->get(i)))
                    (void)asString(a->get(i))->text();  // (a rope made flat first: that asks for memory, the cell below too)
            StringCell* cell = vm.ctx.newStringRoom(StringView(), StringView(), std::size_t(total));
            Char* out = cell->mutableChars();
            for (std::uint32_t i = 0; i < n; ++i) {
                if (i) {
                    if (sepText.size() == 1)
                        *out++ = sepText[0];
                    else if (!sepText.empty()) {
                        std::memcpy(out, sepText.data(), sepText.size() * sizeof(Char));
                        out += sepText.size();
                    }
                }
                const JSValue e = a->get(i);
                if (isString(e)) {
                    const StringView t = asString(e)->text();
                    if (!t.empty())
                        std::memcpy(out, t.data(), t.size() * sizeof(Char));
                    out += t.size();
                } else if (e.isNumber()) {
                    out += formatNumberInto(e, out);
                }
            }
            cell->length = std::uint32_t(total);
            return JSValue::cell(cell);
        }
    }
    const String sep(sepText);
    String out;
    for (std::uint32_t i = 0; i < length; ++i) {
        if (out.size() > ContextImpl::kMaxStringLength)
            return vm.throwError(ErrorCode::RangeError, "Invalid string length");
        if (i)
            out += sep;
        if (i >= a->length)
            continue;
        Handle e = Handle::retained(a->get(i));
        if (e.get().isHole()) {
            e = Handle::adopt(readHole(vm, a, i));
            if (e.get().isException())
                return JSValue::exception();
        }
        if (e.get().isNullish())
            continue;
        JSValue s = toStringValue(vm, e.get());
        if (s.isException())
            return s;
        out += asString(s)->text();
        release(s);
    }
    return makeBuilt(vm, out);
}

NATIVE(arrayToString)
{
    UNUSED();
    Handle object = Handle::adopt(toObject(vm, self));
    if (object.get().isException())
        return object.get();
    JSValue join = getProperty(vm, object.get(), vm.atoms.join);
    if (join.isException())
        return join;
    Handle keep = Handle::adopt(join);
    if (isFunction(join))
        return vm.call(join, object.get(), nullptr, 0);
    return objectToString(vm, object.get(), args, argc, data);
}

/// After `out[at, at + count)` was copied from `src[from, ...)`: a hole of the copy is an element when something above `src`
/// has one there (`HasProperty` and `Get` through its prototypes), as slice, splice and concat read. False on an exception.
static bool holesThroughProtos(VM& vm, JSArray* out, std::uint32_t at, JSArray* src, std::uint32_t from, std::uint32_t count)
{
    if (out->boxed() && out->packed >= at + count)
        return true;
    if (count <= 8) {
        // A short copy is looked through first: most have no hole, and that is all there is to know.
        const std::uint64_t hole = out->nums() ? JSArray::kNumHole : kHole;
        const JSValue* const v = out->store + at;
        bool any = false;
        for (std::uint32_t i = 0; i < count; ++i)
            any |= v[i].bits == hole;
        if (!any)
            return true;
    }
    // Nothing above the source answers for a hole: a hole stays a hole.
    if (vm.plainHoles(src))
        return true;
    for (std::uint32_t i = 0; i < count; ++i) {
        if (!out->holeAt(at + i))
            continue;
        Key k = toPropertyKey(vm, JSValue::boxNumber(double(from) + i));
        if (!k)
            return false;
        const bool has = hasProperty(vm, toJSValue(src), k);
        const JSValue v = has ? getProperty(vm, toJSValue(src), k) : JSValue::undefined();
        detail::decRef(k);
        if (v.isException())
            return false;
        if (has)
            out->put(vm, at + i, v);
    }
    return true;
}

NATIVE(arraySlice)
{
    UNUSED();
    if (!hasElems(self) || !arraySpeciesPlain(vm, self))
        return arraySliceGeneric(vm, self, args, argc);
    JSArray* const a = static_cast<JSArray*>(asObject(self));
    std::int64_t from, to;
    if (!relativeIndex(vm, arg(args, argc, 0), a->length, 0, &from) || !relativeIndex(vm, arg(args, argc, 1), a->length, a->length, &to))
        return JSValue::exception();
    const std::uint32_t count = to > from ? std::uint32_t(to - from) : 0;
    // A `valueOf` of the second argument may have shortened the array (and given back its buffer): copy what is still
    // there; the rest of the result is holes, as for any index the source no longer has.
    const std::uint32_t have = from < a->length ? std::min<std::uint32_t>(count, a->length - std::uint32_t(from)) : 0;
    JSArray* out = vm.newArray(vm.protos.array, 0, count);
    Handle keep = Handle::adopt(toJSValue(out));
    out->appendRange(vm, a, std::uint32_t(from), have);
    if (have < count)
        out->resize(vm, count);
    if (!holesThroughProtos(vm, out, 0, a, std::uint32_t(from), count))
        return JSValue::exception();
    return keep.take();
}

NATIVE(arraySpliceImpl)
{
    UNUSED();
    JSArray* a = thisMutableArray(vm, self);
    if (!a)
        return JSValue::exception();
    std::int64_t start, count;
    const std::uint32_t length = a->length;
    if (!relativeIndex(vm, arg(args, argc, 0), length, 0, &start))
        return JSValue::exception();
    double d = 0;
    if (argc >= 2 && !toNumber(vm, args[1], &d))
        return JSValue::exception();
    // A `valueOf` that shortened the array (and maybe gave back its buffer): the length read first is the one that
    // counts, as it does for the language, and what went is holes.
    if (a->length < length)
        a->resize(vm, length);
    if (argc == 0)
        count = 0;
    else if (argc == 1)
        count = a->length - start;
    else
        count = std::int64_t(std::min(std::max(d != d ? 0 : std::trunc(d), 0.0), double(a->length - start)));
    JSArray* removed = vm.newArray(vm.protos.array);
    Handle keep = Handle::adopt(toJSValue(removed));
    removed->appendRange(vm, a, std::uint32_t(start), std::uint32_t(count));
    if (!holesThroughProtos(vm, removed, 0, a, std::uint32_t(start), std::uint32_t(count)))
        return JSValue::exception();
    // As many as are both removed and inserted are written over in place; only the difference moves the tail, once.
    const std::uint32_t inserted = argc > 2 ? argc - 2 : 0;
    const std::uint32_t over = std::uint32_t(std::min<std::int64_t>(count, inserted));
    for (std::uint32_t i = 0; i < over; ++i) {
        retain(args[2 + i]);
        if (a->holeAt(std::uint32_t(start) + i)) {
            a->vals()[start + i] = args[2 + i];  // (a hole holds no count to let go of)
        } else {
            a->put(vm, std::uint32_t(start) + i, args[2 + i]);
        }
    }
    if (count > over) {
        a->removeRange(vm, std::uint32_t(start) + over, std::uint32_t(count) - over);
    } else if (inserted > over) {
        a->insertGap(vm, std::uint32_t(start) + over, inserted - over);
        for (std::uint32_t i = over; i < inserted; ++i) {
            retain(args[2 + i]);
            a->vals()[start + i] = args[2 + i];
        }
    }
    if (a->boxed()) {
        a->repack(std::uint32_t(start));
        if (inserted)
            vm.writeBarrier(a);
    }
    return keep.take();
}

/// Whether `e` is an array with no names of its own under an `Array.prototype` that, like `Object.prototype` above it,
/// has no `Symbol.isConcatSpreadable`: concat spreads it with nothing to look up. Both prototypes are watched once found
/// so (`VM::concatSpreadEpoch`), and the arrays' shape is kept with that.
static bool concatSpreadsPlain(VM& vm, JSValue e)
{
    if (!isObject(e))
        return false;
    JSObject* a = asObject(e);
    if (a->cls() != ObjClass::Array && a->cls() != ObjClass::IntArray && a->cls() != ObjClass::NumArray)
        return false;
    if (vm.concatSpreadEpoch == vm.globalEpoch)
        return a->h.shape == vm.concatSpreadShape;
    JSObject* ap = vm.protos.array;
    JSObject* op = vm.protos.object;
    if (!ap || !op)
        return false;
    const std::uint32_t plain = vm.rootShapeFor(ap, 0)->id;
    if (a->h.shape != plain || ap->proto(vm) != op || op->proto(vm) || ap->findOwn(vm, vm.atoms.symIsConcatSpreadable) ||
        op->findOwn(vm, vm.atoms.symIsConcatSpreadable))
        return false;
    if (vm.watchMethod(ap, ap) && vm.watchMethod(op, op)) {
        vm.concatSpreadEpoch = vm.globalEpoch;
        vm.concatSpreadShape = plain;
    }
    return true;
}

NATIVE(arrayConcat)
{
    UNUSED();
    if (!hasElems(self) || !arraySpeciesPlain(vm, self))
        return arrayConcatGeneric(vm, self, args, argc);
    // (room for the elements of the arrays among them at once, and one for each other value)
    std::uint64_t room = 0;
    for (std::uint32_t i = 0; i <= argc; ++i) {
        const JSValue e = i == 0 ? self : args[i - 1];
        if (i && isObject(e) && (proxyOf(asObject(e)) || asObject(e)->cls() == ObjClass::SparseArray))
            return arrayConcatGeneric(vm, self, args, argc);  // (whether a proxy is an array is its target's)
        room += hasElems(e) ? static_cast<JSArray*>(asObject(e))->length : 1;
    }
    JSArray* out = vm.newArray(vm.protos.array, 0, std::uint32_t(std::min<std::uint64_t>(room, 1u << 20)));
    Handle keep = Handle::adopt(toJSValue(out));
    for (std::uint32_t i = 0; i <= argc; ++i) {
        const JSValue e = i == 0 ? self : args[i - 1];
        if (concatSpreadsPlain(vm, e)) {
            // A plain array: its elements a block at a time, nothing read from it by name.
            JSArray* from = static_cast<JSArray*>(asObject(e));
            const std::uint32_t at = out->length, n = from->length;
            if (std::uint64_t(at) + n > 0xFFFFFFFFull)
                return typeError(vm, "Invalid array length");
            out->appendRange(vm, from, 0, n);
            if (!holesThroughProtos(vm, out, at, from, 0, n))
                return JSValue::exception();
            continue;
        }
        bool spread = false;
        if (isObject(e)) {
            JSValue flag = getProperty(vm, e, vm.atoms.symIsConcatSpreadable);
            if (flag.isException())
                return flag;
            spread = flag.isUndefined() ? isArray(e) : toBoolean(flag);
            release(flag);
            if (spread && (!isArray(e) || proxyOf(asObject(e)))) {
                // An array-like or a proxy: its length and each index it has, as the language reads them.
                Handle len = Handle::adopt(getProperty(vm, e, vm.atoms.length));
                double n = 0;
                if (len.get().isException() || !toNumber(vm, len.get(), &n))
                    return JSValue::exception();
                n = n != n || n <= 0 ? 0 : std::min(std::trunc(n), 9007199254740991.0);
                if (double(out->length) + n > 9007199254740991.0)
                    return typeError(vm, "Invalid array length");
                if (double(out->length) + n > 4294967295.0) {
                    // No array is this long. The language reads each element before it finds that out.
                    for (double k = 0; k < n; ++k) {
                        Key key = toPropertyKey(vm, JSValue::boxNumber(k));
                        if (!key)
                            return JSValue::exception();
                        const bool has = hasProperty(vm, e, key);
                        const JSValue v = has ? getProperty(vm, e, key) : JSValue::undefined();
                        detail::decRef(key);
                        if (v.isException() || (!has && !vm.exception.isUndefined()))
                            return JSValue::exception();
                        release(v);
                    }
                    return vm.throwError(ErrorCode::RangeError, "Invalid array length");
                }
                if (double(out->length) + n > double(JSArray::kMaxDenseGap))
                    throw Error(ErrorCode::OutOfMemory, "arrays are dense; this length is too large");
                const std::uint32_t at = out->length;
                out->resize(vm, at + std::uint32_t(n));
                for (std::uint32_t k = 0; k < std::uint32_t(n); ++k) {
                    Key key = toPropertyKey(vm, JSValue::boxNumber(double(k)));
                    if (!key)
                        return JSValue::exception();
                    const bool has = hasProperty(vm, e, key);
                    const JSValue v = has ? getProperty(vm, e, key) : JSValue::undefined();
                    detail::decRef(key);
                    if (v.isException() || (!has && !vm.exception.isUndefined()))
                        return JSValue::exception();
                    if (has)
                        out->put(vm, at + k, v);
                }
                continue;
            }
        }
        if (!spread) {
            out->appendAll(vm, &e, 1);
            continue;
        }
        ArrayView view(vm, e);
        if (!view.a)
            return JSValue::exception();
        if (std::uint64_t(out->length) + view.a->length > 0xFFFFFFFFull)
            return typeError(vm, "Invalid array length");
        const std::uint32_t at = out->length, n = view.a->length;
        out->appendAll(vm, view.a->vals(), n);
        if (isArray(e) && !holesThroughProtos(vm, out, at, view.a, 0, n))
            return JSValue::exception();
    }
    return keep.take();
}

NATIVE(arrayReverseImpl)
{
    UNUSED();
    if (hasElems(self) && static_cast<JSArray*>(asObject(self))->length < 2) {
        retain(self);
        return self;
    }
    JSArray* a = thisMutableArray(vm, self);
    if (!a)
        return JSValue::exception();
    std::reverse(a->vals(), a->vals() + a->length);
    a->repack();
    retain(self);
    return self;
}

NATIVE(arrayFillImpl)
{
    UNUSED();
    JSArray* a = thisMutableArray(vm, self);
    if (!a)
        return JSValue::exception();
    std::int64_t from, to;
    if (!relativeIndex(vm, arg(args, argc, 1), a->length, 0, &from) || !relativeIndex(vm, arg(args, argc, 2), a->length, a->length, &to))
        return JSValue::exception();
    const JSValue v = arg(args, argc, 0);
    if (a->boxed() ? !v.isCell() && to <= a->packed : a->ints() ? v.isInt32() : v.isNumber()) {
        // Over elements that hold no cells, a value the array keeps as it is.
        if (from < to)
            std::fill(a->store + from, a->store + to, a->nums() ? JSArray::rawOf(v) : v);
        if (a->boxed() && !v.isNumber() && from < a->packed)
            a->packed = std::uint32_t(from);
        retain(self);
        return self;
    }
    if (from < to)  // (which makes it an array of values, if it was none and is to be one)
        a->setAt(vm, std::uint32_t(from++), (retain(v), v));
    if (from < to && a->boxed()) {
        std::fill(a->store + from, a->store + to, v);
        if (v.isNumber() ? from <= a->packed && to > a->packed : from < a->packed)
            a->packed = std::uint32_t(v.isNumber() ? to : from);
        retain(self);
        return self;
    }
    for (std::int64_t i = from; i < to; ++i)
        a->setAt(vm, std::uint32_t(i), (retain(v), v));
    retain(self);
    return self;
}

/// Sorts numbers by value, or backwards, by their digits (`sortWords`): false, with nothing changed, when there are so few
/// that comparing is faster, or the value is not all there is to it (a NaN, which a comparison calls equal to all, or a
/// zero of each sign, which keep their order).
bool sortNumbers(Vec<JSValue>& items, bool backwards)
{
    const std::size_t n = items.size();
    const auto at = [&](std::size_t i) { return backwards ? n - 1 - i : i; };
    if (n < 128)
        return false;
    Vec<std::uint32_t> ints(n);  // (without a sign in the same order)
    std::size_t i = 0;
    for (; i < n && items[i].isInt32(); ++i)
        ints[i] = std::uint32_t(items[i].asInt32()) ^ 0x80000000u;
    if (i == n) {
        sortWords(ints);
        for (std::size_t k = 0; k < n; ++k)
            items[k] = JSValue::int32(std::int32_t(ints[at(k)] ^ 0x80000000u));
        return true;
    }
    if (n < 512)
        return false;
    constexpr std::uint64_t kTop = std::uint64_t(1) << 63;
    Vec<std::uint64_t> keys(n);
    unsigned zeros = 0;
    for (std::size_t k = 0; k < n; ++k) {
        const double d = items[k].asNumber();
        std::uint64_t bits;
        std::memcpy(&bits, &d, sizeof bits);
        if (d != d)
            return false;
        if (d == 0)
            zeros |= bits ? 1u : 2u;
        keys[k] = bits ^ ((0 - (bits >> 63)) | kTop);
    }
    if (zeros == 3)
        return false;
    sortWords(keys);
    for (std::size_t k = 0; k < n; ++k) {
        const std::uint64_t key = keys[at(k)], bits = key ^ ((0 - (key >> 63 ^ 1)) | kTop);
        double d;
        std::memcpy(&d, &bits, sizeof d);
        items[k] = JSValue::boxNumber(d);
    }
    return true;
}

NATIVE(arraySortImpl)
{
    UNUSED();
    JSArray* a = thisMutableArray(vm, self);
    if (!a)
        return JSValue::exception();
    const JSValue compare = arg(args, argc, 0);
    if (!compare.isUndefined() && !isFunction(compare))
        return typeError(vm, "The comparison function must be either a function or undefined");
    retain(self);
    Handle keep = Handle::adopt(self);
    Vec<JSValue> items;
    items.reserve(a->length);
    std::uint32_t undefinedCount = 0, holes = 0;
    for (std::uint32_t i = 0; i < a->length; ++i) {
        const JSValue e = a->get(i);
        if (e.isHole())
            ++holes;
        else if (e.isUndefined())
            ++undefinedCount;
        else {
            retain(e);
            items.push_back(e);
        }
    }
    bool failed = false;
    std::vector<JSValue> keys;  // the strings of a default sort
    const VM::RepeatedCall comparator = vm.prepareCall(compare, JSValue::undefined());
    auto less = [&](JSValue x, JSValue y) -> bool {
        if (failed)
            return false;
        if (!compare.isUndefined()) {
            JSValue pair[2] = {x, y};
            JSValue r = vm.callRepeated(comparator, pair, 2);
            if (r.isException()) {
                failed = true;
                return false;
            }
            if (r.isInt32())
                return r.asInt32() < 0;
            double d;
            const bool ok = toNumber(vm, r, &d);
            release(r);
            if (!ok) {
                failed = true;
                return false;
            }
            return d < 0;
        }
        JSValue sx = toStringValue(vm, x);
        if (sx.isException()) {
            failed = true;
            return false;
        }
        JSValue sy = toStringValue(vm, y);
        if (sy.isException()) {
            release(sx);
            failed = true;
            return false;
        }
        const bool r = compareStrings(sx, sy) < 0;
        release(sx);
        release(sy);
        return r;
    };
    // `(a, b) => a - b` on numbers: the same answers without calling it.
    const int numeric = numericComparator(compare);
    bool numbers = numeric != 0;
    for (std::size_t k = 0; k < items.size() && numbers; ++k)
        numbers = items[k].isNumber();
    if (numbers && sortNumbers(items, numeric < 0))
        ;  // (done)
    else if (numbers && numeric > 0)
        mergeSort(items.data(), items.data() + items.size(), [](JSValue x, JSValue y) { return x.asNumber() - y.asNumber() < 0; });
    else if (numbers)
        mergeSort(items.data(), items.data() + items.size(), [](JSValue x, JSValue y) { return y.asNumber() - x.asNumber() < 0; });
    else if (compare.isUndefined() ? !sortAsTexts(vm, items) : !sortByParts(vm, items, compare)) {
        const int done = compare.isUndefined() ? 0 : bi::mergeInScript(vm, items, compare);
        failed = done < 0;
        if (!done)
            mergeSort(items.data(), items.data() + items.size(), less);
    }
    if (failed) {
        for (JSValue v : items)
            release(v);
        return JSValue::exception();
    }
    return bi::sortedBack(vm, self, items, undefinedCount, holes);
}

}  // namespace

JSValue bi::sortedBack(VM& vm, JSValue self, const Vec<JSValue>& items, std::uint32_t undefinedCount, std::uint32_t holes)
{
    JSArray* const a = thisMutableArray(vm, self);  // (the comparison may have frozen it)
    if (!a)
        return JSValue::exception();
    // Write back: sorted values, then undefined, then holes. Each slot gets the count the item carries. A comparator that
    // shortened the array does not shorten what is written: the array is as long as the values again (and its buffer too).
    const std::uint64_t written = std::uint64_t(items.size()) + undefinedCount, total = written + holes;
    if (!vm.plainHoles(a) || (a->length < written && (a->h.flags & cellflags::kNotExtensible))) {
        // The comparison gave the array an index property with attributes of its own, or shortened one that cannot grow.
        // Each place is set or deleted as the language does it: a hole that is now a property that cannot go is a TypeError.
        bool ok = true;
        for (std::uint64_t i = 0; i < total && ok; ++i) {
            Key k = toPropertyKey(vm, JSValue::boxNumber(double(i)));
            if (!k) {
                ok = false;
                break;
            }
            ok = i < written ? setProperty(vm, self, k, i < items.size() ? items[std::size_t(i)] : JSValue::undefined(), true)
                            : deleteProperty(vm, self, k, true);
            detail::decRef(k);
        }
        for (JSValue v : items)
            release(v);
        if (!ok)
            return JSValue::exception();
        retain(self);
        return self;
    }
    if (a->length < written) {
        try {
            a->resize(vm, std::uint32_t(written));
        } catch (...) {
            for (JSValue v : items)
                release(v);
            throw;
        }
    }
    const std::uint32_t n = a->length;
    if (!a->boxed() && items.size() == n &&
        std::all_of(items.begin(), items.end(), [&](JSValue v) { return a->ints() ? v.isInt32() : v.isNumber(); })) {
        // An array of int32s or doubles stays one.
        for (std::uint32_t i = 0; i < n; ++i)
            a->store[i] = a->ints() ? items[i] : JSArray::rawOf(items[i]);
        retain(self);
        return self;
    }
    a->vals();
    a->packed = 0;
    const std::uint32_t end = std::uint32_t(std::min<std::uint64_t>(total, n));  // (what the comparison pushed stays)
    for (std::uint32_t i = 0; i < end; ++i) {
        const JSValue old = a->get(i);
        a->vals()[i] = JSValue::undefined();
        release(old);
    }
    std::uint32_t at = 0;
    for (JSValue v : items)
        a->vals()[at++] = v;
    for (std::uint32_t i = 0; i < undefinedCount; ++i)
        a->vals()[at++] = JSValue::undefined();
    while (at < end)
        a->vals()[at++] = JSValue::hole();
    a->repack();
    if (a->packed < a->length)
        vm.writeBarrier(a);
    retain(self);
    return self;
}

namespace {

/// A mutating method of Array.prototype on an array-like that is not an array: it works on a copy of the elements, which
/// are then written back (and the length) to the object.
JSValue mutateGeneric(VM& vm, JSValue self, const JSValue* args, std::uint32_t argc, void* data, FastNative impl)
{
    if (hasElems(self))
        return impl(vm, self, args, argc, data);
    if (self.isNullish())
        return typeError(vm, "Array.prototype method called on incompatible receiver " + describe(vm, self));
    ArrayView view(vm, self);
    JSArray* copy = view.a;
    if (!copy)
        return JSValue::exception();
    const std::uint32_t before = copy->length;
    const JSValue copyValue = toJSValue(copy);
    JSValue result = impl(vm, copyValue, args, argc, data);
    if (result.isException())
        return result;
    Handle resultKeep = Handle::adopt(result);
    if (isObject(self)) {
        const std::uint32_t after = copy->length;
        for (std::uint32_t i = 0; i < after; ++i) {
            Key k = toPropertyKey(vm, JSValue::boxNumber(double(i)));
            if (!k)
                return JSValue::exception();
            const JSValue v = copy->at(i);
            const bool ok = v.isHole() ? deleteProperty(vm, self, k, true) : setProperty(vm, self, k, v, true);
            detail::decRef(k);
            if (!ok)
                return JSValue::exception();
        }
        for (std::uint32_t i = after; i < before; ++i) {
            Key k = toPropertyKey(vm, JSValue::boxNumber(double(i)));
            if (!k)
                return JSValue::exception();
            const bool ok = deleteProperty(vm, self, k, true);
            detail::decRef(k);
            if (!ok)
                return JSValue::exception();
        }
        if (!setProperty(vm, self, vm.atoms.length, JSValue::boxNumber(double(after)), true))
            return JSValue::exception();
    }
    if (resultKeep.get() == copyValue) {
        retain(self);
        return self;
    }
    return resultKeep.take();
}

NATIVE(arrayPush)
{
    if (!hasElems(self) || (asObject(self)->h.flags & cellflags::kFrozen))
        return arrayPushGeneric(vm, self, args, argc);
    return mutateGeneric(vm, self, args, argc, data, arrayPushImpl);
}

NATIVE(arrayPop)
{
    if (!hasElems(self) || (asObject(self)->h.flags & (cellflags::kFrozen | cellflags::kNotExtensible)) || protoElements(vm, self))
        return arrayPopGeneric(vm, self);
    return mutateGeneric(vm, self, args, argc, data, arrayPopImpl);
}

NATIVE(arrayShift)
{
    if (!hasElems(self) || (asObject(self)->h.flags & (cellflags::kFrozen | cellflags::kNotExtensible)) || protoElements(vm, self))
        return arrayShiftGeneric(vm, self);
    return mutateGeneric(vm, self, args, argc, data, arrayShiftImpl);
}

NATIVE(arrayUnshift)
{
    if (!hasElems(self) || (asObject(self)->h.flags & (cellflags::kFrozen | cellflags::kNotExtensible)) || protoElements(vm, self))
        return arrayUnshiftGeneric(vm, self, args, argc);
    return mutateGeneric(vm, self, args, argc, data, arrayUnshiftImpl);
}

NATIVE(arraySplice)
{
    // (What is not a plain array, or makes its result by another species: the language's own steps.)
    if (!hasElems(self) || (asObject(self)->h.flags & (cellflags::kFrozen | cellflags::kNotExtensible)) || !arraySpeciesPlain(vm, self) || protoElements(vm, self))
        return arraySpliceGeneric(vm, self, args, argc);
    return mutateGeneric(vm, self, args, argc, data, arraySpliceImpl);
}

NATIVE(arrayReverse)
{
    if (!hasElems(self) || (asObject(self)->h.flags & (cellflags::kFrozen | cellflags::kNotExtensible)) || protoElements(vm, self))
        return arrayReverseGeneric(vm, self);
    return mutateGeneric(vm, self, args, argc, data, arrayReverseImpl);
}

NATIVE(arrayFill)
{
    if (!hasElems(self) || (asObject(self)->h.flags & (cellflags::kFrozen | cellflags::kNotExtensible)) || protoElements(vm, self))
        return arrayFillGeneric(vm, self, args, argc);
    return mutateGeneric(vm, self, args, argc, data, arrayFillImpl);
}


NATIVE(arrayCopyWithinImpl)
{
    UNUSED();
    JSArray* a = thisMutableArray(vm, self);
    if (!a)
        return JSValue::exception();
    const std::int64_t len = a->length;
    std::int64_t to, from, end;
    if (!relativeIndex(vm, arg(args, argc, 0), len, 0, &to) || !relativeIndex(vm, arg(args, argc, 1), len, 0, &from) ||
        !relativeIndex(vm, arg(args, argc, 2), len, len, &end))
        return JSValue::exception();
    const std::int64_t count = std::min(end - from, len - to);
    if (count > 0) {
        Vec<JSValue> slice;
        for (std::int64_t i = 0; i < count; ++i) {
            const JSValue v = a->at(std::uint32_t(from + i));
            retain(v);
            slice.push_back(v);
        }
        if (std::int64_t(a->length) < len) {
            // A `valueOf` shortened the array. The length read first counts: the array grows again to the last element copied.
            std::int64_t last = count;
            while (last > 0 && slice[std::size_t(last - 1)].isHole())
                --last;
            if (to + last > std::int64_t(a->length))
                a->resize(vm, std::uint32_t(to + last));
        }
        for (std::int64_t i = 0; i < count && to + i < std::int64_t(a->length); ++i) {
            const JSValue old = a->get(to + i);
            a->vals()[to + i] = slice[std::size_t(i)];
            a->noteStore(std::uint32_t(to + i), slice[std::size_t(i)]);
            release(old);
        }
        a->repack(a->packed);
    }
    retain(self);
    return self;
}

/// A fresh array of the elements of `self`, a hole read as undefined: what toReversed, toSorted, toSpliced and with start from.
NATIVE(arrayCopyWithin)
{
    if (!hasElems(self) || (asObject(self)->h.flags & (cellflags::kFrozen | cellflags::kNotExtensible)) || protoElements(vm, self))
        return arrayCopyWithinGeneric(vm, self, args, argc);
    return mutateGeneric(vm, self, args, argc, data, arrayCopyWithinImpl);
}

}  // namespace

NATIVE(bi::arraySortLoop)
{
    if (!hasElems(self) || (asObject(self)->h.flags & (cellflags::kFrozen | cellflags::kNotExtensible)) || protoElements(vm, self))
        return arraySortGeneric(vm, self, args, argc);
    return mutateGeneric(vm, self, args, argc, data, arraySortImpl);
}

namespace {



// ------------------------------------------------------------------- String ---

/// `this` as a string cell, owned in `*out`.
bool thisString(VM& vm, JSValue self, Handle* out)
{
    if (self.isNullish()) {
        typeError(vm, "String.prototype method called on null or undefined");
        return false;
    }
    JSValue s = toStringValue(vm, self);
    if (s.isException())
        return false;
    *out = Handle::adopt(s);
    return true;
}

NATIVE(stringCtor)
{
    UNUSED();
    JSValue v = argc ? args[0] : JSValue::cell(vm.ctx.intern(u""));
    if (argc && isSymbol(v)) {
        if (!vm.newTarget.isUndefined())
            return typeError(vm, "Cannot convert a Symbol value to a string");
        const auto* sym = static_cast<const ecmascript::SymbolCell*>(v.asCell());
        return makeString(vm, StringView(u"Symbol(" + sym->description + u")"));
    }
    JSValue text = toStringValue(vm, v);
    if (text.isException() || vm.newTarget.isUndefined() || !isObject(self))
        return text;
    // `new String(v)`: the object `new` made becomes the wrapper.
    wrapPrimitive(vm, asObject(self), ObjClass::String, text);
    if (asObject(self)->proto(vm) != vm.protos.string && !asObject(self)->isDictionary(vm))
        asObject(self)->toDictionary(vm);  // (no plain object under the same prototype has its shape: `megaFindRead`)
    release(text);
    retain(self);
    return self;
}

NATIVE(stringFromCharCode)
{
    UNUSED();
    if (argc == 1 && args[0].isInt32()) {
        const Char c = Char(std::uint32_t(args[0].asInt32()) & 0xFFFF);
        return makeString(vm, StringView(&c, 1));
    }
    if (Char few[8]; argc <= 8 && std::all_of(args, args + argc, [](JSValue v) { return v.isInt32(); })) {
        for (std::uint32_t i = 0; i < argc; ++i)
            few[i] = Char(std::uint32_t(args[i].asInt32()) & 0xFFFF);
        return makeString(vm, StringView(few, argc));
    }
    String out;
    out.reserve(argc);
    for (std::uint32_t i = 0; i < argc; ++i) {
        if (args[i].isInt32()) {
            out += char16_t(std::uint32_t(args[i].asInt32()) & 0xFFFF);
            continue;
        }
        double d;
        if (!toNumber(vm, args[i], &d))
            return JSValue::exception();
        out += char16_t(toUint32(d) & 0xFFFF);
    }
    return makeBuilt(vm, out);
}

NATIVE(stringCharAt)
{
    UNUSED();
    Handle s;
    if (!thisString(vm, self, &s))
        return JSValue::exception();
    double d = 0;
    if (!toNumber(vm, arg(args, argc, 0), &d))
        return JSValue::exception();
    d = d != d ? 0 : std::trunc(d);
    StringView text = asString(s.get())->text();
    const bool code = data != nullptr;
    if (d < 0 || d >= double(text.size()))
        return code ? JSValue::boxDouble(std::nan("")) : makeString(vm, StringView());
    return code ? JSValue::int32(text[std::size_t(d)]) : makeString(vm, text.substr(std::size_t(d), 1));
}

/// Where `sub` starts in `text` at or after `start` (not past the end of `text`), or `npos`. Eight places at a time are
/// looked at for the first and last units of `sub` (four for the first unit alone where there is no vector unit); what is
/// between them is compared as bytes.
#if defined(__x86_64__)
/// `findUnits` thirty-two places a step with AVX2, while that many are left: the first place from `p` on where `sub` starts,
/// or null with `*rest` where a shorter step goes on.
__attribute__((target("avx2"))) static const Char* findUnitsWide(const Char* p, const Char* end, StringView sub, const Char** rest) noexcept
{
    const std::size_t last = sub.size() - 1;
    const std::size_t middleBytes = sub.size() > 2 ? (sub.size() - 2) * sizeof(Char) : 0;
    const __m256i f = _mm256_set1_epi16(std::int16_t(sub[0])), l = _mm256_set1_epi16(std::int16_t(sub[last]));
    for (; end - p >= 32; p += 32) {
        const __m256i a0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p));
        const __m256i b0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + last));
        const __m256i a1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + 16));
        const __m256i b1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + 16 + last));
        const __m256i m0 = _mm256_and_si256(_mm256_cmpeq_epi16(a0, f), _mm256_cmpeq_epi16(b0, l));
        const __m256i m1 = _mm256_and_si256(_mm256_cmpeq_epi16(a1, f), _mm256_cmpeq_epi16(b1, l));
        const __m256i any = _mm256_or_si256(m0, m1);
        if (_mm256_testz_si256(any, any))
            continue;
        for (int half = 0; half < 2; ++half) {
            const Char* q = p + half * 16;
            for (std::uint32_t m = std::uint32_t(_mm256_movemask_epi8(half ? m1 : m0)); m;) {
                const unsigned k = unsigned(__builtin_ctz(m)) >> 1;
                if (middleBytes == 0 || std::memcmp(q + k + 1, sub.data() + 1, middleBytes) == 0)
                    return q + k;
                m &= ~(3u << (k << 1));
            }
        }
    }
    *rest = p;
    return nullptr;
}
#endif

}  // namespace

std::size_t bi::findUnits(StringView text, StringView sub, std::size_t start) noexcept
{
    if (sub.empty())
        return start;
    if (sub.size() > text.size() - start)
        return StringView::npos;
    const Char* p = text.data() + start;
    const Char* const end = text.data() + text.size() - sub.size() + 1;
    const Char first = sub[0];
    const std::size_t restBytes = (sub.size() - 1) * sizeof(Char);
#if defined(__aarch64__)
    if (restBytes == 0 && text.size() >= 8) {
        // One unit, most often near: eight places at a time, the last eight again where fewer are left.
        const uint16x8_t f = vdupq_n_u16(first);
        const auto bits = [&](const Char* q) noexcept {
            return vget_lane_u64(vreinterpret_u64_u8(vmovn_u16(vceqq_u16(vld1q_u16(reinterpret_cast<const std::uint16_t*>(q)), f))), 0);
        };
        for (int k = 0; k < 6 && end - p >= 8; ++k, p += 8)
            if (const std::uint64_t m = bits(p))
                return std::size_t(p - text.data()) + (unsigned(__builtin_ctzll(m)) >> 3);
        if (p == end)
            return StringView::npos;
        if (end - p < 8) {
            const std::uint64_t m = bits(end - 8) >> (8 * (8 - (end - p)));
            return m ? std::size_t(p - text.data()) + (unsigned(__builtin_ctzll(m)) >> 3) : StringView::npos;
        }
    }
#endif
#if defined(__x86_64__) || defined(__aarch64__)
    if (end - p >= 8) {
        // Eight places at a time: where the first unit of `sub` is, and its last one at the distance it has in `sub`. Few
        // places pass both; what is between them is compared only there.
        const std::size_t last = sub.size() - 1;
        const std::size_t middle = sub.size() > 2 ? sub.size() - 2 : 0;
#if defined(__x86_64__)
        static const bool avx2 = __builtin_cpu_supports("avx2");
        if (avx2 && end - p >= 64) {
            const Char* rest = p;
            if (const Char* at = findUnitsWide(p, end, sub, &rest))
                return std::size_t(at - text.data());
            p = rest;
        }
        const __m128i f = _mm_set1_epi16(std::int16_t(first)), l = _mm_set1_epi16(std::int16_t(sub[last]));
        constexpr unsigned kShift = 1;  // two bits a unit
        constexpr std::uint64_t kUnit = 3;
        const auto places = [&](const Char* q) noexcept {
            const __m128i a = _mm_loadu_si128(reinterpret_cast<const __m128i*>(q));
            const __m128i b = _mm_loadu_si128(reinterpret_cast<const __m128i*>(q + last));
            return _mm_and_si128(_mm_cmpeq_epi16(a, f), _mm_cmpeq_epi16(b, l));
        };
        const auto bits = [](__m128i v) noexcept { return std::uint64_t(std::uint32_t(_mm_movemask_epi8(v))); };
#else
        const uint16x8_t f = vdupq_n_u16(first), l = vdupq_n_u16(sub[last]);
        constexpr unsigned kShift = 3;  // a byte a unit
        constexpr std::uint64_t kUnit = 0xFF;
        const auto places = [&](const Char* q) noexcept {
            const uint16x8_t a = vld1q_u16(reinterpret_cast<const std::uint16_t*>(q));
            const uint16x8_t b = vld1q_u16(reinterpret_cast<const std::uint16_t*>(q + last));
            return vandq_u16(vceqq_u16(a, f), vceqq_u16(b, l));
        };
        const auto bits = [](uint16x8_t v) noexcept { return vget_lane_u64(vreinterpret_u64_u8(vmovn_u16(v)), 0); };
#endif
        while (end - p >= 8) {
#if defined(__aarch64__)
            // Thirty-two places a step, then sixteen, while none passes.
            for (; end - p >= 32; p += 32)
                if (vmaxvq_u16(vorrq_u16(vorrq_u16(places(p), places(p + 8)), vorrq_u16(places(p + 16), places(p + 24)))))
                    break;
#endif
            // Sixteen places a step while none passes: one branch for two vectors.
            for (; end - p >= 16; p += 16) {
#if defined(__x86_64__)
                if (_mm_movemask_epi8(_mm_or_si128(places(p), places(p + 8))))
                    break;
#else
                if (vmaxvq_u16(vorrq_u16(places(p), places(p + 8))))
                    break;
#endif
            }
            for (int step = 0; step < 2 && end - p >= 8; ++step, p += 8) {
                for (std::uint64_t m = bits(places(p)); m;) {
                    const unsigned k = unsigned(__builtin_ctzll(m)) >> kShift;
                    if (middle == 0 || sameChars(p + k + 1, sub.data() + 1, middle))
                        return std::size_t(p + k - text.data());
                    m &= ~(kUnit << (k << kShift));
                }
            }
        }
        if (p >= end)
            return StringView::npos;
        if (end - text.data() >= std::ptrdiff_t(start + 8)) {
            // The last eight places: those before `p` have been looked at and hold none.
            p = end - 8;
            for (std::uint64_t m = bits(places(p)); m;) {
                const unsigned k = unsigned(__builtin_ctzll(m)) >> kShift;
                if (middle == 0 || sameChars(p + k + 1, sub.data() + 1, middle))
                    return std::size_t(p + k - text.data());
                m &= ~(kUnit << (k << kShift));
            }
            return StringView::npos;
        }
    }
#endif
    constexpr std::uint64_t kOnes = 0x0001000100010001ull, kHighs = 0x8000800080008000ull;
    const std::uint64_t pattern = first * kOnes;
    for (;;) {
        for (; end - p >= 4; p += 4) {
            std::uint64_t w;
            std::memcpy(&w, p, sizeof w);
            w ^= pattern;
            if ((w - kOnes) & ~w & kHighs)
                break;
        }
        const Char* const stop = end - p >= 4 ? p + 4 : end;
        for (; p < stop; ++p)
            if (*p == first && (restBytes == 0 || std::memcmp(p + 1, sub.data() + 1, restBytes) == 0))
                return std::size_t(p - text.data());
        if (p >= end)
            return StringView::npos;
    }
}

namespace {

/// `findUnits` from the end: the last place at or before `start` where `sub` is in `text`.
std::size_t rfindUnits(StringView text, StringView sub, std::size_t start) noexcept
{
    if (sub.size() > text.size())
        return StringView::npos;
    start = std::min(start, text.size() - sub.size());
    if (sub.empty())
        return start;
    const Char* const t = text.data();
    const std::size_t last = sub.size() - 1, middle = last > 1 ? last - 1 : 0;
    std::size_t end = start + 1;  // the places from here on hold none
#if defined(__x86_64__) || defined(__aarch64__)
#if defined(__x86_64__)
    const __m128i f = _mm_set1_epi16(std::int16_t(sub[0])), l = _mm_set1_epi16(std::int16_t(sub[last]));
    constexpr unsigned kShift = 1;  // two bits a unit
    constexpr std::uint64_t kUnit = 3;
    const auto places = [&](const Char* q) noexcept {
        const __m128i a = _mm_loadu_si128(reinterpret_cast<const __m128i*>(q));
        const __m128i b = _mm_loadu_si128(reinterpret_cast<const __m128i*>(q + last));
        return std::uint64_t(std::uint32_t(_mm_movemask_epi8(_mm_and_si128(_mm_cmpeq_epi16(a, f), _mm_cmpeq_epi16(b, l)))));
    };
#else
    const uint16x8_t f = vdupq_n_u16(sub[0]), l = vdupq_n_u16(sub[last]);
    constexpr unsigned kShift = 3;  // a byte a unit
    constexpr std::uint64_t kUnit = 0xFF;
    const auto places = [&](const Char* q) noexcept {
        const uint16x8_t a = vld1q_u16(reinterpret_cast<const std::uint16_t*>(q));
        const uint16x8_t b = vld1q_u16(reinterpret_cast<const std::uint16_t*>(q + last));
        return vget_lane_u64(vreinterpret_u64_u8(vmovn_u16(vandq_u16(vceqq_u16(a, f), vceqq_u16(b, l)))), 0);
    };
#endif
    // Eight places at a time; the first eight of the text once more when fewer are left.
    while (end != 0 && start >= 7) {
        const std::size_t base = end >= 8 ? end - 8 : 0;
        for (std::uint64_t m = places(t + base); m;) {
            const unsigned k = (63 - unsigned(__builtin_clzll(m))) >> kShift;
            if (middle == 0 || sameChars(t + base + k + 1, sub.data() + 1, middle))
                return base + k;
            m &= ~(kUnit << (k << kShift));
        }
        end = base;
    }
#endif
    while (end-- > 0)
        if (t[end] == sub[0] && sameChars(t + end, sub.data(), sub.size()))
            return end;
    return StringView::npos;
}

static bool sameUnits(StringView a, StringView b) noexcept
{
    return a.size() == b.size() && sameChars(a.data(), b.data(), a.size());
}

/// `indexOf` and its family (`how`: their data) of a string in a string, from `from` or (with `at` false) from where each
/// starts by itself.
static inline JSValue searchString(JSValue self, JSValue needle, bool at, std::int32_t from, int how)
{
    const StringView text = asString(self)->text(), sub = asString(needle)->text();
    const std::int64_t n = std::int64_t(text.size());
    const std::int64_t p = at ? from : how == 1 || how == 4 ? n : 0;
    const std::size_t start = std::size_t(std::min(std::max<std::int64_t>(p, 0), n));
    switch (how) {
        case 0: {
            const std::size_t found = findUnits(text, sub, start);
            return JSValue::int32(found == StringView::npos ? -1 : std::int32_t(found));
        }
        case 1: {
            const std::size_t found = rfindUnits(text, sub, start);
            return JSValue::int32(found == StringView::npos ? -1 : std::int32_t(found));
        }
        case 2: return JSValue::boolean(findUnits(text, sub, start) != StringView::npos);
        case 3: return JSValue::boolean(start + sub.size() <= text.size() && sameUnits(text.substr(start, sub.size()), sub));
        default: return JSValue::boolean(sub.size() <= start && sameUnits(text.substr(start - sub.size(), sub.size()), sub));
    }
}

}  // namespace

SCRIPT_JIT_ABI std::uint64_t findUnitFrom(std::uint64_t self, std::uint64_t unit, std::uint64_t from) noexcept
{
    const StringView text = asString(JSValue::raw(self))->text();
    const JSValue at = JSValue::raw(from);
    if (!at.isInt32() && !at.isUndefined())
        return 0;
    const std::size_t start = at.isInt32() ? std::min<std::size_t>(std::size_t(std::max(at.asInt32(), 0)), text.size()) : 0;
    const Char sought = Char(unit);
#if defined(__aarch64__)
    // (Most often it is near.)
    if (text.size() - start >= 8)
        if (const std::uint64_t m = vget_lane_u64(vreinterpret_u64_u8(vmovn_u16(vceqq_u16(vld1q_u16(reinterpret_cast<const std::uint16_t*>(text.data() + start)), vdupq_n_u16(sought)))), 0))
            return JSValue::int32(std::int32_t(start + (unsigned(__builtin_ctzll(m)) >> 3))).bits;
#endif
    const std::size_t found = bi::findUnits(text, StringView(&sought, 1), start);
    return JSValue::int32(found == StringView::npos ? -1 : std::int32_t(found)).bits;
}

namespace {

NATIVE(stringIndexOf)
{
    UNUSED();
    // A string looked for in a string, at an integer or no position: no conversion, no RegExp check (a string is never
    // one), no counts taken; `startsWith` and `endsWith` compare at their one place.
    if (isString(self) && argc >= 1 && isString(args[0]) && (argc < 2 || args[1].isUndefined() || args[1].isInt32())) {
        const bool at = argc >= 2 && args[1].isInt32();
        return searchString(self, args[0], at, at ? args[1].asInt32() : 0, int(reinterpret_cast<std::intptr_t>(data)));
    }
    Handle s;
    if (!thisString(vm, self, &s))
        return JSValue::exception();
    const int mode = int(reinterpret_cast<std::intptr_t>(data));  // 0 indexOf, 1 lastIndexOf, 2 includes, 3 startsWith, 4 endsWith
    if (mode >= 2) {
        bool ok = true;
        if (isRegExpValue(vm, arg(args, argc, 0), &ok))
            return typeError(vm, std::string("First argument to String.prototype.") + (mode == 2 ? "includes" : mode == 3 ? "startsWith" : "endsWith") +
                                     " must not be a regular expression");
        if (!ok)
            return JSValue::exception();
    }
    JSValue needle = toStringValue(vm, arg(args, argc, 0));
    if (needle.isException())
        return needle;
    Handle n = Handle::adopt(needle);
    StringView text = asString(s.get())->text(), sub = asString(needle)->text();
    // ToIntegerOrInfinity of the position; `lastIndexOf` takes NaN as the end of the string, and `endsWith` an absent one.
    double from = mode == 1 ? std::numeric_limits<double>::quiet_NaN() : 0;
    const JSValue positionArg = arg(args, argc, 1);
    if (!positionArg.isUndefined() && !toNumber(vm, positionArg, &from))
        return JSValue::exception();
    if (mode == 1)
        from = from != from ? std::numeric_limits<double>::infinity() : std::trunc(from);
    else
        from = from != from ? 0 : std::trunc(from);
    if (mode == 4 && positionArg.isUndefined())
        from = double(text.size());
    const std::size_t start = std::size_t(std::min(std::max(from, 0.0), double(text.size())));
    switch (mode) {
        case 0: {
            const std::size_t at = findUnits(text, sub, start);
            return JSValue::int32(at == StringView::npos ? -1 : std::int32_t(at));
        }
        case 1: {
            const std::size_t at = rfindUnits(text, sub, start);
            return JSValue::int32(at == StringView::npos ? -1 : std::int32_t(at));
        }
        case 2: return JSValue::boolean(findUnits(text, sub, start) != StringView::npos);
        case 3: return JSValue::boolean(start + sub.size() <= text.size() && sameUnits(text.substr(start, sub.size()), sub));
        default: return JSValue::boolean(sub.size() <= start && sameUnits(text.substr(start - sub.size(), sub.size()), sub));
    }
}

/// `stringSlice` past its integer fast path: conversions, a `this` to make a string of. Apart, so that the fast path
/// pays no frame for the handle and the conversions.
[[gnu::noinline]] JSValue stringSliceSlow(VM& vm, JSValue self, const JSValue* args, unsigned argc, void* data)
{
    Handle s;
    if (!thisString(vm, self, &s))
        return JSValue::exception();
    const int mode = int(reinterpret_cast<std::intptr_t>(data));  // 0 slice, 1 substring, 2 substr
    std::int64_t from, to;
    const std::int64_t n = std::int64_t(asString(s.get())->length);
    if (mode == 1) {
        double a = 0, b = double(n);
        if (!toNumber(vm, arg(args, argc, 0), &a))
            return JSValue::exception();
        if (argc > 1 && !args[1].isUndefined() && !toNumber(vm, args[1], &b))
            return JSValue::exception();
        a = std::min(std::max(a != a ? 0 : std::trunc(a), 0.0), double(n));
        b = std::min(std::max(b != b ? 0 : std::trunc(b), 0.0), double(n));
        from = std::int64_t(std::min(a, b));
        to = std::int64_t(std::max(a, b));
    } else if (mode == 2) {
        double len = double(n);
        if (!relativeIndex(vm, arg(args, argc, 0), n, 0, &from))
            return JSValue::exception();
        if (argc > 1 && !args[1].isUndefined() && !toNumber(vm, args[1], &len))
            return JSValue::exception();
        to = from + std::int64_t(std::min(std::max(len != len ? 0 : std::trunc(len), 0.0), double(n - from)));
    } else {
        if (!relativeIndex(vm, arg(args, argc, 0), n, 0, &from) || !relativeIndex(vm, arg(args, argc, 1), n, n, &to))
            return JSValue::exception();
    }
    if (to < from)
        to = from;
    return makeSubstring(vm, s.get(), std::size_t(from), std::size_t(to - from));
}

NATIVE(stringSlice)
{
    UNUSED();
    const int how = int(reinterpret_cast<std::intptr_t>(data));  // 0 slice, 1 substring, 2 substr
    // A string and integer arguments (`s.slice(4, 9)`): the indexes as they are, no conversion and no count taken.
    if (isString(self) && argc >= 1 && args[0].isInt32() && (argc < 2 || args[1].isInt32() || args[1].isUndefined())) {
        // (By value, not through std::min and std::max: their references made the compiler keep these in memory.)
        const std::int64_t n = asString(self)->length;
        const std::int64_t x = args[0].asInt32();
        const bool hasY = argc >= 2 && args[1].isInt32();
        const std::int64_t y = hasY ? std::int64_t(args[1].asInt32()) : n;
        auto clamp = [n](std::int64_t v) noexcept { return v < 0 ? std::int64_t(0) : v > n ? n : v; };
        auto relative = [n](std::int64_t v) noexcept { return v < 0 ? (n + v < 0 ? std::int64_t(0) : n + v) : v > n ? n : v; };
        std::int64_t from, to;
        if (how == 0) {
            from = relative(x);
            to = relative(y);
        } else if (how == 1) {
            const std::int64_t a = clamp(x), b = clamp(y);
            from = a < b ? a : b;
            to = a < b ? b : a;
        } else {
            from = relative(x);
            const std::int64_t len = y < 0 ? 0 : y;
            to = from + (len < n - from ? len : n - from);
        }
        if (to < from)
            to = from;
        return makeSubstring(vm, self, std::size_t(from), std::size_t(to - from));
    }
    return stringSliceSlow(vm, self, args, argc, data);
}

/// Whether the capital sigma at `at` is a final one (SpecialCasing.txt, Final_Sigma): a cased letter before it, and none
/// after it, past any case-ignorable ones either way. Without the property tables: a letter or digit either side.
bool finalSigma(StringView text, std::size_t at)
{
    using ecmascript::unicode::Ranges;
    static const std::pair<Ranges, Ranges> tables = [] {
        std::pair<Ranges, Ranges> t;
        if (!ecmascript::unicode::lookupProperty("Cased", "", t.first) || !ecmascript::unicode::lookupProperty("Case_Ignorable", "", t.second))
            t.first.clear();
        return t;
    }();
    if (tables.first.empty()) {
        const bool afterLetter = at > 0 && ecmascript::unicode::isIdContinue(text[at - 1]);
        const bool beforeLetter = at + 1 < text.size() && ecmascript::unicode::isIdContinue(text[at + 1]);
        return afterLetter && !beforeLetter;
    }
    auto in = [](const Ranges& r, char32_t c) {
        auto it = std::upper_bound(r.begin(), r.end(), c, [](char32_t v, const std::pair<char32_t, char32_t>& e) { return v < e.first; });
        return it != r.begin() && c <= (it - 1)->second;
    };
    // Before: skip case-ignorable code points; the first other one must be cased.
    bool before = false;
    for (std::size_t k = at; k > 0;) {
        char32_t c = text[--k];
        if (base::isLowSurrogate(c) && k > 0 && base::isHighSurrogate(text[k - 1]))
            c = base::joinSurrogates(text[--k], c);
        if (in(tables.second, c))
            continue;
        before = in(tables.first, c);
        break;
    }
    if (!before)
        return false;
    for (std::size_t k = at + 1; k < text.size(); ++k) {
        char32_t c = text[k];
        if (base::isHighSurrogate(c) && k + 1 < text.size() && base::isLowSurrogate(text[k + 1]))
            c = base::joinSurrogates(c, text[++k]);
        if (in(tables.second, c))
            continue;
        return !in(tables.first, c);
    }
    return true;
}

/// The first unit of `p[i, n)` that is not ASCII, or (`letters`) that is one of the 26 letters from `lo` on: `n` when none.
/// Eight units at a time where the machine has vectors (`stringCase` over a long text).
std::size_t firstCaseStop(const Char* p, std::size_t i, std::size_t n, Char lo, bool letters) noexcept
{
#if defined(__x86_64__)
    const __m128i top = _mm_set1_epi16(0x7F), first = _mm_set1_epi16(std::int16_t(lo)), span = _mm_set1_epi16(25);
    const __m128i none = _mm_setzero_si128(), keep = letters ? _mm_set1_epi16(-1) : none;
    for (; i + 8 <= n; i += 8) {
        const __m128i c = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + i));
        const __m128i high = _mm_cmpeq_epi16(_mm_subs_epu16(c, top), none);                                  // ASCII
        const __m128i letter = _mm_and_si128(_mm_cmpeq_epi16(_mm_subs_epu16(_mm_sub_epi16(c, first), span), none), keep);
        const unsigned bad = unsigned(_mm_movemask_epi8(_mm_andnot_si128(letter, high))) ^ 0xFFFFu;
        if (bad)
            return i + std::size_t(__builtin_ctz(bad)) / 2;
    }
#elif defined(__aarch64__)
    const uint16x8_t top = vdupq_n_u16(0x7F), first = vdupq_n_u16(lo), span = vdupq_n_u16(25);
    for (; i + 8 <= n; i += 8) {
        const uint16x8_t c = vld1q_u16(reinterpret_cast<const std::uint16_t*>(p + i));
        uint16x8_t bad = vcgtq_u16(c, top);
        if (letters)
            bad = vorrq_u16(bad, vcleq_u16(vsubq_u16(c, first), span));
        if (vmaxvq_u16(bad))
            break;  // (the scalar loop below finds which)
    }
#endif
    for (; i < n; ++i) {
        const Char c = p[i];
        if (c >= 0x80 || (letters && Char(c - lo) <= 25))
            return i;
    }
    return n;
}

/// `to[k] = from[k]` with the 26 ASCII letters from `lo` moved by `delta` (+32 to lower case, -32 to upper case).
void foldAscii(const Char* from, Char* to, std::size_t n, Char lo, int delta) noexcept
{
    std::size_t i = 0;
#if defined(__x86_64__)
    const __m128i first = _mm_set1_epi16(std::int16_t(lo)), span = _mm_set1_epi16(25), none = _mm_setzero_si128();
    const __m128i move = _mm_set1_epi16(std::int16_t(delta));
    for (; i + 8 <= n; i += 8) {
        const __m128i c = _mm_loadu_si128(reinterpret_cast<const __m128i*>(from + i));
        const __m128i letter = _mm_cmpeq_epi16(_mm_subs_epu16(_mm_sub_epi16(c, first), span), none);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(to + i), _mm_add_epi16(c, _mm_and_si128(letter, move)));
    }
#elif defined(__aarch64__)
    const uint16x8_t first = vdupq_n_u16(lo), span = vdupq_n_u16(25), move = vdupq_n_u16(std::uint16_t(delta));
    for (; i + 8 <= n; i += 8) {
        const uint16x8_t c = vld1q_u16(reinterpret_cast<const std::uint16_t*>(from + i));
        const uint16x8_t letter = vcleq_u16(vsubq_u16(c, first), span);
        vst1q_u16(reinterpret_cast<std::uint16_t*>(to + i), vaddq_u16(c, vandq_u16(letter, move)));
    }
#endif
    for (; i < n; ++i)
        to[i] = Char(from[i] + (Char(from[i] - lo) <= 25 ? delta : 0));
}

NATIVE(stringCase)
{
    UNUSED();
    Handle s;
    if (!thisString(vm, self, &s))
        return JSValue::exception();
    const StringView text = asString(s.get())->text();
    const bool upper = data != nullptr;
    // ASCII that is already in the case asked for (a host name, a header name): the string itself.
    const Char lo = upper ? u'a' : u'A';
    const int delta = upper ? -32 : 32;
    const std::size_t same = firstCaseStop(text.data(), 0, text.size(), lo, true);
    if (same == text.size())
        return s.take();
    // All ASCII from here: one pass straight into the result.
    const std::size_t ascii = firstCaseStop(text.data(), same, text.size(), lo, false);
    if (ascii == text.size()) {
        if (text.size() <= ContextImpl::kInternedLength) {
            Char small[ContextImpl::kInternedLength];
            foldAscii(text.data(), small, text.size(), lo, delta);
            return makeString(vm, StringView(small, text.size()));
        }
        StringCell* cell = vm.ctx.newStringUnset(text.size());
        Char* to = cell->mutableChars();
        std::memcpy(to, text.data(), same * sizeof(Char));  // (the part already in the case asked for)
        foldAscii(text.data() + same, to + same, text.size() - same, lo, delta);
        return fromValue(vm, detail::Access::adopt(Type::String, asCell(cell)));
    }
    String out;
    out.reserve(text.size());
    out.append(text.data(), same);
    for (std::size_t i = same; i < text.size(); ++i) {
        char32_t c = text[i];
        if (c < 0x80) {
            // ASCII is the common case.
            if (upper && c >= u'a' && c <= u'z')
                c -= 32;
            else if (!upper && c >= u'A' && c <= u'Z')
                c += 32;
            out.push_back(char16_t(c));
            continue;
        }
        if (out.size() > ContextImpl::kMaxStringLength)
            return vm.throwError(ErrorCode::RangeError, "Invalid string length");
        if (base::isHighSurrogate(c) && i + 1 < text.size() && base::isLowSurrogate(text[i + 1]))
            c = base::joinSurrogates(c, text[++i]);
        char32_t mapped[3];
        int n = 1;
        if (upper) {
            n = ecmascript::unicode::fullUpper(c, mapped);
        } else if (c == 0x130) {
            mapped[0] = u'i';
            mapped[1] = 0x307;
            n = 2;
        } else if (c == 0x3a3) {
            mapped[0] = finalSigma(text, i) ? 0x3c2 : 0x3c3;
        } else {
            mapped[0] = ecmascript::unicode::simpleLower(c);
        }
        for (int k = 0; k < n; ++k)
            base::appendCodePointUtf16(out, mapped[k]);
    }
    if (StringView(out) == text)
        return s.take();  // nothing changed case: the string itself
    return makeBuilt(vm, out);
}

/// The part of `text` `trim` (mode 0), `trimStart` (1) or `trimEnd` (2) keeps, as [*a, *b).
inline void trimBounds(StringView text, int mode, std::size_t* a, std::size_t* b) noexcept
{
    auto space = [](char16_t c) {
        // (Most characters are printable ASCII: two compares say so. At or below a space, one bit of a mask: the space and
        // tab to carriage return.)
        if (c <= u' ')
            return ((std::uint64_t(1) << 32 | std::uint64_t(0x1F) << 9) >> c & 1) != 0;
        if (BASE_LIKELY(c < 0xA0))
            return false;
        return c == 0xA0 || c == 0xFEFF || c == 0x1680 || (c >= 0x2000 && c <= 0x200A) || c == 0x2028 || c == 0x2029 ||
               c == 0x202F || c == 0x205F || c == 0x3000;
    };
    std::size_t x = 0, y = text.size();
    if (mode != 2)
        while (x < y && space(text[x]))
            ++x;
    if (mode != 1)
        while (y > x && space(text[y - 1]))
            --y;
    *a = x;
    *b = y;
}

/// `stringTrim` of a `this` that is no string: converted first. Apart, so that the string's way pays no frame for the
/// handle.
[[gnu::noinline]] JSValue stringTrimSlow(VM& vm, JSValue self, int how)
{
    Handle s;
    if (!thisString(vm, self, &s))
        return JSValue::exception();
    const StringView text = asString(s.get())->text();
    std::size_t from, to;
    trimBounds(text, how, &from, &to);
    if (from == 0 && to == text.size())
        return s.take();  // nothing to trim: the string itself
    return makeSubstring(vm, s.get(), from, to - from);
}

NATIVE(stringTrim)
{
    UNUSED();
    const int how = int(reinterpret_cast<std::intptr_t>(data));  // 0 both, 1 start, 2 end
    if (BASE_LIKELY(isString(self))) {
        // A string: no handle (the caller's frame holds `self` through the call) and no conversion.
        const StringView whole = asString(self)->text();
        std::size_t from, to;
        trimBounds(whole, how, &from, &to);
        if (from == 0 && to == whole.size()) {
            retain(self);
            return self;  // nothing to trim: the string itself
        }
        return makeSubstring(vm, self, from, to - from);
    }
    return stringTrimSlow(vm, self, how);
}

NATIVE(stringSplit)
{
    UNUSED();
    // (`VM::splitHits`)
    VM::SplitHit* hit = nullptr;
    if (argc && isString(self) && isString(args[0]) && (argc < 2 || args[1].isUndefined()))
        if ((hit = vm.splitHit(self, args[0])) && hit->pieces)
            return toJSValue(arrayOfCells(vm, hit->pieces->store, hit->pieces->length));
    if (self.isNullish())
        return typeError(vm, "String.prototype.split called on null or undefined");
    {
        const JSValue extra[1] = {arg(args, argc, 1)};
        bool handled;
        JSValue r = callSymbolMethod(vm, arg(args, argc, 0), vm.atoms.symSplit, self, extra, 1, &handled);
        if (handled)
            return r;
    }
    Handle s;
    if (!thisString(vm, self, &s))
        return JSValue::exception();
    StringView text = asString(s.get())->text();
    JSArray* out = vm.newArray(vm.protos.array);
    Handle keep = Handle::adopt(toJSValue(out));
    JSValue sepArg = arg(args, argc, 0);
    // The limit is converted before the separator, and a limit of 0 gives no piece at all, even of an undefined separator.
    double limit = 4294967295.0;
    if (argc > 1 && !args[1].isUndefined()) {
        if (!toNumber(vm, args[1], &limit))
            return JSValue::exception();
        limit = double(toUint32(limit));
    }
    Handle sepKeep;
    if (!sepArg.isUndefined()) {
        JSValue sepValue = toStringValue(vm, sepArg);
        if (sepValue.isException())
            return sepValue;
        sepKeep = Handle::adopt(sepValue);
    }
    if (limit == 0)
        return keep.take();
    if (sepArg.isUndefined()) {
        out->append(vm, s.take());  // the string itself, the one element
        return keep.take();
    }
    StringView sep = asString(sepKeep.get())->text();
    const auto kept = [&] {
        if (hit && out->length <= VM::kSplitPieces)
            hit->pieces = arrayOfCells(vm, out->store, out->length);
        return keep.take();
    };
    // Each piece a substring of the string (a slice of it when long: `makeSubstring`), not a copy of a copy.
    auto push = [&](std::size_t at, std::size_t count) {
        if (double(out->length) < limit)
            out->append(vm, makeSubstring(vm, s.get(), at, count));
    };
    if (sep.empty()) {
        const auto count = std::uint32_t(std::min(limit, double(text.size())));
        out = vm.newArray(vm.protos.array, 0, count);
        keep = Handle::adopt(toJSValue(out));
        for (std::uint32_t i = 0; i < count; ++i) {
            const Char c = text[i];
            const JSValue one = c < 256 ? vm.smallStrings[c] : JSValue::undefined();
            out->store[i] = one.isUndefined() ? makeSubstring(vm, s.get(), i, 1) : one;
            retain(one);
            out->length = i + 1;
        }
        out->repack(0);
        return kept();
    }
    std::size_t from = 0;
    for (;;) {
        const std::size_t at = findUnits(text, sep, from);
        if (at == StringView::npos) {
            if (from == 0) {
                if (double(out->length) < limit)
                    out->append(vm, s.take());  // no separator in it: the string itself
                break;
            }
            push(from, text.size() - from);
            break;
        }
        push(from, at - from);
        from = at + sep.size();
    }
    return kept();
}

NATIVE(stringRepeat)
{
    UNUSED();
    // (An indent of no level or of one.)
    if (isString(self) && argc && args[0].isInt32() && std::uint32_t(args[0].asInt32()) < 2) {
        if (!args[0].asInt32())
            return makeString(vm, StringView());
        retain(self);
        return self;
    }
    Handle s;
    if (!thisString(vm, self, &s))
        return JSValue::exception();
    double n;
    if (!toNumber(vm, arg(args, argc, 0), &n))
        return JSValue::exception();
    n = n != n ? 0 : std::trunc(n);
    if (n < 0 || std::isinf(n))
        return vm.throwError(ErrorCode::RangeError, "Invalid count value");
    StringView text = asString(s.get())->text();
    if (n == 0 || text.empty())
        return makeString(vm, StringView());
    if (n * double(text.size()) > 1 << 28)
        return vm.throwError(ErrorCode::RangeError, "Invalid string length");
    const std::size_t total = text.size() * std::size_t(n);
    if (total <= ContextImpl::kInternedLength) {
        Char small[ContextImpl::kInternedLength];
        for (std::size_t at = 0; at < total; at += text.size())
            std::memcpy(small + at, text.data(), text.size() * sizeof(Char));
        return makeString(vm, StringView(small, total));
    }
    // Written once into the string's own cell: the text, then what is written so far again until the cell is full.
    StringCell* cell = vm.ctx.newStringUnset(total);
    Char* out = cell->mutableChars();
    std::memcpy(out, text.data(), text.size() * sizeof(Char));
    for (std::size_t have = text.size(); have < total;) {
        const std::size_t take = std::min(have, total - have);
        std::memcpy(out + have, out, take * sizeof(Char));
        have += take;
    }
    return fromValue(vm, detail::Access::adopt(Type::String, asCell(cell)));
}

NATIVE(stringPad)
{
    UNUSED();
    Handle s;
    if (!thisString(vm, self, &s))
        return JSValue::exception();
    double len;
    if (!toNumber(vm, arg(args, argc, 0), &len))
        return JSValue::exception();
    String fill = u" ";
    if (argc > 1 && !args[1].isUndefined()) {
        JSValue f = toStringValue(vm, args[1]);
        if (f.isException())
            return f;
        fill = String(asString(f)->text());
        release(f);
    }
    StringView text = asString(s.get())->text();
    len = len != len ? 0 : std::trunc(len);
    if (len <= double(text.size()) || fill.empty()) {
        retain(s.get());
        return s.get();
    }
    if (len > double(1 << 28))
        return vm.throwError(ErrorCode::RangeError, "Invalid string length");
    const std::size_t target = std::size_t(len);
    const std::size_t padding = target - text.size();
    const bool atStart = data != nullptr;
    // Written once at its final length: the fill repeated (cut to fit) on one side, the text on the other.
    auto write = [&](Char* to) {
        Char* p = atStart ? to : to + text.size();
        for (std::size_t k = 0; k < padding; ++k)
            p[k] = fill[k % fill.size()];
        std::memcpy(atStart ? to + padding : to, text.data(), text.size() * sizeof(Char));
    };
    if (target <= ContextImpl::kInternedLength) {
        Char small[ContextImpl::kInternedLength];
        write(small);
        return makeString(vm, StringView(small, target));
    }
    StringCell* cell = vm.ctx.newStringUnset(target);
    write(cell->mutableChars());
    return fromValue(vm, detail::Access::adopt(Type::String, asCell(cell)));
}

JSValue stringReplaceText(VM& vm, const Handle& s, JSValue pat, JSValue replacement, bool all);

NATIVE(stringReplace)
{
    UNUSED();
    if (self.isNullish())
        return typeError(vm, "String.prototype.replace called on null or undefined");
    const JSValue pat = arg(args, argc, 0);
    const bool all = data != nullptr;
    if (all && isObject(pat)) {
        // `replaceAll` takes only a global RegExp.
        bool ok = true;
        if (isRegExpValue(vm, pat, &ok)) {
            Handle flags = Handle::adopt(getProperty(vm, pat, vm.atoms.flags));
            if (flags.get().isException())
                return flags.get();
            if (flags.get().isNullish())
                return typeError(vm, "String.prototype.replaceAll called with a RegExp whose flags are missing");
            Handle text = Handle::adopt(toStringValue(vm, flags.get()));
            if (text.get().isException())
                return text.get();
            if (asString(text.get())->text().find(u'g') == StringView::npos)
                return typeError(vm, "replaceAll must be called with a global RegExp");
        } else if (!ok) {
            return JSValue::exception();
        }
    }
    const JSValue extra[1] = {arg(args, argc, 1)};
    bool handled;
    JSValue r = callSymbolMethod(vm, pat, vm.atoms.symReplace, self, extra, 1, &handled);
    if (handled)
        return r;
    Handle s;
    if (!thisString(vm, self, &s))
        return JSValue::exception();
    Handle text = Handle::adopt(toStringValue(vm, pat));
    if (text.get().isException())
        return JSValue::exception();
    return stringReplaceText(vm, s, text.get(), arg(args, argc, 1), all);
}

JSValue stringReplaceText(VM& vm, const Handle& s, JSValue pat, JSValue replacement, bool all)
{
    // A replacement that is not a function becomes a string once, before the search, as the language orders it.
    Handle replKeep;
    if (!isFunction(replacement) && !isString(replacement)) {
        replKeep = Handle::adopt(toStringValue(vm, replacement));
        if (replKeep.get().isException())
            return JSValue::exception();
        replacement = replKeep.get();
    }
    StringView text = asString(s.get())->text(), sub = asString(pat)->text();
    std::size_t at = findUnits(text, sub, 0);
    if (at == StringView::npos) {
        retain(s.get());
        return s.get();  // no match (and nothing to convert that could be seen): the string itself
    }
    String out;
    std::size_t from = 0;
    const VM::RepeatedCall call = vm.prepareCall(replacement, JSValue::undefined());
    // (A text with no `$` in it, the usual one: put in as it is.)
    const StringView whole = isString(replacement) ? asString(replacement)->text() : StringView();
    const bool plain = isString(replacement) && whole.find(u'$') == StringView::npos;
    if (plain && all && (text.size() + 1) * whole.size() > ContextImpl::kMaxStringLength) {
        // It may be too long: the matches are counted first, before any of it is written.
        std::size_t total = text.size();
        const std::size_t step = std::max<std::size_t>(sub.size(), 1);
        for (std::size_t p = at; p != StringView::npos; p = p + step <= text.size() ? findUnits(text, sub, p + step) : StringView::npos)
            total = total - sub.size() + whole.size();
        if (total > ContextImpl::kMaxStringLength)
            return vm.throwError(ErrorCode::RangeError, "Invalid string length");
    }
    out.reserve(text.size());
    for (; at != StringView::npos; at = findUnits(text, sub, from)) {
        if (out.size() > ContextImpl::kMaxStringLength)
            return vm.throwError(ErrorCode::RangeError, "Invalid string length");
        out += text.substr(from, at - from);
        if (plain) {
            out += whole;
        } else if (isFunction(replacement)) {
            JSValue callArgs[3] = {pat, JSValue::int32(std::int32_t(at)), s.get()};
            JSValue r = vm.callRepeated(call, callArgs, 3);
            if (r.isException())
                return r;
            JSValue rs = toStringValue(vm, r);
            release(r);
            if (rs.isException())
                return rs;
            out += asString(rs)->text();
            release(rs);
        } else {
            JSValue rs = toStringValue(vm, replacement);
            if (rs.isException())
                return rs;
            const StringView templ = asString(rs)->text();
            for (std::size_t i = 0; i < templ.size(); ++i) {
                if (templ[i] != u'$' || i + 1 >= templ.size()) {
                    out.push_back(templ[i]);
                    continue;
                }
                if (out.size() > ContextImpl::kMaxStringLength) {
                    release(rs);
                    return vm.throwError(ErrorCode::RangeError, "Invalid string length");
                }
                const char16_t n = templ[i + 1];
                if (n == u'$') {
                    out.push_back(u'$');
                } else if (n == u'&') {
                    out += sub;
                } else if (n == u'`') {
                    out += text.substr(0, at);
                } else if (n == u'\'') {
                    out += text.substr(at + sub.size());
                } else {
                    out.push_back(u'$');
                    continue;
                }
                ++i;
            }
            release(rs);
        }
        from = at + sub.size();
        if (sub.empty()) {
            if (from < text.size())
                out += text[from];
            ++from;
        }
        if (!all || from > text.size())
            break;
    }
    if (from <= text.size())
        out += text.substr(from);
    return makeBuilt(vm, out);
}

NATIVE(stringConcat)
{
    UNUSED();
    Handle s;
    if (!thisString(vm, self, &s))
        return JSValue::exception();
    // Joined as `+` joins (a rope past a few units): no copy of the receiver.
    Handle acc = std::move(s);
    for (std::uint32_t i = 0; i < argc; ++i) {
        JSValue t = toStringValue(vm, args[i]);
        if (t.isException())
            return t;
        Handle piece = Handle::adopt(t);
        JSValue joined = concatStrings(vm, acc.get(), piece.get());
        if (joined.isException())
            return joined;
        acc = Handle::adopt(joined);
    }
    return acc.take();
}

NATIVE(stringLocaleCompare)
{
    UNUSED();
    Handle s;
    if (!thisString(vm, self, &s))
        return JSValue::exception();
    JSValue t = toStringValue(vm, arg(args, argc, 0));
    if (t.isException())
        return t;
    const Handle that = Handle::adopt(t);
    int order;
    if (arg(args, argc, 1).isUndefined() && arg(args, argc, 2).isUndefined() && localeOrder(s.get(), t, &order))
        return JSValue::int32(order);
    const JSValue forIntl[] = {s.get(), t, arg(args, argc, 1), arg(args, argc, 2)};
    if (JSValue out; intlCall(vm, "localeCompare", forIntl, 4, &out))
        return out;
    return JSValue::int32(compareStrings(s.get(), t));
}

NATIVE(stringToString)
{
    UNUSED();
    self = unwrapped(self, ObjClass::String);
    if (!isString(self))
        return typeError(vm, "String.prototype.toString requires that 'this' be a String");
    retain(self);
    return self;
}

// ------------------------------------------------------------ Number, Boolean ---

/// A primitive made by a constructor called with `new` becomes the wrapper object `new` made.
JSValue wrapped(VM& vm, JSValue self, ObjClass cls, JSValue primitive)
{
    if (vm.newTarget.isUndefined() || !isObject(self))
        return primitive;
    wrapPrimitive(vm, asObject(self), cls, primitive);
    release(primitive);
    retain(self);
    return self;
}

NATIVE(numberCtor)
{
    UNUSED();
    if (!argc)
        return wrapped(vm, self, ObjClass::Number, JSValue::int32(0));
    JSValue prim = toPrimitive(vm, args[0], false);
    if (prim.isException())
        return prim;
    if (isBigInt(prim)) {
        const double big = bigintToDouble(prim);
        release(prim);
        return wrapped(vm, self, ObjClass::Number, JSValue::boxNumber(big));
    }
    double d;
    const bool ok = toNumber(vm, prim, &d);
    release(prim);
    if (!ok)
        return JSValue::exception();
    return wrapped(vm, self, ObjClass::Number, JSValue::boxNumber(d));
}

NATIVE(numberIs)
{
    UNUSED();
    const JSValue v = arg(args, argc, 0);
    const int mode = int(reinterpret_cast<std::intptr_t>(data));  // 0 isInteger, 1 isNaN, 2 isFinite, 3 isSafeInteger
    if (!v.isNumber())
        return JSValue::boolean(false);
    const double d = v.asNumber();
    switch (mode) {
        case 0: return JSValue::boolean(std::isfinite(d) && d == std::trunc(d));
        case 1: return JSValue::boolean(d != d);
        case 2: return JSValue::boolean(std::isfinite(d));
        default: return JSValue::boolean(std::isfinite(d) && d == std::trunc(d) && std::fabs(d) <= 9007199254740991.0);
    }
}

NATIVE(numberToString)
{
    UNUSED();
    self = unwrapped(self, ObjClass::Number);
    if (!self.isNumber())
        return typeError(vm, "Number.prototype.toString requires that 'this' be a Number");
    if (self.isInt32() && argc && args[0].isInt32() && args[0].asInt32() != 10 && args[0].asInt32() >= 2 && args[0].asInt32() <= 36) {
        const std::uint32_t base = std::uint32_t(args[0].asInt32());
        Char text[33];
        Char *const end = text + 33, *at = end;
        std::uint32_t left = self.asInt32() < 0 ? 0u - std::uint32_t(self.asInt32()) : std::uint32_t(self.asInt32());
        do {
            *--at = Char("0123456789abcdefghijklmnopqrstuvwxyz"[left % base]);
        } while (left /= base);
        if (self.asInt32() < 0)
            *--at = u'-';
        return bi::textOnce(vm, StringView(at, std::size_t(end - at)));
    }
    // ToIntegerOrInfinity: NaN is 0, a fraction is cut (a NaN would pass the range test and be no radix at all).
    bool ok;
    const double radix = toIntegerOr(vm, arg(args, argc, 0), 10, &ok);
    if (!ok)
        return JSValue::exception();
    if (radix < 2 || radix > 36)
        return vm.throwError(ErrorCode::RangeError, "toString() radix must be between 2 and 36");
    if (radix == 10)
        return toStringValue(vm, self);
    return bi::textOnce(vm, StringView(ecmascript::numberToStringRadix(self.asNumber(), int(radix))));
}

/// Number.prototype.toLocaleString: with no locale data, the number's own text; the locale and options are not a radix.
NATIVE(numberToLocaleString)
{
    UNUSED();
    self = unwrapped(self, ObjClass::Number);
    if (!self.isNumber())
        return typeError(vm, "Number.prototype.toLocaleString requires that 'this' be a Number");
    const JSValue forIntl[] = {self, arg(args, argc, 0), arg(args, argc, 1)};
    if (JSValue out; intlCall(vm, "numberToLocaleString", forIntl, 3, &out))
        return out;
    return toStringValue(vm, self);
}

NATIVE(numberToFixed)
{
    UNUSED();
    self = unwrapped(self, ObjClass::Number);
    if (!self.isNumber())
        return typeError(vm, "Number.prototype.toFixed requires that 'this' be a Number");
    bool ok;
    const double digits = toIntegerOr(vm, arg(args, argc, 0), 0, &ok);
    if (!ok)
        return JSValue::exception();
    if (digits < 0 || digits > 100)
        return vm.throwError(ErrorCode::RangeError, "toFixed() argument must be between 0 and 100");
    return textOnce(vm, StringView(ecmascript::numberToFixed(self.asNumber(), int(digits))));
}

NATIVE(numberValueOf)
{
    UNUSED();
    self = unwrapped(self, ObjClass::Number);
    if (!self.isNumber())
        return typeError(vm, "Number.prototype.valueOf requires that 'this' be a Number");
    return self;
}

NATIVE(booleanCtor)
{
    UNUSED();
    return wrapped(vm, self, ObjClass::Boolean, JSValue::boolean(toBoolean(arg(args, argc, 0))));
}

NATIVE(booleanToString)
{
    UNUSED();
    self = unwrapped(self, ObjClass::Boolean);
    if (!self.isBool())
        return typeError(vm, "Boolean.prototype.toString requires that 'this' be a Boolean");
    return str(vm, self.asBool() ? "true" : "false");
}

// --------------------------------------------------------------------- JSON ---

bool isRawJson(JSValue v);

/// Thrown while a text grows past what a string may be: `jsonStringify` makes a RangeError of it.
struct JsonTooLong
{
};

/// The text being written: room is made ahead, and characters go straight into it.
struct JsonOut
{
    /// Short text (most of it) stays in `small`: no allocation until it outgrows it.
    static constexpr std::size_t kSmall = 256;
    char16_t small[kSmall];
    char16_t* data = small;
    std::size_t size = 0, cap = kSmall;
    ~JsonOut()
    {
        if (data != small)
            PoolAlloc<char16_t>().deallocate(data, cap);
    }
    /// Set: what is written goes there as UTF-8 at `boundary`, once there is this much of it.
    VM::JsonSink* sink = nullptr;
    static constexpr std::size_t kFlushUnits = std::size_t(32) << 10;
    JsonOut() {}  // (`small` is left as it is)
    JsonOut(const JsonOut&) = delete;
    JsonOut& operator=(const JsonOut&) = delete;
    /// After an array or an object, or between two elements of an array: where nothing written is taken back (a member
    /// whose value turns out to be undefined is, but an object or array never is). With a sink, a full buffer goes to it, so the text of any size is written
    /// with this much memory.
    [[gnu::always_inline]] void boundary()
    {
        if (BASE_UNLIKELY(size >= kFlushUnits && sink))  // (the size first: in a register, and small most of the time)
            flush();
    }
    [[gnu::noinline]] void flush()
    {
        // UTF-16 to UTF-8 through a buffer on the stack. (Pieces end between members: a pair of surrogates, which only a
        // string's text has, is never cut.)
        char buf[8192];
        std::size_t used = 0;
        for (std::size_t i = 0; i < size; ++i) {
            if (sizeof buf - used < 4) {
                sink->write(sink->context, buf, used);
                used = 0;
            }
            std::uint32_t c = data[i];
            if (c < 0x80) {
                buf[used++] = char(c);
            } else if (c < 0x800) {
                buf[used++] = char(0xC0 | (c >> 6));
                buf[used++] = char(0x80 | (c & 0x3F));
            } else if (base::isHighSurrogate(c) && i + 1 < size && base::isLowSurrogate(data[i + 1])) {
                c = base::joinSurrogates(c, data[++i]);
                buf[used++] = char(0xF0 | (c >> 18));
                buf[used++] = char(0x80 | ((c >> 12) & 0x3F));
                buf[used++] = char(0x80 | ((c >> 6) & 0x3F));
                buf[used++] = char(0x80 | (c & 0x3F));
            } else {
                buf[used++] = char(0xE0 | (c >> 12));
                buf[used++] = char(0x80 | ((c >> 6) & 0x3F));
                buf[used++] = char(0x80 | (c & 0x3F));
            }
        }
        if (used)
            sink->write(sink->context, buf, used);
        size = 0;
    }
    [[gnu::noinline]] void grow(std::size_t more)
    {
        if (size > ContextImpl::kMaxStringLength && !sink)
            throw JsonTooLong();
        const std::size_t to = std::max(size + more, 2 * cap);
        if (data != small) {
            // Where it is, or its pages moved: no copy of what is written.
            if (void* q = payload_cache::regrow(data, cap * sizeof(char16_t), to * sizeof(char16_t))) {
                data = static_cast<char16_t*>(q);
                cap = to;
                return;
            }
        }
        auto* d = PoolAlloc<char16_t>().allocate(to);
        if (size)
            std::memcpy(d, data, size * sizeof(char16_t));
        if (data != small)
            PoolAlloc<char16_t>().deallocate(data, cap);
        data = d;
        cap = to;
    }
    /// Room for `more` characters.
    [[gnu::always_inline]] char16_t* room(std::size_t more)
    {
        if (BASE_UNLIKELY(cap - size < more))
            grow(more);
        return data + size;
    }
    [[gnu::always_inline]] void push_back(char16_t c)
    {
        *room(1) = c;
        ++size;
    }
    void append(const char16_t* p, std::size_t n)
    {
        char16_t* to = room(n);
        if (n <= 16) {
            for (std::size_t k = 0; k < n; ++k)
                to[k] = p[k];
        } else {
            std::memcpy(to, p, n * sizeof(char16_t));
        }
        size += n;
    }
    void operator+=(StringView s) { append(s.data(), s.size()); }
};

/// How many of the characters at the start of `s` stand as they are in a JSON string; they are written to `to`, which has room
/// for all of `s` (and may be written past them).
std::size_t jsonPlainRun(const char16_t* s, std::size_t n, char16_t* to)
{
    std::size_t i = 0;
#if defined(__aarch64__)
    const uint16x8_t space = vdupq_n_u16(0x20), quote = vdupq_n_u16(u'"'), slash = vdupq_n_u16(u'\\'), high = vdupq_n_u16(0xF800),
                     surrogate = vdupq_n_u16(std::uint16_t(base::kFirstSurrogate));
    for (; i + 8 <= n; i += 8) {
        const uint16x8_t c = vld1q_u16(reinterpret_cast<const std::uint16_t*>(s + i));
        const uint16x8_t odd = vorrq_u16(vorrq_u16(vcltq_u16(c, space), vceqq_u16(c, quote)),
                                         vorrq_u16(vceqq_u16(c, slash), vceqq_u16(vandq_u16(c, high), surrogate)));
        vst1q_u16(reinterpret_cast<std::uint16_t*>(to + i), c);
        if (vmaxvq_u16(odd))
            break;
    }
    // The last units, fewer than eight, with the ones before them: eight that end where the text ends.
    if (i < n && i + 8 > n && n >= 8) {
        const uint16x8_t c = vld1q_u16(reinterpret_cast<const std::uint16_t*>(s + n - 8));
        const uint16x8_t odd = vorrq_u16(vorrq_u16(vcltq_u16(c, space), vceqq_u16(c, quote)),
                                         vorrq_u16(vceqq_u16(c, slash), vceqq_u16(vandq_u16(c, high), surrogate)));
        if (!vmaxvq_u16(odd)) {
            vst1q_u16(reinterpret_cast<std::uint16_t*>(to + n - 8), c);
            return n;
        }
    }
#elif defined(__x86_64__)
    // Below 0x20 is no bit above the low five; a surrogate has 11011 in its top five bits.
    const __m128i notLow = _mm_set1_epi16(std::int16_t(0xFFE0)), zero = _mm_setzero_si128(), quote = _mm_set1_epi16(u'"'),
                  slash = _mm_set1_epi16(u'\\'), high = _mm_set1_epi16(std::int16_t(0xF800)), surrogate = _mm_set1_epi16(std::int16_t(base::kFirstSurrogate));
    auto odd = [&](__m128i c) {
        return _mm_or_si128(_mm_or_si128(_mm_cmpeq_epi16(_mm_and_si128(c, notLow), zero), _mm_cmpeq_epi16(c, quote)),
                            _mm_or_si128(_mm_cmpeq_epi16(c, slash), _mm_cmpeq_epi16(_mm_and_si128(c, high), surrogate)));
    };
    for (; i + 8 <= n; i += 8) {
        const __m128i c = _mm_loadu_si128(reinterpret_cast<const __m128i*>(s + i));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(to + i), c);
        if (_mm_movemask_epi8(odd(c)))
            break;
    }
    // The last units, fewer than eight, with the ones before them: eight that end where the text ends.
    if (i < n && i + 8 > n && n >= 8) {
        const __m128i c = _mm_loadu_si128(reinterpret_cast<const __m128i*>(s + n - 8));
        if (!_mm_movemask_epi8(odd(c))) {
            _mm_storeu_si128(reinterpret_cast<__m128i*>(to + n - 8), c);
            return n;
        }
    }
#endif
    for (; i < n; ++i) {
        const char16_t c = s[i];
        if (c < 0x20 || c == u'"' || c == u'\\' || (c & 0xF800) == base::kFirstSurrogate)
            break;
        to[i] = c;
    }
    return i;
}

/// `s` in quotes, after `before` when that is a character (a comma).
void jsonQuote(JsonOut& out, StringView s, char16_t before = 0)
{
    static const char16_t hex[] = u"0123456789abcdef";
    char16_t* to = out.room(s.size() + 3);
    *to = before;
    to += before != 0;
    *to++ = u'"';
    for (std::size_t i = 0; i < s.size(); ++i) {
        // A run of characters that stand as they are, in one go.
        const std::size_t run = jsonPlainRun(s.data() + i, s.size() - i, to);
        to += run;
        i += run;
        if (i >= s.size())
            break;
        // Anything else is at most six characters.
        out.size = std::size_t(to - out.data);
        to = out.room(6 + (s.size() - i) + 1);
        const char16_t c = s[i];
        auto escape = [&](char16_t e) {
            *to++ = u'\\';
            *to++ = e;
        };
        switch (c) {
            case u'"': escape(u'"'); break;
            case u'\\': escape(u'\\'); break;
            case u'\b': escape(u'b'); break;
            case u'\f': escape(u'f'); break;
            case u'\n': escape(u'n'); break;
            case u'\r': escape(u'r'); break;
            case u'\t': escape(u't'); break;
            default: {
                // A lone surrogate is written as an escape; a pair stands as it is.
                const bool high = base::isHighSurrogate(c), low = base::isLowSurrogate(c);
                if ((high && i + 1 < s.size() && base::isLowSurrogate(s[i + 1])) ||
                    (low && i > 0 && base::isHighSurrogate(s[i - 1]))) {
                    *to++ = c;
                    break;
                }
                escape(u'u');
                *to++ = hex[c >> 12];
                *to++ = hex[(c >> 8) & 15];
                *to++ = hex[(c >> 4) & 15];
                *to++ = hex[c & 15];
            }
        }
    }
    *to++ = u'"';
    out.size = std::size_t(to - out.data);
}

struct JsonWriter
{
    explicit JsonWriter(VM& vm) : vm(vm) {}  // (nothing is cleared that is written before it is read)
    VM& vm;
    Handle replacerFn;
    Vec<Handle> allow;
    bool hasAllow = false;
    String gap;
    String indent;
    JsonOut out;
    /// The objects being written, against cycles: no allocation for the first 32 levels.
    struct Stack
    {
        static constexpr std::size_t kSmall = 32;
        JSObject* small[kSmall];
        Vec<JSObject*> big;  ///< all of them, once there were more than kSmall
        std::size_t n = 0;
        Stack() {}  // (`small` is left as it is)
        JSObject** begin() noexcept { return big.empty() ? small : big.data(); }
        JSObject** end() noexcept { return begin() + n; }
        std::size_t size() const noexcept { return n; }
        void push_back(JSObject* o)
        {
            if (big.empty() && n < kSmall) {
                small[n++] = o;
                return;
            }
            if (big.empty())
                big.assign(small, small + n);
            big.push_back(o);
            ++n;
        }
        void pop_back() noexcept
        {
            --n;
            if (!big.empty())
                big.pop_back();
        }
    } stack;
    Key toJson = nullptr;  ///< vm.jsonToJson
    bool direct = false;  ///< no replacer of either kind: `jsonDirect` writes what it can
    std::uint32_t scriptRuns = 0;  ///< moved on whenever script may have run (a toJSON, a replacer, a getter, a valueOf)
    /// Whether Array.prototype and Object.prototype are the usual ones, with no `toJSON`.
    bool protosClean() { return protosClean(vm, toJson); }
    static bool protosClean(VM& vm, Key toJson)
    {
        ValidityCell*& protoCell = vm.jsonProtoCell;
        if (BASE_LIKELY(protoCell && protoCell->valid))
            return vm.jsonProtosClean;
        JSObject* ap = vm.protos.array;
        if (!ap || !vm.protos.object)
            return false;
        if (protoCell)
            vm.releaseValidity(protoCell);
        protoCell = vm.validityOf(ap);
        vm.retainValidity(protoCell);
        vm.jsonProtosClean = ap->proto(vm) == vm.protos.object && !ap->findOwn(vm, toJson) &&
                             !vm.protos.object->findOwn(vm, toJson);
        vm.jsonCleanShape = 0;
        return vm.jsonProtosClean;
    }
    /// Whether `o`, a plain object or an array with the usual prototype, has no `toJSON` anywhere: no lookup needed. What
    /// the prototypes were found to be is kept in the VM, from call to call, while its validity cell holds.
    bool noToJson(JSObject* o)
    {
        std::uint32_t& cleanShape = vm.jsonCleanShape;
        if (!protosClean() || o->isDictionary(vm))
            return false;
        JSObject* ap = vm.protos.array;
        const ObjClass cls = o->cls();
        if (cls == ObjClass::Array && o->proto(vm) == ap)
            return o->h.shape == cleanShape || o->shapeOf(vm)->indexOf(toJson) < 0;
        if (cls != ObjClass::Plain || o->proto(vm) != vm.protos.object)
            return false;
        if (o->h.shape == cleanShape)
            return true;
        if (o->shapeOf(vm)->indexOf(toJson) >= 0)
            return false;
        cleanShape = o->h.shape;
        return true;
    }
};

void clearShapeKeys(VM::JsonShapeKeys& k) noexcept
{
    for (Key name : k.names)
        detail::decRef(name);
    k.names.clear();
    k.slots.clear();
    k.quoted.clear();
    k.ends.clear();
    k.written.clear();
    k.bytes.clear();
    k.shape = 0;
    k.clean = k.bytewise = false;
}

/// Name `n` of `keys`, quoted, with its colon.
inline StringView jsonQuotedName(const VM::JsonShapeKeys& keys, std::size_t n) noexcept
{
    const std::size_t from = n ? keys.ends[n - 1] : 0;
    return StringView(keys.quoted.data() + from, keys.ends[n] - from);
}

/// The names of the plain objects of `shape`, if they are kept.
inline VM::JsonShapeKeys* jsonKeysOf(VM& vm, std::uint32_t shape) noexcept
{
    const Shape* const s = vm.shapeById(shape);
    if (BASE_UNLIKELY(s->flags & Shape::kRoot))
        return &vm.jsonNoKeys[s->proto == vm.protos.object];
    return static_cast<VM::JsonShapeKeys*>(s->jsonKeys());
}

/// The names of `o`, a plain object that is no dictionary, into `keys`. False, and `keys` empty, when one of them is an
/// accessor or an index.
bool jsonReadKeys(VM& vm, JSObject* o, Key toJson, VM::JsonShapeKeys& keys)
{
    clearShapeKeys(keys);
    Shape* shape = o->shapeOf(vm);
    keys.names.reserve(shape->count);
    keys.slots.reserve(shape->count);
    for (std::uint32_t i = 0; i < shape->count; ++i) {
        const Entry e = shape->entryAt(i);
        std::uint32_t index;
        const bool symbol = cellKind(e.key) == detail::CellKind::Symbol;
        if ((e.attrs & attr::kAccessor) || (!symbol && arrayIndexOf(e.key, &index))) {
            clearShapeKeys(keys);
            return false;
        }
        if (symbol || !(e.attrs & attr::kEnumerable))
            continue;
        detail::incRef(e.key);
        keys.names.push_back(e.key);
        keys.slots.push_back(i);
        JsonOut q;
        jsonQuote(q, asStringCell(e.key)->text());
        q.push_back(u':');
        keys.quoted.append(q.data, q.size);
        keys.ends.push_back(std::uint32_t(keys.quoted.size()));
    }
    bool narrow = true;
    for (const char16_t c : keys.quoted)
        narrow = narrow && c <= 0xFF;
    for (std::size_t i = 0; narrow && i < keys.slots.size(); ++i) {
        const StringView name = jsonQuotedName(keys, i);
        const std::uint32_t slot = keys.slots[i], inside = o->h.aux;
        const std::int32_t at = slot < inside ? std::int32_t(JSObject::kHeaderBytes + 8 * slot) : ~std::int32_t(slot - inside);
        keys.written.push_back({{}, std::uint32_t(name.size() + 1), at, std::uint32_t(keys.bytes.size())});
        keys.bytes.push_back(',');
        for (const char16_t c : name)
            keys.bytes.push_back(std::uint8_t(c));
    }
    keys.bytes.resize(keys.bytes.size() + 16);
    for (VM::JsonShapeKeys::Name& name : keys.written)
        std::memcpy(name.start, keys.bytes.data() + name.from, sizeof name.start);
    keys.quoted.append(8, u' ');  // (a name is copied eight units at a time)
    keys.shape = o->h.shape;
    keys.clean = shape->proto == vm.protos.object && shape->indexOf(toJson) < 0;
    keys.bytewise = keys.clean && narrow;
    return true;
}

/// The names of the plain objects of the shape of `o`, kept from now on. Null when they cannot be: also when they would
/// take the place of names that an object being written uses.
VM::JsonShapeKeys* jsonLearnKeys(VM& vm, JSObject* o, Key toJson)
{
    VM::JsonShapeKeys* into = nullptr;
    for (std::size_t tries = 0; tries < VM::kJsonShapes; ++tries) {
        const std::size_t place = vm.jsonShapeTurn % VM::kJsonShapes;
        if (place == vm.jsonShapes.size())
            vm.jsonShapes.push_back(std::make_unique<VM::JsonShapeKeys>());
        if (!vm.jsonShapes[place]->busy) {
            into = vm.jsonShapes[place].get();
            break;
        }
        ++vm.jsonShapeTurn;
    }
    if (!into)
        return nullptr;
    if (Shape* before = vm.shapeById(into->shape); before && before->jsonKeys() == into)
        before->setJsonKeys(nullptr);
    if (!jsonReadKeys(vm, o, toJson, *into))
        return nullptr;
    ++vm.jsonShapeTurn;
    o->shapeOf(vm)->setJsonKeys(into);
    return into;
}

/// A value that is no object, where nothing looks at it first: 1 when it was written (after `before` when that is a
/// character, a comma), 2 for nothing to write (undefined, a symbol), 0 for what is not for here.
[[gnu::always_inline]] inline int jsonLeaf(JsonWriter& j, JSValue v, char16_t before = 0)
{
    if (isString(v)) {
        jsonQuote(j.out, asString(v)->text(), before);
        return 1;
    }
    if (v.isInt32()) {
        // Straight into the text, from the end: four digits at a time, each two from a table.
        static constexpr char16_t kPairs[] = u"0001020304050607080910111213141516171819202122232425262728293031323334353637383940414243444546474849"
                                             u"5051525354555657585960616263646566676869707172737475767778798081828384858687888990919293949596979899";
        const auto two = [](char16_t* at, std::uint32_t pair) { std::memcpy(at, kPairs + pair * 2, 2 * sizeof(char16_t)); };
        char16_t* to = j.out.room(12);
        *to = before;
        to += before != 0;
        const std::int32_t n = v.asInt32();
        std::uint32_t u = n < 0 ? 0u - std::uint32_t(n) : std::uint32_t(n);
        *to = u'-';
        to += n < 0;
        const int digits = u < 10 ? 1 : u < 100 ? 2 : u < 1000 ? 3 : u < 10000 ? 4 : u < 100000 ? 5 : u < 1000000 ? 6 : u < 10000000 ? 7 : u < 100000000 ? 8 : u < 1000000000 ? 9 : 10;
        char16_t* at = to + digits;
        while (u >= 10000) {
            const std::uint32_t four = u % 10000;
            u /= 10000;
            at -= 4;
            two(at, four / 100);
            two(at + 2, four % 100);
        }
        if (u >= 100) {
            at -= 2;
            two(at, u % 100);
            u /= 100;
        }
        if (u >= 10)
            two(at - 2, u);
        else
            at[-1] = char16_t(u'0' + u);
        j.out.size = std::size_t(to + digits - j.out.data);
        return 1;
    }
    if (v.isNumber()) {
        const double d = v.asNumber();
        char16_t* to = j.out.room(script::internal::kMaxNumberText + 1);
        *to = before;
        to += before != 0;
        if (std::isfinite(d)) {
            to += script::internal::formatNumber(d, to);
        } else {
            std::memcpy(to, u"null", 4 * sizeof(char16_t));
            to += 4;
        }
        j.out.size = std::size_t(to - j.out.data);
        return 1;
    }
    if (v.isNull() || v.isBool()) {
        const StringView word = v.isNull() ? StringView(u"null") : v == JSValue::boolean(true) ? StringView(u"true") : StringView(u"false");
        char16_t* to = j.out.room(6);
        *to = before;
        to += before != 0;
        std::memcpy(to, word.data(), word.size() * sizeof(char16_t));
        j.out.size = std::size_t(to + word.size() - j.out.data);
        return 1;
    }
    return v.isUndefined() ? 2 : 0;
}

/// The key of the value JSON.stringify was given: "", made only when a toJSON or a replacer is called with it.
constexpr std::int64_t kTopKey = -2;

// 0 for an exception, 1 for text written, 2 for nothing to write (undefined, a function, a symbol). An array element's
// key is `keyIndex` (`key` is made from it when needed), the top value's kTopKey.
int jsonSerialize(JsonWriter& j, JSValue holder, JSValue key, JSValue input, std::int64_t keyIndex = -1);

/// Element `i` of the array `v` the long way (a hole, or past the end): owned, or the exception sentinel.
JSValue jsonElement(VM& vm, JSValue v, std::uint32_t i)
{
    Handle idx = Handle::adopt(toStringValue(vm, JSValue::boxNumber(double(i))));
    Key k = toPropertyKey(vm, idx.get());
    if (!k)
        return JSValue::exception();
    JSValue element = getProperty(vm, v, k);
    detail::decRef(k);
    return element;
}

// `jsonSerialize` the long way: every step of the standard.
int jsonSerializeSlow(JsonWriter& j, JSValue holder, JSValue key, JSValue input, std::int64_t keyIndex)
{
    VM& vm = j.vm;
    if (nativeStackLow()) {
        vm.throwError(ErrorCode::StackOverflow, "Maximum call stack size exceeded");
        return 0;
    }
    Handle value = Handle::retained(input);
    if ((isObject(value.get()) && !j.noToJson(asObject(value.get()))) || isBigInt(value.get())) {
        ++j.scriptRuns;
        JSValue fn = getProperty(vm, value.get(), j.toJson);
        if (fn.isException())
            return 0;
        Handle fnKeep = Handle::adopt(fn);
        if (isFunction(fn)) {
            // An array element's key is only made when something asks for it.
            Handle made;
            if (keyIndex >= 0) {
                made = Handle::adopt(toStringValue(vm, JSValue::boxNumber(double(keyIndex))));
                key = made.get();
            } else if (keyIndex == kTopKey) {
                made = Handle::adopt(makeString(vm, std::string_view()));
                key = made.get();
            }
            JSValue r = vm.call(fn, value.get(), &key, 1);
            if (r.isException())
                return 0;
            value = Handle::adopt(r);
        }
    }
    if (j.replacerFn.get() != JSValue::undefined()) {
        ++j.scriptRuns;
        Handle made;
        if (keyIndex >= 0) {
            made = Handle::adopt(toStringValue(vm, JSValue::boxNumber(double(keyIndex))));
            key = made.get();
        } else if (keyIndex == kTopKey) {
            made = Handle::adopt(makeString(vm, std::string_view()));
            key = made.get();
        }
        JSValue callArgs[2] = {key, value.get()};
        JSValue r = vm.call(j.replacerFn.get(), holder, callArgs, 2);
        if (r.isException())
            return 0;
        value = Handle::adopt(r);
    }
    if (isRawJson(value.get())) {
        // What JSON.rawJSON made is written as the text it was given.
        Key raw = vm.internKey(std::string_view("rawJSON"));
        const JSValue* text = asObject(value.get())->findOwn(vm, raw);
        detail::decRef(raw);
        const StringView view = asString(*text)->text();
        j.out.append(view.data(), view.size());
        return 1;
    }
    if (isObject(value.get())) {
        // The wrapper objects of primitives serialize as what they wrap.
        switch (asObject(value.get())->cls()) {
            case ObjClass::Number: {
                ++j.scriptRuns;
                double d;
                if (!toNumber(vm, value.get(), &d))
                    return 0;
                value = Handle::adopt(JSValue::boxNumber(d));
                break;
            }
            case ObjClass::String: {
                ++j.scriptRuns;
                JSValue t = toStringValue(vm, value.get());
                if (t.isException())
                    return 0;
                value = Handle::adopt(t);
                break;
            }
            case ObjClass::Boolean:
            case ObjClass::BigInt: value = Handle::retained(unwrapped(value.get(), asObject(value.get())->cls())); break;
            default: break;
        }
    }
    const JSValue v = value.get();
    if (const int leaf = jsonLeaf(j, v))
        return leaf;
    if (isBigInt(v)) {
        typeError(vm, "JSON.stringify cannot serialize BigInt.");
        return 0;
    }
    if (!isObject(v) || isFunction(v))
        return 2;

    JSObject* o = asObject(v);
    for (JSObject* seen : j.stack)
        if (seen == o) {
            typeError(vm, "JSON.stringify cannot serialize cyclic structures.");
            return 0;
        }
    if (j.stack.size() >= 1000) {
        vm.throwError(ErrorCode::RangeError, "JSON.stringify: the data is nested too deeply");
        return 0;
    }
    j.stack.push_back(o);
    const String stepback = j.gap.empty() ? String() : j.indent;
    if (!j.gap.empty())
        j.indent += j.gap;
    // (A Proxy for an array is an array here, as for Array.isArray.)
    const int arrayKind = isArrayValue(vm, v);
    if (arrayKind < 0)
        return 0;
    const bool array = arrayKind == 1;
    Vec<Handle> keys;
    // A plain object made of data properties with names that are not indexes: its keys are read off the shape, and each value
    // is read from its slot as long as the shape is the one the keys came from (a toJSON that changes the object gets `Get`).
    VM::JsonShapeKeys* fastKeys = nullptr;
    struct Spare
    {
        VM::JsonShapeKeys keys;
        ~Spare() { clearShapeKeys(keys); }
    } spare;
    if (!array && !j.hasAllow && o->cls() == ObjClass::Plain && !proxyOf(o) && !o->isDictionary(vm)) {
        fastKeys = jsonKeysOf(vm, o->h.shape);
        if (!fastKeys) {
            fastKeys = jsonLearnKeys(vm, o, j.toJson);
            if (!fastKeys && jsonReadKeys(vm, o, j.toJson, spare.keys))
                fastKeys = &spare.keys;
        }
    }
    const bool fast = fastKeys != nullptr;
    const bool plain = j.replacerFn.get() == JSValue::undefined();  // nothing looks at a value that is no object
    if (array || fast) {
        // Elements are read through `length`, as the spec says.
    } else if (j.hasAllow) {
        ++j.scriptRuns;
        keys = j.allow;
    } else {
        ++j.scriptRuns;
        if (!ownKeys(vm, o, true, false, true, keys))
            return 0;
    }
    bool wroteAny = false;
    j.out.push_back(array ? u'[' : u'{');
    auto separator = [&]() {
        if (wroteAny)
            j.out.push_back(u',');
        wroteAny = true;
        if (!j.gap.empty()) {
            j.out.push_back(u'\n');
            j.out += j.indent;
        }
    };
    if (array) {
        Handle lenValue = Handle::adopt(getProperty(vm, v, vm.atoms.length));
        double lengthNumber = 0;
        if (lenValue.get().isException())
            return 0;
        // (Of a Proxy, the length can be an object: its valueOf is script.)
        if (!lenValue.get().isNumber()) {
            ++j.scriptRuns;
            if (!toNumber(vm, lenValue.get(), &lengthNumber))
                return 0;
        } else {
            lengthNumber = lenValue.get().asNumber();
        }
        const std::uint32_t length = lengthNumber > 0 ? std::uint32_t(std::min(lengthNumber, 4294967295.0)) : 0;
        const bool plainArray = asObject(v)->cls() == ObjClass::Array;
        for (std::uint32_t i = 0; i < length; ++i) {
            if (!(i & 255))
                j.out.boundary();  // (now and then in a long array; an array or object ends with one)
            Handle elementKeep;
            auto* arr = static_cast<JSArray*>(asObject(v));
            if (plain && plainArray && i < arr->length && !arr->at(i).isHole() && !isObject(arr->at(i)) && !isBigInt(arr->at(i))) {
                separator();
                if (jsonLeaf(j, arr->at(i)) != 1)
                    j.out += u"null";
                continue;
            }
            if (plainArray && i < arr->length && !arr->at(i).isHole()) {
                elementKeep = Handle::retained(arr->at(i));
            } else {
                ++j.scriptRuns;
                JSValue element = jsonElement(vm, v, i);
                if (element.isException())
                    return 0;
                elementKeep = Handle::adopt(element);
            }
            separator();
            const int r = jsonSerialize(j, v, JSValue::undefined(), elementKeep.get(), std::int64_t(i));
            if (r == 0)
                return 0;
            if (r == 2)
                j.out += u"null";
        }
    } else if (fast) {
        ++fastKeys->busy;
        struct Done
        {
            int& busy;
            ~Done() { --busy; }
        } done{fastKeys->busy};
        const std::uint32_t shape0 = fastKeys->shape;
        const std::uint32_t runs0 = j.scriptRuns;
        for (std::size_t n = 0; n < fastKeys->names.size(); ++n) {
            const Key name = fastKeys->names[n];
            if (plain && o->h.shape == shape0 && j.scriptRuns == runs0) {
                const JSValue pv = *o->slotAt(fastKeys->slots[n]);
                if (!isObject(pv) && !isBigInt(pv)) {
                    const std::size_t before = j.out.size;
                    const bool hadAny = wroteAny;
                    separator();
                    j.out += jsonQuotedName(*fastKeys, n);
                    if (!j.gap.empty())
                        j.out.push_back(u' ');
                    if (jsonLeaf(j, pv) != 1) {
                        j.out.size = before;
                        wroteAny = hadAny;
                    }
                    continue;
                }
            }
            Handle propKeep;
            if (o->h.shape == shape0 && j.scriptRuns == runs0) {
                propKeep = Handle::retained(*o->slotAt(fastKeys->slots[n]));
            } else {
                ++j.scriptRuns;
                JSValue prop = getProperty(vm, v, name);
                if (prop.isException())
                    return 0;
                propKeep = Handle::adopt(prop);
            }
            const std::size_t before = j.out.size;
            const bool hadAny = wroteAny;
            separator();
            j.out += jsonQuotedName(*fastKeys, n);
            if (!j.gap.empty())
                j.out.push_back(u' ');
            const int r = jsonSerialize(j, v, JSValue::cell(name), propKeep.get());
            if (r == 0)
                return 0;
            if (r == 2) {
                j.out.size = before;
                wroteAny = hadAny;
            }
        }
    } else {
        for (const Handle& name : keys) {
            Key k = toPropertyKey(vm, name.get());
            if (!k)
                return 0;
            JSValue prop = getProperty(vm, v, k);
            detail::decRef(k);
            if (prop.isException())
                return 0;
            Handle propKeep = Handle::adopt(prop);
            const std::size_t before = j.out.size;
            const bool hadAny = wroteAny;
            separator();
            jsonQuote(j.out, asString(name.get())->text());
            j.out.push_back(u':');
            if (!j.gap.empty())
                j.out.push_back(u' ');
            const int r = jsonSerialize(j, v, name.get(), prop);
            if (r == 0)
                return 0;
            if (r == 2) {
                j.out.size = before;
                wroteAny = hadAny;
            }
        }
    }
    if (!j.gap.empty())
        j.indent = stepback;
    j.stack.pop_back();
    if (wroteAny && !j.gap.empty()) {
        j.out.push_back(u'\n');
        j.out += j.indent;
    }
    j.out.push_back(array ? u']' : u'}');
    j.out.boundary();
    return 1;
}

/// A value that no toJSON and no replacer looks at, written straight from where it is: what `jsonLeaf` writes, an
/// array, or a plain object of a shape whose names are known (`VM::jsonShapes`). As `jsonSerialize`, and -1 for a value
/// that is not for here, with nothing written.
int jsonDirect(JsonWriter& j, JSValue v)
{
    if (const int leaf = jsonLeaf(j, v))
        return leaf;
    if (!isObject(v))
        return -1;
    VM& vm = j.vm;
    JSObject* o = asObject(v);
    const bool array = o->cls() == ObjClass::Array;
    VM::JsonShapeKeys* keys = nullptr;
    if (array) {
        if (!j.noToJson(o))
            return -1;
    } else {
        keys = jsonKeysOf(vm, o->h.shape);
        if (!keys || !keys->clean || o->cls() != ObjClass::Plain || !j.protosClean() || o->rare() ||
            (!vm.realms_.empty() && o->proto(vm) != vm.protos.object))
            return -1;
    }
    // (The long way throws for a cycle and for too many levels.)
    if (nativeStackLow() || j.stack.size() >= 1000)
        return -1;
    for (JSObject* seen : j.stack)
        if (seen == o)
            return -1;
    Handle keep = Handle::retained(v);
    j.stack.push_back(o);
    const std::size_t indent0 = j.indent.size();
    const bool gap = !j.gap.empty();
    if (gap)
        j.indent += j.gap;
    bool wroteAny = false;
    const auto separator = [&]() {
        // The comma, the line end and the indent, with one look at the room.
        char16_t* to = j.out.room(j.indent.size() + 2);
        *to = u',';
        to += wroteAny;
        wroteAny = true;
        if (gap) {
            *to++ = u'\n';
            std::memcpy(to, j.indent.data(), j.indent.size() * sizeof(char16_t));
            to += j.indent.size();
        }
        j.out.size = std::size_t(to - j.out.data);
    };
    j.out.push_back(array ? u'[' : u'{');
    if (array) {
        auto* arr = static_cast<JSArray*>(o);
        const std::uint32_t length = arr->length;
        for (std::uint32_t i = 0; i < length; ++i) {
            if (!(i & 255))
                j.out.boundary();  // (now and then in a long array; an array or object ends with one)
            const JSValue element = arr->at(i);
            // A value that is no object goes in with its comma.
            if (!gap && jsonLeaf(j, element, i ? u',' : 0) == 1) {
                wroteAny = true;
                continue;
            }
            separator();
            if (gap && jsonLeaf(j, element) == 1)
                continue;
            int r;
            if (!element.isHole()) {
                r = jsonDirect(j, element);
                if (r < 0)
                    r = jsonSerializeSlow(j, v, JSValue::undefined(), element, std::int64_t(i));
            } else {
                ++j.scriptRuns;
                const JSValue got = jsonElement(vm, v, i);
                if (got.isException())
                    return 0;
                Handle gotKeep = Handle::adopt(got);
                r = jsonSerialize(j, v, JSValue::undefined(), got, std::int64_t(i));
            }
            if (r == 0)
                return 0;
            if (r == 2)
                j.out += u"null";
        }
    } else {
        ++keys->busy;
        struct Done
        {
            int& busy;
            ~Done() { --busy; }
        } done{keys->busy};
        const std::uint32_t shape0 = keys->shape;
        const std::uint32_t runs0 = j.scriptRuns;
        const std::size_t count = keys->names.size();
        for (std::size_t n = 0; n < count; ++n) {
            // From its slot while the object is as it was; a toJSON that changed it gets `Get`.
            Handle gotKeep;
            JSValue value;
            if (o->h.shape == shape0 && j.scriptRuns == runs0) {
                value = *o->slotAt(keys->slots[n]);
            } else {
                ++j.scriptRuns;
                value = getProperty(vm, v, keys->names[n]);
                if (value.isException())
                    return 0;
                gotKeep = Handle::adopt(value);
            }
            const std::size_t before = j.out.size;
            const bool hadAny = wroteAny;
            {
                // The comma, the line and the name, with one look at the room.
                const StringView name = jsonQuotedName(*keys, n);
                char16_t* to = j.out.room(name.size() + j.indent.size() + 3 + 8);
                *to = u',';
                to += wroteAny;
                wroteAny = true;
                if (gap) {
                    *to++ = u'\n';
                    std::memcpy(to, j.indent.data(), j.indent.size() * sizeof(char16_t));
                    to += j.indent.size();
                }
                // (Eight units at a time: the names have as many units after them, and the room is there.)
                for (std::size_t k = 0; k < name.size(); k += 8)
                    std::memcpy(to + k, name.data() + k, 8 * sizeof(char16_t));
                to += name.size();
                *to = u' ';
                to += gap;
                j.out.size = std::size_t(to - j.out.data);
            }
            int r = jsonLeaf(j, value);
            if (r == 0) {
                r = jsonDirect(j, value);
                if (r < 0)
                    r = jsonSerializeSlow(j, v, JSValue::cell(keys->names[n]), value, -1);
            }
            if (r == 0)
                return 0;
            if (r == 2) {
                j.out.size = before;
                wroteAny = hadAny;
            }
        }
    }
    j.indent.resize(indent0);
    j.stack.pop_back();
    if (wroteAny && gap) {
        j.out.push_back(u'\n');
        j.out += j.indent;
    }
    j.out.push_back(array ? u']' : u'}');
    j.out.boundary();
    return 1;
}

int jsonSerialize(JsonWriter& j, JSValue holder, JSValue key, JSValue input, std::int64_t keyIndex)
{
    if (j.direct) {
        const int r = jsonDirect(j, input);
        if (r >= 0)
            return r;
    }
    return jsonSerializeSlow(j, holder, key, input, keyIndex);
}

/// `v` as JSON text the short way (`JsonFastWriter`): a string, owned, or a hole when `v` is not for that.
JSValue jsonStringifyFast(VM& vm, JSValue v);

NATIVE(jsonStringify)
{
    UNUSED();
    if (arg(args, argc, 1).isUndefined() &&
        (arg(args, argc, 2).isUndefined() || arg(args, argc, 2) == JSValue::int32(0))) {
        // What a program stringifies is mostly of one kind: after a value the short way did not take, the next ones go the
        // long way at once (one, then two, up to 64).
        if (vm.jsonFastSkip) {
            --vm.jsonFastSkip;
        } else if (const JSValue text = jsonStringifyFast(vm, arg(args, argc, 0)); !text.isHole()) {
            vm.jsonFastWait = 0;
            return text;
        } else {
            vm.jsonFastSkip = vm.jsonFastWait = std::min(vm.jsonFastWait * 2 + 1, 63u);
        }
    }
    JsonWriter j{vm};
    j.out.sink = vm.jsonSink;
    vm.jsonSink = nullptr;  // (for this call only: not for a JSON.stringify that a toJSON makes)
    // Room for as much as the last time, when that was much: no growing by copies.
    if (j.out.sink)
        j.out.grow(JsonOut::kFlushUnits + JsonOut::kFlushUnits / 4);
    else if (vm.jsonRoom)
        j.out.grow(vm.jsonRoom);
    if (!vm.jsonToJson)
        vm.jsonToJson = vm.internKey(std::string_view("toJSON"));
    j.toJson = vm.jsonToJson;
    const JSValue replacer = arg(args, argc, 1);
    if (isFunction(replacer)) {
        j.replacerFn = Handle::retained(replacer);
    } else if (isObject(replacer)) {
        // An array, or a Proxy for one: its strings and numbers (and the objects that wrap them) are the names to write.
        const int array = isArrayValue(vm, replacer);
        if (array < 0)
            return JSValue::exception();
        if (array) {
            j.hasAllow = true;
            Handle lengthValue = Handle::adopt(getProperty(vm, replacer, vm.atoms.length));
            double length = 0;
            if (lengthValue.get().isException() || !toNumber(vm, lengthValue.get(), &length))
                return JSValue::exception();
            for (double i = 0; i < length; ++i) {
                Handle index = Handle::adopt(toStringValue(vm, JSValue::boxNumber(i)));
                Key key = toPropertyKey(vm, index.get());
                Handle item = Handle::adopt(getProperty(vm, replacer, key));
                detail::decRef(key);
                if (item.get().isException())
                    return JSValue::exception();
                const bool wraps = isObject(item.get()) && (asObject(item.get())->cls() == ObjClass::String || asObject(item.get())->cls() == ObjClass::Number);
                if (!isString(item.get()) && !item.get().isNumber() && !wraps)
                    continue;
                Handle name = Handle::adopt(toStringValue(vm, item.get()));
                if (name.get().isException())
                    return JSValue::exception();
                bool dup = false;
                for (const Handle& e : j.allow)
                    dup = dup || stringsEqual(e.get(), name.get());
                if (!dup)
                    j.allow.push_back(std::move(name));
            }
        }
    }
    JSValue space = arg(args, argc, 2);
    Handle spaceKeep;
    if (isObject(space) && (asObject(space)->cls() == ObjClass::Number || asObject(space)->cls() == ObjClass::String)) {
        // A Number or a String object stands for what it wraps.
        if (asObject(space)->cls() == ObjClass::Number) {
            double d;
            if (!toNumber(vm, space, &d))
                return JSValue::exception();
            space = JSValue::boxNumber(d);
        } else {
            spaceKeep = Handle::adopt(toStringValue(vm, space));
            if (spaceKeep.get().isException())
                return JSValue::exception();
            space = spaceKeep.get();
        }
    }
    if (space.isNumber()) {
        const int n = int(std::max(0.0, std::min(10.0, std::trunc(space.asNumber()))));
        j.gap.assign(std::size_t(n), u' ');
    } else if (isString(space)) {
        j.gap = String(asString(space)->text().substr(0, 10));
    }
    j.direct = j.replacerFn.get() == JSValue::undefined() && !j.hasAllow;
    JSValue input = arg(args, argc, 0);
    // The holder of the value, { "": value }: only a replacer function is given it.
    Handle wrapperKeep;
    if (j.replacerFn.get() != JSValue::undefined()) {
        JSObject* wrapper = vm.newObject(vm.protos.object);
        wrapperKeep = Handle::adopt(toJSValue(wrapper));
        retain(input);
        Key emptyKey = vm.internKey(std::string_view());
        wrapper->putOwn(vm, emptyKey, input, attr::kDefault);
        detail::decRef(emptyKey);
    }
    int r;
    try {
        r = jsonSerialize(j, wrapperKeep.get(), JSValue::undefined(), input, kTopKey);
    } catch (const JsonTooLong&) {
        return vm.throwError(ErrorCode::RangeError, "Invalid string length");
    }
    if (r == 0)
        return JSValue::exception();
    if (r == 2)
        return JSValue::undefined();
    if (j.out.sink) {
        j.out.flush();
        return JSValue::boolean(true);  // (written: no string made)
    }
    vm.jsonRoom = j.out.size >= 4096 && j.out.size <= (std::size_t(16) << 20) ? j.out.size + j.out.size / 16 : 0;
    // (Not looked up among the names, however short: a text made here is rarely one.)
    const StringView text(j.out.data, j.out.size);
    if (text.size() > ContextImpl::kMaxStringLength)
        return vm.throwError(ErrorCode::RangeError, "Invalid string length");
    if (text.size() <= 1)
        return makeString(vm, text);
    if (text.size() >= ContextImpl::kLatin1Length) {
        // A long text of units below 256, which most are, is kept as bytes: half the memory. The units are looked at a
        // piece at a time, so a text that is not such is found out at its first piece.
        StringCell* cell = vm.ctx.newStringLatin1(text.size());
        auto* bytes = const_cast<std::uint8_t*>(cell->latin1());
        const char16_t* p = text.data();
        std::size_t i = 0;
        bool narrow = true;
        while (i < text.size() && narrow) {
            const std::size_t end = std::min(text.size(), i + 4096);
            std::uint32_t high = 0;
#if defined(__aarch64__)
            uint16x8_t seen = vdupq_n_u16(0);
            for (; i + 16 <= end; i += 16) {
                const uint16x8_t a = vld1q_u16(reinterpret_cast<const std::uint16_t*>(p + i));
                const uint16x8_t b = vld1q_u16(reinterpret_cast<const std::uint16_t*>(p + i + 8));
                seen = vorrq_u16(seen, vorrq_u16(a, b));
                vst1q_u8(bytes + i, vuzp1q_u8(vreinterpretq_u8_u16(a), vreinterpretq_u8_u16(b)));
            }
            high = vmaxvq_u16(seen);
#elif defined(__x86_64__)
            // The low byte of each unit, as the loop below takes it; the units' bits together tell whether that loses any.
            const __m128i low = _mm_set1_epi16(0xFF);
            __m128i seen = _mm_setzero_si128();
            for (; i + 16 <= end; i += 16) {
                const __m128i a = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + i));
                const __m128i b = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + i + 8));
                seen = _mm_or_si128(seen, _mm_or_si128(a, b));
                _mm_storeu_si128(reinterpret_cast<__m128i*>(bytes + i), _mm_packus_epi16(_mm_and_si128(a, low), _mm_and_si128(b, low)));
            }
            seen = _mm_or_si128(seen, _mm_srli_si128(seen, 8));
            seen = _mm_or_si128(seen, _mm_srli_si128(seen, 4));
            seen = _mm_or_si128(seen, _mm_srli_si128(seen, 2));
            high = std::uint32_t(_mm_cvtsi128_si32(seen)) & 0xFFFF;
#endif
            for (; i < end; ++i) {
                high |= p[i];
                bytes[i] = std::uint8_t(p[i]);
            }
            narrow = high < 256;
        }
        const JSValue made = fromValue(vm, detail::Access::adopt(Type::String, asCell(cell)));
        if (narrow)
            return made;
        release(made);
    }
    return fromValue(vm, vm.ctx.fresh(text));
}

/// Bytes to read (no `char_traits` of unsigned bytes is standard).
struct JsonBytes
{
    const std::uint8_t* p;
    std::size_t n;
    const std::uint8_t* data() const noexcept { return p; }
    std::size_t size() const noexcept { return n; }
    std::uint8_t operator[](std::size_t k) const noexcept { return p[k]; }
};

/// The long way of JSON.parse (`JsonFastReader` is the short one), which throws the errors.
/// JSON text read from UTF-16 units, or from bytes: Latin-1 (each byte a unit), or UTF-8 (`utf8`: bytes of 0x80 and up
/// are transcoded where a string has them, and are a syntax error anywhere else).

template <class Ch>
struct JsonReaderOf
{
    using View = std::conditional_t<sizeof(Ch) == 2, StringView, JsonBytes>;
    JsonReaderOf(VM& vm, View s, bool utf8 = false) : vm(vm), s(s), utf8(utf8) {}
    VM& vm;
    View s;
    bool utf8;
    std::size_t i = 0;
    int depth = 0;
    /// What is no JSON says so and throws nothing.
    bool quiet = false;

    JSValue fail(const char* what)
    {
        if (quiet)
            return JSValue::exception();
        std::string message = std::string("JSON.parse: ") + what + " at position " + std::to_string(i);
        return vm.throwError(ErrorCode::SyntaxError, message);
    }
    void skip()
    {
        std::size_t k = i;
        if (k < s.size() && s[k] > u' ')
            return;
        while (k < s.size() && (s[k] == u' ' || s[k] == u'\t' || s[k] == u'\n' || s[k] == u'\r'))
            ++k;
        i = k;
    }
    bool literal(const char* word)
    {
        std::size_t n = 0;
        while (word[n])
            ++n;
        if (s.size() - i < n)
            return false;
        for (std::size_t k = 0; k < n; ++k)
            if (s[i + k] != Ch(word[k]))
                return false;
        i += n;
        return true;
    }
    /// Where the characters of a string that stand for themselves end, from `k` on: at a quote, a backslash, a control
    /// character, or the end of the text.
    std::size_t plainEnd(std::size_t k) const noexcept
    {
        if constexpr (sizeof(Ch) == 1)
            return plainEndBytes(k);
        else
            return plainEndUnits(k);
    }
    std::size_t plainEndBytes(std::size_t k) const noexcept
    {
        const std::uint8_t* p = reinterpret_cast<const std::uint8_t*>(s.data());
        const std::size_t n = s.size();
        // UTF-8 stops at bytes of 0x80 and up too.
        const unsigned high = utf8 ? 0x80 : 0x100;
#if defined(__aarch64__)
        const uint8x16_t space = vdupq_n_u8(0x20), quote = vdupq_n_u8(u'"'), slash = vdupq_n_u8(u'\\'),
                         top = vdupq_n_u8(utf8 ? 0x7F : 0xFF);
        for (; k + 16 <= n; k += 16) {
            const uint8x16_t c = vld1q_u8(p + k);
            const uint8x16_t odd = vorrq_u8(vorrq_u8(vcltq_u8(c, space), vcgtq_u8(c, top)), vorrq_u8(vceqq_u8(c, quote), vceqq_u8(c, slash)));
            // Four bits of each byte, side by side: the first set one tells which byte.
            const std::uint64_t mask = vget_lane_u64(vreinterpret_u64_u8(vshrn_n_u16(vreinterpretq_u16_u8(odd), 4)), 0);
            if (mask)
                return k + (std::size_t(__builtin_ctzll(mask)) >> 2);
        }
#elif defined(__x86_64__)
        const __m128i low = _mm_set1_epi8(0x1F), quote = _mm_set1_epi8('"'), slash = _mm_set1_epi8('\\'),
                      top = _mm_set1_epi8(utf8 ? char(0x7F) : char(0xFF));
        for (; k + 16 <= n; k += 16) {
            const __m128i c = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + k));
            // Below 0x20: the unsigned minimum with 0x1F is the byte itself; above `top` likewise with the maximum.
            const __m128i odd = _mm_or_si128(_mm_or_si128(_mm_cmpeq_epi8(_mm_min_epu8(c, low), c), _mm_xor_si128(_mm_cmpeq_epi8(_mm_max_epu8(c, top), top), _mm_set1_epi8(-1))),
                                             _mm_or_si128(_mm_cmpeq_epi8(c, quote), _mm_cmpeq_epi8(c, slash)));
            const unsigned mask = unsigned(_mm_movemask_epi8(odd));
            if (mask)
                return k + std::size_t(__builtin_ctz(mask));
        }
#endif
        while (k < n && p[k] != '"' && p[k] != '\\' && p[k] >= 0x20 && p[k] < high)
            ++k;
        return k;
    }
    std::size_t plainEndUnits(std::size_t k) const noexcept
    {
        const char16_t* p = reinterpret_cast<const char16_t*>(s.data());
        const std::size_t n = s.size();
#if defined(__aarch64__)
        const uint16x8_t space = vdupq_n_u16(0x20), quote = vdupq_n_u16(u'"'), slash = vdupq_n_u16(u'\\');
        for (; k + 8 <= n; k += 8) {
            const uint16x8_t c = vld1q_u16(reinterpret_cast<const std::uint16_t*>(p + k));
            const uint16x8_t odd = vorrq_u16(vorrq_u16(vcltq_u16(c, space), vceqq_u16(c, quote)), vceqq_u16(c, slash));
            // Eight bits of each unit, side by side: the first set one tells which unit.
            const std::uint64_t mask = vget_lane_u64(vreinterpret_u64_u8(vshrn_n_u16(odd, 4)), 0);
            if (mask)
                return k + (std::size_t(__builtin_ctzll(mask)) >> 3);
        }
#elif defined(__x86_64__)
        // Below 0x20 is no bit above the low five.
        const __m128i notLow = _mm_set1_epi16(std::int16_t(0xFFE0)), zero = _mm_setzero_si128(), quote = _mm_set1_epi16(u'"'),
                      slash = _mm_set1_epi16(u'\\');
        for (; k + 8 <= n; k += 8) {
            const __m128i c = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + k));
            const __m128i odd = _mm_or_si128(_mm_or_si128(_mm_cmpeq_epi16(_mm_and_si128(c, notLow), zero), _mm_cmpeq_epi16(c, quote)),
                                             _mm_cmpeq_epi16(c, slash));
            // Two bits of each unit, side by side: the first set one tells which unit.
            const unsigned mask = unsigned(_mm_movemask_epi8(odd));
            if (mask)
                return k + (std::size_t(__builtin_ctz(mask)) >> 1);
        }
#endif
        while (k < n && p[k] != u'"' && p[k] != u'\\' && p[k] >= 0x20)
            ++k;
        return k;
    }
    static void widen(char16_t* to, const Ch* from, std::size_t n) noexcept
    {
        for (std::size_t k = 0; k < n; ++k)
            to[k] = char16_t(from[k]);
    }
    /// The text of the string at `i`, a quote, in `text`. The exception sentinel on a syntax error.
    JSValue string(String* text)
    {
        ++i;  // the quote
        String out;
        for (;;) {
            // A run of characters that stand for themselves, in one go.
            const std::size_t run = plainEnd(i);
            if constexpr (sizeof(Ch) == 2) {
                out.append(s.data() + i, run - i);
            } else {
                const std::size_t at = out.size();
                out.resize(at + (run - i));
                widen(out.data() + at, s.data() + i, run - i);
            }
            i = run;
            if (i >= s.size())
                return fail("unterminated string");
            const char16_t c = s[i++];
            if constexpr (sizeof(Ch) == 1) {
                if (c >= 0x80) {
                    // UTF-8 (Latin-1 does not stop here): the run of bytes of 0x80 and up, transcoded as `fromUtf8` would.
                    std::size_t end = i;
                    while (end < s.size() && s[end] >= 0x80)
                        ++end;
                    base::appendUtf16FromUtf8(std::string_view(reinterpret_cast<const char*>(s.data()) + i - 1, end - i + 1), out);
                    i = end;
                    continue;
                }
            }
            if (c == u'"')
                break;
            if (c < 0x20)
                return fail("bad control character in string");
            if (i >= s.size())
                return fail("unterminated string");
            const char16_t e = s[i++];
            switch (e) {
                case u'"': out.push_back(u'"'); break;
                case u'\\': out.push_back(u'\\'); break;
                case u'/': out.push_back(u'/'); break;
                case u'b': out.push_back(u'\b'); break;
                case u'f': out.push_back(u'\f'); break;
                case u'n': out.push_back(u'\n'); break;
                case u'r': out.push_back(u'\r'); break;
                case u't': out.push_back(u'\t'); break;
                case u'u': {
                    unsigned code = 0;
                    for (int k = 0; k < 4; ++k) {
                        if (i >= s.size())
                            return fail("bad escape");
                        const char16_t h = s[i++];
                        unsigned digit;
                        if (h >= u'0' && h <= u'9')
                            digit = h - u'0';
                        else if (h >= u'a' && h <= u'f')
                            digit = 10 + h - u'a';
                        else if (h >= u'A' && h <= u'F')
                            digit = 10 + h - u'A';
                        else
                            return fail("bad escape");
                        code = code * 16 + digit;
                    }
                    out.push_back(char16_t(code));
                    break;
                }
                default: return fail("bad escape");
            }
        }
        *text = std::move(out);
        return JSValue::undefined();
    }
    JSValue number()
    {
        // The cursor is a local here: one pass reads the digits and checks the form.
        const Ch* const p = s.data();
        const std::size_t n = s.size(), start = i;
        std::size_t k = start;
        const bool negative = p[k] == u'-';
        k += negative;
        const auto digit = [&](std::size_t at) { return at < n && p[at] >= u'0' && p[at] <= u'9'; };
        const auto bad = [&]() {
            i = k;
            return fail("bad number");
        };
        if (!digit(k))
            return bad();
        std::uint64_t m = 0;  // the digits as a number, right while there are 19 or fewer
        const std::size_t whole = k;
        if (p[k] == u'0') {
            ++k;
        } else {
            for (; digit(k); ++k)
                m = m * 10 + (p[k] - u'0');
        }
        std::size_t digits = k - whole, fraction = 0;
        bool exponent = false;
        if (k < n && p[k] == u'.') {
            ++k;
            if (!digit(k))
                return bad();
            const std::size_t from = k;
            for (; digit(k); ++k)
                m = m * 10 + (p[k] - u'0');
            fraction = k - from;
            digits += fraction;
        }
        if (k < n && (p[k] == u'e' || p[k] == u'E')) {
            exponent = true;
            ++k;
            if (k < n && (p[k] == u'+' || p[k] == u'-'))
                ++k;
            if (!digit(k))
                return bad();
            while (digit(k))
                ++k;
        }
        i = k;
        if (!exponent) {
            // A short integer, but not -0.
            if (!fraction && digits <= 9 && !(negative && m == 0))
                return JSValue::int32(negative ? -std::int32_t(m) : std::int32_t(m));
            // Up to 15 digits with a point and no exponent: the digits and the power of ten are both exact doubles, so
            // their quotient is the correctly rounded value.
            if (digits <= 15) {
                static constexpr double kTens[] = {1e0, 1e1, 1e2, 1e3, 1e4, 1e5, 1e6, 1e7, 1e8, 1e9, 1e10, 1e11, 1e12, 1e13, 1e14, 1e15};
                const double v = double(m) / kTens[fraction];
                return JSValue::boxNumber(negative ? -v : v);
            }
        }
        // The rest by the library, from a copy in ASCII.
        const std::size_t len = k - start;
        char small[64];
        std::string big;
        char* text = small;
        if (len >= sizeof small) {
            big.resize(len + 1);
            text = big.data();
        }
        for (std::size_t c = 0; c < len; ++c)
            text[c] = char(p[start + c]);
        text[len] = 0;
        // (Out of range: infinity or zero, as strtod reads it.)
        return JSValue::boxNumber(base::parseDouble(std::string_view(text, len)).value);
    }
    // Owned; the exception sentinel on a syntax error.
    JSValue value()
    {
        skip();
        if (i >= s.size())
            return fail("unexpected end of input");
        const char16_t c = s[i];
        if (c == u'"') {
            String text;
            if (string(&text).isException())
                return JSValue::exception();
            return text.size() <= 1 ? makeString(vm, StringView(text)) : fromValue(vm, vm.ctx.fresh(StringView(text)));
        }
        if (c == u'-' || (c >= u'0' && c <= u'9'))
            return number();
        if (c == u't')
            return literal("true") ? JSValue::boolean(true) : fail("unexpected token");
        if (c == u'f')
            return literal("false") ? JSValue::boolean(false) : fail("unexpected token");
        if (c == u'n')
            return literal("null") ? JSValue::null() : fail("unexpected token");
        if (c == u'[' || c == u'{')
            return nested(c == u'[');
        return fail("unexpected token");
    }
    /// An array or an object, at its bracket.
    [[gnu::noinline]] JSValue nested(bool array)
    {
        if (++depth > 2000)
            return fail("nesting too deep");
        struct Leave
        {
            int& d;
            ~Leave() { --d; }
        } leave{depth};
        if (array) {
            ++i;
            JSArray* a = vm.newArray(vm.protos.array);
            Handle keep = Handle::adopt(toJSValue(a));
            skip();
            if (i < s.size() && s[i] == u']') {
                ++i;
                return keep.take();
            }
            for (;;) {
                JSValue item = value();
                if (item.isException())
                    return item;
                a->append(vm, item);
                skip();
                if (i < s.size() && s[i] == u',') {
                    ++i;
                    continue;
                }
                if (i < s.size() && s[i] == u']') {
                    ++i;
                    return keep.take();
                }
                return fail("expected ',' or ']'");
            }
        }
        {
            ++i;
            JSObject* o = vm.newObject(vm.protos.object);
            Handle keep = Handle::adopt(toJSValue(o));
            skip();
            if (i < s.size() && s[i] == u'}') {
                ++i;
                return keep.take();
            }
            for (;;) {
                skip();
                if (i >= s.size() || s[i] != u'"')
                    return fail("expected a property name");
                String name;
                if (string(&name).isException())
                    return JSValue::exception();
                skip();
                if (i >= s.size() || s[i] != u':')
                    return fail("expected ':'");
                ++i;
                JSValue item = value();
                if (item.isException())
                    return item;
                Key k = vm.internKey(StringView(name));
                defineOwn(vm, o, k, item, attr::kDefault);
                detail::decRef(k);
                skip();
                if (i < s.size() && s[i] == u',') {
                    ++i;
                    continue;
                }
                if (i < s.size() && s[i] == u'}') {
                    ++i;
                    return keep.take();
                }
                return fail("expected ',' or '}'");
            }
        }
    }
};
using JsonReader = JsonReaderOf<char16_t>;

#include "json_fast.inc"

/// The value of `eval(source)` where the source is `(literal)` or `[...]` and the literal is JSON, which means the same in
/// the language; owned, or a hole for anything else.
JSValue evalLiteral(VM& vm, StringView source)
{
    const char16_t* p = source.data();
    const char16_t* end = p + source.size();
    const auto blank = [](char16_t c) { return c == u' ' || c == u'\t' || c == u'\n' || c == u'\r'; };
    const auto trim = [&]() {
        while (p < end && blank(*p))
            ++p;
        while (p < end && blank(end[-1]))
            --end;
    };
    trim();
    if (p < end && end[-1] == u';') {
        --end;
        trim();
    }
    const bool paren = p < end && *p == u'(';
    if (paren) {
        if (end[-1] != u')')
            return JSValue::hole();
        ++p;
        --end;
        trim();
    }
    if (p >= end || !(*p == u'[' || (paren && *p == u'{')))
        return JSValue::hole();
    // (The reader wants a text that ends with the bracket of its value.)
    JsonFastReader<char16_t> reader{vm, p, std::size_t(end - p), false, true};
    Handle value = Handle::adopt(reader.read(p, &p));
    return !value.get().isHole() && p == end ? value.take() : JSValue::hole();
}

/// What JSON.parse made of one value of its text, for a reviver: the value, and the place of its text when it is a
/// primitive. The records of a text are in one list, in the order of the text: what a value contains follows it.
struct JsonRecord
{
    Handle value;
    Handle key;  ///< of a member of an object
    std::uint32_t start = 0, end = 0;
    std::uint32_t size = 1;  ///< with what it contains: the next value of the same array or object is this far on
    bool array = false;
    bool twice = false;  ///< an object with a key written more than once
};

/// The records of `value`, which the text at `r.i` was parsed to. (The text is valid: it was parsed.)
void jsonRecord(VM& vm, JsonReader& r, JSValue value, Vec<JsonRecord>& out)
{
    r.skip();
    const std::size_t at = out.size();
    out.emplace_back();
    out[at].value = Handle::retained(value);
    const char16_t open = r.s[r.i];
    if (open != u'[' && open != u'{') {
        out[at].start = std::uint32_t(r.i);
        if (open == u'"') {
            for (++r.i; r.s[r.i] != u'"'; ++r.i)
                r.i += r.s[r.i] == u'\\';
            ++r.i;
        } else {
            while (r.i < r.s.size() && r.s[r.i] > u' ' && r.s[r.i] != u',' && r.s[r.i] != u']' && r.s[r.i] != u'}')
                ++r.i;
        }
        out[at].end = std::uint32_t(r.i);
        return;
    }
    out[at].array = open == u'[';
    ++r.i;
    r.skip();
    std::uint32_t count = 0;
    if (r.s[r.i] == u']' || r.s[r.i] == u'}') {
        ++r.i;
    } else {
        for (;; ++count) {
            const std::size_t member = out.size();
            if (open == u'[') {
                jsonRecord(vm, r, static_cast<JSArray*>(asObject(value))->at(count), out);
            } else {
                r.skip();
                Handle name = Handle::adopt(r.value());
                r.skip();
                ++r.i;  // the colon
                Key key = toPropertyKey(vm, name.get());
                Handle got = Handle::adopt(getProperty(vm, value, key));
                detail::decRef(key);
                jsonRecord(vm, r, got.get(), out);
                out[member].key = std::move(name);
            }
            r.skip();
            if (r.s[r.i++] != u',')
                break;
        }
        ++count;
    }
    out[at].size = std::uint32_t(out.size() - at);
    if (open == u'{') {
        // As many properties as members, unless a key was written twice.
        JSObject* o = asObject(value);
        Shape* shape = o->shapeOf(vm);
        std::size_t own = shape->count;
        if ((shape->flags & (Shape::kDictionary | Shape::kIndexNames)) || hasElems(o)) {
            Vec<Handle> keys;
            objOwnKeys(vm, o, keys);
            own = keys.size();
        }
        out[at].twice = own != count;
    }
}

// The reviver walks the parsed value bottom-up. Owned result, or the exception sentinel. `record` is of the value the
// text had at this place, or null: the reviver is told the source text of a primitive that is still that value.
JSValue jsonRevive(VM& vm, JSValue holder, Key key, JSValue reviver, StringView source, Key sourceKey, const JsonRecord* record)
{
    JSValue got = getProperty(vm, holder, key);
    if (got.isException())
        return got;
    Handle value = Handle::adopt(got);
    if (record && !sameValueOf(record->value.get(), value.get()))
        record = nullptr;
    // (No context for a reviver that cannot see one: `sourceKey` is null then.)
    Handle contextKeep;
    if (sourceKey)
        contextKeep = Handle::adopt(toJSValue(vm.newObject(vm.protos.object)));
    if (record && !isObject(value.get()))
        asObject(contextKeep.get())->putOwn(vm, sourceKey, makeString(vm, source.substr(record->start, record->end - record->start)), attr::kDefault);
    // The records of what it contains: in the order of the names, most of the time.
    const JsonRecord* next = record ? record + 1 : nullptr;
    const JsonRecord* const last = record ? record + record->size : nullptr;
    if (isObject(value.get())) {
        JSValue self = value.get();
        Vec<Handle> names;
        // (A Proxy for an array is an array here, as for Array.isArray.)
        const int array = isArrayValue(vm, self);
        if (array < 0)
            return JSValue::exception();
        if (array) {
            Handle len = Handle::adopt(getProperty(vm, self, vm.atoms.length));
            double n = 0;
            if (len.get().isException() || !toNumber(vm, len.get(), &n))
                return JSValue::exception();
            for (double k = 0; k < n; ++k)
                names.push_back(Handle::adopt(toStringValue(vm, JSValue::boxNumber(k))));
        } else {
            JSValue list = objectKeys(vm, JSValue::undefined(), &self, 1, nullptr);
            if (list.isException())
                return list;
            Handle keep = Handle::adopt(list);
            auto* a = static_cast<JSArray*>(asObject(list));
            for (std::uint32_t k = 0; k < a->length; ++k)
                names.push_back(Handle::retained(a->at(k)));
        }
        for (const Handle& name : names) {
            Key k = toPropertyKey(vm, name.get());
            if (!k)
                return JSValue::exception();
            const JsonRecord* child = nullptr;
            if (next < last && (record->array || (!record->twice && stringsEqual(next->key.get(), name.get())))) {
                child = next;
                next += next->size;
            } else if (record && !record->array) {
                for (const JsonRecord* c = record + 1; c < last; c += c->size)
                    if (stringsEqual(c->key.get(), name.get()))
                        child = c;  // (the last one of a key written twice)
            }
            JSValue r = jsonRevive(vm, self, k, reviver, source, sourceKey, child);
            if (r.isException()) {
                detail::decRef(k);
                return r;
            }
            // Deleted, or made a data property: what a Proxy says of either is not looked at, what it throws is thrown.
            int done = 1;
            if (!proxyOf(asObject(self))) {
                if (r.isUndefined())
                    deleteProperty(vm, self, k, false);
                else
                    defineOwn(vm, asObject(self), k, r, attr::kDefault);
            } else if (r.isUndefined()) {
                done = objDelete(vm, asObject(self), k);
            } else {
                PropDesc desc;
                desc.value = Handle::adopt(r);
                desc.hasValue = desc.hasWritable = desc.hasEnumerable = desc.hasConfigurable = true;
                desc.writable = desc.enumerable = desc.configurable = true;
                done = objDefineOwnProperty(vm, asObject(self), k, desc);
            }
            detail::decRef(k);
            if (done < 0)
                return JSValue::exception();
        }
    }
    JSValue keyValue = JSValue::cell(key);
    JSValue callArgs[3] = {keyValue, value.get(), contextKeep.get()};
    return vm.call(reviver, holder, callArgs, sourceKey ? 3 : 2);
}

/// The whole text as one JSON value: owned, or the exception sentinel.
template <class Ch>
JSValue jsonParseWhole(JsonReaderOf<Ch>& reader)
{
    if (const JSValue fast = jsonParseFast(reader.vm, reader.s.data(), reader.s.size(), reader.utf8); !fast.isHole())
        return fast;
    JSValue result = reader.value();
    if (result.isException())
        return result;
    reader.skip();
    if (reader.i != reader.s.size()) {
        release(result);
        return reader.fail("unexpected token after the value");
    }
    return result;
}

JSValue jsonParseBytes(VM& vm, const std::uint8_t* bytes, std::size_t size, bool utf8)
{
    JsonReaderOf<std::uint8_t> reader{vm, JsonBytes{bytes, size}, utf8};
    return jsonParseWhole(reader);
}

NATIVE(jsonParse)
{
    UNUSED();
    Handle text = Handle::adopt(toStringValue(vm, arg(args, argc, 0)));
    if (text.get().isException())
        return JSValue::exception();
    StringCell* cell = asString(text.get());
    // Bytes are read as they are (Latin-1), not widened first.
    const std::uint8_t* narrow = cell->latin1();
    JSValue result;
    if (narrow) {
        result = jsonParseBytes(vm, narrow, cell->length, false);
    } else {
        JsonReader reader{vm, cell->text()};
        result = jsonParseWhole(reader);
    }
    if (result.isException())
        return result;
    Handle parsed = Handle::adopt(result);
    const JSValue reviver = arg(args, argc, 1);
    if (!isFunction(reviver))
        return parsed.take();
    JSObject* root = vm.newObject(vm.protos.object);
    Handle rootKeep = Handle::adopt(toJSValue(root));
    Key empty = vm.internKey(std::string_view());
    retain(parsed.get());
    root->putOwn(vm, empty, parsed.get(), attr::kDefault);
    const StringView source = cell->text();
    // The third argument, the context with the source text, is not made for a function of the script that takes two
    // parameters at most and has no `arguments` of its own: it cannot see it.
    bool seesContext = true;
    if (JSObject* f = asObject(reviver); !proxyOf(f) && !(static_cast<JSFunction*>(f)->flags & JSFunction::kNative)) {
        const CodeBlock* code = static_cast<JSFunction*>(f)->code;
        seesContext = code->nparams > 2 || (code->flags & (CodeBlock::kLazy | CodeBlock::kNeedsArgs | CodeBlock::kArgCount));
    }
    Vec<JsonRecord> records;
    Key sourceKey = nullptr;
    if (seesContext) {
        JsonReader again{vm, source};
        jsonRecord(vm, again, parsed.get(), records);
        sourceKey = vm.internKey(std::string_view("source"));
    }
    JSValue r = jsonRevive(vm, toJSValue(root), empty, reviver, source, sourceKey, seesContext ? records.data() : nullptr);
    if (sourceKey)
        detail::decRef(sourceKey);
    detail::decRef(empty);
    return r;
}

/// The mark of an object JSON.rawJSON made.
struct RawJsonState final : NativeState
{
};

bool isRawJson(JSValue v)
{
    if (!isObject(v))
        return false;
    Rare* r = asObject(v)->rare();
    return r && r->ext && dynamic_cast<RawJsonState*>(r->ext);
}

/// `JSON.rawJSON(text)`: a frozen object that JSON.stringify writes as that text, which is the JSON of a primitive.
NATIVE(jsonRawJson)
{
    UNUSED();
    Handle text = Handle::adopt(toStringValue(vm, arg(args, argc, 0)));
    if (text.get().isException())
        return JSValue::exception();
    const StringView source = asString(text.get())->text();
    const auto blank = [](char16_t c) { return c == u'\t' || c == u'\n' || c == u'\r' || c == u' '; };
    if (source.empty() || blank(source.front()) || blank(source.back()) || source.front() == u'[' || source.front() == u'{')
        return vm.throwError(ErrorCode::SyntaxError, "JSON.rawJSON: the text is not the JSON of a primitive value");
    JsonReader reader{vm, source};
    const JSValue parsed = jsonParseWhole(reader);
    if (parsed.isException())
        return parsed;
    release(parsed);
    JSObject* o = vm.newObject(static_cast<JSObject*>(nullptr));
    Handle keep = Handle::adopt(toJSValue(o));
    o->rareOf(vm).ext = new RawJsonState();
    bi::value(vm, o, "rawJSON", text.take(), attr::kDefault);
    if (setIntegrity(vm, o, true) < 0)
        return JSValue::exception();
    return keep.take();
}

NATIVE(jsonIsRawJson)
{
    UNUSED();
    return JSValue::boolean(isRawJson(arg(args, argc, 0)));
}

// --------------------------------------------------------------------- Math ---

NATIVE(mathUnary)
{
    UNUSED();
    double d;
    if (!toNumber(vm, arg(args, argc, 0), &d))
        return JSValue::exception();
    using F = double (SCRIPT_JIT_ABI*)(double);  // compiled code calls these too
    return JSValue::boxNumber(reinterpret_cast<F>(data)(d));
}

SCRIPT_JIT_ABI double mathRound(double d)
{
    if (!std::isfinite(d) || d == 0)
        return d;
    // Not `floor(d + 0.5)`, which is wrong for the largest value under a half.
    const double f = std::floor(d);
    const double r = d - f >= 0.5 ? f + 1 : f;
    return r == 0 && d < 0 ? -0.0 : r;
}
SCRIPT_JIT_ABI double mathSign(double d)
{
    return d != d ? d : d > 0 ? 1 : d < 0 ? -1 : d;
}
SCRIPT_JIT_ABI double mathFloor(double d) { return std::floor(d); }
SCRIPT_JIT_ABI double mathCeil(double d) { return std::ceil(d); }
SCRIPT_JIT_ABI double mathTrunc(double d) { return std::trunc(d); }
SCRIPT_JIT_ABI double mathAbs(double d) { return std::fabs(d); }
SCRIPT_JIT_ABI double mathSqrt(double d) { return std::sqrt(d); }
SCRIPT_JIT_ABI double mathSin(double d) { return std::sin(d); }
SCRIPT_JIT_ABI double mathCos(double d) { return std::cos(d); }
SCRIPT_JIT_ABI double mathTan(double d) { return std::tan(d); }
SCRIPT_JIT_ABI double mathAtan(double d) { return std::atan(d); }
SCRIPT_JIT_ABI double mathExp(double d) { return std::exp(d); }
SCRIPT_JIT_ABI double mathLog(double d) { return std::log(d); }
SCRIPT_JIT_ABI double mathLog2(double d) { return std::log2(d); }
SCRIPT_JIT_ABI double mathLog10(double d) { return std::log10(d); }
SCRIPT_JIT_ABI double mathCbrt(double d)
{
    // The C library's result can be one unit off (27 gives 3.0000000000000004): one Newton step, with the cube's error
    // taken through fused multiplies, gives the nearest number.
    if (d != 0 && std::fabs(d) < 1e-280)
        return std::ldexp(mathCbrt(std::ldexp(d, 300)), -100);  // the error of a very small number has no room
    const double r = std::cbrt(d);
    if (r == 0 || !std::isfinite(r))
        return r;
    const double square = r * r;
    const double error = std::fma(square, r, -d) + std::fma(r, r, -square) * r;
    return r - error / (3 * square);
}

NATIVE(mathMinMax)
{
    UNUSED();
    const bool isMax = data != nullptr;
    double result = isMax ? -std::numeric_limits<double>::infinity() : std::numeric_limits<double>::infinity();
    bool nan = false;
    std::uint32_t i = 0;
    if (argc && args[0].isInt32()) {
        std::int32_t best = args[0].asInt32();
        for (; i < argc && args[i].isInt32(); ++i)
            best = isMax ? std::max(best, args[i].asInt32()) : std::min(best, args[i].asInt32());
        result = best;
    }
    for (; i < argc; ++i) {
        double d;
        if (!toNumber(vm, args[i], &d))
            return JSValue::exception();
        if (d != d)
            nan = true;
        else if (isMax ? (d > result || (d == 0 && result == 0 && !std::signbit(d))) : (d < result || (d == 0 && result == 0 && std::signbit(d))))
            result = d;
    }
    return JSValue::boxNumber(nan ? std::nan("") : result);
}

NATIVE(mathPow)
{
    UNUSED();
    return arithmetic(vm, Op::Exp, arg(args, argc, 0), arg(args, argc, 1));
}

NATIVE(mathAtan2)
{
    UNUSED();
    double y, x;
    if (!toNumber(vm, arg(args, argc, 0), &y) || !toNumber(vm, arg(args, argc, 1), &x))
        return JSValue::exception();
    return JSValue::boxNumber(std::atan2(y, x));
}

std::uint64_t randomState = base::kGoldenRatio64;

NATIVE(mathRandom)
{
    UNUSED();
    std::uint64_t& state = randomState;
    state ^= state << 13;
    state ^= state >> 7;
    state ^= state << 17;
    return JSValue::boxDouble(double(state >> 11) / 9007199254740992.0);
}

/// The square root of the sum of the squares of `n` magnitudes (none NaN), without overflow or underflow on the way: each
/// one over the greatest, the squares summed with Kahan's compensation, the root scaled back (as engines do).
double hypotOf(const double* mag, std::uint32_t n, double max) noexcept
{
    if (max == HUGE_VAL || max == 0)
        return max;
    double sum = 0, compensation = 0;
    for (std::uint32_t i = 0; i < n; ++i) {
        const double q = mag[i] / max;
        const double summand = q * q - compensation;
        const double next = sum + summand;
        compensation = (next - sum) - summand;
        sum = next;
    }
    return std::sqrt(sum) * max;
}

NATIVE(mathHypot)
{
    UNUSED();
    // Every argument converted first; an infinity wins over a NaN.
    constexpr std::uint32_t kInline = 16;
    double inlineMag[kInline];
    std::unique_ptr<double[]> heapMag(argc > kInline ? new double[argc] : nullptr);
    double* mag = argc > kInline ? heapMag.get() : inlineMag;
    double max = 0;
    bool nan = false;
    for (std::uint32_t i = 0; i < argc; ++i) {
        double d;
        if (!toNumber(vm, args[i], &d))
            return JSValue::exception();
        mag[i] = std::fabs(d);
        if (d != d)
            nan = true;
        else if (mag[i] > max)
            max = mag[i];
    }
    if (max == HUGE_VAL)
        return JSValue::boxNumber(max);
    if (nan)
        return JSValue::boxNumber(std::numeric_limits<double>::quiet_NaN());
    return JSValue::boxNumber(hypotOf(mag, argc, max));
}

NATIVE(mathImul)
{
    UNUSED();
    double a, b;
    if (!toNumber(vm, arg(args, argc, 0), &a) || !toNumber(vm, arg(args, argc, 1), &b))
        return JSValue::exception();
    return JSValue::int32(std::int32_t(std::uint32_t(toInt32(a)) * std::uint32_t(toInt32(b))));
}

NATIVE(performanceNow)
{
    UNUSED();
    const auto since = std::chrono::steady_clock::now().time_since_epoch();
    return JSValue::boxNumber(double(std::chrono::duration_cast<std::chrono::nanoseconds>(since).count()) / 1e6);
}

}  // namespace

namespace bi {

SCRIPT_JIT_ABI double mathFround(double x) { return double(float(x)); }
SCRIPT_JIT_ABI double mathClz32(double x)
{
    const std::uint32_t v = toUint32(x);
    return v ? double(__builtin_clz(v)) : 32.0;
}

JSValue sortDenseArray(VM& vm, JSValue array, JSValue compare)
{
    const JSValue args[1] = {compare};
    return arraySortImpl(vm, array, args, 1, nullptr);
}

JSValue parseJsonBytes(VM& vm, const std::uint8_t* bytes, std::size_t size, bool utf8)
{
    return jsonParseBytes(vm, bytes, size, utf8);
}

bool isJsonStringify(JSValue fn) noexcept
{
    if (!isFunction(fn))
        return false;
    auto* f = static_cast<JSFunction*>(asObject(fn));
    return (f->flags & JSFunction::kNative) && f->rare() && f->rare()->native == jsonStringify && !f->rare()->nativeData;
}

bool isJsonParse(JSValue fn) noexcept
{
    if (!isFunction(fn))
        return false;
    auto* f = static_cast<JSFunction*>(asObject(fn));
    return (f->flags & JSFunction::kNative) && f->rare() && f->rare()->native == jsonParse && !f->rare()->nativeData;
}

bool arrayTextPristine(VM& vm, JSValue v)
{
    if (!isArray(v))
        return false;
    const Shape* const shape = asObject(v)->shapeOf(vm);
    JSObject* const ap = vm.protos.array;
    auto* const a = static_cast<JSArray*>(asObject(v));
    if (shape->isDictionary() || shape->count || shape->proto != ap || a->length > 32)
        return false;
    for (std::uint32_t i = 0; i < a->length; ++i)
        if (isObject(a->get(i)))
            return false;
    if (vm.arrayTextEpoch == vm.globalEpoch)
        return true;
    JSObject* const op = vm.protos.object;
    const auto made = [&](Key key, FastNative fn) {
        std::uint8_t attrs = 0;
        const JSValue* const slot = ap->findOwn(vm, key, &attrs);
        if (!slot || (attrs & attr::kAccessor) || !isFunction(*slot))
            return false;
        const Rare* const r = asObject(*slot)->rare();
        return r && r->native == fn;
    };
    if (!made(vm.atoms.toString_, arrayToString) || !made(vm.atoms.join, arrayJoin) || ap->proto(vm) != op ||
        ap->findOwn(vm, vm.atoms.symToPrimitive) || op->findOwn(vm, vm.atoms.symToPrimitive))
        return false;
    if (vm.watchMethod(ap, ap) && vm.watchMethod(op, op))
        vm.arrayTextEpoch = vm.globalEpoch;
    return true;
}

bool isObjectValueOf(JSValue fn) noexcept { return isFunction(fn) && asObject(fn)->rare() && asObject(fn)->rare()->native == objectValueOf; }
JSValue objectText(VM& vm, JSValue self) { return textOfObject(vm, self); }
bool isObjectToString(JSValue fn) noexcept { return isFunction(fn) && asObject(fn)->rare() && asObject(fn)->rare()->native == objectToString; }

JSValue arrayText(VM& vm, JSValue v) { return arrayJoin(vm, v, nullptr, 0, nullptr); }

}  // namespace bi

// ------------------------------------------------------------------ install ---

JSObject* VM::errorProto(ErrorCode code) const noexcept
{
    const std::size_t i = std::size_t(code);
    if (i < 48 && errorProtos[i])
        return errorProtos[i];
    return errorProtos[std::size_t(ErrorCode::Exception)];
}

bool VM::stackIsLazy(JSObject* o)
{
    const JSValue* const slot = o->cls() == ObjClass::Error ? o->findOwn(*this, atoms.stack) : nullptr;
    return slot && stackIsLazy(slot);
}

bool VM::finishStack(JSObject* o, bool passes)
{
    if (!stackIsLazy(o))
        return true;
    const Handle frames = Handle::retained(*o->findOwn(*this, atoms.errorStack));
    Handle whole = Handle::adopt(wholeStack(*this, o, frames.get()));
    if (!stackIsLazy(o))  // (a getter of the name has read it)
        return true;
    o->putOwn(*this, atoms.stack, whole.take(), attr::kWritable | attr::kConfigurable);
    if (preparingStack || !ctx.prepareStack || !preparesStacks(*this))
        return true;
    // (An error that the handler makes, or throws, keeps its text: it would be prepared by the same handler, without end.)
    preparingStack = true;
    const bool prepared = host::stackPrepared(*this, toJSValue(o));
    preparingStack = false;
    if (prepared)
        return true;
    if (passes)
        return false;
    clearException();
    return true;
}

/// `stack` of an error that nobody has read, by a cache or by code that has found the accessor: what `getPropertyFrom` and
/// `setProperty` do with it.
NATIVE(lazyStackGet)
{
    UNUSED();
    return getProperty(vm, self, vm.atoms.stack);
}

NATIVE(lazyStackSet)
{
    UNUSED();
    return setProperty(vm, self, vm.atoms.stack, arg(args, argc, 0), true) ? JSValue::undefined() : JSValue::exception();
}

void VM::attachStack(JSObject* o, JSValue made)
{
    // The frames `captureStack` shows from here: when an error was made with them before, their text is there already.
    const std::size_t limit = stackTraceLimit();
    std::size_t top = frameCount();
    // The constructors of the error are not where it was made. (`rest`: those that ran in place of their caller's code, `appendStack`.)
    const JSFunction* const target = isFunction(made) && static_cast<JSFunction*>(asObject(made))->code ? static_cast<JSFunction*>(asObject(made)) : nullptr;
    const JSFunction* rest = target;
    while (rest && top > 0) {
        const JSFunction* const f = constructorAmong(rest, frameBase[top - 1].code);
        if (!f)
            break;
        --top;
        if (f == rest)
            rest = nullptr;
    }
    const std::uint64_t left = rest ? rest->code->rootUid : 0;
    std::size_t n = 0;  // the frames looked at for `limit` shown ones (`captureStack` shows none for `kBuiltin`)
    for (std::size_t shown = 0; n < top && shown < limit; ++n)
        shown += !(frameBase[top - 1 - n].code->flags & CodeBlock::kBuiltin);
    const auto place = [&](std::size_t k) {
        const Frame& f = frameBase[top - 1 - k];
        return f.pc ? std::uint64_t(f.pc - f.code->code.data()) + 1 : 0;
    };
    std::uint64_t hash = limit ^ left << 24;
    for (std::size_t k = 0; k < n; ++k) {
        hash = (hash ^ (std::uint64_t(frameBase[top - 1 - k].code->uid) << 32 ^ place(k))) * base::kGoldenRatio64;
        hash ^= hash >> 32;
    }
    if (stacksSeen.empty())
        stacksSeen.resize(kStacksSeen);
    // (Two places for each: a program that asks what a value is by calls that throw does so at tens of places in turn.)
    std::size_t at = hash % kStacksSeen;
    bool same = false;
    for (const std::size_t to : {std::size_t((hash >> 8) % kStacksSeen), at}) {
        const StackSeen& seen = stacksSeen[to];
        same = !seen.text.isUndefined() && seen.frames.size() == 2 + 2 * n && seen.frames[0] == limit && seen.frames[1] == left;
        for (std::size_t k = 0; same && k < n; ++k)
            same = seen.frames[2 + 2 * k] == frameBase[top - 1 - k].code->uid && seen.frames[3 + 2 * k] == place(k);
        if (same || seen.text.isUndefined())
            at = to;
        if (same)
            break;
    }
    // (Held here: a collection, which any string made may start, drops what was seen.)
    Handle frames = Handle::retained(same ? stacksSeen[at].text : JSValue::undefined());
    if (!same) {
        std::string& lines = stackText();
        appendStack(lines, limit, nullptr, target);
        frames = Handle::adopt(makeString(*this, std::string_view(lines)));
        if (stacksSeen.empty())
            stacksSeen.resize(kStacksSeen);
        StackSeen& now = stacksSeen[at];
        release(now.text);
        now.text = frames.get();
        retain(now.text);
        now.frames.assign(2 + 2 * n, limit);
        now.frames[1] = left;
        for (std::size_t k = 0; k < n; ++k) {
            now.frames[2 + 2 * k] = frameBase[top - 1 - k].code->uid;
            now.frames[3 + 2 * k] = place(k);
        }
    }
    // (A private name, which nothing lists. Not writable: the frames alone, `errorStackGet`.)
    o->putOwn(*this, atoms.errorStack, frames.take(), attr::kConfigurable);
    if (ctx.options.ownErrorStack) {
        retain(lazyStack);
        o->putOwn(*this, atoms.stack, lazyStack, attr::kAccessor | attr::kConfigurable);
    }
}

std::size_t VM::stackTraceLimit()
{
    JSObject* proto = errorProtos[std::size_t(ErrorCode::Exception)];
    const JSValue* ctor = proto ? proto->findOwn(*this, atoms.constructor) : nullptr;
    if (!ctor || !isObject(*ctor))
        return 10;
    const JSValue* limit = asObject(*ctor)->findOwn(*this, atoms.stackTraceLimit);
    if (!limit || !limit->isNumber())
        return 0;
    const double n = limit->asNumber();
    return n != n || n <= 0 ? 0 : n >= 1e6 ? std::size_t(1e6) : std::size_t(n);
}

JSValue VM::makeError(ErrorCode code, std::string_view message)
{
    JSObject* o = newObject(errorProto(code));
    Handle keep = Handle::adopt(toJSValue(o));
    JSValue text = makeString(*this, message);
    value(*this, o, "message", text);
    o->h.cls = std::uint8_t(ObjClass::Error);
    attachStack(o);
    return keep.take();
}

JSValue VM::throwError(ErrorCode code, std::string_view message)
{
    clearException();
    exception = makeError(code, message);
    exceptionCode = code;
    return JSValue::exception();
}

void VM::installBuiltins()
{
    Handle throwTypeError;
    // The two prototypes everything else hangs from.
    JSObject* objectProto = newObject(static_cast<JSObject*>(nullptr), 7);
    setIntrinsic(&protos.object, objectProto);
    release(toJSValue(objectProto));
    // `Function.prototype` is itself a function: it can be called and does nothing.
    JSObject* functionProto = newNativeFunction(
        objectProto, [](VM&, JSValue, const JSValue*, std::uint32_t, void*) -> JSValue { return JSValue::undefined(); }, nullptr,
        nullptr, 0);
    setIntrinsic(&protos.function, functionProto);
    release(toJSValue(functionProto));
    JSObject* globalObject = newObject(objectProto, 15);
    global = globalObject;
    value(*this, globalObject, "globalThis", (retain(toJSValue(global)), toJSValue(global)));
    value(*this, globalObject, "undefined", JSValue::undefined(), 0);
    value(*this, globalObject, "NaN", JSValue::boxDouble(std::nan("")), 0);
    value(*this, globalObject, "Infinity", JSValue::boxDouble(std::numeric_limits<double>::infinity()), 0);

    method(*this, objectProto, "hasOwnProperty", hasOwnProperty, 1);
    method(*this, objectProto, "toString", objectToString, 0);
    method(*this, objectProto, "valueOf", objectValueOf, 0);
    method(*this, objectProto, "isPrototypeOf", isPrototypeOf, 1);
    method(*this, functionProto, "call", functionCall, 1);
    functionCallNative = functionCall;
    boundCallNative = boundCall;
    functionApplyNative = functionApply;
    method(*this, functionProto, "apply", functionApply, 2);
    {
        Key key = internKey(std::string_view("apply"));
        functionApplyFn = *functionProto->findOwn(*this, key);
        retain(functionApplyFn);
        detail::decRef(key);
    }
    method(*this, functionProto, "toString", functionToString, 0);
    method(*this, functionProto, "bind", functionBind, 1);
    {
        // Not writable and not configurable: `instanceof` still takes the short way (`hasInstanceSeen`) until the
        // program gives some object a `Symbol.hasInstance` of its own, which this one does the same as.
        Key fnName = internKey(std::string_view("[Symbol.hasInstance]"));
        JSFunction* f = newNativeFunction(functionProto, functionHasInstance, nullptr, fnName, 1);
        detail::decRef(fnName);
        functionProto->putOwn(*this, atoms.symHasInstance, toJSValue(f), 0);
        hasInstanceSeen = false;
    }
    {
        Key fnName = internKey(std::string_view(""));
        JSFunction* restricted = newNativeFunction(protos.function, functionRestricted, nullptr, fnName, 0);
        detail::decRef(fnName);
        Handle keep = Handle::adopt(toJSValue(restricted));
        for (const char* name : {"caller", "arguments"}) {
            Key key = internKey(std::string_view(name));
            defineAccessor(*this, functionProto, key, toJSValue(restricted), toJSValue(restricted), attr::kConfigurable);
            detail::decRef(key);
        }
        throwTypeError = keep;
    }

    JSFunction* objectCtorFn = constructor(*this, "Object", objectCtor, 1, objectProto);
    method(*this, objectCtorFn, "keys", objectKeys, 1, reinterpret_cast<void*>(0));
    method(*this, objectCtorFn, "values", objectKeys, 1, reinterpret_cast<void*>(1));
    method(*this, objectCtorFn, "entries", objectKeys, 1, reinterpret_cast<void*>(2));
    method(*this, objectCtorFn, "getPrototypeOf", objectGetPrototypeOf, 1);
    method(*this, objectCtorFn, "setPrototypeOf", objectSetPrototypeOf, 2);
    method(*this, objectCtorFn, "create", objectCreate, 2);
    method(*this, objectCtorFn, "defineProperty", objectDefineProperty, 3);
    method(*this, objectCtorFn, "freeze", objectFreeze, 1);
    method(*this, objectCtorFn, "isFrozen", objectIsFrozen, 1);
    method(*this, objectCtorFn, "assign", objectAssign, 2);

    // `Function(...)` and the global `eval`: both compile at run time, in the global scope.
    {
        JSObject* fp = functionProto;
        Key key = internKey(std::string_view("Function"));
        JSFunction* f = newNativeFunction(functionProto, [](VM& vm, JSValue self, const JSValue* args, std::uint32_t argc, void*) -> JSValue {
            if (!vm.ctx.options.runtimeCode)
                return vm.throwError(ErrorCode::EvalError,
                                     "Code generation from strings disallowed for this context");
            String params;
            for (std::uint32_t i = 0; i + 1 < argc; ++i) {
                JSValue p = toStringValue(vm, args[i]);
                if (p.isException())
                    return p;
                if (i)
                    params += u",";
                params += asString(p)->text();
                release(p);
            }
            String body;
            if (argc) {
                JSValue b = toStringValue(vm, args[argc - 1]);
                if (b.isException())
                    return b;
                body = String(asString(b)->text());
                release(b);
            }
            return functionFromParts(vm, self, u"function", params, body);
        }, nullptr, key, 1);
        f->flags |= JSFunction::kConstructor | JSFunction::kLateThis;
        f->materialize(*this);
        retain(toJSValue(fp));
        f->putOwn(*this, atoms.prototype, toJSValue(fp), 0);
        retain(toJSValue(f));
        fp->putOwn(*this, atoms.constructor, toJSValue(f), attr::kWritable | attr::kConfigurable);
        globalObject->putOwn(*this, key, toJSValue(f), attr::kWritable | attr::kConfigurable);
        detail::decRef(key);
        method(*this, globalObject, "eval", [](VM& vm, JSValue, const JSValue* args, std::uint32_t argc, void*) -> JSValue {
            // `SetEvalScope` marks a call that is a direct `eval` of the function running.
            const bool direct = vm.evalCode && vm.frameCount() == vm.evalFrames && (vm.frameTop - 1)->code == vm.evalCode;
            vm.evalCode = nullptr;
            const JSValue x = arg(args, argc, 0);
            if (!isString(x)) {
                retain(x);
                return x;
            }
            if (!vm.ctx.options.runtimeCode)
                return vm.throwError(ErrorCode::EvalError, "Code generation from strings disallowed for this context");
            if (const JSValue literal = evalLiteral(vm, asString(x)->text()); !literal.isHole())
                return literal;
            if (direct)
                return vm.evalDirect(x);
            return vm.evalIndirect(toUtf8(asString(x)->text()));
        }, 1);
    }

    // Errors.
    JSObject* errorProtoObject = newObject(objectProto);
    errorProtos[std::size_t(ErrorCode::Exception)] = errorProtoObject;  // holds the creation count
    value(*this, errorProtoObject, "name", str(*this, "Error"));
    value(*this, errorProtoObject, "message", str(*this, ""));
    method(*this, errorProtoObject, "toString", errorToString, 0);
    if (ctx.options.ownErrorStack) {
        if (!lazyStack.isCell()) {  // (one for all realms)
            JSFunction* const get = newNativeFunction(functionProto, lazyStackGet, nullptr, nullptr, 0);
            JSFunction* const set = newNativeFunction(functionProto, lazyStackSet, nullptr, nullptr, 1);
            lazyStack = JSValue::cell(reinterpret_cast<CellPtr>(newGetterSetter(toJSValue(get), toJSValue(set))));
        }
    } else {
        Key key = internKey(std::string_view("stack"));
        Key getName = internKey(std::string_view("get stack"));
        Key setName = internKey(std::string_view("set stack"));
        Handle getter = Handle::adopt(toJSValue(newNativeFunction(protos.function, errorStackGet, nullptr, getName, 0)));
        Handle setter = Handle::adopt(toJSValue(newNativeFunction(protos.function, errorStackSet, nullptr, setName, 1)));
        defineAccessor(*this, errorProtoObject, key, getter.get(), setter.get(), attr::kConfigurable);
        detail::decRef(key);
        detail::decRef(getName);
        detail::decRef(setName);
    }
    {
        JSFunction* base = constructor(*this, "Error", errorCtor, 1, errorProtoObject);
        method(*this, base, "captureStackTrace", errorCaptureStackTrace, 2);
        value(*this, base, "stackTraceLimit", JSValue::int32(10));
        // `data` is the prototype the constructor makes errors of when called without `new`.
        Rare* r = base->rare();
        r->nativeData = errorProtoObject;
    }
    struct Named
    {
        ErrorCode code;
        const char* name;
    };
    for (Named n : {Named{ErrorCode::TypeError, "TypeError"}, Named{ErrorCode::RangeError, "RangeError"},
                    Named{ErrorCode::ReferenceError, "ReferenceError"}, Named{ErrorCode::SyntaxError, "SyntaxError"},
                    Named{ErrorCode::EvalError, "EvalError"}, Named{ErrorCode::UriError, "URIError"}}) {
        JSObject* p = newObject(errorProtoObject);
        errorProtos[std::size_t(n.code)] = p;
        value(*this, p, "name", str(*this, n.name));
        value(*this, p, "message", str(*this, ""));
        JSFunction* f = constructor(*this, n.name, errorCtor, 1, p);
        f->rare()->nativeData = p;
        // Each constructor inherits from `Error`.
        Key errorKey = internKey(std::string_view("Error"));
        JSValue* base = globalObject->findOwn(*this, errorKey);
        detail::decRef(errorKey);
        if (base)
            f->setProto(*this, asObject(*base));
    }
    errorProtos[std::size_t(ErrorCode::StackOverflow)] = errorProtos[std::size_t(ErrorCode::RangeError)];
    retain(toJSValue(errorProtos[std::size_t(ErrorCode::RangeError)]));
    errorProtos[std::size_t(ErrorCode::InternalError)] = errorProtoObject;
    retain(toJSValue(errorProtoObject));
    // InternalError and AggregateError: classes of their own that inherit from Error.
    for (const char* extra : {"InternalError", "AggregateError"}) {
        JSObject* p = newObject(errorProtoObject);
        Handle protoKeep = Handle::adopt(toJSValue(p));
        value(*this, p, "name", str(*this, extra));
        value(*this, p, "message", str(*this, ""));
        const bool aggregate = extra[0] == 'A';
        JSFunction* f = constructor(*this, extra, aggregate ? aggregateErrorCtor : errorCtor, aggregate ? 2 : 1, p);
        f->rare()->nativeData = p;
        Key errorKey = internKey(std::string_view("Error"));
        JSValue* base = globalObject->findOwn(*this, errorKey);
        detail::decRef(errorKey);
        if (base)
            f->setProto(*this, asObject(*base));
    }

    // Array.
    JSArray* arrayProtoObject = newArray(objectProto);
    // (No room: its first element comes through `JSArray::reserve`, which tells the code that rests on there being none.)
    arrayProtoObject->capacity = 0;
    setIntrinsic(&protos.array, arrayProtoObject);
    release(toJSValue(arrayProtoObject));
    JSObject* ap = arrayProtoObject;
    JSFunction* arrayCtorFn = constructor(*this, "Array", arrayCtor, 1, ap);
    arrayConstructor = toJSValue(arrayCtorFn);
    retain(arrayConstructor);
    method(*this, arrayCtorFn, "isArray", arrayIsArray, 1);
    method(*this, ap, "push", arrayPush, 1);
    method(*this, ap, "pop", arrayPop, 0);
    method(*this, ap, "shift", arrayShift, 0);
    method(*this, ap, "unshift", arrayUnshift, 1);
    method(*this, ap, "join", arrayJoin, 1);
    method(*this, ap, "toString", arrayToString, 0);
    method(*this, ap, "slice", arraySlice, 2);
    method(*this, ap, "splice", arraySplice, 2);
    method(*this, ap, "concat", arrayConcat, 1);
    method(*this, ap, "reverse", arrayReverse, 0);
    method(*this, ap, "copyWithin", arrayCopyWithin, 2);
    method(*this, ap, "fill", arrayFill, 1);
    method(*this, ap, "sort", arraySort, 1);
    {
        // Array.prototype[Symbol.unscopables]: the names `with` does not take from an array.
        JSObject* un = newObject(static_cast<JSObject*>(nullptr), 7);
        for (const char* name : {"at", "copyWithin", "entries", "fill", "find", "findIndex", "findLast", "findLastIndex", "flat",
                                 "flatMap", "includes", "keys", "toReversed", "toSorted", "toSpliced", "values"}) {
            Key k = internKey(std::string_view(name));
            un->putOwn(*this, k, JSValue::boolean(true), attr::kDefault);
            detail::decRef(k);
        }
        ap->putOwn(*this, atoms.symUnscopables, toJSValue(un), attr::kConfigurable);
    }

    // String.
    JSObject* sp = newObject(objectProto);
    setIntrinsic(&protos.string, sp);
    release(toJSValue(sp));
    JSFunction* stringCtorFn = constructor(*this, "String", stringCtor, 1, sp);
    stringCtorFn->flags |= JSFunction::kTame;
    method(*this, stringCtorFn, "fromCharCode", stringFromCharCode, 1);
    method(*this, sp, "charAt", stringCharAt, 1)->flags |= JSFunction::kTame;
    method(*this, sp, "charCodeAt", stringCharAt, 1, reinterpret_cast<void*>(1))->flags |= JSFunction::kTame;
    method(*this, sp, "indexOf", stringIndexOf, 1, reinterpret_cast<void*>(0))->flags |= JSFunction::kTame;
    method(*this, sp, "lastIndexOf", stringIndexOf, 1, reinterpret_cast<void*>(1))->flags |= JSFunction::kTame;
    method(*this, sp, "includes", stringIndexOf, 1, reinterpret_cast<void*>(2))->flags |= JSFunction::kTame;
    method(*this, sp, "startsWith", stringIndexOf, 1, reinterpret_cast<void*>(3))->flags |= JSFunction::kTame;
    method(*this, sp, "endsWith", stringIndexOf, 1, reinterpret_cast<void*>(4))->flags |= JSFunction::kTame;
    method(*this, sp, "slice", stringSlice, 2, reinterpret_cast<void*>(0))->flags |= JSFunction::kTame;
    method(*this, sp, "substring", stringSlice, 2, reinterpret_cast<void*>(1))->flags |= JSFunction::kTame;
    method(*this, sp, "substr", stringSlice, 2, reinterpret_cast<void*>(2))->flags |= JSFunction::kTame;
    method(*this, sp, "toLowerCase", stringCase, 0, nullptr)->flags |= JSFunction::kTame;
    method(*this, sp, "toUpperCase", stringCase, 0, reinterpret_cast<void*>(1))->flags |= JSFunction::kTame;
    method(*this, sp, "trim", stringTrim, 0, reinterpret_cast<void*>(0))->flags |= JSFunction::kTame;
    method(*this, sp, "trimStart", stringTrim, 0, reinterpret_cast<void*>(1))->flags |= JSFunction::kTame;
    method(*this, sp, "trimEnd", stringTrim, 0, reinterpret_cast<void*>(2))->flags |= JSFunction::kTame;
    method(*this, sp, "split", stringSplit, 2);
    method(*this, sp, "repeat", stringRepeat, 1)->flags |= JSFunction::kTame;
    method(*this, sp, "padStart", stringPad, 1, reinterpret_cast<void*>(1))->flags |= JSFunction::kTame;
    method(*this, sp, "padEnd", stringPad, 1, nullptr)->flags |= JSFunction::kTame;
    method(*this, sp, "replace", stringReplace, 2, nullptr);
    method(*this, sp, "replaceAll", stringReplace, 2, reinterpret_cast<void*>(1));
    method(*this, sp, "concat", stringConcat, 1)->flags |= JSFunction::kTame;
    method(*this, sp, "localeCompare", stringLocaleCompare, 1);  // (not tame: where a collator has to say, intl.js runs)
    method(*this, sp, "toString", stringToString, 0)->flags |= JSFunction::kTame;
    method(*this, sp, "valueOf", stringToString, 0)->flags |= JSFunction::kTame;

    // Number and Boolean.
    JSObject* np = newObject(objectProto);
    setIntrinsic(&protos.number, np);
    release(toJSValue(np));
    JSFunction* numberCtorFn = constructor(*this, "Number", numberCtor, 1, np);
    numberCtorFn->flags |= JSFunction::kTame;
    method(*this, numberCtorFn, "isInteger", numberIs, 1, reinterpret_cast<void*>(0))->flags |= JSFunction::kLeaf;
    method(*this, numberCtorFn, "isNaN", numberIs, 1, reinterpret_cast<void*>(1))->flags |= JSFunction::kLeaf;
    method(*this, numberCtorFn, "isFinite", numberIs, 1, reinterpret_cast<void*>(2))->flags |= JSFunction::kLeaf;
    method(*this, numberCtorFn, "isSafeInteger", numberIs, 1, reinterpret_cast<void*>(3))->flags |= JSFunction::kLeaf;
    value(*this, numberCtorFn, "MAX_SAFE_INTEGER", JSValue::boxNumber(9007199254740991.0), 0);
    value(*this, numberCtorFn, "MIN_SAFE_INTEGER", JSValue::boxNumber(-9007199254740991.0), 0);
    value(*this, numberCtorFn, "MAX_VALUE", JSValue::boxDouble(std::numeric_limits<double>::max()), 0);
    value(*this, numberCtorFn, "MIN_VALUE", JSValue::boxDouble(5e-324), 0);
    value(*this, numberCtorFn, "EPSILON", JSValue::boxDouble(std::numeric_limits<double>::epsilon()), 0);
    value(*this, numberCtorFn, "POSITIVE_INFINITY", JSValue::boxDouble(std::numeric_limits<double>::infinity()), 0);
    value(*this, numberCtorFn, "NEGATIVE_INFINITY", JSValue::boxDouble(-std::numeric_limits<double>::infinity()), 0);
    value(*this, numberCtorFn, "NaN", JSValue::boxDouble(std::nan("")), 0);
    method(*this, np, "toString", numberToString, 1)->flags |= JSFunction::kTame;
    method(*this, np, "toLocaleString", numberToLocaleString, 0);
    method(*this, np, "toFixed", numberToFixed, 1)->flags |= JSFunction::kTame;
    method(*this, np, "valueOf", numberValueOf, 0);
    JSObject* bp = newObject(objectProto);
    setIntrinsic(&protos.boolean, bp);
    release(toJSValue(bp));
    constructor(*this, "Boolean", booleanCtor, 1, bp);
    method(*this, bp, "toString", booleanToString, 0);
    method(*this, bp, "valueOf", [](VM& vm, JSValue self, const JSValue*, std::uint32_t, void*) -> JSValue {
        self = unwrapped(self, ObjClass::Boolean);
        if (!self.isBool())
            return vm.throwError(ErrorCode::TypeError, "Boolean.prototype.valueOf requires that 'this' be a Boolean");
        return self;
    }, 0);

    // JSON.
    {
        JSObject* json = newObject(objectProto);
        Key key = internKey(std::string_view("JSON"));
        retain(toJSValue(json));
        globalObject->putOwn(*this, key, toJSValue(json), attr::kWritable | attr::kConfigurable);
        detail::decRef(key);
        method(*this, json, "stringify", jsonStringify, 3);
        method(*this, json, "parse", jsonParse, 2);
        method(*this, json, "rawJSON", jsonRawJson, 1);
        method(*this, json, "isRawJSON", jsonIsRawJson, 1);
        release(toJSValue(json));
    }
    // Math.
    JSObject* math = newObject(objectProto);
    {
        Key key = internKey(std::string_view("Math"));
        retain(toJSValue(math));
        globalObject->putOwn(*this, key, toJSValue(math), attr::kWritable | attr::kConfigurable);
        detail::decRef(key);
    }
    struct Unary
    {
        const char* name;
        double (SCRIPT_JIT_ABI* fn)(double);
    };
    for (Unary u : {Unary{"floor", mathFloor}, Unary{"ceil", mathCeil}, Unary{"round", mathRound}, Unary{"trunc", mathTrunc},
                    Unary{"abs", mathAbs}, Unary{"sqrt", mathSqrt}, Unary{"sin", mathSin}, Unary{"cos", mathCos},
                    Unary{"tan", mathTan}, Unary{"atan", mathAtan}, Unary{"exp", mathExp}, Unary{"log", mathLog},
                    Unary{"log2", mathLog2}, Unary{"log10", mathLog10}, Unary{"cbrt", mathCbrt}, Unary{"sign", mathSign}})
        method(*this, math, u.name, mathUnary, 1, reinterpret_cast<void*>(u.fn));
    method(*this, math, "max", mathMinMax, 2, reinterpret_cast<void*>(1));
    method(*this, math, "min", mathMinMax, 2, nullptr);
    method(*this, math, "pow", mathPow, 2);
    method(*this, math, "atan2", mathAtan2, 2);
    method(*this, math, "random", mathRandom, 0)->flags |= JSFunction::kLeaf;
    method(*this, math, "hypot", mathHypot, 2);
    method(*this, math, "imul", mathImul, 2);
    value(*this, math, "PI", JSValue::boxDouble(3.141592653589793), 0);
    value(*this, math, "E", JSValue::boxDouble(2.718281828459045), 0);
    value(*this, math, "LN2", JSValue::boxDouble(0.6931471805599453), 0);
    value(*this, math, "LN10", JSValue::boxDouble(2.302585092994046), 0);
    value(*this, math, "SQRT2", JSValue::boxDouble(1.4142135623730951), 0);
    release(toJSValue(math));

    // console, print, and the number parsers.
    JSObject* console = newObject(objectProto);
    {
        Key key = internKey(std::string_view("console"));
        retain(toJSValue(console));
        globalObject->putOwn(*this, key, toJSValue(console), attr::kWritable | attr::kConfigurable);
        detail::decRef(key);
    }
    method(*this, console, "log", consoleLog, 0);
    method(*this, console, "info", consoleLog, 0);
    method(*this, console, "debug", consoleLog, 0);
    method(*this, console, "error", consoleLog, 0, reinterpret_cast<void*>(1));
    method(*this, console, "warn", consoleLog, 0, reinterpret_cast<void*>(1));
    method(*this, console, "assert", consoleAssert, 0);
    release(toJSValue(console));
    method(*this, globalObject, "print", consoleLog, 0);
    {
        // The clock of `performance`; `Date` is installed with the rest at the end.
        JSObject* performance = newObject(objectProto);
        method(*this, performance, "now", performanceNow, 0)->flags |= JSFunction::kLeaf;
        Key key = internKey(std::string_view("performance"));
        globalObject->putOwn(*this, key, toJSValue(performance), attr::kWritable | attr::kConfigurable);
        detail::decRef(key);
    }
    JSFunction* pi = method(*this, globalObject, "parseInt", parseIntImpl, 2);
    JSFunction* pf = method(*this, globalObject, "parseFloat", parseFloatImpl, 1);
    method(*this, globalObject, "isNaN", isNaNImpl, 1)->flags |= JSFunction::kTame;
    method(*this, globalObject, "isFinite", isFiniteImpl, 1)->flags |= JSFunction::kTame;
    pi->flags |= JSFunction::kTame;
    pf->flags |= JSFunction::kTame;
    value(*this, numberCtorFn, "parseInt", (retain(toJSValue(pi)), toJSValue(pi)));
    value(*this, numberCtorFn, "parseFloat", (retain(toJSValue(pf)), toJSValue(pf)));
    installSymbolAndIterators(*this);
    installMore(*this);
    installCollections(*this);
    installRegExp(*this);
    installPromise(*this);
    installDate(*this);
    installTypedArrays(*this);
    installProxy(*this);
    installShadowRealm(*this);
    installExtras(*this);
    installScriptBuiltins(*this);
    installDisposables(*this);
    installIteratorHelpers(*this);
    installAtomics(*this);
    {
        // %ThrowTypeError%: frozen, and the `callee` of the arguments object of a function that is not sloppy.
        JSObject* thrower = asObject(throwTypeError.get());
        bi::setIntegrity(*this, thrower, true);
        defineAccessor(*this, protos.arguments, atoms.callee, toJSValue(thrower), toJSValue(thrower), 0);
    }
#if SCRIPT_INTL
    installIntl(*this);
#endif
#if SCRIPT_TEMPORAL
    installTemporal(*this);
#endif
    noNext = toJSValue(newObject(static_cast<JSObject*>(nullptr)));
    // (Compiled code takes the methods of strings for constants: watched before a cache has seen the prototype.)
    watchMethod(protos.string, protos.string);
}

namespace bi {
JSValue defineOrdinary(VM& vm, JSObject* o, Key key, const PropDesc& desc, bool* rejected)
{
    std::uint32_t index;
    if (o->cls() != ObjClass::Arguments || !arrayIndexOf(key, &index) || index > 30 || !(static_cast<JSArray*>(o)->site >> index & 1u))
        return defineOrdinaryImpl(vm, o, key, desc, rejected);
    // An element of an arguments object that maps a parameter. The mapping ends when the property becomes an accessor
    // or read-only, and at no other change (the steps below end it at each change of an attribute: it is put back).
    const JSValue r = defineOrdinaryImpl(vm, o, key, desc, rejected);
    if (o->cls() != ObjClass::Arguments)
        return r;
    auto* a = static_cast<JSArray*>(o);
    const bool ends = !r.isException() && (desc.isAccessor() || (desc.hasWritable && !desc.writable));
    if (!(a->site >> index & 1u) && (!ends || desc.hasValue)) {
        vm.forgetSavedArgument(a, index);
        a->site |= 1u << index;
    }
    if (ends)
        vm.unmapArgument(a, index);  // (the parameter keeps the value the property has now)
    return r;
}
bool readPropertyDescriptor(VM& vm, JSObject* d, PropDesc* out)
{
    return readPropDesc(vm, d, out);
}
}  // namespace bi

void noteApply(VM& vm, JSValue self) noexcept { noteApplied(vm, self); }

FastNative mathPowNative() noexcept
{
    return mathPow;
}

FastNative mathAtan2Native() noexcept
{
    return mathAtan2;
}

FastNative mathHypotNative() noexcept
{
    return mathHypot;
}

SCRIPT_JIT_ABI double mathAtan2Of(double y, double x) noexcept
{
    return std::atan2(y, x);
}

SCRIPT_JIT_ABI double mathHypotOf(double x, double y) noexcept
{
    const double mag[2] = {std::fabs(x), std::fabs(y)};
    if (mag[0] == HUGE_VAL || mag[1] == HUGE_VAL)
        return HUGE_VAL;
    if (x != x || y != y)
        return std::numeric_limits<double>::quiet_NaN();
    return hypotOf(mag, 2, mag[0] > mag[1] ? mag[0] : mag[1]);
}

FastNative arrayIsArrayNative() noexcept
{
    return arrayIsArray;
}

FastNative hasOwnPropertyNative() noexcept
{
    return hasOwnProperty;
}

/// `o.hasOwnProperty(k)` from the optimizing tier, as the native's own first test answers it: an object whose own
/// properties are all in its shape or dictionary, and a name that is a key already. Anything else is the exception
/// marker, and the code leaves for the native before anything has happened. Makes nothing, runs no script.
extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmSsaHasOwn(VM* vm, std::uint64_t self, std::uint64_t key) noexcept
{
    const JSValue o = JSValue::raw(self), k = JSValue::raw(key);
    if (!isObject(o))
        return JSValue::exception().bits;
    JSObject* obj = asObject(o);
    if (obj->cls() == ObjClass::Array && k.isInt32() && k.asInt32() >= 0) {
        const auto* const a = static_cast<const JSArray*>(obj);
        const std::uint32_t at = std::uint32_t(k.asInt32());
        if (at >= a->length || !a->holeAt(at))
            return JSValue::boolean(at < a->length).bits;
        // (An element with attributes of its own is a property by name.)
        return a->isDictionary(*vm) || a->shapeOf(*vm)->count ? JSValue::exception().bits : JSValue::boolean(false).bits;
    }
    if (!isString(k) && !isSymbol(k))
        return JSValue::exception().bits;
    if (hasElems(obj) || obj->cls() == ObjClass::String || obj->cls() == ObjClass::TypedArray || proxyOf(obj))
        return JSValue::exception().bits;
    if (isString(k) && !asString(k)->interned) {
        try {
            StringCell* const name = vm->ctx.findInterned(asString(k)->text());
            return name ? scriptVmSsaHasOwn(vm, self, JSValue::cell(name).bits) : JSValue::boolean(false).bits;
        } catch (...) {
            return JSValue::exception().bits;
        }
    }
    // (What reads of the name have learned says where objects of this shape have it. It learns no name that is an index, and not
    // `length`.)
    if (vm->megaRead && k.asCell() != vm->atoms.length && !(isString(k) && startsAsIndex(k.asCell()))) {
        if (const MegaEntry* const e = vm->megaOf(obj->h.shape, k.asCell())) {
            if (e->holder || (e->index < VM::kMegaValue && !e->getter))
                return JSValue::boolean(!e->holder).bits;
        } else {
            megaLearnAgain(*vm, obj, k.asCell());
        }
    }
    if (obj->cls() == ObjClass::Plain) {
        VM::OwnName& known = vm->ownNames[VM::megaReadSlot(obj->h.shape, k.asCell()) % std::size(vm->ownNames)];
        if (known.key != k.asCell() || known.shape != obj->h.shape) {
            if (obj->isDictionary(*vm))
                return JSValue::boolean(obj->findOwn(*vm, k.asCell()) != nullptr).bits;
            known = VM::OwnName{k.asCell(), obj->h.shape, obj->findOwn(*vm, k.asCell()) != nullptr};
        }
        return JSValue::boolean(known.own).bits;
    }
    try {
        return JSValue::boolean(obj->findOwn(*vm, k.asCell()) != nullptr).bits;
    } catch (...) {
        return JSValue::exception().bits;
    }
}

FastNative objectCreateNative() noexcept { return objectCreate; }
FastNative objectNative() noexcept
{
    return objectCtor;
}

FastNative objectKeysNative() noexcept
{
    return objectKeys;
}

FastNative numberIsNative() noexcept
{
    return numberIs;
}

FastNative mathUnaryNative() noexcept
{
    return mathUnary;
}

FastNative mathRandomNative() noexcept
{
    return mathRandom;
}

std::uint64_t* mathRandomState() noexcept
{
    return &randomState;
}

MathOp mathOp(FastNative native, const void* data) noexcept
{
    if (native == mathMinMax)
        return data ? MathOp::Max : MathOp::Min;
    if (native == mathImul)
        return MathOp::Imul;
    if (native != mathUnary)
        return MathOp::None;
    const auto fn = reinterpret_cast<double (SCRIPT_JIT_ABI*)(double)>(const_cast<void*>(data));
    return fn == mathFloor         ? MathOp::Floor
           : fn == mathCeil        ? MathOp::Ceil
           : fn == mathTrunc       ? MathOp::Trunc
           : fn == mathRound       ? MathOp::Round
           : fn == mathSqrt        ? MathOp::Sqrt
           : fn == mathAbs         ? MathOp::Abs
           : fn == bi::mathFround  ? MathOp::Fround
           : fn == bi::mathClz32       ? MathOp::Clz32
                                   : MathOp::Unary;
}

int tameAnswers(JSFunction* f) noexcept
{
    const FastNative n = f->rare()->native;
    if (n == stringCtor || n == stringSlice || n == stringCase || n == stringTrim || n == stringRepeat || n == stringPad || n == stringConcat ||
        n == stringToString || n == numberToString || n == numberToFixed)
        return 1;
    return n == isNaNImpl || n == isFiniteImpl ? 2 : n == parseIntImpl || n == parseFloatImpl || n == numberCtor ? 3 : 0;
}
bool globalIsFinite(JSFunction* f) noexcept { return f->rare()->native == isFiniteImpl; }
FastNative stringCharNative() noexcept
{
    return stringCharAt;
}

FastNative stringCompareNative() noexcept
{
    return stringLocaleCompare;
}
bool localeByUnits() noexcept { return !bi::intlLoaded(); }
bool localeOrder(JSValue a, JSValue b, int* order) noexcept
{
    if (!localeByUnits())
        return compareLetters(a, b, order);
    *order = compareStrings(a, b);
    return true;
}

JSValue stringSearchQuick(JSValue self, JSValue needle, JSValue from, int how)
{
    return searchString(self, needle, from.isInt32(), from.isInt32() ? from.asInt32() : 0, how);
}

FastNative stringIndexOfNative() noexcept
{
    return stringIndexOf;
}

FastNative stringSliceNative() noexcept
{
    return stringSlice;
}

FastNative parseIntNative() noexcept
{
    return parseIntImpl;
}

FastNative objectCtorNative() noexcept
{
    return objectCtor;
}
FastNative arrayPushNative() noexcept
{
    return arrayPush;
}

FastNative arrayPopNative() noexcept
{
    return arrayPop;
}

/// `String` (`of`), or `Number.prototype.toString`.
FastNative numberCtorNative() noexcept { return numberCtor; }
FastNative booleanCtorNative() noexcept { return booleanCtor; }
FastNative numberTextNative(bool of) noexcept
{
    return of ? stringCtor : numberToString;
}

FastNative stringFromCharCodeNative() noexcept
{
    return stringFromCharCode;
}

}  // namespace vm
}  // namespace internal
}  // namespace script
