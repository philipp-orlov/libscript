// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

#include "script/internal/vm/operators.hpp"
#include "script/internal/vm/convert.hpp"

#include "script/internal/heap.hpp"

#include <algorithm>
#include <cstring>

namespace script {
namespace internal {
namespace vm {

Type typeOfCell(const detail::GCObject* cell) noexcept
{
    if (isVmCell(cell))
        return Type::Object;
    switch (cell->kind) {
        case detail::CellKind::String: return Type::String;
        case detail::CellKind::Symbol: return Type::Symbol;
        case detail::CellKind::BigInt: return Type::BigInt;
        case detail::CellKind::Array: return Type::Array;
        case detail::CellKind::Delegate: return Type::Delegate;
        default: return Type::Object;
    }
}

JSValue fromValueSlow(const Value& v)
{
    switch (v.type()) {
        case Type::Undefined: return JSValue::undefined();
        case Type::Null: return JSValue::null();
        case Type::Bool: return JSValue::boolean(detail::Access::boolean(v));
        case Type::Char:
        case Type::Int: return JSValue::int32(detail::Access::i4(v));
        case Type::Long: return JSValue::boxNumber(double(detail::Access::i8(v)));
        case Type::Float: return JSValue::boxNumber(double(detail::Access::r4(v)));
        case Type::Double: return JSValue::boxNumber(detail::Access::r8(v));
        default: {
            detail::GCObject* cell = detail::Access::ptr(v);
            if (!cell)
                return JSValue::null();
            const JSValue out = JSValue::cell(cell);
            retain(out);
            return out;
        }
    }
}

// ------------------------------------------------------------------- strings ---

Key toPropertyKey(VM& vm, JSValue v)
{
    if (v.isInt32()) {
        const std::int32_t i = v.asInt32();
        if (i >= 0 && i < std::int32_t(VM::kIndexKeys)) {
            Key* chunk = vm.smallIndexKeys;
            if (i >= std::int32_t(VM::kSmallIndexKeys)) {
                Key*& more = vm.indexKeyChunks[std::size_t(i) / VM::kSmallIndexKeys];
                if (!more) {
                    more = static_cast<Key*>(vm.allocPayload(VM::kSmallIndexKeys * sizeof(Key)));
                    std::fill(more, more + VM::kSmallIndexKeys, nullptr);
                }
                chunk = more;
            }
            Key& slot = chunk[std::size_t(i) % VM::kSmallIndexKeys];
            if (!slot) {
                slot = vm.ctx.intern(numberToString(double(i)));
                detail::incRef(slot);  // the table's own count: a sweep of unused names must leave it be
            }
            detail::incRef(slot);
            return slot;
        }
    }
    Key s = nullptr;
    if (isString(v)) {
        StringCell* text = asString(v);
        s = text->interned ? text : vm.ctx.atomize(text);
    } else if (isSymbol(v)) {
        s = v.asCell();
    } else if (v.isNumber()) {
        s = vm.ctx.intern(numberToString(v.asNumber()));
    } else if (v.isBool()) {
        s = v.asBool() ? vm.atoms.true_ : vm.atoms.false_;
    } else if (v.isNull()) {
        s = vm.atoms.null_;
    } else if (v.isUndefined()) {
        s = vm.atoms.undefined_;
    } else {
        vm.throwError(ErrorCode::TypeError, "Cannot convert an object to a property key without converting it first");
        return nullptr;
    }
    detail::incRef(s);
    return s;
}

JSValue concatStrings(VM& vm, JSValue a, JSValue b)
{
    StringCell* x = asString(a);
    StringCell* y = asString(b);
    // An empty side (`'' + n`, the common way to write a number as text): the other side is the result.
    if (!x->length || !y->length) {
        const JSValue same = x->length ? a : b;
        retain(same);
        return same;
    }
    const std::size_t total = std::size_t(x->length) + y->length;
    // A join is a rope, which costs nothing to make: without a limit `s = s + s` in a loop is a string of 4 G units
    // before anything asks for its text, and then for 8 GB at once.
    if (total > ContextImpl::kMaxStringLength)
        return vm.throwError(ErrorCode::RangeError, "Invalid string length");
    if (total <= ContextImpl::kInternedLength) {
        if (x->interned && y->interned && !vm.tearingDown) {
            // Two atoms: most often a name made the same way again and again. The join is kept as an atom too.
            VM::JoinSeen& seen =
                vm.joinsSeen[((reinterpret_cast<std::uintptr_t>(x) >> 4) * 31 + (reinterpret_cast<std::uintptr_t>(y) >> 4)) %
                             VM::kJoinsSeen];
            if (seen.head == x && seen.tail == y && seen.joined) {
                const JSValue joined = JSValue::cell(seen.joined);
                retain(joined);
                return joined;
            }
            if (seen.head != x || seen.tail != y) {
                // Met once: noted, and made as any other join (which may yet be appended to in place).
                if (seen.joined) {
                    detail::decRef(seen.head);
                    detail::decRef(seen.tail);
                    detail::decRef(seen.joined);
                }
                seen = VM::JoinSeen{x, y, nullptr};
                return fromValue(vm, vm.ctx.fresh(x->text(), y->text()));
            }
            const JSValue joined = fromValue(vm, vm.ctx.concat(x->text(), y->text()));  // interned, being short
            seen.joined = asString(joined);
            detail::incRef(x);
            detail::incRef(y);
            detail::incRef(seen.joined);
            return joined;
        }
        return fromValue(vm, vm.ctx.fresh(x->text(), y->text()));  // not interned: what is made is rarely asked for again
    }
    if (y->length <= 64 && !y->isRope()) {
        const JSValue appended = appendShort(vm, x, y->text());
        if (!appended.isHole())
            return appended;
    }
    return fromValue(vm, vm.ctx.concat(x, y));
}

namespace {

inline std::size_t digitCount(std::uint64_t u) noexcept
{
    if (u < 100000000) {
        const auto v = std::uint32_t(u);
        return 1 + (v >= 10) + (v >= 100) + (v >= 1000) + (v >= 10000) + (v >= 100000) + (v >= 1000000) + (v >= 10000000);
    }
    std::size_t n = 1;
    for (; u >= 10000; u /= 10000)
        n += 4;
    return n + (u >= 10) + (u >= 100) + (u >= 1000);
}

/// The decimal digits of `u`, two at a time from a table, written in place from the end; the length.
std::size_t writeUnsigned(std::uint64_t u, Char* out) noexcept
{
    static constexpr char kPairs[] = "00010203040506070809101112131415161718192021222324252627282930313233343536373839"
                                     "40414243444546474849505152535455565758596061626364656667686970717273747576777879"
                                     "8081828384858687888990919293949596979899";
    if (u < 100000000) {
        // (Most numbers written: a counter, an index, an id.) In 32 bits, the count of digits without a loop.
        std::uint32_t v = std::uint32_t(u);
        const std::size_t n = 1 + (v >= 10) + (v >= 100) + (v >= 1000) + (v >= 10000) + (v >= 100000) + (v >= 1000000) +
                              (v >= 10000000);
        Char* p = out + n;
        while (v >= 100) {
            const std::uint32_t q = v / 100, r = (v - q * 100) * 2;
            v = q;
            p -= 2;
            p[0] = Char(kPairs[r]);
            p[1] = Char(kPairs[r + 1]);
        }
        if (v >= 10) {
            p[-2] = Char(kPairs[v * 2]);
            p[-1] = Char(kPairs[v * 2 + 1]);
        } else {
            p[-1] = Char('0' + v);
        }
        return n;
    }
    const std::size_t n = digitCount(u);
    Char* p = out + n;
    while (u >= 100) {
        const std::size_t r = std::size_t(u % 100) * 2;
        u /= 100;
        *--p = Char(kPairs[r + 1]);
        *--p = Char(kPairs[r]);
    }
    if (u >= 10) {
        *--p = Char(kPairs[u * 2 + 1]);
        *--p = Char(kPairs[u * 2]);
    } else {
        *--p = Char('0' + u);
    }
    return n;
}

/// The integer `v` holds (an int32, or a double with an integer of up to 2^53 in it), or false.
inline bool integerOf(JSValue v, std::int64_t& i) noexcept
{
    if (v.isInt32()) {
        i = v.asInt32();
        return true;
    }
    const double d = v.asNumber();
    if (!(d > -9007199254740992.0 && d < 9007199254740992.0) || double(std::int64_t(d)) != d)
        return false;
    i = std::int64_t(d);  // (-0 is "0" either way)
    return true;
}

}  // namespace

std::size_t formatNumberInto(JSValue v, Char* out) noexcept
{
    std::int64_t i;
    if (!integerOf(v, i))
        return formatNumber(v.asNumber(), out);
    if (i >= 0)
        return writeUnsigned(std::uint64_t(i), out);
    out[0] = u'-';
    return 1 + writeUnsigned(0 - std::uint64_t(i), out + 1);
}

std::size_t numberTextLength(JSValue v) noexcept
{
    std::int64_t i;
    if (integerOf(v, i))
        return i >= 0 ? digitCount(std::uint64_t(i)) : 1 + digitCount(0 - std::uint64_t(i));
    Char text[kMaxNumberText];
    return formatNumber(v.asNumber(), text);
}

namespace {

/// `n` units from `from` to `to`: short pieces (most of a template's) without a call.
inline void copyUnits(Char* to, const Char* from, std::size_t n) noexcept
{
    if (n <= 8) {
        for (std::size_t k = 0; k < n; ++k)
            to[k] = from[k];
        return;
    }
    std::memcpy(to, from, n * sizeof(Char));
}

}  // namespace

JSValue concatAll(VM& vm, const JSValue* v, std::uint32_t n)
{
    // Up to this many units in one new string; more, and the pieces are joined in pairs as `+` joins them.
    static constexpr std::size_t kFlat = 256;
    static constexpr std::uint32_t kPieces = 16;
    // (Plain arrays, left unset: filling 16 views on every call cost more than the join.)
    const Char* data[kPieces];
    std::uint32_t size[kPieces];
    // A number among the pieces (a template's `${i}`: `ToString` leaves numbers for this) is not made a string of its own
    // first: an integer is written straight into the new string (its length is a count of digits), any other number here
    // and then copied.
    Char numbers[kPieces][kMaxNumberText];
    std::int64_t integers[kPieces];
    std::uint32_t written = 0;  // (a bit for each piece of `integers`)
    std::size_t total = 0;
    bool flat = n >= 2 && n <= kPieces;
    bool anyNumber = false;
    for (std::uint32_t i = 0; i < n && flat; ++i) {
        if (v[i].isNumber()) {
            if (integerOf(v[i], integers[i])) {
                written |= 1u << i;
                const std::int64_t k = integers[i];
                size[i] = std::uint32_t(k >= 0 ? digitCount(std::uint64_t(k)) : 1 + digitCount(0 - std::uint64_t(k)));
            } else {
                data[i] = numbers[i];
                size[i] = std::uint32_t(formatNumber(v[i].asNumber(), numbers[i]));
            }
            anyNumber = true;
            flat = (total += size[i]) < kFlat;
        } else {
            flat = isString(v[i]) && (total += asString(v[i])->length) < kFlat;
        }
    }
    if (flat && total > 0) {
        // (One string piece with text in it, as in `\`${x}\``: that string.)
        if (!anyNumber) {
            std::uint32_t only = n;
            for (std::uint32_t i = 0; i < n; ++i)
                if (asString(v[i])->length)
                    only = only == n ? i : n + 1;
            if (only < n) {
                retain(v[only]);
                return v[only];
            }
        }
        for (std::uint32_t i = 0; i < n; ++i) {
            if (!v[i].isNumber()) {
                const StringView t = asString(v[i])->text();  // (a rope is made flat here: it may ask for memory, before the cell)
                data[i] = t.data();
                size[i] = std::uint32_t(t.size());
            }
        }
        StringCell* cell = vm.ctx.newStringRoom(StringView(), StringView(), total);
        Char* out = cell->mutableChars();
        for (std::uint32_t i = 0; i < n; ++i) {
            if (!(written >> i & 1)) {
                copyUnits(out, data[i], size[i]);
            } else if (integers[i] >= 0) {
                writeUnsigned(std::uint64_t(integers[i]), out);
            } else {
                out[0] = u'-';
                writeUnsigned(0 - std::uint64_t(integers[i]), out + 1);
            }
            out += size[i];
        }
        cell->length = std::uint32_t(total);
        return JSValue::cell(cell);
    }
    JSValue sum = n ? v[0] : makeString(vm, StringView());
    if (n)
        retain(sum);
    for (std::uint32_t i = 1; i < n; ++i) {
        const JSValue next = add(vm, sum, v[i]);
        release(sum);
        if (next.isException())
            return next;
        sum = next;
    }
    return sum;
}

int compareStrings(JSValue a, JSValue b) noexcept
{
    const StringView x = asString(a)->text();
    const StringView y = asString(b)->text();
    // One pass to the first unit that differs, four at a time while they agree.
    const std::size_t n = x.size() < y.size() ? x.size() : y.size();
    std::size_t i = 0;
    for (; i + 4 <= n; i += 4) {
        std::uint64_t p, q;
        std::memcpy(&p, x.data() + i, 8);
        std::memcpy(&q, y.data() + i, 8);
        if (p != q)
            break;
    }
    for (; i < n; ++i)
        if (x[i] != y[i])
            return x[i] < y[i] ? -1 : 1;
    return x.size() < y.size() ? -1 : x.size() > y.size() ? 1 : 0;
}

bool stringsEqual(JSValue a, JSValue b) noexcept
{
    if (a == b)
        return true;
    const StringCell* x = asString(a);
    const StringCell* y = asString(b);
    if (x->length != y->length)
        return false;
    if (x->interned && y->interned)
        return false;  // two atoms of one text are one cell
    if (x->hash_ && y->hash_ && x->hash_ != y->hash_)
        return false;
    return x->text() == y->text();
}

}  // namespace vm
}  // namespace internal
}  // namespace script
