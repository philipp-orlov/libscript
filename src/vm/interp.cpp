// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Tier 0: the interpreter. One loop over the register bytecode with computed-goto dispatch, calls between bytecode
// functions made inside it (a new frame on the VM stack, no C++ recursion), and one inline cache per property
// instruction. Registers own their values: every write releases what was there.
#include <cctype>
#include <algorithm>
#include <chrono>
#include <unordered_set>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "base/utf16.hpp"
#include "script/internal/ecmascript/object.hpp"
#include "script/internal/stack_guard.hpp"
#include "script/internal/vm/census.hpp"
#include "script/internal/vm/convert.hpp"
#include "script/internal/vm/compiler.hpp"
#include "script/internal/vm/image.hpp"
#include "script/internal/vm/jit.hpp"
#include "script/internal/vm/object.hpp"
#include "script/internal/vm/operators.hpp"
#include "script/internal/vm/typed.hpp"
#include "builtins_util.hpp"
#include "jit/opt_analysis.hpp"

#if defined(__GNUC__)
// The interpreter dispatches through the address of a label (computed goto), a GNU extension.
#pragma GCC diagnostic ignored "-Wpedantic"
#endif

namespace script {
namespace internal {
namespace vm {

namespace {

/// The error of a class called without `new`, in JavaScriptCore's words: with the name the class itself has, if any.
std::string classCallMessage(const CodeBlock* c)
{
    const bool named = c->name && !(c->flags & CodeBlock::kInferredName) && !static_cast<StringCell*>(c->name)->text().empty();
    return "Cannot call a class constructor " + (named ? toUtf8(static_cast<StringCell*>(c->name)->text()) + " " : std::string()) + "without |new|";
}

/// SetFunctionName for a function made under a computed key: the key's text, a symbol's description in brackets, an
/// accessor's after `get ` or `set `. A function that already has a name keeps it.
void setFunctionName(VM& vm, JSValue fnv, Key key, const char* prefix)
{
    if (!isFunction(fnv))
        return;
    auto* f = static_cast<JSFunction*>(asObject(fnv));
    if (f->flags & JSFunction::kNative)
        return;
    readImageName(vm, f->code);
    const bool hasName = f->code->name && !static_cast<StringCell*>(f->code->name)->text().empty();
    if (hasName)
        return;
    Key name;
    if (key == vm.namingSymbol && !*prefix) {
        name = vm.symbolsName;
        detail::incRef(name);
    } else if (key->kind == detail::CellKind::String && static_cast<StringCell*>(key)->interned && !*prefix) {
        name = key;
        detail::incRef(name);
    } else {
        String text;
        if (key->kind == detail::CellKind::Symbol) {
            const auto* sym = static_cast<const ecmascript::SymbolCell*>(key);
            if (sym->hasDescription)
                text = u"[" + sym->description + u"]";
        } else {
            text = String(static_cast<StringCell*>(key)->text());
        }
        if (*prefix)
            text = fromUtf8(prefix) + text;
        name = vm.internKey(StringView(text));
        if (key->kind == detail::CellKind::Symbol && !*prefix)
            vm.namingSymbol = key, vm.symbolsName = name;
    }
    if (f->flags & JSFunction::kLazyProps) {
        Rare& r = f->leafRareOf(vm);
        if (r.fnName)
            detail::decRef(r.fnName);
        r.fnName = name;
        return;
    }
    std::uint8_t attrs = 0;
    JSValue* slot = f->findOwn(vm, vm.atoms.name, &attrs);
    if (slot && !(attrs & (attr::kAccessor | attr::kWritable)) && isString(*slot) && asString(*slot)->length == 0) {
        const JSValue old = *slot;
        *slot = JSValue::cell(name);
        release(old);
        return;
    }
    detail::decRef(name);
}

inline bool isConstructorFn(const JSFunction* f)
{
    return (f->flags & JSFunction::kNative) ? (f->flags & JSFunction::kConstructor) != 0 : f->code->constructor;
}


constexpr std::uint32_t kInterruptInterval = 4096;
/// Calls and back edges a function has had when the interpreter moves a loop that keeps going into compiled code.
constexpr std::uint32_t kOsrAfter = 1000;

/// `===`, with what is common settled without a call: equal bits, numbers, and values that are not both cells.
[[gnu::always_inline]] inline bool fastStrictEquals(JSValue a, JSValue b) noexcept
{
    if (a.isInt32() && b.isInt32())
        return a.bits == b.bits;
    if (a.isNumber() && b.isNumber())
        return a.asNumber() == b.asNumber();
    if (a.bits == b.bits)
        return true;
    if (!a.isCell() || !b.isCell())
        return false;
    return strictEquals(a, b);
}

// Registers and counts. `Def` is `VM::deferred`: a register holds its value without a count, and what no register holds
// any more waits for the next scan of the frames.

/// A register = `value`, whose count the caller has taken: the register keeps it (`Def`: lets go of it).
template <bool Def>
[[gnu::always_inline]] inline void setReg(VM& vm, JSValue& slot, JSValue value) noexcept
{
    if constexpr (Def) {
        (void)vm;
        slot = value;
    } else {
        (void)vm;
        const JSValue old = slot;
        slot = value;
        release(old);
    }
}

/// A register = `value`, which the caller holds.
template <bool Def>
[[gnu::always_inline]] inline void copyReg(JSValue& slot, JSValue value) noexcept
{
    if constexpr (Def) {
        slot = value;
    } else {
        retain(value);
        const JSValue old = slot;
        slot = value;
        release(old);
    }
}

/// Let go of what a register holds and leave undefined in it.
template <bool Def>
[[gnu::always_inline]] inline void clearReg(JSValue& slot) noexcept
{
    const JSValue v = slot;
    slot = JSValue::undefined();
    if constexpr (!Def)
        release(v);
}

/// `clearReg` of registers [from, to).
template <bool Def>
inline void clearRegs(JSValue* R, std::uint32_t from, std::uint32_t to) noexcept
{
    for (std::uint32_t i = from; i < to; ++i)
        clearReg<Def>(R[i]);
}

/// Whether a handler of `code` covers instruction `at`.
inline bool handlerAround(const CodeBlock* code, std::uint32_t at) noexcept
{
    for (const Handler& h : code->handlers)
        if (h.start <= at && at < h.end)
            return true;
    return false;
}

/// The count a register of the mode holds: none in a deferred frame.
inline void retainReg(VM& vm, JSValue v) noexcept
{
    if (!vm.deferred)
        retain(v);
}

// The same, for code that runs in either mode.
inline void setReg(VM& vm, JSValue& slot, JSValue value) noexcept
{
    setReg<true>(vm, slot, value);
}
inline void copyReg(VM&, JSValue& slot, JSValue value) noexcept
{
    copyReg<true>(slot, value);
}
inline void clearReg(VM&, JSValue& slot) noexcept
{
    clearReg<true>(slot);
}
inline void clearRegs(VM&, JSValue* R, std::uint32_t from, std::uint32_t to) noexcept
{
    clearRegs<true>(R, from, to);
}

/// `Op::ToConcat`: `v` as `+` with a string beside it takes it, a string, or a number whose text `StrCat` writes. Owned.
inline JSValue pieceOf(VM& vm, JSValue v)
{
    const JSValue p = toPrimitiveHint(vm, v, 0);
    if (p.isException() || p.isNumber() || isString(p))
        return p;
    const JSValue r = toStringValue(vm, p);
    release(p);
    return r;
}

/// A sloppy function's `this` as its frame gets it (OrdinaryCallBindThis): the global object for none, and for a primitive
/// an object made of it, which `boxed` holds until the frame has a count of its own. An object as it is.
inline JSValue sloppyThis(VM& vm, JSValue self, Handle& boxed)
{
    if (self.isNullish())
        return toJSValue(vm.global);
    if (!isObject(self)) [[unlikely]] {
        boxed = Handle::adopt(toObject(vm, self));
        return boxed.get();
    }
    return self;
}

JSValue notCallable(VM& vm, JSValue callee)
{
    return vm.throwError(ErrorCode::TypeError, describe(vm, callee) + " is not a function");
}

/// The call at instruction `at` as its source writes it: the callee ("a.b.c", from the call's position, which is a
/// method's name or the callee's start) and the whole call up to its `)`. Empty when the source or the place is not
/// known. Read only when the error is made: no table of names is kept.
std::pair<std::string, std::string> callText(const CodeBlock* code, std::size_t at)
{
    const std::size_t start = sourceOffsetAt(code, at);
    if (start == std::string::npos)
        return {};
    const std::string_view s = *code->source;
    auto ident = [](unsigned char c) { return std::isalnum(c) || c == '_' || c == '$' || c >= 0x80; };
    if (start >= s.size() || !ident(static_cast<unsigned char>(s[start])))
        return {};
    std::size_t end = start;
    while (end < s.size() && ident(static_cast<unsigned char>(s[end])))
        ++end;
    std::size_t begin = start;
    while (begin > 1 && s[begin - 1] == '.') {
        std::size_t k = begin - 1;
        while (k > 0 && ident(static_cast<unsigned char>(s[k - 1])))
            --k;
        if (k == begin - 1)
            break;
        begin = k;
    }
    std::string callee(s.substr(begin, end - begin));
    std::string call;
    if (end < s.size() && s[end] == '(') {
        int depth = 0;
        char quote = 0;
        for (std::size_t i = end; i < s.size() && i < end + 4096; ++i) {
            const char c = s[i];
            if (quote) {
                if (c == '\\')
                    ++i;
                else if (c == quote)
                    quote = 0;
                continue;
            }
            if (c == '"' || c == '\'' || c == '`')
                quote = c;
            else if (c == '(')
                ++depth;
            else if (c == ')' && --depth == 0) {
                call = s.substr(begin, i + 1 - begin);
                break;
            }
        }
    }
    return {std::move(callee), std::move(call)};
}

/// "o.f is not a function. (In 'o.f(1)', 'o.f' is undefined)", as JavaScriptCore words it, when the source tells the
/// callee; else "<value> is not a function".
JSValue notCallableAt(VM& vm, JSValue callee, const CodeBlock* code, std::size_t at)
{
    // (A call of `for await` is none the source writes: a CheckObject follows it, or the Await between.)
    const auto checks = [&](std::size_t i) { return i < code->code.size() && code->code[i].opcode() == Op::CheckObject; };
    if (checks(at + 1) || checks(at + 2))
        return notCallable(vm, callee);
    const auto [name, call] = callText(code, at);
    if (name.empty())
        return notCallable(vm, callee);
    std::string what;
    if (callee.isUndefined())
        what = "undefined";
    else if (callee.isNull())
        what = "null";
    else if (isObject(callee))
        what = "an instance of " + (describe(vm, callee) == "[object Array]" ? std::string("Array") : std::string("Object"));
    else
        what = describe(vm, callee);
    std::string message = name + " is not a function";
    if (!call.empty())
        message += ". (In '" + call + "', '" + name + "' is " + what + ")";
    return vm.throwError(ErrorCode::TypeError, message);
}

/// Define or replace one half of an accessor property in an object literal.
bool initAccessor(VM& vm, JSObject* object, Key key, JSValue fn, bool isGetter,
                  std::uint8_t attrs = attr::kEnumerable | attr::kConfigurable)
{
    JSValue getter = JSValue::undefined(), setter = JSValue::undefined();
    std::uint8_t existing = 0;
    if (JSValue* slot = object->findOwn(vm, key, &existing)) {
        if (existing & attr::kAccessor) {
            const auto* gs = reinterpret_cast<const GetterSetter*>(slot->asCell());
            getter = gs->getter;
            setter = gs->setter;
        }
    }
    if (isGetter)
        getter = fn;
    else
        setter = fn;
    // Keep the half that was there alive across the replacement.
    retain(getter);
    retain(setter);
    const bool ok = defineAccessor(vm, object, key, getter, setter, attrs);
    release(getter);
    release(setter);
    return ok;
}

/// Whether a function looks at its home object (for `super`, its own or that of an arrow or an `eval` in it): asked of code
/// that is made, so not before its first call.
bool usesHome(const JSFunction* f) noexcept
{
    if (f->flags & JSFunction::kNative)
        return true;
    CodeBlock* c = f->code;
    while (!(c->flags & CodeBlock::kSmall) && (c->mergedFrom || c->inlinedFrom))
        c = c->mergedFrom ? c->mergedFrom : c->inlinedFrom;  // (what it goes back to)
    if ((c->flags & (CodeBlock::kSmall | CodeBlock::kLazy)) || (kindFlags(c) & (CodeBlock::kGenerator | CodeBlock::kAsync)) || c->gen || !c->evalScopes.empty())
        return true;
    if (!c->kin.home) {
        c->kin.home = 1;
        for (std::size_t i = 0; i < c->code.size(); ++i) {
            const Op op = c->code[i].opcode();
            if (op == Op::GetSuperProp || op == Op::GetSuperElem || op == Op::PutSuperElem || op == Op::GetHome)
                c->kin.home = 2;
        }
    }
    return c->kin.home == 2;
}

void setHome(VM& vm, JSFunction* f, JSValue home)
{
    if (!usesHome(f))
        return;
    Rare& r = f->leafRareOf(vm);
    release(r.home);
    r.home = home;
    retain(home);
}

/// Give `o` the property `key`, which it mostly lacks: its value's count is taken over. A shape that has been this way before
/// lacks the key, so nothing is looked up.
void addOwn(VM& vm, JSObject* o, Key key, JSValue v, std::uint8_t attrs)
{
    Shape* const s = o->shapeOf(vm);
    const bool plain = !o->isProto() && !s->isDictionary() && !(o->h.flags & cellflags::kNotExtensible) &&
                       (o->cls() == ObjClass::Plain || (o->cls() == ObjClass::Function && !(static_cast<JSFunction*>(o)->flags & JSFunction::kLazyProps)));
    const Shape* const next = plain ? s->findTransition(key, attrs) : nullptr;
    if (!next || key == vm.atoms.symHasInstance) {
        o->putOwn(vm, key, v, attrs);
        return;
    }
    o->reserveSlot(vm, s->count);
    *o->slotAt(s->count) = v;
    o->h.shape = next->id;
}

/// The box that a function made at `in` (a `Closure`) takes for `d`, in a frame of `fn`.
inline Box* closureBox(const JSValue* R, const Ins& in, const UpvalDesc& d, JSFunction* fn) noexcept
{
    if (d.fromParentLocal)
        return reinterpret_cast<Box*>(R[d.index + closureBase(in)].asCell());
    return (closureFn(in) >= 0 ? static_cast<JSFunction*>(asObject(R[closureFn(in)])) : fn)->upvals()[d.index];
}

/// `DefMethod`, `DefGetter` and `DefSetter`: a member of a class, or a method of an object literal that uses `super`.
void defineMember(VM& vm, JSObject* target, Key key, JSValue fnv, Op op)
{
    constexpr std::uint8_t kMethod = attr::kWritable | attr::kConfigurable;
    if (target->h.cls == std::uint8_t(ObjClass::Arguments)) {  // (its `callee`, made by the merging inliner: no method of it)
        retain(fnv);
        target->putOwn(vm, key, fnv, kMethod);
        return;
    }
    setHome(vm, static_cast<JSFunction*>(asObject(fnv)), toJSValue(target));
    if (op == Op::DefMethod) {
        retain(fnv);
        addOwn(vm, target, key, fnv, kMethod);
        return;
    }
    const bool getter = op == Op::DefGetter;
    if (target->isProto() || target->isDictionary(vm) || !target->shapeOf(vm)->findTransition(key, attr::kConfigurable | attr::kAccessor)) {
        initAccessor(vm, target, key, fnv, getter, attr::kConfigurable);
        return;
    }
    retain(fnv);
    GetterSetter* const pair = vm.newGetterSetter(getter ? fnv : JSValue::undefined(), getter ? JSValue::undefined() : fnv);
    addOwn(vm, target, key, JSValue::cell(reinterpret_cast<CellPtr>(pair)), attr::kConfigurable | attr::kAccessor);
}

/// `NewClass`: the constructor and the prototype of a class. False with an exception.
bool makeClass(VM& vm, CodeBlock* code, JSFunction* fn, JSValue* R, const Ins* ins)
{
    CodeBlock* const ctor = code->children[ins->b];
    JSObject* parent = nullptr;
    JSObject* parentProto = vm.protos.object;
    if (ins->c) {
        const JSValue sup = R[ins->c - 1];
        if (sup.isNull()) {
            parentProto = nullptr;
        } else if (!isFunction(sup) || !isConstructorFn(static_cast<JSFunction*>(asObject(sup)))) {
            vm.throwError(ErrorCode::TypeError, "Class extends value " + describe(vm, sup) + " is not a constructor or null");
            return false;
        } else {
            parent = asObject(sup);
            const JSValue pp = getProperty(vm, sup, vm.atoms.prototype);
            if (pp.isException())
                return false;
            if (!isObject(pp) && !pp.isNull()) {
                release(pp);
                vm.throwError(ErrorCode::TypeError, "Class extends value does not have valid prototype property");
                return false;
            }
            parentProto = isObject(pp) ? asObject(pp) : nullptr;
            release(pp);
        }
    }
    const std::uint32_t nUp = std::uint32_t(ctor->upvals.size());
    Box* upSmall[16];
    Box** upBoxes = upSmall;
    if (nUp > 16) {
        vm.boxScratch.resize(nUp);
        upBoxes = vm.boxScratch.data();
    }
    for (std::uint32_t i = 0; i < nUp; ++i) {
        const UpvalDesc& d = ctor->upvals[i];
        upBoxes[i] = d.fromParentLocal ? reinterpret_cast<Box*>(R[d.index].asCell()) : fn->upvals()[d.index];
    }
    JSObject* const above = parent ? parent : vm.protos.function;
    JSFunction* const f = vm.newFunction(above, ctor, upBoxes, nUp);
    const Handle keep = Handle::adopt(toJSValue(f));
    f->flags |= JSFunction::kConstructor;
    constexpr std::uint8_t kCtorAttrs = attr::kWritable | attr::kConfigurable;
    const bool whole = !(ctor->flags & CodeBlock::kSmall);
    const Shape* const as = whole && ctor->classShape ? vm.shapeById(ctor->classShape) : nullptr;
    if (as && as->id == ctor->classShape && as->proto == above && !otherRealm(vm, f)) {
        // As the class made from it before: `length`, `name` and `prototype` at once.
        JSObject* const proto = vm.newObject(parentProto, ctor->kin.manyMembers ? 24 : 8);
        const Handle protoKeep = Handle::retained(toJSValue(proto));
        readImageName(vm, f->code);
        const Key name = f->code->name ? f->code->name : vm.internKey(StringView());
        if (f->code->name)
            detail::incRef(name);
        f->reserveSlot(vm, 2);
        *f->slotAt(0) = JSValue::int32(std::int32_t(f->code->length));
        *f->slotAt(1) = JSValue::cell(name);
        *f->slotAt(2) = toJSValue(proto);
        f->h.shape = ctor->classShape;
        f->flags &= ~JSFunction::kLazyProps;
        retain(keep.get());
        addOwn(vm, proto, vm.atoms.constructor, keep.get(), kCtorAttrs);
        setHome(vm, f, toJSValue(proto));
    } else {
        f->materialize(vm);  // length and name now, so that they come before `prototype`
        JSObject* const proto = vm.newObject(parentProto);
        const Handle protoKeep = Handle::adopt(toJSValue(proto));
        retain(protoKeep.get());
        f->putOwn(vm, vm.atoms.prototype, protoKeep.get(), 0);
        retain(keep.get());
        proto->putOwn(vm, vm.atoms.constructor, keep.get(), kCtorAttrs);
        setHome(vm, f, protoKeep.get());
        if (const Shape* const s = f->shapeOf(vm); whole && !s->isDictionary() && s->count == 3) {
            // (`constructor`, and at most every member up to the next class: the slots of the next prototype.)
            std::size_t n = 1;
            for (const Ins* i = ins + 1; i != code->code.data() + code->code.size() && i->opcode() != Op::NewClass; ++i)
                n += i->opcode() == Op::DefMethod || i->opcode() == Op::DefGetter || i->opcode() == Op::DefSetter;
            ctor->classShape = s->id;
            ctor->kin.manyMembers = n > 8;
        }
    }
    setReg(vm, R[ins->a], keep.get());
    retain(keep.get());
    return true;
}

/// Whether the object has the private method, or the half of the private accessor, that `which` (DefPrivMethod,
/// DefPrivGetter or DefPrivSetter) is about to define: a constructor that returned the same object before. A getter and
/// a setter of one name are two definitions, so the other half alone is no repeat.
bool privateDefinedBefore(VM& vm, JSObject* target, Key key, Op which)
{
    std::uint8_t existing = 0;
    const JSValue* slot = target->findOwn(vm, key, &existing);
    if (!slot)
        return false;
    if (which == Op::DefPrivMethod || !(existing & attr::kAccessor))
        return true;
    const auto* gs = reinterpret_cast<const GetterSetter*>(slot->asCell());
    return !(which == Op::DefPrivGetter ? gs->getter : gs->setter).isUndefined();
}

/// What `super(...)` calls when the prototype of the class is no constructor: a constructor that throws. The TypeError
/// then comes at the call, after the arguments are evaluated, as the language has it.
JSValue noSuperConstructor(VM& vm)
{
    JSFunction* f = vm.newNativeFunction(vm.protos.function, [](VM& vm2, JSValue, const JSValue*, std::uint32_t, void*) -> JSValue {
        return vm2.throwError(ErrorCode::TypeError, "the super class is not a constructor");
    }, nullptr, nullptr, 0);
    f->flags |= JSFunction::kConstructor;
    return toJSValue(f);
}

bool isPrivateKey(JSValue v) noexcept
{
    return isSymbol(v) && static_cast<ecmascript::SymbolCell*>(v.asCell())->isPrivate;
}

std::string privateName(JSValue symbol)
{
    return toUtf8(static_cast<ecmascript::SymbolCell*>(symbol.asCell())->description);
}

/// The site's `PrivateCache`, or null when the function has none.
inline PrivateCache* privateCacheAt(CodeBlock* code, std::uint32_t index) noexcept
{
    return index < code->privCaches.size() ? &code->privCaches[index] : nullptr;
}

/// Remember where `base[symbol]` found an own data property (writable, for a store).
void learnPrivate(VM& vm, PrivateCache* pc, JSValue base, JSValue symbol, bool store) noexcept
{
    if (!pc || !isObject(base))
        return;
    JSObject* o = asObject(base);
    if (o->isDictionary(vm) || proxyOf(o) ||
        (o->cls() == ObjClass::Function && (static_cast<JSFunction*>(o)->flags & JSFunction::kLazyProps)))
        return;
    std::uint8_t attrs = 0;
    const std::int32_t index = o->shapeOf(vm)->indexOf(symbol.asCell(), &attrs);
    if (index < 0 || (attrs & attr::kAccessor) || (store && !(attrs & attr::kWritable)))
        return;
    const bool several = pc->key == symbol.asCell() && (pc->several || pc->shape != o->h.shape);
    *pc = PrivateCache{symbol.asCell(), o->h.shape, std::uint32_t(index), 0, several};
}

/// The slot `pc` names for `base[symbol]`, or null when it does not apply.
inline JSValue* privateCached(const PrivateCache* pc, JSValue base, JSValue symbol) noexcept
{
    if (!pc || pc->key != symbol.asCell() || !isObject(base) || asObject(base)->h.shape != pc->shape)
        return nullptr;
    return asObject(base)->slotAt(pc->index);
}

/// `base.#name`: the property must be the object's own.
JSValue privateGet(VM& vm, JSValue base, JSValue symbol)
{
    std::uint8_t attrs = 0;
    JSValue* slot = isObject(base) ? asObject(base)->findOwn(vm, symbol.asCell(), &attrs) : nullptr;
    if (!slot)
        return vm.throwError(ErrorCode::TypeError, "Cannot read private member " + privateName(symbol) +
                                                        " from an object whose class did not declare it");
    if (attrs & attr::kAccessor) {
        const auto* gs = reinterpret_cast<const GetterSetter*>(slot->asCell());
        if (!isFunction(gs->getter))
            return vm.throwError(ErrorCode::TypeError, "'" + privateName(symbol) + "' was defined without a getter");
        return vm.call(gs->getter, base, nullptr, 0);
    }
    retain(*slot);
    return *slot;
}

/// `base.#name = value`: false with an exception pending.
bool privatePut(VM& vm, JSValue base, JSValue symbol, JSValue value)
{
    std::uint8_t attrs = 0;
    JSValue* slot = isObject(base) ? asObject(base)->findOwn(vm, symbol.asCell(), &attrs) : nullptr;
    if (!slot) {
        vm.throwError(ErrorCode::TypeError, "Cannot write private member " + privateName(symbol) +
                                                 " to an object whose class did not declare it");
        return false;
    }
    if (attrs & attr::kAccessor) {
        const auto* gs = reinterpret_cast<const GetterSetter*>(slot->asCell());
        if (!isFunction(gs->setter)) {
            vm.throwError(ErrorCode::TypeError, "'" + privateName(symbol) + "' was defined without a setter");
            return false;
        }
        JSValue r = vm.call(gs->setter, base, &value, 1);
        if (r.isException())
            return false;
        release(r);
        return true;
    }
    if (!(attrs & attr::kWritable)) {
        vm.throwError(ErrorCode::TypeError, "Private method '" + privateName(symbol) + "' is not writable");
        return false;
    }
    const JSValue old = *slot;
    *slot = value;
    retain(value);
    release(old);
    return true;
}

JSValue forInKeysNow(VM& vm, JSValue value, bool* own = nullptr);

/// The shape ids of `o` and its prototypes when all are plain objects in the shape tree, at most `kChain` of them.
bool forInShapes(VM& vm, JSObject* o, std::uint32_t* ids, std::uint32_t* depth)
{
    std::uint32_t n = 0;
    for (; o; o = o->proto(vm)) {
        if (n == VM::ForInNames::kChain || o->cls() != ObjClass::Plain || o->isDictionary(vm) || proxyOf(o) || hasElems(o))
            return false;
        ids[n++] = o->h.shape;
    }
    *depth = n;
    return true;
}

/// `forInKeys` when the entry for the object's shape does not answer with the array it keeps.
[[gnu::noinline]] JSValue forInKeysSlow(VM& vm, JSValue value, VM::ForInNames& entry, bool hit, bool* own);

/// Whether `entry` is of the shapes of `o` and of the objects it inherits from, all plain ones: most loops meet the same shapes as last time.
inline bool forInHit(VM& vm, JSObject* o, const VM::ForInNames& entry) noexcept
{
    std::uint32_t n = 0;
    for (; o; o = o->proto(vm), ++n)
        if (n >= entry.depth || entry.shapes[n] != o->h.shape || o->cls() != ObjClass::Plain)
            return false;
    return n == entry.depth;
}

/// The enumerable string keys `for (k in value)` visits: integer-like names in ascending order, then the others in
/// the order they were added, own properties first and then the prototype chain's, a name once. `own` is set when they
/// are all the object's own (a plain object under prototypes with no name to list).
JSValue forInKeys(VM& vm, JSValue value, bool* own)
{
    *own = false;
    if (!isObject(value))
        return forInKeysNow(vm, value);
    VM::ForInNames& entry = vm.forInNames[asObject(value)->h.shape % VM::kForInNames];
    const bool hit = forInHit(vm, asObject(value), entry);
    // The loop reads the array by index and no program sees it: one array serves every loop.
    if (hit && !entry.keys.isUndefined()) {
        retain(entry.keys);
        *own = entry.own;
        return entry.keys;
    }
    return forInKeysSlow(vm, value, entry, hit, own);
}

/// What `KeysOf` leaves in c+1 for `ForInHas`: the object's shape id while all its keys are its own and that id stays
/// its shape's for as long as the loop runs (not across a suspension, where shape ids may be made new). For a plain object that
/// inherits names from plain objects, `VM::chainMark` with that id. Else undefined.
inline JSValue forInMark(VM& vm, const CodeBlock* code, JSValue value, bool own) noexcept
{
    if (code->flags & (CodeBlock::kGenerator | CodeBlock::kAsync))
        return JSValue::undefined();
    if (own)
        return JSValue::int32(std::int32_t(asObject(value)->h.shape));
    if (!vm.chainMark || !isObject(value) || asObject(value)->isDictionary(vm))
        return JSValue::undefined();
    for (JSObject* o = asObject(value); o; o = o->proto(vm))
        if (o->cls() != ObjClass::Plain || proxyOf(o) || hasElems(o))
            return JSValue::undefined();
    return JSValue::raw(vm.chainMark | asObject(value)->h.shape);
}

/// `ForInHas` past its test of the shape: 1 when the object a `for...in` started on still has the key, 0 when not, -1
/// when the look threw. A primitive's keys are its string's indexes, which stay. A proxy's keys were looked at (their
/// descriptors) when they were listed: no trap is asked again here, as other engines ask none.
int forInStill(VM& vm, JSValue value, JSValue key)
{
    std::uint32_t at;
    if (isObject(value) && hasElems(asObject(value)) && isString(key) && arrayIndexOf(key.asCell(), &at) &&
        at < static_cast<JSArray*>(asObject(value))->length && !static_cast<JSArray*>(asObject(value))->holeAt(at))
        return 1;  // (an element of its own)
    if (!isObject(value) || proxyOf(asObject(value)))
        return 1;
    return bi::objHasProperty(vm, asObject(value), static_cast<Key>(key.asCell()));
}

JSValue forInKeysSlow(VM& vm, JSValue value, VM::ForInNames& entry, bool hit, bool* own)
{
    std::uint32_t ids[VM::ForInNames::kChain];
    std::uint32_t depth = 0;
    if (!hit && !forInShapes(vm, asObject(value), ids, &depth))
        return forInKeysNow(vm, value, own);
    if (hit) {
        *own = entry.own;
        JSArray* result = vm.newArray(vm.protos.array);
        Handle keep = Handle::adopt(toJSValue(result));
        result->reserve(vm, std::uint32_t(entry.names.size()));
        for (Key k : entry.names) {
            retain(JSValue::cell(k));
            result->append(vm, JSValue::cell(k));
        }
        release(entry.keys);
        entry.keys = keep.get();
        retain(entry.keys);
        return keep.take();
    }
    const JSValue keys = forInKeysNow(vm, value, own);
    if (keys.isException())
        return keys;
    entry.own = *own;
    if (*own) {
        Shape* const s = asObject(value)->shapeOf(vm);
        bool all = s->count == static_cast<JSArray*>(asObject(keys))->length;
        for (const Shape* sh = s; sh && sh->count && all; sh = sh->parent)
            all = !(sh->attrs & attr::kAccessor);
        if (all)
            s->marks |= Shape::kListed;
    }
    for (Key k : entry.names)
        release(JSValue::cell(k));
    entry.names.clear();
    release(entry.keys);
    entry.keys = JSValue::undefined();
    const auto* a = static_cast<JSArray*>(asObject(keys));
    for (std::uint32_t i = 0; i < a->length; ++i) {
        const Key k = static_cast<Key>(a->get(i).asCell());
        retain(JSValue::cell(k));
        entry.names.push_back(k);
    }
    std::copy(ids, ids + depth, entry.shapes);
    entry.depth = depth;
    return keys;
}

JSValue forInKeysNow(VM& vm, JSValue value, bool* own)
{
    JSArray* result = vm.newArray(vm.protos.array);
    Handle keep = Handle::adopt(toJSValue(result));
    // The names of the objects above the one being looked at, enumerable or not: a name an earlier object has hides the
    // same name of a later one. The names of one object are all different, so it is compared with the earlier ones only.
    Vec<Key> earlier;
    std::unordered_set<Key, std::hash<Key>, std::equal_to<Key>, PoolAlloc<Key>> earlierSet;  // made when there are many and one is asked about
    std::size_t inSet = 0;
    auto seenBefore = [&](Key k) {
        if (earlier.size() <= 16)
            return std::find(earlier.begin(), earlier.end(), k) != earlier.end();
        for (; inSet < earlier.size(); ++inSet)
            earlierSet.insert(earlier[inSet]);
        return earlierSet.count(k) != 0;
    };
    auto remember = [&](const Vec<Key>& level) { earlier.insert(earlier.end(), level.begin(), level.end()); };
    auto add = [&](Key k) {
        retain(JSValue::cell(k));
        result->append(vm, JSValue::cell(k));
    };
    Vec<std::uint32_t> indexes;  // (of the object being looked at; their room is kept from one to the next)
    Vec<Key> named, level;
    auto visit = [&](JSObject* o) {
        if (!o->proto(vm) && !hasElems(o) && o->cls() != ObjClass::TypedArray && !o->isDictionary(vm)) {
            // The last object of the chain, with no enumerable name of its own (Object.prototype, usually): nothing to
            // list, and nothing above it for its names to hide.
            bool any = false;
            for (const Shape* sh = o->shapeOf(vm); sh && sh->count && !any; sh = sh->parent)
                any = sh->key->kind == detail::CellKind::String && (sh->attrs & attr::kEnumerable);
            if (!any && !(o->cls() == ObjClass::Function && (static_cast<JSFunction*>(o)->flags & JSFunction::kLazyProps)))
                return;
        }
        indexes.clear();
        named.clear();
        level.clear();
        if (hasElems(o)) {
            auto* a = static_cast<JSArray*>(o);
            for (std::uint32_t i = 0; i < a->length; ++i)
                if (!a->holeAt(i))
                    indexes.push_back(i);
        } else if (o->cls() == ObjClass::TypedArray) {
            for (std::uint32_t i = 0; i < static_cast<JSTypedArray*>(o)->length; ++i)
                indexes.push_back(i);
        } else if (o->cls() == ObjClass::String) {
            // the characters of a String object are its own enumerable indexes, before any other name
            const JSValue text = unwrapped(toJSValue(o), ObjClass::String);
            if (isString(text))
                for (std::uint32_t i = 0; i < asString(text)->length; ++i)
                    indexes.push_back(i);
        }
        o->forEachOwn(vm, [&](Key k, std::uint8_t attrs, JSValue) {
            if (k->kind != detail::CellKind::String)
                return;
            if (!(attrs & attr::kEnumerable)) {
                level.push_back(k);  // hides the same name further up, though it is not listed
                return;
            }
            std::uint32_t index;
            if (arrayIndexOf(k, &index))
                indexes.push_back(index);
            else
                named.push_back(k);
        });
        if (!std::is_sorted(indexes.begin(), indexes.end()))  // (elements are; names may lie anywhere)
            std::sort(indexes.begin(), indexes.end());
        indexes.erase(std::unique(indexes.begin(), indexes.end()), indexes.end());
        const bool first = earlier.empty();
        for (std::uint32_t index : indexes) {
            Key k = toPropertyKey(vm, JSValue::boxNumber(double(index)));
            if (first || !seenBefore(k))
                add(k);
            level.push_back(k);
            release(JSValue::cell(k));  // the property name table holds it on
        }
        for (Key k : named) {
            if (first || !seenBefore(k))
                add(k);
            level.push_back(k);
        }
        remember(level);
    };
    if (isObject(value) && (asObject(value)->cls() == ObjClass::Plain || hasElems(asObject(value))) && !asObject(value)->isDictionary(vm)) {
        // A plain object or an array under prototypes with no name to list: its own names, in order.
        JSObject* o = asObject(value);
        bool clean = true;
        const auto noNames = [&](JSObject* p) {
            p->forEachOwn(vm, [&](Key k, std::uint8_t attrs, JSValue) {
                clean = clean && !(k->kind == detail::CellKind::String && (attrs & attr::kEnumerable));
            });
        };
        for (JSObject* p = o->proto(vm); p && clean; p = p->proto(vm)) {
            VM::ForInProto& known = vm.forInProtos[(reinterpret_cast<std::uintptr_t>(p) >> 5) % VM::kForInProtos];
            clean = (p->cls() == ObjClass::Plain && !proxyOf(p)) || (p->cls() == ObjClass::Array && !static_cast<JSArray*>(p)->length);
            if (!clean || (known.object == p && known.shape == p->h.shape))
                continue;
            noNames(p);
            if (clean && !p->isDictionary(vm)) {  // (a dictionary keeps its id when a name is added)
                known.object = p;
                known.shape = p->h.shape;
            }
        }
        if (hasElems(o)) {
            if (clean)
                noNames(o);
            if (clean) {
                const auto* a = static_cast<JSArray*>(o);
                for (std::uint32_t i = 0; i < a->length; ++i) {
                    if (a->holeAt(i))
                        continue;
                    const Key k = toPropertyKey(vm, JSValue::boxNumber(double(i)));
                    add(k);
                    release(JSValue::cell(k));
                }
                return keep.take();
            }
        }
        Shape* shape = o->shapeOf(vm);
        const std::uint32_t count = shape->count;
        if (clean && !hasElems(o)) {
            result->reserve(vm, count);
            for (std::uint32_t i = 0; i < count && clean; ++i) {
                const Entry e = shape->entryAt(i);
                if (e.key->kind != detail::CellKind::String || !(e.attrs & attr::kEnumerable))
                    continue;
                std::uint32_t index;
                if (arrayIndexOf(e.key, &index))
                    clean = false;
                else
                    add(e.key);
            }
            if (clean) {
                if (own)
                    *own = true;
                return keep.take();
            }
            result->resize(vm, 0);
        }
    }
    if (isObject(value)) {
        Handle cur = Handle::retained(value);
        while (isObject(cur.get())) {
            JSObject* o = asObject(cur.get());
            if (proxyOf(o)) {
                Vec<Handle> names;
                if (!bi::objOwnKeysFiltered(vm, o, true, false, true, names))
                    return JSValue::exception();
                level.clear();
                for (Handle& name : names) {
                    const Key k = static_cast<Key>(name.get().asCell());
                    if (!seenBefore(k))
                        add(k);
                    level.push_back(k);
                }
                remember(level);
            } else {
                visit(o);
            }
            Handle next;
            if (bi::objGetPrototypeOf(vm, o, &next) < 0)
                return JSValue::exception();
            cur = std::move(next);
        }
    } else if (!value.isUndefined() && !value.isNull()) {
        // A primitive: the keys of its wrapper (a string's indexes, then what its prototypes list).
        const JSValue wrapped = toObject(vm, value);
        if (wrapped.isException())
            return wrapped;
        Handle hold = Handle::adopt(wrapped);
        return forInKeysNow(vm, wrapped);
    }
    return keep.take();
}


// -------------------------------------------------------------- the caches ---

/// Whether a read of a hole of `a`, or past its end, is undefined without a look anywhere.
inline bool plainHoleRead(VM& vm, JSArray* a)
{
    return vm.plainHoles(a);
}

/// Whether `o` may hand out the position of a property: in the shape tree, and not a function whose properties are not
/// made yet.
inline bool cacheable(VM& vm, JSObject* o) noexcept
{
    return !o->isDictionary(vm) && !(o->cls() == ObjClass::Function && (static_cast<JSFunction*>(o)->flags & JSFunction::kLazyProps)) &&
           !proxyOf(o);
}

/// Whether the properties `o` has for `key` are those its shape says: also a function whose own properties are not made yet,
/// for a name other than the three it would make (`length`, `name`, `prototype`). Its shape is then that of every such
/// function, and making them changes it.
inline bool cacheableKey(VM& vm, JSObject* o, Key key) noexcept
{
    if (cacheable(vm, o))
        return true;
    return o->cls() == ObjClass::Function && (static_cast<JSFunction*>(o)->flags & JSFunction::kLazyProps) && !proxyOf(o) &&
           key != vm.atoms.length && key != vm.atoms.name && key != vm.atoms.prototype;
}

/// The slot index of `o`'s own property `key` when a cache may hold it under `o`'s shape: in the tree, or a dictionary read
/// often enough (its shape changes when the key would move). -1 otherwise.
/// A member that one expression reads and then stores (`o[k] += v`, `o[k]++`) has its key made once: the read of such a
/// pair (`VM::keyPairs`) with an object for a key keeps the property key it made, and the store takes it.
static void keepKeyOnce(VM& vm, const Frame* fr, const CodeBlock* code, std::uint32_t at, JSValue from, Key key)
{
    const auto pairs = vm.keyPairs.find(code);
    if (pairs == vm.keyPairs.end())
        return;
    std::uint32_t id = 0;
    for (const VM::KeyPair& pair : pairs->second)
        id = pair.get == at ? pair.id : id;
    if (!id)
        return;
    auto& kept = vm.keyOnce;
    for (std::size_t i = kept.size(); i-- > 0;)
        if (kept[i].frame == fr && kept[i].id == id) {
            detail::decRef(kept[i].key);
            kept.erase(kept.begin() + std::ptrdiff_t(i));
        }
    if (kept.size() >= 32) {  // (reads whose store never ran: an exception, or `o[k] &&= v` that stored nothing)
        detail::decRef(kept.front().key);
        kept.erase(kept.begin());
    }
    detail::incRef(key);
    kept.push_back({fr, id, from, key});
}

/// The key the read of the pair kept for the store at `at`, owned; null when there is none.
static Key takeKeyOnce(VM& vm, const CodeBlock* code, std::uint32_t at, JSValue from)
{
    const auto pairs = vm.keyPairs.find(code);
    if (pairs == vm.keyPairs.end())
        return nullptr;
    for (const VM::KeyPair& pair : pairs->second) {
        if (pair.put != at)
            continue;
        auto& kept = vm.keyOnce;
        for (std::size_t i = kept.size(); i-- > 0;)
            if (kept[i].id == pair.id && kept[i].from == from) {
                const Key key = kept[i].key;
                kept.erase(kept.begin() + std::ptrdiff_t(i));
                return key;
            }
    }
    return nullptr;
}

/// A read of, or a store to, a lexical binding of the global scope whose declaration has not run.
static void throwUninitialized(VM& vm, Key name)
{
    vm.throwError(ErrorCode::ReferenceError, "Cannot access '" + toUtf8(static_cast<StringCell*>(name)->text()) + "' before initialization");
}

/// The value of the global `name` of `reader`, an accessor under the key `own`: of the host's code its copy of an accessor
/// (`VM::keepHostGlobals`), else a lexical binding that has no value yet. False with the error thrown.
static bool hostAccessor(VM& vm, const CodeBlock& reader, Key name, Key own, JSValue* value)
{
    if (!(reader.flags & (CodeBlock::kHostScope | CodeBlock::kBuiltin))) {
        throwUninitialized(vm, name);
        return false;
    }
    *value = getProperty(vm, toJSValue(vm.global), own);
    return !value->isException();
}

/// A store to the lexical binding `name` of the global scope, whose attributes are `attrs`: false, with the error thrown,
/// before its declaration has run and for a `const`.
static bool lexicalWritable(VM& vm, Key name, std::uint8_t attrs)
{
    if (attrs & attr::kAccessor) {
        throwUninitialized(vm, name);
        return false;
    }
    if (!(attrs & attr::kWritable)) {
        vm.throwError(ErrorCode::TypeError, "Assignment to constant variable.");
        return false;
    }
    return true;
}

/// `Op::EnvHas` of null: whether the global scope has a binding of `name`, a lexical one or a property of the global
/// object (an exception when a proxy among its prototypes throws).
static bool globalHasBinding(VM& vm, Key name)
{
    return vm.globalVar(name) || hasProperty(vm, toJSValue(vm.global), name);
}

/// GlobalDeclarationInstantiation for one name of a script: `kind` 0 a lexical declaration, 1 a `var`, 2 a function.
static bool checkGlobal(VM& vm, Key name, unsigned kind)
{
    JSObject* g = vm.global;
    auto declared = [&] {
        vm.throwError(ErrorCode::SyntaxError, "Identifier '" + toUtf8(static_cast<StringCell*>(name)->text()) + "' has already been declared");
        return false;
    };
    const Key lex = vm.lexicalKeyOf(name);
    if (lex && g->findOwn(vm, lex) && (kind != 0 || !vm.ctx.options.redeclare))
        return declared();
    bi::PropDesc d;
    const int has = bi::objGetOwnProperty(vm, g, name, &d);
    if (has < 0)
        return false;
    if (kind == 0)
        return has && !d.configurable ? declared() : true;
    bool ok = true;
    if (!has) {
        const int ext = bi::objIsExtensible(vm, g);
        if (ext < 0)
            return false;
        ok = ext != 0;
    } else if (kind == 2 && !d.configurable) {
        ok = !d.isAccessor() && d.writable && d.enumerable;
    }
    if (!ok)
        vm.throwError(ErrorCode::TypeError, "Cannot declare global " + std::string(kind == 2 ? "function" : "variable") + " '" + toUtf8(static_cast<StringCell*>(name)->text()) + "'");
    return ok;
}

std::int32_t cachedOwnIndex(VM& vm, JSObject* o, Key key, std::uint8_t* attrs) noexcept
{
    if (cacheable(vm, o))
        return o->shapeOf(vm)->indexOf(key, attrs);
    if (!o->isDictionary(vm) || proxyOf(o) ||
        (o->cls() == ObjClass::Function && (static_cast<JSFunction*>(o)->flags & JSFunction::kLazyProps)))
        return -1;
    const Dictionary& d = *o->rare()->dict;
    const std::int32_t i = d.find(key);
    if (i < 0 || !o->cacheDictionary(vm))
        return -1;
    *attrs = d.entries[std::uint32_t(i)].attrs;
    return i;
}

void clearValidity(VM& vm, InlineCache& ic) noexcept
{
    if (ic.validity)
        vm.releaseValidity(ic.validity);
    ic.validity = nullptr;
    ic.holder = nullptr;
}

/// Whether `o` answers for a key without a property of its own (a string's characters, a typed array's numbers, an array's
/// length and elements): the receiver or a prototype that does cannot be part of a cached miss.
inline bool answersForKeys(JSObject* o) noexcept
{
    return o->cls() == ObjClass::TypedArray || o->cls() == ObjClass::String || hasElems(o);
}
/// Whether `o` can have `key` without a word of it in its shape. An array has its elements and its length so.
inline bool answersFor(VM& vm, JSObject* o, Key key) noexcept
{
    double numeric;
    const ObjClass c = o->cls();
    return answersForKeys(o) && ((c != ObjClass::Array && c != ObjClass::String && c != ObjClass::TypedArray) || key == vm.atoms.length ||
                                 canonicalNumericIndex(key, &numeric));
}
/// Whether `o` has `key`, an index or `length`, without a word of it in its shape: no property of a prototype is read through it.
/// (A typed array inherits its `length`. An array may have the shape of one whose prototype is some other object.)
inline bool hidesInherited(VM& vm, JSObject* o, Key key) noexcept
{
    if (!answersForKeys(o))
        return false;
    double numeric;
    if (key != vm.atoms.length)
        return canonicalNumericIndex(key, &numeric);
    const JSObject* p = o;
    while (p && o->cls() == ObjClass::TypedArray && p != vm.protos.typedArray)
        p = p->proto(vm);
    return !p || o->cls() != ObjClass::TypedArray;
}

/// A read found `key` as an own data property of `o`, or on a prototype: remember where.
bool learnRead(VM& vm, InlineCache& ic, JSObject* o, Key key)
{
    std::uint8_t attrs = 0;
    std::int32_t index = cachedOwnIndex(vm, o, key, &attrs);
    if (!cacheableKey(vm, o, key) && index < 0)
        return false;  // a dictionary: only what it holds itself (a key it adds would hide one inherited)
    if (index >= 0) {
        if (attrs & attr::kAccessor)
            return false;
        clearValidity(vm, ic);
        ic.shape = o->h.shape;
        ic.index = std::uint32_t(index);
        ic.next = 0;
        ic.aux = std::uint8_t(o->h.aux + 1u);
        return true;
    }
    if (hidesInherited(vm, o, key))
        return false;
    // A property of a prototype: the cache holds the holder and a cell that says the chain has not changed.
    for (JSObject* p = o->proto(vm); p; p = p->proto(vm)) {
        if (!cacheableKey(vm, p, key) || hidesInherited(vm, p, key))
            return false;
        index = p->shapeOf(vm)->indexOf(key, &attrs);
        if (index < 0)
            continue;
        if (attrs & attr::kAccessor)
            return false;
        ValidityCell* cell = vm.validityOf(o->proto(vm));
        vm.retainValidity(cell);
        clearValidity(vm, ic);
        ic.shape = o->h.shape;
        ic.holder = p;
        ic.index = std::uint32_t(index);
        ic.validity = cell;
        ic.next = 0;
        return true;
    }
    return false;
}

/// Put `entry` into the site's `PolyCache`, over the one of its shape or, when all four are taken, the oldest.
void placePoly(VM& vm, CodeBlock* code, InlineCache& ic, PolyEntry entry)
{
    if (!ic.pad) {
        code->poly.emplace_back();
        ic.pad = std::uint16_t(code->poly.size());
    }
    PolyCache& pc = code->poly[ic.pad - 1];
    std::uint8_t at = pc.n;
    for (std::uint8_t i = 0; i < pc.n; ++i)
        if (pc.e[i].shape == entry.shape)
            at = i;
    const bool known = at != pc.n;
    if (!known) {
        if (pc.n < 4) {
            ++pc.n;
        } else {
            at = pc.next;
            pc.next = std::uint8_t((pc.next + 1) & 3);
        }
    }
    if (known && pc.e[at].aux != entry.aux)
        entry.aux = 0;  // objects of this shape come with different inline slot counts
    if (pc.e[at].validity)
        vm.releaseValidity(pc.e[at].validity);
    pc.e[at] = entry;
}

/// A read of `key` on `o` found it nowhere: remember that for objects of this shape while the chain stays as it is. A prototype
/// that gains the key invalidates the chain (`invalidateChain`), and the receiver's shape fixes its own keys and its prototype.
bool learnAbsent(VM& vm, CodeBlock* code, InlineCache& ic, JSObject* o, Key key, bool numericKey)
{
    if (numericKey || !cacheableKey(vm, o, key))
        return false;
    for (JSObject* p = o; p; p = p->proto(vm)) {
        if (!cacheableKey(vm, p, key) || answersFor(vm, p, key))
            return false;
    }
    PolyEntry entry;
    entry.kind = PolyEntry::Absent;
    entry.shape = o->h.shape;
    if (JSObject* p = o->proto(vm)) {
        entry.validity = vm.validityOf(p);
        vm.retainValidity(entry.validity);
    }
    entry.aux = std::uint8_t(o->h.aux + 1u);
    placePoly(vm, code, ic, entry);
    return true;
}

/// The code of an accessor's function `f` (`PolyEntry::next`), 0 for a function of the host or none.
std::uint32_t accessorCode(JSValue f) noexcept
{
    if (!isFunction(f))
        return 0;
    const auto* fn = static_cast<const JSFunction*>(asObject(f));
    return (fn->flags & JSFunction::kNative) || !fn->code ? 0 : std::uint32_t(fn->code->uid);
}

/// Remember where a read of `key` on `o` finds it in the site's `PolyCache`: a data property or an accessor, own or inherited.
bool learnPoly(VM& vm, CodeBlock* code, InlineCache& ic, JSObject* o, Key key)
{
    if (!cacheableKey(vm, o, key) && !(o->isDictionary(vm) && o->cls() != ObjClass::TypedArray))
        return false;
    // A typed array answers a canonical numeric name itself, whatever its prototypes have.
    double numeric;
    const bool numericKey = canonicalNumericIndex(key, &numeric);
    if (numericKey && o->cls() == ObjClass::TypedArray)
        return false;
    PolyEntry entry;
    std::uint8_t attrs = 0;
    std::int32_t index = cachedOwnIndex(vm, o, key, &attrs);
    bool inherited = false;
    JSObject* holder = nullptr;
    if (index < 0) {
        if (!cacheableKey(vm, o, key) || hidesInherited(vm, o, key))
            return false;
        for (JSObject* p = o->proto(vm); p; p = p->proto(vm)) {
            if (!cacheableKey(vm, p, key) || hidesInherited(vm, p, key))
                return false;
            index = p->shapeOf(vm)->indexOf(key, &attrs);
            if (index >= 0) {
                holder = p;
                inherited = true;
                break;
            }
        }
        if (!inherited)
            return learnAbsent(vm, code, ic, o, key, numericKey);
    }
    entry.shape = o->h.shape;
    entry.index = std::uint32_t(index);
    entry.holder = holder;
    const bool accessor = (attrs & attr::kAccessor) != 0;
    entry.kind = inherited ? (accessor ? PolyEntry::ProtoAccessor : PolyEntry::ProtoData)
                           : (accessor ? PolyEntry::OwnAccessor : PolyEntry::OwnData);
    if (inherited) {
        entry.validity = vm.validityOf(o->proto(vm));
        vm.retainValidity(entry.validity);
    } else if (accessor) {
        entry.next = accessorCode(reinterpret_cast<const GetterSetter*>(o->slotAt(entry.index)->asCell())->getter);
    }
    entry.aux = std::uint8_t(o->h.aux + 1u);
    placePoly(vm, code, ic, entry);
    return true;
}

/// A read through the site's `PolyCache`: 1 with the value owned in `*out`, 0 when no entry applies, -1 on an exception (a getter
/// threw).
bool getterIs(const CodeBlock* code, std::uint16_t cacheId, JSValue v, JSValue want, bool set) noexcept
{
    if (cacheId == kNoCache || cacheId >= code->caches.size() || !isObject(v))
        return false;
    const InlineCache& ic = code->caches[cacheId];
    if (ic.shape || !ic.pad || ic.pad > code->poly.size())
        return false;
    const PolyCache& pc = code->poly[ic.pad - 1];
    const PolyEntry* const at = std::find_if(pc.e, pc.e + pc.n, [&](const PolyEntry& x) { return x.shape == asObject(v)->h.shape; });
    if (at == pc.e + pc.n)
        return false;
    const PolyEntry& e = *at;
    const bool own = e.kind == PolyEntry::OwnAccessor;
    if (!own && (e.kind != PolyEntry::ProtoAccessor || !e.validity || !e.validity->valid || !e.holder))
        return false;
    const JSValue slot = (own ? asObject(v) : e.holder)->slotAt(e.index)[0];
    const auto* gs = reinterpret_cast<const GetterSetter*>(slot.asCell());
    return (set ? gs->setter : gs->getter).bits == want.bits;
}

/// The value of the variable that `getter` gives and does nothing else (`CodeBlock::kGetsBox`), or that variable not set yet when
/// the getter has to run.
JSValue boxOfGetter(JSValue getter)
{
    if (!isFunction(getter))
        return JSValue::uninit();
    JSFunction* const f = static_cast<JSFunction*>(asObject(getter));
    CodeBlock* const c = (f->flags & JSFunction::kNative) ? nullptr : f->code;
    if (!c || f->nUpvals() != 1 || (c->flags & (CodeBlock::kLazy | CodeBlock::kProgram | CodeBlock::kGenerator | CodeBlock::kAsync)))
        return JSValue::uninit();
    const JSValue v = f->upvals()[0]->value;
    if ((c->flags & CodeBlock::kGetsBox) || v.isUninit())
        return v;
    const std::size_t n = c->code.size();
    std::size_t ret = 1;
    if (n < 2 || n > 5 || c->code[0].opcode() != Op::GetUpval)
        return JSValue::uninit();
    ret += c->code[1].opcode() == Op::CheckInit && c->code[1].a == c->code[0].a;
    if (ret >= n || c->code[ret].opcode() != Op::Ret || c->code[ret].a != c->code[0].a)
        return JSValue::uninit();
    // (What a call would have learned: the code that takes the getter in goes by it.)
    if (c->prof.empty())
        c->prof.assign(n + c->nparams + 2, 0);
    c->prof[0] |= profBit(v);
    c->flags |= CodeBlock::kGetsBox;
    return v;
}

int readPoly(VM& vm, CodeBlock* code, InlineCache& ic, JSObject* o, JSValue base, JSValue* out)
{
    if (!ic.pad)
        return 0;
    PolyCache& pc = code->poly[ic.pad - 1];
    for (std::uint8_t i = 0; i < pc.n; ++i) {
        const PolyEntry& e = pc.e[i];
        if (e.shape != o->h.shape)
            continue;
        if ((e.kind == PolyEntry::ProtoData || e.kind == PolyEntry::ProtoAccessor) && !e.validity->valid)
            continue;
        if (e.kind == PolyEntry::Absent) {
            if (e.validity && !e.validity->valid)
                continue;
            *out = JSValue::undefined();
            return 1;
        }
        const JSValue slot = (e.holder ? e.holder : o)->slotAt(e.index)[0];
        if (e.kind == PolyEntry::OwnData || e.kind == PolyEntry::ProtoData) {
            retain(slot);
            *out = slot;
            return 1;
        }
        const auto* gs = reinterpret_cast<const GetterSetter*>(slot.asCell());
        if (gs->getter.isUndefined()) {
            *out = JSValue::undefined();
            return 1;
        }
        // The getter may replace the property that holds it.
        const JSValue getter = gs->getter;
        if (const JSValue v = boxOfGetter(getter); !v.isUninit()) {
            retain(v);
            *out = v;
            return 1;
        }
        retain(getter);
        const JSValue r = vm.callHook(vm, getter, base, nullptr, 0, vm.callHookData);
        release(getter);
        if (r.isException())
            return -1;
        *out = r;
        return 1;
    }
    return 0;
}

/// The slow part of a cached property read once the site's one entry did not apply: the `PolyCache`, then learning (the first
/// shape goes into the inline cache itself, the others and accessors into the `PolyCache`). Same results as `readPoly`.
/// A data entry of the site's `PolyCache` for `shape` takes the place of its inline cache (which takes the entry's): what
/// compiled code reads from the cache as it runs is then the shape the site sees now.
void promotePoly(CodeBlock* code, InlineCache& ic, std::uint32_t shape) noexcept
{
    if (!ic.pad || ic.shape == shape || ic.next != 0)
        return;
    PolyCache& pc = code->poly[ic.pad - 1];
    for (std::uint8_t k = 0; k < pc.n; ++k) {
        PolyEntry& e = pc.e[k];
        if (e.shape != shape || (e.kind != PolyEntry::OwnData && e.kind != PolyEntry::ProtoData))
            continue;
        const PolyEntry was = e;
        if (ic.shape != 0) {
            e.shape = ic.shape;
            e.index = ic.index;
            e.holder = ic.holder;
            e.validity = ic.validity;
            e.kind = ic.holder ? PolyEntry::ProtoData : PolyEntry::OwnData;
            e.aux = ic.aux;
        } else {
            pc.e[k] = pc.e[pc.n - 1];
            pc.e[pc.n - 1] = PolyEntry{};
            --pc.n;
        }
        ic.shape = was.shape;
        ic.index = was.index;
        ic.holder = was.holder;
        ic.validity = was.validity;
        ic.aux = was.aux;
        return;
    }
}

int readCachedSlow(VM& vm, CodeBlock* code, InlineCache& ic, JSObject* o, JSValue base, Key key, JSValue* out)
{
    int r = readPoly(vm, code, ic, o, base, out);
    if (r == 1) {
        // A site that alternates between shapes would swap its entries at every read: the second entry takes the inline
        // cache's place only on its third hit (the count is in bits 1-2 of the flags).
        const unsigned seen = (ic.flags >> 1) & 3u;
        if (seen >= 2) {
            promotePoly(code, ic, o->h.shape);
            ic.flags = std::uint8_t(ic.flags & ~6u);
        } else {
            ic.flags = std::uint8_t(ic.flags + 2u);
        }
    }
    if (r)
        return r;
    if ((ic.shape == 0 || ic.shape == o->h.shape) && learnRead(vm, ic, o, key)) {
        const JSValue v = ic.holder ? *ic.holder->slotAt(ic.index) : *o->slotAt(ic.index);
        retain(v);
        *out = v;
        return 1;
    }
    if (learnPoly(vm, code, ic, o, key))
        return readPoly(vm, code, ic, o, base, out);
    return 0;
}

/// A by-name read through the site's `ElemCache`: the slot, or null. A slot that holds an accessor only for a caller that
/// calls its getter (`getter` set to true then).
inline JSValue* elemCached(CodeBlock* code, std::size_t at, JSObject* o, CellPtr key, bool* getter = nullptr) noexcept
{
    if (at >= code->elemSite.size() || !code->elemSite[at])
        return nullptr;
    const ElemCache* ways = &code->elemCaches[code->elemSite[at] - 1];
    for (std::uint32_t k = 0; k < ElemCache::kWays; ++k) {
        const ElemCache& ec = ways[k];
        if (ec.key == key && ec.shape == o->h.shape && (!ec.validity || ec.validity->valid)) {
            if (ec.getter && !getter)
                return nullptr;
            if (getter)
                *getter = ec.getter != 0;
            return (ec.holder ? ec.holder : o)->slotAt(ec.index);
        }
    }
    return nullptr;
}

/// As `learnRead`, for a property that is an accessor (own, or of a prototype while the chain holds).
bool learnGetter(VM& vm, InlineCache& ic, JSObject* o, Key key)
{
    std::uint8_t attrs = 0;
    std::int32_t index = cachedOwnIndex(vm, o, key, &attrs);
    if (index >= 0) {
        if (!(attrs & attr::kAccessor))
            return false;
        ic.shape = o->h.shape;
        ic.index = std::uint32_t(index);
        return true;
    }
    if (!cacheableKey(vm, o, key) || hidesInherited(vm, o, key))
        return false;
    for (JSObject* p = o->proto(vm); p; p = p->proto(vm)) {
        if (!cacheableKey(vm, p, key) || hidesInherited(vm, p, key))
            return false;
        index = p->shapeOf(vm)->indexOf(key, &attrs);
        if (index < 0)
            continue;
        if (!(attrs & attr::kAccessor))
            return false;
        ValidityCell* cell = vm.validityOf(o->proto(vm));
        vm.retainValidity(cell);
        ic.shape = o->h.shape;
        ic.holder = p;
        ic.index = std::uint32_t(index);
        ic.validity = cell;
        return true;
    }
    return false;
}

/// Remember where `o[key]` found its data property, for the site at instruction `at`: in the way its key maps to.
/// `found` (what a read or a store by `key` learned; its validity count goes with it) into one of a site's ways: the
/// way of this key and shape, else an empty one, else the one the key's address names.
void placeElem(VM& vm, ElemCache* ways, Key key, const InlineCache& found, bool getter)
{
    std::uint32_t way = (reinterpret_cast<std::uintptr_t>(key) >> 4) & (ElemCache::kWays - 1);
    bool placed = false;
    for (std::uint32_t k = 0; k < ElemCache::kWays && !placed; ++k)
        if (ways[k].key == key && ways[k].shape == found.shape) {
            way = k;
            placed = true;
        }
    for (std::uint32_t k = 0; k < ElemCache::kWays && !placed; ++k)
        if (!ways[k].key) {
            way = k;
            placed = true;
        }
    ElemCache& ec = ways[way];
    if (ec.key && ec.key != key)
        ++ways[0].misses;  // a way taken by another key: a site that goes through many gives up
    if (ec.validity)
        vm.releaseValidity(ec.validity);
    if (ec.key)
        detail::decRef(ec.key);
    detail::incRef(key);
    ec.key = key;
    ec.shape = found.shape;
    ec.index = found.index;
    ec.holder = found.holder;
    ec.validity = found.validity;
    ec.getter = getter;
    ec.next = found.next;
}

void learnElem(VM& vm, CodeBlock* code, std::size_t at, JSObject* o, Key key)
{
    if (code->elemSite.size() <= at)
        code->elemSite.assign(code->code.size(), 0);
    std::uint32_t& site = code->elemSite[at];
    if (!site) {
        site = std::uint32_t(code->elemCaches.size()) + 1;
        for (std::uint32_t k = 0; k < ElemCache::kWays; ++k)
            code->elemCaches.emplace_back();
    }
    ElemCache* ways = &code->elemCaches[site - 1];
    if (ways[0].misses >= 24)
        return;
    double numeric;
    if (o->cls() == ObjClass::TypedArray || o->cls() == ObjClass::String || canonicalNumericIndex(key, &numeric) ||
        (hasElems(o) && key == vm.atoms.length) || !cacheable(vm, o)) {
        ++ways[0].misses;
        return;
    }
    InlineCache found;
    bool getter = false;
    if (!learnRead(vm, found, o, key)) {
        if (!learnGetter(vm, found, o, key)) {
            ++ways[0].misses;
            return;
        }
        getter = true;
    }
    placeElem(vm, ways, key, found, getter);
}

/// Whether typed array `o` reads `length` from its cell: no names of its own, and `length` found on the way up as
/// %TypedArray%.prototype has it (`VM::typedLengthSlow`).
inline bool typedLengthPlain(VM& vm, const JSObject* o)
{
    const Shape* s = vm.shapeById(o->h.shape);
    if (s->count != 0 || s->isDictionary()) [[unlikely]]
        return false;
    if (vm.typedLengthKnown(s->proto)) [[likely]]
        return true;
    return vm.typedLengthSlow(s->proto);
}

/// A read of `key` on a string or a number, for a name its prototype `sp` has as an own data property (its methods):
/// through the site's cache, which then says what it says of an object of that shape, the prototype itself. The slot,
/// or null.
JSValue* primitiveMethodRead(VM& vm, JSObject* sp, InlineCache& ic, Key key)
{
    if (!sp || key == vm.atoms.length)
        return nullptr;
    if (ic.shape == sp->h.shape && !ic.holder && ic.next == 0 && ic.shape != 0)
        return sp->slotAt(ic.index);
    if (ic.shape != 0)
        return nullptr;  // the site is some other shape's: not for learning
    double numeric;
    std::uint8_t attrs = 0;
    if (canonicalNumericIndex(key, &numeric) || !cacheable(vm, sp))
        return nullptr;
    const std::int32_t index = sp->shapeOf(vm)->indexOf(key, &attrs);
    if (index < 0 || (attrs & attr::kAccessor))
        return nullptr;
    ic.shape = sp->h.shape;
    ic.index = std::uint32_t(index);
    ic.next = 0;
    ic.aux = std::uint8_t(sp->h.aux + 1u);
    return sp->slotAt(ic.index);
}

JSValue* stringMethodRead(VM& vm, InlineCache& ic, Key key)
{
    return primitiveMethodRead(vm, vm.protos.string, ic, key);
}

/// The slot a cached add stores into: one in place, or an out-of-line one (the buffer is made or grown to hold it).
/// `*slot = v` for a slot of `o`.
inline void storeSlot(JSObject*, JSValue* slot, JSValue v) noexcept
{
    *slot = v;
}
/// `*slot = v` for a new slot of `o`.
inline void storeNewSlot(JSObject*, JSValue* slot, JSValue v) noexcept
{
    *slot = v;
}
inline JSValue* roomForAdd(VM& vm, JSObject* o, std::uint32_t index)
{
    if (index >= o->h.aux)
        o->reserveSlot(vm, index);
    return o->slotAt(index);
}

/// `o.key = v` as the megamorphic store cache says: true when it did.
bool megaStore(VM& vm, JSObject* o, Key key, JSValue v)
{
    const MegaStore* const known = vm.storeOf(o->h.shape, key);
    if (!known)
        return false;
    const MegaStore& e = *known;
    if (e.next == 0) {
        storeSlot(o, o->slotAt(e.index), v);
        return true;
    }
    if ((e.validity && !e.validity->valid) || (o->h.flags & (cellflags::kIsProto | cellflags::kNotExtensible)))
        return false;
    const std::uint32_t next = e.next;
    storeNewSlot(o, roomForAdd(vm, o, e.index), v);
    o->h.shape = next;
    return true;
}

/// A store through the site's `PolyCache`, or the megamorphic cache of a site marked for it: true when an entry applied and
/// the store is done.
int storePoly(VM& vm, CodeBlock* code, const InlineCache& ic, JSObject* o, Key key, JSValue v)
{
    if (!ic.pad)
        return 0;
    if (ic.flags & InlineCache::kMegaSite)
        return megaStore(vm, o, key, v);
    const PolyCache& pc = code->poly[ic.pad - 1];
    for (std::uint8_t i = 0; i < pc.n; ++i) {
        const PolyEntry& e = pc.e[i];
        if (e.shape != o->h.shape)
            continue;
        if (e.kind == PolyEntry::Write) {
            storeSlot(o, o->slotAt(e.index), v);
            return 1;
        }
        if (e.kind == PolyEntry::Add && (!e.validity || e.validity->valid) &&
            !(o->h.flags & (cellflags::kIsProto | cellflags::kNotExtensible))) {
            storeNewSlot(o, roomForAdd(vm, o, e.index), v);
            o->h.shape = e.next;
            return 1;
        }
        if ((e.kind == PolyEntry::OwnAccessor || (e.kind == PolyEntry::ProtoAccessor && e.validity->valid))) {
            // A setter (`learnSetter`): called as `setProperty` would, with the object held while it runs.
            const auto* gs = reinterpret_cast<const GetterSetter*>((e.holder ? e.holder : o)->slotAt(e.index)->asCell());
            if (gs->setter.isUndefined())
                return 0;
            const JSValue setter = gs->setter;
            const JSValue self = toJSValue(o);
            retain(setter);
            retain(self);
            JSValue arg = v;
            const JSValue r = vm.callHook(vm, setter, self, &arg, 1, vm.callHookData);
            release(self);
            release(setter);
            if (r.isException())
                return -1;
            release(r);
            return 1;
        }
        return 0;
    }
    return 0;
}

/// A store whose key is an accessor where the store finds it (own, or on a prototype while the chain holds): its setter goes
/// into the site's `PolyCache`, as a read site's getter does. True when the store goes to an accessor, learned or not: what
/// the store does is then the setter's, and no write or add is learned from it.
bool learnSetter(VM& vm, CodeBlock* code, InlineCache& ic, JSObject* o, Key key)
{
    if (!cacheableKey(vm, o, key) || o->cls() == ObjClass::Global || vm.isGlobal(o))
        return false;
    double numeric;
    if (canonicalNumericIndex(key, &numeric))
        return false;
    std::uint8_t attrs = 0;
    std::int32_t index = cachedOwnIndex(vm, o, key, &attrs);
    JSObject* holder = nullptr;
    if (index < 0) {
        if (hidesInherited(vm, o, key))
            return false;
        for (JSObject* p = o->proto(vm); p; p = p->proto(vm)) {
            if (!cacheableKey(vm, p, key) || hidesInherited(vm, p, key))
                return false;
            index = p->shapeOf(vm)->indexOf(key, &attrs);
            if (index >= 0) {
                holder = p;
                break;
            }
        }
    }
    if (index < 0 || !(attrs & attr::kAccessor))
        return false;
    const auto* gs = reinterpret_cast<const GetterSetter*>((holder ? holder : o)->slotAt(std::uint32_t(index))->asCell());
    if (gs->setter.isUndefined())
        return true;
    PolyEntry entry;
    entry.shape = o->h.shape;
    entry.index = std::uint32_t(index);
    entry.holder = holder;
    entry.kind = holder ? PolyEntry::ProtoAccessor : PolyEntry::OwnAccessor;
    if (holder) {
        entry.validity = vm.validityOf(o->proto(vm));
        vm.retainValidity(entry.validity);
    } else {
        entry.next = accessorCode(gs->setter);
    }
    entry.aux = std::uint8_t(o->h.aux + 1u);
    placePoly(vm, code, ic, entry);
    return true;
}

/// The store entry of the site's `PolyCache` for objects of shape `shape` takes the place of its inline cache (which takes
/// the entry's): compiled code that reads the cache as it runs then finds the shape the site sees now.
void promoteStore(CodeBlock* code, InlineCache& ic, std::uint32_t shape) noexcept
{
    if (!ic.pad || ic.shape == shape || ic.holder)
        return;
    PolyCache& pc = code->poly[ic.pad - 1];
    for (std::uint8_t k = 0; k < pc.n; ++k) {
        PolyEntry& e = pc.e[k];
        if (e.shape != shape || (e.kind != PolyEntry::Write && e.kind != PolyEntry::Add))
            continue;
        const PolyEntry was = e;
        if (ic.shape != 0) {
            e = PolyEntry{};
            e.shape = ic.shape;
            e.index = ic.index;
            e.next = ic.next;
            e.validity = ic.validity;
            e.kind = ic.next ? PolyEntry::Add : PolyEntry::Write;
            e.aux = ic.aux;
        } else {
            pc.e[k] = pc.e[pc.n - 1];
            pc.e[pc.n - 1] = PolyEntry{};
            --pc.n;
        }
        ic.shape = was.shape;
        ic.index = was.index;
        ic.next = was.kind == PolyEntry::Add ? was.next : 0;
        ic.validity = was.validity;
        ic.aux = was.aux;
        return;
    }
}

/// A store to an own writable data property. A site whose inline cache holds another shape remembers it in its
/// `PolyCache` (when `code` is given).
void learnOwnWrite(VM& vm, InlineCache& ic, JSObject* o, Key key, CodeBlock* code = nullptr)
{
    // (The global object's and watched prototypes' writes are the runtime's: `slotWritten`. But for what is a mere field.)
    if (o->cls() == ObjClass::Global || vm.isGlobal(o))
        return;
    std::uint8_t attrs = 0;
    const std::int32_t index = cachedOwnIndex(vm, o, key, &attrs);
    if (index < 0 || !(attrs & attr::kWritable) || (attrs & attr::kAccessor))
        return;
    if (o->isProto())
        if (Rare* r = o->rare(); r && r->watched && r->ownShapes) {
            if (index >= 64 || !(r->fields >> index & 1))
                return;
            r->storedFields |= std::uint64_t(1) << index;
        }
    vm.slotReplaced(o->shapeOf(vm), std::uint32_t(index));
    if (code && ic.shape != 0 && ic.shape != o->h.shape) {
        PolyEntry e;
        e.kind = PolyEntry::Write;
        e.shape = o->h.shape;
        e.index = std::uint32_t(index);
        e.aux = std::uint8_t(o->h.aux + 1u);
        placePoly(vm, code, ic, e);
        return;
    }
    clearValidity(vm, ic);
    ic.shape = o->h.shape;
    ic.index = std::uint32_t(index);
    ic.next = 0;
    ic.aux = std::uint8_t(o->h.aux + 1u);
}

/// A store (or a literal's property) that added `key` to an object whose shape was `before`: remember the shape after.
/// A store that goes through the prototypes also holds the validity of the chain, since a setter or a read-only property
/// added to one of them would change what the store does.
void learnAdd(VM& vm, InlineCache& ic, JSObject* o, std::uint32_t before, Key key, bool throughChain, CodeBlock* code = nullptr)
{
    if (o->h.shape == before || !cacheable(vm, o) || o->isProto())
        return;
    Shape* now = o->shapeOf(vm);
    Shape* was = vm.shapeById(before);
    if (!was || now->parent != was || now->root != was->root || now->key != key || now->attrs != attr::kDefault)
        return;
    ValidityCell* cell = nullptr;
    if (throughChain) {
        if (JSObject* p = o->proto(vm)) {
            cell = vm.validityOf(p);
            vm.retainValidity(cell);
        }
    }
    if (code && ic.shape != 0 && ic.shape != before) {
        PolyEntry e;
        e.kind = PolyEntry::Add;
        e.shape = before;
        e.next = o->h.shape;
        e.index = was->count;
        e.validity = cell;
        placePoly(vm, code, ic, e);
        return;
    }
    clearValidity(vm, ic);
    ic.validity = cell;
    ic.shape = before;
    ic.next = o->h.shape;
    ic.index = was->count;
    ic.holder = nullptr;
}

/// A store of `key` to `o`, whose shape was `before`, is done: remember it, at the site while that has room for its shape,
/// else in the megamorphic cache, to which the site then goes at once.
void learnStore(VM& vm, CodeBlock* code, InlineCache& ic, JSObject* o, std::uint32_t before, Key key)
{
    bool mega = (ic.flags & InlineCache::kMegaSite) != 0;
    if (!mega && ic.pad && ic.shape != 0 && ic.shape != before) {
        const PolyCache& pc = code->poly[ic.pad - 1];
        mega = pc.n == 4;
        for (const PolyEntry& e : pc.e)
            mega = mega && e.shape != before && (e.kind == PolyEntry::Write || e.kind == PolyEntry::Add);
        mega = mega && vm.storeTable();
    }
    InlineCache found;
    InlineCache& to = mega ? found : ic;
    if (mega && o->isDictionary(vm))
        return;
    std::uint8_t attrs = attr::kDefault;
    if (mega && o->h.shape == before && cachedOwnIndex(vm, o, key, &attrs) >= 0 && attrs != attr::kDefault)
        return;  // (as in `megaFindPut`)
    if (o->h.shape == before)
        learnOwnWrite(vm, to, o, key, code);
    else
        learnAdd(vm, to, o, before, key, true, code);
    if (!mega)
        return;
    ic.flags |= InlineCache::kMegaSite;
    if (!found.shape)
        return;
    MegaStore& e = vm.storePlace(before, key);
    if (e.validity)
        vm.releaseValidity(e.validity);
    detail::incRef(key);
    if (e.key)
        detail::decRef(e.key);
    e = MegaStore{before, found.index, key, found.next, 0, found.validity};
}

/// A store by a computed key that is a symbol or a name (`this[kState] = v`), done from the site's `ElemCache` ways as
/// `jitPutProp` does a named store from its inline cache: a write to an own data property, or an add. True when a way
/// applied and the store is done.
inline bool elemStore(VM& vm, CodeBlock* code, std::size_t at, JSObject* o, CellPtr key, JSValue v)
{
    if (at >= code->elemSite.size() || !code->elemSite[at])
        return false;
    const ElemCache* ways = &code->elemCaches[code->elemSite[at] - 1];
    for (std::uint32_t k = 0; k < ElemCache::kWays; ++k) {
        const ElemCache& ec = ways[k];
        if (ec.key != key || ec.shape != o->h.shape)
            continue;
        if (ec.next == 0) {
            storeSlot(o, o->slotAt(ec.index), v);
            return true;
        }
        if ((!ec.validity || ec.validity->valid) && !(o->h.flags & (cellflags::kIsProto | cellflags::kNotExtensible))) {
            storeNewSlot(o, roomForAdd(vm, o, ec.index), v);
            o->h.shape = ec.next;
            return true;
        }
        return false;
    }
    return false;
}

/// Whether the site has met more keys and shapes than `elemStore` remembers, or what it cannot remember.
static bool elemStoreFull(const CodeBlock* code, std::size_t at)
{
    if (at >= code->elemSite.size() || !code->elemSite[at])
        return false;
    const ElemCache* ways = &code->elemCaches[code->elemSite[at] - 1];
    return ways[0].misses >= 24 || std::all_of(ways, ways + ElemCache::kWays, [](const ElemCache& ec) { return ec.key != nullptr; });
}

/// After a store by `key` to `o`, whose shape was `before`: remember it for `elemStore`.
void learnElemStore(VM& vm, CodeBlock* code, std::size_t at, JSObject* o, std::uint32_t before, Key key)
{
    if (code->elemSite.size() <= at)
        code->elemSite.assign(code->code.size(), 0);
    std::uint32_t& site = code->elemSite[at];
    if (!site) {
        site = std::uint32_t(code->elemCaches.size()) + 1;
        for (std::uint32_t k = 0; k < ElemCache::kWays; ++k)
            code->elemCaches.emplace_back();
    }
    ElemCache* ways = &code->elemCaches[site - 1];
    if (ways[0].misses >= 24)
        return;
    double numeric;
    InlineCache found;
    if (o->cls() != ObjClass::TypedArray && o->cls() != ObjClass::String && (!hasElems(o) || key->kind == detail::CellKind::Symbol) &&
        key != vm.atoms.symHasInstance && !canonicalNumericIndex(key, &numeric) && cacheable(vm, o)) {
        if (o->h.shape == before)
            learnOwnWrite(vm, found, o, key);
        else
            learnAdd(vm, found, o, before, key, true);
    }
    if (!found.shape) {
        ++ways[0].misses;
        return;
    }
    placeElem(vm, ways, key, found, false);
}

/// The array of what `src` iterates, for `f(...src)`: owned, or the exception sentinel.
JSValue spreadSource(VM& vm, JSValue src)
{
    if (typedIterationIntact(vm, src) && !isBigKind(static_cast<JSTypedArray*>(asObject(src))->kind))
        return toJSValue(numbersOf(vm, static_cast<JSTypedArray*>(asObject(src))));
    Handle out = Handle::adopt(toJSValue(vm.newArray(vm.protos.array)));
    auto* a = static_cast<JSArray*>(asObject(out.get()));
    if (bi::appendTable(vm, a, src))
        return out.take();
    const bool ok = bi::forEachIterated(vm, src, [&](JSValue v) {
        retain(v);
        a->append(vm, v);
        return bi::Step::Continue;
    });
    return ok ? out.take() : JSValue::exception();
}

/// Whether one of the first `n` elements of `list` is a hole: a spread reads it through the prototypes (`Get`), which may
/// run a getter, so the copy into the window (`spreadOverWindow`) leaves such a list to the iteration.
bool spreadHoles(const JSArray* list, std::uint32_t n) noexcept
{
    if (list->boxed() && list->packed >= n)
        return false;
    for (std::uint32_t i = 0; i < n; ++i)
        if (list->holeAt(i))
            return true;
    return false;
}

/// The characters of `s` from unit `at` on, each a string, at the end of `to`: a pair of surrogates is one. Gives the length.
static std::uint32_t appendCharacters(VM& vm, JSArray* to, StringCell* s, std::uint32_t at)
{
    const StringView text = s->text();
    to->reserve(vm, to->length + (s->length - std::min(at, s->length)));
    while (at < s->length) {
        // (Those `makeString` keeps, without its call.)
        if (to->boxed()) {
            std::uint32_t end = to->length;
            for (; at < text.size() && text[at] < 256 && !vm.smallStrings[text[at]].isUndefined(); ++at)
                retain(to->store[end++] = vm.smallStrings[text[at]]);
            to->length = end;
            if (at == s->length)
                break;
        }
        const std::uint32_t n = base::isHighSurrogate(text[at]) && at + 1 < s->length && base::isLowSurrogate(text[at + 1]) ? 2 : 1;
        to->append(vm, makeString(vm, text.substr(at, n)));
        at += n;
    }
    return at;
}

/// `[...src]` into the literal `to`: true when `src` is a string, or an array, a Map, a Set or an iterator of one that nobody
/// could see being iterated, copied at once.
bool spreadArray(VM& vm, JSArray* to, JSValue src)
{
    if (stringIterationIntact(vm, src)) {
        appendCharacters(vm, to, asString(src), 0);
        return true;
    }
    if (typedIterationIntact(vm, src) && !isBigKind(static_cast<JSTypedArray*>(asObject(src))->kind)) {
        auto* const t = static_cast<JSTypedArray*>(asObject(src));
        const std::uint32_t at = to->length;
        to->reserve(vm, at + t->length);
        typedValues(t, 0, t->length, to->store + at);
        to->length = at + t->length;
        if (to->packed == at)
            to->packed = to->length;
        return true;
    }
    if (!arrayIterationIntact(vm, src))
        return bi::appendTable(vm, to, src);
    auto* list = static_cast<JSArray*>(asObject(src));
    const std::uint32_t n = list->length;
    // (Not `appendRange`: the literal stays an array of values, as compiled code pushes the elements that follow.)
    const std::uint32_t at = to->length;
    to->reserve(vm, at + n);
    JSValue* const out = to->store + at;
    const JSValue* const in = list->store;
    if (list->nums()) {
        if (spreadHoles(list, n))
            return false;
        for (std::uint32_t i = 0; i < n; ++i)
            out[i] = list->get(i);
    } else {
        if (copyElements(out, in, n))
            return false;
    }
    to->length = at + n;
    if (to->packed == at)
        to->packed = at + list->firstCell();
    return true;
}

/// The elements of `list` (holes as undefined) over the registers from `window` on, where the list itself is the first of them.
void spreadOverWindow(VM& vm, JSValue* window, JSArray* list, std::uint32_t n)
{
    if (window + n > vm.argsHigh)
        vm.argsHigh = window + n;
    const JSValue keep = toJSValue(list);
    retain(keep);  // the first element's register is the list's own
    vm.fillStack(window + n + 1);
    for (std::uint32_t i = 0; i < n; ++i) {
        JSValue v = list->get(i);
        if (v.isHole())
            v = JSValue::undefined();
        retain(v);
        setReg(vm, window[i], v);
    }
    release(keep);
}

/// A call of a function bound to a target, a `this` and arguments is a call of the target with that `this` and those
/// arguments first: the bound function's place in the window is taken by them, as often as it is bound again, and the
/// call's own arguments move up past the bound ones (the window may reach past the frame's registers, as a spread call's
/// does). `new` and the rest go through the native, and so do more than 16 arguments in all or a window that would not fit.
template <bool Def>
void unwrapBound(VM& vm, JSValue* R, std::uint32_t base, std::uint32_t* argc) noexcept
{
    for (;;) {
        if (!isFunction(R[base]))
            return;
        auto* f = static_cast<JSFunction*>(asObject(R[base]));
        if (!(f->flags & JSFunction::kNative))
            return;
        Rare* r = f->rare();
        if (!r || !isFunction(r->boundTarget))
            return;
        vm.evalCode = nullptr;  // a bound `eval` called by the name `eval` is no direct eval
        const std::uint32_t k = r->boundArgs ? r->boundArgs->length : 0;
        const std::uint32_t n = *argc;
        if (k) {
            // Only for a script function at the end of the chain: a native one gets its arguments from `boundCall`.
            JSValue end = r->boundTarget;
            for (int depth = 0; depth < 64; ++depth) {
                auto* g = static_cast<JSFunction*>(asObject(end));
                if (!(g->flags & JSFunction::kNative))
                    break;
                Rare* gr = g->rare();
                if (!gr || !isFunction(gr->boundTarget))
                    return;
                end = gr->boundTarget;
            }
            if (static_cast<JSFunction*>(asObject(end))->flags & JSFunction::kNative)
                return;
            JSValue* const window = R + base + 2;
            if (n + k > 16 || window + n + k + 8 > vm.stackEnd)
                return;
            // A counted caller: the registers past its own hold undefined (a call that reaches past its end relies on
            // that), and a callee leaves the registers of its arguments as they are when it returns. The moved arguments
            // stay within the caller's registers, or the bound function is called as a native one (`boundCall`).
            if constexpr (!Def)
                if (window + n + k > R + (vm.frameTop - 1)->code->nregs)
                    return;
            vm.fillStack(window + n + k + 1);
            // The top k registers get the last k values; what they held goes (moved values are not counted twice).
            JSValue moved[16];
            for (std::uint32_t i = 0; i < n; ++i)
                moved[i] = window[i];
            const JSValue* bound = r->boundArgs->vals();
            if constexpr (!Def)
                for (std::uint32_t i = 0; i < k; ++i)
                    release(window[n + i]);
            for (std::uint32_t i = 0; i < n; ++i)
                window[k + i] = moved[i];
            for (std::uint32_t i = 0; i < k; ++i) {
                if constexpr (!Def)
                    retain(bound[i]);
                window[i] = bound[i];
            }
            *argc = n + k;
            if (vm.stackTop < window + n + k)
                vm.stackTop = window + n + k;
        }
        const JSValue target = r->boundTarget, thisValue = r->boundThis;
        // The bound function's place may hold its last count: all is read from it already, and counted first.
        if constexpr (Def) {
            R[base] = target;
            R[base + 1] = thisValue;
        } else {
            retain(target);
            retain(thisValue);
            const JSValue oldCallee = R[base], oldThis = R[base + 1];
            R[base] = target;
            R[base + 1] = thisValue;
            release(oldCallee);
            release(oldThis);
        }
    }
}

/// `f.call(thisArg, ...args)`, the callee `Function.prototype.call` and `f` (its `this`) a function: the window a register
/// up is the call of `f` with `thisArg` and `args`, and it is run as that (the registers below stay as they are).
bool unwrapCall(VM& vm, const JSValue* R, std::uint32_t* base, std::uint32_t* argc) noexcept
{
    if (*argc == 0 || !isFunction(R[*base]))
        return false;
    auto* f = static_cast<JSFunction*>(asObject(R[*base]));
    if (!(f->flags & JSFunction::kNative) || !f->rare() || f->rare()->native != vm.functionCallNative || !isFunction(R[*base + 1]))
        return false;
    *base += 1;
    *argc -= 1;
    return true;
}

/// The call's arguments, copied into an array for `arguments` and rest parameters.
/// What `kNeedsArgs` puts in the register after the parameters: the arguments object, or (`kRestOnly`) the rest parameter's array.
JSArray* captureArgumentsFor(VM& vm, const CodeBlock* c, const JSValue* args, std::uint32_t argc, JSValue callee);
JSArray* newArgumentsRoom(VM& vm, std::uint32_t room)
{
    JSArray* all = vm.newArray(vm.protos.arguments, 0, room);
    all->h.cls = std::uint8_t(ObjClass::Arguments);
    return all;
}

/// (Compiled code makes the same cells: `GraphEmit::argumentsFor`.) `callee`: with that as its one property, whose slot is in the
/// cell too, behind the elements.
JSArray* captureArguments(VM& vm, const JSValue* args, std::uint32_t argc, JSValue callee = JSValue::hole())
{
    if (argc > JSArray::kMostSmall - 4) {
        JSArray* all = newArgumentsRoom(vm, argc);
        all->fillFresh(args, argc);
        if (!callee.isHole())
            all->putOwn(vm, vm.atoms.callee, callee, attr::kWritable | attr::kConfigurable);
        return all;
    }
    const std::uint32_t places = std::max((argc + 1) & ~1u, 2u);
    const std::size_t bytes = JSArray::bytesFor(places);
    const std::uint32_t root = vm.rootShapeFor(vm.protos.arguments, 0)->id;
    auto* const all = static_cast<JSArray*>(vm.allocCell(bytes + (callee.isHole() ? 0 : sizeof(SlotsHeader) + 8), Kind::Object, ObjClass::Arguments, 0));
    all->h.shape = root;
    all->slots = nullptr;
    all->store = all->small;
    all->site = 0;
    all->capacity = places;
    all->fillFresh(args, argc);
    if (callee.isHole())
        return all;
    auto* const header = reinterpret_cast<SlotsHeader*>(reinterpret_cast<char*>(all) + bytes);
    header->rare = nullptr;
    header->capacity = 1;
    header->pad = 2;
    all->slots = reinterpret_cast<JSValue*>(header + 1);
    if (vm.argumentsCalleeShape) {
        // (The shape the first one got, as a store through a cache does.)
        all->slots[0] = callee;
        all->h.shape = vm.argumentsCalleeShape;
    } else {
        all->slots[0] = JSValue::undefined();
        all->putOwn(vm, vm.atoms.callee, callee, attr::kWritable | attr::kConfigurable);
        if (!all->isDictionary(vm))
            vm.argumentsCalleeShape = all->h.shape;
    }
    return all;
}

JSArray* captureArgumentsFor(VM& vm, const CodeBlock* c, const JSValue* args, std::uint32_t argc, JSValue callee)
{
    // (A function that is not sloppy, or has other than plain parameters, finds the accessor that throws on the prototype the
    // engine gives every arguments object.)
    if (!(c->flags & CodeBlock::kRestOnly))
        return captureArguments(vm, args, argc, (c->flags & CodeBlock::kArgsCallee) && isFunction(callee) ? callee : JSValue::hole());
    const std::uint32_t fixed = (c->flags & CodeBlock::kRestRegs) ? restFrom(c) : c->nparams;
    const std::uint32_t n = argc > fixed ? argc - fixed : 0;
    JSArray* const rest = n <= JSArray::kMostSmall ? smallArray(vm, 0, std::max(n, JSArray::kSmall)) : vm.newArray(vm.protos.array, 0, n);
    rest->fillFresh(args + fixed, n);
    return rest;
}

/// `RestList` (opcodes.def) for the frame `fr`: false with an exception.
bool restList(VM& vm, Frame* fr, const Ins* ins)
{
    JSValue* R = fr->R;
    const std::uint32_t fixed = restFrom(fr->code), lead = ins->c;
    JSValue& own = R[ins->a];
    if (!(fr->code->flags & CodeBlock::kRestOnly) || ins->c == CodeBlock::kRestItself) {
        if (fr->argc < fr->code->nparams) {
            setReg(vm, own, toJSValue(captureArgumentsFor(vm, fr->code, R + 1, fr->argc, toJSValue(fr->fn))));
            fr->argc = fr->code->nparams;
            vm.argsHigh = std::max(vm.argsHigh, &own + 1);  // (as an argument its caller lets go of)
        }
        copyReg(vm, R[ins->b], own);
        return true;
    }
    const bool plain = arrayIterationProtosIntact(vm);
    std::uint32_t n = 0;
    const JSValue* from = R + 1 + fixed;
    Handle made;
    if (fr->argc < fr->code->nparams) {
        n = fr->argc > fixed ? fr->argc - fixed : 0;
        if (!plain) {
            // What the program iterates is the rest parameter's one array: the frame has it from now on.
            JSArray* const rest = n <= JSArray::kMostSmall ? smallArray(vm, 0, std::max(n, JSArray::kSmall)) : vm.newArray(vm.protos.array, 0, n);
            rest->fillFresh(from, n);
            setReg(vm, own, toJSValue(rest));
            fr->argc = fr->code->nparams;
            vm.argsHigh = std::max(vm.argsHigh, &own + 1);  // (as an argument its caller lets go of)
        }
    }
    if (fr->argc >= fr->code->nparams) {
        auto* rest = static_cast<JSArray*>(asObject(own));
        if (!arrayIterationIntact(vm, own) || spreadHoles(rest, rest->length)) {
            made = Handle::adopt(spreadSource(vm, own));
            if (made.get().isException())
                return false;
            rest = static_cast<JSArray*>(asObject(made.get()));
        }
        JSArray* list = vm.newArray(vm.protos.array, 0, lead + rest->length);
        list->fillFresh(R + ins->b, lead);
        for (std::uint32_t i = 0; i < rest->length; ++i) {
            const JSValue v = rest->get(i);
            retain(v);
            list->append(vm, v);
        }
        setReg(vm, R[ins->b], toJSValue(list));
        return true;
    }
    JSArray* list = vm.newArray(vm.protos.array, 0, lead + n);
    list->fillFresh(R + ins->b, lead);
    for (std::uint32_t i = 0; i < n; ++i) {
        retain(from[i]);
        list->append(vm, from[i]);
    }
    setReg(vm, R[ins->b], toJSValue(list));
    return true;
}

/// What CreateDataPropertyOrThrow refuses (a class field or a computed class member defined on an object that cannot take
/// it): a non-configurable own property of that name, or no such property on an object that takes no new ones. Never
/// true of a fresh object literal. Throws the TypeError and answers true when refused.
bool initRefused(VM& vm, JSObject* o, Key key)
{
    if (proxyOf(o)) [[unlikely]]
        return false;
    std::uint8_t attrs = 0;
    const bool own = o->findOwn(vm, key, &attrs) != nullptr;
    if (own ? (attrs & attr::kConfigurable) != 0 : !(o->h.flags & cellflags::kNotExtensible))
        return false;
    vm.throwError(ErrorCode::TypeError, "Cannot define a property: the object is not extensible, or the property is not configurable");
    return true;
}

/// A private name is not added to an object that is not extensible: true with a TypeError then.
bool privateRefused(VM& vm, JSObject* target)
{
    const int extensible = bi::objIsExtensible(vm, target);
    if (extensible == 0)
        vm.throwError(ErrorCode::TypeError, "Cannot define a private name: the object is not extensible");
    return extensible <= 0;
}

/// The same for a value that a literal or a class field defines; a proxy defines it through its trap, and `*done` says so.
bool initRefused(VM& vm, JSObject* o, Key key, JSValue value, bool* done)
{
    *done = false;
    if (!proxyOf(o)) [[likely]]
        return initRefused(vm, o, key);
    *done = true;
    bi::PropDesc d;
    d.hasValue = d.hasWritable = d.hasEnumerable = d.hasConfigurable = true;
    d.writable = d.enumerable = d.configurable = true;
    d.value = Handle::retained(value);
    const int r = bi::objDefineOwnProperty(vm, o, key, d);
    if (r == 0)
        vm.throwError(ErrorCode::TypeError, "Cannot define a property: the proxy refused it");
    return r <= 0;
}

/// Bits of `JSArray::site` of an arguments object (`Op::ArgMap`): the elements mapped to parameters, and whether a value of a
/// mapping that ended is kept.
constexpr std::uint32_t kArgMapped = 0x7FFFFFFFu, kArgSaved = 0x80000000u;

/// A step of a walk by index over a typed array, or over an array that became sparse since the walk began (`makeSparse`): `*done` at or past
/// its `length`, else the element, owned (an exception when the read threw one).
static JSValue sparseStep(VM& vm, JSValue src, std::uint32_t index, bool* done)
{
    if (asObject(src)->cls() == ObjClass::TypedArray) {
        auto* const t = static_cast<JSTypedArray*>(asObject(src));
        *done = false;
        if (bi::typedArrayOutOfBounds(t))
            return vm.throwError(ErrorCode::TypeError, "the typed array's buffer is detached or too short for it");
        *done = index >= t->length;
        return *done ? JSValue::undefined() : typedGet(vm, t, index);
    }
    *done = index >= sparseLength(vm, asObject(src));
    if (*done)
        return JSValue::undefined();
    Key key = toPropertyKey(vm, JSValue::boxNumber(double(index)));
    const JSValue v = getProperty(vm, src, key);
    detail::decRef(key);
    return v;
}

constexpr bool isArgumentsClass(ObjClass c) noexcept { return c == ObjClass::Arguments || c == ObjClass::SlowArguments; }

/// What `Op::ArgMap` does: the first min(length, n) elements of the arguments object mapped.
void argMap(JSValue args, std::uint32_t n) noexcept
{
    if (!isObject(args) || asObject(args)->cls() != ObjClass::Arguments)
        return;
    auto* a = static_cast<JSArray*>(asObject(args));
    n = std::min<std::uint32_t>(std::min(n, a->length), 31);
    a->site = n ? (1u << n) - 1 : 0;
}

/// A mapped element that has attributes of its own is a hole, and a data property under the index as a name holds the
/// value (`demoteIndexElement`): that property's slot, or null.
JSValue* mappedNamedSlot(VM& vm, JSArray* a, std::uint32_t index) noexcept
{
    try {
        Key key = toPropertyKey(vm, JSValue::int32(std::int32_t(index)));
        std::uint8_t attrs = 0;
        JSValue* slot = key ? a->findOwn(vm, key, &attrs) : nullptr;
        if (key)
            detail::decRef(key);
        return slot && !(attrs & attr::kAccessor) ? slot : nullptr;
    } catch (...) {
        return nullptr;
    }
}

/// What `Op::ArgLoad` does: parameter `index`, whose own value is `own`, read through the arguments object `args`.
JSValue argLoad(VM& vm, JSValue args, std::uint32_t index, JSValue own) noexcept
{
    // (`SlowArguments`: no mapping left, but values kept of the ones that ended.)
    if (!isObject(args) || !isArgumentsClass(asObject(args)->cls()) || index > 30)
        return own;
    auto* a = static_cast<JSArray*>(asObject(args));
    if (a->site >> index & 1u) {
        const JSValue v = a->at(index);
        if (!v.isHole())
            return v;
        if (const JSValue* slot = mappedNamedSlot(vm, a, index))
            return *slot;
        a->site &= ~(1u << index);  // gone by a way that kept nothing (`shift`, `splice`): the parameter's own value
        return own;
    }
    JSValue kept;
    if ((a->site & kArgSaved) && vm.savedArgument(a, index, &kept))
        return kept;
    return own;
}

/// What `Op::ArgStore` does: parameter `index` stored with `value` (which its own place has already).
void argStore(VM& vm, JSValue args, std::uint32_t index, JSValue value)
{
    if (!isObject(args) || !isArgumentsClass(asObject(args)->cls()) || index > 30)
        return;
    auto* a = static_cast<JSArray*>(asObject(args));
    if (a->site >> index & 1u) {
        if (index < a->length && !a->holeAt(index)) {
            retain(value);
            a->setAt(vm, index, value);
            return;
        }
        if (JSValue* slot = index < a->length ? mappedNamedSlot(vm, a, index) : nullptr) {
            const JSValue old = *slot;
            retain(value);
            *slot = value;
            release(old);
            return;
        }
        a->site &= ~(1u << index);
    }
    if (a->site & kArgSaved)
        vm.forgetSavedArgument(a, index);
}

/// Add the own enumerable properties of `source` to `target`, as `{...source}` does.
bool copyOwnProperties(VM& vm, JSObject* target, JSValue source, JSArray* excluded)
{
    // A plain object (no proxy, no string) of data properties into an empty one: the slots and the names in one go
    // (`takeAllFrom` looks at the classes and the attributes itself).
    bool names = true;
    for (std::uint32_t i = 0; excluded && i < excluded->length; ++i) {
        const JSValue k = excluded->get(i);
        names = names && (isSymbol(k) || (isString(k) && asString(k)->interned));
    }
    if (names && isObject(source) && (target->takeAllFrom(vm, asObject(source), excluded) || (!excluded && target->mergeFrom(vm, asObject(source)))))
        return true;
    // What a rest element leaves out, as property keys: a name, a symbol, or a computed key of any other type.
    Vec<Handle> excludedKeys;
    for (std::uint32_t i = 0; excluded && i < excluded->length; ++i) {
        Handle prim = isObject(excluded->get(i)) ? Handle::adopt(toPrimitive(vm, excluded->get(i), true)) : Handle::retained(excluded->get(i));
        if (prim.get().isException())
            return false;
        Key key = toPropertyKey(vm, prim.get());
        if (!key)
            return false;
        excludedKeys.push_back(Handle::adopt(JSValue::cell(key)));
    }
    auto skip = [&](Key k) {
        for (const Handle& e : excludedKeys)
            if (e.get().asCell() == k)
                return true;
        return false;
    };
    auto put = [&](Key k, JSValue v) {
        if (skip(k))
            return;
        retain(v);
        target->putOwn(vm, k, v, attr::kDefault);
    };
    if (isObject(source) && asObject(source)->cls() == ObjClass::String)
        source = unwrapped(source, ObjClass::String);
    if (isObject(source)) {
        JSObject* o = asObject(source);
        // A proxy, or a property with a getter, has to be asked as the language asks: key by key, reading each value.
        bool plain = !proxyOf(o) && o->cls() != ObjClass::TypedArray;
        if (plain)
            o->forEachOwn(vm, [&](Key, std::uint8_t attrs, JSValue) {
                if (attrs & attr::kAccessor)
                    plain = false;
            });
        if (!plain) {
            // (A proxy is asked for the descriptor of a key only after the key is known not to be left out.)
            const bool traps = proxyOf(o) != nullptr;
            Vec<Handle> keys;
            bi::ownKeys(vm, o, true, true, !traps, keys);
            if (!vm.exception.isUndefined())
                return false;
            for (Handle& key : keys) {
                const Key k = static_cast<Key>(key.get().asCell());
                if (skip(k))
                    continue;
                if (traps) {
                    bi::PropDesc desc;
                    const int has = bi::objGetOwnProperty(vm, o, k, &desc);
                    if (has < 0)
                        return false;
                    if (!has || !desc.enumerable)
                        continue;
                }
                JSValue v = getProperty(vm, source, k);
                if (v.isException())
                    return false;
                if (!defineOwn(vm, target, k, v, attr::kDefault)) {
                    vm.throwError(ErrorCode::TypeError, "Cannot define property");
                    return false;
                }
            }
            return true;
        }
        if (hasElems(o)) {
            auto* a = static_cast<JSArray*>(o);
            for (std::uint32_t i = 0; i < a->length; ++i) {
                if (a->holeAt(i))
                    continue;
                Key k = toPropertyKey(vm, JSValue::boxNumber(double(i)));
                put(k, a->get(i));
                release(JSValue::cell(k));
            }
        }
        Vec<std::pair<Key, JSValue>> props;
        o->forEachOwn(vm, [&](Key k, std::uint8_t attrs, JSValue v) {
            if ((attrs & attr::kEnumerable) && !(attrs & attr::kAccessor))
                props.push_back({k, v});
        });
        for (auto& [k, v] : props)
            put(k, v);
    } else if (isString(source)) {
        const std::uint32_t n = asString(source)->length;
        for (std::uint32_t i = 0; i < n; ++i) {
            Key k = toPropertyKey(vm, JSValue::int32(std::int32_t(i)));
            JSValue ch = makeString(vm, asString(source)->text().substr(i, 1));
            if (!skip(k))
                target->putOwn(vm, k, ch, attr::kDefault);
            else
                release(ch);
            release(JSValue::cell(k));
        }
    }
    return true;
}

}  // namespace

// --------------------------------------------------------------- the loop ---

namespace {

/// A suspended generator: the registers of its frame, and where to go on.
struct GenState : NativeState
{
    /// `Returning`: suspended in a `finally` block that its `return` runs. Only its own code goes on from there: a step does not
    /// know the marker that block throws on (`isReturnMarker`).
    enum State : std::uint8_t { Start, Suspended, Returning, Running, Done };
    /// What a suspended frame keeps of its registers, in the same allocation as the state (`new (room) GenState`): `count`
    /// values, each of the register that `planSuspends` gives the slot where it resumes; before `GenStart`, of the first
    /// registers. A running generator of a deferred frame keeps them, with the counts its registers do not have.
    std::uint32_t count = 0;
    JSValue* regs() noexcept { return reinterpret_cast<JSValue*>(this + 1); }
    const JSValue* regs() const noexcept { return reinterpret_cast<const JSValue*>(this + 1); }
    // From the payload pool, its size in the 16 bytes before it (a plain `delete` is not told the registers' room).
    static void* operator new(std::size_t size, std::uint32_t registers)
    {
        const std::size_t bytes = 16 + size + std::size_t(registers) * sizeof(JSValue);
        char* block = PoolAlloc<char>().allocate(bytes);
        *reinterpret_cast<std::size_t*>(block) = bytes;
        return block + 16;
    }
    static void operator delete(void* p) noexcept
    {
        char* block = static_cast<char*>(p) - 16;
        PoolAlloc<char>().deallocate(block, *reinterpret_cast<std::size_t*>(block));
    }
    static void operator delete(void* p, std::uint32_t) noexcept { operator delete(p); }
    /// Keep the live registers `R` of the frame, which stops before instruction `pc` of `code`; the registers are undefined then.
    template <bool Def>
    void suspend(CodeBlock* code, JSValue* R, std::uint32_t pc) noexcept
    {
        const std::uint16_t* live = code->gen->liveAt(pc);
        const std::uint32_t n = code->suspendMax, had = count;
        JSValue* kept = regs();
        count = n;
        for (std::uint32_t k = 0; k < n; ++k) {
            const JSValue old = k < had ? kept[k] : JSValue::undefined();
            JSValue v = JSValue::undefined();
            if (live[k] != GenPlan::kDead) {
                v = R[live[k]];
                if constexpr (!Def)
                    R[live[k]] = JSValue::undefined();
            }
            kept[k] = v;
            if constexpr (Def) {
                if (v == old)
                    continue;
                retain(v);
            }
            release(old);
        }
        resumeCode = code;
        if constexpr (!Def)  // (a deferred frame's registers stay as they are)
            for (std::uint32_t r = 0; r < code->nregs; ++r) {
                const JSValue old = R[r];
                R[r] = JSValue::undefined();
                release(old);
            }
        pcIndex = pc;
    }
    /// The first values a new generator keeps: the `n` from `values`, for instruction `pc` where it goes on.
    void keep(const JSValue* values, std::uint32_t n, std::uint32_t pc) noexcept
    {
        for (std::uint32_t k = 0; k < n; ++k) {
            regs()[k] = values[k];
            retain(values[k]);
        }
        count = n;
        pcIndex = pc;
    }
    JSValue callee = JSValue::undefined();
    /// The code it runs, which `pcIndex` is an index in: the callee's, or the one a merged copy in the callee now was made
    /// from (`generatorCode` for the collector).
    CodeBlock* resumeCode = nullptr;
    // (These four in eight bytes: compiled code writes them at once, `Op::GenStop`.)
    alignas(8) std::uint32_t pcIndex = 0;
    std::uint16_t resumeDst = 0;
    State state = Start;
    bool delegating = false;  ///< suspended at a `yield*`: a resumption is handed to the inner iterator
    bool prologue = false;  ///< running the parameters and declarations, up to `GenStart`
    bool raw = false;         ///< what it yielded is an inner iterator result, to be given out as it is
    std::uint32_t room = 0;   ///< registers there is room for, where the state is in the generator's cell
    std::unique_ptr<bi::AsyncGenRequests> requests;  ///< an async generator's
    std::size_t cellBytes() const override { return sizeof(GenState) + 8u * std::size_t(room); }

    ~GenState() override { clear_(); }
    void values(Vec<JSValue>& out) const override
    {
        out.push_back(callee);
        out.insert(out.end(), regs(), regs() + count);
        if (requests)
            for (const bi::AsyncGenRequest& r : requests->queue) {
                out.push_back(r.value.get());
                out.push_back(r.promise.get());
            }
    }
    void clear(VM&) noexcept override
    {
        clear_();
        requests.reset();
    }
    /// The body has ended (requests may still wait).
    void clear_() noexcept
    {
        count = 0;
        callee = JSValue::undefined();
    }
};

using bi::iteratorStep;

/// Whether `v`, an exception, is what a generator's `return(v)` throws at the `yield` it waits in: a box of that value, which
/// no program can throw. `finally` blocks see it, and `catch` blocks do not.
bool isReturnMarker(JSValue v) noexcept
{
    return v.isCell() && kindOf(v.asCell()) == Kind::Box;
}

}  // namespace

const GenLayout& genLayout() noexcept
{
    static const GenLayout layout = [] {
        GenState g;
        auto at = [&](const void* field) { return std::int32_t(static_cast<const char*>(field) - reinterpret_cast<const char*>(&g)); };
        return GenLayout{at(&g.count), std::int32_t(sizeof(GenState)), at(&g.pcIndex), at(&g.resumeDst), at(&g.state),
                         at(&g.delegating), at(&g.raw), at(&g.callee), at(&g.resumeCode), at(&g.room), at(&g.requests), std::uint8_t(GenState::Start), std::uint8_t(GenState::Suspended),
                         std::uint8_t(GenState::Running), std::uint8_t(GenState::Done)};
    }();
    return layout;
}

namespace {

[[gnu::always_inline]] inline GenState* genStateOf(JSObject* o) noexcept
{
    Rare* r = o->rare();
    return static_cast<GenState*>(r && r->ext ? r->ext : o->embeddedState());
}

std::size_t generatorBytes(const CodeBlock* c) noexcept
{
    return JSObject::bytesFor(0) + sizeof(GenState) + 8u * std::size_t(c->suspendMax);
}

/// A generator object, owned, whose state keeps no registers yet.
JSValue newGenerator(VM& vm, JSFunction* f, CodeBlock* c, JSObject* proto)
{
    if (!c->suspendMax)
        opt::planSuspends(*c);
    const std::size_t bytes = generatorBytes(c);
    const ObjClass cls = (c->flags & CodeBlock::kAsyncGen) ? ObjClass::AsyncGenerator : ObjClass::Generator;
    if (bytes <= TraceHeap::kMaxSmall) {
        const std::uint32_t shape = vm.rootShapeIdFor(proto, c->generatorShape);
        auto* o = static_cast<JSObject*>(vm.allocCell(bytes, Kind::Object, cls, 0));
        o->h.shape = shape;
        o->slots = nullptr;
        auto* g = ::new (static_cast<void*>(o->embeddedState())) GenState();
        g->room = c->suspendMax;
        g->resumeCode = c;
        g->callee = toJSValue(f);
        retain(g->callee);
        return toJSValue(o);
    }
    Handle keep = Handle::adopt(toJSValue(vm.newObject(proto)));
    JSObject* o = asObject(keep.get());
    Rare& r = o->rareOf(vm);
    auto* g = new (c->suspendMax) GenState();
    o->h.cls = std::uint8_t(cls);
    r.ext = g;
    g->room = c->suspendMax;
    g->resumeCode = c;
    g->callee = toJSValue(f);
    retain(g->callee);
    return keep.take();
}

}  // namespace

CodeBlock* generatorCode(JSObject* generator) noexcept { return genStateOf(generator)->resumeCode; }

std::unique_ptr<bi::AsyncGenRequests>* bi::asyncGenRequestsOf(JSValue v) noexcept
{
    return isObject(v) && asObject(v)->cls() == ObjClass::AsyncGenerator ? &genStateOf(asObject(v))->requests : nullptr;
}

bool bi::generatorRuns(JSValue v) noexcept { return genStateOf(asObject(v))->state == GenState::Running; }

bool awaitsResult(const Ins* next, std::uint32_t dst) noexcept
{
    // (A variable that holds the promise is read again.)
    if (next->opcode() == Op::JNotAwaited)
        return next->a == dst && next->b;
    return next->opcode() == Op::Await && next->b == dst && (next->a == dst || next->c);
}

/// Whether the top frame was called by the one below it, which awaits its result next.
static bool callerAwaits(const VM& vm) noexcept
{
    const Frame* fr = vm.frameTop - 1;
    if (fr == vm.frameBase || !fr[-1].pc || fr[-1].pc == fr[-1].code->code.data())
        return false;
    // (The registers of a frame that a native made lie elsewhere.)
    const Ins* call = fr[-1].pc - 1;
    return call->opcode() == Op::Call && fr->R == fr[-1].R + call->b + 1 && awaitsResult(fr[-1].pc, call->a);
}

/// What `AsyncRet` and `AsyncFail` give for `result`, owned.
static JSValue asyncEnd(VM& vm, const Ins& in, JSValue result)
{
    if (in.opcode() == Op::AsyncFail) {
        vm.exception = result;
        vm.exceptionCode = ErrorCode::Exception;
        retain(result);
        return bi::asyncStarted(vm, JSValue::undefined(), JSValue::exception());
    }
    retain(result);
    const bool awaited = in.c == 2 ? callerAwaits(vm) : in.c != 0;
    return awaited && bi::fulfillsAsItIs(vm, result) ? result : bi::asyncStarted(vm, JSValue::undefined(), result);
}

void generatorImage(CodeBlock* code, std::uint32_t count, std::uint32_t pc, std::uint64_t words[kGenStateWords])
{
    static_assert(sizeof(GenState) == 8 * kGenStateWords, "a generator's state in words");
    alignas(GenState) unsigned char buffer[sizeof(GenState)] = {};
    auto* g = ::new (static_cast<void*>(buffer)) GenState();
    g->room = code->suspendMax;
    g->resumeCode = code;
    g->pcIndex = pc;
    g->count = count;
    std::memcpy(words, buffer, sizeof buffer);
    g->count = 0;
    g->~GenState();
}

/// `GenNew` and `AsyncStop`.
static JSValue startStopped(VM& vm, const CodeBlock* code, const JSValue* R, const Ins& in)
{
    const auto key = std::uint64_t(code->consts[in.c].asNumber());
    CodeBlock* of = vm.codeByUid(key / 4096);
    return (in.opcode() == Op::GenNew ? generatorStarted : asyncStopped)(vm, R + in.a, in.b, of, key % 4096);
}

void jitAsyncEnter(VM* vm) noexcept
{
    if (callerAwaits(*vm))
        vm->jobFrame = vm->frameTop - 1;
}

bool resultAwaited(const VM& vm, const JSValue* args) noexcept
{
    if (vm.frameTop == vm.frameBase)
        return false;
    const Frame* fr = vm.frameTop - 1;
    if (!fr->pc || fr->pc == fr->code->code.data())
        return false;
    // (The arguments of a call that another native makes lie elsewhere.)
    const Ins* call = fr->pc - 1;
    return call->opcode() == Op::Call && args == fr->R + call->b + 2 && awaitsResult(fr->pc, call->a);
}

namespace {

/// An `await` that goes on at once: a job resumed the frame `fr` with no frame under it, no other job waits, and what it
/// awaits needs nothing of the program's to be fulfilled (`awaitedAtOnce`). The job that would resume the frame would be
/// the next to run, with nothing between that the program could see, so the value goes to its register here.
bool awaitedHere(VM& vm, const Frame* fr, JSValue awaited, JSValue* result)
{
    return fr == vm.jobFrame && vm.jobs.empty() && !vm.asyncContextUsed && bi::awaitedAtOnce(vm, awaited, result);
}

template <bool Def>
bool awaitInPlace(VM& vm, Frame* fr, const Ins* ins)
{
    JSValue v;
    if (!awaitedHere(vm, fr, fr->R[ins->b], &v))
        return false;
    copyReg<Def>(fr->R[ins->a], v);
    return true;
}

/// `yield` and `await`: the frame `fr` stops after `ins`, and what it yields (owned) goes to whoever resumed it.
template <bool Def>
JSValue suspendFrame(VM& vm, Frame* fr, const Ins* ins)
{
    vm.suspendedOnAwait = ins->opcode() == Op::Await;
    if (fr->gen.isUndefined())
        fr->gen = vm.becameGenerator = newGenerator(vm, fr->fn, fr->code, vm.protos.generator);
    GenState* g = genStateOf(asObject(fr->gen));
    g->delegating = ins->opcode() == Op::YieldDelegate;
    // (`DelegateCall` said what it got; an async generator's `yield*` yields the value, not the inner result.)
    g->raw = g->delegating && ins->c == 0 && fr->R[ins->a + 1].bits == JSValue::int32(2).bits;
    const JSValue out = fr->R[ins->b];
    retain(out);
    g->resumeDst = ins->a;
    g->state = GenState::Suspended;
    g->suspend<Def>(fr->code, fr->R, std::uint32_t(ins + 1 - fr->code->code.data()));
    --vm.frameTop;
    return out;
}

/// Whether `o` is a generator whose `Symbol.iterator`, `next` and `return` are the language's own, as made.
bool generatorPristine(VM& vm, JSObject* o)
{
    JSObject* gp = vm.protos.generator;
    auto& e = vm.pristineGenerators[o->h.shape % std::size(vm.pristineGenerators)];
    if (o->cls() == ObjClass::Generator && vm.generatorEpoch == vm.globalEpoch && e.shape == o->h.shape && e.proto->h.shape == e.protoShape)
        return true;
    auto bare = [&](JSObject* x) {
        const Shape* shape = x->shapeOf(vm);
        return !shape->isDictionary() && shape->count == 0;
    };
    if (o->cls() != ObjClass::Generator || !gp || !bare(o))
        return false;
    JSObject* p = o->proto(vm);
    if (p != gp && (!p || !bare(p) || p->cls() != ObjClass::Plain || proxyOf(p) || p->proto(vm) != gp))
        return false;
    auto found = [&] {
        e = {o->h.shape, p->h.shape, p};
        return true;
    };
    if (vm.generatorEpoch == vm.globalEpoch)
        return found();
    JSObject* ip = gp->proto(vm);
    std::uint8_t attrs = 0;
    const JSValue* slot = gp->findOwn(vm, vm.atoms.next, &attrs);
    if (!ip || !slot || (attrs & attr::kAccessor) || slot->bits != vm.origGeneratorNext.bits || gp->findOwn(vm, vm.atoms.symIterator))
        return false;
    slot = gp->findOwn(vm, vm.atoms.return_, &attrs);
    if (!slot || (attrs & attr::kAccessor) || slot->bits != vm.origGeneratorReturn.bits)
        return false;
    slot = ip->findOwn(vm, vm.atoms.symIterator, &attrs);
    if (!slot || (attrs & attr::kAccessor) || slot->bits != vm.origIteratorSelf.bits)
        return false;
    if (vm.watchMethod(gp, gp) && vm.watchMethod(ip, ip)) {
        vm.generatorEpoch = vm.globalEpoch;
        for (auto& old : vm.pristineGenerators)
            old = {};
        return found();
    }
    return true;
}

bool closeIterator(VM& vm, JSValue iterator);

/// `o.return()` for a generator as made, with no frame, where what is left of its body is known: nothing, or closing what one
/// `for…of` walks. 1 done, 0 not that case (nothing done), -1 an exception is pending.
int closeGenerator(VM& vm, JSObject* o)
{
    if (!generatorPristine(vm, o) || nativeStackLow())
        return 0;
    GenState* g = genStateOf(o);
    if (g->state == GenState::Done)
        return 1;
    JSValue inner = JSValue::undefined();
    if (g->state == GenState::Suspended) {
        const CodeBlock* c = g->resumeCode;
        if (g->delegating || !g->pcIndex || otherRealm(vm, static_cast<JSFunction*>(asObject(g->callee))))
            return 0;
        // (As the unwinding does: the first that covers the instruction, a `catch` clause not.)
        auto around = [&](std::uint32_t at, bool any) -> const Handler* {
            for (const Handler& h : c->handlers)
                if (at >= h.start && at < h.end && (any || !h.isCatch))
                    return &h;
            return nullptr;
        };
        if (const Handler* h = around(g->pcIndex - 1, false)) {
            const Ins& close = c->code[h->target];
            if (close.opcode() != Op::IterClose || close.b || c->code[h->target + 1].opcode() != Op::Throw ||
                c->code[h->target + 1].a != h->reg || around(h->target, true) || around(h->target + 1, true))
                return 0;
            JSValue it = JSValue::hole(), state = JSValue::hole();
            const std::uint16_t* live = c->gen->liveAt(g->pcIndex);
            for (std::uint32_t k = 0; k < g->count; ++k) {
                if (live[k] == close.a)
                    it = g->regs()[k];
                else if (live[k] == close.a + 1u)
                    state = g->regs()[k];
            }
            if (it.isHole() || state.isHole() || bi::walksTable(it, state))
                return 0;
            if (isFunction(state) || state == vm.noNext)
                inner = it;
        }
    } else if (g->state != GenState::Start) {
        return 0;
    }
    bool ok = true;
    if (!inner.isUndefined()) {
        const Handle keep = Handle::retained(inner), self = Handle::retained(toJSValue(o));
        g->state = GenState::Running;
        ok = closeIterator(vm, inner);
    }
    g->state = GenState::Done;
    g->clear_();
    return ok ? 1 : -1;
}

/// IteratorClose at an end that is no exception: false with one pending.
bool closeIterator(VM& vm, JSValue iterator)
{
    if (isObject(iterator) && asObject(iterator)->cls() == ObjClass::Generator)
        if (const int closed = closeGenerator(vm, asObject(iterator)))
            return closed > 0;
    const JSValue f = getProperty(vm, iterator, vm.atoms.return_);
    if (f.isException())
        return false;
    const Handle keep = Handle::adopt(f);
    if (f.isNullish())
        return true;
    if (!isFunction(f)) {
        vm.throwError(ErrorCode::TypeError, "iterator.return is not a function");
        return false;
    }
    const JSValue r = vm.call(f, iterator, nullptr, 0);
    if (r.isException())
        return false;
    const bool object = isObject(r);
    release(r);
    if (!object)
        vm.throwError(ErrorCode::TypeError, "iterator.return() did not return an object");
    return object;
}

/// Whether `o` is an async generator whose `Symbol.asyncIterator` and `next` are the language's own, as made.
bool asyncGeneratorPristine(VM& vm, JSObject* o)
{
    JSObject* agp = vm.protos.asyncGenerator;
    auto bare = [&](JSObject* x) {
        const Shape* shape = x->shapeOf(vm);
        return !shape->isDictionary() && shape->count == 0;
    };
    if (o->cls() != ObjClass::AsyncGenerator || !agp || !bare(o))
        return false;
    JSObject* p = o->proto(vm);
    if (p != agp && (!p || !bare(p) || p->cls() != ObjClass::Plain || proxyOf(p) || p->proto(vm) != agp))
        return false;
    if (vm.asyncGeneratorEpoch == vm.globalEpoch)
        return true;
    JSObject* ip = agp->proto(vm);
    std::uint8_t attrs = 0;
    const JSValue* slot = agp->findOwn(vm, vm.atoms.next, &attrs);
    if (!ip || !slot || (attrs & attr::kAccessor) || slot->bits != vm.origAsyncGenNext.bits ||
        agp->findOwn(vm, vm.atoms.symAsyncIterator))
        return false;
    slot = ip->findOwn(vm, vm.atoms.symAsyncIterator, &attrs);
    if (!slot || (attrs & attr::kAccessor) || slot->bits != vm.origAsyncIteratorSelf.bits)
        return false;
    if (vm.watchMethod(agp, agp) && vm.watchMethod(ip, ip))
        vm.asyncGeneratorEpoch = vm.globalEpoch;
    return true;
}

/// Whether the registers of an iteration are the walk of a Map (`bi::tableWalk`) or a native iterator of `[key, value]`
/// pairs with its own `next`, which `IterPair` steps without making them (arrays iterate as made).
bool pairIterator(VM& vm, JSValue iterator, JSValue next) noexcept
{
    if (bi::walksTable(iterator, next))
        return asObject(iterator)->cls() == ObjClass::Map && next.asNumber() >= 0 && arrayIterationProtosIntact(vm);
    if (!isFunction(next) || !isObject(iterator) || asObject(iterator)->cls() != ObjClass::Iterator)
        return false;
    bi::IteratorState* st = bi::iteratorStateOf(asObject(iterator));
    if (!st || st->how < bi::IteratorState::kTablePairs || next.bits != vm.origNativeNext[st->family].bits)
        return false;
    return arrayIterationProtosIntact(vm);
}

/// `IterPair`: false with an exception pending.
bool iterPair(VM& vm, JSValue* R, const Ins& in)
{
    JSValue first = JSValue::undefined(), second = JSValue::undefined();
    int r;
    if (R[in.b + 1u].isNumber()) {
        r = bi::tableWalkPair(R[in.b], &R[in.b + 1u], &first, &second);
        if (!r)
            R[in.b + 1u] = JSValue::undefined();
    } else {
        r = bi::iteratorStateOf(asObject(R[in.b]))->stepPair(vm, &first, &second);
    }
    if (r < 0)
        return false;
    setReg(vm, R[in.a], r ? first : JSValue::hole());
    setReg(vm, R[in.a + 1], second);
    return true;
}

/// GetIterator(src): the iterator and its `next`, owned; false with an exception pending.
/// The `next` an iterator opcode keeps beside its iterator: one that cannot be called is kept as `noNext` (a cell
/// that is no function), so that the iterator, not yet finished, is still closed; a step then throws (`nextMissing`).
static JSValue keptNext(VM& vm, JSValue next) noexcept
{
    if (isFunction(next))
        return next;
    release(next);
    retain(vm.noNext);
    return vm.noNext;
}

/// (The caller clears the register first: the iterator then counts as finished, and nothing closes it.)
static bool nextMissing(VM& vm, JSValue next)
{
    if (next != vm.noNext)
        return false;
    vm.throwError(ErrorCode::TypeError, "iterator.next is not a function");
    return true;
}

/// The rest of it with the `Symbol.iterator` method read.
static bool iteratorBy(VM& vm, JSValue src, JSValue method, JSValue* iterator, JSValue* next);

bool iteratorOf(VM& vm, JSValue src, JSValue* iterator, JSValue* next)
{
    if (src.isNullish()) {
        vm.throwError(ErrorCode::TypeError, describe(vm, src) + " is not iterable");
        return false;
    }
    if (isObject(src) && generatorPristine(vm, asObject(src))) {
        retain(src);
        *iterator = src;
        *next = vm.origGeneratorNext;
        retain(*next);
        return true;
    }
    if (isObject(src) && bi::tableIterate(vm, src, iterator, next))
        return true;
    if (isObject(src) && bi::nativeIterates(vm, asObject(src))) {
        retain(src);
        *iterator = src;
        *next = vm.origNativeNext[bi::iteratorStateOf(asObject(src))->family];
        retain(*next);
        return true;
    }
    const JSValue method = getPropertyMega(vm, src, vm.atoms.symIterator);
    return !method.isException() && iteratorBy(vm, src, method, iterator, next);
}

bool iteratorBy(VM& vm, JSValue src, JSValue method, JSValue* iterator, JSValue* next)
{
    if (!isFunction(method)) {
        release(method);
        vm.throwError(ErrorCode::TypeError, describe(vm, src) + " is not iterable");
        return false;
    }
    JSValue it = vm.call(method, src, nullptr, 0);
    release(method);
    if (it.isException())
        return false;
    if (!isObject(it)) {
        release(it);
        vm.throwError(ErrorCode::TypeError, "Result of the Symbol.iterator method is not an object");
        return false;
    }
    JSValue n = getPropertyMega(vm, it, vm.atoms.next);
    if (n.isException()) {
        release(it);
        return false;
    }
    *iterator = it;
    *next = n;
    return true;
}

/// `IterBegin`: false with an exception pending.
static bool iterBegin(VM& vm, JSValue* R, const Ins& in)
{
    JSValue iterator = R[in.b], next = R[in.b + 1u];
    if (in.c != 1 && !iteratorBy(vm, next, iterator, &iterator, &next))
        return false;
    R[in.a] = iterator;
    R[in.a + 1u] = in.c == 2 ? next : keptNext(vm, next);
    return true;
}

/// `GenAt` to `GenFn`, of a deferred frame: its registers hold no counts, the generator's slots do.
void genOp(JSValue* R, const Ins& in)
{
    const Op op = in.opcode();
    const bool reads = op == Op::GenAt || op == Op::GenGet || op == Op::GenFn;
    GenState* g = genStateOf(asObject(R[reads ? in.b : in.a]));
    switch (op) {
    case Op::GenAt: R[in.a] = JSValue::int32(std::int32_t(g->pcIndex)); break;
    case Op::GenGet: R[in.a] = g->regs()[in.c]; break;
    case Op::GenFn: R[in.a] = g->callee; break;
    case Op::GenPut: g->regs()[in.b] = R[in.c]; break;
    case Op::GenRun: g->state = GenState::Running; break;
    case Op::GenRaw: g->raw = R[in.b].bits == JSValue::int32(2).bits; break;
    case Op::GenStop:
        g->pcIndex = in.b;
        g->resumeDst = in.c & 0x7FFF;
        g->delegating = (in.c & 0x8000) != 0;
        g->state = GenState::Suspended;
        break;
    default:
        g->state = GenState::Done;
        g->clear_();
        break;
    }
}

/// What a `yield*` got from an inner iterator, `res` (owned): 2 and that object as it is, or 1 and its value when it says it is
/// done. -1 for an exception.
int delegated(VM& vm, JSValue res, JSValue* out)
{
    Handle result = Handle::adopt(res);
    if (!isObject(res)) {
        vm.throwError(ErrorCode::TypeError, "Iterator result " + describe(vm, res) + " is not an object");
        return -1;
    }
    const JSValue done = getProperty(vm, res, vm.atoms.done);
    if (done.isException())
        return -1;
    const bool last = toBoolean(done);
    release(done);
    *out = last ? getProperty(vm, res, vm.atoms.value) : result.take();
    return out->isException() ? -1 : last ? 1 : 2;
}

/// `GenStep`, and `DelegateCall` for a `next`: false for an exception.
bool genStepOp(VM& vm, JSValue* R, const Ins& in)
{
    const JSValue iterator = R[in.b], nextFn = R[in.b + 1];
    JSValue sent = R[in.c], out;
    int what = 0;
    if (!isFunction(nextFn)) {
        vm.throwError(ErrorCode::TypeError, describe(vm, nextFn) + " is not a function");
        return false;
    }
    if (nextFn.bits == vm.origGeneratorNext.bits && isObject(iterator) && asObject(iterator)->cls() == ObjClass::Generator) {
        JSValue raw = JSValue::undefined();
        bool done = false;
        if (!vm.resumeRaw(iterator, 0, sent, &out, &done, &raw))
            return false;
        what = isObject(raw) ? delegated(vm, raw, &out) : done ? 1 : 0;
    } else if (const bi::IteratorState* const state = isObject(iterator) && asObject(iterator)->cls() == ObjClass::Iterator ? bi::iteratorStateOf(asObject(iterator)) : nullptr;
               state && nextFn.bits == vm.origNativeNext[state->family].bits) {
        // An iterator of an array, a string or a table: its step, without the result object, which nobody else sees.
        const int step = bi::iteratorStep(vm, iterator, nextFn, &out);
        if (step == 0)
            out = JSValue::undefined();
        what = step < 0 ? -1 : step == 0 ? 1 : 0;
    } else {
        const JSValue res = vm.call(nextFn, iterator, &sent, 1);
        if (res.isException())
            return false;
        what = delegated(vm, res, &out);
    }
    if (what < 0)
        return false;
    setReg(vm, R[in.a], out);
    R[in.c + 1] = JSValue::int32(what);
    return true;
}

bool yielded(VM& vm, GenState* g, JSValue result, bool finished, JSValue* out, bool* done, JSValue* rawResult);

/// `AsyncGenNext`: false for an exception.
bool asyncGenNextOp(VM& vm, Frame* fr, const Ins& in)
{
    JSValue* R = fr->R;
    int what = 2;
    if (fr == vm.jobFrame && R[in.b + 1].bits == vm.origAsyncGenNext.bits) {
        JSValue out = JSValue::undefined();
        what = bi::asyncGenNextHere(vm, R[in.b], &out);
        if (what < 0)
            return false;
        setReg(vm, R[in.a], out);
    }
    setReg(vm, R[in.c], JSValue::int32(what));
    return true;
}

int delegateCall(VM& vm, Frame* fr, const Ins* ins)
{
    JSValue* R = fr->R;
    // One step of `yield*`: what the generator was resumed with goes to the inner iterator's next, throw or return.
    // In an async generator the results are promises, awaited by the code that follows.
    const bool asyncDelegate = ins->opcode() == Op::DelegateCallAsync;
    const JSValue iterator = R[ins->b], nextFn = R[ins->b + 1];
    const int mode = R[ins->c + 1].asInt32();
    JSValue sent = R[ins->c];
    JSValue res;
    if (mode == 0) {
        if (!asyncDelegate)
            return genStepOp(vm, R, *ins);
        if (!isFunction(nextFn)) {
            vm.throwError(ErrorCode::TypeError, describe(vm, nextFn) + " is not a function");
            return 0;
        }
        if (nextFn.bits == vm.origAsyncGenNext.bits && bi::asyncGenIdle(iterator)) {
            res = bi::asyncGenNextAwaited(vm, iterator, sent);
        } else {
            res = vm.call(nextFn, iterator, &sent, 1);
        }
    } else {
        Key k = vm.internKey(std::string_view(mode == 1 ? "throw" : "return"));
        JSValue m = getProperty(vm, iterator, k);
        detail::decRef(k);
        if (m.isException())
            return 0;
        if (m.isNullish()) {
            release(m);
            if (mode == 2) {
                // No `return` there: the generator returns what it was given.
                if (asyncDelegate) {
                    setReg(vm, R[ins->a], JSValue::hole());
                } else {
                    retain(sent);
                    setReg(vm, R[ins->a], sent);
                    R[ins->c + 1] = JSValue::int32(3);
                }
                return 1;
            }
            // No `throw`: the iterator is closed, and that is a TypeError.
            JSValue closer = getProperty(vm, iterator, vm.atoms.return_);
            if (closer.isException())
                return 0;
            if (!closer.isNullish()) {
                JSValue r = isFunction(closer) ? vm.call(closer, iterator, nullptr, 0) : JSValue::undefined();
                release(closer);
                if (r.isException())
                    return 0;
                if (asyncDelegate) {
                    // What `return` gives is awaited first; the code after the await raises the TypeError (mode 3).
                    setReg(vm, R[ins->c + 1], JSValue::int32(3));
                    setReg(vm, R[ins->a], r);
                    return 1;
                }
                release(r);
            } else {
                release(closer);
            }
            vm.throwError(ErrorCode::TypeError, "The iterator does not provide a 'throw' method");
            return 0;
        }
        if (!isFunction(m)) {
            release(m);
            vm.throwError(ErrorCode::TypeError, "iterator method is not a function");
            return 0;
        }
        res = vm.call(m, iterator, &sent, 1);
        release(m);
    }
    if (res.isException())
        return 0;
    if (!asyncDelegate) {
        const int what = delegated(vm, res, &res);
        if (what < 0)
            return 0;
        R[ins->c + 1] = JSValue::int32(what == 1 && mode == 2 ? 3 : what);
    }
    setReg(vm, R[ins->a], res);
    return 1;
}

/// Whether the result a `yield*` of an async generator got says it is done.
int delegateDone(VM& vm, Frame* fr, const Ins* ins)
{
    JSValue* R = fr->R;
    if (!isObject(R[ins->b])) {
        vm.throwError(ErrorCode::TypeError, "Iterator result " + describe(vm, R[ins->b]) + " is not an object");
        return 0;
    }
    JSValue d = getProperty(vm, R[ins->b], vm.atoms.done);
    if (d.isException())
        return 0;
    const bool done = toBoolean(d);
    release(d);
    setReg(vm, R[ins->a], JSValue::boolean(done));
    return 1;
}

/// An element of `o` accessed by instruction `at`: what the baseline code of the site is made for (as `noteElem`).
inline void metElems(CodeBlock* code, std::size_t at, const JSObject* o)
{
    if (code->elemProf.empty()) [[unlikely]] {
        code->elemProf.assign(code->code.size(), 0);
        code->elemKinds.assign(code->code.size(), 0);
    }
    const auto cls = ObjClass(o->h.cls);
    std::uint16_t bit = cls == ObjClass::Array ? elemprof::kArray : cls == ObjClass::IntArray ? elemprof::kIntArray
                        : cls == ObjClass::NumArray ? elemprof::kNumArray : elemprof::kArguments;
    if (cls == ObjClass::TypedArray) {
        const ElemKind k = static_cast<const JSTypedArray*>(o)->kind;
        bit = k == ElemKind::Float64 ? elemprof::kFloat64 : k == ElemKind::Int32 ? elemprof::kInt32
              : k == ElemKind::Uint8 ? elemprof::kUint8 : elemprof::kOtherTyped;
        if (bit == elemprof::kOtherTyped && std::uint8_t(k) < 8 && at < code->elemKinds.size())
            code->elemKinds[at] |= std::uint8_t(1u << std::uint8_t(k));
    }
    code->elemProf[at] |= bit;
}

/// The interpreter. With `Step`, it runs the top frame's one instruction (and whatever that calls) and then returns
/// `kStepFall` or `kStepJump` instead of going on; see jit.hpp.
template <bool Step, bool Def>
JSValue runImpl(VM& vm, const Ins* stepFall)
{
    static const void* const kLabels[] = {
#define OP(name, kinds) &&L_##name,
#include "script/internal/vm/opcodes.def"
#undef OP
    };

Frame* fr = vm.frameTop - 1;
    [[maybe_unused]] Frame* const home = fr;
    CodeBlock* code;
    const Ins* codeStart;
    const JSValue* K;
    Key* atoms;
    JSValue* R;
    JSFunction* fn;
    const Ins* pc;
    const Ins* ins;
    std::uint32_t callBase = 0, callArgc = 0;
    std::uint16_t tailCarry = 0;  // Frame::tail of the frame that a tail call makes next
    int callMode = 0;  // 0 call, 1 new, 2 super(...)

#define LOAD_FRAME()                    \
    do {                                \
        code = fr->code;                \
        codeStart = code->code.data();  \
        K = code->consts.data();        \
        atoms = code->atoms.data();     \
        R = fr->R;                      \
        fn = fr->fn;                    \
        pc = fr->pc ? fr->pc : codeStart; \
    } while (0)
#define DISPATCH()      \
    do {                \
        ins = pc++;     \
        goto* kLabels[ins->op]; \
    } while (0)
#define NEXT()                                                                           \
    do {                                                                                 \
        if constexpr (Step) {                                                            \
            if (fr == home) [[unlikely]] {                                               \
                fr->pc = pc;                                                             \
                return JSValue::raw(pc == stepFall ? kStepFall : kStepJump);             \
            }                                                                            \
        }                                                                                \
        DISPATCH();                                                                      \
    } while (0)
/// A loop's back edge or a call counts towards asking the host whether to stop.
#define TICK()                                                                           \
    do {                                                                                 \
        if (--vm.ticks == 0) [[unlikely]] {                                              \
            vm.ticks = kInterruptInterval;                                               \
            fr->pc = pc;                                                                 \
            if (vm.ctx.interruptAsked()) {                                               \
                vm.throwError(ErrorCode::Interrupted, "execution was interrupted");      \
                FAIL();                                                                  \
            }                                                                            \
        }                                                                                \
    } while (0)
/// A loop's back edge: as TICK, and a function that keeps looping moves into compiled code in the middle of the loop.
#define LOOP_TICK()                                                                      \
    do {                                                                                 \
        /* in a single step, the frames of a call it made may move into compiled code; the stepped one not */ \
        if (!Step || fr != home) {                                                       \
            if (vm.tier1Threshold && !code->tier1Failed && ++code->hotness >= kOsrAfter / 8) [[unlikely]] { \
                fr->pc = pc;                                                             \
                if (!code->tier1)                                                        \
                    compileTier1(vm, code, code->hotness >= kOsrAfter + code->code.size() ? When::Due : When::Near); \
                if (code->tier1) {                                                       \
                    const bool wasEntry_ = fr->entry;                                    \
                    const std::uint16_t dst_ = fr->retDst;                               \
                    fr->entry = true;                                                    \
                    const JSValue res_ = enterTier1(vm, code->tier1, std::uint32_t(pc - codeStart)); \
                    if (wasEntry_)                                                       \
                        return res_;                                                     \
                    fr = vm.frameTop - 1;                               \
                    LOAD_FRAME();                                                        \
                    vm.stackTop = R + code->nregs;                                       \
                    if (res_.isException())                                              \
                        goto throw_;                                                     \
                    SET(dst_, res_);                                                     \
                    NEXT();                                                              \
                }                                                                        \
            }                                                                            \
        }                                                                                \
        TICK();                                                                          \
    } while (0)
/// A taken jump of the 24-bit kind: a back edge counts as one of a loop's.
#define TAKE()                    \
    do {                          \
        const int o_ = ins->jump(); \
        pc += o_;                 \
        if (o_ < 0)               \
            LOOP_TICK();          \
    } while (0)
#define TAKE16()                  \
    do {                          \
        const int o_ = ins->jump16(); \
        pc += o_;                 \
        if (o_ < 0)               \
            LOOP_TICK();          \
    } while (0)
#define SET(r, v) setReg<Def>(vm, R[r], v)
/// SET and COPY that also note what kind of value the instruction made (the baseline compiler's type feedback).
#define SETP(r, v)                                                         \
    do {                                                                    \
        const JSValue pv_ = (v);                                            \
        code->prof[std::size_t(ins - codeStart)] |= profBit(pv_);           \
        setReg<Def>(vm, R[r], pv_);                                             \
    } while (0)
#define COPYP(r, v)                                                         \
    do {                                                                    \
        const JSValue pv_ = (v);                                            \
        code->prof[std::size_t(ins - codeStart)] |= profBit(pv_);           \
        copyReg<Def>(R[r], pv_);                                            \
    } while (0)
#define COPY(r, v) copyReg<Def>(R[r], v)
#define FAIL()  \
    do {         \
        fr->pc = pc; \
        goto throw_; \
    } while (0)
#define STRICT() (code->strictAt(std::size_t(ins - codeStart)))

    LOAD_FRAME();
    if (code->prof.empty()) [[unlikely]]
        code->prof.assign(code->code.size() + code->nparams + 2, 0);
    vm.stackTop = R + code->nregs;
    if (vm.resumeThrow) [[unlikely]] {
        vm.resumeThrow = false;
        fr->pc = pc;
        goto throw_;
    }
    DISPATCH();

L_Nop:
    NEXT();
L_Mov:
    COPY(ins->a, R[ins->b]);
    NEXT();
L_LoadK:
    COPY(ins->a, K[ins->kIndex()]);
    NEXT();
L_LoadInt:
    SET(ins->a, JSValue::int32(ins->imm()));
    NEXT();
L_LoadUndef:
    SET(ins->a, JSValue::undefined());
    NEXT();
L_LoadNull:
    SET(ins->a, JSValue::null());
    NEXT();
L_LoadTrue:
    SET(ins->a, JSValue::boolean(true));
    NEXT();
L_LoadFalse:
    SET(ins->a, JSValue::boolean(false));
    NEXT();
L_LoadHole:
    SET(ins->a, JSValue::hole());
    NEXT();
L_LoadUninit:
    SET(ins->a, JSValue::uninit());
    NEXT();
L_CheckInit:
    if (R[ins->a].isUninit()) [[unlikely]] {
        vm.throwError(ErrorCode::ReferenceError, "Cannot access '" + toUtf8(static_cast<StringCell*>(atoms[ins->b])->text()) +
                                                     "' before initialization");
        FAIL();
    }
    NEXT();

L_GetGlobal:
L_GetGlobalOrUndef: {
    Key key = atoms[ins->b];
    InlineCache scratch;
    const std::uint16_t cacheId = pc->a;
    InlineCache& ic = cacheId == kNoCache ? scratch : code->caches[cacheId];
    JSObject* g = vm.global;
    if (g->h.shape == ic.shape) [[likely]] {
        COPYP(ins->a, *g->slotAt(ic.index));
        ++pc;
        NEXT();
    }
    std::uint8_t attrs = 0;
    Key own = key;
    JSValue* slot = vm.globalVar(*code, key, &attrs, &own);
    if (slot && !(attrs & attr::kAccessor)) {
        if (std::uint8_t at = 0; cacheId != kNoCache) {
            if (const std::int32_t place = cachedOwnIndex(vm, g, own, &at); place >= 0) {
                ic.shape = g->h.shape;
                ic.index = std::uint32_t(place);
            }
        }
        COPYP(ins->a, *slot);
        ++pc;
        NEXT();
    }
    if (own != key) {
        fr->pc = pc;
        JSValue v;
        if (!hostAccessor(vm, *code, key, own, &v))
            FAIL();
        SETP(ins->a, v);
        ++pc;
        NEXT();
    }
    if (!hasProperty(vm, toJSValue(g), key)) {
        if (ins->opcode() == Op::GetGlobalOrUndef) {
            SETP(ins->a, JSValue::undefined());
            ++pc;
            NEXT();
        }
        fr->pc = pc;  // the error's stack is taken as it is made: it needs this instruction's place
        vm.throwError(ErrorCode::ReferenceError, toUtf8(static_cast<StringCell*>(key)->text()) + " is not defined");
        FAIL();
    }
    fr->pc = pc;
    JSValue v = getProperty(vm, toJSValue(g), key);
    if (v.isException())
        FAIL();
    SETP(ins->a, v);
    ++pc;
    NEXT();
}
L_PutGlobal: {
    Key key = atoms[ins->a];
    InlineCache scratch;
    const std::uint16_t cacheId = pc->a;
    InlineCache& ic = cacheId == kNoCache ? scratch : code->caches[cacheId];
    JSObject* g = vm.global;
    if (g->h.shape == ic.shape) [[likely]] {
        JSValue* slot = g->slotAt(ic.index);
        const JSValue old = *slot;
        *slot = R[ins->b];
        vm.slotWritten(g, slot);
        retain(*slot);
        release(old);
        ++pc;
        NEXT();
    }
    std::uint8_t attrs = 0;
    Key own = key;
    JSValue* slot = vm.globalVar(*code, key, &attrs, &own);
    if (own != key && !lexicalWritable(vm, key, attrs)) {
        fr->pc = pc;
        FAIL();
    }
    if (slot && (attrs & attr::kWritable) && !(attrs & attr::kAccessor)) {
        if (std::uint8_t at = 0; cacheId != kNoCache) {
            if (const std::int32_t place = cachedOwnIndex(vm, g, own, &at); place >= 0) {
                ic.shape = g->h.shape;
                ic.index = std::uint32_t(place);
            }
        }
        const JSValue old = *slot;
        *slot = R[ins->b];
        vm.slotWritten(g, slot);
        retain(*slot);
        release(old);
        ++pc;
        NEXT();
    }
    if (!slot && STRICT() && !hasProperty(vm, toJSValue(g), key)) {
        fr->pc = pc;  // the error's stack is taken as it is made: it needs this instruction's place
        vm.throwError(ErrorCode::ReferenceError, toUtf8(static_cast<StringCell*>(key)->text()) + " is not defined");
        FAIL();
    }
    fr->pc = pc;
    if (!setProperty(vm, toJSValue(g), key, R[ins->b], STRICT())) {
        if (!vm.exception.isUndefined())
            FAIL();
    }
    ++pc;
    NEXT();
}
// Declarations of global code leave a property that cannot be deleted; those of `eval` code leave one that can (`c`/`b` = 1).
L_DefGlobal: {
    Key key = atoms[ins->a];
    const std::uint8_t attrs = ins->c ? attr::kDefault : std::uint8_t(attr::kWritable | attr::kEnumerable);
    std::uint8_t existing = 0;
    JSValue* slot = vm.global->findOwn(vm, key, &existing);
    retain(R[ins->b]);
    if (!slot) {
        vm.global->putOwn(vm, key, R[ins->b], attrs);
    } else if ((existing & attr::kAccessor) || (existing & attr::kConfigurable)) {
        // A configurable property, or an accessor, is replaced; a fixed data property only gets the new value.
        if (existing & attr::kAccessor)
            vm.global->deleteOwn(vm, key);
        vm.global->putOwn(vm, key, R[ins->b], attrs);
    } else if (existing & attr::kWritable) {
        const JSValue old = *slot;
        *slot = R[ins->b];
        vm.slotWritten(vm.global, slot);
        release(old);
    } else {
        release(R[ins->b]);
    }
    NEXT();
}
L_DeclGlobal: {
    Key key = atoms[ins->a];
    if (!vm.global->findOwn(vm, key))
        vm.global->putOwn(vm, key, JSValue::undefined(), ins->b ? attr::kDefault : std::uint8_t(attr::kWritable | attr::kEnumerable));
    NEXT();
}
L_CheckGlobal: {
    fr->pc = pc;
    if (!checkGlobal(vm, atoms[ins->a], ins->b))
        FAIL();
    NEXT();
}
L_DeclLexical: {
    // (The mark of a binding not yet initialized: an accessor with nothing in it.)
    vm.global->putOwn(vm, vm.lexicalKeyFor(atoms[ins->a]), JSValue::undefined(), attr::kAccessor | attr::kConfigurable);
    vm.epochMoved();
    NEXT();
}
L_InitLexical: {
    Key own = vm.lexicalKeyFor(atoms[ins->a]);
    retain(R[ins->b]);
    vm.global->putOwn(vm, own, JSValue::undefined(), attr::kAccessor | attr::kConfigurable);
    vm.global->setAttrs(vm, own, ins->c ? 0 : attr::kWritable);
    JSValue* slot = vm.global->findOwn(vm, own);
    *slot = R[ins->b];
    vm.slotWritten(vm.global, slot);
    NEXT();
}
L_DelGlobal: {
    fr->pc = pc;
    if (vm.lexicalKeyOf(atoms[ins->b]) && vm.global->findOwn(vm, vm.lexicalKeyOf(atoms[ins->b]))) {
        SET(ins->a, JSValue::boolean(false));
        NEXT();
    }
    const bool ok = deleteProperty(vm, toJSValue(vm.global), atoms[ins->b], false);
    if (!vm.exception.isUndefined())
        FAIL();
    SET(ins->a, JSValue::boolean(ok));
    NEXT();
}
// The variables a sloppy direct `eval` declares in a function live on an object of the function's own (made at its entry).
L_NewEnv: {
    JSObject* o = vm.newObject(static_cast<JSObject*>(nullptr));
    SET(ins->a, toJSValue(o));
    NEXT();
}
L_ArgMap: {
    argMap(R[ins->a], ins->b);
    NEXT();
}
L_ArgLoad: {
    const JSValue own = R[ins->a];
    const JSValue v = argLoad(vm, R[ins->b], ins->c, own);
    if (v != own)
        COPY(ins->a, v);
    NEXT();
}
L_ArgStore: {
    fr->pc = pc;
    argStore(vm, R[ins->a], ins->b, R[ins->c]);
    NEXT();
}
L_EnvHas: {
    const JSValue env = R[ins->b];
    if (env.isNull()) [[unlikely]] {
        fr->pc = pc;
        const bool has = globalHasBinding(vm, atoms[ins->c]);
        if (!vm.exception.isUndefined())
            FAIL();
        SET(ins->a, JSValue::boolean(has));
        NEXT();
    }
    SET(ins->a, JSValue::boolean(isObject(env) && asObject(env)->findOwn(vm, atoms[ins->c]) != nullptr));
    NEXT();
}
L_EnvGet: {
    JSValue* slot = asObject(R[ins->b])->findOwn(vm, atoms[ins->c]);
    COPY(ins->a, slot ? *slot : JSValue::undefined());
    NEXT();
}
L_EnvSet: {
    JSValue* slot = asObject(R[ins->a])->findOwn(vm, atoms[ins->b]);
    if (slot) {
        const JSValue old = *slot;
        *slot = R[ins->c];
        retain(*slot);
        release(old);
    }
    NEXT();
}
L_DeclEnv: {
    JSObject* env = asObject(R[ins->a]);
    if (!env->findOwn(vm, atoms[ins->b]))
        env->putOwn(vm, atoms[ins->b], JSValue::undefined(), attr::kDefault);
    NEXT();
}
L_DefEnv: {
    JSObject* env = asObject(R[ins->a]);
    JSValue* slot = env->findOwn(vm, atoms[ins->b]);
    retain(R[ins->c]);
    if (slot) {
        const JSValue old = *slot;
        *slot = R[ins->c];
        release(old);
    } else {
        env->putOwn(vm, atoms[ins->b], R[ins->c], attr::kDefault);
    }
    NEXT();
}

L_NewBox: {
    R[ins->a] = JSValue::cell(reinterpret_cast<CellPtr>(vm.newBox(R[ins->a])));
    NEXT();
}
L_GetBox:
    COPYP(ins->a, reinterpret_cast<Box*>(R[ins->b].asCell())->value);
    NEXT();
L_PutBox: {
    Box* box = reinterpret_cast<Box*>(R[ins->a].asCell());
    vm.boxWritten(box);
    box->value = R[ins->b];
    NEXT();
}
L_CopyBox: {
    Box* box = reinterpret_cast<Box*>(R[ins->a].asCell());
    retain(box->value);
    Box* fresh = vm.newBox(box->value);
    SET(ins->a, JSValue::cell(reinterpret_cast<CellPtr>(fresh)));
    NEXT();
}
L_GetUpval:
    COPYP(ins->a, fn->upvals()[ins->b]->value);
    NEXT();
L_PutUpval: {
    Box* box = fn->upvals()[ins->a];
    vm.boxWritten(box);
    box->value = R[ins->b];
    NEXT();
}
L_LoadCallee:
    COPY(ins->a, toJSValue(fn));
    NEXT();
L_FnBox:
    COPY(ins->a, JSValue::cell(reinterpret_cast<CellPtr>(static_cast<JSFunction*>(asObject(R[ins->b]))->upvals()[ins->c])));
    NEXT();
L_ProxyPart:
    COPY(ins->a, proxyPart(vm, R[ins->b], ins->c));
    NEXT();
L_ReflectRead:
    SET(ins->a, JSValue::hole());
    NEXT();
L_TrapResult:
    if (!trapAnswersFreely(vm, R[ins->b], code->atoms[ins->c])) {
        fr->pc = pc;
        if (!checkGetTrap(vm, asObject(R[ins->b]), code->atoms[ins->c], R[ins->a]))
            FAIL();
    }
    NEXT();
L_GenAt: L_GenGet: L_GenPut: L_GenRun: L_GenStop: L_GenRaw: L_GenEnd: L_GenFn:
    genOp(R, *ins);
    NEXT();
L_GenStep:
    fr->pc = pc;
    if (!genStepOp(vm, R, *ins))
        FAIL();
    NEXT();
L_AsyncGenNext:
    fr->pc = pc;
    if (!asyncGenNextOp(vm, fr, *ins))
        FAIL();
    NEXT();
L_ArgCount:
    COPY(ins->a, JSValue::int32(std::int32_t(fr->argc)));
    NEXT();
L_JNotCallee:
    if (R[ins->a].bits != toJSValue(fn).bits)
        pc += ins->jump();
    NEXT();
L_JNotArrayIter:
    if (!arrayIterationProtosIntact(vm))
        pc += ins->jump();
    NEXT();
L_JNotRest: {
    const std::uint32_t fixed = restFrom(code);
    if (ins->a != (fr->argc > fixed ? fr->argc - fixed : 0))
        pc += ins->jump();
    NEXT();
}
L_RestList:
    fr->pc = pc;
    if (!restList(vm, fr, ins))
        FAIL();
    NEXT();
L_JNotScriptFn:
    if (const JSValue f = R[ins->a]; !isFunction(f) || (static_cast<JSFunction*>(asObject(f))->flags & JSFunction::kNative) ||
                                     otherRealm(vm, static_cast<JSFunction*>(asObject(f))))
        pc += ins->jump();
    else if (std::size_t(pc - codeStart) <= code->prof.size())
        code->prof[std::size_t(pc - codeStart) - 1] |= opt::kProfFailed;  // (`Baseline::ssaDecide`)
    NEXT();
L_JNotPlainIter:
    if (const JSValue v = R[ins->a]; !isObject(v) || (asObject(v)->cls() != ObjClass::Plain && asObject(v)->cls() != ObjClass::Proxy))
        pc += ins->jump();
    else if (std::size_t(pc - codeStart) <= code->prof.size())
        code->prof[std::size_t(pc - codeStart) - 1] |= opt::kProfFailed;  // (`Baseline::ssaDecide`)
    NEXT();
L_JNotPromise:
    if (R[ins->a].bits != vm.promiseCtor.bits)
        pc += ins->jump();
    NEXT();
L_JNotBuiltin:
    if (R[ins->a].bits != vm.builtinFor(ins->b).bits)
        pc += ins->jump16();
    NEXT();
L_JNotGen: {
    const JSValue v = R[ins->a];
    bool same = isObject(v) && asObject(v)->cls() == ObjClass::Generator && !(asObject(v)->h.flags & cellflags::kHasRare) &&
                R[ins->a + 1] == vm.origGeneratorNext;
    if (same) {
        const GenState* g = genStateOf(asObject(v));
        same = g->state <= GenState::Suspended && g->resumeCode->uid == std::uint64_t(K[ins->b].asInt32());
    }
    if (!same)
        pc += ins->jump16();
    NEXT();
}
L_JNotGetter:
L_JNotSetter:
    if (!getterIs(code, pc->a, R[ins->a], K[ins->b], ins->opcode() == Op::JNotSetter))
        pc += ins->jump16();
    else
        ++pc;
    NEXT();
L_JNotArgs:
    if (!argsListIs(vm, R[ins->a], ins->b))
        pc += ins->jump16();
    NEXT();
L_PromiseNew: {
    JSValue made[3];
    bi::promiseNewInPlace(vm, made, ins->b);
    SET(ins->a, made[0]);
    SET(ins->a + 1, made[1]);
    SET(ins->a + 2, made[2]);
    NEXT();
}
L_PromiseSettle:
    fr->pc = pc;  // (a thenable's `then` getter runs script)
    bi::promiseSettleFirst(vm, R[ins->a], R[ins->b], ins->c != 0);
    NEXT();
L_JNotCode: {
    // The register holds a function of the code whose uid the constant names (or the constant itself, a function), and a
    // `this` it can take as it is.
    const JSValue v = R[ins->a], want = K[ins->b];
    bool same = false;
    if (isFunction(v)) {
        const CodeBlock* callee = static_cast<JSFunction*>(asObject(v))->code;
        // (A native function as the constant: a loop of the engine stands for it, on a `this` that is an object.)
        const CodeBlock* named = callee && want.isInt32() ? vm.codeByUid(std::uint64_t(want.asInt32())) : nullptr;
        same = callee ? (want.isInt32() ? named && named->rootUid == callee->rootUid : v.bits == want.bits) &&
                            ((callee->flags & (CodeBlock::kStrict | CodeBlock::kArrow | CodeBlock::kNoThis)) || isObject(R[ins->a + 1]))
                      : v.bits == want.bits && isObject(R[ins->a + 1]);
    }
    if (!same)
        pc += ins->jump16();
    NEXT();
}

// ---- arithmetic ----
L_Add: {
    const JSValue a = R[ins->b], b = R[ins->c];
    if (a.isInt32() && b.isInt32()) {
        std::int32_t r;
        if (!__builtin_add_overflow(a.asInt32(), b.asInt32(), &r)) {
            SETP(ins->a, JSValue::int32(r));
            NEXT();
        }
    }
    if (a.isNumber() && b.isNumber()) {
        // A double stays a double: narrowing it back to an int32 costs more than it saves.
        SETP(ins->a, JSValue::boxDouble(a.asNumber() + b.asNumber()));
        NEXT();
    }
    if (ins->a == ins->b && isString(a) && appendInPlace(vm, R[ins->a], b, false))
        NEXT();
    fr->pc = pc;
    const JSValue r = add(vm, a, b);
    if (r.isException())
        FAIL();
    SETP(ins->a, r);
    NEXT();
}
L_Append: {
    const JSValue a = R[ins->a], b = R[ins->b];
    if (isString(a) && appendInPlace(vm, R[ins->a], b, true))
        NEXT();
    fr->pc = pc;
    const JSValue r = add(vm, a, b);
    if (r.isException())
        FAIL();
    SETP(ins->a, r);
    NEXT();
}
L_ToConcat: {
    const JSValue a = R[ins->b];
    if ((isString(a) || a.isNumber()) && ins->a == ins->b)
        NEXT();
    fr->pc = pc;
    const JSValue r = pieceOf(vm, a);
    if (r.isException())
        FAIL();
    SET(ins->a, r);
    NEXT();
}
L_StrCat: {
    fr->pc = pc;
    const JSValue r = concatAll(vm, &R[ins->b], ins->c, code, std::uint32_t(ins - codeStart));
    if (r.isException())
        FAIL();
    SET(ins->a, r);
    NEXT();
}
L_AppendAll: {
    fr->pc = pc;
    const JSValue r = appendAll(vm, R[ins->a], &R[ins->b], ins->c);
    if (r.isException())
        FAIL();
    if (!r.isUndefined())
        SET(ins->a, r);
    NEXT();
}
L_Unshare:
    if (isString(R[ins->a])) {
        StringCell* s = asString(R[ins->a]);
        if (s->bits & StringCell::kSole) {
            s->bits &= std::uint8_t(~StringCell::kSole);
            if (s->cellBytes > TraceHeap::kMaxSmall) [[unlikely]]
                vm.ctx.trimString(s);
        }
    }
    NEXT();
L_AddI: {
    const JSValue a = R[ins->b];
    if (a.isInt32()) {
        std::int32_t r;
        if (!__builtin_add_overflow(a.asInt32(), std::int32_t(std::int16_t(ins->c)), &r)) {
            SETP(ins->a, JSValue::int32(r));
            NEXT();
        }
    }
    fr->pc = pc;
    const JSValue r = add(vm, a, JSValue::int32(std::int16_t(ins->c)));
    if (r.isException())
        FAIL();
    SETP(ins->a, r);
    NEXT();
}
L_SubI: {
    const JSValue a = R[ins->b];
    if (a.isInt32()) {
        std::int32_t r;
        if (!__builtin_sub_overflow(a.asInt32(), std::int32_t(std::int16_t(ins->c)), &r)) {
            SETP(ins->a, JSValue::int32(r));
            NEXT();
        }
    }
    fr->pc = pc;
    const JSValue r = arithmetic(vm, Op::Sub, a, JSValue::int32(std::int16_t(ins->c)));
    if (r.isException())
        FAIL();
    SETP(ins->a, r);
    NEXT();
}
#define ARITH(NAME, FAST, DOUBLE)                                                         \
    L_##NAME : {                                                                  \
        const JSValue a = R[ins->b], b = R[ins->c];                               \
        if (a.isInt32() && b.isInt32()) {                                         \
            [[maybe_unused]] const std::int32_t x = a.asInt32(), y = b.asInt32();  \
            FAST                                                                  \
        }                                                                         \
        if (a.isNumber() && b.isNumber()) {                                       \
            DOUBLE                                                                \
        }                                                                         \
        fr->pc = pc;                                                              \
        const JSValue r = arithmetic(vm, Op::NAME, a, b);                         \
        if (r.isException())                                                      \
            FAIL();                                                               \
        SETP(ins->a, r);                                                           \
        NEXT();                                                                   \
    }
ARITH(Sub, {
    std::int32_t r;
    if (!__builtin_sub_overflow(x, y, &r)) {
        SETP(ins->a, JSValue::int32(r));
        NEXT();
    }
}, { SETP(ins->a, JSValue::boxDouble(a.asNumber() - b.asNumber())); NEXT(); })
ARITH(Mul, {
    std::int32_t r;
    if (!__builtin_mul_overflow(x, y, &r) && (r != 0 || (x >= 0 && y >= 0))) {
        SETP(ins->a, JSValue::int32(r));
        NEXT();
    }
}, { SETP(ins->a, JSValue::boxDouble(a.asNumber() * b.asNumber())); NEXT(); })
ARITH(Div, {}, {
    const double q = a.asNumber() / b.asNumber();
    // Two integers may divide evenly: that is an int32 again.
    SETP(ins->a, a.isInt32() && b.isInt32() ? JSValue::boxNumber(q) : JSValue::boxDouble(q));
    NEXT();
})
ARITH(Mod, {
    if (x >= 0 && y > 0) {
        SETP(ins->a, JSValue::int32(x % y));
        NEXT();
    }
}, { })
ARITH(Exp, {}, { })
ARITH(BitAnd, {
    SETP(ins->a, JSValue::int32(x & y));
    NEXT();
}, { })
ARITH(BitOr, {
    SETP(ins->a, JSValue::int32(x | y));
    NEXT();
}, { })
ARITH(BitXor, {
    SETP(ins->a, JSValue::int32(x ^ y));
    NEXT();
}, { })
ARITH(Shl, {
    SETP(ins->a, JSValue::int32(std::int32_t(std::uint32_t(x) << (y & 31))));
    NEXT();
}, { })
ARITH(Shr, {
    SETP(ins->a, JSValue::int32(x >> (y & 31)));
    NEXT();
}, { })
ARITH(UShr, {}, { })

#define COMPARE(NAME, OPERATOR)                                       \
    L_##NAME : {                                                      \
        const JSValue a = R[ins->b], b = R[ins->c];                   \
        if (a.isInt32() && b.isInt32()) {                             \
            SET(ins->a, JSValue::boolean(a.asInt32() OPERATOR b.asInt32())); \
            NEXT();                                                   \
        }                                                             \
        if (a.isNumber() && b.isNumber()) {                           \
            SET(ins->a, JSValue::boolean(a.asNumber() OPERATOR b.asNumber())); \
            NEXT();                                                   \
        }                                                             \
        fr->pc = pc;                                                  \
        const int r = relational(vm, Op::NAME, a, b);                 \
        if (r < 0)                                                    \
            FAIL();                                                   \
        SET(ins->a, JSValue::boolean(r != 0));                        \
        NEXT();                                                       \
    }
COMPARE(Lt, <)
COMPARE(Le, <=)
COMPARE(Gt, >)
COMPARE(Ge, >=)

L_Eq:
L_Ne: {
    const JSValue a = R[ins->b], b = R[ins->c];
    bool ok = true, eq;
    if (a.isInt32() && b.isInt32()) {
        eq = a.bits == b.bits;
    } else {
        fr->pc = pc;
        eq = looseEquals(vm, a, b, &ok);
        if (!ok)
            FAIL();
    }
    SET(ins->a, JSValue::boolean(ins->opcode() == Op::Eq ? eq : !eq));
    NEXT();
}
L_StrictEq:
L_StrictNe: {
    const bool eq = fastStrictEquals(R[ins->b], R[ins->c]);
    SET(ins->a, JSValue::boolean(ins->opcode() == Op::StrictEq ? eq : !eq));
    NEXT();
}
L_In: {
    fr->pc = pc;
    const int r = inOperator(vm, R[ins->b], R[ins->c]);
    if (r < 0)
        FAIL();
    SET(ins->a, JSValue::boolean(r != 0));
    NEXT();
}
L_InstanceOf: {
    fr->pc = pc;
    const int r = instanceOf(vm, R[ins->b], R[ins->c]);
    if (r < 0)
        FAIL();
    SET(ins->a, JSValue::boolean(r != 0));
    NEXT();
}
L_Neg: {
    const JSValue a = R[ins->b];
    if (a.isInt32() && a.asInt32() != 0 && a.asInt32() != INT32_MIN) {
        SETP(ins->a, JSValue::int32(-a.asInt32()));
        NEXT();
    }
    fr->pc = pc;
    JSValue n = toNumeric(vm, a);
    if (n.isException())
        FAIL();
    if (isBigInt(n)) {
        JSValue r = bigintUnary(vm, 0, n);
        release(n);
        if (r.isException())
            FAIL();
        SETP(ins->a, r);
        NEXT();
    }
    SETP(ins->a, JSValue::boxNumber(-n.asNumber()));
    NEXT();
}
L_ToNumber: {
    const JSValue a = R[ins->b];
    if (a.isNumber()) {
        COPY(ins->a, a);
        NEXT();
    }
    fr->pc = pc;
    double d;
    if (!toNumber(vm, a, &d))
        FAIL();
    SET(ins->a, JSValue::boxNumber(d));
    NEXT();
}
L_ToNumeric: {
    const JSValue a = R[ins->b];
    if (a.isNumber()) {
        COPY(ins->a, a);
        NEXT();
    }
    fr->pc = pc;
    JSValue n = toNumeric(vm, a);
    if (n.isException())
        FAIL();
    SET(ins->a, n);
    NEXT();
}
L_ToString: {
    // (Emitted only for a template's `StrCat`, which writes a number's text itself: a number stays one.)
    if (R[ins->b].isNumber()) {
        SET(ins->a, R[ins->b]);
        NEXT();
    }
    fr->pc = pc;
    const JSValue r = toStringValue(vm, R[ins->b]);
    if (r.isException())
        FAIL();
    SET(ins->a, r);
    NEXT();
}
L_Not:
    SET(ins->a, JSValue::boolean(!toBoolean(R[ins->b])));
    NEXT();
L_BitNot: {
    const JSValue a = R[ins->b];
    if (a.isInt32()) {
        SET(ins->a, JSValue::int32(~a.asInt32()));
        NEXT();
    }
    fr->pc = pc;
    JSValue n = toNumeric(vm, a);
    if (n.isException())
        FAIL();
    if (isBigInt(n)) {
        JSValue r = bigintUnary(vm, 1, n);
        release(n);
        if (r.isException())
            FAIL();
        SET(ins->a, r);
        NEXT();
    }
    SET(ins->a, JSValue::int32(~toInt32(n.asNumber())));
    NEXT();
}
L_TypeOf: {
    // (What it was asked of: the SSA tier takes a place that has met numbers only for "number".)
    code->prof[std::size_t(ins - codeStart)] |= profBit(R[ins->b]);
    const JSValue r = typeOf(vm, R[ins->b]);
    SET(ins->a, r);
    NEXT();
}
L_Inc:
L_Dec: {
    const JSValue a = R[ins->b];
    const int delta = ins->opcode() == Op::Inc ? 1 : -1;
    if (a.isInt32()) {
        std::int32_t r;
        if (!__builtin_add_overflow(a.asInt32(), delta, &r)) {
            SETP(ins->a, JSValue::int32(r));
            NEXT();
        }
    }
    fr->pc = pc;
    JSValue n = toNumeric(vm, a);
    if (n.isException())
        FAIL();
    if (isBigInt(n)) {
        JSValue r = bigintUnary(vm, delta > 0 ? 2 : 3, n);
        release(n);
        if (r.isException())
            FAIL();
        SETP(ins->a, r);
        NEXT();
    }
    SETP(ins->a, JSValue::boxNumber(n.asNumber() + delta));
    NEXT();
}

// ---- jumps ----
L_Jmp: {
    const std::int32_t offset = ins->jump();
    pc += offset;
    if (offset < 0)
        LOOP_TICK();
    NEXT();
}
L_JTrue:
    if (toBoolean(R[ins->a])) {
        const std::int32_t offset = ins->jump();
        pc += offset;
        if (offset < 0)
            LOOP_TICK();
    }
    NEXT();
L_JFalse: {
    const JSValue v = R[ins->a];
    if (v.isBool() ? !v.asBool() : !toBoolean(v))
        TAKE();
    NEXT();
}
L_JNullish:
    if (R[ins->a].isNullish())
        TAKE();
    NEXT();
L_JNotNullish:
    if (!R[ins->a].isNullish())
        TAKE();
    NEXT();
L_JUndefined:
    if (R[ins->a].isUndefined())
        TAKE();
    NEXT();
L_JNotUndefined:
    if (!R[ins->a].isUndefined())
        TAKE();
    NEXT();
L_JHole:
    if (R[ins->a].isHole())
        TAKE();
    NEXT();
L_JLt:
L_JLe:
L_JGt:
L_JGe: {
    const JSValue a = R[ins->a], b = R[ins->b];
    bool holds;
    if (a.isInt32() && b.isInt32()) {
        const std::int32_t x = a.asInt32(), y = b.asInt32();
        switch (ins->opcode()) {
            case Op::JLt: holds = x < y; break;
            case Op::JLe: holds = x <= y; break;
            case Op::JGt: holds = x > y; break;
            default: holds = x >= y; break;
        }
    } else if (a.isNumber() && b.isNumber()) {
        const double x = a.asNumber(), y = b.asNumber();
        switch (ins->opcode()) {
            case Op::JLt: holds = x < y; break;
            case Op::JLe: holds = x <= y; break;
            case Op::JGt: holds = x > y; break;
            default: holds = x >= y; break;
        }
    } else {
        fr->pc = pc;
        const Op rel = ins->opcode() == Op::JLt ? Op::Lt : ins->opcode() == Op::JLe ? Op::Le : ins->opcode() == Op::JGt ? Op::Gt : Op::Ge;
        const int r = relational(vm, rel, a, b);
        if (r < 0)
            FAIL();
        holds = r != 0;
    }
    if (holds)
        TAKE16();
    NEXT();
}
L_JNotLt:
L_JNotLe:
L_JNotGt:
L_JNotGe: {
    const JSValue a = R[ins->a], b = R[ins->b];
    bool holds;
    if (a.isInt32() && b.isInt32()) {
        const std::int32_t x = a.asInt32(), y = b.asInt32();
        switch (ins->opcode()) {
            case Op::JNotLt: holds = x < y; break;
            case Op::JNotLe: holds = x <= y; break;
            case Op::JNotGt: holds = x > y; break;
            default: holds = x >= y; break;
        }
    } else if (a.isNumber() && b.isNumber()) {
        const double x = a.asNumber(), y = b.asNumber();
        switch (ins->opcode()) {
            case Op::JNotLt: holds = x < y; break;
            case Op::JNotLe: holds = x <= y; break;
            case Op::JNotGt: holds = x > y; break;
            default: holds = x >= y; break;
        }
    } else {
        fr->pc = pc;
        const Op rel = ins->opcode() == Op::JNotLt ? Op::Lt : ins->opcode() == Op::JNotLe ? Op::Le : ins->opcode() == Op::JNotGt ? Op::Gt : Op::Ge;
        const int r = relational(vm, rel, a, b);
        if (r < 0)
            FAIL();
        holds = r != 0;
    }
    if (!holds)
        pc += ins->jump16();
    NEXT();
}
L_JNe:
L_JEq: {
    const JSValue a = R[ins->a], b = R[ins->b];
    bool ok = true, eq;
    if (a.isInt32() && b.isInt32()) {
        eq = a.bits == b.bits;
    } else {
        fr->pc = pc;
        eq = looseEquals(vm, a, b, &ok);
        if (!ok)
            FAIL();
    }
    if (eq == (ins->opcode() == Op::JEq))
        TAKE16();
    NEXT();
}
L_JStrictNe:
L_JStrictEq: {
    const bool eq = fastStrictEquals(R[ins->a], R[ins->b]);
    if (eq == (ins->opcode() == Op::JStrictEq))
        TAKE16();
    NEXT();
}
L_MulI:
L_ModI:
L_BitAndI:
L_BitOrI:
L_BitXorI:
L_ShlI:
L_ShrI:
L_UShrI: {
    const JSValue a = R[ins->b];
    const std::int32_t y = std::int32_t(std::int16_t(ins->c));
    const Op op = ins->opcode();
    if (a.isInt32()) {
        const std::int32_t x = a.asInt32();
        std::int32_t r;
        switch (op) {
            case Op::MulI:
                if (!__builtin_mul_overflow(x, y, &r) && (r != 0 || (x >= 0 && y >= 0))) {
                    SETP(ins->a, JSValue::int32(r));
                    NEXT();
                }
                break;
            case Op::ModI:
                if (x >= 0 && y > 0) {
                    SETP(ins->a, JSValue::int32(x % y));
                    NEXT();
                }
                break;
            case Op::BitAndI: SETP(ins->a, JSValue::int32(x & y)); NEXT();
            case Op::BitOrI: SETP(ins->a, JSValue::int32(x | y)); NEXT();
            case Op::BitXorI: SETP(ins->a, JSValue::int32(x ^ y)); NEXT();
            case Op::ShlI: SETP(ins->a, JSValue::int32(std::int32_t(std::uint32_t(x) << (y & 31)))); NEXT();
            case Op::ShrI: SETP(ins->a, JSValue::int32(x >> (y & 31))); NEXT();
            default: SETP(ins->a, JSValue::boxNumber(double(std::uint32_t(x) >> (y & 31)))); NEXT();
        }
    } else if (op == Op::MulI && a.isDouble()) {
        SETP(ins->a, JSValue::boxDouble(a.asDouble() * double(y)));
        NEXT();
    } else if (op == Op::ModI && a.isDouble()) {
        SETP(ins->a, JSValue::boxNumber(remainderOf(a.asDouble(), double(y))));
        NEXT();
    }
    fr->pc = pc;
    const Op generic = op == Op::MulI ? Op::Mul : op == Op::ModI ? Op::Mod : op == Op::BitAndI ? Op::BitAnd : op == Op::BitOrI ? Op::BitOr
                       : op == Op::BitXorI ? Op::BitXor : op == Op::ShlI ? Op::Shl : op == Op::ShrI ? Op::Shr : Op::UShr;
    const JSValue r = arithmetic(vm, generic, a, JSValue::int32(y));
    if (r.isException())
        FAIL();
    SETP(ins->a, r);
    NEXT();
}
L_JLtI:
L_JLeI:
L_JGtI:
L_JGeI:
L_JNotLtI:
L_JNotLeI:
L_JNotGtI:
L_JNotGeI: {
    const JSValue a = R[ins->a];
    const std::int32_t y = std::int32_t(std::int16_t(ins->b));
    const Op op = ins->opcode();
    bool holds;
    if (a.isInt32() || a.isDouble()) {
        const double x = a.asNumber();
        const double yy = double(y);
        switch (op) {
            case Op::JLtI: case Op::JNotLtI: holds = x < yy; break;
            case Op::JLeI: case Op::JNotLeI: holds = x <= yy; break;
            case Op::JGtI: case Op::JNotGtI: holds = x > yy; break;
            default: holds = x >= yy; break;
        }
    } else {
        fr->pc = pc;
        const Op rel = (op == Op::JLtI || op == Op::JNotLtI) ? Op::Lt : (op == Op::JLeI || op == Op::JNotLeI) ? Op::Le
                       : (op == Op::JGtI || op == Op::JNotGtI) ? Op::Gt : Op::Ge;
        const int r = relational(vm, rel, a, JSValue::int32(y));
        if (r < 0)
            FAIL();
        holds = r != 0;
    }
    const bool negated = op == Op::JNotLtI || op == Op::JNotLeI || op == Op::JNotGtI || op == Op::JNotGeI;
    if (holds != negated)
        TAKE16();
    NEXT();
}
L_JStrictNeI:
L_JStrictEqI: {
    const JSValue a = R[ins->a];
    const std::int32_t y = std::int32_t(std::int16_t(ins->b));
    const bool eq = a.isInt32() ? a.asInt32() == y : (a.isDouble() && a.asDouble() == double(y));
    if (eq == (ins->opcode() == Op::JStrictEqI))
        TAKE16();
    NEXT();
}
L_Cache:
    // Never executed: the word after a property instruction, skipped by it.
    goto throw_;

// ---- properties ----
L_GetProp: {
    const JSValue base = R[ins->b];
    Key key = atoms[ins->c];
    InlineCache scratch;
    const std::uint16_t cacheId = pc->a;
    InlineCache& ic = cacheId == kNoCache ? scratch : code->caches[cacheId];
    if (isObject(base)) {
        JSObject* o = asObject(base);
        if (o->h.shape == ic.shape) [[likely]] {
            if (!ic.holder) {
                COPYP(ins->a, *o->slotAt(ic.index));
                ++pc;
                NEXT();
            }
            if (ic.validity->valid) {
                COPYP(ins->a, *ic.holder->slotAt(ic.index));
                ++pc;
                NEXT();
            }
        }
        if (key == vm.atoms.length && hasElems(o)) {
            const std::uint32_t n = static_cast<JSArray*>(o)->length;
            SETP(ins->a, n <= 0x7FFFFFFFu ? JSValue::int32(std::int32_t(n)) : JSValue::boxDouble(double(n)));
            ++pc;
            NEXT();
        }
        if (key == vm.atoms.length && o->cls() == ObjClass::TypedArray && typedLengthPlain(vm, o)) {
            const std::uint32_t n = static_cast<JSTypedArray*>(o)->length;
            SETP(ins->a, n <= 0x7FFFFFFFu ? JSValue::int32(std::int32_t(n)) : JSValue::boxDouble(double(n)));
            ++pc;
            NEXT();
        }
        SCRIPT_VM_CENSUS(SlowGetProp);
        if (cacheId != kNoCache) {
            fr->pc = pc;
            JSValue got;
            const int r = readCachedSlow(vm, code, ic, o, base, key, &got);
            if (r < 0)
                FAIL();
            if (r > 0) {
                SCRIPT_VM_CENSUS(IcMiss);
                SETP(ins->a, got);
                ++pc;
                NEXT();
            }
        }
    } else if (isString(base) && key == vm.atoms.length) {
        SETP(ins->a, JSValue::int32(std::int32_t(asString(base)->length)));
        ++pc;
        NEXT();
    } else if (isString(base) && cacheId != kNoCache) {
        if (JSValue* slot = stringMethodRead(vm, ic, key)) {
            COPYP(ins->a, *slot);
            ++pc;
            NEXT();
        }
    } else if (base.isNumber() && cacheId != kNoCache) {
        if (JSValue* slot = primitiveMethodRead(vm, vm.protos.number, ic, key)) {
            COPYP(ins->a, *slot);
            ++pc;
            NEXT();
        }
    }
    fr->pc = pc;
    const JSValue v = getProperty(vm, base, key);
    if (v.isException())
        FAIL();
    SETP(ins->a, v);
    ++pc;
    NEXT();
}
L_PutProp: {
    const JSValue base = R[ins->a];
    Key key = atoms[ins->b];
    InlineCache scratch;
    const std::uint16_t cacheId = pc->a;
    InlineCache& ic = cacheId == kNoCache ? scratch : code->caches[cacheId];
    if (isObject(base)) {
        JSObject* o = asObject(base);
        if (o->h.shape == ic.shape) [[likely]] {
            if (ic.next == 0) {
                storeSlot(o, o->slotAt(ic.index), R[ins->c]);
                ++pc;
                NEXT();
            }
            // A store that adds the property, where the prototypes still have nothing to say about it.
            // The new property's slot is in place or out of line (made when it is the first): objects of one shape can
            // have different inline counts.
            if ((!ic.validity || ic.validity->valid) && !(o->h.flags & (cellflags::kIsProto | cellflags::kNotExtensible))) {
                storeNewSlot(o, roomForAdd(vm, o, ic.index), R[ins->c]);
                o->h.shape = ic.next;
                ++pc;
                NEXT();
            }
        }
        fr->pc = pc;
        if (const int r = storePoly(vm, code, ic, o, key, R[ins->c])) {
            if (r < 0)
                FAIL();
            ++pc;
            NEXT();
        }
        SCRIPT_VM_CENSUS(SlowPutProp);
        const std::uint32_t before = o->h.shape;
        const bool setter = cacheId != kNoCache && learnSetter(vm, code, ic, o, key);
        if (!setProperty(vm, base, key, R[ins->c], STRICT())) {
            if (!vm.exception.isUndefined())
                FAIL();
            ++pc;
            NEXT();
        }
        if (cacheId != kNoCache && !setter)
            learnStore(vm, code, ic, o, before, key);
        ++pc;
        NEXT();
    }
    fr->pc = pc;
    if (!setProperty(vm, base, key, R[ins->c], STRICT()) && !vm.exception.isUndefined())
        FAIL();
    ++pc;
    NEXT();
}
L_GetPropBound: {
    // Python's attribute read: a method read as a value is bound to its receiver by the prelude's `__py.bindRead`.
    fr->pc = pc;
    const JSValue base = R[ins->b];
    Key key = static_cast<Key>(code->atoms[ins->c]);
    JSValue read = getProperty(vm, base, key);
    if (read.isException())
        FAIL();
    if (isFunction(read) || read.isUndefined()) {
        Key pyKey = vm.internKey(std::string_view("__py"));
        JSValue py = getProperty(vm, toJSValue(vm.global), pyKey);
        detail::decRef(pyKey);
        if (py.isException()) {
            release(read);
            FAIL();
        }
        Handle pyKeep = Handle::adopt(py);
        if (isObject(py)) {
            Key hookKey = vm.internKey(std::string_view("bindRead"));
            JSValue hook = getProperty(vm, py, hookKey);
            detail::decRef(hookKey);
            if (hook.isException()) {
                release(read);
                FAIL();
            }
            Handle hookKeep = Handle::adopt(hook);
            if (isFunction(hook)) {
                const JSValue callArgs[3] = {base, JSValue::cell(key), read};
                JSValue bound = vm.call(hook, JSValue::undefined(), callArgs, 3);
                release(read);
                if (bound.isException())
                    FAIL();
                read = bound;
            }
        }
    }
    SET(ins->a, read);
    NEXT();
}
L_GetElem: {
    const JSValue base = R[ins->b];
    JSValue k = R[ins->c];
    if (k.isDouble()) [[unlikely]] {
        const double d = k.asDouble();
        if (d >= 0 && d < 2147483648.0 && double(std::int32_t(d)) == d)
            k = JSValue::int32(std::int32_t(d));
    }
    if (k.isInt32() && k.asInt32() >= 0) {
        if (isObject(base) && hasElems(asObject(base))) {
            auto* a = static_cast<JSArray*>(asObject(base));
            const std::uint32_t i = std::uint32_t(k.asInt32());
            if (i < a->length && !a->holeAt(i)) {
                metElems(code, std::size_t(ins - codeStart), a);
                COPYP(ins->a, a->get(i));
                NEXT();
            }
            if (plainHoleRead(vm, a)) {
                SET(ins->a, JSValue::undefined());
                NEXT();
            }
        } else if (isObject(base) && asObject(base)->cls() == ObjClass::TypedArray) {
            auto* t = static_cast<JSTypedArray*>(asObject(base));
            const std::uint32_t i = std::uint32_t(k.asInt32());
            if (i < t->length && !isBigKind(t->kind)) {
                metElems(code, std::size_t(ins - codeStart), t);
                SETP(ins->a, loadNumber(t->kind, t->data + std::size_t(i) * kElemSize[std::size_t(t->kind)]));
                NEXT();
            }
        } else if (isString(base)) {
            StringCell* s = asString(base);
            const std::uint32_t i = std::uint32_t(k.asInt32());
            if (i < s->length) {
                fr->pc = pc;
                const JSValue ch = makeString(vm, s->text().substr(i, 1));
                SETP(ins->a, ch);
                NEXT();
            }
        }
    }
    fr->pc = pc;
    if (k.isInt32() && k.asInt32() >= 0 && isObject(base)) {
        // An index no object has by name (`o[i]` past what a map by ids holds): no name is made for it.
        JSValue v;
        if (readAbsentIndex(vm, asObject(base), std::uint32_t(k.asInt32()), &v)) {
            if (v.isException())
                FAIL();
            SETP(ins->a, v);
            NEXT();
        }
    }
    if (base.isNullish()) {
        vm.throwError(ErrorCode::TypeError, nullishReadMessage(base, k));
        FAIL();
    }
    if (isPrivateKey(k)) [[unlikely]] {
        const JSValue v = privateGet(vm, base, k);
        if (v.isException())
            FAIL();
        SETP(ins->a, v);
        NEXT();
    }
    if (isObject(base) && k.isCell() && (isSymbol(k) || (isString(k) && asString(k)->interned))) {
        if (JSValue* slot = elemCached(code, std::size_t(ins - codeStart), asObject(base), k.asCell())) {
            COPYP(ins->a, *slot);
            NEXT();
        }
    }
    JSValue prim = toPrimitive(vm, k, true);
    if (prim.isException())
        FAIL();
    Key key = toPropertyKey(vm, prim);
    release(prim);
    if (!key)
        FAIL();
    if (isObject(base) && prim.isCell() && (isSymbol(prim) || isString(prim)))
        learnElem(vm, code, std::size_t(ins - codeStart), asObject(base), key);
    if (isObject(k)) [[unlikely]]
        keepKeyOnce(vm, fr, code, std::uint32_t(ins - codeStart), k, key);
    const JSValue v = getProperty(vm, base, key);
    release(JSValue::cell(key));
    if (v.isException())
        FAIL();
    SETP(ins->a, v);
    NEXT();
}
L_PutElem: {
    const JSValue base = R[ins->a];
    JSValue k = R[ins->b];
    if (k.isDouble()) [[unlikely]] {
        const double d = k.asDouble();
        if (d >= 0 && d < 2147483648.0 && double(std::int32_t(d)) == d)
            k = JSValue::int32(std::int32_t(d));
    }
    if (k.isInt32() && k.asInt32() >= 0 && R[ins->c].isNumber() && isObject(base) &&
        asObject(base)->h.cls == std::uint8_t(ObjClass::TypedArray)) {
        auto* t = static_cast<JSTypedArray*>(asObject(base));
        const std::uint32_t i = std::uint32_t(k.asInt32());
        if (!isBigKind(t->kind)) {
            metElems(code, std::size_t(ins - codeStart), t);
            if (i < t->length)
                storeNumber(t->kind, t->data + std::size_t(i) * kElemSize[std::size_t(t->kind)], R[ins->c].asNumber());
            NEXT();
        }
    }
    if (k.isInt32() && k.asInt32() >= 0 && isObject(base) && asObject(base)->cls() == ObjClass::Array &&
        !(asObject(base)->h.flags & (cellflags::kFrozen | cellflags::kNotExtensible))) {
        auto* a = static_cast<JSArray*>(asObject(base));
        const std::uint32_t i = std::uint32_t(k.asInt32());
        if (i < a->length && !a->holeAt(i)) {
            metElems(code, std::size_t(ins - codeStart), a);
            retain(R[ins->c]);
            a->put(vm, i, R[ins->c]);
            NEXT();
        }
        // Behind the last element: a store that nothing can intercept either.
        if (i == a->length && vm.plainHoles(a)) {
            retain(R[ins->c]);
            a->append(vm, R[ins->c]);
            NEXT();
        }
        // A hole nothing can intercept the store of.
        if (i < a->length && vm.plainHoles(a)) {
            retain(R[ins->c]);
            a->put(vm, i, R[ins->c]);
            NEXT();
        }
    }
    fr->pc = pc;
    if (base.isNullish()) {
        vm.throwError(ErrorCode::TypeError, "Cannot set properties of " + std::string(base.isNull() ? "null" : "undefined"));
        FAIL();
    }
    if (isPrivateKey(k)) [[unlikely]] {
        if (!privatePut(vm, base, k, R[ins->c]))
            FAIL();
        NEXT();
    }
    Key key = isObject(k) ? takeKeyOnce(vm, code, std::uint32_t(ins - codeStart), k) : nullptr;
    if (!key) {
        JSValue prim = toPrimitive(vm, k, true);
        if (prim.isException())
            FAIL();
        key = toPropertyKey(vm, prim);
        release(prim);
        if (!key)
            FAIL();
    }
    const bool ok = setProperty(vm, base, key, R[ins->c], STRICT());
    release(JSValue::cell(key));
    if (!ok && !vm.exception.isUndefined())
        FAIL();
    NEXT();
}
L_DelProp: {
    fr->pc = pc;
    const bool ok = deleteProperty(vm, R[ins->b], atoms[ins->c], STRICT());
    if (!vm.exception.isUndefined())
        FAIL();
    SET(ins->a, JSValue::boolean(ok));
    NEXT();
}
L_DelElem: {
    fr->pc = pc;
    JSValue prim = toPrimitive(vm, R[ins->c], true);
    if (prim.isException())
        FAIL();
    Key key = toPropertyKey(vm, prim);
    release(prim);
    if (!key)
        FAIL();
    const bool ok = deleteProperty(vm, R[ins->b], key, STRICT());
    release(JSValue::cell(key));
    if (!vm.exception.isUndefined())
        FAIL();
    SET(ins->a, JSValue::boolean(ok));
    NEXT();
}

// ---- literals ----
L_NewObject: {
    JSObject* o = vm.newObject(vm.protos.object, std::uint8_t(ins->b));
    SET(ins->a, toJSValue(o));
    // `SET` released the previous value; the new object's creation count is the register's.
    NEXT();
}
L_NewArray: {
    JSArray* a = ins->c == 2 ? newArgumentsRoom(vm, ins->b)
                             : vm.newLiteral(code, std::uint32_t(ins - codeStart));
    SET(ins->a, toJSValue(a));
    NEXT();
}
L_ArrayPush: {
    auto* a = static_cast<JSArray*>(asObject(R[ins->a]));
    retain(R[ins->b]);
    a->append(vm, R[ins->b]);
    NEXT();
}
L_InitProp: {
    JSObject* o = asObject(R[ins->a]);
    InlineCache scratch;
    const std::uint16_t cacheId = pc->a;
    InlineCache& ic = cacheId == kNoCache ? scratch : code->caches[cacheId];
    if (o->h.shape == ic.shape && !(o->h.flags & cellflags::kNotExtensible)) [[likely]] {
        // The literal's next property: the shape it had and the shape it gets.
        storeNewSlot(o, roomForAdd(vm, o, ic.index), R[ins->c]);
        o->h.shape = ic.next;
        ++pc;
        NEXT();
    }
    bool done;
    fr->pc = pc;
    if (initRefused(vm, o, atoms[ins->b], R[ins->c], &done)) [[unlikely]]
        FAIL();
    if (done) [[unlikely]] {
        ++pc;
        NEXT();
    }
    const std::uint32_t before = o->h.shape;
    retain(R[ins->c]);
    o->putOwn(vm, atoms[ins->b], R[ins->c], attr::kDefault);
    if (cacheId != kNoCache)
        learnAdd(vm, ic, o, before, atoms[ins->b], false);
    ++pc;
    NEXT();
}
L_InitElem: {
    JSObject* o = asObject(R[ins->a]);
    fr->pc = pc;
    JSValue prim = toPrimitive(vm, R[ins->b], true);
    if (prim.isException())
        FAIL();
    Key key = toPropertyKey(vm, prim);
    release(prim);
    if (!key)
        FAIL();
    bool done;
    if (initRefused(vm, o, key, R[ins->c], &done)) [[unlikely]] {
        release(JSValue::cell(key));
        FAIL();
    }
    if (done) [[unlikely]] {
        release(JSValue::cell(key));
        NEXT();
    }
    retain(R[ins->c]);
    o->putOwn(vm, key, R[ins->c], attr::kDefault);
    release(JSValue::cell(key));
    NEXT();
}
L_InitGetter:
L_InitSetter: {
    initAccessor(vm, asObject(R[ins->a]), atoms[ins->b], R[ins->c], ins->opcode() == Op::InitGetter);
    NEXT();
}
L_InitGetterElem:
L_InitSetterElem: {
    JSValue prim = toPrimitive(vm, R[ins->b], true);
    if (prim.isException())
        FAIL();
    Key key = toPropertyKey(vm, prim);
    release(prim);
    if (!key)
        FAIL();
    setFunctionName(vm, R[ins->c], key, ins->opcode() == Op::InitGetterElem ? "get " : "set ");
    initAccessor(vm, asObject(R[ins->a]), key, R[ins->c], ins->opcode() == Op::InitGetterElem);
    release(JSValue::cell(key));
    NEXT();
}
L_SetProto: {
    const JSValue p = R[ins->b];
    JSObject* o = asObject(R[ins->a]);
    if (isObject(p)) {
        if (!o->wouldCycle(vm, asObject(p)))
            o->setProto(vm, asObject(p));
    } else if (p.isNull()) {
        o->setProto(vm, nullptr);
    }
    NEXT();
}
L_RestSlice: {
    auto* all = static_cast<JSArray*>(asObject(R[ins->b]));
    const std::uint32_t from = ins->c;
    JSArray* rest = vm.newArray(vm.protos.array, 0, all->length > from ? all->length - from : 0);
    if (all->length > from)
        rest->fillFresh(all->vals() + from, all->length - from);
    SET(ins->a, toJSValue(rest));
    NEXT();
}
L_SpreadObj: {
    fr->pc = pc;
    if (!copyOwnProperties(vm, asObject(R[ins->a]), R[ins->b], nullptr))
        FAIL();
    NEXT();
}
L_SpreadArr: {
    const bool copied = spreadArray(vm, static_cast<JSArray*>(asObject(R[ins->b])), R[ins->c]);
    SET(ins->a, copied ? JSValue::hole() : JSValue::undefined());
    NEXT();
}
L_ObjRest: {
    const JSValue src = R[ins->b];
    if (src.isNullish()) {
        fr->pc = pc;
        vm.throwError(ErrorCode::TypeError, "Cannot destructure '" + describe(vm, src) + "' as it is " + describe(vm, src) + ".");
        FAIL();
    }
    JSObject* out = vm.newObject(vm.protos.object);
    SET(ins->a, toJSValue(out));
    fr->pc = pc;
    if (!copyOwnProperties(vm, out, src, static_cast<JSArray*>(asObject(R[ins->c]))))
        FAIL();
    NEXT();
}
L_IterRest: {
    const std::uint32_t it = ins->b;
    const JSValue src = R[it];
    std::int32_t index = R[it + 1].isInt32() ? R[it + 1].asInt32() : 0;
    JSArray* out = vm.newArray(vm.protos.array);
    SET(ins->a, toJSValue(out));
    if (bi::walksTable(src, R[it + 1])) {
        for (JSValue item; !(item = bi::tableWalkItem(vm, src, &R[it + 1])).isHole();)
            out->append(vm, item);
        R[it + 1] = JSValue::undefined();
        NEXT();
    }
    if (!R[it + 1].isInt32()) {
        fr->pc = pc;
        if (nextMissing(vm, R[it + 1])) {
            clearReg<Def>(R[it + 1]);
            FAIL();
        }
        while (isFunction(R[it + 1])) {
            JSValue value;
            const int step = iteratorStep(vm, R[it], R[it + 1], &value);
            if (step <= 0) {
                clearReg<Def>(R[it + 1]);
                if (step < 0)
                    FAIL();
                break;
            }
            out->append(vm, value);
        }
        NEXT();
    }
    if (isArray(src)) {
        auto* a = static_cast<JSArray*>(asObject(src));
        for (; std::uint32_t(index) < a->length; ++index) {
            JSValue e = a->get(index);
            if (e.isHole()) {
                fr->pc = pc;
                e = bi::readHole(vm, a, std::uint32_t(index));
                if (e.isException())
                    FAIL();
            } else {
                retain(e);
            }
            out->append(vm, e);
        }
    } else if (isObject(src)) {
        fr->pc = pc;
        for (;; ++index) {
            bool done;
            const JSValue e = sparseStep(vm, src, std::uint32_t(index), &done);
            if (done)
                break;
            if (e.isException())
                FAIL();
            out->append(vm, e);
        }
    } else {
        index = std::int32_t(appendCharacters(vm, out, asString(src), std::uint32_t(index)));
    }
    R[it + 1] = JSValue::int32(index);
    NEXT();
}
L_NewClass:
    fr->pc = pc;
    if (!makeClass(vm, code, fn, R, ins))
        FAIL();
    NEXT();
L_DefMethod:
L_DefGetter:
L_DefSetter:
    defineMember(vm, asObject(R[ins->a]), atoms[ins->b], R[ins->c], ins->opcode());
    NEXT();
L_DefMethodElem:
L_DefGetterElem:
L_DefSetterElem: {
    JSObject* target = asObject(R[ins->a]);
    fr->pc = pc;
    JSValue prim = toPrimitive(vm, R[ins->b], true);
    if (prim.isException())
        FAIL();
    Key key = toPropertyKey(vm, prim);
    release(prim);
    if (!key)
        FAIL();
    if (initRefused(vm, target, key)) [[unlikely]] {
        release(JSValue::cell(key));
        FAIL();
    }
    JSValue fnv = R[ins->c];
    auto* method = static_cast<JSFunction*>(asObject(fnv));
    setFunctionName(vm, fnv, key, ins->opcode() == Op::DefMethodElem ? "" : ins->opcode() == Op::DefGetterElem ? "get " : "set ");
    Rare& rr = method->leafRareOf(vm);
    release(rr.home);
    rr.home = R[ins->a];
    retain(rr.home);
    if (ins->opcode() == Op::DefMethodElem) {
        retain(fnv);
        target->putOwn(vm, key, fnv, attr::kWritable | attr::kConfigurable);
    } else {
        initAccessor(vm, target, key, fnv, ins->opcode() == Op::DefGetterElem, attr::kConfigurable);
    }
    release(JSValue::cell(key));
    NEXT();
}
L_SetFieldInit: {
    Rare& rr = asObject(R[ins->a])->leafRareOf(vm);
    release(rr.fieldInit);
    rr.fieldInit = R[ins->b];
    retain(rr.fieldInit);
    vm.forgetSupers();
    NEXT();
}
L_InitFields: {
    // The class whose constructor this is runs its field initialisers on `this`.
    Rare* rr = fn->rare();
    if (rr && isFunction(rr->fieldInit)) {
        fr->pc = pc;
        JSValue r = vm.call(rr->fieldInit, R[0], nullptr, 0);
        if (r.isException())
            FAIL();
        release(r);
    }
    NEXT();
}
L_FieldInit: {
    // The field initialiser of the class whose constructor this is (undefined for none): the code calls it on `this`.
    Rare* rr = fn->rare();
    COPY(ins->a, rr && isFunction(rr->fieldInit) ? rr->fieldInit : JSValue::undefined());
    NEXT();
}
L_GetSuperCtor: {
    JSObject* p = fn->proto(vm);
    if (!p || !isFunction(toJSValue(p)) || !isConstructorFn(static_cast<JSFunction*>(p))) [[unlikely]] {
        fr->pc = pc;
        SET(ins->a, noSuperConstructor(vm));
        NEXT();
    }
    COPY(ins->a, toJSValue(p));
    NEXT();
}
L_GetSuperElem: {
    Rare* rr = fn->rare();
    JSObject* start = nullptr;
    if (rr && isObject(rr->home))
        start = asObject(rr->home)->proto(vm);
    fr->pc = pc;
    JSValue prim = toPrimitive(vm, R[ins->b], true);
    if (prim.isException())
        FAIL();
    Key key = toPropertyKey(vm, prim);
    release(prim);
    if (!key)
        FAIL();
    if (!start) {
        release(JSValue::cell(key));
        vm.throwError(ErrorCode::TypeError, "Cannot read properties of null (reading a property through 'super')");
        FAIL();
    }
    JSValue v = getPropertyFrom(vm, start, R[ins->c], key);
    release(JSValue::cell(key));
    if (v.isException())
        FAIL();
    SET(ins->a, v);
    NEXT();
}
L_PutSuperElem: {
    // `super[key] = value`: Set on the prototype of the home object, with `this` as the receiver. (In a block of its own:
    // the computed goto of NEXT may not leave the scope of `keep`, which has a destructor.)
    {
        Rare* rr = fn->rare();
        JSObject* start = nullptr;
        if (rr && isObject(rr->home))
            start = asObject(rr->home)->proto(vm);
        const Handle keep = Handle::retained(start ? toJSValue(start) : JSValue::undefined());
        fr->pc = pc;
        JSValue prim = toPrimitive(vm, R[ins->a], true);
        if (prim.isException())
            FAIL();
        Key key = toPropertyKey(vm, prim);
        release(prim);
        if (!key)
            FAIL();
        if (!start) {
            release(JSValue::cell(key));
            vm.throwError(ErrorCode::TypeError, "Cannot set properties of null (setting a property through 'super')");
            FAIL();
        }
        const int stored = bi::objSet(vm, start, key, R[ins->b], R[ins->c]);
        release(JSValue::cell(key));
        if (stored < 0)
            FAIL();
        if (!stored && STRICT()) {
            vm.throwError(ErrorCode::TypeError, "Cannot assign to read only property through 'super'");
            FAIL();
        }
    }
    NEXT();
}
L_GetSuperProp: {
    // `super.name`: looked up from the prototype of the home object, with `this` as the receiver.
    Rare* rr = fn->rare();
    JSObject* start = nullptr;
    if (rr && isObject(rr->home))
        start = asObject(rr->home)->proto(vm);
    fr->pc = pc;
    if (!start) {
        vm.throwError(ErrorCode::TypeError, "Cannot read properties of null (reading a property through 'super')");
        FAIL();
    }
    JSValue v = getPropertyFrom(vm, start, R[ins->c], atoms[ins->b]);
    if (v.isException())
        FAIL();
    SET(ins->a, v);
    NEXT();
}
L_NewTarget:
    COPY(ins->a, fr->newTarget);
    NEXT();
L_SetFnName: {
    // The value just stored under a computed key, when it is an anonymous function or class. (c: 1 for a getter's name,
    // 2 for a setter's.)
    JSValue prim = toPrimitive(vm, R[ins->b], true);
    if (prim.isException())
        FAIL();
    Key key = toPropertyKey(vm, prim);
    release(prim);
    if (!key)
        FAIL();
    setFunctionName(vm, R[ins->a], key, ins->c == 1 ? "get " : ins->c == 2 ? "set " : "");
    release(JSValue::cell(key));
    NEXT();
}
L_Decorator: {
    const JSValue f = bi::decoratorFunction(vm, ins->b);
    retain(f);
    SET(ins->a, f);
    NEXT();
}
L_SetEvalScope:
    vm.evalCode = code;
    vm.evalIndex = ins->a;
    vm.evalFrames = vm.frameCount();
    NEXT();
L_IterBegin:
    fr->pc = pc;
    if (!iterBegin(vm, R, *ins))
        FAIL();
    NEXT();
L_GetIteratorObj: {
    fr->pc = pc;
    JSValue iterator, next;
    if (!iteratorOf(vm, R[ins->b], &iterator, &next))
        FAIL();
    setReg<Def>(vm, R[ins->a + 1], next);
    setReg<Def>(vm, R[ins->a], iterator);
    NEXT();
}
L_DelegateCallAsync:
L_DelegateCall:
    fr->pc = pc;
    if (!delegateCall(vm, fr, ins))
        FAIL();
    NEXT();
L_DelegateDone:
    fr->pc = pc;
    if (!delegateDone(vm, fr, ins))
        FAIL();
    NEXT();
L_GenStart: {
    // The end of what a call of a generator function does: it stands at the start of the body until resumed.
    GenState* g = genStateOf(asObject(fr->gen));
    if (!g->prologue)
        NEXT();
    g->prologue = false;
    g->state = GenState::Start;
    g->suspend<Def>(code, R, std::uint32_t(pc - codeStart));
    --vm.frameTop;
    return JSValue::undefined();
}
L_SetNewTarget:
    // An arrow function that calls `super()` runs it with the new.target of the constructor around it.
    fr->newTarget = R[ins->a];
    NEXT();
L_GetSuperCtorOf: {
    JSObject* p = asObject(R[ins->b])->proto(vm);
    if (!p || !isFunction(toJSValue(p)) || !isConstructorFn(static_cast<JSFunction*>(p))) [[unlikely]] {
        fr->pc = pc;
        SET(ins->a, noSuperConstructor(vm));
        NEXT();
    }
    COPY(ins->a, toJSValue(p));
    NEXT();
}
L_InitFieldsOf: {
    Rare* rr = asObject(R[ins->a])->rare();
    if (rr && isFunction(rr->fieldInit)) {
        fr->pc = pc;
        JSValue r = vm.call(rr->fieldInit, R[ins->b], nullptr, 0);
        if (r.isException())
            FAIL();
        release(r);
    }
    NEXT();
}
L_CheckBound:
    if (R[ins->a] != JSValue::boolean(true)) [[unlikely]] {
        fr->pc = pc;
        vm.throwError(ErrorCode::ReferenceError, "'this' is not there until super() has been called");
        FAIL();
    }
    NEXT();
L_CheckUnbound:
    if (R[ins->a] == JSValue::boolean(true)) [[unlikely]] {
        fr->pc = pc;
        vm.throwError(ErrorCode::ReferenceError, "super() has already been called");
        FAIL();
    }
    NEXT();
L_FreshThisIfBound:
    // A second `super()` still runs the parent constructor, on an object of its own, before it fails.
    if (R[ins->b] == JSValue::boolean(true)) [[unlikely]]
        setReg<Def>(vm, R[ins->a], toJSValue(vm.newObject(vm.protos.object)));
    NEXT();
L_CheckDerivedRet:
    if (!isObject(R[ins->a])) {
        fr->pc = pc;
        if (!R[ins->a].isUndefined()) {
            vm.throwDerivedReturn(fr, false);
            FAIL();
        }
        if (R[ins->b] != JSValue::boolean(true)) {
            vm.throwDerivedReturn(fr, true);
            FAIL();
        }
    }
    NEXT();
L_Closure: {
    CodeBlock* child = code->children[ins->b];
    const std::uint32_t n = std::uint32_t(child->upvals.size());
    Box* small[16];
    Box** boxes = small;
    if (n > 16) {
        vm.boxScratch.resize(n);
        boxes = vm.boxScratch.data();
    }
    for (std::uint32_t i = 0; i < n; ++i) {
        const UpvalDesc& d = child->upvals[i];
        boxes[i] = closureBox(R, *ins, d, fn);
    }
    JSFunction* f = vm.newFunction(vm.protos.function, child, boxes, n);
    SET(ins->a, toJSValue(f));
    NEXT();
}

// ---- calls ----
L_CallSpread:
L_NewSpread:
L_SuperSpread: {
    // The arguments are in an array in the register after `this`: spread them over the window. (An odd count: it comes
    // after the arguments before it, half of the count, and is the source of `f(a, ...src)`, made into that array here unless
    // it is a plain array.)
    const std::uint32_t at = ins->b, from = at + 2 + (ins->c >> 1);
    if ((ins->c & 1) && (!arrayIterationIntact(vm, R[from]) ||
                         spreadHoles(static_cast<JSArray*>(asObject(R[from])), static_cast<JSArray*>(asObject(R[from]))->length))) {
        fr->pc = pc;
        const JSValue made = spreadSource(vm, R[from]);
        if (made.isException())
            FAIL();
        SET(from, made);
    }
    auto* list = static_cast<JSArray*>(asObject(R[from]));
    const std::uint32_t n = list->length;
    JSValue* window = R + from;
    fr->pc = pc;
    if (window + n + 8 > vm.stackEnd || n > (1u << 20)) {
        vm.throwError(ErrorCode::RangeError, "Too many arguments");
        FAIL();
    }
    spreadOverWindow(vm, window, list, n);
    vm.stackTop = std::max(vm.stackTop, window + n);  // the window may reach past this frame's registers
    callBase = at;
    callArgc = (ins->c >> 1) + n;
    callMode = ins->opcode() == Op::NewSpread ? 1 : ins->opcode() == Op::SuperSpread ? 2 : 0;
    goto do_call;
}
L_Call:
L_New:
L_SuperCall:
    callBase = ins->b;
    callArgc = ins->c;
    callMode = ins->opcode() == Op::New ? 1 : ins->opcode() == Op::SuperCall ? 2 : 0;
    if (callMode == 0)
        unwrapCall(vm, R, &callBase, &callArgc);
do_call: {
    const bool isNew = callMode == 1, isSuper = callMode == 2;
    if (!isNew && !isSuper)
        unwrapBound<Def>(vm, R, callBase, &callArgc);
    const std::uint32_t base = callBase, argc = callArgc;
    const JSValue callee = R[base];
    fr->pc = pc;
    // The arguments may reach past this frame's registers (a tail call moved them down to where a shorter call's were,
    // or bound arguments went before them). A scan clears the registers past `stackTop`, and what comes before the
    // callee's frame may allocate (its compilation, the arguments object, a rest array): the arguments are live up to there.
    vm.stackTop = std::max(R + code->nregs, R + base + 2 + argc);
    if (!isFunction(callee)) [[unlikely]] {
        if (isNew)
            vm.throwError(ErrorCode::TypeError, describe(vm, callee) + " is not a constructor");
        else
            notCallableAt(vm, callee, code, std::size_t(pc - code->code.data()) - 1);  // pc is past the call, as a frame keeps it
        FAIL();
    }
    auto* f = static_cast<JSFunction*>(asObject(callee));
    if (otherRealm(vm, f)) [[unlikely]] {
        // A function of another realm: that realm runs it (`VM::callAcross`).
        JSValue res = isNew     ? vm.construct(callee, &R[base + 2], argc)
                      : isSuper ? vm.construct(callee, &R[base + 2], argc, fr->newTarget)
                                : vm.callInternal(callee, R[base + 1], &R[base + 2], argc, false);
        vm.stackTop = R + code->nregs;
        argsDone(vm, vm.stackTop);
        if (res.isException())
            FAIL();
        SETP(ins->a, res);
        NEXT();
    }
    if (!(f->flags & JSFunction::kNative) && (f->code->flags & CodeBlock::kLazy)) [[unlikely]] {
        if (!vm.ensureCompiled(f))
            FAIL();
    }
    if (isSuper && !(f->flags & JSFunction::kNative) && (f->code->flags & CodeBlock::kImplicit))
        if (JSFunction* builtin = builtinUnderImplicit(vm, f))
            f = builtin;
    if (isNew) {
        const bool canConstruct = (f->flags & JSFunction::kNative) ? (f->flags & JSFunction::kConstructor) != 0
                                                                     : f->code->constructor;
        if (!canConstruct) {
            vm.throwError(ErrorCode::TypeError, describe(vm, callee) + " is not a constructor");
            FAIL();
        }
        JSObject* made;
        if (callee.bits == vm.promiseCtor.bits || (f->flags & JSFunction::kTypedCtor)) {
            // `new Promise`: the constructor makes its promise itself (`this` undefined, the new target Promise).
            made = nullptr;
        } else if (vm.prototypeAt2(f)) [[likely]] {
            // Every ordinary function once its `prototype` is made, and every class: `length`, `name`, `prototype`, ...
            const JSValue pv = *f->slotAt(2);
            Shape* root = vm.rootShapeFor(isObject(pv) ? asObject(pv) : vm.protos.object, 3);
            made = (f->flags & JSFunction::kNative) ? newNativeThis(vm, f, root) : vm.newThis(f, root);
        } else if (proxyOf(f)) {
            // A proxy makes no object: its trap or its target does, and that reads the `prototype`.
            made = nullptr;
        } else {
            JSValue protoValue = getProperty(vm, callee, vm.atoms.prototype);
            if (protoValue.isException())
                FAIL();
            Shape* root = vm.rootShapeFor(isObject(protoValue) ? asObject(protoValue) : vm.protos.object, 3);
            made = (f->flags & JSFunction::kNative) ? newNativeThis(vm, f, root) : vm.newThis(f, root);
            release(protoValue);
        }
        setReg<Def>(vm, R[base + 1], made ? toJSValue(made) : JSValue::undefined());
    }
    if (f->flags & JSFunction::kNative) {
        Rare* r = f->rare();
        vm.stackTop = std::max(R + code->nregs, R + base + 2 + argc);
        JSValue saved = vm.newTarget;
        vm.newTarget = isNew ? callee : isSuper ? fr->newTarget : JSValue::undefined();
        vm.nativeCallee = f;
        JSValue res = r->native(vm, R[base + 1], &R[base + 2], argc, r->nativeData);
        vm.newTarget = saved;
        vm.stackTop = R + code->nregs;
        argsDone(vm, vm.stackTop);
        if (res.isException())
            FAIL();
        if ((isNew || isSuper) && !isObject(res)) {
            release(res);
            res = R[base + 1];
            retain(res);
        } else if (isSuper && res != R[base + 1] && isObject(R[base + 1]) && !asObject(res)->isProto()) {
            // A built-in that makes its own object: it gets the prototype of the class being constructed.
            asObject(res)->setProto(vm, asObject(R[base + 1])->proto(vm));
        }
        SETP(ins->a, res);
        NEXT();
    }
    TICK();
    SCRIPT_VM_CENSUS(ScriptCalls);
    if ((isNew || isSuper) && (f->code->flags & CodeBlock::kImplicit)) {
        f = constructorToRun(vm, f);
        if ((f->code->flags & CodeBlock::kLazy) && !vm.ensureCompiled(f))
            FAIL();
    }
    CodeBlock* c = f->code;
    if ((c->flags & CodeBlock::kClassConstructor) && !isNew && !isSuper) [[unlikely]] {
        JSValue res = vm.callClass(toJSValue(f), R[base + 1], &R[base + 2], argc);
        vm.stackTop = R + code->nregs;
        argsDone(vm, vm.stackTop);
        if (res.isException())
            FAIL();
        SETP(ins->a, res);
        NEXT();
    }
    if (c->flags & CodeBlock::kGenerator) [[unlikely]] {
        JSValue made = vm.makeGenerator(f, R[base + 1], &R[base + 2], argc, awaitsResult(fr->pc, ins->a));
        vm.stackTop = R + code->nregs;
        argsDone(vm, R + code->nregs);
        if (made.isException())
            FAIL();
        SET(ins->a, made);
        NEXT();
    }
    // (No helper is asked for a function that a tail call came to: a chain of those stays in the interpreter, below.)
    if (!c->tier1 && !c->tier1Failed && (tailCarry || fr->tail ? c->callsMature(vm.tier1Threshold) : c->callsNear(vm.tier1Threshold))) {
        CodeBlock* d = tierUpBlock(vm, f, c);
        if (d == c)
            compileTier1(vm, c, When::Calls);
        c = d;
    }
    // A call of strict code whose result the function returns at once, with no handler around it (a tail call): the
    // function leaves first, and its caller makes the call in its place, so that a chain of such calls does not grow
    // the stack. The callee and its arguments move down to where the function and its arguments were. Compiled code
    // makes no tail calls: a function that a long chain of them reaches (`Frame::tail`) stays in the interpreter.
    if constexpr (!Step) {
        if (callMode == 0 && pc->opcode() == Op::Ret && pc->a == ins->a && ins->opcode() == Op::Call &&
            (code->flags & (CodeBlock::kStrict | CodeBlock::kGenerator | CodeBlock::kAsync)) == CodeBlock::kStrict && !handlerAround(code, std::uint32_t(ins - codeStart)) &&
            !fr->entry && !fr->construct && fr->borrow == 0 && fr > vm.frameBase && !c->tier1) {
            const Frame* up = fr - 1;
            if (up->pc && up->pc[-1].opcode() == Op::Call && up->pc[-1].a == fr->retDst && R > up->R) {
                tailCarry = std::uint16_t(fr->tail < 0xFFFF ? fr->tail + 1 : fr->tail);
                if (tailCarry >= 16)
                    c->tier1Failed = true;
                for (std::uint32_t i = 0; i <= argc; ++i) {
                    clearReg<Def>(R[i]);
                    R[i] = R[base + 1 + i];
                    R[base + 1 + i] = JSValue::undefined();
                }
                if (argc + 1 < code->nregs)
                    clearRegs<Def>(R, argc + 1, code->nregs);
                copyReg<Def>(R[-1], callee);  // (the last use of this function: its code may go with it)
                callBase = std::uint32_t(R - up->R) - 1;
                callArgc = argc;
                --vm.frameTop;
                fr = vm.frameTop - 1;
                LOAD_FRAME();
                ins = pc - 1;
                vm.stackTop = R + code->nregs;
                goto do_call;
            }
        }
    }
    JSValue* newR = R + base + 1;    if (c->prof.empty()) [[unlikely]]
        c->prof.assign(c->code.size() + c->nparams + 2, 0);
    if (!c->tier1) {
        // What the arguments are, for the compiler of this function.
        const std::size_t at = c->code.size();
        for (std::uint32_t k = 0; k < c->nparams; ++k)
            c->prof[at + k] |= k < argc ? profBit(R[base + 2 + k]) : std::uint8_t(8);
        if (c->flags & CodeBlock::kRestRegs)
            learnRest(vm, c, argc);
    }

    if (vm.frameTop >= vm.frameLimit || newR + c->nregs + 8 > vm.stackEnd || (c->tier1 && nativeStackLow())) [[unlikely]] {
        vm.throwError(ErrorCode::StackOverflow, "Maximum call stack size exceeded");
        FAIL();
    }
    if (!(c->flags & (CodeBlock::kStrict | CodeBlock::kArrow)) && !isObject(newR[0])) {
        if (newR[0].isNullish())
            copyReg<Def>(newR[0], toJSValue(vm.global));
        else
            setReg<Def>(vm, newR[0], toObject(vm, newR[0]));  // a primitive `this`: an object of it
    }
    const std::uint32_t keep = 1 + (argc < c->nparams ? argc : c->nparams);
    JSArray* argsArray = capturesArgs(c, argc) ? captureArgumentsFor(vm, c, newR + 1, argc, toJSValue(f)) : nullptr;
    // Past what is initialised the registers are fresh; below it, what this frame sits on top of may be the caller's dead
    // temporaries or arguments the callee has no parameter for, which let go of their values now.
    if (newR + c->nregs + 1 > vm.stackInit) [[unlikely]]
        vm.fillStack(newR + c->nregs + 1);  // one past: compiled code's test of the stack wants it
    {
        // All of the caller's registers above the arguments, not only those the callee's frame covers: a call this frame
        // makes in turn may reach past its end, and must find undefined there, not a dead temporary of this caller.
        // (A deferred frame: its own, as what is above it is not known to be undefined; a scan frees nothing a stale
        // register names.)
        JSValue* callerEnd = R + code->nregs;
        const std::uint32_t overlap = Def ? c->nregs : callerEnd > newR ? std::uint32_t(callerEnd - newR) : 0;
        for (std::uint32_t i = keep; i < overlap; ++i) {
            clearReg<Def>(newR[i]);
        }
        // Arguments past the parameters, if they sit beyond the caller's own registers.
        for (std::uint32_t i = std::max(keep, overlap); i < 1 + argc && i < c->nregs; ++i) {
            clearReg<Def>(newR[i]);
        }
    }
    if (argsArray) {
        // The array goes in the register after the parameters, which the clearing above left empty.
        if (newR + 1 + c->nparams >= vm.stackInit)
            vm.fillStack(newR + 2 + c->nparams);
        setReg<Def>(vm, newR[capturedAt(c)], toJSValue(argsArray));
    }
    *vm.frameTop++ = Frame{c, f, nullptr, newR, std::uint16_t(ins->a), 0, argc, isNew || isSuper, false, tailCarry,
                                          isNew ? callee : isSuper ? fr->newTarget : JSValue::undefined()};
    tailCarry = 0;
    if (c->tier1) {
        // Compiled code runs on the machine stack: the frame is its own entry, and the result comes back here.
        (vm.frameTop - 1)->entry = true;
        const JSValue res = enterTier1(vm, c->tier1, 0);
        vm.stackTop = R + code->nregs;
        argsDone(vm, vm.stackTop);
        if (res.isException())
            FAIL();
        SETP(ins->a, res);
        NEXT();
    }
    fr = vm.frameTop - 1;
    LOAD_FRAME();
    vm.stackTop = R + code->nregs;
    NEXT();
}
L_Ret: {
    JSValue result = R[ins->a];
    retain(result);
    if (fr->construct && !isObject(result)) {
        release(result);
        result = R[0];
        retain(result);
    }
    const std::uint32_t keep = 1 + (fr->argc < code->nparams ? fr->argc : code->nparams);
    clearRegs<Def>(R, keep, code->nregs);
    const bool entry = fr->entry;
    const std::uint16_t dst = fr->retDst;
    JSValue* calleeR = R;
    --vm.frameTop;
    if (entry) {
        (void)calleeR;
        return result;
    }
    fr = vm.frameTop - 1;
    LOAD_FRAME();
    vm.stackTop = R + code->nregs;
    argsDone(vm, vm.stackTop);
    if (!code->prof.empty())
        code->prof[std::size_t(pc - codeStart) - 1] |= profBit(result);
    SET(dst, result);
    NEXT();
}
L_Throw: {
    release(vm.exception);
    vm.exception = R[ins->a];
    retain(vm.exception);
    vm.exceptionCode = ErrorCode::Exception;
    SCRIPT_VM_CENSUS(ThrowCount);
    FAIL();
}
L_ThrowError: {
    vm.throwError(ErrorCode(ins->a), toUtf8(asString(K[ins->b])->text()));
    FAIL();
}

// ---- iteration ----
L_KeysOf: {
    fr->pc = pc;
    bool own;
    const JSValue keys = forInKeys(vm, R[ins->b], &own);
    if (keys.isException())
        FAIL();
    SET(ins->a, keys);
    COPY(ins->c, R[ins->b]);
    COPY(ins->c + 1, forInMark(vm, code, R[ins->b], own));
    NEXT();
}
L_ForInHas: {
    const JSValue mark = R[ins->b + 1];
    if (!mark.isUndefined())
        if (const std::uint32_t shape = asObject(R[ins->b])->h.shape; mark.bits == JSValue::int32(std::int32_t(shape)).bits || mark.bits == (vm.chainMark | shape))
            NEXT();
    fr->pc = pc;
    if (!code->prof.empty())
        code->prof[std::size_t(pc - codeStart) - 1] |= opt::kProfFailed;  // not the SSA tier's way here
    const int r = forInStill(vm, R[ins->b], R[ins->a]);
    if (r < 0)
        FAIL();
    if (r == 0)
        pc += ins->jump16();
    NEXT();
}
L_IterInit: {
    const JSValue src = R[ins->b];
    if (!arrayIterationIntact(vm, src) && !stringIterationIntact(vm, src) && !typedIterationIntact(vm, src)) {
        fr->pc = pc;
        JSValue iterator, next;
        if (bi::tableWalk(vm, src, &next)) {
            retain(src);
            iterator = src;
            setReg<Def>(vm, R[ins->a + 1], next);
            setReg<Def>(vm, R[ins->a], iterator);
            NEXT();
        }
        if (!iteratorOf(vm, src, &iterator, &next))
            FAIL();
        // Registers a and a+1: the iterator and its `next`; the pair is an index for an array, a typed array or a string.
        setReg<Def>(vm, R[ins->a + 1], keptNext(vm, next));
        setReg<Def>(vm, R[ins->a], iterator);
        NEXT();
    }
    // Registers a and a+1: the sequence and the next index.
    const JSValue keep = src;
    retain(keep);
    setReg<Def>(vm, R[ins->a + 1], JSValue::int32(0));
    setReg<Def>(vm, R[ins->a], keep);
    NEXT();
}
L_NewThis: {
    // (The function is a script constructor: `JNotCode` before it said so.)
    fr->pc = pc;
    JSValue made = jitNewThisValue(vm, R[ins->b]);
    if (made.isException())
        FAIL();
    setReg<Def>(vm, R[ins->a], made);
    NEXT();
}
L_JNotPairs: {
    const bool pairs = pairIterator(vm, R[ins->a], R[ins->a + 1]);
    if (!code->prof.empty())
        code->prof[std::size_t(pc - codeStart) - 1] |= pairs ? kPairsSeen : kOthersSeen;
    if (!pairs)
        pc += ins->jump();
    NEXT();
}
L_JNotAwaited: {
    JSValue v;
    if (!awaitedHere(vm, fr, R[ins->a], &v))
        pc += ins->jump16();
    NEXT();
}
L_AsyncEnter:
    if (vm.jobFrame && vm.jobFrame == fr - 1)
        jitAsyncEnter(&vm);
    NEXT();
L_AsyncLeave:
    if (vm.jobFrame == fr)
        vm.jobFrame = fr - 1;
    NEXT();
L_GenNew: L_AsyncStop:
    fr->pc = pc;
    setReg<Def>(vm, R[ins->a], startStopped(vm, code, R, *ins));
    NEXT();
L_AsyncRet: L_AsyncFail:
    fr->pc = pc;
    setReg<Def>(vm, R[ins->a], asyncEnd(vm, *ins, R[ins->b]));
    NEXT();
L_AwaitVal: {
    JSValue v;
    bi::awaitedAtOnce(vm, R[ins->b], &v);
    copyReg<Def>(R[ins->a], v);
    NEXT();
}
L_IterPair:
    fr->pc = pc;
    if (!iterPair(vm, R, *ins))
        FAIL();
    NEXT();
L_IterNext: {
    const std::uint32_t it = ins->b;
    if (bi::walksTable(R[it], R[it + 1])) {
        JSValue item = bi::tableWalkItem(vm, R[it], &R[it + 1]);
        if (item.isHole()) {
            R[it + 1] = JSValue::undefined();
            if (ins->c)
                item = JSValue::undefined();
        }
        SET(ins->a, item);
        NEXT();
    }
    if (!R[it + 1].isInt32()) [[unlikely]] {
        fr->pc = pc;
        if (nextMissing(vm, R[it + 1])) {
            clearReg<Def>(R[it + 1]);
            FAIL();
        }
        if (!isFunction(R[it + 1])) {
            // Finished already.
            COPY(ins->a, ins->c ? JSValue::undefined() : JSValue::hole());
            NEXT();
        }
        JSValue value;
        const int step = iteratorStep(vm, R[it], R[it + 1], &value);
        if (step <= 0) {
            // Done, or `next` itself failed: either way the iterator is not closed afterwards.
            clearReg<Def>(R[it + 1]);
            if (step < 0)
                FAIL();
            COPY(ins->a, ins->c ? JSValue::undefined() : JSValue::hole());
        } else {
            SET(ins->a, value);
        }
        NEXT();
    }
    const JSValue src = R[it];
    const std::int32_t index = R[it + 1].asInt32();
    JSValue out = JSValue::undefined();
    bool owned = false, done;
    std::int32_t step = 1;
    if (isArray(src)) {
        auto* a = static_cast<JSArray*>(asObject(src));
        done = std::uint32_t(index) >= a->length;
        if (!done && !a->holeAt(index)) {
            out = a->get(index);
        } else if (!done) {
            fr->pc = pc;
            out = bi::readHole(vm, a, std::uint32_t(index));
            if (out.isException())
                FAIL();
            owned = true;
        }
    } else if (isObject(src)) {
        fr->pc = pc;
        out = sparseStep(vm, src, std::uint32_t(index), &done);
        if (out.isException())
            FAIL();
        owned = !done;
    } else {
        StringCell* s = asString(src);
        done = std::uint32_t(index) >= s->length;
        if (!done) {
            fr->pc = pc;
            const StringView text = s->text();
            std::size_t n = 1;
            if (base::isHighSurrogate(text[std::size_t(index)]) && std::size_t(index) + 1 < text.size() &&
                base::isLowSurrogate(text[std::size_t(index) + 1]))
                n = 2;
            out = makeString(vm, text.substr(std::size_t(index), n));
            owned = true;
            step = std::int32_t(n);
        }
    }
    if (done) {
        // A pattern reads undefined past the end; a loop is told to stop by the hole.
        if (!ins->c)
            out = JSValue::hole();
        else
            R[it + 1] = JSValue::int32(kIterEnded);
    } else {
        R[it + 1] = JSValue::int32(index + step);
    }
    if (owned)
        SET(ins->a, out);
    else
        COPY(ins->a, out);
    NEXT();
}

L_NewPrivateName: {
    JSValue sym = vm.newSymbol(static_cast<StringCell*>(atoms[ins->b])->text(), true);
    static_cast<ecmascript::SymbolCell*>(sym.asCell())->isPrivate = true;
    SET(ins->a, sym);
    NEXT();
}
L_DefPrivate: {
    fr->pc = pc;
    JSObject* target = asObject(R[ins->a]);
    if (target->findOwn(vm, R[ins->b].asCell())) {
        vm.throwError(ErrorCode::TypeError, "Cannot initialize " + privateName(R[ins->b]) + " twice on the same object");
        FAIL();
    }
    if (privateRefused(vm, target)) [[unlikely]]
        FAIL();
    retain(R[ins->c]);
    target->putOwn(vm, R[ins->b].asCell(), R[ins->c], attr::kWritable);
    NEXT();
}
L_DefPrivMethod:
L_DefPrivGetter:
L_DefPrivSetter: {
    fr->pc = pc;
    JSObject* target = asObject(R[ins->a]);
    const Op which = ins->opcode();
    if (privateDefinedBefore(vm, target, R[ins->b].asCell(), which)) {
        vm.throwError(ErrorCode::TypeError, "Cannot initialize private methods of class twice on the same object");
        FAIL();
    }
    if (privateRefused(vm, target)) [[unlikely]]
        FAIL();
    if (which == Op::DefPrivMethod) {
        retain(R[ins->c]);
        target->putOwn(vm, R[ins->b].asCell(), R[ins->c], 0);
    } else {
        initAccessor(vm, target, R[ins->b].asCell(), R[ins->c], which == Op::DefPrivGetter, attr::kConfigurable);
    }
    NEXT();
}
L_ToKey: {
    fr->pc = pc;
    JSValue prim = toPrimitive(vm, R[ins->b], true);
    if (prim.isException())
        FAIL();
    Key key = toPropertyKey(vm, prim);
    release(prim);
    if (!key)
        FAIL();
    SET(ins->a, JSValue::cell(key));
    NEXT();
}
L_ToObject: {
    fr->pc = pc;
    const JSValue object = toObject(vm, R[ins->b]);
    if (object.isException())
        FAIL();
    SET(ins->a, object);
    NEXT();
}
L_WithHas: {
    fr->pc = pc;
    const int r = withHas(vm, R[ins->b], atoms[ins->c]);
    if (r < 0)
        FAIL();
    SET(ins->a, JSValue::boolean(r != 0));
    NEXT();
}
L_WithStill: {
    fr->pc = pc;
    const bool has = hasProperty(vm, R[ins->b], atoms[ins->c]);
    if (!vm.exception.isUndefined())
        FAIL();
    SET(ins->a, JSValue::boolean(has));
    NEXT();
}
L_DisposeNew: {
    SET(ins->a, newDisposeScope(vm));
    NEXT();
}
L_DisposeAdd: {
    fr->pc = pc;
    if (!disposeAdd(vm, R[ins->a], R[ins->b], ins->c != 0))
        FAIL();
    NEXT();
}
L_DisposeStep: {
    fr->pc = pc;
    const JSValue awaited = disposeStep(vm, R[ins->b]);
    if (awaited.isException())
        FAIL();
    SET(ins->a, awaited);
    NEXT();
}
L_DisposeFail: {
    disposeFail(vm, R[ins->a], R[ins->b]);
    NEXT();
}
L_GetHome: {
    Rare* rr = fn->rare();
    COPY(ins->a, rr && isObject(rr->home) ? rr->home : JSValue::undefined());
    NEXT();
}
L_SetHome: {
    auto* f = static_cast<JSFunction*>(asObject(R[ins->a]));
    Rare& rr = f->leafRareOf(vm);
    release(rr.home);
    rr.home = R[ins->b];
    retain(rr.home);
    NEXT();
}
L_NewRegExp: {
    fr->pc = pc;
    JSValue r = regExpArgument(ins) ? bi::argRegExpLiteral(vm, R[ins->a - 2], R[ins->a - 1], K[ins->b], K[ins->c])
                                    : bi::newRegExpLiteral(vm, K[ins->b], K[ins->c]);
    if (r.isException())
        FAIL();
    SET(ins->a, r);
    NEXT();
}
L_SharedRegExp: {
    // A literal that is only the receiver of `test` or `exec`: the one RegExp of its site, while nothing can tell.
    fr->pc = pc;
    JSValue r = bi::sharedRegExpLiteral(vm, K[ins->b], K[ins->c]);
    if (r.isException())
        FAIL();
    SET(ins->a, r);
    NEXT();
}
L_AsyncIterInit: {
    // `for await` and `yield*` in an async generator: the object's async iterator, or its sync one wrapped to look async.
    fr->pc = pc;
    const JSValue src = R[ins->b];
    if (isObject(src) && asyncGeneratorPristine(vm, asObject(src))) {
        // Its own async iterator, with its own `next`: nothing looked up, nothing called.
        COPY(ins->a + 1, vm.origAsyncGenNext);
        COPY(ins->a, src);
        NEXT();
    }
    if (src.isNullish()) {
        vm.throwError(ErrorCode::TypeError, describe(vm, src) + " is not async iterable");
        FAIL();
    }
    JSValue method = ins->c ? R[ins->c] : getProperty(vm, src, vm.atoms.symAsyncIterator);
    if (method.isException())
        FAIL();
    if (ins->c)
        retain(method);
    JSValue iterator, next;
    if (isFunction(method)) {
        iterator = vm.call(method, src, nullptr, 0);
        release(method);
        if (iterator.isException())
            FAIL();
        if (!isObject(iterator)) {
            release(iterator);
            vm.throwError(ErrorCode::TypeError, "Result of the Symbol.asyncIterator method is not an object");
            FAIL();
        }
        next = getProperty(vm, iterator, vm.atoms.next);
        if (next.isException()) {
            release(iterator);
            FAIL();
        }
    } else {
        // A method that is there and not callable is an error; only an absent one falls back to the sync iterator.
        const bool absent = method.isNullish();
        release(method);
        if (!absent) {
            vm.throwError(ErrorCode::TypeError, describe(vm, src) + "[Symbol.asyncIterator] is not a function");
            FAIL();
        }
        Handle syncIt, syncNext;
        if (!bi::getIterator(vm, src, &syncIt, &syncNext))
            FAIL();
        iterator = bi::asyncFromSyncIterator(vm, syncIt.get(), syncNext.get());
        if (iterator.isException())
            FAIL();
        next = getProperty(vm, iterator, vm.atoms.next);
        if (next.isException()) {
            release(iterator);
            FAIL();
        }
    }
    setReg<Def>(vm, R[ins->a + 1], next);
    setReg<Def>(vm, R[ins->a], iterator);
    NEXT();
}
L_CheckObject:
    if (!isObject(R[ins->a])) [[unlikely]] {
        fr->pc = pc;
        vm.throwError(ErrorCode::TypeError, ins->b == 1   ? "Result of the Symbol.asyncIterator method is not an object"
                                            : ins->b == 2 ? "Result of the Symbol.iterator method is not an object"
                                            : ins->b == 3 ? "iterator.return() did not return an object"
                                                          : "Iterator result " + describe(vm, R[ins->a]) + " is not an object");
        FAIL();
    }
    NEXT();
L_IterClose: {
    const std::uint32_t it = ins->a;
    if (bi::walksTable(R[it], R[it + 1])) [[unlikely]] {
        const JSValue iterator = bi::tableWalkIterator(vm, R[it], R[it + 1]);
        R[it + 1] = JSValue::undefined();
        if (iterator.isUndefined())
            NEXT();
        setReg<Def>(vm, R[it], iterator);
        R[it + 1] = vm.noNext;  // (it is still to be closed)
        if constexpr (!Def)
            retain(vm.noNext);
    }
    if (!isFunction(R[it + 1]) && R[it + 1] != vm.noNext)
        NEXT();
    const bool quiet = ins->b != 0;
    const JSValue iterator = R[it];
    {
        clearReg<Def>(R[it + 1]);
    }
    fr->pc = pc;
    if (!closeIterator(vm, iterator)) {
        if (!quiet)
            FAIL();
        vm.clearException();
    }
    NEXT();
}
L_Await:
    if (awaitInPlace<Def>(vm, fr, ins))
        NEXT();
L_YieldDelegate:
L_Yield:
    return suspendFrame<Def>(vm, fr, ins);

throw_: {
    // Unwind: the innermost handler that covers the instruction that threw, in this frame or the callers'.
    for (;;) {
        const std::size_t at = std::size_t(fr->pc - code->code.data()) - 1;
        const Handler* found = nullptr;
        for (const Handler& h : code->handlers)
            if (at >= h.start && at < h.end && !(h.isCatch && isReturnMarker(vm.exception))) {
                found = &h;
                break;
            }
        if (found) {
            const JSValue thrown = vm.exception;
            vm.exception = JSValue::undefined();
            vm.exceptionCode = ErrorCode::Ok;
            setReg<Def>(vm, R[found->reg], thrown);
            pc = codeStart + found->target;
            NEXT();
        }
        const std::uint32_t keep = 1 + (fr->argc < code->nparams ? fr->argc : code->nparams);
        clearRegs<Def>(R, keep, code->nregs);
        const bool entry = fr->entry;
        --vm.frameTop;
        if (entry)
            return JSValue::exception();
        fr = vm.frameTop - 1;
        code = fr->code;
        codeStart = code->code.data();
        R = fr->R;
        fn = fr->fn;
        pc = fr->pc;  // just after the call that failed
        K = code->consts.data();
        atoms = code->atoms.data();
        vm.stackTop = R + code->nregs;
    }
}
#undef LOAD_FRAME
#undef DISPATCH
#undef NEXT
#undef TICK
#undef LOOP_TICK
#undef TAKE16
#undef SET
#undef SETP
#undef COPYP
#undef COPY
#undef FAIL
#undef STRICT
}

JSValue run(VM& vm)
{
    return runImpl<false, true>(vm, nullptr);
}

}  // namespace

namespace {
void noteElem(CodeBlock* code, std::uint32_t index, JSValue base);
}  // namespace

void noteElemBase(CodeBlock* code, std::uint32_t index, JSValue base)
{
    noteElem(code, index, base);
}

std::uint64_t stepInstruction(VM& vm, std::uint32_t index)
{
    Frame* fr = vm.frameTop - 1;
    const Ins* at = fr->code->code.data() + index;
    const Ins* fall = at + ((index + 1 < fr->code->code.size() && at[1].opcode() == Op::Cache) ? 2 : 1);
    // A comparison of two strings runs nothing.
    const Op op = at->opcode();
    if (op >= Op::JLt && op <= Op::JNotGe && isString(fr->R[at->a]) && isString(fr->R[at->b])) {
        const bool negated = op >= Op::JNotLt;
        const Op rel = Op(int(Op::Lt) + int(op) - int(negated ? Op::JNotLt : Op::JLt));
        const bool holds = relational(vm, rel, fr->R[at->a], fr->R[at->b]) != 0;
        fr->pc = holds == negated ? at + 1 : at + 1 + at->jump16();
        return holds == negated ? kStepFall : kStepJump;
    }
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
    // STEPS=n: after n steps in all, the places that take most of them.
    if (static const char* const e = std::getenv("STEPS"); e) {
        static std::map<std::pair<CodeBlock*, std::uint32_t>, std::uint32_t> all;
        static const std::uint32_t from = std::uint32_t(std::atoi(e));
        static std::uint32_t n = 0;
        if (++n > from)
            ++all[{fr->code, index}];
        if (n == 2 * from) {
            std::vector<std::pair<std::uint32_t, std::pair<CodeBlock*, std::uint32_t>>> top;
            for (const auto& [k, v] : all)
                top.push_back({v, k});
            std::sort(top.rbegin(), top.rend());
            for (std::size_t i = 0; i < top.size() && i < 40; ++i)
                std::fprintf(stderr, "STEP %5.1f%% %s:%u @%u %s\n", 100. * top[i].first / from, top[i].second.first->name ? toUtf8(static_cast<StringCell*>(top[i].second.first->name)->text()).c_str() : "-", std::uint32_t(top[i].second.first->code.size()), top[i].second.second, opName(top[i].second.first->code[top[i].second.second].opcode()));
        }
    }
#endif
    fr->pc = at;
    // (Nothing follows a `throw`: what comes next in the code may be its own handler, which a generator's step begins right there.)
    return runImpl<true, true>(vm, op == Op::Throw || op == Op::ThrowError ? nullptr : fall).bits;
}


// ------------------------------------------------- helpers for compiled code ---
// What the interpreter does for one instruction, without the dispatch: compiled code calls these where it has no template
// of its own, or for what a template gives up on. Each returns 1 when done and 0 for an exception (pending, the frame's
// pc set just after the instruction), as the handlers above do. They must agree with the handlers.

namespace {
struct JitCtx
{
    Frame* fr;
    CodeBlock* code;
    const Ins* ins;
    JSValue* R;
    Key* atoms;
    std::uint16_t cacheId;
    InlineCache* ic(InlineCache& scratch) const { return cacheId == kNoCache ? &scratch : &code->caches[cacheId]; }
};

/// The kind of an array, as `noteElem` keeps it.
std::uint16_t arrayBit(const JSObject* list) noexcept
{
    return list->h.cls == std::uint8_t(ObjClass::IntArray) ? elemprof::kIntArray : list->h.cls == std::uint8_t(ObjClass::NumArray) ? elemprof::kNumArray : elemprof::kArray;
}

/// What an element access the baseline code did not finish found as its base, for the optimizing compiler.
void noteElem(CodeBlock* code, std::uint32_t index, JSValue base)
{
    if (index >= code->elemProf.size())
        return;
    std::uint16_t bit = isString(base) ? elemprof::kString : elemprof::kOther;
    if (isObject(base)) {
        JSObject* o = asObject(base);
        if (o->cls() == ObjClass::Array) {
            bit = arrayBit(o);
        } else if (o->cls() == ObjClass::Arguments) {
            bit = elemprof::kArguments;
        } else if (o->cls() == ObjClass::TypedArray) {
            const ElemKind k = static_cast<JSTypedArray*>(o)->kind;
            bit = k == ElemKind::Float64 ? elemprof::kFloat64 : k == ElemKind::Int32 ? elemprof::kInt32
                : k == ElemKind::Uint8 ? elemprof::kUint8 : elemprof::kOtherTyped;
            if (bit == elemprof::kOtherTyped && std::uint8_t(k) < 8 && index < code->elemKinds.size())
                code->elemKinds[index] |= std::uint8_t(1u << std::uint8_t(k));
        }
    }
    code->elemProf[index] |= bit;
}

#if defined(SCRIPT_JIT_ENV_OVERRIDE)
/// HELPERS=n: after n calls of the helpers that compiled code calls for what it does not do itself, the places of the next n.
void countHelper(CodeBlock* code, std::uint32_t index, unsigned long from)
{
    static std::unordered_map<std::uint64_t, std::pair<std::string, unsigned long>> all;
    static unsigned long n = 0;
    static std::chrono::steady_clock::time_point start;
    if (++n == from)
        start = std::chrono::steady_clock::now();
    if (n <= from || n > 2 * from)
        return;
    auto& at = all[std::uint64_t(reinterpret_cast<std::uintptr_t>(code)) << 16 ^ index];
    if (!at.second++) {
        const InlineSite* const in = code->siteAt(index);
        const auto name = [](const CodeBlock* c) {
            return (c->name ? toUtf8(static_cast<StringCell*>(c->name)->text()) : std::string("anon")) + ":" + std::to_string(c->lines.empty() ? 0u : unsigned(positionLine(c->lines[0])));
        };
        at.first = std::string(opName(code->code[index].opcode())) + " @" + std::to_string(index) + " " + (in && in->callee ? name(in->callee) + " in " : "") + name(code);
    }
    if (n < 2 * from)
        return;
    std::vector<std::pair<unsigned long, std::string>> top;
    for (const auto& [k, v] : all)
        top.push_back({v.second, v.first});
    std::sort(top.rbegin(), top.rend());
    std::fprintf(stderr, "HELPER calls each ms: %.0f\n", double(from) / std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
    for (std::size_t i = 0; i < top.size() && i < 60; ++i)
        std::fprintf(stderr, "HELPER %5.2f%% %s\n", 100. * double(top[i].first) / double(from), top[i].second.c_str());
}
#endif

inline JitCtx jitCtx(VM& vm, std::uint32_t index, bool hasCache)
{
    Frame* fr = vm.frameTop - 1;
    CodeBlock* code = fr->code;
    const Ins* ins = code->code.data() + index;
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
    if (static const char* const e = std::getenv("HELPERS"); e) [[unlikely]]
        countHelper(code, index, std::strtoul(e, nullptr, 10));
#endif
    fr->pc = ins + (hasCache ? 2 : 1);
    vm.stackTop = fr->R + code->nregs;
    return JitCtx{fr, code, ins, fr->R, code->atoms.data(), hasCache ? ins[1].a : std::uint16_t(kNoCache)};
}
}  // namespace

namespace {
/// Tell the baseline code of instruction `at` where the global object keeps the data property whose slot is `slot`.
void noteGlobalSlot(VM& vm, CodeBlock* code, std::uint32_t at, JSValue* slot)
{
    if (at >= code->globalRecs.size())
        return;
    JSObject* g = vm.global;
    JSValue* inl = g->inl();
    CodeBlock::GlobalRec& r = code->globalRecs[at];
    r.index = slot >= inl && slot < inl + g->h.aux ? std::uint32_t(slot - inl) : std::uint32_t(slot - g->slots) + g->h.aux;
    r.epoch = vm.globalEpoch;
}
}  // namespace

int jitPutGlobal(VM& vm, std::uint32_t index)
{
    JitCtx c = jitCtx(vm, index, true);
    const Ins* ins = c.ins;
    Key key = c.atoms[ins->a];
    JSObject* g = vm.global;
    std::uint8_t attrs = 0;
    Key own = key;
    JSValue* slot = vm.globalVar(*c.code, key, &attrs, &own);
    if (own != key && !lexicalWritable(vm, key, attrs))
        return 0;
    if (slot && (attrs & attr::kWritable) && !(attrs & attr::kAccessor)) {
        noteGlobalSlot(vm, c.code, index, slot);
        const JSValue old = *slot;
        *slot = c.R[ins->b];
        vm.slotWritten(g, slot);
        retain(*slot);
        release(old);
        return 1;
    }
    const bool strict = c.code->strictAt(index);
    if (!slot && strict && !hasProperty(vm, toJSValue(g), key)) {
        vm.throwError(ErrorCode::ReferenceError, toUtf8(static_cast<StringCell*>(key)->text()) + " is not defined");
        return 0;
    }
    if (!setProperty(vm, toJSValue(g), key, c.R[ins->b], strict) && !vm.exception.isUndefined())
        return 0;
    return 1;
}

int jitGetGlobal(VM& vm, std::uint32_t index)
{
    JitCtx c = jitCtx(vm, index, true);
    const Ins* ins = c.ins;
    Key key = c.atoms[ins->b];
    InlineCache scratch;
    InlineCache& ic = *c.ic(scratch);
    JSObject* g = vm.global;
    std::uint8_t attrs = 0;
    Key own = key;
    JSValue* slot = vm.globalVar(*c.code, key, &attrs, &own);
    if (slot && !(attrs & attr::kAccessor)) {
        if (std::uint8_t at = 0; c.cacheId != kNoCache) {
            if (const std::int32_t place = cachedOwnIndex(vm, g, own, &at); place >= 0) {
                ic.shape = g->h.shape;
                ic.index = std::uint32_t(place);
            }
        }
        noteGlobalSlot(vm, c.code, index, slot);
        copyReg(vm, c.R[ins->a], *slot);
        return 1;
    }
    if (own != key) {
        JSValue v;
        if (!hostAccessor(vm, *c.code, key, own, &v))
            return 0;
        setReg(vm, c.R[ins->a], v);
        return 1;
    }
    if (!hasProperty(vm, toJSValue(g), key)) {
        if (ins->opcode() == Op::GetGlobalOrUndef) {
            setReg(vm, c.R[ins->a], JSValue::undefined());
            return 1;
        }
        vm.throwError(ErrorCode::ReferenceError, toUtf8(static_cast<StringCell*>(key)->text()) + " is not defined");
        return 0;
    }
    JSValue v = getProperty(vm, toJSValue(g), key);
    if (v.isException())
        return 0;
    setReg(vm, c.R[ins->a], v);
    return 1;
}

int jitGetSuperProp(VM& vm, std::uint32_t index)
{
    JitCtx c = jitCtx(vm, index, false);
    const Ins* ins = c.ins;
    Rare* rr = c.fr->fn ? c.fr->fn->rare() : nullptr;
    JSObject* const home = rr && isObject(rr->home) ? asObject(rr->home) : nullptr;
    JSObject* const start = home ? home->proto(vm) : nullptr;
    if (!start) {
        vm.throwError(ErrorCode::TypeError, "Cannot read properties of null (reading a property through 'super')");
        return 0;
    }
    const Key key = c.atoms[ins->b];
    // A data property of an ordinary object on the chain: remembered for the compiled code, by slot.
    if (index < c.code->superCaches.size()) {
        // The cell first: making it may move the slots of the objects on the chain.
        ValidityCell* cell = vm.validityOf(home);
        for (JSObject* p = start; p; p = p->proto(vm)) {
            if (p->cls() != ObjClass::Plain && p->cls() != ObjClass::Function)
                break;
            std::uint8_t attrs = 0;
            JSValue* slot = p->findOwn(vm, key, &attrs);
            if (!slot)
                continue;
            if (!(attrs & attr::kAccessor) && cell->valid) {
                SuperCache& sc = c.code->superCaches[index];
                vm.retainValidity(cell);
                if (sc.validity)
                    vm.releaseValidity(sc.validity);
                sc = SuperCache{home, slot, cell};
                copyReg(vm, c.R[ins->a], *slot);
                return 1;
            }
            break;
        }
    }
    JSValue v = getPropertyFrom(vm, start, c.R[ins->c], key);
    if (v.isException())
        return 0;
    setReg(vm, c.R[ins->a], v);
    return 1;
}

/// What the megamorphic table would say of `key` on `o`, when it can say it: without the cells that tell how long that holds
/// where only the answer now is asked for (`!lasting`).
static bool megaFindRead(VM& vm, JSObject* o, Key key, bool lasting, MegaEntry* out) noexcept
{
    if (!vm.megaRead || o->cls() == ObjClass::Arguments)
        return false;
    // A name that is an index, or a typed array's, and `length` may be answered by elements: only that a plain object has none is
    // kept, and where it has a `length`. What has elements has no slots in place, or it is a String, whose shape no plain object has (`setProto`, `stringCtor`).
    double numeric;
    const bool isLength = key == vm.atoms.length, element = isLength || (key->kind == detail::CellKind::String && canonicalNumericIndex(key, &numeric));
    if (element && (o->cls() != ObjClass::Plain || !o->h.aux || o->isDictionary(vm)))
        return false;
    // A dictionary only once a site's cache took it (the table does not count its reads: a dictionary marked cached gives
    // up its shape for a new one on every delete).
    if (o->isDictionary(vm) && !(o->shapeOf(vm)->flags & Shape::kCachedDict))
        return false;
    std::uint8_t attrs = 0;
    std::int32_t index = cachedOwnIndex(vm, o, key, &attrs);
    JSObject* holder = nullptr;
    ValidityCell* cell = nullptr;
    ValidityCell* absent = nullptr;
    if (element && index >= 0 && !isLength)
        return false;
    if (index < 0) {
        // A dictionary receiver (one a site's cache took) that lacks the key: while it gains none, the prototypes answer.
        const bool dict = o->isDictionary(vm);
        if (!cacheable(vm, o) && !dict)
            return false;
        for (JSObject* p = o->proto(vm); p; p = p->proto(vm)) {
            if (isLength && answersForKeys(p))
                return false;
            // A prototype that is a dictionary (one with very many methods) keeps a key's slot while the chain's
            // validity holds: its changes invalidate it.
            const bool dictProto = p->isDictionary(vm) && !proxyOf(p) &&
                                   !(p->cls() == ObjClass::Function && (static_cast<JSFunction*>(p)->flags & JSFunction::kLazyProps));
            if (!cacheable(vm, p) && !dictProto)
                return false;
            if (dictProto) {
                const Dictionary& d = *p->rare()->dict;
                index = d.find(key);
                if (index >= 0)
                    attrs = d.entries[std::uint32_t(index)].attrs;
            } else {
                index = p->shapeOf(vm)->indexOf(key, &attrs);
            }
            if (index >= 0) {
                holder = p;
                break;
            }
        }
        if (element && holder && !isLength)
            return false;
        if (!holder) {
            // Nowhere: undefined, as long as the prototypes stay as they are.
            for (JSObject* p = o; p; p = p->proto(vm))
                if (answersFor(vm, p, key))
                    return false;
            // (An object without a prototype: its shape alone says so. The compiled code asks for a holder, which it does not
            // read, and a cell.)
            if (!(holder = o->proto(vm)) && !(holder = vm.protos.object))
                return false;
            index = std::int32_t(VM::kMegaAbsent);
            attrs = 0;
        }
        try {
            JSObject* const first = o->proto(vm);
            cell = !lasting ? nullptr : first ? vm.validityOf(first) : vm.noProtoCell();
        } catch (...) {
            return false;
        }
        if (cell && !cell->valid)
            return false;
        if (dict && lasting) {
            try {
                absent = vm.absenceOf(o);
            } catch (...) {
                return false;
            }
        }
    }
    JSValue value = JSValue::undefined();
    const bool getter = (attrs & attr::kAccessor) != 0;
    if (getter) {
        // (An own one may be replaced with no word to the shape; what replaces an inherited one ends the validity of the chain.)
        Key name = nullptr;
        if (!holder || !cacheable(vm, o) || !plainGetter(vm, *holder->slotAt(std::uint32_t(index)), &name, &value))
            return false;
        index = std::int32_t(VM::kMegaValue);
        if (name) {
            index = o->shapeOf(vm)->indexOf(name, &attrs);
            if (index < 0 || (attrs & attr::kAccessor))
                return false;
            holder = nullptr;
        }
    }
    *out = MegaEntry{getter, std::uint32_t(index), key, holder, cell, absent, value, 0, {}, {}};
    return true;
}

/// The value `e` says objects read, and `o` is one of.
static JSValue megaValue(const MegaEntry& e, JSObject* o) noexcept
{
    return e.index >= VM::kMegaValue ? e.value : *(e.holder ? e.holder : o)->slotAt(e.index);
}

const TextPlan* textPlanOf(VM& vm, JSObject* o) noexcept
{
    const std::uint32_t id = o->h.shape;
    TextPlan& plan = vm.textPlans[id % std::size(vm.textPlans)];
    if (plan.shape == id && (!plan.validity || plan.validity->valid))
        return plan.toString ? &plan : nullptr;
    if (o->cls() != ObjClass::Plain || o->isDictionary(vm) || std::exchange(vm.textMissed, id) != id)
        return nullptr;
    if (plan.validity)
        vm.releaseValidity(plan.validity);
    plan = TextPlan{};
    plan.shape = id;
    // Where the prototypes have `key`: a slot, or `VM::kMegaAbsent`.
    const auto inherited = [&](Key key, MegaEntry* e) { return megaFindRead(vm, o, key, true, e) && e->validity && !e->getter && !e->absent; };
    MegaEntry text, value, exotic, tag;
    if (!inherited(vm.atoms.toString_, &text) || text.index >= VM::kMegaValue || !inherited(vm.atoms.valueOf_, &value) || value.index >= VM::kMegaValue ||
        !inherited(vm.atoms.symToPrimitive, &exotic) || exotic.index != VM::kMegaAbsent)
        return nullptr;
    plan.untagged = inherited(vm.atoms.symToStringTag, &tag) && tag.index == VM::kMegaAbsent;
    vm.retainValidity(plan.validity = text.validity);
    plan.toString = text.holder->slotAt(text.index);
    plan.valueOf = value.holder->slotAt(value.index);
    return &plan;
}

static void megaKeepRead(VM& vm, JSObject* o, const MegaEntry& now) noexcept
{
    const std::uint64_t tag = VM::megaTag(o->h.shape, now.key);
    std::uint32_t i = VM::megaReadSlot(o->h.shape, now.key);
    if (const std::uint64_t had = vm.megaRead->place[i].tag; had && had != tag)
        i = VM::megaSecond(i);
    if (now.validity)
        vm.retainValidity(now.validity);
    if (now.absent)
        vm.retainValidity(now.absent);
    detail::incRef(now.key);
    vm.megaDrop(i);
    MegaEntry& e = vm.megaRead->entry[i];
    e = now;
    vm.megaLink(i);
    // (Objects of a shape have as many slots in place: each number has its tree. What moves a prototype's others ends the
    // validity of its chain.)
    std::int64_t where;
    if (e.index >= VM::kMegaValue)
        where = reinterpret_cast<std::int64_t>(&e.value);
    else if (e.holder)
        where = reinterpret_cast<std::int64_t>(e.holder->slotAt(e.index));
    else if (e.index < o->h.aux)
        where = std::int64_t(JSObject::kHeaderBytes + 8 * e.index);
    else
        where = -8 - 8 * std::int64_t(e.index - o->h.aux);
    vm.megaRead->place[i] = MegaPlace{tag, where};
}

/// After a read of `key` on `o` found a data property where a cache may say so: remember it in the megamorphic table.
void megaLearnRead(VM& vm, JSObject* o, Key key) noexcept
{
    MegaEntry now;
    if (!vm.megaRead || vm.megaOf(o->h.shape, key) || !megaFindRead(vm, o, key, true, &now))
        return;
    megaKeepRead(vm, o, now);
}

static std::uint64_t megaReadOf(const JSObject* o, Key key) noexcept
{
    return std::uint64_t(o->h.shape) << 32 | std::uint32_t(reinterpret_cast<std::uintptr_t>(key));
}

/// Whether the read the table did not know missed there before, with no other in its place since. A shape that is read once
/// (of a class made for one object) is not worth an entry.
static bool megaMissedAgain(VM& vm, const JSObject* o, Key key) noexcept
{
    const std::uint64_t now = megaReadOf(o, key);
    return std::exchange(vm.megaRead->entry[VM::megaReadSlot(o->h.shape, key)].missed, now) == now;
}

/// `megaLearnRead` once the read has come twice; not again when the table cannot hold it (a getter that does more than read a
/// field), until another read has missed there.
void megaLearnAgain(VM& vm, JSObject* o, Key key) noexcept
{
    if (!vm.megaRead)
        return;
    MegaEntry& e = vm.megaRead->entry[VM::megaReadSlot(o->h.shape, key)];
    if (e.missed == ~megaReadOf(o, key) || !megaMissedAgain(vm, o, key))
        return;
    megaLearnRead(vm, o, key);
    if (!vm.megaOf(o->h.shape, key))
        e.missed = ~megaReadOf(o, key);
}

bool megaReadPlain(VM& vm, JSObject* o, Key key, JSValue* out) noexcept
{
    if (megaGet(vm, o, key, out))
        return true;
    if (!vm.megaRead)
        return false;
    // (What a dictionary has itself, which no cache took, the table never says.)
    if (o->cls() == ObjClass::Plain && o->isDictionary(vm) && !(o->shapeOf(vm)->flags & Shape::kCachedDict)) {
        std::uint8_t attrs = 0;
        const JSValue* const own = o->findOwn(vm, key, &attrs);
        if (!own || (attrs & attr::kAccessor))
            return false;
        *out = *own;
        return true;
    }
    if (megaMissedAgain(vm, o, key)) {
        megaLearnRead(vm, o, key);
        return megaGet(vm, o, key, out);
    }
    MegaEntry e;
    if (!megaFindRead(vm, o, key, false, &e))
        return false;
    if (!e.holder && !e.getter)  // its own: no cell to make
        megaKeepRead(vm, o, e);
    *out = megaValue(e, o);
    return true;
}

bool plainGetter(VM& vm, JSValue pair, Key* name, JSValue* value) noexcept
{
    const JSValue g = reinterpret_cast<const GetterSetter*>(pair.asCell())->getter;
    if (!isFunction(g))
        return false;
    const auto* const f = static_cast<const JSFunction*>(asObject(g));
    const CodeBlock* const c = f->code;
    if ((f->flags & JSFunction::kNative) || otherRealm(vm, f) || !c || (c->flags & (CodeBlock::kLazy | CodeBlock::kGenerator | CodeBlock::kAsync)))
        return false;
    const Ins* const in = c->code.data();
    if (c->code.size() >= 3 && in[0].opcode() == Op::GetProp && in[0].b == 0 && in[1].opcode() == Op::Cache && in[2].opcode() == Op::Ret &&
        in[2].a == in[0].a) {
        *name = c->atoms[in[0].c];
        return true;
    }
    if (c->code.size() < 2 || in[1].opcode() != Op::Ret || in[1].a != in[0].a)
        return false;
    switch (in[0].opcode()) {
    case Op::LoadInt: *value = JSValue::int32(in[0].imm()); return true;
    case Op::LoadUndef: *value = JSValue::undefined(); return true;
    case Op::LoadNull: *value = JSValue::null(); return true;
    case Op::LoadTrue: *value = JSValue::boolean(true); return true;
    case Op::LoadFalse: *value = JSValue::boolean(false); return true;
    default: return false;
    }
}

bool megaByGetter(const VM& vm, const JSObject* o, Key key) noexcept
{
    const MegaEntry* const e = vm.megaOf(o->h.shape, key);
    return e && e->getter;
}

/// The value `key` reads on `o` by the megamorphic table, when it says.
bool megaGet(VM& vm, JSObject* o, Key key, JSValue* out) noexcept
{
    const MegaEntry* const e = vm.megaOf(o->h.shape, key);
    if (!e)
        return false;
    *out = megaValue(*e, o);
    return true;
}

GetterSetter* accessorOf(VM& vm, JSObject* o, Key key) noexcept
{
    if (GetterSetter* const known = knownAccessor(vm, o, key))
        return known;
    AccessorEntry& e = vm.accessors[VM::megaSlot(o->h.shape, key) % std::size(vm.accessors)];
    JSObject* holder = nullptr;
    std::uint8_t attrs = 0;
    std::int32_t index = -1;
    for (JSObject* p = o; p && index < 0; p = p->proto(vm)) {
        if (!cacheable(vm, p) || answersFor(vm, p, key))
            return nullptr;
        index = p->shapeOf(vm)->indexOf(key, &attrs);
        holder = p == o ? nullptr : p;
    }
    if (index < 0 || !(attrs & attr::kAccessor))
        return nullptr;
    ValidityCell* cell = nullptr;
    if (holder) {
        try {
            cell = vm.validityOf(o->proto(vm));
        } catch (...) {
            return nullptr;
        }
        if (!cell->valid)
            return nullptr;
        vm.retainValidity(cell);
    }
    if (e.validity)
        vm.releaseValidity(e.validity);
    detail::incRef(key);
    if (e.key)
        detail::decRef(e.key);
    e = AccessorEntry{o->h.shape, std::uint32_t(index), key, holder, cell};
    return reinterpret_cast<GetterSetter*>((holder ? holder : o)->slotAt(e.index)->asCell());
}

/// Whether objects of `o`'s shape gain `key` by a store, as far as `o` and what is above it have to say.
static bool plainAdd(VM& vm, JSObject* o, Key key)
{
    if ((key == vm.atoms.length && o->cls() != ObjClass::Plain) || key == vm.atoms.symHasInstance || (o->h.flags & cellflags::kNotExtensible))
        return false;
    for (JSObject* p = o->proto(vm); p; p = p->proto(vm)) {
        if (answersFor(vm, p, key) || proxyOf(p) || (p->cls() == ObjClass::Function && (static_cast<JSFunction*>(p)->flags & JSFunction::kLazyProps)))
            return false;
        // (One it could write there does not stop it: that becomes something else only with a word to the chain.)
        std::uint8_t attrs = 0;
        if (p->findOwn(vm, key, &attrs))
            return (attrs & (attr::kWritable | attr::kAccessor)) == attr::kWritable;
    }
    return true;
}

static void megaKeepPut(VM& vm, MegaStore& e, const MegaStore& now)
{
    if (now.validity)
        vm.retainValidity(now.validity);
    detail::incRef(now.key);
    if (e.validity)
        vm.releaseValidity(e.validity);
    if (e.key)
        detail::decRef(e.key);
    e = now;
}

/// The entry of `megaStores` for a store of `key` to objects of `o`'s shape, when such a store is a plain one: without the cell
/// that tells how long that holds where the entry serves this store only (`!lasting`).
static bool megaFindPut(VM& vm, JSObject* o, Key key, bool lasting, MegaStore* out)
{
    double numeric;
    // (An index names an element on an array of the same shape.)
    if ((key == vm.atoms.length && o->cls() != ObjClass::Plain) || key == vm.atoms.symHasInstance || canonicalNumericIndex(key, &numeric) || answersFor(vm, o, key) || o->isProto() || o->cls() == ObjClass::Global || vm.isGlobal(o))
        return false;
    std::uint8_t attrs = 0;
    const std::int32_t index = cachedOwnIndex(vm, o, key, &attrs);
    ValidityCell* cell = nullptr;
    std::uint32_t next = 0;
    if (index >= 0) {
        if (attrs != attr::kDefault)  // (a definition finds its way here too: `defineByTable`)
            return false;
        vm.slotReplaced(o->shapeOf(vm), std::uint32_t(index));
    } else {
        // An add: nothing above it has the key, and the shape goes on in its tree.
        Shape* const s = cacheable(vm, o) ? o->shapeOf(vm) : nullptr;
        if (!s || s->count >= kMaxFastProperties || !plainAdd(vm, o, key))
            return false;
        JSObject* const first = o->proto(vm);
        cell = first && lasting ? vm.validityOf(first) : nullptr;
        if (cell && !cell->valid)
            return false;
        Shape* const after = s->after(vm, key, attr::kDefault);
        if (!after)
            return false;
        next = after->id;
        o->wantsRoom(vm, s);
    }
    *out = MegaStore{o->h.shape, next ? o->shapeOf(vm)->count : std::uint32_t(index), key, next, 0, cell};
    return true;
}

bool megaPutRun(VM& vm, JSObject* o, Key key, const Key* names, std::uint32_t n, std::uint32_t first, JSValue v) noexcept
{
    try {
        Shape* s = o->cls() == ObjClass::Plain && !o->isProto() && cacheable(vm, o) ? o->shapeOf(vm) : nullptr;
        if (!vm.storeTable() || !s || s->count != first || first + n > o->h.aux)
            return false;
        // (The code looks at the first place only: an entry in the second one is found here.)
        if (const MegaStore* const known = vm.storeOf(o->h.shape, key); known && (!known->validity || known->validity->valid) && !(o->h.flags & cellflags::kNotExtensible)) {
            o->inl()[first] = v;
            o->h.shape = known->next;
            return true;
        }
        for (std::uint32_t k = 0; k < n; ++k)
            if (s->indexOf(names[k]) >= 0 || !plainAdd(vm, o, names[k]))
                return false;
        JSObject* const proto = o->proto(vm);
        ValidityCell* const cell = proto ? vm.validityOf(proto) : nullptr;
        if (cell && !cell->valid)
            return false;
        for (std::uint32_t k = 0; k < n && s; ++k)
            s = s->after(vm, names[k], attr::kDefault);
        if (!s)
            return false;
        megaKeepPut(vm, vm.storePlace(o->h.shape, key), MegaStore{o->h.shape, first, key, s->id, 0, cell});
        o->inl()[first] = v;
        o->h.shape = s->id;
        return true;
    } catch (...) {
        return false;  // (no memory: nothing was stored)
    }
}

bool megaPut(VM& vm, JSObject* o, Key key, JSValue v) noexcept
{
    try {
        if (!vm.storeTable())
            return false;
        MegaStore e;
        if (const MegaStore* const known = vm.storeOf(o->h.shape, key); known && (!known->validity || known->validity->valid)) {
            e = *known;
        } else {
            // (Learned when it comes again: `megaMissedAgain`.)
            const bool again = std::exchange(vm.megaStores[VM::megaSlot(o->h.shape, key)].missed, o->h.shape) == o->h.shape;
            if (!megaFindPut(vm, o, key, again, &e))
                return false;
            if (again)
                megaKeepPut(vm, vm.storePlace(o->h.shape, key), e);
        }
        if (!e.next) {
            if (o->isProto())
                return false;  // (a store there may be watched)
            storeSlot(o, o->slotAt(e.index), v);
            return true;
        }
        if (o->h.flags & (cellflags::kIsProto | cellflags::kNotExtensible))
            return false;
        storeNewSlot(o, roomForAdd(vm, o, e.index), v);
        o->h.shape = e.next;
        return true;
    } catch (...) {
        return false;  // (no memory: nothing was stored)
    }
}

bool putElement(VM& vm, JSArray* a, std::uint32_t index, JSValue value) noexcept
{
    if ((a->h.flags & cellflags::kFrozen) || a->isProto())
        return false;
    try {
        if (index < a->length && !a->holeAt(index)) {
            retain(value);
            a->put(vm, index, value);
            return true;
        }
        if ((index > a->length && (index - a->length > JSArray::kMaxDenseGap || a->cls() != ObjClass::Array)) || (a->h.flags & cellflags::kNotExtensible) ||
            !vm.plainHoles(a))
            return false;
        if (index > a->length)
            a->resize(vm, index + 1);  // (with holes)
        retain(value);
        if (index == a->length)
            a->append(vm, value);
        else
            a->put(vm, index, value);
        return true;
    } catch (...) {
        return false;  // (no memory: nothing was stored)
    }
}

/// `InitProp` where the shape has changed often (more than the few times it does while a class settles how large its objects are): a
/// field that classes inherit. The table of stores does it when a store is the same: nothing
/// above the object has the key, or the object has it as a plain property.
static bool defineByTable(VM& vm, InlineCache& ic, JSObject* o, Key key, JSValue v) noexcept
{
    if (ic.shape == 0)
        return false;
    if (!(ic.flags & InlineCache::kMegaSite)) {
        if ((ic.flags += InlineCache::kChange) >= 12 * InlineCache::kChange)
            ic.flags |= InlineCache::kMegaSite;
        return false;
    }
    return !proxyOf(o) && !o->isDictionary(vm) && megaPut(vm, o, key, v);
}

JSFunction* constructorToRun(VM& vm, JSFunction* f)
{
    while (!(f->flags & JSFunction::kNative) && (f->code->flags & CodeBlock::kImplicit)) {
        if (Rare* r = f->rare(); r && isFunction(r->fieldInit))
            break;
        JSObject* p = f->proto(vm);
        if (!p || !isFunction(toJSValue(p)) || proxyOf(p))
            break;
        auto* up = static_cast<JSFunction*>(p);
        if ((up->flags & JSFunction::kNative) || !up->code->constructor)
            break;
        f = up;
    }
    return f;
}

JSFunction* builtinUnderImplicit(VM& vm, JSFunction* f)
{
    // (One walk, as `constructorToRun` goes and with what it stops at looked at here: this is asked at every `new` of
    // such a class.)
    for (;;) {
        if ((f->flags & JSFunction::kNative) || !(f->code->flags & CodeBlock::kImplicit))
            return nullptr;
        if (Rare* r = f->rare(); r && isFunction(r->fieldInit))
            return nullptr;
        JSObject* p = f->proto(vm);
        if (!p || !isFunction(toJSValue(p)) || proxyOf(p))
            return nullptr;
        auto* up = static_cast<JSFunction*>(p);
        if (up->flags & JSFunction::kNative)
            return (up->flags & JSFunction::kConstructor) ? up : nullptr;
        if (!up->code->constructor)
            return nullptr;
        f = up;
    }
}

JSValue getPropertyMega(VM& vm, JSValue base, Key key)
{
    if (!isObject(base))
        return getProperty(vm, base, key);
    JSValue v;
    if (megaGet(vm, asObject(base), key, &v)) {
        retain(v);
        return v;
    }
    const Handle keep = Handle::retained(base);
    v = getProperty(vm, base, key);
    if (!v.isException())
        megaLearnAgain(vm, asObject(base), key);
    return v;
}

/// The getters and setters compiled code calls in place count `ticks` down as its calls do and stop at 1 (`getterCall`,
/// `setterCall`, `trapStub`): their way to the runtime counts again here and asks the host whether to stop, or every access of the
/// site would come this way from then on. False with the exception thrown when the host asked to stop.
[[gnu::noinline]] bool refillTicks(VM& vm)
{
    vm.ticks = kInterruptInterval;
    if (vm.ctx.interruptAsked()) {
        vm.throwError(ErrorCode::Interrupted, "execution was interrupted");
        return false;
    }
    return true;
}

void noteTrap(VM& vm, CodeBlock* code, std::uint32_t index, JSValue trap)
{
    if (!isFunction(trap) || (static_cast<JSFunction*>(asObject(trap))->flags & JSFunction::kNative))
        return;
    const CodeBlock* const c = static_cast<JSFunction*>(asObject(trap))->code;
    if (!c)
        return;
    if (code->callProf.empty())
        code->callProf.assign(code->code.size(), 0);  // (compiled code holds its address only once it is made)
    std::uint64_t& seen = code->callProf[index];
    if (seen == c->uid)
        return;
    // (A function has another block once calls run in place in it.)
    const CodeBlock* const had = seen ? vm.codeByUid(seen) : c;
    seen = had && had->rootUid == c->rootUid ? c->uid : ~std::uint64_t(0);
}

int jitGetProp(VM& vm, std::uint32_t index)
{
    JitCtx c = jitCtx(vm, index, true);
    if (vm.ticks <= 1 && !refillTicks(vm)) [[unlikely]]
        return 0;
    const Ins* ins = c.ins;
    JSValue* R = c.R;
    const JSValue base = R[ins->b];
    Key key = c.atoms[ins->c];
    InlineCache scratch;
    InlineCache& ic = *c.ic(scratch);
    if (isObject(base)) {
        JSObject* o = asObject(base);
        if (o->h.shape == ic.shape) {
            if (!ic.holder) {
                copyReg(vm, R[ins->a], *o->slotAt(ic.index));
                return 1;
            }
            if (ic.validity->valid) {
                copyReg(vm, R[ins->a], *ic.holder->slotAt(ic.index));
                return 1;
            }
        }
        if (key == vm.atoms.length && hasElems(o)) {
            const std::uint32_t n = static_cast<JSArray*>(o)->length;
            setReg(vm, R[ins->a], n <= 0x7FFFFFFFu ? JSValue::int32(std::int32_t(n)) : JSValue::boxDouble(double(n)));
            return 1;
        }
        if (key == vm.atoms.length && o->cls() == ObjClass::TypedArray && typedLengthPlain(vm, o)) {
            const std::uint32_t n = static_cast<JSTypedArray*>(o)->length;
            setReg(vm, R[ins->a], n <= 0x7FFFFFFFu ? JSValue::int32(std::int32_t(n)) : JSValue::boxDouble(double(n)));
            return 1;
        }
        // (Compiled code asks the table for the other names itself.)
        if (JSValue found; key == vm.atoms.length && (ic.flags & InlineCache::kMegaSite) && megaGet(vm, o, key, &found)) {
            copyReg(vm, R[ins->a], found);
            return 1;
        }
        // A getter may let go of the object (writing the register it came from): it is held until it is learned from.
        retain(base);
        struct Hold
        {
            JSValue v;
            ~Hold() { release(v); }
        } hold{base};
        if (o->cls() == ObjClass::Proxy) {  // (no cache holds what a trap answers)
            const JSValue v = proxyGet(vm, o, key, base, c.code, index);
            if (v.isException())
                return 0;
            setReg(vm, R[ins->a], v);
            return 1;
        }
        // A site whose cache cannot hold the read, or has every entry taken: it reads through the megamorphic table.
        const bool full = ic.pad && c.code->poly[ic.pad - 1].n == 4;
        // (A marked site has done with the caches: no learning into them, only the table.)
        if (c.cacheId != kNoCache && !(ic.flags & InlineCache::kMegaSite)) {
            JSValue got;
            const int r = readCachedSlow(vm, c.code, ic, o, base, key, &got);
            if (r < 0)
                return 0;
            if (r > 0) {
                setReg(vm, R[ins->a], got);
                if (full) {
                    ic.flags |= InlineCache::kMegaSite;
                    megaLearnAgain(vm, o, key);
                }
                return 1;
            }
            ic.flags |= InlineCache::kMegaSite;
        }
        const GetterSetter* const pair = ic.flags & InlineCache::kMegaSite ? accessorOf(vm, o, key) : nullptr;
        if (pair)
            noteTrap(vm, c.code, index, pair->getter);
        const JSValue v = pair ? (isFunction(pair->getter) ? callAccessor(vm, pair->getter, base, nullptr, 0) : JSValue::undefined())
                               : getProperty(vm, base, key);
        if (v.isException())
            return 0;
        setReg(vm, R[ins->a], v);
        if (ic.flags & InlineCache::kMegaSite)
            megaLearnAgain(vm, o, key);
        return 1;
    } else if (isString(base) && key == vm.atoms.length) {
        setReg(vm, R[ins->a], JSValue::int32(std::int32_t(asString(base)->length)));
        return 1;
    } else if (isString(base) && c.cacheId != kNoCache) {
        if (JSValue* slot = stringMethodRead(vm, ic, key)) {
            copyReg(vm, R[ins->a], *slot);
            return 1;
        }
        // (A site of strings and objects, or a name that no string has: the table answers compiled code from now on.)
        if (double numeric; vm.megaTable() && !canonicalNumericIndex(key, &numeric))
            megaLearnRead(vm, vm.protos.string, key);
    } else if (JSValue found; (base.isNumber() || base.isBool()) && megaGet(vm, base.isNumber() ? vm.protos.number : vm.protos.boolean, key, &found)) {
        copyReg(vm, R[ins->a], found);
        return 1;
    } else if (base.isNumber() && c.cacheId != kNoCache) {
        // (`n.toString()`, `n.toFixed(2)`: the method from `Number.prototype` through the site's cache, as for a string.)
        if (JSValue* slot = primitiveMethodRead(vm, vm.protos.number, ic, key)) {
            copyReg(vm, R[ins->a], *slot);
            return 1;
        }
    }
    if (base.isNumber() || base.isBool() || isString(base))
        ic.flags |= InlineCache::kPrimitive;
    const JSValue v = getProperty(vm, base, key);
    if (v.isException())
        return 0;
    setReg(vm, R[ins->a], v);
    if ((base.isNumber() || base.isBool()) && vm.megaTable())  // (`v.isColor` of a number: found, or not, by the table from now on)
        megaLearnRead(vm, base.isNumber() ? vm.protos.number : vm.protos.boolean, key);
    return 1;
}

int jitPutProp(VM& vm, std::uint32_t index)
{
    JitCtx c = jitCtx(vm, index, true);
    if (vm.ticks <= 1 && !refillTicks(vm)) [[unlikely]]
        return 0;
    const Ins* ins = c.ins;
    JSValue* R = c.R;
    const JSValue base = R[ins->a];
    Key key = c.atoms[ins->b];
    InlineCache scratch;
    InlineCache& ic = *c.ic(scratch);
    if (isObject(base)) {
        JSObject* o = asObject(base);
        if (o->cls() == ObjClass::Proxy) {
            const Handle hold = Handle::retained(base);
            noteTrapOf(vm, c.code, index, base, TrapSet::kSet);
            return proxySet(vm, o, key, R[ins->c], base, c.code->strictAt(index)) || vm.exception.isUndefined();
        }
        // (The length of an array: no cache has it.)
        if (o->cls() == ObjClass::Array && key == vm.atoms.length)
            return scriptVmJitCutArray(&vm, base.bits, R[ins->c].bits) || setProperty(vm, base, key, R[ins->c], c.code->strictAt(index)) || vm.exception.isUndefined();
        // (A function that has none of its own properties yet gets them first, as before any other: what follows then goes from a
        // shape to the next.)
        if (o->cls() == ObjClass::Function && !cacheable(vm, o) && cacheableKey(vm, o, key))
            o->materialize(vm);
        if (o->h.shape == ic.shape) {
            if (ic.next == 0) {
                storeSlot(o, o->slotAt(ic.index), R[ins->c]);
                return 1;
            }
            // The new property's slot is in place or out of line (made when it is the first): objects of one shape can
            // have different inline counts.
            if ((!ic.validity || ic.validity->valid) && !(o->h.flags & (cellflags::kIsProto | cellflags::kNotExtensible))) {
                storeNewSlot(o, roomForAdd(vm, o, ic.index), R[ins->c]);
                o->h.shape = ic.next;
                return 1;
            }
        }
        if (const std::uint32_t was = o->h.shape; const int r = storePoly(vm, c.code, ic, o, key, R[ins->c])) {
            if (r < 0)
                return 0;
            if (!(ic.flags & InlineCache::kMegaSite))
                promoteStore(c.code, ic, was);
            return 1;
        }
        const std::uint32_t before = o->h.shape;
        const bool setter = c.cacheId != kNoCache && learnSetter(vm, c.code, ic, o, key);
        if (!setProperty(vm, base, key, R[ins->c], c.code->strictAt(index))) {
            if (!vm.exception.isUndefined())
                return 0;
            return 1;
        }
        if (c.cacheId != kNoCache && !setter)
            learnStore(vm, c.code, ic, o, before, key);
        return 1;
    }
    if (!setProperty(vm, base, key, R[ins->c], c.code->strictAt(index)) && !vm.exception.isUndefined())
        return 0;
    return 1;
}

/// Adds a private name to an object as it was added to one of the same shape before, which says that the object has no such name: true
/// when it did. (A field or a method of a class that others extend: their objects all have shapes of their own.)
static bool addPrivate(VM& vm, PrivateCache* pc, JSObject* o, Key key, JSValue v, std::uint8_t attrs)
{
    if (!pc || !pc->next || (o->h.flags & (cellflags::kIsProto | cellflags::kNotExtensible)) || proxyOf(o))
        return false;
    const Shape* const s = o->shapeOf(vm);
    const Shape* const next = s->findTransition(key, attrs);
    if (!next)
        return false;
    if (s->count < o->h.aux)
        *pc = PrivateCache{key, o->h.shape, s->count, next->id};
    storeNewSlot(o, roomForAdd(vm, o, s->count), v);
    o->h.shape = next->id;
    return true;
}

int jitDefPrivate(VM& vm, std::uint32_t index)
{
    JitCtx c = jitCtx(vm, index, false);
    const Ins* ins = c.ins;
    JSValue* R = c.R;
    JSObject* target = asObject(R[ins->a]);
    const JSValue key = R[ins->b];
    if (addPrivate(vm, privateCacheAt(c.code, index), target, key.asCell(), R[ins->c], attr::kWritable))
        return 1;
    if (target->findOwn(vm, key.asCell())) {
        vm.throwError(ErrorCode::TypeError, "Cannot initialize " + privateName(key) + " twice on the same object");
        return 0;
    }
    if (privateRefused(vm, target)) [[unlikely]]
        return 0;
    const std::uint32_t before = target->h.shape;
    retain(R[ins->c]);
    target->putOwn(vm, key.asCell(), R[ins->c], attr::kWritable);
    // The add, for the compiled code: from a shape in the tree, into a slot in place, of an object nothing inherits from.
    if (PrivateCache* pc = privateCacheAt(c.code, index); pc && !target->isProto() && !target->isDictionary(vm) && !proxyOf(target)) {
        Shape* now = target->shapeOf(vm);
        Shape* was = vm.shapeById(before);
        if (was && now->parent == was && now->key == key.asCell() && now->attrs == attr::kWritable && was->count < target->h.aux)
            *pc = PrivateCache{key.asCell(), before, was->count, target->h.shape};
    }
    return 1;
}

int jitInitProp(VM& vm, std::uint32_t index)
{
    JitCtx c = jitCtx(vm, index, true);
    const Ins* ins = c.ins;
    JSValue* R = c.R;
    JSObject* o = asObject(R[ins->a]);
    InlineCache scratch;
    InlineCache& ic = *c.ic(scratch);
    if (o->h.shape == ic.shape && !(o->h.flags & cellflags::kNotExtensible)) {
        storeNewSlot(o, roomForAdd(vm, o, ic.index), R[ins->c]);
        o->h.shape = ic.next;
        return 1;
    }
    if (defineByTable(vm, ic, o, c.atoms[ins->b], R[ins->c]))
        return 1;
    bool done;
    if (initRefused(vm, o, c.atoms[ins->b], R[ins->c], &done)) [[unlikely]]
        return 0;
    if (done) [[unlikely]]
        return 1;
    const std::uint32_t before = o->h.shape;
    retain(R[ins->c]);
    o->putOwn(vm, c.atoms[ins->b], R[ins->c], attr::kDefault);
    if (c.cacheId != kNoCache)
        learnAdd(vm, ic, o, before, c.atoms[ins->b], false);
    return 1;
}

int jitNewObject(VM& vm, std::uint32_t index)
{
    JitCtx c = jitCtx(vm, index, false);
    JSObject* o = vm.newObject(vm.protos.object, std::uint8_t(c.ins->b));
    setReg(vm, c.R[c.ins->a], toJSValue(o));
    return 1;
}

int jitNewArray(VM& vm, std::uint32_t index)
{
    JitCtx c = jitCtx(vm, index, false);
    JSArray* a = c.ins->c == 2 ? newArgumentsRoom(vm, c.ins->b)
                               : vm.newLiteral(c.code, index);
    setReg(vm, c.R[c.ins->a], toJSValue(a));
    return 1;
}

bool numberLiteralAt(const CodeBlock& code, std::uint32_t i) noexcept
{
    const Ins made = code.code[i];
    const std::uint32_t n = made.b;
    if (made.opcode() != Op::NewArray || made.c != 0 || n <= JSArray::kSmall || n > 64 || std::size_t(i) + 2u * n >= code.code.size())
        return false;
    for (std::uint32_t k = 0; k < n; ++k) {
        const Ins& load = code.code[i + 1 + 2 * k];
        const Ins& push = code.code[i + 2 + 2 * k];
        if (load.opcode() != Op::LoadInt && !(load.opcode() == Op::LoadK && code.consts[load.kIndex()].isNumber()))
            return false;
        if (push.opcode() != Op::ArrayPush || push.a != made.a || push.b != load.a || load.a == made.a)
            return false;
    }
    return true;
}

bool numberLiteralPush(const CodeBlock& code, std::uint32_t i) noexcept
{
    const std::uint16_t array = code.code[i].a;
    for (std::uint32_t k = 1; k <= 64 && i >= 2 * k; ++k) {
        const Ins& at = code.code[i - 2 * k];
        if (at.opcode() == Op::NewArray && at.a == array)
            return at.b >= k && numberLiteralAt(code, i - 2 * k);
        if (at.opcode() != Op::ArrayPush || at.a != array)
            return false;
    }
    return false;
}

int jitNewArrayFilled(VM& vm, std::uint32_t index)
{
    JitCtx c = jitCtx(vm, index, false);
    const std::uint32_t n = c.ins->b;
    JSArray* a = vm.newArray(vm.protos.array, 0, n);
    for (std::uint32_t k = 0; k < n; ++k) {
        const Ins& load = c.ins[1 + 2 * k];
        a->store[k] = load.opcode() == Op::LoadInt ? JSValue::int32(load.imm()) : c.code->consts[load.kIndex()];
    }
    a->length = n;
    a->packed = n;
    setReg(vm, c.R[c.ins->a], toJSValue(a));
    return 1;
}

int jitArrayPush(VM& vm, std::uint32_t index)
{
    JitCtx c = jitCtx(vm, index, false);
    auto* a = static_cast<JSArray*>(asObject(c.R[c.ins->a]));
    retain(c.R[c.ins->b]);
    a->append(vm, c.R[c.ins->b]);
    return 1;
}


int jitDelegateCall(VM& vm, std::uint32_t index)
{
    JitCtx c = jitCtx(vm, index, false);
    return delegateCall(vm, vm.frameTop - 1, c.ins);
}

int jitDelegateDone(VM& vm, std::uint32_t index)
{
    JitCtx c = jitCtx(vm, index, false);
    return delegateDone(vm, vm.frameTop - 1, c.ins);
}

/// What `iteratorOf` finds in `src`, which is no Map and no Set, for `noteIter`.
static std::uint8_t iterKind(VM& vm, JSValue src)
{
    if (!isObject(src))
        return elemprof::kOtherIter;
    return generatorPristine(vm, asObject(src)) ? elemprof::kGenIter : bi::nativeIterates(vm, asObject(src)) ? elemprof::kNativeIter : elemprof::kOtherIter;
}

static void noteIter(CodeBlock* code, std::uint32_t index, std::uint8_t what)
{
    if (code->elemProf.empty())
        code->elemProf.assign(code->code.size(), 0);
    code->elemProf[index] |= what;
}

/// An `IterInit` or an `IterNext` that met the typed array `t`.
static void noteTyped(CodeBlock* code, std::uint32_t index, JSValue t)
{
    const ElemKind kind = static_cast<JSTypedArray*>(asObject(t))->kind;
    noteIter(code, index, kind < ElemKind::Float64 ? elemprof::kTypedIter : kind == ElemKind::Float64 ? elemprof::kDoublesIter : elemprof::kOtherIter);
    if (code->elemKinds.empty())
        code->elemKinds.assign(code->code.size(), 0);
    if (kind < ElemKind::Float64)
        code->elemKinds[index] |= std::uint8_t(1u << std::uint32_t(kind));
}

int jitIterBegin(VM& vm, std::uint32_t index)
{
    const JitCtx c = jitCtx(vm, index, false);
    return iterBegin(vm, c.R, *c.ins);
}

int jitGetIteratorObj(VM& vm, std::uint32_t index)
{
    JitCtx c = jitCtx(vm, index, false);
    JSValue iterator, next;
    const JSValue src = c.R[c.ins->b];
    noteIter(c.code, index, iterKind(vm, src));
    if (!iteratorOf(vm, src, &iterator, &next))
        return 0;
    setReg(vm, c.R[c.ins->a + 1], next);
    setReg(vm, c.R[c.ins->a], iterator);
    return 1;
}

JSValue jitSuspend(VM& vm, std::uint32_t index)
{
    Frame* fr = vm.frameTop - 1;
    const Ins* ins = fr->code->code.data() + index;
    if (ins->opcode() == Op::Await && awaitInPlace<true>(vm, fr, ins))
        return JSValue::raw(kStepFall);
    return suspendFrame<true>(vm, fr, ins);
}

int jitArith(VM& vm, std::uint32_t index)
{
    JitCtx c = jitCtx(vm, index, false);
    const JSValue a = c.R[c.ins->b], b = c.R[c.ins->c];
    const Op op = c.ins->opcode();
    if (isBigInt(a) && isBigInt(b) && op != Op::UShr) {
        if (index < c.code->prof.size())
            c.code->prof[index] |= 8 | kProfBig;
        return bigintBinaryInto(vm, op, a, b, c.R[c.ins->a]);
    }
    return jitBinary(vm, index);
}

int jitBinary(VM& vm, std::uint32_t index)
{
    JitCtx c = jitCtx(vm, index, false);
    const Ins* ins = c.ins;
    JSValue* R = c.R;
    const JSValue a = R[ins->b], b = R[ins->c];
    const Op op = ins->opcode();
    JSValue r;
    switch (op) {
    case Op::Unshare:  // (compiled code cleared `kSole` of a large string: what it no longer needs goes back)
        if (isString(R[ins->a]))
            vm.ctx.trimString(asString(R[ins->a]));
        return 1;
    case Op::Add:
        if (ins->a == ins->b && isString(a) && appendInPlace(vm, R[ins->a], b, false))
            return 1;
        r = add(vm, a, b);
        break;
    case Op::Append: {
        const JSValue to = R[ins->a];
        if (isString(to) && appendInPlace(vm, R[ins->a], a, true))
            return 1;
        r = add(vm, to, a);
        break;
    }
    case Op::Lt: case Op::Le: case Op::Gt: case Op::Ge: {
        const int rel = relational(vm, op, a, b);
        if (rel < 0)
            return 0;
        r = JSValue::boolean(rel != 0);
        break;
    }
    case Op::Eq: case Op::Ne: {
        bool ok = true;
        const bool eq = looseEquals(vm, a, b, &ok);
        if (!ok)
            return 0;
        r = JSValue::boolean(op == Op::Eq ? eq : !eq);
        break;
    }
    case Op::StrictEq: case Op::StrictNe: {
        const bool eq = fastStrictEquals(a, b);
        r = JSValue::boolean(op == Op::StrictEq ? eq : !eq);
        break;
    }
    default:
        r = arithmetic(vm, op, a, b);
        break;
    }
    if (r.isException())
        return 0;
    setReg(vm, R[ins->a], r);
    return 1;
}

// Compiled code's helpers for opcodes that have no template: 1 done, 0 an exception, and 2 "not handled, nothing changed:
// run the instruction in the interpreter" for the rare cases a helper does not take.

int jitIn(VM& vm, std::uint32_t index)
{
    JitCtx c = jitCtx(vm, index, false);
    if (vm.ticks <= 1 && !refillTicks(vm)) [[unlikely]]
        return 0;
    const JSValue key = c.R[c.ins->b], o = c.R[c.ins->c];
    if (key.isInt32() && isObject(o) && hasElems(asObject(o))) {
        // (Of an array: an element, or nothing that a prototype has.)
        auto* const a = static_cast<JSArray*>(asObject(o));
        const bool has = !a->at(std::uint32_t(key.asInt32())).isHole();
        if (has || (key.asInt32() >= 0 && vm.plainHoles(a))) {
            metElems(c.code, index, a);
            setReg(vm, c.R[c.ins->a], JSValue::boolean(has));
            return 1;
        }
    }
    noteTrapOf(vm, c.code, index, o, TrapSet::kHas);
    if (key.isInt32())
        noteElem(c.code, index, o);  // (for the graph tier's `inObject`)
    if (key.isInt32() && key.asInt32() >= 0 && isObject(o) && asObject(o)->cls() == ObjClass::Plain)
        if (const JSValue has = JSValue::raw(scriptVmJitHasIndex(&vm, o.bits, std::uint32_t(key.asInt32()))); has.bits) {
            setReg(vm, c.R[c.ins->a], JSValue::boolean(!has.isHole()));
            return 1;
        }
    if (const std::uint64_t has = isSymbol(key) && static_cast<ecmascript::SymbolCell*>(key.asCell())->isPrivate ? 0 : scriptVmReflect(&vm, o.bits, key.bits, 2)) {
        setReg(vm, c.R[c.ins->a], JSValue::raw(has));
        return 1;
    }
    const int r = inOperator(vm, key, o);
    if (r < 0)
        return 0;
    if (isString(key) && asString(key)->interned && isObject(c.R[c.ins->c]) && c.R[c.ins->c] == o)
        megaLearnRead(vm, asObject(o), key.asCell());
    setReg(vm, c.R[c.ins->a], JSValue::boolean(r != 0));
    return 1;
}

int jitTrapRefused(VM& vm, std::uint32_t index)
{
    (void)jitCtx(vm, index, false);
    vm.throwError(ErrorCode::TypeError, "'set' on proxy: trap returned falsish");
    return 0;
}

int jitToString(VM& vm, std::uint32_t index)
{
    JitCtx c = jitCtx(vm, index, false);
    if (c.R[c.ins->b].isNumber()) {  // (as the interpreter's `ToString`)
        setReg(vm, c.R[c.ins->a], c.R[c.ins->b]);
        return 1;
    }
    const JSValue r = toStringValue(vm, c.R[c.ins->b]);
    if (r.isException())
        return 0;
    setReg(vm, c.R[c.ins->a], r);
    return 1;
}

int jitToConcat(VM& vm, std::uint32_t index)
{
    JitCtx c = jitCtx(vm, index, false);
    if (isObject(c.R[c.ins->b]))
        noteObject(*c.code, index);
    const JSValue r = pieceOf(vm, c.R[c.ins->b]);
    if (r.isException())
        return 0;
    setReg(vm, c.R[c.ins->a], r);
    return 1;
}

int jitStrCat(VM& vm, std::uint32_t index)
{
    JitCtx c = jitCtx(vm, index, false);
    const JSValue r = concatAll(vm, &c.R[c.ins->b], c.ins->c, c.code, index);
    if (r.isException())
        return 0;
    setReg(vm, c.R[c.ins->a], r);
    return 1;
}

int jitAppend(VM& vm, std::uint32_t index)
{
    Frame* const fr = vm.frameTop - 1;
    const Ins& in = fr->code->code[index];
    const JSValue to = fr->R[in.a], tail = fr->R[in.b];
    if (vm.deferred && isString(to) && isString(tail) && to != tail) {
        // The register's own string, with room for a text that is there already: nothing to allocate.
        StringCell *const s = asString(to), *const t = asString(tail);
        const std::size_t length = std::size_t(s->length) + t->length;
        if ((s->bits & StringCell::kSole) && s->rc == 0 && !s->interned && s->capacity() >= length &&
            !(t->bits & (StringCell::kRope | StringCell::kLatin1))) {
            std::memcpy(s->mutableChars() + s->length, t->text().data(), t->length * sizeof(Char));
            s->length = std::uint32_t(length);
            s->hash_ = 0;
            return 1;
        }
    }
    return jitBinary(vm, index);
}

int jitAppendAll(VM& vm, std::uint32_t index)
{
    JitCtx c = jitCtx(vm, index, false);
    const JSValue r = appendAll(vm, c.R[c.ins->a], &c.R[c.ins->b], c.ins->c);
    if (r.isException())
        return 0;
    if (!r.isUndefined())
        setReg(vm, c.R[c.ins->a], r);
    return 1;
}

int jitToNumber(VM& vm, std::uint32_t index)
{
    JitCtx c = jitCtx(vm, index, false);
    const JSValue a = c.R[c.ins->b];
    if (a.isNumber()) {
        copyReg(vm, c.R[c.ins->a], a);
        return 1;
    }
    double d;
    if (!toNumber(vm, a, &d))
        return 0;
    setReg(vm, c.R[c.ins->a], JSValue::boxNumber(d));
    return 1;
}

int jitUnary(VM& vm, std::uint32_t index)
{
    JitCtx c = jitCtx(vm, index, false);
    const Ins* ins = c.ins;
    const JSValue a = c.R[ins->b];
    const bool neg = ins->opcode() == Op::Neg;
    if (a.isInt32() && (!neg || (a.asInt32() != 0 && a.asInt32() != INT32_MIN))) {
        setReg(vm, c.R[ins->a], JSValue::int32(neg ? -a.asInt32() : ~a.asInt32()));
        return 1;
    }
    JSValue n = toNumeric(vm, a);
    if (n.isException())
        return 0;
    if (isBigInt(n)) {
        JSValue r = bigintUnary(vm, neg ? 0 : 1, n);
        release(n);
        if (index < c.code->prof.size())
            c.code->prof[index] |= profBit(a);
        if (r.isException())
            return 0;
        setReg(vm, c.R[ins->a], r);
        return 1;
    }
    setReg(vm, c.R[ins->a], neg ? JSValue::boxNumber(-n.asNumber()) : JSValue::int32(~toInt32(n.asNumber())));
    return 1;
}

int jitStepOne(VM& vm, std::uint32_t index)
{
    JitCtx c = jitCtx(vm, index, false);
    const Ins* ins = c.ins;
    const JSValue a = c.R[ins->b];
    const int delta = ins->opcode() == Op::Inc ? 1 : -1;
    // What it makes, as the interpreter notes it (some code has no profile).
    const auto note = [&](JSValue r) {
        if (index < c.code->prof.size())
            c.code->prof[index] |= profBit(r);
    };
    if (isBigInt(a)) {
        const JSValue r = bigintUnary(vm, delta > 0 ? 2 : 3, a);
        if (r.isException())
            return 0;
        note(r);
        setReg(vm, c.R[ins->a], r);
        return 1;
    }
    const JSValue n = toNumeric(vm, a);
    if (n.isException())
        return 0;
    if (isBigInt(n)) {  // (what an object converted to)
        const JSValue r = bigintUnary(vm, delta > 0 ? 2 : 3, n);
        release(n);
        if (r.isException())
            return 0;
        note(r);
        setReg(vm, c.R[ins->a], r);
        return 1;
    }
    const JSValue r = JSValue::boxNumber(n.asNumber() + delta);
    note(r);
    setReg(vm, c.R[ins->a], r);
    return 1;
}

int jitCopyBox(VM& vm, std::uint32_t index)
{
    JitCtx c = jitCtx(vm, index, false);
    Box* box = reinterpret_cast<Box*>(c.R[c.ins->a].asCell());
    retain(box->value);
    Box* fresh = vm.newBox(box->value);
    setReg(vm, c.R[c.ins->a], JSValue::cell(reinterpret_cast<CellPtr>(fresh)));
    return 1;
}

int jitPromiseNew(VM& vm, std::uint32_t index)
{
    JitCtx c = jitCtx(vm, index, false);
    JSValue made[3];
    bi::promiseNewInPlace(vm, made, c.ins->b);
    setReg(vm, c.R[c.ins->a], made[0]);
    setReg(vm, c.R[c.ins->a + 1], made[1]);
    setReg(vm, c.R[c.ins->a + 2], made[2]);
    return 1;
}

int jitPromiseSettle(VM& vm, std::uint32_t index)
{
    JitCtx c = jitCtx(vm, index, false);
    bi::promiseSettleFirst(vm, c.R[c.ins->a], c.R[c.ins->b], c.ins->c != 0);
    return 1;
}

int jitRestSlice(VM& vm, std::uint32_t index)
{
    JitCtx c = jitCtx(vm, index, false);
    auto* all = static_cast<JSArray*>(asObject(c.R[c.ins->b]));
    const std::uint32_t from = c.ins->c;
    JSArray* rest = vm.newArray(vm.protos.array, 0, all->length > from ? all->length - from : 0);
    if (all->length > from)
        rest->fillFresh(all->vals() + from, all->length - from);
    setReg(vm, c.R[c.ins->a], toJSValue(rest));
    return 1;
}

int jitSpreadObj(VM& vm, std::uint32_t index)
{
    JitCtx c = jitCtx(vm, index, false);
    return copyOwnProperties(vm, asObject(c.R[c.ins->a]), c.R[c.ins->b], nullptr) ? 1 : 0;
}

extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmSpreadNew(VM* vm, std::uint64_t src, std::uint64_t more) noexcept
{
    const JSValue v = JSValue::raw(src);
    if (!isArray(v))
        return 0;
    try {
        const JSArray* const list = static_cast<JSArray*>(asObject(v));
        const std::uint32_t n = list->length;
        if (n + more <= JSArray::kMostSmall && !list->nums() &&
            ((vm->arrayIterationEpoch == vm->globalEpoch && list->h.shape == vm->arrayRootShape) || arrayIterationIntact(*vm, v))) {
            JSArray* const to = smallArray(*vm, n + std::uint32_t(more));
            to->length = n;
            to->packed = list->boxed() ? list->packed : n;
            return copyElements(to->store, list->store, n) ? 0 : toJSValue(to).bits;
        }
        JSArray* const to = vm->newArray(vm->protos.array, 0, n + std::uint32_t(more));
        if (spreadArray(*vm, to, v))
            return toJSValue(to).bits;
        release(toJSValue(to));
    } catch (...) {
    }
    return 0;
}

extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmSpreadArray(VM* vm, std::uint64_t to, std::uint64_t src) noexcept
{
    auto* const a = static_cast<JSArray*>(asObject(JSValue::raw(to)));
    const std::uint32_t length = a->length;
    try {
        return (spreadArray(*vm, a, JSValue::raw(src)) ? JSValue::hole() : JSValue::undefined()).bits;
    } catch (...) {
        a->length = length;
        a->packed = std::min(a->packed, length);
        return 0;
    }
}

int jitSpreadArr(VM& vm, std::uint32_t index)
{
    JitCtx c = jitCtx(vm, index, false);
    const bool copied = spreadArray(vm, static_cast<JSArray*>(asObject(c.R[c.ins->b])), c.R[c.ins->c]);
    setReg(vm, c.R[c.ins->a], copied ? JSValue::hole() : JSValue::undefined());
    return 1;
}

int jitIterRest(VM& vm, std::uint32_t index)
{
    JitCtx c = jitCtx(vm, index, false);
    JSValue* const R = c.R;
    const std::uint32_t it = c.ins->b;
    if (!R[it + 1].isInt32() || !isArray(R[it]))
        return 2;
    auto* const a = static_cast<JSArray*>(asObject(R[it]));
    if (spreadHoles(a, a->length))
        return 2;
    const std::uint32_t n = a->length, at = std::min(std::uint32_t(R[it + 1].asInt32()), n);
    JSArray* const out = vm.newArray(vm.protos.array, 0, n - at);
    out->appendRange(vm, a, at, n - at);
    R[it + 1] = JSValue::int32(std::int32_t(std::max(n, std::uint32_t(R[it + 1].asInt32()))));
    setReg(vm, R[c.ins->a], toJSValue(out));
    return 1;
}

int jitInitElem(VM& vm, std::uint32_t index)
{
    JitCtx c = jitCtx(vm, index, false);
    JSObject* const o = asObject(c.R[c.ins->a]);
    const JSValue prim = toPrimitive(vm, c.R[c.ins->b], true);
    if (prim.isException())
        return 0;
    const Key key = toPropertyKey(vm, prim);
    release(prim);
    if (!key)
        return 0;
    Handle keep = Handle::adopt(JSValue::cell(key));
    const JSValue value = c.R[c.ins->c];
    bool done;
    if (initRefused(vm, o, key, value, &done)) [[unlikely]]
        return 0;
    if (!done) {
        retain(value);
        o->putOwn(vm, key, value, attr::kDefault);
    }
    return 1;
}

int jitToKey(VM& vm, std::uint32_t index)
{
    JitCtx c = jitCtx(vm, index, false);
    const JSValue prim = toPrimitive(vm, c.R[c.ins->b], true);
    if (prim.isException())
        return 0;
    const Key key = toPropertyKey(vm, prim);
    release(prim);
    if (!key)
        return 0;
    setReg(vm, c.R[c.ins->a], JSValue::cell(key));
    return 1;
}

int jitSetFnName(VM& vm, std::uint32_t index)
{
    JitCtx c = jitCtx(vm, index, false);
    const JSValue prim = toPrimitive(vm, c.R[c.ins->b], true);
    if (prim.isException())
        return 0;
    const Key key = toPropertyKey(vm, prim);
    release(prim);
    if (!key)
        return 0;
    setFunctionName(vm, c.R[c.ins->a], key, c.ins->c == 1 ? "get " : c.ins->c == 2 ? "set " : "");
    release(JSValue::cell(key));
    return 1;
}

int jitKeysOf(VM& vm, std::uint32_t index)
{
    JitCtx c = jitCtx(vm, index, false);
    bool own;
    const JSValue keys = forInKeys(vm, c.R[c.ins->b], &own);
    if (keys.isException())
        return 0;
    setReg(vm, c.R[c.ins->a], keys);
    copyReg(vm, c.R[c.ins->c], c.R[c.ins->b]);
    copyReg(vm, c.R[c.ins->c + 1], forInMark(vm, c.code, c.R[c.ins->b], own));
    return 1;
}

/// `KeysOf` for optimized code: the names when all are the object's own, else 0 (and nothing has happened).
std::uint64_t graphOwnNames(VM* vm, std::uint64_t cell) noexcept
{
    const JSValue value = JSValue::raw(cell);
    if (const VM::ForInNames& entry = vm->forInNames[asObject(value)->h.shape % VM::kForInNames];
        !entry.keys.isUndefined() && forInHit(*vm, asObject(value), entry)) {
        retain(entry.keys);
        return entry.own ? entry.keys.bits : 0;
    }
    for (JSObject* o = asObject(value); o; o = o->proto(*vm))
        if (o->cls() != ObjClass::Plain || proxyOf(o))
            return 0;
    bool own;
    const JSValue keys = forInKeys(*vm, value, &own);
    if (keys.isException())
        vm->clearException();
    return own && !keys.isException() ? keys.bits : 0;
}

/// `ForInHas` past the test of the shape compiled code makes: 1 to go on with the key, 2 to skip it, 0 on an exception.
int jitForInHas(VM& vm, std::uint32_t index)
{
    JitCtx c = jitCtx(vm, index, false);
    if (index < c.code->prof.size())
        c.code->prof[index] |= opt::kProfFailed;  // (as the interpreter notes it)
    const int r = forInStill(vm, c.R[c.ins->b], c.R[c.ins->a]);
    return r < 0 ? 0 : r == 0 ? 2 : 1;
}

int jitArrayPushPop(VM& vm, std::uint32_t index)
{
    JitCtx c = jitCtx(vm, index, false);
    auto* f = static_cast<JSFunction*>(asObject(c.R[c.ins->b]));
    Rare* r = f->rare();
    const JSValue saved = vm.newTarget;
    vm.newTarget = JSValue::undefined();
    vm.nativeCallee = f;
    // A `push` onto an array that is not a plain one, where nothing can intercept it: the site's guard learns its shape.
    const JSValue self = c.R[c.ins->b + 1];
    if (c.ins->c && isObject(self) && asObject(self)->cls() == ObjClass::Array && vm.plainHoles(static_cast<JSArray*>(asObject(self))))
        vm.noteHoleShape(c.code, index, static_cast<JSArray*>(asObject(self)));
    const JSValue res = r->native(vm, self, c.R + c.ins->b + 2, c.ins->c, r->nativeData);
    vm.newTarget = saved;
    if (res.isException())
        return 0;
    setReg(vm, c.R[c.ins->a], res);
    return 1;
}

int jitGetSuperCtor(VM& vm, std::uint32_t index)
{
    JitCtx c = jitCtx(vm, index, false);
    JSObject* p = (c.ins->opcode() == Op::GetSuperCtorOf ? asObject(c.R[c.ins->b]) : c.fr->fn)->proto(vm);
    if (!p || !isFunction(toJSValue(p)) || !isConstructorFn(static_cast<JSFunction*>(p))) {
        setReg(vm, c.R[c.ins->a], noSuperConstructor(vm));
        return 1;
    }
    copyReg(vm, c.R[c.ins->a], toJSValue(p));
    return 1;
}

int jitFreshThisIfBound(VM& vm, std::uint32_t index)
{
    JitCtx c = jitCtx(vm, index, false);
    if (c.R[c.ins->b] == JSValue::boolean(true))
        setReg(vm, c.R[c.ins->a], toJSValue(vm.newObject(vm.protos.object)));
    return 1;
}

/// A call is over and its frame's registers end at `end`: the registers past them that a spread call's arguments reached
/// (`VM::argsHigh`) let go of. Whatever is past `end` is dead then; the mark comes down to `end`, which covers what a
/// frame further down may still have left past its own registers.
[[gnu::noinline]] void jitDropArgsPast(VM& vm, JSValue* end) noexcept
{
    for (JSValue* p = end; p < vm.argsHigh; ++p)
        clearReg(vm, *p);
    vm.argsHigh = end;
}

std::int64_t jitSpreadArgs(VM& vm, std::uint32_t index)
{
    Frame* fr = vm.frameTop - 1;
    const Ins* ins = fr->code->code.data() + index;
    JSValue* R = fr->R;
    const std::uint32_t at = ins->b;
    JSValue* const window = R + at + 2 + (ins->c >> 1);  // the list's register: the arguments before it stay
    if ((ins->c & 1) && !arrayIterationIntact(vm, *window)) {
        // A Map, a Set or an iterator of one: an array of what it gives, which the interpreter can still be left to iterate.
        // (It iterates anything else.)
        JSArray* const items = isObject(*window) && arrayIterationProtosIntact(vm) ? vm.newArray(vm.protos.array) : nullptr;
        if (!items || !bi::appendTable(vm, items, *window))
            return -1;
        setReg(vm, *window, toJSValue(items));
    }
    auto* list = static_cast<JSArray*>(asObject(*window));
    const std::uint32_t n = list->length;
    if (spreadHoles(list, n))
        return -1;
    if (window + n + 8 > vm.stackEnd || n > (1u << 20) || !isFunction(R[at]))
        return -1;
    spreadOverWindow(vm, window, list, n);
    vm.stackTop = std::max(vm.stackTop, window + n);  // the window may reach past this frame's registers
    if (index < fr->code->elemProf.size())
        fr->code->elemProf[index] |= std::uint16_t(1u << std::min(n, 15u));
    return (ins->c >> 1) + n;
}

int jitIsPairs(VM* vm, JSValue iterator, JSValue next) noexcept
{
    if (!pairIterator(*vm, iterator, next))
        return 0;
    return !next.isNumber() && bi::iteratorStateOf(asObject(iterator))->how == bi::IteratorState::kArrayPairs ? 2 : 1;
}

int jitAwaited(VM* vm, JSValue v) noexcept
{
    JSValue result;
    return bi::awaitedAtOnce(*vm, v, &result);
}

int jitArraysIterate(VM* vm) noexcept
{
    return arrayIterationProtosIntact(*vm);
}

JSValue jitNewThisValue(VM& vm, JSValue callee)
{
    auto* f = static_cast<JSFunction*>(asObject(callee));
    Shape* root;
    if (vm.prototypeAt2(f)) [[likely]] {
        const JSValue pv = *f->slotAt(2);
        root = vm.rootShapeFor(isObject(pv) ? asObject(pv) : vm.protos.object, 3);
    } else {
        const JSValue pv = getProperty(vm, callee, vm.atoms.prototype);
        if (pv.isException())
            return pv;
        root = vm.rootShapeFor(isObject(pv) ? asObject(pv) : vm.protos.object, 3);
        release(pv);
    }
    return toJSValue(vm.newThis(f, root));
}

int jitProxyPart(VM& vm, std::uint32_t index)
{
    JitCtx c = jitCtx(vm, index, false);
    copyReg(vm, c.R[c.ins->a], proxyPart(vm, c.R[c.ins->b], c.ins->c));
    return 1;
}

int jitTrapResult(VM& vm, std::uint32_t index)
{
    JitCtx c = jitCtx(vm, index, false);
    return checkGetTrap(vm, asObject(c.R[c.ins->b]), c.atoms[c.ins->c], c.R[c.ins->a]);
}

int jitNewThis(VM& vm, std::uint32_t index)
{
    JitCtx c = jitCtx(vm, index, false);
    JSValue made = jitNewThisValue(vm, c.R[c.ins->b]);
    if (made.isException())
        return 0;
    setReg(vm, c.R[c.ins->a], made);
    return 1;
}

int jitIterPair(VM& vm, std::uint32_t index)
{
    JitCtx c = jitCtx(vm, index, false);
    return iterPair(vm, c.R, *c.ins);
}

int jitCallSpread(VM& vm, std::uint32_t index)
{
    JitCtx c = jitCtx(vm, index, false);
    const Ins* ins = c.ins;
    if (ins->opcode() != Op::CallSpread)
        return 2;
    JSValue* R = c.R;
    const std::uint32_t at = ins->b;
    JSValue* const window = R + at + 2 + (ins->c >> 1);
    if ((ins->c & 1) && !arrayIterationIntact(vm, *window))
        return 2;  // (the interpreter iterates the source)
    auto* list = static_cast<JSArray*>(asObject(*window));
    const std::uint32_t n = list->length;
    if (spreadHoles(list, n))
        return 2;
    if (window + n + 8 > vm.stackEnd || n > (1u << 20))
        return 2;
    const JSValue callee = R[at];
    if (!isFunction(callee))
        return 2;
    spreadOverWindow(vm, window, list, n);
    vm.stackTop = std::max(vm.stackTop, window + n);
    const JSValue res = vm.call(callee, R[at + 1], R + at + 2, (ins->c >> 1) + n);
    argsDone(vm, R + c.code->nregs);
    if (res.isException())
        return 0;
    setReg(vm, R[ins->a], res);
    return 1;
}

/// An iteration site that met something other than a plain array: optimized code does it the baseline code's way.
static void noteNotArray(CodeBlock* code, std::uint32_t index)
{
    if (index < code->prof.size())
        code->prof[index] |= opt::kProfFailed;
}

/// What an `IterInit` notes of the plain array it met: 1 for one of int32s, 2 for one of doubles, 4 for a match's.
static std::uint8_t noteWalk(const VM& vm, JSValue array)
{
    const auto* const a = static_cast<const JSArray*>(asObject(array));
    return a->ints() ? 1 : a->nums() ? 2 : a->h.shape == vm.matchShape ? 4 : 0;
}

int jitIterInit(VM& vm, std::uint32_t index)
{
    JitCtx c = jitCtx(vm, index, false);
    const Ins* ins = c.ins;
    JSValue* R = c.R;
    const JSValue src = R[ins->b];
    const bool array = arrayIterationIntact(vm, src);
    if (!array)
        noteNotArray(c.code, index);
    else if (index < c.code->prof.size())
        c.code->prof[index] |= noteWalk(vm, src);
    const bool typed = !array && typedIterationIntact(vm, src);
    if (typed)
        noteTyped(c.code, index, src);
    if (typed && asObject(src)->h.shape == vm.typedClassShape)
        noteIter(c.code, index, elemprof::kClassIter);
    if (!array && !typed && !stringIterationIntact(vm, src)) {
        // Any other iterable.
        JSValue iterator, next;
        const bool walk = bi::tableWalk(vm, src, &next);
        noteIter(c.code, index, walk ? elemprof::kTableIter : iterKind(vm, src));
        if (walk) {
            retain(src);
            setReg(vm, R[ins->a + 1], next);
            setReg(vm, R[ins->a], src);
            return 1;
        }
        if (!iteratorOf(vm, src, &iterator, &next))
            return 0;
        setReg(vm, R[ins->a + 1], keptNext(vm, next));
        setReg(vm, R[ins->a], iterator);
        return 1;
    }
    retain(src);
    setReg(vm, R[ins->a + 1], JSValue::int32(0));
    setReg(vm, R[ins->a], src);
    return 1;
}

int jitRestList(VM& vm, std::uint32_t index)
{
    JitCtx c = jitCtx(vm, index, false);
    return restList(vm, vm.frameTop - 1, c.ins);
}

int jitNewRegExp(VM& vm, std::uint32_t index)
{
    JitCtx c = jitCtx(vm, index, false);
    const Ins* ins = c.ins;
    JSValue r = regExpArgument(ins)
                    ? bi::argRegExpLiteral(vm, c.R[ins->a - 2], c.R[ins->a - 1], c.code->consts[ins->b], c.code->consts[ins->c])
                    : bi::newRegExpLiteral(vm, c.code->consts[ins->b], c.code->consts[ins->c]);
    if (r.isException())
        return 0;
    setReg(vm, c.R[ins->a], r);
    return 1;
}

int jitSharedRegExp(VM& vm, std::uint32_t index)
{
    JitCtx c = jitCtx(vm, index, false);
    const Ins* ins = c.ins;
    JSValue r = bi::sharedRegExpLiteral(vm, c.code->consts[ins->b], c.code->consts[ins->c]);
    if (r.isException())
        return 0;
    setReg(vm, c.R[ins->a], r);
    return 1;
}

int jitArgMap(VM& vm, std::uint32_t index)
{
    JitCtx c = jitCtx(vm, index, false);
    argMap(c.R[c.ins->a], c.ins->b);
    return 1;
}

int jitArgLoad(VM& vm, std::uint32_t index)
{
    JitCtx c = jitCtx(vm, index, false);
    const JSValue own = c.R[c.ins->a];
    const JSValue v = argLoad(vm, c.R[c.ins->b], c.ins->c, own);
    if (v != own)
        copyReg(vm, c.R[c.ins->a], v);
    return 1;
}

int jitArgStore(VM& vm, std::uint32_t index)
{
    JitCtx c = jitCtx(vm, index, false);
    argStore(vm, c.R[c.ins->a], c.ins->b, c.R[c.ins->c]);
    return 1;
}

int jitEnvHas(VM& vm, std::uint32_t index)
{
    JitCtx c = jitCtx(vm, index, false);
    const Ins* ins = c.ins;
    const JSValue env = c.R[ins->b];
    if (env.isNull()) {
        const bool has = globalHasBinding(vm, c.atoms[ins->c]);
        if (!vm.exception.isUndefined())
            return 0;
        setReg(vm, c.R[ins->a], JSValue::boolean(has));
        return 1;
    }
    setReg(vm, c.R[ins->a], JSValue::boolean(isObject(env) && asObject(env)->findOwn(vm, c.atoms[ins->c]) != nullptr));
    return 1;
}

int jitDefPrivMethod(VM& vm, std::uint32_t index)
{
    JitCtx c = jitCtx(vm, index, false);
    const Ins* ins = c.ins;
    JSValue* R = c.R;
    JSObject* target = asObject(R[ins->a]);
    const Op which = ins->opcode();
    if (which == Op::DefPrivMethod && addPrivate(vm, privateCacheAt(c.code, index), target, R[ins->b].asCell(), R[ins->c], 0))
        return 1;
    if (privateDefinedBefore(vm, target, R[ins->b].asCell(), which)) {
        vm.throwError(ErrorCode::TypeError, "Cannot initialize private methods of class twice on the same object");
        return 0;
    }
    if (privateRefused(vm, target)) [[unlikely]]
        return 0;
    if (which == Op::DefPrivMethod) {
        const std::uint32_t before = target->h.shape;
        retain(R[ins->c]);
        target->putOwn(vm, R[ins->b].asCell(), R[ins->c], 0);
        // The add, for the compiled code, as for a private field (`jitDefPrivate`).
        if (PrivateCache* pc = privateCacheAt(c.code, index); pc && !target->isProto() && !target->isDictionary(vm) && !proxyOf(target)) {
            Shape* now = target->shapeOf(vm);
            Shape* was = vm.shapeById(before);
            if (was && now->parent == was && now->key == R[ins->b].asCell() && now->attrs == 0 && was->count < target->h.aux)
                *pc = PrivateCache{R[ins->b].asCell(), before, was->count, target->h.shape};
        }
    } else {
        initAccessor(vm, target, R[ins->b].asCell(), R[ins->c], which == Op::DefPrivGetter, attr::kConfigurable);
    }
    return 1;
}

int jitIterNext(VM& vm, std::uint32_t index)
{
    JitCtx c = jitCtx(vm, index, false);
    const Ins* ins = c.ins;
    JSValue* R = c.R;
    const std::uint32_t it = ins->b;
    if (!R[it + 1].isInt32() || !isArray(R[it]))
        noteNotArray(c.code, index);
    if (bi::walksTable(R[it], R[it + 1])) {
        noteIter(c.code, index, asObject(R[it])->cls() == ObjClass::Set || R[it + 1].asNumber() < 0 ? elemprof::kTableIter : elemprof::kMapIter);
        JSValue item = bi::tableWalkItem(vm, R[it], &R[it + 1]);
        if (item.isHole()) {
            R[it + 1] = JSValue::undefined();
            if (ins->c)
                item = JSValue::undefined();
        }
        setReg(vm, R[ins->a], item);
        return 1;
    }
    if (!R[it + 1].isInt32()) {
        if (nextMissing(vm, R[it + 1])) {
            clearReg(vm, R[it + 1]);
            return 0;
        }
        if (!isFunction(R[it + 1])) {
            copyReg(vm, R[ins->a], ins->c ? JSValue::undefined() : JSValue::hole());
            return 1;
        }
        const JSObject* o = isObject(R[it]) ? asObject(R[it]) : nullptr;
        const bi::IteratorState* const state = o && o->cls() == ObjClass::Iterator ? bi::iteratorStateOf(asObject(R[it])) : nullptr;
        const auto how = state ? state->how : bi::IteratorState::kAny;
        noteIter(c.code, index, how == bi::IteratorState::kTableValues ? elemprof::kTableIter : how == bi::IteratorState::kTablePairs ? elemprof::kMapIter :
                                state && R[it + 1] == vm.origNativeNext[state->family] ? bi::arrayWalkOf(state) : elemprof::kOtherIter);
#if SCRIPT_VM_TIERS
        if (vm.ticks <= 1 && o && o->cls() == ObjClass::Generator)
            if (const GenPlan* plan = genStateOf(asObject(R[it]))->resumeCode->gen; plan && plan->step)
                noteHot(vm, c.code, index, plan->step->uid);
#endif
        JSValue value;
        const int step = iteratorStep(vm, R[it], R[it + 1], &value);
        if (step <= 0) {
            clearReg(vm, R[it + 1]);
            if (step < 0)
                return 0;
            copyReg(vm, R[ins->a], ins->c ? JSValue::undefined() : JSValue::hole());
        } else {
            setReg(vm, R[ins->a], value);
        }
        return 1;
    }
    const JSValue src = R[it];
    const std::int32_t at = R[it + 1].asInt32();
    JSValue out = JSValue::undefined();
    bool owned = false, done;
    std::int32_t step = 1;
    if (isArray(src)) {
        auto* a = static_cast<JSArray*>(asObject(src));
        done = std::uint32_t(at) >= a->length;
        if (!done && !a->holeAt(at)) {
            out = a->get(at);
        } else if (!done) {
            out = bi::readHole(vm, a, std::uint32_t(at));
            if (out.isException())
                return 0;
            owned = true;
        }
    } else if (isObject(src)) {
        if (asObject(src)->cls() == ObjClass::TypedArray)
            noteTyped(c.code, index, src);
        out = sparseStep(vm, src, std::uint32_t(at), &done);
        if (out.isException())
            return 0;
        owned = !done;
    } else {
        StringCell* s = asString(src);
        done = std::uint32_t(at) >= s->length;
        if (!done) {
            const StringView text = s->text();
            std::size_t n = 1;
            if (base::isHighSurrogate(text[std::size_t(at)]) && std::size_t(at) + 1 < text.size() &&
                base::isLowSurrogate(text[std::size_t(at) + 1]))
                n = 2;
            out = makeString(vm, text.substr(std::size_t(at), n));
            owned = true;
            step = std::int32_t(n);
        }
    }
    if (done) {
        if (!ins->c)
            out = JSValue::hole();
        else
            R[it + 1] = JSValue::int32(kIterEnded);
    } else {
        R[it + 1] = JSValue::int32(at + step);
    }
    if (owned)
        setReg(vm, R[ins->a], out);
    else
        copyReg(vm, R[ins->a], out);
    return 1;
}

bool generatorInCell(const CodeBlock* c) noexcept { return generatorBytes(c) <= TraceHeap::kMaxSmall; }

std::size_t generatorCellBytes(const CodeBlock* c) noexcept { return generatorBytes(c); }

bool generatorTakes(VM&, const Frame* fr, CodeBlock* d)
{
    if (!(d->flags & CodeBlock::kGenerator) || fr->gen.isUndefined())
        return true;
    if (!d->suspendMax)
        opt::planSuspends(*d);
    return genStateOf(asObject(fr->gen))->room >= d->suspendMax;
}

int jitGenOp(VM& vm, std::uint32_t index)
{
    Frame* fr = vm.frameTop - 1;
    genOp(fr->R, fr->code->code[index]);
    return 1;
}

int jitAsyncEnd(VM& vm, std::uint32_t index)
{
    JitCtx c = jitCtx(vm, index, false);
    setReg(vm, c.R[c.ins->a], asyncEnd(vm, *c.ins, c.R[c.ins->b]));
    return 1;
}

int jitStartStopped(VM& vm, std::uint32_t index)
{
    JitCtx c = jitCtx(vm, index, false);
    setReg(vm, c.R[c.ins->a], startStopped(vm, c.code, c.R, *c.ins));
    return 1;
}

int jitGenStep(VM& vm, std::uint32_t index)
{
    JitCtx c = jitCtx(vm, index, false);
    return genStepOp(vm, c.R, *c.ins);
}

int jitAsyncGenNext(VM& vm, std::uint32_t index)
{
    JitCtx c = jitCtx(vm, index, false);
    return asyncGenNextOp(vm, vm.frameTop - 1, *c.ins);
}

int jitGenLeave(VM& vm, std::uint32_t index, std::uint64_t bits)
{
    Frame* fr = vm.frameTop - 1;
    const Ins* ins = fr->code->code.data() + index;
    JSValue* R = fr->R;
    GenState* g = genStateOf(asObject(R[ins->b]));
    vm.stackTop = R + fr->code->nregs;
    const bool finished = g->state != GenState::Suspended;
    if (g->state == GenState::Running) {  // it threw
        g->state = GenState::Done;
        g->clear_();
    }
    if (ins->opcode() == Op::AsyncGenNext) {
        JSValue out = JSValue::undefined();
        bool done = false, ok = bits != 0;
        if (ok) {
            retain(JSValue::raw(bits));
            if (!finished)
                vm.suspendedOnAwait = g->resumeCode->code[g->pcIndex - 1].opcode() == Op::Await;
            ok = yielded(vm, g, JSValue::raw(bits), finished, &out, &done, nullptr);
        }
        const int what = bi::asyncGenSteppedHere(vm, R[ins->b], ok, &out, done);
        if (what < 0)
            return 0;
        setReg(vm, R[ins->a], out);
        R[ins->c] = JSValue::int32(what);
        return 1;
    }
    if (ins->opcode() != Op::IterNext) {
        if (!bits)
            return 0;
        const bool raw = g->raw && !finished;
        g->raw = false;
        JSValue out = JSValue::raw(bits);
        int what = finished ? 1 : 0;
        if (raw) {
            retain(out);
            what = delegated(vm, out, &out);
            if (what < 0)
                return 0;
            setReg(vm, R[ins->a], out);
        } else {
            R[ins->a] = out;
        }
        R[ins->c + 1] = JSValue::int32(what);
        return 1;
    }
    if (!bits) {
        clearReg(vm, R[ins->b + 1u]);
        return 0;
    }
    if (finished) {
        clearReg(vm, R[ins->b + 1u]);
        R[ins->a] = ins->c ? JSValue::undefined() : JSValue::hole();
        return 1;
    }
    if (!g->raw) {
        R[ins->a] = JSValue::raw(bits);
        return 1;
    }
    // What a `yield*` passes on is the inner iterator's own result object.
    g->raw = false;
    Handle res = Handle::retained(JSValue::raw(bits));
    JSValue value;
    const int step = bi::iterResultStep(vm, res.get(), &value);
    if (step <= 0) {
        clearReg(vm, R[ins->b + 1u]);
        if (step < 0)
            return 0;
        R[ins->a] = ins->c ? JSValue::undefined() : JSValue::hole();
        return 1;
    }
    setReg(vm, R[ins->a], value);
    return 1;
}

int jitWalkCloses(VM* vm, JSValue src) noexcept
{
    const JSValue iterator = bi::tableWalkIterator(*vm, src, JSValue::int32(0));
    release(iterator);
    return !iterator.isUndefined();
}

int jitIterClose(VM& vm, std::uint32_t index)
{
    JitCtx c = jitCtx(vm, index, false);
    if (bi::walksTable(c.R[c.ins->a], c.R[c.ins->a + 1]))
        return jitWalkCloses(&vm, c.R[c.ins->a]) ? 2 : 1;
    if (!isFunction(c.R[c.ins->a + 1]) && c.R[c.ins->a + 1] != vm.noNext)
        return 1;
    noteNotArray(c.code, index);
    const JSValue iterator = c.R[c.ins->a];
    if (!isObject(iterator) || asObject(iterator)->cls() != ObjClass::Generator)
        return 2;
    const int closed = closeGenerator(vm, asObject(iterator));
    if (!closed)
        return 2;
    setReg(vm, c.R[c.ins->a + 1], JSValue::undefined());
    if (closed < 0) {
        if (!c.ins->b)
            return 0;
        vm.clearException();
    }
    return 1;
}

bool jitUnwrapCall(VM& vm, JSValue* R, std::uint32_t* base, std::uint32_t* argc) noexcept
{
    return unwrapCall(vm, R, base, argc);
}

void jitUnwrapBound(VM& vm, JSValue* R, std::uint32_t base, std::uint32_t* argc)
{
    if (vm.deferred)
        unwrapBound<true>(vm, R, base, argc);
    else
        unwrapBound<false>(vm, R, base, argc);
}

/// A call of a block with `kRestRegs` that has no compiled code yet: each `JNotRest` expects this call's count from now on, and
/// the call after it passes that many. (No frame is between the two.)
void learnRest(const VM& vm, CodeBlock* c, std::uint32_t argc) noexcept
{
    const std::uint32_t fixed = restFrom(c), n = argc > fixed ? argc - fixed : 0;
    if (n > CodeBlock::kRestRoom || helperWrites(vm, c))
        return;
    for (std::size_t i = 0; i + 1 < c->code.size(); ++i)
        // (In a copy with the call after it run in place, that call's count is part of the copy.)
        if (const Op next = c->code[i + 1].opcode();
            c->code[i].opcode() == Op::JNotRest && (next == Op::Call || next == Op::New || next == Op::SuperCall)) {
            c->code[i + 1].c = std::uint16_t(c->code[i + 1].c - c->code[i].a + n);
            c->code[i].a = std::uint16_t(n);
        }
}

JSArray* jitCaptureArguments(VM& vm, const CodeBlock* c, const JSValue* args, std::uint32_t argc)
{
    // The callee is in the register under `this`, as the call left it.
    const JSValue callee = args[-2];
    const bool own = isFunction(callee) && static_cast<JSFunction*>(asObject(callee))->code == c;
    return captureArgumentsFor(vm, c, args, argc, own ? callee : JSValue::undefined());
}

int jitInstanceOf(VM& vm, std::uint32_t index)
{
    JitCtx c = jitCtx(vm, index, false);
    const int r = instanceOf(vm, c.R[c.ins->b], c.R[c.ins->c]);
    if (r < 0)
        return 0;
    setReg(vm, c.R[c.ins->a], JSValue::boolean(r != 0));
    return 1;
}

int jitBinaryImm(VM& vm, std::uint32_t index)
{
    JitCtx c = jitCtx(vm, index, false);
    const Ins* ins = c.ins;
    JSValue* R = c.R;
    const JSValue a = R[ins->b];
    const JSValue y = JSValue::int32(std::int16_t(ins->c));
    const Op op = ins->opcode();
    const Op generic = op == Op::AddI ? Op::Add : op == Op::SubI ? Op::Sub : op == Op::MulI ? Op::Mul : op == Op::ModI ? Op::Mod
                       : op == Op::BitAndI ? Op::BitAnd : op == Op::BitOrI ? Op::BitOr : op == Op::BitXorI ? Op::BitXor
                       : op == Op::ShlI ? Op::Shl : op == Op::ShrI ? Op::Shr : Op::UShr;
    const JSValue r = generic == Op::Add ? add(vm, a, y) : arithmetic(vm, generic, a, y);
    if (r.isException())
        return 0;
    setReg(vm, R[ins->a], r);
    return 1;
}

/// `o[k]` from compiled code where the megamorphic table missed: a plain object of many names (a dictionary) and an atom
/// or a symbol for a key, read from the dictionary itself without the interpreter's way in, or from the plain objects it
/// inherits from. 0 when it is not that case or the property is no data property (the general read then runs).
extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmJitDictRead(VM* vm, std::uint64_t objectBits, std::uint64_t keyBits) noexcept
{
    const JSValue base = JSValue::raw(objectBits), k = JSValue::raw(keyBits);
    if (!isObject(base) || !k.isCell() || !(isSymbol(k) || (isString(k) && asString(k)->interned)))
        return 0;
    JSObject* o = asObject(base);
    if (o->cls() != ObjClass::Plain || !o->isDictionary(*vm))
        return 0;
    // (A dictionary has its rare part, so it is never a young cell: its slots are where `slotAt` says.)
    const Dictionary& d = *o->rare()->dict;
    if (const std::int32_t i = d.find(k.asCell()); i >= 0)
        return (d.entries[std::uint32_t(i)].attrs & attr::kAccessor) ? 0 : o->slotAt(std::uint32_t(i))->bits;
    if (isSymbol(k) && static_cast<ecmascript::SymbolCell*>(k.asCell())->isPrivate)
        return 0;
    while ((o = o->proto(*vm))) {
        std::uint8_t attrs = 0;
        if (o->cls() != ObjClass::Plain || answersForKeys(o))
            return 0;
        if (const JSValue* slot = o->findOwn(*vm, k.asCell(), &attrs))
            return (attrs & attr::kAccessor) ? 0 : slot->bits;
    }
    return JSValue::undefined().bits;
}

/// What `length` is of a value, by the megamorphic table where nothing else says it: 0 when that is no plain read.
extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmJitLength(VM* vm, std::uint64_t bits) noexcept
{
    const JSValue v = JSValue::raw(bits);
    if (isString(v))
        return JSValue::int32(std::int32_t(asString(v)->length)).bits;
    JSObject* const o = v.isNumber() ? vm->protos.number : v.isBool() ? vm->protos.boolean : isObject(v) ? asObject(v) : nullptr;
    if (!o)
        return 0;
    if (hasElems(o))
        return JSValue::boxNumber(double(static_cast<JSArray*>(o)->length)).bits;
    if (o->cls() == ObjClass::TypedArray)
        return typedLengthPlain(*vm, o) ? JSValue::boxNumber(double(static_cast<JSTypedArray*>(o)->length)).bits : 0;
    if (o->cls() == ObjClass::Function && !proxyOf(o)) {
        auto* const f = static_cast<JSFunction*>(o);
        if (!(f->flags & JSFunction::kLazyProps)) {
            std::uint8_t attrs = 0;
            const JSValue* const slot = f->findOwn(*vm, vm->atoms.length, &attrs);
            return slot && !(attrs & attr::kAccessor) ? slot->bits : 0;
        }
        const Rare* const r = f->rare();
        return !(f->flags & JSFunction::kNative) ? JSValue::int32(std::int32_t(f->code->length)).bits : r ? JSValue::int32(std::int32_t(r->fnLength)).bits : 0;
    }
    if (!isObject(v)) {
        // (A number has none, which the table does not say. Of the last two objects asked, by their shapes, that is known.)
        JSObject* const top = o->proto(*vm);
        const std::uint64_t shapes = top ? std::uint64_t(o->h.shape) << 32 | top->h.shape : 0;
        if (shapes && shapes == vm->withoutLength && !top->proto(*vm))
            return JSValue::undefined().bits;
        for (JSObject* p = o; p; p = p->proto(*vm)) {
            std::uint8_t attrs = 0;
            if (proxyOf(p) || p->cls() == ObjClass::TypedArray)
                return 0;
            if (const JSValue* const slot = p->findOwn(*vm, vm->atoms.length, &attrs))
                return attrs & attr::kAccessor ? 0 : slot->bits;
        }
        if (shapes && !o->isDictionary(*vm) && !top->isDictionary(*vm))
            vm->withoutLength = shapes;
        return JSValue::undefined().bits;
    }
    if (JSValue found; megaReadPlain(*vm, o, vm->atoms.length, &found))
        return found.bits;
    return scriptVmJitDictRead(vm, toJSValue(o).bits, JSValue::cell(vm->atoms.length).bits);
}

/// The property a value names, with a count of its own: null for an object, a BigInt, a private name and where there is no memory.
static Key nameOf(VM& vm, JSValue k) noexcept
{
    if (isObject(k) || isBigInt(k) || (isSymbol(k) && static_cast<ecmascript::SymbolCell*>(k.asCell())->isPrivate))
        return nullptr;
    try {
        ContextImpl::NoCollectScope none(vm.ctx);  // (the caller's values are in registers)
        return toPropertyKey(vm, k);
    } catch (...) {
        return nullptr;
    }
}

/// `o` is read or written by a whole number that `Dictionary::ints` does not say anything of: a dictionary that has met this a few
/// times gets one. Not a prototype or the global object, whose writes the runtime watches, and nothing that inherits from
/// more than `Object.prototype`: code takes a number that is not there for undefined.
[[gnu::noinline]] static void askInts(VM& vm, JSObject* o) noexcept
{
    constexpr std::uint8_t kAsks = 8;
    if (o->cls() != ObjClass::Plain || o->isProto() || vm.isGlobal(o))
        return;
    if (Shape* const s = o->shapeOf(vm); !s->isDictionary()) {
        // A small object with whole numbers for names, asked again and again: a table too. (Its shape counts; what objects made
        // over and over cost that way is little against the questions.)
        constexpr std::uint8_t kSmallAsks = 32;
        if (!(s->flags & Shape::kIndexNames) || s->proto != vm.protos.object || ++s->intAsks < kSmallAsks)
            return;
        s->intAsks = 0;
        try {
            o->toDictionary(vm);
        } catch (...) {
            return;
        }
        o->rare()->dict->intAsks = kAsks - 1;
    }
    Dictionary& d = *o->rare()->dict;
    if (d.ints || d.live / 2 < d.intTried || ++d.intAsks < kAsks)
        return;
    d.intAsks = 0;
    d.intTried = d.live;
    if (JSObject* const p = o->proto(vm); p && p != vm.protos.object)
        return;
    d.intInside = o->h.aux;
    d.indexInts();
}

/// `n in o` for a plain object: true, a hole if not; 0 where that is not all there is to it.
extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmJitCutArray(VM* vm, std::uint64_t objectBits, std::uint64_t n) noexcept
{
    const JSValue v = JSValue::raw(objectBits), to = JSValue::raw(n);
    if (!isObject(v) || asObject(v)->cls() != ObjClass::Array || !to.isInt32())
        return 0;
    auto* const a = static_cast<JSArray*>(asObject(v));
    // (Elements with attributes of their own are properties by name.)
    if ((a->h.flags & cellflags::kFrozen) || std::uint32_t(to.asInt32()) > a->length || a->propertyCount(*vm) != 0)
        return 0;
    a->resize(*vm, std::uint32_t(to.asInt32()));
    return 1;
}

extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmJitHasIndex(VM* vm, std::uint64_t objectBits, std::uint32_t n) noexcept
{
    Key key = nullptr;
    std::uint64_t has = JSValue::hole().bits;
    for (JSObject* o = asObject(JSValue::raw(objectBits)); o; o = o->proto(*vm)) {
        if (o->cls() != ObjClass::Plain || answersForKeys(o)) {
            has = 0;
            break;
        }
        bool known;
        JSValue* slot = o->intSlot(n, &known);
        if (!known && (o->shapeOf(*vm)->flags & (Shape::kIndexNames | Shape::kDictionary))) {
            askInts(*vm, o);
            if (!key && !(key = nameOf(*vm, JSValue::int32(std::int32_t(n))))) {
                has = 0;
                break;
            }
            slot = o->findOwn(*vm, key);
        }
        if (slot) {
            has = JSValue::boolean(true).bits;
            break;
        }
    }
    if (key)
        detail::decRef(key);
    return has;
}

/// `o` was just written by a whole number, at a place that does so often: with a few such names and no other it becomes a
/// dictionary, which is read by a number at once (`Dictionary::ints`).
constexpr std::uint32_t kFewInts = 4;
static void tableOfInts(VM& vm, JSObject* o) noexcept
{
    constexpr std::uint32_t kMost = 64;
    const Shape* const s = o->shapeOf(vm);
    if (s->isDictionary() || s->count < kFewInts || s->count > kMost || !(s->flags & Shape::kIndexNames) || o->proto(vm) != vm.protos.object)
        return;
    std::uint32_t n;
    for (const Shape* q = s; q->count; q = q->parent)
        if (!isString(JSValue::cell(q->key)) || !arrayIndexOf(q->key, &n))
            return;
    try {
        o->toDictionary(vm);
    } catch (...) {  // (no memory: it stays as it is)
        return;
    }
    o->rare()->dict->intInside = o->h.aux;
    o->rare()->dict->indexInts();
}

/// The store of a value under `n` that `o`, of shape `before` until then, has just had: the next one goes by `VM::plainIndexPuts`.
/// Of an object with few names, which `tableOfInts` leaves as it is.
static void keepIndexPut(VM& vm, JSObject* o, std::uint32_t before, std::int32_t n) noexcept
{
    Shape* const s = o->shapeOf(vm);
    if (s->isDictionary() || s->count >= kFewInts || s->proto != vm.protos.object || !vm.realms_.empty() || (o->h.flags & cellflags::kHasRare))
        return;
    try {
        ContextImpl::NoCollectScope none(vm.ctx);
        const Key key = toPropertyKey(vm, JSValue::int32(n));
        std::uint8_t attrs = 0;
        const std::int32_t at = s->indexOf(key, &attrs);
        detail::decRef(key);
        if (at < 0 || attrs != attr::kDefault)
            return;
        if (s->id == before)
            vm.slotReplaced(s, std::uint32_t(at));
        else if (!s->parent || s->parent->id != before || s->parent->root != s->root || !vm.plainHoleStores())
            return;
        vm.plainIndexPutOf(before, n) = {before, std::uint32_t(at), s->id == before ? 0 : s->id, n};
    } catch (...) {  // (no memory: it is found again)
    }
}

extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmJitKeyedRead(VM* vm, std::uint64_t objectBits, std::uint64_t keyBits) noexcept
{
    const JSValue base = JSValue::raw(objectBits), k = JSValue::raw(keyBits);
    if (!isObject(base) || asObject(base)->cls() != ObjClass::Plain)
        return 0;
    if (k.isInt32() && k.asInt32() >= 0) {
        if (const VM::PlainIndexRead& e = vm->plainIndexReadOf(asObject(base)->h.shape, k.asInt32()); e.shape == asObject(base)->h.shape && e.n == k.asInt32())
            return asObject(base)->slotAt(e.slot)->bits;
        // Plain objects without a name that is an index, all the way up: it is not there.
        JSObject* p = asObject(base);
        while (p->cls() == ObjClass::Plain && !(p->shapeOf(*vm)->flags & (Shape::kIndexNames | Shape::kDictionary)))
            if (p = p->proto(*vm); !p)
                return JSValue::undefined().bits;
        bool known;
        if (const JSValue* const slot = asObject(base)->intSlot(std::uint32_t(k.asInt32()), &known))
            return slot->bits;
        if (!known)
            askInts(*vm, asObject(base));
        // An index no object has by name: no name is made for it.
        bool plain = true;
        for (JSObject* o = asObject(base); o && plain; o = o->proto(*vm))
            plain = o->cls() == ObjClass::Plain && !answersForKeys(o);
        JSValue none;
        if (plain && readAbsentIndex(*vm, asObject(base), std::uint32_t(k.asInt32()), &none))
            return none.bits;
    }
    const bool name = isString(k) && asString(k)->interned;
    const Key key = name ? k.asCell() : nameOf(*vm, k);
    if (!key)
        return 0;
    if (JSValue known; !name && isString(k) && megaReadPlain(*vm, asObject(base), key, &known)) {
        detail::decRef(key);
        return known.bits;
    }
    std::uint64_t found = JSValue::undefined().bits;
    for (JSObject* o = asObject(base); o; o = o->proto(*vm)) {
        std::uint8_t attrs = 0;
        if (o->cls() != ObjClass::Plain || answersForKeys(o)) {
            found = 0;
            break;
        }
        if (const JSValue* slot = o->findOwn(*vm, key, &attrs)) {
            found = (attrs & attr::kAccessor) ? 0 : slot->bits;
            if (found && k.isInt32() && o == asObject(base) && !o->isDictionary(*vm))
                vm->plainIndexReadOf(o->h.shape, k.asInt32()) = {o->h.shape, o->indexOfSlot(slot), k.asInt32()};
            break;
        }
    }
    if (!name)
        detail::decRef(key);
    return found;
}

extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmJitKeyedPut(VM* vm, std::uint64_t objectBits, std::uint64_t keyBits, std::uint64_t v) noexcept
{
    const JSValue base = JSValue::raw(objectBits);
    // (Not the global object or a prototype, whose writes the runtime watches.)
    if (!isObject(base) || asObject(base) == vm->global || asObject(base)->isProto())
        return 0;
    JSObject* const o = asObject(base);
    if (o->cls() == ObjClass::Array && isSymbol(JSValue::raw(keyBits)) && !static_cast<ecmascript::SymbolCell*>(JSValue::raw(keyBits).asCell())->isPrivate)
        return !o->isDictionary(*vm) && megaPut(*vm, o, JSValue::raw(keyBits).asCell(), JSValue::raw(v));
    if (o->cls() == ObjClass::Array)
        return JSValue::raw(keyBits).isInt32() && JSValue::raw(keyBits).asInt32() >= 0 &&
               putElement(*vm, static_cast<JSArray*>(o), std::uint32_t(JSValue::raw(keyBits).asInt32()), JSValue::raw(v));
    if (o->cls() != ObjClass::Plain)
        return 0;
    const std::uint32_t before = o->h.shape;
    if (const JSValue k = JSValue::raw(keyBits); k.isInt32() && k.asInt32() >= 0) {
        if (const VM::PlainIndexPut& e = vm->plainIndexPutOf(before, k.asInt32()); e.shape == before && e.n == k.asInt32()) {
            if (!e.next) {
                storeSlot(o, o->slotAt(e.slot), JSValue::raw(v));
                return 1;
            }
            if (const Shape* const s = vm->shapeById(e.next); s && s->id == e.next && e.slot < o->h.aux && !(o->h.flags & cellflags::kNotExtensible) && vm->holeCellPlain()) {
                storeNewSlot(o, o->slotAt(e.slot), JSValue::raw(v));
                o->h.shape = e.next;
                return 1;
            }
        }
        bool known;
        if (JSValue* const slot = o->intSlot(std::uint32_t(k.asInt32()), &known)) {
            storeSlot(o, slot, JSValue::raw(v));
            return 1;
        }
        if (!known) {
            askInts(*vm, o);
        } else if (!(o->h.flags & cellflags::kNotExtensible) && (!o->proto(*vm) || vm->holeCellPlain())) {
            // One more of a table of numbers, under nothing that has such a name.
            try {
                ContextImpl::NoCollectScope none(vm->ctx);
                const Key key = toPropertyKey(*vm, k);
                o->addInt(*vm, key, std::uint32_t(k.asInt32()), JSValue::raw(v));
                retain(JSValue::raw(v));
                detail::decRef(key);
                return 1;
            } catch (...) {
                return 0;
            }
        }
    }
    const Key key = nameOf(*vm, JSValue::raw(keyBits));
    if (!key)
        return 0;
    bool done = !o->isDictionary(*vm) && megaPut(*vm, o, key, JSValue::raw(v));
    if (!done) {
        std::uint8_t attrs = 0;
        if (JSValue* slot = o->findOwn(*vm, key, &attrs)) {
            done = (attrs & (attr::kWritable | attr::kAccessor)) == attr::kWritable;
            if (done)
                storeSlot(o, slot, JSValue::raw(v));
        } else if (plainAdd(*vm, o, key)) {
            try {
                ContextImpl::NoCollectScope none(vm->ctx);
                o->addProperty(*vm, key, JSValue::raw(v), attr::kDefault);
                retain(JSValue::raw(v));
                done = true;
            } catch (...) {  // (no memory: nothing was stored)
            }
        }
    }
    detail::decRef(key);
    if (done && JSValue::raw(keyBits).isInt32() && JSValue::raw(keyBits).asInt32() >= 0)
        keepIndexPut(*vm, o, before, JSValue::raw(keyBits).asInt32());
    // (A number far past how many names it has: `Dictionary::ints` would not reach it.)
    if (done && JSValue::raw(keyBits).isInt32() && JSValue::raw(keyBits).asInt32() < 1024)
        tableOfInts(*vm, o);
    return done;
}

/// The name `k` reads and writes on the plain object `o`, held by the VM, where finding it at once is worth it: of `true`,
/// `false`, `null` and `undefined`; of a small integer on a dictionary (a map by ids), once it has been made. Else `k`.
JSValue nameAtOnce(VM& vm, JSObject* o, JSValue k) noexcept
{
    if (o->cls() != ObjClass::Plain)
        return k;
    if (k.bits <= kUndefined)
        return JSValue::cell(vm.wordNames[k.bits]);
    if (!k.isInt32() || std::uint32_t(k.asInt32()) >= VM::kIndexKeys || !o->isDictionary(vm))
        return k;
    const auto n = std::uint32_t(k.asInt32());
    const Key* chunk = n < VM::kSmallIndexKeys ? vm.smallIndexKeys : vm.indexKeyChunks[n / VM::kSmallIndexKeys];
    return chunk && chunk[n % VM::kSmallIndexKeys] ? JSValue::cell(chunk[n % VM::kSmallIndexKeys]) : k;
}

/// A key that is the text of an index, of something that has elements (`for (i in a) a[i]`): the index as an int32, which
/// names the same property. Any other key as it is.
static inline JSValue indexOfElems(JSValue base, JSValue k) noexcept
{
    std::uint32_t at;
    return isString(k) && isObject(base) && (hasElems(asObject(base)) || asObject(base)->cls() == ObjClass::TypedArray) &&
                   !asString(k)->isRope() && arrayIndexOf(k.asCell(), &at) && at <= 0x7FFFFFFFu
               ? JSValue::int32(std::int32_t(at)) : k;
}

int jitGetElem(VM& vm, std::uint32_t index)
{
    JitCtx c = jitCtx(vm, index, false);
    if (vm.ticks <= 1 && !refillTicks(vm)) [[unlikely]]
        return 0;
    const Ins* ins = c.ins;
    JSValue* R = c.R;
    const JSValue base = R[ins->b];
    JSValue k = R[ins->c];
    noteTrapOf(vm, c.code, index, base, TrapSet::kGet);
    if (k.isInt32() && k.asInt32() >= 0 && isObject(base) && asObject(base)->cls() == ObjClass::Plain) {
        bool known;
        if (const JSValue* const slot = asObject(base)->intSlot(std::uint32_t(k.asInt32()), &known)) {
            noteElem(c.code, index, base);
            copyReg(vm, R[ins->a], *slot);
            return 1;
        }
        if (!known)
            askInts(vm, asObject(base));
    }
    if (!k.isCell() && isObject(base))
        k = nameAtOnce(vm, asObject(base), k);
    if (isString(k) && isObject(base) && !hasElems(asObject(base)) && asObject(base)->cls() != ObjClass::TypedArray &&
        asObject(base)->cls() != ObjClass::Arguments && index < c.code->elemProf.size())
        c.code->elemProf[index] |= elemprof::kNamed;  // (what the megamorphic table answers: `ssaGetElem`)
    else
        noteElem(c.code, index, base);
    if (k.isDouble()) {
        const double d = k.asDouble();
        if (d >= 0 && d < 2147483648.0 && double(std::int32_t(d)) == d)
            k = JSValue::int32(std::int32_t(d));
    } else {
        k = indexOfElems(base, k);
    }
    if (k.isInt32() && k.asInt32() >= 0) {
        if (isObject(base) && hasElems(asObject(base))) {
            auto* a = static_cast<JSArray*>(asObject(base));
            const std::uint32_t i = std::uint32_t(k.asInt32());
            if (i < a->length && !a->holeAt(i)) {
                copyReg(vm, R[ins->a], a->get(i));
                return 1;
            }
            if (plainHoleRead(vm, a)) {
                vm.noteHoleShape(c.code, index, a);
                setReg(vm, R[ins->a], JSValue::undefined());
                return 1;
            }
        } else if (isObject(base) && asObject(base)->cls() == ObjClass::TypedArray) {
            auto* t = static_cast<JSTypedArray*>(asObject(base));
            const std::uint32_t i = std::uint32_t(k.asInt32());
            if (i < t->length && !isBigKind(t->kind)) {
                const JSValue v = loadNumber(t->kind, t->data + std::size_t(i) * kElemSize[std::size_t(t->kind)]);
                if (t->kind == ElemKind::Uint32 && v.isDouble() && index < c.code->prof.size())
                    c.code->prof[index] |= 2;  // (for the graph tier: not each is an int32)
                setReg(vm, R[ins->a], v);
                return 1;
            }
        } else if (isString(base)) {
            StringCell* s = asString(base);
            const std::uint32_t i = std::uint32_t(k.asInt32());
            if (i < s->length) {
                const JSValue ch = makeString(vm, s->text().substr(i, 1));
                setReg(vm, R[ins->a], ch);
                return 1;
            }
        }
    }
    if (k.isInt32() && isObject(base) && asObject(base)->cls() == ObjClass::Plain && !hasElems(asObject(base)) &&
        asObject(base)->isDictionary(vm)) {
        // A map by numbers with many of them: its own data property of the name, when that name has been made.
        const std::int32_t n = k.asInt32();
        const Key* chunk = n < 0 || n >= std::int32_t(VM::kIndexKeys) ? nullptr
                           : n < std::int32_t(VM::kSmallIndexKeys)    ? vm.smallIndexKeys
                                                                      : vm.indexKeyChunks[std::size_t(n) / VM::kSmallIndexKeys];
        const Key name = chunk ? chunk[std::size_t(n) % VM::kSmallIndexKeys] : nullptr;
        std::uint8_t attrs = 0;
        if (JSValue* slot = name ? asObject(base)->findOwn(vm, name, &attrs) : nullptr; slot && !(attrs & attr::kAccessor)) {
            copyReg(vm, R[ins->a], *slot);
            return 1;
        }
    }
    if (k.isInt32() && k.asInt32() >= 0 && isObject(base)) {
        // An index no object has by name: no name is made for it (as `L_GetElem`); before the cache of
        // small indexes below, which would make the name to learn where it is.
        JSValue v;
        if (readAbsentIndex(vm, asObject(base), std::uint32_t(k.asInt32()), &v)) {
            if (v.isException())
                return 0;
            setReg(vm, R[ins->a], v);
            return 1;
        }
    }
    if (k.isInt32() && k.asInt32() >= 0 && k.asInt32() < std::int32_t(VM::kIndexKeys) && isObject(base) &&
        asObject(base)->cls() == ObjClass::Plain && !hasElems(asObject(base))) {
        // A plain object used as a map by small numbers: its own data property of that name (`VM::plainIndexReads`).
        JSObject* o = asObject(base);
        const std::int32_t n = k.asInt32();
        VM::PlainIndexRead& e = vm.plainIndexReadOf(o->h.shape, n);
        if (e.shape == o->h.shape && e.n == n) {
            copyReg(vm, R[ins->a], *o->slotAt(e.slot));
            return 1;
        }
        if (!o->isDictionary(vm) && !(o->h.flags & cellflags::kHasRare)) {
            const Key name = toPropertyKey(vm, k);
            std::uint8_t attrs = 0;
            const std::int32_t at = o->shapeOf(vm)->indexOf(name, &attrs);
            detail::decRef(name);
            if (at >= 0 && !(attrs & attr::kAccessor)) {
                e.shape = o->h.shape;
                e.n = n;
                e.slot = std::uint32_t(at);
                copyReg(vm, R[ins->a], *o->slotAt(e.slot));
                return 1;
            }
        }
    }
    if (base.isNullish()) {
        vm.throwError(ErrorCode::TypeError, nullishReadMessage(base, k));
        return 0;
    }
    if (isPrivateKey(k)) {
        PrivateCache* pc = privateCacheAt(c.code, index);
        if (JSValue* slot = privateCached(pc, base, k)) {
            copyReg(vm, R[ins->a], *slot);
            return 1;
        }
        const JSValue v = privateGet(vm, base, k);
        if (v.isException())
            return 0;
        setReg(vm, R[ins->a], v);
        learnPrivate(vm, pc, base, k, false);
        if (isObject(R[ins->b]) && R[ins->b] == base)
            megaLearnRead(vm, asObject(base), k.asCell());
        return 1;
    }
    if (isObject(base) && k.isCell() && (isSymbol(k) || (isString(k) && asString(k)->interned))) {
        // An object of many names (a dictionary) is its own table: the name's slot at once. The site's cache and the
        // megamorphic cache hold a few names each, and a loop over thousands of names misses both at every read.
        if (JSObject* o = asObject(base); o->cls() == ObjClass::Plain && o->isDictionary(vm)) {
            std::uint8_t attrs = 0;
            if (JSValue* slot = o->findOwn(vm, k.asCell(), &attrs); slot && !(attrs & attr::kAccessor)) {
                copyReg(vm, R[ins->a], *slot);
                return 1;
            }
        }
        bool getter = false;
        if (JSValue* slot = elemCached(c.code, index, asObject(base), k.asCell(), &getter)) {
            if (!getter) {
                copyReg(vm, R[ins->a], *slot);
                // The compiled code looks in the megamorphic table first (`getElem`): there it finds the name next time.
                megaLearnRead(vm, asObject(base), k.asCell());
                return 1;
            }
            // (As `readPoly` calls one: the getter may replace the property that holds it.)
            const JSValue fn = reinterpret_cast<const GetterSetter*>(slot->asCell())->getter;
            if (fn.isUndefined()) {
                setReg(vm, R[ins->a], JSValue::undefined());
                return 1;
            }
            retain(fn);
            const JSValue r = vm.callHook(vm, fn, base, nullptr, 0, vm.callHookData);
            release(fn);
            if (r.isException())
                return 0;
            setReg(vm, R[ins->a], r);
            return 1;
        }
    }
    JSValue prim = toPrimitive(vm, k, true);
    if (prim.isException())
        return 0;
    Key key = toPropertyKey(vm, prim);
    release(prim);
    if (!key)
        return 0;
    if (isObject(k)) [[unlikely]]
        keepKeyOnce(vm, c.fr, c.code, index, k, key);
    // (`undefined`, `null` and the booleans are names like any other: `o[undefined]` reads `o.undefined`.)
    if (isObject(base) && ((prim.isCell() && (isSymbol(prim) || isString(prim))) || prim.isNullish() || prim.isBool())) {
        // (A name made just now: the caches know its atom.)
        JSValue found;
        if (JSObject* o = asObject(base); o->cls() == ObjClass::Plain && o->isDictionary(vm)) {
            std::uint8_t attrs = 0;  // (a dictionary: the name's slot at once, as above)
            if (JSValue* slot = o->findOwn(vm, key, &attrs); slot && !(attrs & attr::kAccessor)) {
                copyReg(vm, R[ins->a], *slot);
                release(JSValue::cell(key));
                return 1;
            }
        }
        if (JSValue* slot = elemCached(c.code, index, asObject(base), key)) {
            copyReg(vm, R[ins->a], *slot);
            release(JSValue::cell(key));
            return 1;
        }
        if (megaGet(vm, asObject(base), key, &found)) {
            copyReg(vm, R[ins->a], found);
            release(JSValue::cell(key));
            return 1;
        }
        if (asObject(base)->cls() != ObjClass::Proxy)
            learnElem(vm, c.code, index, asObject(base), key);
    }
    const JSValue v = getProperty(vm, base, key);
    if (!v.isException()) {
        // (A getter may have let go of the object.)
        if (isObject(R[ins->b]) && R[ins->b] == base)
            megaLearnRead(vm, asObject(base), key);
        setReg(vm, R[ins->a], v);
    }
    release(JSValue::cell(key));
    return !v.isException();
}

int jitDelete(VM& vm, std::uint32_t index)
{
    JitCtx c = jitCtx(vm, index, false);
    const JSValue base = c.R[c.ins->b];
    bool ok;
    if (c.ins->opcode() == Op::DelProp) {
        ok = deleteProperty(vm, base, c.atoms[c.ins->c], c.code->strictAt(index));
    } else if (const JSValue k = c.R[c.ins->c]; isString(k) && asString(k)->interned) {
        ok = deleteProperty(vm, base, k.asCell(), c.code->strictAt(index));
    } else {
        const JSValue prim = toPrimitive(vm, c.R[c.ins->c], true);
        if (prim.isException())
            return 0;
        const Key key = toPropertyKey(vm, prim);
        release(prim);
        if (!key)
            return 0;
        ok = deleteProperty(vm, base, key, c.code->strictAt(index));
        release(JSValue::cell(key));
    }
    if (!vm.exception.isUndefined())
        return 0;
    setReg(vm, c.R[c.ins->a], JSValue::boolean(ok));
    return 1;
}

int jitPutElem(VM& vm, std::uint32_t index)
{
    JitCtx c = jitCtx(vm, index, false);
    if (vm.ticks <= 1 && !refillTicks(vm)) [[unlikely]]
        return 0;
    const Ins* ins = c.ins;
    JSValue* R = c.R;
    const JSValue base = R[ins->a];
    // An array of a kind known here that grows, as others did: there is nothing to learn.
    if (index < c.code->prof.size() && (c.code->prof[index] & opt::kProfAppends) && R[ins->b].isInt32() && isObject(base) && asObject(base)->cls() == ObjClass::Array &&
        index < c.code->elemProf.size() && (c.code->elemProf[index] & arrayBit(asObject(base))) &&
        R[ins->b].asInt32() >= 0 && std::uint32_t(R[ins->b].asInt32()) >= static_cast<JSArray*>(asObject(base))->length &&
        putElement(vm, static_cast<JSArray*>(asObject(base)), std::uint32_t(R[ins->b].asInt32()), R[ins->c]))
        return 1;
    JSValue k = indexOfElems(base, R[ins->b]);
    noteTrapOf(vm, c.code, index, base, TrapSet::kSet);
    if (k.isInt32() && k.asInt32() >= 0 && isObject(base) && asObject(base)->cls() == ObjClass::Plain && !asObject(base)->isProto()) {
        bool known;
        if (JSValue* const slot = asObject(base)->intSlot(std::uint32_t(k.asInt32()), &known)) {
            noteElem(c.code, index, base);
            storeSlot(asObject(base), slot, R[ins->c]);
            return 1;
        }
        if (!known)
            askInts(vm, asObject(base));
    }
    if (!k.isCell() && isObject(base))
        k = nameAtOnce(vm, asObject(base), k);
    // A symbol or a name as the key: the site's cache, as a named store's.
    const bool named = isObject(base) && k.isCell() && (isSymbol(k) || (isString(k) && asString(k)->interned));
    if (named && elemStore(vm, c.code, index, asObject(base), k.asCell(), R[ins->c]))
        return 1;
    // (Of an array too, a symbol names no element: `array[symbol] = type`, as Dart's compiler writes.)
    noteElem(c.code, index, isSymbol(k) && isObject(base) && hasElems(asObject(base)) ? JSValue::undefined() : base);
    if (k.isInt32() && isObject(base) && index < c.code->prof.size() &&
        (asObject(base)->cls() == ObjClass::Array || asObject(base)->h.cls == std::uint8_t(ObjClass::IntArray) || asObject(base)->h.cls == std::uint8_t(ObjClass::NumArray))) {
        // (Of a plain array: when it has to grow, most of the time.)
        const auto* const a = static_cast<JSArray*>(asObject(base));
        const auto at = std::uint32_t(k.asInt32());
        if (at >= a->length)
            c.code->prof[index] |= opt::kProfAppends;
        else if (a->get(at).isHole())
            c.code->prof[index] |= opt::kProfFills;
    }
    if (named && elemStoreFull(c.code, index) && scriptVmJitKeyedPut(&vm, base.bits, k.bits, R[ins->c].bits))
        return 1;
    if (k.isDouble()) {
        const double d = k.asDouble();
        if (d >= 0 && d < 2147483648.0 && double(std::int32_t(d)) == d)
            k = JSValue::int32(std::int32_t(d));
    }
    if (k.isInt32() && k.asInt32() >= 0 && R[ins->c].isNumber() && isObject(base) &&
        asObject(base)->h.cls == std::uint8_t(ObjClass::TypedArray)) {
        auto* t = static_cast<JSTypedArray*>(asObject(base));
        const std::uint32_t i = std::uint32_t(k.asInt32());
        if (!isBigKind(t->kind)) {
            if (i < t->length)
                storeNumber(t->kind, t->data + std::size_t(i) * kElemSize[std::size_t(t->kind)], R[ins->c].asNumber());
            return 1;
        }
    }
    if (k.isInt32() && k.asInt32() >= 0 && isObject(base) && asObject(base)->cls() == ObjClass::Array &&
        !(asObject(base)->h.flags & (cellflags::kFrozen | cellflags::kNotExtensible))) {
        auto* a = static_cast<JSArray*>(asObject(base));
        const std::uint32_t i = std::uint32_t(k.asInt32());
        if (i < a->length && !a->holeAt(i)) {
            retain(R[ins->c]);
            a->put(vm, i, R[ins->c]);
            return 1;
        }
        if (i == a->length && vm.plainHoles(a)) {
            vm.noteHoleShape(c.code, index, a);
            retain(R[ins->c]);
            a->append(vm, R[ins->c]);
            return 1;
        }
        if (i < a->length && vm.plainHoles(a)) {
            vm.noteHoleShape(c.code, index, a);
            retain(R[ins->c]);
            a->put(vm, i, R[ins->c]);
            return 1;
        }
    }
    if (base.isNullish()) {
        vm.throwError(ErrorCode::TypeError, "Cannot set properties of " + std::string(base.isNull() ? "null" : "undefined"));
        return 0;
    }
    if (isPrivateKey(k)) {
        PrivateCache* pc = privateCacheAt(c.code, index);
        if (JSValue* slot = privateCached(pc, base, k)) {
            storeSlot(asObject(base), slot, R[ins->c]);
            return 1;
        }
        if (!privatePut(vm, base, k, R[ins->c]))
            return 0;
        learnPrivate(vm, pc, base, k, true);
        return 1;
    }
    if (!named && !isObject(k) && scriptVmJitKeyedPut(&vm, base.bits, k.bits, R[ins->c].bits))
        return 1;
    Key key = isObject(k) ? takeKeyOnce(vm, c.code, index, k) : nullptr;
    if (!key) {
        JSValue prim = toPrimitive(vm, k, true);
        if (prim.isException())
            return 0;
        key = toPropertyKey(vm, prim);
        release(prim);
        if (!key)
            return 0;
    }
    const std::uint32_t before = named ? asObject(base)->h.shape : 0;
    const bool ok = setProperty(vm, base, key, R[ins->c], c.code->strictAt(index));
    // (A setter may have let go of the object.)
    if (ok && named && isObject(R[ins->a]) && R[ins->a] == base)
        learnElemStore(vm, c.code, index, asObject(base), before, key);
    release(JSValue::cell(key));
    if (!ok && !vm.exception.isUndefined())
        return 0;
    return 1;
}

int jitNewClass(VM& vm, std::uint32_t index)
{
    const JitCtx c = jitCtx(vm, index, false);
    return makeClass(vm, c.code, c.fr->fn, c.R, c.ins);
}

int jitDefMember(VM& vm, std::uint32_t index)
{
    const JitCtx c = jitCtx(vm, index, false);
    defineMember(vm, asObject(c.R[c.ins->a]), c.atoms[c.ins->b], c.R[c.ins->c], c.ins->opcode());
    return 1;
}

int jitClosure(VM& vm, std::uint32_t index)
{
    JitCtx c = jitCtx(vm, index, false);
    const Ins* ins = c.ins;
    JSValue* R = c.R;
    CodeBlock* child = c.code->children[ins->b];
    const std::uint32_t n = std::uint32_t(child->upvals.size());
    Box* small[16];
    Box** boxes = small;
    if (n > 16) {
        vm.boxScratch.resize(n);
        boxes = vm.boxScratch.data();
    }
    for (std::uint32_t i = 0; i < n; ++i) {
        const UpvalDesc& d = child->upvals[i];
        boxes[i] = closureBox(R, *ins, d, c.fr->fn);
    }
    JSFunction* f = vm.newFunction(vm.protos.function, child, boxes, n);
    setReg(vm, R[ins->a], toJSValue(f));
    return 1;
}

int jitNewBox(VM& vm, std::uint32_t index)
{
    JitCtx c = jitCtx(vm, index, false);
    if (vm.deferred)
        retain(c.R[c.ins->a]);  // the box's own count, where the register held none
    Box* box = vm.newBox(c.R[c.ins->a]);  // takes the register's count
    c.R[c.ins->a] = JSValue::cell(reinterpret_cast<CellPtr>(box));
    if (vm.deferred)
        release(c.R[c.ins->a]);
    return 1;
}

std::uint64_t stepThrow(VM& vm, std::uint32_t index)
{
    Frame* fr = vm.frameTop - 1;
    const Ins* at = fr->code->code.data() + index;
    fr->pc = at + ((index + 1 < fr->code->code.size() && at[1].opcode() == Op::Cache) ? 2 : 1);
    vm.resumeThrow = true;
    return runImpl<true, true>(vm, nullptr).bits;
}

// ----------------------------------------------------------------- calling ---

JSValue VM::call(JSValue callee, JSValue thisValue, const JSValue* args, std::uint32_t argc)
{
    return callInternal(callee, thisValue, args, argc, false);
}

JSValue VM::callLight(JSValue callee, JSValue thisValue, const JSValue* args, std::uint32_t argc)
{
    if (isFunction(callee) && !nativeStackLow()) [[likely]] {
        auto* f = static_cast<JSFunction*>(asObject(callee));
        CodeBlock* c = f->code;
        JSValue* R = stackTop;
        if (deferred && !(f->flags & JSFunction::kNative) && c && c->tier1 && !otherRealm(*this, f) && frameTop < frameLimit &&
            R + c->nregs + 8 <= stackEnd &&
            ((c->flags & (CodeBlock::kArrow | CodeBlock::kStrict | CodeBlock::kNoThis)) || isObject(thisValue)) &&
            !(c->flags & (CodeBlock::kClassConstructor | CodeBlock::kGenerator | CodeBlock::kAsync | CodeBlock::kAsyncGen)) &&
            !capturesArgs(c, argc)) [[likely]] {
            // A compiled ordinary function in a deferred frame, which holds no counts: `this` and the arguments go in, and
            // the parameters there is no argument for are undefined.
            if (R + c->nregs + 1 > stackInit)
                fillStack(R + c->nregs + 1);
            const std::uint32_t n = argc < c->nparams ? argc : c->nparams;
            R[0] = thisValue;
            for (std::uint32_t i = 0; i < n; ++i)
                R[1 + i] = args[i];
            for (std::uint32_t i = 1 + n; i <= c->nparams; ++i)
                R[i] = JSValue::undefined();
            *frameTop++ = Frame{c, f, nullptr, R, 0, 0, argc, false, true, 0, JSValue::undefined()};
            const JSValue result = enterTier1(*this, c->tier1, 0);
            stackTop = R;
            for (std::uint32_t i = 0; i <= n; ++i)
                R[i] = JSValue::undefined();
            if (frameTop == frameBase)
                atHost();
            return result;
        }
    }
    return callInternal(callee, thisValue, args, argc, false);
}

VM::RepeatedCall VM::prepareCall(JSValue callee, JSValue thisValue)
{
    RepeatedCall rc;
    rc.callee = callee;
    rc.self = thisValue;
    // The native stack and the frames stay where they are now for every call.
    if (!isFunction(callee) || nativeStackLow() || frameTop >= frameLimit)
        return rc;
    auto* f = static_cast<JSFunction*>(asObject(callee));
    if ((f->flags & JSFunction::kNative) || !f->code || otherRealm(*this, f))
        return rc;
    rc.fn = f;
    return rc;
}

JSValue VM::callRepeated(const RepeatedCall& rc, const JSValue* args, std::uint32_t argc)
{
    // What may change between calls: the code compiled or thrown away, and (a stub's, once compiled) its flags.
    CodeBlock* c = rc.fn ? rc.fn->code : nullptr;
    if (c && rc.fit && rc.fit == c->tier1 && stackTop + c->nregs + 8 <= stackEnd && stackTop + c->nregs + 1 <= stackInit) [[likely]] {
        // As below, by what the call before found.
        JSValue* const R = stackTop;
        const std::uint32_t np = c->nparams, n = argc < np ? argc : np;
        R[0] = rc.bound;
        for (std::uint32_t i = 0; i < n; ++i)
            R[1 + i] = args[i];
        for (std::uint32_t i = n; i < np; ++i)
            R[1 + i] = JSValue::undefined();
        Frame* const fr = frameTop++;
        *fr = Frame{c, rc.fn, nullptr, R, 0, 0, argc, false, true, 0, JSValue::undefined()};
        const JSValue result = JSValue::raw(enterTier1Again(*this, fr, rc.fit));
        if (result.bits)
            retain(result);
        stackTop = R;
        for (std::uint32_t i = 0; i <= n; ++i)
            R[i] = JSValue::undefined();
        if (frameTop == frameBase)
            atHost();
        return result;
    }
    if (!c || !c->tier1 || stackTop + c->nregs + 8 > stackEnd ||
        (c->flags & (CodeBlock::kClassConstructor | CodeBlock::kGenerator | CodeBlock::kAsync | CodeBlock::kAsyncGen)) ||
        capturesArgs(c, argc)) [[unlikely]]
        return callInternal(rc.callee, rc.self, args, argc, false);
    JSValue* R = stackTop;
    if (R + c->nregs + 1 > stackInit) [[unlikely]]
        fillStack(R + c->nregs + 1);
    const std::uint32_t n = argc < c->nparams ? argc : c->nparams;
    JSValue self = rc.self;
    Handle boxed;
    if (!(c->flags & (CodeBlock::kStrict | CodeBlock::kArrow | CodeBlock::kNoThis)) && !isObject(self))
        self = sloppyThis(*this, self, boxed);
    R[0] = self;
    for (std::uint32_t i = 0; i < n; ++i)
        R[1 + i] = args[i];
    for (std::uint32_t i = 0; i <= n; ++i)
        retainReg(*this, R[i]);
    const std::uint32_t end = deferred ? 1u + c->nparams : c->nregs;
    for (std::uint32_t i = 1 + n; i < end; ++i)
        if (!R[i].isUndefined()) [[unlikely]]
            clearReg(*this, R[i]);
    *frameTop++ = Frame{c, rc.fn, nullptr, R, 0, 0, argc, false, true, 0, JSValue::undefined()};
    const JSValue result = enterTier1(*this, c->tier1, 0);
    stackTop = R;
    clearRegs(*this, R, 0, 1 + n);
    if (deferred && !isObject(boxed.get())) {
        rc.bound = self;
        rc.fit = c->tier1;
    }
    if (frameTop == frameBase)
        atHost();
    return result;
}

JSValue VM::callInternal(JSValue callee, JSValue thisValue, const JSValue* args, std::uint32_t argc, bool construct, JSValue target)
{
    if (!isFunction(callee))
        return notCallable(*this, callee);
    if (nativeStackLow() && !overflowing) {
        // Making the error calls code of its own, which must be let through on what stack is left.
        overflowing = true;
        JSValue e = throwError(ErrorCode::StackOverflow, "Maximum call stack size exceeded");
        overflowing = false;
        return e;
    }
    auto* f = static_cast<JSFunction*>(asObject(callee));
    if (otherRealm(*this, f) && !proxyOf(f)) [[unlikely]]  // (a proxy has no realm: its traps run where it is called)
        return callAcross(f, thisValue, args, argc, construct ? 1 : 0, target);
    if (f->flags & JSFunction::kNative) {
        Rare* r = f->rare();
        const JSValue saved = newTarget;
        newTarget = JSValue::undefined();
        nativeCallee = f;
        const JSValue result = r->native(*this, thisValue, args, argc, r->nativeData);
        newTarget = saved;
        return result;
    }
    if (!ensureCompiled(f)) [[unlikely]]
        return JSValue::exception();
    CodeBlock* c = f->code;
    if (!construct && c->tier1 &&
        !(c->flags & (CodeBlock::kClassConstructor | CodeBlock::kGenerator | CodeBlock::kAsync | CodeBlock::kAsyncGen)) &&
        !capturesArgs(c, argc)) {
        // A compiled ordinary function, the usual callback: `this` and the arguments it has parameters for go in. The rest
        // of its registers are undefined unless the frame sits on dead temporaries of a frame below (a native called
        // from a function whose own frame began inside its caller's): those are let go of, as a call between two
        // script functions does.
        JSValue* R = stackTop;
        if (frameTop < frameLimit && R + c->nregs + 8 <= stackEnd) {
            if (R + c->nregs + 1 > stackInit) [[unlikely]]
                fillStack(R + c->nregs + 1);
            JSValue self = thisValue;
            Handle boxed;
            if (!(c->flags & (CodeBlock::kStrict | CodeBlock::kArrow | CodeBlock::kNoThis)) && !isObject(self))
                self = sloppyThis(*this, self, boxed);
            const std::uint32_t n = argc < c->nparams ? argc : c->nparams;
            R[0] = self;
            for (std::uint32_t i = 0; i < n; ++i)
                R[1 + i] = args[i];
            for (std::uint32_t i = 0; i <= n; ++i)
                retainReg(*this, R[i]);
            // (A deferred frame: the parameters there is no argument for. The callee's code sees to its other registers.)
            const std::uint32_t end = deferred ? 1u + c->nparams : c->nregs;
            for (std::uint32_t i = 1 + n; i < end; ++i)
                if (!R[i].isUndefined()) [[unlikely]]
                    clearReg(*this, R[i]);
            *frameTop++ = Frame{c, f, nullptr, R, 0, 0, argc, false, true, 0, JSValue::undefined()};
            const JSValue result = enterTier1(*this, c->tier1, 0);
            stackTop = R;
            clearRegs(*this, R, 0, 1 + n);
            if (frameTop == frameBase)
                atHost();
            return result;
        }
    }
    if ((c->flags & CodeBlock::kClassConstructor) && !construct)
        return callClass(callee, thisValue, args, argc);
    if (c->flags & CodeBlock::kGenerator)
        return makeGenerator(f, thisValue, args, argc);
    JSValue* R = stackTop;
    if (frameTop >= frameLimit || R + std::max<std::size_t>(c->nregs, argc + 1) + 8 > stackEnd)
        return throwError(ErrorCode::StackOverflow, "Maximum call stack size exceeded");
    // `this` and the arguments become the first registers of the new frame, each with a count of its own.
    fillStack(R + std::max<std::size_t>(c->nregs, argc + 1) + 1);
    JSValue self = thisValue;
    Handle boxed;
    if (!(c->flags & (CodeBlock::kStrict | CodeBlock::kArrow)) && !isObject(self))
        self = sloppyThis(*this, self, boxed);
    R[0] = self;
    for (std::uint32_t i = 0; i < argc; ++i)
        R[1 + i] = args[i];
    for (std::uint32_t i = 0; i <= argc; ++i)
        retainReg(*this, R[i]);
    const std::uint32_t keep = 1 + (argc < c->nparams ? argc : c->nparams);
    JSArray* argsArray = nullptr;
    if (capturesArgs(c, argc)) {
        stackTop = R + 1 + argc;  // what is above the top is nobody's
        argsArray = captureArgumentsFor(*this, c, R + 1, argc, toJSValue(f));
        stackTop = R;
    }
    // The callee's registers above its parameters start undefined. What can be there instead: an argument past the
    // parameters, and dead temporaries of a frame below when this one sits on them (a native called from a function
    // whose own frame began inside its caller's).
    for (std::uint32_t i = keep; i < c->nregs; ++i)
        if (!R[i].isUndefined())
            clearReg(*this, R[i]);
    if (argsArray)
        setReg(*this, R[capturedAt(c)], toJSValue(argsArray));
    if ((c->flags & CodeBlock::kRestRegs) && !c->tier1)
        learnRest(*this, c, argc);
    JSValue* savedTop = stackTop;
    *frameTop++ = Frame{c, f, nullptr, R, 0, 0, argc, construct, true, 0,
                                          construct ? (target.isUndefined() ? callee : target) : JSValue::undefined()};
    if (!c->tier1 && !c->tier1Failed && c->callsNear(tier1Threshold))
        compileTier1(*this, c, When::Calls);
    const JSValue result = c->tier1 ? enterTier1(*this, c->tier1, 0) : run(*this);
    stackTop = savedTop;
    // The frame let go of its own registers; `this` and the arguments are ours.
    clearRegs(*this, R, 0, 1 + argc);
    // Back to the host: what the program left behind goes now, while no frame is there to scan.
    if (frameTop == frameBase)
        atHost();
    return result;
}

bool VM::ensureCompiled(JSFunction* f)
{
    CodeBlock* c = f->code;
    if (!(c->flags & CodeBlock::kLazy)) [[likely]]
        return true;
    if (c->flags & CodeBlock::kSmall) {
        c = fullCode(c);
        f->setCode(c);
    }
    if (c->imageBody) {
        if (readImageBody(*this, c))
            return true;
        throwError(ErrorCode::InvalidOperation, "the image of this function is damaged");
        return false;
    }
    try {
        compileLazy(*this, c);
    } catch (const Error& e) {
        throwError(e.code() == ErrorCode::CompileError ? ErrorCode::SyntaxError : e.code(), e.what());
        return false;
    }
    return true;
}

namespace {

/// The new state `g` of a call of `f`: what is live of its first registers where it goes on, before instruction `pc`.
void keepArguments(VM& vm, JSFunction* f, GenState* g, JSValue self, const JSValue* args, std::uint32_t argc, std::uint32_t pc)
{
    CodeBlock* c = f->code;
    const std::uint16_t* live = c->gen->liveAt(pc);
    for (std::uint32_t k = 0; k < c->suspendMax; ++k) {
        const std::uint32_t r = live[k];
        JSValue v = JSValue::undefined();
        if (r == 0)
            v = self;
        else if (r <= c->nparams)
            v = r <= argc ? args[r - 1] : v;
        else if (r == 1u + c->nparams && (c->flags & CodeBlock::kNeedsArgs))
            v = toJSValue(captureArgumentsFor(vm, c, args, argc, toJSValue(f)));
        if (r <= c->nparams)
            retain(v);
        g->regs()[k] = v;
        g->count = k + 1;
    }
    g->pcIndex = pc;
}

/// The step `step` of the generator `g`, which is suspended: what it yields, awaits or returns (owned), or the exception
/// sentinel. `g` is held by the caller.
JSValue runStep(VM& vm, JSValue generator, GenState* g, CodeBlock* step, JSValue sent)
{
    JSValue* R = vm.stackTop;
    if (vm.frameTop >= vm.frameLimit || R + step->nregs + 8 > vm.stackEnd)
        return vm.throwError(ErrorCode::StackOverflow, "Maximum call stack size exceeded");
    vm.fillStack(R + step->nregs + 1);
    // (Optimized loops count nothing down while the host has no interrupt handler: the steps they make count again here.)
    if (vm.ticks <= 1 && !*vm.interruptSet)
        vm.ticks = 4096;
    R[0] = generator;
    R[1] = sent;
    if (!step->tier1)
        for (std::uint32_t i = 2; i < step->nregs; ++i)
            R[i] = JSValue::undefined();
    *vm.frameTop++ = Frame{step, static_cast<JSFunction*>(asObject(g->callee)), nullptr, R, 0, 0, 1, false, true, 0, JSValue::undefined()};
    const JSValue result = step->tier1 ? enterTier1(vm, step->tier1, 0) : run(vm);
    vm.stackTop = R;
    if (vm.frameTop == vm.frameBase)
        vm.atHost();
    if (g->state == GenState::Running) {  // it threw
        g->state = GenState::Done;
        g->clear_();
    }
    return result;
}

}  // namespace

JSValue generatorStarted(VM& vm, const JSValue* window, std::uint32_t n, CodeBlock* code, std::uint32_t pc)
{
    auto* f = static_cast<JSFunction*>(asObject(window[0]));
    JSObject* proto = (code->flags & CodeBlock::kAsyncGen) ? vm.protos.asyncGenerator : vm.protos.generator;
    Handle read;
    if (vm.prototypeAt2(f)) {
        if (isObject(*f->slotAt(2)))
            proto = asObject(*f->slotAt(2));
    } else {
        read = Handle::adopt(getProperty(vm, toJSValue(f), vm.atoms.prototype));
        if (isObject(read.get()))
            proto = asObject(read.get());
    }
    const JSValue made = newGenerator(vm, f, code, proto);
    genStateOf(asObject(made))->keep(window + 2, n - 2, pc);
    return made;
}

JSValue asyncStopped(VM& vm, const JSValue* window, std::uint32_t n, CodeBlock* code, std::uint32_t pc)
{
    const JSValue made = newGenerator(vm, static_cast<JSFunction*>(asObject(window[0])), code, vm.protos.generator);
    GenState* g = genStateOf(asObject(made));
    g->keep(window + 2, n - 2, pc);
    g->resumeDst = code->code[pc - 1].a;
    g->state = GenState::Suspended;
    retain(window[1]);
    return bi::asyncStarted(vm, made, window[1]);
}

JSValue VM::makeGenerator(JSFunction* f, JSValue thisValue, const JSValue* args, std::uint32_t argc, bool awaited)
{
    CodeBlock* c = f->code;
#if SCRIPT_VM_TIERS
    if (c->gen && c->gen->start ? true : deferred && !(c->gen && c->gen->startTried) && c->callsMature(tier1Threshold))
        if (CodeBlock* d = startBlock(*this, c)) {
            // Its functions run the block that starts it from now on, as an ordinary function.
            if (c->only == f)
                c->only = nullptr;
            f->setCode(d);
            functionMade(d, f);
            return call(toJSValue(f), thisValue, args, argc);
        }
#endif
    if ((c->flags & CodeBlock::kAsync) && !(c->flags & CodeBlock::kAsyncGen))
        return startAsync(f, thisValue, args, argc, awaited);
    // The generator's prototype is read once the parameters have been worked out, and falls back to its realm's.
    JSObject* fallback = (c->flags & CodeBlock::kAsyncGen) ? protos.asyncGenerator : protos.generator;
    JSValue self0 = thisValue;
    Handle boxed;
    if (!(c->flags & (CodeBlock::kStrict | CodeBlock::kArrow)) && !isObject(self0))
        self0 = sloppyThis(*this, self0, boxed);
    if (c->code[0].opcode() == Op::GenStart) {
        // Nothing runs before the body: the state it would stop in is made without a frame.
        JSObject* proto = fallback;
        Handle read;
        if (prototypeAt2(f) && isObject(*f->slotAt(2))) {
            proto = asObject(*f->slotAt(2));
        } else {
            read = Handle::adopt(getProperty(*this, toJSValue(f), atoms.prototype));
            if (read.get().isException())
                return read.get();
            if (isObject(read.get()))
                proto = asObject(read.get());
        }
        Handle keep = Handle::adopt(newGenerator(*this, f, c, proto));
        GenState* g = genStateOf(asObject(keep.get()));
        keepArguments(*this, f, g, self0, args, argc, 1);
        return keep.take();
    }
    Handle keep = Handle::adopt(newGenerator(*this, f, c, fallback));
    JSObject* o = asObject(keep.get());
    GenState* g = genStateOf(o);
    g->count = 1u + c->nparams + (c->flags & CodeBlock::kNeedsArgs ? 1 : 0);
    for (std::uint32_t i = 0; i < g->count; ++i)
        g->regs()[i] = JSValue::undefined();
    retain(self0);
    g->regs()[0] = self0;
    const std::uint32_t keep_ = argc < c->nparams ? argc : c->nparams;
    for (std::uint32_t i = 0; i < keep_; ++i) {
        retain(args[i]);
        g->regs()[1 + i] = args[i];
    }
    if (c->flags & CodeBlock::kNeedsArgs)
        g->regs()[1 + c->nparams] = toJSValue(captureArgumentsFor(*this, c, args, argc, toJSValue(f)));
    // The parameters (their defaults may throw) and the declarations run now.
    g->prologue = true;
    JSValue ignored;
    bool finished;
    if (!resumeRaw(keep.get(), 0, JSValue::undefined(), &ignored, &finished))
        return JSValue::exception();
    release(ignored);
    JSValue protoValue = getProperty(*this, toJSValue(f), atoms.prototype);
    if (protoValue.isException())
        return protoValue;
    JSObject* proto = isObject(protoValue) ? asObject(protoValue) : fallback;
    if (proto != fallback)
        o->setProto(*this, proto);
    release(protoValue);
    return keep.take();
}

/// A call of an async function. Its body runs in an ordinary frame, which becomes a generator if it comes to an `await`.
JSValue VM::startAsync(JSFunction* f, JSValue thisValue, const JSValue* args, std::uint32_t argc, bool awaited)
{
    CodeBlock* c = f->code;
    JSValue* R = stackTop;
    // Called from the job's frame, which awaits the result next and does nothing else before: an `await` of this frame
    // that goes on in place (`awaitInPlace`) is the job that frame would wait for, run at once.
    struct JobFrame
    {
        VM& vm;
        Frame* const outer;
        ~JobFrame() { vm.jobFrame = outer; }
    } keepJobFrame{*this, jobFrame};
    if (awaited && jobFrame && jobFrame == frameTop - 1)
        jobFrame = frameTop;
    if (frameTop >= frameLimit || R + c->nregs + 8 > stackEnd || nativeStackLow()) {
        throwError(ErrorCode::StackOverflow, "Maximum call stack size exceeded");
        return bi::asyncStarted(*this, JSValue::undefined(), JSValue::exception());
    }
    fillStack(R + c->nregs + 1);
    JSValue self = thisValue;
    Handle boxed;
    if (!(c->flags & (CodeBlock::kStrict | CodeBlock::kArrow)) && !isObject(self))
        self = sloppyThis(*this, self, boxed);
    JSArray* argsArray = (c->flags & CodeBlock::kNeedsArgs) ? captureArgumentsFor(*this, c, args, argc, toJSValue(f)) : nullptr;
    const std::uint32_t n = argc < c->nparams ? argc : c->nparams;
    for (std::uint32_t i = 0; i < c->nregs; ++i)
        copyReg(*this, R[i], i == 0 ? self : i <= n ? args[i - 1] : JSValue::undefined());
    if (argsArray)
        setReg(*this, R[1 + c->nparams], toJSValue(argsArray));
    *frameTop++ = Frame{c, f, nullptr, R, 0, 0, argc, false, true, 0, JSValue::undefined()};
    if (!c->tier1 && !c->tier1Failed && c->callsNear(tier1Threshold))
        compileTier1(*this, c, When::Calls);
    const JSValue result = c->tier1 ? enterTier1(*this, c->tier1, 0) : run(*this);
    stackTop = R;
    clearRegs(*this, R, 0, 1 + n);
    if (frameTop == frameBase)
        atHost();
    const JSValue generator = becameGenerator;
    becameGenerator = JSValue::undefined();
    // Only the `await` sees the promise of a call it follows. A value that would fulfill that promise as it is goes to
    // the `await` in its place, and no promise is made: the `await` of either takes one job.
    if (awaited && generator.isUndefined() && !result.isException() && bi::fulfillsAsItIs(*this, result))
        return result;
    return bi::asyncStarted(*this, generator, result);
}

JSValue VM::resumeGenerator(JSValue generator, int mode, JSValue sent)
{
    JSValue value, raw = JSValue::undefined();
    bool done;
    if (!resumeRaw(generator, mode, sent, &value, &done, &raw))
        return JSValue::exception();
    if (isObject(raw))
        return raw;
    return bi::iterResult(*this, value, done);
}

namespace {

/// `c`'s step (`stepBlock`), compiled, once the generator has gone on as often as another function is called before it is
/// compiled; null before.
CodeBlock* stepOf([[maybe_unused]] VM& vm, [[maybe_unused]] CodeBlock* c)
{
#if SCRIPT_VM_TIERS
    if (c->gen->stepTried) {
        CodeBlock* step = c->gen->step;
        if (step && !step->tier1 && !step->tier1Failed && step->callsNear(vm.tier1Threshold))
            compileTier1(vm, step, When::Calls);  // (a helper writes it, or it went cold and was let go of)
        return step;
    }
    if (!c->callsMature(vm.tier1Threshold))
        return nullptr;
    CodeBlock* step = stepBlock(vm, c);
    if (step && !writeCopy(vm, step))
        compileTier1(vm, step);
    else if (step)
        step->hotness = vm.tier1Threshold - vm.tier1Threshold / 8;  // (runs without its code until a helper has written it)
    return step;
#else
    return nullptr;
#endif
}

/// What `resumeRaw` returns when the generator stopped, or ended, with `result` (owned).
bool yielded(VM& vm, GenState* g, JSValue result, bool finished, JSValue* out, bool* done, JSValue* rawResult)
{
    if (g->raw && !finished) {
        // What a `yield*` passes on is the inner iterator's own result object.
        g->raw = false;
        *done = false;
        if (rawResult) {
            *rawResult = result;
            *out = JSValue::undefined();
            return true;
        }
        JSValue v = getProperty(vm, result, vm.atoms.value);
        release(result);
        if (v.isException())
            return false;
        *out = v;
        return true;
    }
    g->raw = false;
    *out = result;
    *done = finished;
    return true;
}

/// `resumeRaw` for a `next`, or for what an `await` gave: by the generator's step.
bool stepGenerator(VM& vm, JSValue generator, GenState* g, CodeBlock* step, JSValue sent, JSValue* out, bool* done, JSValue* rawResult)
{
    const JSValue result = runStep(vm, generator, g, step, sent);
    if (result.isException())
        return false;
    const bool finished = g->state != GenState::Suspended;
    if (!finished)
        vm.suspendedOnAwait = g->resumeCode->code[g->pcIndex - 1].opcode() == Op::Await;
    return yielded(vm, g, result, finished, out, done, rawResult);
}

}  // namespace

std::size_t VM::runAwaits()
{
    std::size_t ran = 0;
    if (frameTop != frameBase || !deferred)
        return 0;
    struct JobFrame
    {
        VM& vm;
        Frame* const outer;
        ~JobFrame() { vm.jobFrame = outer; }
    } keep{*this, jobFrame};
    JSValue* const R = stackTop;
    while (!jobs.empty() && jobs.front().kind == 4 && !asyncContextUsed && realms_.empty()) {
        const MicroJob job = jobs.front();
        GenState* g = genStateOf(asObject(job.a));
        CodeBlock* step = g->resumeCode->gen->step;
        if (!step || !step->tier1 || g->state != GenState::Suspended || R + step->nregs + 8 > stackEnd)
            break;
        jobs.pop_front();
        // (Of many functions that wait at once, the generator of a job a few turns away has left the caches.)
        if (jobs.size() > 6)
            if (const MicroJob& soon = jobs.begin()[5]; soon.kind == 4) {
                const char* const at = reinterpret_cast<const char*>(asObject(soon.a));
                __builtin_prefetch(at);
                __builtin_prefetch(at + 64);
                __builtin_prefetch(at + 128);
            }
        fillStack(R + step->nregs + 1);
        if (ticks <= 1 && !*interruptSet)  // (as `runStep`)
            ticks = 4096;
        R[0] = job.a;
        R[1] = job.c;
        jobFrame = frameTop;
        *frameTop++ = Frame{step, static_cast<JSFunction*>(asObject(g->callee)), nullptr, R, 0, 0, 1, false, true, 0, JSValue::undefined()};
        const JSValue out = ran++ ? JSValue::raw(enterTier1Again(*this, frameTop - 1, step->tier1)) : enterTier1(*this, step->tier1, 0);
        jobFrame = keep.outer;
        stackTop = R;
        afterJob();
        if (g->state == GenState::Suspended && !isObject(out) && !out.isException()) {
            // It awaits a value that is fulfilled as it is: the counts of its generator and its promise go on into that job.
            jobs.push_back(MicroJob{4, 0, job.a, job.b, out});
        } else {
            if (g->state == GenState::Running) {  // it threw
                g->state = GenState::Done;
                g->clear_();
            }
            bi::asyncStopped(*this, job.a, job.b, out, g->state != GenState::Suspended);
            release(job.a);
            release(job.b);
        }
        release(job.c);
        ++keptEpoch;
    }
    return ran;
}

bool VM::resumeRaw(JSValue generator, int mode, JSValue sent, JSValue* out, bool* done, JSValue* rawResult)
{
    GenState* g = nullptr;
    if (isObject(generator) && (asObject(generator)->cls() == ObjClass::Generator || asObject(generator)->cls() == ObjClass::AsyncGenerator))
        g = genStateOf(asObject(generator));
    if (!g) {
        throwError(ErrorCode::TypeError, "next method called on an incompatible receiver");
        return false;
    }
    if (g->state == GenState::Running) {
        throwError(ErrorCode::TypeError, "Generator is already running");
        return false;
    }
    Handle keepSent = Handle::retained(sent);
    if (g->state == GenState::Start && mode != 0) {
        g->state = GenState::Done;
        g->clear_();
    }
    if (g->state == GenState::Done) {
        if (mode == 1) {
            release(exception);
            exception = sent;
            retain(exception);
            exceptionCode = ErrorCode::Exception;
            return false;
        }
        const JSValue v = mode == 2 ? sent : JSValue::undefined();
        retain(v);
        *out = v;
        *done = true;
        return true;
    }
    auto* f = static_cast<JSFunction*>(asObject(g->callee));
    if (otherRealm(*this, f)) [[unlikely]] {
        // A generator of another realm goes on in that realm.
        const std::uint32_t from = realmBits >> JSFunction::kRealmShift;
        if (!enterRealm(f->flags >> JSFunction::kRealmShift))
            return false;
        RealmBack back{*this, from};
        return resumeRaw(generator, mode, sent, out, done, rawResult);
    }
    CodeBlock* c = g->resumeCode;
    if (mode == 0 && g->pcIndex && g->state <= GenState::Suspended)
        if (CodeBlock* step = stepOf(*this, c))
            return stepGenerator(*this, generator, g, step, sent, out, done, rawResult);
    JSValue* R = stackTop;
    if (frameTop >= frameLimit || R + c->nregs + 8 > stackEnd) {
        throwError(ErrorCode::StackOverflow, "Maximum call stack size exceeded");
        return false;
    }
    fillStack(R + c->nregs + 1);
    // (Made before the registers are filled: a collection clears what lies above the frames, and this one has no frame yet.)
    Box* marker = nullptr;
    if (mode == 2 && g->state != GenState::Start && !g->delegating) {
        retain(sent);
        marker = newBox(sent);
    }
    // (A deferred frame that goes on: only what is live there is read.)
    if (!deferred || !g->pcIndex)
        for (std::uint32_t i = 0; i < c->nregs; ++i) {
            const JSValue old = R[i];
            R[i] = JSValue::undefined();
            if (!deferred)
                release(old);
        }
    {
        // A deferred register has no count: the generator keeps the value with its own (`GenState::suspend`).
        const std::uint16_t* live = g->pcIndex ? c->gen->liveAt(g->pcIndex) : nullptr;
        for (std::uint32_t k = 0; k < g->count; ++k) {
            if (const std::uint32_t r = live ? live[k] : k; r != GenPlan::kDead)
                R[r] = g->regs()[k];
            if (!deferred)
                g->regs()[k] = JSValue::undefined();
        }
        if (!deferred)
            g->count = 0;
    }
    const bool returning = g->state == GenState::Returning || (mode == 2 && g->state == GenState::Suspended);
    if (g->state != GenState::Start && g->delegating) {
        // At a `yield*`: what came in goes to the inner iterator, with what kind of resumption it was.
        setReg(*this, R[g->resumeDst], sent);
        retain(sent);
        setReg(*this, R[g->resumeDst + 1], JSValue::int32(mode));
    } else if (g->state != GenState::Start) {
        if (mode == 0) {
            setReg(*this, R[g->resumeDst], sent);
            retain(sent);
        } else if (mode == 1) {
            release(exception);
            exception = sent;
            retain(exception);
            exceptionCode = ErrorCode::Exception;
            resumeThrow = true;
        } else {
            // `return(v)`: a throw only `finally` blocks see; what it ends in is `v`.
            release(exception);
            exception = JSValue::cell(reinterpret_cast<CellPtr>(marker));
            exceptionCode = ErrorCode::Exception;
            resumeThrow = true;
        }
    }
    g->state = GenState::Running;
    JSValue* savedTop = stackTop;
    *frameTop++ = Frame{c, f, c->code.data() + g->pcIndex, R, 0, 0, 0, false, true, 0, JSValue::undefined(), generator};
    // A body resumed often runs in compiled code from where it stopped (a `yield` or `await` there is one instruction of
    // the interpreter's, which leaves the frame as it does). A resumption that throws starts in the interpreter.
    if (!c->tier1 && !c->tier1Failed && c->callsNear(tier1Threshold))
        compileTier1(*this, c, When::Calls);
    const JSValue result = c->tier1 && !resumeThrow ? enterTier1(*this, c->tier1, g->pcIndex) : run(*this);
    stackTop = savedTop;
    if (frameTop == frameBase)
        atHost();
    const bool finished = g->state == GenState::Running;
    g->prologue = false;
    if (finished) {
        g->state = GenState::Done;
        g->clear_();
        clearRegs(*this, R, 0, 1);
    } else if (returning) {
        g->state = GenState::Returning;
    }
    if (result.isException()) {
        if (finished && isReturnMarker(exception)) {
            const JSValue v = reinterpret_cast<Box*>(exception.asCell())->value;
            retain(v);
            clearException();
            *out = v;
            *done = true;
            return true;
        }
        return false;
    }
    return yielded(*this, g, result, finished, out, done, rawResult);
}

JSValue VM::callClass(JSValue callee, JSValue thisValue, const JSValue* args, std::uint32_t argc)
{
    auto* f = static_cast<JSFunction*>(asObject(callee));
    if (!(f->flags & JSFunction::kCallable))
        return throwError(ErrorCode::TypeError, classCallMessage(f->code));
    const JSValue proto = getProperty(*this, callee, atoms.prototype);
    if (proto.isException())
        return proto;
    release(proto);  // (the class holds it: the property cannot be written)
    for (JSObject* o = isObject(thisValue) ? asObject(thisValue)->proto(*this) : nullptr; o; o = o->proto(*this))
        if (toJSValue(o).bits == proto.bits) {
            const JSValue result = callInternal(callee, thisValue, args, argc, true, callee);
            if (result.isException())
                return result;
            release(result);
            return JSValue::undefined();
        }
    return construct(callee, args, argc);
}

JSValue VM::construct(JSValue callee, const JSValue* args, std::uint32_t argc, JSValue target)
{
    if (!isFunction(callee))
        return throwError(ErrorCode::TypeError, describe(*this, callee) + " is not a constructor");
    auto* f = static_cast<JSFunction*>(asObject(callee));
    const bool canConstruct = (f->flags & JSFunction::kNative) ? (f->flags & JSFunction::kConstructor) != 0 : f->code->constructor;
    if (!canConstruct)
        return throwError(ErrorCode::TypeError, describe(*this, callee) + " is not a constructor");
    if (otherRealm(*this, f) && !proxyOf(f)) [[unlikely]]
        return callAcross(f, JSValue::undefined(), args, argc, 2, target);
    // (A proxy makes no object: its trap or its target does, and that reads the `prototype`.)
    if (((f->flags & JSFunction::kLateThis) && !target.isUndefined() && target.bits != callee.bits) || proxyOf(f)) {
        Rare* r = f->rare();
        const JSValue saved = newTarget;
        newTarget = target.isUndefined() ? callee : target;
        nativeCallee = f;
        const JSValue result = r->native(*this, JSValue::undefined(), args, argc, r->nativeData);
        newTarget = saved;
        return result;
    }
    JSValue protoValue = getProperty(*this, target.isUndefined() ? callee : target, atoms.prototype);
    if (protoValue.isException())
        return protoValue;
    JSObject* proto = isObject(protoValue) ? asObject(protoValue) : protos.object;
    if (!isObject(protoValue) && !target.isUndefined() && !functionRealm(*this, target)) {
        release(protoValue);
        return JSValue::exception();
    }
    if (!isObject(protoValue) && (f->flags & JSFunction::kNative)) {
        // GetPrototypeFromConstructor: without a usable `prototype` on new.target the constructor's own is what the object gets.
        JSValue own = getProperty(*this, callee, atoms.prototype);
        if (own.isException())
            return own;
        if (isObject(own))
            proto = asObject(own);
        release(own);
    }
    if (!isObject(protoValue) && !target.isUndefined())
        proto = protoInRealmOf(target, proto);
    Handle made = Handle::adopt(toJSValue(newObject(proto)));
    release(protoValue);
    JSValue result;
    if (f->flags & JSFunction::kNative) {
        Rare* r = f->rare();
        const JSValue saved = newTarget;
        newTarget = target.isUndefined() ? callee : target;
        nativeCallee = f;
        result = r->native(*this, made.get(), args, argc, r->nativeData);
        newTarget = saved;
    } else {
        result = callInternal(callee, made.get(), args, argc, true, target);
    }
    if (result.isException() || isObject(result))
        return result;
    release(result);
    return made.take();
}

void VM::unmapArgument(JSArray* a, std::uint32_t index) noexcept
{
    if (index > 30 || !(a->site >> index & 1u))
        return;
    a->site &= ~(1u << index);
    JSValue v = a->at(index);
    if (v.isHole()) {
        const JSValue* slot = mappedNamedSlot(*this, a, index);
        if (!slot)
            return;
        v = *slot;
    }
    forgetSavedArgument(a, index);
    try {
        savedArgs_.push_back(SavedArg{a, index, v});
    } catch (...) {
        return;  // (no memory: the parameter keeps its own value)
    }
    retain(v);
    a->site |= 0x80000000u;
    a->packed = 0;  // (the young collection then looks at the elements, and lets go of what is kept: `collectYoung`)
}

void VM::unmapArguments(JSArray* a, std::uint32_t from) noexcept
{
    for (std::uint32_t i = from; i < 31 && (a->site & 0x7FFFFFFFu) >> i; ++i)
        unmapArgument(a, i);
}

bool VM::savedArgument(const JSArray* a, std::uint32_t index, JSValue* out) const noexcept
{
    for (const SavedArg& s : savedArgs_)
        if (s.args == a && s.index == index) {
            *out = s.value;
            return true;
        }
    return false;
}

void VM::forgetSavedArgument(JSArray* a, std::uint32_t index) noexcept
{
    bool more = false;
    for (std::size_t k = 0; k < savedArgs_.size();) {
        if (savedArgs_[k].args == a && savedArgs_[k].index == index) {
            const JSValue v = savedArgs_[k].value;
            savedArgs_[k] = savedArgs_.back();
            savedArgs_.pop_back();
            release(v);
            continue;
        }
        more = more || savedArgs_[k].args == a;
        ++k;
    }
    if (!more)
        a->site &= 0x7FFFFFFFu;
}

}  // namespace vm
}  // namespace internal
}  // namespace script
