// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Atomics. One thread runs a context, but the bytes of a SharedArrayBuffer can belong to buffers of several contexts
// (`host::shareBytes`), each on a thread of its own: an operation on such bytes is atomic, and wait and notify meet in one
// list of waiters for the process.

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <vector>

#include "builtins_util.hpp"
#include "script/internal/vm/convert.hpp"
#include "script/internal/vm/operators.hpp"
#include "script/internal/vm/typed.hpp"

namespace script {
namespace internal {
namespace vm {
namespace bi {

namespace {

BufferState* bufferStateOf(const JSTypedArray* t)
{
    if (isObject(t->buffer))
        if (Rare* r = asObject(t->buffer)->rare())
            return static_cast<BufferState*>(r->ext);
    return nullptr;
}

/// ValidateIntegerTypedArray, then ToIndex of the index: the array and the element, or null with an exception pending.
JSTypedArray* validate(VM& vm, JSValue ta, JSValue indexValue, bool waitable, std::uint32_t* index, bool write = false)
{
    if (!isObject(ta) || asObject(ta)->cls() != ObjClass::TypedArray) {
        typeError(vm, "Argument is not a typed array");
        return nullptr;
    }
    if (write && immutableView(asObject(ta))) {
        typeError(vm, "Cannot perform Atomics operation on an immutable ArrayBuffer");
        return nullptr;
    }
    auto* t = static_cast<JSTypedArray*>(asObject(ta));
    const BufferState* b = bufferStateOf(t);
    if (waitable ? !(t->kind == ElemKind::Int32 || t->kind == ElemKind::BigInt64)
                 : (t->kind == ElemKind::Float32 || t->kind == ElemKind::Float64 || t->kind == ElemKind::Float16 ||
                    t->kind == ElemKind::Uint8Clamped || t->kind >= ElemKind::Count)) {
        typeError(vm, "Argument is not an integer typed array");
        return nullptr;
    }
    if (b && b->detached) {
        typeError(vm, "Cannot perform Atomics operation on a detached ArrayBuffer");
        return nullptr;
    }
    // The length is read before the index is converted: the conversion can run script that resizes the buffer.
    const std::uint32_t length = t->length;
    double d = 0;
    if (!indexValue.isUndefined()) {
        if (!toNumber(vm, indexValue, &d))
            return nullptr;
        d = d != d ? 0 : std::trunc(d);
        if (d < 0) {
            vm.throwError(ErrorCode::RangeError, "Invalid atomic access index");
            return nullptr;
        }
    }
    if (d >= double(length)) {
        vm.throwError(ErrorCode::RangeError, "Invalid atomic access index");
        return nullptr;
    }
    *index = std::uint32_t(d);
    return t;
}

/// The value as the raw bits an element of `t` holds: ToBigInt for the 64-bit kinds, ToIntegerOrInfinity otherwise. `*out`
/// is the value an operation answers with where that is the converted value (store).
bool toBits(VM& vm, const JSTypedArray* t, JSValue v, std::uint64_t* bits, Handle* converted)
{
    if (isBigKind(t->kind)) {
        JSValue prim = toPrimitive(vm, v, false);
        if (prim.isException())
            return false;
        JSValue big;
        if (isBigInt(prim)) {
            big = prim;
        } else if (prim.isBool()) {
            big = bigintFromInt64(vm, prim == JSValue::boolean(true) ? 1 : 0, false);
            release(prim);
        } else if (isString(prim)) {
            bool ok;
            big = bigintFromText(vm, asString(prim)->text(), &ok);
            release(prim);
            if (!ok) {
                if (!big.isException())
                    vm.throwError(ErrorCode::SyntaxError, "Cannot convert a string to a BigInt");
                return false;
            }
        } else {
            release(prim);
            vm.throwError(ErrorCode::TypeError, "Cannot convert " + describe(vm, v) + " to a BigInt");
            return false;
        }
        *bits = bigintLow64(big);
        *converted = Handle::adopt(big);
        return true;
    }
    double d;
    if (!toNumber(vm, v, &d))
        return false;
    d = (d != d || std::isinf(d)) ? 0 : std::trunc(d);
    if (d == 0)
        d = 0;  // not -0
    // Modulo 2**64. (A negative one is negated as an integer: adding 2**64 to it as a double rounds a small one to 2**64.)
    const double m = std::fmod(d, 18446744073709551616.0);
    *bits = m < 0 ? std::uint64_t(0) - std::uint64_t(-m) : std::uint64_t(m);
    *converted = Handle::adopt(JSValue::boxNumber(d));
    return true;
}

std::uint64_t loadBits(const JSTypedArray* t, std::uint32_t i)
{
    const std::size_t size = kElemSize[std::size_t(t->kind)];
    std::uint64_t v = 0;
    std::memcpy(&v, t->data + std::size_t(i) * size, size);
    return v;
}

void storeBits(JSTypedArray* t, std::uint32_t i, std::uint64_t v)
{
    const std::size_t size = kElemSize[std::size_t(t->kind)];
    std::memcpy(t->data + std::size_t(i) * size, &v, size);
}

std::uint64_t maskOf(const JSTypedArray* t)
{
    const std::size_t size = kElemSize[std::size_t(t->kind)];
    return size == 8 ? ~std::uint64_t(0) : ((std::uint64_t(1) << (size * 8)) - 1);
}

bool sharedBytes(const JSTypedArray* t)
{
    const BufferState* b = bufferStateOf(t);
    return b && b->shared;
}

/// One atomic step on an element of `T` at `p`: load (-1), add (0), sub (1), and (2), or (3), xor (4), exchange (5), or
/// compareExchange (6, which stores `v` where the element is `expected`). The bits the element held.
template <class T>
std::uint64_t atomicStep(void* p, int op, std::uint64_t v, std::uint64_t expected)
{
    T* cell = static_cast<T*>(p);
    switch (op) {
        case -1: return __atomic_load_n(cell, __ATOMIC_SEQ_CST);
        case 0: return __atomic_fetch_add(cell, T(v), __ATOMIC_SEQ_CST);
        case 1: return __atomic_fetch_sub(cell, T(v), __ATOMIC_SEQ_CST);
        case 2: return __atomic_fetch_and(cell, T(v), __ATOMIC_SEQ_CST);
        case 3: return __atomic_fetch_or(cell, T(v), __ATOMIC_SEQ_CST);
        case 4: return __atomic_fetch_xor(cell, T(v), __ATOMIC_SEQ_CST);
        case 5: return __atomic_exchange_n(cell, T(v), __ATOMIC_SEQ_CST);
        default: {
            T was = T(expected);
            __atomic_compare_exchange_n(cell, &was, T(v), false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
            return was;
        }
    }
}

/// `atomicStep` on element `i` of a typed array on shared bytes.
std::uint64_t atomicStep(JSTypedArray* t, std::uint32_t i, int op, std::uint64_t v = 0, std::uint64_t expected = 0)
{
    const std::size_t size = kElemSize[std::size_t(t->kind)];
    void* p = t->data + std::size_t(i) * size;
    switch (size) {
        case 1: return atomicStep<std::uint8_t>(p, op, v, expected);
        case 2: return atomicStep<std::uint16_t>(p, op, v, expected);
        case 4: return atomicStep<std::uint32_t>(p, op, v, expected);
        default: return atomicStep<std::uint64_t>(p, op, v, expected);
    }
}

/// The value of an element of `t` that held `bits`, owned.
JSValue valueOfBits(VM& vm, const JSTypedArray* t, std::uint64_t bits)
{
    if (isBigKind(t->kind))
        return bigintFromInt64(vm, std::int64_t(bits), t->kind == ElemKind::BigUint64);
    return loadNumber(t->kind, reinterpret_cast<const std::uint8_t*>(&bits));
}

/// A wait on the element at `address`: a thread in Atomics.wait (`vm` null), or a promise of Atomics.waitAsync that the
/// thread of `vm` settles (`settleAsyncWaits`).
struct Waiter
{
    const void* address = nullptr;
    VM* vm = nullptr;
    bool notified = false;
    bool timedOut = false;
    bool timed = false;  ///< `deadline` counts
    std::chrono::steady_clock::time_point deadline;
    std::condition_variable wake;             ///< Atomics.wait: its thread sleeps here
    JSValue promise = JSValue::undefined();   ///< Atomics.waitAsync: owned
};

/// Every wait of the process, in the order they began. `mutex` guards the list and the fields of its waiters.
struct WaiterList
{
    std::mutex mutex;
    std::vector<Waiter*> all;
    std::condition_variable asyncReady;         ///< an Atomics.waitAsync was notified
    std::atomic<std::size_t> asyncCount{0};     ///< how many of `all` are of Atomics.waitAsync
};

WaiterList& waiters()
{
    // Never freed: a thread may still wait when the process ends.
    static WaiterList* const list = new WaiterList();
    return *list;
}

void unlist(WaiterList& list, Waiter* w)
{
    for (std::size_t i = 0; i < list.all.size(); ++i) {
        if (list.all[i] == w) {
            list.all.erase(list.all.begin() + std::ptrdiff_t(i));
            return;
        }
    }
}

/// The timeout argument of wait and waitAsync, in milliseconds: false with an exception pending.
bool toTimeout(VM& vm, JSValue v, double* timeout)
{
    *timeout = std::numeric_limits<double>::infinity();
    if (v.isUndefined())
        return true;
    if (!toNumber(vm, v, timeout))
        return false;
    if (*timeout != *timeout)
        *timeout = std::numeric_limits<double>::infinity();
    else if (*timeout < 0)
        *timeout = 0;
    return true;
}

/// Give `w` its deadline, `timeout` milliseconds from now. (More than about 30 years is no deadline.)
void setDeadline(Waiter& w, double timeout)
{
    w.timed = timeout < 1e12;
    if (w.timed)
        w.deadline = std::chrono::steady_clock::now() +
                     std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double, std::milli>(timeout));
}

NATIVE(atomicsRead)
{
    UNUSED();
    std::uint32_t index;
    JSTypedArray* t = validate(vm, arg(args, argc, 0), arg(args, argc, 1), false, &index);
    if (!t)
        return JSValue::exception();
    if (index >= t->length)  // (the conversion of the index shrank the buffer)
        return typeError(vm, "Cannot perform Atomics operation on a detached or shrunk ArrayBuffer");
    if (sharedBytes(t))
        return valueOfBits(vm, t, atomicStep(t, index, -1));
    return typedGet(vm, t, index);
}

NATIVE(atomicsStore)
{
    UNUSED();
    std::uint32_t index;
    JSTypedArray* t = validate(vm, arg(args, argc, 0), arg(args, argc, 1), false, &index, true);
    if (!t)
        return JSValue::exception();
    std::uint64_t bits;
    Handle converted;
    if (!toBits(vm, t, arg(args, argc, 2), &bits, &converted))
        return JSValue::exception();
    if (index >= t->length)  // (the conversion of the value detached or shrank the buffer)
        return typeError(vm, "Cannot perform Atomics operation on a detached or shrunk ArrayBuffer");
    if (sharedBytes(t))
        atomicStep(t, index, 5, bits);
    else
        storeBits(t, index, bits);
    retain(converted.get());
    return converted.get();
}

/// add (0), sub (1), and (2), or (3), xor (4), exchange (5).
NATIVE(atomicsReadModifyWrite)
{
    UNUSED();
    const int op = int(reinterpret_cast<std::intptr_t>(data));
    std::uint32_t index;
    JSTypedArray* t = validate(vm, arg(args, argc, 0), arg(args, argc, 1), false, &index, true);
    if (!t)
        return JSValue::exception();
    std::uint64_t operand;
    Handle converted;
    if (!toBits(vm, t, arg(args, argc, 2), &operand, &converted))
        return JSValue::exception();
    if (index >= t->length)
        return typeError(vm, "Cannot perform Atomics operation on a detached or shrunk ArrayBuffer");
    if (sharedBytes(t))
        return valueOfBits(vm, t, atomicStep(t, index, op, operand));
    JSValue old = typedGet(vm, t, index);
    if (old.isException())
        return old;
    const std::uint64_t was = loadBits(t, index);
    std::uint64_t now;
    switch (op) {
        case 0: now = was + operand; break;
        case 1: now = was - operand; break;
        case 2: now = was & operand; break;
        case 3: now = was | operand; break;
        case 4: now = was ^ operand; break;
        default: now = operand; break;
    }
    storeBits(t, index, now);
    return old;
}

NATIVE(atomicsCompareExchange)
{
    UNUSED();
    std::uint32_t index;
    JSTypedArray* t = validate(vm, arg(args, argc, 0), arg(args, argc, 1), false, &index, true);
    if (!t)
        return JSValue::exception();
    std::uint64_t expected, replacement;
    Handle c1, c2;
    if (!toBits(vm, t, arg(args, argc, 2), &expected, &c1) || !toBits(vm, t, arg(args, argc, 3), &replacement, &c2))
        return JSValue::exception();
    if (index >= t->length)
        return typeError(vm, "Cannot perform Atomics operation on a detached or shrunk ArrayBuffer");
    if (sharedBytes(t))
        return valueOfBits(vm, t, atomicStep(t, index, 6, replacement, expected));
    JSValue old = typedGet(vm, t, index);
    if (old.isException())
        return old;
    if ((loadBits(t, index) & maskOf(t)) == (expected & maskOf(t)))
        storeBits(t, index, replacement);
    return old;
}

NATIVE(atomicsIsLockFree)
{
    UNUSED();
    double n;
    if (!toNumber(vm, arg(args, argc, 0), &n))
        return JSValue::exception();
    n = n != n ? 0 : std::trunc(n);
    return JSValue::boolean(n == 1 || n == 2 || n == 4 || n == 8);
}

/// Atomics.wait, and with `data` Atomics.waitAsync.
NATIVE(atomicsWait)
{
    UNUSED();
    const bool async = data != nullptr;
    std::uint32_t index;
    // A buffer that is not shared is a TypeError before the index is converted.
    if (const JSTypedArray* array = typedArrayOf(arg(args, argc, 0))) {
        const BufferState* b = bufferStateOf(array);
        if (!b || !b->shared)
            return typeError(vm, "Atomics.wait cannot be called on a non-shared buffer");
    }
    JSTypedArray* t = validate(vm, arg(args, argc, 0), arg(args, argc, 1), true, &index);
    if (!t)
        return JSValue::exception();
    std::uint64_t expected;
    Handle converted;
    if (!toBits(vm, t, arg(args, argc, 2), &expected, &converted))
        return JSValue::exception();
    double timeout;
    if (!toTimeout(vm, arg(args, argc, 3), &timeout))
        return JSValue::exception();
    if (!async && !vm.ctx.options.canBlock)
        return typeError(vm, "Atomics.wait cannot block this thread");
    // (Before the lock: making it can run a collection.)
    Handle promise = async ? Handle::adopt(hostNewPromise(vm)) : Handle();
    const void* address = t->data + std::size_t(index) * kElemSize[std::size_t(t->kind)];
    const char* outcome = nullptr;  // null: the promise has it
    WaiterList& list = waiters();
    {
        std::unique_lock<std::mutex> lock(list.mutex);
        if ((atomicStep(t, index, -1) & maskOf(t)) != (expected & maskOf(t))) {
            outcome = "not-equal";
        } else if (timeout == 0) {
            outcome = "timed-out";
        } else if (async) {
            auto* w = new Waiter();
            w->address = address;
            w->vm = &vm;
            setDeadline(*w, timeout);
            hold(promise.get());
            w->promise = promise.get();
            list.all.push_back(w);
            ++list.asyncCount;
        } else {
            Waiter w;
            w.address = address;
            setDeadline(w, timeout);
            list.all.push_back(&w);
            while (!w.notified) {
                if (!w.timed)
                    w.wake.wait(lock);
                else if (w.wake.wait_until(lock, w.deadline) == std::cv_status::timeout)
                    break;
            }
            if (!w.notified)
                unlist(list, &w);
            outcome = w.notified ? "ok" : "timed-out";
        }
    }
    if (!async)
        return makeString(vm, std::string_view(outcome));
    JSObject* result = newPlain(vm, vm.protos.object);
    value(vm, result, "async", JSValue::boolean(!outcome), attr::kDefault);
    if (outcome) {
        value(vm, result, "value", makeString(vm, std::string_view(outcome)), attr::kDefault);
    } else {
        retain(promise.get());
        value(vm, result, "value", promise.get(), attr::kDefault);
    }
    return toJSValue(result);
}

NATIVE(atomicsNotify)
{
    UNUSED();
    std::uint32_t index;
    JSTypedArray* t = validate(vm, arg(args, argc, 0), arg(args, argc, 1), true, &index);
    if (!t)
        return JSValue::exception();
    double count = std::numeric_limits<double>::infinity();
    if (!arg(args, argc, 2).isUndefined()) {
        if (!toNumber(vm, args[2], &count))
            return JSValue::exception();
        count = count != count ? 0 : std::trunc(count);
    }
    if (!sharedBytes(t))
        return JSValue::int32(0);
    const void* address = t->data + std::size_t(index) * kElemSize[std::size_t(t->kind)];
    WaiterList& list = waiters();
    std::lock_guard<std::mutex> lock(list.mutex);
    const auto now = std::chrono::steady_clock::now();
    std::int32_t woken = 0;
    for (std::size_t i = 0; i < list.all.size() && double(woken) < count;) {
        Waiter* w = list.all[i];
        if (w->address != address || w->notified || w->timedOut) {
            ++i;
        } else if (w->vm) {
            // Its thread takes it from the list (`settleAsyncWaits`). One that ran out of time is not woken.
            if (w->timed && w->deadline <= now) {
                w->timedOut = true;
            } else {
                w->notified = true;
                ++woken;
            }
            list.asyncReady.notify_all();
            ++i;
        } else {
            w->notified = true;
            ++woken;
            list.all.erase(list.all.begin() + std::ptrdiff_t(i));
            w->wake.notify_one();
        }
    }
    return JSValue::int32(woken);
}

NATIVE(atomicsPause)
{
    UNUSED();
    const JSValue n = arg(args, argc, 0);
    if (!n.isUndefined() && !(n.isNumber() && n.asNumber() == std::trunc(n.asNumber()) && std::isfinite(n.asNumber())))
        return typeError(vm, "Atomics.pause takes an integer");
    return JSValue::undefined();
}

}  // namespace

double settleAsyncWaits(VM& vm, double waitMs)
{
    WaiterList& list = waiters();
    if (list.asyncCount.load() == 0)
        return -1;
    std::vector<Waiter*> ready;
    double next = -1;
    {
        std::unique_lock<std::mutex> lock(list.mutex);
        const auto limit = std::chrono::steady_clock::now() +
                           std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                               std::chrono::duration<double, std::milli>(waitMs < 1e12 ? waitMs : 1e12));
        for (;;) {
            const auto now = std::chrono::steady_clock::now();
            bool pending = false, timed = false;
            std::chrono::steady_clock::time_point first;
            for (std::size_t i = 0; i < list.all.size();) {
                Waiter* w = list.all[i];
                if (w->vm != &vm) {
                    ++i;
                } else if (w->notified || w->timedOut || (w->timed && w->deadline <= now)) {
                    ready.push_back(w);
                    list.all.erase(list.all.begin() + std::ptrdiff_t(i));
                    --list.asyncCount;
                } else {
                    if (w->timed && (!timed || w->deadline < first))
                        first = w->deadline;
                    timed = timed || w->timed;
                    pending = true;
                    ++i;
                }
            }
            next = !pending ? -1
                   : !timed ? std::numeric_limits<double>::infinity()
                            : std::chrono::duration<double, std::milli>(first - now).count();
            if (!ready.empty() || !pending || !(waitMs > 0) || now >= limit)
                break;
            list.asyncReady.wait_until(lock, timed && first < limit ? first : limit);
        }
    }
    for (Waiter* w : ready) {
        unhold(w->promise);
        Handle promise = Handle::adopt(w->promise);
        Handle outcome = Handle::adopt(makeString(vm, std::string_view(w->notified ? "ok" : "timed-out")));
        delete w;
        hostSettlePromise(vm, promise.get(), false, outcome.get());
    }
    return next;
}

void dropAsyncWaits(VM& vm) noexcept
{
    WaiterList& list = waiters();
    if (list.asyncCount.load() == 0)
        return;
    std::vector<Waiter*> mine;
    {
        std::lock_guard<std::mutex> lock(list.mutex);
        for (std::size_t i = 0; i < list.all.size();) {
            if (list.all[i]->vm == &vm) {
                mine.push_back(list.all[i]);
                list.all.erase(list.all.begin() + std::ptrdiff_t(i));
                --list.asyncCount;
            } else {
                ++i;
            }
        }
    }
    for (Waiter* w : mine) {
        unhold(w->promise);
        delete w;
    }
}

void installAtomics(VM& vm)
{
    JSObject* atomics = vm.newObject(vm.protos.object);
    Handle keep = Handle::adopt(toJSValue(atomics));
    method(vm, atomics, "load", atomicsRead, 2);
    method(vm, atomics, "store", atomicsStore, 3);
    method(vm, atomics, "add", atomicsReadModifyWrite, 3, reinterpret_cast<void*>(0));
    method(vm, atomics, "sub", atomicsReadModifyWrite, 3, reinterpret_cast<void*>(1));
    method(vm, atomics, "and", atomicsReadModifyWrite, 3, reinterpret_cast<void*>(2));
    method(vm, atomics, "or", atomicsReadModifyWrite, 3, reinterpret_cast<void*>(3));
    method(vm, atomics, "xor", atomicsReadModifyWrite, 3, reinterpret_cast<void*>(4));
    method(vm, atomics, "exchange", atomicsReadModifyWrite, 3, reinterpret_cast<void*>(5));
    method(vm, atomics, "compareExchange", atomicsCompareExchange, 4);
    method(vm, atomics, "isLockFree", atomicsIsLockFree, 1);
    method(vm, atomics, "wait", atomicsWait, 4);
    method(vm, atomics, "waitAsync", atomicsWait, 4, reinterpret_cast<void*>(1));
    method(vm, atomics, "notify", atomicsNotify, 3);
    method(vm, atomics, "pause", atomicsPause, 0);
    atomics->putOwn(vm, vm.atoms.symToStringTag, makeString(vm, std::string_view("Atomics")), attr::kConfigurable);
    retain(keep.get());
    defineGlobal(vm, "Atomics", keep.get());
}

}  // namespace bi
}  // namespace vm
}  // namespace internal
}  // namespace script
