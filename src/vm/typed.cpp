// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

#include "script/internal/vm/typed.hpp"
#include "script/internal/vm/convert.hpp"

namespace script {
namespace internal {
namespace vm {

JSValue typedGet(VM& vm, const JSTypedArray* t, std::uint32_t i)
{
    const std::uint8_t* p = t->data + std::size_t(i) * kElemSize[std::size_t(t->kind)];
    if (!isBigKind(t->kind))
        return loadNumber(t->kind, p);
    std::int64_t v;
    std::memcpy(&v, p, 8);
    return bigintFromInt64(vm, v, t->kind == ElemKind::BigUint64);
}

void typedValues(const JSTypedArray* t, std::uint32_t from, std::uint32_t n, JSValue* out) noexcept
{
    const auto all = [&](auto kind) {
        constexpr std::size_t kSize = kElemSize[std::size_t(decltype(kind)::value)];
        const std::uint8_t* const p = t->data + std::size_t(from) * kSize;
        for (std::uint32_t i = 0; i < n; ++i)
            out[i] = loadNumber(decltype(kind)::value, p + i * kSize);
    };
    switch (t->kind) {
        case ElemKind::Int8: return all(std::integral_constant<ElemKind, ElemKind::Int8>());
        case ElemKind::Uint8:
        case ElemKind::Uint8Clamped: return all(std::integral_constant<ElemKind, ElemKind::Uint8>());
        case ElemKind::Int16: return all(std::integral_constant<ElemKind, ElemKind::Int16>());
        case ElemKind::Uint16: return all(std::integral_constant<ElemKind, ElemKind::Uint16>());
        case ElemKind::Int32: return all(std::integral_constant<ElemKind, ElemKind::Int32>());
        case ElemKind::Uint32: return all(std::integral_constant<ElemKind, ElemKind::Uint32>());
        case ElemKind::Float32: return all(std::integral_constant<ElemKind, ElemKind::Float32>());
        case ElemKind::Float64: return all(std::integral_constant<ElemKind, ElemKind::Float64>());
        default: return all(std::integral_constant<ElemKind, ElemKind::Float16>());
    }
}

bool typedConvert(VM& vm, ElemKind kind, JSValue v, JSValue* out)
{
    if (isBigKind(kind)) {
        // ToBigInt: a BigInt, or a boolean or string that makes one.
        JSValue prim = toPrimitive(vm, v, false);
        if (prim.isException())
            return false;
        if (isBigInt(prim)) {
            *out = prim;
            return true;
        }
        if (prim.isBool()) {
            *out = bigintFromInt64(vm, prim == JSValue::boolean(true) ? 1 : 0, false);
            release(prim);
            return true;
        }
        if (isString(prim)) {
            bool ok;
            JSValue big = bigintFromText(vm, asString(prim)->text(), &ok);
            release(prim);
            if (!ok) {
                if (big.isException())
                    return false;
                vm.throwError(ErrorCode::SyntaxError, "Cannot convert a string to a BigInt");
                return false;
            }
            *out = big;
            return true;
        }
        release(prim);
        vm.throwError(ErrorCode::TypeError, "Cannot convert " + describe(vm, v) + " to a BigInt");
        return false;
    }
    double d;
    if (!toNumber(vm, v, &d))
        return false;
    *out = JSValue::boxNumber(d);
    return true;
}

bool typedSet(VM& vm, JSTypedArray* t, double index, JSValue v)
{
    JSValue prim;
    if (!typedConvert(vm, t->kind, v, &prim))
        return false;
    if (validTypedIndex(t, index)) {
        if (isBigKind(t->kind)) {
            const std::uint64_t bits = bigintLow64(prim);
            std::memcpy(t->data + std::size_t(index) * 8, &bits, 8);
        } else {
            storeNumber(t->kind, t->data + std::size_t(index) * kElemSize[std::size_t(t->kind)], prim.asNumber());
        }
    }
    release(prim);
    return true;
}

namespace {

/// Elements of `T` as `N`s, and back.
template <class T, class N>
void readAs(const std::uint8_t* p, N* to, std::size_t n) noexcept
{
    for (std::size_t i = 0; i < n; ++i) {
        T v;
        std::memcpy(&v, p + i * sizeof(T), sizeof(T));
        to[i] = N(v);
    }
}
template <class T, class N>
void writeAs(const N* from, std::uint8_t* p, std::size_t n) noexcept
{
    for (std::size_t i = 0; i < n; ++i) {
        const T v = T(from[i]);
        std::memcpy(p + i * sizeof(T), &v, sizeof(T));
    }
}
/// The integer kinds, modulo 2^32 as far as `N` is that.
template <class N>
void readInts(ElemKind kind, const std::uint8_t* p, N* to, std::size_t n) noexcept
{
    switch (kind) {
    case ElemKind::Int8: readAs<std::int8_t>(p, to, n); break;
    case ElemKind::Int16: readAs<std::int16_t>(p, to, n); break;
    case ElemKind::Uint16: readAs<std::uint16_t>(p, to, n); break;
    case ElemKind::Int32: readAs<std::int32_t>(p, to, n); break;
    case ElemKind::Uint32: readAs<std::uint32_t>(p, to, n); break;
    default: readAs<std::uint8_t>(p, to, n); break;
    }
}

}  // namespace

JSArray* numbersOf(VM& vm, const JSTypedArray* t)
{
    const std::uint32_t n = t->length, size = kElemSize[std::size_t(t->kind)];
    JSArray* const made = vm.newArray(vm.protos.array, 0, n);
    for (std::uint32_t i = 0; i < n; ++i)
        made->store[i] = loadNumber(t->kind, t->data + std::size_t(i) * size);
    made->length = n;
    made->repack();
    return made;
}

bool allNumbers(const JSArray* from) noexcept
{
    const std::uint32_t n = from->length;
    if (from->packed == n)
        return true;
    const std::uint64_t hole = from->nums() ? JSArray::kNumHole : kHole;
    for (std::uint32_t i = 0; i < n; ++i)
        if (from->store[i].bits == hole || (from->boxed() && !from->store[i].isNumber()))
            return false;
    return true;
}

void storeNumbers(ElemKind kind, std::uint8_t* target, const JSArray* from) noexcept
{
    const std::uint32_t n = from->length, size = kElemSize[std::size_t(kind)];
    if (from->nums() && kind == ElemKind::Float64) {
        if (n)
            std::memcpy(target, from->store, std::size_t(n) * 8);
        return;
    }
    const bool words = size == 4 && kind != ElemKind::Float32;
    for (std::uint32_t i = 0; i < n; ++i) {
        const JSValue v = from->nums() ? from->get(i) : from->store[i];
        if (v.isInt32() && words)
            reinterpret_cast<std::uint32_t*>(target)[i] = std::uint32_t(v.asInt32());
        else if (v.isInt32() && kind == ElemKind::Uint8)
            target[i] = std::uint8_t(v.asInt32());
        else
            storeNumber(kind, target + std::size_t(i) * size, v.asNumber());
    }
}

void convertElements(ElemKind from, const std::uint8_t* source, ElemKind to, std::uint8_t* target, std::size_t n) noexcept
{
    const std::size_t size = kElemSize[std::size_t(from)], out = kElemSize[std::size_t(to)];
    const auto wraps = [](ElemKind k) { return k == ElemKind::Int8 || k == ElemKind::Uint8 || (k >= ElemKind::Int16 && k <= ElemKind::Uint32); };
    const bool ints = wraps(from) || from == ElemKind::Uint8Clamped;
    if (from == to || (size == out && ((ints && wraps(to)) || isBigKind(from))) || (from == ElemKind::Uint8 && to == ElemKind::Uint8Clamped)) {
        if (n)
            std::memmove(target, source, n * size);
        return;
    }
    constexpr std::size_t kBlock = 256;
    for (std::size_t m; n; n -= m, source += m * size, target += m * out) {
        m = std::min(n, kBlock);
        if (ints && wraps(to)) {
            std::uint32_t words[kBlock];
            readInts(from, source, words, m);
            if (out == 1)
                writeAs<std::uint8_t>(words, target, m);
            else if (out == 2)
                writeAs<std::uint16_t>(words, target, m);
            else
                writeAs<std::uint32_t>(words, target, m);
            continue;
        }
        double numbers[kBlock];
        if (ints)
            readInts(from, source, numbers, m);
        else if (from == ElemKind::Float32)
            readAs<float>(source, numbers, m);
        else if (from == ElemKind::Float64)
            std::memcpy(numbers, source, m * 8);
        else
            for (std::size_t i = 0; i < m; ++i) {
                std::uint16_t half;
                std::memcpy(&half, source + 2 * i, 2);
                numbers[i] = halfToDouble(half);
            }
        if (to == ElemKind::Float64)
            std::memcpy(target, numbers, m * 8);
        else if (to == ElemKind::Float32)
            writeAs<float>(numbers, target, m);
        else
            for (std::size_t i = 0; i < m; ++i)
                storeNumber(to, target + i * out, numbers[i]);
    }
}

}  // namespace vm
}  // namespace internal
}  // namespace script
