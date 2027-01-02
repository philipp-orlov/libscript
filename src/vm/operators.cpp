// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

#include "script/internal/ecmascript/bigint.hpp"
#include "script/internal/ecmascript/object.hpp"
#include "builtins_util.hpp"
#include "parts.hpp"
#include "script/internal/vm/operators.hpp"

#include <cmath>
#include <cstring>

#include "base/hash.hpp"

#include "script/internal/ecmascript/numconv.hpp"
#include "script/internal/vm/convert.hpp"

namespace script {
namespace internal {
namespace vm {

namespace {

ecmascript::bigint::Env bigEnv(VM& vm)
{
    return ecmascript::bigint::Env{vm.ctx,
                            [](void*, ErrorCode code, const char* message) { throw Error(code, message); }, &vm,
                            [](void*, std::size_t) {}};
}

ecmascript::BigIntCell* bigCell(JSValue v) noexcept { return static_cast<ecmascript::BigIntCell*>(v.asCell()); }

}  // namespace

namespace {

/// A BigInt of the `n` limbs at `limbs`, no zero at the top: owned.
JSValue bigIntOf(VM& vm, const std::uint64_t* limbs, std::size_t n, bool negative)
{
    // `newCellSized` without its virtual `heapSize` (the size is known) and without the constructor's try.
    vm.ctx.maybeCollect();
    auto* cell = vm.ctx.newTraced<ecmascript::BigIntCell>(TraceHeap::Space::Leaves, sizeof(ecmascript::BigIntCell) + n * sizeof(std::uint64_t), std::uint32_t(n));
    for (std::size_t i = 0; i < n; ++i)
        cell->limbs()[i] = limbs[i];
    cell->negative = negative;
    return JSValue::cell(cell);
}

/// A BigInt of magnitude `m` and sign `negative`, of one limb or none: owned.
JSValue smallBigInt(VM& vm, std::uint64_t m, bool negative) { return bigIntOf(vm, &m, m ? 1 : 0, negative && m); }

/// `a op b` for BigInts of at most one limb each whose result has at most one: owned, or the hole when it does not fit
/// (or for another operator), for the general way. No vector, no handle, no exception frame.
JSValue smallBigIntBinary(VM& vm, Op op, const ecmascript::BigIntCell* x, const ecmascript::BigIntCell* y)
{
    __extension__ typedef unsigned __int128 Wide;
    const std::uint64_t mx = x->count ? x->digits()[0] : 0, my = y->count ? y->digits()[0] : 0;
    const bool nx = x->negative, ny = y->negative;
    std::uint64_t m;
    bool neg;
    switch (op) {
        case Op::Sub:
        case Op::Add: {
            const bool sy = op == Op::Sub ? !ny : ny;
            if (nx == sy) {
                const Wide w = Wide(mx) + my;
                if (w >> 64)
                    return JSValue::hole();
                m = std::uint64_t(w);
                neg = nx;
            } else if (mx >= my) {
                m = mx - my;
                neg = nx;
            } else {
                m = my - mx;
                neg = sy;
            }
            break;
        }
        case Op::Mul: {
            const Wide w = Wide(mx) * my;
            if (w >> 64)
                return JSValue::hole();
            m = std::uint64_t(w);
            neg = nx != ny;
            break;
        }
        default: return JSValue::hole();
    }
    return smallBigInt(vm, m, neg);
}

}  // namespace

JSValue bigintBinary(VM& vm, Op op, JSValue a, JSValue b)
{
    if (bigCell(a)->count <= 1 && bigCell(b)->count <= 1) {
        const JSValue small = smallBigIntBinary(vm, op, bigCell(a), bigCell(b));
        if (!small.isHole())
            return small;
    }
    using ecmascript::bigint::BinaryOp;
    BinaryOp which;
    switch (op) {
        case Op::Add: which = BinaryOp::Add; break;
        case Op::Sub: which = BinaryOp::Sub; break;
        case Op::Mul: which = BinaryOp::Mul; break;
        case Op::Div: which = BinaryOp::Div; break;
        case Op::Mod: which = BinaryOp::Mod; break;
        case Op::Exp: which = BinaryOp::Pow; break;
        case Op::BitAnd: which = BinaryOp::And; break;
        case Op::BitOr: which = BinaryOp::Or; break;
        case Op::BitXor: which = BinaryOp::Xor; break;
        case Op::Shl: which = BinaryOp::Shl; break;
        case Op::Shr: which = BinaryOp::Shr; break;
        default: return vm.throwError(ErrorCode::TypeError, "BigInts have no unsigned right shift, use >> instead");
    }
    std::uint64_t limbs[ecmascript::bigint::kQuickOut];
    bool negative;
    const std::size_t n = ecmascript::bigint::quick(which, bigCell(a), bigCell(b), limbs, &negative);
    if (n == ecmascript::bigint::kSameAsFirst) {
        retain(a);
        return a;
    }
    if (n != ecmascript::bigint::kNotQuick)
        return bigIntOf(vm, limbs, n, negative);
    try {
        ecmascript::bigint::Env env = bigEnv(vm);
        return fromValue(vm, ecmascript::bigint::binary(env, which, bigCell(a), bigCell(b)));
    } catch (const Error& e) {
        return vm.throwError(e.code(), e.what());
    }
}

bool bigintBinaryInto(VM& vm, Op op, JSValue a, JSValue b, JSValue& slot)
{
    using ecmascript::bigint::BinaryOp;
    static_assert(int(Op::Shr) - int(Op::Add) == 10 && int(Op::Exp) - int(Op::Add) == int(BinaryOp::Pow) &&
                      int(Op::Shr) - int(Op::Add) == int(BinaryOp::Shr), "the operators lie in one order in both");
    std::uint64_t limbs[ecmascript::bigint::kQuickOut];
    bool negative;
    const std::size_t n = ecmascript::bigint::quick(BinaryOp(int(op) - int(Op::Add)), bigCell(a), bigCell(b), limbs, &negative);
    if (n == ecmascript::bigint::kSameAsFirst) {
        slot = a;
        return true;
    }
    if (n != ecmascript::bigint::kNotQuick) {
        slot = bigIntOf(vm, limbs, n, negative);
        return true;
    }
    const JSValue r = bigintBinary(vm, op, a, b);
    if (r.isException())
        return false;
    setRegister(vm, slot, r);
    return true;
}

int bigintOrder(JSValue a, JSValue b) noexcept
{
    const ecmascript::BigIntCell *x = bigCell(a), *y = bigCell(b);
    if (x->negative != y->negative)
        return x->negative ? -1 : 1;
    int order = 0;
    if (x->count != y->count) {
        order = x->count < y->count ? -1 : 1;
    } else {
        const std::uint64_t *p = x->digits().p, *q = y->digits().p;
        for (std::uint32_t i = x->count; i-- > 0;)
            if (p[i] != q[i]) {
                order = p[i] < q[i] ? -1 : 1;
                break;
            }
    }
    return x->negative ? -order : order;
}

int bigintOrderInt(JSValue a, std::int32_t b) noexcept
{
    const ecmascript::BigIntCell* x = bigCell(a);
    if (x->count == 0 || x->negative != (b < 0))
        return x->count ? (x->negative ? -1 : 1) : b > 0 ? -1 : b < 0 ? 1 : 0;
    const std::uint64_t m = b < 0 ? 0 - std::uint64_t(std::int64_t(b)) : std::uint64_t(b);
    const int order = x->count > 1 || x->digits()[0] > m ? 1 : x->digits()[0] < m ? -1 : 0;
    return b < 0 ? -order : order;
}

JSValue bigintUnary(VM& vm, int kind, JSValue a)
{
    if (const ecmascript::BigIntCell* x = bigCell(a); x->count <= 1 && kind != 1) {
        // -x, x + 1, x - 1 of one limb: by the binary fast path, against a one or the value itself.
        const std::uint64_t m = x->count ? x->digits()[0] : 0;
        if (kind == 0)
            return smallBigInt(vm, m, !x->negative);
        const bool up = kind == 2;
        if (x->negative == up) {  // toward zero: the magnitude goes down by one (from 0: to one of the other sign)
            if (m)
                return smallBigInt(vm, m - 1, x->negative);
            return smallBigInt(vm, 1, !up);
        }
        if (m != ~std::uint64_t(0))
            return smallBigInt(vm, m + 1, x->negative);
    }
    try {
        ecmascript::bigint::Env env = bigEnv(vm);
        switch (kind) {
            case 0: return fromValue(vm, ecmascript::bigint::negate(env, bigCell(a)));
            case 1: return fromValue(vm, ecmascript::bigint::bitNot(env, bigCell(a)));
            case 2: return fromValue(vm, ecmascript::bigint::increment(env, bigCell(a), 1));
            default: return fromValue(vm, ecmascript::bigint::increment(env, bigCell(a), -1));
        }
    } catch (const Error& e) {
        return vm.throwError(e.code(), e.what());
    }
}

JSValue bigintFromText(VM& vm, StringView text, bool* ok)
{
    if (!text.empty() && text.size() <= 19) {  // (as many digits always fit)
        std::uint64_t value = 0;
        std::size_t i = 0;
        for (; i < text.size() && text[i] >= '0' && text[i] <= '9'; ++i)
            value = value * 10 + std::uint64_t(text[i] - '0');
        if (i == text.size()) {
            *ok = true;
            return smallBigInt(vm, value, false);
        }
    }
    try {
        ecmascript::bigint::Env env = bigEnv(vm);
        Value v;
        *ok = ecmascript::bigint::parseString(env, text, v);
        return *ok ? fromValue(vm, v) : JSValue::undefined();
    } catch (const Error& e) {
        *ok = false;
        return vm.throwError(e.code(), e.what());
    }
}

JSValue bigintFromDouble(VM& vm, double d)
{
    if (std::fabs(d) < 18446744073709551616.0)
        return smallBigInt(vm, std::uint64_t(std::fabs(d)), d < 0);
    try {
        ecmascript::bigint::Env env = bigEnv(vm);
        return fromValue(vm, ecmascript::bigint::fromDouble(env, d));
    } catch (const Error& e) {
        return vm.throwError(e.code(), e.what());
    }
}

JSValue bigintToString(VM& vm, JSValue v, int radix)
{
    if (const ecmascript::BigIntCell* x = bigCell(v); x->count <= 1 && radix == 10) {
        Char room[21];
        Char *const end = room + 21, *at = end;
        std::uint64_t rest = x->count ? x->digits()[0] : 0;
        do
            *--at = Char('0' + rest % 10);
        while (rest /= 10);
        if (x->negative)
            *--at = '-';
        const StringView text(at, std::size_t(end - at));
        // (As a number's text: a new string, not looked for among the atoms.)
        return text.size() == 1 ? makeString(vm, text) : JSValue::cell(vm.ctx.newString(text));
    }
    return makeString(vm, StringView(ecmascript::bigint::toString(bigCell(v), radix)));
}

JSValue bigintFromInt64(VM& vm, std::int64_t v, bool isUnsigned)
{
    const bool negative = v < 0 && !isUnsigned;
    return smallBigInt(vm, negative ? 0 - std::uint64_t(v) : std::uint64_t(v), negative);
}

std::uint64_t bigintLow64(JSValue v) { return ecmascript::bigint::toUint64(bigCell(v)); }

JSValue bigintAsN(VM& vm, std::uint64_t bits, JSValue a, bool isSigned)
{
    if (const ecmascript::BigIntCell* x = bigCell(a); x->count <= 1) {
        if (bits > 64 ? isSigned || !x->negative : bits == 64 && !isSigned && !x->negative) {
            retain(a);
            return a;
        }
        if (bits <= 64) {
            const std::uint64_t m = x->count ? x->digits()[0] : 0, low = bits ? (x->negative ? 0 - m : m) << (64 - bits) : 0;
            const unsigned back = unsigned(64 - bits) & 63;  // (of no bits, zero stays zero)
            return isSigned ? bigintFromInt64(vm, std::int64_t(low) >> back, false) : bigintFromInt64(vm, std::int64_t(low >> back), true);
        }
    }
    try {
        ecmascript::bigint::Env env = bigEnv(vm);
        return fromValue(vm, ecmascript::bigint::asIntN(env, bits, bigCell(a), isSigned));
    } catch (const Error& e) {
        return vm.throwError(e.code(), e.what());
    }
}

double bigintToDouble(JSValue v) { return ecmascript::bigint::toDouble(bigCell(v)); }

bool bigintIsZero(JSValue v) noexcept { return bigCell(v)->digits().empty(); }

/// -1, 0 or 1, or 2 when they cannot be ordered (a NaN, a string that is no integer). `a` is a BigInt.
int bigintCompareWith(VM& vm, JSValue a, JSValue other, bool* ok)
{
    *ok = true;
    if (isBigInt(other))
        return ecmascript::bigint::compare(bigCell(a), bigCell(other));
    if (isString(other)) {
        bool parsed;
        JSValue b = bigintFromText(vm, asString(other)->text(), &parsed);
        if (!parsed) {
            if (b.isException()) {
                *ok = false;
                vm.clearException();
            }
            return 2;
        }
        const int c = ecmascript::bigint::compare(bigCell(a), bigCell(b));
        release(b);
        return c;
    }
    double d;
    if (!toNumber(vm, other, &d)) {
        *ok = false;
        return 2;
    }
    return ecmascript::bigint::compareDouble(bigCell(a), d);
}



JSValue makeString(VM& vm, StringView text)
{
    // The empty string and those of one character below 256: made once, kept for the VM's life, and atoms, so that two of
    // them (`s[i] === 'o'`) are told apart by their bits.
    if (text.size() <= 1 && (text.empty() || text[0] < 256) && !vm.tearingDown) {
        JSValue& cached = vm.smallStrings[text.empty() ? 256 : text[0]];
        if (cached.isUndefined()) {
            cached = JSValue::cell(vm.ctx.intern(text));  // (the table's count is the table's: the cache takes its own)
            retain(cached);
        }
        retain(cached);
        return cached;
    }
    // Straight to a cell, not through a host `Value` (a count taken and given back, and a conversion).
    if (text.size() <= ContextImpl::kInternedLength) {
        StringCell* hit = vm.ctx.recentAtom(text);
        const JSValue atom = JSValue::cell(hit ? hit : vm.ctx.intern(text));
        retain(atom);
        return atom;
    }
    return JSValue::cell(vm.ctx.newString(text));  // (its first count is the result's)
}

JSValue makeBuilt(VM& vm, StringView text)
{
    if (BASE_UNLIKELY(text.size() > ContextImpl::kMaxStringLength))
        return vm.throwError(ErrorCode::RangeError, "Invalid string length");
    return makeString(vm, text);
}

/// `makeSubstring` of a long part: a slice sharing the string's units. Apart, so that the short way pays no frame for
/// the `Value` here.
[[gnu::noinline]] static JSValue makeSlice(VM& vm, StringCell* cell, std::size_t start, std::size_t count)
{
    return fromValue(vm, vm.ctx.substring(cell, start, count));
}

namespace {

/// `count` units from `start` of `s`, as a string that shares the units of `s` or is made of its parts; null where a rope is
/// too deep.
StringCell* cutOf(VM& vm, StringCell* s, std::size_t start, std::size_t count, unsigned depth)
{
    if (count == s->length) {
        s->bits &= std::uint8_t(~StringCell::kSole);  // (a piece that grew in a rope: `roomAtEnd`)
        return s;
    }
    if (!s->isRope())
        return asString(makeSubstring(vm, JSValue::cell(s), start, count));
    constexpr std::uint32_t kMost = 4;
    if (depth == kMost)
        return nullptr;
    StringCell* made[kMost];
    std::uint32_t n = 0;
    std::size_t at = 0;
    for (std::uint32_t i = 0; i < s->parts() && at < start + count; ++i) {
        StringCell* const part = s->part(i);
        const std::size_t from = std::max(at, start), to = std::min(at + part->length, start + count);
        if (from < to) {
            if (n == kMost || !(made[n] = cutOf(vm, part, from - at, to - from, depth + 1)))
                return nullptr;
            ++n;
        }
        at += part->length;
    }
    if (n == 1)
        return made[0];
    return vm.ctx.newCellSized<StringCell>(StringCell::ropeBytes(n), made, n, std::uint32_t(count), 0u);
}

}  // namespace

StringCell* cutRope(VM& vm, StringCell* rope, std::size_t start, std::size_t count)
{
    if (!vm.ctx.traced || rope->length < 1024 || count < ContextImpl::kSliceLength)
        return nullptr;
    const std::size_t first = rope->part(0)->length;
    if (start + count > first && start < first) {
        if (rope->wasCut())
            return nullptr;
        rope->markCut();
    }
    return cutOf(vm, rope, start, count, 0);
}

JSValue makeSubstring(VM& vm, JSValue whole, std::size_t start, std::size_t count)
{
    StringCell* cell = asString(whole);
    if (BASE_UNLIKELY(cell->isRope()))
        if (StringCell* const part = cutRope(vm, cell, start, count))
            return JSValue::cell(part);
    const std::size_t length = cell->length;
    if (const std::uint8_t* const narrow = cell->latin1()) {
        // (Not `text()`: a part of a string kept as bytes leaves it so.)
        const std::size_t at = start < length ? start : length;
        const std::size_t n = count < length - at ? count : length - at;
        if (n > ContextImpl::kInternedLength)
            return makeSlice(vm, cell, at, n);
        Char units[ContextImpl::kInternedLength];
        for (std::size_t i = 0; i < n; ++i)
            units[i] = narrow[at + i];
        return bi::textOnce(vm, StringView(units, n));
    }
    if (count <= ContextImpl::kInternedLength || !ContextImpl::sharesSlice(count, cell->whole()->length, sizeof(Char))) {
        // (A view made here, not by `substr`: its throwing path cost every call a stack guard.)
        const StringView text = cell->text();
        const std::size_t at = start < text.size() ? start : text.size();
        return bi::textOnce(vm, StringView(text.data() + at, count < text.size() - at ? count : text.size() - at));
    }
    return makeSlice(vm, cell, start, count);
}

JSValue makeString(VM& vm, std::string_view utf8)
{
    // (The name of something, most often.)
    Char units[ContextImpl::kInternedLength];
    if (utf8.size() <= ContextImpl::kInternedLength) {
        std::size_t n = 0;
        for (; n < utf8.size() && static_cast<unsigned char>(utf8[n]) < 0x80; ++n)
            units[n] = Char(utf8[n]);
        if (n == utf8.size())
            return makeString(vm, StringView(units, n));
    }
    return makeString(vm, fromUtf8(utf8));
}

bool toBoolean(JSValue v) noexcept
{
    if (v.isInt32())
        return v.asInt32() != 0;
    if (v.isBool())
        return v.asBool();
    if (v.isDouble()) {
        const double d = v.asDouble();
        return d == d && d != 0;
    }
    if (v.isNullish() || v.isHole() || v.isUninit())
        return false;
    if (v.isCell()) {
        if (!isVmCell(v.asCell()) && cellKind(v.asCell()) == detail::CellKind::String)
            return asStringCell(v.asCell())->length != 0;
        if (!isVmCell(v.asCell()) && cellKind(v.asCell()) == detail::CellKind::BigInt)
            return !bigintIsZero(v);
        return !isHtmlDDA(v);
    }
    return false;
}

JSValue toPrimitive(VM& vm, JSValue v, bool preferString)
{
    return toPrimitiveHint(vm, v, preferString ? 2 : 1);
}

/// Whether an object with `plan` becomes the text "[object Object]" by `hint`, with no code run.
static bool plainText(const TextPlan* plan, int hint) noexcept
{
    return plan && plan->untagged && bi::isObjectToString(*plan->toString) && (hint == 2 || bi::isObjectValueOf(*plan->valueOf));
}

JSValue toPrimitiveHint(VM& vm, JSValue v, int hint)
{
    if (!isObject(v)) {
        retain(v);
        return v;
    }
    if (hint == 2 && bi::arrayTextPristine(vm, v))
        return bi::arrayText(vm, v);
    if (double time; hint == 1 && asObject(v)->cls() == ObjClass::Date && dateNumber(vm, asObject(v), &time))
        return JSValue::boxNumber(time);
    const TextPlan* plan = textPlanOf(vm, asObject(v));
    if (plainText(plan, hint)) {
        const JSValue text = JSValue::cell(vm.atoms.objectObject);
        retain(text);
        return text;
    }
    // `v[Symbol.toPrimitive]`, when it has one, decides.
    JSValue exotic = plan ? JSValue::undefined() : getPropertyMega(vm, v, vm.atoms.symToPrimitive);
    if (exotic.isException())
        return exotic;
    if (isFunction(exotic)) {
        JSValue name = makeString(vm, std::string_view(hint == 0 ? "default" : hint == 1 ? "number" : "string"));
        JSValue result = vm.call(exotic, v, &name, 1);
        release(name);
        release(exotic);
        if (result.isException())
            return result;
        if (isObject(result)) {
            release(result);
            return vm.throwError(ErrorCode::TypeError, "Cannot convert object to primitive value");
        }
        return result;
    }
    const bool present = !exotic.isNullish();
    release(exotic);
    if (present)
        return vm.throwError(ErrorCode::TypeError, "Symbol.toPrimitive is not a function");
    const bool preferString = hint == 2;
    const Key first = preferString ? vm.atoms.toString_ : vm.atoms.valueOf_;
    const Key second = preferString ? vm.atoms.valueOf_ : vm.atoms.toString_;
    for (const Key key : {first, second}) {
        JSValue method;
        if (plan) {
            method = key == vm.atoms.toString_ ? *plan->toString : *plan->valueOf;
            if (bi::isObjectValueOf(method))  // (the object itself: no primitive value)
                continue;
            retain(method);
            plan = nullptr;  // (what the call does may end it)
        } else {
            method = getPropertyMega(vm, v, key);
        }
        if (method.isException())
            return method;
        if (isFunction(method)) {
            JSValue result = vm.callLight(method, v, nullptr, 0);
            release(method);
            if (result.isException())
                return result;
            if (!isObject(result))
                return result;
            release(result);
        } else {
            release(method);
        }
    }
    return vm.throwError(ErrorCode::TypeError, "Cannot convert object to primitive value");
}

bool toNumber(VM& vm, JSValue v, double* out)
{
    if (v.isInt32()) {
        *out = v.asInt32();
        return true;
    }
    if (v.isDouble()) {
        *out = v.asDouble();
        return true;
    }
    if (v.isUndefined()) {
        *out = std::nan("");
        return true;
    }
    if (v.isNull()) {
        *out = 0;
        return true;
    }
    if (v.isBool()) {
        *out = v.asBool() ? 1 : 0;
        return true;
    }
    if (isString(v)) {
        const StringCell* s = asString(v);
        if (readInPieces(s)) {
            ecmascript::NumberScanner scanner;
            readPieces(s, scanner);
            *out = scanner.finish();
            return true;
        }
        *out = ecmascript::stringToNumber(s->text());
        return true;
    }
    if (isSymbol(v)) {
        vm.throwError(ErrorCode::TypeError, "Cannot convert a Symbol value to a number");
        return false;
    }
    if (isBigInt(v)) {
        vm.throwError(ErrorCode::TypeError, "Cannot convert a BigInt value to a number");
        return false;
    }
    if (isObject(v)) {
        JSValue prim = toPrimitive(vm, v, false);
        if (prim.isException())
            return false;
        const bool ok = toNumber(vm, prim, out);
        release(prim);
        return ok;
    }
    *out = std::nan("");
    return true;
}

JSValue toNumeric(VM& vm, JSValue v)
{
    if (v.isNumber())
        return v;
    JSValue prim = v;
    if (isObject(v)) {
        prim = toPrimitive(vm, v, false);
        if (prim.isException())
            return prim;
    }
    if (isBigInt(prim)) {
        retain(prim);
        if (prim != v)
            release(prim);
        return prim;
    }
    double d;
    const bool ok = toNumber(vm, prim, &d);
    if (prim != v)
        release(prim);
    if (!ok)
        return JSValue::exception();
    return JSValue::boxNumber(d);
}

namespace {

/// The string of a number, kept by the bits of the number while another has not taken its place
/// (`VM::numberTexts`): the same number written again finds it. Owned.
template <class Make>
JSValue numberText(VM& vm, JSValue v, Make make)
{
    if (BASE_UNLIKELY(vm.tearingDown))
        return make();
    VM::NumberText& kept = vm.numberTexts[(v.bits * base::kGoldenRatio64) >> 59];
    static_assert(VM::kNumberTexts == 32, "the top five bits index the table");
    if (kept.text && kept.bits == v.bits) {
        detail::incRef(kept.text);
        return JSValue::cell(kept.text);
    }
    const JSValue made = make();
    if (made.isCell()) {
        if (kept.text)
            detail::decRef(kept.text);
        kept.bits = v.bits;
        kept.text = made.asCell();
        detail::incRef(kept.text);
    }
    return made;
}

}  // namespace

namespace {

/// A new string of the number's text, written in the cell (digits two at a time; no copy, no host `Value`). Owned.
JSValue freshNumberText(VM& vm, JSValue v)
{
    if (v.isDouble()) {
        // (Formatted once, then copied: a fraction's length is known only by formatting it.)
        Char text[kMaxNumberText];
        const std::size_t length = formatNumberInto(v, text);
        StringCell* cell = vm.ctx.newStringUnset(length);
        std::memcpy(cell->mutableChars(), text, length * sizeof(Char));
        return JSValue::cell(cell);
    }
    StringCell* cell = vm.ctx.newStringUnset(numberTextLength(v));
    formatNumberInto(v, cell->mutableChars());
    return JSValue::cell(cell);
}

}  // namespace

JSValue toStringValue(VM& vm, JSValue v)
{
    if (isString(v)) {
        retain(v);
        return v;
    }
    if (v.isInt32()) {
        // A small index a property name was made of already: that atom (`toPropertyKey`). No table is made for this.
        const std::int32_t i = v.asInt32();
        if (i >= 0 && i < std::int32_t(VM::kIndexKeys)) {
            const Key* chunk = i < std::int32_t(VM::kSmallIndexKeys) ? vm.smallIndexKeys
                                                                      : vm.indexKeyChunks[std::size_t(i) / VM::kSmallIndexKeys];
            if (chunk && chunk[std::size_t(i) % VM::kSmallIndexKeys]) {
                const JSValue atom = JSValue::cell(chunk[std::size_t(i) % VM::kSmallIndexKeys]);
                retain(atom);
                return atom;
            }
        }
        return numberText(vm, v, [&] {
            // (A program that writes many small numbers: an atom of each, which it finds again.)
            if (i >= 0 && i < std::int32_t(VM::kSmallIndexKeys) && ++vm.smallNumberTexts > 256)
                return JSValue::cell(toPropertyKey(vm, v));
            return freshNumberText(vm, v);
        });
    }
    if (v.isDouble())
        return numberText(vm, v, [&] { return freshNumberText(vm, v); });
    if (v.isNullish() || v.isBool()) {
        const JSValue name = JSValue::cell(v.isUndefined() ? vm.atoms.undefined_ : v.isNull() ? vm.atoms.null_ : v.asBool() ? vm.atoms.true_ : vm.atoms.false_);
        retain(name);
        return name;
    }
    if (isSymbol(v))
        return vm.throwError(ErrorCode::TypeError, "Cannot convert a Symbol value to a string");
    if (isBigInt(v))
        return bigintToString(vm, v, 10);
    if (isObject(v)) {
        JSValue prim = toPrimitive(vm, v, true);
        if (prim.isException())
            return prim;
        JSValue out = toStringValue(vm, prim);
        release(prim);
        return out;
    }
    return makeString(vm, std::string_view("undefined"));
}

bool arrayIterationIntact(VM& vm, JSValue v)
{
    if (!isObject(v))
        return false;
    JSObject* a = asObject(v);
    if (a->cls() != ObjClass::Array)
        return false;
    if (!vm.arrayRootShape)
        vm.arrayRootShape = vm.rootShapeFor(vm.protos.array, 0)->id;
    if (a->h.shape != vm.arrayRootShape && (a->proto(vm) != vm.protos.array || a->findOwn(vm, vm.atoms.symIterator)))
        return false;
    return arrayIterationProtosIntact(vm);
}

bool argsListIs(VM& vm, JSValue v, std::uint32_t want)
{
    if (!vm.arrayRootShape)
        vm.arrayRootShape = vm.rootShapeFor(vm.protos.array, 0)->id;
    if (!isObject(v))
        return false;
    JSObject* o = asObject(v);
    if (o->cls() == ObjClass::Arguments && !(want & 0x8000u)) {
        // An arguments object for `apply`, which reads its length and elements as an array's.
        if (!vm.argumentsRootShape)
            vm.argumentsRootShape = vm.rootShapeFor(vm.protos.arguments, 0)->id;
        return (o->h.shape == vm.argumentsRootShape || o->h.shape == vm.argumentsCalleeShape) && static_cast<JSArray*>(o)->length == want;
    }
    if (o->cls() != ObjClass::Array || o->h.shape != vm.arrayRootShape ||
        static_cast<JSArray*>(o)->length != (want & 0x7FFFu))
        return false;
    return !(want & 0x8000u) || arrayIterationProtosIntact(vm);
}

bool hasReturn(VM& vm, JSObject* family)
{
    return family->proto(vm) != vm.protos.iterator || family->findOwn(vm, vm.atoms.return_) || vm.protos.iterator->findOwn(vm, vm.atoms.return_) ||
           vm.protos.object->findOwn(vm, vm.atoms.return_);
}

/// The two objects behind the prototypes of the iterators, where `hasReturn` looks too, move the epoch when they change. (An
/// `Object.prototype` that a program changes again and again is not watched any more; iteration stays fast all the same, and a
/// `return` put there after that is not seen.)
static bool watchReturn(VM& vm)
{
    vm.watchMethod(vm.protos.object, vm.protos.object);
    return vm.watchMethod(vm.protos.iterator, vm.protos.iterator);
}

bool arrayIterationProtosIntact(VM& vm)
{
    if (vm.arrayIterationEpoch == vm.globalEpoch && !vm.compileRests)  // (a compile notes what it rests on, below)
        return true;
    JSValue* it = vm.protos.array->findOwn(vm, vm.atoms.symIterator);
    if (!it || *it != vm.origArrayValues)
        return false;
    JSObject* family = vm.protos.iteratorFamilies[bi::kArrayIterator];
    JSValue* next = family->findOwn(vm, vm.atoms.next);
    if (!next || *next != vm.origIteratorNext || hasReturn(vm, family))  // (a `return` is called at an early end)
        return false;
    // Both as made: so they stay while nothing changes either object (a change moves the epoch).
    if (vm.watchMethod(vm.protos.array, vm.protos.array) && vm.watchMethod(family, family) && watchReturn(vm))
        vm.arrayIterationEpoch = vm.globalEpoch;
    return true;
}

bool typedIterationProtosIntact(VM& vm, ElemKind kind)
{
    if (vm.typedIterationEpoch != vm.globalEpoch)
        vm.typedIterationKinds = vm.typedClassShape = 0;
    const std::uint32_t bit = 1u << std::uint32_t(kind);
    if ((vm.typedIterationKinds & bit) && !vm.compileRests)  // (as `arrayIterationProtosIntact`)
        return true;
    JSObject* const proto = vm.protos.typedArrays[std::size_t(kind)];
    JSObject* const base = vm.protos.typedArray;
    JSObject* const family = vm.protos.iteratorFamilies[bi::kArrayIterator];
    if (proto->proto(vm) != base || proto->findOwn(vm, vm.atoms.symIterator))
        return false;
    const JSValue* const it = base->findOwn(vm, vm.atoms.symIterator);
    const JSValue* const next = family->findOwn(vm, vm.atoms.next);
    if (!it || *it != vm.origTypedValues || !next || *next != vm.origIteratorNext || hasReturn(vm, family))
        return false;
    if (vm.watchMethod(proto, base) && vm.watchMethod(family, family) && watchReturn(vm)) {
        vm.typedIterationEpoch = vm.globalEpoch;
        vm.typedIterationKinds |= bit;
    }
    return true;
}

bool typedIterationIntact(VM& vm, JSValue v)
{
    if (!isObject(v) || asObject(v)->cls() != ObjClass::TypedArray)
        return false;
    auto* const t = static_cast<JSTypedArray*>(asObject(v));
    if (bi::typedArrayOutOfBounds(t))
        return false;
    JSObject* const proto = vm.protos.typedArrays[std::size_t(t->kind)];
    if (t->h.shape == vm.rootShapeFor(proto, 0)->id)
        return typedIterationProtosIntact(vm, t->kind);
    // One of a class that extends the kind, as a host's `Buffer`, or with properties of its own: none has an iterator.
    if (t->h.shape == vm.typedClassShape && vm.typedIterationEpoch == vm.globalEpoch && !vm.compileRests)
        return true;
    for (JSObject* o = t; o != proto; o = o->proto(vm))
        if (!o || proxyOf(o) || o->findOwn(vm, vm.atoms.symIterator))
            return false;
    if (!typedIterationProtosIntact(vm, t->kind))
        return false;
    JSObject* const own = t->proto(vm);
    if (vm.typedIterationEpoch == vm.globalEpoch && t->h.shape == vm.rootShapeFor(own, 0)->id && vm.watchMethod(own, vm.protos.typedArray))
        vm.typedClassShape = t->h.shape;
    return true;
}

bool stringIterationIntact(VM& vm, JSValue v)
{
    if (!isString(v))
        return false;
    if (vm.stringIterationEpoch == vm.globalEpoch && !vm.compileRests)  // (as `arrayIterationProtosIntact`)
        return true;
    const JSValue* it = vm.protos.string->findOwn(vm, vm.atoms.symIterator);
    JSObject* const family = vm.protos.iteratorFamilies[bi::kStringIterator];
    const JSValue* next = family->findOwn(vm, vm.atoms.next);
    if (!it || *it != vm.origStringIterator || !next || *next != vm.origNativeNext[bi::kStringIterator] || hasReturn(vm, family))
        return false;
    if (vm.watchMethod(vm.protos.string, vm.protos.string) && vm.watchMethod(family, family) && watchReturn(vm))
        vm.stringIterationEpoch = vm.globalEpoch;
    return true;
}

void wrapPrimitive(VM& vm, JSObject* o, ObjClass cls, JSValue v)
{
    auto* box = new PrimitiveBox();
    retain(v);
    box->value = v;
    Rare& rare = o->rareOf(vm);
    delete rare.ext;
    rare.ext = box;
    o->h.cls = std::uint8_t(cls);
}

bool isConstructor(JSValue v) noexcept
{
    if (!isFunction(v))
        return false;
    const auto* f = static_cast<const JSFunction*>(asObject(v));
    return (f->flags & JSFunction::kNative) ? (f->flags & JSFunction::kConstructor) != 0 : f->code->constructor;
}

JSValue toObject(VM& vm, JSValue v)
{
    if (isObject(v)) {
        retain(v);
        return v;
    }
    if (v.isNullish())
        return vm.throwError(ErrorCode::TypeError, "Cannot convert undefined or null to object");
    JSObject* proto;
    ObjClass cls;
    if (v.isNumber()) {
        proto = vm.protos.number;
        cls = ObjClass::Number;
    } else if (v.isBool()) {
        proto = vm.protos.boolean;
        cls = ObjClass::Boolean;
    } else if (isString(v)) {
        proto = vm.protos.string;
        cls = ObjClass::String;
    } else if (isSymbol(v)) {
        proto = vm.protos.symbol;
        cls = ObjClass::Symbol;
    } else {
        proto = vm.protos.bigint;
        cls = ObjClass::BigInt;
    }
    JSObject* o = vm.newObject(proto);
    Handle keep = Handle::adopt(toJSValue(o));
    wrapPrimitive(vm, o, cls, v);
    return keep.take();
}

std::int32_t toInt32(double d) noexcept
{
    if (d >= -2147483648.0 && d <= 2147483647.0)
        return std::int32_t(d);
    if (!(d == d) || std::isinf(d))
        return 0;
    const double m = std::fmod(std::trunc(d), 4294967296.0);
    return std::int32_t(std::uint32_t(std::int64_t(m < 0 ? m + 4294967296.0 : m)));
}

JSValue VM::typeofName(unsigned which)
{
    static const char* const names[8] = {"undefined", "object", "boolean", "number", "string", "symbol", "bigint", "function"};
    if (tearingDown)
        return makeString(*this, std::string_view(names[which]));
    JSValue& cached = typeofNames[which];
    if (cached.bits == 0)
        cached = makeString(*this, std::string_view(names[which]));
    retain(cached);
    return cached;
}

JSValue typeOf(VM& vm, JSValue v)
{
    unsigned which;
    if (v.isNumber())
        which = 3;
    else if (v.isUndefined() || v.isHole() || v.isUninit())
        which = 0;
    else if (v.isNull())
        which = 1;
    else if (v.isBool())
        which = 2;
    else if (isString(v))
        which = 4;
    else if (isSymbol(v))
        which = 5;
    else if (isBigInt(v))
        which = 6;
    else if (isFunction(v))
        which = isHtmlDDA(v) ? 0 : 7;
    else
        which = 1;
    return vm.typeofName(which);
}

// --------------------------------------------------------------- equality ---

bool strictEquals(JSValue a, JSValue b) noexcept
{
    if (a.isNumber() && b.isNumber())
        return a.isInt32() && b.isInt32() ? a.bits == b.bits : a.asNumber() == b.asNumber();
    if (a == b)
        return true;
    if (isString(a) && isString(b))
        return stringsEqual(a, b);
    if (isBigInt(a) && isBigInt(b))
        return ecmascript::bigint::equal(bigCell(a), bigCell(b));
    return false;
}

bool sameValueZero(JSValue a, JSValue b) noexcept
{
    if (a.isNumber() && b.isNumber()) {
        const double x = a.asNumber(), y = b.asNumber();
        return x == y || (x != x && y != y);
    }
    return strictEquals(a, b);
}

bool looseEquals(VM& vm, JSValue a, JSValue b, bool* ok)
{
    *ok = true;
    if (a.isNumber() && b.isNumber())
        return a.asNumber() == b.asNumber();
    if (a.isNullish() && b.isNullish())
        return true;
    if (a.isNullish() || b.isNullish())
        return isHtmlDDA(a.isNullish() ? b : a);
    const bool aObj = isObject(a), bObj = isObject(b);
    if (aObj && bObj)
        return a == b;
    if (isString(a) && isString(b))
        return stringsEqual(a, b);
    if (a.isBool() && b.isBool())
        return a == b;
    if (aObj != bObj) {
        // An object against a primitive: the object becomes a primitive.
        JSValue obj = aObj ? a : b;
        JSValue prim = toPrimitiveHint(vm, obj, 0);
        if (prim.isException()) {
            *ok = false;
            return false;
        }
        const bool r = aObj ? looseEquals(vm, prim, b, ok) : looseEquals(vm, a, prim, ok);
        release(prim);
        return r;
    }
    if (isSymbol(a) || isSymbol(b))
        return a == b;
    if (isBigInt(a) || isBigInt(b)) {
        const JSValue big = isBigInt(a) ? a : b, other = isBigInt(a) ? b : a;
        bool fine;
        const int c = bigintCompareWith(vm, big, other, &fine);
        if (!fine)
            *ok = false;
        return fine && c == 0;
    }
    double x, y;
    if (!toNumber(vm, a, &x) || !toNumber(vm, b, &y)) {
        *ok = false;
        return false;
    }
    return x == y;
}

// ------------------------------------------------------------- arithmetic ---

JSValue add(VM& vm, JSValue a, JSValue b)
{
    if (a.isInt32() && b.isInt32()) {
        std::int32_t r;
        if (!__builtin_add_overflow(a.asInt32(), b.asInt32(), &r))
            return JSValue::int32(r);
        return JSValue::boxDouble(double(a.asInt32()) + double(b.asInt32()));
    }
    if (a.isNumber() && b.isNumber())
        return JSValue::boxNumber(a.asNumber() + b.asNumber());
    if (isString(a) && isString(b))
        return concatStrings(vm, a, b);
    if (isBigInt(a) && isBigInt(b))
        return bigintBinary(vm, Op::Add, a, b);
    // A short string and an integer (`'key' + i`): the digits go from the stack into the result, with no string
    // made for the number alone.
    if ((isString(a) && b.isInt32()) || (a.isInt32() && isString(b))) {
        const bool numberLast = b.isInt32();
        nameSmall(vm, numberLast ? b : a);
        StringCell* text = asString(numberLast ? a : b);
        if (!text->length)
            return toStringValue(vm, numberLast ? b : a);
        if (text->length <= ContextImpl::kInternedLength - 11) {
            char16_t buffer[11];
            char16_t* end = buffer + 11;
            char16_t* p = end;
            const std::int32_t i = (numberLast ? b : a).asInt32();
            std::uint32_t n = i < 0 ? 0u - std::uint32_t(i) : std::uint32_t(i);
            do {
                *--p = char16_t(u'0' + n % 10);
                n /= 10;
            } while (n);
            if (i < 0)
                *--p = u'-';
            const StringView digits(p, std::size_t(end - p));
            return fromValue(vm, numberLast ? vm.ctx.fresh(text->text(), digits) : vm.ctx.fresh(digits, text->text()));
        }
    }
    JSValue pa = toPrimitiveHint(vm, a, 0);
    if (pa.isException())
        return pa;
    JSValue pb = toPrimitiveHint(vm, b, 0);
    if (pb.isException()) {
        release(pa);
        return pb;
    }
    JSValue result;
    if (isString(pa) || isString(pb)) {
        JSValue sa = toStringValue(vm, pa);
        JSValue sb = sa.isException() ? sa : toStringValue(vm, pb);
        if (sa.isException() || sb.isException()) {
            if (!sa.isException())
                release(sa);
            result = JSValue::exception();
        } else {
            result = concatStrings(vm, sa, sb);
            release(sa);
            release(sb);
        }
    } else if (isBigInt(pa) || isBigInt(pb)) {
        if (isBigInt(pa) && isBigInt(pb))
            result = bigintBinary(vm, Op::Add, pa, pb);
        else
            result = vm.throwError(ErrorCode::TypeError, "Cannot mix BigInt and other types, use explicit conversions");
    } else {
        double x, y;
        if (toNumber(vm, pa, &x) && toNumber(vm, pb, &y))
            result = JSValue::boxNumber(x + y);
        else
            result = JSValue::exception();
    }
    release(pa);
    release(pb);
    return result;
}

namespace {

/// `s += tail` where nothing says that one register alone holds `s`: the characters go into a buffer
/// that only slices show, past the slice that ends where the buffer's written part does (`StringCell::kAppendable`).
/// The register gets a new slice; `s` stays what it was.
bool appendShared(VM& vm, JSValue& slot, StringCell* s, StringView tail, std::size_t length)
{
    if (length > ContextImpl::kMaxStringLength)
        return false;
    StringCell* base = s->whole();
    StringCell* slice;
    if (base != s && (base->bits & StringCell::kAppendable) && !s->latin1() && s->text().data() == base->mutableChars() &&
        s->length == base->length && base->capacity() >= length) {
        std::memmove(base->mutableChars() + base->length, tail.data(), tail.size() * sizeof(Char));
        base->length = std::uint32_t(length);
        slice = vm.ctx.newCellSized<StringCell>(StringCell::kRopeBytes, base, base->mutableChars(), std::uint32_t(length));
    } else if (length >= kSharedLength) {
        vm.ctx.reserve(appendRoom(length) * sizeof(Char));
        base = vm.ctx.newStringRoom(s->text(), tail, appendRoom(length));
        base->bits |= StringCell::kAppendable;
        slice = vm.ctx.newCellSized<StringCell>(StringCell::kRopeBytes, base, base->mutableChars(), std::uint32_t(length));
    } else {
        return false;
    }
    slot = JSValue::cell(slice);
    return true;
}

}  // namespace

bool endsBuffer(StringCell* s) noexcept
{
    StringCell* const base = s->whole();
    return base != s && (base->bits & StringCell::kAppendable) && !s->latin1() && s->text().data() == base->mutableChars() &&
           s->length == base->length;
}

JSValue appendShort(VM& vm, StringCell* s, StringView tail)
{
    const std::size_t length = std::size_t(s->length) + tail.size();
    if (length > ContextImpl::kMaxStringLength)
        return JSValue::hole();
    StringCell* base = s->whole();
    const bool atEnd = endsBuffer(s);
    if (atEnd && base->capacity() >= length) {
        std::memmove(base->mutableChars() + base->length, tail.data(), tail.size() * sizeof(Char));
        base->length = std::uint32_t(length);
        return JSValue::cell(vm.ctx.newCellSized<StringCell>(StringCell::kRopeBytes, base, base->mutableChars(), std::uint32_t(length)));
    }
    // A rope (not a huge one: joining one of those for a character is what ropes are there to avoid), or a buffer that is
    // full: a new buffer with room.
    if (length < kSharedLength || !(atEnd || (s->isRope() && s->length <= kJoinedToAppend)))
        return JSValue::hole();
    vm.ctx.reserve(appendRoom(length) * sizeof(Char));
    base = vm.ctx.newStringRoom(s->text(), tail, appendRoom(length));
    base->bits |= StringCell::kAppendable;
    StringCell* slice = vm.ctx.newCellSized<StringCell>(StringCell::kRopeBytes, base, base->mutableChars(), std::uint32_t(length));
    return JSValue::cell(slice);
}

/// A rope of `s` and `tail`, which the register `slot` alone holds.
static void linkToEnd(VM& vm, JSValue& slot, StringCell* s, StringCell* tail)
{
    StringCell* const rope = vm.ctx.newCellSized<StringCell>(StringCell::kRopeBytes, s, tail);
    rope->bits |= StringCell::kSole;
    slot = JSValue::cell(rope);
}

/// An empty string of `room` units that will grow in the register that holds it.
static StringCell* ownString(VM& vm, StringView text, std::size_t room)
{
    vm.ctx.reserve(room * sizeof(Char));
    StringCell* const made = vm.ctx.newStringRoom(text, StringView(), room);
    made->bits |= StringCell::kSole;
    return made;
}

/// The string at whose end `count` more units have a place when they go to the string in `slot`, whose register alone holds it: that
/// string, or the last piece of a rope, perhaps a new one. Null where the string is to be copied, or (`*link`) gets one more piece.
static StringCell* endFor(VM& vm, JSValue& slot, std::size_t count, bool* link)
{
    StringCell* const s = asString(slot);
    const bool sole = (s->bits & StringCell::kSole) && s->rc == 0 && !s->interned;
    if (!s->isRope()) {
        // (Nor is the start of a buffer in which another string has gone on copied: it would be at each append to it.)
        StringCell* const base = s->whole();
        const bool passed = base != s && (base->bits & StringCell::kAppendable) && !s->latin1() &&
                            s->text().data() == base->mutableChars() && s->length < base->length;
        *link = !sole && s->length >= kLinkedLength && (passed || !(s->bits & StringCell::kOutOfLine));
        return sole && s->capacity() >= std::size_t(s->length) + count ? s : nullptr;
    }
    *link = true;
    if (!sole)
        return nullptr;
    StringCell*& last = s->part(s->parts() - 1);
    const std::size_t length = std::size_t(last->length) + count;
    if ((last->bits & StringCell::kSole) && last->capacity() >= length)
        return last;
    if (last->bits & StringCell::kOutOfLine)
        return nullptr;
    if (last->length < kLinkedLength && length <= kOwnUnits) {
        StringCell* const next = ownString(vm, last->text(), ownRoom(length));
        vm.writeBarrier(s);
        return last = next;
    }
    if (last->bits & StringCell::kSole && count <= kOwnUnits) {
        // One that grew to its full size: the next.
        StringCell* const next = ownString(vm, StringView(), std::max(std::min((s->length + count) / 4, kOwnUnits), count));
        linkToEnd(vm, slot, s, next);
        return next;
    }
    return nullptr;
}

static Char* growBy(StringCell* s, StringCell* end, std::size_t count) noexcept
{
    Char* const at = end->mutableChars() + end->length;
    end->length += std::uint32_t(count);
    end->hash_ = 0;
    if (s != end) {
        s->length += std::uint32_t(count);
        s->hash_ = 0;
    }
    return at;
}

Char* roomAtEnd(VM& vm, JSValue& slot, std::size_t count)
{
    if (std::size_t(asString(slot)->length) + count > ContextImpl::kMaxStringLength)
        return nullptr;
    bool link;
    StringCell* end = endFor(vm, slot, count, &link);
    if (!end) {
        if (!link)
            return nullptr;
        end = ownString(vm, StringView(), count);
        linkToEnd(vm, slot, asString(slot), end);
    }
    return growBy(asString(slot), end, count);
}

bool appendInPlace(VM& vm, JSValue& slot, JSValue y, bool owned)
{
    if (slot == y)
        return false;
    StringCell* s = asString(slot);
    if (owned && isString(y) && std::size_t(s->length) + asString(y)->length <= ContextImpl::kMaxStringLength) {
        StringCell* const tail = asString(y);
        if (tail->length < kLinkedLength && !tail->isRope()) {
            const StringView text = tail->text();
            bool link;
            if (StringCell* const end = endFor(vm, slot, text.size(), &link)) {
                std::memcpy(growBy(asString(slot), end, text.size()), text.data(), text.size() * sizeof(Char));
                return true;
            }
            if (link) {
                linkToEnd(vm, slot, s, tail);
                return true;
            }
        } else if (tail->length >= kLinkedLength && !(s->bits & (StringCell::kSlice | StringCell::kFlattened)) &&
                   (s->isRope() || tail->isRope() || s->capacity() < std::size_t(s->length) + tail->length)) {
            linkToEnd(vm, slot, s, tail);
            return true;
        }
    }
    if (s->isRope() && s->length > kJoinedToAppend)
        return false;
    Char digits[kMaxNumberText];
    StringView tail;
    if (isString(y)) {
        if (asString(y)->isRope() && asString(y)->length > kJoinedToAppend)
            return false;
        tail = asString(y)->text();
    } else if (y.isNumber()) {
        // The register's own cell with room for any number after its text (as the in-room copies below ask): the
        // digits go straight there, with no copy. (An out-of-line string's capacity is its length.)
        if (owned && !s->interned && (s->bits & StringCell::kSole) && s->rc == 0 && s->capacity() >= std::size_t(s->length) + kMaxNumberText) {
            s->length += std::uint32_t(formatNumberInto(y, s->mutableChars() + s->length));
            s->hash_ = 0;
            return true;
        }
        // Not made into text when nothing can be appended (`appendShared` takes a slice of a buffer that grows, or
        // a sum of `kSharedLength`): the caller makes the sum, and makes the text once.
        if (!owned) {
            const StringCell* base = s->whole();
            if (!(base != s && (base->bits & StringCell::kAppendable)) && std::size_t(s->length) + kMaxNumberText < kSharedLength)
                return false;
        }
        tail = StringView(digits, formatNumberInto(y, digits));
    } else {
        return false;
    }
    return owned ? appendText(vm, slot, tail) : appendShared(vm, slot, s, tail, std::size_t(s->length) + tail.size());
}

bool appendText(VM& vm, JSValue& slot, StringView tail)
{
    StringCell* const s = asString(slot);
    const std::size_t length = std::size_t(s->length) + tail.size();
    if (length > ContextImpl::kMaxStringLength)
        return false;
    const bool sole = (s->bits & StringCell::kSole) && s->rc == 0 && !s->interned;
    if (sole && s->capacity() >= length) {
        std::memmove(s->mutableChars() + s->length, tail.data(), tail.size() * sizeof(Char));
        s->length = std::uint32_t(length);
        s->hash_ = 0;
        return true;
    }
    // A copy that is this register's own, where it stays so or is short; what is looked at between one piece and the
    // next grows in a shared buffer.
    if (!sole && length >= kSharedLength)
        return appendShared(vm, slot, s, tail, length);
    if (length < 32)
        return false;
    vm.ctx.reserve(ownRoom(length) * sizeof(Char));
    StringCell* grown = vm.ctx.newStringRoom(s->text(), tail, ownRoom(length));
    grown->bits |= StringCell::kSole;
    slot = JSValue::cell(grown);
    return true;
}

double power(double x, double y) noexcept
{
    if (y == 2)
        return x * x;
    if (y != y)
        return std::nan("");
    if (y == 0)
        return 1;
    if ((x == 1 || x == -1) && std::isinf(y))
        return std::nan("");
    if (x == 1)
        return 1;
    if (y == 0.5 && !std::isinf(x))
        return std::sqrt(x + 0.0);  // (-0 gives 0)
    // A base with a fraction to a small whole exponent: products, as JavaScriptCore has them. (Powers of whole numbers stay
    // as exact as the C library makes them.)
    if (y > 0 && y <= 1000 && y == double(int(y)) && std::fabs(x) < 4503599627370496.0 && x != std::trunc(x)) {
        double r = 1;
        for (unsigned n = unsigned(y); n; n >>= 1, x *= x)
            if (n & 1)
                r *= x;
        return r;
    }
    if (x == 2 && std::fabs(y) < 1023 && y == double(int(y))) {
        const std::uint64_t bits = std::uint64_t(1023 + int(y)) << 52;
        double r;
        std::memcpy(&r, &bits, 8);
        return r;
    }
    return std::pow(x, y);
}

JSValue arithmetic(VM& vm, Op op, JSValue a, JSValue b)
{
    if (a.isInt32() && b.isInt32()) {
        const std::int32_t x = a.asInt32(), y = b.asInt32();
        std::int32_t r;
        switch (op) {
            case Op::Sub:
                if (!__builtin_sub_overflow(x, y, &r))
                    return JSValue::int32(r);
                break;
            case Op::Mul:
                if (!__builtin_mul_overflow(x, y, &r) && (r != 0 || (x >= 0 && y >= 0)))
                    return JSValue::int32(r);
                break;
            case Op::Mod:
                if (x >= 0 && y > 0)
                    return JSValue::int32(x % y);
                break;
            case Op::BitAnd: return JSValue::int32(x & y);
            case Op::BitOr: return JSValue::int32(x | y);
            case Op::BitXor: return JSValue::int32(x ^ y);
            case Op::Shl: return JSValue::int32(std::int32_t(std::uint32_t(x) << (y & 31)));
            case Op::Shr: return JSValue::int32(x >> (y & 31));
            case Op::UShr: return JSValue::boxNumber(double(std::uint32_t(x) >> (y & 31)));
            default: break;
        }
    }
    if (isBigInt(a) && isBigInt(b))
        return bigintBinary(vm, op, a, b);  // both primitive already: nothing to convert, nothing to let go of
    if ((a.isCell() || b.isCell()) && (isBigInt(a) || isBigInt(b) || isObject(a) || isObject(b))) {
        JSValue pa = toPrimitive(vm, a, false);
        if (pa.isException())
            return pa;
        // ToNumeric of the left operand comes before anything is done with the right one.
        if (isSymbol(pa)) {
            release(pa);
            return vm.throwError(ErrorCode::TypeError, "Cannot convert a Symbol value to a number");
        }
        JSValue pb = toPrimitive(vm, b, false);
        if (pb.isException()) {
            release(pa);
            return pb;
        }
        if (isBigInt(pa) || isBigInt(pb)) {
            JSValue r = isBigInt(pa) && isBigInt(pb)
                            ? bigintBinary(vm, op, pa, pb)
                            : vm.throwError(ErrorCode::TypeError, "Cannot mix BigInt and other types, use explicit conversions");
            release(pa);
            release(pb);
            return r;
        }
        JSValue r = arithmetic(vm, op, pa, pb);
        release(pa);
        release(pb);
        return r;
    }
    double x, y;
    if (!toNumber(vm, a, &x) || !toNumber(vm, b, &y))
        return JSValue::exception();
    switch (op) {
        case Op::Sub: return JSValue::boxNumber(x - y);
        case Op::Mul: return JSValue::boxNumber(x * y);
        case Op::Div: return JSValue::boxNumber(x / y);
        case Op::Mod: return JSValue::boxNumber(remainderOf(x, y));
        case Op::Exp: return JSValue::boxNumber(power(x, y));
        case Op::BitAnd: return JSValue::int32(toInt32(x) & toInt32(y));
        case Op::BitOr: return JSValue::int32(toInt32(x) | toInt32(y));
        case Op::BitXor: return JSValue::int32(toInt32(x) ^ toInt32(y));
        case Op::Shl: return JSValue::int32(std::int32_t(std::uint32_t(toInt32(x)) << (toUint32(y) & 31)));
        case Op::Shr: return JSValue::int32(toInt32(x) >> (toUint32(y) & 31));
        case Op::UShr: return JSValue::boxNumber(double(toUint32(x) >> (toUint32(y) & 31)));
        default: return JSValue::exception();
    }
}

int objectOrder(VM& vm, Op op, JSValue a, JSValue b)
{
    const auto plain = [&](JSValue v) { return isObject(v) && plainText(textPlanOf(vm, asObject(v)), 1); };
    const bool textA = plain(a), textB = plain(b);
    if (textA && textB)
        return op == Op::Le || op == Op::Ge;
    // (That text is no number.)
    return (textA && !b.isCell()) || (textB && !a.isCell()) ? 0 : -1;
}

int relational(VM& vm, Op op, JSValue a, JSValue b)
{
    if (a.isInt32() && b.isInt32()) {
        const std::int32_t x = a.asInt32(), y = b.asInt32();
        switch (op) {
            case Op::Lt: return x < y;
            case Op::Le: return x <= y;
            case Op::Gt: return x > y;
            default: return x >= y;
        }
    }
    if (isBigInt(a) && (b.isInt32() || isBigInt(b))) {
        const int c = b.isInt32() ? bigintOrderInt(a, b.asInt32()) : bigintOrder(a, b);
        return op == Op::Lt ? c < 0 : op == Op::Le ? c <= 0 : op == Op::Gt ? c > 0 : c >= 0;
    }
    if (isObject(a) || isObject(b))
        if (const int known = objectOrder(vm, op, a, b); known >= 0)
            return known;
    JSValue pa = toPrimitive(vm, a, false);
    if (pa.isException())
        return -1;
    JSValue pb = toPrimitive(vm, b, false);
    if (pb.isException()) {
        release(pa);
        return -1;
    }
    int result;
    if (isString(pa) && isString(pb)) {
        const int c = compareStrings(pa, pb);
        result = op == Op::Lt ? c < 0 : op == Op::Le ? c <= 0 : op == Op::Gt ? c > 0 : c >= 0;
    } else if (isBigInt(pa) || isBigInt(pb)) {
        bool fine;
        int c;
        if (isBigInt(pa)) {
            c = bigintCompareWith(vm, pa, pb, &fine);
        } else {
            c = bigintCompareWith(vm, pb, pa, &fine);
            if (c != 2)
                c = -c;
        }
        if (!fine)
            result = -1;
        else if (c == 2)
            result = 0;
        else
            result = op == Op::Lt ? c < 0 : op == Op::Le ? c <= 0 : op == Op::Gt ? c > 0 : c >= 0;
    } else {
        double x, y;
        if (!toNumber(vm, pa, &x) || !toNumber(vm, pb, &y)) {
            result = -1;
        } else {
            result = op == Op::Lt ? x < y : op == Op::Le ? x <= y : op == Op::Gt ? x > y : x >= y;
        }
    }
    release(pa);
    release(pb);
    return result;
}

static bool chainHasProxy(VM& vm, JSObject* o)
{
    for (; o; o = o->proto(vm))
        if (proxyOf(o))
            return true;
    return false;
}

/// OrdinaryHasInstance(b, a).
int ordinaryHasInstance(VM& vm, JSValue b, JSValue a)
{
    if (!isFunction(b))
        return 0;
    // A bound function asks about what it is bound to.
    if (Rare* r = asObject(b)->rare(); r && isFunction(r->boundTarget))
        return instanceOf(vm, a, r->boundTarget);
    if (!isObject(a)) {
        // A value that is no object has no chain: false, which the cache keeps under shape 0 (valid as long as the
        // function's `prototype` and the `Symbol.hasInstance` it could inherit are as they were).
        if (vm.prototypeAt2(asObject(b)) && isObject(*asObject(b)->slotAt(2)) && !vm.proxyAsProto &&
            !chainHasProxy(vm, asObject(b)) && !(vm.hasInstanceSeen && vm.inheritsHasInstance(asObject(b)))) {
            JSObject* want = asObject(*asObject(b)->slotAt(2));
            VM::InstanceEntry& e = vm.instanceCache[(std::uint32_t(reinterpret_cast<std::uintptr_t>(want) >> 4)) & (VM::kInstanceEntries - 1)];
            ValidityCell* cell = vm.validityOf(vm.protos.object);
            ++cell->refs;
            if (e.validity)
                vm.releaseValidity(e.validity);
            e.shape = 0;
            e.fnShape = asObject(b)->h.shape;
            e.want = want;
            e.validity = cell;
            e.result = 0;
        }
        return 0;
    }
    if (vm.prototypeAt2(asObject(b)) && isObject(*asObject(b)->slotAt(2))) {
        // `prototype` is a data property in its usual slot: the walk reads shapes only (a proxy anywhere takes the long way).
        JSObject* want = asObject(*asObject(b)->slotAt(2));
        JSObject* const start = asObject(a);
        VM::InstanceEntry& e = vm.instanceCache[(start->h.shape ^ std::uint32_t(reinterpret_cast<std::uintptr_t>(want) >> 4)) & (VM::kInstanceEntries - 1)];
        if (e.want == want && e.shape == start->h.shape && e.fnShape == asObject(b)->h.shape && e.validity && e.validity->valid &&
            !vm.proxyAsProto)
            return e.result;
        JSObject* o = start;
        if (!proxyOf(o)) {
            int found = 0;
            for (;;) {
                o = o->proto(vm);
                if (!o)
                    break;
                if (o == want) {
                    found = 1;
                    break;
                }
                if (proxyOf(o))
                    goto longWay;
            }
            // Remember it for the next object of this shape, while the chain above is as it is. Not once a proxy is a
            // prototype: what `b` inherits could then change without its shape. Not for a function that inherits a
            // `Symbol.hasInstance` (`VM::hasInstanceGained` empties the cache when one comes to be).
            if (JSObject* p = start->proto(vm); p && !vm.proxyAsProto && !chainHasProxy(vm, asObject(b)) &&
                                                !(vm.hasInstanceSeen && vm.inheritsHasInstance(asObject(b)))) {
                ValidityCell* cell = vm.validityOf(p);
                ++cell->refs;
                if (e.validity)
                    vm.releaseValidity(e.validity);
                e.shape = start->h.shape;
                e.fnShape = asObject(b)->h.shape;
                e.want = want;
                e.validity = cell;
                e.result = found != 0;
            }
            return found;
        }
    longWay:;
    }
    JSValue proto = getProperty(vm, b, vm.atoms.prototype);
    if (proto.isException())
        return -1;
    if (!isObject(proto)) {
        release(proto);
        vm.throwError(ErrorCode::TypeError, "Function has non-object prototype in instanceof check");
        return -1;
    }
    int found = 0;
    Handle cur = Handle::retained(a);
    for (;;) {
        Handle next;
        if (bi::objGetPrototypeOf(vm, asObject(cur.get()), &next) < 0) {
            found = -1;
            break;
        }
        if (!isObject(next.get()))
            break;
        if (next.get() == proto) {
            found = 1;
            break;
        }
        cur = std::move(next);
    }
    release(proto);
    return found;
}

int instanceOf(VM& vm, JSValue a, JSValue b)
{
    if (!isObject(b)) {
        vm.throwError(ErrorCode::TypeError, "Right-hand side of 'instanceof' is not an object");
        return -1;
    }
    if (isFunction(b)) {
        // No object of its chain has a `Symbol.hasInstance` but `Function.prototype`, whose own does the same as none, so
        // the lookup finds no other unless a proxy's trap makes one up.
        bool proxied = false;
        for (JSObject* o = asObject(b); o && !proxied; o = o->proto(vm))
            proxied = proxyOf(o) != nullptr;
        if (!proxied && !(vm.hasInstanceSeen && vm.inheritsHasInstance(asObject(b))))
            return ordinaryHasInstance(vm, b, a);
    }
    JSValue handler = getProperty(vm, b, vm.atoms.symHasInstance);
    if (handler.isException())
        return -1;
    if (!handler.isNullish()) {
        if (!isFunction(handler)) {
            release(handler);
            vm.throwError(ErrorCode::TypeError, "Symbol.hasInstance is not a function");
            return -1;
        }
        JSValue r = vm.call(handler, b, &a, 1);
        release(handler);
        if (r.isException())
            return -1;
        const bool result = toBoolean(r);
        release(r);
        return result;
    }
    release(handler);
    if (!isFunction(b)) {
        vm.throwError(ErrorCode::TypeError, "Right-hand side of 'instanceof' is not callable");
        return -1;
    }
    return ordinaryHasInstance(vm, b, a);
}

int inOperator(VM& vm, JSValue a, JSValue b)
{
    if (!isObject(b)) {
        vm.throwError(ErrorCode::TypeError, "Cannot use 'in' operator to search for a key in a non-object");
        return -1;
    }
    if (isSymbol(a) && static_cast<ecmascript::SymbolCell*>(a.asCell())->isPrivate)
        return asObject(b)->findOwn(vm, a.asCell()) != nullptr;
    if (a.isNumber() && a.asNumber() >= 0 && a.asNumber() < 4294967296.0 && a.asNumber() == double(std::uint32_t(a.asNumber()))) {
        // An index that is no name anywhere: nothing is made of it to look it up (a walk over a sparse array).
        JSValue v;
        bool found;
        if (readAbsentIndex(vm, asObject(b), std::uint32_t(a.asNumber()), &v, &found)) {
            if (v.isException())
                return -1;
            release(v);
            return found;
        }
    }
    JSValue prim = toPrimitive(vm, a, true);
    if (prim.isException())
        return -1;
    Key key = toPropertyKey(vm, prim);
    release(prim);
    if (!key)
        return -1;
    const bool has = hasProperty(vm, b, key);
    release(JSValue::cell(key));
    if (!has && !vm.exception.isUndefined())
        return -1;
    return has;
}

int withHas(VM& vm, JSValue object, Key name)
{
    if (!hasProperty(vm, object, name))
        return vm.exception.isUndefined() ? 0 : -1;
    JSValue unscopables = getProperty(vm, object, vm.atoms.symUnscopables);
    if (unscopables.isException())
        return -1;
    if (!isObject(unscopables)) {
        release(unscopables);
        return 1;
    }
    JSValue blocked = getProperty(vm, unscopables, name);
    release(unscopables);
    if (blocked.isException())
        return -1;
    const bool hidden = toBoolean(blocked);
    release(blocked);
    return !hidden;
}

std::string describe(VM& vm, JSValue v)
{
    if (v.isUndefined())
        return "undefined";
    if (v.isNull())
        return "null";
    if (isObject(v))
        return isFunction(v) ? "function" : "[object Object]";
    JSValue s = toStringValue(vm, v);
    if (s.isException()) {
        vm.clearException();
        return "?";
    }
    std::string out = toUtf8(asString(s)->text());
    release(s);
    return out;
}

}  // namespace vm
}  // namespace internal
}  // namespace script
