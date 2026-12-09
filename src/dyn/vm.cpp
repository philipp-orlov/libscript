// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Abstract operations, the call protocol and the dispatch loop.

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <limits>
#include <string>
#include <unordered_map>
#include <vector>

#include "script/internal/dyn/vm.hpp"
#if SCRIPT_ENABLE_DYN_JIT
#include "script/internal/dyn/jit.hpp"
#endif
#include "script/internal/dyn/jit_helpers.hpp"
#include "script/internal/dyn/bigint.hpp"
#include "script/internal/dyn/builtins.hpp"
#include "script/internal/dyn/census.hpp"
#include "script/internal/dyn/compiler.hpp"
#include "script/internal/dyn/numconv.hpp"
#include "script/internal/dyn/parser.hpp"
#include "script/internal/dyn/proxy.hpp"
#include "script/internal/dyn/typedarray.hpp"
#include "script/internal/stack_guard.hpp"

#if defined(__GNUC__)
// The interpreter dispatches through the address of a label (computed goto), a GNU extension.
#pragma GCC diagnostic ignored "-Wpedantic"
#endif

namespace script {
namespace internal {
namespace dyn {

namespace {
constexpr std::uint32_t kRethrow = 0xffffffffu;
constexpr std::uint32_t kInterruptInterval = 4096;
/// See osrWorkPerByte.
constexpr std::uint64_t kOsrWorkPerByte = 64;
/// Back edges between asking whether a compile on another thread is done.
constexpr std::uint32_t kAskAgainEdges = 256;
}  // namespace

void checkLongLoopSlow(Runtime& rt, std::size_t tempBytes)
{
    rt.ctx.reserve(tempBytes);
    if (rt.ctx.interruptAsked())
        throwError(rt, ErrorCode::Interrupted, "execution was interrupted");
}

void Frame::begin(DynFunction* function, const FunctionCode* body, Value self,
                  DynFunction* target)
{
    fn = function;
    code = body;
    pc = 0;
    thisValue = std::move(self);
    newTarget.reset(target);
    locals.assign(body->numLocals, Value::undefined());
    cells.assign(body->numLocals, Ref<Box>());
    stack.clear();
    stack.reserve(body->maxStack);
    subStack.clear();
}

void Frame::end() noexcept
{
    fn = nullptr;
    code = nullptr;
    locals.clear();
    cells.clear();
    stack.clear();
    subStack.clear();
    thisValue = Value::undefined();
    pendingException = Value::undefined();
    newTarget.reset();
    coroutine = nullptr;
    left = Left::Finished;
    inlineCall = false;
    constructing = false;
}

// ------------------------------------------------------------- errors ---

Value makeErrorValue(Runtime& rt, ErrorCode code, const std::string& message)
{
    auto it = rt.errorProtos.find(int(code));
    DynObject* proto = it != rt.errorProtos.end() ? it->second.get() : rt.errorProto.get();
    DynObject* err = rt.newObject(proto);
    err->cls = ObjClass::Error;
    err->putOwn(rt.atom.message.get(), rt.str(fromUtf8(message)),
                PropWritable | PropConfigurable);
    err->putOwn(rt.atom.stack.get(), rt.str(fromUtf8(rt.captureStack())),
                PropWritable | PropConfigurable);
    return detail::Access::adopt(Type::Object, err);
}

void throwError(Runtime& rt, ErrorCode code, const std::string& message)
{
    Value err = makeErrorValue(rt, code, message);
    throw Exception(code, message, err, rt.captureStack());
}

void rethrowAsScript(Runtime& rt)
{
    try {
        throw;
    } catch (Exception&) {
        throw;
    } catch (const Error& e) {
        throwError(rt, e.code(), e.what());
    } catch (const std::exception& e) {
        throwError(rt, ErrorCode::InternalError, e.what());
    }
}

/// Throw an arbitrary value the way `throw` does, without letting a hostile
/// `toString` derail the unwind.
[[noreturn]] void throwValue(Runtime& rt, const Value& v)
{
    std::string message;
    try {
        message = toUtf8(toStringValue(rt, v));
    } catch (...) {
        message = "uncaught exception";
    }
    // An `Error` keeps its identity across the boundary: the code is the one
    // whose prototype the thrown object inherits from.
    ErrorCode code = ErrorCode::Exception;
    if (DynObject* obj = asObject(v)) {
        for (DynObject* cursor = obj->proto.get(); cursor && code == ErrorCode::Exception;
             cursor = cursor->proto.get()) {
            for (const auto& entry : rt.errorProtos) {
                // StackOverflow shares RangeError's prototype and is only ever
                // raised by the engine itself.
                if (entry.second.get() == cursor && entry.first != int(ErrorCode::Exception) &&
                    entry.first != int(ErrorCode::StackOverflow)) {
                    code = ErrorCode(entry.first);
                    break;
                }
            }
        }
    }
    throw Exception(code, message, v, rt.captureStack());
}

namespace {
}  // namespace

// -------------------------------------------------------- conversions ---

/// `typeof v`, as the language spells it.
const char* typeOfName(const Value& v) noexcept
{
    switch (v.type()) {
        case Type::Undefined: return "undefined";
        case Type::Null: return "object";
        case Type::Bool: return "boolean";
        case Type::Char:
        case Type::Int:
        case Type::Long:
        case Type::Float:
        case Type::Double: return "number";
        case Type::String: return "string";
        case Type::BigInt: return "bigint";
        case Type::Symbol: return "symbol";
        default: return asFunction(v) ? "function" : "object";
    }
}

Value toBigInt(Runtime& rt, const Value& v)
{
    const Value primitive = toPrimitive(rt, v, 1);
    switch (primitive.type()) {
        case Type::BigInt: return primitive;
        case Type::Bool: return bigint::fromInt64(rt, boolOf(primitive) ? 1 : 0);
        case Type::String: {
            Value parsed;
            if (!bigint::parseString(rt, asString(primitive)->text(), parsed))
                throwError(rt, ErrorCode::SyntaxError, "cannot convert the string to a BigInt");
            return parsed;
        }
        default:
            throwError(rt, ErrorCode::TypeError, "cannot convert the value to a BigInt");
    }
}

/// Arithmetic with a bigint on either side: both must be, or it is an error.
Value numericSlow(Runtime& rt, bigint::BinaryOp op, const Value& a, const Value& b)
{
    if (!a.isBigInt() || !b.isBigInt())
        throwError(rt, ErrorCode::TypeError, "cannot mix BigInt and other types");
    return bigint::binary(rt, op, bigint::cellOf(a), bigint::cellOf(b));
}

/// ToNumeric: a number or a bigint.
Value toNumeric(Runtime& rt, const Value& v)
{
    if (v.isNumber() || v.isBigInt())
        return v;
    const Value primitive = toPrimitive(rt, v, 1);
    if (primitive.isBigInt())
        return primitive;
    return Value(toNumber(rt, primitive));
}

Value arithmeticOf(Runtime& rt, Op op, const Value& a, const Value& b)
{
    switch (op) {
        case Op::Neg:
        case Op::BitNot:
        case Op::Inc:
        case Op::Dec:
        case Op::ToNumber: {
            const Value x = toNumeric(rt, a);
            if (x.isBigInt()) {
                const BigIntCell* cell = bigint::cellOf(x);
                switch (op) {
                    case Op::Neg: return bigint::negate(rt, cell);
                    case Op::BitNot: return bigint::bitNot(rt, cell);
                    case Op::Inc: return bigint::increment(rt, cell, 1);
                    case Op::Dec: return bigint::increment(rt, cell, -1);
                    default: return x;
                }
            }
            const double d = numberOf(x);
            switch (op) {
                case Op::Neg: return Value(-d);
                case Op::BitNot: return Value(double(~toInt32(d)));
                case Op::Inc: return Value(d + 1);
                case Op::Dec: return Value(d - 1);
                default: return Value(d);
            }
        }
        default: break;
    }
    const Value x = toNumeric(rt, a);
    const Value y = toNumeric(rt, b);
    if (x.isBigInt() || y.isBigInt()) {
        bigint::BinaryOp big = bigint::BinaryOp::Sub;
        switch (op) {
            case Op::Sub: big = bigint::BinaryOp::Sub; break;
            case Op::Mul: big = bigint::BinaryOp::Mul; break;
            case Op::Div: big = bigint::BinaryOp::Div; break;
            case Op::Mod: big = bigint::BinaryOp::Mod; break;
            case Op::Pow: big = bigint::BinaryOp::Pow; break;
            case Op::BitAnd: big = bigint::BinaryOp::And; break;
            case Op::BitOr: big = bigint::BinaryOp::Or; break;
            case Op::BitXor: big = bigint::BinaryOp::Xor; break;
            case Op::Shl: big = bigint::BinaryOp::Shl; break;
            case Op::Shr: big = bigint::BinaryOp::Shr; break;
            default: throwError(rt, ErrorCode::TypeError, "BigInts have no unsigned right shift");
        }
        return numericSlow(rt, big, x, y);
    }
    const double p = numberOf(x), q = numberOf(y);
    switch (op) {
        case Op::Sub: return Value(p - q);
        case Op::Mul: return Value(p * q);
        case Op::Div: return Value(p / q);
        case Op::Mod: return Value(std::fmod(p, q));
        case Op::Pow: return Value(numberPow(p, q));
        case Op::BitAnd: return Value(double(toInt32(p) & toInt32(q)));
        case Op::BitOr: return Value(double(toInt32(p) | toInt32(q)));
        case Op::BitXor: return Value(double(toInt32(p) ^ toInt32(q)));
        case Op::Shl: return Value(double(std::int32_t(toUint32(p) << (toUint32(q) & 31))));
        case Op::Shr: return Value(double(toInt32(p) >> (toUint32(q) & 31)));
        default: return Value(double(toUint32(p) >> (toUint32(q) & 31)));
    }
}

bool toBoolean(const Value& v) noexcept
{
    switch (v.type()) {
        case Type::Undefined:
        case Type::Null:
            return false;
        case Type::Bool:
            return boolOf(v);
        case Type::Int:
        case Type::Long:
        case Type::Float:
        case Type::Char:
        case Type::Double: {
            const double d = numberOf(v);
            return d != 0 && !std::isnan(d);
        }
        case Type::String:
            return !asString(v)->text().empty();
        case Type::BigInt:
            return !static_cast<BigIntCell*>(detail::Access::ptr(v))->digits().empty();
        default:
            return true;
    }
}

Value toPrimitive(Runtime& rt, const Value& v, int hint)
{
    DynObject* obj = asObject(v);
    if (!obj)
        obj = hostProtoOf(rt, v);  // a host wrapper converts through its class
    if (!obj)
        return v;

    if (Value exotic = getPropertyOfObject(rt, obj, rt.sym.toPrimitive.get(), v);
        !exotic.isNullish()) {
        const char* hintName = hint == 1 ? "number" : hint == 2 ? "string" : "default";
        Value r = callValue(rt, exotic, v, {rt.str(hintName)});
        if (!r.isObject())
            return r;
        throwError(rt, ErrorCode::TypeError, "Symbol.toPrimitive returned an object");
    }

    GCObject* first = hint == 2 ? rt.atom.toString.get() : rt.atom.valueOf.get();
    GCObject* second = hint == 2 ? rt.atom.valueOf.get() : rt.atom.toString.get();
    for (GCObject* name : {first, second}) {
        Value fn = getPropertyOfObject(rt, obj, name, v);
        if (!asFunction(fn))
            continue;
        Value r = callValue(rt, fn, v, {});
        if (!r.isObject())
            return r;
    }
    throwError(rt, ErrorCode::TypeError, "cannot convert this object to a primitive value");
}

double toNumber(Runtime& rt, const Value& v)
{
    switch (v.type()) {
        case Type::Undefined:
            return std::numeric_limits<double>::quiet_NaN();
        case Type::Null:
            return 0;
        case Type::Bool:
            return boolOf(v) ? 1 : 0;
        case Type::Int:
        case Type::Long:
        case Type::Float:
        case Type::Char:
        case Type::Double:
            return numberOf(v);
        case Type::String:
            return stringToNumber(asString(v)->text());
        case Type::BigInt:
            throwError(rt, ErrorCode::TypeError, "cannot convert a BigInt to a number");
        case Type::Symbol:
            throwError(rt, ErrorCode::TypeError, "cannot convert a symbol to a number");
        default:
            return toNumber(rt, toPrimitive(rt, v, 1));
    }
}

String toStringValue(Runtime& rt, const Value& v)
{
    switch (v.type()) {
        case Type::Undefined:
            return ascii("undefined");
        case Type::Null:
            return ascii("null");
        case Type::Bool:
            return ascii(boolOf(v) ? "true" : "false");
        case Type::Int:
        case Type::Long:
        case Type::Float:
        case Type::Char:
        case Type::Double:
            return numberToString(numberOf(v));
        case Type::String:
            return String(asString(v)->text());
        case Type::BigInt:
            return bigint::toString(bigint::cellOf(v));
        case Type::Symbol:
            throwError(rt, ErrorCode::TypeError, "cannot convert a symbol to a string");
        default:
            return toStringValue(rt, toPrimitive(rt, v, 2));
    }
}

std::int32_t toInt32(double d) noexcept
{
    if (d >= -2147483648.0 && d <= 2147483647.0)
        return std::int32_t(d);
    // Within 2^63 the whole part is exact as an int64, whose low 32 bits are the answer.
    if (d > -9223372036854775808.0 && d < 9223372036854775808.0)
        return std::int32_t(std::uint32_t(std::uint64_t(std::int64_t(d))));
    if (!std::isfinite(d) || d == 0)
        return 0;
    const double m = std::fmod(std::trunc(d), 4294967296.0);
    const double u = m < 0 ? m + 4294967296.0 : m;
    return std::int32_t(std::uint32_t(u));
}

std::uint32_t toUint32(double d) noexcept
{
    return std::uint32_t(toInt32(d));
}

std::int64_t toIntegerOrInfinity(double d) noexcept
{
    if (std::isnan(d))
        return 0;
    if (d > 9.2233720368547758e18)
        return std::numeric_limits<std::int64_t>::max();
    if (d < -9.2233720368547758e18)
        return std::numeric_limits<std::int64_t>::min();
    return std::int64_t(std::trunc(d));
}

Value toObject(Runtime& rt, const Value& v)
{
    if (v.isObject())
        return v;
    if (v.isNullish())
        throwError(rt, ErrorCode::TypeError, "cannot convert null or undefined to an object");
    DynObject* proto = rt.objectProto.get();
    ObjClass cls = ObjClass::Plain;
    switch (v.type()) {
        case Type::String: proto = rt.stringProto.get(); cls = ObjClass::StringObject; break;
        case Type::Int:
        case Type::Long:
        case Type::Float:
        case Type::Char:
        case Type::Double: proto = rt.numberProto.get(); cls = ObjClass::NumberObject; break;
        case Type::Bool: proto = rt.booleanProto.get(); cls = ObjClass::BooleanObject; break;
        case Type::BigInt: proto = rt.bigintProto.get(); cls = ObjClass::BigIntObject; break;
        case Type::Symbol: proto = rt.symbolProto.get(); cls = ObjClass::SymbolObject; break;
        default: break;
    }
    auto* wrapper = rt.newCell<DynWrapper>();
    wrapper->cls = cls;
    // Plain is otherwise only ever a bare object, which `destroyCell` frees without asking; this holds more than one has.
    if (cls == ObjClass::Plain)
        wrapper->rareOf();
    wrapper->setProto(proto);
    wrapper->primitive = v;
    return detail::Access::adopt(Type::Object, wrapper);
}

Ref<GCObject> toPropertyKey(Runtime& rt, const Value& v)
{
    if (v.isSymbol())
        return Ref<GCObject>(detail::Access::ptr(v));
    if (v.isString())
        return Ref<GCObject>(rt.ctx.intern(asString(v)));
    // A small whole number, as an object's key: its name is worked out once.
    if (v.isDouble()) {
        const double d = detail::Access::r8(v);
        if (d >= 0 && d < double(Runtime::kSmallIndexNames) && d == double(std::uint32_t(d)) && !(d == 0 && std::signbit(d))) {
            Ref<GCObject>& name = rt.smallIndexNames[std::size_t(d)];
            if (!name)
                name.reset(rt.intern(toStringValue(rt, v)));
            return name;
        }
    }
    return Ref<GCObject>(rt.intern(toStringValue(rt, v)));
}

bool arrayIndexOf(const StringView& key, std::uint32_t& out) noexcept
{
    if (key.empty() || key.size() > 10)
        return false;
    if (key[0] == u'0' && key.size() > 1)
        return false;
    std::uint64_t acc = 0;
    for (Char c : key) {
        if (c < u'0' || c > u'9')
            return false;
        acc = acc * 10 + std::uint64_t(c - u'0');
        if (acc > 0xfffffffeull)
            return false;
    }
    out = std::uint32_t(acc);
    return true;
}

// ---------------------------------------------------------- properties ---

namespace {

bool arrayElementKey(DynArray* arr, GCObject* key, std::uint32_t& index)
{
    if (key->kind != CellKind::String)
        return false;
    return arrayIndexOf(static_cast<StringCell*>(key)->text(), index) && index < arr->size() && arr->hasElement(index);
}

}  // namespace

void makePendingPrototype(Runtime& rt, DynFunction* fn)
{
    fn->prototypePending = false;
    DynObject* proto = rt.newObject(rt.objectProto.get());
    Value protoValue = detail::Access::adopt(Type::Object, proto);
    proto->putOwn(rt.atom.constructor.get(), detail::Access::make(Type::Object, fn), PropWritable | PropConfigurable);
    fn->putOwn(rt.atom.prototype.get(), protoValue, PropWritable);
}

Value getPropertyOfObject(Runtime& rt, DynObject* obj, GCObject* key, const Value& receiver)
{
    if (key == rt.atom.prototype.get())
        ensurePrototype(rt, obj);
    for (DynObject* cursor = obj; cursor; cursor = cursor->proto.get()) {
        if (cursor->fnKindIsProxy())
            return proxyGet(rt, asProxy(cursor), key, receiver);
        if (cursor->cls == ObjClass::Array) {
            auto* arr = static_cast<DynArray*>(cursor);
            std::uint32_t index = 0;
            if (arrayElementKey(arr, key, index))
                return arr->at(index);
            if (key == rt.atom.length.get())
                return Value(double(arr->size()));
        }
        if (cursor->cls == ObjClass::StringObject && key == rt.atom.length.get()) {
            auto* w = static_cast<DynWrapper*>(cursor);
            if (StringCell* s = asString(w->primitive))
                return Value(double(s->text().size()));
        }
        if (cursor->cls == ObjClass::TypedArray) {
            auto* ta = static_cast<DynTypedArray*>(cursor);
            double index = 0;
            if (numericKey(key, index))
                return typedArrayHas(ta, index) ? typedArrayGet(rt, ta, std::size_t(index)) : Value::undefined();
        }
        if (const Prop* p = cursor->findOwn(key)) {
            if (!cursor->accessorOf(*p))
                return p->value;
            if (p->value.isUndefined())
                return Value::undefined();
            return callValue(rt, p->value, receiver, {});
        }
    }
    return Value::undefined();
}

/// The prototype a host wrapper cell reads through, or null when `v` is not one.
DynObject* hostProtoOf(Runtime& rt, const Value& v)
{
    GCObject* cell = detail::Access::ptr(v);
    if (!cell || cell->kind != CellKind::Native)
        return nullptr;
    return rt.hostPrototypeFor(static_cast<NativeCell*>(cell)->slot.typeKey);
}

static inline bool isPrivateName(const GCObject* key) noexcept
{
    return key->kind == CellKind::Symbol && static_cast<const SymbolCell*>(key)->isPrivate;
}

/// Only the object's own, and to not have it is an error.
static Prop* privateOf(Runtime& rt, const Value& base, GCObject* key, DynObject*& object)
{
    object = asObject(base);
    Prop* p = object ? object->findOwn(key) : nullptr;
    if (!p)
        throwError(rt, ErrorCode::TypeError, "this object has no private member " + toUtf8(static_cast<SymbolCell*>(key)->description));
    return p;
}

Value getProperty(Runtime& rt, const Value& base, GCObject* key)
{
    if (isPrivateName(key)) {
        DynObject* object = nullptr;
        Prop* p = privateOf(rt, base, key, object);
        if (!object->accessorOf(*p))
            return p->value;
        const Value getter = p->value;
        if (getter.isUndefined())
            throwError(rt, ErrorCode::TypeError, "a private accessor has no getter");
        return callValue(rt, getter, base, {});
    }
    if (DynObject* proto = hostProtoOf(rt, base))
        return getPropertyOfObject(rt, proto, key, base);
    switch (base.type()) {
        case Type::Undefined:
        case Type::Null:
            throwError(rt, ErrorCode::TypeError,
                       "cannot read property '" + (key->kind == CellKind::String
                                                       ? toUtf8(static_cast<StringCell*>(key)->text())
                                                       : std::string("<symbol>")) +
                           "' of " + (base.isNull() ? "null" : "undefined"));
        case Type::String: {
            StringCell* s = asString(base);
            if (key == rt.atom.length.get())
                return Value(double(s->text().size()));
            if (key->kind == CellKind::String) {
                std::uint32_t index = 0;
                if (arrayIndexOf(static_cast<StringCell*>(key)->text(), index)) {
                    if (index >= s->text().size())
                        return Value::undefined();
                    return rt.str(s->text().substr(index, 1));
                }
            }
            return getPropertyOfObject(rt, rt.stringProto.get(), key, base);
        }
        case Type::Int:
        case Type::Long:
        case Type::Float:
        case Type::Char:
        case Type::Double:
            return getPropertyOfObject(rt, rt.numberProto.get(), key, base);
        case Type::Bool:
            return getPropertyOfObject(rt, rt.booleanProto.get(), key, base);
        case Type::BigInt:
            return getPropertyOfObject(rt, rt.bigintProto.get(), key, base);
        case Type::Symbol:
            return getPropertyOfObject(rt, rt.symbolProto.get(), key, base);
        default:
            return getPropertyOfObject(rt, asObject(base), key, base);
    }
}

void setProperty(Runtime& rt, const Value& base, GCObject* key, const Value& v)
{
    if (isPrivateName(key)) {
        DynObject* object = nullptr;
        Prop* p = privateOf(rt, base, key, object);
        if (object->accessorOf(*p)) {
            const Value setter = object->setterOf(*p);
            if (setter.isUndefined())
                throwError(rt, ErrorCode::TypeError, "a private accessor has no setter");
            callValue(rt, setter, base, {v});
            return;
        }
        if (!(object->attrsAt(std::size_t(p - object->props.data())) & PropWritable))
            throwError(rt, ErrorCode::TypeError, "a private method cannot be assigned to");
        p->value = v;
        return;
    }
    DynObject* obj = asObject(base);
    if (!obj) {
        if (base.isNullish())
            throwError(rt, ErrorCode::TypeError, "cannot set a property of null or undefined");
        if (DynObject* proto = hostProtoOf(rt, base)) {
            // A host wrapper has no own properties: only a bound field's
            // setter can take the write.
            for (DynObject* cursor = proto; cursor; cursor = cursor->proto.get()) {
                if (const Prop* p = cursor->findOwn(key)) {
                    if (cursor->accessorOf(*p) && !cursor->setterOf(*p).isUndefined()) {
                        callValue(rt, cursor->setterOf(*p), base, {v});
                        return;
                    }
                    break;
                }
            }
            throwError(rt, ErrorCode::TypeError, "cannot add a property to a host object");
        }
        return;  // primitives silently ignore writes, as in sloppy mode
    }

    if (key == rt.atom.prototype.get())
        ensurePrototype(rt, obj);
    // An array's length and the elements it has are its own data properties, which nothing up the chain has a say in.
    bool ownElement = false;
    if (obj->cls == ObjClass::Array) {
        std::uint32_t index = 0;
        ownElement = key == rt.atom.length.get() ||
                     (key->kind == CellKind::String && arrayIndexOf(static_cast<StringCell*>(key)->text(), index) &&
                      index < static_cast<DynArray*>(obj)->size() && static_cast<DynArray*>(obj)->hasElement(index));
    }
    // An accessor anywhere on the prototype chain wins over a plain own write.
    for (DynObject* cursor = ownElement ? nullptr : obj; cursor; cursor = cursor->proto.get()) {
        if (cursor->fnKindIsProxy()) {
            proxySet(rt, asProxy(cursor), key, v, base);
            return;
        }
        if (cursor->cls == ObjClass::TypedArray) {
            auto* ta = static_cast<DynTypedArray*>(cursor);
            double index = 0;
            if (numericKey(key, index)) {
                if (cursor == obj) {
                    typedArraySet(rt, ta, index, v);
                    return;
                }
                // Reached by inheritance: nothing happens unless there is such an element, and then it is the
                // receiver's own property that gets written.
                if (!typedArrayHas(ta, index))
                    return;
                break;
            }
        }
        const Prop* p = cursor->findOwn(key);
        if (!p)
            continue;
        if (cursor->accessorOf(*p)) {
            const Value setter = cursor->setterOf(*p);
            if (setter.isUndefined())
                return;
            callValue(rt, setter, base, {v});
            return;
        }
        if (cursor == obj) {
            if (!(obj->attrsOf(*p) & PropWritable))
                return;
            obj->findOwn(key)->value = v;
            return;
        }
        break;
    }

    if (obj->cls == ObjClass::Array) {
        auto* arr = static_cast<DynArray*>(obj);
        if (key == rt.atom.length.get()) {
            const double n = toNumber(rt, v);
            if (n < 0 || n != std::floor(n) || n > 4294967295.0)
                throwError(rt, ErrorCode::RangeError, "invalid array length");
            if (obj->frozen)
                return;
            if (!rt.ctx.options.memoryLimit && n > double(kMaxDenseArrayLength))
                throwError(rt, ErrorCode::RangeError, "arrays are dense; this length is too large");
            arr->resize(std::size_t(n));
            return;
        }
        if (key->kind == CellKind::String) {
            std::uint32_t index = 0;
            if (arrayIndexOf(static_cast<StringCell*>(key)->text(), index)) {
                if (obj->frozen || (index >= arr->size() && !obj->extensible))
                    return;
                if (index >= arr->size()) {
                    if (index > arr->size() + (1u << 22))
                        throwError(rt, ErrorCode::RangeError,
                                   "arrays are dense; this index would leave too large a gap");
                    arr->resize(index + 1);
                }
                arr->put(index, v);
                return;
            }
        }
    }

    if (obj->frozen || !obj->extensible)
        return;
    obj->putOwn(key, v);
}

// --------------------------------------------------------- inline caches ---

namespace {

/// The site of an access, the first access to a property in this function making the table.
inline PropertySite* siteOf(const FunctionCode& code, std::uint32_t site) noexcept
{
    if (site == kNoSite)
        return nullptr;
    if (code.sites.empty())
        code.sites.assign(code.siteCount, PropertySite());
    return &code.sites[site];
}

/// What a site that is about to be written over knew.
inline void overwriteCensus(const PropertySite* site, const DynObject* obj) noexcept
{
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
    if (!site->shape)
        SCRIPT_CENSUS(LearnFirst);
    else if (site->shape == obj->shape || site->moreFind(obj->shape) >= 0)
        SCRIPT_CENSUS(LearnStaleEpoch);
    else if (site->moreCount == PropertySite::kMoreShapes)
        SCRIPT_CENSUS(LearnResetFullSite);
    else
        SCRIPT_CENSUS(LearnReplace);
#else
    (void)site;
    (void)obj;
#endif
}

/// A plain read site with no room for one more receiver shape, whose entries all still hold: it becomes megamorphic and
/// stays as it is, rather than forget what it knows for a shape that is one of many.
inline bool fullAndCurrent(Runtime& rt, PropertySite* site, const DynObject* obj) noexcept
{
    if (!site->plainRead() || site->moreCount != PropertySite::kMoreShapes || obj->shape == site->shape ||
        site->moreFind(obj->shape) >= 0 || (site->anyHolder() && site->epoch != rt.ctx.protoEpoch))
        return false;
    site->megamorphic = true;
    SCRIPT_CENSUS(LearnResetFullSite);
    return true;
}

/// A read that missed: do it the long way and teach the site, when what it finds will stay where it is.
Value getPropertyLearning(Runtime& rt, const Value& base, GCObject* key, PropertySite* site)
{
    DynObject* obj = asObject(base);
    SCRIPT_CENSUS(LearnTotal);
    // A pending prototype is made before anything up the chain could answer in its place.
    if (key == rt.atom.prototype.get())
        ensurePrototype(rt, obj);
    if (!site || !obj || !obj->shape || key->kind != CellKind::String) {
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
        if (!site)
            SCRIPT_CENSUS(LearnNoSite);
        else if (!obj)
            SCRIPT_CENSUS(LearnNotObject);
        else if (!obj->shape)
            SCRIPT_CENSUS(LearnNoShape);
        else
            SCRIPT_CENSUS(LearnKeyNotString);
#endif
        if (site)
            ++site->misses;
        return getProperty(rt, base, key);
    }
    // An array answers `length` and its indices itself, and a string object its `length`, ahead of any table. Any other
    // name is in the tables, an array's included: `Array.prototype` is one, and where `push` and `map` are.
    std::uint32_t index = 0;
    const bool answeredApart = key == rt.atom.length.get() || arrayIndexOf(static_cast<StringCell*>(key)->text(), index);
    // A typed array anywhere on the way answers for anything that reads as a number.
    double numeric = 0;
    const bool numericName = numericKey(key, numeric);
    if (numericName) {
        for (DynObject* cursor = obj; cursor; cursor = cursor->proto.get()) {
            if (cursor->cls == ObjClass::TypedArray)
                return getProperty(rt, base, key);
        }
    }
    if ((obj->cls == ObjClass::StringObject || obj->cls == ObjClass::Array) && answeredApart)
        return getProperty(rt, base, key);
    // Whether every object on the chain answers this name by its own table and nothing else: a proxy's handler answers
    // for it, and a host object may.
    bool ordinaryChain = true;
    DynObject* cursor = obj;
    for (; cursor; cursor = cursor->proto.get()) {
        if (cursor->fnKindIsProxy() || (cursor->rare && cursor->rare->nativeSlot))
            ordinaryChain = false;
        if (cursor != obj && answeredApart && (cursor->cls == ObjClass::StringObject || cursor->cls == ObjClass::Array)) {
            SCRIPT_CENSUS(LearnPresentUnlearnable);
            break;
        }
        const Prop* p = cursor->findOwn(key);
        if (!p)
            continue;
        const std::uint32_t at = std::uint32_t(p - cursor->props.data());
        if (cursor->accessorOf(*p)) {
            // A getter that is a function, called with the receiver each time; the property itself stays put.
            if (!p->value.isObject() || cursor == obj) {
                SCRIPT_CENSUS(LearnPresentUnlearnable);
                break;
            }
            site->shape = obj->shape;
            site->holder = cursor;
            site->addTo = nullptr;
            site->getter = true;
            site->index = at;
            site->epoch = rt.ctx.protoEpoch;
            site->moreCount = 0;
            const Value getter = p->value;
            return callValue(rt, getter, base, {});
        }
        if (site->plainRead() && obj->shape != site->shape && site->moreFind(obj->shape) < 0 &&
            site->moreCount < PropertySite::kMoreShapes) {
            // One more receiver shape. One whose property is up the chain needs every such entry to share an epoch.
            DynObject* where = cursor == obj ? nullptr : cursor;
            const bool sharesEpoch = !site->anyHolder() || site->epoch == rt.ctx.protoEpoch;
            if (!where || sharesEpoch) {
                if (where && !site->anyHolder())
                    site->epoch = rt.ctx.protoEpoch;
                site->addShape(obj->shape, at, where);
                SCRIPT_CENSUS(LearnAddShape);
                return p->value;
            }
        }
        if (fullAndCurrent(rt, site, obj))
            return p->value;
        overwriteCensus(site, obj);
        site->shape = obj->shape;
        site->holder = cursor == obj ? nullptr : cursor;
        site->addTo = nullptr;
        site->getter = false;
        site->index = at;
        site->epoch = rt.ctx.protoEpoch;
        site->moreCount = 0;
        return p->value;
    }
    // On no object of the chain, which nothing but the tables could have answered: the site learns that as a property of
    // `absentHolder`, kept while the receiver's shape and `protoEpoch` stay, since giving the receiver the property
    // changes its shape and giving any prototype one moves the epoch. An array or a string object answers `length` and
    // its indices, and a typed array numbers, apart from their tables; a pending `prototype` is made when asked for.
    if (!cursor && ordinaryChain && !answeredApart && !numericName && key != rt.atom.prototype.get()) {
        DynObject* const absent = rt.absentHolder.get();
        assert(absent->props.size() == 1 && absent->props[0].value.isUndefined());
        if (site->plainRead() && obj->shape != site->shape && site->moreFind(obj->shape) < 0 &&
            site->moreCount < PropertySite::kMoreShapes) {
            if (!site->anyHolder() || site->epoch == rt.ctx.protoEpoch) {
                if (!site->anyHolder())
                    site->epoch = rt.ctx.protoEpoch;
                site->addShape(obj->shape, 0, absent);
                SCRIPT_CENSUS(LearnAddShape);
                return Value::undefined();
            }
        }
        // The walk has shown it is nowhere: a full site keeps what it knows, and the answer needs no second walk.
        if (fullAndCurrent(rt, site, obj)) {
            SCRIPT_CENSUS(LearnAbsent);
            return Value::undefined();
        }
        overwriteCensus(site, obj);
        site->shape = obj->shape;
        site->holder = absent;
        site->addTo = nullptr;
        site->getter = false;
        site->index = 0;
        site->epoch = rt.ctx.protoEpoch;
        site->moreCount = 0;
        return Value::undefined();
    }
    if (!cursor)
        SCRIPT_CENSUS(LearnAbsent);
    ++site->misses;
    return getProperty(rt, base, key);
}

inline Value getPropertySiteOnce(Runtime& rt, const Value& base, GCObject* key, PropertySite* site)
{
    if (site && base.type() == Type::Object && detail::Access::ptr(base)->kind == CellKind::Object) {
        auto* obj = static_cast<DynObject*>(detail::Access::ptr(base));
        if (obj->shape && obj->shape == site->shape) {
            if (!site->holder)
                return obj->props[site->index].value;
            if (site->epoch == rt.ctx.protoEpoch) {
                if (site->getter) {
                    const Value getter = site->holder->props[site->index].value;
                    return callValue(rt, getter, base, {});
                }
                return site->holder->props[site->index].value;
            }
        } else if (obj->shape && site->moreCount) {
            const int i = site->moreFind(obj->shape);
            if (i >= 0) {
                if (DynObject* where = site->moreHolder[i]) {
                    if (site->epoch == rt.ctx.protoEpoch)
                        return where->props[site->moreIndex[i]].value;
                } else {
                    return obj->props[site->moreIndex[i]].value;
                }
            }
        }
    }
    return getPropertyLearning(rt, base, key, site);
}

/// `base.key`, with what the site knows; the site remembers what kind of value it was, for native code to count on.
inline Value getPropertySite(Runtime& rt, const FunctionCode& code, const Value& base, GCObject* key, std::uint32_t siteIndex)
{
    PropertySite* site = siteOf(code, siteIndex);
    Value v = getPropertySiteOnce(rt, base, key, site);
    if (site)
        site->see(v);
    return v;
}

void setPropertyLearning(Runtime& rt, const Value& base, GCObject* key, const Value& v, PropertySite* site)
{
    DynObject* obj = asObject(base);
    Shape* const before = obj ? obj->shape : nullptr;
    if (site)
        ++site->misses;
    if (!site || !before || key->kind != CellKind::String || obj->cls == ObjClass::Array ||
        obj->cls == ObjClass::StringObject || obj->cls == ObjClass::TypedArray) {
        setProperty(rt, base, key, v);
        return;
    }
    if (const Prop* own = obj->findOwn(key)) {
        if ((obj->attrsOf(*own) & (PropAccessor | PropWritable)) == PropWritable) {
            if (site->shape) {
                site->addStore(before, std::uint32_t(own - obj->props.data()), nullptr);
                setProperty(rt, base, key, v);
                return;
            }
            site->getter = false;
            site->moreCount = 0;
            site->shape = before;
            site->holder = nullptr;
            site->addTo = nullptr;
            site->index = std::uint32_t(own - obj->props.data());
        }
        setProperty(rt, base, key, v);
        return;
    }
    const std::size_t count = obj->props.size();
    setProperty(rt, base, key, v);
    // It went on the end of the table, with the plain attributes: the same will happen for this shape as long as nothing
    // on the prototype chain changes, since nothing there has a setter for it now.
    if (obj->shape && obj->shape != before && obj->props.size() == count + 1 && obj->keyAt(count) == key &&
        obj->attrsAt(count) == PropDefault) {
        // Objects whose fields arrive in different orders: `a.left = x` where `a` may or may not have its `right` yet.
        const bool adds = site->anyAdds();
        if (site->shape && before != site->shape && (!adds || site->epoch == rt.ctx.protoEpoch)) {
            site->epoch = rt.ctx.protoEpoch;
            site->addStore(before, std::uint32_t(count), obj->shape);
            return;
        }
        site->shape = before;
        site->holder = nullptr;
        site->getter = false;
        site->moreCount = 0;
        site->addTo = obj->shape;
        site->epoch = rt.ctx.protoEpoch;
    }
}

/// `base.key = v`, with what the site knows.
inline void setPropertySite(Runtime& rt, const FunctionCode& code, const Value& base, GCObject* key, const Value& v,
                            std::uint32_t siteIndex)
{
    PropertySite* site = siteOf(code, siteIndex);
    if (site && base.type() == Type::Object && detail::Access::ptr(base)->kind == CellKind::Object) {
        auto* obj = static_cast<DynObject*>(detail::Access::ptr(base));
        if (obj->shape && obj->shape == site->shape) {
            if (!site->addTo) {
                obj->props[site->index].value = v;
                return;
            }
            if (site->epoch == rt.ctx.protoEpoch) {
                obj->appendKnown(v, site->addTo);
                return;
            }
        } else if (obj->shape && site->moreCount) {
            const int i = site->moreFind(obj->shape);
            if (i >= 0) {
                if (Shape* to = site->moreAddTo[i]) {
                    if (site->epoch == rt.ctx.protoEpoch) {
                        obj->appendKnown(v, to);
                        return;
                    }
                } else {
                    obj->props[site->moreIndex[i]].value = v;
                    return;
                }
            }
        }
    }
    setPropertyLearning(rt, base, key, v, site);
}

}  // namespace

/// A definition that went on the end of an object of shape `before`, leading to `after`: the first the site has seen, or
/// one more while it has room. A base class's fields go on objects of each class derived from it.
static void learnDefinition(Runtime& rt, PropertySite& site, Shape* before, std::uint32_t index, Shape* after)
{
    if (site.shape) {
        if (site.addTo)
            site.addStore(before, index, after);
        return;
    }
    site.shape = before;
    site.addTo = after;
    site.index = index;
    site.epoch = rt.ctx.protoEpoch;
}

void defineFieldAt(Runtime& rt, PropertySite* site, DynObject* obj, GCObject* key, Value v)
{
    Shape* const before = obj->shape;
    if (site && before && site->addTo) {
        if (Shape* to = site->definesFrom(before)) {
            obj->appendKnown(std::move(v), to);
            return;
        }
    }
    const std::size_t count = obj->props.size();
    const bool plain = before && key->kind == CellKind::String && key != rt.atom.protoName.get() && obj->cls == ObjClass::Plain;
    obj->putOwn(key, std::move(v));
    if (site && plain && obj->shape != before && obj->props.size() == count + 1 && obj->keyAt(count) == key &&
        obj->attrsAt(count) == PropDefault)
        learnDefinition(rt, *site, before, std::uint32_t(count), obj->shape);
}

void definePrivateAt(Runtime& rt, PropertySite* site, DynObject* obj, GCObject* key, Value v)
{
    Shape* const before = obj->shape;
    // What the site saw: this shape, which lacks the name, and the one adding it leads to.
    if (site && before && site->addTo) {
        Shape* to = site->definesFrom(before);
        if (to && to->key.get() == key) {
            obj->appendKnown(std::move(v), to);
            return;
        }
    }
    if (obj->findOwn(key))
        throwError(rt, ErrorCode::TypeError, "this object has that private member already");
    const std::size_t count = obj->props.size();
    obj->putOwn(key, std::move(v), std::uint8_t(PropWritable));
    if (site && before && obj->cls == ObjClass::Plain && obj->shape != before && obj->props.size() == count + 1 &&
        obj->keyAt(count) == key)
        learnDefinition(rt, *site, before, std::uint32_t(count), obj->shape);
}


bool hasProperty(Runtime& rt, const Value& base, GCObject* key)
{
    if (base.isString()) {
        StringCell* s = asString(base);
        std::uint32_t index = 0;
        if (key->kind == CellKind::String &&
            arrayIndexOf(static_cast<StringCell*>(key)->text(), index))
            return index < s->text().size();
    }
    DynObject* obj = asObject(base);
    if (!obj)
        obj = hostProtoOf(rt, base);
    if (!obj) {
        if (base.isNullish())
            throwError(rt, ErrorCode::TypeError, "'in' needs an object on the right");
        return false;
    }
    if (key == rt.atom.prototype.get())
        ensurePrototype(rt, obj);
    for (DynObject* cursor = obj; cursor; cursor = cursor->proto.get()) {
        if (cursor->fnKindIsProxy())
            return proxyHas(rt, asProxy(cursor), key);
        if (cursor->cls == ObjClass::StringObject && key->kind == CellKind::String) {
            if (StringCell* text = asString(static_cast<DynWrapper*>(cursor)->primitive)) {
                std::uint32_t index = 0;
                if (key == rt.atom.length.get() || (arrayIndexOf(static_cast<StringCell*>(key)->text(), index) && index < text->text().size()))
                    return true;
            }
        }
        if (cursor->cls == ObjClass::Array) {
            auto* arr = static_cast<DynArray*>(cursor);
            std::uint32_t index = 0;
            if (arrayElementKey(arr, key, index))
                return true;
            if (key == rt.atom.length.get())
                return true;
        }
        if (cursor->cls == ObjClass::TypedArray) {
            double index = 0;
            if (numericKey(key, index))
                return typedArrayHas(static_cast<DynTypedArray*>(cursor), index);
        }
        if (cursor->findOwn(key))
            return true;
    }
    return false;
}

bool deleteProperty(Runtime& rt, const Value& base, GCObject* key)
{
    DynObject* obj = asObject(base);
    if (!obj)
        return true;
    if (obj->fnKindIsProxy())
        return proxyDelete(rt, asProxy(obj), key);
    if (key == rt.atom.prototype.get())
        ensurePrototype(rt, obj);
    if (obj->cls == ObjClass::Array && key->kind == CellKind::String) {
        auto* arr = static_cast<DynArray*>(obj);
        std::uint32_t index = 0;
        if (arrayIndexOf(static_cast<StringCell*>(key)->text(), index)) {
            if (index < arr->size() && arr->hasElement(index)) {
                if (obj->frozen)
                    return false;
                arr->makeHole(index);
                return true;
            }
            if (!obj->findOwn(key))
                return true;
        }
    }
    if (obj->cls == ObjClass::TypedArray) {
        double index = 0;
        if (numericKey(key, index))
            return !typedArrayHas(static_cast<DynTypedArray*>(obj), index);
    }
    if (obj->frozen)
        return false;
    return obj->deleteOwn(key);
}

Vec<Value> ownKeys(Runtime& rt, DynObject* obj, bool enumerableOnly,
                           bool includeSymbols)
{
    Vec<Value> keys;
    ensurePrototype(rt, obj);
    if (obj->fnKindIsProxy()) {
        for (const Value& k : ownPropertyKeys(rt, obj)) {
            if (k.isSymbol() && !includeSymbols)
                continue;
            if (enumerableOnly) {
                Ref<GCObject> key = toPropertyKey(rt, k);
                Descriptor d;
                if (!getOwnProperty(rt, obj, key.get(), d) || !d.enumerable)
                    continue;
            }
            keys.push_back(k);
        }
        return keys;
    }
    if (obj->cls == ObjClass::Array) {
        auto* arr = static_cast<DynArray*>(obj);
        for (std::uint32_t i = 0; i < arr->size(); ++i) {
            if (arr->hasElement(i))
                keys.push_back(rt.str(numberToString(i)));
        }
        // `length` is an own property, only not an enumerable one.
        if (!enumerableOnly)
            keys.push_back(detail::Access::make(Type::String, rt.atom.length.get()));
    }
    if (obj->cls == ObjClass::StringObject) {
        auto* w = static_cast<DynWrapper*>(obj);
        if (StringCell* s = asString(w->primitive)) {
            for (std::uint32_t i = 0; i < s->text().size(); ++i)
                keys.push_back(rt.str(numberToString(i)));
            if (!enumerableOnly)
                keys.push_back(detail::Access::make(Type::String, rt.atom.length.get()));
        }
    }
    if (obj->cls == ObjClass::TypedArray) {
        const std::size_t count = static_cast<DynTypedArray*>(obj)->length;
        for (std::size_t i = 0; i < count; ++i)
            keys.push_back(rt.str(numberToString(double(i))));
    }
    for (std::size_t i = 0; i < obj->props.size(); ++i) {
        if (enumerableOnly && !(obj->attrsAt(i) & PropEnumerable))
            continue;
        GCObject* const key = obj->keyAt(i);
        if (key->kind == CellKind::Symbol) {
            if (includeSymbols && !static_cast<SymbolCell*>(key)->isPrivate)
                keys.push_back(detail::Access::make(Type::Symbol, key));
            continue;
        }
        keys.push_back(detail::Access::make(Type::String, key));
    }
    // Names that are array indexes come first, in order, whenever they were added: an array's own elements among them,
    // and any index it keeps as a named property.
    if (obj->cls != ObjClass::Array || !obj->props.empty()) {
        const auto indexOf = [](const Value& k, double& out) {
            if (k.type() != Type::String)
                return false;
            const StringView text = static_cast<StringCell*>(detail::Access::ptr(k))->text();
            if (text.empty() || text.size() > 10 || (text[0] == u'0' && text.size() > 1))
                return false;
            double n = 0;
            for (const Char c : text) {
                if (c < u'0' || c > u'9')
                    return false;
                n = n * 10 + double(c - u'0');
            }
            out = n;
            return n < 4294967295.0;
        };
        std::vector<std::pair<double, Value>> numbered;
        Vec<Value> named;
        for (const Value& k : keys) {
            double n = 0;
            if (indexOf(k, n))
                numbered.emplace_back(n, k);
            else
                named.push_back(k);
        }
        if (!numbered.empty()) {
            std::stable_sort(numbered.begin(), numbered.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
            keys.clear();
            for (const auto& entry : numbered)
                keys.push_back(entry.second);
            keys.insert(keys.end(), named.begin(), named.end());
        }
    }
    return keys;
}

bool getElementByNumber(Runtime& rt, const Value& base, const Value& key, Value& out)
{
    if (!key.isDouble())
        return false;
    DynObject* o = asObject(base);
    if (!o)
        return false;
    const double d = detail::Access::r8(key);
    if (o->cls == ObjClass::TypedArray) {
        auto* ta = static_cast<DynTypedArray*>(o);
        if (d >= 0 && d < double(ta->length) && d == std::floor(d)) {
            out = typedArrayGet(rt, ta, std::size_t(d));
            return true;
        }
        if (d < 0 || d != std::floor(d) || d >= double(ta->length)) {
            // Any number is answered by the array itself, as no element.
            if (!std::isnan(d) && !(d == 0 && std::signbit(d)) && d >= 0) {
                out = Value::undefined();
                return true;
            }
        }
        return false;
    }
    if (o->cls == ObjClass::Array) {
        auto* arr = static_cast<DynArray*>(o);
        if (d >= 0 && d < double(arr->size()) && d == std::floor(d) && arr->hasElement(std::size_t(d))) {
            out = arr->at(std::size_t(d));
            return true;
        }
    }
    return false;
}

bool setElementByNumber(Runtime& rt, const Value& base, const Value& key, const Value& v)
{
    if (!key.isDouble())
        return false;
    DynObject* o = asObject(base);
    if (!o)
        return false;
    const double d = detail::Access::r8(key);
    if (o->cls == ObjClass::TypedArray) {
        if (d >= 0 && d == std::floor(d)) {
            typedArraySet(rt, static_cast<DynTypedArray*>(o), d, v);
            return true;
        }
        return false;
    }
    if (o->cls == ObjClass::Array) {
        auto* arr = static_cast<DynArray*>(o);
        if (d >= 0 && d < double(arr->size()) && d == std::floor(d) && arr->hasElement(std::size_t(d)) && !arr->frozen && arr->props.empty()) {
            arr->put(std::size_t(d), v);
            return true;
        }
    }
    return false;
}

Value getIndex(Runtime& rt, const Value& base, std::uint32_t i)
{
    if (DynArray* arr = asArray(base)) {
        if (i < arr->size())
            return arr->at(i);
        return Value::undefined();
    }
    if (DynObject* o = asObject(base); o && o->cls == ObjClass::TypedArray) {
        auto* ta = static_cast<DynTypedArray*>(o);
        return i < ta->length ? typedArrayGet(rt, ta, i) : Value::undefined();
    }
    return getProperty(rt, base, rt.intern(numberToString(i)));
}

void setIndex(Runtime& rt, const Value& base, std::uint32_t i, const Value& v)
{
    if (DynArray* arr = asArray(base)) {
        if (i < arr->size()) {
            arr->put(i, v);
            return;
        }
    }
    setProperty(rt, base, rt.intern(numberToString(i)), v);
}

std::uint32_t lengthOf(Runtime& rt, const Value& v)
{
    if (DynArray* arr = asArray(v))
        return std::uint32_t(arr->size());
    if (StringCell* s = asString(v))
        return std::uint32_t(s->text().size());
    const double n = toNumber(rt, getProperty(rt, v, rt.atom.length.get()));
    if (std::isnan(n) || n <= 0)
        return 0;
    return std::uint32_t(std::min(n, 4294967295.0));
}

// ----------------------------------------------------------- operators ---

Value appendForLocal(Runtime& rt, const Value& x, const Value& y, std::uint32_t counts)
{
    if (x.isString() && (y.isString() || y.isNumber())) {
        StringCell* s = asString(x);
        String digits;
        StringView tail;
        if (y.isString()) {
            tail = asString(y)->text();
        } else {
            digits = numberToString(numberOf(y));
            tail = digits;
        }
        const std::size_t length = std::size_t(s->length) + tail.size();
        if (length > 0xFFFFFFF0u)
            return add(rt, x, y);
        // The local and `x` hold the only counts, so the old value is not seen again once the result is stored over it.
        if (!s->interned && s->rc == counts && s->capacity() >= length) {
            std::memmove(s->mutableChars() + s->length, tail.data(), tail.size() * sizeof(Char));
            s->length = std::uint32_t(length);
            s->hash_ = 0;
            return x;
        }
        // Room for as much again: a loop that appends takes linear time, not square.
        if (length >= 32) {
            rt.ctx.reserve(length * 2 * sizeof(Char));
            StringCell* grown = rt.ctx.newStringRoom(s->text(), tail, length * 2);
            return detail::Access::adopt(Type::String, grown);
        }
    }
    return add(rt, x, y);
}

Value add(Runtime& rt, const Value& a, const Value& b)
{
    const Value pa = toPrimitive(rt, a, 0);
    const Value pb = toPrimitive(rt, b, 0);
    if (pa.isString() || pb.isString())
    {
        // The other side as a string of its own, so a long string plus a number is a rope too and nothing is copied.
        const Value sa = pa.isString() ? pa : rt.str(toStringValue(rt, pa));
        const Value sb = pb.isString() ? pb : rt.str(toStringValue(rt, pb));
        return rt.ctx.concat(asString(sa), asString(sb));
    }
    if (pa.isBigInt() || pb.isBigInt())
        return numericSlow(rt, bigint::BinaryOp::Add, pa, pb);
    return Value(toNumber(rt, pa) + toNumber(rt, pb));
}

int compare(Runtime& rt, const Value& a, const Value& b)
{
    const Value pa = toPrimitive(rt, a, 1);
    const Value pb = toPrimitive(rt, b, 1);
    if (pa.isString() && pb.isString()) {
        const StringView x = asString(pa)->text();
        const StringView y = asString(pb)->text();
        if (x < y)
            return -1;
        return x == y ? 0 : 1;
    }
    if (pa.isBigInt() || pb.isBigInt()) {
        if (pa.isBigInt() && pb.isBigInt())
            return bigint::compare(bigint::cellOf(pa), bigint::cellOf(pb));
        if (pa.isBigInt() && pb.isString()) {
            Value parsed;
            if (!bigint::parseString(rt, asString(pb)->text(), parsed))
                return 2;
            return bigint::compare(bigint::cellOf(pa), bigint::cellOf(parsed));
        }
        if (pa.isString()) {
            Value parsed;
            if (!bigint::parseString(rt, asString(pa)->text(), parsed))
                return 2;
            return bigint::compare(bigint::cellOf(parsed), bigint::cellOf(pb));
        }
        if (pa.isBigInt())
            return bigint::compareDouble(bigint::cellOf(pa), toNumber(rt, pb));
        const int order = bigint::compareDouble(bigint::cellOf(pb), toNumber(rt, pa));
        return order == 2 ? 2 : -order;
    }
    const double x = toNumber(rt, pa);
    const double y = toNumber(rt, pb);
    if (std::isnan(x) || std::isnan(y))
        return 2;
    if (x < y)
        return -1;
    return x == y ? 0 : 1;
}

bool looseEquals(Runtime& rt, const Value& a, const Value& b)
{
    if (a.type() == b.type() || (a.isNumber() && b.isNumber()))
        return strictEquals(a, b);
    if (a.isNullish() && b.isNullish())
        return true;
    if (a.isNullish() || b.isNullish())
        return false;
    if (a.isNumber() && b.isString())
        return numberOf(a) == stringToNumber(asString(b)->text());
    if (a.isString() && b.isNumber())
        return stringToNumber(asString(a)->text()) == numberOf(b);
    if (a.isBigInt() && b.isNumber())
        return bigint::compareDouble(bigint::cellOf(a), numberOf(b)) == 0;
    if (a.isNumber() && b.isBigInt())
        return bigint::compareDouble(bigint::cellOf(b), numberOf(a)) == 0;
    if (a.isBigInt() && b.isString()) {
        Value parsed;
        return bigint::parseString(rt, asString(b)->text(), parsed) && bigint::equal(bigint::cellOf(a), bigint::cellOf(parsed));
    }
    if (a.isString() && b.isBigInt())
        return looseEquals(rt, b, a);
    if (a.isBool())
        return looseEquals(rt, Value(boolOf(a) ? 1.0 : 0.0), b);
    if (b.isBool())
        return looseEquals(rt, a, Value(boolOf(b) ? 1.0 : 0.0));
    if (a.isObject() && !b.isObject() && !b.isSymbol())
        return looseEquals(rt, toPrimitive(rt, a, 0), b);
    if (b.isObject() && !a.isObject() && !a.isSymbol())
        return looseEquals(rt, a, toPrimitive(rt, b, 0));
    return false;
}

void objectSpread(Runtime& rt, DynObject* target, const Value& src)
{
    if (DynObject* from = asObject(src)) {
        for (const Value& key : ownKeys(rt, from, true, false)) {
            Ref<GCObject> k = toPropertyKey(rt, key);
            target->putOwn(k.get(), getProperty(rt, src, k.get()));
        }
    } else if (StringCell* s = asString(src)) {
        for (std::uint32_t i = 0; i < s->text().size(); ++i)
            target->putOwn(rt.intern(numberToString(i)), rt.str(s->text().substr(i, 1)));
    }
}

DynArray* newArgumentsObject(Runtime& rt, const Value* args, std::size_t count)
{
    DynArray* out = rt.newArray(count);
    for (std::size_t i = 0; i < count; ++i)
        out->append(args[i]);
    if (rt.argumentsProto)
        out->setProto(rt.argumentsProto.get());
    return out;
}

bool instanceOf(Runtime& rt, const Value& object, const Value& ctor)
{
    DynFunction* fn = asFunction(ctor);
    if (!fn) {
        // Any object may answer for itself through `Symbol.hasInstance`; only without one does it have to be callable.
        DynObject* target = asObject(ctor);
        if (!target)
            throwError(rt, ErrorCode::TypeError, "the right side of 'instanceof' is not an object");
        const Value custom = getPropertyOfObject(rt, target, rt.sym.hasInstance.get(), ctor);
        if (!custom.isNullish()) {
            if (!asFunction(custom))
                throwError(rt, ErrorCode::TypeError, "Symbol.hasInstance is not a function");
            return toBoolean(callValue(rt, custom, ctor, {object}));
        }
        throwError(rt, ErrorCode::TypeError, "the right side of 'instanceof' is not callable");
    }
    // A function straight off Function.prototype, with nothing on that chain defining `Symbol.hasInstance` since the
    // prototypes last changed, has no custom test to call.
    bool plain = false;
    if (fn->proto.get() == rt.functionProto.get() && !fn->findOwn(rt.sym.hasInstance.get())) {
        if (rt.hasInstanceAbsentAt != rt.ctx.protoEpoch) {
            bool found = false;
            for (DynObject* cursor = rt.functionProto.get(); cursor && !found; cursor = cursor->proto.get())
                found = cursor->findOwn(rt.sym.hasInstance.get()) != nullptr;
            if (!found)
                rt.hasInstanceAbsentAt = rt.ctx.protoEpoch;
        }
        plain = rt.hasInstanceAbsentAt == rt.ctx.protoEpoch;
    }
    if (!plain) {
        Value custom = getPropertyOfObject(rt, fn, rt.sym.hasInstance.get(), ctor);
        if (asFunction(custom))
            return toBoolean(callValue(rt, custom, ctor, {object}));
    }
    DynObject* obj = asObject(object);
    DynObject* start = obj ? obj->proto.get() : hostProtoOf(rt, object);
    if (!start)
        return false;
    ensurePrototype(rt, fn);
    const Prop* own = plain ? fn->findOwn(rt.atom.prototype.get()) : nullptr;
    Value proto = own && !fn->accessorOf(*own) ? own->value : getPropertyOfObject(rt, fn, rt.atom.prototype.get(), ctor);
    DynObject* target = asObject(proto);
    if (!target)
        throwError(rt, ErrorCode::TypeError, "the constructor has no object prototype");
    for (DynObject* cursor = start; cursor; cursor = cursor->proto.get()) {
        if (cursor == target)
            return true;
    }
    return false;
}

// --------------------------------------------------------------- calls ---

namespace {

Value execute(Runtime& rt, Frame& frame);

/// The body of a function first called, compiled where every closure of it sees it. A mistake in it is a SyntaxError
/// of this call.
void compileLazyBody(Runtime& rt, const FunctionCode& code)
{
    try {
        compileLazy(rt, const_cast<FunctionCode&>(code));
    } catch (Exception&) {
        throw;
    } catch (const Error& e) {
        throwError(rt, e.code() == ErrorCode::CompileError ? ErrorCode::SyntaxError : e.code(), e.what());
    }
}

/// What native code compiled later may take the parameters to be.
inline void noteArguments(const FunctionCode& code, const Value* args, std::size_t argc) noexcept
{
#if SCRIPT_ENABLE_DYN_JIT
    if (code.argsNotNumber == ~0u)
        return;
    const std::size_t arity = std::min<std::size_t>(std::size_t(std::max(code.arity, 0)), 32);
    for (std::size_t i = 0; i < arity; ++i) {
        if (i >= argc || !args[i].isDouble()) {
            code.argsNotNumber |= 1u << i;
        } else {
            const double d = detail::Access::r8(args[i]);
            if (!(d >= -2147483648.0 && d <= 2147483647.0) || double(std::int32_t(d)) != d || (d == 0 && std::signbit(d)))
                code.argsNotInt |= 1u << i;
        }
    }
#else
    (void)code;
    (void)args;
    (void)argc;
#endif
}

/// Arguments as a pointer and a count, read the way a vector of them is.
struct ArgView
{
    const Value* p;
    std::size_t n;
    std::size_t size() const noexcept { return n; }
    const Value* data() const noexcept { return p; }
    const Value& operator[](std::size_t i) const noexcept { return p[i]; }
};

/// Push a frame, run it, pop it. `newTarget` is set for construction. With `take`, the arguments are the caller's to
/// give away: they move into the frame instead of being copied.
Value invokeBytecode(Runtime& rt, DynFunction* fn, const Value& thisValue, Value* argv, std::size_t argc,
                     DynFunction* newTarget, bool take)
{
    const ArgView args{argv, argc};
    if (fn->code->lazy)
        compileLazyBody(rt, *fn->code);
    const FunctionCode& code = *fn->code;
    // What a rest parameter or `arguments` is made of is read after the parameters are set.
    take = take && !code.hasRest && code.argumentsSlot == FunctionCode::kNoSlot;
#if SCRIPT_ENABLE_DYN_JIT
    // What a derived constructor's native code reads first thing, before anything it calls could change it.
    rt.jitNewTarget = newTarget;
    if (code.jitEntry)
        return enterNative(rt, fn, code, thisValue, args.data(), args.size());
    if (!code.jitRefused && !code.isGenerator && !code.isAsync && rt.ctx.options.jit.mode != JitOptions::Mode::Off &&
        (rt.ctx.options.jit.mode == JitOptions::Mode::Eager || ++code.jitHotness >= code.jitThreshold(rt.ctx.options.jit.threshold)) &&
        compileNative(rt, code)) {
        rt.jitNewTarget = newTarget;
        return enterNative(rt, fn, code, thisValue, args.data(), args.size());
    }
#endif
    noteArguments(code, args.data(), args.size());
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
    censusInterpretedCall(code);
#endif
    Frame& frame = rt.acquireFrame(rt.frames.size());
    frame.begin(fn, &code, thisValue, newTarget);
    rt.frames.push_back(&frame);
    struct PopFrame
    {
        Runtime* rt;
        Frame* frame;
        ~PopFrame()
        {
            rt->frames.pop_back();
            frame->end();
        }
    } popper{&rt, &frame};

    const std::size_t plain = std::min<std::size_t>(
        code.hasRest ? std::size_t(code.arity) : args.size(), code.numLocals);
    if (take) {
        for (std::size_t i = 0; i < plain && i < args.size(); ++i)
            frame.locals[i] = std::move(argv[i]);
    } else {
        for (std::size_t i = 0; i < plain && i < args.size(); ++i)
            frame.locals[i] = args[i];
    }
    if (code.hasRest) {
        DynArray* rest = rt.newArray(args.size() > std::size_t(code.arity)
                                        ? args.size() - std::size_t(code.arity)
                                        : 0);
        for (std::size_t i = std::size_t(code.arity); i < args.size(); ++i)
            rest->append(args[i]);
        const std::size_t slot = std::size_t(code.arity);
        if (slot < frame.locals.size())
            frame.locals[slot] = detail::Access::adopt(Type::Object, rest);
        else
            detail::decRef(rest);
    }
    if (code.argumentsSlot != FunctionCode::kNoSlot) {
        Value v = detail::Access::adopt(Type::Object, newArgumentsObject(rt, args.data(), args.size()));
        if (code.argumentsBoxed) {
            auto* cell = rt.newCell<Box>();
            cell->value = v;
            frame.cells[code.argumentsSlot].reset(cell, true);
        } else {
            frame.locals[code.argumentsSlot] = v;
        }
    }

    return execute(rt, frame);
}

Value invokeBytecode(Runtime& rt, DynFunction* fn, const Value& thisValue, const std::vector<Value>& args,
                     DynFunction* newTarget)
{
    return invokeBytecode(rt, fn, thisValue, const_cast<Value*>(args.data()), args.size(), newTarget, false);
}

Value callNative(Runtime& rt, DynFunction* fn, const Value& thisValue,
                 const std::vector<Value>& args, bool isNew)
{
    CallInfo info = detail::Access::makeCallInfo(rt.ctx.owner, &thisValue, &args, isNew);
    ContextImpl::ActiveEngine active(rt.ctx, EngineKind::Dynamic);
    try {
        return fn->native(info);
    } catch (...) {
        rethrowAsScript(rt);
    }
}

struct DepthGuard
{
    Runtime& rt;
    explicit DepthGuard(Runtime& r) : rt(r)
    {
        // The depth limit is a count of frames; the thread's own stack may be smaller than the limit assumes (a worker
        // thread with 256 KiB, say), so the real headroom is checked too.
        if (++rt.ctx.callDepth > rt.ctx.options.stackLimit || nativeStackLow()) {
            --rt.ctx.callDepth;
            throwError(rt, ErrorCode::StackOverflow, "maximum call depth exceeded");
        }
    }
    ~DepthGuard() { --rt.ctx.callDepth; }
};

Value callInternal(Runtime& rt, DynFunction* fn, const Value& thisValue,
                   const std::vector<Value>& args, bool isNew, DynFunction* newTarget)
{
    DepthGuard guard(rt);
    switch (fn->fnKind) {
        case FnKind::Native:
            return callNative(rt, fn, thisValue, args, isNew);
        case FnKind::Proxy:
            return proxyCall(rt, static_cast<DynProxy*>(fn), thisValue, args);
        case FnKind::Bound: {
            ContextImpl::ArgBuffer buffer(rt.ctx);
            std::vector<Value>& merged = buffer.args;
            merged.assign(fn->boundArgs.begin(), fn->boundArgs.end());
            merged.insert(merged.end(), args.begin(), args.end());
            DynFunction* target = fn->boundTarget.get();
            return callInternal(rt, target, isNew ? thisValue : fn->boundThis, merged, isNew,
                                newTarget);
        }
        default:
            return invokeBytecode(rt, fn, thisValue, args, newTarget);
    }
}

}  // namespace

Value callValue(Runtime& rt, const Value& callee, const Value& thisValue,
                const std::vector<Value>& args)
{
    DynFunction* fn = asFunction(callee);
    if (!fn)
        throwError(rt, ErrorCode::TypeError, toUtf8(toStringValue(rt, callee)) +
                                                 " is not a function");
    if (fn->isClassConstructor)
        throwError(rt, ErrorCode::TypeError,
                   "Cannot call a class constructor " + (fn->name.empty() ? std::string() : toUtf8(fn->name) + " ") + "without |new|");
    return callInternal(rt, fn, thisValue, args, false, nullptr);
}

/// Whether `new` can be used on this.
bool isConstructor(Runtime& rt, DynFunction* fn)
{
    if (fn->fnKind == FnKind::Bound)
        return isConstructor(rt, fn->boundTarget.get());
    if (fn->fnKind == FnKind::Proxy)
        return static_cast<DynProxy*>(fn)->constructible;
    if (fn->isArrow || fn == rt.functionProto.get())
        return false;
    if (fn->fnKind == FnKind::Native)
        return fn->isNativeConstructor;
    return !(fn->code && (fn->code->isGenerator || fn->code->isAsync || fn->code->isMethod));
}

static void runFieldInit(Runtime& rt, DynFunction* ctor, const Value& self)
{
    if (ctor->fieldInit)
        callInternal(rt, ctor->fieldInit.get(), self, {}, false, nullptr);
}

Value constructValue(Runtime& rt, const Value& callee, const std::vector<Value>& args, DynFunction* newTarget)
{
    return constructValue(rt, callee, args.data(), args.size(), newTarget, &args);
}

Value constructValue(Runtime& rt, const Value& callee, const Value* argv, std::size_t argc, DynFunction* newTarget,
                     const std::vector<Value>* asVector)
{
    // The arguments as a vector only for what takes them so: a bound function, a proxy, a native constructor.
    struct Args
    {
        ContextImpl& ctx;
        const Value* p;
        std::size_t n;
        const std::vector<Value>* given;
        std::optional<ContextImpl::ArgBuffer> made;
        const Value* data() const noexcept { return p; }
        std::size_t size() const noexcept { return n; }
        const std::vector<Value>& vector()
        {
            if (given)
                return *given;
            made.emplace(ctx);
            made->args.assign(p, p + n);
            given = &made->args;
            return made->args;
        }
    } args{rt.ctx, argv, argc, asVector, std::nullopt};
    DynFunction* fn = asFunction(callee);
    if (!fn || !isConstructor(rt, fn))
        throwError(rt, ErrorCode::TypeError, (fn && !fn->name.empty() ? toUtf8(fn->name) : std::string("value")) + " is not a constructor");
    if (!newTarget)
        newTarget = fn;
    if (fn->fnKind == FnKind::Bound) {
        // The bound arguments come first (ECMA-262 10.4.1.2).
        std::vector<Value> merged(fn->boundArgs.begin(), fn->boundArgs.end());
        const std::vector<Value>& rest = args.vector();
        merged.insert(merged.end(), rest.begin(), rest.end());
        return constructValue(rt, detail::Access::make(Type::Object, fn->boundTarget.get()), merged,
                              newTarget == fn ? fn->boundTarget.get() : newTarget);
    }
    if (fn->fnKind == FnKind::Proxy)
        return proxyConstruct(rt, static_cast<DynProxy*>(fn), args.vector(), newTarget == fn ? nullptr : newTarget);
    // A derived class has no object until `super()` gives it one.
    if (fn->isDerivedConstructor)
        return callInternal(rt, fn, Value::undefined(), args.vector(), true, newTarget);

    // A function's own plain `prototype`, as it nearly always is, read where it is.
    Value protoValue;
    const Prop* ownProto = newTarget->prototypePending ? nullptr : newTarget->findOwn(rt.atom.prototype.get());
    if (ownProto && !newTarget->accessorOf(*ownProto) && !newTarget->fnKindIsProxy())
        protoValue = ownProto->value;
    else
        protoValue = getPropertyOfObject(rt, newTarget, rt.atom.prototype.get(), detail::Access::make(Type::Object, newTarget));
    DynObject* proto = asObject(protoValue);
    // A built-in whose new target has no usable prototype keeps the one it gives its own kind.
    const bool keepNativeProto = !proto;
    if (!proto)
        proto = rt.objectProto.get();
    // Room for what objects made the same way have gone on to hold.
    Shape* root = rt.rootShapeFor(proto);
    DynObject* self = rt.newObjectSized(proto, root ? std::min<std::uint32_t>(root->expect, 32) : 0);
    const Value thisValue = detail::Access::adopt(Type::Object, self);
    runFieldInit(rt, fn, thisValue);

    Value result;
    if (fn->fnKind == FnKind::Bytecode) {
        DepthGuard guard(rt);
        result = invokeBytecode(rt, fn, thisValue, const_cast<Value*>(args.data()), args.size(), newTarget, false);
    } else {
        result = callInternal(rt, fn, thisValue, args.vector(), true, newTarget);
    }
    if (!result.isObject())
        return thisValue;
    // A built-in makes its own kind of object, which a class extending it inherits from the class.
    if (fn->fnKind == FnKind::Native && newTarget != fn && !keepNativeProto) {
        if (DynObject* made = asObject(result))
            made->setProto(proto);
    }
    return result;
}

#if !SCRIPT_ENABLE_DYN_JIT
// Without native code for the dynamic languages a callback loop is a plain call each time.
struct CallbackLoop::Session
{};

CallbackLoop::CallbackLoop(Runtime& rt, const Value& callee) : rt_(rt), callee_(callee) {}

CallbackLoop::~CallbackLoop() = default;

Value CallbackLoop::slow(const Value& thisValue, std::initializer_list<Value> args)
{
    ContextImpl::ArgBuffer buffer(rt_.ctx);
    buffer.args.assign(args.begin(), args.end());
    return callValue(rt_, callee_, thisValue, buffer.args);
}

Value CallbackLoop::operator()(const Value& thisValue, std::initializer_list<Value> args)
{
    return slow(thisValue, args);
}

Value CallbackLoop::ofTwoNumbers(double a, double b)
{
    return (*this)(Value::undefined(), {Value(a), Value(b)});
}

double CallbackLoop::numberOfTwoNumbers(double a, double b)
{
    return toNumber(rt_, ofTwoNumbers(a, b));
}

Value CallbackLoop::withArgs(const Value& thisValue, const Value* args, std::size_t count)
{
    ContextImpl::ArgBuffer buffer(rt_.ctx);
    buffer.args.assign(args, args + count);
    return callValue(rt_, callee_, thisValue, buffer.args);
}
#endif

Value invokeMethod(Runtime& rt, const Value& object, GCObject* name,
                   const std::vector<Value>& args)
{
    const Value fn = getProperty(rt, object, name);
    return callValue(rt, fn, object, args);
}

// ------------------------------------------------------------ closures ---

/// A generator's or async function's object differs from a plain function's in what it inherits, and in what `prototype` it
/// has. False if it is neither.
static bool setUpCoroutineFunction(Runtime& rt, DynFunction* fn, const FunctionCode& code)
{
    if (!code.isGenerator && !code.isAsync)
        return false;
    if (!code.isGenerator) {
        fn->setProto(rt.asyncFunctionProto.get());
        return true;
    }
    fn->setProto(code.isAsync ? rt.asyncGeneratorFunctionProto.get() : rt.generatorFunctionProto.get());
    DynObject* proto = rt.newObject(code.isAsync ? rt.asyncGeneratorProto.get() : rt.generatorProto.get());
    fn->putOwn(rt.atom.prototype.get(), detail::Access::adopt(Type::Object, proto), PropWritable);
    return true;
}

namespace {
/// The string every closure of `code` is named by, made once.
const Value& nameValueOf(Runtime& rt, const FunctionCode& code)
{
    if (!code.nameValue.isString())
        code.nameValue = rt.str(code.wideName);
    return code.nameValue;
}
}  // namespace

// Takes the code as the closure instruction holds it: one of another constness would be a copy made and dropped.
Value makeClosureForNative(Runtime& rt, const std::shared_ptr<FunctionCode>& code, DynFunction* parent,
                           Box* const* boxes)
{
    DynFunction* fn = rt.newFunction();
    Value handle = detail::Access::adopt(Type::Object, fn);
    fn->fnKind = FnKind::Bytecode;
    fn->code = code;
    fn->name = code->wideName;
    fn->arity = code->length;
    fn->isArrow = code->isArrow;
    fn->isClassConstructor = code->isClassConstructor;
    fn->isDerivedConstructor = code->isDerivedConstructor;
    fn->props.reserve(3);
    fn->upvalues.reserve(code->upvals.size());
    for (std::size_t i = 0; i < code->upvals.size(); ++i)
        fn->upvalues.emplace_back(boxes[i]);
    if (parent && code->isArrow)
        fn->homeObject = parent->homeObject;
    fn->putOwn(rt.atom.length.get(), Value(double(code->length)), PropConfigurable);
    fn->putOwn(rt.atom.name.get(), nameValueOf(rt, *code), PropConfigurable);
    if (!setUpCoroutineFunction(rt, fn, *code) && !code->isArrow && !code->isClassConstructor)
        fn->prototypePending = true;
    return handle;
}

Value makeClosure(Runtime& rt, const std::shared_ptr<const FunctionCode>& code, Frame* parent,
                  bool withPrototype)
{
    DynFunction* fn = rt.newFunction();
    fn->fnKind = FnKind::Bytecode;
    fn->code = code;
    fn->name = code->wideName;
    fn->arity = code->length;
    fn->isArrow = code->isArrow;
    fn->isClassConstructor = code->isClassConstructor;
    fn->isDerivedConstructor = code->isDerivedConstructor;

    fn->props.reserve(3);
    fn->upvalues.reserve(code->upvals.size());
    for (const UpvalDesc& desc : code->upvals) {
        if (!parent) {
            fn->upvalues.emplace_back();
            continue;
        }
        if (desc.fromParentLocal)
            fn->upvalues.push_back(parent->cells[desc.index]);
        else
            fn->upvalues.push_back(parent->fn->upvalues[desc.index]);
    }
    if (parent && parent->fn && code->isArrow)
        fn->homeObject = parent->fn->homeObject;

    fn->putOwn(rt.atom.length.get(), Value(double(code->length)), PropConfigurable);
    fn->putOwn(rt.atom.name.get(), nameValueOf(rt, *code), PropConfigurable);
    if (!setUpCoroutineFunction(rt, fn, *code) && withPrototype && !code->isArrow && !code->isClassConstructor)
        fn->prototypePending = true;
    return detail::Access::adopt(Type::Object, fn);
}

Value evalString(Runtime& rt, const Value& source, Frame* caller, const EvalScope* scope)
{
    if (!rt.ctx.options.runtimeCode)
        throwError(rt, ErrorCode::EvalError, "eval is disabled: the engine runs only the source its host gives it");
    StringCell* text = asString(source);
    if (!text)
        return source;
    std::shared_ptr<FunctionCode> code;
    try {
        auto utf8 = std::make_shared<const std::string>(toUtf8(text->text()));
        Parser parser(*utf8, "<eval>", /*typescript=*/false);
        NodePtr program = parser.parseProgram();
        code = scope && caller ? compileEval(rt, *program, "<eval>", *scope, utf8)
                               : compileProgram(rt, *program, "<eval>", /*sloppyThis=*/true, utf8);
    } catch (Exception&) {
        throw;
    } catch (const Error& e) {
        throwError(rt, e.code() == ErrorCode::CompileError ? ErrorCode::SyntaxError : e.code(), e.what());
    }
    rt.adoptEvalCode(code);
    if (!scope || !caller)
        return runProgram(rt, code);
    Value closure = makeClosure(rt, code, caller, /*withPrototype=*/false);
    return callValue(rt, closure, caller->thisValue, {});
}

Value runProgram(Runtime& rt, const std::shared_ptr<const FunctionCode>& code)
{
    // A program is never `new`ed, so it gets no prototype object: that object
    // and the function would form a cycle only the collector could free, one
    // per run, and a rule engine runs the same program millions of times.
    Value closure = makeClosure(rt, code, nullptr, /*withPrototype=*/false);
    DynFunction* fn = asFunction(closure);
    const Value globalValue = detail::Access::make(Type::Object, rt.globalObject.get());
    DepthGuard guard(rt);
    return invokeBytecode(rt, fn, globalValue, {}, nullptr);
}

// --------------------------------------------------------- iteration ---

Value getIterator(Runtime& rt, const Value& obj)
{
    const Value method = getProperty(rt, obj, rt.sym.iterator.get());
    if (!asFunction(method))
        throwError(rt, ErrorCode::TypeError,
                   toUtf8(toStringValue(rt, obj)) + " is not iterable");
    const Value iterator = callValue(rt, method, obj, {});
    if (!iterator.isObject())
        throwError(rt, ErrorCode::TypeError, "the iterator is not an object");
    return iterator;
}

bool iteratorStep(Runtime& rt, const Value& iterator, Value& out)
{
    // No result object to make and take apart when `next` is the one it started with.
    if (DynObject* o = asObject(iterator); o && o->cls == ObjClass::ArrayIterator && o->proto.get() == rt.arrayIteratorProto.get() && o->props.empty()) {
        const Prop* next = rt.arrayIteratorProto->findOwn(rt.atom.next.get());
        if (next && detail::Access::ptr(next->value) == rt.intrinsics[Runtime::ArrayIteratorNext].get())
            return arrayIteratorStep(rt, static_cast<DynArrayIterator*>(o), out);
    }
    // A generator whose `next` is the one generators start with is resumed here, with no result object between.
    if (DynObject* o = asObject(iterator); o && o->cls == ObjClass::Generator && o->props.empty() && o->proto &&
                                           static_cast<DynCoroutine*>(o)->coKind == DynCoroutine::Kind::Generator) {
        // The generator function's own prototype object, with nothing in it, then the generators' prototype, whose
        // `next` is checked again only when some prototype has changed.
        DynObject* proto = o->proto.get();
        bool plain = proto->props.empty() && proto->proto.get() == rt.generatorProto.get();
        if (plain && rt.generatorNextEpoch != rt.ctx.protoEpoch + 1) {
            // Where `next` is stays so until some prototype gains or loses a property; what is there may change.
            const Prop* next = rt.generatorProto->findOwn(rt.atom.next.get());
            plain = next != nullptr;
            if (plain) {
                rt.generatorNextIndex = std::uint32_t(next - rt.generatorProto->props.data());
                rt.generatorNextEpoch = rt.ctx.protoEpoch + 1;
            }
        }
        if (plain) {
            const Prop& next = rt.generatorProto->props[rt.generatorNextIndex];
            plain = !rt.generatorProto->accessorOf(next) &&
                    detail::Access::ptr(next.value) == rt.intrinsics[Runtime::GeneratorNext].get();
        }
        if (plain) {
            Value step;
            switch (generatorStep(rt, static_cast<DynCoroutine*>(o), DynCoroutine::Resume::Next, Value::undefined(), step)) {
                case GeneratorStep::Done:
                    return false;
                case GeneratorStep::Yielded:
                    out = std::move(step);
                    return true;
                default:
                    if (!step.isObject())
                        throwError(rt, ErrorCode::TypeError, "the iterator result is not an object");
                    if (toBoolean(getProperty(rt, step, rt.atom.done.get())))
                        return false;
                    out = getProperty(rt, step, rt.atom.value.get());
                    return true;
            }
        }
    }
    const Value result = invokeMethod(rt, iterator, rt.atom.next.get(), {});
    if (!result.isObject())
        throwError(rt, ErrorCode::TypeError, "the iterator result is not an object");
    // One `iterResult` made, as a generator's are: both are plain properties where it put them.
    if (DynObject* r = asObject(result); r && r->shape && r->shape == rt.iterDoneShape) {
        if (toBoolean(r->props[1].value))
            return false;
        out = r->props[0].value;
        return true;
    }
    if (toBoolean(getProperty(rt, result, rt.atom.done.get())))
        return false;
    out = getProperty(rt, result, rt.atom.value.get());
    return true;
}

void iteratorClose(Runtime& rt, const Value& iterator)
{
    if (!iterator.isObject())
        return;
    const Value fn = getProperty(rt, iterator, rt.intern("return"));
    if (!asFunction(fn))
        return;
    try {
        callValue(rt, fn, iterator, {});
    } catch (const Exception&) {
        // A failure while closing must not mask the reason we are unwinding.
    }
}

Vec<Value> iterableToVector(Runtime& rt, const Value& iterable)
{
    if (DynArray* arr = asArray(iterable)) {
        // Fast path: a plain array with the untouched built-in iterator (`Array.prototype[Symbol.iterator]` and the array
        // iterator's `next` as made, no `return` anywhere: as `scriptDynIterIsPlain` asks).
        const Prop* iterate = rt.arrayProto->findOwn(rt.sym.iterator.get());
        const Prop* next = rt.arrayIteratorProto->findOwn(rt.atom.next.get());
        GCObject* const returnName = rt.intern("return");
        if (arr->proto.get() == rt.arrayProto.get() && !arr->findOwn(rt.sym.iterator.get()) && iterate &&
            detail::Access::ptr(iterate->value) == rt.intrinsics[Runtime::ArrayValues].get() && next &&
            detail::Access::ptr(next->value) == rt.intrinsics[Runtime::ArrayIteratorNext].get() &&
            !rt.arrayIteratorProto->findOwn(returnName) && !rt.iteratorProto->findOwn(returnName) &&
            !rt.objectProto->findOwn(returnName))
        {
            Vec<Value> items;
            items.reserve(arr->size());
            for (std::size_t i = 0; i < arr->size(); ++i)
                items.push_back(arr->at(i));
            return items;
        }
    }
    Vec<Value> out;
    const Value iterator = getIterator(rt, iterable);
    Value item = Value::undefined();
    while (iteratorStep(rt, iterator, item)) {
        // An iterator is script, and may never finish. Each step is a short call that does not run long enough to
        // reach the interpreter's own poll, so this loop has to offer the interrupt handler and the memory limit its
        // chance itself; the vector it fills is not charged to any cell yet.
        checkLongLoop(rt, out.size(), out.size() * sizeof(Value) * 2);
        out.push_back(item);
    }
    return out;
}

// ------------------------------------------------- what native code needs ---

Value getPropertyForNative(Runtime& rt, const FunctionCode& code, const Value& base, std::uint32_t operand)
{
    SCRIPT_CENSUS(GetPropForNative);
    return getPropertySite(rt, code, base, code.atoms[operand & kAtomMask].get(), operand >> kSiteShift);
}

void setPropertyForNative(Runtime& rt, const FunctionCode& code, const Value& base, std::uint32_t operand, const Value& v)
{
    SCRIPT_CENSUS(SetPropForNative);
    setPropertySite(rt, code, base, code.atoms[operand & kAtomMask].get(), v, operand >> kSiteShift);
}

Value getGlobalForNative(Runtime& rt, GCObject* key)
{
    SCRIPT_CENSUS(GetGlobalForNative);
    const Prop* p = rt.globalObject->findOwn(key);
    if (p && !rt.globalObject->accessorOf(*p))
        return p->value;
    const Value g = detail::Access::make(Type::Object, rt.globalObject.get());
    if (!p && !hasProperty(rt, g, key))
        throwError(rt, ErrorCode::ReferenceError, toUtf8(static_cast<StringCell*>(key)->text()) + " is not defined");
    return getProperty(rt, g, key);
}

void setGlobalForNative(Runtime& rt, GCObject* key, const Value& v)
{
    setProperty(rt, detail::Access::make(Type::Object, rt.globalObject.get()), key, v);
}

void throwValueForNative(Runtime& rt, const Value& v)
{
    throwValue(rt, v);
}

void classSetupForNative(Runtime& rt, bool hasSuper, const Value& superValue, const Value& ctorValue)
{
    DynFunction* ctor = asFunction(ctorValue);
    DynFunction* super = asFunction(superValue);
    if (hasSuper && !super && !superValue.isNull())
        throwError(rt, ErrorCode::TypeError, "a class can only extend a constructor or null");
    DynObject* protoParent = super ? asObject(getPropertyOfObject(rt, super, rt.atom.prototype.get(), superValue))
                                   : (hasSuper ? nullptr : rt.objectProto.get());
    DynObject* proto = rt.newObject(protoParent);
    Value protoValue = detail::Access::adopt(Type::Object, proto);
    proto->putOwn(rt.atom.constructor.get(), ctorValue, PropWritable | PropConfigurable);
    ctor->putOwn(rt.atom.prototype.get(), protoValue, 0);
    ctor->homeObject.reset(proto);
    ctor->isClassConstructor = true;
    // What Python's classes are not: see `Node::allocatesThis`.
    ctor->isDerivedConstructor = hasSuper && ctor->code && ctor->code->isDerivedConstructor;
    if (super)
        ctor->setProto(super);
}

void defineMemberForNative(Runtime& rt, int mode, DynObject* target, GCObject* key, const Value& v)
{
    (void)rt;
    if (mode == 3) {
        target->putOwn(key, v);
        return;
    }
    if (DynFunction* m = asFunction(v))
        m->homeObject.reset(target);
    if (mode == 0) {
        target->putOwn(key, v, PropWritable | PropConfigurable);
        return;
    }
    Prop* existing = target->findOwn(key);
    if (!existing || !target->accessorOf(*existing))
        existing = &target->putOwn(key, Value::undefined(), PropEnumerable | PropConfigurable | PropAccessor);
    if (mode == 1)
        existing->value = v;
    else
        target->setSetter(*existing, v);
}

bool forInStep(Runtime& rt, DynArray* keys, std::size_t at, Value* out)
{
    // The names, then the object they are of: a name it no longer has is taken out (a name deleted before it is visited
    // is not visited). A proxy is not asked again (its keys were looked at when they were listed).
    for (;;) {
        if (at + 1 >= keys->size())
            return false;
        const Value k = keys->at(at);
        const Value src = keys->at(keys->size() - 1);
        DynObject* obj = asObject(src);
        if (!obj || obj->fnKindIsProxy() || hasProperty(rt, src, rt.intern(asString(k)->text()))) {
            *out = k;
            return true;
        }
        keys->removeRange(at, at + 1);
    }
}

DynArray* forInKeysForNative(Runtime& rt, const Value& src)
{
    DynArray* keys = rt.newArray();
    Value keysValue = detail::Access::adopt(Type::Object, keys);
    // A primitive's keys are those of its wrapper: a string's indexes, then what the prototypes have.
    const Value from = src.isNullish() ? src : toObject(rt, src);
    if (DynObject* obj = asObject(from)) {
        GcList seen;
        for (DynObject* cursor = obj; cursor; cursor = cursor->proto.get()) {
            for (const Value& k : ownKeys(rt, cursor, true, false)) {
                GCObject* atom = rt.intern(asString(k)->text());
                if (std::find(seen.begin(), seen.end(), atom) != seen.end())
                    continue;
                seen.push_back(atom);
                keys->append(k);
            }
        }
    }
    keys->append(from);  // (last: `forInStep`)
    detail::incRef(keys);
    return keys;
}

// ---------------------------------------------------------- dispatch ---

namespace {

bool findHandler(Frame& frame, const Value& exception)
{
    for (const Handler& h : frame.code->handlers) {
        if (frame.pc < h.start || frame.pc >= h.end)
            continue;
        frame.stack.resize(h.stackDepth);
        if (h.kind != HandlerKind::Finally) {
            frame.stack.push_back(exception);
        } else {
            frame.pendingException = exception;
            frame.subStack.push_back(kRethrow);
        }
        frame.pc = h.target;
        return true;
    }
    return false;
}

Value startCoroutine(Runtime& rt, Frame& frame, std::uint32_t pc);

/// `super(...)`: the constructor above `ctor`, made to make `this`, which then gets `ctor`'s fields.
Value superCall(Runtime& rt, DynFunction* ctor, DynFunction* newTarget, const std::vector<Value>& args, const Value& thisNow)
{
    DynObject* above = ctor->proto.get();
    DynFunction* super = above ? asFunction(detail::Access::make(Type::Object, above)) : nullptr;
    if (!super || !isConstructor(rt, super))
        throwError(rt, ErrorCode::TypeError, "the super class is not a constructor");
    Value made = constructValue(rt, detail::Access::make(Type::Object, super), args, newTarget);
    if (!thisNow.isUndefined())
        throwError(rt, ErrorCode::ReferenceError, "super() has already been called");
    return made;
}

#if SCRIPT_ENABLE_DYN_JIT
namespace {
/// Bytes of loop body a call has to run, per byte of the function, before it is compiled in the middle of running.
std::uint64_t osrWorkPerByte()
{
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
    static const std::uint64_t perByte = [] {
        const char* v = std::getenv("SCRIPT_JIT_OSR_WORK");
        return v ? std::uint64_t(std::atol(v)) : std::uint64_t(kOsrWorkPerByte);
    }();
    return perByte;
#else
    return kOsrWorkPerByte;
#endif
}
}  // namespace
#endif

/// The keyed cache of a `GetElem` or `SetElem` site: `o[k]` for the key and shape it last met is the own data property at
/// a known place. `forWrite` wants it writable, and an object nothing inherits from, whose writes no cache has to see.
static Prop* keyedHit(const FunctionCode& code, std::uint32_t site, const Value& base, const Value& key) noexcept
{
    if (site >= code.elemKeyed.size())
        return nullptr;
    const KeyedSite& k = code.elemKeyed[site];
    DynObject* o = asObject(base);
    if (!k.key || !o || o->shape != k.shape || detail::Access::ptr(key) != k.key || !(key.isSymbol() || key.isString()))
        return nullptr;
    return &o->props[k.index];
}

static void keyedLearn(const FunctionCode& code, std::uint32_t site, const Value& base, GCObject* key, bool forWrite)
{
    DynObject* o = asObject(base);
    if (!o || !o->shape || o->fnKindIsProxy() || (forWrite && (o->isProto || o->frozen)))
        return;
    const Prop* p = o->findOwn(key);
    if (!p || !o->shape)
        return;
    const std::size_t index = std::size_t(p - o->props.data());
    const std::uint8_t attrs = o->attrsAt(index);
    if ((attrs & PropAccessor) || (forWrite && !(attrs & PropWritable)))
        return;
    if (code.elemKeyed.size() < code.elemSaw.size())
        code.elemKeyed.resize(code.elemSaw.size());
    code.elemKeyed[site] = {key, o->shape, std::uint32_t(index)};
}

}  // namespace

Value superCallForNative(Runtime& rt, const Value* given, std::size_t count, bool spread)
{
    DynFunction* ctor = asFunction(given[0]);
    ContextImpl::ArgBuffer buffer(rt.ctx);
    if (spread) {
        // The arguments as one array, made by the spread.
        DynArray* items = asArray(given[3]);
        for (std::size_t i = 0; items && i < items->size(); ++i)
            buffer.args.push_back(items->at(i));
    } else {
        buffer.args.assign(given + 3, given + count);
    }
    return superCall(rt, ctor, asFunction(given[1]), buffer.args, given[2]);
}

void bindThis(Runtime& rt, const Value& ctor, const Value& made, const Value& bound)
{
    if (!bound.isUndefined())
        throwError(rt, ErrorCode::ReferenceError, "super() has already been called");
    runFieldInit(rt, asFunction(ctor), made);
}

Value getElementForNative(Runtime& rt, const FunctionCode& code, const Value& base, const Value& key, std::uint32_t site,
                          bool& hit)
{
    hit = false;
    if (const Prop* p = keyedHit(code, site, base, key)) {
        SCRIPT_CENSUS(GetElemKeyedHit);
        hit = true;
        return p->value;
    }
    Ref<GCObject> name = toPropertyKey(rt, key);
    Value v = getProperty(rt, base, name.get());
    // A symbol, a private name above all, is where the cache pays; a string key at such a site is most often a property
    // up the chain or none, which the cache does not hold, and trying would cost every miss a search.
    if (key.isSymbol())
        keyedLearn(code, site, base, name.get(), false);
    return v;
}

/// SetFunctionName for a key worked out at run time: a function made without a name of its own takes the key's, a
/// symbol's as `[description]`, after `get ` or `set ` for an accessor. One that has a `name` of its own already (a class
/// with a static `name`) keeps it.
void nameFunctionByKey(Runtime& rt, const Value& fnValue, const Value& key, std::uint32_t prefix)
{
    DynFunction* fn = asFunction(fnValue);
    if (!fn)
        return;
    Prop* own = fn->findOwn(rt.atom.name.get());
    if (own && (fn->accessorOf(*own) || !own->value.isString() || asString(own->value)->length != 0))
        return;
    String name;
    if (key.isSymbol()) {
        const String& description = static_cast<SymbolCell*>(detail::Access::ptr(key))->description;
        if (!description.empty())
            name = u"[" + description + u"]";
    } else {
        name = toStringValue(rt, key);
    }
    if (prefix)
        name = (prefix == 1 ? u"get " : u"set ") + name;
    fn->name = name;
    const Value text = rt.str(name);
    if (own)
        own->value = text;
    else
        fn->putOwn(rt.atom.name.get(), text, PropConfigurable);
}

FunctionCode::~FunctionCode()
{
#if SCRIPT_ENABLE_DYN_JIT
    if (jitCode && jitRuntime)
        retireNative(*jitRuntime, *this);
#endif
}

namespace {

#if defined(SCRIPT_JIT_ENV_OVERRIDE)
/// SCRIPT_OP_PAIRS: how often each instruction follows each other one, what is worth fusing, printed at exit.
using OpPairTable = std::uint64_t[256][256];
OpPairTable& opPairCounts()
{
    static OpPairTable table = {};
    return table;
}
[[maybe_unused]] bool opPairs()
{
    static const bool on = [] {
        if (!std::getenv("SCRIPT_OP_PAIRS"))
            return false;
        std::atexit([] {
            struct Pair { std::uint64_t n; int a, b; };
            std::vector<Pair> all;
            std::uint64_t total = 0;
            for (int a = 0; a < 256; ++a)
                for (int b = 0; b < 256; ++b)
                    if (opPairCounts()[a][b]) {
                        all.push_back({opPairCounts()[a][b], a, b});
                        total += opPairCounts()[a][b];
                    }
            std::sort(all.begin(), all.end(), [](const Pair& x, const Pair& y) { return x.n > y.n; });
            for (std::size_t i = 0; i < all.size() && i < 40; ++i)
                std::fprintf(stderr, "pair %5.2f%%  %s %s\n", 100.0 * double(all[i].n) / double(total), opName(Op(all[i].a)), opName(Op(all[i].b)));
        });
        return true;
    }();
    return on;
}
#endif

/// The interpreter's copy of a function's code, with the pairs it does in one go marked.
const std::uint8_t* quickened(const FunctionCode& code)
{
    if (code.quick.size() == code.code.size())
        return code.quick.data();
    const std::vector<std::uint8_t>& c = code.code;
    code.quick = c;
    for (std::size_t pc = 0; pc < c.size();) {
        const Op op = Op(c[pc]);
        const std::size_t next = pc + 1 + std::size_t(operandsOf(op)) * 4;
        if (next >= c.size())
            break;
        const Op then = Op(c[next]);
        switch (op) {
            case Op::Lt:
            case Op::Le:
            case Op::Gt:
            case Op::Ge:
            case Op::Eq:
            case Op::Ne:
            case Op::StrictEq:
            case Op::StrictNe:
                if (then == Op::JumpIfFalse || then == Op::JumpIfTrue)
                    code.quick[pc] = std::uint8_t(Op::QCompareJump);
                break;
            case Op::GetLocal:
                if (then == Op::ToNumber && pc + 13 < c.size() && Op(c[pc + 8]) == Op::SetLocal && Op(c[pc + 13]) == Op::Pop &&
                    readOperand(c, pc + 9) == readOperand(c, pc + 1)) {
                    const Op a = Op(c[pc + 6]), b = Op(c[pc + 7]);
                    const Op step = a == Op::Dup ? b : b == Op::Dup ? a : Op::Nop;
                    if (step == Op::Inc || step == Op::Dec) {
                        code.quick[pc] = std::uint8_t(step == Op::Inc ? Op::QIncLocal : Op::QDecLocal);
                        break;
                    }
                }
                if (then == Op::GetLocal)
                    code.quick[pc] = std::uint8_t(Op::QGetLocal2);
                else if (then == Op::PushConst)
                    code.quick[pc] = std::uint8_t(Op::QGetLocalConst);
                else if (then == Op::GetProp)
                    code.quick[pc] = std::uint8_t(Op::QGetLocalProp);
                break;
            case Op::PushThis:
                if (then == Op::GetProp)
                    code.quick[pc] = std::uint8_t(Op::QThisProp);
                break;
            case Op::Dup:
                if (then == Op::SetLocal && next + 5 < c.size() && Op(c[next + 5]) == Op::Pop)
                    code.quick[pc] = std::uint8_t(Op::QSetLocalPop);
                break;
            default: break;
        }
        pc = next;
    }
    return code.quick.data();
}

/// What one instruction run the long way did: go on at `frame.pc`, or leave the call with the value given.
enum class Step : std::uint8_t
{
    Next,
    Leave,
};

/// One instruction, at `frame.pc`, with the frame's stack as it is: everything the interpreter does not do in its
/// own loop, and what it does there when the quick way does not apply.
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
/// SCRIPT_SLOW_OPS: how often each instruction took the long way, printed at exit.
std::uint64_t* slowOpCounts()
{
    static std::uint64_t* counts = [] () -> std::uint64_t* {
        if (!std::getenv("SCRIPT_SLOW_OPS"))
            return nullptr;
        static std::uint64_t table[256] = {};
        std::atexit([] {
            std::vector<std::pair<std::uint64_t, int>> all;
            for (int i = 0; i < 256; ++i)
                if (table[i])
                    all.push_back({table[i], i});
            std::sort(all.rbegin(), all.rend());
            for (std::size_t i = 0; i < all.size() && i < 30; ++i)
                std::fprintf(stderr, "slow %12llu  %s\n", static_cast<unsigned long long>(all[i].first), opName(Op(all[i].second)));
        });
        return table;
    }();
    return counts;
}

std::uint64_t censusTable[std::size_t(Census::Count)] = {};

const char* const kCensusNames[] = {
    "EpochSetProto", "EpochDropShape", "EpochAppendKnown", "EpochPutOwn", "EpochClearReferences", "EpochProtoDied",
    "LearnTotal", "LearnNoSite", "LearnNoShape", "LearnKeyNotString", "LearnNotObject", "LearnStaleEpoch",
    "LearnAddShape", "LearnResetFullSite", "LearnFirst", "LearnReplace", "LearnAbsent", "LearnPresentUnlearnable",
    "GetPropForNative", "SetPropForNative", "GetGlobalForNative", "GetElemTotal", "GetElemByNumber",
    "GetElemStringKey", "GetElemOtherKey", "DynCallTotal", "DynCallBuiltin", "DynCallBytecode", "DynCallBound",
    "DynCallOther", "NewThisTotal", "NewThisRefused", "NewThisFieldInit", "Bail", "SweepCalls", "SweepFreedNothing",
    "GetElemKeyedHit", "NewThisFieldInitGeneric", "DynCallBuiltinFast",
};
static_assert(sizeof(kCensusNames) / sizeof(kCensusNames[0]) == std::size_t(Census::Count), "a name per counter");

/// Never freed: the printer runs at exit, after static destructors may have run.
std::unordered_map<std::string, std::uint64_t>& censusNameCounts()
{
    static auto* counts = new std::unordered_map<std::string, std::uint64_t>();
    return *counts;
}

/// What the interpreter ran of one function, and what became of compiling it. Keyed by address: a function freed and
/// another made in its place share a line, which a census can live with.
struct CensusCode
{
    std::uint64_t calls = 0;
    std::uint64_t work = 0;
    bool compiled = false;
    std::string refusal;
    std::string where;  ///< name and line, kept here: the code may be gone by the time this is printed
};
std::unordered_map<const FunctionCode*, CensusCode>& censusCodes()
{
    static auto* codes = new std::unordered_map<const FunctionCode*, CensusCode>();
    return *codes;
}

/// Refused for a reason the compile to bytecode or the tiering policy gave, not the code generator.
const char* refusedBefore(const FunctionCode& code)
{
    if (code.isGenerator || code.isAsync)
        return "a generator or async function: native code only for its loops";
    if (!code.jitRefused)
        return nullptr;
    if (code.isDerivedConstructor && code.isClassConstructor)
        return "a derived class constructor";
    return "refused by the bytecode compiler: direct eval, or eval code";
}

CensusCode& censusCode(const FunctionCode& code)
{
    CensusCode& c = censusCodes()[&code];
    if (c.where.empty())
        c.where = (code.name.empty() ? std::string("<anon>") : code.name) + ":" + std::to_string(code.lineAt(0));
    if (c.refusal.empty() && !c.compiled)
        if (const char* why = refusedBefore(code))
            c.refusal = why;
    return c;
}

void printCodeCensus()
{
    struct Group
    {
        std::uint64_t calls = 0, functions = 0, work = 0;
    };
    std::unordered_map<std::string, Group> groups;
    for (const auto& kv : censusCodes()) {
        const CensusCode& c = kv.second;
        const std::string key = c.compiled ? "compiled" : !c.refusal.empty() ? "refused " + c.refusal : "notyet";
        Group& g = groups[key];
        g.calls += c.calls;
        g.work += c.work;
        ++g.functions;
    }
    // The functions behind the refusals, the most called first: `refusedfn <calls> <name:line> <why>`.
    std::vector<const CensusCode*> refused;
    for (const auto& kv : censusCodes())
        if (!kv.second.compiled && !kv.second.refusal.empty())
            refused.push_back(&kv.second);
    std::sort(refused.begin(), refused.end(), [](const CensusCode* a, const CensusCode* b) { return a->calls + a->work > b->calls + b->work; });
    for (std::size_t i = 0; i < refused.size() && i < 12; ++i)
        std::fprintf(stderr, "refusedfn %12llu %s %s\n", static_cast<unsigned long long>(refused[i]->calls + refused[i]->work),
                     refused[i]->where.c_str(), refused[i]->refusal.c_str());
    std::vector<std::pair<std::uint64_t, std::string>> order;
    for (const auto& kv : groups)
        order.push_back({kv.second.calls + kv.second.work, kv.first});
    std::sort(order.rbegin(), order.rend());
    for (const auto& [weight, key] : order) {
        const Group& g = groups[key];
        const std::size_t space = key.find(' ');
        const std::string kind = key.substr(0, space);
        const std::string text = space == std::string::npos ? std::string() : key.substr(space + 1);
        std::fprintf(stderr, "%s %14llu %8llu %12llu %s\n", kind.c_str(), static_cast<unsigned long long>(g.calls),
                     static_cast<unsigned long long>(g.functions), static_cast<unsigned long long>(g.work), text.c_str());
    }
}

const bool censusEnabled = [] {
    if (!std::getenv("SCRIPT_CENSUS"))
        return false;
    std::atexit([] {
        for (std::size_t i = 0; i < std::size_t(Census::Count); ++i)
            if (censusTable[i])
                std::fprintf(stderr, "census %-24s %14llu\n", kCensusNames[i], static_cast<unsigned long long>(censusTable[i]));
        std::vector<std::pair<std::uint64_t, std::string>> all;
        for (const auto& kv : censusNameCounts())
            all.push_back({kv.second, kv.first});
        std::sort(all.rbegin(), all.rend());
        for (std::size_t i = 0; i < all.size() && i < 40; ++i)
            std::fprintf(stderr, "names %14llu  %s\n", static_cast<unsigned long long>(all[i].first), all[i].second.c_str());
        printCodeCensus();
    });
    return true;
}();
}  // namespace

std::uint64_t* censusCounts() noexcept
{
    return censusTable;
}

bool censusOn() noexcept
{
    return censusEnabled;
}

void censusName(const std::string& text)
{
    if (censusEnabled)
        ++censusNameCounts()[text];
}

void censusInterpretedCall(const FunctionCode& code)
{
    if (censusEnabled)
        ++censusCode(code).calls;
}

void censusInterpretedWork(const FunctionCode& code)
{
    if (censusEnabled)
        ++censusCode(code).work;
}

void censusCompileOutcome(const FunctionCode& code, const std::string* refusal)
{
    if (!censusEnabled)
        return;
    CensusCode& c = censusCodes()[&code];
    c.compiled = !refusal;
    c.refusal = refusal ? *refusal : std::string();
}

namespace {
#endif

[[gnu::noinline]] Step slowStep(Runtime& rt, Frame& frame, Op op, Value& leaving)
{
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
    if (std::uint64_t* counts = slowOpCounts())
        ++counts[std::uint8_t(op)];
#endif
    const FunctionCode& code = *frame.code;
    std::uint32_t pc = frame.pc + 1;
    ValueStack& sp = frame.stack;
    auto pop = [&sp]() -> Value {
        Value v = std::move(sp.back());
        sp.pop_back();
        return v;
    };
    auto operandAt = [&](std::uint32_t at) { return readOperand(code.code, at); };
    /// The arguments of a call: either `argc` values on the stack or, for the
    /// spread forms, one array holding them all.
    auto popArgs = [&](std::vector<Value>& args, bool spread) {
        if (spread) {
            DynArray* items = asArray(sp.back());
            args.clear();
            args.reserve(items->size());
            for (std::size_t i = 0; i < items->size(); ++i)
                args.push_back(items->at(i));
            sp.pop_back();
        } else {
            const std::uint32_t argc = operandAt(pc);
            pc += 4;
            args.assign(std::make_move_iterator(sp.end() - argc), std::make_move_iterator(sp.end()));
            sp.resize(sp.size() - argc);
        }
    };
    auto fastIndex = [](const Value& base, const Value& key, DynArray*& arr, std::uint32_t& index) {
        if (key.type() != Type::Double)
            return false;
        DynObject* obj = asObject(base);
        if (!obj || obj->cls != ObjClass::Array)
            return false;
        const double d = detail::Access::r8(key);
        if (!(d >= 0 && d < 4294967295.0))
            return false;
        index = std::uint32_t(d);
        if (double(index) != d)
            return false;
        arr = static_cast<DynArray*>(obj);
        // A hole may stand for a property of that name, or one up the chain.
        return index < arr->size() && arr->hasElement(index);
    };
    /// Pop two operands, convert both to numbers left to right, push `f(a, b)`.
    auto numeric = [&](bigint::BinaryOp big, auto f) {
        {
            const std::size_t n = sp.size();
            Value& fa = sp[n - 2];
            Value& fb = sp[n - 1];
            if (fa.type() == Type::Double && fb.type() == Type::Double) {
                const double r = f(detail::Access::r8(fa), detail::Access::r8(fb));
                sp.pop_back();
                fa = Value(r);
                return;
            }
        }
        Value b = pop();
        Value a = pop();
        const Value x = toNumeric(rt, a);
        const Value y = toNumeric(rt, b);
        if (x.isBigInt() || y.isBigInt()) {
            sp.push_back(numericSlow(rt, big, x, y));
            return;
        }
        sp.emplace_back(f(numberOf(x), numberOf(y)));
    };

    switch (op) {
            case Op::Nop:
                break;
            case Op::PushUndefined:
                sp.push_back(Value::undefined());
                break;
            case Op::PushNull:
                sp.emplace_back(nullptr);
                break;
            case Op::PushTrue:
                sp.emplace_back(true);
                break;
            case Op::PushFalse:
                sp.emplace_back(false);
                break;
            case Op::PushConst:
                sp.push_back(code.consts[operandAt(pc)]);
                pc += 4;
                break;
            case Op::PushThis:
                if (code.sloppyThis && frame.thisValue.isNullish())
                    sp.push_back(detail::Access::make(Type::Object, rt.globalObject.get()));
                else
                    sp.push_back(frame.thisValue);
                break;
            case Op::PushCallee:
                sp.push_back(frame.fn ? detail::Access::make(Type::Object, frame.fn)
                                      : Value::undefined());
                break;
            case Op::Pop:
                sp.pop_back();
                break;
            case Op::PopN:
                sp.resize(sp.size() - operandAt(pc));
                pc += 4;
                break;
            case Op::Dup: {
                Value top = sp.back();
                sp.push_back(std::move(top));
                break;
            }
            case Op::Dup2: {
                Value low = sp[sp.size() - 2];
                Value high = sp.back();
                sp.push_back(std::move(low));
                sp.push_back(std::move(high));
                break;
            }
            case Op::Swap:
                std::swap(sp[sp.size() - 1], sp[sp.size() - 2]);
                break;
            case Op::Rot3: {
                Value top = pop();
                Value mid = pop();
                Value low = pop();
                sp.push_back(std::move(top));
                sp.push_back(std::move(low));
                sp.push_back(std::move(mid));
                break;
            }

            case Op::GetLocal:
                sp.push_back(frame.locals[operandAt(pc)]);
                pc += 4;
                break;
            case Op::SetLocal:
                code.noteLocalStore(operandAt(pc), sp.back());
                frame.locals[operandAt(pc)] = pop();
                pc += 4;
                break;
            case Op::GetCell: {
                const Ref<Box>& cell = frame.cells[operandAt(pc)];
                sp.push_back(cell ? cell->value : Value::undefined());
                pc += 4;
                break;
            }
            case Op::SetCell: {
                const Ref<Box>& cell = frame.cells[operandAt(pc)];
                if (cell)
                    cell->value = pop();
                else
                    sp.pop_back();
                pc += 4;
                break;
            }
            case Op::NewCell:
            case Op::RenewCell: {
                const std::uint32_t slot = operandAt(pc);
                auto* cell = rt.newCell<Box>();
                cell->value = op == Op::RenewCell && frame.cells[slot]
                                  ? frame.cells[slot]->value
                                  : Value::undefined();
                frame.cells[slot].reset(cell, true);
                pc += 4;
                break;
            }
            case Op::GetUpval: {
                const Ref<Box>& cell = frame.fn->upvalues[operandAt(pc)];
                sp.push_back(cell ? cell->value : Value::undefined());
                pc += 4;
                break;
            }
            case Op::SetUpval: {
                const Ref<Box>& cell = frame.fn->upvalues[operandAt(pc)];
                if (cell)
                    cell->value = pop();
                else
                    sp.pop_back();
                pc += 4;
                break;
            }

            case Op::GetGlobal: {
                GCObject* key = code.atoms[operandAt(pc)].get();
                pc += 4;
                const Prop* p = rt.globalObject->findOwn(key);
                if (p && !rt.globalObject->accessorOf(*p)) {
                    sp.push_back(p->value);
                    break;
                }
                const Value g = detail::Access::make(Type::Object, rt.globalObject.get());
                if (!p && !hasProperty(rt, g, key))
                    throwError(rt, ErrorCode::ReferenceError,
                               toUtf8(static_cast<StringCell*>(key)->text()) +
                                   " is not defined");
                sp.push_back(getProperty(rt, g, key));
                break;
            }
            case Op::SetGlobal: {
                GCObject* key = code.atoms[operandAt(pc)].get();
                pc += 4;
                setProperty(rt, detail::Access::make(Type::Object, rt.globalObject.get()),
                            key, pop());
                break;
            }
            case Op::DefGlobal: {
                GCObject* key = code.atoms[operandAt(pc)].get();
                const std::uint32_t attrs = operandAt(pc + 4);
                pc += 8;
                if (!rt.globalObject->findOwn(key))
                    rt.globalObject->putOwn(key, Value::undefined(), std::uint8_t(attrs));
                break;
            }
            case Op::TypeofGlobal: {
                GCObject* key = code.atoms[operandAt(pc)].get();
                pc += 4;
                const Value g = detail::Access::make(Type::Object, rt.globalObject.get());
                if (!hasProperty(rt, g, key)) {
                    sp.push_back(rt.str("undefined"));
                    break;
                }
                sp.push_back(rt.typeOfValue(getProperty(rt, g, key)));
                break;
            }
            case Op::DeleteGlobal: {
                GCObject* key = code.atoms[operandAt(pc)].get();
                pc += 4;
                sp.emplace_back(rt.globalObject->deleteOwn(key));
                break;
            }

            case Op::GetProp: {
                const std::uint32_t operand = operandAt(pc);
                pc += 4;
                Value r = getPropertySite(rt, code, sp.back(), code.atoms[operand & kAtomMask].get(),
                                          operand >> kSiteShift);
                sp.back() = std::move(r);
                break;
            }
            case Op::GetPropBound: {
                GCObject* key = code.atoms[operandAt(pc) & kAtomMask].get();
                pc += 4;
                Value base = pop();
                Value read = getProperty(rt, base, key);
                // Data attributes pay for one tag check; only a method read as a value goes further,
                // or a Python method JavaScript has no spelling of, which reads as undefined.
                if (asFunction(read) || read.isUndefined()) {
                    const Value py = getProperty(rt, detail::Access::make(Type::Object, rt.globalObject.get()), rt.intern(u"__py"));
                    const Value hook = py.isObject() ? getProperty(rt, py, rt.intern(u"bindRead")) : Value::undefined();
                    if (asFunction(hook))
                        read = callValue(rt, hook, Value::undefined(), {base, detail::Access::make(Type::String, key), read});
                }
                sp.push_back(std::move(read));
                break;
            }
            case Op::GetPropDup: {
                const std::uint32_t operand = operandAt(pc);
                pc += 4;
                Value fn = getPropertySite(rt, code, sp.back(), code.atoms[operand & kAtomMask].get(),
                                           operand >> kSiteShift);
                sp.push_back(std::move(fn));
                std::swap(sp[sp.size() - 1], sp[sp.size() - 2]);
                break;
            }
            case Op::SetProp: {
                const std::uint32_t operand = operandAt(pc);
                pc += 4;
                const std::size_t n = sp.size();
                setPropertySite(rt, code, sp[n - 2], code.atoms[operand & kAtomMask].get(), sp[n - 1],
                                operand >> kSiteShift);
                // Leaves the value, as an assignment expression does.
                std::swap(sp[n - 2], sp[n - 1]);
                sp.pop_back();
                break;
            }
            case Op::GetElem: {
                std::uint8_t& elemSaw = code.elemSaw[operandAt(pc)];
                pc += 4;
                const auto note = [&elemSaw](std::uint8_t what) { elemSaw |= what; };
                {
                    DynArray* arr = nullptr;
                    std::uint32_t index = 0;
                    const std::size_t n = sp.size();
                    if (fastIndex(sp[n - 2], sp[n - 1], arr, index)) {
                        note(ElemSite::of(arr));
                        Value r = arr->at(index);
                        sp.pop_back();
                        sp.back() = std::move(r);
                        break;
                    }
                }
                {
                    const std::size_t n = sp.size();
                    DynObject* holder = asObject(sp[n - 2]);
                    if (holder && holder->cls == ObjClass::TypedArray && sp[n - 1].isDouble()) {
                        const double d = detail::Access::r8(sp[n - 1]);
                        auto* ta = static_cast<DynTypedArray*>(holder);
                        if (d >= 0 && d < double(ta->length) && d == std::floor(d)) {
                            ElemSite::noteTyped(elemSaw, int(ta->element));
                            Value r = typedArrayGet(rt, ta, std::size_t(d));
                            sp.pop_back();
                            sp.back() = std::move(r);
                            break;
                        }
                    }
                }
                note(ElemSite::kOther);
                const std::uint32_t site = operandAt(pc - 4);
                if (Prop* p = keyedHit(code, site, sp[sp.size() - 2], sp.back())) {
                    Value r = p->value;
                    sp.pop_back();
                    sp.back() = std::move(r);
                    break;
                }
                Ref<GCObject> key = toPropertyKey(rt, pop());
                Value base = pop();
                sp.push_back(getProperty(rt, base, key.get()));
                keyedLearn(code, site, base, key.get(), false);
                break;
            }
            case Op::GetElemDup: {
                std::uint8_t& elemSaw = code.elemSaw[operandAt(pc)];
                pc += 4;
                const auto note = [&elemSaw](std::uint8_t what) { elemSaw |= what; };
                {
                    DynArray* arr = nullptr;
                    std::uint32_t index = 0;
                    const std::size_t n = sp.size();
                    if (fastIndex(sp[n - 2], sp[n - 1], arr, index)) {
                        note(ElemSite::of(arr));
                        Value r = arr->at(index);
                        Value base = sp[n - 2];
                        sp[n - 2] = std::move(r);
                        sp[n - 1] = std::move(base);
                        break;
                    }
                }
                note(ElemSite::kOther);
                const std::uint32_t site = operandAt(pc - 4);
                if (Prop* p = keyedHit(code, site, sp[sp.size() - 2], sp.back())) {
                    Value r = p->value;
                    Value base = sp[sp.size() - 2];
                    sp[sp.size() - 2] = std::move(r);
                    sp.back() = std::move(base);
                    break;
                }
                Ref<GCObject> key = toPropertyKey(rt, pop());
                Value base = sp.back();
                sp.back() = getProperty(rt, base, key.get());
                keyedLearn(code, site, base, key.get(), false);
                sp.push_back(std::move(base));
                break;
            }
            case Op::SetElem: {
                std::uint8_t& elemSaw = code.elemSaw[operandAt(pc)];
                pc += 4;
                const auto note = [&elemSaw](std::uint8_t what) { elemSaw |= what; };
                {
                    DynArray* arr = nullptr;
                    std::uint32_t index = 0;
                    const std::size_t n = sp.size();
                    // With an own property in the table, "0" may be there with attributes of its own.
                    if (fastIndex(sp[n - 3], sp[n - 2], arr, index) && !arr->frozen && arr->props.empty()) {
                        note(ElemSite::of(arr));
                        arr->put(index, sp[n - 1]);
                        Value v = std::move(sp[n - 1]);
                        sp.resize(n - 3);
                        sp.push_back(std::move(v));
                        break;
                    }
                }
                {
                    const std::size_t n = sp.size();
                    DynObject* holder = asObject(sp[n - 3]);
                    if (holder && holder->cls == ObjClass::TypedArray && sp[n - 2].isDouble()) {
                        const double d = detail::Access::r8(sp[n - 2]);
                        if (d >= 0 && d == std::floor(d)) {
                            auto* ta = static_cast<DynTypedArray*>(holder);
                            if (d < double(ta->length) && sp[n - 1].isDouble())
                                ElemSite::noteTyped(elemSaw, int(ta->element));
                            else
                                note(ElemSite::kOther);
                            typedArraySet(rt, static_cast<DynTypedArray*>(holder), d, sp[n - 1]);
                            Value v = std::move(sp[n - 1]);
                            sp.resize(n - 3);
                            sp.push_back(std::move(v));
                            break;
                        }
                    }
                }
                note(ElemSite::kOther);
                const std::uint32_t site = operandAt(pc - 4);
                if (Prop* p = keyedHit(code, site, sp[sp.size() - 3], sp[sp.size() - 2]);
                    p && !asObject(sp[sp.size() - 3])->frozen && !asObject(sp[sp.size() - 3])->isProto) {
                    p->value = sp.back();
                    Value v = pop();
                    sp.pop_back();
                    sp.back() = std::move(v);
                    break;
                }
                Value v = pop();
                Ref<GCObject> key = toPropertyKey(rt, pop());
                Value base = pop();
                setProperty(rt, base, key.get(), v);
                keyedLearn(code, site, base, key.get(), true);
                sp.push_back(std::move(v));
                break;
            }
            case Op::DeleteProp: {
                GCObject* key = code.atoms[operandAt(pc)].get();
                pc += 4;
                Value base = pop();
                sp.emplace_back(deleteProperty(rt, base, key));
                break;
            }
            case Op::DeleteElem: {
                Ref<GCObject> key = toPropertyKey(rt, pop());
                Value base = pop();
                sp.emplace_back(deleteProperty(rt, base, key.get()));
                break;
            }

            case Op::DefField: {
                const std::uint32_t operand = operandAt(pc);
                pc += 4;
                Value v = pop();
                defineFieldAt(rt, siteOf(code, operand >> kSiteShift), asObject(sp.back()),
                              code.atoms[operand & kAtomMask].get(), std::move(v));
                break;
            }
            case Op::DefMethod: {
                GCObject* key = code.atoms[operandAt(pc)].get();
                pc += 4;
                Value v = pop();
                DynObject* target = asObject(sp.back());
                if (op == Op::DefMethod) {
                    if (DynFunction* m = asFunction(v))
                        m->homeObject.reset(target);
                    target->putOwn(key, v, PropWritable | PropConfigurable);
                } else {
                    target->putOwn(key, v);
                }
                break;
            }
            case Op::DefMethodElem: {
                Value v = pop();
                Ref<GCObject> key = toPropertyKey(rt, pop());
                DynObject* target = asObject(sp.back());
                if (DynFunction* m = asFunction(v))
                    m->homeObject.reset(target);
                target->putOwn(key.get(), v, PropWritable | PropConfigurable);
                break;
            }
            case Op::DefElem: {
                Value v = pop();
                Ref<GCObject> key = toPropertyKey(rt, pop());
                DynObject* target = asObject(sp.back());
                target->putOwn(key.get(), v);
                break;
            }
            case Op::DefGetter:
            case Op::DefSetter: {
                GCObject* key = code.atoms[operandAt(pc)].get();
                pc += 4;
                Value fn = pop();
                DynObject* target = asObject(sp.back());
                if (DynFunction* m = asFunction(fn))
                    m->homeObject.reset(target);
                Prop* existing = target->findOwn(key);
                if (!existing || !target->accessorOf(*existing))
                    existing = &target->putOwn(key, Value::undefined(),
                                               PropEnumerable | PropConfigurable |
                                                   PropAccessor);
                if (op == Op::DefGetter)
                    existing->value = fn;
                else
                    target->setSetter(*existing, fn);
                break;
            }
            case Op::ObjectSpread: {
                Value src = pop();
                objectSpread(rt, asObject(sp.back()), src);
                break;
            }
            case Op::ObjectRest: {
                Value excluded = pop();
                Value src = pop();
                DynObject* out = rt.newObject(rt.objectProto.get());
                Value result = detail::Access::adopt(Type::Object, out);
                if (DynObject* from = asObject(src)) {
                    DynArray* skip = asArray(excluded);
                    for (const Value& key : ownKeys(rt, from, true, false)) {
                        bool drop = false;
                        if (skip) {
                            for (std::size_t i = 0; i < skip->size(); ++i)
                                drop = drop || strictEquals(skip->at(i), key);
                        }
                        if (drop)
                            continue;
                        Ref<GCObject> k = toPropertyKey(rt, key);
                        out->putOwn(k.get(), getProperty(rt, src, k.get()));
                    }
                }
                sp.push_back(std::move(result));
                break;
            }
            case Op::SetProtoOf: {
                // `__proto__: v` in a literal: an object or null becomes the prototype, anything else is ignored.
                Value proto = pop();
                if (DynObject* target = asObject(sp.back()); target && (proto.isNull() || asObject(proto))) {
                    target->setProto(asObject(proto));
                    // Still a fresh literal: it can have a shape again, from its new prototype's.
                    if (!target->shape)
                        rt.giveShape(target);
                }
                break;
            }

            case Op::GetSuper:
            case Op::GetSuperElem: {
                Ref<GCObject> key;
                if (op == Op::GetSuper) {
                    key.reset(code.atoms[operandAt(pc)].get());
                    pc += 4;
                } else {
                    key = toPropertyKey(rt, pop());
                }
                DynObject* home = frame.fn->homeObject.get();
                DynObject* base = home ? home->proto.get() : nullptr;
                if (!base)
                    throwError(rt, ErrorCode::TypeError, "'super' has no base object");
                sp.push_back(
                    getPropertyOfObject(rt, base, key.get(), frame.thisValue));
                break;
            }
            case Op::SetSuper:
            case Op::SetSuperElem: {
                // [[Set]] on the home object's prototype, with `this` as the receiver: a setter there runs, and
                // a plain property lands on `this`.
                Value v = pop();
                Ref<GCObject> key;
                if (op == Op::SetSuper) {
                    key.reset(code.atoms[operandAt(pc)].get());
                    pc += 4;
                } else {
                    key = toPropertyKey(rt, pop());
                }
                DynObject* home = frame.fn->homeObject.get();
                DynObject* base = home ? home->proto.get() : nullptr;
                if (!base)
                    throwError(rt, ErrorCode::TypeError, "'super' has no base object");
                if (!setWithReceiver(rt, base, key.get(), v, frame.thisValue) && !code.sloppyThis)
                    throwError(rt, ErrorCode::TypeError, "cannot assign to a property through 'super'");
                sp.push_back(std::move(v));
                break;
            }

            case Op::NewObject: {
                const std::uint32_t room = operandAt(pc);
                pc += 4;
                sp.push_back(detail::Access::adopt(Type::Object, rt.newObjectSized(rt.objectProto.get(), room)));
                break;
            }
            case Op::NewRegExp: {
                DynObject* made = newRegExpFromTemplate(rt, asObject(code.consts[operandAt(pc)]));
                pc += 4;
                sp.push_back(detail::Access::adopt(Type::Object, made));
                break;
            }
            case Op::NewArray: {
                DynArray* arr = rt.newArray(operandAt(pc));
                pc += 4;
                sp.push_back(detail::Access::adopt(Type::Object, arr));
                break;
            }
            case Op::ArrayAppend: {
                Value v = pop();
                asArray(sp.back())->append(std::move(v));
                break;
            }
            case Op::ArraySpread: {
                Value src = pop();
                const Vec<Value> items = iterableToVector(rt, src);
                asArray(sp.back())->appendAll(items.data(), items.size());
                break;
            }
            case Op::Closure: {
                const std::uint32_t index = operandAt(pc);
                pc += 4;
                sp.push_back(makeClosure(rt, code.children[index], &frame));
                break;
            }
            case Op::ClassSetup: {
                const bool hasSuper = operandAt(pc) != 0;
                const bool allocatesThis = operandAt(pc) == 3;
                pc += 4;
                Value ctorValue = pop();
                Value superValue = Value::undefined();
                if (hasSuper)
                    superValue = pop();
                DynFunction* ctor = asFunction(ctorValue);
                DynFunction* super = asFunction(superValue);
                if (hasSuper && !super && !superValue.isNull())
                    throwError(rt, ErrorCode::TypeError,
                               "a class can only extend a constructor or null");
                DynObject* protoParent =
                    super ? asObject(getPropertyOfObject(rt, super,
                                                         rt.atom.prototype.get(),
                                                         superValue))
                          : (hasSuper ? nullptr : rt.objectProto.get());
                DynObject* proto = rt.newObject(protoParent);
                Value protoValue = detail::Access::adopt(Type::Object, proto);
                proto->putOwn(rt.atom.constructor.get(), ctorValue,
                              PropWritable | PropConfigurable);
                ctor->putOwn(rt.atom.prototype.get(), protoValue, 0);
                ctor->homeObject.reset(proto);
                ctor->isClassConstructor = true;
                ctor->isDerivedConstructor = hasSuper && !allocatesThis;
                if (super)
                    ctor->setProto(super);
                sp.push_back(std::move(ctorValue));
                break;
            }

            case Op::Call:
            case Op::CallSpread: {
                ContextImpl::ArgBuffer buffer(rt.ctx);
                popArgs(buffer.args, op == Op::CallSpread);
                Value self = pop();
                Value callee = pop();
#if SCRIPT_ENABLE_DYN_JIT
                if (op == Op::Call) {
                    if (DynFunction* target = asFunction(callee); target && target->fnKind == FnKind::Bytecode && target->code)
                        code.noteCall(pc - 5, target->code);
                }
#endif
                sp.push_back(callValue(rt, callee, self, buffer.args));
                break;
            }
            case Op::DirectEval: {
                const EvalScope& scope = code.evalScopes[operandAt(pc)];
                pc += 4;
                ContextImpl::ArgBuffer buffer(rt.ctx);
                buffer.args.assign(std::make_move_iterator(sp.end() - scope.argc), std::make_move_iterator(sp.end()));
                sp.resize(sp.size() - scope.argc);
                Value self = pop();
                Value callee = pop();
                // Only the real `eval` sees the caller's names; anything else called `eval` is an ordinary call.
                if (detail::Access::ptr(callee) == rt.intrinsics[Runtime::Eval].get())
                    sp.push_back(evalString(rt, buffer.args.empty() ? Value::undefined() : buffer.args[0], &frame, &scope));
                else
                    sp.push_back(callValue(rt, callee, self, buffer.args));
                break;
            }
            case Op::New:
            case Op::NewSpread: {
                ContextImpl::ArgBuffer buffer(rt.ctx);
                popArgs(buffer.args, op == Op::NewSpread);
                Value callee = pop();
                sp.push_back(constructValue(rt, callee, buffer.args));
                break;
            }
            case Op::CallSuper:
            case Op::CallSuperSpread: {
                ContextImpl::ArgBuffer buffer(rt.ctx);
                popArgs(buffer.args, op == Op::CallSuperSpread);
                // `self` is there already, for the base's `__init__` to work on.
                if (!code.isDerivedConstructor) {
                    DynFunction* base = frame.fn->proto ? asFunction(detail::Access::make(Type::Object, frame.fn->proto.get())) : nullptr;
                    if (!base || base == rt.functionProto.get())
                        throwError(rt, ErrorCode::TypeError, "the class has no base to call");
                    callInternal(rt, base, frame.thisValue, buffer.args, true, base);
                    sp.push_back(Value::undefined());
                    break;
                }
                Value made = superCall(rt, frame.fn, frame.newTarget.get(), buffer.args, frame.thisValue);
                frame.thisValue = made;
                runFieldInit(rt, frame.fn, made);
                sp.push_back(std::move(made));
                break;
            }
            case Op::CallSuperVia:
            case Op::CallSuperViaSpread: {
                ContextImpl::ArgBuffer buffer(rt.ctx);
                popArgs(buffer.args, op == Op::CallSuperViaSpread);
                const Value thisNow = pop();
                const Value target = pop();
                const Value ctorValue = pop();
                DynFunction* ctor = asFunction(ctorValue);
                sp.push_back(superCall(rt, ctor, asFunction(target), buffer.args, thisNow));
                break;
            }
            case Op::BindThis: {
                const Value bound = pop();
                const Value ctor = pop();
                bindThis(rt, ctor, sp.back(), bound);
                // In the constructor itself, rather than an arrow function in it, the frame's `this` is this from now on.
                if (!code.isArrow)
                    frame.thisValue = sp.back();
                break;
            }
            case Op::CheckThis:
                if (sp.back().isUndefined())
                    throwError(rt, ErrorCode::ReferenceError, "'this' is not there until super() has been called");
                break;
            case Op::DerivedReturn: {
                const Value self = pop();
                if (sp.back().isObject())
                    break;
                if (!sp.back().isUndefined())
                    throwError(rt, ErrorCode::TypeError, "a derived constructor can only return an object or undefined");
                if (self.isUndefined())
                    throwError(rt, ErrorCode::ReferenceError, "a derived constructor did not call super()");
                sp.back() = self;
                break;
            }
            case Op::PushNewTarget:
                sp.push_back(frame.newTarget ? detail::Access::make(Type::Object, frame.newTarget.get()) : Value::undefined());
                break;
            case Op::NewPrivateName: {
                auto* name = rt.newCell<SymbolCell>();
                name->isPrivate = true;
                name->description = asString(detail::Access::make(Type::String, code.atoms[operandAt(pc)].get()))->text();
                pc += 4;
                sp.push_back(detail::Access::adopt(Type::Symbol, name));
                break;
            }
            case Op::PrivateIn: {
                const Value name = pop();
                const Value object = pop();
                DynObject* o = asObject(object);
                if (!o)
                    throwError(rt, ErrorCode::TypeError, "the right of 'in' with a private name must be an object");
                sp.emplace_back(o->findOwn(detail::Access::ptr(name)) != nullptr);
                break;
            }
            case Op::DefPrivate: {
                PropertySite* site = siteOf(code, operandAt(pc));
                pc += 4;
                Value value = pop();
                const Value name = pop();
                definePrivateAt(rt, site, asObject(sp.back()), detail::Access::ptr(name), std::move(value));
                break;
            }
            case Op::DefPrivateMethod: {
                const Value value = pop();
                const Value name = pop();
                DynObject* o = asObject(sp.back());
                GCObject* key = detail::Access::ptr(name);
                if (o->findOwn(key))
                    throwError(rt, ErrorCode::TypeError, "this object has that private member already");
                o->putOwn(key, value, op == Op::DefPrivate ? std::uint8_t(PropWritable) : std::uint8_t(0));
                break;
            }
            case Op::DefPrivateAccessor: {
                const bool setter = operandAt(pc) != 0;
                pc += 4;
                const Value fn = pop();
                const Value name = pop();
                DynObject* o = asObject(sp.back());
                GCObject* key = detail::Access::ptr(name);
                Prop* existing = o->findOwn(key);
                if (!existing)
                    existing = &o->putOwn(key, Value::undefined(), PropAccessor);
                if (setter)
                    o->setSetter(*existing, fn);
                else
                    existing->value = fn;
                break;
            }
            case Op::DefAccessorElem: {
                const std::uint32_t flags = operandAt(pc);
                pc += 4;
                const Value fn = pop();
                Ref<GCObject> key = toPropertyKey(rt, pop());
                DynObject* target = asObject(sp.back());
                if (DynFunction* m = asFunction(fn))
                    m->homeObject.reset(target);
                Prop* existing = target->findOwn(key.get());
                if (!existing || !target->accessorOf(*existing))
                    existing = &target->putOwn(key.get(), Value::undefined(),
                                               std::uint8_t((flags & 2 ? 0 : PropEnumerable) | PropConfigurable | PropAccessor));
                if (flags & 1)
                    target->setSetter(*existing, fn);
                else
                    existing->value = fn;
                break;
            }
            case Op::SetFieldInit: {
                const Value fn = pop();
                DynFunction* ctor = asFunction(sp.back());
                DynFunction* init = asFunction(fn);
                init->homeObject = ctor->homeObject;
                ctor->fieldInit.reset(init);
                break;
            }
            case Op::CallStaticInit: {
                const Value fn = pop();
                asFunction(fn)->homeObject.reset(asObject(sp.back()));
                const Value self = sp.back();
                callInternal(rt, asFunction(fn), self, {}, false, nullptr);
                break;
            }
            case Op::SetHome: {
                const Value fn = pop();
                asFunction(fn)->homeObject.reset(asObject(sp.back()));
                sp.back() = fn;
                break;
            }
            case Op::NameFunctionElem: {
                const std::uint32_t prefix = operandAt(pc);
                pc += 4;
                nameFunctionByKey(rt, sp[sp.size() - 1], sp[sp.size() - 2], prefix);
                break;
            }
            case Op::Return:
                leaving = pop();
                return Step::Leave;
            case Op::ReturnUndefined:
                leaving = Value::undefined();
                return Step::Leave;

            case Op::JumpIfFalseKeep: {
                const std::uint32_t target = operandAt(pc);
                pc += 4;
                if (!toBoolean(sp.back()))
                    pc = target;
                break;
            }
            case Op::JumpIfTrueKeep: {
                const std::uint32_t target = operandAt(pc);
                pc += 4;
                if (toBoolean(sp.back()))
                    pc = target;
                break;
            }
            case Op::JumpIfNullishKeep: {
                const std::uint32_t target = operandAt(pc);
                pc += 4;
                if (sp.back().isNullish())
                    pc = target;
                break;
            }
            case Op::JumpIfNotNullishKeep: {
                const std::uint32_t target = operandAt(pc);
                pc += 4;
                if (!sp.back().isNullish())
                    pc = target;
                break;
            }
            case Op::JumpSub: {
                const std::uint32_t target = operandAt(pc);
                pc += 4;
                frame.subStack.push_back(pc);
                pc = target;
                break;
            }
            case Op::EndFinally: {
                const std::uint32_t back = frame.subStack.back();
                frame.subStack.pop_back();
                if (back == kRethrow) {
                    Value pending = frame.pendingException;
                    frame.pendingException = Value::undefined();
                    throwValue(rt, pending);
                }
                pc = back;
                break;
            }
            case Op::Throw: {
                Value v = pop();
                throwValue(rt, v);
            }
            case Op::ThrowConstAssign: {
                const auto* name = static_cast<const StringCell*>(code.atoms[operandAt(pc)].get());
                throwError(rt, ErrorCode::TypeError, "assignment to a constant: " + toUtf8(name->text()));
            }
            case Op::ThrowTdz: {
                const auto* name = static_cast<const StringCell*>(code.atoms[operandAt(pc)].get());
                throwError(rt, ErrorCode::ReferenceError, "cannot access '" + toUtf8(name->text()) + "' before initialization");
            }

            case Op::ForInStart: {
                Value src = pop();
                DynArray* keys = rt.newArray();
                Value keysValue = detail::Access::adopt(Type::Object, keys);
                if (DynObject* obj = asObject(src)) {
                    GcList seen;
                    for (DynObject* cursor = obj; cursor; cursor = cursor->proto.get()) {
                        for (const Value& k : ownKeys(rt, cursor, true, false)) {
                            GCObject* atom = rt.intern(asString(k)->text());
                            if (std::find(seen.begin(), seen.end(), atom) != seen.end())
                                continue;
                            seen.push_back(atom);
                            keys->append(k);
                        }
                    }
                } else if (StringCell* s = asString(src)) {
                    for (std::uint32_t i = 0; i < s->text().size(); ++i)
                        keys->append(rt.str(numberToString(i)));
                }
                keys->append(src);  // (last: `forInStep`)
                sp.push_back(std::move(keysValue));
                sp.emplace_back(0.0);
                break;
            }
            case Op::ForInNext: {
                const std::uint32_t target = operandAt(pc);
                pc += 4;
                DynArray* keys = asArray(sp[sp.size() - 2]);
                const std::size_t index = std::size_t(numberOf(sp.back()));
                Value key;
                if (!forInStep(rt, keys, index, &key)) {
                    pc = target;
                    break;
                }
                sp.back() = Value(double(index + 1));
                sp.push_back(std::move(key));
                break;
            }
            case Op::IterStart: {
                Value src = pop();
                sp.push_back(getIterator(rt, src));
                break;
            }
            case Op::IterNext: {
                const std::uint32_t target = operandAt(pc);
                pc += 4;
                Value item = Value::undefined();
                if (!iteratorStep(rt, sp.back(), item)) {
                    pc = target;
                    break;
                }
                sp.push_back(std::move(item));
                break;
            }
            case Op::IterNextOpt: {
                Value item = Value::undefined();
                if (!iteratorStep(rt, sp.back(), item))
                    item = Value::undefined();
                sp.push_back(std::move(item));
                break;
            }
            case Op::IterRest: {
                DynArray* rest = rt.newArray();
                Value restValue = detail::Access::adopt(Type::Object, rest);
                Value item = Value::undefined();
                while (iteratorStep(rt, sp.back(), item))
                    rest->append(item);
                sp.push_back(std::move(restValue));
                break;
            }
            case Op::IterClose: {
                Value iterator = pop();
                iteratorClose(rt, iterator);
                break;
            }
            case Op::IterStartLoop: {
                Value src = pop();
                sp.push_back(getIterator(rt, src));
                break;
            }
            case Op::IterCloseAt: {
                const Value iterator = sp[operandAt(pc)];
                pc += 4;
                const Value fn = getProperty(rt, iterator, rt.intern("return"));
                if (!fn.isNullish() && !callValue(rt, fn, iterator, {}).isObject())
                    throwError(rt, ErrorCode::TypeError, "the iterator's return() did not give an object");
                break;
            }
            case Op::IterCloseThrow: {
                const Value thrown = pop();
                const Value iterator = pop();
                try {
                    iteratorClose(rt, iterator);
                } catch (const Exception&) {
                    // The reason for leaving stands.
                }
                throwValue(rt, thrown);
            }
            case Op::CoStart: {
                leaving = startCoroutine(rt, frame, pc);
                return Step::Leave;
            }
            case Op::Yield: {
                frame.coroutine->returnPc = operandAt(pc);
                pc += 4;
                frame.pc = pc;
                frame.left = Frame::Left::Yielded;
                leaving = pop();
                return Step::Leave;
            }
            case Op::Await: {
                frame.pc = pc;
                frame.left = Frame::Left::Awaiting;
                leaving = pop();
                return Step::Leave;
            }
            case Op::DelegateStart:
                frame.coroutine->mode = DynCoroutine::Resume::Next;
                frame.coroutine->received = Value::undefined();
                break;
            case Op::DelegateCall: {
                const std::uint32_t target = operandAt(pc);
                pc += 4;
                DynCoroutine* co = frame.coroutine;
                co->delegating = false;
                const Value iterator = sp.back();
                const Value sent = co->received;
                if (co->mode == DynCoroutine::Resume::Next) {
                    sp.push_back(invokeMethod(rt, iterator, rt.atom.next.get(), {sent}));
                } else if (co->mode == DynCoroutine::Resume::Throw) {
                    const Value fn = getProperty(rt, iterator, rt.intern("throw"));
                    if (fn.isNullish()) {
                        iteratorClose(rt, iterator);
                        throwError(rt, ErrorCode::TypeError, "the iterator has no throw method");
                    }
                    sp.push_back(callValue(rt, fn, iterator, {sent}));
                } else {
                    const Value fn = getProperty(rt, iterator, rt.intern("return"));
                    if (fn.isNullish()) {
                        sp.back() = sent;
                        pc = target;
                        break;
                    }
                    sp.push_back(callValue(rt, fn, iterator, {sent}));
                }
                break;
            }
            case Op::DelegateCheck: {
                const std::uint32_t target = operandAt(pc);
                pc += 4;
                const Value result = pop();
                if (!result.isObject())
                    throwError(rt, ErrorCode::TypeError, "the iterator result is not an object");
                if (toBoolean(getProperty(rt, result, rt.atom.done.get()))) {
                    sp.back() = getProperty(rt, result, rt.atom.value.get());
                    pc = target;
                    break;
                }
                // Only once nothing more can throw: what is thrown from here on is the generator's own.
                Value out = code.isAsync ? getProperty(rt, result, rt.atom.value.get()) : result;
                frame.coroutine->delegating = true;
                frame.pc = pc;
                frame.left = code.isAsync ? Frame::Left::Yielded : Frame::Left::YieldedResult;
                leaving = std::move(out);
                return Step::Leave;
            }
            case Op::DelegateDone: {
                const std::uint32_t target = operandAt(pc);
                pc += 4;
                if (frame.coroutine->mode == DynCoroutine::Resume::Return)
                    pc = target;
                break;
            }
            case Op::AsyncIterStart: {
                Value src = pop();
                const Value method = getProperty(rt, src, rt.sym.asyncIterator.get());
                if (method.isNullish()) {
                    sp.push_back(asyncFromSyncIterator(rt, getIterator(rt, src)));
                } else {
                    Value iterator = callValue(rt, method, src, {});
                    if (!iterator.isObject())
                        throwError(rt, ErrorCode::TypeError, "the async iterator is not an object");
                    sp.push_back(std::move(iterator));
                }
                break;
            }
            case Op::AsyncIterCall: {
                const Value iterator = sp.back();
                sp.push_back(invokeMethod(rt, iterator, rt.atom.next.get(), {}));
                break;
            }
            case Op::AsyncIterCheck: {
                const std::uint32_t target = operandAt(pc);
                pc += 4;
                const Value result = pop();
                if (!result.isObject())
                    throwError(rt, ErrorCode::TypeError, "the iterator result is not an object");
                if (toBoolean(getProperty(rt, result, rt.atom.done.get()))) {
                    pc = target;
                    break;
                }
                sp.push_back(getProperty(rt, result, rt.atom.value.get()));
                break;
            }
            case Op::AsyncIterClose: {
                const Value iterator = sp[operandAt(pc)];
                pc += 4;
                const Value fn = getProperty(rt, iterator, rt.intern("return"));
                sp.push_back(fn.isNullish() ? Value::undefined() : callValue(rt, fn, iterator, {}));
                break;
            }

            case Op::Add: {
                {
                    const std::size_t n = sp.size();
                    Value& fa = sp[n - 2];
                    Value& fb = sp[n - 1];
                    if (fa.type() == Type::Double && fb.type() == Type::Double) {
                        const double r = detail::Access::r8(fa) + detail::Access::r8(fb);
                        sp.pop_back();
                        fa = Value(r);
                        break;
                    }
                }
                Value b = pop();
                Value a = pop();
                if (a.isNumber() && b.isNumber()) {
                    sp.emplace_back(numberOf(a) + numberOf(b));
                    break;
                }
                // Read from the code as compiled: the interpreter's copy has pairs marked.
                // `s += x` into the local `s` came from: what is in the local is `a`, so it can grow in place.
                if (a.isString() && !asString(a)->interned) {
                    std::uint32_t at = pc;
                    if (at < code.code.size() && Op(code.code[at]) == Op::Dup)
                        ++at;
                    if (at + 4 < code.code.size() && Op(code.code[at]) == Op::SetLocal) {
                        const std::uint32_t slot = operandAt(at + 1);
                        if (slot < frame.locals.size() && detail::Access::ptr(frame.locals[slot]) == detail::Access::ptr(a)) {
                            sp.push_back(appendForLocal(rt, a, b, 2));
                            break;
                        }
                    }
                    // The same for a variable a closure shares, in its cell.
                    if (at + 4 < code.code.size() && Op(code.code[at]) == Op::SetCell) {
                        const std::uint32_t slot = operandAt(at + 1);
                        if (slot < frame.cells.size() && frame.cells[slot] && detail::Access::ptr(frame.cells[slot]->value) == detail::Access::ptr(a)) {
                            sp.push_back(appendForLocal(rt, a, b, 2));
                            break;
                        }
                    }
                }
                sp.push_back(add(rt, a, b));
                break;
            }
            case Op::Sub:
                numeric(bigint::BinaryOp::Sub, [](double a, double b) { return a - b; });
                break;
            case Op::Mul:
                numeric(bigint::BinaryOp::Mul, [](double a, double b) { return a * b; });
                break;
            case Op::Div:
                numeric(bigint::BinaryOp::Div, [](double a, double b) { return a / b; });
                break;
            case Op::Mod:
                numeric(bigint::BinaryOp::Mod, [](double a, double b) {
                    if (a > 0 && b > 0 && a <= 2147483647.0 && b <= 2147483647.0) {
                        const std::int32_t ia = std::int32_t(a), ib = std::int32_t(b);
                        if (double(ia) == a && double(ib) == b)
                            return double(ia % ib);
                    }
                    return std::fmod(a, b);
                });
                break;
            case Op::Pow:
                numeric(bigint::BinaryOp::Pow, [](double a, double b) { return numberPow(a, b); });
                break;
            case Op::Neg: {
                const Value operand = toNumeric(rt, sp.back());
                if (operand.isBigInt())
                    sp.back() = bigint::negate(rt, bigint::cellOf(operand));
                else
                    sp.back() = Value(-numberOf(operand));
                break;
            }
            case Op::Pos:
                sp.back() = Value(toNumber(rt, sp.back()));
                break;
            case Op::ToNumber:  // ToNumeric: what `x++` starts with
                sp.back() = toNumeric(rt, sp.back());
                break;
            case Op::ToString:
                sp.back() = rt.str(toStringValue(rt, sp.back()));
                break;
            case Op::ToObject:
                sp.back() = toObject(rt, sp.back());
                break;
            case Op::ToPropertyKey: {
                Ref<GCObject> key = toPropertyKey(rt, sp.back());
                sp.back() = detail::Access::make(
                    key->kind == CellKind::Symbol ? Type::Symbol : Type::String,
                    key.get());
                break;
            }
            case Op::Inc:
            case Op::Dec: {
                const Value operand = toNumeric(rt, sp.back());
                if (operand.isBigInt())
                    sp.back() = bigint::increment(rt, bigint::cellOf(operand), op == Op::Inc ? 1 : -1);
                else
                    sp.back() = Value(numberOf(operand) + (op == Op::Inc ? 1 : -1));
                break;
            }
            case Op::Void:
                sp.back() = Value::undefined();
                break;
            case Op::BitAnd:
                numeric(bigint::BinaryOp::And, [](double a, double b) { return double(toInt32(a) & toInt32(b)); });
                break;
            case Op::BitOr:
                numeric(bigint::BinaryOp::Or, [](double a, double b) { return double(toInt32(a) | toInt32(b)); });
                break;
            case Op::BitXor:
                numeric(bigint::BinaryOp::Xor, [](double a, double b) { return double(toInt32(a) ^ toInt32(b)); });
                break;
            case Op::BitNot: {
                const Value operand = toNumeric(rt, sp.back());
                if (operand.isBigInt())
                    sp.back() = bigint::bitNot(rt, bigint::cellOf(operand));
                else
                    sp.back() = Value(double(~toInt32(numberOf(operand))));
                break;
            }
            case Op::Shl:
                numeric(bigint::BinaryOp::Shl, [](double a, double b) {
                    return double(std::int32_t(toUint32(a) << (toUint32(b) & 31)));
                });
                break;
            case Op::Shr:
                numeric(bigint::BinaryOp::Shr, [](double a, double b) {
                    return double(toInt32(a) >> (toUint32(b) & 31));
                });
                break;
            case Op::UShr: {
                const Value right = pop();
                const Value left = pop();
                const Value x = toNumeric(rt, left);
                const Value y = toNumeric(rt, right);
                if (x.isBigInt() || y.isBigInt())
                    throwError(rt, ErrorCode::TypeError, "BigInts have no unsigned right shift");
                sp.emplace_back(double(toUint32(numberOf(x)) >> (toUint32(numberOf(y)) & 31)));
                break;
            }
            case Op::Eq: {
                Value b = pop();
                Value a = pop();
                sp.emplace_back(looseEquals(rt, a, b));
                break;
            }
            case Op::Ne: {
                Value b = pop();
                Value a = pop();
                sp.emplace_back(!looseEquals(rt, a, b));
                break;
            }
            case Op::StrictEq: {
                Value b = pop();
                Value a = pop();
                sp.emplace_back(strictEquals(a, b));
                break;
            }
            case Op::StrictNe: {
                Value b = pop();
                Value a = pop();
                sp.emplace_back(!strictEquals(a, b));
                break;
            }
            case Op::Lt:
            case Op::Le:
            case Op::Gt:
            case Op::Ge: {
                {
                    const std::size_t n = sp.size();
                    Value& fa = sp[n - 2];
                    Value& fb = sp[n - 1];
                    if (fa.type() == Type::Double && fb.type() == Type::Double) {
                        const double x = detail::Access::r8(fa), y = detail::Access::r8(fb);
                        const bool res = op == Op::Lt ? x < y : op == Op::Le ? x <= y : op == Op::Gt ? x > y : x >= y;
                        sp.pop_back();
                        fa = Value(res);
                        break;
                    }
                }
                Value b = pop();
                Value a = pop();
                const int r = compare(rt, a, b);
                bool result = false;
                if (r != 2) {
                    switch (op) {
                        case Op::Lt: result = r < 0; break;
                        case Op::Le: result = r <= 0; break;
                        case Op::Gt: result = r > 0; break;
                        default: result = r >= 0; break;
                    }
                }
                sp.emplace_back(result);
                break;
            }
            case Op::In: {
                Value container = pop();
                Ref<GCObject> key = toPropertyKey(rt, pop());
                sp.emplace_back(hasProperty(rt, container, key.get()));
                break;
            }
            case Op::InstanceOf: {
                Value ctor = pop();
                Value obj = pop();
                sp.emplace_back(instanceOf(rt, obj, ctor));
                break;
            }
            case Op::Not:
                sp.back() = Value(!toBoolean(sp.back()));
                break;
            case Op::TypeOf:
                sp.back() = rt.typeOfValue(sp.back());
                break;
            default:
                throwError(rt, ErrorCode::InternalError,
                           std::string("unimplemented opcode ") + opName(op));
    }
    frame.pc = pc;
    return Step::Next;
}

/// A 32-bit operand of the instruction stream, which is little-endian, as every host this runs on is.
[[gnu::always_inline]] inline std::uint32_t operandOf(const std::uint8_t* at) noexcept
{
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    std::uint32_t v;
    std::memcpy(&v, at, 4);
    return v;
#else
    return std::uint32_t(at[0]) | std::uint32_t(at[1]) << 8 | std::uint32_t(at[2]) << 16 | std::uint32_t(at[3]) << 24;
#endif
}

/// `src` into `dst`, which lets go of what it held; `src` is left with nothing that needs letting go.
[[gnu::always_inline]] inline void moveInto(Value& dst, Value& src) noexcept
{
    GCObject* old = detail::Access::ptr(dst);
    detail::Access::moveRaw(dst, src);
    if (old)
        detail::decRef(old);
}

[[gnu::always_inline]] inline void copyInto(Value& dst, const Value& src) noexcept
{
    Value copy(src);
    moveInto(dst, copy);
}

/// A slot whose value holds no reference, overwritten.
[[gnu::always_inline]] inline void putDouble(Value& v, double d) noexcept
{
    new (&v) Value(d);
}

[[gnu::always_inline]] inline std::int32_t int32Of(double d) noexcept
{
    if (d >= -2147483648.0 && d <= 2147483647.0)
        return std::int32_t(d);
    return toInt32(d);
}

/// The property a `GetProp` site knows for `base`, when it knows it as a plain data property; null otherwise.
[[gnu::always_inline]] inline const Value* cachedRead(Runtime& rt, const FunctionCode& code, const Value& base,
                                                     std::uint32_t operand) noexcept
{
    const std::uint32_t index = operand >> kSiteShift;
    if (index == kNoSite || code.sites.empty() || base.type() != Type::Object)
        return nullptr;
    GCObject* cell = detail::Access::ptr(base);
    if (cell->kind != CellKind::Object)
        return nullptr;
    auto* obj = static_cast<DynObject*>(cell);
    PropertySite& site = code.sites[index];
    if (!obj->shape || obj->shape != site.shape)
        return nullptr;
    const Value* found;
    if (!site.holder)
        found = &obj->props[site.index].value;
    else if (site.epoch == rt.ctx.protoEpoch && !site.getter)
        found = &site.holder->props[site.index].value;
    else
        return nullptr;
    site.see(*found);
    return found;
}

/// The interpreter's loop counters, for a frame it begins running.
inline void startLoops(Runtime& rt, Frame& frame) noexcept
{
#if SCRIPT_ENABLE_DYN_JIT
    const FunctionCode& code = *frame.code;
    // Back edges until this function is worth compiling in the middle of running it.
    frame.backEdges =
        !code.jitRefused && rt.jitBackend && rt.ctx.options.jit.mode != JitOptions::Mode::Off ? code.jitThreshold(rt.ctx.options.jit.threshold) : 0;
    // And the work those loops did, in bytes of their bodies run: a compile costs what the whole function's size does,
    // which a short loop in a long function, run a few thousand times, does not earn back. Code already compiled is free.
    frame.loopWork = 0;
#else
    (void)rt;
    (void)frame;
#endif
}

/// Whether a call from the interpreter can enter `code` in the interpreter's own loop: a plain function with nothing to
/// make of its arguments, that no compile is due for, within the depth limit. Anything else takes the long way, which
/// also counts the call towards compiling it.
inline bool inlineCallable(Runtime& rt, const FunctionCode& code) noexcept
{
    if (code.lazy || code.hasRest || code.argumentsSlot != FunctionCode::kNoSlot || code.isGenerator || code.isAsync ||
        rt.ctx.callDepth + 1 > rt.ctx.options.stackLimit)
        return false;
#if SCRIPT_ENABLE_DYN_JIT
    if (code.jitEntry)
        return false;
    if (!code.jitRefused && rt.ctx.options.jit.mode != JitOptions::Mode::Off) {
        if (rt.ctx.options.jit.mode == JitOptions::Mode::Eager || code.jitHotness + 1 >= code.jitThreshold(rt.ctx.options.jit.threshold))
            return false;
        ++code.jitHotness;
    }
#endif
    return true;
}

/// Back from a frame the interpreter entered itself to the one that called it.
inline void leaveInline(Runtime& rt, Frame*& frame) noexcept
{
    rt.frames.pop_back();
    frame->end();
    --rt.ctx.callDepth;
    frame = rt.frames.back();
}

/// Whether nothing up an array's chain could take a write past its end: its prototype is Array.prototype, and that and
/// Object.prototype have no element of their own. Worked out again only when some prototype has changed.
inline bool protosHoldNoElements(Runtime& rt, DynArray* arr)
{
    DynObject* const arrayProto = rt.arrayProto.get();
    if (arr->proto.get() != arrayProto || arrayProto->proto.get() != rt.objectProto.get())
        return false;
    if (rt.noProtoElementsEpoch == rt.ctx.protoEpoch + 1)
        return true;
    for (DynObject* proto : {arrayProto, rt.objectProto.get()}) {
        if (proto->cls == ObjClass::Array && static_cast<DynArray*>(proto)->size())
            return false;
        for (std::size_t i = 0; i < proto->props.size(); ++i) {
            GCObject* key = proto->keyAt(i);
            std::uint32_t index = 0;
            if (key && key->kind == CellKind::String && arrayIndexOf(static_cast<StringCell*>(key)->text(), index))
                return false;
        }
    }
    rt.noProtoElementsEpoch = rt.ctx.protoEpoch + 1;
    return true;
}

/// The interpreter. The instructions it does often are each a few machine instructions here, with where it is in the
/// code, the top of the stack and the locals kept in registers, and each going straight on to the next. The rest run in
/// `slowStep`, with the frame's state written back for them first: what can throw, call out or look at the frame does
/// so with the frame as it would be between instructions.
Value execute(Runtime& rt, Frame& entry)
{
    // The frame running, and its code: the one called from C++, or one this loop entered on a call from the one below.
    Frame* frame = &entry;
    const FunctionCode* code = entry.code;
    const std::uint8_t* c = quickened(*code);
    startLoops(rt, entry);
    std::uint32_t ticks = 0;
    // A jump back: where to, and the end of the jump.
    std::uint32_t jumpTo = 0;
    [[maybe_unused]] std::uint32_t jumpFrom = 0;  // read only with SCRIPT_ENABLE_DYN_JIT

    static const void* const kHandlers[] = {
        &&L_Nop,
        &&L_PushUndefined,
        &&L_PushNull,
        &&L_PushTrue,
        &&L_PushFalse,
        &&L_PushConst,
        &&L_PushThis,
        &&L_PushCallee,
        &&L_Pop,
        &&L_PopN,
        &&L_Dup,
        &&L_Dup2,
        &&L_Swap,
        &&L_Rot3,
        &&L_GetLocal,
        &&L_SetLocal,
        &&L_GetCell,
        &&L_SetCell,
        &&L_NewCell,
        &&L_RenewCell,
        &&L_GetUpval,
        &&L_SetUpval,
        &&L_GetGlobal,
        &&L_SetGlobal,
        &&L_DefGlobal,
        &&L_TypeofGlobal,
        &&L_DeleteGlobal,
        &&L_GetProp,
        &&L_SetProp,
        &&L_GetPropDup,
        &&L_GetPropBound,
        &&L_GetElem,
        &&L_SetElem,
        &&L_GetElemDup,
        &&L_DeleteProp,
        &&L_DeleteElem,
        &&L_DefField,
        &&L_DefGetter,
        &&L_DefSetter,
        &&L_DefElem,
        &&L_DefMethod,
        &&L_DefMethodElem,
        &&L_ObjectRest,
        &&L_ClassSetup,
        &&L_SetProtoOf,
        &&L_GetSuper,
        &&L_SetSuper,
        &&L_SetSuperElem,
        &&L_GetSuperElem,
        &&L_NewObject,
        &&L_NewArray,
        &&L_ArrayAppend,
        &&L_ArraySpread,
        &&L_ObjectSpread,
        &&L_Closure,
        &&L_DirectEval,
        &&L_NewRegExp,
        &&L_Call,
        &&L_CallSpread,
        &&L_New,
        &&L_NewSpread,
        &&L_CallSuper,
        &&L_CallSuperSpread,
        &&L_Return,
        &&L_ReturnUndefined,
        &&L_Jump,
        &&L_JumpIfFalse,
        &&L_JumpIfTrue,
        &&L_JumpIfFalseKeep,
        &&L_JumpIfTrueKeep,
        &&L_JumpIfNullishKeep,
        &&L_JumpIfNotNullishKeep,
        &&L_JumpSub,
        &&L_EndFinally,
        &&L_Throw,
        &&L_ThrowConstAssign,
        &&L_ThrowTdz,
        &&L_ForInStart,
        &&L_ForInNext,
        &&L_IterStart,
        &&L_IterNext,
        &&L_IterNextOpt,
        &&L_IterRest,
        &&L_IterClose,
        &&L_IterStartLoop,
        &&L_IterCloseAt,
        &&L_IterCloseThrow,
        &&L_NewPrivateName,
        &&L_PrivateIn,
        &&L_DefPrivate,
        &&L_DefPrivateMethod,
        &&L_DefPrivateAccessor,
        &&L_DefAccessorElem,
        &&L_CheckThis,
        &&L_DerivedReturn,
        &&L_PushNewTarget,
        &&L_CallSuperVia,
        &&L_CallSuperViaSpread,
        &&L_BindThis,
        &&L_SetFieldInit,
        &&L_CallStaticInit,
        &&L_SetHome,
        &&L_NameFunctionElem,
        &&L_CoStart,
        &&L_Yield,
        &&L_Await,
        &&L_DelegateStart,
        &&L_DelegateCall,
        &&L_DelegateCheck,
        &&L_DelegateDone,
        &&L_AsyncIterStart,
        &&L_AsyncIterCall,
        &&L_AsyncIterCheck,
        &&L_AsyncIterClose,
        &&L_Add,
        &&L_Sub,
        &&L_Mul,
        &&L_Div,
        &&L_Mod,
        &&L_Pow,
        &&L_Neg,
        &&L_Pos,
        &&L_BitAnd,
        &&L_BitOr,
        &&L_BitXor,
        &&L_BitNot,
        &&L_Shl,
        &&L_Shr,
        &&L_UShr,
        &&L_Eq,
        &&L_Ne,
        &&L_StrictEq,
        &&L_StrictNe,
        &&L_Lt,
        &&L_Le,
        &&L_Gt,
        &&L_Ge,
        &&L_In,
        &&L_InstanceOf,
        &&L_Not,
        &&L_TypeOf,
        &&L_Inc,
        &&L_Dec,
        &&L_ToNumber,
        &&L_ToString,
        &&L_ToObject,
        &&L_ToPropertyKey,
        &&L_Void,
        &&L_QCompareJump,
        &&L_QGetLocal2,
        &&L_QGetLocalConst,
        &&L_QSetLocalPop,
        &&L_QGetLocalProp,
        &&L_QThisProp,
        &&L_QIncLocal,
        &&L_QDecLocal,
    };
    static_assert(sizeof(kHandlers) / sizeof(kHandlers[0]) == std::size_t(Op::OpCount), "a handler for every instruction");

    const std::uint8_t* ip = c;
    Value* top = nullptr;
    Value* limit = nullptr;
    Value* locals = nullptr;
    Value leaving;
    bool starting = true;

#define LS_LOAD() (top = frame->stack.end(), limit = frame->stack.data() + frame->stack.capacity(), locals = frame->locals.data())
#define LS_SAVE() (frame->pc = std::uint32_t(ip - c), frame->stack.setEnd(top))
#define LS_DISPATCH() goto* kHandlers[*ip]
#define LS_NEXT(n)     \
    do {               \
        ip += (n);     \
        LS_DISPATCH(); \
    } while (false)
#define LS_ROOM(n)                            \
    do {                                      \
        if (limit - top < (n)) [[unlikely]] \
            goto grow;                        \
    } while (false)
#define LS_OPERAND(at) operandOf(ip + (at))
#define LS_PUSH(v) new (top++) Value(v)
#define LS_JUMP(target, end)                     \
    do {                                         \
        const std::uint32_t to_ = (target);      \
        if (to_ < std::uint32_t(ip - c) + 1) {   \
            jumpTo = to_;                        \
            jumpFrom = std::uint32_t(ip - c) + (end); \
            goto backward;                       \
        }                                        \
        ip = c + to_;                            \
        LS_DISPATCH();                           \
    } while (false)

    // What no handler here takes goes on from outside the `catch`: under Microsoft's exception handling a `throw;` keeps
    // the stack of its `catch` until the exception is caught for good, and every level of recursion would add one.
    std::exception_ptr unhandled;
    for (;;) {
        try {
            if (starting) {
                starting = false;
                // Resumed by `throw`, or by an `await` of what was rejected: thrown from where it stopped.
                if (frame->coroutine && frame->coroutine->throwOnResume) {
                    frame->coroutine->throwOnResume = false;
                    frame->pc = frame->pc - 1;
                    const Value thrown = std::move(frame->coroutine->received);
                    frame->coroutine->received = Value::undefined();
                    throwValue(rt, thrown);
                }
                // Each call counts towards the checks a loop makes, for code that recurses instead.
                if (++rt.interpTicks >= kInterruptInterval / 16) {
                    rt.interpTicks = 0;
                    if (rt.ctx.interruptAsked())
                        throwError(rt, ErrorCode::Interrupted, "execution was interrupted");
                }
            }
            LS_LOAD();
            ip = c + frame->pc;
            LS_DISPATCH();

        slow: {
            // The instruction as compiled, not the pair the interpreter's copy may have it beginning.
            LS_SAVE();
            if (slowStep(rt, *frame, Op(code->code[frame->pc]), leaving) == Step::Leave) {
                if (frame == &entry)
                    return leaving;
                goto returnInline;
            }
            LS_LOAD();
            ip = c + frame->pc;
            LS_DISPATCH();
        }
        grow:
            LS_SAVE();
            frame->stack.reserve(frame->stack.capacity() * 2 + 16);
            LS_LOAD();
            LS_DISPATCH();
        backward: {
            if (++ticks >= kInterruptInterval / 16) [[unlikely]] {
                ticks = 0;
                LS_SAVE();
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
                if (!code->interpreted++ && std::getenv("SCRIPT_INTERP_PROFILE"))
                    rt.interpretedCodes.push_back(code);
                censusInterpretedWork(*code);
#endif
                if (rt.ctx.interruptAsked())
                    throwError(rt, ErrorCode::Interrupted, "execution was interrupted");
                // A loop that only grows containers it already owns never reaches cell allocation, so budgets are
                // checked here too.
                rt.maybeCollect();
            }
#if SCRIPT_ENABLE_DYN_JIT
            if (frame->backEdges) {
                frame->loopWork += jumpFrom - jumpTo;
                if (frame->backEdges > 1) {
                    --frame->backEdges;
                    // A coroutine's frame comes into native code only at a loop, on each resume: only one that has done the work.
                } else if (frame->loopWork >= std::uint64_t(code->code.size()) * osrWorkPerByte() || (code->jitCode && !frame->coroutine)) {
                    frame->backEdges = 0;
                    LS_SAVE();
                    frame->pc = jumpTo;
                    if (const int entered = enterNativeAtLoop(rt, *frame, jumpTo, leaving)) {
                        if (entered == 1) {
                            if (frame == &entry)
                                return leaving;
                            goto returnInline;
                        }
                        LS_LOAD();
                        ip = c + frame->pc;
                        LS_DISPATCH();
                    }
#if SCRIPT_ENABLE_JIT_THREAD
                    // Being compiled elsewhere: asked again a while on.
                    if (code->jitJob)
                        frame->backEdges = kAskAgainEdges;
#endif
                }
            }
#endif
            ip = c + jumpTo;
            LS_DISPATCH();
        }

        // ------------------------------------------------------------ the stack ---
        L_Nop:
            LS_NEXT(1);
        L_PushUndefined:
            LS_ROOM(1);
            LS_PUSH(Value::undefined());
            LS_NEXT(1);
        L_PushNull:
            LS_ROOM(1);
            LS_PUSH(nullptr);
            LS_NEXT(1);
        L_PushTrue:
            LS_ROOM(1);
            LS_PUSH(true);
            LS_NEXT(1);
        L_PushFalse:
            LS_ROOM(1);
            LS_PUSH(false);
            LS_NEXT(1);
        L_PushConst:
            LS_ROOM(1);
            LS_PUSH(code->consts[LS_OPERAND(1)]);
            LS_NEXT(5);
        L_PushThis:
            if (code->sloppyThis && frame->thisValue.isNullish())
                goto slow;
            LS_ROOM(1);
            LS_PUSH(frame->thisValue);
            LS_NEXT(1);
        L_Pop:
            (--top)->~Value();
            LS_NEXT(1);
        L_Dup:
            LS_ROOM(1);
            new (top) Value(top[-1]);
            ++top;
            LS_NEXT(1);
        L_Swap:
            top[-1].swap(top[-2]);
            LS_NEXT(1);

        // -------------------------------------------------------- variables ---
        L_GetLocal:
            LS_ROOM(1);
            LS_PUSH(locals[LS_OPERAND(1)]);
            LS_NEXT(5);
        L_SetLocal:
            --top;
            code->noteLocalStore(LS_OPERAND(1), *top);
            moveInto(locals[LS_OPERAND(1)], *top);
            LS_NEXT(5);
        L_GetCell: {
            const Ref<Box>& cell = frame->cells[LS_OPERAND(1)];
            if (!cell)
                goto slow;
            LS_ROOM(1);
            LS_PUSH(cell->value);
            LS_NEXT(5);
        }
        L_SetCell: {
            const Ref<Box>& cell = frame->cells[LS_OPERAND(1)];
            if (!cell)
                goto slow;
            --top;
            moveInto(cell->value, *top);
            LS_NEXT(5);
        }
        L_GetUpval: {
            const Ref<Box>& cell = frame->fn->upvalues[LS_OPERAND(1)];
            if (!cell)
                goto slow;
            LS_ROOM(1);
            LS_PUSH(cell->value);
            LS_NEXT(5);
        }
        L_SetUpval: {
            const Ref<Box>& cell = frame->fn->upvalues[LS_OPERAND(1)];
            if (!cell)
                goto slow;
            --top;
            moveInto(cell->value, *top);
            LS_NEXT(5);
        }
        L_GetGlobal: {
            const Prop* p = rt.globalObject->findOwn(code->atoms[LS_OPERAND(1)].get());
            if (!p || rt.globalObject->accessorOf(*p))
                goto slow;
            LS_ROOM(1);
            LS_PUSH(p->value);
            LS_NEXT(5);
        }

        // ------------------------------------------------------- properties ---
        L_QThisProp:
            // `this.x`: `this`, then the read.
            if (code->sloppyThis && frame->thisValue.isNullish())
                goto slow;
            LS_ROOM(1);
            LS_PUSH(frame->thisValue);
            ip += 1;
            goto L_GetProp;
        L_QGetLocalProp:
            LS_ROOM(1);
            LS_PUSH(locals[LS_OPERAND(1)]);
            ip += 5;
            goto L_GetProp;
        L_GetProp: {
            const std::uint32_t operand = LS_OPERAND(1);
            if (const Value* found = cachedRead(rt, *code, top[-1], operand)) {
                copyInto(top[-1], *found);
                LS_NEXT(5);
            }
            // `length` of an array or a string, which no table holds.
            if (code->atoms[operand & kAtomMask].get() != rt.atom.length.get())
                goto slow;
            double length;
            if (StringCell* str = asString(top[-1])) {
                length = double(str->length);
            } else {
                DynObject* const obj = asObject(top[-1]);
                if (!obj || obj->cls != ObjClass::Array)
                    goto slow;
                length = double(static_cast<DynArray*>(obj)->size());
            }
            top[-1].~Value();
            new (&top[-1]) Value(length);
            LS_NEXT(5);
        }
        L_GetPropDup: {
            // obj -> function obj
            LS_ROOM(1);
            const Value* found = cachedRead(rt, *code, top[-1], LS_OPERAND(1));
            if (!found)
                goto slow;
            new (top) Value(std::move(top[-1]));
            new (&top[-1]) Value(*found);
            ++top;
            LS_NEXT(5);
        }
        L_SetProp: {
            // obj value -> value
            const std::uint32_t operand = LS_OPERAND(1);
            const std::uint32_t index = operand >> kSiteShift;
            Value& base = top[-2];
            if (index == kNoSite || code->sites.empty() || base.type() != Type::Object)
                goto slow;
            GCObject* cell = detail::Access::ptr(base);
            if (cell->kind != CellKind::Object)
                goto slow;
            auto* obj = static_cast<DynObject*>(cell);
            const PropertySite& site = code->sites[index];
            if (!obj->shape || obj->shape != site.shape)
                goto slow;
            if (!site.addTo) {
                copyInto(obj->props[site.index].value, top[-1]);
            } else {
                if (site.epoch != rt.ctx.protoEpoch)
                    goto slow;
                LS_SAVE();
                obj->appendKnown(top[-1], site.addTo);
            }
            --top;
            moveInto(base, *top);
            LS_NEXT(5);
        }
        L_GetElem: {
            const Value& key = top[-1];
            DynObject* obj = asObject(top[-2]);
            if (key.type() != Type::Double || !obj)
                goto slow;
            if (obj->cls == ObjClass::TypedArray) {
                auto* const ta = static_cast<DynTypedArray*>(obj);
                const double d = detail::Access::r8(key);
                if (!(d >= 0 && d < double(ta->length)) || d != std::floor(d))
                    goto slow;
                ElemSite::noteTyped(code->elemSaw[LS_OPERAND(1)], int(ta->element));
                LS_SAVE();
                {
                    Value r = typedArrayGet(rt, ta, std::size_t(d));
                    --top;
                    moveInto(top[-1], r);
                }
                LS_NEXT(5);
            }
            if (obj->cls != ObjClass::Array)
                goto slow;
            const double d = detail::Access::r8(key);
            if (!(d >= 0 && d < 4294967295.0))
                goto slow;
            const std::uint32_t i = std::uint32_t(d);
            auto* arr = static_cast<DynArray*>(obj);
            if (double(i) != d || i >= arr->size() || !arr->hasElement(i))
                goto slow;
            code->elemSaw[LS_OPERAND(1)] |= ElemSite::of(arr);
            {
                Value r = arr->at(i);
                --top;
                moveInto(top[-1], r);
            }
            LS_NEXT(5);
        }
        L_SetElem: {
            // arr key value -> value
            const Value& key = top[-2];
            DynObject* obj = asObject(top[-3]);
            if (key.type() != Type::Double || !obj)
                goto slow;
            if (obj->cls == ObjClass::TypedArray) {
                // A number into a typed array within its length; anything to convert takes the long way.
                auto* const ta = static_cast<DynTypedArray*>(obj);
                const double d = detail::Access::r8(key);
                if (top[-1].type() != Type::Double || !(d >= 0 && d < double(ta->length)) || d != std::floor(d) ||
                    ta->element == ElementKind::BigInt64 || ta->element == ElementKind::BigUint64)
                    goto slow;
                ElemSite::noteTyped(code->elemSaw[LS_OPERAND(1)], int(ta->element));
                LS_SAVE();
                typedArraySet(rt, ta, d, top[-1]);
                moveInto(top[-3], top[-1]);
                top -= 2;
                LS_NEXT(5);
            }
            if (obj->cls != ObjClass::Array || obj->frozen || !obj->props.empty())
                goto slow;
            const double d = detail::Access::r8(key);
            if (!(d >= 0 && d < 4294967295.0))
                goto slow;
            const std::uint32_t i = std::uint32_t(d);
            auto* arr = static_cast<DynArray*>(obj);
            if (double(i) != d)
                goto slow;
            if (i == arr->size() && obj->extensible && !obj->isProto && protosHoldNoElements(rt, arr)) {
                // One past the end: the array grows by it.
                code->elemSaw[LS_OPERAND(1)] |= ElemSite::of(arr);
                LS_SAVE();
                arr->append(top[-1]);
                moveInto(top[-3], top[-1]);
                top -= 2;
                LS_NEXT(5);
            }
            if (i >= arr->size() || !arr->hasElement(i))
                goto slow;
            code->elemSaw[LS_OPERAND(1)] |= ElemSite::of(arr);
            LS_SAVE();
            arr->put(i, top[-1]);
            // The key is a number, with nothing to let go of.
            moveInto(top[-3], top[-1]);
            top -= 2;
            LS_NEXT(5);
        }

        // ---------------------------------------------------------- control ---
        L_Return: {
            Value result = std::move(*--top);
            frame->stack.setEnd(top);
            if (frame == &entry)
                return result;
            leaving = std::move(result);
            goto returnInline;
        }
        L_ReturnUndefined:
            frame->stack.setEnd(top);
            if (frame == &entry)
                return Value::undefined();
            leaving = Value::undefined();
            goto returnInline;
        returnInline:
            // `leaving` goes back to the frame below, whose call entered this one in this loop. A constructor that
            // returns no object gives the one it made.
            if (frame->constructing && !leaving.isObject())
                leaving = frame->thisValue;
            leaveInline(rt, frame);
            code = frame->code;
            c = quickened(*code);
            LS_LOAD();
            ip = c + frame->pc;
            // The call's function, `this` and arguments, given up only now, for the result.
            for (std::uint32_t n = LS_OPERAND(1) + (Op(*ip) == Op::New ? 1 : 2); n; --n)
                (--top)->~Value();
            new (top++) Value(std::move(leaving));
            LS_NEXT(5);
        L_Jump:
            LS_JUMP(LS_OPERAND(1), 5);
        L_JumpIfFalse:
        L_JumpIfTrue: {
            const Value& v = top[-1];
            bool truthy;
            if (v.type() == Type::Bool) {
                truthy = detail::Access::boolean(v);
            } else if (v.type() == Type::Double) {
                const double d = detail::Access::r8(v);
                truthy = d == d && d != 0;
            } else {
                truthy = toBoolean(v);
            }
            (--top)->~Value();
            if (truthy != (Op(*ip) == Op::JumpIfTrue))
                LS_NEXT(5);
            LS_JUMP(LS_OPERAND(1), 5);
        }
        L_JumpIfFalseKeep:
            if (!toBoolean(top[-1])) {
                ip = c + LS_OPERAND(1);
                LS_DISPATCH();
            }
            LS_NEXT(5);
        L_JumpIfTrueKeep:
            if (toBoolean(top[-1])) {
                ip = c + LS_OPERAND(1);
                LS_DISPATCH();
            }
            LS_NEXT(5);
        L_JumpIfNullishKeep:
            if (top[-1].isNullish()) {
                ip = c + LS_OPERAND(1);
                LS_DISPATCH();
            }
            LS_NEXT(5);
        L_JumpIfNotNullishKeep:
            if (!top[-1].isNullish()) {
                ip = c + LS_OPERAND(1);
                LS_DISPATCH();
            }
            LS_NEXT(5);

        // -------------------------------------------------------- operators ---
#define LS_BOTH_DOUBLE() (top[-2].type() == Type::Double && top[-1].type() == Type::Double)
#define LS_A detail::Access::r8(top[-2])
#define LS_B detail::Access::r8(top[-1])
#define LS_ARITH(expr)            \
    if (!LS_BOTH_DOUBLE())        \
        goto slow;                \
    putDouble(top[-2], (expr));   \
    --top;                        \
    LS_NEXT(1)
#define LS_RELATION(expr)                \
    if (!LS_BOTH_DOUBLE())               \
        goto slow;                       \
    new (&top[-2]) Value(bool(expr));    \
    --top;                               \
    LS_NEXT(1)
        L_Add:
            LS_ARITH(LS_A + LS_B);
        L_Sub:
            LS_ARITH(LS_A - LS_B);
        L_Mul:
            LS_ARITH(LS_A * LS_B);
        L_Div:
            LS_ARITH(LS_A / LS_B);
        L_Mod: {
            if (!LS_BOTH_DOUBLE())
                goto slow;
            const double a = LS_A, b = LS_B;
            double r;
            if (a > 0 && b > 0 && a <= 2147483647.0 && b <= 2147483647.0 && double(std::int32_t(a)) == a &&
                double(std::int32_t(b)) == b)
                r = double(std::int32_t(a) % std::int32_t(b));
            else
                r = std::fmod(a, b);
            putDouble(top[-2], r);
            --top;
            LS_NEXT(1);
        }
        L_BitAnd:
            LS_ARITH(double(int32Of(LS_A) & int32Of(LS_B)));
        L_BitOr:
            LS_ARITH(double(int32Of(LS_A) | int32Of(LS_B)));
        L_BitXor:
            LS_ARITH(double(int32Of(LS_A) ^ int32Of(LS_B)));
        L_Shl:
            LS_ARITH(double(std::int32_t(std::uint32_t(int32Of(LS_A)) << (std::uint32_t(int32Of(LS_B)) & 31))));
        L_Shr:
            LS_ARITH(double(int32Of(LS_A) >> (std::uint32_t(int32Of(LS_B)) & 31)));
        L_UShr:
            LS_ARITH(double(std::uint32_t(int32Of(LS_A)) >> (std::uint32_t(int32Of(LS_B)) & 31)));
        L_Lt:
            LS_RELATION(LS_A < LS_B);
        L_Le:
            LS_RELATION(LS_A <= LS_B);
        L_Gt:
            LS_RELATION(LS_A > LS_B);
        L_Ge:
            LS_RELATION(LS_A >= LS_B);
        L_StrictEq:
        L_StrictNe: {
            const bool same = LS_BOTH_DOUBLE() ? LS_A == LS_B : strictEquals(top[-2], top[-1]);
            (--top)->~Value();
            top[-1].~Value();
            new (&top[-1]) Value(same == (Op(*ip) == Op::StrictEq));
            LS_NEXT(1);
        }
        L_Inc:
            if (top[-1].type() != Type::Double)
                goto slow;
            putDouble(top[-1], detail::Access::r8(top[-1]) + 1);
            LS_NEXT(1);
        L_Dec:
            if (top[-1].type() != Type::Double)
                goto slow;
            putDouble(top[-1], detail::Access::r8(top[-1]) - 1);
            LS_NEXT(1);
        L_Neg:
            if (top[-1].type() != Type::Double)
                goto slow;
            putDouble(top[-1], -detail::Access::r8(top[-1]));
            LS_NEXT(1);
        L_Not: {
            const bool truthy = toBoolean(top[-1]);
            top[-1].~Value();
            new (&top[-1]) Value(!truthy);
            LS_NEXT(1);
        }

        // ------------------------------------------------------------ calls ---
        L_Call: {
            // func this arg... -> result. A function of bytecode is entered straight from here, its arguments moved
            // into its frame->
            const std::uint32_t argc = LS_OPERAND(1);
            Value* const args = top - argc;
            DynObject* const callee = asObject(args[-2]);
            if (!callee || callee->cls != ObjClass::Function)
                goto slow;
            auto* const fn = static_cast<DynFunction*>(callee);
            if (fn->fnKind != FnKind::Bytecode || !fn->code || fn->isClassConstructor)
                goto slow;
            LS_SAVE();
#if SCRIPT_ENABLE_DYN_JIT
            code->noteCall(frame->pc, fn->code);
#endif
            const FunctionCode& target = *fn->code;
            if (!inlineCallable(rt, target)) {
                {
                    Value result;
                    {
                        DepthGuard guard(rt);
                        result = invokeBytecode(rt, fn, args[-1], args, argc, nullptr, true);
                    }
                    while (top != args - 2)
                        (--top)->~Value();
                    new (top++) Value(std::move(result));
                }
                LS_NEXT(5);
            }
            if (++rt.interpTicks >= kInterruptInterval / 16) [[unlikely]] {
                rt.interpTicks = 0;
                if (rt.ctx.interruptAsked())
                    throwError(rt, ErrorCode::Interrupted, "execution was interrupted");
            }
            // Into the callee's frame, run by this same loop, which goes back to this one when it returns.
            noteArguments(target, args, argc);
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
            censusInterpretedCall(target);
#endif
            Frame& next = rt.acquireFrame(rt.frames.size());
            next.begin(fn, &target, args[-1], nullptr);
            const std::size_t plain = std::min<std::size_t>(argc, target.numLocals);
            for (std::size_t i = 0; i < plain; ++i)
                moveInto(next.locals[i], args[i]);
            // The callee stays on this stack, with `this` and what is left of the arguments, until the call returns:
            // it may be the only reference to the function running.
            frame->stack.setEnd(top);
            next.inlineCall = true;
            rt.frames.push_back(&next);
            ++rt.ctx.callDepth;
            frame = &next;
            code = &target;
            c = quickened(target);
            startLoops(rt, next);
            LS_LOAD();
            ip = c;
            LS_DISPATCH();
        }

        L_New: {
            // ctor arg... -> object. A plain function of bytecode is entered as a call is, with a new object for `this`
            // made the way native code makes it.
            const std::uint32_t argc = LS_OPERAND(1);
            Value* const args = top - argc;
            DynObject* const callee = asObject(args[-1]);
            if (!callee || callee->cls != ObjClass::Function)
                goto slow;
            auto* const fn = static_cast<DynFunction*>(callee);
            if (fn->fnKind != FnKind::Bytecode || !fn->code || fn->isArrow || fn->prototypePending ||
                fn->isDerivedConstructor || fn->fieldInit || fn->code->isMethod)
                goto slow;
            const Prop* const prototype = fn->findOwn(rt.atom.prototype.get());
            if (!prototype || fn->accessorOf(*prototype))
                goto slow;
            const FunctionCode& target = *fn->code;
            if (!inlineCallable(rt, target))
                goto slow;
            LS_SAVE();
            DynObject* proto = asObject(prototype->value);
            if (!proto)
                proto = rt.objectProto.get();
            Shape* const root = rt.rootShapeFor(proto);
            Frame* nextFrame;
            {
                Value self = detail::Access::adopt(Type::Object, rt.newObjectSized(proto, root ? std::min<std::uint32_t>(root->expect, 32) : 0));
                if (++rt.interpTicks >= kInterruptInterval / 16) [[unlikely]] {
                    rt.interpTicks = 0;
                    if (rt.ctx.interruptAsked())
                        throwError(rt, ErrorCode::Interrupted, "execution was interrupted");
                }
                noteArguments(target, args, argc);
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
                censusInterpretedCall(target);
#endif
                nextFrame = &rt.acquireFrame(rt.frames.size());
                nextFrame->begin(fn, &target, std::move(self), fn);
            }
            Frame& next = *nextFrame;
            const std::size_t plain = std::min<std::size_t>(argc, target.numLocals);
            for (std::size_t i = 0; i < plain; ++i)
                moveInto(next.locals[i], args[i]);
            frame->stack.setEnd(top);
            next.inlineCall = true;
            next.constructing = true;
            rt.frames.push_back(&next);
            ++rt.ctx.callDepth;
            frame = &next;
            code = &target;
            c = quickened(target);
            startLoops(rt, next);
            LS_LOAD();
            ip = c;
            LS_DISPATCH();
        }

        // ------------------------------------------------------- iteration ---
        L_IterNext: {
            // iterator -> iterator value, or to the target when it is done.
            LS_ROOM(1);
            LS_SAVE();
            bool done;
            {
                Value item;
                done = !iteratorStep(rt, top[-1], item);
                if (!done)
                    new (top++) Value(std::move(item));
            }
            if (done) {
                ip = c + LS_OPERAND(1);
                LS_DISPATCH();
            }
            LS_NEXT(5);
        }
        L_Yield: {
            // value -> sent: the coroutine's frame, always the one called from C++, is left until it is resumed.
            if (frame != &entry || !frame->coroutine)
                goto slow;
            frame->coroutine->returnPc = LS_OPERAND(1);
            ip += 5;
            Value yielded = std::move(*--top);
            LS_SAVE();
            frame->left = Frame::Left::Yielded;
            return yielded;
        }

        // ------------------------------------------------ objects and tests ---
        L_NewObject: {
            LS_ROOM(1);
            LS_SAVE();
            LS_PUSH(detail::Access::adopt(Type::Object, rt.newObjectSized(rt.objectProto.get(), LS_OPERAND(1))));
            LS_NEXT(5);
        }
        L_DefField: {
            // obj value -> obj, for a literal whose shape this site has seen grow by this name before.
            const std::uint32_t operand = LS_OPERAND(1);
            const std::uint32_t index = operand >> kSiteShift;
            DynObject* const obj = asObject(top[-2]);
            if (index == kNoSite || code->sites.empty() || !obj || !obj->shape)
                goto slow;
            const PropertySite& site = code->sites[index];
            Shape* const to = site.addTo ? site.definesFrom(obj->shape) : nullptr;
            if (!to)
                goto slow;
            LS_SAVE();
            obj->appendKnown(std::move(top[-1]), to);
            --top;
            LS_NEXT(5);
        }
        L_Eq:
        L_Ne: {
            // The cases with nothing to convert: numbers, a test against null or undefined, the same kind of reference.
            const Value& a = top[-2];
            const Value& b = top[-1];
            bool same;
            if (a.type() == Type::Double && b.type() == Type::Double)
                same = LS_A == LS_B;
            else if (a.isNullish() || b.isNullish())
                same = a.isNullish() && b.isNullish();
            else if (a.type() == b.type() && (a.type() == Type::Object || a.type() == Type::String || a.type() == Type::Bool))
                same = strictEquals(a, b);
            else
                goto slow;
            (--top)->~Value();
            top[-1].~Value();
            new (&top[-1]) Value(same == (Op(*ip) == Op::Eq));
            LS_NEXT(1);
        }
        L_TypeOf: {
            LS_SAVE();
            {
                Value name = rt.typeOfValue(top[-1]);
                moveInto(top[-1], name);
            }
            LS_NEXT(1);
        }
        L_Void:
            top[-1].~Value();
            new (&top[-1]) Value(Value::undefined());
            LS_NEXT(1);

        // ------------------------------------------- pairs done in one go ---
        L_QGetLocal2:
            LS_ROOM(2);
            LS_PUSH(locals[LS_OPERAND(1)]);
            LS_PUSH(locals[LS_OPERAND(6)]);
            LS_NEXT(10);
        L_QGetLocalConst:
            LS_ROOM(2);
            LS_PUSH(locals[LS_OPERAND(1)]);
            LS_PUSH(code->consts[LS_OPERAND(6)]);
            LS_NEXT(10);
        L_QSetLocalPop:
            // Dup, SetLocal, Pop
            --top;
            code->noteLocalStore(LS_OPERAND(2), *top);
            moveInto(locals[LS_OPERAND(2)], *top);
            LS_NEXT(7);
        L_QIncLocal:
        L_QDecLocal: {
            Value& v = locals[LS_OPERAND(1)];
            if (v.type() != Type::Double)
                goto slow;
            putDouble(v, detail::Access::r8(v) + (Op(*ip) == Op::QIncLocal ? 1 : -1));
            LS_NEXT(14);
        }
        L_ToNumber:
            if (top[-1].type() != Type::Double)
                goto slow;
            LS_NEXT(1);
        L_QCompareJump: {
            // A comparison, then JumpIfFalse or JumpIfTrue at ip + 1.
            const Op compare = Op(code->code[ip - c]);
            bool holds;
            if (LS_BOTH_DOUBLE()) {
                const double x = LS_A, y = LS_B;
                switch (compare) {
                    case Op::Lt: holds = x < y; break;
                    case Op::Le: holds = x <= y; break;
                    case Op::Gt: holds = x > y; break;
                    case Op::Ge: holds = x >= y; break;
                    case Op::Eq:
                    case Op::StrictEq: holds = x == y; break;
                    default: holds = x != y; break;
                }
            } else if (compare == Op::StrictEq || compare == Op::StrictNe) {
                // Strict equality has no side effects to order, whatever the operands.
                holds = strictEquals(top[-2], top[-1]) == (compare == Op::StrictEq);
            } else {
                goto slow;
            }
            (--top)->~Value();
            (--top)->~Value();
            if (holds != (Op(ip[1]) == Op::JumpIfTrue))
                LS_NEXT(6);
            ++ip;
            LS_JUMP(LS_OPERAND(1), 5);
        }

        // ------------------------------------------- everything else ---
        L_PushCallee:
        L_PopN:
        L_Dup2:
        L_Rot3:
        L_NewCell:
        L_RenewCell:
        L_SetGlobal:
        L_DefGlobal:
        L_TypeofGlobal:
        L_DeleteGlobal:
        L_GetPropBound:
        L_GetElemDup:
        L_DeleteProp:
        L_DeleteElem:
        L_DefGetter:
        L_DefSetter:
        L_DefElem:
        L_DefMethod:
        L_DefMethodElem:
        L_ObjectRest:
        L_ClassSetup:
        L_SetProtoOf:
        L_GetSuper:
        L_SetSuper:
        L_SetSuperElem:
        L_GetSuperElem:
        L_NewArray:
        L_ArrayAppend:
        L_ArraySpread:
        L_ObjectSpread:
        L_Closure:
        L_DirectEval:
        L_NewRegExp:
        L_CallSpread:
        L_NewSpread:
        L_CallSuper:
        L_CallSuperSpread:
        L_JumpSub:
        L_EndFinally:
        L_Throw:
        L_ThrowConstAssign:
        L_ThrowTdz:
        L_ForInStart:
        L_ForInNext:
        L_IterStart:
        L_IterNextOpt:
        L_IterRest:
        L_IterClose:
        L_IterStartLoop:
        L_IterCloseAt:
        L_IterCloseThrow:
        L_NewPrivateName:
        L_PrivateIn:
        L_DefPrivate:
        L_DefPrivateMethod:
        L_DefPrivateAccessor:
        L_DefAccessorElem:
        L_CheckThis:
        L_DerivedReturn:
        L_PushNewTarget:
        L_CallSuperVia:
        L_CallSuperViaSpread:
        L_BindThis:
        L_SetFieldInit:
        L_CallStaticInit:
        L_SetHome:
        L_NameFunctionElem:
        L_CoStart:
        L_Await:
        L_DelegateStart:
        L_DelegateCall:
        L_DelegateCheck:
        L_DelegateDone:
        L_AsyncIterStart:
        L_AsyncIterCall:
        L_AsyncIterCheck:
        L_AsyncIterClose:
        L_Pow:
        L_Pos:
        L_BitNot:
        L_In:
        L_InstanceOf:
        L_ToString:
        L_ToObject:
        L_ToPropertyKey:
            goto slow;
        } catch (Exception& e) {
            // Whatever threw had the frame's state written back first. The frames this loop entered itself are left one
            // by one until one of them has a handler; the one called from C++ throws on.
            while (!findHandler(*frame, e.value())) {
                if (frame == &entry) {
                    unhandled = std::current_exception();
                    break;
                }
                leaveInline(rt, frame);
            }
            code = frame->code;
            c = quickened(*code);
        } catch (...) {
            while (frame != &entry)
                leaveInline(rt, frame);
            unhandled = std::current_exception();
        }
        if (unhandled)
            std::rethrow_exception(unhandled);
    }
#undef LS_LOAD
#undef LS_SAVE
#undef LS_DISPATCH
#undef LS_NEXT
#undef LS_ROOM
#undef LS_OPERAND
#undef LS_PUSH
#undef LS_JUMP
#undef LS_BOTH_DOUBLE
#undef LS_A
#undef LS_B
#undef LS_ARITH
#undef LS_RELATION
}

}  // namespace

Value resumeInterpreter(Runtime& rt, DynFunction* fn, const FunctionCode& code, const Value& thisValue, std::uint32_t pc,
                        void (*fill)(Frame&, void*), void* state)
{
    Frame& frame = rt.acquireFrame(rt.frames.size());
    frame.begin(fn, &code, thisValue, nullptr);
    rt.frames.push_back(&frame);
    struct PopFrame
    {
        Runtime* rt;
        Frame* frame;
        ~PopFrame()
        {
            rt->frames.pop_back();
            frame->end();
        }
    } popper{&rt, &frame};
    fill(frame, state);
    frame.pc = pc;
    // A derived constructor's `this` is what its local says, `super()` having been called or not.
    if (code.derivedThisSlot != FunctionCode::kNoSlot) {
        const std::uint32_t slot = code.derivedThisSlot;
        frame.thisValue = frame.cells[slot] ? frame.cells[slot]->value : frame.locals[slot];
    }
    return execute(rt, frame);
}

// ------------------------------------------------------------ promises ---

namespace {
void settledAwait(Runtime& rt, DynCoroutine* co, bool fulfilled, const Value& result);
}

Value makePromise(Runtime& rt)
{
    auto* p = rt.newCell<DynPromise>();
    p->setProto(rt.promiseProto.get());
    return detail::Access::adopt(Type::Object, p);
}

namespace {

void scheduleReactions(Runtime& rt, DynPromise* p)
{
    const bool fulfilled = p->state == DynPromise::State::Fulfilled;
    for (DynPromise::Reaction& r : p->reactions) {
        Job job;
        job.fulfilled = fulfilled;
        job.result = p->result;
        if (r.coroutine) {
            job.kind = Job::Kind::Await;
            job.fn = detail::Access::make(Type::Object, r.coroutine.get());
        } else if (!r.next) {
            // Another constructor's promise: what the handler gives goes to its resolve, what it throws to its reject.
            job.kind = Job::Kind::Capability;
            job.fn = fulfilled ? r.onFulfilled : r.onRejected;
            job.target = r.capResolve;
            job.reject = r.capReject;
        } else {
            job.kind = Job::Kind::Reaction;
            job.fn = fulfilled ? r.onFulfilled : r.onRejected;
            job.target = detail::Access::make(Type::Object, r.next.get());
        }
        rt.jobs.push_back(std::move(job));
    }
    p->reactions.clear();
}

}  // namespace

void resolvePromise(Runtime& rt, DynPromise* p, const Value& value)
{
    if (p->state != DynPromise::State::Pending)
        return;
    if (value.isObject() && asObject(value) == p) {
        rejectPromise(rt, p, makeErrorValue(rt, ErrorCode::TypeError, "a promise cannot be resolved with itself"));
        return;
    }
    // Adopting a thenable is what makes promise chaining flatten.
    if (value.isObject()) {
        Value then;
        try {
            then = getProperty(rt, value, rt.atom.then.get());
        } catch (Exception& e) {
            rejectPromise(rt, p, e.value());
            return;
        }
        if (asFunction(then)) {
            const Value self = detail::Access::make(Type::Object, p);
            // A promise of this engine's with the built-in `then`: the job calling `then` with p's resolving functions
            // is a reaction that hands the outcome on to p, made when the job runs.
            if (detail::Access::ptr(then) == rt.intrinsics[Runtime::PromiseThen].get() && asObject(value)->cls == ObjClass::Promise) {
                Job job;
                job.kind = Job::Kind::Adopt;
                job.fn = value;
                job.target = self;
                rt.jobs.push_back(std::move(job));
                return;
            }
            // One of the two counts, once: what the thenable does after that is ignored.
            auto done = std::make_shared<bool>(false);
            Value onOk = rt.makeFunction(String(), [self, done](CallInfo& ci) -> Value {
                if (!*done) {
                    *done = true;
                    resolvePromise(rtOf(ci), static_cast<DynPromise*>(asObject(self)), ci.arg(0));
                }
                return Value::undefined();
            }, 1);
            Value onErr = rt.makeFunction(String(), [self, done](CallInfo& ci) -> Value {
                if (!*done) {
                    *done = true;
                    rejectPromise(rtOf(ci), static_cast<DynPromise*>(asObject(self)), ci.arg(0));
                }
                return Value::undefined();
            }, 1);
            rt.enqueue(rt.makeFunction(ascii(""),
                                       [then, value, onOk, onErr](CallInfo& ci) -> Value {
                                           Runtime& rtc = rtOf(ci);
                                           try {
                                               callValue(rtc, then, value, {onOk, onErr});
                                           } catch (Exception& e) {
                                               callValue(rtc, onErr, Value::undefined(), {e.value()});
                                           }
                                           return Value::undefined();
                                       },
                                       0),
                       {});
            return;
        }
    }
    p->state = DynPromise::State::Fulfilled;
    p->result = value;
    scheduleReactions(rt, p);
}

void addReaction(Runtime& rt, DynPromise* p, DynPromise::Reaction reaction)
{
    p->handled = true;
    p->reactions.push_back(std::move(reaction));
    if (p->state != DynPromise::State::Pending)
        scheduleReactions(rt, p);
}

void rejectPromise(Runtime& rt, DynPromise* p, const Value& reason)
{
    if (p->state != DynPromise::State::Pending)
        return;
    p->state = DynPromise::State::Rejected;
    p->result = reason;
    if (p->reactions.empty() && !p->handled) {
        // A host that never drains the queue must not accumulate these for ever.
        if (rt.unhandled.size() >= 256)
            rt.unhandled.erase(rt.unhandled.begin());
        rt.unhandled.emplace_back(p);
    }
    scheduleReactions(rt, p);
}

Value makeSettler(Runtime& rt, const Value& promise, bool reject)
{
    return rt.makeFunction(ascii(""), [promise, reject](CallInfo& ci) -> Value {
        auto* target = static_cast<DynPromise*>(asObject(promise));
        Runtime& rtc = *runtimeOf(promise);
        if (reject)
            rejectPromise(rtc, target, ci.arg(0));
        else
            resolvePromise(rtc, target, ci.arg(0));
        return Value::undefined();
    }, 1);
}

// ---------------------------------------------------------- coroutines ---

DynCoroutine::DynCoroutine() : frame(std::make_unique<Frame>())
{
    cls = ObjClass::Generator;
    frame->coroutine = this;
}

DynCoroutine::~DynCoroutine() = default;

void DynCoroutine::children(GcList& out) const
{
    DynObject::children(out);
    const auto add = [&out](const Value& v) {
        if (GCObject* p = detail::Access::ptr(v))
            out.push_back(p);
    };
    add(received);
    for (const Value& v : frame->locals)
        add(v);
    for (const Ref<Box>& box : frame->cells) {
        if (box)
            out.push_back(box.get());
    }
    for (const Value& v : frame->stack)
        add(v);
    add(frame->thisValue);
    add(frame->pendingException);
    if (frame->newTarget)
        out.push_back(frame->newTarget.get());
    if (function)
        out.push_back(function.get());
    if (promise)
        out.push_back(promise.get());
    for (const Request& r : requests) {
        add(r.value);
        if (r.promise)
            out.push_back(r.promise.get());
    }
}

void DynCoroutine::clearReferences()
{
    DynObject::clearReferences();
    frame->end();
    frame->coroutine = this;
    received = Value::undefined();
    function.reset();
    promise.reset();
    requests.clear();
}

Value iterResult(Runtime& rt, const Value& value, bool done)
{
    if (!rt.iterDoneShape) {
        Shape* root = rt.rootShapeFor(rt.objectProto.get());
        Shape* withValue = root ? rt.shapeAfter(root, rt.atom.value.get(), PropDefault) : nullptr;
        Shape* withDone = withValue ? rt.shapeAfter(withValue, rt.atom.done.get(), PropDefault) : nullptr;
        if (withDone) {
            rt.iterRootShape = root;
            rt.iterValueShape = withValue;
            rt.iterDoneShape = withDone;
        }
    }
    DynObject* out = rt.newObjectSized(rt.objectProto.get(), 2);
    Value handle = detail::Access::adopt(Type::Object, out);
    if (rt.iterDoneShape && out->shape == rt.iterRootShape) {
        out->appendKnown(value, rt.iterValueShape);
        out->appendKnown(Value(done), rt.iterDoneShape);
        return handle;
    }
    out->putOwn(rt.atom.value.get(), value);
    out->putOwn(rt.atom.done.get(), Value(done));
    return handle;
}

namespace {

void stepAsync(Runtime& rt, DynCoroutine* co, DynCoroutine::Resume mode, const Value& value);
void drainAsyncGenerator(Runtime& rt, DynCoroutine* co);

/// Run the frame until it next leaves. What it left for is in `left`.
Value runCoroutine(Runtime& rt, DynCoroutine* co, DynCoroutine::Resume mode, const Value& value)
{
    Frame& frame = *co->frame;
    if (co->state != DynCoroutine::State::SuspendedStart) {
        if (co->delegating) {
            co->mode = mode;
            co->received = value;
        } else if (mode == DynCoroutine::Resume::Throw) {
            co->throwOnResume = true;
            co->received = value;
        } else {
            frame.stack.push_back(value);
            if (mode == DynCoroutine::Resume::Return)
                frame.pc = co->returnPc;
        }
    }
    co->state = DynCoroutine::State::Running;
    frame.left = Frame::Left::Finished;
    DepthGuard depth(rt);
    rt.frames.push_back(&frame);
    struct Pop
    {
        Runtime& rt;
        ~Pop() { rt.frames.pop_back(); }
    } pop{rt};
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
    censusInterpretedCall(*frame.code);
#endif
    return execute(rt, frame);
}

void finishCoroutine(DynCoroutine* co)
{
    co->state = DynCoroutine::State::Completed;
    co->frame->end();
    co->frame->coroutine = co;
}

/// The promise an `await` waits on, and what happens when it settles.
void awaitValue(Runtime& rt, DynCoroutine* co, const Value& value)
{
    Value waited;
    try {
        DynObject* object = asObject(value);
        if (object && object->cls == ObjClass::Promise &&
            detail::Access::ptr(getProperty(rt, value, rt.atom.constructor.get())) == rt.promiseCtor.get()) {
            waited = value;
        } else {
            waited = makePromise(rt);
            resolvePromise(rt, static_cast<DynPromise*>(asObject(waited)), value);
        }
    } catch (Exception& e) {
        settledAwait(rt, co, false, e.value());
        return;
    }
    DynPromise::Reaction reaction;
    reaction.coroutine.reset(co);
    addReaction(rt, static_cast<DynPromise*>(asObject(waited)), std::move(reaction));
}

void settleRequest(Runtime& rt, DynCoroutine* co, bool fulfilled, const Value& value)
{
    const Ref<DynPromise> promise = co->requests.front().promise;
    co->requests.erase(co->requests.begin());
    if (fulfilled)
        resolvePromise(rt, promise.get(), value);
    else
        rejectPromise(rt, promise.get(), value);
}

void stepAsync(Runtime& rt, DynCoroutine* co, DynCoroutine::Resume mode, const Value& value)
{
    const Value keep = detail::Access::make(Type::Object, co);
    Value out;
    bool threw = false;
    try {
        out = runCoroutine(rt, co, mode, value);
    } catch (Exception& e) {
        threw = true;
        out = e.value();
    }
    if (!threw && co->frame->left == Frame::Left::Awaiting) {
        awaitValue(rt, co, out);
        return;
    }
    if (co->coKind == DynCoroutine::Kind::AsyncFunction) {
        finishCoroutine(co);
        const Ref<DynPromise> promise = co->promise;
        if (threw)
            rejectPromise(rt, promise.get(), out);
        else
            resolvePromise(rt, promise.get(), out);
        return;
    }
    if (!threw && co->frame->left == Frame::Left::Yielded) {
        co->state = DynCoroutine::State::SuspendedYield;
        settleRequest(rt, co, true, iterResult(rt, out, false));
    } else {
        finishCoroutine(co);
        settleRequest(rt, co, !threw, threw ? out : iterResult(rt, out, true));
    }
    drainAsyncGenerator(rt, co);
}

void drainAsyncGenerator(Runtime& rt, DynCoroutine* co)
{
    while (!co->requests.empty()) {
        if (co->state == DynCoroutine::State::Running || co->state == DynCoroutine::State::AwaitingReturn)
            return;
        const DynCoroutine::Resume mode = co->requests.front().mode;
        const Value value = co->requests.front().value;
        if (co->state == DynCoroutine::State::SuspendedStart && mode != DynCoroutine::Resume::Next)
            finishCoroutine(co);
        if (co->state != DynCoroutine::State::Completed) {
            stepAsync(rt, co, mode, value);
            return;
        }
        if (mode == DynCoroutine::Resume::Next) {
            settleRequest(rt, co, true, iterResult(rt, Value::undefined(), true));
        } else if (mode == DynCoroutine::Resume::Throw) {
            settleRequest(rt, co, false, value);
        } else {
            co->state = DynCoroutine::State::AwaitingReturn;
            awaitValue(rt, co, value);
            return;
        }
    }
}

void settledAwait(Runtime& rt, DynCoroutine* co, bool fulfilled, const Value& result)
{
    if (co->state == DynCoroutine::State::AwaitingReturn) {
        co->state = DynCoroutine::State::Completed;
        settleRequest(rt, co, fulfilled, fulfilled ? iterResult(rt, result, true) : result);
        drainAsyncGenerator(rt, co);
        return;
    }
    stepAsync(rt, co, fulfilled ? DynCoroutine::Resume::Next : DynCoroutine::Resume::Throw, result);
}

Value startCoroutine(Runtime& rt, Frame& frame, std::uint32_t pc)
{
    const FunctionCode& code = *frame.code;
    auto* co = rt.newCell<DynCoroutine>();
    Value handle = detail::Access::adopt(Type::Object, co);
    co->coKind = !code.isGenerator ? DynCoroutine::Kind::AsyncFunction
                                   : code.isAsync ? DynCoroutine::Kind::AsyncGenerator : DynCoroutine::Kind::Generator;
    co->function.reset(frame.fn);
    Frame& own = *co->frame;
    own.fn = frame.fn;
    own.code = frame.code;
    own.pc = pc;
    own.locals.swap(frame.locals);
    own.cells.swap(frame.cells);
    own.stack.swap(frame.stack);
    own.subStack.swap(frame.subStack);
    own.thisValue = std::move(frame.thisValue);
    own.pendingException = std::move(frame.pendingException);
    own.newTarget = std::move(frame.newTarget);
    if (co->coKind == DynCoroutine::Kind::AsyncFunction) {
        co->setProto(rt.objectProto.get());
        Value promise = makePromise(rt);
        co->promise.reset(static_cast<DynPromise*>(asObject(promise)));
        stepAsync(rt, co, DynCoroutine::Resume::Next, Value::undefined());
        return promise;
    }
    // What it inherits is whatever the function's `prototype` is when it is called.
    const bool isAsync = co->coKind == DynCoroutine::Kind::AsyncGenerator;
    DynObject* proto = asObject(getProperty(rt, detail::Access::make(Type::Object, frame.fn), rt.atom.prototype.get()));
    co->setProto(proto ? proto : isAsync ? rt.asyncGeneratorProto.get() : rt.generatorProto.get());
    return handle;
}

}  // namespace

void runPromiseJob(Runtime& rt, Job& job)
{
    const Value& handler = job.fn;
    const Value& result = job.result;
    switch (job.kind) {
        case Job::Kind::Await:
            settledAwait(rt, static_cast<DynCoroutine*>(asObject(handler)), job.fulfilled, result);
            return;
        case Job::Kind::Adopt: {
            auto* source = static_cast<DynPromise*>(asObject(handler));
            auto* target = static_cast<DynPromise*>(asObject(job.target));
            // What the built-in `then` asks first; a constructor of another kind gets `then` called as written.
            Value ctor;
            try {
                ctor = speciesConstructor(rt, handler, detail::Access::make(Type::Object, rt.promiseCtor.get()));
            } catch (Exception& e) {
                rejectPromise(rt, target, e.value());
                return;
            }
            if (detail::Access::ptr(ctor) != rt.promiseCtor.get()) {
                try {
                    callValue(rt, detail::Access::make(Type::Object, rt.intrinsics[Runtime::PromiseThen].get()), handler,
                              {makeSettler(rt, job.target, false), makeSettler(rt, job.target, true)});
                } catch (Exception& e) {
                    rejectPromise(rt, target, e.value());
                }
                return;
            }
            DynPromise::Reaction reaction;
            reaction.next.reset(target);
            addReaction(rt, source, std::move(reaction));
            return;
        }
        case Job::Kind::Capability: {
            const Value& resolve = job.target;
            const Value& reject = job.reject;
            if (!asFunction(handler)) {
                if (asFunction(job.fulfilled ? resolve : reject))
                    callValue(rt, job.fulfilled ? resolve : reject, Value::undefined(), {result});
                return;
            }
            Value out;
            try {
                out = callValue(rt, handler, Value::undefined(), {result});
            } catch (Exception& e) {
                if (asFunction(reject))
                    callValue(rt, reject, Value::undefined(), {e.value()});
                return;
            }
            if (asFunction(resolve))
                callValue(rt, resolve, Value::undefined(), {out});
            return;
        }
        case Job::Kind::Reaction: {
            auto* target = static_cast<DynPromise*>(asObject(job.target));
            if (!asFunction(handler)) {
                if (job.fulfilled)
                    resolvePromise(rt, target, result);
                else
                    rejectPromise(rt, target, result);
                return;
            }
            try {
                Value out = callValue(rt, handler, Value::undefined(), {result});
                resolvePromise(rt, target, out);
            } catch (Exception& e) {
                rejectPromise(rt, target, e.value());
            }
            return;
        }
        case Job::Kind::Call:
            callValue(rt, handler, Value::undefined(), job.args);
            return;
    }
}


GeneratorStep generatorStep(Runtime& rt, DynCoroutine* g, DynCoroutine::Resume mode, const Value& value, Value& out)
{
    if (g->state == DynCoroutine::State::Running)
        throwError(rt, ErrorCode::TypeError, "the generator is already running");
    if (g->state == DynCoroutine::State::SuspendedStart && mode != DynCoroutine::Resume::Next)
        finishCoroutine(g);
    if (g->state == DynCoroutine::State::Completed) {
        if (mode == DynCoroutine::Resume::Throw)
            throwValue(rt, value);
        out = mode == DynCoroutine::Resume::Return ? value : Value::undefined();
        return GeneratorStep::Done;
    }
    try {
        out = runCoroutine(rt, g, mode, value);
    } catch (...) {
        finishCoroutine(g);
        throw;
    }
    const Frame::Left left = g->frame->left;
    if (left == Frame::Left::YieldedResult) {
        g->state = DynCoroutine::State::SuspendedYield;
        return GeneratorStep::Result;
    }
    if (left == Frame::Left::Yielded) {
        g->state = DynCoroutine::State::SuspendedYield;
        return GeneratorStep::Yielded;
    }
    finishCoroutine(g);
    return GeneratorStep::Done;
}

Value generatorResume(Runtime& rt, DynCoroutine* g, DynCoroutine::Resume mode, const Value& value)
{
    Value out;
    switch (generatorStep(rt, g, mode, value, out)) {
        case GeneratorStep::Result: return out;
        case GeneratorStep::Yielded: return iterResult(rt, out, false);
        default: return iterResult(rt, out, true);
    }
}

Value asyncGeneratorRequest(Runtime& rt, const Value& self, DynCoroutine::Resume mode, const Value& value)
{
    Value promise = makePromise(rt);
    auto* p = static_cast<DynPromise*>(asObject(promise));
    DynObject* object = asObject(self);
    if (!object || object->cls != ObjClass::Generator ||
        static_cast<DynCoroutine*>(object)->coKind != DynCoroutine::Kind::AsyncGenerator) {
        rejectPromise(rt, p, makeErrorValue(rt, ErrorCode::TypeError, "not an async generator"));
        return promise;
    }
    auto* co = static_cast<DynCoroutine*>(object);
    co->requests.push_back(DynCoroutine::Request{mode, value, Ref<DynPromise>(p)});
    drainAsyncGenerator(rt, co);
    return promise;
}

}  // namespace dyn
}  // namespace internal
}  // namespace script
