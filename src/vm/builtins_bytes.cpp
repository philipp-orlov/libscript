// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Text to bytes and back for a host's own library, `Context::bytesFunctions`: the short, usual cases as functions of the
// engine, which compiled code calls with nothing around it. An answer of undefined says that nothing happened.
#include <algorithm>
#include <cstring>

#include "base/utf16.hpp"
#include "builtins_util.hpp"
#include "parts.hpp"

#include "script/internal/ecmascript/bigint.hpp"
#include "script/internal/ecmascript/object.hpp"
#include "script/internal/vm/host.hpp"
#include "script/internal/vm/object.hpp"
#include "script/internal/vm/vm.hpp"

namespace script {
namespace internal {
namespace vm {
namespace host {
namespace {

/// From this many characters or bytes on a call of the host costs little beside the work.
constexpr std::uint32_t kFew = 256;
constexpr std::uint32_t kMuch = 65536;

/// Whether all are below `most`, a power of two.
template <class T>
inline bool allBelow(const T* from, std::size_t n, std::uint32_t most) noexcept
{
    constexpr std::size_t kBlock = 64 / sizeof(T);  // (a block at a time: the compiler takes several registers for it)
    T seen[kBlock] = {}, all = 0;
    std::size_t i = 0;
    for (; i + kBlock <= n; i += kBlock)
        for (std::size_t k = 0; k < kBlock; ++k)
            seen[k] = T(seen[k] | from[i + k]);
    for (const T v : seen)
        all = T(all | v);
    for (; i < n; ++i)
        all = T(all | from[i]);
    return all < most;
}

/// `v` as a `Uint8Array` whose length does not follow its buffer; null for any other value.
inline JSTypedArray* bytesOf(JSValue v) noexcept
{
    if (!isObject(v) || asObject(v)->cls() != ObjClass::TypedArray)
        return nullptr;
    auto* t = static_cast<JSTypedArray*>(asObject(v));
    return t->kind == ElemKind::Uint8 && !t->tracking && t->data ? t : nullptr;
}

/// Whether `v` is a whole number from 0 to `most`.
inline bool upTo(JSValue v, std::uint32_t most) noexcept
{
    return v.isInt32() && std::uint32_t(v.asInt32()) <= most;
}

/// The units of `in` as bytes at `to`. False when one is not ASCII: what is at `to` then says nothing.
inline bool narrow(StringView in, std::uint8_t* to) noexcept
{
    const std::size_t n = in.size();
    const Char* const from = in.data();
    std::uint32_t all = 0;
    std::size_t i = 0;
    const auto eight = [&](std::size_t at) {
        std::uint32_t seen = 0;
        for (std::size_t k = 0; k < 8; ++k) {
            seen |= from[at + k];
            to[at + k] = std::uint8_t(from[at + k]);
        }
        all |= seen;
    };
    for (; i + 8 <= n; i += 8)
        eight(i);
    if (n >= 8) {
        if (i < n)
            eight(n - 8);  // (some of them once more)
    } else {
        for (; i < n; ++i) {
            all |= from[i];
            to[i] = std::uint8_t(from[i]);
        }
    }
    return all < 0x80;
}

/// make(length, prototype): a `Uint8Array` of zeros with that prototype.
JSValue makeBytes(VM& vm, const JSValue* a, bool clear = true)
{
    if (!upTo(a[0], kMuch) || !isObject(a[1]))
        return JSValue::undefined();
    JSTypedArray* const t = vm.newTypedArray(asObject(a[1]), ElemKind::Uint8, std::uint32_t(a[0].asInt32()), clear);
    if (!t) {
        vm.clearException();
        return JSValue::undefined();
    }
    return toJSValue(t);
}

/// view(bytes, start, length, prototype): a view of that part of the same buffer, or of an `ArrayBuffer`.
JSValue viewBytes(VM& vm, const JSValue* a)
{
    if (isObject(a[0]) && asObject(a[0])->cls() == ObjClass::ArrayBuffer && isObject(a[3])) {
        const auto* const b = static_cast<BufferState*>(asObject(a[0])->rare()->ext);
        const std::uint32_t most = std::uint32_t(std::min<std::size_t>(b->size, 0x7FFFFFFF));
        if (!b->data || b->detached || b->resizable || !upTo(a[1], most) || !upTo(a[2], most - std::uint32_t(a[1].asInt32())))
            return JSValue::undefined();
        return toJSValue(vm.newTypedArray(asObject(a[3]), ElemKind::Uint8, asObject(a[0]), std::uint32_t(a[1].asInt32()), std::uint32_t(a[2].asInt32())));
    }
    JSTypedArray* const t = bytesOf(a[0]);
    if (!t || !upTo(a[1], t->length) || !upTo(a[2], t->length - std::uint32_t(a[1].asInt32())) || !isObject(a[3]))
        return JSValue::undefined();
    JSObject* const buffer = vm.bufferOfTyped(t);
    return buffer ? toJSValue(vm.newTypedArray(asObject(a[3]), ElemKind::Uint8, buffer, t->byteOffset + std::uint32_t(a[1].asInt32()),
                                               std::uint32_t(a[2].asInt32())))
                  : JSValue::undefined();
}

/// The characters of `v`, a string that is not in parts still: units, or bytes of a long text that is kept so.
struct Chars
{
    const Char* units = nullptr;
    const std::uint8_t* bytes = nullptr;
    std::size_t size = 0;
    explicit Chars(JSValue v) noexcept
    {
        if (!isString(v) || (asString(v)->bits & StringCell::kRope))
            return;
        size = asString(v)->length;
        bytes = asString(v)->latin1();
        if (!bytes)
            units = asString(v)->text().data();
    }
    explicit operator bool() const noexcept { return units || bytes; }
    bool ascii() const noexcept { return bytes ? allBelow(bytes, size, 0x80) : allBelow(units, size, 0x80); }
    /// ASCII text as bytes.
    void copyTo(std::uint8_t* to) const noexcept
    {
        if (bytes)
            std::memcpy(to, bytes, size);
        else
            for (std::size_t i = 0; i < size; ++i)
                to[i] = std::uint8_t(units[i]);
    }
};

/// encode(text, prototype): the bytes of ASCII text.
JSValue encodeText(VM& vm, const JSValue* a)
{
    const Chars in(a[0]);
    if (!in || in.size > kMuch)
        return JSValue::undefined();
    if (in.size <= kFew && !in.bytes) {
        std::uint8_t room[kFew];
        if (!narrow(StringView(in.units, in.size), room))
            return JSValue::undefined();
        const JSValue made[2] = {JSValue::int32(std::int32_t(in.size)), a[1]};
        const JSValue out = makeBytes(vm, made, false);
        if (isObject(out))
            std::memcpy(static_cast<JSTypedArray*>(asObject(out))->data, room, in.size);
        return out;
    }
    if (!in.ascii())
        return JSValue::undefined();
    const JSValue made[2] = {JSValue::int32(std::int32_t(in.size)), a[1]};
    const JSValue out = makeBytes(vm, made, false);
    if (isObject(out))
        in.copyTo(static_cast<JSTypedArray*>(asObject(out))->data);
    return out;
}

/// size(text): the bytes of the text in UTF-8.
JSValue sizeOfText(VM&, const JSValue* a)
{
    const Chars in(a[0]);
    if (!in || in.size > (1u << 28))
        return JSValue::undefined();
    if (in.ascii())
        return JSValue::int32(std::int32_t(in.size));
    std::size_t more = 0;
    std::uint32_t surrogates = 0;
    for (std::size_t at = 0; at < in.size;) {  // (in counts of 16 bits: as wide as a unit)
        const std::size_t end = std::min<std::size_t>(in.size, at + 16384);
        std::uint16_t two = 0, bad = 0;
        if (in.bytes) {
            for (; at < end; ++at)
                two = std::uint16_t(two + (in.bytes[at] >> 7));
        } else {
            for (; at < end; ++at) {
                const Char c = in.units[at];
                two = std::uint16_t(two + (c >= 0x80) + (c >= 0x800));
                bad = std::uint16_t(bad | (std::uint16_t(c - base::kFirstSurrogate) < 0x800));
            }
        }
        more += two;
        surrogates |= bad;
    }
    return surrogates ? JSValue::undefined() : JSValue::int32(std::int32_t(in.size + more));
}

/// write(text, bytes, at, room): ASCII text put into the bytes, `room` of them at most; the count of what was written.
JSValue writeText(VM&, const JSValue* a)
{
    const Chars in(a[0]);
    JSTypedArray* const t = bytesOf(a[1]);
    if (!in || !t || !upTo(a[2], t->length) || !upTo(a[3], t->length - std::uint32_t(a[2].asInt32())) ||
        in.size > std::size_t(a[3].asInt32()) || !in.ascii())
        return JSValue::undefined();
    in.copyTo(t->data + a[2].asInt32());
    return JSValue::int32(std::int32_t(in.size));
}

/// text(bytes, start, end): the text of ASCII bytes; latin1(bytes, start, end): of any.
template <bool Latin1>
JSValue textOfBytes(VM& vm, const JSValue* a)
{
    JSTypedArray* const t = bytesOf(a[0]);
    if (!t || !upTo(a[2], t->length) || !upTo(a[1], std::uint32_t(a[2].asInt32())) || a[2].asInt32() - a[1].asInt32() > std::int32_t(kMuch))
        return JSValue::undefined();
    const std::uint8_t* const from = t->data + a[1].asInt32();
    const std::size_t n = std::size_t(a[2].asInt32() - a[1].asInt32());
    if (n > kFew) {
        if (!Latin1 && !allBelow(from, n, 0x80))
            return JSValue::undefined();
        if (n >= ContextImpl::kLatin1Length) {
            StringCell* const made = vm.ctx.newStringLatin1(n);
            std::memcpy(const_cast<std::uint8_t*>(made->latin1()), from, n);
            return JSValue::cell(made);
        }
        StringCell* const made = vm.ctx.newStringUnset(n);
        Char* const to = made->mutableChars();
        for (std::size_t i = 0; i < n; ++i)
            to[i] = from[i];
        return JSValue::cell(made);
    }
    Char room[kFew];
    std::uint32_t all = 0;
    for (std::size_t i = 0; i < n; ++i) {
        all |= from[i];
        room[i] = from[i];
    }
    return Latin1 || all < 0x80 ? bi::textOnce(vm, StringView(room, n)) : JSValue::undefined();
}

/// find(bytes, text, from): where ASCII text begins in up to 1024 bytes, or -1.
JSValue findText(VM&, const JSValue* a)
{
    JSTypedArray* const t = bytesOf(a[0]);
    const Chars in(a[1]);
    std::uint8_t what[kFew];
    const std::uint8_t* needle = nullptr;
    if (!t || t->length > 1024 || !in || in.size == 0 || in.size > kFew || !upTo(a[2], t->length))
        return JSValue::undefined();
    if (in.bytes) {
        if (!in.ascii())
            return JSValue::undefined();
        needle = in.bytes;
    } else {
        if (!narrow(StringView(in.units, in.size), what))
            return JSValue::undefined();
        needle = what;
    }
    const std::uint8_t *at = t->data + a[2].asInt32(), *const end = t->data + t->length;
    while (std::size_t(end - at) >= in.size) {
        at = static_cast<const std::uint8_t*>(std::memchr(at, needle[0], std::size_t(end - at) - in.size + 1));
        if (!at)
            break;
        if (!std::memcmp(at, needle, in.size))
            return JSValue::int32(std::int32_t(at - t->data));
        ++at;
    }
    return JSValue::int32(-1);
}

/// copy(target, at, source, start, count): bytes of one array put into another, or elsewhere into the same one; `count`.
JSValue copyBytes(VM&, const JSValue* a)
{
    JSTypedArray *const to = bytesOf(a[0]), *const from = bytesOf(a[2]);
    if (!to || !from || !upTo(a[1], to->length) || !upTo(a[3], from->length) || !upTo(a[4], to->length - std::uint32_t(a[1].asInt32())) ||
        !upTo(a[4], from->length - std::uint32_t(a[3].asInt32())))
        return JSValue::undefined();
    std::memmove(to->data + a[1].asInt32(), from->data + a[3].asInt32(), std::size_t(a[4].asInt32()));
    return a[4];  // (a number)
}

/// hex(text, bytes, at, room): the bytes of pairs of hex digits put at `at`, up to a pair that is none and `room` at most; their count.
JSValue writeHex(VM&, const JSValue* a)
{
    const Chars in(a[0]);
    JSTypedArray* const t = bytesOf(a[1]);
    if (!in || in.size > kFew || !t || !upTo(a[2], t->length) || !upTo(a[3], t->length - std::uint32_t(a[2].asInt32())))
        return JSValue::undefined();
    const auto digit = [](Char c) {
        c &= 0xFF;  // (as in Node and Bun)
        return unsigned(c - '0') < 10 ? c - '0' : unsigned((c | 0x20) - 'a') < 6 ? (c | 0x20) - 'a' + 10 : -1;
    };
    std::uint8_t* const to = t->data + a[2].asInt32();
    const std::size_t n = std::min(in.size / 2, std::size_t(a[3].asInt32()));
    std::size_t i = 0;
    if (in.bytes) {
        for (; i < n; ++i) {
            const int high = digit(in.bytes[2 * i]), low = digit(in.bytes[2 * i + 1]);
            if ((high | low) < 0)
                break;
            to[i] = std::uint8_t(high * 16 + low);
        }
    } else {
        for (; i < n; ++i) {
            const int high = digit(in.units[2 * i]), low = digit(in.units[2 * i + 1]);
            if ((high | low) < 0)
                break;
            to[i] = std::uint8_t(high * 16 + low);
        }
    }
    return JSValue::int32(std::int32_t(i));
}

/// The place of 8 bytes in an array, or null.
inline std::uint8_t* placeOf(JSValue bytes, JSValue at) noexcept
{
    JSTypedArray* const t = bytesOf(bytes);
    return t && t->length >= 8 && upTo(at, t->length - 8) ? t->data + at.asInt32() : nullptr;
}

/// load(bytes, at, unsigned, swapped): the BigInt of 8 bytes.
JSValue loadLong(VM& vm, const JSValue* a)
{
    const std::uint8_t* const from = placeOf(a[0], a[1]);
    if (!from)
        return JSValue::undefined();
    std::uint64_t bits;
    std::memcpy(&bits, from, 8);
    if (a[3] == JSValue::boolean(true))
        bits = __builtin_bswap64(bits);
    return bigintFromInt64(vm, std::int64_t(bits), a[2] == JSValue::boolean(true));
}
/// store(bytes, at, value, unsigned, swapped): a BigInt that fits put there; the place after it.
JSValue storeLong(VM&, const JSValue* a)
{
    std::uint8_t* const to = placeOf(a[0], a[1]);
    if (!to || !isBigInt(a[2]))
        return JSValue::undefined();
    const auto* const big = static_cast<const ecmascript::BigIntCell*>(a[2].asCell());
    if (big->count > 1)
        return JSValue::undefined();
    std::uint64_t bits = ecmascript::bigint::toUint64(big);
    if (a[3] == JSValue::boolean(true) ? big->negative : (std::int64_t(bits) < 0) != big->negative && bits)
        return JSValue::undefined();
    if (a[4] == JSValue::boolean(true))
        bits = __builtin_bswap64(bits);
    std::memcpy(to, &bits, 8);
    return JSValue::int32(a[1].asInt32() + 8);
}

/// order(a, b): -1, 0 or 1 as the bytes of one come before, are or come after those of the other.
JSValue orderBytes(VM&, const JSValue* a)
{
    const JSTypedArray *const x = bytesOf(a[0]), *const y = bytesOf(a[1]);
    if (!x || !y)
        return JSValue::undefined();
    const int way = std::memcmp(x->data, y->data, std::min(x->length, y->length));
    return JSValue::int32(way ? (way < 0 ? -1 : 1) : x->length < y->length ? -1 : x->length > y->length);
}
/// same(a, b): whether two arrays of one length have the same bytes, in a time that does not depend on them.
JSValue sameBytes(VM&, const JSValue* a)
{
    const JSTypedArray *const x = bytesOf(a[0]), *const y = bytesOf(a[1]);
    if (!x || !y || x->length != y->length)
        return JSValue::undefined();
    volatile std::uint64_t all = 0;
    std::uint64_t differ = 0;
    std::uint32_t i = 0;
    for (std::uint64_t p, q; i + 8 <= x->length; i += 8) {
        std::memcpy(&p, x->data + i, 8);
        std::memcpy(&q, y->data + i, 8);
        differ |= p ^ q;
    }
    for (; i < x->length; ++i)
        differ |= std::uint64_t(x->data[i] ^ y->data[i]);
    all = differ;
    return JSValue::boolean(all == 0);
}
/// swap(bytes, size): each number of 2, 4 or 8 bytes with its bytes the other way round; true.
JSValue swapBytes(VM&, const JSValue* a)
{
    JSTypedArray* const t = bytesOf(a[0]);
    if (!t || !upTo(a[1], 8))
        return JSValue::undefined();
    const auto each = [bytes = t->data, n = std::size_t(t->length)](auto one, auto turn) {
        if (n % sizeof one)
            return JSValue::undefined();
        for (std::size_t i = 0; i < n; i += sizeof one) {
            std::memcpy(&one, bytes + i, sizeof one);
            one = turn(one);
            std::memcpy(bytes + i, &one, sizeof one);
        }
        return JSValue::boolean(true);
    };
    switch (a[1].asInt32()) {
    case 2: return each(std::uint16_t(), [](std::uint16_t v) { return __builtin_bswap16(v); });
    case 4: return each(std::uint32_t(), [](std::uint32_t v) { return __builtin_bswap32(v); });
    case 8: return each(std::uint64_t(), [](std::uint64_t v) { return __builtin_bswap64(v); });
    default: return JSValue::undefined();
    }
}
/// fill(bytes, from, to, text): that part filled with ASCII text again and again; true.
JSValue fillText(VM&, const JSValue* a)
{
    JSTypedArray* const t = bytesOf(a[0]);
    const Chars in(a[3]);
    std::uint8_t what[kFew];
    if (!t || !upTo(a[2], t->length) || !upTo(a[1], std::uint32_t(a[2].asInt32())) || !in || in.size == 0 || in.size > kFew)
        return JSValue::undefined();
    if (in.bytes) {
        if (!in.ascii())
            return JSValue::undefined();
        std::memcpy(what, in.bytes, in.size);
    } else if (!narrow(StringView(in.units, in.size), what)) {
        return JSValue::undefined();
    }
    std::uint8_t* const to = t->data + a[1].asInt32();
    const std::size_t n = std::size_t(a[2].asInt32() - a[1].asInt32());
    std::size_t done = std::min(in.size, n);
    std::memcpy(to, what, done);
    for (; done < n; done += std::min(done, n - done))
        std::memcpy(to + done, to, std::min(done, n - done));
    return JSValue::boolean(true);
}

/// See `Context::kindFunctions`.
JSValue kindOf(VM&, const JSValue* a)
{
    if (!isObject(a[0]))
        return JSValue::int32(0);
    JSObject* const o = asObject(a[0]);
    if (proxyOf(o))
        return JSValue::int32(int(ObjClass::Proxy));
    switch (o->cls()) {
    case ObjClass::RegExpCell: return JSValue::int32(int(ObjClass::RegExp));
    case ObjClass::SparseArray: return JSValue::int32(int(ObjClass::Array));
    case ObjClass::SlowArguments: return JSValue::int32(int(ObjClass::Arguments));
    case ObjClass::AsyncGenerator: return JSValue::int32(int(ObjClass::Generator));
    case ObjClass::ArrayBuffer:
        if (static_cast<BufferState*>(o->rare()->ext)->shared)
            return JSValue::int32(23);
        break;
    case ObjClass::Iterator:
        if (const int family = bi::iteratorFamilyOf(o); family == bi::kMapIterator || family == bi::kSetIterator)
            return JSValue::int32(family == bi::kMapIterator ? 24 : 25);
        break;
    default: break;
    }
    return JSValue::int32(o->cls() <= ObjClass::Generator ? int(o->cls()) : 0);
}
static_assert(int(ObjClass::Array) == 1 && int(ObjClass::Date) == 9 && int(ObjClass::Promise) == 15 && int(ObjClass::Proxy) == 19 && int(ObjClass::Generator) == 22, "");

/// What a promise was settled with, or `a[0]` itself.
JSValue settledOf(VM&, const JSValue* a)
{
    JSValue v = a[0], result;
    if (isObject(v) && bi::promiseStateOf(v, &result) > 0)
        v = result;
    retain(v);
    return v;
}

JSValue restOf(VM& vm, const JSValue* a) { return isObject(a[0]) ? bi::tableIteratorRest(vm, asObject(a[0])) : JSValue::undefined(); }

template <JSValue ProxyState::*Part>
JSValue proxyPart(VM&, const JSValue* a)
{
    const ProxyState* const p = isObject(a[0]) ? proxyOf(asObject(a[0])) : nullptr;
    if (!p)
        return JSValue::undefined();
    if (!isObject(p->handler))  // revoked
        return JSValue::null();
    retain(p->*Part);
    return p->*Part;
}

JSValue namesOf(VM& vm, const JSValue* a)
{
    if (!isObject(a[0]) || proxyOf(asObject(a[0])))
        return JSValue::undefined();
    JSObject* const o = asObject(a[0]);
    const bool hidden = a[1] == JSValue::boolean(true), bare = a[2] == JSValue::boolean(true);
    JSArray* const out = vm.newArray(vm.protos.array, 0, 0);
    Handle keep = Handle::adopt(toJSValue(out));
    const auto add = [&](JSValue v) {
        retain(v);
        out->append(vm, v);
    };
    o->materialize(vm);
    if (o->cls() == ObjClass::Arguments)
        ownArgumentsProps(vm, o);
    const bool elements = hasElems(o) || o->cls() == ObjClass::TypedArray || o->cls() == ObjClass::String || o->cls() == ObjClass::SparseArray;
    bool index = elements && !bare, symbols = false;
    if (!index) {
        if (hidden && (hasElems(o) || o->cls() == ObjClass::SparseArray || o->cls() == ObjClass::String))
            add(JSValue::cell(vm.atoms.length));
        o->forEachOwn(vm, [&](Key k, std::uint8_t attrs, JSValue) {
            std::uint32_t place;
            if (!hidden && !(attrs & attr::kEnumerable))
                return;
            if (cellKind(k) == detail::CellKind::Symbol)
                symbols = symbols || !static_cast<ecmascript::SymbolCell*>(k)->isPrivate;
            else if (arrayIndexOf(k, &place))
                index = index || !bare;
            else if (!(k == vm.atoms.length && o->cls() == ObjClass::SparseArray))
                add(JSValue::cell(k));
        });
    }
    if (index) {  // (numbers come first, in their order)
        out->resize(vm, 0);
        Vec<Handle> all;
        if (!bi::ownKeys(vm, o, true, true, !hidden, all))
            return JSValue::exception();
        for (const Handle& k : all)
            add(k.get());
    } else if (symbols) {
        o->forEachOwn(vm, [&](Key k, std::uint8_t attrs, JSValue) {
            if (cellKind(k) == detail::CellKind::Symbol && (hidden || (attrs & attr::kEnumerable)) && !static_cast<ecmascript::SymbolCell*>(k)->isPrivate)
                add(JSValue::cell(k));
        });
    }
    return keep.take();
}

JSValue makeCallable(VM&, const JSValue* a)
{
    if (isFunction(a[0]))
        if (auto* f = static_cast<JSFunction*>(asObject(a[0])); !(f->flags & JSFunction::kNative) && (f->code->flags & CodeBlock::kClassConstructor))
            f->flags |= JSFunction::kCallable;
    return JSValue::undefined();
}

using Bytes = JSValue (*)(VM&, const JSValue*);

template <Bytes F>
JSValue called(VM& vm, JSValue, const JSValue* args, std::uint32_t argc, void*)
{
    JSValue a[5];
    for (std::uint32_t i = 0; i < 5; ++i)
        a[i] = i < argc ? args[i] : JSValue::undefined();
    return F(vm, a);
}

template <Bytes F, std::uint32_t Arity>
std::uint64_t SCRIPT_JIT_ABI direct(VM* vm, const JSValue* thisAndArgs, std::uint32_t argc) noexcept
{
    if (argc < Arity)
        return 0;
    try {
        return bi::directResult(*vm, F(*vm, thisAndArgs + 1));
    } catch (...) {
        return 0;
    }
}

template <Bytes F, std::uint32_t Arity>
void add(VM& vm, JSObject* to, const char* name)
{
    Key key = vm.internKey(std::string_view(name));
    JSFunction* const f = vm.newNativeFunction(vm.protos.function, called<F>, nullptr, key, Arity);
    f->rare()->direct = direct<F, Arity>;
    detail::decRef(key);
    bi::value(vm, to, name, toJSValue(f));
}

JSValue makeCleared(VM& vm, const JSValue* a) { return makeBytes(vm, a); }

}  // namespace

JSValue newBytesFunctions(VM& vm)
{
    JSObject* const o = vm.newObject(vm.protos.object);
    add<makeCleared, 2>(vm, o, "make");
    add<viewBytes, 4>(vm, o, "view");
    add<encodeText, 2>(vm, o, "encode");
    add<sizeOfText, 1>(vm, o, "size");
    add<writeText, 4>(vm, o, "write");
    add<textOfBytes<false>, 3>(vm, o, "text");
    add<textOfBytes<true>, 3>(vm, o, "latin1");
    add<writeHex, 4>(vm, o, "hex");
    add<findText, 3>(vm, o, "find");
    add<copyBytes, 5>(vm, o, "copy");
    add<loadLong, 4>(vm, o, "load");
    add<storeLong, 5>(vm, o, "store");
    add<orderBytes, 2>(vm, o, "order");
    add<sameBytes, 2>(vm, o, "same");
    add<swapBytes, 2>(vm, o, "swap");
    add<fillText, 4>(vm, o, "fill");
    return toJSValue(o);
}

JSValue newKindFunctions(VM& vm)
{
    JSObject* const o = vm.newObject(vm.protos.object);
    add<kindOf, 1>(vm, o, "kind");
    add<restOf, 1>(vm, o, "rest");
    add<settledOf, 1>(vm, o, "settled");
    add<namesOf, 3>(vm, o, "names");
    add<proxyPart<&ProxyState::target>, 1>(vm, o, "target");
    add<proxyPart<&ProxyState::handler>, 1>(vm, o, "handler");
    add<makeCallable, 1>(vm, o, "callable");
    return toJSValue(o);
}

}  // namespace host
}  // namespace vm
}  // namespace internal
}  // namespace script
