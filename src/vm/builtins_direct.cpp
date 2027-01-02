// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The usual cases of built-in methods of strings and arrays, called straight from compiled code (`DirectNative`): the
// receiver and the arguments are as most programs give them, and no code of the program can run. An answer of 0 says
// that nothing happened: the native itself is called then, and it is the native that knows every rule and throws.
#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>

#include "builtins_util.hpp"
#include "parts.hpp"

#include "script/internal/vm/convert.hpp"
#include "script/internal/vm/image.hpp"
#include "script/internal/vm/jit.hpp"
#include "script/internal/vm/object.hpp"
#include "script/internal/vm/vm.hpp"

namespace script {
namespace internal {
namespace vm {

namespace bi {
namespace {

#define DIRECT(name) \
    extern "C" SCRIPT_JIT_ABI std::uint64_t name([[maybe_unused]] VM* vm, const JSValue* thisAndArgs, [[maybe_unused]] std::uint32_t argc) noexcept

/// A value the caller holds (the receiver itself) as an answer.
inline std::uint64_t sameValue(JSValue v) noexcept
{
    return v.bits;
}

/// The text of `v`, a string; null data when it is none, or a rope there is no memory to join.
inline StringView textOf(JSValue v) noexcept
{
    if (BASE_UNLIKELY(!isString(v)))
        return StringView();
    StringCell* const s = asString(v);
    if (s->bits & StringCell::kOutOfLine) {
        try {
            return s->text();
        } catch (...) {
            return StringView();
        }
    }
    return s->text();
}

// ------------------------------------------------------------------- strings ---

/// `slice` (0), `substring` (1) and `substr` (2) with int32 places.
template <int How>
inline std::uint64_t sliceString(VM& vm, const JSValue* a, std::uint32_t argc) noexcept
{
    return argc ? sliceOf<How>(vm, a[0], a[1], argc > 1 ? a[2] : JSValue::undefined()) : 0;
}

DIRECT(scriptVmStringSlice) { return sliceString<0>(*vm, thisAndArgs, argc); }
DIRECT(scriptVmStringSubstring) { return sliceString<1>(*vm, thisAndArgs, argc); }
DIRECT(scriptVmStringSubstr) { return sliceString<2>(*vm, thisAndArgs, argc); }

/// `sliceTest`.
template <int How>
static SCRIPT_JIT_ABI std::uint64_t sliceIs(std::uint64_t self, std::uint64_t first, std::uint64_t second, std::uint64_t text) noexcept
{
    const auto place = [](JSValue v) {
        if (BASE_LIKELY(!v.isDouble()))
            return v;
        const double d = v.asDouble();
        return JSValue::int32(d >= 2147483647.0 ? 2147483647 : d <= -2147483647.0 ? -2147483647 : d == d ? std::int32_t(d) : 0);
    };
    const JSValue whole = JSValue::raw(self);
    std::int64_t from, to;
    if (!sliceRange<How>(whole, place(JSValue::raw(first)), place(JSValue::raw(second)), &from, &to))
        return 0;
    const StringView is = textOf(JSValue::raw(text));
    if (!is.data())
        return 0;
    if (std::size_t(to - from) != is.size())
        return JSValue::boolean(false).bits;
    const StringView s = textOf(whole);
    if (!s.data())
        return 0;
    const Char* const units = s.data() + from;
    std::size_t k = 0;
    while (k < is.size() && units[k] == is[k])
        ++k;
    return JSValue::boolean(k == is.size()).bits;
}

/// `sliceAppend`: the units go from the one text to the end of the other, and the part is no string of its own.
template <int How>
static SCRIPT_JIT_ABI std::uint64_t appendSlice(VM* vm, std::uint64_t s, std::uint64_t self, std::uint64_t a, std::uint64_t b) noexcept
{
    JSValue to = JSValue::raw(s);
    const JSValue whole = JSValue::raw(self);
    std::int64_t from, end;
    try {
        if (isString(to) && !(asString(to)->isRope() && asString(to)->length > kJoinedToAppend) &&
            sliceRange<How>(whole, JSValue::raw(a), JSValue::raw(b), &from, &end) && !asString(whole)->isRope()) {
            if (from == end)
                return s;
            if (appendText(*vm, to, asString(whole)->text().substr(std::size_t(from), std::size_t(end - from))))
                return to.bits;
        }
        const std::uint64_t part = sliceOf<How>(*vm, whole, JSValue::raw(a), JSValue::raw(b));
        const JSValue sum = part ? add(*vm, to, JSValue::raw(part)) : JSValue::raw(0);
        if (!sum.isException())
            return sum.bits;
        vm->clearException();
    } catch (...) {
    }
    return 0;
}

/// `trim` (3), `trimStart` (1) and `trimEnd` (2) of a text whose ends are ASCII.
template <int Ends>
[[gnu::always_inline]] inline std::uint64_t trimString(VM& vm, const JSValue* a) noexcept
{
    const StringView s = textOf(a[0]);
    if (!s.data())
        return 0;
    // (The space, and tab to carriage return.)
    auto space = [](Char c) { return c <= u' ' && ((std::uint64_t(1) << 32 | std::uint64_t(0x1F) << 9) >> c & 1) != 0; };
    std::size_t from = 0, to = s.size();
    if (Ends & 1) {
        while (from < to && space(s[from]))
            ++from;
        if (from < to && s[from] >= 0xA0)
            return 0;
    }
    if (Ends & 2) {
        while (to > from && space(s[to - 1]))
            --to;
        if (to > from && s[to - 1] >= 0xA0)
            return 0;
    }
    try {
        return directResult(vm, partOf(vm, a[0], s, from, to - from));
    } catch (...) {
        return 0;
    }
}

DIRECT(scriptVmStringTrim) { (void)argc; return trimString<3>(*vm, thisAndArgs); }
DIRECT(scriptVmStringTrimStart) { (void)argc; return trimString<1>(*vm, thisAndArgs); }
DIRECT(scriptVmStringTrimEnd) { (void)argc; return trimString<2>(*vm, thisAndArgs); }

/// `toLowerCase` (`Lo` is `A`) and `toUpperCase` (`a`) of a short ASCII text.
template <Char Lo>
[[gnu::always_inline]] inline std::uint64_t caseOfString(VM& vm, const JSValue* a) noexcept
{
    const StringView s = textOf(a[0]);
    if (!s.data() || s.size() > ContextImpl::kInternedLength || vm.tearingDown)
        return 0;
    Char to[ContextImpl::kInternedLength];
    std::uint32_t all = 0, letters = 0;
    for (std::size_t i = 0; i < s.size(); ++i) {
        const Char c = s[i];
        const std::uint32_t letter = Char(c - Lo) <= 25;
        all |= c;
        letters |= letter;
        to[i] = Char(c ^ letter << 5);
    }
    if (all >= 0x80)
        return 0;
    if (!letters)
        return sameValue(a[0]);
    try {
        if (s.size() == 1)
            return directResult(vm, partOf(vm, a[0], StringView(to, 2), 0, 1));
        return directResult(vm, makeString(vm, StringView(to, s.size())));
    } catch (...) {
        return 0;
    }
}

DIRECT(scriptVmStringLower) { (void)argc; return caseOfString<u'A'>(*vm, thisAndArgs); }
DIRECT(scriptVmStringUpper) { (void)argc; return caseOfString<u'a'>(*vm, thisAndArgs); }

/// `s.concat(...)` of strings and other values that are no objects.
DIRECT(scriptVmStringConcat)
{
    if (!isString(thisAndArgs[0]))
        return 0;
    for (std::uint32_t i = 1; i <= argc; ++i)
        if (isObject(thisAndArgs[i]) || isSymbol(thisAndArgs[i]))
            return 0;
    try {
        const JSValue r = argc == 1 && isString(thisAndArgs[1]) ? concatStrings(*vm, thisAndArgs[0], thisAndArgs[1])
                                                                : concatAll(*vm, thisAndArgs, argc + 1);
        if (!r.isException())
            return directResult(*vm, r);
        vm->clearException();  // (too long: the native throws it)
    } catch (...) {
    }
    return 0;
}

/// `String.fromCharCode(a, b, ...)` of int32s.
DIRECT(scriptVmFromCharCode)
{
    if (argc < 2 || argc > ContextImpl::kInternedLength || vm->tearingDown)
        return 0;
    Char units[ContextImpl::kInternedLength];
    for (std::uint32_t i = 0; i < argc; ++i) {
        const JSValue v = thisAndArgs[1 + i];
        if (!v.isInt32())
            return 0;
        units[i] = Char(std::uint32_t(v.asInt32()));
    }
    if (argc == 2) {
        // (Written as one word: it is read as one, and that waits for two smaller writes to be over.)
        const std::uint32_t both = (std::uint32_t(thisAndArgs[1].asInt32()) & 0xFFFF) | std::uint32_t(thisAndArgs[2].asInt32()) << 16;
        std::memcpy(units, &both, sizeof both);
    }
    try {
        return directResult(*vm, JSValue::cell(vm->ctx.newString(StringView(units, argc))));  // (rarely a name: not looked up)
    } catch (...) {
        return 0;
    }
}

// -------------------------------------------------------------------- arrays ---

/// What `plainArray` needs to know of the prototypes, found again after something changed: whether it holds.
[[gnu::noinline]] bool lookAtArrays(VM& vm, JSValue v) noexcept
{
    try {
        return isObject(v) && arraySpeciesPlain(vm, v) && vm.arraySpeciesEpoch == vm.globalEpoch && vm.plainHoleStores();
    } catch (...) {
        return false;  // (no memory)
    }
}

/// `v` as an array that is only its elements: the shape arrays have with no names of their own, `Array.prototype` and
/// `Object.prototype` with nothing a hole could meet, Array's species as made, and elements that can change. Else null.
[[gnu::always_inline]] inline JSArray* plainArray(VM& vm, JSValue v) noexcept
{
    if (BASE_UNLIKELY(!isObject(v) || vm.arraySpeciesEpoch != vm.globalEpoch || !vm.holeCellPlain() ||
        static_cast<const JSArray*>(vm.protos.array)->length))
        if (!lookAtArrays(vm, v))
            return nullptr;
    JSObject* const o = asObject(v);
    if (BASE_UNLIKELY(o->h.shape != vm.arraySpeciesShape || o->cls() != ObjClass::Array || (o->h.flags & (cellflags::kFrozen | cellflags::kNotExtensible))))
        return nullptr;
    return static_cast<JSArray*>(o);
}

/// `v` as a list that is only read: also an array with names of its own, none of them an index or `constructor`, and the
/// arguments of a call as they were made. Else null.
const JSArray* listToRead(VM& vm, JSValue v) noexcept
{
    if (const JSArray* const a = plainArray(vm, v); BASE_LIKELY(a))
        return a;
    if (!isObject(v) || !hasElems(asObject(v)))
        return nullptr;
    try {
        auto* const a = static_cast<JSArray*>(asObject(v));
        const bool asMade = a->cls() == ObjClass::Arguments ? !a->shapeOf(vm)->count || a->h.shape == vm.argumentsCalleeShape : arraySpeciesPlain(vm, v);
        return asMade && vm.plainHoles(a) ? a : nullptr;
    } catch (...) {
        return nullptr;  // (no memory)
    }
}

/// An array that has all its elements, given to compiled code.
[[gnu::always_inline]] inline std::uint64_t handArray(VM& vm, JSArray* a)
{
    return directResult(vm, toJSValue(a));
}

/// Whether `v` can be an element of `a` as `a` is: any value of an array of values, an int32 of one of int32s, a number of
/// one of doubles.
inline bool fits(const JSArray* a, JSValue v) noexcept { return a->boxed() || (a->ints() ? v.isInt32() : v.isNumber()); }
/// What `store` holds for `v`, which fits; a count is taken of it.
inline JSValue stored(const JSArray* a, JSValue v) noexcept
{
    if (a->nums())
        return JSArray::rawOf(v);
    retain(v);
    return v;
}

/// The `count` elements of `a` from `from` on, holes as holes, in an array of their own.
[[gnu::always_inline]] inline JSArray* partOf(VM& vm, const JSArray* a, std::uint32_t from, std::uint32_t count)
{
    if (count > JSArray::kMostSmall) {
        JSArray* const out = vm.newArray(vm.protos.array, 0, count);
        out->appendRange(vm, a, from, count);
        return out;
    }
    // (Room for one more: a copy often gets it next, as in a list whose changes make a new one.)
    JSArray* const out = smallArray(vm, count, std::min((count + 2) & ~1u, JSArray::kMostSmall));
    copyElements(out->store, a->store + from, count);
    out->h.cls = a->boxed() ? std::uint8_t(ObjClass::Array) : a->h.cls;
    out->packed = a->boxed() && a->packed > from ? std::min(a->packed - from, count) : 0;
    return out;
}

DIRECT(scriptVmArraySlice)
{
    const JSArray* const a = listToRead(*vm, thisAndArgs[0]);
    if (!a || (argc > 0 && !thisAndArgs[1].isInt32() && !thisAndArgs[1].isUndefined()) ||
        (argc > 1 && !thisAndArgs[2].isInt32() && !thisAndArgs[2].isUndefined()))
        return 0;
    const std::int64_t n = a->length;
    const std::int64_t from = argc > 0 && thisAndArgs[1].isInt32() ? fromEnd(thisAndArgs[1].asInt32(), n) : 0;
    const std::int64_t to = argc > 1 && thisAndArgs[2].isInt32() ? fromEnd(thisAndArgs[2].asInt32(), n) : n;
    const std::uint32_t count = to > from ? std::uint32_t(to - from) : 0;
    try {
        return handArray(*vm, partOf(*vm, a, std::uint32_t(from), count));
    } catch (...) {
        return 0;
    }
}

extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmArrayRest(VM* vm, std::uint64_t list, std::uint32_t from) noexcept
{
    if (!isArray(JSValue::raw(list)))
        return 0;
    const auto* const a = static_cast<const JSArray*>(asObject(JSValue::raw(list)));
    const std::uint32_t n = a->length, at = std::min(from, n);
    // (A hole is what the prototypes have there.)
    if (!a->boxed() || a->packed < n)
        for (std::uint32_t i = at; i < n; ++i)
            if (a->holeAt(i))
                return 0;
    try {
        return toJSValue(partOf(*vm, a, at, n - at)).bits;
    } catch (...) {
        return 0;
    }
}

DIRECT(scriptVmArrayConcat)
{
    std::uint64_t room = 0;
    if (vm->concatSpreadEpoch != vm->globalEpoch)
        return 0;  // (the native looks at Symbol.isConcatSpreadable, and notes what it found)
    const JSArray* first = nullptr;
    bool alike = true, numbers = true;  // (all as the first array that is not empty holds them; all numbers)
    for (std::uint32_t i = 0; i <= argc; ++i) {
        const JSValue v = thisAndArgs[i];
        const JSArray* const a = !i || isObject(v) ? plainArray(*vm, v) : nullptr;
        if ((!i || isObject(v)) && (!a || a->h.shape != vm->concatSpreadShape))
            return 0;
        first = a && !room ? a : first;
        alike = alike && (a ? !a->length || a->h.cls == first->h.cls : fits(first, v));
        numbers = numbers && (a ? !a->boxed() || a->packed == a->length : v.isNumber());
        room += a ? a->length : 1;
    }
    if (room > (1u << 20))
        return 0;
    JSArray* out = nullptr;
    try {
        if (alike && room <= JSArray::kMostSmall) {
            // A few elements: moved as they are.
            out = smallArray(*vm, std::uint32_t(room));
            out->h.cls = first->h.cls;
            JSValue* to = out->store;
            for (std::uint32_t i = 0; i <= argc; ++i) {
                const JSValue v = thisAndArgs[i];
                if (!isObject(v)) {
                    *to++ = stored(first, v);
                    continue;
                }
                const auto* const a = static_cast<const JSArray*>(asObject(v));
                for (std::uint32_t k = 0; k < a->length; ++k)
                    *to++ = a->store[k];
            }
            out->packed = numbers && first->boxed() ? out->length : 0;
            return handArray(*vm, out);
        }
        if (room <= JSArray::kMostSmall) {
            out = smallArray(*vm, std::uint32_t(room));
            out->length = 0;
        } else {
            out = vm->newArray(vm->protos.array, 0, std::uint32_t(room));
        }
        for (std::uint32_t i = 0; i <= argc; ++i) {
            const JSValue v = thisAndArgs[i];
            if (isObject(v)) {
                const auto* const a = static_cast<const JSArray*>(asObject(v));
                if (out->boxed() && a->boxed()) {  // (there is room)
                    copyElements(out->store + out->length, a->store, a->length);
                    if (out->packed == out->length)
                        out->packed += a->packed;
                    out->length += a->length;
                } else {
                    out->appendRange(*vm, a, 0, a->length);
                }
            } else {
                retain(v);
                out->append(*vm, v);
            }
        }
        return handArray(*vm, out);
    } catch (...) {
        if (out)
            release(toJSValue(out));
        return 0;
    }
}

DIRECT(scriptVmArraySplice)
{
    JSArray* const a = plainArray(*vm, thisAndArgs[0]);
    if (!a || !argc || !thisAndArgs[1].isInt32() || (argc > 1 && !thisAndArgs[2].isInt32()))
        return 0;
    const std::int64_t n = a->length;
    const std::uint32_t start = std::uint32_t(fromEnd(thisAndArgs[1].asInt32(), n));
    const std::int64_t most = n - start, asked = argc > 1 ? thisAndArgs[2].asInt32() : most;
    const std::uint32_t count = std::uint32_t(asked < 0 ? 0 : asked < most ? asked : most);
    const std::uint32_t inserted = argc > 2 ? argc - 2 : 0;
    const JSValue* const given = thisAndArgs + 3;
    for (std::uint32_t i = 0; i < inserted; ++i)
        if (!fits(a, given[i]))
            return 0;
    JSArray* out = nullptr;
    try {
        out = vm->newArray(vm->protos.array, 0, count);
        if (inserted > count)
            a->reserve(*vm, a->length + (inserted - count));
    } catch (...) {
        if (out)
            release(toJSValue(out));
        return 0;
    }
    // Nothing fails from here. The removed elements move, with their counts.
    JSValue* const at = a->store + start;
    std::uint32_t packed = 0;
    std::memcpy(out->store, at, 8u * std::size_t(count));
    out->h.cls = a->h.cls;
    out->length = count;
    if (a->boxed()) {
        if (start + std::uint64_t(count) <= a->packed)
            out->packed = count;
        else
            out->repack();
        // What was known to be numbers is so after the change, moved with its elements.
        packed = a->packed >= start + std::uint64_t(count) && std::all_of(given, given + inserted, [](JSValue v) { return v.isNumber(); })
                     ? a->packed - count + inserted
                     : std::min(a->packed, start);
    }
    for (std::uint32_t i = 0; i < std::min(count, inserted); ++i)
        at[i] = stored(a, given[i]);
    if (inserted < count) {
        a->closeGap(*vm, start + inserted, count - inserted);
    } else if (inserted > count) {
        a->insertGap(*vm, start + count, inserted - count);
        for (std::uint32_t i = count; i < inserted; ++i)
            a->store[start + i] = stored(a, given[i]);
    }
    if (a->boxed()) {
        a->packed = packed;
        a->repack(packed);
        if (inserted)
            vm->writeBarrier(a);
    }
    if (inserted < count)
        a->shrinkIfIdle(*vm, std::uint32_t(n));
    try {
        return handArray(*vm, out);
    } catch (...) {
        return directResult(*vm, toJSValue(out));  // (no memory to note the site)
    }
}

DIRECT(scriptVmArrayShift)
{
    (void)argc;
    JSArray* const a = plainArray(*vm, thisAndArgs[0]);
    if (!a)
        return 0;
    if (!a->length)
        return JSValue::undefined().bits;
    const JSValue v = a->get(0);  // (its count goes with it)
    if (const std::uint32_t old = a->length; a->store == a->small && old <= JSArray::kSmall + 1) {
        for (std::uint32_t i = 1; i < old; ++i)
            a->store[i - 1] = a->store[i];
        a->length = old - 1;
    } else {
        a->closeGap(*vm, 0, 1);
        if (!a->length)
            a->shrinkIfIdle(*vm);
    }
    if (a->packed)
        --a->packed;
    return v.isHole() ? JSValue::undefined().bits : directResult(*vm, v);
}

/// `a.at(i)` of an array's own element.
DIRECT(scriptVmArrayAt)
{
    if (argc < 1 || !thisAndArgs[1].isInt32() || !isArray(thisAndArgs[0]))
        return 0;
    const JSArray* const a = static_cast<JSArray*>(asObject(thisAndArgs[0]));
    const std::int64_t n = a->length, i = thisAndArgs[1].asInt32(), at = i < 0 ? n + i : i;
    if (at < 0 || at >= n)
        return JSValue::undefined().bits;
    const JSValue v = a->get(std::uint32_t(at));
    return v.isHole() ? 0 : sameValue(v);
}

/// `text.at(i)`.
DIRECT(scriptVmStringAt)
{
    if (argc < 1 || !thisAndArgs[1].isInt32() || !isString(thisAndArgs[0]))
        return 0;
    const std::int64_t n = asString(thisAndArgs[0])->length, i = thisAndArgs[1].asInt32(), at = i < 0 ? n + i : i;
    if (at < 0 || at >= n)
        return JSValue::undefined().bits;
    try {
        return directResult(*vm, makeString(*vm, asString(thisAndArgs[0])->text().substr(std::size_t(at), 1)));
    } catch (...) {
        return 0;
    }
}

DIRECT(scriptVmArrayUnshift)
{
    JSArray* const a = plainArray(*vm, thisAndArgs[0]);
    if (!a || !argc || a->length > 0x7FFFFFFFu - argc)
        return 0;
    for (std::uint32_t i = 0; i < argc; ++i)
        if (!fits(a, thisAndArgs[1 + i]))
            return 0;
    // (One before a few in the cell: they move up here. Or into the room at the front.)
    const std::uint32_t n = a->length;
    const bool few = a->store == a->small && n < a->capacity && n <= JSArray::kSmall;
    if (argc == 1 && (few || (a->ownsElems() && a->front()))) {
        if (few) {
            for (std::uint32_t i = n; i; --i)
                a->store[i] = a->store[i - 1];
        } else {
            a->moveStart(-1);
        }
        a->store[0] = stored(a, thisAndArgs[1]);
        a->length = n + 1;
        a->packed = a->boxed() && thisAndArgs[1].isNumber() ? a->packed + 1 : 0;
        if (thisAndArgs[1].isCell())
            vm->writeBarrier(a);
        return JSValue::int32(std::int32_t(n + 1)).bits;
    }
    try {
        a->insertGap(*vm, 0, argc);
    } catch (...) {
        return 0;
    }
    for (std::uint32_t i = 0; i < argc; ++i)
        a->store[i] = stored(a, thisAndArgs[1 + i]);
    if (a->boxed()) {
        a->repack();
        if (a->packed < a->length)
            vm->writeBarrier(a);
    }
    return JSValue::int32(std::int32_t(a->length)).bits;
}

/// `push` of any number of values (one is mostly stored by compiled code itself).
DIRECT(scriptVmArrayPush)
{
    JSArray* const a = plainArray(*vm, thisAndArgs[0]);
    if (!a || a->length > 0x7FFFFFFFu - argc)
        return 0;
    for (std::uint32_t i = 0; i < argc; ++i)
        if (!fits(a, thisAndArgs[1 + i]))
            return 0;
    try {
        a->reserve(*vm, a->length + argc);
    } catch (...) {
        return 0;
    }
    for (std::uint32_t i = 0; i < argc; ++i) {
        const JSValue v = thisAndArgs[1 + i];
        a->store[a->length++] = stored(a, v);
        if (a->boxed())
            a->noteStore(a->length - 1, v);
    }
    return JSValue::int32(std::int32_t(a->length)).bits;
}

DIRECT(scriptVmArrayReverse)
{
    (void)argc;
    JSArray* const a = plainArray(*vm, thisAndArgs[0]);
    if (!a)
        return 0;
    std::reverse(a->store, a->store + a->length);
    if (a->boxed() && a->packed != a->length) {
        a->packed = 0;
        a->repack();
    }
    return sameValue(thisAndArgs[0]);
}

/// `fill(v)` of the whole array, whose kind goes by `v` when it holds no cells.
DIRECT(scriptVmArrayFill)
{
    JSArray* const a = plainArray(*vm, thisAndArgs[0]);
    if (!a || argc != 1)
        return 0;
    const JSValue v = thisAndArgs[1];
    const std::uint32_t n = a->length;
    if (a->boxed() && a->packed < n) {
        a->repack(a->packed);
        if (a->packed < n)
            return 0;
    }
    if (!n)
        return sameValue(thisAndArgs[0]);
    if (!fits(a, v)) {
        a->h.cls = std::uint8_t(v.isNumber() ? ObjClass::NumArray : ObjClass::Array);
        vm->noteKindChange(a, v.isNumber() ? elemprof::kNumArray : elemprof::kArray);
    }
    if (v.isCell()) {
        detail::cellCount(v.asCell()) += n;
        vm->writeBarrier(a);
    }
    std::fill_n(a->store, n, a->nums() ? JSArray::rawOf(v) : v);
    if (a->boxed())
        a->packed = v.isNumber() ? n : 0;
    return sameValue(thisAndArgs[0]);
}

// ----------------------------------------------------------------- numbers ---

/// `Math.max` and `Math.min` of numbers, none of them NaN.
template <bool Max>
std::uint64_t SCRIPT_JIT_ABI mostOf(VM*, const JSValue* thisAndArgs, std::uint32_t argc) noexcept
{
    double result = Max ? -HUGE_VAL : HUGE_VAL;
    for (std::uint32_t i = 1; i <= argc; ++i) {
        if (!thisAndArgs[i].isNumber())
            return 0;
        const double d = thisAndArgs[i].asNumber();
        if (d != d)
            return 0;
        if (Max ? d > result || (d == result && !std::signbit(d)) : d < result || (d == result && std::signbit(d)))
            result = d;
    }
    return JSValue::boxNumber(result).bits;
}

// ----------------------------------------------------------------- functions ---

/// `f.apply(that, list)` of a native `f` with a direct way in and a short plain list.
DIRECT(scriptVmFunctionApply)
{
    static constexpr std::uint32_t kMost = 8;
    if (argc != 2 || !isFunction(thisAndArgs[0]) || !(static_cast<JSFunction*>(asObject(thisAndArgs[0]))->flags & JSFunction::kNative))
        return 0;
    auto* const f = static_cast<JSFunction*>(asObject(thisAndArgs[0]));
    const DirectNative direct = f->rare() && !otherRealm(*vm, f) ? f->rare()->direct : nullptr;
    if (!direct)
        return 0;
    const JSArray* const list = plainArray(*vm, thisAndArgs[2]);
    if (!list || list->length > kMost || thisAndArgs[1] == thisAndArgs[2])
        return 0;
    // (The list holds the arguments: nothing runs that could change it.)
    JSValue window[1 + kMost];
    window[0] = thisAndArgs[1];
    for (std::uint32_t i = 0; i < list->length; ++i) {
        window[1 + i] = list->get(i);
        if (window[1 + i].isHole())
            return 0;
    }
    return direct(vm, window, list->length);
}

/// `o.hasOwnProperty(name)` where the names of `o` are all in its shape or its dictionary, or `name` is an array's index.
DIRECT(scriptVmHasOwnProperty)
{
    if (!argc || !isObject(thisAndArgs[0]))
        return 0;
    JSObject* const o = asObject(thisAndArgs[0]);
    const JSValue name = thisAndArgs[1];
    if (hasElems(o)) {
        const auto* const a = static_cast<const JSArray*>(o);
        std::uint32_t at = name.isInt32() ? std::uint32_t(name.asInt32()) : ~0u;
        if (isString(name) && (asString(name)->isRope() || !arrayIndexOf(name.asCell(), &at)))
            return 0;
        return at < a->length && !a->holeAt(at) ? JSValue::boolean(true).bits : 0;
    }
    return scriptVmSsaHasOwn(vm, thisAndArgs[0].bits, name.bits);
}

/// `Object.keys(o)` of a plain object whose names are all in its shape.
DIRECT(scriptVmObjectKeys)
{
    if (!argc || !isObject(thisAndArgs[1]))
        return 0;
    JSObject* const o = asObject(thisAndArgs[1]);
    const std::uint32_t shape = o->h.shape;
    VM::ShapeKeys& k = vm->shapeKeys[shape % std::size(vm->shapeKeys)];
    if (o->cls() != ObjClass::Plain || (k.shape != shape && k.missed != shape)) {
        k.missed = shape;
        return 0;
    }
    try {
        if (k.shape != shape) {
            if (o->shapeOf(*vm)->flags & (Shape::kDictionary | Shape::kIndexNames))
                return 0;
            const JSValue names = objectKeysNative()(*vm, JSValue::undefined(), thisAndArgs + 1, 1, nullptr);
            if (names.isException()) {
                vm->clearException();
                return 0;
            }
            k.names = static_cast<JSArray*>(asObject(names));
            k.shape = shape;
        }
        const std::uint32_t n = k.names->length;
        if (n > JSArray::kMostSmall) {
            JSArray* const out = vm->newArray(vm->protos.array, 0, n);
            out->fillFresh(k.names->store, n);
            return handArray(*vm, out);
        }
        JSArray* const out = smallArray(*vm, n);
        copyElements(out->store, k.names->store, n);
        return handArray(*vm, out);
    } catch (...) {
        return 0;
    }
}

/// `Object.prototype.isPrototypeOf` of objects, none of which answers for its prototype itself.
DIRECT(scriptVmIsPrototypeOf)
{
    if (!argc || !isObject(thisAndArgs[0]) || !isObject(thisAndArgs[1]))
        return 0;
    const JSObject* const wanted = asObject(thisAndArgs[0]);
    for (JSObject* o = asObject(thisAndArgs[1]); o;) {
        if (proxyOf(o) || o->cls() == ObjClass::Arguments)
            return 0;
        o = o->proto(*vm);
        if (o == wanted)
            return JSValue::boolean(true).bits;
    }
    return JSValue::boolean(false).bits;
}

/// `Object.getOwnPropertyNames(o)` and `Reflect.ownKeys(o)` of a plain object: `Object.keys` where that has all the names.
DIRECT(scriptVmOwnNames)
{
    if (!argc || !isObject(thisAndArgs[1]) || asObject(thisAndArgs[1])->cls() != ObjClass::Plain)
        return 0;
    JSObject* const o = asObject(thisAndArgs[1]);
    const VM::ShapeKeys& k = vm->shapeKeys[o->h.shape % std::size(vm->shapeKeys)];
    return k.shape == o->h.shape && k.names->length == o->shapeOf(*vm)->count ? scriptVmObjectKeys(vm, thisAndArgs, argc) : 0;
}

/// `Object.prototype.toString`.
DIRECT(scriptVmObjectToString)
{
    try {
        const JSValue text = objectText(*vm, thisAndArgs[0]);
        return text.isHole() ? 0 : text.bits;
    } catch (...) {
        return 0;
    }
}

/// `Array.from(x)` of a Map, a Set or an iterator of one.
DIRECT(scriptVmArrayFrom)
{
    if (argc != 1 || thisAndArgs[0].bits != vm->arrayConstructor.bits || !isObject(thisAndArgs[1]))
        return 0;
    const ObjClass cls = asObject(thisAndArgs[1])->cls();
    if (cls != ObjClass::Iterator && cls != ObjClass::Map && cls != ObjClass::Set)
        return 0;
    try {
        JSArray* const made = arrayOfTable(*vm, thisAndArgs[1]);
        return made ? handArray(*vm, made) : 0;
    } catch (...) {
        return 0;
    }
}

/// `Object.getPrototypeOf(o)`.
DIRECT(scriptVmGetPrototypeOf)
{
    return argc < 1 ? 0 : scriptVmReflect(vm, thisAndArgs[1].bits, JSValue::undefined().bits, 16);
}

/// Whether `v` is a plain object and `key` a name.
inline bool plainAndName(JSValue v, JSValue key) noexcept
{
    return isObject(v) && asObject(v)->cls() == ObjClass::Plain && (isSymbol(key) || (isString(key) && asString(key)->interned));
}

/// `Object.getOwnPropertyDescriptor(o, name)` once a whole descriptor has been made (`VM::descriptorShapes`).
DIRECT(scriptVmGetOwnDescriptor)
{
    if (argc != 2 || !plainAndName(thisAndArgs[1], thisAndArgs[2]))
        return 0;
    std::uint8_t attrs = 0;
    const JSValue* const slot = asObject(thisAndArgs[1])->findOwn(*vm, thisAndArgs[2].asCell(), &attrs);
    if (!slot)
        return JSValue::undefined().bits;
    const bool accessor = (attrs & attr::kAccessor) != 0;
    if (!vm->descriptorShapes[accessor])
        return 0;
    try {
        JSObject* const r = vm->newObject(vm->protos.object, 5);
        const auto* const pair = accessor ? reinterpret_cast<const GetterSetter*>(slot->asCell()) : nullptr;
        const JSValue all[] = {accessor ? pair->getter : *slot, accessor ? pair->setter : JSValue::boolean((attrs & attr::kWritable) != 0),
                               JSValue::boolean((attrs & attr::kEnumerable) != 0), JSValue::boolean((attrs & attr::kConfigurable) != 0), JSValue::undefined()};
        for (unsigned k = 0; k < 5; ++k) {
            retain(all[k]);
            r->inl()[k] = all[k];
        }
        r->h.shape = vm->descriptorShapes[accessor];
        return directResult(*vm, toJSValue(r));
    } catch (...) {
        return 0;
    }
}

/// `Object.defineProperty(f, "name", { value: text, configurable: true })` of a function whose properties are not made yet, as bundlers
/// have it for each function whose name is to stay: the name that it gets once they are. Whether it was that.
bool nameUnmade(VM* vm, const JSValue* thisAndArgs) noexcept
{
    if (!isFunction(thisAndArgs[1]) || thisAndArgs[2].bits != JSValue::cell(vm->atoms.name).bits || !isObject(thisAndArgs[3]))
        return false;
    auto* const f = static_cast<JSFunction*>(asObject(thisAndArgs[1]));
    if (!(f->flags & JSFunction::kLazyProps) || (f->flags & JSFunction::kNative))
        return false;
    try {
        JSObject* const d = asObject(thisAndArgs[3]);
        const VM::DescriptorSlots* const at = vm->descriptorSlotsOf(d);
        if (!at || at->at[4] >= 0 || at->at[5] >= 0)
            return false;
        // (What is not given stays as it is: it can be configured, and no more.)
        const auto given = [&](unsigned k, JSValue other) { return at->at[k] >= 0 ? *d->slotAt(std::uint32_t(at->at[k])) : other; };
        const JSValue text = given(2, JSValue::undefined());
        if (!isString(text) || toBoolean(given(0, JSValue::boolean(false))) || !toBoolean(given(1, JSValue::boolean(true))) ||
            toBoolean(given(3, JSValue::boolean(false))))
            return false;
        readImageName(*vm, f->code);
        const Rare* const r = f->rare();
        if (text.asCell() != (r && r->fnName ? r->fnName : f->code->name)) {
            const Key name = vm->internKey(asString(text)->text());
            f->leafRareOf(*vm).fnName = name;
        }
    } catch (...) {
        return false;
    }
    return true;
}

/// `Object.defineProperty(o, name, { ... })` of a plain object that has no such property yet; whether it was done.
bool defineNew(VM* vm, const JSValue* thisAndArgs, std::uint32_t argc) noexcept
{
    if (argc == 3 && nameUnmade(vm, thisAndArgs))
        return true;
    if (argc != 3 || !plainAndName(thisAndArgs[1], thisAndArgs[2]) || !isObject(thisAndArgs[3]))
        return false;
    JSObject* const o = asObject(thisAndArgs[1]);
    const Key key = thisAndArgs[2].asCell();
    if ((o->h.flags & cellflags::kNotExtensible) || vm->isGlobal(o))
        return false;
    JSValue all[6];  // enumerable, configurable, value, writable, get, set
    bool has[6];
    try {
        JSObject* const d = asObject(thisAndArgs[3]);
        const VM::DescriptorSlots* const at = vm->descriptorSlotsOf(d);
        if (!at)
            return false;
        // (The shape that the last such object got: alive, it is of this name after that shape.)
        const std::uint32_t from = o->h.shape;
        std::uint32_t& hit = vm->defineHits[(from ^ reinterpret_cast<std::uintptr_t>(key) >> 4) % std::size(vm->defineHits)];
        const auto known = [&]() -> const Shape* {
            const Shape* const next = hit && !o->isProto() ? vm->shapeById(hit) : nullptr;
            return next && next->id == hit && next->key == key && next->parent && next->parent->id == from ? next : nullptr;
        };
        if (!known() && o->findOwn(*vm, key))
            return false;
        for (unsigned k = 0; k < 6; ++k) {
            has[k] = at->at[k] >= 0;
            all[k] = has[k] ? *d->slotAt(std::uint32_t(at->at[k])) : JSValue::undefined();
        }
        const bool accessor = has[4] || has[5];
        if (accessor && (has[2] || has[3] || !(all[4].isUndefined() || isFunction(all[4])) || !(all[5].isUndefined() || isFunction(all[5]))))
            return false;
        std::uint8_t attrs = (toBoolean(all[0]) ? attr::kEnumerable : 0) | (toBoolean(all[1]) ? attr::kConfigurable : 0);
        JSValue value = all[2];
        if (accessor) {
            attrs |= attr::kAccessor;
            retain(all[4]);
            retain(all[5]);
            value = JSValue::cell(reinterpret_cast<CellPtr>(vm->newGetterSetter(all[4], all[5])));
        } else {
            if (toBoolean(all[3]))
                attrs |= attr::kWritable;
            retain(value);
        }
        if (const Shape* const next = known(); next && next->attrs == attrs && next->count <= o->h.aux) {
            *o->slotAt(next->count - 1) = value;
            o->h.shape = hit;
            if (value.isCell())
                vm->writeBarrier(o);
            return true;
        }
        o->addProperty(*vm, key, value, attrs);
        if (!o->isProto() && !o->isDictionary(*vm) && key != vm->atoms.symHasInstance)
            hit = o->h.shape;
    } catch (...) {
        return false;
    }
    return true;
}

DIRECT(scriptVmDefineProperty)
{
    return defineNew(vm, thisAndArgs, argc) ? sameValue(thisAndArgs[1]) : 0;
}
DIRECT(scriptVmReflectDefineProperty) { return defineNew(vm, thisAndArgs, argc) ? JSValue::boolean(true).bits : 0; }

/// `f.toString()` of the native function whose text was asked for last.
/// `f.bind(...)` of a function of the usual prototype whose properties nobody has touched, once its name has been bound.
DIRECT(scriptVmFunctionBind)
{
    if (!isFunction(thisAndArgs[0]) || asObject(thisAndArgs[0])->cls() != ObjClass::Function)
        return 0;
    auto* const f = static_cast<JSFunction*>(asObject(thisAndArgs[0]));
    if ((f->flags & (JSFunction::kLazyProps | JSFunction::kNative)) != JSFunction::kLazyProps || f->proto(*vm) != vm->protos.function)
        return 0;
    const Rare* const r = f->rare();
    const Key given = r && r->fnName ? r->fnName : f->code->name;
    if (!given)
        return 0;
    const VM::BoundName* known = vm->boundNamesAt(given);
    if (known->of != given && (++known)->of != given)
        return 0;
    const std::uint32_t bound = argc > 1 ? argc - 1 : 0, own = f->code->length;
    const JSValue none = JSValue::undefined();
    try {
        return directResult(*vm, toJSValue(vm->newBoundFunction(f, argc ? thisAndArgs + 1 : &none, bound, known->name, own > bound ? own - bound : 0)));
    } catch (...) {
        return 0;
    }
}

DIRECT(scriptVmFunctionToString)
{
    return isObject(thisAndArgs[0]) && asObject(thisAndArgs[0]) == vm->textFunction ? sameValue(vm->functionText) : 0;
}

}  // namespace

void installDirect(VM& vm)
{
    auto give = [&](JSObject* o, const char* name, DirectNative fn) {
        const Key key = vm.internKey(std::string_view(name));
        const JSValue* const slot = o->findOwn(vm, key);
        detail::decRef(key);
        if (slot && isFunction(*slot))
            static_cast<JSFunction*>(asObject(*slot))->rare()->direct = fn;
    };
    JSObject* const sp = vm.protos.string;
    give(sp, "slice", scriptVmStringSlice);
    give(sp, "substring", scriptVmStringSubstring);
    give(sp, "substr", scriptVmStringSubstr);
    give(sp, "trim", scriptVmStringTrim);
    give(sp, "trimStart", scriptVmStringTrimStart);
    give(sp, "trimEnd", scriptVmStringTrimEnd);
    give(sp, "toLowerCase", scriptVmStringLower);
    give(sp, "toUpperCase", scriptVmStringUpper);
    give(sp, "concat", scriptVmStringConcat);
    give(sp, "at", scriptVmStringAt);
    JSObject* const ap = vm.protos.array;
    give(ap, "slice", scriptVmArraySlice);
    give(ap, "at", scriptVmArrayAt);
    give(ap, "concat", scriptVmArrayConcat);
    give(ap, "splice", scriptVmArraySplice);
    give(ap, "shift", scriptVmArrayShift);
    give(ap, "unshift", scriptVmArrayUnshift);
    give(ap, "push", scriptVmArrayPush);
    give(ap, "reverse", scriptVmArrayReverse);
    give(ap, "fill", scriptVmArrayFill);
    give(vm.protos.object, "hasOwnProperty", scriptVmHasOwnProperty);
    give(vm.protos.object, "toString", scriptVmObjectToString);
    give(vm.protos.object, "isPrototypeOf", scriptVmIsPrototypeOf);
    give(vm.protos.function, "apply", scriptVmFunctionApply);
    const JSValue* const ctor = sp->findOwn(vm, vm.atoms.constructor);
    if (ctor && isObject(*ctor))
        give(asObject(*ctor), "fromCharCode", scriptVmFromCharCode);
    const JSValue* const object = vm.protos.object->findOwn(vm, vm.atoms.constructor);
    if (object && isObject(*object)) {
        give(asObject(*object), "keys", scriptVmObjectKeys);
        give(asObject(*object), "getOwnPropertyNames", scriptVmOwnNames);
        give(asObject(*object), "getPrototypeOf", scriptVmGetPrototypeOf);
        give(asObject(*object), "getOwnPropertyDescriptor", scriptVmGetOwnDescriptor);
        give(asObject(*object), "defineProperty", scriptVmDefineProperty);
    }
    const Key math = vm.internKey(std::string_view("Math"));
    if (const JSValue* const slot = vm.global->findOwn(vm, math); slot && isObject(*slot)) {
        give(asObject(*slot), "max", mostOf<true>);
        give(asObject(*slot), "min", mostOf<false>);
    }
    detail::decRef(math);
    const Key reflect = vm.internKey(std::string_view("Reflect"));
    if (const JSValue* const slot = vm.global->findOwn(vm, reflect); slot && isObject(*slot)) {
        give(asObject(*slot), "getOwnPropertyDescriptor", scriptVmGetOwnDescriptor);
        give(asObject(*slot), "defineProperty", scriptVmReflectDefineProperty);
        give(asObject(*slot), "ownKeys", scriptVmOwnNames);
    }
    detail::decRef(reflect);
    give(asObject(vm.arrayConstructor), "from", scriptVmArrayFrom);
    give(vm.protos.function, "toString", scriptVmFunctionToString);
    give(vm.protos.function, "bind", scriptVmFunctionBind);
}

}  // namespace bi

SliceAppend* sliceAppend(unsigned how) noexcept { return how == 0 ? &bi::appendSlice<0> : how == 1 ? &bi::appendSlice<1> : &bi::appendSlice<2>; }
SliceTest* sliceTest(unsigned how) noexcept { return how == 0 ? &bi::sliceIs<0> : how == 1 ? &bi::sliceIs<1> : &bi::sliceIs<2>; }

}  // namespace vm
}  // namespace internal
}  // namespace script
