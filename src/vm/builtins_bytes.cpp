// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Text to bytes and back for a host's own library, `Context::bytesFunctions`: the short, usual cases as functions of the
// engine, which compiled code calls with nothing around it. An answer of undefined says that nothing happened.
#include <cstring>

#include "builtins_util.hpp"
#include "parts.hpp"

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
constexpr std::uint32_t kFewCleared = 65536;

/// The characters of `v`, a string of up to `most` that has them after its cell; null data for any other value.
inline StringView fewChars(JSValue v, std::uint32_t most = kFew) noexcept
{
    if (!isString(v) || (asString(v)->bits & StringCell::kOutOfLine) || asString(v)->length > most)
        return StringView();
    return asString(v)->text();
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
    if (!upTo(a[0], kFewCleared) || !isObject(a[1]))
        return JSValue::undefined();
    JSTypedArray* const t = vm.newTypedArray(asObject(a[1]), ElemKind::Uint8, std::uint32_t(a[0].asInt32()), clear);
    if (!t) {
        vm.clearException();
        return JSValue::undefined();
    }
    return toJSValue(t);
}

/// view(bytes, start, length, prototype): a view of that part of the same buffer.
JSValue viewBytes(VM& vm, const JSValue* a)
{
    JSTypedArray* const t = bytesOf(a[0]);
    if (!t || !upTo(a[1], t->length) || !upTo(a[2], t->length - std::uint32_t(a[1].asInt32())) || !isObject(a[3]))
        return JSValue::undefined();
    JSObject* const buffer = vm.bufferOfTyped(t);
    return buffer ? toJSValue(vm.newTypedArray(asObject(a[3]), ElemKind::Uint8, buffer, t->byteOffset + std::uint32_t(a[1].asInt32()),
                                               std::uint32_t(a[2].asInt32())))
                  : JSValue::undefined();
}

/// encode(text, prototype): the bytes of ASCII text.
JSValue encodeText(VM& vm, const JSValue* a)
{
    const StringView in = fewChars(a[0]);
    std::uint8_t room[kFew];
    if (!in.data() || !narrow(in, room))
        return JSValue::undefined();
    const JSValue made[2] = {JSValue::int32(std::int32_t(in.size())), a[1]};
    const JSValue out = makeBytes(vm, made, false);
    if (isObject(out))
        std::memcpy(static_cast<JSTypedArray*>(asObject(out))->data, room, in.size());
    return out;
}

/// size(text): the bytes of the text in UTF-8.
JSValue sizeOfText(VM&, const JSValue* a)
{
    const StringView in = fewChars(a[0]);
    if (!in.data())
        return JSValue::undefined();
    std::uint32_t more = 0, surrogates = 0;
    for (const Char c : in) {
        more += (c >= 0x80) + (c >= 0x800);
        surrogates |= std::uint32_t(c >= 0xD800 && c < 0xE000);
    }
    return surrogates ? JSValue::undefined() : JSValue::int32(std::int32_t(in.size() + more));
}

/// write(text, bytes, at, room): ASCII text put into the bytes, `room` of them at most; the count of what was written.
JSValue writeText(VM&, const JSValue* a)
{
    const StringView in = fewChars(a[0]);
    JSTypedArray* const t = bytesOf(a[1]);
    std::uint8_t few[kFew];
    if (!in.data() || !t || !upTo(a[2], t->length) || !upTo(a[3], t->length - std::uint32_t(a[2].asInt32())) ||
        in.size() > std::size_t(a[3].asInt32()) || !narrow(in, few))
        return JSValue::undefined();
    std::memcpy(t->data + a[2].asInt32(), few, in.size());
    return JSValue::int32(std::int32_t(in.size()));
}

/// text(bytes, start, end): the text of ASCII bytes.
JSValue textOfBytes(VM& vm, const JSValue* a)
{
    JSTypedArray* const t = bytesOf(a[0]);
    if (!t || !upTo(a[2], t->length) || !upTo(a[1], std::uint32_t(a[2].asInt32())) || a[2].asInt32() - a[1].asInt32() > std::int32_t(kFew))
        return JSValue::undefined();
    const std::uint8_t* const from = t->data + a[1].asInt32();
    const std::size_t n = std::size_t(a[2].asInt32() - a[1].asInt32());
    Char room[kFew];
    std::uint32_t all = 0;
    for (std::size_t i = 0; i < n; ++i) {
        all |= from[i];
        room[i] = from[i];
    }
    return all < 0x80 ? bi::textOnce(vm, StringView(room, n)) : JSValue::undefined();
}

/// find(bytes, text, from): where ASCII text begins in up to 1024 bytes, or -1.
JSValue findText(VM&, const JSValue* a)
{
    JSTypedArray* const t = bytesOf(a[0]);
    const StringView in = fewChars(a[1]);
    std::uint8_t what[kFew];
    if (!t || t->length > 1024 || in.empty() || !upTo(a[2], t->length) || !narrow(in, what))
        return JSValue::undefined();
    const std::uint8_t *at = t->data + a[2].asInt32(), *const end = t->data + t->length;
    while (std::size_t(end - at) >= in.size()) {
        at = static_cast<const std::uint8_t*>(std::memchr(at, what[0], std::size_t(end - at) - in.size() + 1));
        if (!at)
            break;
        if (!std::memcmp(at, what, in.size()))
            return JSValue::int32(std::int32_t(at - t->data));
        ++at;
    }
    return JSValue::int32(-1);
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
            if (k->kind == detail::CellKind::Symbol)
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
            if (k->kind == detail::CellKind::Symbol && (hidden || (attrs & attr::kEnumerable)) && !static_cast<ecmascript::SymbolCell*>(k)->isPrivate)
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
    JSValue a[4];
    for (std::uint32_t i = 0; i < 4; ++i)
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
    add<textOfBytes, 3>(vm, o, "text");
    add<findText, 3>(vm, o, "find");
    return toJSValue(o);
}

JSValue newKindFunctions(VM& vm)
{
    JSObject* const o = vm.newObject(vm.protos.object);
    add<kindOf, 1>(vm, o, "kind");
    add<restOf, 1>(vm, o, "rest");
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
