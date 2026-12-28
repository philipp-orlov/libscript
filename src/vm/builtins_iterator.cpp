// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The global Iterator: Iterator.from, Iterator.concat, and the helpers on %Iterator.prototype% (map, filter, take, drop,
// flatMap, and the consuming reduce, toArray, forEach, some, every, find).

#include <typeinfo>
#include <cmath>
#include <limits>

#include "builtins_util.hpp"
#include "script/internal/vm/convert.hpp"
#include "script/internal/vm/operators.hpp"

namespace script {
namespace internal {
namespace vm {
namespace bi {

namespace {

enum class Kind : std::uint8_t { Map, Filter, Take, Drop, FlatMap, Concat, Wrap, Chunks, Windows, Zip };

struct Helper : NativeState
{
    Kind kind;
    enum State : std::uint8_t { Start, Yielded, Running, Done } state = Start;
    Handle iterator, next;     ///< the underlying iterator, and its `next`
    Handle fn;                 ///< map, filter and flatMap's function
    double remaining = 0;      ///< take and drop
    double counter = 0;
    Handle innerIterator, innerNext;                     ///< flatMap's and concat's current iterable
    bool inInner = false;
    internal::Vec<Handle> iterables, methods;              ///< concat's; zip's iterators and their `next`s
    std::size_t at = 0;
    internal::Vec<Handle> buffer;                          ///< windows' elements so far
    bool allowPartial = false;                   ///< windows: a last window that is not full is given too
    bool exhausted = false;                      ///< chunks, windows: the underlying iterator said it is done
    enum Mode : std::uint8_t { Shortest, Longest, Strict } mode = Shortest;  ///< zip's
    internal::Vec<Handle> padding, keys;                   ///< zip's: what stands for an iterator that is done; zipKeyed's names
    bool keyed = false;
    Vec<bool> open;                              ///< zip's: the iterators not yet done or closed

    void values(Vec<JSValue>& out) const override
    {
        for (const Handle* h : {&iterator, &next, &fn, &innerIterator, &innerNext})
            out.push_back(h->get());
        for (const Handle& h : iterables)
            out.push_back(h.get());
        for (const internal::Vec<Handle>* list : {&methods, &buffer, &padding, &keys})
            for (const Handle& h : *list)
                out.push_back(h.get());
    }
    void clear(VM&) noexcept override
    {
        iterator = next = fn = innerIterator = innerNext = Handle();
        for (internal::Vec<Handle>* list : {&iterables, &methods, &buffer, &padding, &keys})
            list->clear();
    }
};

Helper* helperOf(JSValue v)
{
    if (isObject(v) && asObject(v)->cls() == ObjClass::Iterator)
        if (Rare* r = asObject(v)->rare(); r && r->ext)
            return &typeid(*r->ext) == &typeid(Helper) ? static_cast<Helper*>(r->ext) : nullptr;
    return nullptr;
}

/// IteratorClose. With `throwing` the exception already pending stays and whatever closing raises is dropped; otherwise a
/// failure of closing is the exception. False when an exception is pending afterwards.
bool closeIterator(VM& vm, JSValue iterator, bool throwing)
{
    JSValue saved = JSValue::undefined();
    ErrorCode savedCode = ErrorCode::Ok;
    if (throwing) {
        saved = vm.exception;
        savedCode = vm.exceptionCode;
        vm.exception = JSValue::undefined();
        vm.exceptionCode = ErrorCode::Ok;
    }
    bool ok = true;
    JSValue ret = getProperty(vm, iterator, vm.atoms.return_);
    if (ret.isException()) {
        ok = false;
    } else {
        Handle retKeep = Handle::adopt(ret);
        if (!ret.isNullish()) {
            if (!isFunction(ret)) {
                vm.throwError(ErrorCode::TypeError, "iterator.return is not a function");
                ok = false;
            } else {
                JSValue r = vm.call(ret, iterator, nullptr, 0);
                if (r.isException()) {
                    ok = false;
                } else {
                    if (!throwing && !isObject(r)) {
                        vm.throwError(ErrorCode::TypeError, "iterator.return() did not return an object");
                        ok = false;
                    }
                    release(r);
                }
            }
        }
    }
    if (throwing) {
        vm.clearException();
        vm.exception = saved;
        vm.exceptionCode = savedCode;
        return false;
    }
    return ok;
}

/// GetIteratorDirect: the object itself and its `next`.
bool iteratorDirect(VM& vm, JSValue obj, Handle* iterator, Handle* next)
{
    *iterator = Handle::retained(obj);
    JSValue n = getProperty(vm, obj, vm.atoms.next);
    if (n.isException())
        return false;
    *next = Handle::adopt(n);
    return true;
}

/// GetIteratorFlattenable. `strings` accepts a string primitive.
bool iteratorFlattenable(VM& vm, JSValue obj, bool strings, Handle* iterator, Handle* next)
{
    if (!isObject(obj) && !(strings && isString(obj))) {
        vm.throwError(ErrorCode::TypeError, describe(vm, obj) + " is not an object");
        return false;
    }
    JSValue method = getProperty(vm, obj, vm.atoms.symIterator);
    if (method.isException())
        return false;
    Handle methodKeep = Handle::adopt(method);
    JSValue it;
    if (method.isNullish()) {
        it = obj;
        retain(it);
    } else {
        if (!isFunction(method)) {
            vm.throwError(ErrorCode::TypeError, "Symbol.iterator is not a function");
            return false;
        }
        it = vm.call(method, obj, nullptr, 0);
        if (it.isException())
            return false;
    }
    Handle itKeep = Handle::adopt(it);
    if (!isObject(it)) {
        vm.throwError(ErrorCode::TypeError, "iterator is not an object");
        return false;
    }
    if (!iteratorDirect(vm, it, iterator, next))
        return false;
    return true;
}

JSValue newHelperObject(VM& vm, Helper* state, JSObject* proto)
{
    // `proto` is one of the VM's own.
    std::unique_ptr<Helper> owned(state);
    JSObject* o = vm.newObject(proto);
    Handle keep = Handle::adopt(toJSValue(o));
    o->h.cls = std::uint8_t(ObjClass::Iterator);
    o->rareOf(vm).ext = owned.release();
    return keep.take();
}

/// The step of the underlying iterator of `h` with a failure closing it: 1 value in `*out`, 0 done, -1 exception.
int underlyingStep(VM& vm, Helper* h, JSValue* out)
{
    if (!isFunction(h->next.get())) {
        vm.throwError(ErrorCode::TypeError, "iterator.next is not a function");
        return -1;
    }
    return iteratorStep(vm, h->iterator.get(), h->next.get(), out);
}

/// IteratorCloseAll of zip's open iterators, the last first. With `throwing` the pending exception stays; otherwise
/// the first failure of a close is the exception, and stays over the later ones. False with an exception pending.
bool closeAll(VM& vm, Helper* h, bool throwing)
{
    for (std::size_t i = h->iterables.size(); i-- > 0;) {
        if (!h->open[i])
            continue;
        h->open[i] = false;
        if (!closeIterator(vm, h->iterables[i].get(), throwing))
            throwing = true;
    }
    return !throwing;
}

/// IteratorStep: 1 when the iterator gave a result that is not done, 0 when done, -1 with an exception. The value is
/// not read.
int stepDone(VM& vm, JSValue iterator, JSValue next)
{
    if (!isFunction(next)) {
        vm.throwError(ErrorCode::TypeError, "iterator.next is not a function");
        return -1;
    }
    Handle r = Handle::adopt(vm.call(next, iterator, nullptr, 0));
    if (r.get().isException())
        return -1;
    if (!isObject(r.get())) {
        vm.throwError(ErrorCode::TypeError, "iterator.next() did not return an object");
        return -1;
    }
    Handle done = Handle::adopt(getProperty(vm, r.get(), vm.atoms.done));
    if (done.get().isException())
        return -1;
    return toBoolean(done.get()) ? 0 : 1;
}

template <class List>
JSValue arrayOf(VM& vm, const List& values)
{
    JSArray* a = vm.newArray(vm.protos.array);
    for (const Handle& v : values) {
        retain(v.get());
        a->append(vm, v.get());
    }
    return toJSValue(a);
}

NATIVE(helperNext);

/// One step of a helper: 1 with `*out`, 0 when it is done, -1 with an exception pending.
int helperStep(VM& vm, Helper* h, JSValue* out)
{
    JSValue v;
    switch (h->kind) {
        case Kind::Map: {
            const int s = underlyingStep(vm, h, &v);
            if (s <= 0)
                return s;
            Handle vk = Handle::adopt(v);
            JSValue args[2] = {v, JSValue::boxNumber(h->counter++)};
            JSValue r = vm.call(h->fn.get(), JSValue::undefined(), args, 2);
            if (r.isException()) {
                closeIterator(vm, h->iterator.get(), true);
                return -1;
            }
            *out = r;
            return 1;
        }
        case Kind::Filter: {
            for (;;) {
                const int s = underlyingStep(vm, h, &v);
                if (s <= 0)
                    return s;
                Handle vk = Handle::adopt(v);
                JSValue args[2] = {v, JSValue::boxNumber(h->counter++)};
                JSValue r = vm.call(h->fn.get(), JSValue::undefined(), args, 2);
                if (r.isException()) {
                    closeIterator(vm, h->iterator.get(), true);
                    return -1;
                }
                const bool keep = toBoolean(r);
                release(r);
                if (keep) {
                    retain(v);
                    *out = v;
                    return 1;
                }
            }
        }
        case Kind::Take: {
            if (h->remaining == 0) {
                if (!closeIterator(vm, h->iterator.get(), false))
                    return -1;
                return 0;
            }
            if (h->remaining != std::numeric_limits<double>::infinity())
                h->remaining -= 1;
            const int s = underlyingStep(vm, h, &v);
            if (s <= 0)
                return s;
            *out = v;
            return 1;
        }
        case Kind::Drop: {
            while (h->remaining > 0) {
                if (h->remaining != std::numeric_limits<double>::infinity())
                    h->remaining -= 1;
                // (A dropped result's value is not read.)
                const int s = stepDone(vm, h->iterator.get(), h->next.get());
                if (s <= 0)
                    return s;
            }
            const int s = underlyingStep(vm, h, &v);
            if (s <= 0)
                return s;
            *out = v;
            return 1;
        }
        case Kind::FlatMap: {
            for (;;) {
                if (h->inInner) {
                    JSValue inner;
                    const int s = iteratorStep(vm, h->innerIterator.get(), h->innerNext.get(), &inner);
                    if (s < 0) {
                        closeIterator(vm, h->iterator.get(), true);
                        return -1;
                    }
                    if (s == 1) {
                        *out = inner;
                        return 1;
                    }
                    h->inInner = false;
                    continue;
                }
                const int s = underlyingStep(vm, h, &v);
                if (s <= 0)
                    return s;
                Handle vk = Handle::adopt(v);
                JSValue args[2] = {v, JSValue::boxNumber(h->counter++)};
                JSValue mapped = vm.call(h->fn.get(), JSValue::undefined(), args, 2);
                if (mapped.isException()) {
                    closeIterator(vm, h->iterator.get(), true);
                    return -1;
                }
                Handle mk = Handle::adopt(mapped);
                if (!iteratorFlattenable(vm, mapped, false, &h->innerIterator, &h->innerNext)) {
                    closeIterator(vm, h->iterator.get(), true);
                    return -1;
                }
                h->inInner = true;
            }
        }
        case Kind::Concat: {
            for (;;) {
                if (h->inInner) {
                    JSValue inner;
                    const int s = iteratorStep(vm, h->innerIterator.get(), h->innerNext.get(), &inner);
                    if (s < 0)
                        return -1;
                    if (s == 1) {
                        *out = inner;
                        return 1;
                    }
                    h->inInner = false;
                    continue;
                }
                if (h->at >= h->iterables.size())
                    return 0;
                JSValue it = vm.call(h->methods[h->at].get(), h->iterables[h->at].get(), nullptr, 0);
                ++h->at;
                if (it.isException())
                    return -1;
                Handle itKeep = Handle::adopt(it);
                if (!isObject(it)) {
                    vm.throwError(ErrorCode::TypeError, "iterator is not an object");
                    return -1;
                }
                if (!iteratorDirect(vm, it, &h->innerIterator, &h->innerNext))
                    return -1;
                h->inInner = true;
            }
        }
        case Kind::Chunks: {
            if (h->exhausted)
                return 0;
            Vec<Handle> chunk;
            for (;;) {
                const int s = underlyingStep(vm, h, &v);
                if (s < 0)
                    return -1;
                if (s == 0) {
                    h->exhausted = true;
                    if (chunk.empty())
                        return 0;
                    break;
                }
                chunk.push_back(Handle::adopt(v));
                if (double(chunk.size()) == h->remaining)
                    break;
            }
            *out = arrayOf(vm, chunk);
            return 1;
        }
        case Kind::Windows: {
            if (h->exhausted)
                return 0;
            for (;;) {
                const int s = underlyingStep(vm, h, &v);
                if (s < 0)
                    return -1;
                if (s == 0) {
                    h->exhausted = true;
                    if (!h->allowPartial || h->buffer.empty() || double(h->buffer.size()) >= h->remaining)
                        return 0;
                    break;
                }
                if (double(h->buffer.size()) == h->remaining)
                    h->buffer.erase(h->buffer.begin());
                h->buffer.push_back(Handle::adopt(v));
                if (double(h->buffer.size()) == h->remaining)
                    break;
            }
            *out = arrayOf(vm, h->buffer);
            return 1;
        }
        case Kind::Zip: {
            const std::size_t n = h->iterables.size();
            if (n == 0)
                return 0;
            Vec<Handle> results;
            for (std::size_t i = 0; i < n; ++i) {
                if (!h->open[i]) {  // (longest: an iterator that is done)
                    results.push_back(h->padding[i]);
                    continue;
                }
                const int s = iteratorStep(vm, h->iterables[i].get(), h->methods[i].get(), &v);
                if (s == 1) {
                    results.push_back(Handle::adopt(v));
                    continue;
                }
                h->open[i] = false;
                if (s < 0) {
                    closeAll(vm, h, true);
                    return -1;
                }
                if (h->mode == Helper::Shortest)
                    return closeAll(vm, h, false) ? 0 : -1;
                if (h->mode == Helper::Strict) {
                    // The first one is done: so must the others be, each at its next step.
                    bool same = i == 0;
                    for (std::size_t k = 1; same && k < n; ++k) {
                        const int open = stepDone(vm, h->iterables[k].get(), h->methods[k].get());
                        if (open == 1)
                            same = false;
                        else
                            h->open[k] = false;
                        if (open < 0) {
                            closeAll(vm, h, true);
                            return -1;
                        }
                    }
                    if (same)
                        return 0;
                    vm.throwError(ErrorCode::TypeError, "Iterator.zip: the iterators of a strict zip are not of one length");
                    closeAll(vm, h, true);
                    return -1;
                }
                if (std::find(h->open.begin(), h->open.end(), true) == h->open.end())
                    return 0;
                results.push_back(h->padding[i]);
            }
            if (!h->keyed) {
                *out = arrayOf(vm, results);
                return 1;
            }
            JSObject* o = vm.newObject(static_cast<JSObject*>(nullptr));
            Handle keep = Handle::adopt(toJSValue(o));
            for (std::size_t i = 0; i < n; ++i) {
                retain(results[i].get());
                if (!defineOwn(vm, o, static_cast<Key>(h->keys[i].get().asCell()), results[i].get(), attr::kDefault))
                    return -1;
            }
            *out = keep.take();
            return 1;
        }
        case Kind::Wrap: break;
    }
    return 0;
}

NATIVE(helperNext)
{
    UNUSED();
    Helper* h = helperOf(self);
    if (!h || h->kind == Kind::Wrap)
        return typeError(vm, "next method called on an incompatible receiver");
    if (h->state == Helper::Running)
        return typeError(vm, "Generator is already running");
    if (h->state == Helper::Done)
        return iterResult(vm, JSValue::undefined(), true);
    h->state = Helper::Running;
    JSValue out = JSValue::undefined();
    const int s = helperStep(vm, h, &out);
    if (s < 0) {
        h->state = Helper::Done;
        return JSValue::exception();
    }
    if (s == 0) {
        h->state = Helper::Done;
        return iterResult(vm, JSValue::undefined(), true);
    }
    h->state = Helper::Yielded;
    return iterResult(vm, out, false);
}

NATIVE(helperReturn)
{
    UNUSED();
    Helper* h = helperOf(self);
    if (!h || h->kind == Kind::Wrap)
        return typeError(vm, "return method called on an incompatible receiver");
    if (h->state == Helper::Running)
        return typeError(vm, "Generator is already running");
    if (h->state == Helper::Done)
        return iterResult(vm, JSValue::undefined(), true);
    // A helper that has given a value is running while its iterators are closed: closing one may not come back here.
    h->state = h->state == Helper::Yielded ? Helper::Running : Helper::Done;
    struct Finish
    {
        Helper* h;
        ~Finish() { h->state = Helper::Done; }
    } finish{h};
    if (h->kind == Kind::Zip)
        return closeAll(vm, h, false) ? iterResult(vm, JSValue::undefined(), true) : JSValue::exception();
    const bool wasInner = h->inInner;
    if (wasInner && !closeIterator(vm, h->innerIterator.get(), false)) {
        closeIterator(vm, h->iterator.get(), true);
        return JSValue::exception();
    }
    if (h->kind != Kind::Concat && isObject(h->iterator.get()) && !closeIterator(vm, h->iterator.get(), false))
        return JSValue::exception();
    return iterResult(vm, JSValue::undefined(), true);
}

// ----------------------------------------------------------------- helpers ---

JSValue makeHelper(VM& vm, JSValue self, Kind kind, JSValue fn, double count, const char* name)
{
    if (!isObject(self))
        return typeError(vm, std::string("Iterator.prototype.") + name + " called on non-object");
    auto h = std::make_unique<Helper>();
    h->kind = kind;
    h->remaining = count;
    h->iterator = Handle::retained(self);
    h->fn = Handle::retained(fn);
    JSValue n = getProperty(vm, self, vm.atoms.next);
    if (n.isException())
        return n;
    h->next = Handle::adopt(n);
    return newHelperObject(vm, h.release(), vm.protos.iteratorHelper);
}

NATIVE(iteratorMap)
{
    UNUSED();
    const auto which = reinterpret_cast<std::intptr_t>(data);  // 0 map, 1 filter, 4 flatMap
    static const char* const names[] = {"map", "filter", "take", "drop", "flatMap"};
    if (!isObject(self))
        return typeError(vm, std::string("Iterator.prototype.") + names[which] + " called on non-object");
    const JSValue fn = arg(args, argc, 0);
    if (!isFunction(fn)) {
        closeIterator(vm, self, true);
        vm.throwError(ErrorCode::TypeError, describe(vm, fn) + " is not a function");
        return JSValue::exception();
    }
    return makeHelper(vm, self, which == 0 ? Kind::Map : which == 1 ? Kind::Filter : Kind::FlatMap, fn, 0, names[which]);
}

/// take (data 2) and drop (3).
NATIVE(iteratorTake)
{
    UNUSED();
    const bool take = reinterpret_cast<std::intptr_t>(data) == 2;
    if (!isObject(self))
        return typeError(vm, std::string("Iterator.prototype.") + (take ? "take" : "drop") + " called on non-object");
    double limit;
    if (!toNumber(vm, arg(args, argc, 0), &limit)) {
        closeIterator(vm, self, true);
        return JSValue::exception();
    }
    if (limit != limit || (!std::isinf(limit) && limit > 9007199254740991.0)) {
        vm.throwError(ErrorCode::RangeError, "limit must be a number of at most 2**53 - 1, or Infinity");
        closeIterator(vm, self, true);
        return JSValue::exception();
    }
    limit = std::trunc(limit);
    if (limit < 0) {
        vm.throwError(ErrorCode::RangeError, "limit must be non-negative");
        closeIterator(vm, self, true);
        return JSValue::exception();
    }
    return makeHelper(vm, self, take ? Kind::Take : Kind::Drop, JSValue::undefined(), limit, take ? "take" : "drop");
}

/// `error` over the pending exception, after the iterator is closed: what a method does with an argument it refuses.
JSValue refuse(VM& vm, JSValue iterator, ErrorCode code, const char* message)
{
    vm.throwError(code, message);
    closeIterator(vm, iterator, true);
    return JSValue::exception();
}

/// chunks (data 0) and windows (1).
NATIVE(iteratorChunks)
{
    UNUSED();
    const bool windows = data != nullptr;
    if (!isObject(self))
        return typeError(vm, std::string("Iterator.prototype.") + (windows ? "windows" : "chunks") + " called on non-object");
    const JSValue size = arg(args, argc, 0);
    if (!size.isNumber() || size.asNumber() != std::trunc(size.asNumber()) || std::isinf(size.asNumber()))
        return refuse(vm, self, ErrorCode::TypeError, "the size must be an integer");
    if (size.asNumber() < 1 || size.asNumber() > 4294967295.0)
        return refuse(vm, self, ErrorCode::RangeError, "the size must be from 1 to 2**32 - 1");
    bool allowPartial = false;
    if (windows && !arg(args, argc, 1).isUndefined()) {
        const JSValue undersized = args[1];
        allowPartial = isString(undersized) && asString(undersized)->text() == StringView(u"allow-partial");
        if (!allowPartial && !(isString(undersized) && asString(undersized)->text() == StringView(u"only-full")))
            return refuse(vm, self, ErrorCode::TypeError, "undersized must be 'only-full' or 'allow-partial'");
    }
    const JSValue made = makeHelper(vm, self, windows ? Kind::Windows : Kind::Chunks, JSValue::undefined(), size.asNumber(), "chunks");
    if (!made.isException())
        helperOf(made)->allowPartial = allowPartial;
    return made;
}

/// `Iterator.prototype.includes(searchElement, skippedElements)`.
NATIVE(iteratorIncludes)
{
    UNUSED();
    if (!isObject(self))
        return typeError(vm, "Iterator.prototype.includes called on non-object");
    double toSkip = 0;
    if (const JSValue skipped = arg(args, argc, 1); !skipped.isUndefined()) {
        if (!skipped.isNumber() || (skipped.asNumber() != std::trunc(skipped.asNumber()) && !std::isinf(skipped.asNumber())) ||
            skipped.asNumber() != skipped.asNumber())
            return refuse(vm, self, ErrorCode::TypeError, "skippedElements must be an integer or an infinity");
        toSkip = skipped.asNumber();
        if (toSkip < 0 || (!std::isinf(toSkip) && toSkip > 9007199254740991.0))
            return refuse(vm, self, ErrorCode::RangeError, "skippedElements is out of range");
    }
    Handle iterator, next;
    if (!iteratorDirect(vm, self, &iterator, &next))
        return JSValue::exception();
    if (!isFunction(next.get()))
        return typeError(vm, "iterator.next is not a function");
    for (double skipped = 0;;) {
        JSValue v;
        const int s = iteratorStep(vm, iterator.get(), next.get(), &v);
        if (s < 0)
            return JSValue::exception();
        if (s == 0)
            return JSValue::boolean(false);
        Handle keep = Handle::adopt(v);
        if (skipped < toSkip)
            skipped += 1;
        else if (sameValueZero(v, arg(args, argc, 0)))
            return closeIterator(vm, iterator.get(), false) ? JSValue::boolean(true) : JSValue::exception();
    }
}

/// `Iterator.prototype.join(separator)`.
NATIVE(iteratorJoin)
{
    UNUSED();
    if (!isObject(self))
        return typeError(vm, "Iterator.prototype.join called on non-object");
    String separator = u",";
    if (!arg(args, argc, 0).isUndefined()) {
        Handle text = Handle::adopt(toStringValue(vm, args[0]));
        if (text.get().isException()) {
            closeIterator(vm, self, true);
            return JSValue::exception();
        }
        separator = String(asString(text.get())->text());
    }
    Handle iterator, next;
    if (!iteratorDirect(vm, self, &iterator, &next))
        return JSValue::exception();
    if (!isFunction(next.get()))
        return typeError(vm, "iterator.next is not a function");
    String joined;
    for (bool first = true;; first = false) {
        JSValue v;
        const int s = iteratorStep(vm, iterator.get(), next.get(), &v);
        if (s < 0)
            return JSValue::exception();
        if (s == 0)
            return makeBuilt(vm, joined);
        Handle keep = Handle::adopt(v);
        if (!first)
            joined += separator;
        if (v.isNullish())
            continue;
        Handle text = Handle::adopt(toStringValue(vm, v));
        if (text.get().isException()) {
            closeIterator(vm, iterator.get(), true);
            return JSValue::exception();
        }
        joined += asString(text.get())->text();
        if (joined.size() > ContextImpl::kMaxStringLength) {
            vm.throwError(ErrorCode::RangeError, "Invalid string length");
            closeIterator(vm, iterator.get(), true);
            return JSValue::exception();
        }
    }
}

/// `Iterator.zip(iterables, options)` (data 0) and `Iterator.zipKeyed` (1).
NATIVE(iteratorZip)
{
    UNUSED();
    const bool keyed = data != nullptr;
    const JSValue iterables = arg(args, argc, 0), options = arg(args, argc, 1);
    if (!isObject(iterables))
        return typeError(vm, describe(vm, iterables) + " is not an object");
    if (!options.isUndefined() && !isObject(options))
        return typeError(vm, "the options of Iterator.zip must be an object");
    auto h = std::make_unique<Helper>();
    h->kind = Kind::Zip;
    h->keyed = keyed;
    Handle paddingOption;
    if (isObject(options)) {
        Key modeKey = vm.internKey(std::string_view("mode"));
        Handle mode = Handle::adopt(getProperty(vm, options, modeKey));
        detail::decRef(modeKey);
        if (mode.get().isException())
            return JSValue::exception();
        if (!mode.get().isUndefined()) {
            const StringView m = isString(mode.get()) ? asString(mode.get())->text() : StringView();
            if (m == StringView(u"longest"))
                h->mode = Helper::Longest;
            else if (m == StringView(u"strict"))
                h->mode = Helper::Strict;
            else if (!isString(mode.get()) || m != StringView(u"shortest"))
                return typeError(vm, "mode must be 'shortest', 'longest' or 'strict'");
        }
        if (h->mode == Helper::Longest) {
            Key paddingKey = vm.internKey(std::string_view("padding"));
            paddingOption = Handle::adopt(getProperty(vm, options, paddingKey));
            detail::decRef(paddingKey);
            if (paddingOption.get().isException())
                return JSValue::exception();
            if (!paddingOption.get().isUndefined() && !isObject(paddingOption.get()))
                return typeError(vm, "padding must be an object");
        }
    }
    Helper* z = h.get();
    // The iterators opened so far are closed when a later step fails.
    const auto fail = [&]() {
        closeAll(vm, z, true);
        return JSValue::exception();
    };
    const auto add = [&](JSValue iterable) {
        Handle iterator, next;
        if (!iteratorFlattenable(vm, iterable, false, &iterator, &next))
            return false;
        z->iterables.push_back(iterator);
        z->methods.push_back(next);
        z->open.push_back(true);
        return true;
    };
    if (!keyed) {
        Handle input, inputNext;
        if (!getIterator(vm, iterables, &input, &inputNext))
            return JSValue::exception();
        for (;;) {
            JSValue v;
            const int s = iteratorStep(vm, input.get(), inputNext.get(), &v);
            if (s < 0)
                return fail();
            if (s == 0)
                break;
            Handle keep = Handle::adopt(v);
            if (!add(v)) {
                closeAll(vm, z, true);
                closeIterator(vm, input.get(), true);
                return JSValue::exception();
            }
        }
    } else {
        Vec<Handle> allKeys;
        if (!objOwnKeys(vm, asObject(iterables), allKeys))
            return JSValue::exception();
        for (const Handle& k : allKeys) {
            const Key key = static_cast<Key>(k.get().asCell());
            PropDesc d;
            const int has = objGetOwnProperty(vm, asObject(iterables), key, &d);
            if (has < 0)
                return fail();
            if (has == 0 || !d.enumerable)
                continue;
            Handle v = Handle::adopt(getProperty(vm, iterables, key));
            if (v.get().isException())
                return fail();
            if (v.get().isUndefined())
                continue;
            if (!add(v.get()))
                return fail();
            z->keys.push_back(k);
        }
    }
    const std::size_t count = z->iterables.size();
    if (z->mode == Helper::Longest) {
        if (paddingOption.get().isUndefined() || !isObject(paddingOption.get())) {
            z->padding.resize(count);
        } else if (keyed) {
            for (const Handle& k : z->keys) {
                Handle v = Handle::adopt(getProperty(vm, paddingOption.get(), static_cast<Key>(k.get().asCell())));
                if (v.get().isException())
                    return fail();
                z->padding.push_back(v);
            }
        } else {
            Handle padding, paddingNext;
            if (!getIterator(vm, paddingOption.get(), &padding, &paddingNext))
                return fail();
            bool usingIterator = true;
            for (std::size_t i = 0; i < count; ++i) {
                JSValue v = JSValue::undefined();
                if (usingIterator) {
                    const int s = iteratorStep(vm, padding.get(), paddingNext.get(), &v);
                    if (s < 0)
                        return fail();
                    if (s == 0) {
                        usingIterator = false;
                        v = JSValue::undefined();
                    }
                }
                z->padding.push_back(Handle::adopt(v));
            }
            if (usingIterator && !closeIterator(vm, padding.get(), false))
                return fail();
        }
    }
    return newHelperObject(vm, h.release(), vm.protos.iteratorHelper);
}

/// reduce (0), toArray (1), forEach (2), some (3), every (4), find (5).
NATIVE(iteratorConsume)
{
    UNUSED();
    static const char* const names[] = {"reduce", "toArray", "forEach", "some", "every", "find"};
    const int which = int(reinterpret_cast<std::intptr_t>(data));
    if (!isObject(self))
        return typeError(vm, std::string("Iterator.prototype.") + names[which] + " called on non-object");
    JSValue fn = arg(args, argc, 0);
    if (which != 1 && !isFunction(fn)) {
        closeIterator(vm, self, true);
        vm.throwError(ErrorCode::TypeError, describe(vm, fn) + " is not a function");
        return JSValue::exception();
    }
    Handle iterator, next;
    if (!iteratorDirect(vm, self, &iterator, &next))
        return JSValue::exception();
    JSArray* list = which == 1 ? vm.newArray(vm.protos.array) : nullptr;
    Handle listKeep = list ? Handle::adopt(toJSValue(list)) : Handle();
    Handle acc;
    double counter = 0;
    bool haveAcc = false;
    if (which == 0) {
        if (argc >= 2) {
            acc = Handle::retained(args[1]);
            haveAcc = true;
        }
    }
    for (;;) {
        JSValue v;
        if (!isFunction(next.get())) {
            vm.throwError(ErrorCode::TypeError, "iterator.next is not a function");
            return JSValue::exception();
        }
        const int s = iteratorStep(vm, iterator.get(), next.get(), &v);
        if (s < 0)
            return JSValue::exception();
        if (s == 0)
            break;
        Handle vk = Handle::adopt(v);
        if (which == 1) {
            retain(v);
            list->append(vm, v);
            continue;
        }
        if (which == 0 && !haveAcc) {
            acc = Handle::retained(v);
            haveAcc = true;
            counter = 1;
            continue;
        }
        JSValue r;
        if (which == 0) {
            JSValue callArgs[3] = {acc.get(), v, JSValue::boxNumber(counter++)};
            r = vm.call(fn, JSValue::undefined(), callArgs, 3);
        } else {
            JSValue callArgs[2] = {v, JSValue::boxNumber(counter++)};
            r = vm.call(fn, JSValue::undefined(), callArgs, 2);
        }
        if (r.isException()) {
            closeIterator(vm, iterator.get(), true);
            return r;
        }
        Handle rk = Handle::adopt(r);
        switch (which) {
            case 0: acc = Handle::retained(r); break;
            case 3:
                if (toBoolean(r)) {
                    if (!closeIterator(vm, iterator.get(), false))
                        return JSValue::exception();
                    return JSValue::boolean(true);
                }
                break;
            case 4:
                if (!toBoolean(r)) {
                    if (!closeIterator(vm, iterator.get(), false))
                        return JSValue::exception();
                    return JSValue::boolean(false);
                }
                break;
            case 5:
                if (toBoolean(r)) {
                    if (!closeIterator(vm, iterator.get(), false))
                        return JSValue::exception();
                    retain(v);
                    return v;
                }
                break;
            default: break;
        }
    }
    switch (which) {
        case 0:
            if (!haveAcc)
                return typeError(vm, "Reduce of empty iterator with no initial value");
            retain(acc.get());
            return acc.get();
        case 1: return listKeep.take();
        case 3: return JSValue::boolean(false);
        case 4: return JSValue::boolean(true);
        default: return JSValue::undefined();
    }
}

// ------------------------------------------------------------- the global ---

NATIVE(iteratorCtor)
{
    UNUSED();
    if (vm.newTarget.isUndefined() || !isObject(self))
        return typeError(vm, "Constructor Iterator requires 'new'");
    JSValue p = getProperty(vm, vm.newTarget, vm.atoms.prototype);
    if (p.isException())
        return p;
    const bool direct = isObject(p) && asObject(p) == vm.protos.iterator;
    release(p);
    if (direct)
        return typeError(vm, "Abstract class Iterator not directly constructable");
    retain(self);
    return self;
}

NATIVE(wrapNext)
{
    UNUSED();
    Helper* h = helperOf(self);
    if (!h || h->kind != Kind::Wrap)
        return typeError(vm, "next method called on an incompatible receiver");
    return vm.call(h->next.get(), h->iterator.get(), nullptr, 0);
}

NATIVE(wrapReturn)
{
    UNUSED();
    Helper* h = helperOf(self);
    if (!h || h->kind != Kind::Wrap)
        return typeError(vm, "return method called on an incompatible receiver");
    JSValue ret = getProperty(vm, h->iterator.get(), vm.atoms.return_);
    if (ret.isException())
        return ret;
    Handle retKeep = Handle::adopt(ret);
    if (ret.isNullish())
        return iterResult(vm, JSValue::undefined(), true);
    return vm.call(ret, h->iterator.get(), nullptr, 0);
}

NATIVE(iteratorFrom)
{
    UNUSED();
    Handle iterator, next;
    if (!iteratorFlattenable(vm, arg(args, argc, 0), true, &iterator, &next))
        return JSValue::exception();
    // One that already inherits from Iterator.prototype is used as it is. (A proxy is asked for its prototype.)
    for (Handle p = iterator;;) {
        if (objGetPrototypeOf(vm, asObject(p.get()), &p) < 0)
            return JSValue::exception();
        if (!isObject(p.get()))
            break;
        if (asObject(p.get()) == vm.protos.iterator) {
            retain(iterator.get());
            return iterator.get();
        }
    }
    auto h = std::make_unique<Helper>();
    h->kind = Kind::Wrap;
    h->iterator = iterator;
    h->next = next;
    return newHelperObject(vm, h.release(), vm.protos.wrapForValidIterator);
}

NATIVE(iteratorConcat)
{
    UNUSED();
    auto h = std::make_unique<Helper>();
    h->kind = Kind::Concat;
    for (std::uint32_t i = 0; i < argc; ++i) {
        if (!isObject(args[i]))
            return typeError(vm, describe(vm, args[i]) + " is not an object");
        JSValue method = getProperty(vm, args[i], vm.atoms.symIterator);
        if (method.isException())
            return method;
        Handle mk = Handle::adopt(method);
        if (!isFunction(method))
            return typeError(vm, "Symbol.iterator is not a function");
        h->iterables.push_back(Handle::retained(args[i]));
        h->methods.push_back(Handle::retained(method));
    }
    return newHelperObject(vm, h.release(), vm.protos.iteratorHelper);
}

/// The accessors of Iterator.prototype.constructor and @@toStringTag: reading gives the value, writing makes (or changes) the
/// property on the receiver unless it is the prototype itself.
NATIVE(weirdAccessor)
{
    UNUSED();
    const auto which = reinterpret_cast<std::intptr_t>(data);  // 0 get constructor, 1 set constructor, 2 get tag, 3 set tag
    if (which == 0 || which == 2) {
        if (which == 2)
            return makeString(vm, std::string_view("Iterator"));
        Key k = vm.internKey(std::string_view("Iterator"));
        JSValue v = getProperty(vm, toJSValue(vm.global), k);
        detail::decRef(k);
        return v;
    }
    if (!isObject(self))
        return typeError(vm, "Iterator.prototype setter called on non-object");
    if (asObject(self) == vm.protos.iterator)
        return typeError(vm, "Cannot assign to read only property of Iterator.prototype");
    Key key = which == 1 ? vm.atoms.constructor : vm.atoms.symToStringTag;
    const JSValue value = arg(args, argc, 0);
    std::uint8_t attrs;
    if (!asObject(self)->findOwn(vm, key, &attrs)) {
        retain(value);
        if (!defineOwn(vm, asObject(self), key, value, attr::kDefault))
            return typeError(vm, "Cannot define property");
    } else if (!setProperty(vm, self, key, value, true)) {
        return JSValue::exception();
    }
    return JSValue::undefined();
}

}  // namespace

bool iteratorClose(VM& vm, JSValue iterator, bool throwing)
{
    return closeIterator(vm, iterator, throwing);
}

void installIteratorHelpers(VM& vm)
{
    JSObject* ip = vm.protos.iterator;
    JSFunction* ctor = constructor(vm, "Iterator", iteratorCtor, 0, ip);
    // `constructor` and @@toStringTag of %Iterator.prototype% are accessors, not data.
    ip->deleteOwn(vm, vm.atoms.constructor);
    auto accessor = [&](Key key, const char* name, std::intptr_t getterCode) {
        Key gname = vm.internKey(std::string_view(std::string("get ") + name));
        Key sname = vm.internKey(std::string_view(std::string("set ") + name));
        JSFunction* g = vm.newNativeFunction(vm.protos.function, weirdAccessor, reinterpret_cast<void*>(getterCode), gname, 0);
        Handle gk = Handle::adopt(toJSValue(g));
        JSFunction* s = vm.newNativeFunction(vm.protos.function, weirdAccessor, reinterpret_cast<void*>(getterCode + 1), sname, 1);
        Handle sk = Handle::adopt(toJSValue(s));
        defineAccessor(vm, ip, key, toJSValue(g), toJSValue(s), attr::kConfigurable);
        detail::decRef(gname);
        detail::decRef(sname);
    };
    accessor(vm.atoms.constructor, "constructor", 0);
    accessor(vm.atoms.symToStringTag, "[Symbol.toStringTag]", 2);
    method(vm, ctor, "from", iteratorFrom, 1);
    method(vm, ctor, "concat", iteratorConcat, 0);
    method(vm, ctor, "zip", iteratorZip, 1);
    method(vm, ctor, "zipKeyed", iteratorZip, 1, reinterpret_cast<void*>(1));

    method(vm, ip, "map", iteratorMap, 1, reinterpret_cast<void*>(0));
    method(vm, ip, "filter", iteratorMap, 1, reinterpret_cast<void*>(1));
    method(vm, ip, "take", iteratorTake, 1, reinterpret_cast<void*>(2));
    method(vm, ip, "drop", iteratorTake, 1, reinterpret_cast<void*>(3));
    method(vm, ip, "flatMap", iteratorMap, 1, reinterpret_cast<void*>(4));
    method(vm, ip, "reduce", iteratorConsume, 1, reinterpret_cast<void*>(0));
    method(vm, ip, "toArray", iteratorConsume, 0, reinterpret_cast<void*>(1));
    method(vm, ip, "forEach", iteratorConsume, 1, reinterpret_cast<void*>(2));
    method(vm, ip, "some", iteratorConsume, 1, reinterpret_cast<void*>(3));
    method(vm, ip, "every", iteratorConsume, 1, reinterpret_cast<void*>(4));
    method(vm, ip, "find", iteratorConsume, 1, reinterpret_cast<void*>(5));
    method(vm, ip, "includes", iteratorIncludes, 1);
    method(vm, ip, "join", iteratorJoin, 1);
    method(vm, ip, "chunks", iteratorChunks, 1);
    method(vm, ip, "windows", iteratorChunks, 1, reinterpret_cast<void*>(1));

    JSObject* helperProto = vm.newObject(ip);
    vm.setIntrinsic(&vm.protos.iteratorHelper, helperProto);
    release(toJSValue(helperProto));
    method(vm, helperProto, "next", helperNext, 0);
    method(vm, helperProto, "return", helperReturn, 0);
    helperProto->putOwn(vm, vm.atoms.symToStringTag, makeString(vm, std::string_view("Iterator Helper")), attr::kConfigurable);

    JSObject* wrapProto = vm.newObject(ip);
    vm.setIntrinsic(&vm.protos.wrapForValidIterator, wrapProto);
    release(toJSValue(wrapProto));
    method(vm, wrapProto, "next", wrapNext, 0);
    method(vm, wrapProto, "return", wrapReturn, 0);
}

}  // namespace bi
}  // namespace vm
}  // namespace internal
}  // namespace script
