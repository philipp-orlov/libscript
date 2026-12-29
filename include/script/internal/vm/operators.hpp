// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Conversions and operators of the language on `JSValue`, with the integer fast paths first. Results that are values
// are owned. A function that can run script (a conversion that calls `valueOf`) can fail: it says so by returning the
// exception sentinel or `false`, with `vm.exception` set.
#pragma once

#include "script/internal/vm/bytecode.hpp"
#include "script/internal/vm/object.hpp"

namespace script {
namespace internal {
namespace vm {

bool toBoolean(JSValue v) noexcept;
/// Whether `new v(...)` can work: a function made to be a constructor.
bool isConstructor(JSValue v) noexcept;
/// `ToPrimitive`; `preferString` is the hint. An owned value.
JSValue toPrimitive(VM& vm, JSValue v, bool preferString);
/// `hint` 0 default, 1 number, 2 string.
JSValue toPrimitiveHint(VM& vm, JSValue v, int hint);
/// The time of the Date `o`, which is what it is as a number while its prototype turns it into one as made; false when that is not known.
bool dateNumber(VM& vm, JSObject* o, double* out);
/// `ToNumber` into `out`; false with an exception pending.
bool toNumber(VM& vm, JSValue v, double* out);
/// A rope up to this long is joined to be read as a number, as for any other look at its characters: it is read more
/// than once as a rule, and joined costs at most 2 MB. A longer one is read where it is (`readPieces`): joining it only
/// to learn that it is no number, or one with a million zeros, would cost its whole length in memory.
inline constexpr std::uint32_t kJoinedForNumber = 1u << 20;
/// A rope past this length is not joined to be appended to (`appendInPlace`): the buffer with room that makes the
/// next append cheap would cost twice its length, and a rope made by doubling is long for nothing. It stays a rope,
/// and each append adds a piece.
inline constexpr std::uint32_t kJoinedToAppend = 1u << 22;
/// Where a string that more than one may hold starts to grow in a shared buffer: short of it, a copy costs less.
inline constexpr std::size_t kSharedLength = 256;
/// From here on a string that is no other's to grow is part of a rope and not copied, in a register that alone holds a sum (`roomAtEnd`).
inline constexpr std::size_t kLinkedLength = 128;
/// Where `count` units go that are appended to the string in `slot`, whose register alone holds it, with the string longer by as much
/// already: past its end, or past that of the last piece of a rope, or in a new last piece. Null where the string is to be copied.
Char* roomAtEnd(VM& vm, JSValue& slot, std::size_t count);
/// The room of an append buffer for `length` units: twice that while small, half again above 64 KiB, so that a string
/// kept after it is built holds less slack and the pool's freed blocks can be used again (2x never fits the next one).
inline std::size_t appendRoom(std::size_t length) noexcept
{
    return length < (std::size_t(32) << 10) ? length * 2 : std::min(length + length / 2, std::max(length, ContextImpl::kMaxStringLength));
}
/// The room of a string that is a register's own, `length` units long now. (`TextStubs::append` makes the same ones, so that both use
/// one size class.)
inline constexpr std::size_t kOwnUnits = (512 - sizeof(StringCell)) / sizeof(Char);
inline std::size_t ownRoom(std::size_t length) noexcept
{
    return length <= kOwnUnits ? std::min(length * 2 + 8, kOwnUnits) : appendRoom(length);
}
inline bool readInPieces(const StringCell* s) noexcept
{
    return s->isRope() && s->length > kJoinedForNumber;
}
/// The characters of `s` to `scanner` (a ecmascript::NumberScanner, a ecmascript::IntegerScanner), with nothing joined.
template <class Scanner>
void readPieces(const StringCell* s, Scanner& scanner)
{
    s->eachPiece(
        [](void* to, const Char* units, const std::uint8_t* bytes, std::size_t count) {
            auto* scan = static_cast<Scanner*>(to);
            return units ? scan->feed(units, count) : scan->feed(bytes, count);
        },
        &scanner);
}
/// `ToNumeric`: a number, owned (no BigInt in this core yet).
JSValue toNumeric(VM& vm, JSValue v);
/// `ToString`, an owned string cell.
JSValue toStringValue(VM& vm, JSValue v);
/// `ToObject` for the values that have a wrapper this core can make; an owned value or the exception sentinel.
JSValue toObject(VM& vm, JSValue v);
std::int32_t toInt32(double d) noexcept;
inline std::uint32_t toUint32(double d) noexcept
{
    return std::uint32_t(toInt32(d));
}
/// A string made from text; owned.
JSValue makeString(VM& vm, StringView text);
JSValue makeString(VM& vm, std::string_view utf8);
/// `makeString` of a text that a builtin put together: a RangeError where it is longer than a string may be. (One that a loop
/// adds to is looked at there too, so that it does not take all memory first.)
JSValue makeBuilt(VM& vm, StringView text);
/// `count` characters of the string `whole` from `start`: a long piece that is a good part of it points into its characters
/// (`ContextImpl::substring`), so cutting the front off a text over and over copies nothing.
JSValue makeSubstring(VM& vm, JSValue whole, std::size_t start, std::size_t count);
/// The same for a long part of a long rope, with no text joined: in one part of the rope it is a piece of that part, and
/// otherwise a rope of what it takes of each. A text changed in many places from its end to its start, as an editor does it
/// (`t = t.slice(0, a) + s + t.slice(b)`), is then joined once and not at each change. Null where the text is to be joined
/// first: a short part, a deep rope, and a second such rope out of one.
StringCell* cutRope(VM& vm, StringCell* rope, std::size_t start, std::size_t count);
JSValue typeOf(VM& vm, JSValue v);

bool strictEquals(JSValue a, JSValue b) noexcept;
/// Whether `n` units at `a` and `b` are the same: up to 32 with no call.
inline bool sameChars(const Char* a, const Char* b, std::size_t n) noexcept
{
    const auto differ = [&](std::size_t at, auto word) noexcept {
        auto x = word, y = word;
        std::memcpy(&x, a + at, sizeof x);
        std::memcpy(&y, b + at, sizeof y);
        return x ^ y;
    };
    if (n >= 4) {
        if (n > 32)
            return std::memcmp(a, b, n * sizeof(Char)) == 0;
        for (std::size_t at = 0; at + 4 < n; at += 4)
            if (differ(at, std::uint64_t(0)))
                return false;
        return !differ(n - 4, std::uint64_t(0));
    }
    if (n >= 2)
        return !(differ(0, std::uint32_t(0)) | differ(n - 2, std::uint32_t(0)));
    return n == 0 || *a == *b;
}
bool sameValueZero(JSValue a, JSValue b) noexcept;
/// `a == b`; `*ok` is false with an exception pending.
bool looseEquals(VM& vm, JSValue a, JSValue b, bool* ok);

/// `a + b`.
JSValue add(VM& vm, JSValue a, JSValue b);
/// `x ** y` of two numbers.
double power(double x, double y) noexcept;
/// `slot += y` where `slot` holds a string that nothing else refers to: the characters go on the end of the same cell
/// when it has room, and a longer cell with room to spare replaces it otherwise, so that a loop that appends takes linear
/// time. False when it does not apply and the general `add` must do it.
bool appendInPlace(VM& vm, JSValue& slot, JSValue y, bool owned);
/// The same of the units `tail`, which may be some of the string's own, where `slot` is a register (`owned`). The string in it is no rope
/// past `kJoinedToAppend`.
bool appendText(VM& vm, JSValue& slot, StringView tail);
/// Whether `s` is a slice that ends where its shared append buffer is written: a tail goes there without a copy of `s`.
bool endsBuffer(StringCell* s) noexcept;
/// `s + tail` for a short tail, or any tail after an `s` that `endsBuffer`, where `s` is a rope or a slice that ends where its shared append buffer is written: the
/// characters go into that buffer (made from `s` the first time), and the result is a slice of it (owned). A string
/// built by `+=` somewhere that is no register (a global, a property) then holds one buffer with some room, not a cell
/// per piece. The hole when it does not apply.
JSValue appendShort(VM& vm, StringCell* s, StringView tail);
/// The arithmetic and bitwise operators: `op` is one of Sub..UShr (and Exp).
JSValue arithmetic(VM& vm, Op op, JSValue a, JSValue b);
/// `a < b` and friends: `op` is Lt, Le, Gt or Ge. 0 or 1, or -1 with an exception pending.
int relational(VM& vm, Op op, JSValue a, JSValue b);
/// The same where one is an object and that takes no code of the program's: 0 or 1; else -1, with nothing pending.
int objectOrder(VM& vm, Op op, JSValue a, JSValue b);
/// `a instanceof b`: 0 or 1, or -1 with an exception pending.
int instanceOf(VM& vm, JSValue a, JSValue b);
/// OrdinaryHasInstance(b, a): what `a instanceof b` is without a `Symbol.hasInstance` of the program's; -1 with an exception.
int ordinaryHasInstance(VM& vm, JSValue b, JSValue a);
/// `a in b`.
int inOperator(VM& vm, JSValue a, JSValue b);
/// Whether the object of a `with` statement binds `name` (HasBinding of an object environment record): 1, 0, or -1 with
/// an exception.
int withHas(VM& vm, JSValue object, Key name);

// The resources of a block with `using` declarations (builtins_dispose.cpp).
/// A new, empty list of resources: an object no program sees. Owned.
JSValue newDisposeScope(VM& vm);
/// `using x = value` (`await using` with `async`): the value and its disposer join the list. False with an exception.
bool disposeAdd(VM& vm, JSValue scope, JSValue value, bool async);
/// The block threw `error`, or awaiting what a disposer returned did.
void disposeFail(VM& vm, JSValue scope, JSValue error);
/// Dispose of the resources, last first, up to the next await: what to await (owned), a hole when all is done, or the
/// exception sentinel at the end when there is an error to throw (a SuppressedError when there is more than one).
JSValue disposeStep(VM& vm, JSValue scope);
/// `disposeAsync` of an AsyncDisposableStack: true when it is to be disposed of now (and it counts as disposed from
/// here), false when it was already; the exception sentinel for another value.
JSValue disposeAsyncStackTake(VM& vm, JSValue stack);
/// The name of a value for an error message: `undefined`, `null`, `5`, `[object Object]`.
std::string describe(VM& vm, JSValue v);
/// Whether iterating this array may skip the iterator protocol: it is a plain array and nothing changed how arrays iterate.
bool arrayIterationIntact(VM& vm, JSValue v);
/// Whether a plain array iterates as made: `Array.prototype[Symbol.iterator]` and the array iterator's `next` as they were.
bool arrayIterationProtosIntact(VM& vm);
/// Whether the iterators of a family have a `return`: their prototype as made has none, nor has the one of all iterators, nor `Object.prototype`.
bool hasReturn(VM& vm, JSObject* family);
/// Whether `v` is a string and strings iterate as made, so that its characters can be taken by index.
bool stringIterationIntact(VM& vm, JSValue v);
/// The same of a typed array of a class of the language's own, whose elements are there; and of all of a kind.
bool typedIterationIntact(VM& vm, JSValue v);
bool typedIterationProtosIntact(VM& vm, ElemKind kind);
/// What `JNotArgs` tests: `v` is a plain array of `want & 0x7FFF` elements, of the shape arrays start with, and (bit 15) its
/// iteration is as made. The array root shape is set on the first test.
bool argsListIs(VM& vm, JSValue v, std::uint32_t want);
/// Make `o` the wrapper object of the primitive `v` (which it counts), of class `cls`.
void wrapPrimitive(VM& vm, JSObject* o, ObjClass cls, JSValue v);
/// BigInt arithmetic; both operands are BigInts. Owned results, or the exception sentinel.
JSValue bigintBinary(VM& vm, Op op, JSValue a, JSValue b);
/// `a op b` of two BigInts (`Add` to `Shr`) into a frame's register; false with the exception set.
bool bigintBinaryInto(VM& vm, Op op, JSValue a, JSValue b, JSValue& slot);
/// Two BigInts in order: -1, 0 or 1.
int bigintOrder(JSValue a, JSValue b) noexcept;
/// The same against an int32.
int bigintOrderInt(JSValue a, std::int32_t b) noexcept;
/// 0 negation, 1 `~`, 2 `++`, 3 `--`.
JSValue bigintUnary(VM& vm, int kind, JSValue a);
JSValue bigintFromText(VM& vm, StringView text, bool* ok);
JSValue bigintFromDouble(VM& vm, double d);
JSValue bigintToString(VM& vm, JSValue v, int radix);
JSValue bigintFromInt64(VM& vm, std::int64_t v, bool isUnsigned);
std::uint64_t bigintLow64(JSValue v);
JSValue bigintAsN(VM& vm, std::uint64_t bits, JSValue a, bool isSigned);
double bigintToDouble(JSValue v);
bool bigintIsZero(JSValue v) noexcept;
int bigintCompareWith(VM& vm, JSValue a, JSValue other, bool* ok);

}  // namespace vm
}  // namespace internal
}  // namespace script
