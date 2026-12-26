// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

#include "script/internal/ecmascript/object.hpp"
#include "script/internal/vm/vm.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>

#include "script/internal/vm/census.hpp"
#include "script/internal/vm/bytecode.hpp"
#include "script/internal/vm/object.hpp"
#include "base/utf16.hpp"
#include "sys/vm.hpp"

namespace script {
namespace internal {
namespace vm {

namespace {

mem::LocalHeap::Options heapOptionsFor(VM* owner)
{
    mem::LocalHeap::Options options = payloadHeapOptions();
    options.owner = owner;
    return options;
}

}  // namespace

VM::VM(ContextImpl& context) : ctx(context), heap(heapOptionsFor(this))
{
    interruptSet = &ctx.interruptSet;
    for (JSValue& v : smallStrings)
        v = JSValue::undefined();
    for (JSValue& v : recentParts)
        v = JSValue::undefined();
    // 2^23 ids, eight bytes each, reserved once so that the table never moves.
    const sys::VmRegion region = sys::vmReserve(std::size_t(kShapeIdSpace) * sizeof(Shape*));
    shapeRegionBase_ = region.base;
    shapeRegionBytes_ = region.bytes;
    shapeTable_ = static_cast<Shape**>(region.base);

    const std::size_t stackBytes = std::size_t(32) << 20;
    const sys::VmRegion stack = sys::vmReserve(stackBytes);
    stackRegionBase_ = stack.base;
    stackRegionBytes_ = stack.bytes;
    stackBase = stackTop = stackCommitted_ = static_cast<JSValue*>(stack.base);
    stackEnd = stackBase + stack.bytes / sizeof(JSValue);
    commitStack(stackBase);
    // A frame is pushed without ever growing the vector, so pointers into it stay good.
    frameCapacity = std::uint32_t(ctx.options.stackLimit) + 16;
    frameBase = static_cast<Frame*>(allocPayload(sizeof(Frame) * frameCapacity));
    frameTop = frameBase;
    frameLimit = frameBase + frameCapacity - 2;
    stackInit = stackBase;
    switch (ctx.options.jit.mode) {
    case JitOptions::Mode::Off: tier1Threshold = 0; break;
    case JitOptions::Mode::Eager: tier1Threshold = 1; break;
    default: tier1Threshold = ctx.options.jit.threshold ? ctx.options.jit.threshold : 1; break;
    }
    // The optimizing form takes over a function or loop that has been hot in the baseline code for this many calls or
    // iterations; with the JIT off there is nothing to take over from.
    tier2Threshold = tier1Threshold ? 2000 : 0;
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
    if (const char* t = std::getenv("SCRIPT_VM_TIER1"))
        tier1Threshold = std::uint32_t(std::atoi(t));
    if (const char* t = std::getenv("SCRIPT_VM_TIER2"))
        tier2Threshold = std::atoi(t);
    if (const char* t = std::getenv("SCRIPT_VM_KINDS"))
        arrayKinds = *t == '1';
    if (const char* t = std::getenv("SCRIPT_VM_SHAPEGEN"))  // uses of a shape index before it is recycled (2: all the time)
        shapeGenerations = std::uint32_t(std::max(2, std::atoi(t)));
#endif
    // The build's cap (SCRIPT_VM_TIERS) holds over the options and the environment.
#if SCRIPT_VM_TIERS < 1
    tier1Threshold = 0;
#endif
#if SCRIPT_VM_TIERS < 2
    tier2Threshold = 0;
#endif
    // Native code takes an object for true, for an object or a function to `typeof`, and for unequal to null: a context
    // that can have the one object that is none of these makes no native code.
    if (ctx.options.htmlDDA)
        tier1Threshold = tier2Threshold = 0;
    if (tier2Threshold > 0)
        globalWatch.reset(new std::uint8_t[kWatchable]());
    selfInlining = tier2Threshold > 0 ? 2 : 0;
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
    if (const char* t = std::getenv("SCRIPT_VM_SELFINLINE"))
    {
        selfInlining = selfInlining ? std::uint8_t(std::min(std::max(std::atoi(t), 0), 4)) : 0;
        selfInliningSet = true;
    }
#endif

#if defined(SCRIPT_JIT_ENV_OVERRIDE)
    // Testing: every cascade of frees bounded (`Options::freeBudget`), in programs that do not ask for it.
    if (const char* t = std::getenv("SCRIPT_VM_FREE_BUDGET"))
        ctx.options.freeBudget = std::size_t(std::atoi(t));
#endif

    // Frames without counts.
    deferred = ctx.options.memory == Context::Options::Memory::Deferred;
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
    // Testing: the mode of every context that does not ask for `Counted`, and the zero-count table's least limit (0: every
    // allocation scans).
    if (const char* t = std::getenv("SCRIPT_VM_DEFERRED"); t && ctx.options.memory == Context::Options::Memory::Deferred)
        deferred = std::atoi(t) != 0;
    if (const char* z = std::getenv("SCRIPT_VM_ZCT"))
        zctMin_ = std::size_t(std::atoi(z));
#endif
    if (deferred) {
        ctx.deferredVm = this;
        setZctLimit();
        young = true;
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
        if (const char* y = std::getenv("SCRIPT_VM_YOUNG"))
            young = std::atoi(y) != 0;
#endif
        if (young) {
            youngBase_ = youngTop_ = static_cast<CellPtr*>(allocPayload(kYoungCells * sizeof(CellPtr)));
            youngEnd_ = youngBase_ + kYoungCells;
            youngWork_.reserve(kYoungCells);
        }
    }

    mergeInlining = tier2Threshold > 0;
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
    if (const char* t = std::getenv("SCRIPT_VM_MERGE"))
        mergeInlining = mergeInlining && std::atoi(t) != 0;
    if (const char* t = std::getenv("SCRIPT_VM_MATCHLIT"))
        shareMatchLiterals = std::atoi(t) != 0;
    if (const char* t = std::getenv("SCRIPT_VM_TYPEOF"))
        typeofNumbers = std::uint8_t(std::min(std::max(std::atoi(t), 0), 2));
#endif

    atoms.length = internKey("length");
    atoms.prototype = internKey("prototype");
    atoms.constructor = internKey("constructor");
    atoms.name = internKey("name");
    atoms.value = internKey("value");
    atoms.done = internKey("done");
    atoms.toString_ = internKey("toString");
    atoms.valueOf_ = internKey("valueOf");
    atoms.next = internKey("next");
    atoms.lastIndex = internKey("lastIndex");
    atoms.index = internKey("index");
    atoms.input = internKey("input");
    atoms.groups = internKey("groups");
    atoms.indices = internKey("indices");
    atoms.then = internKey("then");
    atoms.return_ = internKey("return");
    atoms.join = internKey("join");
    atoms.callee = internKey("callee");
    atoms.message = internKey("message");
    atoms.stackTraceLimit = internKey("stackTraceLimit");
    atoms.flags = internKey("flags");
    atoms.exec = internKey("exec");
    atoms.add = internKey("add");
    atoms.set = internKey("set");
    atoms.get = internKey("get");
    atoms.enumerable = internKey("enumerable");
    atoms.configurable = internKey("configurable");
    atoms.writable = internKey("writable");
    atoms.undefined_ = internKey("undefined");
    atoms.null_ = internKey("null");
    atoms.true_ = internKey("true");
    atoms.false_ = internKey("false");
    {
        struct Well
        {
            Key Atoms::*slot;
            const char* name;
        };
        for (const Well& w : {Well{&Atoms::symIterator, "Symbol.iterator"}, Well{&Atoms::symAsyncIterator, "Symbol.asyncIterator"},
                              Well{&Atoms::symToPrimitive, "Symbol.toPrimitive"}, Well{&Atoms::symToStringTag, "Symbol.toStringTag"},
                              Well{&Atoms::symHasInstance, "Symbol.hasInstance"}, Well{&Atoms::symSpecies, "Symbol.species"},
                              Well{&Atoms::symMatch, "Symbol.match"}, Well{&Atoms::symMatchAll, "Symbol.matchAll"},
                              Well{&Atoms::symReplace, "Symbol.replace"}, Well{&Atoms::symSearch, "Symbol.search"},
                              Well{&Atoms::symSplit, "Symbol.split"},
                              Well{&Atoms::symIsConcatSpreadable, "Symbol.isConcatSpreadable"},
                              Well{&Atoms::symUnscopables, "Symbol.unscopables"}, Well{&Atoms::symDispose, "Symbol.dispose"},
                              Well{&Atoms::symAsyncDispose, "Symbol.asyncDispose"},
                              Well{&Atoms::symMetadata, "Symbol.metadata"}})
            atoms.*(w.slot) = [&] {
                const std::string_view ascii(w.name);
                const String text(ascii.begin(), ascii.end());
                return static_cast<Key>(newSymbol(StringView(text), true).asCell());
            }();
    }
    {
        const JSValue name = newSymbol(StringView(u"stack"), true);
        static_cast<ecmascript::SymbolCell*>(name.asCell())->isPrivate = true;
        atoms.errorStack = static_cast<Key>(name.asCell());
    }
    callHook = [](VM& vm, JSValue callee, JSValue thisValue, const JSValue* args, std::uint32_t argc, void*) {
        return vm.call(callee, thisValue, args, argc);
    };
    installBuiltins();
}

VM::RealmSlot* VM::otherGlobal(const JSObject* o) const noexcept
{
    for (const RealmSlot& slot : realms_)
        if (slot.global == o && slot.state)
            return const_cast<RealmSlot*>(&slot);
    return nullptr;
}

std::uint32_t VM::freeRealmNumber()
{
    // A number is free when its realm is gone and no function or program of it is left: every cell is looked at.
    bool live[kMaxRealms] = {};
    heap.forEachSlot(
        [](void* context, void* slot) {
            const CellPtr cell = static_cast<CellPtr>(slot);
            if (kindOf(cell) == Kind::Object && headerOf(cell)->cls == std::uint8_t(ObjClass::Function))
                static_cast<bool*>(context)[reinterpret_cast<JSFunction*>(cell)->flags >> JSFunction::kRealmShift] = true;
        },
        live);
    codeByUid_.forEach([&live](std::uint64_t, CodeBlock* code) {
        if (code->flags & CodeBlock::kRealmKnown)
            live[code->flags >> JSFunction::kRealmShift] = true;
    });
    for (std::uint32_t id = 1; id < realms_.size(); ++id)
        if (realms_[id].gone && !realms_[id].state && !live[id])
            return id;
    return 0;
}

std::uint32_t VM::jobRealmOfMany() noexcept
{
    const std::uint32_t here = realmBits >> JSFunction::kRealmShift;
    const std::uint32_t realm = runningJobs_ && here == jobBase_ ? jobOrigin_ : here;
    if (realms_[realm].shadow)
        ++realms_[realm].jobs;
    return realm;
}

void VM::releaseIdleShadowRealms()
{
    if (!shadowDropped_)
        return;
    shadowDropped_ = false;
    const std::size_t n = realms_.size();
    const std::uint32_t here = realmBits >> JSFunction::kRealmShift;
    std::vector<bool> live(n);
    for (std::size_t i = 0; i < n; ++i)
        live[i] = !realms_[i].gone && (!realms_[i].shadow || realms_[i].entered || realms_[i].jobs || i == here);
    for (bool more = true; more;) {
        more = false;
        for (std::size_t t = 1; t < n; ++t) {
            if (live[t] || realms_[t].gone)
                continue;
            const std::vector<std::uint32_t>& by = realms_[t].heldBy;
            for (std::size_t h = 0; h < by.size() && !live[t]; ++h)
                live[t] = by[h] && live[h];
            more = more || live[t];
        }
    }
    for (std::size_t t = 1; t < n; ++t)
        if (!live[t] && !realms_[t].gone)
            releaseRealm(std::uint32_t(t));
}

std::uint32_t VM::createRealm()
{
    releaseIdleShadowRealms();
    if (realms_.empty()) {
        realms_.emplace_back();
        // (A realm's global object is written by the runtime only, as a prototype is: `slotWritten` sees every write.)
        global->h.flags |= cellflags::kIsProto;
    }
    std::uint32_t id = std::uint32_t(realms_.size());
    if (id >= kMaxRealms) {
        id = freeRealmNumber();
        if (!id)
            return 0;
        realms_[id] = RealmSlot{};
    } else {
        realms_.emplace_back();
    }
    realms_[id].state = std::make_unique<RealmState>();
    realms_[id].stamp = ++realmStamp_;
    const std::uint32_t from = realmBits >> JSFunction::kRealmShift;
    const bool watch = globalWatch != nullptr;
    enterRealm(id);
    RealmBack back{*this, from};
    if (watch)
        globalWatch.reset(new std::uint8_t[kWatchable]());
    installBuiltins();
    global->h.flags |= cellflags::kIsProto;
    return id;
}

bool VM::enterRealm(std::uint32_t id)
{
    RealmSlot& to = realms_[id];
    if (to.gone) {
        throwError(ErrorCode::TypeError, "The realm of the function is gone");
        return false;
    }
    RealmSlot& mine = realms_[realmBits >> JSFunction::kRealmShift];
    RealmState& here = *this;
    if (!mine.state)
        mine.state = std::make_unique<RealmState>();
    *mine.state = std::move(here);
    mine.global = mine.state->global;
    here = std::move(*to.state);
    to.global = nullptr;
    ++to.entered;
    realmBits = id << JSFunction::kRealmShift;
    return true;
}

void VM::leaveRealm(std::uint32_t id) noexcept
{
    const std::uint32_t left = realmBits >> JSFunction::kRealmShift;
    RealmSlot& mine = realms_[left];
    RealmSlot& to = realms_[id];
    RealmState& here = *this;
    *mine.state = std::move(here);
    mine.global = mine.state->global;
    here = std::move(*to.state);
    to.global = nullptr;
    --mine.entered;
    realmBits = id << JSFunction::kRealmShift;
    if (mine.gone && mine.entered == 0)
        releaseRealm(left);
}

void VM::releaseRealm(std::uint32_t id)
{
    if (id == 0 || id >= realms_.size() || !realms_[id].state)
        return;
    RealmSlot& slot = realms_[id];
    slot.gone = true;
    if (id == realmBits >> JSFunction::kRealmShift || slot.entered)
        return;  // (when the last call into it returns: `leaveRealm`)
    releaseRealmRoots(*slot.state);
    slot.state.reset();
    slot.global = nullptr;
}

JSValue VM::callAcross(JSFunction* f, JSValue thisValue, const JSValue* args, std::uint32_t argc, int how, JSValue target)
{
    const std::uint32_t from = realmBits >> JSFunction::kRealmShift;
    if (!enterRealm(f->flags >> JSFunction::kRealmShift))
        return JSValue::exception();
    RealmBack back{*this, from};
    evalCode = nullptr;  // (never a direct `eval`: that is this realm's own `eval`)
    const std::uint32_t savedFrame = acrossFrame_, savedFrom = acrossFrom_;
    acrossFrame_ = how ? frameCount() : ~0u;
    acrossFrom_ = from;
    const JSValue result =
        how == 2 ? construct(toJSValue(f), args, argc, target) : callInternal(toJSValue(f), thisValue, args, argc, how == 1, target);
    acrossFrame_ = savedFrame;
    acrossFrom_ = savedFrom;
    return result;
}

void VM::throwDerivedReturn(const Frame* fr, bool noSuper)
{
    const auto raise = [&] {
        if (noSuper)
            throwError(ErrorCode::ReferenceError, "a derived constructor did not call super()");
        else
            throwError(ErrorCode::TypeError, "a derived constructor can only return an object or undefined");
    };
    const std::uint32_t here = realmBits >> JSFunction::kRealmShift;
    if (std::uint32_t(fr - frameBase) != acrossFrame_ || acrossFrom_ == here || !enterRealm(acrossFrom_))
        return raise();
    RealmBack back{*this, here};
    raise();
}

bool VM::arrayConstructorElsewhere(JSValue c) const noexcept
{
    if (realms_.empty() || !isFunction(c))
        return false;
    const std::uint32_t id = static_cast<JSFunction*>(asObject(c))->flags >> JSFunction::kRealmShift;
    return id != realmBits >> JSFunction::kRealmShift && realms_[id].state && realms_[id].state->arrayConstructor.bits == c.bits;
}

bool VM::intrinsicElsewhere(const JSObject* o, JSObject* Intrinsics::* which) const noexcept
{
    for (const RealmSlot& slot : realms_)
        if (slot.global && slot.state && slot.state->protos.*which == o)
            return true;
    return false;
}

JSObject* VM::protoInRealmOf(JSValue target, JSObject* own) noexcept
{
    if (realms_.empty())
        return own;
    // (As `functionRealm`: a bound function's and a proxy's realm is that of what they stand for.)
    while (isObject(target)) {
        JSObject* o = asObject(target);
        if (ProxyState* ps = proxyOf(o))
            target = ps->target;
        else if (Rare* r = o->rare(); r && isFunction(r->boundTarget))
            target = r->boundTarget;
        else
            break;
    }
    if (!isFunction(target))
        return own;
    const std::uint32_t id = static_cast<JSFunction*>(asObject(target))->flags >> JSFunction::kRealmShift;
    if (id == realmBits >> JSFunction::kRealmShift || !realms_[id].state)
        return own;
    const RealmState& other = *realms_[id].state;
    const auto at = [own](JSObject* const* mine, JSObject* const* theirs, std::size_t n) -> JSObject* {
        for (std::size_t i = 0; i < n; ++i)
            if (mine[i] == own)
                return theirs[i];
        return nullptr;
    };
    JSObject* found = at(reinterpret_cast<JSObject* const*>(&protos), reinterpret_cast<JSObject* const*>(&other.protos),
                         sizeof(Intrinsics) / sizeof(JSObject*));
    if (!found)
        found = at(errorProtos, other.errorProtos, std::size(errorProtos));
    if (!found)
        found = at(ctorProtos.data(), other.ctorProtos.data(), std::min(ctorProtos.size(), other.ctorProtos.size()));
    return found ? found : own;
}

void VM::megaClear() noexcept
{
    for (std::uint32_t i = 0; megaStores && i < (1u << kMegaBits); ++i) {
        MegaStore& e = megaStores[i];
        if (e.validity)
            releaseValidity(e.validity);
        if (e.key)
            detail::decRef(e.key);
        e = MegaStore{};
    }
    if (!megaRead)
        return;
    for (std::uint32_t i = 0; i < (1u << kMegaBits); ++i) {
        MegaEntry& e = megaRead[i];
        if (e.validity)
            releaseValidity(e.validity);
        if (e.absent)
            releaseValidity(e.absent);
        if (e.key)
            detail::decRef(e.key);
        e = MegaEntry{};
    }
}

VM::~VM()
{
    // `releaseRoots` ran before the context's cells went; what is left is the memory the VM itself reserved.
    if (!tearingDown)
        releaseRoots();
    for (void* chunk : validityChunks_)
        freePayload(chunk, kValidityChunkBytes);
    if (zctBase_)
        freePayload(zctBase_, std::size_t(zctCap_ - zctBase_) * sizeof(CellPtr));
    if (youngBase_)
        freePayload(youngBase_, kYoungCells * sizeof(CellPtr));
    if (shadow_)
        freePayload(shadow_, shadowCap_ * sizeof(JSValue));
    for (AllocSite* chunk : siteChunks_)
        freePayload(chunk, 1024 * sizeof(AllocSite));
    if (shapeRegionBase_)
        sys::vmUnmap(shapeRegionBase_, shapeRegionBytes_);
    if (stackRegionBase_)
        sys::vmUnmap(stackRegionBase_, stackRegionBytes_);
    if (frameBase)
        freePayload(frameBase, sizeof(Frame) * frameCapacity);
    std::free(megaRead);
    std::free(megaStores);
    for (void* block : resolverShared)
        if (block) {
            reinterpret_cast<Rare*>(static_cast<char*>(block) + sizeof(SlotsHeader))->~Rare();
            ::operator delete(block);
        }
}

void VM::afterCollect() noexcept
{
    sweepSymbolRegistry();
    if (!retiredCode_.empty()) [[unlikely]]
        releaseRetiredCodeOffStack();
    JSValue* const peak = std::max(stackInit, stackPeak_);
    if (std::size_t(peak - stackBase) * sizeof(JSValue) > 2 * kStackKeepBytes) [[unlikely]]
        stackTrimDue_ = true;
    if (!lastCollectMinor_)
        ageCode();
    shrinkIdleBuffers();
    if (ctx.trimsNow)
        heap.trim();
}

void VM::trimAfterBurst() noexcept
{
    shrinkIdleBuffers();
    heap.trim();
}

void VM::commitStack(JSValue* upTo) noexcept
{
    // Twice what there is, so that a deep recursion asks the system a few times only.
    const std::size_t have = std::size_t(stackCommitted_ - stackBase), want = std::size_t(upTo - stackBase) + kStackSlack;
    const std::size_t step = kStackStepBytes / sizeof(JSValue);
    const std::size_t size = std::min(std::size_t(stackEnd - stackBase), (std::max(have * 2, want) + step - 1) / step * step);
    sys::vmCommit(stackCommitted_, (size - have) * sizeof(JSValue));
    stackCommitted_ = stackBase + size;
    stackFillLimit = stackCommitted_ - (stackCommitted_ == stackEnd ? 8 : kStackSlack);
}

void VM::trimStack() noexcept
{
    // No frame is left: the registers past the top are nobody's. Past what is kept, their values go (counted ones hold a
    // count, as a frame's dead temporaries do until a call clears them), their pages go back, and they are filled again
    // when a call reaches that far (`fillStack`).
    stackTrimDue_ = false;
    const std::size_t page = sys::pageSize();
    JSValue* const keep = std::max(stackTop, stackBase + kStackKeepBytes / sizeof(JSValue));
    JSValue* const from = reinterpret_cast<JSValue*>((reinterpret_cast<std::uintptr_t>(keep) + page - 1) & ~(page - 1));
    JSValue* const to = std::max(stackInit, stackPeak_);
    stackPeak_ = nullptr;
    if (from >= to)
        return;
    if (stackInit > from) {
        if (!deferred)
            for (JSValue* r = from; r < stackInit; ++r) {
                const JSValue v = *r;
                *r = JSValue::undefined();
                release(v);
            }
        stackInit = from;
    }
    const std::uintptr_t end = (reinterpret_cast<std::uintptr_t>(to) + page - 1) & ~(page - 1);
    sys::vmDiscard(from, std::size_t(end - reinterpret_cast<std::uintptr_t>(from)));
}

namespace {

/// A buffer that holds under a quarter of its room goes back to twice what it holds (`floor` at least).
template <class V>
void shrinkIfIdle(V& v, std::size_t floor) noexcept
{
    if (v.capacity() <= floor || v.size() * 4 > v.capacity())
        return;
    try {
        V fresh;
        fresh.reserve(std::max(floor, v.size() * 2));
        fresh.assign(v.begin(), v.end());
        v.swap(fresh);
    } catch (...) {
    }
}

}  // namespace

void VM::shrinkIdleBuffers() noexcept
{
    if (hostArgs.size() > hostArgDepth + 4)
        hostArgs.resize(hostArgDepth + 4);  // what a deep nesting of host calls left
    for (std::size_t i = hostArgDepth; i < hostArgs.size(); ++i)
        if (hostArgs[i]->capacity() > 256)
            Vec<JSValue>().swap(*hostArgs[i]);
    shrinkIfIdle(pending_, 64);
    shrinkIfIdle(deferredFree_, 64);
    shrinkIfIdle(transient_, 64);
    zctOld_.shrinkIfIdle(256);
    shrinkIfIdle(arraySitesFree_, 64);
    shrinkIfIdle(epochCodes, 64);
    shrinkIfIdle(pollCodes, 64);
    shrinkIfIdle(stackSeen, 64);
    shrinkIfIdle(boxScratch, 64);
    shrinkIfIdle(rejectedUnhandled, 64);
    jobs.shrinkIfIdle(256);
    jobContexts.shrinkIfIdle(64);
    codeByUid_.shrinkIfIdle();
    // The zero-count table: its room follows the limit the last scan set (`setZctLimit`); a burst leaves far more.
    const std::size_t zctRoom = std::size_t(zctCap_ - zctBase_), zctUsed = std::size_t(zctTop_ - zctBase_);
    const std::size_t zctWant = std::max<std::size_t>({zctLimit_, 2 * zctUsed, 1024});
    if (zctBase_ && zctRoom > 4 * zctWant) {
        try {
            auto* fresh = static_cast<CellPtr*>(allocPayload(zctWant * sizeof(CellPtr)));
            if (zctUsed)
                std::memcpy(fresh, zctBase_, zctUsed * sizeof(CellPtr));
            freePayload(zctBase_, zctRoom * sizeof(CellPtr));
            zctBase_ = fresh;
            zctTop_ = fresh + zctUsed;
            zctCap_ = fresh + zctWant;
            zctEnd_ = zctBase_ + std::min(zctLimit_, zctWant);
        } catch (...) {
        }
    }
    // The shadow of the register stack: as deep as the deepest scan went.
    const std::size_t shadowWant = std::max<std::size_t>(256, 2 * shadowLen_);
    if (shadow_ && shadowCap_ > 4 * shadowWant) {
        try {
            auto* fresh = static_cast<JSValue*>(allocPayload(shadowWant * sizeof(JSValue)));
            if (shadowLen_)
                std::memcpy(fresh, shadow_, shadowLen_ * sizeof(JSValue));
            freePayload(shadow_, shadowCap_ * sizeof(JSValue));
            shadow_ = fresh;
            shadowCap_ = shadowWant;
        } catch (...) {
        }
    }
}

void VM::addCodeRoot(CodeBlock** slot)
{
    codeRoots_.push_back(slot);
}

void VM::removeCodeRoot(CodeBlock** slot) noexcept
{
    codeRoots_.erase(std::remove(codeRoots_.begin(), codeRoots_.end(), slot), codeRoots_.end());
}

std::string VM::captureStack() const { return captureStack(16, nullptr); }

std::string VM::captureStack(std::size_t limit, const JSFunction* skipTo) const
{
    std::string out;
    appendStack(out, limit, skipTo);
    return out;
}

namespace {

void appendNumber(std::string& out, std::uint32_t n)
{
    char digits[10];
    int k = 0;
    do {
        digits[k++] = char('0' + n % 10);
        n /= 10;
    } while (n);
    while (k)
        out += digits[--k];
}

/// "\n    at name (file:line:column)", written straight into `out`: no string of its own for any part.
void appendFrame(std::string& out, const CodeBlock* owner, const char* unnamed, std::uint32_t position)
{
    out += "\n    at ";
    const std::size_t before = out.size();
    if (owner->name)
        base::appendUtf8FromUtf16(static_cast<StringCell*>(owner->name)->text(), out);
    if (out.size() == before)
        out += unnamed;
    out += " (";
    if (owner->file)
        base::appendUtf8FromUtf16(StringView(*owner->file), out);
    out += ':';
    appendNumber(out, positionLine(position));
    if (const std::uint32_t col = positionColumn(position)) {
        out += ':';
        appendNumber(out, col);
    }
    out += ')';
}

}  // namespace

void VM::appendStack(std::string& out, std::size_t limit, const JSFunction* skipTo) const
{
    const std::size_t shownMax = limit;
    std::size_t shown = 0;
    std::size_t top = frameCount();
    if (skipTo) {
        std::size_t at = top;
        while (at > 0 && frameBase[at - 1].fn != skipTo)
            --at;
        top = at ? at - 1 : 0;
    } else {
        // The constructors of the error classes being built are not where the error was made.
        while (top > 1 && (frameBase[top - 1].code->flags & CodeBlock::kClassConstructor))
            --top;
    }
    for (std::size_t i = top; i-- > 0 && shown < shownMax;) {
        const Frame& f = frameBase[i];
        const CodeBlock* c = f.code;
        std::uint32_t line = 0;
        if (f.pc && c->code.size()) {
            const std::size_t at = std::size_t(f.pc - c->code.data());
            const std::size_t idx = at ? at - 1 : 0;
            if (idx < c->lines.size())
                line = c->lines[idx];
            // Calls the function made of itself, run in place: the innermost's own line, then each call's. (Nested
            // a few deep at most: kept in place, the rest beyond.)
            const InlineSite* few[16];
            Vec<const InlineSite*> many;
            std::size_t n = 0;
            for (const InlineSite& s : c->inlineSites) {
                if (idx < s.start || idx >= s.end)
                    continue;
                if (n < 16) {
                    few[n++] = &s;
                } else {
                    if (many.empty())
                        many.assign(few, few + 16);
                    many.push_back(&s);
                    ++n;
                }
            }
            const InlineSite** in = n > 16 ? many.data() : few;
            std::sort(in, in + n, [](const InlineSite* x, const InlineSite* y) { return x->start > y->start; });
            for (std::size_t j = 0; j < n; ++j) {
                const InlineSite* s = in[j];
                if (shown + 1 >= shownMax)
                    break;
                // A function of another block run in place has its own name and file.
                const CodeBlock* owner = s->callee ? s->callee : c;
                // (A method of the engine written in JavaScript, `kBuiltin`, has no line here, as a native has none.)
                if (!(owner->flags & CodeBlock::kBuiltin)) {
                    appendFrame(out, owner, "<anonymous>", line);
                    ++shown;
                }
                line = s->site < c->lines.size() ? c->lines[s->site] : 0;
            }
        }
        if (c->flags & CodeBlock::kBuiltin)
            continue;
        appendFrame(out, c, (c->flags & CodeBlock::kProgram) ? "<program>" : "<anonymous>", line);
        ++shown;
    }
}

std::size_t sourceOffsetAt(const CodeBlock* code, std::size_t at)
{
    if (!code || !code->source || at >= code->lines.size())
        return std::string::npos;
    const std::uint32_t p = code->lines[at];
    const std::uint32_t line = positionLine(p), col = positionColumn(p);
    if (!line || !col)
        return std::string::npos;
    const std::string_view s = *code->source;
    std::size_t off = 0;
    for (std::uint32_t l = 1; l < line; ++l) {
        off = s.find('\n', off);
        if (off == std::string::npos)
            return std::string::npos;
        ++off;
    }
    off += col - 1;
    return off < s.size() ? off : std::string::npos;
}

JSValue VM::newSymbol(StringView description, bool hasDescription)
{
    auto* sym = ctx.newCell<ecmascript::SymbolCell>();
    sym->hasDescription = hasDescription;
    sym->description = String(description);
    return JSValue::cell(sym);
}

Key VM::lexicalKeyFor(Key name)
{
    if (Key have = lexicalKeyOf(name))
        return have;
    JSValue sym = newSymbol(static_cast<StringCell*>(name)->text(), true);
    static_cast<ecmascript::SymbolCell*>(sym.asCell())->isPrivate = true;
    detail::incRef(name);
    lexicalKeys.emplace(name, sym.asCell());
    return sym.asCell();
}

JSValue* VM::globalVar(Key name, std::uint8_t* attrs, Key* at)
{
    if (Key lex = lexicalKeyOf(name)) [[unlikely]] {
        if (JSValue* slot = global->findOwn(*this, lex, attrs)) {
            if (at)
                *at = lex;
            return slot;
        }
    }
    if (at)
        *at = name;
    return global->findOwn(*this, name, attrs);
}

JSValue* VM::globalVar(const CodeBlock& reader, Key name, std::uint8_t* attrs, Key* at)
{
    if (!(reader.flags & (CodeBlock::kHostScope | CodeBlock::kBuiltin)))
        return globalVar(name, attrs, at);
    if (at)
        *at = name;
    return global->findOwn(*this, name, attrs);
}

Key VM::internKey(StringView text)
{
    StringCell* s = ctx.intern(text);
    detail::incRef(s);
    return s;
}

Key VM::internKey(std::string_view text)
{
    // A short name, as hosts use: widened on the stack, no string made for it.
    if (text.size() <= 64) {
        Char wide[64];
        for (std::size_t i = 0; i < text.size(); ++i)
            wide[i] = Char(static_cast<unsigned char>(text[i]));
        return internKey(StringView(wide, text.size()));
    }
    return internKey(ascii(text));
}

void VM::setIntrinsic(JSObject** slot, JSObject* object) noexcept
{
    if (object)
        detail::incRef(reinterpret_cast<CellPtr>(object));
    if (*slot)
        detail::decRef(reinterpret_cast<CellPtr>(*slot));
    *slot = object;
}

void VM::clearException() noexcept
{
    release(exception);
    exception = JSValue::undefined();
    exceptionCode = ErrorCode::Ok;
}

#if defined(SCRIPT_JIT_ENV_OVERRIDE)

namespace {

std::uint64_t censusTable[std::size_t(Census::Count)] = {};

const char* const kCensusNames[] = {
    "SlowGetProp", "SlowPutProp", "SlowCall", "SlowElem", "IcMiss", "IcMonoToPoly", "IcToMega", "ChainInvalidated",
    "Tier1Compiled", "Tier2Compiled", "Tier2Exit", "Tier2Invalidated", "ThrowCount", "MergedSites", "ScriptCalls", "CycleMinor", "CycleOld",
    "CycleFull", "FreeDeferred", "CycleCells", "CycleGarbage", "Scans", "YoungCells", "YoungKept", "OldCells",
    "Tier1Nanos", "Tier2Nanos", "Tier1Bytes", "Tier2Bytes",
};
static_assert(sizeof(kCensusNames) / sizeof(kCensusNames[0]) == std::size_t(Census::Count), "a name per counter");

const bool censusEnabled = [] {
    if (!std::getenv("SCRIPT_CENSUS"))
        return false;
    std::atexit([] {
        for (std::size_t i = 0; i < std::size_t(Census::Count); ++i)
            if (censusTable[i])
                std::fprintf(stderr, "vmcensus %-24s %14llu\n", kCensusNames[i],
                             static_cast<unsigned long long>(censusTable[i]));
    });
    return true;
}();

}  // namespace

std::uint64_t* censusCounts() noexcept
{
    (void)censusEnabled;
    return censusTable;
}

const char* censusName(Census id) noexcept
{
    return kCensusNames[std::size_t(id)];
}

#endif

}  // namespace vm
}  // namespace internal
}  // namespace script

namespace script {
namespace internal {
namespace vm {

VM::MemoryFigures VM::memoryFigures() const noexcept
{
    MemoryFigures f{};
    f.shapesAlive = shapesAlive();
    f.shapeIdsUsed = shapeCount_ - 1;
    f.shapeIdsRetired = retiredShapes_;
    f.shapeIdsLimit = shapeRegionBytes_ / sizeof(Shape*) - 2;
    f.codeRetiredBytes = retiredCodeBytes();
    f.codeDroppedBytes = codeDropped_;
    f.valueStackBytes = std::uint64_t(std::max(stackInit, stackPeak_) - stackBase) * sizeof(JSValue);
    f.tableBytes = (std::size_t(zctCap_ - zctBase_) + zctOld_.capacity() + pending_.capacity() + deferredFree_.capacity() +
                    transient_.capacity()) * sizeof(CellPtr) +
                   shadowCap_ * sizeof(JSValue) + jobs.items.capacity() * sizeof(MicroJob) +
                   jobContexts.items.capacity() * sizeof(JSValue);
    return f;
}

}  // namespace vm
}  // namespace internal
}  // namespace script
