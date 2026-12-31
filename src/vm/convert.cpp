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
    switch (cellKind(cell)) {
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
                slot = asCell(vm.ctx.intern(numberToString(double(i))));
                detail::incRef(slot);  // the table's own count: a sweep of unused names must leave it be
            }
            detail::incRef(slot);
            return slot;
        }
    }
    Key s = nullptr;
    if (isString(v)) {
        StringCell* text = asString(v);
        s = asCell(text->interned ? text : vm.ctx.atomize(text));
    } else if (isSymbol(v)) {
        s = v.asCell();
    } else if (v.isNumber()) {
        if (vm.numberNames.empty())
            vm.numberNames.resize(VM::kNumberNames);
        static_assert(VM::kNumberNames == 1024, "the top ten bits index the table");
        VM::NumberText& kept = vm.numberNameOf(v);
        if (!kept.text || kept.bits != v.bits) {
            s = asCell(vm.ctx.intern(numberToString(v.asNumber())));
            if (kept.text)
                detail::decRef(kept.text);
            kept = {v.bits, s};
            detail::incRef(s);  // (the table's own count)
        }
        s = kept.text;
    } else if (v.isBool()) {
        s = v.asBool() ? vm.atoms.true_ : vm.atoms.false_;
    } else if (v.isNull()) {
        s = vm.atoms.null_;
    } else if (v.isUndefined()) {
        s = vm.atoms.undefined_;
    } else if (isBigInt(v)) {
        const JSValue text = toStringValue(vm, v);
        if (text.isException())
            return nullptr;
        s = toPropertyKey(vm, text);
        release(text);
        return s;
    } else {
        vm.throwError(ErrorCode::TypeError, "Cannot convert an object to a property key without converting it first");
        return nullptr;
    }
    detail::incRef(s);
    return s;
}

void nameSmallNumbers(VM& vm)
{
    for (std::int32_t k = 0; k < std::int32_t(VM::kSmallIndexKeys); ++k)
        if (!vm.smallIndexKeys[k])
            detail::decRef(toPropertyKey(vm, JSValue::int32(k)));
}

namespace {

/// The text of `x`, then `y`'s, in a new string.
inline JSValue joined(VM& vm, StringCell* x, StringCell* y)
{
    const StringView head = x->text(), tail = y->text();  // (either may ask for memory)
    StringCell* const cell = vm.ctx.newStringUnset(head.size() + tail.size());
    copyUnits(cell->mutableChars(), head.data(), head.size());
    copyUnits(cell->mutableChars() + head.size(), tail.data(), tail.size());
    return JSValue::cell(cell);
}

}  // namespace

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
            // (Two places for a pair.)
            VM::JoinSeen* const place = &vm.joinsSeen[((reinterpret_cast<std::uintptr_t>(x) >> 4) * 31 + (reinterpret_cast<std::uintptr_t>(y) >> 4)) %
                                                      VM::kJoinsSeen & ~std::size_t(1)];
            VM::JoinSeen& seen = place[place[1].head == x && place[1].tail == y];
            if (seen.head == x && seen.tail == y && seen.joined) {
                const JSValue atom = JSValue::cell(seen.joined);
                retain(atom);
                return atom;
            }
            if (seen.head != x || seen.tail != y) {
                // Met once: noted, and made as any other join (which may yet be appended to in place).
                if (const VM::JoinSeen& old = place[1]; old.joined) {
                    detail::decRef(asCell(old.head));
                    detail::decRef(asCell(old.tail));
                    detail::decRef(asCell(old.joined));
                }
                place[1] = place[0];
                place[0] = VM::JoinSeen{x, y, nullptr};
                return joined(vm, x, y);
            }
            const JSValue atom = fromValue(vm, vm.ctx.concat(x->text(), y->text()));  // interned, being short
            seen.joined = asString(atom);
            detail::incRef(asCell(x));
            detail::incRef(asCell(y));
            detail::incRef(asCell(seen.joined));
            return atom;
        }
        return joined(vm, x, y);  // not interned: what is made is rarely asked for again
    }
    // (A long text too, after a string that a buffer with room ends with: as a rope of the two, the next short one would
    // have all of it copied.)
    if ((y->length <= 64 && !y->isRope()) || (y->length <= kJoinedToAppend && endsBuffer(x))) {
        const JSValue appended = appendShort(vm, x, y->text());
        if (!appended.isHole())
            return appended;
    }
    if (total < ContextImpl::kRopeLength)
        return joined(vm, x, y);
    return fromValue(vm, vm.ctx.concat(x, y));
}

namespace {

/// 10^k for k = 0..19.
inline constexpr std::uint64_t kPow10[20] = {1ull, 10ull, 100ull, 1000ull, 10000ull, 100000ull, 1000000ull, 10000000ull,
    100000000ull, 1000000000ull, 10000000000ull, 100000000000ull, 1000000000000ull, 10000000000000ull,
    100000000000000ull, 1000000000000000ull, 10000000000000000ull, 100000000000000000ull, 1000000000000000000ull,
    10000000000000000000ull};

/// The count of decimal digits of `u`: from its count of bits (bits * log10(2), 1233/4096), one compare to correct it
/// (`u | 1`: 0 has one digit, as 1 has; every power of ten above 1 is even, so `u | 1` is below it exactly when `u` is).
inline std::size_t digitCount(std::uint64_t u) noexcept
{
    const unsigned bits = 64 - unsigned(__builtin_clzll(u | 1));
    const unsigned t = (bits * 1233) >> 12;  // (digits - 1 or digits)
    return t + 1 - ((u | 1) < kPow10[t]);
}

/// Each pair of decimal digits "00".."99" as two UTF-16 units in one 32-bit word (the first digit in the low half).
struct DigitPairs
{
    std::uint32_t v[100];
    constexpr DigitPairs() : v()
    {
        for (std::uint32_t i = 0; i < 100; ++i)
            v[i] = (std::uint32_t('0' + i / 10)) | (std::uint32_t('0' + i % 10) << 16);
    }
};
inline constexpr DigitPairs kDigitPairs{};

inline void putPair(Char* p, std::uint32_t r) noexcept
{
    std::memcpy(p, &kDigitPairs.v[r], 4);
}

/// The `n` (`digitCount(u)`) decimal digits of `u`, two at a time, written in place from the end.
inline void writeDigits(std::uint64_t u, Char* out, std::size_t n) noexcept
{
    Char* p = out + n;
    if (u < 100000000) {
        // (Most numbers written: a counter, an index, an id.) In 32 bits.
        std::uint32_t v = std::uint32_t(u);
        while (v >= 100) {
            const std::uint32_t q = v / 100;
            p -= 2;
            putPair(p, v - q * 100);
            v = q;
        }
        if (v >= 10)
            putPair(p - 2, v);
        else
            p[-1] = Char('0' + v);
        return;
    }
    while (u >= 100) {
        const std::uint64_t q = u / 100;
        p -= 2;
        putPair(p, std::uint32_t(u - q * 100));
        u = q;
    }
    if (u >= 10)
        putPair(p - 2, std::uint32_t(u));
    else
        p[-1] = Char('0' + u);
}

/// The decimal digits of `u`, written in place; the length.
std::size_t writeUnsigned(std::uint64_t u, Char* out) noexcept
{
    const std::size_t n = digitCount(u);
    writeDigits(u, out, n);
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

/// The pieces of a `StrCat` whose text is less than `kFlat` units: what each is, then their text in one place.
struct Pieces
{
    static constexpr std::size_t kFlat = StringCell::kFlatText;
    static constexpr std::uint32_t kMost = 16;
    // (Plain arrays, left unset: filling 16 views on every call cost more than the join.)
    const Char* data[kMost];
    std::uint32_t size[kMost];
    // A number among the pieces (a template's `${i}`: `ToString` leaves numbers for this) is not made a string of its own
    // first: an integer is written straight into the new string (its length is a count of digits), any other number here
    // and then copied.
    Char numbers[kMost][kMaxNumberText];
    std::int64_t integers[kMost];
    std::uint32_t written;  // (a bit for each piece of `integers`)
    std::uint32_t later;    // (a bit for each string whose units are not in reach yet: a rope, a Latin-1 string)
    std::uint32_t n;
    std::size_t total;
    bool anyNumber;

    /// Looks at the `count` pieces: false when one is neither a string nor a number, or there is too much of them.
    [[gnu::always_inline]] bool look(const JSValue* v, std::uint32_t count)
    {
        n = count;
        written = later = 0;
        total = 0;
        anyNumber = false;
        if (n > kMost)
            return false;
        for (std::uint32_t i = 0; i < n; ++i) {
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
            } else if (isString(v[i])) {
                const StringCell* c = asString(v[i]);
                if (!(c->bits & (StringCell::kRope | StringCell::kLatin1)))
                    data[i] = c->text().data();  // (in line: the units after the cell or in its buffer)
                else
                    later |= 1u << i;
                size[i] = c->length;
            } else {
                return false;
            }
            if ((total += size[i]) >= kFlat)
                return false;
        }
        return true;
    }
    /// Makes a rope flat and a Latin-1 string wide: either may ask for memory, so before the place they go to is made.
    void reach(const JSValue* v)
    {
        for (std::uint32_t rest = later; rest; rest &= rest - 1) {
            const unsigned i = unsigned(__builtin_ctz(rest));
            data[i] = asString(v[i])->text().data();
        }
    }
    [[gnu::always_inline]] void write(Char* out) const noexcept
    {
        for (std::uint32_t i = 0; i < n; ++i) {
            if (!(written >> i & 1)) {
                copyUnits(out, data[i], size[i]);
            } else if (integers[i] >= 0) {
                writeDigits(std::uint64_t(integers[i]), out, size[i]);  // (the count of digits the first pass made)
            } else {
                out[0] = u'-';
                writeDigits(0 - std::uint64_t(integers[i]), out + 1, size[i] - 1);
            }
            out += size[i];
        }
    }
};

/// The usual few short pieces, whole numbers among them: their text, written where it stays. Null for anything else.
[[gnu::always_inline]] inline StringCell* joinShort(VM& vm, const JSValue* v, std::uint32_t n)
{
    constexpr std::uint32_t kRoom = Pieces::kFlat - 1;
    std::uint32_t size[Pieces::kMost];
    if (n > Pieces::kMost || !vm.ctx.traced)
        return nullptr;
    bool number = false;
    std::uint32_t texts = 0, length = 0;  // (strings with something in them; units in all)
    for (std::uint32_t i = 0; i < n; ++i) {
        if (v[i].isInt32() && std::uint32_t(v[i].asInt32()) < 100000000) {
            size[i] = std::uint32_t(digitCount(std::uint32_t(v[i].asInt32())));
            number = true;
            nameSmall(vm, v[i]);
        } else if (isString(v[i])) {
            const StringCell* const c = asString(v[i]);
            if ((c->bits & (StringCell::kRope | StringCell::kLatin1)) || c->length > kRoom)
                return nullptr;
            size[i] = c->length;
            texts += c->length != 0;
        } else {
            return nullptr;
        }
        length += size[i];
    }
    // (Of strings only it may be one of them, or a rope.)
    if (length > kRoom || (!number && (texts < 2 || (length > ContextImpl::kInternedLength && length >= 8 * n))))
        return nullptr;
    StringCell* const made = vm.ctx.newTraced<StringCell>(TraceHeap::Space::Leaves, sizeof(StringCell) + length * sizeof(Char), StringView());
    made->length = length;
    Char* to = made->mutableChars();
    for (std::uint32_t i = 0; i < n; to += size[i++]) {
        if (v[i].isInt32())
            writeDigits(std::uint32_t(v[i].asInt32()), to, size[i]);
        else
            copyUnits(to, asString(v[i])->text().data(), size[i]);
    }
    return made;
}

}  // namespace

JSValue concatAll(VM& vm, const JSValue* v, std::uint32_t n, CodeBlock* code, std::uint32_t index)
{
    if (n == 1 && isString(v[0])) {
        retain(v[0]);
        return v[0];
    }
    // (Names are perhaps one, `VM::joinsSeen`; the empty ones do not count. As compiled code has it: what that leaves for want of room
    // has to make a string here, which finds some.)
    std::size_t length = 0;
    std::uint32_t names = 0, first = n, texts = 0;
    for (; names < n && isString(v[names]) && asString(v[names])->interned; ++names)
        if (asString(v[names])->length) {
            length += asString(v[names])->length;
            first = std::min(first, names);
            ++texts;
        }
    if (names == n && first < n && texts <= 5 && length <= ContextImpl::kInternedLength) {
        retain(v[first]);
        JSValue sum = v[first];
        for (std::uint32_t i = first + 1; i < n; ++i) {
            if (!asString(v[i])->length)
                continue;
            const Handle head = Handle::adopt(sum);
            sum = concatStrings(vm, sum, v[i]);
        }
        return sum;
    }
    if (StringCell* const made = joinShort(vm, v, n))
        return JSValue::cell(made);
    // Up to `kFlat` units in one new string; more, and the pieces are joined in pairs as `+` joins them.
    Pieces pieces;
    if (pieces.look(v, n) && pieces.total > 0) {
        // (One string piece with text in it, as in `\`${x}\``: that string.)
        if (!pieces.anyNumber) {
            std::uint32_t only = n;
            for (std::uint32_t i = 0; i < n; ++i)
                if (pieces.size[i])
                    only = only == n ? i : n + 1;
            if (only < n) {
                retain(v[only]);
                return v[only];
            }
        }
        // (Where the cell with its parts is half of the one with the text.)
        if (code && !pieces.anyNumber && pieces.total > ContextImpl::kInternedLength && pieces.total >= 8 * n &&
            !(index < code->elemProf.size() && code->elemProf[index] & elemprof::kRead)) {
            StringCell* parts[Pieces::kMost];
            for (std::uint32_t i = 0; i < n; ++i)
                parts[i] = asString(v[i]);
            return JSValue::cell(vm.ctx.newCellSized<StringCell>(StringCell::ropeBytes(n), parts, n, std::uint32_t(pieces.total),
                                                                 vm.arraySiteOf(code, index)));
        }
        pieces.reach(v);
        StringCell* cell = vm.ctx.newStringUnset(pieces.total);
        pieces.write(cell->mutableChars());
        return JSValue::cell(cell);
    }
    if (n > 2 && isString(v[0]) && asString(v[0])->length >= kSharedLength) {
        // (Pieces at the end of a long text: joined first, they go there as one.)
        const JSValue tail = concatAll(vm, v + 1, n - 1);
        if (tail.isException())
            return tail;
        const Handle keep = Handle::adopt(tail);
        return concatStrings(vm, v[0], tail);
    }
    // (A template may begin with a number.)
    JSValue sum = n ? toStringValue(vm, v[0]) : makeString(vm, StringView());
    for (std::uint32_t i = 1; i < n; ++i) {
        const JSValue next = add(vm, sum, v[i]);
        release(sum);
        if (next.isException())
            return next;
        sum = next;
    }
    return sum;
}

JSValue appendAll(VM& vm, JSValue& slot, const JSValue* v, std::uint32_t n)
{
    Pieces pieces;
    if (vm.deferred && isString(slot) && pieces.look(v, n)) {
        // As `appendInPlace` with a register that owns its string: written after its text, or after a copy with room.
        pieces.reach(v);
        if (Char* const to = roomAtEnd(vm, slot, pieces.total)) {
            pieces.write(to);
            return JSValue::undefined();
        }
        StringCell* s = asString(slot);
        const std::size_t length = std::size_t(s->length) + pieces.total;
        const bool sole = (s->bits & StringCell::kSole) && s->rc == 0 && !s->interned;
        if (length <= ContextImpl::kMaxStringLength && (sole || length < kSharedLength)) {
            const std::size_t room = ownRoom(length);
            vm.ctx.reserve(room * sizeof(Char));
            StringCell* const old = s;
            s = vm.ctx.newStringRoom(old->text(), StringView(), room);
            s->bits |= StringCell::kSole;
            slot = JSValue::cell(s);
            pieces.write(s->mutableChars() + (length - pieces.total));
            s->length = std::uint32_t(length);
            s->hash_ = 0;
            return JSValue::undefined();
        }
    }
    const JSValue tail = concatAll(vm, v, n);
    if (tail.isException())
        return tail;
    if (isString(slot) && appendInPlace(vm, slot, tail, true)) {
        release(tail);
        return JSValue::undefined();
    }
    const JSValue sum = add(vm, slot, tail);
    release(tail);
    return sum;
}

/// `f` of the characters of `s` as they are kept: bytes, or units.
template <class F>
static auto withChars(StringCell* s, F&& f) noexcept
{
    if (const std::uint8_t* narrow = s->latin1())
        return f(narrow);
    return f(s->text().data());
}

int compareStrings(JSValue a, JSValue b) noexcept
{
    if (a == b)
        return 0;  // (with nothing joined)
    if (asString(a)->latin1() || asString(b)->latin1()) {
        const std::size_t na = asString(a)->length, nb = asString(b)->length;
        return withChars(asString(a), [&](const auto* x) {
            return withChars(asString(b), [&](const auto* y) {
                const std::size_t n = na < nb ? na : nb;
                for (std::size_t i = 0; i < n; ++i)
                    if (x[i] != y[i])
                        return x[i] < y[i] ? -1 : 1;
                return na < nb ? -1 : na > nb ? 1 : 0;
            });
        });
    }
    const StringView x = asString(a)->text();
    const StringView y = asString(b)->text();
    // One pass to the first unit that differs, four at a time: the lowest that does in the four decides, with no branch.
    const std::size_t n = x.size() < y.size() ? x.size() : y.size();
    std::size_t i = 0;
    const auto apart = [](std::uint64_t p, std::uint64_t q) {
        const unsigned shift = unsigned(__builtin_ctzll(p ^ q)) & 48u;
        return (p >> shift & 0xFFFF) < (q >> shift & 0xFFFF) ? -1 : 1;
    };
    for (; i + 4 <= n; i += 4) {
        std::uint64_t p, q;
        std::memcpy(&p, x.data() + i, 8);
        std::memcpy(&q, y.data() + i, 8);
        if (p != q)
            return apart(p, q);
    }
    if (n >= 4 && i < n) {
        // The last four of what both have, some of them seen.
        std::uint64_t p, q;
        std::memcpy(&p, x.data() + n - 4, 8);
        std::memcpy(&q, y.data() + n - 4, 8);
        if (p != q)
            return apart(p, q);
    } else {
        for (; i < n; ++i)
            if (x[i] != y[i])
                return x[i] < y[i] ? -1 : 1;
    }
    return x.size() < y.size() ? -1 : x.size() > y.size() ? 1 : 0;
}

bool compareLetters(JSValue a, JSValue b, int* order) noexcept
{
    const std::size_t na = asString(a)->length, nb = asString(b)->length;
    return withChars(asString(a), [&](const auto* x) {
        return withChars(asString(b), [&](const auto* y) {
            const std::size_t n = std::min(na, nb);
            std::size_t i = 0;
            while (i < n && x[i] == y[i])
                ++i;
            if (i == n) {
                *order = na < nb ? -1 : na > nb;
                return na == nb || std::uint32_t(na > n ? x[n] : y[n]) - 0x20u < 0x5F;
            }
            const std::uint32_t p = x[i] | 0x20u, q = y[i] | 0x20u;
            *order = p < q ? -1 : 1;
            const auto letter = [](std::uint32_t u, std::uint32_t low) { return u - u'0' < 10 || low - u'a' < 26; };
            return p != q && letter(x[i], p) && letter(y[i], q);
        });
    });
}

bool stringsEqual(JSValue a, JSValue b) noexcept
{
    if (a == b)
        return true;
    StringCell* x = asString(a);
    StringCell* y = asString(b);
    if (x->length != y->length)
        return false;
    if (x->interned && y->interned)
        return false;  // two atoms of one text are one cell
    if (x->hash_ && y->hash_ && x->hash_ != y->hash_)
        return false;
    if (x->latin1() || y->latin1()) {
        const std::size_t n = x->length;
        return withChars(x, [&](const auto* p) { return withChars(y, [&](const auto* q) { return std::equal(p, p + n, q); }); });
    }
    return sameChars(x->text().data(), y->text().data(), x->length);
}

}  // namespace vm
}  // namespace internal
}  // namespace script
