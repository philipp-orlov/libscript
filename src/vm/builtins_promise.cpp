// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Promise, the job queue the host drains with `Context::runJobs`, and async functions (generators that a promise drives).
#include "script/internal/stack_guard.hpp"
#include "builtins_util.hpp"
#include "script/internal/vm/jit.hpp"

#include <cstring>

namespace script {
namespace internal {
namespace vm {

void VM::enqueueJob(int kind, JSValue a, JSValue b, JSValue c)
{
    retain(a);
    retain(b);
    retain(c);
    jobs.push_back(MicroJob{kind, jobRealm(), a, b, c});
    if (asyncContextUsed) {
        retain(asyncContext);
        jobContexts.push_back(asyncContext);
    }
}

void VM::enqueueOwned(JSValue context, int kind, JSValue a, JSValue b, JSValue c)
{
    jobs.push_back(MicroJob{kind, jobRealm(), a, b, c});
    if (asyncContextUsed) {
        retain(context);
        jobContexts.push_back(context);
    }
}

void VM::setAsyncContext(JSValue owned)
{
    if (!asyncContextUsed && !owned.isUndefined()) {
        // From now on every job carries its value: the ones queued already carry none.
        asyncContextUsed = true;
        for (std::size_t i = 0, n = jobs.size(); i < n; ++i)
            jobContexts.push_back(JSValue::undefined());
        // Set inside a job (one run before the switch): that job's value would outlive it, so the host's value around
        // the jobs is restored when the queue is empty (`runJobs`).
        if (runningJobs_)
            resetContextAfterJobs = true;
    }
    release(asyncContext);
    asyncContext = owned;
}

namespace bi {

namespace {

struct Reaction
{
    JSValue derived;  ///< the promise `then` made, or undefined for an internal reaction
    JSValue onFulfilled, onRejected;  ///< functions, or undefined to pass the outcome on
    /// The job that runs it: 0 a `then`; for an `await`, 4 (`onFulfilled` is the generator of an async function that waits,
    /// `derived` the promise of its function) or 6 (`onFulfilled` is the async generator object that waits); 8 an element of
    /// Promise.all (`combinatorValue`); 12 a `finally` (`onFulfilled` is its function, `finallyJob`).
    std::uint8_t job = 0;
};

/// The reactions of a promise after its first, in its `Rare`.
struct PromiseMore : NativeState
{
    Vec<Reaction> list;
    void values(Vec<JSValue>& out) const override
    {
        for (const Reaction& r : list) {
            out.push_back(r.derived);
            out.push_back(r.onFulfilled);
            out.push_back(r.onRejected);
        }
    }
    void clear(VM&) noexcept override { list.clear(); }
};

inline JSPromise* promiseOf(JSValue v)
{
    return isObject(v) && asObject(v)->cls() == ObjClass::Promise ? static_cast<JSPromise*>(asObject(v)) : nullptr;
}

inline PromiseMore* moreOf(JSPromise* p)
{
    Rare* const r = p->rare();
    return r ? static_cast<PromiseMore*>(r->ext) : nullptr;
}

/// A reaction of the pending promise `p`, which is handled from now on. Its job runs in the async context of now: once a
/// host has set one, a pair in place of `derived` keeps it (`takeDerived`), where that is a promise.
void addReaction(VM& vm, JSPromise* p, Reaction r)
{
    if (vm.asyncContextUsed && !vm.asyncContext.isUndefined() && promiseOf(r.derived))
        r.derived = JSValue::cell(reinterpret_cast<CellPtr>(vm.newGetterSetter(r.derived, vm.asyncContext)));
    p->h.own8 |= JSPromise::kHandled;
    if (!(p->h.own8 & JSPromise::kReaction)) {
        p->first = r.derived;
        p->onFulfilled = r.onFulfilled;
        p->onRejected = r.onRejected;
        p->h.own8 |= std::uint8_t(JSPromise::kReaction | r.job << JSPromise::kJobShift);
        return;
    }
    Rare& rare = p->rareOf(vm);
    if (!rare.ext)
        rare.ext = new PromiseMore();
    static_cast<PromiseMore*>(rare.ext)->list.push_back(r);
}

/// What `addReaction` was given as `derived`; the context goes to `context` (undefined for none).
JSValue takeDerived(VM& vm, JSValue kept, JSValue* context)
{
    *context = JSValue::undefined();
    if (!vm.asyncContextUsed || !kept.isCell() || !isVmCell(kept.asCell()) || kindOf(kept.asCell()) != Kind::GetterSetter)
        return kept;
    const auto* const pair = reinterpret_cast<const GetterSetter*>(kept.asCell());
    *context = pair->setter;
    return pair->getter;
}

/// `rootShapeFor(proto, 0)`, remembered for `Promise.prototype`.
inline Shape* promiseRootFor(VM& vm, JSObject* proto)
{
    if (proto == vm.protos.promise && vm.promiseRoot) [[likely]]
        return vm.promiseRoot;
    if (proto != vm.protos.promise)
        return vm.rootShapeFor(proto, 0);
    if (!vm.promiseRoot)
        vm.promiseRoot = vm.rootShapeFor(proto, 0);
    return vm.promiseRoot;
}

JSValue newPromiseObject(VM& vm, JSObject* proto = nullptr)
{
    auto* p = static_cast<JSPromise*>(vm.allocCell(sizeof(JSPromise), Kind::Object, ObjClass::Promise));
    p->h.shape = promiseRootFor(vm, proto ? proto : vm.protos.promise)->id;
    p->slots = nullptr;
    p->first = p->onFulfilled = p->onRejected = JSValue::undefined();
    return toJSValue(p);
}

/// A promise fulfilled with `value`, which is no thenable.
JSValue newFulfilled(VM& vm, JSValue value)
{
    const JSValue made = newPromiseObject(vm);
    promiseOf(made)->settled(JSPromise::Fulfilled, value);
    return made;
}

/// An `AggregateError` for the reasons `results` holds, owned.
JSValue makeAggregateError(VM& vm, JSValue results)
{
    Key name = vm.internKey(std::string_view("AggregateError"));
    JSValue* slot = vm.global->findOwn(vm, name);
    detail::decRef(name);
    if (slot && isFunction(*slot)) {
        JSValue args[2] = {results, makeString(vm, std::string_view("All promises were rejected"))};
        JSValue r = vm.construct(*slot, args, 2);
        release(args[1]);
        if (!r.isException())
            return r;
        vm.clearException();
    }
    JSValue err = vm.makeError(ErrorCode::Exception, "All promises were rejected");
    retain(results);
    Key errorsKey = vm.internKey(std::string_view("errors"));
    asObject(err)->putOwn(vm, errorsKey, results, attr::kWritable | attr::kConfigurable);
    detail::decRef(errorsKey);
    return err;
}

/// The pending exception as a value of its own; the VM has none pending afterwards.
JSValue takeException(VM& vm)
{
    JSValue e = vm.exception;
    vm.exception = JSValue::undefined();
    vm.exceptionCode = ErrorCode::Ok;
    return e;
}

void settle(VM& vm, JSValue promise, JSPromise::State state, JSValue value)
{
    JSPromise* const p = promiseOf(promise);
    if (!p || p->state() != JSPromise::Pending)
        return;
    const Reaction first{p->first, p->onFulfilled, p->onRejected, std::uint8_t(p->h.own8 >> JSPromise::kJobShift)};
    const bool reaction = (p->h.own8 & JSPromise::kReaction) != 0;
    p->settled(state, value);
    // (A promise that is only watched has reactions and is not handled.)
    if (state == JSPromise::Rejected && !p->handled())
        vm.rejectedUnhandled.push_back(promise);
    if (!reaction)
        return;
    const auto run = [&](const Reaction& r) {
        const bool fulfilled = state == JSPromise::Fulfilled;
        JSValue context;
        const JSValue derived = takeDerived(vm, r.derived, &context);
        vm.enqueueOwned(context, r.job + (fulfilled ? 0 : 1), r.job || fulfilled ? r.onFulfilled : r.onRejected, derived, value);
    };
    run(first);
    if (PromiseMore* const more = moreOf(p)) {
        for (const Reaction& r : more->list)
            run(r);
        more->list.clear();
    }
}

/// Whether `constructor` and `then` of promises, their species and `Promise.resolve` are as made.
[[gnu::noinline]] bool promiseMethodsPristine(VM& vm)
{
    JSObject* proto = vm.protos.promise;
    std::uint8_t attrs = 0;
    const JSValue* slot = proto->findOwn(vm, vm.atoms.constructor, &attrs);
    if (!slot || (attrs & attr::kAccessor) || slot->bits != vm.promiseCtor.bits)
        return false;
    slot = proto->findOwn(vm, vm.atoms.then, &attrs);
    if (!slot || (attrs & attr::kAccessor) || slot->bits != vm.promiseThen.bits)
        return false;
    JSObject* ctor = asObject(vm.promiseCtor);
    slot = ctor->findOwn(vm, vm.atoms.symSpecies, &attrs);
    if (!slot || slot->bits != vm.promiseSpecies.bits)
        return false;
    Key resolveKey = vm.internKey(std::string_view("resolve"));
    slot = ctor->findOwn(vm, resolveKey, &attrs);
    detail::decRef(resolveKey);
    if (!slot || (attrs & attr::kAccessor) || slot->bits != vm.promiseResolveFn.bits)
        return false;
    if (vm.watchMethod(proto, proto) && vm.watchMethod(ctor, ctor))
        vm.promiseEpoch = vm.globalEpoch;
    return true;
}

inline bool methodsPristine(VM& vm) { return vm.promiseEpoch == vm.globalEpoch || promiseMethodsPristine(vm); }

/// Whether `p` is a promise with nothing on it, its prototype or its constructor that a `then` could notice.
inline bool promisePristine(VM& vm, JSValue p)
{
    JSObject* proto = vm.protos.promise;
    if (!promiseOf(p) || !proto || asObject(p)->h.shape != promiseRootFor(vm, proto)->id)
        return false;
    return methodsPristine(vm);
}

void rejectPromise(VM& vm, JSValue promise, JSValue reason) { settle(vm, promise, JSPromise::Rejected, reason); }

/// Whether `o` is a plain object or an array with no `then` of its own or on its prototypes, all of them ordinary objects:
/// what resolves to it is fulfilled with no lookup. The shapes found so are kept while `globalEpoch` stands, which also says
/// that `Object.prototype` and `Array.prototype` have none.
bool noThen(VM& vm, JSObject* o)
{
    if (o->cls() != ObjClass::Plain && o->cls() != ObjClass::Array)
        return false;
    const std::uint32_t shape = o->h.shape;
    std::uint32_t& found = vm.noThenShapes[shape % std::size(vm.noThenShapes)];
    if (vm.noThenEpoch == vm.globalEpoch && found == shape)
        return true;
    Shape* sh = o->shapeOf(vm);
    JSObject* op = vm.protos.object;
    JSObject* ap = vm.protos.array;
    if (sh->isDictionary() || !sh->proto || o->findOwn(vm, vm.atoms.then))
        return false;
    JSObject* last = nullptr;
    for (JSObject* p = sh->proto; p; p = p->proto(vm)) {
        if ((p->cls() != ObjClass::Plain && p != ap) || proxyOf(p) || p->findOwn(vm, vm.atoms.then))
            return false;
        last = p;
    }
    if (vm.noThenEpoch != vm.globalEpoch) {
        if (op->findOwn(vm, vm.atoms.then) || ap->findOwn(vm, vm.atoms.then) || ap->proto(vm) != op || !vm.watchMethod(ap, op))
            return true;
        vm.noThenEpoch = vm.globalEpoch;
        for (std::uint32_t& s : vm.noThenShapes)
            s = 0;
    }
    if (sh->proto == op || sh->proto == ap || vm.watchMethod(sh->proto, last))
        found = shape;
    return true;
}

/// The resolve function's steps: a thenable is followed, anything else fulfils.
void resolvePromise(VM& vm, JSValue promise, JSValue resolution)
{
    if (resolution == promise) {
        JSValue e = vm.makeError(ErrorCode::TypeError, "Chaining cycle detected for promise #<Promise>");
        rejectPromise(vm, promise, e);
        release(e);
        return;
    }
    if (!isObject(resolution) || noThen(vm, asObject(resolution))) {
        settle(vm, promise, JSPromise::Fulfilled, resolution);
        return;
    }
    if (promisePristine(vm, resolution)) {
        vm.enqueueJob(2, promise, resolution, vm.promiseThen);
        return;
    }
    JSValue then = getProperty(vm, resolution, vm.atoms.then);
    if (then.isException()) {
        JSValue e = takeException(vm);
        rejectPromise(vm, promise, e);
        release(e);
        return;
    }
    Handle thenKeep = Handle::adopt(then);
    if (!isFunction(then)) {
        settle(vm, promise, JSPromise::Fulfilled, resolution);
        return;
    }
    vm.enqueueJob(2, promise, resolution, then);
}

/// A native function that carries two values and an integer.
JSFunction* closureFn(VM& vm, FastNative fn, JSValue a, JSValue b, std::uint32_t n, std::uint32_t length = 1)
{
    JSFunction* f = vm.newNativeFunction(vm.protos.function, fn, nullptr, nullptr, length);
    Rare& r = f->leafRareOf(vm);
    r.nativeData = f;
    retain(a);
    retain(b);
    r.boundTarget = a;
    r.boundThis = b;
    r.fnState = n;
    return f;
}

Rare& carried(void* data) { return *static_cast<JSFunction*>(data)->rare(); }

/// A resolve (`which` 0) or reject function of `promise`: one cell, with the promise in its one variable and the
/// number of its pair in its flags (`JSPromise`), and the slot header and `Rare` all of its kind share
/// (`VM::resolverShared`).
NATIVE(sharedResolverFn)
{
    UNUSED();
    JSFunction* f = vm.nativeCallee;
    const JSValue promise = JSValue::cell(reinterpret_cast<CellPtr>(f->upvals()[0]));
    JSPromise* d = promiseOf(promise);
    const std::uint32_t pair = (f->flags >> JSFunction::kPairShift) & JSFunction::kPairMask;
    if (pair <= d->h.own16)
        return JSValue::undefined();
    d->h.own16 = std::uint16_t(pair);
    if (f->rare()->fnState == 0)
        resolvePromise(vm, promise, arg(args, argc, 0));
    else
        rejectPromise(vm, promise, arg(args, argc, 0));
    return JSValue::undefined();
}

JSFunction* resolverCell(VM& vm, int which, JSValue promise, std::uint32_t pair, std::uint32_t shape)
{
    auto* f = static_cast<JSFunction*>(vm.allocCell(JSFunction::bytesFor(1), Kind::Object, ObjClass::Function, 0));
    f->h.shape = shape;
    f->slots = nullptr;
    f->setCode(nullptr);
    f->flags = JSFunction::kLazyProps | JSFunction::kNative | (pair << JSFunction::kPairShift) | vm.realmBits;
    f->h.own16 = std::uint16_t(0);
    f->slots = reinterpret_cast<JSValue*>(static_cast<SlotsHeader*>(vm.resolverShared[which]) + 1);
    f->h.flags |= cellflags::kHasRare;
    retain(promise);
    f->upvals()[0] = reinterpret_cast<Box*>(promise.asCell());
    f->h.own16 = std::uint16_t(1);
    return f;
}

/// The shared header and `Rare` of the resolve and reject functions, made once (freed in `VM::~VM`).
void makeResolverShared(VM& vm)
{
    for (int which = 0; which < 2; ++which) {
        void* block = ::operator new(sizeof(SlotsHeader) + sizeof(Rare));
        auto* header = static_cast<SlotsHeader*>(block);
        auto* r = ::new (static_cast<char*>(block) + sizeof(SlotsHeader)) Rare();
        r->native = sharedResolverFn;
        r->nativeData = nullptr;
        r->fnLength = 1;
        r->fnState = std::uint32_t(which);
        header->rare = r;
        header->capacity = 0;
        header->pad = 1;
        vm.resolverShared[which] = block;
    }
}

/// The resolve and reject functions of `promise`; with `count` below 2, only those an executor of that many parameters
/// can see (the others stay undefined).
void makeResolvers(VM& vm, JSValue promise, Handle* resolve, Handle* reject, int count = 2)
{
    if (!vm.resolverShared[0]) [[unlikely]]
        makeResolverShared(vm);
    if (!vm.resolverShape) [[unlikely]]  // (of each realm: its functions' root)
        vm.resolverShape = vm.rootShapeFor(vm.protos.function, 0)->id;
    if (count == 3) {  // only the reject function (`promiseNewInPlace`)
        *reject = Handle::adopt(toJSValue(resolverCell(vm, 1, promise, promiseOf(promise)->h.own16 + 1, vm.resolverShape)));
        return;
    }
    const std::uint32_t pair = promiseOf(promise)->h.own16 + 1;
    if (count >= 1)
        *resolve = Handle::adopt(toJSValue(resolverCell(vm, 0, promise, pair, vm.resolverShape)));
    if (count >= 2)
        *reject = Handle::adopt(toJSValue(resolverCell(vm, 1, promise, pair, vm.resolverShape)));
}

/// How many of the resolve and reject functions an executor can see: an executor in script of fewer than two
/// parameters that cannot reach its arguments otherwise (no `arguments`, no rest parameter, no direct eval, which set
/// `kNeedsArgs`; not `arguments.length` either, `kArgCount`) never sees the ones past its parameters.
int resolversSeen(JSValue executor)
{
    auto* f = static_cast<JSFunction*>(asObject(executor));
    if (f->flags & JSFunction::kNative)
        return 2;
    const CodeBlock* c = f->code;
    if (!c || (c->flags & (CodeBlock::kLazy | CodeBlock::kNeedsArgs | CodeBlock::kArgCount | CodeBlock::kRestRegs)))
        return 2;
    return c->nparams < 2 ? int(c->nparams) : 2;
}

void performThen(VM& vm, JSValue promise, JSValue onFulfilled, JSValue onRejected, JSValue derived)
{
    JSPromise* d = promiseOf(promise);
    const JSValue f = isFunction(onFulfilled) ? onFulfilled : JSValue::undefined();
    const JSValue r = isFunction(onRejected) ? onRejected : JSValue::undefined();
    d->h.own8 |= JSPromise::kHandled;
    if (d->state() == JSPromise::Pending)
        addReaction(vm, d, Reaction{derived, f, r});
    else if (d->state() == JSPromise::Fulfilled)
        vm.enqueueJob(0, f, derived, d->result());
    else
        vm.enqueueJob(1, r, derived, d->result());
}

/// An `await` of `promise`: the generator goes on when it settles, with no function made for it. `job` is 4 for an
/// async function, 6 for an async generator (see `Reaction::job`).
void performAwait(VM& vm, JSValue promise, JSValue generator, JSValue result, std::uint8_t job = 4)
{
    JSPromise* d = promiseOf(promise);
    d->h.own8 |= JSPromise::kHandled;
    if (d->state() == JSPromise::Pending)
        addReaction(vm, d, Reaction{result, generator, JSValue::undefined(), job});
    else
        vm.enqueueJob(job + (d->state() == JSPromise::Fulfilled ? 0 : 1), generator, result, d->result());
}

}  // namespace

bool fulfillsAsItIs(VM& vm, JSValue v) { return !isObject(v) || noThen(vm, asObject(v)); }

bool awaitedAtOnce(VM& vm, JSValue v, JSValue* result)
{
    if (fulfillsAsItIs(vm, v)) {
        *result = v;
        return true;
    }
    JSPromise* d = promiseOf(v);
    if (!d || d->state() != JSPromise::Fulfilled || !promisePristine(vm, v))
        return false;
    *result = d->result();
    return true;
}

namespace {

/// `Promise.resolve(v)`: v itself when it is a promise.
JSValue promiseResolve(VM& vm, JSValue v)
{
    // PromiseResolve(%Promise%, v): a promise is taken as it is only when its constructor is %Promise% (an ordinary
    // promise: the shape check); a subclass's, whose `then` may do more, is followed as a thenable.
    if (promiseOf(v)) {
        bool same = promisePristine(vm, v);
        if (!same) {
            JSValue c = getProperty(vm, v, vm.atoms.constructor);
            if (c.isException())
                return c;
            same = c.bits == vm.promiseCtor.bits;
            release(c);
        }
        if (same) {
            retain(v);
            return v;
        }
    }
    JSValue p = newPromiseObject(vm);
    resolvePromise(vm, p, v);
    return p;
}

// ------------------------------------------------------------------ the jobs ---

void asyncResume(VM& vm, JSValue generator, JSValue promise, int mode, JSValue sent);
void asyncGenStep(VM& vm, JSValue outer, int mode, JSValue sent);
void combinatorValue(VM& vm, JSValue recordValue, std::uint32_t bits, bool fulfilled, JSValue x);

void finallyJob(VM& vm, const MicroJob& job, bool rejected);

/// The function of a job of `queueMicrotask` threw: the host is told.
[[gnu::noinline]] void plainCallThrew(VM& vm)
{
    JSValue e = takeException(vm);
    if (vm.ctx.jobError) {
        const Value thrown = toValue(vm, e);
        release(e);
        try {
            vm.ctx.jobError(thrown);
        } catch (...) {
        }
    } else {
        release(e);
    }
}

void runJob(VM& vm, const MicroJob& job)
{
    switch (job.kind) {
        case 0:
        case 1: {
            // a: handler, b: the derived promise or `[promise, resolve, reject]` (or undefined), c: the value.
            const bool isReject = job.kind == 1;
            auto settleDerived = [&](bool reject, JSValue v) {
                if (job.b.isUndefined())
                    return;
                if (isArray(job.b)) {
                    JSValue f = static_cast<JSArray*>(asObject(job.b))->at(reject ? 2 : 1);
                    JSValue r = vm.call(f, JSValue::undefined(), &v, 1);
                    if (r.isException())
                        release(takeException(vm));
                    else
                        release(r);
                    return;
                }
                if (reject)
                    rejectPromise(vm, job.b, v);
                else
                    resolvePromise(vm, job.b, v);
            };
            if (job.a.isUndefined()) {
                settleDerived(isReject, job.c);
                return;
            }
            JSValue r = vm.callLight(job.a, JSValue::undefined(), &job.c, 1);
            if (!isObject(r) && !r.isException() && promiseOf(job.b)) [[likely]] {  // (the usual answer)
                settle(vm, job.b, JSPromise::Fulfilled, r);
                release(r);
                return;
            }
            if (r.isException()) {
                JSValue e = takeException(vm);
                settleDerived(true, e);
                release(e);
                return;
            }
            settleDerived(false, r);
            release(r);
            return;
        }
        case 4:
        case 5:
            // a: the generator of an async function, b: its promise, c: what the awaited promise settled with.
            asyncResume(vm, job.a, job.b, job.kind - 4, job.c);
            return;
        case 6:
        case 7:
            // a: an async generator object, c: what the promise it awaited settled with.
            asyncGenStep(vm, job.a, job.kind - 6, job.c);
            return;
        case 8:
        case 9:
            // a: the record of a Promise.all or allSettled, b: the element's bits, c: its value or reason.
            combinatorValue(vm, job.a, std::uint32_t(job.b.asInt32()), job.kind == 8, job.c);
            return;
        case 2: {
            // a: the promise, b: the thenable, c: its `then`.
            if (job.c.bits == vm.promiseThen.bits && promisePristine(vm, job.b)) {
                // Its `then` with the two functions that settle `a`: the same as a reaction with no handlers.
                performThen(vm, job.b, JSValue::undefined(), JSValue::undefined(), job.a);
                return;
            }
            Handle resolve, reject;
            JSValue of = job.a;
            if (promiseOf(of)->h.own16 == JSFunction::kPairMask) {
                // Its pairs have no number left: it follows a new promise, which the functions settle.
                of = newPromiseObject(vm);
                performThen(vm, of, JSValue::undefined(), JSValue::undefined(), job.a);
            }
            makeResolvers(vm, of, &resolve, &reject);
            JSValue callArgs[2] = {resolve.get(), reject.get()};
            JSValue r = vm.call(job.c, job.b, callArgs, 2);
            if (r.isException()) {
                JSValue e = takeException(vm);
                JSValue rejectArgs[1] = {e};
                JSValue rr = vm.call(reject.get(), JSValue::undefined(), rejectArgs, 1);
                release(e);
                release(rr);
                return;
            }
            release(r);
            return;
        }
        case 10:
            // a: a FinalizationRegistry with values to call back with.
            runRegistryCleanup(vm, job.a);
            return;
        case 12:
        case 13:
            // a: what `finally` was given, b: the promise it made, c: what the promise it was called on settled with.
            finallyJob(vm, job, job.kind == 13);
            return;
        case 14:
        case 15:
            // The second of the three jobs `finally` takes: the last passes the outcome on.
            vm.enqueueJob(job.kind - 14, JSValue::undefined(), job.b, job.c);
            return;
        default: {
            JSValue r = vm.call(job.a, JSValue::undefined(), nullptr, 0);
            if (r.isException())
                plainCallThrew(vm);
            else
                release(r);
        }
    }
}

// ------------------------------------------------------------- the language ---

// A promise capability: a promise and the functions that settle it.
struct Capability
{
    Handle promise, resolve, reject;
};

/// The executor `NewPromiseCapability` gives a constructor that is not Promise itself: it keeps the two functions it is
/// given in the array it carries (`[resolve, reject]`).
NATIVE(capabilityExecutor)
{
    UNUSED();
    Rare& r = carried(data);
    auto* holder = static_cast<JSArray*>(asObject(r.boundTarget));
    if (!holder->at(0).isUndefined() || !holder->at(1).isUndefined())
        return typeError(vm, "Promise executor has already been invoked with non-undefined arguments");
    retain(arg(args, argc, 0));
    holder->setAt(vm, 0, arg(args, argc, 0));
    retain(arg(args, argc, 1));
    holder->setAt(vm, 1, arg(args, argc, 1));
    return JSValue::undefined();
}

/// NewPromiseCapability(C); false with an exception pending.
bool newCapability(VM& vm, JSValue c, Capability* out)
{
    if (!isConstructor(c)) {
        vm.throwError(ErrorCode::TypeError, describe(vm, c) + " is not a constructor");
        return false;
    }
    if (c.bits == vm.promiseCtor.bits) {
        out->promise = Handle::adopt(newPromiseObject(vm));
        makeResolvers(vm, out->promise.get(), &out->resolve, &out->reject);
        return true;
    }
    JSArray* holder = vm.newArray(vm.protos.array);
    Handle holderKeep = Handle::adopt(toJSValue(holder));
    holder->append(vm, JSValue::undefined());
    holder->append(vm, JSValue::undefined());
    Handle executor = Handle::adopt(toJSValue(closureFn(vm, capabilityExecutor, holderKeep.get(), JSValue::undefined(), 0, 2)));
    const JSValue executorArg = executor.get();
    JSValue made = vm.construct(c, &executorArg, 1);
    if (made.isException())
        return false;
    out->promise = Handle::adopt(made);
    if (!isFunction(holder->at(0)) || !isFunction(holder->at(1))) {
        vm.throwError(ErrorCode::TypeError, "Promise resolve or reject function is not callable");
        return false;
    }
    out->resolve = Handle::retained(holder->at(0));
    out->reject = Handle::retained(holder->at(1));
    return true;
}

/// The array a reaction carries for a capability that is not one of ours: `[promise, resolve, reject]`.
JSValue capabilityRecord(VM& vm, const Capability& c)
{
    JSArray* record = vm.newArray(vm.protos.array, 0, 3);
    Handle keep = Handle::adopt(toJSValue(record));
    record->append(vm, (retain(c.promise.get()), c.promise.get()));
    record->append(vm, (retain(c.resolve.get()), c.resolve.get()));
    record->append(vm, (retain(c.reject.get()), c.reject.get()));
    return keep.take();
}

NATIVE(promiseThen)
{
    UNUSED();
    if (!promiseOf(self))
        return typeError(vm, "Promise.prototype.then called on incompatible receiver " + describe(vm, self));
    if (promisePristine(vm, self))
        return promiseThenInPlace(vm, self, arg(args, argc, 0), arg(args, argc, 1));
    Handle ctor = Handle::adopt(speciesConstructor(vm, self, vm.promiseCtor));
    if (ctor.get().isException())
        return ctor.get();
    if (ctor.get().bits == vm.promiseCtor.bits) {
        JSValue derived = newPromiseObject(vm);
        Handle keep = Handle::adopt(derived);
        performThen(vm, self, arg(args, argc, 0), arg(args, argc, 1), derived);
        return keep.take();
    }
    Capability cap;
    if (!newCapability(vm, ctor.get(), &cap))
        return JSValue::exception();
    Handle record = Handle::adopt(capabilityRecord(vm, cap));
    performThen(vm, self, arg(args, argc, 0), arg(args, argc, 1), record.get());
    return cap.promise.take();
}

/// `target.then(a, b)`: Invoke.
JSValue invokeThen(VM& vm, JSValue target, JSValue onFulfilled, JSValue onRejected, std::uint32_t argc)
{
    JSValue then = getProperty(vm, target, vm.atoms.then);
    if (then.isException())
        return then;
    Handle keep = Handle::adopt(then);
    if (!isFunction(then))
        return vm.throwError(ErrorCode::TypeError, "Promise.prototype.then is not a function");
    JSValue callArgs[2] = {onFulfilled, onRejected};
    return vm.call(then, target, callArgs, argc);
}

NATIVE(promiseCatch)
{
    UNUSED();
    if (promisePristine(vm, self))
        return promiseThenInPlace(vm, self, JSValue::undefined(), arg(args, argc, 0));
    return invokeThen(vm, self, JSValue::undefined(), arg(args, argc, 0), 2);
}

/// PromiseResolve(C, x), owned; the exception sentinel on a failure.
JSValue promiseResolveWith(VM& vm, JSValue c, JSValue x)
{
    if (promiseOf(x)) {
        if (c.bits == vm.promiseCtor.bits && promisePristine(vm, x)) {
            retain(x);
            return x;
        }
        JSValue xc = getProperty(vm, x, vm.atoms.constructor);
        if (xc.isException())
            return xc;
        const bool same = xc.bits == c.bits;
        release(xc);
        if (same) {
            retain(x);
            return x;
        }
    }
    if (c.bits == vm.promiseCtor.bits) {
        // (Nobody sees the functions that would settle it.)
        Handle promise = Handle::adopt(newPromiseObject(vm));
        resolvePromise(vm, promise.get(), x);
        return promise.take();
    }
    Capability cap;
    if (!newCapability(vm, c, &cap))
        return JSValue::exception();
    JSValue r = vm.call(cap.resolve.get(), JSValue::undefined(), &x, 1);
    if (r.isException())
        return r;
    release(r);
    return cap.promise.take();
}

NATIVE(finallyReturn)
{
    UNUSED();
    Rare& r = carried(data);
    // fnState: 0 returns boundTarget, 1 throws it.
    if (r.fnState == 1) {
        release(vm.exception);
        vm.exception = r.boundTarget;
        retain(vm.exception);
        vm.exceptionCode = ErrorCode::Exception;
        return JSValue::exception();
    }
    retain(r.boundTarget);
    return r.boundTarget;
}

/// What a `finally` answers its reaction with once its function gave `res`: the promise of the outcome `value` after `res`.
JSValue finallyAfter(VM& vm, JSValue ctor, JSValue res, JSValue value, bool rejected)
{
    Handle p = Handle::adopt(promiseResolveWith(vm, ctor, res));
    if (p.get().isException())
        return p.get();
    Handle thunk = Handle::adopt(toJSValue(closureFn(vm, finallyReturn, value, JSValue::undefined(), rejected ? 1 : 0, 0)));
    return invokeThen(vm, p.get(), thunk.get(), JSValue::undefined(), 1);
}

NATIVE(finallyStep)
{
    UNUSED();
    Rare& r = carried(data);
    // boundTarget: onFinally; boundThis: the constructor; fnState: 0 after a fulfilment, 1 after a rejection.
    JSValue res = vm.call(r.boundTarget, JSValue::undefined(), nullptr, 0);
    if (res.isException())
        return res;
    Handle resKeep = Handle::adopt(res);
    return finallyAfter(vm, r.boundThis, res, arg(args, argc, 0), r.fnState == 1);
}

/// The reaction of a `finally` on an ordinary promise: the steps of `finallyStep`. When its function gives a value that is no
/// thenable, the two promises and the functions the specification has here are seen by nobody: what is left of them is the
/// time they take, two jobs more (14 and 0, or 15 and 1), before the promise `finally` made settles.
void finallyJob(VM& vm, const MicroJob& job, bool rejected)
{
    JSValue res = vm.callLight(job.a, JSValue::undefined(), nullptr, 0);
    if (!res.isException()) {
        Handle resKeep = Handle::adopt(res);
        if (methodsPristine(vm) && fulfillsAsItIs(vm, res) && (rejected || fulfillsAsItIs(vm, job.c))) {
            vm.enqueueJob(rejected ? 15 : 14, JSValue::undefined(), job.b, job.c);
            return;
        }
        res = finallyAfter(vm, vm.promiseCtor, res, job.c, rejected);
    }
    if (res.isException()) {
        Handle e = Handle::adopt(takeException(vm));
        rejectPromise(vm, job.b, e.get());
        return;
    }
    Handle outcome = Handle::adopt(res);
    resolvePromise(vm, job.b, res);
}

NATIVE(promiseFinally)
{
    UNUSED();
    if (!isObject(self))
        return typeError(vm, "Promise.prototype.finally called on a non-object");
    if (promisePristine(vm, self) && isFunction(arg(args, argc, 0))) {
        JSValue derived = newPromiseObject(vm);
        JSPromise* d = promiseOf(self);
        d->h.own8 |= JSPromise::kHandled;
        if (d->state() == JSPromise::Pending)
            addReaction(vm, d, Reaction{derived, args[0], JSValue::undefined(), 12});
        else
            vm.enqueueJob(d->state() == JSPromise::Fulfilled ? 12 : 13, args[0], derived, d->result());
        return derived;
    }
    Handle ctor = Handle::adopt(speciesConstructor(vm, self, vm.promiseCtor));
    if (ctor.get().isException())
        return ctor.get();
    const JSValue onFinally = arg(args, argc, 0);
    if (!isFunction(onFinally))
        return invokeThen(vm, self, onFinally, onFinally, 2);
    Handle a = Handle::adopt(toJSValue(closureFn(vm, finallyStep, onFinally, ctor.get(), 0)));
    Handle b = Handle::adopt(toJSValue(closureFn(vm, finallyStep, onFinally, ctor.get(), 1)));
    return invokeThen(vm, self, a.get(), b.get(), 2);
}

NATIVE(promiseResolveStatic)
{
    UNUSED();
    if (!isObject(self))
        return typeError(vm, "PromiseResolve called on non-object");
    if (self.bits == vm.promiseCtor.bits && !isObject(arg(args, argc, 0)))
        return newFulfilled(vm, arg(args, argc, 0));
    return promiseResolveWith(vm, self, arg(args, argc, 0));
}

NATIVE(promiseRejectStatic)
{
    UNUSED();
    if (self.bits == vm.promiseCtor.bits) {
        Handle promise = Handle::adopt(newPromiseObject(vm));
        rejectPromise(vm, promise.get(), arg(args, argc, 0));
        return promise.take();
    }
    Capability cap;
    if (!newCapability(vm, self, &cap))
        return JSValue::exception();
    JSValue reason = arg(args, argc, 0);
    JSValue r = vm.call(cap.reject.get(), JSValue::undefined(), &reason, 1);
    if (r.isException())
        return r;
    release(r);
    return cap.promise.take();
}

NATIVE(promiseWithResolvers)
{
    UNUSED();
    Capability cap;
    if (!newCapability(vm, self, &cap))
        return JSValue::exception();
    if (vm.withResolversShape) [[likely]] {
        // The shape the three properties made before, in the cell's three inline slots.
        auto* out = static_cast<JSObject*>(vm.allocCell(JSObject::bytesFor(3), Kind::Object, ObjClass::Plain, 3));
        out->h.shape = vm.withResolversShape;
        out->slots = nullptr;
        out->inl()[0] = cap.promise.take();
        out->inl()[1] = cap.resolve.take();
        out->inl()[2] = cap.reject.take();
        return toJSValue(out);
    }
    JSObject* out = vm.newObject(vm.rootShapeFor(vm.protos.object, 3), 3);
    Handle keep = Handle::adopt(toJSValue(out));
    value(vm, out, "promise", (retain(cap.promise.get()), cap.promise.get()), attr::kDefault);
    value(vm, out, "resolve", (retain(cap.resolve.get()), cap.resolve.get()), attr::kDefault);
    value(vm, out, "reject", (retain(cap.reject.get()), cap.reject.get()), attr::kDefault);
    if (out->h.aux == 3 && !out->isDictionary(vm) && !out->slots)
        vm.withResolversShape = out->h.shape;
    return keep.take();
}

NATIVE(promiseTry)
{
    UNUSED();
    if (!isObject(self))
        return typeError(vm, "Promise.try called on a non-object");
    JSValue r = isFunction(arg(args, argc, 0)) ? vm.call(args[0], JSValue::undefined(), args + 1, argc - 1)
                                                : vm.throwError(ErrorCode::TypeError, describe(vm, arg(args, argc, 0)) + " is not a function");
    if (!r.isException()) {
        // A promise of this constructor is the answer as it is.
        Handle resultKeep = Handle::adopt(r);
        return promiseResolveWith(vm, self, r);
    }
    Handle reason = Handle::adopt(takeException(vm));
    Capability cap;
    if (!newCapability(vm, self, &cap))
        return JSValue::exception();
    const JSValue reasonValue = reason.get();
    const JSValue settled = vm.call(cap.reject.get(), JSValue::undefined(), &reasonValue, 1);
    if (settled.isException())
        return settled;
    release(settled);
    return cap.promise.take();
}

NATIVE(promiseCtor)
{
    UNUSED();
    // `new Promise` itself passes no `this` (`callPrepare`, the interpreter's `new`): the promise inherits from
    // Promise.prototype. Otherwise it inherits what `this` was made to (a subclass's prototype).
    const bool plain = !isObject(self) && vm.newTarget.bits == vm.promiseCtor.bits;
    if (vm.newTarget.isUndefined())
        return typeError(vm, "Promise constructor cannot be invoked without 'new'");
    const JSValue executor = arg(args, argc, 0);
    if (!isFunction(executor))
        return typeError(vm, "Promise resolver " + describe(vm, executor) + " is not a function");
    Handle late;
    if (!isObject(self) && !plain) {
        // Another new target (`VM::construct`, `kLateThis`): its `prototype` is read after the executor is checked.
        late = Handle::adopt(lateThis(vm, static_cast<JSFunction*>(asObject(vm.promiseCtor))));
        if (late.get().isException())
            return JSValue::exception();
        self = late.get();
    }
    Handle made = Handle::adopt(newPromiseObject(vm, plain ? vm.protos.promise : asObject(self)->proto(vm)));
    const JSValue promise = made.get();
    Handle resolve, reject;
    const std::uint32_t pair = promiseOf(promise)->h.own16 + 1;
    makeResolvers(vm, promise, &resolve, &reject, resolversSeen(executor));
    const JSValue callArgs[2] = {resolve.get(), reject.get()};
    JSValue r = vm.callLight(executor, JSValue::undefined(), callArgs, 2);
    if (r.isException()) {
        // The reject function's steps, whether or not it was made.
        JSValue e = takeException(vm);
        JSPromise* d = promiseOf(promise);
        if (pair > d->h.own16) {
            d->h.own16 = std::uint16_t(pair);
            rejectPromise(vm, promise, e);
        }
        release(e);
    } else {
        release(r);
    }
    return made.take();
}

// ----------------------------------------------------------------- the combinators ---

/// IteratorClose after a throw: the exception pending stays, and nothing closing raises matters.
void closeAfterThrow(VM& vm, JSValue iterator)
{
    Handle pending = Handle::adopt(takeException(vm));
    JSValue method = getProperty(vm, iterator, vm.atoms.return_);
    if (!method.isException()) {
        Handle keep = Handle::adopt(method);
        if (isFunction(method)) {
            JSValue r = vm.call(method, iterator, nullptr, 0);
            if (!r.isException())
                release(r);
        }
    }
    vm.clearException();
    release(vm.exception);
    vm.exception = pending.take();
    vm.exceptionCode = ErrorCode::Exception;
}

/// Settles the promise of a combinator with `x`: `capability` is the promise itself (one of %Promise%, `promiseCombinator`),
/// whose functions may be seen too and settle it but once together, or a capability record. The exception sentinel when a
/// function of the record threw, else undefined.
JSValue settleCapability(VM& vm, JSValue capability, bool reject, JSValue x)
{
    if (!isArray(capability)) {
        promiseSettleFirst(vm, capability, x, reject);
        return JSValue::undefined();
    }
    return vm.call(static_cast<JSArray*>(asObject(capability))->at(reject ? 2 : 1), JSValue::undefined(), &x, 1);
}

/// What a combinator shares among the functions it hands out: `[values, remaining, capability]`, a function per
/// element, and one flag per element (or per pair, for allSettled).
/// What a value of Promise.all or allSettled does when it is in (`fulfilled` false: its rejection): the steps of the
/// element function of `combinatorElement`, for an internal reaction (job 8 and 9), which runs once and needs no flag.
/// `bits`: bit 0 unused, bits 1-2 the mode, the rest the index. Mode 3: so many (the rest) elements of a Promise.all, whose
/// values were known at once and are in their places (`promiseCombinator`).
void combinatorValue(VM& vm, JSValue recordValue, std::uint32_t bits, bool fulfilled, JSValue x)
{
    auto* record = static_cast<JSArray*>(asObject(recordValue));
    const JSValue cap = record->at(2);
    const int mode = int((bits >> 1) & 3);
    const std::uint32_t index = bits >> 3;
    if (mode == 0 && !fulfilled) {
        JSValue r = settleCapability(vm, cap, true, x);
        if (r.isException())
            release(takeException(vm));
        else
            release(r);
        return;
    }
    auto* values = static_cast<JSArray*>(asObject(record->at(0)));
    if (mode == 3) {
    } else if (mode == 1) {
        JSObject* o = vm.newObject(vm.protos.object);
        Handle keep = Handle::adopt(toJSValue(o));
        value(vm, o, "status", makeString(vm, std::string_view(fulfilled ? "fulfilled" : "rejected")), attr::kDefault);
        retain(x);
        value(vm, o, fulfilled ? "value" : "reason", x, attr::kDefault);
        retain(keep.get());
        values->setAt(vm, index, keep.get());
    } else {
        retain(x);
        values->setAt(vm, index, x);
    }
    const double remaining = record->at(1).asNumber() - (mode == 3 ? index : 1);
    record->setAt(vm, 1, JSValue::boxNumber(remaining));
    if (remaining != 0)
        return;
    JSValue r = settleCapability(vm, cap, false, toJSValue(values));
    if (r.isException())
        release(takeException(vm));
    else
        release(r);
}

NATIVE(combinatorElement)
{
    UNUSED();
    Rare& r = carried(data);
    auto* record = static_cast<JSArray*>(asObject(r.boundTarget));
    auto* flag = static_cast<JSArray*>(asObject(r.boundThis));
    if (flag->at(0) == JSValue::boolean(true))
        return JSValue::undefined();
    flag->setAt(vm, 0, JSValue::boolean(true));
    // fnState: bit 0 the rejection side; bits 1-2 the mode (0 all, 1 allSettled, 2 any); the rest the index.
    const std::uint32_t bits = r.fnState;
    const bool rejection = (bits & 1) != 0;
    const int mode = int((bits >> 1) & 3);
    const std::uint32_t index = bits >> 3;
    auto* values = static_cast<JSArray*>(asObject(record->at(0)));
    JSValue x = arg(args, argc, 0);
    if (mode == 1) {
        JSObject* o = vm.newObject(vm.protos.object);
        Handle keep = Handle::adopt(toJSValue(o));
        value(vm, o, "status", makeString(vm, std::string_view(rejection ? "rejected" : "fulfilled")), attr::kDefault);
        retain(x);
        value(vm, o, rejection ? "reason" : "value", x, attr::kDefault);
        retain(keep.get());
        values->setAt(vm, index, keep.get());
    } else {
        retain(x);
        values->setAt(vm, index, x);
    }
    const double remaining = record->at(1).asNumber() - 1;
    record->setAt(vm, 1, JSValue::boxNumber(remaining));
    if (remaining != 0)
        return JSValue::undefined();
    const JSValue cap = record->at(2);
    if (mode == 2) {
        Handle error = Handle::adopt(makeAggregateError(vm, toJSValue(values)));
        return settleCapability(vm, cap, true, error.get());
    }
    return settleCapability(vm, cap, false, toJSValue(values));
}

/// Promise.all, allSettled, any and race (data 0 to 3).
NATIVE(promiseCombinator)
{
    UNUSED();
    const int mode = int(reinterpret_cast<std::intptr_t>(data));
    if (!isObject(self))
        return typeError(vm, "Promise combinator called on a non-object");
    // Of %Promise%: the promise alone, and its functions only once something may see them (`functions`).
    const bool plain = self.bits == vm.promiseCtor.bits;
    Capability cap;
    if (plain)
        cap.promise = Handle::adopt(newPromiseObject(vm));
    else if (!newCapability(vm, self, &cap))
        return JSValue::exception();
    auto functions = [&] {
        if (plain && cap.resolve.get().isUndefined())
            makeResolvers(vm, cap.promise.get(), &cap.resolve, &cap.reject);
    };
    auto settleWith = [&](bool reject, JSValue x) {
        if (!plain)
            return vm.call(reject ? cap.reject.get() : cap.resolve.get(), JSValue::undefined(), &x, 1);
        promiseSettleFirst(vm, cap.promise.get(), x, reject);
        return JSValue::undefined();
    };
    // Whatever goes wrong from here is the promise's rejection.
    auto rejectWith = [&]() -> JSValue {
        Handle reason = Handle::adopt(takeException(vm));
        JSValue r = settleWith(true, reason.get());
        if (r.isException())
            return r;
        release(r);
        return cap.promise.take();
    };
    Handle promiseResolve;
    if (plain && methodsPristine(vm)) {
        promiseResolve = Handle::retained(vm.promiseResolveFn);
    } else {
        Key resolveKey = vm.internKey(std::string_view("resolve"));
        promiseResolve = Handle::adopt(getProperty(vm, self, resolveKey));
        detail::decRef(resolveKey);
    }
    if (promiseResolve.get().isException())
        return rejectWith();
    if (!isFunction(promiseResolve.get())) {
        vm.throwError(ErrorCode::TypeError, "Promise resolve is not a function");
        return rejectWith();
    }
    Handle iterator, next;
    if (!getIterator(vm, arg(args, argc, 0), &iterator, &next))
        return rejectWith();

    JSArray* values = vm.newArray(vm.protos.array);
    Handle valuesKeep = Handle::adopt(toJSValue(values));
    JSArray* record = vm.newArray(vm.protos.array, 0, 3);
    Handle recordKeep = Handle::adopt(toJSValue(record));
    Handle capRecord = plain ? cap.promise : Handle::adopt(capabilityRecord(vm, cap));
    retain(valuesKeep.get());
    record->append(vm, valuesKeep.get());
    record->append(vm, JSValue::int32(1));
    retain(capRecord.get());
    record->append(vm, capRecord.get());

    std::uint32_t index = 0;
    // Elements of an array for Promise.all whose values are known now: these go to their places, and one job counts all
    // that follow each other, where one for each would (`together`, before anything else may queue a job).
    std::uint32_t known = 0, counted = 0;
    const auto together = [&] {
        if (known)
            vm.enqueueJob(8, recordKeep.get(), JSValue::int32(std::int32_t(std::exchange(known, 0) << 3 | 6)), JSValue::undefined());
        if (counted)
            record->setAt(vm, 1, JSValue::boxNumber(record->at(1).asNumber() + std::exchange(counted, 0)));
    };
    std::uint32_t* at = nullptr;
    JSArray* const from = mode == 0 && plain && promiseResolve.get().bits == vm.promiseResolveFn.bits
        ? arrayWalked(vm, iterator.get(), next.get(), &at) : nullptr;
    if (from)
        values->reserve(vm, std::min(from->length, 4096u));
    for (;;) {
        if (from && methodsPristine(vm)) {
            // (Nothing here runs code of the program.)
            constexpr std::uint32_t kMost = 1u << 27;
            const std::uint32_t shape = promiseRootFor(vm, vm.protos.promise)->id;
            for (; *at < from->length && index < kMost; ++*at, ++index, ++counted) {
                const JSValue v = from->at(*at);
                JSValue is = v;
                if (v.isHole())
                    break;
                if (isObject(v)) {
                    JSPromise* const d = promiseOf(v);
                    if (!d || d->h.shape != shape || d->state() == JSPromise::Rejected)
                        break;
                    if (d->state() == JSPromise::Pending) {
                        values->append(vm, JSValue::undefined());
                        addReaction(vm, d, Reaction{JSValue::int32(std::int32_t(index << 3)), recordKeep.get(), JSValue::undefined(), 8});
                        continue;
                    }
                    d->h.own8 |= JSPromise::kHandled;
                    is = d->result();
                }
                values->append(vm, is);
                ++known;
            }
        }
        together();
        JSValue v;
        const int step = iteratorStep(vm, iterator.get(), next.get(), &v);
        if (step < 0)
            return rejectWith();  // the iterator itself failed: it is not closed
        if (step == 0) {
            if (mode == 3)
                return cap.promise.take();
            const double remaining = record->at(1).asNumber() - 1;
            record->setAt(vm, 1, JSValue::boxNumber(remaining));
            if (remaining == 0) {
                JSValue settled;
                if (mode == 2) {
                    Handle err = Handle::adopt(makeAggregateError(vm, valuesKeep.get()));
                    settled = settleWith(true, err.get());
                } else {
                    settled = settleWith(false, valuesKeep.get());
                }
                if (settled.isException())
                    return rejectWith();
                release(settled);
            }
            return cap.promise.take();
        }
        Handle element = Handle::adopt(v);
        // Promise.all and allSettled of %Promise%, with Promise.resolve and the element's `then` as made: nothing can see
        // the element functions, so none are made. The element's promise gets an internal reaction (jobs 8 and 9), and a
        // value that is no object is in at once (`Promise.resolve` of it is fulfilled, and its `then` queues the job).
        if (mode <= 1 && plain && promiseResolve.get().bits == vm.promiseResolveFn.bits &&
            (isObject(v) ? promisePristine(vm, v) : methodsPristine(vm))) {
            values->append(vm, JSValue::undefined());
            record->setAt(vm, 1, JSValue::boxNumber(record->at(1).asNumber() + 1));
            const JSValue bits = JSValue::int32(std::int32_t((index << 3) | (std::uint32_t(mode) << 1)));
            ++index;
            JSPromise* d = isObject(v) ? promiseOf(v) : nullptr;
            if (d && d->state() == JSPromise::Pending) {
                addReaction(vm, d, Reaction{bits, recordKeep.get(), JSValue::undefined(), 8});
            } else if (d) {
                d->h.own8 |= JSPromise::kHandled;
                vm.enqueueJob(d->state() == JSPromise::Fulfilled ? 8 : 9, recordKeep.get(), bits, d->result());
            } else {
                vm.enqueueJob(8, recordKeep.get(), bits, v);
            }
            continue;
        }
        JSValue nextPromise = vm.call(promiseResolve.get(), self, &v, 1);
        if (nextPromise.isException()) {
            closeAfterThrow(vm, iterator.get());
            return rejectWith();
        }
        Handle nextKeep = Handle::adopt(nextPromise);
        functions();
        JSValue result;
        if (mode == 3) {
            result = invokeThen(vm, nextPromise, cap.resolve.get(), cap.reject.get(), 2);
        } else {
            values->append(vm, JSValue::undefined());
            record->setAt(vm, 1, JSValue::boxNumber(record->at(1).asNumber() + 1));
            JSArray* flag = vm.newArray(vm.protos.array);
            Handle flagKeep = Handle::adopt(toJSValue(flag));
            flag->append(vm, JSValue::boolean(false));
            const std::uint32_t base = (index << 3) | (std::uint32_t(mode) << 1);
            Handle onFulfilled, onRejected;
            if (mode == 2) {
                onFulfilled = Handle::retained(cap.resolve.get());
                onRejected = Handle::adopt(toJSValue(closureFn(vm, combinatorElement, recordKeep.get(), flagKeep.get(), base | 1)));
            } else if (mode == 1) {
                onFulfilled = Handle::adopt(toJSValue(closureFn(vm, combinatorElement, recordKeep.get(), flagKeep.get(), base)));
                onRejected = Handle::adopt(toJSValue(closureFn(vm, combinatorElement, recordKeep.get(), flagKeep.get(), base | 1)));
            } else {
                onFulfilled = Handle::adopt(toJSValue(closureFn(vm, combinatorElement, recordKeep.get(), flagKeep.get(), base)));
                onRejected = Handle::retained(cap.reject.get());
            }
            result = invokeThen(vm, nextPromise, onFulfilled.get(), onRejected.get(), 2);
            ++index;
        }
        if (result.isException()) {
            closeAfterThrow(vm, iterator.get());
            return rejectWith();
        }
        release(result);
    }
}

/// An `await`: go on when what was awaited settles. Something that is no object is fulfilled at once; nothing is made.
void awaitValue(VM& vm, JSValue out, JSValue generator, JSValue promise)
{
    if (!isObject(out)) {
        vm.enqueueJob(4, generator, promise, out);
        return;
    }
    JSValue awaited = promiseResolve(vm, out);
    if (awaited.isException()) {  // (its `constructor` threw: so does the `await`, at once)
        Handle reason = Handle::adopt(takeException(vm));
        asyncResume(vm, generator, promise, 1, reason.get());
        return;
    }
    Handle awaitedKeep = Handle::adopt(awaited);
    performAwait(vm, awaited, generator, promise);
}

/// `resumeRaw` with `jobFrame` the frame that may go on in place at an `await` (`awaitInPlace`), or null.
bool resumeAsJob(VM& vm, Frame* jobFrame, JSValue generator, int mode, JSValue sent, JSValue* out, bool* done)
{
    struct JobFrame
    {
        VM& vm;
        Frame* const outer;
        ~JobFrame() { vm.jobFrame = outer; }
    } keep{vm, vm.jobFrame};
    vm.jobFrame = jobFrame;
    return vm.resumeRaw(generator, mode, sent, out, done);
}

void asyncStep(VM& vm, JSValue generator, JSValue promise, int mode, JSValue sent)
{
    JSValue out;
    bool done;
    // The frame this resumes, when no frame is under it, is the job's.
    const bool ok = resumeAsJob(vm, vm.frameTop == vm.frameBase ? vm.frameTop : nullptr, generator, mode, sent, &out, &done);
    if (!ok) {
        JSValue e = takeException(vm);
        rejectPromise(vm, promise, e);
        release(e);
        return;
    }
    Handle outKeep = Handle::adopt(out);
    if (done)
        resolvePromise(vm, promise, out);
    else
        awaitValue(vm, out, generator, promise);
}

void asyncResume(VM& vm, JSValue generator, JSValue promise, int mode, JSValue sent)
{
    asyncStep(vm, generator, promise, mode, sent);
}

// ---------------------------------------------------------- async generators ---

void asyncGenDrain(VM& vm, JSValue outer);

/// An `await` in an async generator: go on when what was awaited settles. Something that is no object is fulfilled at once.
void asyncGenAwait(VM& vm, JSValue outer, JSValue out)
{
    if (!isObject(out)) {
        vm.enqueueJob(6, outer, JSValue::undefined(), out);
        return;
    }
    JSValue awaited = promiseResolve(vm, out);
    if (awaited.isException()) {
        Handle reason = Handle::adopt(takeException(vm));
        asyncGenStep(vm, outer, 1, reason.get());
        return;
    }
    Handle awaitedKeep = Handle::adopt(awaited);
    performAwait(vm, awaited, outer, JSValue::undefined(), 6);
}

/// The step that request `front` of `outer` has come to.
void asyncGenStep(VM& vm, JSValue outer, int mode, JSValue sent)
{
    AsyncGenRequests* st = asyncGenRequestsOf(outer)->get();
    JSValue out;
    bool done;
    if (st->awaitingReturn) {
        st->awaitingReturn = false;
        if (mode == 0)
            mode = 2;
    }
    const bool ok =
        resumeAsJob(vm, vm.frameTop == vm.frameBase ? vm.frameTop : nullptr, outer, mode, sent, &out, &done);
    const JSValue front = st->queue.front().promise.get();
    if (!ok) {
        JSValue e = takeException(vm);
        Handle ek = Handle::adopt(e);
        rejectPromise(vm, front, e);
        st->queue.pop_front();
        st->running = false;
        asyncGenDrain(vm, outer);
        return;
    }
    Handle outKeep = Handle::adopt(out);
    if (!done && vm.suspendedOnAwait) {
        asyncGenAwait(vm, outer, out);
        return;
    }
    // A `yield` or the return: this request is answered.
    JSValue result = iterResult(vm, out, done);
    retain(out);
    Handle resultKeep = Handle::adopt(result);
    resolvePromise(vm, front, result);
    st->queue.pop_front();
    st->running = false;
    asyncGenDrain(vm, outer);
}

void asyncGenDrain(VM& vm, JSValue outer)
{
    AsyncGenRequests* st = asyncGenRequestsOf(outer)->get();
    if (!st || st->running || st->queue.empty())
        return;
    st->running = true;
    AsyncGenRequest& req = st->queue.front();
    if (req.mode == 2) {
        // `return(value)`: the value is awaited first, as the language has it for a generator in any state. Then the
        // generator goes on with a return of what the value fulfilled with, or with a throw of its reason.
        st->awaitingReturn = true;
        const JSValue value = req.value.get();
        if (!isObject(value)) {
            vm.enqueueJob(6, outer, JSValue::undefined(), value);
            return;
        }
        JSValue awaited = promiseResolve(vm, value);
        if (awaited.isException()) {
            Handle reason = Handle::adopt(takeException(vm));
            asyncGenStep(vm, outer, 1, reason.get());
            return;
        }
        Handle awaitedKeep = Handle::adopt(awaited);
        performAwait(vm, awaited, outer, JSValue::undefined(), 6);
        return;
    }
    asyncGenStep(vm, outer, req.mode, req.value.get());
}

}  // namespace

bool asyncGenIdle(JSValue v)
{
    const auto* requests = asyncGenRequestsOf(v);
    return requests && (!*requests || (!(*requests)->running && (*requests)->queue.empty())) && !generatorRuns(v);
}

namespace {

/// What the async generator `self` keeps of its requests, made if it is not there.
std::unique_ptr<AsyncGenRequests>& asyncGenRequestsMade(VM& vm, JSValue self)
{
    auto& st = *asyncGenRequestsOf(self);
    if (!st) {
        vm.needsFinalizer(asObject(self));
        st = std::make_unique<AsyncGenRequests>();
    }
    return st;
}

/// The request that the async generator `self` runs in the call of its `next`, which has made none, is made now.
AsyncGenRequests& asyncGenRequestMade(VM& vm, JSValue self)
{
    auto& st = asyncGenRequestsMade(vm, self);
    if (!st->running) {
        st->queue.push_back(AsyncGenRequest{0, Handle(), Handle()});
        st->running = true;
    }
    return *st;
}

enum class AsyncGenDid { Threw, Waits, Gave };

/// What a step of the async generator `self` with no request did, which gave `out` and `done`, or threw (not `ok`): `out` is
/// (owned) what it threw, the promise of what it gives after its `await`, or what it gave.
AsyncGenDid asyncGenStepped(VM& vm, JSValue self, bool ok, JSValue* out, bool done)
{
    Handle keep = Handle::retained(self);
    AsyncGenDid did = AsyncGenDid::Gave;
    if (!ok) {
        did = AsyncGenDid::Threw;
        *out = takeException(vm);
    } else if (!done && vm.suspendedOnAwait) {
        const Handle awaited = Handle::adopt(*out);
        *out = newPromiseObject(vm);
        asyncGenRequestMade(vm, self).queue.front().promise = Handle::retained(*out);
        asyncGenAwait(vm, self, awaited.get());
        return AsyncGenDid::Waits;
    }
    // (It has a request when its body called one of its own methods.)
    if (AsyncGenRequests* st = asyncGenRequestsOf(self)->get(); st && st->running) {
        st->queue.pop_front();
        st->running = false;
        asyncGenDrain(vm, self);
    }
    return did;
}

/// `next(sent)` of the idle async generator `self`: what `asyncGenStepped` says of its step. `jobFrame`: whether its awaits
/// may go on in place.
AsyncGenDid asyncGenAdvance(VM& vm, JSValue self, JSValue sent, bool jobFrame, JSValue* out, bool* done)
{
    Handle keep = Handle::retained(self);
    const bool ok = resumeAsJob(vm, jobFrame ? vm.frameTop : nullptr, self, 0, sent, out, done);
    return asyncGenStepped(vm, self, ok, out, ok && *done);
}

/// Whether the `await` of a result goes on in place (`awaitInPlace`), with no `then` of the program's there to see the result.
bool resultAtOnce(const VM& vm) { return vm.jobs.empty() && !vm.asyncContextUsed && vm.noThenEpoch == vm.globalEpoch; }

/// What the `await` of an async generator's `next` waits for, when that gave or threw `out` (which it takes): owned.
JSValue asyncGenAnswer(VM& vm, AsyncGenDid did, JSValue out, bool done)
{
    if (did == AsyncGenDid::Waits)
        return out;
    Handle result = Handle::adopt(did == AsyncGenDid::Gave ? iterResult(vm, out, done) : out);
    if (did == AsyncGenDid::Gave && fulfillsAsItIs(vm, result.get()))
        return result.take();
    const JSValue promise = newPromiseObject(vm);
    if (did == AsyncGenDid::Gave)
        resolvePromise(vm, promise, result.get());
    else
        rejectPromise(vm, promise, result.get());
    return promise;
}

}  // namespace

JSValue asyncGenNextAwaited(VM& vm, JSValue self, JSValue sent)
{
    JSValue out;
    bool done = false;
    // Called from the job's frame, the generator's frame may go on in place as that one may (as in `VM::startAsync`).
    const AsyncGenDid did = asyncGenAdvance(vm, self, sent, vm.jobFrame && vm.jobFrame == vm.frameTop - 1, &out, &done);
    return asyncGenAnswer(vm, did, out, done);
}

int asyncGenNextHere(VM& vm, JSValue self, JSValue* out)
{
    if (!asyncGenIdle(self) || !resultAtOnce(vm))
        return 2;
    Handle keep = Handle::retained(self);
    bool done = false;
    const bool ok = resumeAsJob(vm, vm.frameTop, self, 0, JSValue::undefined(), out, &done);
    return asyncGenSteppedHere(vm, self, ok, out, ok && done);
}

int asyncGenSteppedHere(VM& vm, JSValue self, bool ok, JSValue* out, bool done)
{
    const AsyncGenDid did = asyncGenStepped(vm, self, ok, out, done);
    if (did == AsyncGenDid::Gave && resultAtOnce(vm))
        return done ? 1 : 0;
    if (did == AsyncGenDid::Threw && resultAtOnce(vm)) {
        vm.exception = std::exchange(*out, JSValue::undefined());
        vm.exceptionCode = ErrorCode::Exception;
        return -1;
    }
    *out = asyncGenAnswer(vm, did, *out, done);
    return 3;
}

namespace {

NATIVE(asyncGenEnqueue)
{
    UNUSED();
    const int mode = int(reinterpret_cast<std::intptr_t>(data));
    if (mode == 0 && asyncGenIdle(self) && resultAwaited(vm, args))
        return asyncGenNextAwaited(vm, self, arg(args, argc, 0));
    JSValue promise = newPromiseObject(vm);
    Handle promiseKeep = Handle::adopt(promise);
    auto* const st = asyncGenRequestsOf(self);
    if (!st) {
        JSValue e = vm.makeError(ErrorCode::TypeError, "next method called on an incompatible receiver");
        rejectPromise(vm, promise, e);
        release(e);
        return promiseKeep.take();
    }
    Handle keep = Handle::retained(self);
    if (generatorRuns(self))
        asyncGenRequestMade(vm, self);
    else
        asyncGenRequestsMade(vm, self);
    (*st)->queue.push_back(AsyncGenRequest{mode, Handle::retained(arg(args, argc, 0)), promiseKeep});
    asyncGenDrain(vm, self);
    return promiseKeep.take();
}

// ------------------------------------------------- the sync iterator in async clothes ---

struct SyncWrap : NativeState
{
    Handle iterator, next;
    void clear(VM&) noexcept override
    {
        iterator = Handle();
        next = Handle();
    }
    void values(Vec<JSValue>& out) const override
    {
        out.push_back(iterator.get());
        out.push_back(next.get());
    }
};

NATIVE(wrapUnwrap)
{
    UNUSED();
    Rare& r = carried(data);
    retain(arg(args, argc, 0));
    return iterResult(vm, arg(args, argc, 0), r.fnState != 0);
}

/// What a rejected value of `next()` or `return()` does: closes the sync iterator (boundTarget), then rejects with the same
/// reason (AsyncFromSyncIteratorContinuation with closeOnRejection).
NATIVE(wrapCloseOnReject)
{
    UNUSED();
    Rare& r = carried(data);
    const JSValue reason = arg(args, argc, 0);
    iteratorClose(vm, r.boundTarget, true);
    release(vm.exception);
    vm.exception = reason;
    retain(vm.exception);
    vm.exceptionCode = ErrorCode::Exception;
    return JSValue::exception();
}

NATIVE(syncWrapStep)
{
    UNUSED();
    SyncWrap* w = nullptr;
    if (isObject(self) && asObject(self)->cls() == ObjClass::Native)
        if (Rare* r = asObject(self)->rare())
            w = r->ext && &typeid(*r->ext) == &typeid(SyncWrap) ? static_cast<SyncWrap*>(r->ext) : nullptr;
    JSValue derived = newPromiseObject(vm);
    Handle derivedKeep = Handle::adopt(derived);
    if (!w) {
        JSValue e = vm.makeError(ErrorCode::TypeError, "next method called on an incompatible receiver");
        rejectPromise(vm, derived, e);
        release(e);
        return derivedKeep.take();
    }
    const int mode = int(reinterpret_cast<std::intptr_t>(data));  // 0 next, 1 throw, 2 return
    JSValue r;
    if (mode == 0) {
        r = vm.call(w->next.get(), w->iterator.get(), args, argc > 0 ? 1 : 0);
    } else {
        Key k = vm.internKey(std::string_view(mode == 1 ? "throw" : "return"));
        JSValue f = getProperty(vm, w->iterator.get(), k);
        detail::decRef(k);
        if (f.isException()) {
            r = f;
        } else if (f.isNullish()) {
            release(f);
            if (mode == 1) {
                // No `throw`: the iterator is closed to give it a chance to clean up, and that is a protocol violation.
                if (!iteratorClose(vm, w->iterator.get(), false)) {
                    r = JSValue::exception();
                } else {
                    r = vm.throwError(ErrorCode::TypeError, "The iterator does not provide a 'throw' method");
                }
            } else {
                retain(arg(args, argc, 0));
                r = iterResult(vm, arg(args, argc, 0), true);
            }
        } else {
            Handle fk = Handle::adopt(f);
            r = vm.call(f, w->iterator.get(), args, argc > 0 ? 1 : 0);
        }
    }
    if (r.isException()) {
        JSValue e = takeException(vm);
        rejectPromise(vm, derived, e);
        release(e);
        return derivedKeep.take();
    }
    Handle rKeep = Handle::adopt(r);
    if (!isObject(r)) {
        JSValue e = vm.makeError(ErrorCode::TypeError, "Iterator result " + describe(vm, r) + " is not an object");
        rejectPromise(vm, derived, e);
        release(e);
        return derivedKeep.take();
    }
    JSValue d = getProperty(vm, r, vm.atoms.done);
    if (d.isException()) {
        JSValue e = takeException(vm);
        rejectPromise(vm, derived, e);
        release(e);
        return derivedKeep.take();
    }
    const bool done = toBoolean(d);
    release(d);
    JSValue v = getProperty(vm, r, vm.atoms.value);
    if (v.isException()) {
        JSValue e = takeException(vm);
        rejectPromise(vm, derived, e);
        release(e);
        return derivedKeep.take();
    }
    Handle vKeep = Handle::adopt(v);
    JSValue wrapped = promiseResolve(vm, v);
    if (wrapped.isException()) {
        if (!done && mode != 2)  // (`next` and `throw` close the iterator; `return` has closed it)
            iteratorClose(vm, w->iterator.get(), true);
        JSValue e = takeException(vm);
        rejectPromise(vm, derived, e);
        release(e);
        return derivedKeep.take();
    }
    Handle wrappedKeep = Handle::adopt(wrapped);
    Handle unwrap = Handle::adopt(toJSValue(closureFn(vm, wrapUnwrap, JSValue::undefined(), JSValue::undefined(), done ? 1 : 0)));
    Handle onRejected;
    if (!done && mode != 2)
        onRejected = Handle::adopt(toJSValue(closureFn(vm, wrapCloseOnReject, w->iterator.get(), JSValue::undefined(), 0)));
    performThen(vm, wrapped, unwrap.get(), onRejected.get(), derived);
    return derivedKeep.take();
}

}  // namespace

void asyncStopped(VM& vm, JSValue generator, JSValue promise, JSValue out, bool done)
{
    if (out.isException()) {
        Handle e = Handle::adopt(takeException(vm));
        rejectPromise(vm, promise, e.get());
        return;
    }
    Handle keep = Handle::adopt(out);
    if (done)
        resolvePromise(vm, promise, out);
    else
        awaitValue(vm, out, generator, promise);
}

JSValue asyncStarted(VM& vm, JSValue generator, JSValue out)
{
    Handle gen = Handle::adopt(generator);
    Handle outKeep = Handle::adopt(out);
    JSValue promise = newPromiseObject(vm);
    Handle promiseKeep = Handle::adopt(promise);
    if (out.isException()) {
        outKeep.take();
        JSValue e = takeException(vm);
        rejectPromise(vm, promise, e);
        release(e);
    } else if (generator.isUndefined()) {
        resolvePromise(vm, promise, out);
    } else {
        awaitValue(vm, out, generator, promise);
    }
    return promiseKeep.take();
}

JSValue asyncFromSyncIterator(VM& vm, JSValue iterator, JSValue next)
{
    static_assert(true, "");
    JSObject* o = vm.newObject(vm.protos.object);
    Handle keep = Handle::adopt(toJSValue(o));
    o->h.cls = std::uint8_t(ObjClass::Native);
    auto* w = new SyncWrap();
    w->iterator = Handle::retained(iterator);
    w->next = Handle::retained(next);
    o->rareOf(vm).ext = w;
    method(vm, o, "next", syncWrapStep, 1, reinterpret_cast<void*>(0));
    method(vm, o, "throw", syncWrapStep, 1, reinterpret_cast<void*>(1));
    method(vm, o, "return", syncWrapStep, 1, reinterpret_cast<void*>(2));
    return keep.take();
}

JSValue hostNewPromise(VM& vm) { return newPromiseObject(vm); }

void promiseNewInPlace(VM& vm, JSValue out[3], unsigned mask)
{
    out[0] = newPromiseObject(vm);
    out[1] = out[2] = JSValue::undefined();
    if (!mask)
        return;
    Handle resolve, reject;
    makeResolvers(vm, out[0], &resolve, &reject, mask == 1 ? 1 : mask == 2 ? 3 : 2);
    out[1] = resolve.take();
    out[2] = reject.take();
}

std::uint32_t promiseCellShape(VM& vm) { return promiseRootFor(vm, vm.protos.promise)->id; }

std::uint32_t resolverCellImage(VM& vm, int which, void** slots)
{
    if (!vm.resolverShared[0])
        makeResolverShared(vm);
    if (!vm.resolverShape)
        vm.resolverShape = vm.rootShapeFor(vm.protos.function, 0)->id;
    *slots = static_cast<SlotsHeader*>(vm.resolverShared[which]) + 1;
    return vm.resolverShape;
}

JSValue resolverCellOf(VM& vm, JSValue promise, int which)
{
    void* slots;
    const std::uint32_t shape = resolverCellImage(vm, which, &slots);
    return toJSValue(resolverCell(vm, which, promise, 1, shape));
}

void promiseSettleFirst(VM& vm, JSValue promise, JSValue value, bool reject)
{
    JSPromise* d = promiseOf(promise);
    if (!d || d->h.own16 >= 1)
        return;
    d->h.own16 = 1;
    if (reject)
        rejectPromise(vm, promise, value);
    else
        resolvePromise(vm, promise, value);
}

JSValue promiseCallQuick(VM& vm, FastNative f, JSValue self, JSValue a, JSValue b)
{
    if (f == promiseResolveStatic) {
        if (self.bits != vm.promiseCtor.bits)
            return JSValue::hole();
        if (fulfillsAsItIs(vm, a))
            return newFulfilled(vm, a);
        if (!promisePristine(vm, a))
            return JSValue::hole();
        retain(a);
        return a;
    }
    if (!promisePristine(vm, self))
        return JSValue::hole();
    return f == promiseCatch ? promiseThenInPlace(vm, self, JSValue::undefined(), a) : promiseThenInPlace(vm, self, a, b);
}

JSValue promiseThenInPlace(VM& vm, JSValue promise, JSValue onFulfilled, JSValue onRejected)
{
    JSValue derived = newPromiseObject(vm);
    JSPromise* const p = static_cast<JSPromise*>(asObject(promise));
    if ((p->h.own8 & 3) == JSPromise::Pending && !(p->h.own8 & JSPromise::kReaction) && !vm.asyncContextUsed) [[likely]] {
        // The first reaction, as `performThen` and `addReaction` make it.
        p->first = derived;
        p->onFulfilled = isFunction(onFulfilled) ? onFulfilled : JSValue::undefined();
        p->onRejected = isFunction(onRejected) ? onRejected : JSValue::undefined();
        p->h.own8 |= JSPromise::kHandled | JSPromise::kReaction;
        return derived;
    }
    performThen(vm, promise, onFulfilled, onRejected, derived);
    return derived;
}

void hostWatchPromise(VM& vm, JSValue promise, JSValue onFulfilled, JSValue onRejected)
{
    JSPromise* d = promiseOf(promise);
    const bool handled = d->handled();
    release(promiseThenInPlace(vm, promise, onFulfilled, onRejected));
    if (!handled)
        d->h.own8 &= std::uint8_t(~JSPromise::kHandled);
}

void hostSettlePromise(VM& vm, JSValue promise, bool reject, JSValue value)
{
    if (reject)
        rejectPromise(vm, promise, value);
    else
        resolvePromise(vm, promise, value);
}

int promiseStateOf(JSValue promise, JSValue* result)
{
    const JSPromise* d = promiseOf(promise);
    if (!d)
        return -1;
    if (result)
        *result = d->result();
    return int(d->state());
}

bool promiseHandled(JSValue promise)
{
    const JSPromise* d = promiseOf(promise);
    return !d || d->handled();
}

void installPromise(VM& vm)
{
    {
        // %AsyncIteratorPrototype%, which `Symbol.asyncIterator` lives on, is what an async generator's prototype inherits from.
        JSObject* asyncIteratorProto = vm.newObject(vm.protos.object);
        symbolMethod(vm, asyncIteratorProto, vm.atoms.symAsyncIterator, "[Symbol.asyncIterator]",
                     [](VM&, JSValue self, const JSValue*, std::uint32_t, void*) -> JSValue {
                         retain(self);
                         return self;
                     }, 0);
        JSObject* agProto = vm.newObject(asyncIteratorProto);
        release(toJSValue(asyncIteratorProto));
        vm.setIntrinsic(&vm.protos.asyncGenerator, agProto);
        release(toJSValue(agProto));
        method(vm, agProto, "next", asyncGenEnqueue, 1, reinterpret_cast<void*>(0));
        if (JSValue* next = agProto->findOwn(vm, vm.atoms.next))
            vm.origAsyncGenNext = *next;
        if (JSValue* self = asyncIteratorProto->findOwn(vm, vm.atoms.symAsyncIterator))
            vm.origAsyncIteratorSelf = *self;
        method(vm, agProto, "throw", asyncGenEnqueue, 1, reinterpret_cast<void*>(1));
        method(vm, agProto, "return", asyncGenEnqueue, 1, reinterpret_cast<void*>(2));
        agProto->putOwn(vm, vm.atoms.symToStringTag, makeString(vm, std::string_view("AsyncGenerator")), attr::kConfigurable);
    }
    JSObject* proto = vm.newObject(vm.protos.object);
    vm.setIntrinsic(&vm.protos.promise, proto);
    release(toJSValue(proto));
    JSFunction* ctor = constructor(vm, "Promise", promiseCtor, 1, proto);
    ctor->flags |= JSFunction::kLateThis;
    vm.promiseCtor = toJSValue(ctor);
    retain(vm.promiseCtor);
    method(vm, proto, "then", promiseThen, 2);
    vm.promiseThen = *proto->findOwn(vm, vm.atoms.then);
    retain(vm.promiseThen);
    method(vm, proto, "catch", promiseCatch, 1);
    method(vm, proto, "finally", promiseFinally, 1);
    proto->putOwn(vm, vm.atoms.symToStringTag, makeString(vm, std::string_view("Promise")), attr::kConfigurable);
    method(vm, ctor, "resolve", promiseResolveStatic, 1);
    {
        Key resolveKey = vm.internKey(std::string_view("resolve"));
        vm.promiseResolveFn = *ctor->findOwn(vm, resolveKey);
        retain(vm.promiseResolveFn);
        detail::decRef(resolveKey);
    }
    method(vm, ctor, "reject", promiseRejectStatic, 1);
    method(vm, ctor, "all", promiseCombinator, 1, reinterpret_cast<void*>(0));
    method(vm, ctor, "allSettled", promiseCombinator, 1, reinterpret_cast<void*>(1));
    method(vm, ctor, "any", promiseCombinator, 1, reinterpret_cast<void*>(2));
    method(vm, ctor, "race", promiseCombinator, 1, reinterpret_cast<void*>(3));
    method(vm, ctor, "withResolvers", promiseWithResolvers, 0);
    {
        Key key = vm.internKey(std::string_view("withResolvers"));
        vm.promiseWithResolversFn = *ctor->findOwn(vm, key);
        retain(vm.promiseWithResolversFn);
        detail::decRef(key);
    }
    method(vm, ctor, "try", promiseTry, 1);
    method(vm, vm.global, "queueMicrotask", [](VM& vm2, JSValue, const JSValue* args, std::uint32_t argc, void*) -> JSValue {
        if (!isFunction(arg(args, argc, 0)))
            return typeError(vm2, "The callback must be a function");
        vm2.enqueueJob(3, args[0], JSValue::undefined(), JSValue::undefined());
        return JSValue::undefined();
    }, 1);
}

}  // namespace bi

namespace bi {
namespace {

/// `settle` of a promise that is fulfilled with `value`, whose count goes along.
inline void fulfillOwned(VM& vm, JSValue promise, JSValue value)
{
    JSPromise* const p = promiseOf(promise);
    const std::uint8_t was = p->h.own8;
    if ((was & 3) != JSPromise::Pending || (p->h.flags & cellflags::kHasRare) || vm.asyncContextUsed) [[unlikely]] {
        settle(vm, promise, JSPromise::Fulfilled, value);
        return;
    }
    const JSValue derived = p->first, onFulfilled = p->onFulfilled;
    p->settled(JSPromise::Fulfilled, value);
    if (!(was & JSPromise::kReaction))
        return;
    if (vm.asyncContextUsed) [[unlikely]]
        vm.enqueueOwned(JSValue::undefined(), was >> JSPromise::kJobShift, onFulfilled, derived, value);
    else
        vm.jobs.push_back(MicroJob{was >> JSPromise::kJobShift, vm.jobRealm(), onFulfilled, derived, value});
}

}  // namespace
}  // namespace bi

std::size_t VM::runThens()
{
    std::size_t ran = 0;
    if (frameTop != frameBase || !deferred || nativeStackLow())
        return 0;
    JSValue* const R = stackTop;
    bool entered = false;  // compiled code has run from here
    // Calls a compiled ordinary function with `value`, the `argc` arguments (`callLight`, which says what goes into its
    // frame), after the job left the queue. False, with nothing done, for any other.
    const auto called = [&](JSValue fn, JSValue value, std::uint32_t argc, JSValue* result) __attribute__((always_inline)) {
        auto* f = static_cast<JSFunction*>(asObject(fn));
        CodeBlock* c = f->code;
        if ((f->flags & JSFunction::kNative) || !c || !c->tier1 || !(c->flags & (CodeBlock::kArrow | CodeBlock::kStrict | CodeBlock::kNoThis)) ||
            (c->flags & (CodeBlock::kClassConstructor | CodeBlock::kGenerator | CodeBlock::kAsync | CodeBlock::kAsyncGen | CodeBlock::kNeedsArgs)) ||
            R + c->nregs + 8 > stackEnd)
            return false;
        jobs.pop_front();
        if (R + c->nregs + 1 > stackInit) [[unlikely]]
            fillStack(R + c->nregs + 1);
        R[0] = JSValue::undefined();
        if (c->nparams)
            R[1] = value;
        for (std::uint32_t i = 2; i <= c->nparams; ++i)
            R[i] = JSValue::undefined();
        *frameTop++ = Frame{c, f, nullptr, R, 0, 0, argc, false, true, 0, JSValue::undefined()};
        *result = entered ? JSValue::raw(enterTier1Again(*this, frameTop - 1, c->tier1)) : enterTier1(*this, c->tier1, 0);
        entered = true;
        stackTop = R;
        afterJob();
        return true;
    };
    while (!jobs.empty() && !asyncContextUsed && realms_.empty()) {
        // (Each part on its own: a copy of the whole waits for the stores that made it.)
        const MicroJob& front = jobs.front();
        const struct
        {
            int kind;
            JSValue a, b, c;
        } job{front.kind, front.a, front.b, front.c};
        // (Of many reactions that wait at once, the cells of a job a few turns away have left the caches.)
        if (jobs.size() > 24) {
            const auto fetch = [](JSValue v, std::size_t at) {
                if (v.isCell())
                    __builtin_prefetch(reinterpret_cast<const char*>(v.asCell()) + at);
            };
            fetch(jobs.begin()[24].b, 0);
            fetch(jobs.begin()[24].b, sizeof(JSPromise) - 1);
            fetch(jobs.begin()[12].a, 0);
            fetch(jobs.begin()[12].c, 0);
        }
        if (job.kind == 2) {
            // A promise follows another: a reaction with no handlers, which takes the count of the one that follows.
            if (job.c.bits != promiseThen.bits || !bi::promisePristine(*this, job.b))
                break;
            jobs.pop_front();
            bi::performThen(*this, job.b, JSValue::undefined(), JSValue::undefined(), job.a);
            release(job.a);
        } else if (job.kind == 0 && bi::promiseOf(job.b)) {
            JSValue result = job.c;
            if (job.a.isUndefined()) {
                jobs.pop_front();
                retain(result);
            } else {
                if (!called(job.a, job.c, 1, &result))
                    break;
            }
            if (result.isException()) [[unlikely]] {
                const JSValue e = bi::takeException(*this);
                bi::rejectPromise(*this, job.b, e);
                release(e);
            } else if (bi::fulfillsAsItIs(*this, result)) {
                bi::fulfillOwned(*this, job.b, result);
            } else {
                bi::resolvePromise(*this, job.b, result);
                release(result);
            }
            release(job.a);
        } else if (job.kind == 3) {
            JSValue result;
            if (!called(job.a, JSValue::undefined(), 0, &result))
                break;
            if (result.isException()) [[unlikely]]
                bi::plainCallThrew(*this);
        } else if (job.kind == 8) {
            jobs.pop_front();
            // An element of Promise.all that is not the last to come in goes to its place.
            auto* const record = static_cast<JSArray*>(asObject(job.a));
            const std::uint32_t bits = std::uint32_t(job.b.asInt32());
            auto* const values = static_cast<JSArray*>(asObject(record->store[0]));
            const JSValue waiting = record->store[1];
            if (!(bits & 6) && values->boxed() && waiting.isInt32() && waiting.asInt32() > 1) [[likely]] {
                values->store[bits >> 3] = job.c;
                values->noteStore(bits >> 3, job.c);
                record->store[1] = JSValue::int32(waiting.asInt32() - 1);
            } else {
                bi::combinatorValue(*this, job.a, bits, true, job.c);
            }
        } else {
            break;
        }
        release(job.b);
        release(job.c);
        ++ran;
        ++keptEpoch;
    }
    return ran;
}

std::size_t VM::runJobs()
{
    std::size_t ran = 0;
    struct Running
    {
        bool& flag;
        const bool outer;
        explicit Running(bool& f) noexcept : flag(f), outer(!f) { flag = true; }
        ~Running()
        {
            if (outer)
                flag = false;
        }
    };
    {
    const Running running(runningJobs_);
    const std::uint32_t baseBefore = std::exchange(jobBase_, realmBits >> JSFunction::kRealmShift), originBefore = jobOrigin_;
    struct Back
    {
        std::uint32_t& base;
        std::uint32_t& origin;
        const std::uint32_t baseBefore, originBefore;
        ~Back()
        {
            base = baseBefore;
            origin = originBefore;
        }
    } back{jobBase_, jobOrigin_, baseBefore, originBefore};
    if (running.outer && frameTop == frameBase)
        ++keptEpoch;  // the host's own job is over: what a WeakRef showed in it is the collector's again
    for (;;) {
        while (!jobs.empty()) {
            const int kind = jobs.front().kind;
            if (const std::size_t n = kind == 4 ? runAwaits() : kind <= 3 || kind == 8 ? runThens() : 0) {
                ran += n;
                continue;
            }
            MicroJob job = jobs.front();
            jobs.pop_front();
            // The job runs in the context it was queued in; then the one around `runJobs` is current again. One call
            // of runJob, so that it stays inlined here.
            const bool switched = asyncContextUsed;
            JSValue around = JSValue::undefined();
            if (switched) {
                around = asyncContext;
                asyncContext = jobContexts.front();  // the queue's count passes to `asyncContext`
                jobContexts.pop_front();
            }
            jobOrigin_ = job.realm;
            bi::runJob(*this, job);
            if (job.realm && realms_[job.realm].jobs && --realms_[job.realm].jobs == 0)
                shadowDropped_ = true;
            if (switched) {
                release(asyncContext);
                asyncContext = around;
            }
            release(job.a);
            release(job.b);
            release(job.c);
            ++ran;
            ++keptEpoch;
        }
        if (resetContextAfterJobs && running.outer) {
            resetContextAfterJobs = false;
            release(asyncContext);
            asyncContext = JSValue::undefined();
        }
        if (rejectedUnhandled.empty() || !running.outer)
            break;
        // The queue is empty: a rejected promise that still has no reaction will not get one from a job. The host's
        // handler may queue more, so the loop goes on.
        const Vec<JSValue> rejected(rejectedUnhandled.begin(), rejectedUnhandled.end());
        rejectedUnhandled.clear();
        for (JSValue p : rejected) {
            JSValue reason;
            if (bi::promiseStateOf(p, &reason) == 2 && !bi::promiseHandled(p) && ctx.unhandledRejection) {
                const Value r = toValue(*this, reason);
                const Value of = toValue(*this, p);
                try {
                    ctx.unhandledRejection(r, of);
                } catch (...) {
                }
            }
            release(p);
        }
    }
    }
    releaseIdleShadowRealms();
    if (frameTop == frameBase)
        atHost();
    return ran;
}

FastNative promiseThenNative() noexcept { return bi::promiseThen; }
FastNative promiseCatchNative() noexcept { return bi::promiseCatch; }
FastNative promiseResolveNative() noexcept { return bi::promiseResolveStatic; }

}  // namespace vm
}  // namespace internal
}  // namespace script
