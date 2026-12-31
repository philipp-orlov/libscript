// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// What the public `Value` API does with an object of the vm core. A `Value` of type Object may wrap a cell of either
// family; `owns` says which, and the rest are the operations `Value` forwards when it is ours.
#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "script/internal/vm/object.hpp"

namespace script {
namespace internal {
namespace vm {
namespace host {

/// Whether `v` is an object of the vm core.
inline bool owns(const Value& v) noexcept
{
    const detail::GCObject* cell = detail::Access::ptr(v);
    return cell && isVmCell(cell);
}
ContextImpl& contextOf(const Value& v) noexcept;

/// Raise what is pending in the VM as the `Exception` a host sees; the pending value is taken.
[[noreturn]] void raisePending(VM& vm);

/// How console.log shows an object: `[ 1, 2 ]`, `{ a: 1 }`.
std::string inspectValue(VM& vm, JSValue v);

bool isArray(const Value& v) noexcept;
bool isFunction(const Value& v) noexcept;
bool isError(const Value& v) noexcept;
std::string typeName(const Value& v);
double toDouble(const Value& v);
std::string toString(const Value& v);
std::u16string_view units(const Value& v);
std::string inspect(const Value& v);

Value get(const Value& v, std::string_view key);
Value get(const Value& v, std::uint32_t index);
Value get(const Value& v, const Value& key);
void set(const Value& v, std::string_view key, const Value& value);
void set(const Value& v, std::uint32_t index, const Value& value);
void set(const Value& v, const Value& key, const Value& value);
bool has(const Value& v, std::string_view key);
bool hasOwn(const Value& v, std::string_view key);
bool remove(const Value& v, std::string_view key);
std::vector<std::string> keys(const Value& v);
std::uint32_t length(const Value& v);
void push(const Value& v, const Value& value);
void defineProperty(const Value& v, std::string_view key, const Value& value, PropertyFlags flags);
void defineAccessor(const Value& v, std::string_view key, const Value& getterFn, const Value& setterFn, PropertyFlags flags);
std::string toJson(const Value& v, int indent);
/// `toJson` written to `write` as UTF-8 a piece at a time; the built-in JSON.stringify makes no string for it.
void writeJson(const Value& v, int indent, void (*write)(void* context, const char* data, std::size_t size), void* context);
Value prototype(const Value& v);
void setPrototype(const Value& v, const Value& proto);
Value call(const Value& fn, const Value& thisValue, const Value* args, std::size_t count);
Value call(const Value& fn, const Value* args, std::size_t count);
Value invoke(const Value& v, std::string_view method, const Value* args, std::size_t count);
Value construct(const Value& fn, const Value* args, std::size_t count);

// What `Context` makes and hands out when it runs on the vm core.
Value global(ContextImpl& ctx);
void keepHostGlobals(ContextImpl& ctx);
void setHostGlobal(ContextImpl& ctx, std::string_view name, const Value& value);
/// `Context::createRealm` and what goes with it; `enterRealm` and `leaveRealm` are for two different realms.
std::uint32_t createRealm(ContextImpl& ctx);
void releaseRealm(ContextImpl& ctx, std::uint32_t realm);
std::uint32_t currentRealm(ContextImpl& ctx);
void enterRealm(ContextImpl& ctx, std::uint32_t realm);
void leaveRealm(ContextImpl& ctx, std::uint32_t realm) noexcept;
/// Calls the host's handler for prepared stacks with the error; false when it threw (the exception is then the VM's).
bool stackPrepared(VM& vm, JSValue error);
/// Tells the host of `realm`, which `new ShadowRealm` made and which runs (`Context::setShadowRealmHandler`). False with
/// what the handler threw pending.
bool shadowRealmMade(VM& vm, std::uint32_t realm);
Value makeSymbol(ContextImpl& ctx, std::string_view description);
/// A string for a short text that is data: an atom only when it comes again soon.
Value shortText(ContextImpl& ctx, StringView text);
Value makeBigUint64(ContextImpl& ctx, std::uint64_t value);
Value makeBigInt64(ContextImpl& ctx, std::int64_t value);
/// The decimal digits of a bigint (`Value::toString`).
std::string bigintText(const Value& v);
Value makeObject(ContextImpl& ctx);
Value makeArray(ContextImpl& ctx, std::size_t reserve);
Value makeArray(ContextImpl& ctx, const std::vector<Value>& items);
Value makeArray(ContextImpl& ctx, const Value* items, std::size_t count);
/// `Value::elements` on the vm core; false when `v` is not one of its arrays (the caller reads it by index).
bool elements(const Value& v, Value* out, std::uint32_t max, std::uint32_t* length, std::uint32_t from = 0);
/// `Value::elementBytes` on the vm core.
std::uint32_t elementBytes(const Value& v, Value::Bytes* out, std::uint32_t max, std::uint32_t from, std::uint32_t* length) noexcept;
Value makeRecord(ContextImpl& ctx, const Value* keys, const Value* values, std::size_t count);
Value makeRecordLike(ContextImpl& ctx, const Value& like, const Value* values, std::size_t count);
bool appendRow(ContextImpl& ctx, const Value& rows, const Value* like, const Context::RowCell* cells, std::size_t count);
Value makeFunction(ContextImpl& ctx, std::string_view name, NativeFunction fn, int arity);
Value makeNumberFunction(ContextImpl& ctx, std::string_view name, Context::NumberFunction fn, void* data, int arity,
                         bool returnsValue, void (*release)(void*), bool (*entry)(void*, Context::NumberEntry&));
/// The way in for compiled code of a function made so (`Context::NumberEntry`), or null when it has none.
const Context::NumberEntry* numberEntry(JSFunction* f);
void setNumberEntry(const Value& fn, void* data, bool (*entry)(void*, Context::NumberEntry&));
void setQuick(const Value& fn, DirectNative entry);
Value makeException(ContextImpl& ctx, ErrorCode code, std::string_view message);
Value parseJson(ContextImpl& ctx, std::string_view text);
/// Make the script-side classes and members for host classes bound since the last time.
void syncHostClasses(ContextImpl& ctx);
Value hostWrapper(ContextImpl& ctx, const void* typeKey, void* instance, Context::Finalizer finalizer, void* owner);
void attachNative(ContextImpl& ctx, const Value& object, const void* typeKey, void* instance, Context::Finalizer finalizer, void* owner);
Value hostPrototype(ContextImpl& ctx, const void* typeKey);
Value hostConstructor(ContextImpl& ctx, const void* typeKey);
bool isNative(const Value& v) noexcept;

// Bytes and promises (`Context::newArrayBuffer`, `Context::newPromise` and their kin).
bool isArrayBuffer(const Value& v) noexcept;
bool isTypedArray(const Value& v) noexcept;
bool isDataView(const Value& v) noexcept;
bool isProxy(const Value& v) noexcept;
/// The bytes of an ArrayBuffer or a view (its window): false for any other value.
bool bytes(const Value& v, std::uint8_t** data, std::size_t* size) noexcept;
bool bytes(JSObject* o, std::uint8_t** data, std::size_t* size) noexcept;
/// `Value::takeBytes`: 1 taken, 0 not an ArrayBuffer, -1 an ArrayBuffer that cannot give its bytes away.
int takeBytes(const Value& v, void** data, std::size_t* size, void (**release)(void*, void*), void** owner) noexcept;
Value newArrayBuffer(ContextImpl& ctx, std::size_t size);
Value newExternalArrayBuffer(ContextImpl& ctx, void* data, std::size_t size, void (*release)(void*, void*), void* owner);
/// `Value::shareBytes` (null for a value that is no SharedArrayBuffer) and `Context::newSharedArrayBuffer`.
std::shared_ptr<void> shareBytes(const Value& v);
Value newSharedArrayBuffer(ContextImpl& ctx, const std::shared_ptr<void>& memory);
Value newExternalSharedArrayBuffer(ContextImpl& ctx, void* data, std::size_t size, void (*release)(void*, void*), void* owner);
/// `Context::newHtmlDDA`.
Value newHtmlDDA(ContextImpl& ctx);
double settleAsyncWaits(ContextImpl& ctx, double waitMs);
/// `Context::builtinImage` and `script::setBuiltinImage`.
std::vector<std::uint8_t> builtinImage(ContextImpl& ctx, std::string_view name);
void setBuiltinImage(std::string_view name, const void* data, std::size_t bytes);
Value newUint8Array(ContextImpl& ctx, const Value& buffer, std::size_t offset, std::size_t length);
/// (`prototype`: null for Uint8Array's own.)
/// (`clear`: false leaves the bytes as the allocator gave them.)
Value newUint8Array(ContextImpl& ctx, std::size_t length, const Value* prototype, bool clear = true);
bool cloneData(ContextImpl& ctx, const Value& value, Value& copy);
bool packData(ContextImpl& ctx, const Value& value, std::string& bytes);
Value unpackData(ContextImpl& ctx, std::string_view bytes);
void hold(ContextImpl& ctx, const Value& holder, const Value& value);
void unhold(ContextImpl& ctx, const Value& holder, const Value& value) noexcept;
std::uint32_t holdAt(ContextImpl& ctx, const Value& holder, const Value& value);
void unholdAt(ContextImpl& ctx, const Value& holder, std::uint32_t place) noexcept;
Value newPromise(ContextImpl& ctx);
void settlePromise(ContextImpl& ctx, const Value& promise, bool reject, const Value& value);
void watchPromise(ContextImpl& ctx, const Value& promise, const Value& onFulfilled, const Value& onRejected);
/// -1 not a promise, 0 pending, 1 fulfilled, 2 rejected; `*result` gets the outcome of a settled one.
int promiseState(const Value& promise, Value* result);
void enqueueMicrotask(ContextImpl& ctx, const Value& fn);
Value asyncContext(ContextImpl& ctx);
void setAsyncContext(ContextImpl& ctx, const Value& v);
Value asyncContextFunction(ContextImpl& ctx);
Value sameDataFunction(ContextImpl& ctx);
Value cloneDataFunction(ContextImpl& ctx);
Value bytesFunctions(ContextImpl& ctx);
Value kindFunctions(ContextImpl& ctx);
/// (builtins_bytes.cpp) An owned value.
JSValue newBytesFunctions(VM& vm);
JSValue newKindFunctions(VM& vm);
bool hasPendingJobs(ContextImpl& ctx) noexcept;
void* nativeHandle(const Value& v, const void* typeKey) noexcept;

}  // namespace host
}  // namespace vm
}  // namespace internal
}  // namespace script
