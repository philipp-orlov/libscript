// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Property access through the prototype chain: the slow paths every inline cache falls back on.
#include "script/internal/ecmascript/numconv.hpp"
#include "script/internal/ecmascript/object.hpp"
#include "script/internal/vm/census.hpp"
#include "script/internal/vm/convert.hpp"
#include "script/internal/vm/object.hpp"
#include "script/internal/vm/typed.hpp"

namespace script {
namespace internal {
namespace vm {

namespace {

bool isOldKind(JSValue v, detail::CellKind k) noexcept
{
    return v.isCell() && !isVmCell(v.asCell()) && v.asCell()->kind == k;
}

JSValue number(std::uint32_t n) noexcept
{
    return n <= 0x7FFFFFFFu ? JSValue::int32(std::int32_t(n)) : JSValue::boxDouble(double(n));
}

}  // namespace

JSValue callAccessor(VM& vm, JSValue fn, JSValue self, const JSValue* args, std::uint32_t argc)
{
    if (!vm.callHook)
        return vm.throwError(ErrorCode::TypeError, "no function can be called: the interpreter is not running");
    // The accessor may delete or replace the property that holds it.
    retain(fn);
    const JSValue result = vm.callLight(fn, self, args, argc);
    release(fn);
    return result;
}

namespace {

/// Where a read on `base` starts: the object itself, or the prototype its primitive reads through (null: nothing).
bool readStart(VM& vm, JSValue base, JSObject** start, Key key, JSValue* direct)
{
    if (isObject(base)) {
        *start = asObject(base);
        return false;
    }
    *start = nullptr;
    if (base.isNumber())
        *start = vm.protos.number;
    else if (base.isBool())
        *start = vm.protos.boolean;
    else if (isOldKind(base, detail::CellKind::String)) {
        *start = vm.protos.string;
        auto* s = static_cast<StringCell*>(base.asCell());
        std::uint32_t index;
        if (key == vm.atoms.length) {
            *direct = number(s->length);
            return true;
        }
        if (arrayIndexOf(key, &index) && index < s->length) {
            Value one = vm.ctx.str(s->text().substr(index, 1));
            *direct = fromValue(vm, one);
            return true;
        }
    } else if (isOldKind(base, detail::CellKind::Symbol))
        *start = vm.protos.symbol;
    else if (isOldKind(base, detail::CellKind::BigInt))
        *start = vm.protos.bigint;
    return false;
}

}  // namespace

namespace bi {
int objSet(VM& vm, JSObject* o, Key key, JSValue value, JSValue receiver);
}

bool arrayIndexOf(Key key, std::uint32_t* index) noexcept
{
    if (key->kind != detail::CellKind::String)
        return false;
    const StringView text = static_cast<StringCell*>(key)->text();
    if (text.empty() || text.size() > 10)
        return false;
    if (text[0] == u'0')
        return text.size() == 1 && ((*index = 0), true);
    std::uint64_t n = 0;
    for (Char c : text) {
        if (c < u'0' || c > u'9')
            return false;
        n = n * 10 + (c - u'0');
    }
    if (n >= 0xFFFFFFFFull)
        return false;
    *index = std::uint32_t(n);
    return true;
}

bool canonicalNumericIndex(Key key, double* out) noexcept
{
    if (key->kind != detail::CellKind::String)
        return false;
    const StringView text = static_cast<StringCell*>(key)->text();
    if (text.empty())
        return false;
    const Char c = text[0];
    if (!((c >= u'0' && c <= u'9') || c == u'-' || c == u'I' || c == u'N'))
        return false;
    if (text == u"-0") {
        *out = -0.0;
        return true;
    }
    // The text of a number has no more than 24 units, of digits, a point, an exponent and signs, or is an infinity or
    // NaN: anything else (an identifier with digits first) is no index, with no number made of it.
    if (text.size() > 24)
        return false;
    if (c != u'I' && c != u'N' && !(c == u'-' && text.size() > 1 && text[1] == u'I')) {
        bool digits = true;
        for (const Char u : text) {
            if (!((u >= u'0' && u <= u'9') || u == u'.' || u == u'e' || u == u'+' || u == u'-'))
                return false;
            digits = digits && u >= u'0' && u <= u'9';
        }
        // Digits only, 15 at most: a whole number that a double holds as it is, and its text is those digits when no
        // zero is in front.
        if (digits && text.size() <= 15) {
            if (c == u'0' && text.size() > 1)
                return false;
            std::uint64_t n = 0;
            for (const Char u : text)
                n = n * 10 + std::uint64_t(u - u'0');
            *out = double(n);
            return true;
        }
    }
    const double n = ecmascript::stringToNumber(text);
    if (StringView(numberToString(n)) != text)
        return false;
    *out = n;
    return true;
}

bool validTypedIndex(const JSTypedArray* t, double n) noexcept
{
    return n == std::trunc(n) && !(n == 0 && std::signbit(n)) && n >= 0 && n < double(t->length);
}

/// Whether an object of the chain from `start` can have a property named by an index, by what the shapes say.
static bool chainNamesIndexes(VM& vm, JSObject* start) noexcept
{
    for (JSObject* o = start; o; o = o->proto(vm))
        if (o->shapeOf(vm)->flags & (Shape::kIndexNames | Shape::kDictionary))
            return true;
    return false;
}

bool readAbsentIndex(VM& vm, JSObject* start, std::uint32_t index, JSValue* out, bool* found)
{
    if (index == 0xFFFFFFFFu)
        return false;
    // (Most: plain objects without such a name, all the way up.)
    const JSObject* o = start;
    while (o && o->cls() == ObjClass::Plain && !(o->shapeOf(vm)->flags & (Shape::kIndexNames | Shape::kDictionary)))
        o = o->proto(vm);
    if (found)
        *found = o != nullptr;
    if (!o) {
        *out = JSValue::undefined();
        return true;
    }
    const bool named = chainNamesIndexes(vm, start);
    // A name that is in the table may be some object's own property: the ordinary read finds it.
    if (named && index < VM::kIndexKeys) {
        const Key* chunk = index < VM::kSmallIndexKeys ? vm.smallIndexKeys : vm.indexKeyChunks[index / VM::kSmallIndexKeys];
        if (chunk && chunk[index % VM::kSmallIndexKeys])
            return false;
    }
    // Five digits or more, and no such name anywhere: nothing to look up.
    if (named && (index < 10000 || vm.ctx.stringTable.bigIndexNames() != 0)) {
        if (const JSValue n = JSValue::boxNumber(double(index)); !vm.numberNames.empty() && vm.numberNameOf(n).bits == n.bits)
            return false;
        Char text[10];
        Char* p = text + 10;
        std::uint32_t n = index;
        do {
            *--p = Char(u'0' + n % 10);
            n /= 10;
        } while (n);
        if (vm.ctx.findInterned(StringView(p, std::size_t(text + 10 - p))))
            return false;
    }
    // Not a name anywhere: only what holds elements by index (as `getPropertyFrom` reads them) can have it.
    for (JSObject* o = start; o; o = o->proto(vm)) {
        if (proxyOf(o))
            return false;
        if (o->cls() == ObjClass::TypedArray) {
            auto* t = static_cast<JSTypedArray*>(o);
            *out = validTypedIndex(t, double(index)) ? typedGet(vm, t, index) : JSValue::undefined();
            if (found)
                *found = validTypedIndex(t, double(index));
            return true;
        }
        if (o->cls() == ObjClass::String) {
            JSValue s = unwrapped(toJSValue(o), ObjClass::String);
            if (isString(s) && index < asString(s)->length) {
                *out = makeString(vm, asString(s)->text().substr(index, 1));
                return true;
            }
        }
        if (hasElems(o)) {
            const JSValue v = static_cast<JSArray*>(o)->at(index);
            if (!v.isHole()) {
                retain(v);
                *out = v;
                return true;
            }
        }
    }
    *out = JSValue::undefined();
    if (found)
        *found = false;
    return true;
}

JSValue getPropertyFrom(VM& vm, JSObject* start, JSValue receiver, Key key)
{
    for (JSObject* o = start; o; o = o->proto(vm)) {
        if (proxyOf(o))
            return proxyGet(vm, o, key, receiver);
        if (o->cls() == ObjClass::TypedArray) {
            auto* t = static_cast<JSTypedArray*>(o);
            double n;
            if (canonicalNumericIndex(key, &n))
                return validTypedIndex(t, n) ? typedGet(vm, t, std::uint32_t(n)) : JSValue::undefined();
        }
        if (o->cls() == ObjClass::String) {
            JSValue text = unwrapped(toJSValue(o), ObjClass::String);
            if (isString(text)) {
                std::uint32_t index;
                if (key == vm.atoms.length)
                    return number(asString(text)->length);
                if (arrayIndexOf(key, &index) && index < asString(text)->length)
                    return makeString(vm, asString(text)->text().substr(index, 1));
            }
        }
        if (hasElems(o)) {
            auto* a = static_cast<JSArray*>(o);
            if (key == vm.atoms.length)
                return number(a->length);
            std::uint32_t index;
            if (arrayIndexOf(key, &index)) {
                const JSValue v = a->at(index);
                if (!v.isHole()) {
                    retain(v);
                    return v;
                }
            }
        }
        std::uint8_t attrs;
        JSValue* slot = o->findOwn(vm, key, &attrs);
        if (!slot)
            continue;
        if (attrs & attr::kAccessor) {
            const auto* gs = reinterpret_cast<const GetterSetter*>(slot->asCell());
            if (gs->getter.isUndefined())
                return JSValue::undefined();
            if (vm.stackIsLazy(slot)) {
                // (Here, where the error is known: the receiver may be a proxy, or anything.)
                return vm.finishStack(o, true) ? getPropertyFrom(vm, o, receiver, key) : JSValue::exception();
            }
            return callAccessor(vm, gs->getter, receiver, nullptr, 0);
        }
        retain(*slot);
        return *slot;
    }
    return JSValue::undefined();
}

std::string nullishReadMessage(JSValue base, JSValue key)
{
    std::string what;
    if (key.isInt32())
        what = std::to_string(key.asInt32());
    else if (key.isNumber())
        what = toUtf8(numberToString(key.asNumber()));
    else if (key.isCell() && !isVmCell(key.asCell()) && key.asCell()->kind == detail::CellKind::String)
        what = toUtf8(static_cast<StringCell*>(key.asCell())->text());
    else if (key.isCell() && !isVmCell(key.asCell()) && key.asCell()->kind == detail::CellKind::Symbol)
        what = "Symbol(" + toUtf8(static_cast<const ecmascript::SymbolCell*>(key.asCell())->description) + ")";
    return "Cannot read properties of " + std::string(base.isNull() ? "null" : "undefined") +
           (what.empty() ? std::string() : " (reading '" + what + "')");
}

/// "undefined is not an object (evaluating 'a.f.g')", as JavaScriptCore words a read of `key` from null or undefined,
/// when the source of the running instruction shows the expression (from its object's start to `.key`); else empty.
std::string evaluatingMessage(VM& vm, JSValue base, Key key)
{
    if (vm.frameTop == vm.frameBase)
        return {};
    const Frame& f = vm.frameTop[-1];
    if (!f.pc || !f.code || f.code->code.empty())
        return {};
    const std::size_t at = std::size_t(f.pc - f.code->code.data());
    const std::size_t start = sourceOffsetAt(f.code, at ? at - 1 : 0);
    // (a symbol is a key too: its read is worded by `nullishReadMessage`)
    if (start == std::string::npos || !key || isVmCell(key) || key->kind != detail::CellKind::String)
        return {};
    const std::string name = toUtf8(static_cast<StringCell*>(key)->text());
    const std::string_view s = *f.code->source;
    auto ident = [](unsigned char c) { return std::isalnum(c) || c == '_' || c == '$' || c >= 0x80; };
    // A method's read is placed at the method's name: back to where its object starts.
    std::size_t begin = start;
    while (begin > 1 && s[begin - 1] == '.') {
        std::size_t k = begin - 1;
        while (k > 0 && ident(static_cast<unsigned char>(s[k - 1])))
            --k;
        if (k == begin - 1)
            break;
        begin = k;
    }
    std::size_t i = begin;
    while (i < s.size() && i < begin + 512) {
        std::size_t j = i;
        while (j < s.size() && ident(static_cast<unsigned char>(s[j])))
            ++j;
        if (j == i)
            return {};
        if (i > begin && s.compare(i, j - i, name) == 0 && (s[i - 1] == '.'))
            return std::string(base.isNull() ? "null" : "undefined") + " is not an object (evaluating '" + std::string(s.substr(begin, j - begin)) + "')";
        if (j < s.size() && s[j] == '.')
            i = j + 1;
        else if (j + 1 < s.size() && s[j] == '?' && s[j + 1] == '.')
            i = j + 2;
        else
            return {};
    }
    return {};
}

JSValue getProperty(VM& vm, JSValue base, Key key)
{
    if (base.isNullish()) {
        SCRIPT_VM_CENSUS(ThrowCount);
        std::string message = evaluatingMessage(vm, base, key);
        if (message.empty())
            message = nullishReadMessage(base, JSValue::cell(key));
        return vm.throwError(ErrorCode::TypeError, message);
    }
    JSObject* o;
    JSValue direct = JSValue::undefined();
    if (readStart(vm, base, &o, key, &direct)) {
        return direct;
    }
    return getPropertyFrom(vm, o, base, key);
}

bool hasProperty(VM& vm, JSValue base, Key key)
{
    JSObject* o;
    JSValue direct = JSValue::undefined();
    if (!isObject(base)) {
        // `in` is for objects; a primitive is the caller's TypeError.
        vm.throwError(ErrorCode::TypeError, "Cannot use 'in' operator on a primitive");
        return false;
    }
    (void)direct;
    for (o = asObject(base); o; o = o->proto(vm)) {
        if (proxyOf(o))
            return proxyHas(vm, o, key) > 0;
        if (o->cls() == ObjClass::TypedArray) {
            double n;
            if (canonicalNumericIndex(key, &n))
                return validTypedIndex(static_cast<JSTypedArray*>(o), n);
        }
        if (o->cls() == ObjClass::String) {
            JSValue text = unwrapped(toJSValue(o), ObjClass::String);
            std::uint32_t index;
            if (isString(text) && (key == vm.atoms.length || (arrayIndexOf(key, &index) && index < asString(text)->length)))
                return true;
        }
        if (hasElems(o)) {
            auto* a = static_cast<JSArray*>(o);
            std::uint32_t index;
            if (key == vm.atoms.length || (arrayIndexOf(key, &index) && !a->at(index).isHole()))
                return true;
        }
        if (o->findOwn(vm, key))
            return true;
    }
    return false;
}

namespace {

bool refuse(VM& vm, bool strict, const char* message)
{
    if (strict)
        vm.throwError(ErrorCode::TypeError, message);
    return false;
}

}  // namespace

bool arrayLengthOf(VM& vm, JSValue value, std::uint32_t* out)
{
    // ArraySetLength reads the value twice, as a Uint32 and as a Number, and a difference is a RangeError.
    double asNumber = 0;
    if (value.isNumber()) {
        asNumber = value.asNumber();
    } else {
        double first = 0;
        if (!toNumber(vm, value, &first) || !toNumber(vm, value, &asNumber))
            return false;
    }
    if (!(asNumber >= 0 && asNumber < 4294967296.0) || asNumber != double(std::uint32_t(asNumber))) {
        vm.throwError(ErrorCode::RangeError, "Invalid array length");
        return false;
    }
    *out = std::uint32_t(asNumber);
    return true;
}

namespace {

bool setArrayLength(VM& vm, JSArray* a, JSValue value, bool strict)
{
    std::uint32_t wanted;
    // (The value is not looked at when `length` is read only; and looking at it may make it so.)
    if (!(a->h.flags & cellflags::kFrozen) && !arrayLengthOf(vm, value, &wanted))
        return false;
    if (a->h.flags & cellflags::kFrozen)
        return refuse(vm, strict, "Cannot assign to read only property 'length' of a frozen array");
    if (wanted > a->length && (wanted - a->length) > (1u << 26)) {
        makeSparse(vm, a);
        return setSparseLength(vm, a, wanted, strict);
    }
    if (wanted < a->length && a->cls() == ObjClass::Array && a->propertyCount(vm) > 0) {
        // Elements with attributes of their own are properties by name: the ones past the new end go, down to the
        // last that is not configurable, which stays and is where the array then ends.
        Vec<std::pair<std::uint32_t, Key>> past;
        std::uint32_t end = wanted;
        a->forEachOwn(vm, [&](Key k, std::uint8_t attrs, JSValue) {
            std::uint32_t index;
            if (!arrayIndexOf(k, &index) || index < wanted)
                return;
            past.push_back({index, k});
            if (!(attrs & attr::kConfigurable) && index + 1 > end)
                end = index + 1;
        });
        for (const auto& e : past)
            if (e.first >= end)
                a->deleteOwn(vm, e.second);
        a->resize(vm, end);
        if (end != wanted)
            return refuse(vm, strict, "Cannot delete an element that is not configurable");
        return true;
    }
    a->resize(vm, wanted);
    return true;
}

}  // namespace

namespace {

/// Whether an element an array does not have yet could be met by something on its prototype chain: a proxy, a typed
/// array, a setter or a read-only property. The usual chain, Array.prototype then Object.prototype, is taken to have no
/// such element.
bool chainIntercepts(VM& vm, JSObject* receiver, Key key)
{
    JSObject* p = receiver->proto(vm);
    if (p && p == vm.protos.array && vm.plainHoleStores())
        return false;
    for (; p; p = p->proto(vm)) {
        if (proxyOf(p) || p->cls() == ObjClass::TypedArray || p->findOwn(vm, key))
            return true;
    }
    return false;
}

}  // namespace

bool setProperty(VM& vm, JSValue base, Key key, JSValue value, bool strict)
{
    if (base.isNullish()) {
        SCRIPT_VM_CENSUS(ThrowCount);
        vm.throwError(ErrorCode::TypeError, "Cannot set properties of " + std::string(base.isNull() ? "null" : "undefined"));
        return false;
    }
    if (!isObject(base)) {
        // A setter or a proxy of the prototypes of the primitive takes the store; nothing else can.
        JSObject* start = nullptr;
        if (base.isNumber()) {
            start = vm.protos.number;
        } else if (base.isBool()) {
            start = vm.protos.boolean;
        } else if (isOldKind(base, detail::CellKind::String)) {
            std::uint32_t index;
            if (key != vm.atoms.length && !(arrayIndexOf(key, &index) && index < static_cast<StringCell*>(base.asCell())->length))
                start = vm.protos.string;
        } else if (isOldKind(base, detail::CellKind::Symbol)) {
            start = vm.protos.symbol;
        } else if (isOldKind(base, detail::CellKind::BigInt)) {
            start = vm.protos.bigint;
        }
        if (start) {
            const int done = bi::objSet(vm, start, key, value, base);
            if (done != 0)
                return done > 0;
        }
        return refuse(vm, strict, "Cannot create property on a primitive value");
    }
    JSObject* receiver = asObject(base);
    if (proxyOf(receiver))
        return proxySet(vm, receiver, key, value, base, strict);
    if (receiver->cls() == ObjClass::TypedArray) {
        double n;
        if (canonicalNumericIndex(key, &n)) {
            if (immutableView(receiver)) [[unlikely]]
                return refuse(vm, strict, "Cannot assign to an element of a typed array on an immutable ArrayBuffer");
            return typedSet(vm, static_cast<JSTypedArray*>(receiver), n, value);
        }
    }
    if (receiver->cls() == ObjClass::Arguments && argumentsWriteGoesSlow(vm, static_cast<JSArray*>(receiver), key)) [[unlikely]]
        slowArguments(vm, static_cast<JSArray*>(receiver));
    if (argumentsKeyIsInherited(vm, receiver, key)) [[unlikely]]
        ownArgumentsProps(vm, receiver);
    if (receiver->cls() == ObjClass::SparseArray && key == vm.atoms.length) [[unlikely]] {
        std::uint32_t wanted;
        if (!arrayLengthOf(vm, value, &wanted))
            return false;
        std::uint8_t attrs = 0;
        receiver->findOwn(vm, key, &attrs);
        if (!(attrs & attr::kWritable))
            return refuse(vm, strict, "Cannot assign to read only property 'length'");
        return setSparseLength(vm, receiver, wanted, strict);
    }
    if (hasElems(receiver)) {
        auto* a = static_cast<JSArray*>(receiver);
        std::uint32_t index;
        if (key == vm.atoms.length)
            return setArrayLength(vm, a, value, strict);
        if (arrayIndexOf(key, &index)) {
            if (receiver->h.flags & cellflags::kFrozen) {
                if (elementsFrozen(receiver))
                    return refuse(vm, strict, "Cannot assign to read only property of a frozen array");
                if (index >= a->length)
                    return refuse(vm, strict, "Cannot add an element: the array's 'length' is read only");
            }
            // A hole may stand for an index property with attributes of its own, kept by name.
            const bool named = index < a->length && a->holeAt(index) && receiver->findOwn(vm, key);
            const bool absent = index >= a->length || a->holeAt(index);
            if (!named && !(absent && chainIntercepts(vm, receiver, key))) {
                if (absent && (receiver->h.flags & cellflags::kNotExtensible))
                    return refuse(vm, strict, "Cannot add property, object is not extensible");
                retain(value);
                if (a->setAt(vm, index, value))
                    return true;
                return refuse(vm, strict, "Cannot create a sparse array element");
            }
        }
    }
    for (JSObject* p = receiver; p; p = p->proto(vm)) {
        if (p != receiver && proxyOf(p))
            return proxySet(vm, p, key, value, base, strict);
        if (p->cls() == ObjClass::String) {
            const JSValue text = unwrapped(toJSValue(p), ObjClass::String);
            std::uint32_t index;
            if (isString(text) && (key == vm.atoms.length || (arrayIndexOf(key, &index) && index < asString(text)->length)))
                return refuse(vm, strict, "Cannot assign to read only property of a String");
        }
        if (p != receiver && p->cls() == ObjClass::TypedArray) {
            // A typed array on the chain takes a numeric name: nothing is stored for an index it does not have, and an
            // element it has is a writable property that the receiver gets one of its own for.
            double n;
            if (canonicalNumericIndex(key, &n)) {
                if (immutableView(p)) [[unlikely]]
                    return refuse(vm, strict, "Cannot assign to an element of a typed array on an immutable ArrayBuffer");
                if (!validTypedIndex(static_cast<JSTypedArray*>(p), n))
                    return true;
                break;
            }
        }
        std::uint8_t attrs;
        JSValue* slot = p->findOwn(vm, key, &attrs);
        if (!slot)
            continue;
        if (attrs & attr::kAccessor) {
            if (vm.stackIsLazy(slot)) {
                // As a write of the plain value that it is to the program.
                if (p == receiver) {
                    retain(value);
                    p->putOwn(vm, key, value, attr::kWritable | attr::kConfigurable);
                    return true;
                }
                vm.finishStack(p);
                break;
            }
            const auto* gs = reinterpret_cast<const GetterSetter*>(slot->asCell());
            if (gs->setter.isUndefined())
                return refuse(vm, strict, "Cannot set property which has only a getter");
            const JSValue r = callAccessor(vm, gs->setter, base, &value, 1);
            if (r.isException())
                return false;
            release(r);
            return true;
        }
        if (!(attrs & attr::kWritable))
            return refuse(vm, strict, "Cannot assign to read only property");
        if (p == receiver) {
            retain(value);
            const JSValue old = *slot;
            *slot = value;
            if (old != value)  // (`C.prototype.isC = true` in every constructor of a C changes nothing)
                vm.slotWritten(receiver, slot);
            release(old);
            return true;
        }
        break;
    }
    if (receiver->h.flags & cellflags::kNotExtensible)
        return refuse(vm, strict, "Cannot add property, object is not extensible");
    if (receiver->cls() == ObjClass::SparseArray && !sparseGrows(vm, receiver, key)) [[unlikely]]
        return refuse(vm, strict, "Cannot add an element: the array's 'length' is read only");
    retain(value);
    std::uint32_t at;
    if (hasElems(receiver) && arrayIndexOf(key, &at)) {
        if (static_cast<JSArray*>(receiver)->setAt(vm, at, value))
            return true;
        release(value);
        return refuse(vm, strict, "Cannot create a sparse array element");
    }
    receiver->putOwn(vm, key, value, attr::kDefault);
    return true;
}

bool deleteProperty(VM& vm, JSValue base, Key key, bool strict)
{
    if (base.isNullish()) {
        vm.throwError(ErrorCode::TypeError, "Cannot convert undefined or null to object");
        return false;
    }
    if (!isObject(base)) {
        // The `length` and the characters of a string cannot go, as those of a String object below.
        std::uint32_t index;
        if (isString(base) && (key == vm.atoms.length || (arrayIndexOf(key, &index) && index < asString(base)->length)))
            return refuse(vm, strict, "Cannot delete property of a String");
        return true;
    }
    JSObject* o = asObject(base);
    if (o->cls() == ObjClass::Plain)
        return o->deleteOwn(vm, key) || refuse(vm, strict, "Cannot delete a non-configurable property");
    if (proxyOf(o))
        return proxyDelete(vm, o, key, strict) > 0;
    if (o->cls() == ObjClass::TypedArray) {
        double n;
        if (canonicalNumericIndex(key, &n))
            return !validTypedIndex(static_cast<JSTypedArray*>(o), n) || refuse(vm, strict, "Cannot delete property of a typed array");
    }
    if (o->cls() == ObjClass::String) {
        JSValue text = unwrapped(base, ObjClass::String);
        std::uint32_t index;
        if (isString(text) && (key == vm.atoms.length || (arrayIndexOf(key, &index) && index < asString(text)->length)))
            return refuse(vm, strict, "Cannot delete property of a String");
    }
    if (o->cls() == ObjClass::Arguments && key == vm.atoms.length) [[unlikely]]
        slowArguments(vm, static_cast<JSArray*>(o));
    if (argumentsKeyIsInherited(vm, o, key)) [[unlikely]]
        ownArgumentsProps(vm, o);
    if (hasElems(o)) {
        auto* a = static_cast<JSArray*>(o);
        std::uint32_t index;
        if (key == vm.atoms.length)
            return refuse(vm, strict, "Cannot delete property 'length'");
        if (arrayIndexOf(key, &index)) {
            if (index < a->length && !a->holeAt(index)) {
                if (elementsFrozen(o))
                    return refuse(vm, strict, "Cannot delete property of a frozen array");
                if (a->site && o->cls() == ObjClass::Arguments)
                    vm.unmapArgument(a, index);  // the parameter keeps the value
                const JSValue old = a->get(index);
                a->vals()[index] = JSValue::hole();
                a->noteStore(index, JSValue::hole());
                release(old);
                return true;
            }
        }
    }
    if (std::uint32_t index; o->cls() == ObjClass::Arguments && static_cast<JSArray*>(o)->site && arrayIndexOf(key, &index)) {
        // A mapped element with attributes of its own, kept by name: the parameter keeps the value when the delete works.
        std::uint8_t attrs = 0;
        if (o->findOwn(vm, key, &attrs) && (attrs & attr::kConfigurable))
            vm.unmapArgument(static_cast<JSArray*>(o), index);
    }
    if (o->deleteOwn(vm, key))
        return true;
    return refuse(vm, strict, "Cannot delete a non-configurable property");
}

namespace {

/// Make room for an index property with attributes of its own: the element is a hole and the property lives by name.
bool makeIndexHole(VM& vm, JSArray* a, std::uint32_t index, Key key)
{
    if (index < a->length && !a->holeAt(index)) {
        if (elementsFrozen(a))
            return false;
        if (a->site && a->cls() == ObjClass::Arguments)
            vm.unmapArgument(a, index);  // an element with attributes of its own maps no parameter
        const JSValue old = a->get(index);
        a->vals()[index] = JSValue::hole();
        a->noteStore(index, JSValue::hole());
        release(old);
        return true;
    }
    std::uint8_t existing;
    if (index < a->length && a->findOwn(vm, key, &existing) && !(existing & attr::kConfigurable))
        return false;
    if (index >= a->length) {
        if (a->h.flags & (cellflags::kNotExtensible | cellflags::kFrozen))
            return false;
        if (index - a->length > JSArray::kMaxDenseGap && a->cls() == ObjClass::Array) {
            makeSparse(vm, a);  // (the property is one by name there, and moves `length` when it is made)
            return true;
        }
        a->resize(vm, index + 1);
    }
    return true;
}

}  // namespace

void ownArgumentsProps(VM& vm, JSObject* o)
{
    JSObject* shared = o->cls() == ObjClass::Arguments ? o->proto(vm) : nullptr;
    if (!shared || !vm.isIntrinsic(shared, &Intrinsics::arguments))
        return;
    for (Key key : {vm.atoms.callee, vm.atoms.symIterator}) {
        std::uint8_t attrs = 0;
        JSValue* slot = shared->findOwn(vm, key, &attrs);
        if (!slot || o->findOwn(vm, key))
            continue;
        if (attrs & attr::kAccessor) {
            auto* gs = reinterpret_cast<GetterSetter*>(slot->asCell());
            defineAccessor(vm, o, key, gs->getter, gs->setter, std::uint8_t(attrs & ~attr::kAccessor));
        } else {
            retain(*slot);
            o->putOwn(vm, key, *slot, attrs);
        }
    }
    o->setProto(vm, shared->proto(vm));
}

bool argumentsWriteGoesSlow(VM& vm, const JSArray* a, Key key) noexcept
{
    std::uint32_t index;
    return key == vm.atoms.length || (arrayIndexOf(key, &index) && index >= a->length);
}

void makeSparse(VM& vm, JSArray* a)
{
    const std::uint32_t n = a->length;
    JSValue* elems = a->vals();
    // Out of the elements first, so that no element and no named index property stand for the same name. Compiled code
    // that took the cell for an array before finds no element, no room and no number in it, and leaves (the read of
    // `length` looks at the class).
    a->h.cls = std::uint8_t(ObjClass::SparseArray);
    a->length = 0;
    a->packed = 0;
    a->site = 0;
    a->putOwn(vm, vm.atoms.length, number(n), attr::kWritable);
    for (std::uint32_t i = 0; i < n; ++i) {
        const JSValue v = elems[i];
        if (v.isHole())
            continue;
        elems[i] = JSValue::hole();
        Key key = toPropertyKey(vm, JSValue::int32(std::int32_t(i)));
        a->putOwn(vm, key, v, attr::kDefault);  // the element's count moves to the property
        detail::decRef(key);
    }
    if (a->ownsElems())
        a->freeStore(vm);
    a->store = a->small;
    a->capacity = 0;
}

std::uint32_t sparseLength(VM& vm, JSObject* o)
{
    return std::uint32_t(o->findOwn(vm, vm.atoms.length)->asNumber());
}

bool sparseGrows(VM& vm, JSObject* o, Key key)
{
    std::uint32_t index;
    if (!arrayIndexOf(key, &index))
        return true;
    std::uint8_t attrs = 0;
    JSValue* slot = o->findOwn(vm, vm.atoms.length, &attrs);
    if (index < std::uint32_t(slot->asNumber()))
        return true;
    if (!(attrs & attr::kWritable))
        return false;
    *slot = number(index + 1);
    vm.slotWritten(o, slot);
    return true;
}

bool setSparseLength(VM& vm, JSObject* o, std::uint32_t wanted, bool strict)
{
    std::uint32_t end = wanted;
    if (wanted < sparseLength(vm, o)) {
        // The index properties past the new end go, down to the last that is not configurable, which stays and is
        // where the array then ends.
        Vec<std::pair<std::uint32_t, Key>> past;
        o->forEachOwn(vm, [&](Key k, std::uint8_t attrs, JSValue) {
            std::uint32_t index;
            if (!arrayIndexOf(k, &index) || index < wanted)
                return;
            past.push_back({index, k});
            if (!(attrs & attr::kConfigurable) && index + 1 > end)
                end = index + 1;
        });
        for (const auto& e : past)
            if (e.first >= end)
                o->deleteOwn(vm, e.second);
    }
    JSValue* slot = o->findOwn(vm, vm.atoms.length);
    *slot = number(end);
    vm.slotWritten(o, slot);
    if (end != wanted)
        return refuse(vm, strict, "Cannot delete an element that is not configurable");
    return true;
}

bool sparseStore(VM& vm, JSArray* a, std::uint32_t index, JSValue value)
{
    Key key;
    try {
        if (a->cls() != ObjClass::SparseArray)
            makeSparse(vm, a);
        key = toPropertyKey(vm, JSValue::boxNumber(double(index)));
    } catch (...) {
        release(value);
        throw;
    }
    const bool ok = defineOwn(vm, a, key, value, attr::kDefault);
    detail::decRef(key);
    return ok;
}

bool slowArguments(VM& vm, JSArray* a)
{
    if (a->h.flags & cellflags::kFrozen)
        return false;
    if (a->site & 0x7FFFFFFFu)
        vm.unmapArguments(a, 0);  // the parameters keep their values (`VM::savedArgument`); bit 31 stays
    const std::uint32_t n = a->length;
    JSValue* elems = a->vals();
    // Out of the elements first, so that no element and no named index property stand for the same name.
    a->h.cls = std::uint8_t(ObjClass::SlowArguments);
    a->length = 0;
    a->packed = 0;
    for (std::uint32_t i = 0; i < n; ++i) {
        const JSValue v = elems[i];
        if (v.isHole())
            continue;
        elems[i] = JSValue::hole();
        Key key = toPropertyKey(vm, JSValue::int32(std::int32_t(i)));
        a->putOwn(vm, key, v, attr::kDefault);  // the element's count moves to the property
        detail::decRef(key);
    }
    a->putOwn(vm, vm.atoms.length, number(n), attr::kWritable | attr::kConfigurable);
    ownArgumentsProps(vm, a);
    if (a->ownsElems())
        a->freeStore(vm);
    a->store = a->small;
    a->capacity = JSArray::kSmall;
    return true;
}

bool demoteIndexElement(VM& vm, JSArray* a, std::uint32_t index, Key key)
{
    if (index >= a->length || a->holeAt(index))
        return true;
    if (elementsFrozen(a))
        return false;
    const JSValue value = a->get(index);
    retain(value);
    if (!makeIndexHole(vm, a, index, key)) {
        release(value);
        return false;
    }
    a->putOwn(vm, key, value, attr::kDefault);
    return true;
}

bool defineOwn(VM& vm, JSObject* object, Key key, JSValue value, std::uint8_t attrs)
{
    if (object->cls() == ObjClass::TypedArray) {
        double n;
        if (canonicalNumericIndex(key, &n)) {
            const bool ok = validTypedIndex(static_cast<JSTypedArray*>(object), n) && !immutableView(object) &&
                            typedSet(vm, static_cast<JSTypedArray*>(object), n, value);
            release(value);
            return ok;
        }
    }
    if (object->cls() == ObjClass::Arguments && argumentsWriteGoesSlow(vm, static_cast<JSArray*>(object), key)) [[unlikely]]
        slowArguments(vm, static_cast<JSArray*>(object));
    if (argumentsKeyIsInherited(vm, object, key)) [[unlikely]]
        ownArgumentsProps(vm, object);
    if (hasElems(object)) {
        auto* a = static_cast<JSArray*>(object);
        std::uint32_t index;
        if (key == vm.atoms.length) {
            if (!value.isNumber() || value.asNumber() < 0 || value.asNumber() != double(std::uint32_t(value.asNumber())))
                return false;
            const std::uint32_t wanted = std::uint32_t(value.asNumber());
            if (wanted > a->length && wanted - a->length > JSArray::kMaxDenseGap && a->cls() == ObjClass::Array) {
                makeSparse(vm, a);
                return setSparseLength(vm, a, wanted, false);
            }
            a->resize(vm, wanted);
            release(value);
            return true;
        }
        if (arrayIndexOf(key, &index)) {
            // Dense elements have the default attributes; any other index property is kept by name behind a hole.
            if (attrs != attr::kDefault) {
                if (!makeIndexHole(vm, a, index, key)) {
                    release(value);
                    return false;
                }
            } else {
                std::uint8_t named;
                if (index < a->length && a->holeAt(index) && object->findOwn(vm, key, &named)) {
                    if (!(named & attr::kConfigurable)) {
                        release(value);
                        return false;
                    }
                    object->deleteOwn(vm, key);
                }
                return a->setAt(vm, index, value);
            }
        }
    }
    if (object->cls() == ObjClass::SparseArray && key == vm.atoms.length) [[unlikely]] {
        if (!value.isNumber() || value.asNumber() < 0 || value.asNumber() != double(std::uint32_t(value.asNumber())))
            return false;
        return setSparseLength(vm, object, std::uint32_t(value.asNumber()), false);
    }
    std::uint8_t old = 0;
    if (object->findOwn(vm, key, &old)) {
        const bool sameAttrs = old == attrs;
        if (!(old & attr::kConfigurable) && (!sameAttrs || (old & attr::kAccessor) || !(old & attr::kWritable))) {
            release(value);
            return false;
        }
    } else if ((object->h.flags & cellflags::kNotExtensible) ||
               (object->cls() == ObjClass::SparseArray && !sparseGrows(vm, object, key))) {
        release(value);
        return false;
    }
    object->putOwn(vm, key, value, std::uint8_t(attrs & ~attr::kAccessor));
    return true;
}

bool defineAccessor(VM& vm, JSObject* object, Key key, JSValue getter, JSValue setter, std::uint8_t attrs)
{
    if (hasElems(object)) {
        std::uint32_t index;
        if (arrayIndexOf(key, &index) && !makeIndexHole(vm, static_cast<JSArray*>(object), index, key))
            return false;
    }
    std::uint8_t old = 0;
    if (object->findOwn(vm, key, &old)) {
        if (!(old & attr::kConfigurable))
            return false;
    } else if ((object->h.flags & cellflags::kNotExtensible) ||
               (object->cls() == ObjClass::SparseArray && !sparseGrows(vm, object, key))) {
        return false;
    }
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
    // Accessors have no `writable`.
    object->putOwn(vm, key, JSValue::cell(reinterpret_cast<CellPtr>(gs)),
                   std::uint8_t((attrs & ~attr::kWritable) | attr::kAccessor));
    if (object->isProto())
        vm.invalidateChain(object);  // (what the getter answers may be known without it: `megaLearnRead`)
    return true;
}

}  // namespace vm
}  // namespace internal
}  // namespace script
