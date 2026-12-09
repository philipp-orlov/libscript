// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// What native code for the dynamic languages calls. Plain C functions: one that can fail records the exception in the runtime
// and returns, and native code checks `Runtime::nativeError` after it. Values travel as a tag and a payload.
#pragma once

#include <cstdint>
#include <memory>

#include "script/internal/dyn/jit.hpp"
#include "script/internal/dyn/object.hpp"

namespace script {
namespace internal {
namespace dyn {

extern "C" {

SCRIPT_JIT_ABI void scriptDynRaise(Runtime* rt, std::uint32_t code, std::int32_t index) noexcept;
SCRIPT_JIT_ABI int scriptDynPoll(Runtime* rt) noexcept;

SCRIPT_JIT_ABI double scriptDynToNumber(Runtime* rt, std::int64_t tag, std::uint64_t payload) noexcept;
SCRIPT_JIT_ABI std::int32_t scriptDynToInt32(double d) noexcept;
SCRIPT_JIT_ABI std::int32_t scriptDynToBoolean(std::int64_t tag, std::uint64_t payload) noexcept;
/// Whether iterating this is the built-in way over an array, whose iterator has nothing to close.
SCRIPT_JIT_ABI std::int32_t scriptDynIterIsPlain(Runtime* rt, std::int64_t tag, std::uint64_t payload) noexcept;
SCRIPT_JIT_ABI double scriptDynFmod(double a, double b) noexcept;
SCRIPT_JIT_ABI double scriptDynPow(double a, double b) noexcept;
SCRIPT_JIT_ABI double scriptDynSin(double d) noexcept;
SCRIPT_JIT_ABI double scriptDynCos(double d) noexcept;
SCRIPT_JIT_ABI double scriptDynTan(double d) noexcept;
SCRIPT_JIT_ABI double scriptDynAtan(double d) noexcept;
SCRIPT_JIT_ABI double scriptDynExp(double d) noexcept;
SCRIPT_JIT_ABI double scriptDynLog(double d) noexcept;
SCRIPT_JIT_ABI double scriptDynRound(double d) noexcept;
SCRIPT_JIT_ABI double scriptDynParseInt(double d) noexcept;
SCRIPT_JIT_ABI double scriptDynMax(double a, double b) noexcept;
SCRIPT_JIT_ABI double scriptDynMin(double a, double b) noexcept;
SCRIPT_JIT_ABI double scriptDynAtan2(double a, double b) noexcept;
SCRIPT_JIT_ABI NativePair scriptDynMapGet(Runtime* rt, GCObject* map, std::int64_t tag, std::uint64_t payload) noexcept;
SCRIPT_JIT_ABI NativePair scriptDynMapHas(Runtime* rt, GCObject* map, std::int64_t tag, std::uint64_t payload) noexcept;
SCRIPT_JIT_ABI NativePair scriptDynMapSet(Runtime* rt, GCObject* map, std::int64_t tag, std::uint64_t payload, std::int64_t valueTag,
                           std::uint64_t value) noexcept;
SCRIPT_JIT_ABI NativePair scriptDynArrayPush(Runtime* rt, GCObject* array, std::int64_t tag, std::uint64_t payload) noexcept;
/// `arithmeticOf`: a numeric operator where a bigint has been seen.
SCRIPT_JIT_ABI NativePair scriptDynArith(Runtime* rt, std::int64_t op, std::int64_t ta, std::uint64_t a, std::int64_t tb, std::uint64_t b) noexcept;
SCRIPT_JIT_ABI NativePair scriptDynAdd(Runtime* rt, std::int64_t ta, std::uint64_t a, std::int64_t tb, std::uint64_t b) noexcept;
SCRIPT_JIT_ABI std::int32_t scriptDynCompare(Runtime* rt, std::int64_t op, std::int64_t ta, std::uint64_t a, std::int64_t tb,
                              std::uint64_t b) noexcept;
SCRIPT_JIT_ABI std::int32_t scriptDynLooseEquals(Runtime* rt, std::int64_t ta, std::uint64_t a, std::int64_t tb, std::uint64_t b) noexcept;
SCRIPT_JIT_ABI std::int32_t scriptDynStrictEquals(std::int64_t ta, std::uint64_t a, std::int64_t tb, std::uint64_t b) noexcept;
SCRIPT_JIT_ABI NativePair scriptDynTypeOf(Runtime* rt, std::int64_t tag, std::uint64_t payload) noexcept;
SCRIPT_JIT_ABI NativePair scriptDynToStringOp(Runtime* rt, std::int64_t tag, std::uint64_t payload) noexcept;
SCRIPT_JIT_ABI NativePair scriptDynToPropertyKeyOp(Runtime* rt, std::int64_t tag, std::uint64_t payload) noexcept;

/// These four borrow: what they return stays alive until the next one returns, which is how their slow path can join a fast
/// path that only reads.
/// Native code that assumed something no longer true: the interpreter takes the call over. `header` holds the pc to
/// carry on from in its low half and how many stack entries there are in its high one; after 16 bytes come the locals,
/// the cells and the stack entries, 16 bytes each: the tag in the first byte, in the second whether the count goes with
/// it, the payload in the second word.
SCRIPT_JIT_ABI NativePair scriptDynResume(Runtime* rt, const FunctionCode* code, DynFunction* fn, std::int64_t thisTag,
                           std::uint64_t thisPayload, std::uint8_t* header) noexcept;
SCRIPT_JIT_ABI NativePair scriptDynGetProp(Runtime* rt, const FunctionCode* code, std::int64_t tag, std::uint64_t payload,
                            std::uint32_t operand) noexcept;
SCRIPT_JIT_ABI NativePair scriptDynGetElem(Runtime* rt, std::int64_t tag, std::uint64_t payload, std::int64_t keyTag,
                            std::uint64_t key) noexcept;
/// `o[k]` at an element site of `code`: what the site's keyed cache knows first, then the long way, which teaches it.
SCRIPT_JIT_ABI NativePair scriptDynGetElemAt(Runtime* rt, const FunctionCode* code, std::int64_t tag, std::uint64_t payload,
                              std::int64_t keyTag, std::uint64_t key, std::uint32_t site) noexcept;
SCRIPT_JIT_ABI NativePair scriptDynGetGlobal(Runtime* rt, GCObject* key) noexcept;
/// `super(...)` in a derived constructor: `given` is the constructor, new.target, `this` so far, then the arguments.
SCRIPT_JIT_ABI NativePair scriptDynSuperCall(Runtime* rt, const Value* given, std::uint64_t count) noexcept;
/// The same with the arguments spread: `given` is the constructor, new.target, `this` so far and the array of them.
SCRIPT_JIT_ABI NativePair scriptDynSuperCallSpread(Runtime* rt, const Value* given) noexcept;
/// `this` read in a derived constructor ahead of `super()`: a ReferenceError.
SCRIPT_JIT_ABI void scriptDynNoThis(Runtime* rt) noexcept;
/// What `super()` does once the super constructor has run: a ReferenceError when `this` is bound already, else the
/// constructor's fields onto the object made.
SCRIPT_JIT_ABI void scriptDynBindThis(Runtime* rt, std::int64_t ctorTag, std::uint64_t ctor, std::int64_t madeTag, std::uint64_t made,
                       std::int64_t boundTag, std::uint64_t bound) noexcept;
/// What a derived constructor returns: the value when it is an object, else `this`, which `super()` must have made.
SCRIPT_JIT_ABI NativePair scriptDynDerivedReturn(Runtime* rt, std::int64_t tag, std::uint64_t payload, std::int64_t thisTag,
                                  std::uint64_t thisPayload) noexcept;

SCRIPT_JIT_ABI void scriptDynSetProp(Runtime* rt, const FunctionCode* code, std::int64_t tag, std::uint64_t payload, std::uint32_t operand,
                      std::int64_t valueTag, std::uint64_t value) noexcept;
SCRIPT_JIT_ABI void scriptDynSetElem(Runtime* rt, std::int64_t tag, std::uint64_t payload, std::int64_t keyTag, std::uint64_t key,
                      std::int64_t valueTag, std::uint64_t value) noexcept;
SCRIPT_JIT_ABI void scriptDynSetGlobal(Runtime* rt, GCObject* key, std::int64_t tag, std::uint64_t payload) noexcept;

/// Native code whose parameters were not what it takes them to be: learn that, and do the call some other way.
SCRIPT_JIT_ABI NativePair scriptDynEntryMiss(Runtime* rt, const FunctionCode* code, DynFunction* fn, std::int64_t thisTag,
                              std::uint64_t self, const Value* args, std::uint64_t argc) noexcept;
/// An object with this prototype and room for this many properties in its cell.
SCRIPT_JIT_ABI GCObject* scriptDynNewOf(Runtime* rt, GCObject* proto, std::uint64_t room) noexcept;
/// Native code bails, having just written its registers to `Runtime::bailRegs`; `frame` is its frame area.
SCRIPT_JIT_ABI NativePair scriptDynBail(Runtime* rt, const DeoptInfo* info, const char* frame) noexcept;
SCRIPT_JIT_ABI NativePair scriptDynCall(Runtime* rt, std::int64_t fnTag, std::uint64_t fn, std::int64_t thisTag, std::uint64_t self,
                         const Value* args, std::uint64_t argc) noexcept;
SCRIPT_JIT_ABI NativePair scriptDynNew(Runtime* rt, std::int64_t fnTag, std::uint64_t fn, const Value* args, std::uint64_t argc) noexcept;

SCRIPT_JIT_ABI GCObject* scriptDynNewObject(Runtime* rt, std::uint64_t room) noexcept;
/// The `this` of a `new` that can go straight to the constructor's native code; null when it has to go the long way.
SCRIPT_JIT_ABI GCObject* scriptDynNewThis(Runtime* rt, GCObject* fn) noexcept;
SCRIPT_JIT_ABI GCObject* scriptDynNewArray(Runtime* rt, std::uint64_t reserve) noexcept;
SCRIPT_JIT_ABI GCObject* scriptDynNewRegExp(Runtime* rt, GCObject* templateObject) noexcept;
SCRIPT_JIT_ABI void scriptDynArrayAppend(Runtime* rt, GCObject* array, std::int64_t tag, std::uint64_t payload) noexcept;
/// A hole at the end of an array: what `map` makes where its source has one.
SCRIPT_JIT_ABI void scriptDynArrayAppendHole(Runtime* rt, GCObject* array) noexcept;
SCRIPT_JIT_ABI void scriptDynDefField(Runtime* rt, GCObject* object, GCObject* key, std::int64_t tag, std::uint64_t payload, PropertySite* site) noexcept;
SCRIPT_JIT_ABI NativePair scriptDynCatch(Runtime* rt) noexcept;
SCRIPT_JIT_ABI void scriptDynIterCloseAt(Runtime* rt, std::int64_t tag, std::uint64_t payload) noexcept;
SCRIPT_JIT_ABI void scriptDynIterCloseThrow(Runtime* rt, std::int64_t iterTag, std::uint64_t iter, std::int64_t thrownTag, std::uint64_t thrown) noexcept;
SCRIPT_JIT_ABI std::uint64_t scriptDynFinallyEnter(Runtime* rt) noexcept;
SCRIPT_JIT_ABI void scriptDynFinallyRethrow(Runtime* rt, std::uint64_t number) noexcept;
SCRIPT_JIT_ABI NativePair scriptDynCallSpread(Runtime* rt, std::int64_t calleeTag, std::uint64_t callee, std::int64_t selfTag, std::uint64_t self,
                               GCObject* array, std::uint64_t construct) noexcept;
SCRIPT_JIT_ABI NativePair scriptDynIterRest(Runtime* rt, std::int64_t tag, std::uint64_t payload) noexcept;
SCRIPT_JIT_ABI void scriptDynArraySpread(Runtime* rt, GCObject* array, std::int64_t tag, std::uint64_t payload) noexcept;
SCRIPT_JIT_ABI void scriptDynObjectSpread(Runtime* rt, GCObject* object, std::int64_t tag, std::uint64_t payload) noexcept;
SCRIPT_JIT_ABI void scriptDynDefPrivate(Runtime* rt, GCObject* object, GCObject* name, std::int64_t tag, std::uint64_t payload, std::uint64_t method,
                         PropertySite* site) noexcept;
SCRIPT_JIT_ABI GCObject* scriptDynNewBox(Runtime* rt, std::int64_t tag, std::uint64_t payload) noexcept;
SCRIPT_JIT_ABI void scriptDynStoreBox(GCObject* box, std::int64_t tag, std::uint64_t payload) noexcept;
SCRIPT_JIT_ABI NativePair scriptDynClosure(Runtime* rt, const std::shared_ptr<FunctionCode>* code, DynFunction* parent,
                            Box* const* boxes) noexcept;
SCRIPT_JIT_ABI void scriptDynThrow(Runtime* rt, std::int64_t tag, std::uint64_t payload) noexcept;
SCRIPT_JIT_ABI NativePair scriptDynGetIterator(Runtime* rt, std::int64_t tag, std::uint64_t payload) noexcept;
SCRIPT_JIT_ABI std::int32_t scriptDynIterNext(Runtime* rt, std::int64_t tag, std::uint64_t payload, NativePair* out) noexcept;
SCRIPT_JIT_ABI void scriptDynIterClose(Runtime* rt, std::int64_t tag, std::uint64_t payload) noexcept;
SCRIPT_JIT_ABI NativePair scriptDynGlobalThis(Runtime* rt) noexcept;
SCRIPT_JIT_ABI GCObject* scriptDynArgsArray(Runtime* rt, const Value* args, std::uint64_t argc, std::uint64_t from) noexcept;
SCRIPT_JIT_ABI GCObject* scriptDynArguments(Runtime* rt, const Value* args, std::uint64_t argc) noexcept;
SCRIPT_JIT_ABI std::int32_t scriptDynInstanceOf(Runtime* rt, std::int64_t ta, std::uint64_t a, std::int64_t tb, std::uint64_t b) noexcept;
SCRIPT_JIT_ABI std::int32_t scriptDynIn(Runtime* rt, std::int64_t ta, std::uint64_t a, std::int64_t tb, std::uint64_t b) noexcept;
SCRIPT_JIT_ABI std::int32_t scriptDynDeleteProp(Runtime* rt, std::int64_t tag, std::uint64_t payload, GCObject* key) noexcept;
SCRIPT_JIT_ABI std::int32_t scriptDynDeleteElem(Runtime* rt, std::int64_t tag, std::uint64_t payload, std::int64_t keyTag, std::uint64_t key) noexcept;
SCRIPT_JIT_ABI void scriptDynDefGlobal(Runtime* rt, GCObject* key, std::uint64_t attrs) noexcept;
SCRIPT_JIT_ABI NativePair scriptDynTypeofGlobal(Runtime* rt, GCObject* key) noexcept;
SCRIPT_JIT_ABI void scriptDynDefMember(Runtime* rt, std::int64_t mode, GCObject* object, GCObject* key, std::int64_t tag, std::uint64_t payload) noexcept;
SCRIPT_JIT_ABI void scriptDynNameFunctionElem(Runtime* rt, std::int64_t fnTag, std::uint64_t fn, std::int64_t keyTag, std::uint64_t key,
                               std::int64_t prefix) noexcept;
SCRIPT_JIT_ABI void scriptDynDefElem(Runtime* rt, std::int64_t mode, GCObject* object, std::int64_t keyTag, std::uint64_t key, std::int64_t tag,
                      std::uint64_t payload) noexcept;
SCRIPT_JIT_ABI void scriptDynClassSetup(Runtime* rt, std::int64_t hasSuper, std::int64_t superTag, std::uint64_t super, std::int64_t ctorTag,
                         std::uint64_t ctor) noexcept;
SCRIPT_JIT_ABI GCObject* scriptDynForInKeys(Runtime* rt, std::int64_t tag, std::uint64_t payload) noexcept;
/// The tag says the keys ran out.
inline constexpr std::int64_t kForInDone = -1;
SCRIPT_JIT_ABI NativePair scriptDynForInNext(Runtime* rt, GCObject* keys, std::int64_t indexTag, std::uint64_t index) noexcept;
SCRIPT_JIT_ABI NativePair scriptDynGetSuper(Runtime* rt, GCObject* fn, std::int64_t thisTag, std::uint64_t self, GCObject* key) noexcept;
/// `a + b` where the result goes back into the local `a` came from: a string nothing else holds grows in place.
SCRIPT_JIT_ABI NativePair scriptDynAppendIfCell(Runtime* rt, std::int64_t ta, std::uint64_t a, std::int64_t tb, std::uint64_t b, GCObject* cell) noexcept;
SCRIPT_JIT_ABI NativePair scriptDynAppendIfLocal(Runtime* rt, std::int64_t ta, std::uint64_t a, std::int64_t tb, std::uint64_t b, std::int64_t lt,
                                  std::uint64_t local) noexcept;
SCRIPT_JIT_ABI NativePair scriptDynAppendLocal(Runtime* rt, std::int64_t ta, std::uint64_t a, std::int64_t tb, std::uint64_t b) noexcept;
/// `String.fromCharCode(x)` with one argument.
SCRIPT_JIT_ABI NativePair scriptDynFromCharCode(Runtime* rt, std::int64_t tag, std::uint64_t payload) noexcept;
SCRIPT_JIT_ABI NativePair scriptDynToObject(Runtime* rt, std::int64_t tag, std::uint64_t payload) noexcept;

}  // extern "C"

// ---- in vm.cpp, with what they need ----
Value getPropertyForNative(Runtime& rt, const FunctionCode& code, const Value& base, std::uint32_t operand);
void setPropertyForNative(Runtime& rt, const FunctionCode& code, const Value& base, std::uint32_t operand, const Value& v);
Value getGlobalForNative(Runtime& rt, GCObject* key);
Value superCallForNative(Runtime& rt, const Value* given, std::size_t count, bool spread);
void bindThis(Runtime& rt, const Value& ctor, const Value& made, const Value& bound);
/// `base[key]` for a key that is no element: `hit` says whether the site's keyed cache answered.
Value getElementForNative(Runtime& rt, const FunctionCode& code, const Value& base, const Value& key, std::uint32_t site,
                          bool& hit);
void setGlobalForNative(Runtime& rt, GCObject* key, const Value& v);
Value makeClosureForNative(Runtime& rt, const std::shared_ptr<FunctionCode>& code, DynFunction* parent,
                           Box* const* boxes);
[[noreturn]] void throwValueForNative(Runtime& rt, const Value& v);
void classSetupForNative(Runtime& rt, bool hasSuper, const Value& superValue, const Value& ctorValue);
void defineMemberForNative(Runtime& rt, int mode, DynObject* target, GCObject* key, const Value& v);
DynArray* forInKeysForNative(Runtime& rt, const Value& src);
/// The name at `at` of a `for...in`'s list (`forInKeysForNative`), past those the object no longer has; false at the end.
bool forInStep(Runtime& rt, DynArray* keys, std::size_t at, Value* out);

}  // namespace dyn
}  // namespace internal
}  // namespace script
