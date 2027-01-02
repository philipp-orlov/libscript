// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// What the optimizing compiler may take for certain at an instruction, from what the baseline code has met there: constants,
// the function that a call calls, what a read finds, what `new` makes. And some code that it shares with the templates.

#include "baseline_internal.hpp"

#if defined(SCRIPT_VM_BASELINE)

namespace script {
namespace internal {
namespace vm {

bool Baseline::ssaGlobalConst(std::uint32_t i, std::uint64_t* bits)
{
    if ((i < code_->prof.size() && (code_->prof[i] & opt::kProfFailed)))
        return false;
    std::uint8_t attrs = 0;
    const JSValue* slot = vm_.globalVar(*code_, code_->atoms[code_->code[i].b], &attrs);
    if (!slot || (attrs & attr::kAccessor) || slot->isUndefined() || slot->isHole() || slot->isUninit() ||
        !vm_.watchGlobal(vm_.globalSlotIndex(slot)))
        return false;
    if (slot->isCell())
        holdValue(*slot);
    *bits = slot->bits;
    return true;
}

bool Baseline::ssaMethodConst(std::uint32_t i, std::uint64_t* bits)
{
    const std::vector<ReadEntry> es = ssaReadEntries(i);
    JSValue f = JSValue::undefined();
    for (const ReadEntry& e : es) {
        const Shape* s = liveShape(e.shape);
        if (!e.holder || e.absent || !s || !s->proto)
            return false;
        const JSValue v = *e.holder->slotAt(e.index);
        if (!isFunction(v) || (!f.isUndefined() && v != f))
            return false;
        f = v;
    }
    if (f.isUndefined())
        return false;
    for (const ReadEntry& e : es)
        if (!vm_.watchMethod(liveShape(e.shape)->proto, e.holder))
            return false;
    // (Watching moves a holder to another shape, not a property of it to another slot.)
    holdValue(f);
    *bits = f.bits;
    return true;
}

bool Baseline::ssaUpvalConst(std::uint32_t i, std::uint64_t* bits)
{
    const Ins& in = code_->code[i];
    if ((i < code_->prof.size() && (code_->prof[i] & opt::kProfFailed)))
        return false;
    Box* box;
    CodeBlock* of = nullptr;
    if (in.opcode() == Op::GetBox) {
        box = namedBox(i);
        if (!box)
            return false;
    } else {
        CodeBlock* const body = code_->gen && code_->gen->of ? code_->gen->of : code_;  // (of a generator's step)
        JSFunction* f = body->only;
        if (!f && body->gen && body->gen->start)
            f = onlyFunctionOf(body->gen->start);  // (it runs what starts the generator)
        else if (f && f->code != body)
            f = nullptr;
        if (body->made == 1 && f && in.b < f->nUpvals()) {
            box = f->upvals()[in.b];
            of = body;
        } else if (!(box = vm_.sharedBox(body, in.b))) {
            return false;
        }
    }
    const JSValue v = box->value;
    if ((box->h.aux & Box::kNotConstant) || (box->h.aux & Box::kWrites) == Box::kWrites || v.isUndefined() || v.isHole() || v.isUninit())
        return false;
    vm_.watchBox(box);
    if (of) {
        of->singleAssumed = true;
        vm_.restOn(of);
    }
    if (v.isCell())
        holdValue(v);
    *bits = v.bits;
    return true;
}

/// A native getter the entry found on a prototype (watched then), which compiled code reads in place: what
/// `ReadEntry::view` says; 0 not one.
std::uint8_t Baseline::ssaViewGetter(const PolyEntry& pe) const
{
    const Shape* s = liveShape(pe.shape);
    if (!Asm::fpMath() || pe.kind != PolyEntry::ProtoAccessor || !s || !s->proto || !pe.holder || s->isDictionary())
        return 0;
    const JSValue pair = *pe.holder->slotAt(pe.index);
    if (!pair.isCell() || isObject(pair) || !isVmCell(pair.asCell()) || kindOf(pair.asCell()) != Kind::GetterSetter)
        return 0;
    const JSValue g = reinterpret_cast<const GetterSetter*>(pair.asCell())->getter;
    if (!isFunction(g))
        return 0;
    auto* f = static_cast<JSFunction*>(asObject(g));
    if (!(f->flags & JSFunction::kNative) || otherRealm(vm_, f) || !f->rare())
        return 0;
    const FastNative native = f->rare()->native;
    const auto which = reinterpret_cast<std::intptr_t>(f->rare()->nativeData);
    std::uint8_t view = 0;
    if (native == dataViewGetterNative()) {
        view = which == 1 || which == 2 ? std::uint8_t(which) : 0;
    } else if (native == typedGetterNative()) {
        view = which == 1 ? 3 : which == 2 ? 4 : which == 3 ? 8 : 0;
    } else if (native == arrayBufferGetterNative()) {
        view = which == 0 ? 7 : 0;
    } else if (native == tableSizeNative() && tableLayout().ok) {
        const ObjClass cls = tableSizeClass(f->rare()->nativeData);
        view = cls == ObjClass::Map ? 5 : cls == ObjClass::Set ? 6 : 0;
    }
    if (!view || !vm_.watchMethod(s->proto, pe.holder))
        return 0;
    return view;
}

/// Empty when the site has found nothing, something of another kind, or has made code leave.
bool Baseline::ssaGetterRead(const PolyEntry& pe, std::uint32_t* index) const
{
    const Shape* s = liveShape(pe.shape);
    if (pe.kind != PolyEntry::ProtoAccessor || !s || !s->proto || !pe.holder || s->isDictionary())
        return false;
    const JSValue pair = *pe.holder->slotAt(pe.index);
    if (!pair.isCell() || isObject(pair) || !isVmCell(pair.asCell()) || kindOf(pair.asCell()) != Kind::GetterSetter)
        return false;
    const JSValue g = reinterpret_cast<const GetterSetter*>(pair.asCell())->getter;
    if (!isFunction(g))
        return false;
    auto* f = static_cast<JSFunction*>(asObject(g));
    const CodeBlock* c = f->code;
    if ((f->flags & JSFunction::kNative) || otherRealm(vm_, f) || !c || (c->flags & (CodeBlock::kLazy | CodeBlock::kGenerator | CodeBlock::kAsync)) ||
        c->code.size() < 3)
        return false;
    Key key = nullptr;
    Box* box = nullptr;
    const Ins* in = c->code.data();
    if (in[0].opcode() == Op::GetProp && in[0].b == 0 && in[1].opcode() == Op::Cache && in[2].opcode() == Op::Ret && in[2].a == in[0].a) {
        key = c->atoms[in[0].c];
    } else if (in[0].opcode() == Op::GetUpval && in[0].a != 0 && in[1].opcode() == Op::GetElem && in[1].b == 0 && in[1].c == in[0].a &&
               in[2].opcode() == Op::Ret && in[2].a == in[1].a && (c->flags & CodeBlock::kPrivate) && in[0].b < f->nUpvals()) {
        box = f->upvals()[in[0].b];
        if (!isSymbol(box->value) || (box->h.aux & Box::kNotConstant) || (box->h.aux & Box::kWrites) == Box::kWrites)
            return false;
        key = static_cast<Key>(box->value.asCell());
    }
    if (!key)
        return false;
    std::uint8_t attrs = 0;
    const std::int32_t at = const_cast<Shape*>(s)->indexOf(key, &attrs);
    if (at < 0 || (attrs & attr::kAccessor) || !vm_.watchMethod(s->proto, pe.holder))
        return false;
    if (box)
        vm_.watchBox(box);
    *index = std::uint32_t(at);
    return true;
}

std::vector<Baseline::ReadEntry> Baseline::ssaReadEntries(std::uint32_t i, bool failedToo) const
{
    std::vector<ReadEntry> es;
    if (i + 1 >= n_ || code_->code[i + 1].opcode() != Op::Cache)
        return es;
    const std::uint16_t cacheId = code_->code[i + 1].a;
    if (cacheId == kNoCache || (!failedToo && i < code_->prof.size() && (code_->prof[i] & opt::kProfFailed)))
        return es;
    const InlineCache& ic = code_->caches[cacheId];
    if (ic.next != 0 || (ic.holder && !(ic.validity && ic.validity->valid)) ||
        (ic.shape == 0 && code_->atoms[code_->code[i].c] == vm_.atoms.length))
        return es;
    // A method read on a string caches what `String.prototype` itself has (`stringMethodRead`): that is
    // `ssaStringProtoRead`'s, not a read of an object of that shape.
    if (ic.shape != 0 && !ic.holder && !ic.pad &&
        ((vm_.protos.string && ic.shape == vm_.protos.string->h.shape) || (vm_.protos.number && ic.shape == vm_.protos.number->h.shape)))
        return es;
    if (ic.shape != 0)
        es.push_back({ic.shape, ic.index, ic.holder, ic.validity, false});
    if (ic.pad && ic.pad <= code_->poly.size())
        for (std::uint8_t k = 0; k < code_->poly[ic.pad - 1].n; ++k) {
            const PolyEntry& e = code_->poly[ic.pad - 1].e[k];
            if (e.kind == PolyEntry::OwnData) {
                es.push_back({e.shape, e.index, nullptr, nullptr, false});
            } else if (e.kind == PolyEntry::ProtoData && e.validity && e.validity->valid) {
                es.push_back({e.shape, e.index, e.holder, e.validity, false});
            } else if (e.kind == PolyEntry::Absent && (!e.validity || e.validity->valid)) {
                es.push_back({e.shape, 0, nullptr, e.validity, true});
            } else if (std::uint32_t index = 0; ssaGetterRead(e, &index)) {
                es.push_back({e.shape, index, nullptr, nullptr, false, true});
            } else if (const std::uint8_t view = ssaViewGetter(e)) {
                es.push_back({e.shape, 0, nullptr, nullptr, false, true, view});
            } else {
                es.clear();
                return es;
            }
        }
    return es;
}

/// Whether `new` instruction `i` can be made in place (`SsaNew`): its constructor, as the register's last global or upvalue
/// read found it, is a plain function whose body stores arguments or constants into new properties of `this` (each an
/// add its cache saw, into an inline slot) and returns undefined.
/// `of`: only the object `new` of that function makes, whose code then runs as it is.
bool Baseline::ssaNewPlan(std::uint32_t i, SsaNew* out, JSFunction* of)
{
    const Ins& in = code_->code[i];
    // `NewThis`: only the object (the constructor's body follows in the code).
    const bool thisOnly = of || in.opcode() == Op::NewThis;
    if ((in.opcode() != Op::New && !thisOnly) || (!of && i < code_->prof.size() && (code_->prof[i] & opt::kProfFailed)))
        return false;
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
    static const bool noNew = std::getenv("SSA_NONEW") != nullptr;
    if (noNew)
        return false;
#endif
    JSValue known = of ? toJSValue(of) : guessBefore(i, in.b);
    if (!isFunction(known) && thisOnly)
        known = checkedBefore(i, in.b);
    if (!isFunction(known))
        return false;
    auto* f = static_cast<JSFunction*>(asObject(known));
    if ((f->flags & JSFunction::kNative) || otherRealm(vm_, f) || !vm_.prototypeAt2(f))
        return false;
    CodeBlock* C = f->code;
    if (!C || !C->constructor ||
        (C->flags & (CodeBlock::kLazy | CodeBlock::kGenerator | CodeBlock::kAsync | CodeBlock::kAsyncGen |
                     (thisOnly || (C->flags & CodeBlock::kImplicit) ? 0 : CodeBlock::kNeedsArgs | CodeBlock::kArgCount | CodeBlock::kRestRegs))))
        return false;
    // A base class's constructor, or a derived one whose parent is such. A class's field initialiser is fixed when the class
    // is made: undefined (the call of it jumped over), or one that only defines fields as constants, which is taken in too.
    const JSValue pv = *f->slotAt(2);
    if (!isObject(pv))
        return false;
    vm_.settleSlots(f, vm_.rootShapeFor(asObject(pv), 3)->base);
    const Shape* root = vm_.rootShapeFor(asObject(pv), 3);
    SsaNew p;
    p.fn = known;
    p.proto = pv;
    p.fnShape = f->h.shape;
    p.aux = newSlotsOf(C, root);
    p.shape = vm_.rootShapeFor(asObject(pv), p.aux)->id;
    if (!canAllocObject(p.aux))
        return false;
    if (thisOnly) {
        if (out)
            *out = std::move(p);
        return true;
    }
    // What a register of a body walked holds, as far as the plan follows it.
    struct RV
    {
        enum Kind : std::uint8_t { None, Const, Arg, Own, This, Self, Key, Super, Field } k = None;
        JSValue c = JSValue::undefined();  ///< Const
        int arg = -1;                      ///< Arg: the argument of `new` (0-based)
        JSValue* own = nullptr;            ///< Own: a data property of the constructor itself
        const void* key = nullptr;         ///< Key: a private name
        JSFunction* fn = nullptr;          ///< Super: the parent constructor
    };
    auto constOf = [](const CodeBlock* B, const Ins& x) {
        return x.opcode() == Op::LoadK     ? B->consts[x.kIndex()]
             : x.opcode() == Op::LoadUndef ? JSValue::undefined() : x.opcode() == Op::LoadNull ? JSValue::null()
             : x.opcode() == Op::LoadInt   ? JSValue::int32(x.imm()) : JSValue::boolean(x.opcode() == Op::LoadTrue);
    };
    // `this.#x = v` (`define`: the initialiser's `#x = v`) at the index the site found, the shape as it was.
    auto privateStore = [&](const CodeBlock* B, std::uint32_t j, const void* key, bool define, const SsaNew::Store& st) {
        const PrivateCache* const found = B->privCacheAt(j);
        if (!key || !found)
            return false;
        const PrivateCache& pc = *found;
        if (pc.key != key || pc.shape != p.shape || pc.index >= p.aux || (define ? pc.next == 0 : pc.next != 0))
            return false;
        SsaNew::Store s = st;
        s.index = pc.index;
        p.stores.push_back(s);
        if (define)
            p.shape = pc.next;
        return true;
    };
    // What a store site of `B` has learned for objects of the shape the plan has reached: an add (`next` the shape after)
    // or a write over a property the object has (`next` 0). Its inline cache, or (a site that has seen objects of other
    // classes too, a parent's constructor run for them) an entry of its PolyCache.
    struct StoreAt
    {
        std::uint32_t index = 0, next = 0;
        ValidityCell* validity = nullptr;
    };
    auto storeAt = [&](const CodeBlock* B, std::uint32_t j, StoreAt* at) {
        if (j + 1 >= B->code.size() || B->code[j + 1].opcode() != Op::Cache)
            return false;
        const std::uint16_t cacheId = B->code[j + 1].a;
        if (cacheId == kNoCache || cacheId >= B->caches.size())
            return false;
        const InlineCache& ic = B->caches[cacheId];
        if (ic.shape == p.shape && !ic.holder) {
            *at = StoreAt{ic.index, ic.next, ic.validity};
        } else {
            if (!ic.pad || ic.pad > B->poly.size())
                return false;
            const PolyCache& pc = B->poly[ic.pad - 1];
            const PolyEntry* found = nullptr;
            for (std::uint8_t k = 0; k < pc.n && !found; ++k)
                if (pc.e[k].shape == p.shape && !pc.e[k].holder &&
                    (pc.e[k].kind == PolyEntry::Add || pc.e[k].kind == PolyEntry::Write))
                    found = &pc.e[k];
            if (!found)
                return false;
            *at = StoreAt{found->index, found->kind == PolyEntry::Add ? found->next : 0u, found->validity};
        }
        if (at->index >= p.aux)
            return false;
        if (at->validity) {
            if (!at->validity->valid)
                return false;
            p.cells.push_back(at->validity);
        }
        return true;
    };
    // An upvalue of `g` that holds `g` itself: checked to hold it when the code runs. Only the constructor of `new` has its
    // shape checked, so only its own properties are read through it (`top`).
    auto selfBox = [&](const Box* box, JSFunction* g, bool top) {
        if (top)
            p.selfBoxes.push_back(box);
        else
            p.keyBoxes.emplace_back(box, toJSValue(g).bits);
    };
    // The field initialiser `fieldFn` of class `g`, run on the object being made: private names read from its upvalues,
    // constants defined as fields of `this`, then `return undefined`.
    auto takeFields = [&](JSFunction* fieldFn, JSFunction* g, bool top) {
        const CodeBlock* F = fieldFn->code;
        std::vector<RV> fr(F->nregs);
        for (std::uint32_t j = 0; j < F->code.size(); j = opt::nextOf(*F, j)) {
            const Ins& fi = F->code[j];
            switch (fi.opcode()) {
            case Op::Nop:
                break;
            case Op::GetUpval: {
                if (fi.a == 0 || fi.a >= F->nregs || fi.b >= fieldFn->nUpvals())
                    return false;
                const Box* box = reinterpret_cast<Box*>(fieldFn->upvals()[fi.b]);
                if (!box->value.isCell())
                    return false;
                fr[fi.a] = RV{};
                if (box->value.bits == toJSValue(g).bits) {
                    // The class itself (`color = Light.defaultColor`): the box checked to hold it.
                    selfBox(box, g, top);
                    fr[fi.a].k = RV::Self;
                    break;
                }
                fr[fi.a].k = RV::Key;
                fr[fi.a].key = box->value.asCell();
                p.keyBoxes.emplace_back(box, box->value.bits);
                break;
            }
            case Op::GetProp: case Op::GetElem: {
                // A static field of the class (`Light.defaultColor`, `Light.#defaultColor`): its slot in the class, read
                // when stored (the class's shape is checked).
                const bool priv = fi.opcode() == Op::GetElem;
                if (!top || fi.a == 0 || fi.a >= F->nregs || fi.b >= F->nregs || fr[fi.b].k != RV::Self ||
                    (priv && (fi.c >= F->nregs || fr[fi.c].k != RV::Key)))
                    return false;
                std::uint8_t attrs = 0;
                JSValue* slot = priv ? g->findOwn(vm_, reinterpret_cast<CellPtr>(const_cast<void*>(fr[fi.c].key)), &attrs)
                                     : g->findOwn(vm_, F->atoms[fi.c], &attrs);
                if (!slot || (attrs & attr::kAccessor))
                    return false;
                fr[fi.a] = RV{};
                fr[fi.a].k = RV::Own;
                fr[fi.a].own = slot;
                break;
            }
            case Op::LoadK: case Op::LoadUndef: case Op::LoadNull: case Op::LoadTrue: case Op::LoadFalse: case Op::LoadInt:
                if (fi.a == 0 || fi.a >= F->nregs)
                    return false;
                fr[fi.a] = RV{};
                fr[fi.a].k = RV::Const;
                fr[fi.a].c = constOf(F, fi);
                break;
            case Op::DefPrivate: case Op::DefPrivMethod: {
                // A constant, or (a private method) the function an upvalue holds, checked to hold it when the code runs.
                if (fi.a != 0 || fi.b >= F->nregs || fi.c >= F->nregs || fr[fi.b].k != RV::Key)
                    return false;
                JSValue v;
                if (fr[fi.c].k == RV::Const)
                    v = fr[fi.c].c;
                else if (fi.opcode() == Op::DefPrivMethod && fr[fi.c].k == RV::Key &&
                         isFunction(JSValue::cell(reinterpret_cast<CellPtr>(const_cast<void*>(fr[fi.c].key)))))
                    v = JSValue::cell(reinterpret_cast<CellPtr>(const_cast<void*>(fr[fi.c].key)));
                else
                    return false;
                if (!privateStore(F, j, fr[fi.b].key, true, SsaNew::Store{0, -1, v}))
                    return false;
                break;
            }
            case Op::InitProp: {
                // A public field: added as the site found it.
                StoreAt at;
                if (fi.a != 0 || fi.c >= F->nregs || (fr[fi.c].k != RV::Const && fr[fi.c].k != RV::Own) ||
                    !storeAt(F, j, &at) || at.next == 0)
                    return false;
                if (fr[fi.c].k == RV::Own)
                    p.stores.push_back(SsaNew::Store{at.index, -2, JSValue::undefined(), fr[fi.c].own});
                else
                    p.stores.push_back(SsaNew::Store{at.index, -1, fr[fi.c].c});
                p.shape = at.next;
                break;
            }
            case Op::Ret:
                return fi.a < F->nregs && fr[fi.a].k == RV::Const && fr[fi.a].c.isUndefined();
            default:
                return false;
            }
        }
        return false;
    };
    // The value a register holds at a store: a constant, an argument of `new`, or a static field.
    auto valueOf = [](const RV& v, SsaNew::Store* st) {
        if (v.k == RV::Own)
            *st = SsaNew::Store{0, -2, JSValue::undefined(), v.own};
        else if (v.k == RV::Const)
            *st = SsaNew::Store{0, -1, v.c};
        else if (v.k == RV::Arg)
            *st = SsaNew::Store{0, v.arg, JSValue::undefined()};
        else
            return false;
        return true;
    };
    // The body of constructor `g` run on the object being made, its parameters `args` (undefined past them). A derived
    // class's (only the constructor of `new` itself, whose shape, and so whose parent, is checked) calls `super(...)`:
    // the parent's body is walked in turn, that of a base class.
    auto walk = [&](auto& self, JSFunction* g, const RV* args, unsigned nargs, bool top) -> bool {
        CodeBlock* B = g->code;
        const bool derived = (B->flags & CodeBlock::kDerived) != 0;
        JSFunction* fieldFn = nullptr;
        if ((B->flags & CodeBlock::kClassConstructor) && g->rare() && isFunction(g->rare()->fieldInit)) {
            fieldFn = static_cast<JSFunction*>(asObject(g->rare()->fieldInit));
            if ((fieldFn->flags & JSFunction::kNative) || otherRealm(vm_, fieldFn) || !fieldFn->code || (fieldFn->code->flags & CodeBlock::kLazy))
                return false;
        }
        std::vector<RV> r(B->nregs);
        if (B->nregs == 0)
            return false;
        r[0].k = RV::This;
        for (unsigned k = 1; k <= B->nparams && k < B->nregs; ++k) {
            if (k - 1 < nargs) {
                r[k] = args[k - 1];
            } else {
                r[k].k = RV::Const;
                r[k].c = JSValue::undefined();
            }
        }
        bool fieldsTaken = false;
        auto reg = [&](unsigned x) { return x < B->nregs; };
        std::int64_t jumpTo = -1;
        for (std::uint32_t j = 0; j < B->code.size();
             j = jumpTo >= 0 ? std::uint32_t(std::exchange(jumpTo, -1)) : opt::nextOf(*B, j)) {
            const Ins& ci = B->code[j];
            switch (ci.opcode()) {
            case Op::Nop:
                break;
            case Op::FieldInit:  // the field initialiser, or undefined
                if (!(B->flags & CodeBlock::kClassConstructor) || ci.a == 0 || !reg(ci.a))
                    return false;
                r[ci.a] = RV{};
                if (fieldFn) {
                    r[ci.a].k = RV::Field;
                    break;
                }
                r[ci.a].k = RV::Const;
                break;
            case Op::JUndefined: {
                if (!reg(ci.a))
                    return false;
                if (r[ci.a].k == RV::Field)
                    break;  // a function: on to its call
                const std::int64_t t = opt::jumpTarget(*B, j);
                if (r[ci.a].k != RV::Const || !r[ci.a].c.isUndefined() || t <= std::int64_t(j))
                    return false;
                jumpTo = t;
                break;
            }
            case Op::Mov:
                // A copy: of `this` (into a call's window, or back into `this` after `super()`), an argument, a constant.
                if (!reg(ci.a) || !reg(ci.b) || r[ci.b].k == RV::None || (ci.a == 0 && r[ci.b].k != RV::This))
                    return false;
                r[ci.a] = r[ci.b];
                break;
            case Op::Call:
                if (!fieldFn || fieldsTaken || ci.a == 0 || !reg(ci.a) || !reg(ci.b + 1u) || r[ci.b].k != RV::Field ||
                    ci.c != 0 || r[ci.b + 1].k != RV::This || !takeFields(fieldFn, g, top))
                    return false;
                fieldsTaken = true;
                r[ci.a] = RV{};
                r[ci.a].k = RV::Const;  // its result: undefined
                break;
            case Op::PutElem: {
                // `this.#x = v` over a field the initialiser defined.
                if (!reg(ci.a) || !reg(ci.b) || !reg(ci.c) || r[ci.a].k != RV::This || r[ci.b].k != RV::Key)
                    return false;
                SsaNew::Store st{};
                if (!valueOf(r[ci.c], &st) || !privateStore(B, j, r[ci.b].key, false, st))
                    return false;
                break;
            }
            case Op::GetUpval: {
                // The class itself (its own name in its methods), or a private name: the box checked to hold it.
                if (ci.a == 0 || !reg(ci.a) || ci.b >= g->nUpvals())
                    return false;
                const Box* box = reinterpret_cast<Box*>(g->upvals()[ci.b]);
                r[ci.a] = RV{};
                if (box->value.bits != toJSValue(g).bits) {
                    if (!(B->flags & CodeBlock::kPrivate) || !box->value.isCell())
                        return false;
                    r[ci.a].k = RV::Key;
                    r[ci.a].key = box->value.asCell();
                    p.keyBoxes.emplace_back(box, box->value.bits);
                    break;
                }
                r[ci.a].k = RV::Self;
                selfBox(box, g, top);
                break;
            }
            case Op::GetProp: {
                // A data property of the constructor itself, read when it is stored (its shape is checked).
                if (!top || ci.a == 0 || !reg(ci.a) || !reg(ci.b) || r[ci.b].k != RV::Self)
                    return false;
                std::uint8_t attrs = 0;
                JSValue* slot = g->findOwn(vm_, B->atoms[ci.c], &attrs);
                if (!slot || (attrs & attr::kAccessor))
                    return false;
                r[ci.a] = RV{};
                r[ci.a].k = RV::Own;
                r[ci.a].own = slot;
                break;
            }
            case Op::LoadK: case Op::LoadUndef: case Op::LoadNull: case Op::LoadTrue: case Op::LoadFalse: case Op::LoadInt:
                if (ci.a == 0 || !reg(ci.a))
                    return false;
                r[ci.a] = RV{};
                r[ci.a].k = RV::Const;
                r[ci.a].c = constOf(B, ci);
                break;
            case Op::PutProp: {
                // An add, or (after a field initialiser) a store over a field the object has.
                StoreAt at;
                SsaNew::Store st{};
                if (!reg(ci.a) || r[ci.a].k != RV::This || !reg(ci.c) || !valueOf(r[ci.c], &st) || !storeAt(B, j, &at) ||
                    (at.next == 0 && !fieldsTaken))
                    return false;
                st.index = at.index;
                p.stores.push_back(st);
                if (at.next)
                    p.shape = at.next;
                break;
            }
            case Op::GetSuperCtor: {
                // The parent: fixed by the shape of the constructor, which is checked. A base class's constructor of
                // script, written out (an implicit one runs another).
                if (!top || !derived || ci.a == 0 || !reg(ci.a))
                    return false;
                JSObject* sp = g->proto(vm_);
                if (!sp || sp->cls() != ObjClass::Function)
                    return false;
                auto* sf = static_cast<JSFunction*>(sp);
                const CodeBlock* SC = sf->code;
                if ((sf->flags & JSFunction::kNative) || otherRealm(vm_, sf) || !SC || !SC->constructor ||
                    (SC->flags & (CodeBlock::kLazy | CodeBlock::kGenerator | CodeBlock::kAsync | CodeBlock::kAsyncGen |
                                  CodeBlock::kDerived | CodeBlock::kImplicit | CodeBlock::kNeedsArgs | CodeBlock::kArgCount | CodeBlock::kRestRegs)))
                    return false;
                r[ci.a] = RV{};
                r[ci.a].k = RV::Super;
                r[ci.a].fn = sf;
                break;
            }
            case Op::FreshThisIfBound:  // `super()` not yet called: nothing
                if (!reg(ci.b) || r[ci.b].k != RV::Const || r[ci.b].c == JSValue::boolean(true))
                    return false;
                break;
            case Op::CheckUnbound:
                if (!reg(ci.a) || r[ci.a].k != RV::Const || r[ci.a].c == JSValue::boolean(true))
                    return false;
                break;
            case Op::CheckBound:
                if (!reg(ci.a) || r[ci.a].k != RV::Const || r[ci.a].c != JSValue::boolean(true))
                    return false;
                break;
            case Op::SuperCall: {
                // `super(...)`: the parent's body on the same object, with the arguments of the window.
                if (!derived || ci.a == 0 || !reg(ci.a) || !reg(ci.b + 1u + ci.c) || r[ci.b].k != RV::Super ||
                    r[ci.b + 1].k != RV::This)
                    return false;
                for (unsigned k = 0; k < ci.c; ++k)
                    if (r[ci.b + 2 + k].k != RV::Const && r[ci.b + 2 + k].k != RV::Arg && r[ci.b + 2 + k].k != RV::Own)
                        return false;
                if (!self(self, r[ci.b].fn, &r[ci.b + 2], ci.c, false))
                    return false;
                r[ci.a] = RV{};
                r[ci.a].k = RV::This;
                break;
            }
            case Op::CheckDerivedRet:
                // `this`, or undefined once `super()` was called.
                if (!reg(ci.a) || !reg(ci.b) ||
                    (r[ci.a].k != RV::This && !(r[ci.a].k == RV::Const && r[ci.a].c.isUndefined() &&
                                                r[ci.b].k == RV::Const && r[ci.b].c == JSValue::boolean(true))))
                    return false;
                break;
            case Op::Ret:
                // Undefined (a derived class's tested above), or `this`.
                if (!reg(ci.a) || (r[ci.a].k != RV::This && (r[ci.a].k != RV::Const || !r[ci.a].c.isUndefined())))
                    return false;
                if (derived && (j == 0 || B->code[j - 1].opcode() != Op::CheckDerivedRet || B->code[j - 1].a != ci.a))
                    return false;
                return true;
            default:
                return false;
            }
        }
        return false;
    };
    std::vector<RV> argv(in.c);
    for (unsigned k = 0; k < in.c; ++k) {
        argv[k].k = RV::Arg;
        argv[k].arg = int(k);
    }
    JSFunction* body = f;
    if (C->flags & CodeBlock::kImplicit) {
        // A class without a constructor of its own (`class I extends B {}`) and without fields: `new` runs the parent's
        // (`constructorToRun`), fixed by the class's shape, on the object made for the class. A parent written out.
        if (f->rare() && isFunction(f->rare()->fieldInit))
            return false;
        JSObject* up = f->proto(vm_);
        if (!up || up->cls() != ObjClass::Function)
            return false;
        body = static_cast<JSFunction*>(up);
        const CodeBlock* U = body->code;
        if ((body->flags & JSFunction::kNative) || otherRealm(vm_, body) || !U || !U->constructor ||
            (U->flags & (CodeBlock::kLazy | CodeBlock::kGenerator | CodeBlock::kAsync | CodeBlock::kAsyncGen |
                         CodeBlock::kImplicit | CodeBlock::kNeedsArgs | CodeBlock::kArgCount | CodeBlock::kRestRegs)))
            return false;
    }
    if (!walk(walk, body, argv.data(), in.c, body == f))
        return false;
    if (out)
        *out = std::move(p);
    return true;
}

/// `new Array()` or `new Array(n)` of the language's own `Array`, or `new Map()` (or `Set`, `WeakMap`, `WeakSet`) with no
/// argument, `new Date()` or `new Date(v)`, or `new Uint8Array(n)` and the other kinds: the constructor it was.
JSValue Baseline::ssaNewArrayPlan(std::uint32_t i)
{
    const Ins& in = code_->code[i];
    if (in.opcode() != Op::New || in.c > 1 || (i < code_->prof.size() && (code_->prof[i] & opt::kProfFailed)))
        return JSValue::undefined();
    const JSValue f = guessBefore(i, in.b);
    if (f.bits == vm_.arrayConstructor.bits)
        return f;
    if (!isFunction(f))
        return JSValue::undefined();
    auto* const fn = static_cast<JSFunction*>(asObject(f));
    if (!(fn->flags & JSFunction::kNative) || otherRealm(vm_, fn) || !fn->rare()->boundTarget.isUndefined())
        return JSValue::undefined();
    if ((in.c == 0 && fn->rare()->native == tableCtorNative() && vm_.prototypeAt2(fn)) || fn->rare()->native == dateCtorNative() ||
        (in.c == 1 && (fn->flags & JSFunction::kTypedCtor)))
        return f;
    return JSValue::undefined();
}

/// The strings the VM keeps for each character below 256, all made now (by the compiler, which may make cells), so that
/// compiled code that hands them out never makes one.
void Baseline::ssaSmallStrings()
{
    for (unsigned c = 0; c < 256; ++c)
        if (vm_.smallStrings[c].isUndefined()) {
            const char16_t unit = char16_t(c);
            vm::release(makeString(vm_, StringView(&unit, 1)));  // (the cache keeps its own count)
        }
}

bool Baseline::ssaAddFast(std::uint32_t i) const
{
    const Op op = code_->code[i].opcode();
    if ((op != Op::PutProp && op != Op::InitProp) || i + 1 >= n_ || code_->code[i + 1].opcode() != Op::Cache)
        return false;
    const std::uint16_t cacheId = code_->code[i + 1].a;
    if (cacheId == kNoCache || (i < code_->prof.size() && (code_->prof[i] & opt::kProfFailed)))
        return false;
    const InlineCache& ic = code_->caches[cacheId];
    return ic.shape != 0 && ic.next != 0 && !ic.holder && !ic.pad && ic.index < 200 &&
           (op == Op::InitProp || !ic.validity || ic.validity->valid);
}

JSFunction* Baseline::ssaMathCallee(std::uint32_t i)
{
    const Ins& in = code_->code[i];
    if (in.opcode() != Op::Call || in.c < 1 || in.c > kMostMinMax ||
        (i < code_->prof.size() && (code_->prof[i] & opt::kProfFailed)))
        return nullptr;
    auto take = [&](JSValue v) -> JSFunction* {
        if (!isFunction(v))
            return nullptr;
        auto* f = static_cast<JSFunction*>(asObject(v));
        if (!(f->flags & JSFunction::kNative) || otherRealm(vm_, f) || !f->rare())
            return nullptr;
        const MathOp m = mathOp(f->rare()->native, f->rare()->nativeData);
        // One argument, two for Math.imul, two and more for Math.min and Math.max (each one more is one more step).
        const bool minMax = m == MathOp::Min || m == MathOp::Max;
        if (m == MathOp::None || (minMax ? in.c < 2u : in.c != (m == MathOp::Imul ? 2u : 1u)) ||
            (m >= MathOp::Min && !(Asm::fpMath() && (Asm::hasToInt32() || Asm::kShortInt32))))
            return nullptr;
        return f;
    };
    if (i == toldAt_)
        return take(guessBefore(i, in.b));
    // The instruction that wrote the callee's register last: a read of a property of a global object, through copies (a
    // guess: the call compares the callee).
    std::uint16_t reg = in.b;
    int copies = 0;
    for (std::uint32_t j = i; (j = writerBefore(j, reg)) != ~0u;) {
        const Ins& r = code_->code[j];
        if (r.opcode() == Op::Mov && r.a == reg && r.b != reg && ++copies <= 4) {
            reg = r.b;
            continue;
        }
        if (r.opcode() != Op::GetProp || r.a != reg)
            return nullptr;
        const JSValue base = guessBefore(j, r.b);
        if (!isObject(base))
            return nullptr;
        std::uint8_t attrs = 0;
        JSValue* slot = asObject(base)->findOwn(vm_, code_->atoms[r.c], &attrs);
        return slot && !(attrs & attr::kAccessor) ? take(*slot) : nullptr;
    }
    return nullptr;
}

/// A leaf native (`JSFunction::kLeaf`) the callee of call `i` is: a constant, a data property of the object a global
/// names (`Number.isInteger`), or a method a read found on a prototype (`o.hasOwnProperty`).
JSFunction* Baseline::ssaLeafCallee(std::uint32_t i)
{
    const Ins& in = code_->code[i];
#if defined(_WIN32)
    return nullptr;  // (the call below passes its arguments in the System V registers)
#endif
    if (in.opcode() != Op::Call || in.c > Context::NumberEntry::kMost || (i < code_->prof.size() && (code_->prof[i] & opt::kProfFailed)))
        return nullptr;
    auto take = [&](JSValue v) -> JSFunction* {
        if (!isFunction(v))
            return nullptr;
        auto* f = static_cast<JSFunction*>(asObject(v));
        if (const Context::NumberEntry* entry = host::numberEntry(f))
            return entry->count == in.c && !otherRealm(vm_, f) ? f : nullptr;
        if (in.c > kMostLeafArgs)
            return nullptr;
        return (f->flags & JSFunction::kNative) && f->rare() && f->rare()->boundTarget.isUndefined() &&
                       ((f->flags & JSFunction::kLeaf) || (in.c && f->rare()->native == arrayIsArrayNative()) ||
                        (in.c == 2 && (f->rare()->native == mathPowNative() || f->rare()->native == mathAtan2Native() ||
                                       f->rare()->native == mathHypotNative())) ||
                        (in.c == 1 && f->rare()->native == stringFromCharCodeNative()) ||
                        ((in.c == 1 || in.c == 2) && f->rare()->native == parseIntNative()) ||
                        ((in.c == 2 || in.c == 3) && f->rare()->native == reflectOpNative() && !f->rare()->nativeData) ||
                        (in.c == 2 && f->rare()->native == reflectOpNative() && f->rare()->nativeData == reinterpret_cast<void*>(2)) ||
                        (in.c == 1 && f->rare()->native == reflectProtoNative() && !f->rare()->nativeData) ||
                        (in.c == 1 && f->rare()->native == regexpTestNative()) ||
                        (in.c == 1 && f->rare()->native == stringCharNative() && !f->rare()->nativeData) ||
                        (in.c == 0 && (f->rare()->native == dateGetTimeNative() || f->rare()->native == dateGetterNative())) ||
                        ((in.c == 1 || in.c == 2) &&
                         (f->rare()->native == stringIndexOfNative() ||
                          (f->rare()->native == arrayIndexOfNative() && f->rare()->nativeData != reinterpret_cast<void*>(2)))))
                   ? f
                   : nullptr;
    };
    if (i == toldAt_)
        return take(guessBefore(i, in.b));
    // (Through copies: a guess, the call compares the callee.)
    std::uint16_t reg = in.b;
    int copies = 0;
    for (std::uint32_t j = i; (j = writerBefore(j, reg)) != ~0u;) {
        const Ins& r = code_->code[j];
        if (r.opcode() == Op::Mov && r.a == reg && r.b != reg && ++copies <= 4) {
            reg = r.b;
            continue;
        }
        if (r.opcode() != Op::GetProp && r.a == reg)
            if (JSFunction* f = take(guessBefore(i, reg)))  // (a variable that holds the function)
                return f;
        if (r.opcode() != Op::GetProp || r.a != reg)
            return nullptr;
        // A method its cache found on a prototype, the same under each shape; else (an own property, `Number.isInteger`)
        // the base's own data property.
        JSValue fv = JSValue::undefined();
        for (const ReadEntry& re : ssaReadEntries(j)) {
            if (re.absent)
                return nullptr;
            const JSValue v = re.holder ? *re.holder->slotAt(re.index) : JSValue::undefined();
            if (v.isUndefined() || (!fv.isUndefined() && v != fv)) {
                fv = JSValue::undefined();
                break;
            }
            fv = v;
        }
        if (fv.isUndefined()) {
            if (const std::int32_t index = ssaStringProtoIndex(j); index >= 0)
                return take(*ssaPrimitiveProto(j)->slotAt(std::uint32_t(index)));  // (a method of a string)
            const JSValue base = guessBefore(j, r.b);
            if (!isObject(base))
                return nullptr;
            std::uint8_t attrs = 0;
            JSValue* slot = asObject(base)->findOwn(vm_, code_->atoms[r.c], &attrs);
            if (!slot || (attrs & attr::kAccessor))
                return nullptr;
            fv = *slot;
        }
        return take(fv);
    }
    return nullptr;  // (a parameter)
}

JSFunction* Baseline::ssaViewCallee(std::uint32_t i)
{
    const Ins& in = code_->code[i];
    if (in.opcode() != Op::Call || in.c < 1 || in.c > 3 || !Asm::fpMath() ||
        (i < code_->prof.size() && (code_->prof[i] & opt::kProfFailed)))
        return nullptr;
    const bool told = i == toldAt_;
    for (std::uint32_t j = i; told || (j = writerBefore(j, in.b)) != ~0u;) {
        const Ins& r = code_->code[j];
        if (!told && (r.opcode() != Op::GetProp || r.a != in.b))
            return nullptr;
        // The method the read found on a prototype (its cache), or on the prototype of a DataView it ran on.
        JSValue fv = told ? guessBefore(i, in.b) : JSValue::undefined();
        bool own = false;  // read from the object itself (`Object.hasOwn`): the value is guessed below, the call checks it
        for (const ReadEntry& re : told ? decltype(ssaReadEntries(j)){} : ssaReadEntries(j)) {
            if (re.absent || re.watched || re.view)
                return nullptr;
            if (!re.holder) {
                own = true;
                continue;
            }
            const JSValue v = *re.holder->slotAt(re.index);
            if (!fv.isUndefined() && v != fv)
                return nullptr;
            fv = v;
        }
        if (own) {
            const JSValue base = guessBefore(j, r.b);
            if (!fv.isUndefined() || !isFunction(base))
                return nullptr;
            std::uint8_t attrs = 0;
            JSValue* slot = asObject(base)->findOwn(vm_, code_->atoms[r.c], &attrs);
            if (!slot || (attrs & attr::kAccessor))
                return nullptr;
            fv = *slot;
        }
        if (fv.isUndefined()) {
            const JSValue base = guessBefore(j, r.b);
            if (!isObject(base) || (asObject(base)->cls() != ObjClass::DataView && asObject(base)->cls() != ObjClass::Map &&
                                    asObject(base)->cls() != ObjClass::Set && asObject(base)->cls() != ObjClass::WeakMap &&
                                    asObject(base)->cls() != ObjClass::WeakSet))
                return nullptr;
            JSObject* p = asObject(base)->proto(vm_);
            std::uint8_t attrs = 0;
            JSValue* slot = p ? p->findOwn(vm_, code_->atoms[r.c], &attrs) : nullptr;
            if (!slot || (attrs & attr::kAccessor))
                return nullptr;
            fv = *slot;
        }
        if (!isFunction(fv))
            return nullptr;
        auto* f = static_cast<JSFunction*>(asObject(fv));
        if (!(f->flags & JSFunction::kNative) || otherRealm(vm_, f) || !f->rare())
            return nullptr;
        if (f->rare()->native == promiseResolveNative())
            return in.c == 1 ? f : nullptr;  // `Promise.resolve(v)`: `ssaPromiseCall`
        if (own)  // only `ssaHasOwnCall` checks the callee it is given against the one read
            return f->rare()->native == objectHasOwnNative() && in.c == 2 ? f : nullptr;
        if (f->rare()->native == promiseThenNative() || f->rare()->native == promiseCatchNative())
            return in.c <= (f->rare()->native == promiseThenNative() ? 2 : 1) ? f : nullptr;
        if (f->rare()->native == typedArraySetNative())
            return in.c <= 2 ? f : nullptr;  // `to.set(from)`, `to.set(from, at)`: `ssaTypedSetCall`
        if (f->rare()->native == tableGetNative() || f->rare()->native == tableHasNative()) {
            // `map.get(k)`, `map.has(k)`, `set.has(k)`, and the same of the weak ones: `ssaTableCall`.
            return in.c == 1 ? f : nullptr;
        }
        if (f->rare()->native == tableSetNative() || f->rare()->native == tableDeleteNative()) {
            // `map.set(k, v)`, `set.add(k)`, `map.delete(k)`: `ssaTablePutCall`.
            const ObjClass cls = tableClassOf(f->rare()->nativeData);
            const bool pair = f->rare()->native == tableSetNative() && (cls == ObjClass::Map || cls == ObjClass::WeakMap);
            return in.c == (pair ? 2u : 1u) ? f : nullptr;
        }
        if (f->rare()->native == hasOwnPropertyNative())
            return in.c == 1 ? f : nullptr;  // `o.hasOwnProperty(k)`: `ssaHasOwnCall`
        if (f->rare()->native == objectHasOwnNative())
            return in.c == 2 ? f : nullptr;  // `Object.hasOwn(o, k)`: `ssaHasOwnCall`
        if (f->rare()->native != dataViewAccessNative())
            return nullptr;
        const auto bits = reinterpret_cast<std::intptr_t>(f->rare()->nativeData);
        const ElemKind k = ElemKind(bits & 255);
        const bool set = (bits & 256) != 0;
        if (k == ElemKind::BigInt64 || k == ElemKind::BigUint64 || k == ElemKind::Float16 || in.c < (set ? 2u : 1u))
            return nullptr;
        return f;
    }
    return nullptr;
}

extern "C" SCRIPT_JIT_ABI void scriptVmSsaMoveBytes(std::uint8_t* to, const std::uint8_t* from, std::size_t count)
{
    std::memmove(to, from, count);
}

/// `a.push(v)` (one argument) or `a.pop()` where the method read is the built-in one on a prototype (its cache).
JSFunction* Baseline::ssaArrayCallee(std::uint32_t i)
{
    const Ins& in = code_->code[i];
    if (in.opcode() != Op::Call || in.c > 1 || (i < code_->prof.size() && (code_->prof[i] & opt::kProfFailed)))
        return nullptr;
    if (i == toldAt_) {
        auto* const f = static_cast<JSFunction*>(asObject(guessBefore(i, in.b)));
        return f->rare() && f->rare()->native == (in.c == 1 ? arrayPushNative() : arrayPopNative()) ? f : nullptr;
    }
    for (std::uint32_t j = i; (j = writerBefore(j, in.b)) != ~0u;) {
        const Ins& r = code_->code[j];
        if (r.opcode() != Op::GetProp || r.a != in.b)
            return nullptr;
        JSValue fv = JSValue::undefined();
        for (const ReadEntry& re : ssaReadEntries(j)) {
            if (!re.holder || re.absent)
                return nullptr;
            const JSValue v = *re.holder->slotAt(re.index);
            if (!fv.isUndefined() && v != fv)
                return nullptr;
            fv = v;
        }
        if (!isFunction(fv))
            return nullptr;
        auto* f = static_cast<JSFunction*>(asObject(fv));
        if (!(f->flags & JSFunction::kNative) || otherRealm(vm_, f) || !f->rare())
            return nullptr;
        return f->rare()->native == (in.c == 1 ? arrayPushNative() : arrayPopNative()) ? f : nullptr;
    }
    return nullptr;
}

/// A push of the value in rdi onto the array in rsi (known to be an object), or a pop from it: the answer in rax. What it does not do goes
/// to `cold` with nothing changed. rcx, rdx, rdi, xmm0 and xmm1 are lost.
void Baseline::arrayPushPop(std::uint32_t i, bool push, Label& cold)
{
    // (rsi the array; nothing below calls out before the join, so the registers stay as they are.)
    Label ints, done;
    if (push) {
        // (A store behind the last element: a setter of a prototype at that index takes it.)
        if (!plainHoleGuard(RDX, cold, i, RSI))
            a_.jmp(cold);
        a_.mov(RAX, RDI);
        a_.cmpI8(mem(RSI, kHdrCls), std::uint8_t(ObjClass::IntArray));
        a_.jcc(CE, ints);
        {
            // An array of doubles: a number (not a NaN, which the runtime stores) as a double, behind the last.
            Label notNums, dbl, have;
            a_.cmpI8(mem(RSI, kHdrCls), std::uint8_t(ObjClass::NumArray));
            a_.jcc(CNE, notNums);
            a_.test(RAX, R14);
            a_.jcc(CE, cold);
            a_.cmp(RAX, R14);
            a_.jcc(CB, dbl);
            a_.cvtsi2sd32(0, RAX);
            a_.jmp(have);
            a_.bind(dbl);
            a_.mov(RDX, RAX);
            a_.sub(RDX, RBP);
            a_.movqToX(0, RDX);
            a_.ucomisd(0, 0);
            a_.jcc(CP, cold);
            a_.bind(have);
            a_.mov32(RCX, mem(RSI, kArrayLength));
            a_.alu32(7, RCX, mem(RSI, kArrayCapacity));
            a_.jcc(CAE, cold);
            a_.aluI32(7, RCX, 0x7ffffffe);
            a_.jcc(CA, cold);
            a_.mov(RDX, mem(RSI, kArrayElems));
            a_.movsdStore(mem(RDX, RCX, 8), 0);
            a_.aluI32(0, RCX, 1);
            a_.mov32(mem(RSI, kArrayLength), RCX);
            a_.jmp(done);
            a_.bind(notNums);
        }
        a_.cmpI8(mem(RSI, kHdrCls), std::uint8_t(ObjClass::Array));
        a_.jcc(CNE, cold);
        a_.testI8(mem(RSI, kHdrFlags), std::uint8_t(cellflags::kFrozen | cellflags::kNotExtensible));
        a_.jcc(CNE, cold);
        for (const bool values : {true, false}) {
            if (!values) {
                a_.bind(ints);
                needInt(RAX, cold);
            }
            a_.mov32(RCX, mem(RSI, kArrayLength));
            a_.alu32(7, RCX, mem(RSI, kArrayCapacity));
            a_.jcc(CAE, cold);
            a_.aluI32(7, RCX, 0x7ffffffe);
            a_.jcc(CA, cold);
            if (values) {
                Label stored;
                retain(RAX);
                a_.test(RAX, R14);
                a_.jcc(CE, stored);
                packAt(RSI, RCX);
                a_.bind(stored);
            }
            a_.mov(RDX, mem(RSI, kArrayElems));
            a_.mov(mem(RDX, RCX, 8), RAX);
            a_.aluI32(0, RCX, 1);
            a_.mov32(mem(RSI, kArrayLength), RCX);
            if (values) {
                writeBarrier(RSI);
                a_.jmp(done);
            }
        }
        a_.bind(done);
        a_.mov32(RAX, RCX);
        a_.or_(RAX, R14);
    } else {
        a_.mov32(RCX, mem(RSI, kArrayLength));
        a_.test32(RCX, RCX);
        a_.jcc(CE, cold);
        a_.aluI32(5, RCX, 1);
        {
            // As the template: the native's way when a burst left the buffer mostly empty (`shrinkIfIdle`).
            Label keep;
            a_.mov32(RAX, RCX);
            a_.aluI32(4, RAX, 63);
            a_.jcc(CNE, keep);
            a_.cmpI32(mem(RSI, kArrayCapacity), 64);
            a_.jcc(CB, keep);
            a_.mov32(RAX, RCX);
            a_.shiftI32(4, RAX, 2);
            a_.alu32(7, RAX, mem(RSI, kArrayCapacity));
            a_.jcc(CBE, cold);
            a_.bind(keep);
        }
        a_.mov(RDX, mem(RSI, kArrayElems));
        a_.cmpI8(mem(RSI, kHdrCls), std::uint8_t(ObjClass::IntArray));
        a_.jcc(CE, ints);
        {
            // An array of doubles: the element boxed as `JSValue::boxNumber` makes it (an int32 when it is one).
            Label notNums, real, number;
            a_.cmpI8(mem(RSI, kHdrCls), std::uint8_t(ObjClass::NumArray));
            a_.jcc(CNE, notNums);
            a_.mov(RAX, mem(RDX, RCX, 8));
            a_.movImm(RDI, JSArray::kNumHole);
            a_.cmp(RAX, RDI);
            a_.jcc(CE, cold);
            a_.mov32(mem(RSI, kArrayLength), RCX);
            a_.movqToX(0, RAX);
            a_.cvttsd2si32(RAX, 0);
            a_.cvtsi2sd32(1, RAX);
            a_.ucomisd(0, 1);
            a_.jcc(CNE, real);
            a_.jcc(CP, real);
            {
                Label nonZero;
                a_.test32(RAX, RAX);
                a_.jcc(CNE, nonZero);
                a_.movqFromX(RDX, 0);
                a_.test(RDX, RDX);
                a_.jcc(CNE, real);  // the negative zero
                a_.bind(nonZero);
            }
            a_.mov32(RAX, RAX);
            a_.or_(RAX, R14);
            a_.jmp(done);
            a_.bind(real);
            a_.movqFromX(RAX, 0);
            a_.ucomisd(0, 0);
            a_.jcc(CNP, number);
            a_.movImm(RAX, kCanonicalNaN);
            a_.bind(number);
            a_.add(RAX, RBP);
            a_.jmp(done);
            a_.bind(notNums);
        }
        a_.cmpI8(mem(RSI, kHdrCls), std::uint8_t(ObjClass::Array));
        a_.jcc(CNE, cold);
        a_.testI8(mem(RSI, kHdrFlags), std::uint8_t(cellflags::kFrozen | cellflags::kNotExtensible));
        a_.jcc(CNE, cold);
        a_.mov(RAX, mem(RDX, RCX, 8));
        a_.cmpI(RAX, std::int32_t(kHole));
        a_.jcc(CE, cold);
        a_.mov32(mem(RSI, kArrayLength), RCX);
        unpackAt(RSI, RCX);
        a_.jmp(done);
        a_.bind(ints);
        a_.mov(RAX, mem(RDX, RCX, 8));
        a_.cmpI(RAX, std::int32_t(kHole));
        a_.jcc(CE, cold);
        a_.mov32(mem(RSI, kArrayLength), RCX);
        a_.bind(done);
    }
}

bool Baseline::ssaLengthSite(std::uint32_t i) const
{
    const Ins& in = code_->code[i];
    return in.opcode() == Op::GetProp && in.c < code_->atoms.size() && code_->atoms[in.c] == vm_.atoms.length &&
           ssaReadEntries(i).empty() && !(i < code_->prof.size() && (code_->prof[i] & opt::kProfFailed));
}

JSObject* Baseline::ssaPrimitiveProto(std::uint32_t i) const
{
    if (vm_.protos.number && i + 1 < n_ && code_->code[i + 1].opcode() == Op::Cache && code_->code[i + 1].a != kNoCache) {
        const InlineCache& ic = code_->caches[code_->code[i + 1].a];
        if (ic.shape != 0 && !ic.holder && !ic.pad && ic.next == 0 && ic.shape == vm_.protos.number->h.shape)
            return vm_.protos.number;
    }
    return vm_.protos.string;
}

std::int32_t Baseline::ssaStringProtoIndex(std::uint32_t i) const
{
    const Ins& in = code_->code[i];
    if (in.opcode() != Op::GetProp || !ssaReadEntries(i).empty() || !vm_.protos.string ||
        (i < code_->prof.size() && (code_->prof[i] & opt::kProfFailed)) || code_->atoms[in.c] == vm_.atoms.length)
        return -1;
    JSObject* sp = ssaPrimitiveProto(i);
    // (The shape that dictionaries share stays when a name goes, and the slots behind it move.)
    if (const Shape* const s = sp->shapeOf(vm_); s->isDictionary() && !(s->flags & Shape::kCachedDict))
        return -1;
    std::uint8_t attrs = 0;
    JSValue* slot = sp->findOwn(vm_, code_->atoms[in.c], &attrs);
    if (!slot || (attrs & attr::kAccessor) || !isFunction(*slot))
        return -1;
    JSValue* inl = sp->inl();
    if (slot >= inl && slot < inl + sp->h.aux)
        return std::int32_t(slot - inl);
    return sp->slots && slot >= sp->slots ? std::int32_t(sp->h.aux + (slot - sp->slots)) : -1;
}

JSFunction* Baseline::ssaCharCodeCallee(std::uint32_t i)
{
    const Ins& in = code_->code[i];
    if (in.opcode() != Op::Call || in.c != 1 || (i < code_->prof.size() && (code_->prof[i] & opt::kProfFailed)) ||
        !vm_.protos.string)
        return nullptr;
    const auto take = [&](JSFunction* f) -> JSFunction* {
        if (!(f->flags & JSFunction::kNative) || otherRealm(vm_, f) || !f->rare() ||
            !(f->rare()->native == stringCodePointNative() || f->rare()->native == stringCompareNative() ||
              (f->rare()->native == stringCharNative() && f->rare()->nativeData == reinterpret_cast<void*>(1))))
            return nullptr;
        return f;
    };
    if (i == toldAt_)
        return take(static_cast<JSFunction*>(asObject(guessBefore(i, in.b))));
    for (std::uint32_t j = i; (j = writerBefore(j, in.b)) != ~0u;) {
        const Ins& r = code_->code[j];
        if (r.opcode() != Op::GetProp || r.a != in.b)
            return nullptr;
        std::uint8_t attrs = 0;
        JSValue* slot = vm_.protos.string->findOwn(vm_, code_->atoms[r.c], &attrs);
        return slot && !(attrs & attr::kAccessor) && isFunction(*slot) ? take(static_cast<JSFunction*>(asObject(*slot))) : nullptr;
    }
    return nullptr;
}

CodeBlock* Baseline::ssaDirectCallee(std::uint32_t i, bool arrays) const
{
    const Ins& in = code_->code[i];
    if (in.opcode() != Op::Call || i >= code_->callProf.size() || !code_->callProf[i] ||
        (code_->flags & CodeBlock::kBuiltin))
        return nullptr;
    CodeBlock* C = vm_.codeByUid(code_->callProf[i]);
    return C && callsPlainly(C, in.c, arrays) ? C : nullptr;
}

/// Whether a call of `C` with `argc` arguments asks for a frame only (`arrays`: or for an array of few of them too).
bool Baseline::callsPlainly(const CodeBlock* C, std::uint32_t argc, bool arrays)
{
    return !(C->flags & (CodeBlock::kLazy | CodeBlock::kGenerator | CodeBlock::kAsync | CodeBlock::kAsyncGen | CodeBlock::kClassConstructor | CodeBlock::kProgram)) &&
           (!capturesArgs(C, argc) || (arrays && argc <= 16));
}

/// The checks of `ssaDirectCall`'s stack limits, made once for every direct call of the code: the registers to
/// `limitNeed_` past `regs` (filled here when they are not yet: `VM::fillStack`), one more frame past `frame`, and the
/// native stack once it has gone `drop` bytes down. To `out` when one fails. Uses rax and rcx.
void Baseline::ssaEntryLimits(Reg regs, Reg frame, std::int32_t drop, Label& out)
{
    Label filled, fill;
    a_.lea(RAX, mem(regs, std::int32_t(8 * limitNeed_)));
    a_.alu(7, RAX, mem(R12, kVmStackInit));
    a_.jcc(CBE, filled);
    a_.alu(7, RAX, mem(R12, kVmStackFillLimit));
    a_.jcc(CA, out);
    a_.mov(RCX, mem(R12, kVmStackInit));
    a_.bind(fill);
    a_.mov(mem(RCX, 0), std::int32_t(kUndefined));
    a_.aluI(0, RCX, 8);
    a_.alu(7, RCX, RAX);
    a_.jcc(CB, fill);
    a_.mov(mem(R12, kVmStackInit), RCX);
    a_.bind(filled);
    a_.lea(RAX, mem(frame, std::int32_t(sizeof(Frame))));
    a_.alu(7, RAX, mem(R12, kVmFrameLimit));
    a_.jcc(CAE, out);
    a_.mov(RAX, mem(R12, kVmStackFloor));
    a_.aluI(0, RAX, drop);
    a_.alu(7, RSP, RAX);
    a_.jcc(CB, out);
}

bool Baseline::ssaPutFast(std::uint32_t i) const
{
    if (i + 1 >= n_ || code_->code[i + 1].opcode() != Op::Cache)
        return false;
    const std::uint16_t cacheId = code_->code[i + 1].a;
    if (cacheId == kNoCache || (i < code_->prof.size() && (code_->prof[i] & opt::kProfFailed)))
        return false;
    const InlineCache& ic = code_->caches[cacheId];
    if (ic.shape == 0 || ic.next != 0 || ic.holder || (ic.flags & InlineCache::kMegaSite))
        return false;
    // More shapes (`PolyCache`): each a write to an own data property.
    if (ic.pad) {
        if (ic.pad > code_->poly.size())
            return false;
        const PolyCache& pc = code_->poly[ic.pad - 1];
        for (std::uint8_t k = 0; k < pc.n; ++k)
            if (pc.e[k].kind != PolyEntry::Write)
                return false;
    }
    return true;
}

bool Baseline::ssaGlobalFast(std::uint32_t i) const
{
    const Ins& in = code_->code[i];
    if (i < code_->prof.size() && (code_->prof[i] & opt::kProfFailed) && code_->tier2Tries >= 2)
        return false;
    std::uint8_t attrs = 0;
    const JSValue* slot = vm_.globalVar(*code_, code_->atoms[in.b], &attrs);
    return slot && !(attrs & attr::kAccessor);
}

extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmSsaStrictEquals(std::uint64_t a, std::uint64_t b)
{
    return strictEquals(JSValue::raw(a), JSValue::raw(b)) ? 1 : 0;
}

}  // namespace vm
}  // namespace internal
}  // namespace script

#endif  // SCRIPT_VM_BASELINE
