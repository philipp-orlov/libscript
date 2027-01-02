// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The graph tier's nodes, made from the bytecode (graph.hpp says what the steps are). What the
// caches and the profile say of a site becomes checks and the plain operation behind them. What has no node of its own runs
// through its baseline template (`Generic`), with the registers it reads in the frame.
//
// First each value gets a guess of what it can be (`guess_`): the most hopeful one that all its sources allow. A phi is held
// as its guess says. The guess is no fact: whoever needs an int32 checks for one, and a check that fails notes what it saw.

#include "baseline_internal.hpp"

#if SCRIPT_VM_GRAPH_TIER

namespace script {
namespace internal {
namespace vm {

SCRIPT_JIT_ABI double graphRemainder(double x, double y) noexcept { return remainderOf(x, y); }
SCRIPT_JIT_ABI double graphPower(double x, double y) noexcept { return power(x, y); }
/// What `key` reads on `cell`, by the megamorphic table, which learns it: borrowed; 0 when that is not a plain read.
SCRIPT_JIT_ABI std::uint64_t graphReadAny(VM* vm, std::uint64_t cell, Key key) noexcept
{
    if (!isObject(JSValue::raw(cell)))
        return 0;
    JSObject* const o = asObject(JSValue::raw(cell));
    JSValue found;
    return megaReadPlain(*vm, o, key, &found) ? found.bits : 0;
}
/// What `key` reads on `value`, a number, a string or a truth value too: 0 when that is not a plain read.
SCRIPT_JIT_ABI std::uint64_t graphReadValue(VM* vm, std::uint64_t value, Key key) noexcept
{
    const JSValue v = JSValue::raw(value);
    JSObject* const proto = v.isNumber() ? vm->protos.number : isString(v) ? vm->protos.string : v.isBool() ? vm->protos.boolean : nullptr;
    return proto ? graphReadAny(vm, toJSValue(proto).bits, key) : graphReadAny(vm, value, key);
}
/// `Object.create(proto)`; 0 where `proto` is no object.
static SCRIPT_JIT_ABI std::uint64_t graphCreate(VM* vm, std::uint64_t proto) noexcept
{
    if (!isObject(JSValue::raw(proto)))
        return 0;
    try {
        return toJSValue(vm->createObject(asObject(JSValue::raw(proto)))).bits;
    } catch (...) {
        return 0;
    }
}
/// The symbols that name properties of `value`, where there are none: a new array; else 0.
static SCRIPT_JIT_ABI std::uint64_t graphNoSymbols(VM* vm, std::uint64_t value) noexcept
{
    if (!isObject(JSValue::raw(value)))
        return 0;
    JSObject* const o = asObject(JSValue::raw(value));
    const Shape* const s = o->shapeOf(*vm);
    if ((o->cls() != ObjClass::Plain && o->cls() != ObjClass::Array) || s->isDictionary() || (s->marks & Shape::kSymbolNames))
        return 0;
    try {
        return toJSValue(vm->newArray(vm->protos.array, 0)).bits;
    } catch (...) {
        return 0;
    }
}
/// How many names `Object.keys` finds in the plain object `cell`: a number, or 0 for what is not that.
static SCRIPT_JIT_ABI std::uint64_t graphKeyCount(VM* vm, std::uint64_t cell) noexcept
{
    const JSValue o = JSValue::raw(cell);
    if (!isObject(o) || asObject(o)->cls() != ObjClass::Plain)
        return 0;
    const VM::ShapeKeys& k = vm->shapeKeys[asObject(o)->h.shape % std::size(vm->shapeKeys)];
    if (k.shape == asObject(o)->h.shape)
        return JSValue::int32(std::int32_t(k.names->length)).bits;
    const JSValue window[2] = {JSValue::undefined(), o};
    JSValue names = JSValue::raw(scriptVmObjectKeys(vm, window, 1));
    try {
        if (!names.bits)
            names = objectKeysNative()(*vm, window[0], window + 1, 1, nullptr);
    } catch (...) {
        return 0;
    }
    if (names.isException()) {
        vm->clearException();
        return 0;
    }
    return JSValue::int32(std::int32_t(static_cast<JSArray*>(asObject(names))->length)).bits;
}
/// `{ ...source }` into the new object `cell`: true when it was done in one go (`takeAllFrom`, `mergeFrom`), else 0 and nothing is done.
static SCRIPT_JIT_ABI std::uint64_t graphSpread(VM* vm, std::uint64_t cell, std::uint64_t source) noexcept
{
    const JSValue from = JSValue::raw(source);
    JSObject* const into = asObject(JSValue::raw(cell));
    try {
        return isObject(from) && (into->takeAllFrom(*vm, asObject(from)) || into->mergeFrom(*vm, asObject(from))) ? JSValue::boolean(true).bits : 0;
    } catch (...) {
        return 0;
    }
}
/// The character at `index` of a string that is walked, the mark of the end past it, or 0 for one of two units.
SCRIPT_JIT_ABI std::uint64_t graphNextChar(VM* vm, std::uint64_t text, std::uint64_t index) noexcept
{
    try {
        const StringView s = asString(JSValue::raw(text))->text();
        const std::size_t at = std::size_t(JSValue::raw(index).asInt32());
        if (at >= s.size())
            return JSValue::hole().bits;
        if (BASE_LIKELY(s[at] < 256 && !vm->smallStrings[s[at]].isUndefined()))
            return vm->smallStrings[s[at]].bits;
        return base::isHighSurrogate(s[at]) ? 0 : makeString(*vm, s.substr(at, 1)).bits;
    } catch (...) {
        return 0;
    }
}
/// The unit at `index` of a string that is still in pieces (they are joined), or with `pair` the code point there, and 1; 0 where it cannot be made.
SCRIPT_JIT_ABI std::uint64_t graphCharCode(VM*, std::uint64_t text, std::uint32_t index, std::uint32_t pair) noexcept
{
    try {
        const StringView s = asString(JSValue::raw(text))->text();
        const std::uint32_t c = s[index], next = pair && index + 1 < s.size() ? s[index + 1] : 0;
        return 1 + (base::isHighSurrogate(c) && base::isLowSurrogate(next) ? base::joinSurrogates(c, next) : c);
    } catch (...) {
        return 0;
    }
}
/// `delete o[key]` of a plain object and a name or a symbol: true, or 0 where the runtime has to say.
static SCRIPT_JIT_ABI std::uint64_t graphDelete(VM* vm, std::uint64_t cell, std::uint64_t key) noexcept
{
    const JSValue o = JSValue::raw(cell), k = JSValue::raw(key);
    if (!isObject(o) || asObject(o)->cls() != ObjClass::Plain || !(isSymbol(k) || (isString(k) && asString(k)->interned)))
        return 0;
    try {
        return asObject(o)->deleteOwn(*vm, k.asCell()) ? JSValue::boolean(true).bits : 0;
    } catch (...) {
        return 0;
    }
}
/// Element `i` of the typed array `cell`: a number, or 0 for what is not that.
SCRIPT_JIT_ABI std::uint64_t graphTypedRead(std::uint64_t cell, std::uint32_t i) noexcept
{
    const auto* t = static_cast<const JSTypedArray*>(asObject(JSValue::raw(cell)));
    if (t->kind == ElemKind::BigInt64 || t->kind == ElemKind::BigUint64)
        return 0;
    if (i >= t->length)  // (no name that is a number is looked for on the prototypes)
        return JSValue::undefined().bits;
    return loadNumber(t->kind, t->data + std::size_t(i) * kElemSize[std::size_t(t->kind)]).bits;
}
/// What the plain array `cell` has under the negative number `i`, a name: undefined, or 0 when it may have something.
SCRIPT_JIT_ABI std::uint64_t graphReadBelow(VM* vm, std::uint64_t cell, std::int32_t i) noexcept
{
    Char text[11];
    Char* p = text + 11;
    for (std::uint32_t n = 0u - std::uint32_t(i); n; n /= 10)
        *--p = Char(u'0' + n % 10);
    *--p = u'-';
    StringCell* const name = vm->ctx.findInterned(StringView(p, std::size_t(text + 11 - p)));
    if (!name)
        return JSValue::undefined().bits;  // (no object has a property of that name)
    for (JSObject* o = asObject(JSValue::raw(cell)); o; o = o->proto(*vm))
        if ((o->cls() != ObjClass::Array && o->cls() != ObjClass::IntArray && o->cls() != ObjClass::NumArray && o->cls() != ObjClass::Plain) ||
            o->findOwn(*vm, asCell(name)))
            return 0;
    return JSValue::undefined().bits;
}
/// The string of the table of names that has the characters of `cell`, or 0.
SCRIPT_JIT_ABI std::uint64_t graphNameOf(std::uint64_t cell, VM* vm) noexcept
{
    StringCell* const text = asString(JSValue::raw(cell));
    StringCell* const s = vm->ctx.stringTable.find(text->text(), text->hash());
    return s ? JSValue::cell(s).bits : 0;
}
/// What `cell[name]` reads, `name` anything but an object: 0 when that is no plain read.
SCRIPT_JIT_ABI std::uint64_t graphReadNamed(VM* vm, std::uint64_t cell, std::uint64_t name) noexcept
{
    const JSValue k = JSValue::raw(name);
    if (isString(k) ? asString(k)->interned : isSymbol(k) && !static_cast<ecmascript::SymbolCell*>(k.asCell())->isPrivate) {
        if (const std::uint64_t found = scriptVmJitDictRead(vm, cell, name))
            return found;
        if (const std::uint64_t found = graphReadAny(vm, cell, k.asCell()))
            return found;
    }
    return scriptVmJitKeyedRead(vm, cell, name);
}

/// The same of an array too, whose elements and length it reads: for a step that is not moved.
/// `Op::GetSuperCtorOf`: the class that the class `cell` extends; 0 when it is none.
static SCRIPT_JIT_ABI std::uint64_t graphParentOf(VM* vm, std::uint64_t cell) noexcept
{
    JSObject* const up = asObject(JSValue::raw(cell))->proto(*vm);
    return up && up->cls() == ObjClass::Function && constructorFunction(static_cast<JSFunction*>(up)) ? toJSValue(up).bits : 0;
}
SCRIPT_JIT_ABI std::uint64_t graphReadKeyed(VM* vm, std::uint64_t cell, std::uint64_t name) noexcept
{
    const JSValue base = JSValue::raw(cell), k = JSValue::raw(name);
    if (!isObject(base) || asObject(base)->cls() != ObjClass::Array)
        return graphReadNamed(vm, cell, name);
    const auto* const a = static_cast<const JSArray*>(asObject(base));
    std::uint32_t at = 0;
    if (k.isInt32() ? k.asInt32() >= 0 : isString(k) && !asString(k)->isRope() && arrayIndexOf(k.asCell(), &at)) {
        at = k.isInt32() ? std::uint32_t(k.asInt32()) : at;
        return at < a->length && !a->holeAt(at) ? a->get(at).bits : 0;
    }
    return isString(k) && k.asCell() == vm->atoms.length ? JSValue::boxNumber(double(a->length)).bits : graphReadNamed(vm, cell, name);
}

#if defined(SCRIPT_JIT_ENV_OVERRIDE)
int graphCount = 0;  ///< compiles so far, for the switches that name one
#endif

struct GraphLower
{
    using Id = graph::Id;
    using NOp = graph::NOp;
    using Rep = graph::Rep;
    using Node = graph::Node;
    static constexpr Id kNo = graph::kNo;

    Baseline& B;
    const CodeBlock& code;
    const graph::Front& F;
    std::vector<std::uint8_t>& notes;
    const WaitingFrame& waiting;
    graph::Graph& G;

    graph::List<std::uint16_t> guess_;
    graph::List<Id> nodeOf_;            // per value of the front
    graph::List<Id> name_;              // per register: its value now
    std::unordered_map<std::uint16_t, std::uint8_t> propKinds_;  // per name: the same of what is read under it
    graph::List<std::uint8_t> asked_;   // per value: whether an instruction asks for its kind (`typeof`, `===`, a truth test)
    graph::List<std::uint8_t> baseKinds_;  // per value: the kinds of array (`elemprof`, low byte) its element sites met
    graph::List<std::uint64_t> after_;  // per instruction of the block: the registers live after it (`words_` each)
    graph::List<std::uint64_t> live_;
    std::uint32_t words_ = 0;
    std::uint32_t b_ = 0, i_ = 0, k_ = 0;
    mutable graph::List<std::pair<std::uint32_t, int>> walks_;  ///< what `walkMade` has found
    std::uint32_t walked_ = ~0u;                        ///< the `IterInit` whose table the call before it began to walk: with this state
    std::uint32_t walkTest_ = ~0u;                      ///< and the test between them
    Id walkState_ = kNo;
    /// The array iterators that are not made: the value that would be one, its register, and what it gives (`graph::ArrayWalk`).
    struct ArrayWalk { Id iterator; std::uint16_t reg; std::uint8_t kind; };
    graph::List<ArrayWalk> arrayWalks_;
    std::uint32_t counted_ = ~0u;  ///< the read of `length` of an array that `Object.keys` did not make: its register holds the number
    std::uint32_t state_ = kNo;
    std::uint32_t defAt_ = 0;           // the front's next value
    bool ended_ = false;
    graph::List<Id> fnChecks_;          // the checks of `JNotCode`
    struct FnFork
    {
        Id fn;
        std::uint32_t on;  // the block where it is of that code
        CodeBlock* code;
    };
    graph::List<FnFork> fnForks_;  // the `JNotCode` that go on for a function of another code

    GraphLower(Baseline& base, const graph::Front& f, std::vector<std::uint8_t>& n, const WaitingFrame& w, graph::Graph& g, std::uint32_t& regs)
        : B(base), code(*f.code), F(f), notes(n), waiting(w), G(g), need(regs)
    {
        G.code = f.code;
        G.arrayShape = B.vm_.rootShapeFor(B.vm_.protos.array, 0)->id;
    }

    // ---- what is noted ----
    bool noted(std::uint32_t i, std::uint8_t bits) const { return i < notes.size() && (notes[i] & bits); }
    std::uint8_t prof(std::uint32_t i) const { return i < code.prof.size() ? code.prof[i] & 11 : 0; }
    static bool within(std::uint16_t t, std::uint16_t set) { return t && !(t & ~set); }
    /// A number or something else, as what was read from a property, a box or a call: that it may be a double says nothing.
    static bool open(std::uint16_t t) { return (t & graph::ty::Num) && (t & ~(graph::ty::Num | graph::ty::Bool)); }

    // ---- the guesses ----
    std::uint16_t fromProf(std::uint32_t i) const
    {
        const std::uint8_t p = prof(i);
        const std::uint8_t full = i < code.prof.size() ? code.prof[i] : 0;
        if ((full & opt::kProfNoSpec) || noted(i, graph::note::NotNum))
            return graph::ty::Any;
        if (p == 1)
            return noted(i, graph::note::NotInt) || (full & opt::kProfWidened) ? graph::ty::Num : graph::ty::Int;
        if (p == 2 || p == 3)
            return graph::ty::Num;
        return graph::ty::Any;
    }
    enum Arith : std::uint8_t { kGeneric, kInt, kDouble };
    /// Whether the sum at `i`, of int32s, is wanted for its low 32 bits only: it is an int32 sum whatever it comes to.
    bool lowHalf(std::uint32_t i, Op op, std::uint16_t ta, std::uint16_t tb) const
    {
        using namespace graph;
        return (op == Op::Add || op == Op::Sub || op == Op::AddI || op == Op::SubI) && !(F.wants[i] & want::Exact) && within(ta, ty::Int) &&
               within(tb, ty::Int) && !noted(i, note::NotInt);
    }
    /// How a sum, a product... of two values is made. `ta`, `tb`: what they are taken to be.
    Arith arith(std::uint32_t i, Op op, std::uint16_t ta, std::uint16_t tb) const
    {
        using namespace graph;
        const std::uint16_t easy = ty::Num | ty::Bool;
        const bool sure = within(ta, easy) && within(tb, easy);
        const std::uint8_t p = prof(i);
        if (!sure) {
            if (noted(i, note::NotNum) || (p & 8))
                return kGeneric;
            if ((ta && !(ta & ty::Num)) || (tb && !(tb & ty::Num)))
                return kGeneric;
            if (i < code.prof.size() && (code.prof[i] & opt::kProfFailed))
                return kGeneric;
        }
        if (lowHalf(i, op, ta, tb))
            return kInt;
        if (noted(i, note::NotInt | note::Overflow) || (p & 2))
            return kDouble;
        if ((ta & ty::Dbl && !open(ta)) || (tb & ty::Dbl && !open(tb)))
            return kDouble;
        if (op == Op::Div)
            return p == 1 ? kInt : kDouble;
        if (op == Op::Exp)
            return kDouble;
        return kInt;
    }
    std::uint16_t typeOfArith(Arith a) const { return a == kInt ? graph::ty::Int : a == kDouble ? graph::ty::Num : graph::ty::Any; }

    std::uint16_t guessOf(Id v) const { return guess_[F.real(v)]; }

    /// Whether the element read or written at `i` is one of a typed array, of a place that may be past its end.
    bool typedPastEnd(std::uint32_t i, bool put, ElemKind* kind) const
    {
        return noted(i, graph::note::Miss) && !noted(i, graph::note::NotNum | graph::note::Other | graph::note::Shape) && B.typedSiteKind(i, put, kind) &&
               (*kind == ElemKind::Float64 || *kind == ElemKind::Float32 || (put && *kind < ElemKind::BigInt64 && *kind != ElemKind::Uint8Clamped));
    }
    /// Whether `v` is what such a read gave: arithmetic takes the number (`pastEnd_`).
    bool numberPastEnd(Id v) const
    {
        ElemKind kind;
        const graph::FVal& x = F.vals[F.real(v)];
        return x.kind == graph::FVal::Def && code.code[x.at].opcode() == Op::GetElem && typedPastEnd(x.at, false, &kind);
    }
    /// What instruction `i` makes, by what goes in. `k`: which of the registers it writes.
    std::uint16_t predict(std::uint32_t i, std::size_t k, const graph::List<Id>& name) const
    {
        using namespace graph;
        const Ins& in = code.code[i];
        auto g = [&](unsigned r) { return name[r] == kNo ? std::uint16_t(ty::Any) : guessOf(name[r]); };
        const Op op = in.opcode();
        switch (op) {
        case Op::LoadK: return typeOf(code.consts[in.kIndex()]);
        case Op::LoadInt: return ty::Int;
        case Op::LoadUndef: return ty::Undef;
        case Op::LoadNull: return ty::Null;
        case Op::LoadTrue: case Op::LoadFalse: return ty::Bool;
        case Op::LoadHole: return ty::Hole;
        case Op::LoadUninit: return ty::Uninit;
        case Op::Add: {
            const std::uint16_t a = g(in.b), b = g(in.c);
            if (!a || !b)
                return 0;
            if (within(a, ty::Str) || within(b, ty::Str))
                return ty::Str;
            return typeOfArith(arith(i, op, a, b));
        }
        case Op::Append: {
            const std::uint16_t a = g(in.a), b = g(in.b);
            return !a || !b ? 0 : within(a, ty::Str) || within(b, ty::Str) ? ty::Str : ty::Any;
        }
        case Op::AppendAll: {
            const std::uint16_t a = g(in.a);
            return !a || within(a, ty::Str) ? a : std::uint16_t(ty::Any);
        }
        case Op::Sub: case Op::Mul: case Op::Div: case Op::Mod: case Op::Exp: {
            std::uint16_t a = g(in.b), b = g(in.c);
            if (a && b && !noted(i, note::NotNum)) {
                if (numberPastEnd(name[in.b]))
                    a = ty::Num;
                if (numberPastEnd(name[in.c]))
                    b = ty::Num;
            }
            return a && b ? typeOfArith(arith(i, op, a, b)) : 0;
        }
        case Op::AddI: case Op::SubI: case Op::MulI: case Op::ModI: case Op::Inc: case Op::Dec: case Op::Neg: {
            const std::uint16_t a = g(in.b);
            if (!a)
                return 0;
            if (op == Op::AddI && within(a, ty::Str))
                return ty::Str;
            return typeOfArith(arith(i, op, a, ty::Int));
        }
        case Op::ToNumber: case Op::ToNumeric: {
            const std::uint16_t a = g(in.b);
            if (!a || within(a, ty::Num))
                return a;
            const Arith how = arith(i, op, a, ty::Int);
            if (how == kGeneric && (op == Op::ToNumber || ((a & ty::Str) && !(a & ty::Big) && !noted(i, note::Shape | note::Miss))))
                return ty::Num;
            return typeOfArith(how);
        }
        case Op::BitAnd: case Op::BitOr: case Op::BitXor: case Op::Shl: case Op::Shr: case Op::BitAndI: case Op::BitOrI: case Op::BitXorI:
        case Op::ShlI: case Op::ShrI: case Op::BitNot:
            return noted(i, note::NotNum) || (prof(i) & 8) ? std::uint16_t(ty::Any) : std::uint16_t(ty::Int);
        case Op::UShr: case Op::UShrI:
            if (noted(i, note::NotNum) || (prof(i) & 8))
                return ty::Any;
            return (noted(i, note::Overflow) || (prof(i) & 2)) && (F.wants[i] & want::Exact) ? ty::Num : ty::Int;
        case Op::Lt: case Op::Le: case Op::Gt: case Op::Ge: case Op::Eq: case Op::Ne: case Op::StrictEq: case Op::StrictNe: case Op::In:
        case Op::InstanceOf: case Op::Not: case Op::DelProp: case Op::DelElem: case Op::WithHas: case Op::WithStill: case Op::EnvHas:
            return ty::Bool;
        case Op::TypeOf: case Op::ToString: case Op::StrCat: return ty::Str;
        case Op::ToConcat: {
            const std::uint16_t a = g(in.b);
            return !a || within(a, ty::Str | ty::Num) ? a : std::uint16_t(ty::Str | ty::Num);
        }
        case Op::NewObject: case Op::NewArray: case Op::Closure: case Op::New: case Op::LoadCallee: case Op::NewThis: case Op::NewRegExp:
            return op == Op::New && k != 0 ? ty::Any : ty::Obj;
        case Op::NewBox: case Op::CopyBox: case Op::FnBox: return ty::Box;
        case Op::IterInit: case Op::IterNext: return k == 1 && ((op == Op::IterInit && walkMade(i)) || alongArray(i) || alongString(i) || (iterates(i) & (elemprof::kTableIter | elemprof::kMapIter)) || alongTyped(i, nullptr) || (op == Op::IterNext && (iterates(i) & elemprof::kArrayEntries) && within(g(in.b + 1u), ty::Int))) ? ty::Int : op == Op::IterNext && !k && !in.c && iterates(i) == kArrayKeys ? ty::Int : ty::Any;
        case Op::IterPair: return k == 0 && alongEntries(i - 1) ? ty::Int : k == 2 && !noted(i, note::Shape) && (within(g(in.b + 1u), ty::Int) || walksMap(i - 1)) ? ty::Int : ty::Any;
        case Op::GetElem: {
            const std::uint16_t ep = i < code.elemProf.size() ? code.elemProf[i] : 0;
            if (ElemKind past; typedPastEnd(i, false, &past))
                return ty::Num | ty::Undef;
            if (noted(i, note::NotNum | note::Miss))
                return ty::Any;
            if (ep == elemprof::kIntArray)
                return noted(i, note::NotInt) ? ty::Num : ty::Int;
            if (ep == elemprof::kNumArray || ep == elemprof::kFloat64 || ep == (elemprof::kNumArray | elemprof::kIntArray))
                return ty::Num;
            if (ep == elemprof::kInt32 || ep == elemprof::kUint8)
                return ty::Int;
            if (ep == elemprof::kString)
                return ty::Str;
            ElemKind kind;
            if (B.typedSiteKind(i, false, &kind))
                return kind == ElemKind::Float32 || kind == ElemKind::Float64 || (kind == ElemKind::Uint32 && !smallWords(i)) ? ty::Num
                       : kind == ElemKind::BigInt64 || kind == ElemKind::BigUint64                       ? ty::Big
                       : kind == ElemKind::Float16                                                       ? ty::Num
                                                                                                         : ty::Int;
            return fromProf(i);
        }
        case Op::GetProp:
            if (manyLengths(i))
                return ty::Any;
            if (in.c < code.atoms.size() && code.atoms[in.c] == B.vm_.atoms.length && B.ssaReadEntries(i).empty())
                return noted(i, note::NotInt | note::NotNum) ? ty::Any : ty::Int;
            return fromProf(i);
        case Op::GetUpval: case Op::GetBox: case Op::GetGlobal: case Op::Call: return fromProf(i);
        default: return ty::Any;
        }
    }

    /// Whether the read at `i` is one of `length` that has met more than arrays and strings, and more shapes than its cache holds.
    bool manyLengths(std::uint32_t i) const
    {
        const Ins& in = code.code[i];
        if (in.c >= code.atoms.size() || code.atoms[in.c] != B.vm_.atoms.length || !B.megaTable() || noted(i, graph::note::Other))
            return false;
        const std::uint16_t id = code.code[i + 1].opcode() == Op::Cache ? code.code[i + 1].a : kNoCache;
        return id != kNoCache && (noted(i, graph::note::Miss) || (code.caches[id].flags & (InlineCache::kMegaSite | InlineCache::kPrimitive)));
    }

    /// What makes a test of what kind of value it is given.
    static bool asksKind(Op op)
    {
        switch (op) {
        case Op::TypeOf: case Op::Not: case Op::Eq: case Op::Ne: case Op::StrictEq: case Op::StrictNe: case Op::JTrue: case Op::JFalse:
        case Op::JNullish: case Op::JNotNullish: case Op::JUndefined: case Op::JNotUndefined: case Op::JEq: case Op::JNe:
        case Op::JStrictEq: case Op::JStrictNe: return true;
        default: return false;
        }
    }
    /// What computes with numbers or compares them, whole ones or not.
    static bool takesNumbers(Op op)
    {
        switch (op) {
        case Op::Add: case Op::Sub: case Op::Mul: case Op::Div: case Op::AddI: case Op::SubI: case Op::MulI: case Op::Neg:
        case Op::Lt: case Op::Le: case Op::Gt: case Op::Ge: case Op::JLt: case Op::JLe: case Op::JGt: case Op::JGe:
        case Op::JNotLt: case Op::JNotLe: case Op::JNotGt: case Op::JNotGe: case Op::JLtI: case Op::JLeI: case Op::JGtI: case Op::JGeI:
        case Op::JNotLtI: case Op::JNotLeI: case Op::JNotGtI: case Op::JNotGeI: return true;
        default: return false;
        }
    }
    /// Whether `x` was read from a property whose name holds fractions somewhere (`VM::fractionNames`).
    bool fromFractions(const graph::FVal& x) const
    {
        return x.kind == graph::FVal::Def && code.code[x.at].opcode() == Op::GetProp && B.vm_.holdsFractions(code.atoms[code.code[x.at].c]);
    }
    void guess()
    {
        using namespace graph;
        const std::uint32_t nregs = code.nregs;
        guess_.assign(F.vals.size(), 0);
        baseKinds_.assign(F.vals.size(), 0);
        asked_.assign(F.vals.size(), 0);
        for (Id v = 0; v < F.vals.size(); ++v) {
            const FVal& x = F.vals[v];
            if (x.kind == FVal::Undef)
                guess_[v] = ty::Undef;
            if (x.kind != FVal::Entry)
                continue;
            const std::size_t at = code.code.size() + x.reg;
            std::uint16_t t = ty::Any;
            if (F.root == 0) {
                const std::uint8_t p = x.reg && x.reg <= code.nparams && at - 1 < code.prof.size() ? code.prof[at - 1] & 11 : 0;
                t = p == 1 ? ty::Int : p == 2 || p == 3 ? ty::Num : ty::Any;
                if (x.reg == 0 && p == 0)
                    t = ty::Any;
            } else if (waiting.at == F.root && waiting.R) {
                // (A cell: whoever wants its kind asks. It may be none: a register with nothing alive in it can hold any word.)
                if (const JSValue now = waiting.R[x.reg]; !now.isCell())
                    t = typeOf(now);
                if (!(t & (ty::Num | ty::Bool | ty::Undef | ty::Null)))
                    t = ty::Any;
            }
            if (noted(std::uint32_t(at), note::NotNum))
                t = ty::Any;
            else if (noted(std::uint32_t(at), note::NotInt) && t == ty::Int)
                t = ty::Num;
            guess_[v] = t;
        }
        graph::List<Id> name;
        for (int round = 0;; ++round) {
            bool changed = false;
            auto join = [&](Id v, std::uint16_t t) {
                if (t & ~guess_[v]) {
                    guess_[v] |= t;
                    changed = true;
                }
            };
            for (const FBlock& b : F.blocks) {
                for (Id v : b.phis)
                    if (F.vals[v].alias == kNo)
                        for (Id in : F.in(v))
                            join(v, guessOf(in));
                if (b.cold)
                    continue;
                name.assign(b.nameIn, b.nameIn + nregs);
                Id def = b.defs;
                for (std::uint32_t i = b.start; i < b.end; i = opt::nextOf(code, i)) {
                    const Ins& in = code.code[i];
                    if (in.opcode() == Op::Mov) {
                        name[in.a] = name[in.b];
                        continue;
                    }
                    if (round == 0 && asksKind(in.opcode()))
                        for (std::uint16_t r : F.eff[i].rd)
                            if (name[r] != kNo)
                                asked_[F.real(name[r])] = 1;
                    if (round == 0 && (in.opcode() == Op::GetElem || in.opcode() == Op::PutElem) && i < code.elemProf.size()) {
                        const Id base = name[in.opcode() == Op::GetElem ? in.b : in.a];
                        if (base != kNo) {
                            const std::uint16_t ep = code.elemProf[i];
                            baseKinds_[F.real(base)] |= ep ? (ep >= 256 ? std::uint8_t(elemprof::kOther) : std::uint8_t(ep)) : std::uint8_t(elemprof::kArray);
                            if (const FVal& from = F.vals[F.real(base)]; from.kind == FVal::Def && code.code[from.at].opcode() == Op::GetProp)
                                propKinds_[code.code[from.at].c] |= baseKinds_[F.real(base)];
                            if (ep == elemprof::kString)
                                strBase_.push_back(F.real(base));
                        }
                    }
                    if (round == 0 && takesNumbers(in.opcode()) && !noted(i, note::NotInt))
                        for (std::uint16_t r : F.eff[i].rd)
                            if (name[r] != kNo && fromFractions(F.vals[F.real(name[r])])) {
                                if (notes.empty())
                                    notes.assign(code.code.size() + nregs, 0);
                                notes[i] |= note::NotInt;
                            }
                    const auto& wr = F.eff[i].wr;
                    for (std::size_t k = 0; k < wr.size(); ++k)
                        join(def + Id(k), predict(i, k, name));
                    for (std::size_t k = 0; k < wr.size(); ++k)
                        name[wr[k]] = def++;
                }
            }
            if (!changed)
                break;
        }
        // (What nothing reaches says nothing.)
        for (std::uint16_t& t : guess_)
            if (!t)
                t = ty::Any;
        (void)nregs;
    }
    graph::List<Id> strBase_;
    graph::List<Id> primitives_;  ///< values whose properties are read and that have been numbers, strings and the like

    // ---- nodes ----
    Id put(Node n)
    {
        n.bc = i_;
        n.block = b_;
        if (n.rep == Rep::None)
            n.rep = graph::kOps[std::size_t(n.op)].rep;
        G.nodes.push_back(n);
        const Id v = Id(G.nodes.size() - 1);
        G.blocks[b_].code.push_back(v);
        return v;
    }
    Id make(NOp op, std::uint16_t type, Id a = kNo, Id b = kNo, Id c = kNo, Id d = kNo)
    {
        Node n;
        n.op = op;
        n.type = type;
        n.in[0] = a;
        n.in[1] = b;
        n.in[2] = c;
        n.in[3] = d;
        if (graph::kOps[std::size_t(op)].flags & graph::nf::Guard)
            n.state = here();
        return put(n);
    }
    Node& at(Id v) { return G.nodes[v]; }
    Id konst(JSValue k)
    {
        const Id v = make(NOp::KTag, graph::typeOf(k));
        at(v).imm = k.bits;
        return v;
    }
    Id kint(std::int32_t k)
    {
        const Id v = make(NOp::KI32, graph::ty::Int);
        at(v).imm = std::uint32_t(k);
        return v;
    }
    Id kdbl(double d)
    {
        const Id v = make(NOp::KF64, graph::ty::Dbl);
        std::memcpy(&at(v).imm, &d, 8);
        return v;
    }
    Id make1(NOp op, std::uint16_t type, Id a, std::uint64_t imm, std::uint32_t aux = 0, Id b = kNo)
    {
        const Id v = make(op, type, a, b);
        at(v).imm = imm;
        at(v).aux = aux;
        return v;
    }
    /// The box of variable `index` of the function in register `r`. It moves no further out of a loop than the check that this
    /// is a function with that variable; where a branch asked, it stays.
    Id fnBox(unsigned r, std::uint32_t index)
    {
        const Id f = asTag(reg(r));
        Id check = kNo;
        for (Id c : fnChecks_)
            if (at(c).in[0] == f && dominated(at(c).block))
                check = c;
        // (Of one function that is known, its own: that never changes.)
        const JSValue* const k = constant(f);
        const JSValue fn = k ? *k : check != kNo && at(check).op == NOp::CkBits ? JSValue::raw(at(check).imm) : JSValue::undefined();
        if (isFunction(fn) && index < static_cast<JSFunction*>(asObject(fn))->nUpvals()) {
            const JSValue box = JSValue::cell(reinterpret_cast<CellPtr>(static_cast<JSFunction*>(asObject(fn))->upvals()[index]));
            B.holdValue(box);
            return make1(NOp::KTag, graph::ty::Box, kNo, box.bits);
        }
        CodeBlock* of = check != kNo && at(check).op == NOp::CkFn ? B.vm_.codeByUid(at(check).imm) : nullptr;
        for (const FnFork& fork : fnForks_)
            if (!of && fork.fn == f && G.blocks[fork.on].preds.size() == 1 && dominated(fork.on))
                of = fork.code;
        // (Of a code whose functions all have the same one, that.)
        if (Box* const one = of ? B.vm_.sharedBox(of, index) : nullptr) {
            const JSValue known = JSValue::cell(reinterpret_cast<CellPtr>(one));
            B.holdValue(known);
            ckEpoch();
            return make1(NOp::KTag, graph::ty::Box, kNo, known.bits);
        }
        const Id box = make1(NOp::LdFnBox, graph::ty::Box, f, index, 0, check);
        if (check == kNo)
            at(box).flag |= graph::kFPin;
        return box;
    }
    Id intImm(NOp op, Id a, std::int32_t k)
    {
        const Id v = make(op, graph::ty::Int, a);
        at(v).imm = std::uint32_t(k);
        at(v).flag |= graph::kFImm;
        return v;
    }
    Id cmp(NOp op, std::uint8_t cond, Id a, Id b)
    {
        const Id v = make(op, graph::ty::Bool, a, b);
        at(v).cond = cond;
        return v;
    }
    Id cmpBits(std::uint8_t cond, Id a, std::uint64_t bits)
    {
        const Id v = make(NOp::CmpT, graph::ty::Bool, a);
        at(v).cond = cond;
        at(v).imm = bits;
        at(v).flag |= graph::kFImm;
        return v;
    }
    const JSValue* constant(Id v) const
    {
        const Node& n = G.nodes[v];
        return n.op == NOp::KTag ? reinterpret_cast<const JSValue*>(&n.imm) : nullptr;
    }

    // ---- ways out ----
    /// The registers live after instruction `k` of the block.
    const std::uint64_t* afterOf(std::uint32_t k) const
    {
        const std::size_t at = std::size_t(k) * words_;
        return at < after_.size() ? &after_[at] : F.blocks[b_].liveOut;
    }
    /// A state of each register of the set `live` that has a value in `name`, with that value.
    std::uint32_t liveState(std::uint32_t bc, std::uint8_t kind, const std::uint64_t* live, const Id* name)
    {
        const std::size_t first = G.regs.size();
        graph::List<graph::ArrayWalk> along;
        for (const ArrayWalk& w : arrayWalks_)
            if (const auto has = [&](std::uint32_t r) { return ssa::bitTest(live, r) && name[r] != kNo; }; has(w.reg) && F.real(name[w.reg]) == w.iterator) {
                if (!has(w.reg + 1u))
                    G.why = "the walk of an array without its index";
                along.push_back({w.reg, w.kind});
            }
        for (std::uint32_t w = 0; w < words_; ++w)
            for (std::uint64_t bits = live[w]; bits; bits &= bits - 1) {
                const std::uint32_t r = w * 64 + std::uint32_t(__builtin_ctzll(bits));
                if (name[r] != kNo)
                    G.regs.emplace_back(std::uint16_t(r), val(name[r]));
            }
        graph::State s;
        s.bc = bc;
        s.kind = kind;
        s.first = std::uint32_t(first);
        s.count = std::uint32_t(G.regs.size() - first);
        if (!along.empty()) {
            if (G.walks.empty())
                G.walks.emplace_back();  // (0: none)
            s.walks = std::uint32_t(G.walks.size());
            G.walks.push_back(std::move(along));
        }
        G.states.push_back(s);
        return std::uint32_t(G.states.size() - 1);
    }
    /// The registers as they are before the instruction in hand.
    std::uint32_t here()
    {
        if (state_ != kNo)
            return state_;
        const std::uint64_t* const after = afterOf(k_);
        live_.assign(after, after + words_);
        for (std::uint16_t r : F.eff[i_].wr)
            ssa::bitClear(live_.data(), r);
        for (std::uint16_t r : F.eff[i_].rd)
            ssa::bitSet(live_.data(), r);
        for (std::uint16_t r : F.held(i_))
            ssa::bitSet(live_.data(), r);
        return state_ = liveState(i_, 0, live_.data(), name_.data());
    }
    /// The registers at the start of block `s`, come from block `p`: `with` stands for the phis' own.
    std::uint32_t edgeState(std::uint32_t s, std::uint32_t p, const graph::List<std::pair<std::uint16_t, Id>>& with)
    {
        const std::uint32_t state = liveState(F.blocks[s].start, 1, F.blocks[s].liveIn, F.blocks[p].nameOut);
        // (Both are in the order of the registers.)
        std::size_t k = G.states[state].first;
        for (const auto& w : with) {
            while (G.regs[k].first != w.first)
                ++k;
            G.regs[k].second = w.second;
        }
        return state;
    }

    // ---- values ----
    Id val(Id fv)
    {
        const Id r = F.real(fv);
        if (nodeOf_[r] != kNo)
            return nodeOf_[r];
        // (An entry value or one never written: made in the first block, for all.)
        const std::uint32_t b = b_, i = i_;
        b_ = 0;
        i_ = F.root;
        Node n;
        if (F.vals[r].kind == graph::FVal::Undef) {
            n.op = NOp::KTag;
            n.type = graph::ty::Undef;
            n.imm = kUndefined;
        } else {
            n.op = NOp::Param;
            n.aux = F.vals[r].reg;
            // (What a caller gives.)
            const bool given = F.root == 0 && n.aux >= 1 && n.aux <= code.nparams && !(code.flags & CodeHead::kRestRegs);
            n.type = given ? graph::ty::Any & ~(graph::ty::Hole | graph::ty::Uninit | graph::ty::Box) : graph::ty::Any;
        }
        const Id v = put(n);
        if (b != 0) {
            // Before the jump out of the block.
            auto& c = G.blocks[0].code;
            for (std::size_t k = c.size() - 1; k > 0 && (graph::kOps[std::size_t(G.nodes[c[k - 1]].op)].flags & graph::nf::Term); --k)
                std::swap(c[k], c[k - 1]);
        }
        b_ = b;
        i_ = i;
        return nodeOf_[r] = v;
    }
    Id reg(unsigned r) { return r - toldReg_ < 2 ? told_[r - toldReg_] : val(name_[r]); }
    /// Two registers that hold something else for the instruction in hand (`bareCall`).
    unsigned toldReg_ = ~2u;
    Id told_[2];
    std::uint16_t guessReg(unsigned r) const { return name_[r] == kNo ? std::uint16_t(graph::ty::Any) : guessOf(name_[r]); }
    std::uint16_t typeReg(unsigned r) { return at(reg(r)).type; }
    /// What a register's value is taken for: what is known, else the guess.
    std::uint16_t think(unsigned r)
    {
        const std::uint16_t t = typeReg(r), g = guessReg(r);
        return (t & g) ? std::uint16_t(t & g) : t;
    }

    Id asTag(Id v)
    {
        const Node n = at(v);
        if (n.rep == Rep::Tag)
            return v;
        if (n.op == NOp::KI32)
            return konst(n.type == graph::ty::Bool ? JSValue::boolean(n.imm != 0) : JSValue::int32(std::int32_t(std::uint32_t(n.imm))));
        if (n.op == NOp::KF64) {
            double d;
            std::memcpy(&d, &n.imm, 8);
            return konst(JSValue::boxNumber(d));
        }
        if (n.rep == Rep::I32)
            return make(n.type == graph::ty::Bool ? NOp::BoxBool : NOp::BoxI32, n.type, v);
        const Id x = make(NOp::BoxF64, graph::ty::Num, v);
        at(x).flag = n.flag & graph::kFDirty;
        // (Code that finds whole numbers in doubles where it has met int32s leaves at each of them.)
        if (n.op != NOp::Phi && !(prof(n.bc) & 2))
            at(x).flag |= graph::kFWhole;
        return x;
    }
    /// An int32; a truth value counts as 0 or 1 when `bools`.
    Id asI32(Id v, bool bools = true, bool minusZero = false)
    {
        using namespace graph;
        const Node n = at(v);
        if (n.rep == Rep::I32 && (bools || n.type != ty::Bool))
            return v;
        if (n.rep == Rep::I32)
            return asI32(asTag(v), false);
        if (const JSValue* k = constant(v)) {
            if (k->isInt32())
                return kint(k->asInt32());
            if (k->isBool() && bools)
                return kint(k->bits == kTrue);
        }
        if (n.rep == Rep::F64) {
            const Id x = make(NOp::F2I, ty::Int, v);
            if (minusZero)
                at(x).flag |= kFDirty;
            return x;
        }
        if (n.type == ty::Int)
            return make(NOp::UntagI32, ty::Int, v);
        if (n.type == ty::Bool && bools)
            return make(NOp::UntagBool, ty::Bool, v);
        return make(NOp::UnboxI32, ty::Int, v);
    }
    /// Reads of typed arrays that may be past the end: the value, and the double that it is for arithmetic.
    std::vector<std::pair<Id, Id>> pastEnd_;
    Id numberOf(Id v) const
    {
        for (const auto& [value, number] : pastEnd_)
            if (value == v)
                return number;
        return kNo;
    }
    Id asF64(Id v)
    {
        using namespace graph;
        const Node n = at(v);
        if (n.rep == Rep::F64)
            return v;
        if (n.op == NOp::NumOrUndef)
            return numberOf(v);
        if (n.rep == Rep::I32)
            return n.op == NOp::KI32 ? kdbl(std::int32_t(std::uint32_t(n.imm))) : make(NOp::I2F, ty::Num, v);
        if (const JSValue* k = constant(v))
            if (k->isNumber())
                return kdbl(k->asNumber());
        if (n.type == ty::Int)
            return make(NOp::I2F, ty::Num, make(NOp::UntagI32, ty::Int, v));
        if (n.type == ty::Bool)
            return make(NOp::I2F, ty::Num, make(NOp::UntagBool, ty::Bool, v));
        return make(NOp::UnboxNum, ty::Num, v);
    }
    /// What the bit operations take: ToInt32 of a number.
    Id asBits(Id v)
    {
        using namespace graph;
        if (const JSValue* const k = constant(v); k && k->isNumber())
            return kint(toInt32(k->asNumber()));  // (`& 0xffffffff`)
        const Node n = at(v);
        if (n.rep == Rep::I32)
            return v;
        if (n.rep == Rep::F64)
            return make(NOp::TruncF, ty::Int, v);
        if (n.type == ty::Int || n.type == ty::Bool || constant(v))
            if (!constant(v) || constant(v)->isInt32())
                return asI32(v);
        return make(NOp::TruncTag, ty::Int, v);
    }
    Id asBool(Id v)
    {
        using namespace graph;
        const Node n = at(v);
        if (n.rep == Rep::I32) {
            if (n.type == ty::Bool)
                return v;
            const Id c = make(NOp::CmpI, ty::Bool, v);
            at(c).cond = NE;
            at(c).flag |= kFImm;
            return c;
        }
        if (n.rep == Rep::F64)
            return cmp(NOp::CmpF, GT, make(NOp::AbsF, ty::Num, v), kdbl(0));
        if (n.type == ty::Bool)
            return make(NOp::UntagBool, ty::Bool, v);
        return make(NOp::Truth, ty::Bool, v);
    }
    Id as(Id v, Rep rep, std::uint16_t type)
    {
        if (rep == Rep::I32) {
            if (type != graph::ty::Bool)
                return asI32(v, false);
            const Node n = at(v);
            if (n.type == graph::ty::Bool)
                return n.rep == Rep::I32 ? v : make(NOp::UntagBool, graph::ty::Bool, v);
            // (Taken for a truth value, and not known to be one.)
            const Id t = asTag(v);
            const Id c = make(NOp::CkType, 0, t);
            at(c).aux = graph::ty::Bool;
            return make(NOp::UntagBool, graph::ty::Bool, t, c);
        }
        return rep == Rep::F64 ? asF64(v) : asTag(v);
    }

    // ---- checks ----
    Id ckType(Id o, std::uint16_t set) { return make1(NOp::CkType, 0, o, 0, set); }
    Id ckObj(Id o) { return ckType(o, graph::ty::Obj); }
    /// Before a check for a class other than `Plain`, which only objects have (`CellHeader::cls`).
    Id ckCell(Id o) { return ckType(o, graph::ty::Cell); }
    Id ckShape(Id o, std::uint32_t shape) { return make1(NOp::CkShape, 0, o, shape, 0, ckType(o, graph::ty::Cell)); }
    template <class Es>
    Id ckShapes(Id o, const Es& es)
    {
        graph::List<std::uint32_t> shapes;
        for (const auto& e : es)
            shapes.push_back(e.shape);
        std::sort(shapes.begin(), shapes.end());
        shapes.erase(std::unique(shapes.begin(), shapes.end()), shapes.end());
        const auto same = std::find(G.sets.begin(), G.sets.end(), shapes);
        const std::uint32_t k = std::uint32_t(same - G.sets.begin());
        if (same == G.sets.end())
            G.sets.push_back(std::move(shapes));
        return make1(NOp::CkShapes, 0, o, 0, k, ckType(o, graph::ty::Cell));
    }
    /// Leave out the shapes of objects with fewer slots in them than `new` gives under their prototype now. Whether there were some.
    template <class E>
    bool dropOutgrown(graph::List<E>& es) const
    {
        const auto rest = std::remove_if(es.begin(), es.end(), [&](const E& e) {
            const Shape* s = B.liveShape(e.shape);
            return s->proto && s->root && s->root->base && s->root->base->slotHint > s->aux;
        });
        if (rest == es.end() || rest == es.begin())
            return false;
        es.erase(rest, es.end());
        return true;
    }
    /// Whether the cache of the property site `i` has all the shapes it has room for: there may be more.
    bool cacheFull(std::uint32_t i) const
    {
        const std::uint16_t id = code.code[i + 1].opcode() == Op::Cache ? code.code[i + 1].a : kNoCache;
        const std::uint16_t pad = id == kNoCache ? 0 : code.caches[id].pad;
        return pad && pad <= code.poly.size() && code.poly[pad - 1].n == sizeof(PolyCache::e) / sizeof(PolyEntry);
    }
    Id ckCls(Id o, ObjClass cls) { return make1(NOp::CkCls, 0, o, 0, std::uint32_t(cls), cls == ObjClass::Plain ? ckObj(o) : ckCell(o)); }
    Id ckClsMask(Id o, ObjClass cls) { return make1(NOp::CkCls, 0, o, 0, 256 | std::uint32_t(cls), ckCell(o)); }
    Id ckBits(Id v, std::uint64_t bits) { return make1(NOp::CkBits, 0, v, bits); }
    Id ckEpoch() { return make(NOp::CkEpoch, 0); }
    /// Before a `PutElem` past the end or into a hole: the code rests on the prototypes of a plain array as they are, and
    /// need not ask at each element (`GraphEmit::putElem`). The node's flags.
    std::uint8_t restHoles()
    {
        if (rests_ < 0) {
            VM& vm = B.vm_;
            JSObject* const ap = vm.protos.array;
            rests_ = vm.holeStoreCell() && ap->cls() == ObjClass::Array && !static_cast<JSArray*>(ap)->capacity && ap->rareOf(vm).watchBroken < 3 && vm.protos.object->rareOf(vm).watchBroken < 3;
            if (rests_)
                for (JSObject* p : {ap, vm.protos.object}) {
                    p->h.flags |= cellflags::kIsProto;
                    p->rare()->watched = true;
                    vm.restOn(p->rare());
                }
        }
        if (!rests_)
            return 0;
        ckEpoch();
        return graph::kFRest | (i_ < code.prof.size() && (code.prof[i_] & opt::kProfAppends) ? graph::kFAppends : 0);
    }
    int rests_ = -1;
    Id ckValid(ValidityCell* c)
    {
        B.hold(c);
        return make1(NOp::CkValid, 0, kNo, reinterpret_cast<std::uint64_t>(c));
    }
    Id ckNot(Id v, std::uint64_t bits, Id tok = kNo)
    {
        const Id c = make1(NOp::CkNotBits, 0, v, bits, 0, tok);
        return c;
    }
    /// Slot `index` of an object of shape `shape` (0: not one shape), `aux` of whose slots are in it.
    Id ldSlot(Id o, std::uint32_t shape, std::uint32_t index, std::uint32_t aux, Id tok)
    {
        const Id v = make(NOp::LdSlot, graph::ty::Any & ~(graph::ty::Hole | graph::ty::Uninit | graph::ty::Box), o, kNo, tok);
        const Id out = index >= aux ? ldOut(o, tok, v) : kNo;
        at(v).in[3] = out;
        at(v).imm = std::uint64_t(shape) << 32 | index;
        at(v).aux = aux;
        return v;
    }
    /// Where the slots outside `o` are: a node just before `v`, the last.
    Id ldOut(Id o, Id tok, Id v)
    {
        const Id p = make(NOp::LdOut, 0, o, tok);
        auto& c = G.blocks[b_].code;
        std::swap(c[c.size() - 1], c[c.size() - 2]);
        (void)v;
        return p;
    }

    // ---- an instruction ----
    void def(Id v, std::size_t k = 0) { nodeOf_[F.real(defAt_ + Id(k))] = v; }

    /// The frame as a template or a call of instruction `i_` wants it, and what it does with it.
    /// `callee`: what lies in the register after the first of the window, if not what the program has there (`unboundCall`).
    std::uint32_t callFrame(std::uint32_t wipes, Id callee = graph::kNo)
    {
        using namespace graph;
        CallFrame f;
        const graph::Eff& e = F.eff[i_];
        graph::List<std::uint8_t> want(code.nregs, 0);
        for (std::uint16_t r : e.rd)
            want[r] = 1;
        for (std::uint16_t r : F.held(i_))
            want[r] = 1;
        live_.assign(afterOf(k_), afterOf(k_) + words_);
        for (std::uint16_t r : e.wr)
            ssa::bitClear(live_.data(), r);
        for (std::uint32_t r = 0; r < code.nregs; ++r) {
            if (name_[r] == kNo)
                continue;
            if (!want[r]) {
                if (!ssa::bitTest(live_.data(), r))
                    continue;
                const Node& n = at(reg(r));
                // (Not a cell: nothing a scan looks for.)
                if (n.rep != Rep::Tag || !(n.type & ty::Cell) || (n.op == NOp::KTag && !JSValue::raw(n.imm).isCell()))
                    continue;
            }
            const Id s = make(NOp::StFrame, 0, callee != kNo && r == wipes + 1 ? callee : asTag(reg(r)));
            at(s).aux = r;
            at(s).cond = !want[r];
            f.reads.push_back(std::uint16_t(r));
        }
        for (std::uint16_t r : e.wr)
            f.writes.push_back(r);
        // (A small number among the pieces of a text becomes its text in the frame: `ropeStubs`, `TextStubs::appendAll`.)
        if (const Ins& in = code.code[i_]; in.opcode() == Op::StrCat || in.opcode() == Op::AppendAll)
            for (unsigned r = in.b; r < unsigned(in.b) + in.c; ++r)
                f.writes.push_back(std::uint16_t(r));
        f.wipes = wipes;
        G.calls.push_back(std::move(f));
        return std::uint32_t(G.calls.size() - 1);
    }
    void generic()
    {
        using namespace graph;
        const Ins& in = code.code[i_];
        const Op op = in.opcode();
        const bool window = op == Op::Call || op == Op::New || op == Op::SuperCall || op == Op::CallSpread || op == Op::NewSpread || op == Op::SuperSpread;
        const std::uint32_t c = callFrame(window ? in.b : code.nregs);
        const Id v = make(NOp::Generic, 0);
        at(v).aux = c;
        if (const std::uint32_t regs = B.trapSite(i_))
            need = std::max(need, code.nregs + regs + 1u);
        results(0);
    }
    /// The same for a template that runs no script here, and changes what `writes` says (`mm`); the first register it writes
    /// is of `type`.
    void quiet(std::uint16_t type = graph::ty::Any, std::uint16_t writes = 0)
    {
        const std::uint32_t c = callFrame(code.nregs);
        const Id v = make(NOp::Generic, 0);
        at(v).aux = c;
        at(v).cond = 1;
        at(v).imm = writes;
        results(0, type);
    }
    /// Register `r` holds no object from here on; false when that has failed.
    bool prim(unsigned r)
    {
        if (within(typeReg(r), graph::ty::Prim))
            return true;
        if (noted(i_, graph::note::Shape) || !(think(r) & graph::ty::Prim))
            return false;
        ckType(asTag(reg(r)), graph::ty::Prim);
        return true;
    }
    /// An operator the templates do, of two registers (`rb` past the registers: of one): quiet between values that are no objects.
    void operatorOf(Op op, unsigned ra, unsigned rb)
    {
        using namespace graph;
        const bool one = rb >= code.nregs;
        const std::uint16_t ta = think(ra), tb = one ? ta : think(rb);
        const bool big = !noted(i_, note::Shape) && op != Op::UShr && op != Op::UShrI && (op == Op::Add ? within(ta, ty::Big) || within(tb, ty::Big) : prof(i_) == 8) &&
                         (ta & ty::Big) && (tb & ty::Big);
        if (big) {
            ckType(asTag(reg(ra)), ty::Big);
            if (!one)
                ckType(asTag(reg(rb)), ty::Big);
            return quiet(ty::Big);
        }
        if (!prim(ra) || (!one && !prim(rb)))
            return generic();
        // (`x++` of a text is no sum of texts.)
        const bool text = op == Op::Add && code.code[i_].opcode() != Op::Inc && (within(typeReg(ra), ty::Str) || (!one && within(typeReg(rb), ty::Str)));
        // (BigInts have an entry of their own in the template.)
        if (op == Op::Add && !one && !noted(i_, note::Shape) && (text || i_ >= code.prof.size() || !(code.prof[i_] & kProfBig)))
            return def(make(NOp::Join, text ? ty::Str : ty::Prim, asTag(reg(ra)), asTag(reg(rb))));
        quiet(text ? ty::Str : ty::Prim);
    }
    /// The registers the instruction wrote, from `k` on, read from the frame.
    void results(std::size_t k, std::uint16_t type = graph::ty::Any)
    {
        const auto& wr = F.eff[i_].wr;
        for (; k < wr.size(); ++k) {
            const Id l = make(NOp::LdFrame, k ? std::uint16_t(graph::ty::Any) : type);
            at(l).aux = wr[k];
            def(l, k);
        }
    }

    void arithmetic(Op op, unsigned ra, unsigned rb, bool imm, std::int32_t k)
    {
        using namespace graph;
        std::uint16_t ta = think(ra), tb = imm ? std::uint16_t(ty::Int) : think(rb);
        if (!pastEnd_.empty() && !noted(i_, note::NotNum) && (op != Op::Add || (!(ta & ty::Str) && !(tb & ty::Str)))) {
            if (numberOf(reg(ra)) != kNo)
                ta = ty::Num;
            if (!imm && numberOf(reg(rb)) != kNo)
                tb = ty::Num;
        }
        const Arith how = (op == Op::Add && (within(ta, ty::Str) || within(tb, ty::Str))) ? kGeneric : arith(i_, op, ta, tb);
        if (how == kGeneric)
            return operatorOf(op, ra, imm ? code.nregs : rb);
        const Id va = reg(ra), vb = imm ? kint(k) : reg(rb);
        if (how == kInt) {
            const Id a = asI32(va), b = asI32(vb);
            const std::uint8_t wants = F.wants[i_];
            if (op == Op::Mul) {
                const Id v = make(NOp::MulIO, ty::Int, a, b);
                at(v).flag |= std::uint8_t((wants & want::Zero ? 0 : kFDirty) | (wants & want::Exact ? 0 : kFLow));
                def(v);
                return;
            }
            if ((op == Op::Add || op == Op::Sub) && !(wants & want::Exact)) {
                const Id v = make(op == Op::Add ? NOp::AddI : NOp::SubI, ty::Int, a, b);
                at(v).flag |= kFLow;
                return def(v);
            }
            def(make(op == Op::Add ? NOp::AddIO : op == Op::Sub ? NOp::SubIO : op == Op::Div ? NOp::DivIO : NOp::ModIO, ty::Int, a, b));
            return;
        }
        const Id a = asF64(va), b = asF64(vb);
        switch (op) {
        case Op::Add: def(make(NOp::AddF, ty::Num, a, b)); return;
        case Op::Sub: def(make(NOp::SubF, ty::Num, a, b)); return;
        case Op::Mul: def(make(NOp::MulF, ty::Num, a, b)); return;
        case Op::Div: def(make(NOp::DivF, ty::Num, a, b)); return;
        case Op::Mod: def(make(NOp::ModF, ty::Num, a, b)); return;
        default: break;
        }
        def(powerOf(a, b));
    }
    /// `x ** y` of doubles (`power`: the square is exact).
    Id powerOf(Id x, Id y)
    {
        using namespace graph;
        if (at(y).op == NOp::KF64 && at(y).imm == 0x4000000000000000ull)  // (2)
            return make(NOp::MulF, ty::Num, x, x);
        const Id v = make(NOp::CallF2, ty::Num, x, y);
        at(v).imm = reinterpret_cast<std::uint64_t>(&graphPower);
        return v;
    }

    /// What `v` is as a number, if no string has to be read and no script run for it; else 0.
    static SCRIPT_JIT_ABI std::uint64_t graphPlainNumber(std::uint64_t v) noexcept
    {
        const JSValue x = JSValue::raw(v);
        return x.isNumber() ? v : x.isUndefined() ? JSValue::boxDouble(std::nan("")).bits : x.isNull() ? JSValue::int32(0).bits
             : x.isBool() ? JSValue::int32(x.asBool()).bits : 0;
    }
    /// The test a comparison makes of two registers (or a register and `k`): a truth value, or kNo when the runtime has to say.
    /// `op`: Lt, Le, Gt, Ge, Eq, Ne, StrictEq, StrictNe; for the last three the caller turns the answer round.
    Id compare(Op op, unsigned ra, unsigned rb, bool imm, std::int32_t k)
    {
        using namespace graph;
        const std::uint16_t ta = think(ra), tb = imm ? std::uint16_t(ty::Int) : think(rb);
        const std::uint16_t fa = typeReg(ra), fb = imm ? std::uint16_t(ty::Int) : typeReg(rb);
        auto a = [&]() { return reg(ra); };
        auto b = [&]() { return imm ? kint(k) : reg(rb); };
        const bool order = op == Op::Lt || op == Op::Le || op == Op::Gt || op == Op::Ge;
        const bool failed = noted(i_, note::NotNum);
        const bool big = failed && order && i_ < code.prof.size() && (code.prof[i_] & kProfBig);
        // A BigInt against zero (against the number only where a BigInt was met): its sign.
        if (!noted(i_, note::Shape)) {
            const auto zero = [&](Id v) {
                const JSValue* const c = constant(v);
                return c && (isBigInt(*c) ? bigintIsZero(*c) : big && c->isInt32() && !c->asInt32());
            };
            const bool right = imm ? big && !k : zero(reg(rb));
            if ((right && (fa & ty::Big)) || (!imm && (fb & ty::Big) && zero(reg(ra)))) {
                const Id x = right ? reg(ra) : reg(rb);
                const Id tok = ckType(asTag(x), ty::Big);  // (it reads the BigInt: never before the check)
                const Id sign = make(NOp::BigSign, ty::Int, asTag(x), tok), none = kint(0);
                return cmp(NOp::CmpI, !order ? EQ : op == Op::Lt ? LT : op == Op::Le ? LE : op == Op::Gt ? GT : GE, right ? sign : none, right ? none : sign);
            }
        }
        // Where something that is no number was met: two strings, or a number against undefined and the like. Others make the
        // code leave once.
        if (order && (failed || !(ta & ty::Num) || !(tb & ty::Num)) && !noted(i_, note::Shape)) {
            const Cc cc = op == Op::Lt ? LT : op == Op::Le ? LE : op == Op::Gt ? GT : GE;
            if (!imm && (within(ta, ty::Str) || within(tb, ty::Str))) {
                ckType(asTag(a()), ty::Str);
                ckType(asTag(b()), ty::Str);
                return cmp(NOp::CmpI, cc, make(NOp::StrOrder, ty::Int, asTag(a()), asTag(b())), kint(0));
            }
            if (!big && within(fa, ty::Num) != within(fb, ty::Num)) {
                const auto number = [&](Id v) {
                    return asF64(within(at(v).type, ty::Num) ? v : pureC(ty::Num, reinterpret_cast<std::uint64_t>(&graphPlainNumber), {0}, asTag(v)));
                };
                const Id x = number(a()), y = number(b());
                return cmp(NOp::CmpF, op == Op::Lt ? MI : op == Op::Le ? LS : cc, x, y);
            }
        }
        if (order) {
            const std::uint16_t easy = ty::Num | ty::Bool;
            const bool sure = within(fa, easy) && within(fb, easy);
            if (!sure && (failed || !(ta & ty::Num) || !(tb & ty::Num))) {
                // (Of two that nothing is known of: strings, once.)
                // (Of strings here and numbers there: whatever they are, but for objects.)
                if (!big && noted(i_, note::Shape) && !noted(i_, note::Other)) {
                    const Id r = asI32(pureC(ty::Int, reinterpret_cast<std::uint64_t>(&graphOrder), {0, 1, CCallee::kImm + int(op) - int(Op::Lt)}, asTag(a()), asTag(b())));
                    at(make(NOp::CkI, 0, r, kint(2))).cond = NE;
                    return cmp(NOp::CmpI, NE, r, kint(0));
                }
                if (imm || big || !(ta & ty::Str) || !(tb & ty::Str) || noted(i_, note::Shape))
                    return kNo;
                ckType(asTag(a()), ty::Str);
                ckType(asTag(b()), ty::Str);
                return cmp(NOp::CmpI, op == Op::Lt ? LT : op == Op::Le ? LE : op == Op::Gt ? GT : GE,
                           make(NOp::StrOrder, ty::Int, asTag(a()), asTag(b())), kint(0));
            }
            const Cc ic = op == Op::Lt ? LT : op == Op::Le ? LE : op == Op::Gt ? GT : GE;
            const Cc fc = op == Op::Lt ? MI : op == Op::Le ? LS : op == Op::Gt ? GT : GE;
            const bool ints = !noted(i_, note::NotInt) && (within(ta, ty::Int | ty::Bool) || open(ta)) && (within(tb, ty::Int | ty::Bool) || open(tb)) &&
                              (within(ta, ty::Int | ty::Bool) || within(tb, ty::Int | ty::Bool));
            if (ints)
                return cmp(NOp::CmpI, ic, asI32(a()), asI32(b()));
            return cmp(NOp::CmpF, fc, asF64(a()), asF64(b()));
        }
        const bool strict = op == Op::StrictEq || op == Op::StrictNe;
        const std::uint16_t bits = ty::Undef | ty::Null | ty::Bool | ty::Obj | ty::Sym | ty::Hole | ty::Uninit | ty::Box;
        if (!strict) {
            // Against undefined or null: either.
            const std::uint16_t nil = ty::Undef | ty::Null;
            if (within(fa, nil) || within(fb, nil))
                return make(NOp::Nullish, ty::Bool, asTag(within(fa, nil) ? b() : a()));
        }
        if (within(fa, ty::Int) && within(fb, ty::Int))
            return cmp(NOp::CmpI, EQ, asI32(a()), asI32(b()));
        if (!strict && ((within(fa, ty::Int) && within(fb, ty::Bool)) || (within(fa, ty::Bool) && within(fb, ty::Int))))
            return cmp(NOp::CmpI, EQ, asI32(a()), asI32(b()));
        if (within(fa, ty::Num) && within(fb, ty::Num))
            return cmp(NOp::CmpF, EQ, asF64(a()), asF64(b()));
        // One that only its own bits are equal to (for `==`, both of the same such kind).
        if (strict && (within(fa, bits) || within(fb, bits)))
            return cmp(NOp::CmpT, EQ, asTag(a()), asTag(b()));
        if (!strict && ((within(fa, ty::Obj) && within(fb, ty::Obj)) || (within(fa, ty::Bool) && within(fb, ty::Bool))))
            return cmp(NOp::CmpT, EQ, asTag(a()), asTag(b()));
        if (!failed && within(ta, ty::Num) && within(tb, ty::Num)) {
            if (within(ta, ty::Int) && within(tb, ty::Int) && !noted(i_, note::NotInt))
                return cmp(NOp::CmpI, EQ, asI32(a(), false), asI32(b(), false));
            if (at(a()).type != ty::Bool && at(b()).type != ty::Bool)
                return cmp(NOp::CmpF, EQ, asF64(a()), asF64(b()));
        }
        if (strict || (within(fa, ty::Str) && within(fb, ty::Str)))
            return cmp(NOp::StrictEq, EQ, asTag(a()), asTag(b()));
        // `==` in place but for an object against a string, a number and the like, which runs its methods.
        if (!strict && !noted(i_, note::Shape))
            return cmp(NOp::LooseEq, EQ, asTag(a()), asTag(b()));
        return kNo;
    }

    // ---- properties ----
    /// Whether the read at `i_` has been made.
    /// Whether the code has had to leave for another shape at several places.
    bool shapeLessons()
    {
        if (shapeLessons_ < 0) {
            int n = 0;
            for (std::uint32_t i = 0; i < code.code.size() && i < notes.size(); ++i)
                n += (notes[i] & graph::note::Shape) != 0;
            shapeLessons_ = n >= 3;
        }
        return shapeLessons_ != 0;
    }
    int shapeLessons_ = -1;
    /// Whether the code has had to leave, with the note `what`, at another read of the variable that the read at `i_` reads: the
    /// same objects come here, and each place would teach it again, with a compile for each.
    bool failedBeside(std::uint8_t what)
    {
        if (!failedReads_) {
            failedReads_.emplace();
            for (std::uint32_t i = 0; i < code.code.size() && i < notes.size(); i = opt::nextOf(code, i))
                if ((notes[i] & (graph::note::Shape | graph::note::Miss)) && code.code[i].opcode() == Op::GetProp)
                    failedReads_->push_back(i);
        }
        return std::any_of(failedReads_->begin(), failedReads_->end(), [&](std::uint32_t i) {
            return i != i_ && code.code[i].b == code.code[i_].b && (notes[i] & what);
        });
    }
    std::optional<std::vector<std::uint32_t>> failedReads_;
    static constexpr std::int32_t kByGetter = -2;  ///< read by a getter that `constantOfGetter` follows
    /// Whether `v`, which `holder` has under the name `atom` and which is no function, is likely to stay. (The watch gives the
    /// holder a shape of its own: not an object of a class, which others of the class are read together with; but the module
    /// of an export is asked alone.)
    bool constantValue(const JSObject* holder, JSValue v, std::int32_t atom)
    {
        // (Null and undefined hold the place of what is to come.)
        if (v.isNullish() || (v.isCell() && !isObject(v) && !isString(v)))
            return false;
        if (holder->cls() != ObjClass::Function && const_cast<JSObject*>(holder)->proto(B.vm_) != B.vm_.protos.object && !(atom == kByGetter && isObject(v)))
            return false;
        return atom < 0 || !stores(std::uint32_t(atom));
    }
    /// How often the code stores under the name `atom`: 0, 1, or 2 for more.
    unsigned stores(std::uint32_t atom)
    {
        if (stored_.empty()) {
            stored_.assign(code.atoms.size(), 0);
            for (std::uint32_t i = 0; i < code.code.size(); i = opt::nextOf(code, i))
                if (std::uint8_t* const n = code.code[i].opcode() == Op::PutProp ? &stored_[code.code[i].b] : nullptr; n && *n < 2)
                    ++*n;
        }
        return stored_[atom];
    }
    std::vector<std::uint8_t> stored_;  ///< per name (made at the first question)
    /// The check that `idx` is in the typed array `o` of kind `kind`, and where its elements are. Of a known array both are
    /// constants while the epoch stands: what resizes or detaches a buffer moves it.
    Id inTyped(Id o, ElemKind kind, Id idx, bool put, Id* data)
    {
        const Id len = lengthTyped(o, kind, put, data);
        return make(graph::NOp::CkBound, 0, idx, len);
    }
    /// Whether the elements that `i` has read from a `Uint32Array` were int32s each time.
    bool smallWords(std::uint32_t i) const { return (F.wants[i] & graph::want::Exact) && !(prof(i) & 2) && !noted(i, graph::note::Overflow); }
    /// The element `idx` of a typed array with its elements at `data`; `in1`: the check that it has one. `small`: see `smallWords`.
    Id ldTyped(Id data, Id idx, ElemKind kind, Id in1, bool small = false)
    {
        using namespace graph;
        Node n;
        n.op = NOp::LdTyped;
        n.aux = std::uint32_t(kind);
        const bool flt = kind == ElemKind::Float32 || kind == ElemKind::Float64;
        n.rep = flt ? Rep::F64 : Rep::I32;
        n.type = flt ? ty::Num : ty::Int;
        n.flag = flt ? kFDirty : 0;
        n.in[0] = data;
        n.in[1] = idx;
        n.in[2] = in1;
        const Id v = put(n);
        return kind != ElemKind::Uint32 ? v : small ? make(NOp::NonNeg, ty::Int, v) : make(NOp::U2F, ty::Num, v);
    }
    /// The length of such an array, and where its elements are.
    Id lengthTyped(Id o, ElemKind kind, bool put, Id* data)
    {
        using namespace graph;
        if (const JSValue* const k = constant(o); k && isObject(*k) && asObject(*k)->cls() == ObjClass::TypedArray &&
                                                 !(put && asObject(*k)->h.cls != std::uint8_t(ObjClass::TypedArray))) {  // (one that may not be written)
            auto* const t = static_cast<JSTypedArray*>(asObject(*k));
            const BufferState* const b = isObject(t->buffer) ? static_cast<const BufferState*>(asObject(t->buffer)->rare()->ext) : nullptr;
            if (t->kind == kind && t->length && t->length <= 0x7FFFFFFF && t->data && !t->tracking && (!b || !b->resizable)) {
                B.holdValue(*k);
                B.vm_.restOnBytes(t);
                *data = make1(NOp::TyBase, 0, kNo, reinterpret_cast<std::uint64_t>(t->data), 0, ckEpoch());
                return kint(std::int32_t(t->length));
            }
        }
        const Id tok = make1(NOp::CkTyped, 0, o, 0, std::uint32_t(kind), ckCell(o));
        *data = make(NOp::LdTyData, 0, o, tok);
        return make(NOp::LdTyLen, ty::Int, o, tok);
    }
    /// What a known object has under a name (a static method, `Math.floor`, `Color.RED`), taken for a constant and watched. A
    /// write to any of the object ends the watch: one that holds more than functions gets no second one. `atom`: the place of
    /// `key` in the names of the code; -1 for none (`o[name]` of a name that is known), or `kByGetter`.
    bool constantRead(std::uint32_t of, const Key key, std::int32_t atom)
    {
        const JSValue* const k = constant(asTag(reg(of)));
        JSValue v;
        if (!k || !isObject(*k) || !constantOf(asObject(*k), key, atom, &v))
            return false;
        if (v.isCell())
            B.holdValue(v);
        def(konst(v));
        return true;
    }
    /// What the getter `f` gives when it only reads variables that stay and constants of objects in them (an export of a
    /// module: `() => (m.ns || spaceOf(m))[name]`). `depth`: how many getters down.
    bool constantOfGetter(JSFunction* f, JSValue* out, unsigned depth)
    {
        const CodeBlock* const c = (f->flags & JSFunction::kNative) ? nullptr : f->code;
        JSValue regs[8] = {};
        if (!c || (c->flags & (CodeBlock::kLazy | CodeBlock::kGenerator | CodeBlock::kAsync)) || c->code.empty() || c->code.size() > 24 || c->nregs > std::size(regs) || !c->handlers.empty())
            return false;
        for (std::uint32_t i = 0; i < c->code.size();) {
            const Ins& in = c->code[i];
            switch (in.opcode()) {
            case Op::Cache: case Op::CheckInit: break;  // (a variable that is not made yet was refused where it was read)
            case Op::JTrue: {
                const std::int64_t to = opt::jumpTarget(*c, i);
                if (!isObject(regs[in.a]) || to <= std::int64_t(i) || to >= std::int64_t(c->code.size()))
                    return false;
                i = std::uint32_t(to);
                continue;
            }
            case Op::GetUpval: {
                Box* const box = in.b < f->nUpvals() ? f->upvals()[in.b] : nullptr;
                if (!box || (box->h.aux & Box::kNotConstant) || (box->h.aux & Box::kWrites) == Box::kWrites || box->value.isUndefined() || box->value.isHole() || box->value.isUninit())
                    return false;
                B.vm_.watchBox(box);
                ckEpoch();
                regs[in.a] = box->value;
                break;
            }
            case Op::GetProp:
                if (!isObject(regs[in.b]) || !constantOf(asObject(regs[in.b]), c->atoms[in.c], kByGetter, &regs[in.a], depth))
                    return false;
                break;
            case Op::GetElem: {
                const JSValue k = regs[in.c];
                StringCell* const name = !isString(k) ? nullptr : asString(k)->interned ? asString(k) : B.vm_.ctx.findInterned(asString(k)->text());
                std::uint32_t place;
                if (!isObject(regs[in.b]) || !name || arrayIndexOf(asCell(name), &place) || !constantOf(asObject(regs[in.b]), asCell(name), kByGetter, &regs[in.a], depth))
                    return false;
                break;
            }
            case Op::Ret: *out = regs[in.a]; return out->bits != 0;  // (0: a parameter)
            default: return false;
            }
            i = opt::nextOf(*c, i);
        }
        return false;
    }
    /// The one way in which the read with the cache of instruction `i` of `c` has gone, or a `kind` of none.
    PolyEntry oneWay(const CodeBlock& c, std::uint32_t i) const
    {
        PolyEntry e{};
        e.kind = PolyEntry::Absent;
        const std::uint16_t id = i + 1 < c.code.size() && c.code[i + 1].opcode() == Op::Cache ? c.code[i + 1].a : kNoCache;
        if (id == kNoCache || id >= c.caches.size())
            return e;
        const InlineCache& ic = c.caches[id];
        const PolyCache* const pc = ic.pad && ic.pad <= c.poly.size() ? &c.poly[ic.pad - 1] : nullptr;
        if (ic.next || (ic.flags & (InlineCache::kPrimitive | InlineCache::kMegaSite)) || (ic.shape != 0) + (pc ? pc->n : 0) != 1)
            return e;
        if (pc && pc->n) {
            e = pc->e[0];
        } else {
            e.shape = ic.shape;
            e.index = ic.index;
            e.holder = ic.holder;
            e.validity = ic.validity;
            e.kind = ic.holder ? PolyEntry::ProtoData : PolyEntry::OwnData;
        }
        const Shape* const s = B.liveShape(e.shape);
        if (!s || s->isDictionary() || (e.holder && !(e.validity && e.validity->valid)))
            e.kind = PolyEntry::Absent;
        return e;
    }
    /// What the getter that `e` has found on a prototype reads on `o`, when it does nothing but read (`return this.reader.index`, where
    /// `index` may be such a getter too): the checks leave for the place of the first read, which then calls the getter. Without
    /// `out` it only looks whether that is so. `depth`: how many getters down.
    bool readByGetter(const PolyEntry& e, Id o, Id* out, unsigned depth)
    {
        using namespace graph;
        struct Reg
        {
            Id v = kNo;
            std::uint32_t shape = 0;  ///< the one it was checked to have
            JSValue k = JSValue::hole();
        };
        VM& vm = B.vm_;
        if (e.kind != PolyEntry::ProtoAccessor || depth > 3)
            return false;
        const auto getterOf = [&](const PolyEntry& x) -> JSFunction* {
            const JSValue pair = *x.holder->slotAt(x.index);
            const JSValue g = pair.isCell() && !isObject(pair) && isVmCell(pair.asCell()) && kindOf(pair.asCell()) == Kind::GetterSetter
                                  ? reinterpret_cast<const GetterSetter*>(pair.asCell())->getter
                                  : JSValue::undefined();
            JSFunction* const f = isFunction(g) ? static_cast<JSFunction*>(asObject(g)) : nullptr;
            return !f || (f->flags & JSFunction::kNative) || otherRealm(vm, f) || !B.liveShape(x.shape)->proto ? nullptr : f;
        };
        JSFunction* const f = getterOf(e);
        const CodeBlock* const c = f ? f->code : nullptr;
        Reg regs[24];
        if (!c || (c->flags & (CodeBlock::kLazy | CodeBlock::kGenerator | CodeBlock::kAsync)) || c->code.empty() || c->code.size() > 64 ||
            c->nregs > std::size(regs) || !c->handlers.empty() || (!out && !vm.watchMethod(B.liveShape(e.shape)->proto, e.holder)))
            return false;
        if (out) {
            ckEpoch();
            ckShape(o, e.shape);
        }
        regs[0] = {o, e.shape, JSValue::hole()};
        const auto known = [&](JSValue v) { return Reg{out ? konst(v) : 0, 0, v}; };
        for (std::uint32_t i = 0; i < c->code.size();) {
            const Ins& in = c->code[i];
            switch (in.opcode()) {
            case Op::Cache: case Op::Nop: break;
            case Op::Mov: regs[in.a] = regs[in.b]; break;
            case Op::LoadUndef: regs[in.a] = known(JSValue::undefined()); break;
            case Op::LoadUninit: regs[in.a] = Reg{}; break;
            case Op::LoadNull: regs[in.a] = known(JSValue::null()); break;
            case Op::LoadTrue: case Op::LoadFalse: regs[in.a] = known(JSValue::boolean(in.opcode() == Op::LoadTrue)); break;
            case Op::LoadInt: regs[in.a] = known(JSValue::int32(in.imm())); break;
            case Op::Jmp: {
                const std::int64_t to = opt::jumpTarget(*c, i);
                if (to <= std::int64_t(i) || to >= std::int64_t(c->code.size()))
                    return false;
                i = std::uint32_t(to);
                continue;
            }
            case Op::JNotGetter: {
                // (Its body is in place: the test of it.)
                const PolyEntry x = oneWay(*c, i);
                Reg& r = regs[in.a];
                if (r.v == kNo || (r.shape && r.shape != x.shape) || x.kind != PolyEntry::ProtoAccessor)
                    return false;
                const JSFunction* const g = getterOf(x);
                if (!g || toJSValue(g).bits != c->consts[in.b].bits || (!out && !vm.watchMethod(B.liveShape(x.shape)->proto, x.holder)))
                    return false;
                r.shape = x.shape;
                if (out)
                    ckShape(r.v, r.shape);
                break;
            }
            case Op::GetUpval: {
                // The name of a private field.
                Box* const box = in.b < f->nUpvals() ? f->upvals()[in.b] : nullptr;
                if (!box || !isSymbol(box->value) || (box->h.aux & Box::kNotConstant) || (box->h.aux & Box::kWrites) == Box::kWrites)
                    return false;
                vm.watchBox(box);
                regs[in.a] = known(box->value);
                break;
            }
            case Op::GetProp: case Op::GetElem: {
                Reg r = regs[in.b];
                const bool elem = in.opcode() == Op::GetElem;
                if (r.v == kNo || (elem && (!isSymbol(regs[in.c].k) || !r.shape)))
                    return false;
                const Key key = elem ? static_cast<Key>(regs[in.c].k.asCell()) : c->atoms[in.c];
                std::uint8_t attrs = 0;
                PolyEntry x = elem ? PolyEntry{} : oneWay(*c, i);
                if (r.shape) {
                    if (const std::int32_t at = const_cast<Shape*>(B.liveShape(r.shape))->indexOf(key, &attrs); at >= 0) {
                        x.kind = PolyEntry::OwnData;
                        x.shape = r.shape;
                        x.index = std::uint32_t(at);
                    } else if (elem || x.shape != r.shape) {
                        return false;
                    }
                }
                if ((attrs & attr::kAccessor) || (x.kind != PolyEntry::OwnData && x.kind != PolyEntry::ProtoAccessor))
                    return false;
                Reg& to = regs[in.a];
                to = Reg{0, 0, JSValue::hole()};
                if (x.kind == PolyEntry::ProtoAccessor) {
                    if (!readByGetter(x, r.v, out ? &to.v : nullptr, depth + 1))
                        return false;
                } else if (out) {
                    to.v = ldSlot(r.v, x.shape, x.index, B.liveShape(x.shape)->aux, ckShape(r.v, x.shape));
                }
                break;
            }
            case Op::Ret:
                if (regs[in.a].v == kNo)
                    return false;
                if (out)
                    *out = regs[in.a].v;
                return true;
            default: return false;
            }
            i = opt::nextOf(*c, i);
        }
        return false;
    }
    /// See `constantRead`: what `o` has under `key`, now watched.
    bool constantOf(JSObject* const o, const Key key, std::int32_t atom, JSValue* out, unsigned depth = 0)
    {
        if (keptSlot(o, key, true, out))
            return true;
        if (watchedRead(o, key, atom, out, depth))
            return true;
        return keptSlot(o, key, false, out);
    }
    /// What `o` has itself under `key`, when no object of its shape got another value there (`VM::constantSlot`). `free`: only
    /// where that needs no check of the shape. (Not of a function or a prototype: another read, `new` or `instanceof` puts a watch
    /// on it, and it gets shapes of its own.)
    bool keptSlot(JSObject* const o, const Key key, bool free, JSValue* out)
    {
        VM& vm = B.vm_;
        const ObjClass c = o->cls();
        if ((c != ObjClass::Plain && c != ObjClass::Function) || o == vm.global || cellKind(key) != detail::CellKind::String || o->isDictionary(vm) ||
            (c == ObjClass::Function && (static_cast<JSFunction*>(o)->flags & JSFunction::kLazyProps)) || (o->rare() && o->rare()->watched))
            return false;
        std::uint8_t attrs = 0;
        const std::int32_t at = o->shapeOf(vm)->indexOf(key, &attrs);
        if (at < 0 || (attrs & attr::kAccessor))
            return false;
        const JSValue v = *o->slotAt(std::uint32_t(at));
        // (Null and undefined hold the place of what is to come.)
        if (v.isNullish() || (v.isCell() && !isObject(v) && !isString(v)))
            return false;
        bool stays = false;
        if ((free ? c == ObjClass::Function || (o->h.flags & cellflags::kIsProto) || !o->shapeOf(vm)->transitions.empty() : noted(i_, graph::note::Shape)) || !vm.constantSlot(o, std::uint32_t(at), &stays))
            return false;
        ckEpoch();
        if (!stays) {
            B.holdValue(toJSValue(o));
            ckShape(konst(toJSValue(o)), o->h.shape);
        }
        *out = v;
        return true;
    }
    /// What `o` has or inherits under `key`, with a watch on it and on all objects up to the one that has it.
    bool watchedRead(JSObject* const o, const Key key, std::int32_t atom, JSValue* out, unsigned depth)
    {
        VM& vm = B.vm_;
        JSObject* holder = o;
        JSValue f;
        for (; holder; holder = holder->proto(vm)) {
            const ObjClass c = holder->cls();
            if ((c != ObjClass::Plain && c != ObjClass::Function) || holder == vm.global ||
                (c == ObjClass::Function && (static_cast<JSFunction*>(holder)->flags & JSFunction::kLazyProps)))
                return false;
            std::uint8_t attrs = 0;
            if (const JSValue* slot = holder->findOwn(vm, key, &attrs)) {
                if (holder == o && !(attrs & (attr::kAccessor | attr::kWritable | attr::kConfigurable))) {
                    *out = *slot;  // (`Symbol.iterator`: it never changes.)
                    return true;
                }
                if ((attrs & attr::kAccessor) && depth < 4 && !(holder->rare() && holder->rare()->watchBroken)) {
                    const JSValue getter = reinterpret_cast<const GetterSetter*>(slot->asCell())->getter;
                    if (!isFunction(getter) || !constantOfGetter(static_cast<JSFunction*>(asObject(getter)), out, depth + 1) || !vm.watchMethod(o, holder))
                        return false;
                    ckEpoch();
                    return true;
                }
                if ((attrs & attr::kAccessor) || (!isFunction(*slot) && !constantValue(holder, *slot, atom)))
                    return false;
                f = *slot;
                break;
            }
        }
        if (!holder)
            return false;
        for (JSObject* p = o;; p = p->proto(vm)) {
            if (p->rare() && p->rare()->watchBroken) {
                bool table = isFunction(f);
                if (!p->rare()->watched)
                    p->forEachOwn(vm, [&](Key, std::uint8_t attrs, JSValue v) {
                        table = table && ((attrs & attr::kAccessor) || !(attrs & attr::kWritable) || isFunction(v));
                    });
                if (!table)
                    return false;
            }
            if (p == holder)
                break;
        }
        const std::uint32_t at = holder->indexOfSlot(holder->findOwn(vm, key));
        if (!vm.watchMethod(o, holder) || (!isFunction(f) && !vm.watchField(holder, at)))
            return false;
        ckEpoch();
        *out = f;
        return true;
    }
    /// What `o` reads by the megamorphic table: under `name`, or (0) under the key `k`.
    Id readTable(Id o, Id k, Id tok, std::uint64_t name)
    {
        using namespace graph;
        const Id v = make(NOp::LdPoly, ty::Any & ~(ty::Hole | ty::Uninit | ty::Box), o, k, tok);
        const auto none = std::find_if(G.gets.begin(), G.gets.end(), [](const List<GetEntry>& e) { return e.empty(); });
        at(v).aux = std::uint32_t(none - G.gets.begin());
        if (none == G.gets.end())
            G.gets.emplace_back();
        at(v).flag |= kFTable | kFMega;
        at(v).imm = name;
        return v;
    }
    /// Whether the table can hold what a place with the cache `ic` reads: no getter that runs.
    bool tableAnswers(const InlineCache& ic) const
    {
        for (std::uint8_t k = 0; ic.pad && k < code.poly[ic.pad - 1].n; ++k) {
            const PolyEntry& e = code.poly[ic.pad - 1].e[k];
            Key name;
            JSValue value;
            if (e.kind == PolyEntry::OwnAccessor ||
                (e.kind == PolyEntry::ProtoAccessor && (!B.liveShape(e.shape) || !e.validity || !e.validity->valid || !plainGetter(B.vm_, *e.holder->slotAt(e.index), &name, &value))))
                return false;
        }
        return true;
    }
    bool metData(std::uint16_t id) const
    {
        const InlineCache* const ic = id == kNoCache ? nullptr : &code.caches[id];
        if (!ic || ic->next || code.atoms[code.code[i_].c] == B.vm_.atoms.length)
            return false;
        const PolyCache* const pc = ic->pad ? &code.poly[ic->pad - 1] : nullptr;
        return (ic->shape || (pc && pc->n)) && (!pc || std::all_of(pc->e, pc->e + pc->n, [](const PolyEntry& e) {
                   return e.kind == PolyEntry::OwnData || e.kind == PolyEntry::ProtoData || e.kind == PolyEntry::Absent;
               }));
    }
    bool getProp()
    {
        using namespace graph;
        const Ins& in = code.code[i_];
        if (i_ == counted_) {
            def(reg(in.b));
            return true;
        }
        if (manyLengths(i_)) {
            const Id v = readTable(asTag(reg(in.b)), kNo, kNo, reinterpret_cast<std::uint64_t>(code.atoms[in.c]));
            at(v).cond = kLengths;
            def(v);
            return true;
        }
        if (B.ssaLengthSite(i_))
            return length();
        if (constantRead(in.b, code.atoms[in.c], std::int32_t(in.c)))
            return true;
        if (const Shape* const s = B.liveShape(shapeMade(in.b)); s && !s->isDictionary()) {
            std::uint8_t attrs = 0;
            const std::int32_t index = const_cast<Shape*>(s)->indexOf(code.atoms[in.c], &attrs);
            if (index >= 0 && !(attrs & attr::kAccessor)) {
                const Id o = asTag(reg(in.b));
                def(ldSlot(o, s->id, std::uint32_t(index), s->aux, ckShape(o, s->id)));
                return true;
            }
        }
        std::uint64_t bits = 0;
        std::vector<Baseline::ReadEntry> es = B.ssaReadEntries(i_);
        if (es.empty() && stringMethod())
            return true;
        const std::uint16_t id = code.code[i_ + 1].opcode() == Op::Cache ? code.code[i_ + 1].a : kNoCache;
        // Numbers come here too: the table, by a call. (All reads of a value that was one where the code left: they do not leave
        // for it one after another.)
        if (id != kNoCache && (code.caches[id].flags & InlineCache::kPrimitive) && !noted(i_, note::Miss) && B.megaTable() &&
            (noted(i_, note::Shape) || std::find(primitives_.begin(), primitives_.end(), reg(in.b)) != primitives_.end())) {
            primitives_.push_back(reg(in.b));
            const Id v = readTable(asTag(reg(in.b)), kNo, kNo, reinterpret_cast<std::uint64_t>(code.atoms[in.c]));
            at(v).cond = kAnyValue;
            def(v);
            return true;
        }
        const Id o = asTag(reg(in.b));
        if (!(at(o).type & ty::Cell))
            return false;
        if (es.empty() && !noted(i_, note::Shape) && !failedBeside(note::Shape))
            if (const PolyEntry e = oneWay(code, i_); readByGetter(e, o, nullptr, 0)) {
                Id v = kNo;
                if (readByGetter(e, o, &v, 0)) {
                    def(v);
                    return true;
                }
            }
        const bool mega = id != kNoCache && (code.caches[id].flags & InlineCache::kMegaSite) && B.megaTable();
        if (mega && noted(i_, note::Miss))
            return false;  // (the table could not say either)
        es.erase(std::remove_if(es.begin(), es.end(), [&](const Baseline::ReadEntry& e) { return !B.liveShape(e.shape); }), es.end());
        if (es.empty()) {
            // (Not a place of many shapes, but one whose shapes are gone or whose prototypes have changed: data properties alone.)
            if (mega ? !tableAnswers(code.caches[id]) : !B.megaTable() || noted(i_, note::Miss) || !metData(id))
                return false;
            def(readTable(o, kNo, ckType(o, ty::Cell), reinterpret_cast<std::uint64_t>(code.atoms[in.c])));
            return true;
        }
        // Where checks of shapes go on failing, a read of one shape that failed takes others too.
        if (es.size() == 1 && !mega && !(((noted(i_, note::Shape) && shapeLessons()) || failedBeside(note::Shape)) && !es[0].view && !es[0].absent && !es[0].watched && !B.ssaMethodConst(i_, &bits))) {
            const Baseline::ReadEntry& e = es[0];
            const std::uint32_t aux = B.liveShape(e.shape)->aux;
            if (e.view) {
                if (noted(i_, note::Shape))
                    return false;
                if (e.validity)
                    ckValid(e.validity);
                B.vm_.restOnChain(B.liveShape(e.shape)->proto);
                ckEpoch();
                const Id tok = ckShape(o, e.shape);
                if (e.view == 1) {
                    const Id len = make(NOp::LdViewLen, ty::Int, o, make(NOp::CkView, 0, o, tok));
                    at(len).aux = 1;
                    def(len);
                    return true;
                }
                if (e.view == 8) {
                    def(callC(ty::Obj, reinterpret_cast<std::uint64_t>(&graphBufferOf), {CCallee::kVm, 0}, o));
                    return true;
                }
                if ((e.view == 5 || e.view == 6) && tableLayout().ok && !noted(i_, note::Miss)) {
                    def(make1(NOp::TabSize, ty::Int, o, 0, std::uint32_t(e.view == 5 ? ObjClass::Map : ObjClass::Set), tok));
                    return true;
                }
                std::uint64_t fn = 0;
                switch (e.view) {
                case 2: fn = reinterpret_cast<std::uint64_t>(&graphViewGet<2>); break;
                case 3: fn = reinterpret_cast<std::uint64_t>(&graphViewGet<3>); break;
                case 4: fn = reinterpret_cast<std::uint64_t>(&graphViewGet<4>); break;
                case 5: fn = reinterpret_cast<std::uint64_t>(&graphViewGet<5>); break;
                case 6: fn = reinterpret_cast<std::uint64_t>(&graphViewGet<6>); break;
                default: fn = reinterpret_cast<std::uint64_t>(&graphViewGet<7>); break;
                }
                def(callC(ty::Num, fn, {CCallee::kVm, 0}, o));
                return true;
            }
            if (e.absent) {
                if (e.validity)
                    ckValid(e.validity);
                ckShape(o, e.shape);
                def(konst(JSValue::undefined()));
                return true;
            }
            if (B.ssaMethodConst(i_, &bits)) {
                ckEpoch();
                ckShape(o, e.shape);
                def(konst(JSValue::raw(bits)));
                return true;
            }
            const Id tok = ckShape(o, e.shape);
            if (e.watched)
                ckEpoch();
            if (!e.holder) {
                def(ldSlot(o, e.shape, e.index, aux, tok));
                return true;
            }
            const Id ok = ckValid(e.validity);
            B.holdValue(toJSValue(e.holder));
            def(ldSlot(konst(toJSValue(e.holder)), 0, e.index, e.holder->h.aux, ok));
            return true;
        }
        for (const Baseline::ReadEntry& e : es)
            if (e.view)
                return false;
        // One function whatever the shape.
        const bool one = !mega && !cacheFull(i_) && B.ssaMethodConst(i_, &bits);
        bool watched = one;
        for (Baseline::ReadEntry& e : es) {
            if (!one && e.holder && !e.absent) {
                // A function on a prototype is a constant like a method of one shape.
                const JSValue f = *e.holder->slotAt(e.index);
                if (isFunction(f) && B.vm_.watchMethod(B.liveShape(e.shape)->proto, e.holder)) {
                    B.holdValue(f);
                    e.constant = f.bits;
                    e.validity = nullptr;
                    watched = true;
                }
            }
            watched = watched || e.watched;
            if (e.validity && !one)
                B.hold(e.validity);
            if (e.holder && !one)
                B.holdValue(toJSValue(e.holder));
        }
        if (watched)
            ckEpoch();
        if (one) {
            ckShapes(o, es);
            def(konst(JSValue::raw(bits)));
            return true;
        }
        graph::List<GetEntry> gets;
        for (const Baseline::ReadEntry& e : es) {
            GetEntry t{e.shape, e.index, e.holder ? e.holder->h.aux : B.liveShape(e.shape)->aux,
                       e.holder ? toJSValue(e.holder).bits : 0, e.validity, e.absent ? JSValue::undefined().bits : e.constant, 0};
            if (e.constant && !e.absent)
                if (const CodeBlock* c = static_cast<JSFunction*>(asObject(JSValue::raw(e.constant)))->code)
                    t.code = c->rootUid;
            if (std::none_of(gets.begin(), gets.end(), [&](const GetEntry& x) { return x.shape == t.shape; }))
                gets.push_back(t);
        }
        const bool others = noted(i_, note::Miss) || cacheFull(i_) || failedBeside(note::Miss);
        // Objects of one class, some of which have gained more: one place for all.
        const GetEntry& a = gets[0];
        if (gets.size() > 1 && !others && std::all_of(gets.begin(), gets.end(), [&](const GetEntry& e) {
                return !e.constant && !e.holder && !e.valid && e.index == a.index && (e.index < e.aux ? a.index < a.aux : e.aux == a.aux);
            })) {
            def(ldSlot(o, 0, a.index, a.aux, ckShapes(o, gets)));
            return true;
        }
        // Objects made before their class had grown are taken to be gone.
        if (graph::List<GetEntry> now = gets; !others && dropOutgrown(now)) {
            const Id tok = ckShapes(o, now);
            if (const GetEntry& e = now[0]; now.size() == 1 && !e.valid && !e.holder) {
                def(e.constant ? konst(JSValue::raw(e.constant)) : ldSlot(o, e.shape, e.index, e.aux, tok));
                return true;
            }
            gets = std::move(now);
        }
        const Id v = make(NOp::LdPoly, ty::Any & ~(ty::Hole | ty::Uninit | ty::Box), o, ckType(o, ty::Cell));
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
        if (std::getenv("GRAPH_GETS")) {
            auto text = [](Key k) { return k && cellKind(k) == script::detail::CellKind::String ? toUtf8(asStringCell(k)->text()) : std::string("$"); };
            std::fprintf(stderr, "GET %s@%u .%s:", mapName(&code).c_str(), i_, text(code.atoms[in.c]).c_str());
            for (const GetEntry& e : gets) {
                const Shape* sh = B.liveShape(e.shape);
                std::string keys;
                for (const Shape* q = sh; q && q->count; q = q->parent)
                    keys = text(q->key) + "," + keys;
                std::fprintf(stderr, " [%x i%u a%u fl%x root%x proto%p {%s}%s]", e.shape, e.index, e.aux, sh->flags, sh->root->id, (void*)sh->proto, keys.c_str(), e.holder ? " H" : e.constant ? " K" : "");
            }
            std::fprintf(stderr, "\n");
        }
#endif
        const auto same = std::find(G.gets.begin(), G.gets.end(), gets);
        at(v).aux = std::uint32_t(same - G.gets.begin());
        if (same == G.gets.end())
            G.gets.push_back(std::move(gets));
        if ((mega || others || noted(i_, note::Shape) || failedBeside(note::Shape)) && B.megaTable()) {
            at(v).flag |= mega ? kFTable | kFMega : kFTable;
            at(v).imm = reinterpret_cast<std::uint64_t>(code.atoms[in.c]);
        }
        def(v);
        return true;
    }
    /// A method of a string, a number: what the prototype itself has.
    bool stringMethod()
    {
        using namespace graph;
        const Ins& in = code.code[i_];
        const std::int32_t index = B.ssaStringProtoIndex(i_);
        if (index < 0)
            return false;
        JSObject* sp = B.ssaPrimitiveProto(i_);
        B.holdValue(toJSValue(sp));
        const Id o = asTag(reg(in.b));
        const std::uint16_t want = sp == B.vm_.protos.string ? ty::Str : ty::Num;
        if (!(at(o).type & want))
            return false;
        ckType(o, want);
        const JSValue method = *sp->slotAt(std::uint32_t(index));
        if (sp->rare() && sp->rare()->watched && sp->rare()->ownShapes && isFunction(method) && B.vm_.noteFields(sp, false)) {
            B.holdValue(method);
            B.vm_.restOnChain(sp);
            ckEpoch();
            def(konst(method));
            return true;
        }
        const Id p = konst(toJSValue(sp));
        const Id tok = ckShape(p, sp->h.shape);
        const Id f = ldSlot(p, sp->h.shape, std::uint32_t(index), sp->h.aux, tok);
        // (The function it holds: a store of another one leaves the shape.)
        const JSValue held = *sp->slotAt(std::uint32_t(index));
        B.holdValue(held);
        ckBits(f, held.bits);
        def(konst(held));
        return true;
    }
    bool isStrBase(Id fv) const { return std::find(strBase_.begin(), strBase_.end(), F.real(fv)) != strBase_.end(); }
    bool length()
    {
        using namespace graph;
        const Ins& in = code.code[i_];
        if (noted(i_, note::Miss))
            return false;
        const Id o = asTag(reg(in.b));
        std::uint8_t met = baseKinds_[F.real(name_[in.b])];
        if (!met && at(o).bc < code.code.size() && code.code[at(o).bc].opcode() == Op::GetProp)
            // (What element sites say of another read of the property.)
            if (const auto it = propKinds_.find(code.code[at(o).bc].c); it != propKinds_.end())
                met = it->second;
        const std::uint8_t plain = elemprof::kArray | elemprof::kIntArray | elemprof::kNumArray;
        const bool failed = noted(i_, note::Shape) || failedBeside(note::Shape);
        if (ElemKind kind; !failed && oneTyped(met, &kind)) {
            // Typed arrays of one kind: what their elements' reads ask too, of the shape of those with the `length` made.
            VM& vm = B.vm_;
            JSObject* const p = vm.protos.typedArrays[std::size_t(kind)];
            if (p && (vm.typedLengthKnown(p) || (vm.typedLengthSlow(p) && vm.typedLengthKnown(p)))) {
                vm.restOnChain(p);
                ckEpoch();
                ckShape(o, vm.rootShapeFor(p, 0)->id);
                def(make(NOp::LdTyLen, ty::Int, o, make1(NOp::CkTyped, 0, o, 0, std::uint32_t(kind), ckCell(o))));
                return true;
            }
        }
        if (failed || (met & ~plain & ~elemprof::kOther)) {
            // Typed arrays too, those whose prototype has the `length` made.
            VM& vm = B.vm_;
            std::uint32_t shapes[2] = {0, 0};
            for (int k = 0; k < 2; ++k)
                if (vm.typedLengthKnown(vm.typedLengthProto[k])) {
                    shapes[shapes[0] ? 1 : 0] = vm.rootShapeFor(vm.typedLengthProto[k], 0)->id;
                    vm.restOnChain(vm.typedLengthProto[k]);
                }
            if (!shapes[0] && (met & ~plain & ~elemprof::kOther))
                return false;
            if (shapes[0])
                ckEpoch();
            const Id v = make(NOp::LdLenAny, ty::Int, o, ckType(o, ty::Cell));
            at(v).cond = 1;  // (the second try)
            at(v).aux = shapes[0];
            at(v).imm = shapes[1];
            def(v);
            return true;
        }
        if (within(at(o).type, ty::Str) || within(think(in.b), ty::Str) || isStrBase(name_[in.b])) {
            const Id s = ckType(o, ty::Str);
            def(make(NOp::LdStrLen, ty::Int, o, s));
            return true;
        }
        // (Where a string comes one way and a list the other, what element sites say of the lists is half of it.)
        const std::uint16_t both = ty::Str | ty::Obj;
        const std::uint8_t kinds = think(in.b) == both ? 0 : met;
        ObjClass cls = ObjClass::Array;
        if (kinds == elemprof::kArray || kinds == elemprof::kIntArray || kinds == elemprof::kNumArray) {
            cls = kinds == elemprof::kArray ? ObjClass::Array : kinds == elemprof::kIntArray ? ObjClass::IntArray : ObjClass::NumArray;
            const Id tok = ckCls(o, cls);
            const Id len = make(NOp::LdLen, ty::Int, o, tok);
            // (A length past int32 leaves; a sparse array is of another class.)
            def(make(NOp::NonNeg, ty::Int, len));
            return true;
        }
        def(make(NOp::LdLenAny, ty::Int, o, ckType(o, ty::Cell)));
        return true;
    }
    /// `this.a = x; this.b = 0; ...` where the first adds its name to objects of several shapes, `es`: one step for all the names,
    /// up to the first instruction that does more than load a constant (`graph::PutRun`).
    bool putRun(Id o, const graph::List<graph::PutEntry>& es)
    {
        using namespace graph;
        const std::uint32_t base = code.code[i_].a, end = F.blocks[b_].end;
        if (es.empty() || i_ <= noRun_ || std::any_of(es.begin(), es.end(), [](const PutEntry& e) { return !e.next; }))
            return false;
        std::vector<Key> names;
        std::uint32_t last = i_;
        for (std::uint32_t i = i_; i < end && names.size() < 64; i = opt::nextOf(code, i)) {
            const Ins& in = code.code[i];
            const Op op = in.opcode();
            if (op == Op::PutProp && in.a == base) {
                const Key key = code.atoms[in.b];
                if (key == B.vm_.atoms.length || key == B.vm_.atoms.symHasInstance || std::find(names.begin(), names.end(), key) != names.end())
                    break;
                names.push_back(key);
                last = i;
            } else if (!((op == Op::Mov || op == Op::LoadK || op == Op::LoadInt || op == Op::LoadUndef || op == Op::LoadNull || op == Op::LoadTrue || op == Op::LoadFalse) &&
                         in.a != base)) {
                break;
            }
        }
        if (names.size() < 2)
            return false;
        if (noted(i_, note::Other)) {
            // Objects of other shapes came, and will for the names behind this one too.
            noRun_ = last;
            return false;
        }
        // Those of the shapes the place knows that go the whole way.
        List<PutEntry> all;
        for (PutEntry e : es) {
            const Shape* s = B.liveShape(e.shape);
            if (!e.next || e.index != es[0].index || e.index + names.size() > e.aux)
                continue;
            for (std::size_t k = 0; k < names.size() && s; ++k)
                s = s->findTransition(names[k], attr::kDefault);
            if (s) {
                e.next = s->id;
                all.push_back(e);
            }
        }
        if (all.empty())
            return false;
        auto run = std::make_unique<PutRun>();
        run->key = asCell(B.vm_.ctx.newString(u"stores that give an object several names"));  // (too long for an atom: a cell of its own)
        B.holdValue(JSValue::cell(run->key));
        run->first = es[0].index;
        run->names = std::move(names);
        const Id v = make(NOp::StPoly, 0, o, asTag(reg(code.code[i_].c)), ckType(o, ty::Cell));
        at(v).aux = std::uint32_t(G.puts.size());
        at(v).cond = 1;
        at(v).flag = es.size() > 4 ? kFRun | kFMega : kFRun;
        at(v).imm = reinterpret_cast<std::uint64_t>(run.get());
        at(v).state = here();
        runNext_ = opt::nextOf(code, i_);
        runLast_ = last;
        runSlot_ = run->first + 1;
        G.puts.push_back(std::move(all));
        G.runs.push_back(std::move(run));
        return true;
    }
    std::uint32_t runNext_ = 1, runLast_ = 0;  ///< the instructions whose stores the last run has made plain ones
    std::uint32_t runSlot_ = 0;                ///< the slot of the next of them
    std::uint32_t noRun_ = 0;                  ///< up to this instruction no run begins
    /// A store that has met several shapes, some of which gain the property.
    /// The shape an object made here has by what this code has stored in it, as far as that is followed (0: no such object). It is a
    /// guess, better than what the place has met, which other callers of an inherited constructor share: it is checked.
    std::uint32_t shapeMade(unsigned r) const
    {
        // (A store has met other shapes where its function ran on its own: `putMade` leaves with a note of its own.)
        const Op op = code.code[i_].opcode();
        if (noted(i_, op == Op::PutProp || op == Op::InitProp ? graph::note::Other : graph::note::Shape) || made_.empty() || name_[r] == kNo)
            return 0;
        const std::uint32_t s = madeAs(name_[r], nullptr);
        return s == kNo ? 0 : s;
    }
    struct Joined { Id v; const Joined* outer; unsigned deep; };
    /// (Where ways meet, all that come are to be of one shape. kNo: only what is being looked at already, around a loop.)
    std::uint32_t madeAs(Id v, const Joined* in) const
    {
        v = F.real(v);
        for (const Joined* j = in; j; j = j->outer)
            if (j->v == v)
                return kNo;
        for (std::size_t k = made_.size(); k-- > 0;)
            if (made_[k].first == v)
                return made_[k].second;
        if (F.vals[v].kind != graph::FVal::Phi || (in && in->deep >= 3))
            return 0;
        const Joined here{v, in, in ? in->deep + 1 : 1};
        std::uint32_t all = kNo;
        for (Id x : F.in(v))
            if (const std::uint32_t s = x == kNo ? kNo : madeAs(x, &here); s != kNo) {
                if (!s || (all != kNo && all != s))
                    return 0;
                all = s;
            }
        return all;
    }
    graph::List<std::pair<Id, std::uint32_t>> made_;  ///< the front's values, with their shapes
    void madeNow(unsigned r, std::uint32_t shape)
    {
        if (name_[r] != kNo)
            made_.push_back({F.real(name_[r]), shape});
    }
    /// What the instruction makes is what register `r` holds.
    void defAs(unsigned r)
    {
        if (const std::uint32_t s = shapeMade(r))
            made_.push_back({F.real(defAt_), s});
        def(reg(r));
    }
    /// `C.prototype.isC = true`, as each constructor of a C may say it: a store of the constant that a known object holds, which is
    /// watched, does nothing while the object keeps its shape.
    bool putSame(Id o)
    {
        const Ins& in = code.code[i_];
        const JSValue *const to = constant(o), *const v = constant(reg(in.c));
        if (in.opcode() != Op::PutProp || !to || !v || !isObject(*to) || v->isCell() || noted(i_, graph::note::Shape))
            return false;
        const JSValue holder = *to;
        JSObject* const p = asObject(holder);
        // (Not when the code gives it another value too, which would end the watch, and with it the code.)
        if (p->cls() != ObjClass::Plain || !p->isProto() || p->isDictionary(B.vm_) || (p->rare() && p->rare()->watchBroken) || stores(in.b) > 1)
            return false;
        std::uint8_t attrs = 0;
        const JSValue* const slot = p->findOwn(B.vm_, code.atoms[in.b], &attrs);
        if (!slot || *slot != *v || !(attrs & attr::kWritable) || (attrs & attr::kAccessor))
            return false;
        const std::uint32_t at = p->indexOfSlot(slot);
        if (!B.vm_.watchMethod(p, p) || !B.vm_.watchField(p, at))
            return false;
        B.holdValue(holder);
        ckEpoch();
        ckShape(o, p->h.shape);
        return true;
    }
    /// `o.name = v` of an object made here, or a field it gets: over a property it has, or as the one its shape has been seen to gain.
    bool putMade(Id o)
    {
        using namespace graph;
        const Ins& in = code.code[i_];
        Shape* const s = const_cast<Shape*>(B.liveShape(shapeMade(in.a)));
        const bool init = in.opcode() == Op::InitProp;
        if (!s || s->isDictionary() || (!init && in.opcode() != Op::PutProp))
            return false;
        const Key key = code.atoms[in.b];
        std::uint8_t attrs = 0;
        const std::int32_t index = s->indexOf(key, &attrs);
        const Shape* next = nullptr;
        if (index < 0) {
            next = s->findTransition(key, attr::kDefault);
            if (!next || !B.liveShape(next->id) || s->count >= s->aux)
                return false;
            // No prototype has a say in it.
            for (JSObject* p = init ? nullptr : s->proto; p; p = p->proto(B.vm_))
                if (p->cls() != ObjClass::Plain || p->findOwn(B.vm_, key))
                    return false;
        } else if (init ? attrs != attr::kDefault : !(attrs & attr::kWritable) || (attrs & attr::kAccessor)) {
            return false;
        } else {
            B.vm_.slotReplaced(s, std::uint32_t(index));
        }
        const Id tok = ckShape(o, s->id);
        at(tok).flag |= kFFirst;  // (`note::Other`)
        if (next) {
            if (s->proto && !init)
                ckValid(B.vm_.validityOf(s->proto));
            if (!init || definesField(code, i_))
                make1(NOp::CkFlags, 0, o, 0, cellflags::kIsProto | cellflags::kNotExtensible, tok);
        }
        const Id v = make(next ? NOp::StAdd : NOp::StSlot, 0, o, asTag(reg(in.c)), tok);
        if (next) {
            at(v).imm = std::uint64_t(s->id) << 32 | s->count;
            at(v).aux = next->id;
            madeNow(in.a, next->id);
            return true;
        }
        const Id out = std::uint32_t(index) >= s->aux ? ldOut(o, tok, v) : kNo;
        at(v).in[3] = out;
        at(v).imm = std::uint64_t(s->id) << 32 | std::uint32_t(index);
        at(v).aux = s->aux;
        return true;
    }
    bool putPoly(Id o)
    {
        using namespace graph;
        const std::uint16_t id = code.code[i_ + 1].opcode() == Op::Cache ? code.code[i_ + 1].a : kNoCache;
        if (code.code[i_].opcode() != Op::PutProp || id == kNoCache || noted(i_, note::Miss))
            return false;
        const InlineCache& ic = code.caches[id];
        if (ic.pad > code.poly.size() || ic.shape == 0 || ic.holder)
            return false;
        const Shape* only = ic.pad ? nullptr : B.liveShape(ic.shape);
        // (One shape: only what the plain nodes do not do, an add outside the object, or more shapes than the place remembers.)
        if (!ic.pad && !(only && ic.next && ic.index >= only->aux) && !noted(i_, note::Shape) &&
            !(i_ < code.prof.size() && (code.prof[i_] & opt::kProfFailed)))
            return false;
        graph::List<PutEntry> es;
        auto take = [&](std::uint32_t shape, std::uint32_t index, std::uint32_t next, ValidityCell* valid) {
            const Shape* s = B.liveShape(shape);
            // (What is not taken goes by the table: `megaPut`.)
            if (!s || (next && (index >= s->aux || !B.liveShape(next))) || (valid && !valid->valid))
                return;
            if (next && valid)
                B.hold(valid);
            es.push_back({shape, index, s->aux, next, next ? valid : nullptr});
        };
        for (std::uint8_t k = 0; ic.pad && k < code.poly[ic.pad - 1].n; ++k)
            if (const std::uint8_t kind = code.poly[ic.pad - 1].e[k].kind; kind != PolyEntry::Write && kind != PolyEntry::Add)
                return false;
        take(ic.shape, ic.index, ic.next, ic.validity);
        for (std::uint8_t k = 0; ic.pad && k < code.poly[ic.pad - 1].n; ++k) {
            const PolyEntry& e = code.poly[ic.pad - 1].e[k];
            take(e.shape, e.index, e.kind == PolyEntry::Add ? e.next : 0, e.validity);
        }
        const bool many = es.size() > 1;
        if (many && !noted(i_, note::Other) && !cacheFull(i_))
            dropOutgrown(es);
        if (putRun(o, es))
            return true;
        if (many && !noted(i_, note::Other) && !cacheFull(i_) && std::all_of(es.begin(), es.end(), [&](const PutEntry& e) {
                return !e.next && e.index == es[0].index && (e.index < e.aux ? es[0].index < es[0].aux : e.aux == es[0].aux);
            })) {
            const Id tok = ckShapes(o, es);
            const Id x = asTag(reg(code.code[i_].c));
            const Id s = make(NOp::StSlot, 0, o, x, tok);
            const Id out = es[0].index >= es[0].aux ? ldOut(o, tok, s) : kNo;
            at(s).in[3] = out;
            at(s).imm = es[0].index;
            at(s).aux = es[0].aux;
            return true;
        }
        if (many && !noted(i_, note::Other) && !noted(i_, note::Shape) && !cacheFull(i_) && !(ic.flags & InlineCache::kMegaSite) &&
            std::none_of(es.begin(), es.end(), [](const PutEntry& e) { return e.next != 0; })) {
            const Id tok = ckShapes(o, es);
            at(tok).flag |= kFFirst;
            const Id v = make(NOp::StPoly, 0, o, asTag(reg(code.code[i_].c)), tok);
            at(v).aux = std::uint32_t(G.puts.size());
            at(v).cond = 0;
            at(v).flag = kFAll;
            at(v).imm = reinterpret_cast<std::uint64_t>(code.atoms[code.code[i_].b]);
            at(v).state = here();
            G.puts.push_back(std::move(es));
            return true;
        }
        // (An add to objects of one shape, all that is known: the table is for those. Of another shape, the place is to learn
        // what it does with it: often the add was how the program began.)
        if (es.empty() && only && !noted(i_, note::Shape) && !(ic.flags & InlineCache::kMegaSite))
            ckShape(o, ic.shape);
        const Id v = make(NOp::StPoly, 0, o, asTag(reg(code.code[i_].c)), ckType(o, ty::Cell));
        at(v).aux = std::uint32_t(G.puts.size());
        at(v).cond = 1;  // (the shape may change: the table adds too)
        at(v).flag = es.empty() || (ic.flags & InlineCache::kMegaSite) ? kFMega : 0;
        at(v).imm = reinterpret_cast<std::uint64_t>(code.atoms[code.code[i_].b]);
        at(v).state = here();
        G.puts.push_back(std::move(es));
        return true;
    }
    bool putProp()
    {
        using namespace graph;
        const Ins& in = code.code[i_];
        const bool init = in.opcode() == Op::InitProp;
        const Id o = asTag(reg(in.a));
        if (!(at(o).type & ty::Cell))
            return false;
        if (i_ >= runNext_ && i_ <= runLast_) {
            const Id v = make(NOp::StSlot, 0, o, asTag(reg(in.c)));
            at(v).imm = runSlot_;
            at(v).aux = ++runSlot_;  // (in the object)
            return true;
        }
        if (putSame(o) || putMade(o) || putPoly(o))
            return true;
        const std::uint16_t id = code.code[i_ + 1].opcode() == Op::Cache ? code.code[i_ + 1].a : kNoCache;
        if (!init && code.atoms[in.b] == B.vm_.atoms.length && (id == kNoCache || !code.caches[id].shape) && !noted(i_, note::Ran | note::Shape | note::Miss)) {
            at(callC(ty::Int, reinterpret_cast<std::uint64_t>(&scriptVmJitCutArray), {CCallee::kVm, 0, 1}, o, asTag(reg(in.c)))).cond = 5;
            return true;
        }
        const bool many = init && id != kNoCache && (code.caches[id].flags & InlineCache::kMegaSite);  // (`defineByTable`)
        if (init && id != kNoCache && (many || !code.caches[id].shape) && !noted(i_, many ? note::Miss : note::Ran | note::Shape | note::Miss)) {
            // Or `{ ...o, name: v }` of an `o` that has the name: the place learned no add. By the table.
            const Id v = make(NOp::StPoly, 0, o, asTag(reg(in.c)), ckType(o, ty::Cell));
            at(v).aux = std::uint32_t(G.puts.size());
            at(v).cond = 1;
            at(v).flag = kFMega;
            at(v).imm = reinterpret_cast<std::uint64_t>(code.atoms[in.b]);
            at(v).state = here();
            G.puts.emplace_back();
            return true;
        }
        if (B.ssaPutFast(i_)) {
            const InlineCache& ic = code.caches[code.code[i_ + 1].a];
            const Shape* s = B.liveShape(ic.shape);
            if (!s || ic.pad)
                return false;
            const Id tok = ckShape(o, ic.shape);
            const Id x = asTag(reg(in.c));
            const Id out = ic.index >= s->aux ? make(NOp::LdOut, 0, o, tok) : kNo;
            const Id v = make(NOp::StSlot, 0, o, x, tok);
            at(v).in[3] = out;
            at(v).imm = std::uint64_t(ic.shape) << 32 | ic.index;
            at(v).aux = s->aux;
            return true;
        }
        if (B.ssaAddFast(i_)) {
            const InlineCache& ic = code.caches[code.code[i_ + 1].a];
            const Shape* s = B.liveShape(ic.shape);
            if (!s || ic.index >= s->aux || !B.liveShape(ic.next))
                return false;
            const Id tok = ckShape(o, ic.shape);
            if (!init && ic.validity)
                ckValid(ic.validity);
            if (!init || definesField(code, i_))
                make1(NOp::CkFlags, 0, o, 0, cellflags::kIsProto | cellflags::kNotExtensible, tok);
            const Id v = make(NOp::StAdd, 0, o, asTag(reg(in.c)), tok);
            at(v).imm = std::uint64_t(ic.shape) << 32 | ic.index;
            at(v).aux = ic.next;
            madeNow(in.a, ic.next);
            return true;
        }
        return false;
    }

    /// Whether arrays iterate as made, and a change of that would move the epoch (`CkEpoch`): prototypes changed before may be
    /// watched no more.
    /// The same of `constructor` of the prototype of arrays and the species of Array.
    bool speciesWatched()
    {
        VM& vm = B.vm_;
        return vm.arraySpeciesEpoch == vm.globalEpoch && vm.watchMethod(vm.protos.array, vm.protos.array) && vm.watchMethod(asObject(vm.arrayConstructor), asObject(vm.arrayConstructor)) &&
               vm.arraySpeciesEpoch == vm.globalEpoch;
    }
    bool arraysWatched() const { return arrayIterationProtosIntact(B.vm_) && B.vm_.arrayIterationEpoch == B.vm_.globalEpoch; }
    /// Whether what the iterator instruction `i` walks has been a plain array each time.
    bool alongArray(std::uint32_t i) const
    {
        return !(i < code.prof.size() && (code.prof[i] & opt::kProfFailed)) &&
               !noted(i, graph::note::Shape | graph::note::NotInt | graph::note::NotNum | graph::note::Miss | graph::note::Other);
    }
    /// Whether the array the iterator instruction at hand walks, in register `r`, is one of values: its `IterInit` has met no other kind
    /// (`prof`: 1 of int32s, 2 of doubles), or the loop that waits for this code has it there.
    bool walksValues(unsigned r) const
    {
        if (noted(i_, graph::note::Ran))
            return false;
        const graph::FVal& x = F.vals[F.real(name_[r])];
        if (x.kind == graph::FVal::Def)
            return code.code[x.at].opcode() == Op::IterInit && !noted(x.at, graph::note::Ran) && x.at < code.prof.size() && !(code.prof[x.at] & 3);
        return x.kind == graph::FVal::Entry && F.root && waiting.at == F.root && waiting.R && isObject(waiting.R[x.reg]) &&
               asObject(waiting.R[x.reg])->cls() == ObjClass::Array;
    }
    /// Whether it has been a string: no array (which the first code may have taken it for), and what is neither leaves its kind
    /// (`elemProf`). `known`: it is one.
    bool alongString(std::uint32_t i, bool known = false) const
    {
        return (known || (i < code.prof.size() && (code.prof[i] & opt::kProfFailed) && !(i < code.elemProf.size() && code.elemProf[i]))) &&
               B.vm_.stringIterationEpoch == B.vm_.globalEpoch &&
               !noted(i, graph::note::NotInt | graph::note::NotNum | graph::note::Miss | graph::note::Other);
    }
    /// A field of the state in an iterator's cell (as `generatorState` reads one).
    Id iterField(Id o, std::int32_t field, std::uint8_t size)
    {
        const Id v = make1(NOp::LdGen, size ? graph::ty::Int : graph::ty::Any, o, 0, std::uint32_t(field));
        at(v).cond = size;
        return v;
    }
    /// Whether it has been a typed array of one kind.
    bool alongTyped(std::uint32_t i, ElemKind* kind) const
    {
        const std::uint16_t met = i < code.elemProf.size() ? code.elemProf[i] & ~(code.code[i].opcode() == Op::IterInit ? elemprof::kClassIter : 0) : 0;
        const std::uint32_t kinds = met == elemprof::kDoublesIter ? 1u << std::uint32_t(ElemKind::Float64) : met == elemprof::kTypedIter ? code.elemKinds[i] : 0;
        if (!kinds || (kinds & (kinds - 1)) || noted(i, graph::note::Shape | graph::note::NotInt | graph::note::NotNum | graph::note::Miss | graph::note::Other))
            return false;
        const ElemKind k = ElemKind(__builtin_ctz(kinds));
        if (kind)
            *kind = k;
        return typedIterationProtosIntact(B.vm_, k) && B.vm_.typedIterationEpoch == B.vm_.globalEpoch;
    }
    /// The same of any entries of arrays, where those were of typed arrays: the iterator makes the step.
    bool alongTypedEntries(std::uint32_t i) const
    {
        return i < code.elemProf.size() && code.code[i].opcode() == Op::JNotPairs && code.elemProf[i] == elemprof::kArrayEntries && code.prof[i] == kPairsSeen &&
               !noted(i, graph::note::Shape) && noted(i + 1, graph::note::Shape) != noted(i + 1, graph::note::Miss);  // (both: the step was left)
    }
    /// Whether the `JNotPairs` at `i` has met the entries of plain arrays only (`a.entries()`), and the code after it is a loop's.
    bool alongEntries(std::uint32_t i) const
    {
        return i < code.elemProf.size() && code.code[i].opcode() == Op::JNotPairs && code.elemProf[i] == elemprof::kArrayEntries && code.prof[i] == kPairsSeen &&
               !noted(i, graph::note::Shape) && !noted(i + 1, graph::note::Shape | graph::note::Miss);
    }
    /// The test that ends a loop, of an iterator instruction before it that knows more than that its `JHole` finds no hole: `none`
    /// (a truth value) says that there was no element. `v` of the step is a value the way on makes itself (`stepValue`).
    struct Step { std::uint32_t block, test, on; Id none, v, data, at, length; ElemKind kind; std::uint32_t state = kNo; bool pair = false; };  // (`state`: along an array or a Map)
    graph::List<Step> steps_;
    /// The `JHole` of the step at `i_`, which writes `a` and `n - 1` registers after it: ~0 unless it is the next instruction, and nothing
    /// reads those registers where it jumps to.
    std::uint32_t stepTest(unsigned a, unsigned n) const { return stepTest(b_, i_, a, n); }
    std::uint32_t stepTest(std::uint32_t b, std::uint32_t i, unsigned a, unsigned n) const
    {
        const graph::FBlock& f = F.blocks[b];
        const std::uint32_t j = opt::nextOf(code, i);
        const auto& to = f.succs;
        if (j >= f.end || code.code[j].opcode() != Op::JHole || code.code[j].a != a || to.size() != 2 || F.blocks[to[0]].preds.size() != 1 || F.blocks[to[0]].cold)
            return ~0u;
        for (unsigned r = a; r < a + n; ++r)
            if (ssa::bitTest(F.blocks[to[1]].liveIn, r))
                return ~0u;
        return j;
    }
    /// At the start of block `b_`: the element of an array of values or a typed array whose step came here.
    void stepValue()
    {
        for (const Step& s : steps_)
            if (s.on == b_ && s.v != kNo && s.pair)
                nodeOf_[s.v] = pairOf(s.data, s.at, s.length, s.state);
            else if (s.on == b_ && s.v != kNo)
                nodeOf_[s.v] = s.state != kNo ? walked(s.data, s.at, s.length, s.state) : ldTyped(s.data, s.at, s.kind, make(NOp::CkBound, 0, s.at, s.length));
    }
    /// The element `at0` of an array of values that is walked, of `len` at `els`: no hole, which would be undefined. (What is
    /// otherwise makes the step again outside, in the state `s`, and leaves `note::Ran` there.)
    Id walked(Id els, Id at0, Id len, std::uint32_t s)
    {
        using namespace graph;
        const std::uint32_t was = std::exchange(state_, s);
        const std::uint32_t i = std::exchange(i_, G.states[s].bc);
        const Id v = make(NOp::LdElem, ty::Any & ~(ty::Uninit | ty::Box), els, at0, make(NOp::CkBound, 0, at0, len));
        make1(NOp::CkNotBits, 0, v, kHole);
        state_ = was;
        i_ = i;
        return v;
    }
    /// The array of the entry that ends at `e` of the Map `o`, whose key is `key`. (`s` as for `walked`.)
    Id pairOf(Id e, Id o, Id key, std::uint32_t s)
    {
        using namespace graph;
        const std::uint32_t was = std::exchange(state_, s);
        const std::uint32_t i = std::exchange(i_, G.states[s].bc);
        const Id parts[2] = {key, ofEntry(e, o, false)};
        const Id v = make(NOp::NewArr, ty::Obj);
        at(v).aux = std::uint32_t(ObjClass::Array);
        at(v).cond = 2;
        at(v).state = s;
        for (std::uint32_t k = 0; k < 2; ++k) {
            const Id put = make(NOp::StLit, 0, v, parts[k]);
            at(put).aux = k;
            at(put).imm = 1;
        }
        state_ = was;
        i_ = i;
        return v;
    }
    static constexpr std::uint8_t kArrayKeys = elemprof::kArrayEntries | elemprof::kNativeIter;
    /// What the iteration at `i` has met, when it is of one kind and no array (`elemprof::kTableIter`, `kGenIter`), else 0.
    std::uint8_t iterates(std::uint32_t i) const
    {
        const std::uint16_t met = i < code.elemProf.size() ? code.elemProf[i] : 0;
        return (met == elemprof::kTableIter || met == elemprof::kGenIter || met == elemprof::kNativeIter || met == elemprof::kMapIter || met == elemprof::kArrayEntries || met == kArrayKeys) && !noted(i, graph::note::Shape) && tableLayout().ok ? std::uint8_t(met) : 0;
    }
    /// Whether the `JNotPairs` at `i` has met pairs only. Its state is taken for the number of a Map's walk, where nothing says
    /// so (it comes out of a generator), until it is not.
    bool walksMap(std::uint32_t i) const
    {
        return i < code.prof.size() && code.code[i].opcode() == Op::JNotPairs && code.prof[i] == kPairsSeen &&
               !(i < code.elemProf.size() && code.elemProf[i]) && !noted(i, graph::note::Shape | graph::note::NotInt | graph::note::NotNum | graph::note::Miss | graph::note::Other);
    }
    /// One step of the walk of a Map or a Set, whose class is checked: the end of the next entry, 0 without one. `state`: the
    /// number of that entry, or the one there was.
    Id walkStep(unsigned r, Id* state)
    {
        const Id o = asTag(reg(r)), at0 = asI32(reg(r + 1u), false);
        const Id e = make(NOp::TabStep, 0, o, at0, ckCell(o));
        *state = make(NOp::TabSeq, graph::ty::Int, e, at0, o);
        return e;
    }
    /// Of the entry that ends at `e`: its key, a hole without one, or its value, undefined without one.
    Id ofEntry(Id e, Id o, bool key, bool hole = false)
    {
        const Id v = make(NOp::TabVal, graph::ty::Any & ~(graph::ty::Uninit | graph::ty::Box | (key || hole ? 0 : graph::ty::Hole)), e, o);
        at(v).aux = key | (key || hole) << 1;
        return v;
    }
    /// Whether the `IterInit` at `i` gets what the call before it makes, `m.keys()`, `m.values()` or `m.entries()` of a Map or the values of a
    /// Set, and nothing else does: such an iterator is not made, the table itself is walked (`bi::tableIteratorOf`: as 1, 2 or 3).
    int walkMade(std::uint32_t i) const
    {
        for (const auto& [at, how] : walks_)
            if (at == i)
                return how;
        int how = 0;
        const Ins& in = code.code[i];
        // (Between them is the test for an iterator of a script's own, which jumps to the `IterInit`: `Compiler::iterBegin`.)
        std::uint32_t j = i;
        while (j > 0 && i - j < 32 && !(code.code[j].opcode() == Op::JNotPlainIter && code.code[j].a == in.b && j + 1 + std::uint32_t(code.code[j].jump()) == i))
            --j;
        const bool tested = code.code[j].opcode() == Op::JNotPlainIter;
        while (j > 0 && code.code[j - 1].opcode() == Op::Cache)
            --j;
        if (tested && j-- > 0 && code.code[j].opcode() == Op::Call && !code.code[j].c && code.code[j].a == in.b && !noted(j, graph::note::Shape | graph::note::Miss) &&
            !noted(i, graph::note::Shape | graph::note::NotInt | graph::note::Other) && tableLayout().ok) {
            JSValue f = B.guessBefore(j, code.code[j].b);
            for (std::uint32_t k = j; !isFunction(f) && k-- > 0;) {
                const auto& wr = F.eff[k].wr;
                if (code.code[k].opcode() == Op::Cache || std::find(wr.begin(), wr.end(), code.code[j].b) == wr.end())
                    continue;
                std::uint64_t bits;
                if (code.code[k].opcode() == Op::GetProp && B.ssaMethodConst(k, &bits))
                    f = JSValue::raw(bits);
                break;
            }
            bool map;
            if (auto* const fn = isFunction(f) ? static_cast<JSFunction*>(asObject(f)) : nullptr;
                fn && (fn->flags & JSFunction::kNative) && fn->rare() && !otherRealm(B.vm_, fn))
                how = bi::tableIteratorOf(fn, &map);
            if (how && !bi::tableItersIterate(B.vm_, map))
                how = 0;
            if (auto* const fn = isFunction(f) ? static_cast<JSFunction*>(asObject(f)) : nullptr; !how && fn && (fn->flags & JSFunction::kNative) && fn->rare() &&
                fn->rare()->native == bi::arrayIteratorNative() && !otherRealm(B.vm_, fn))
                how = arrayWalk(i, int(reinterpret_cast<std::intptr_t>(fn->rare()->nativeData)));
        }
        walks_.push_back({i, how});
        return how;
    }
    /// The same of the iterator of a plain array, of `kind` as `graph::ArrayWalk` has it, in a loop that steps it in one place where nothing
    /// was missing: then `kArrayWalk` and the kind. The array and the index stand in its two registers, and a way out makes it.
    static constexpr int kArrayWalk = 4;
    int arrayWalk(std::uint32_t i, int kind) const
    {
        const auto blockOf = [&](std::uint32_t at) {
            return std::uint32_t(std::find_if(F.blocks.begin(), F.blocks.end(), [&](const graph::FBlock& f) { return f.start <= at && at < f.end; }) - F.blocks.begin());
        };
        const unsigned r = code.code[i].a;
        std::uint32_t at = opt::nextOf(code, i);
        if (at >= code.code.size())
            return 0;
        if (kind == 2) {
            if (code.code[at].opcode() != Op::JNotPairs || !alongEntries(at++) || !arraysWatched())
                return 0;
        } else {
            if (code.code[at].opcode() != Op::JNotScriptFn || code.code[at].a != r + 1u)
                return 0;
            at += 1 + std::uint32_t(code.code[at].jump());
            if (code.code[at].opcode() != Op::IterNext || code.code[at].c || noted(at, graph::note::Miss) || iterates(at) != (kind ? std::uint8_t(elemprof::kArrayEntries) : kArrayKeys))
                return 0;
        }
        const std::uint32_t b = blockOf(at);
        if (code.code[at].b != r || b == F.blocks.size() || stepTest(b, at, code.code[at].a, kind == 2 ? 2 : 1) == ~0u || !bi::familyIterates(B.vm_, bi::kArrayIterator) ||
            !bi::nothingCloses(B.vm_))
            return 0;
        // Only the step and the end of the loop may read the two registers. A handler finds them as they are here, with no iterator in
        // them; so none may go back to the step, but one may close the iterator, which does nothing here, and leave the loop. And where a
        // generator or an async function stops, its cell keeps them for a step that other code may run. What this code does not have is
        // behind a way out.
        graph::List<std::uint8_t> had(code.code.size(), 0);
        for (const graph::FBlock& f : F.blocks)
            if (!f.cold)
                std::fill(had.begin() + f.start, had.begin() + f.end, 1);
        // (Of the two ways to step, only the one that `at` is on is here.)
        const std::uint32_t test = kind == 2 ? at - 1 : opt::nextOf(code, i);
        had[kind == 2 ? std::uint32_t(opt::jumpTarget(code, test)) : opt::nextOf(code, test)] = 0;
        for (const unsigned x : {r, r + 1u}) {
            const auto use = [&](std::uint32_t j) {
                const auto in = [&](const auto& list) { return std::find(list.begin(), list.end(), x) != list.end(); };
                const Op op = code.code[j].opcode();
                if (in(F.eff[j].rd) && j != at && op != Op::JNotPairs && op != Op::JNotScriptFn && op != Op::IterClose)
                    return Next::Fail;
                return j == i || in(F.eff[j].wr) ? Next::Stop : Next::Go;
            };
            if (!follow(opt::nextOf(code, i), [&](std::uint32_t j) { return had[j] ? use(j) : Next::Stop; }))
                return 0;
            for (const Handler& h : code.handlers)
                if (!follow(h.target, [&](std::uint32_t j) { return j == at ? Next::Fail : use(j); }))
                    return 0;
        }
        // No other iterator comes to its place on another way.
        for (const graph::FVal& v : F.vals)
            if (v.kind == graph::FVal::Phi && v.alias == kNo && v.reg == r)
                for (Id x : graph::Span<Id>{v.in, F.blocks[v.at].preds.n})
                    if (const graph::FVal& from = F.vals[F.real(x)]; from.kind == graph::FVal::Def && from.at == i)
                        return 0;
        return kArrayWalk + kind;
    }
    /// `f` for each instruction that the code at `from` can come to: whether the way goes on there, ends, or all of it is given up (then
    /// false).
    enum class Next : std::uint8_t { Go, Stop, Fail };
    template <class Fn>
    bool follow(std::uint32_t from, Fn&& f) const
    {
        graph::List<std::uint8_t> seen(code.code.size(), 0);
        graph::List<std::uint32_t> open;
        const auto go = [&](std::uint32_t j) {
            if (j < code.code.size() && !seen[j]) {
                seen[j] = 1;
                open.push_back(j);
            }
        };
        for (go(from); !open.empty();) {
            const std::uint32_t j = open.back();
            open.pop_back();
            const Next next = f(j);
            if (next == Next::Fail)
                return false;
            if (next == Next::Stop)
                continue;
            const Op op = code.code[j].opcode();
            if (op != Op::Jmp && op != Op::Ret && op != Op::Throw && op != Op::ThrowError)
                go(opt::nextOf(code, j));
            if (const std::int64_t t = opt::jumpTarget(code, j); t >= 0)
                go(std::uint32_t(t));
            for (const Handler& h : code.handlers)
                if (j >= h.start && j < h.end)
                    go(h.target);
        }
        return true;
    }
    /// What such a walk in the register `r` gives, or -1.
    int walksArray(unsigned r) const
    {
        for (const ArrayWalk& w : arrayWalks_)
            if (F.real(name_[r]) == w.iterator)
                return w.kind;
        return -1;
    }
    /// One step of it, the instruction in hand: which writes `n` registers before the index.
    void arrayWalkStep(int kind, unsigned n)
    {
        using namespace graph;
        const Ins& in = code.code[i_];
        const std::uint32_t test = stepTest(in.a, n);
        if (test == ~0u || !within(typeReg(in.b + 1u), ty::Int)) {
            G.why = "the walk of an array has no test";
            return;
        }
        const Id o = asTag(reg(in.b)), at0 = asI32(reg(in.b + 1u), false);
        Id none, v = at0;
        if (kind == 0) {
            none = cmp(NOp::CmpI, GE, at0, make(NOp::LdLenAny, ty::Int, o, ckCell(o)));
        } else {
            v = make(NOp::LdElemAny, ty::Any & ~(ty::Uninit | ty::Box), o, at0, ckCell(o));
            at(v).aux = elemprof::kArray | elemprof::kIntArray | elemprof::kNumArray;
            at(v).cond = 1;
            none = cmpBits(EQ, v, kHole);
        }
        steps_.push_back({b_, test, 0, none, kNo, kNo, kNo, kNo, ElemKind::Int8});
        if (n == 2)
            def(at0, 0);
        def(v, n - 1);
        def(make(NOp::AddI, ty::Int, at0, kint(1)), n);
    }
    /// The call before such an `IterInit`.
    bool walkCall()
    {
        using namespace graph;
        const Ins& in = code.code[i_];
        const std::uint32_t test = opt::nextOf(code, i_);
        if (in.opcode() != Op::Call || in.c || test >= F.blocks[b_].end || code.code[test].opcode() != Op::JNotPlainIter || code.code[test].a != in.a ||
            F.blocks[b_].succs.n < 2)
            return false;
        const FBlock& to = F.blocks[F.blocks[b_].succs[1]];
        const std::uint32_t next = to.start;
        if (to.start >= to.end || code.code[next].opcode() != Op::IterInit || !walkMade(next))
            return false;
        // Nothing reads the iterator after its walk began.
        bool wanted = to.cold || to.preds.n != 1 || (code.code[next].a != in.a && ssa::bitTest(to.liveOut, in.a));
        for (std::uint32_t i = opt::nextOf(code, next); i < to.end; i = opt::nextOf(code, i))
            wanted |= std::find(F.eff[i].rd.begin(), F.eff[i].rd.end(), in.a) != F.eff[i].rd.end();
        JSFunction* const f = nativeGuess();
        bool map;
        const bool array = f && f->rare() && f->rare()->native == bi::arrayIteratorNative() && !otherRealm(B.vm_, f);
        const int how = array ? kArrayWalk + int(reinterpret_cast<std::intptr_t>(f->rare()->nativeData)) : f ? bi::tableIteratorOf(f, &map) : 0;
        if (wanted || how != walkMade(next)) {
            std::find_if(walks_.begin(), walks_.end(), [&](const auto& w) { return w.first == next; })->second = 0;
            return false;
        }
        B.holdValue(toJSValue(f));
        ckBits(asTag(reg(in.b)), toJSValue(f).bits);
        ckEpoch();
        const Id o = asTag(reg(in.b + 1u));
        walked_ = next;
        walkTest_ = test;
        if (array) {
            make(NOp::LdLenAny, ty::Int, o, ckObj(o));  // (an array of some class: its length is not wanted)
            def(o);
            return true;
        }
        ckCls(o, map ? ObjClass::Map : ObjClass::Set);
        walkState_ = make(NOp::TabWalk, ty::Int, o, kNo, ckCell(o));
        if (how > 1)
            walkState_ = walkOf(walkState_, how);
        def(o);
        return true;
    }
    /// The state of a walk of a Map's keys (2) or values (3) after the entry of number `seq`.
    Id walkOf(Id seq, int how)
    {
        at(make(NOp::CkI, 0, seq, kint(std::int32_t(walk::kLimit)))).cond = graph::LT;
        return make(NOp::OrI, graph::ty::Int, seq, kint(std::int32_t(how == 2 ? walk::kKeys : walk::kValues)));
    }
    /// What the walk in register `r` gives, as `walkMade` has it: of the `IterInit` that began it, or of the loop that waits for this code; 0 where
    /// nothing says so.
    int walkGives(unsigned r)
    {
        const graph::FVal& x = F.vals[F.real(name_[r])];
        if (x.kind == graph::FVal::Def)
            return code.code[x.at].opcode() != Op::IterInit || walkMade(x.at) >= kArrayWalk ? 0 : walkMade(x.at) ? walkMade(x.at) : 1;
        if (x.kind != graph::FVal::Entry || !F.root || waiting.at != F.root || !waiting.R || x.reg + 1u >= code.nregs || !waiting.R[x.reg + 1u].isInt32() ||
            waiting.R[x.reg + 1u].asInt32() >= 0)
            return 0;
        return std::uint32_t(waiting.R[x.reg + 1u].asInt32()) & walk::kLimit ? 3 : 2;
    }
    /// The `next` of an iterator of the runtime that iterates as made; else 0.
    static SCRIPT_JIT_ABI std::uint64_t graphNativeNext(VM* vm, std::uint64_t o) noexcept
    {
        const JSValue it = JSValue::raw(o);
        return isObject(it) && bi::nativeIterates(*vm, asObject(it)) ? vm->origNativeNext[bi::iteratorStateOf(asObject(it))->family].bits : 0;
    }
    /// One step of the iterator `o` of a plain array, by its own index: whether there was no element more, which it keeps.
    Id arrayStep(Id o, bool keys, Id* at0, Id* v)
    {
        using namespace graph;
        const ArrayIterLayout A = bi::arrayIterLayout();
        ckBits(iterField(o, A.finished, 2), JSValue::int32(0).bits);
        const Id a = iterField(o, A.target, 0);
        *at0 = asI32(iterField(o, A.index, 1));
        Id none;
        if (keys) {
            none = cmp(NOp::CmpI, GE, *at0, make(NOp::LdLenAny, ty::Int, a, ckCell(a)));
            *v = *at0;
        } else {
            *v = make(NOp::LdElemAny, ty::Any & ~(ty::Uninit | ty::Box), a, *at0, ckCell(a));
            at(*v).aux = elemprof::kArray | elemprof::kIntArray | elemprof::kNumArray;
            at(*v).cond = 1;
            none = cmpBits(EQ, *v, kHole);
        }
        at(make1(NOp::StGen, 0, o, 0, std::uint32_t(A.index), make(NOp::AddI, ty::Int, *at0, kint(1)))).cond = 4;
        at(make1(NOp::StGen, 0, o, 0, std::uint32_t(A.finished), none)).cond = 1;
        return none;
    }
    /// That `o` is an iterator of an array with the `next` it was made with, and `how` it gives what it gives.
    void ckArrayIter(Id o, Id next, std::uint8_t how)
    {
        using namespace graph;
        ckCls(o, ObjClass::Iterator);
        make1(NOp::CkFlags, 0, o, 0, cellflags::kHasRare);  // (its state is in its cell)
        B.holdValue(B.vm_.origNativeNext[bi::kArrayIterator]);
        ckBits(next, B.vm_.origNativeNext[bi::kArrayIterator].bits);
        ckBits(iterField(o, iterLayout().how, 2), JSValue::int32(how).bits);
    }
    /// One step of a native iterator: what it gives, the mark of the end, or 0 where a step may run script.
    static SCRIPT_JIT_ABI std::uint64_t graphNativeStep(VM* vm, std::uint64_t o, std::uint64_t next) noexcept
    {
        const JSValue it = JSValue::raw(o);
        if (!isObject(it) || asObject(it)->cls() != ObjClass::Iterator)
            return 0;
        bi::IteratorState* const state = bi::iteratorStateOf(asObject(it));
        if (!state || vm->origNativeNext[state->family].bits != next || !state->tame())
            return 0;
        try {
            JSValue v;
            const int step = state->step(*vm, &v);
            return step > 0 ? v.bits : step == 0 ? kHole : 0;
        } catch (...) {
            return 0;
        }
    }
    /// The same of the entries of an array or a typed array, without the pair: the element. (The iterator has its index.)
    static SCRIPT_JIT_ABI std::uint64_t graphPairStep(VM* vm, std::uint64_t o) noexcept
    {
        bi::IteratorState* const state = bi::iteratorStateOf(asObject(JSValue::raw(o)));
        if (!state->tame())
            return 0;
        try {
            JSValue at, v;
            const int step = state->stepPair(*vm, &at, &v);
            return step > 0 ? v.bits : step == 0 ? kHole : 0;
        } catch (...) {
            return 0;
        }
    }
    /// `for...of` and patterns along an array: the array and the index of the next element, in two registers. Along a Map or a
    /// Set, the number of the entry given last stands there instead of the index (`bi::tableWalk`).
    bool iterate(Op op)
    {
        using namespace graph;
        const Ins& in = code.code[i_];
        if (i_ == walked_) {
            def(reg(in.b), 0);
            if (const int how = walkMade(i_); how >= kArrayWalk) {
                arrayWalks_.push_back({F.real(defAt_), in.a, std::uint8_t(how - kArrayWalk)});
                walkState_ = kint(0);
            }
            def(walkState_, 1);
            return true;
        }
        if (const int kind = op == Op::IterNext ? walksArray(in.b) : -1; kind >= 0) {
            arrayWalkStep(kind, 1);
            return true;
        }
        if (op == Op::IterClose) {
            // Along an array or a table there is nothing to close, while the iterators have no `return`.
            if (!within(typeReg(in.a + 1u), ty::Int) || !bi::nothingCloses(B.vm_))
                return false;
            ckEpoch();
            def(reg(in.a + 1u));
            return true;
        }
        const Id o = asTag(reg(in.b));
        if (op != Op::GetIteratorObj && alongString(i_, within(typeReg(in.b), ty::Str)) && stringIterationIntact(B.vm_, JSValue::cell(B.vm_.atoms.length)) &&
            (op == Op::IterInit || within(think(in.b + 1u), ty::Int))) {
            ckEpoch();
            ckType(o, ty::Str);
            if (op == Op::IterInit) {
                def(o, 0);
                def(kint(0), 1);
            } else {
                const Id at0 = asI32(reg(in.b + 1u));
                const Id v = make(NOp::NextChar, ty::Str | (in.c ? ty::Undef : ty::Hole), o, at0);
                at(v).cond = in.c ? 1 : 0;  // (past the end: undefined for a pattern, or the mark of the end)
                def(v, 0);
                def(make(NOp::AddI, ty::Int, at0, kint(1)), 1);
            }
            return true;
        }
        if (ElemKind kind; op != Op::GetIteratorObj && alongTyped(i_, &kind)) {
            Id data;
            if (op == Op::IterInit) {
                ckEpoch();
                struct { std::uint32_t shape; } shapes[] = {{B.vm_.rootShapeFor(B.vm_.protos.typedArrays[std::size_t(kind)], 0)->id}, {B.vm_.typedClassShape}};
                // (The code rests on the prototype of the class too: it gets no iterator of its own.)
                if (const Shape* const c = (code.elemProf[i_] & elemprof::kClassIter) ? B.liveShape(shapes[1].shape) : nullptr; c && B.vm_.watchMethod(c->proto, B.vm_.protos.typedArray))
                    ckShapes(o, shapes);
                else
                    ckShape(o, shapes[0].shape);
                // (An empty one may have lost its buffer.)
                const Id some = make(NOp::CkI, 0, lengthTyped(o, kind, false, &data));
                at(some).cond = graph::NE;
                at(some).flag |= kFImm;
                def(o, 0);
                def(kint(0), 1);
                return true;
            }
            const std::uint32_t test = in.c ? ~0u : stepTest(in.a, 1);
            if (test == ~0u || !within(think(in.b + 1u), ty::Int))
                return false;
            const Id at0 = asI32(reg(in.b + 1u), false), len = lengthTyped(o, kind, false, &data);
            // (It has not become shorter than what was read: that ends the loop, or is an error.)
            at(make(NOp::CkI, 0, at0, len)).cond = LE;
            steps_.push_back({b_, test, G.blocks[b_].succs[0], cmp(NOp::CmpI, GE, at0, len), F.real(defAt_), data, at0, len, kind});
            def(konst(JSValue::hole()), 0);
            def(make(NOp::AddI, ty::Int, at0, kint(1)), 1);
            return true;
        }
        if (op == Op::GetIteratorObj || !alongArray(i_)) {
            const std::uint8_t met = iterates(i_);
            if (op == Op::IterNext && (met == elemprof::kNativeIter || met == elemprof::kArrayEntries || met == kArrayKeys)) {
                const std::uint32_t test = in.c ? ~0u : stepTest(in.a, 1);
                if (test == ~0u)
                    return false;
                const Id next = asTag(reg(in.b + 1u));
                if (met != elemprof::kNativeIter && !noted(i_, note::Miss)) {  // (a hole: the iterator makes the step)
                    Id at0, v;
                    ckArrayIter(o, next, met == kArrayKeys ? bi::arrayIterLayout().arrayKeys : bi::arrayIterLayout().arrayValues);
                    steps_.push_back({b_, test, 0, arrayStep(o, met == kArrayKeys, &at0, &v), kNo, kNo, kNo, kNo, ElemKind::Int8});
                    def(v, 0);
                    def(next, 1);
                    return true;
                }
                def(callC(ty::Any & ~(ty::Uninit | ty::Box), reinterpret_cast<std::uint64_t>(&graphNativeStep), {CCallee::kVm, 0, 1}, o, next), 0);
                def(next, 1);
                return true;
            }
            if (op == Op::IterNext) {
                if (const std::uint32_t test = met == elemprof::kMapIter && !in.c && within(typeReg(in.b + 1u), ty::Int) ? stepTest(in.a, 1) : ~0u; test != ~0u) {
                    ckCls(o, ObjClass::Map);
                    if (walkGives(in.b) != 1)  // (a walk of its keys or values)
                        at(make(NOp::CkI, 0, asI32(reg(in.b + 1u), false), kint(0))).cond = graph::GE;
                    Id state;
                    const Id e = walkStep(in.b, &state), key = ofEntry(e, o, true);
                    steps_.push_back({b_, test, G.blocks[b_].succs[0], cmpBits(EQ, key, kHole), F.real(defAt_), e, o, key, ElemKind::Int8, here(), true});
                    def(konst(JSValue::hole()), 0);
                    def(state, 1);
                    return true;
                }
                // (In a pattern an iterator that came to its end stays there.)
                if (met != elemprof::kTableIter || in.c || !within(typeReg(in.b + 1u), ty::Int))
                    return false;
                Id state;
                if (const int how = walkGives(in.b); how > 1) {
                    ckCls(o, ObjClass::Map);
                    const Id kind = kint(std::int32_t(how == 2 ? walk::kKeys : walk::kValues)), at0 = asI32(reg(in.b + 1u), false);
                    if (F.root)  // (the walk of another round of the loop may be of the other kind)
                        at(make(NOp::CkI, 0, make(NOp::AndI, ty::Int, at0, kint(std::int32_t(walk::kValues))), kind)).cond = graph::EQ;
                    const Id seq = make(NOp::AndI, ty::Int, at0, kint(std::int32_t(walk::kLimit - 1)));
                    const Id e = make(NOp::TabStep, 0, o, seq, ckCell(o));
                    def(ofEntry(e, o, how == 2, true), 0);
                    def(walkOf(make(NOp::TabSeq, ty::Int, e, seq, o), how), 1);
                    return true;
                }
                ckCls(o, ObjClass::Set);
                def(ofEntry(walkStep(in.b, &state), o, true), 0);
                def(state, 1);
                return true;
            }
            if (met == elemprof::kGenIter) {
                make(NOp::CkGenIter, 0, o, kNo, ckCell(o));
                B.holdValue(B.vm_.origGeneratorNext);
                def(o, 0);
                def(konst(B.vm_.origGeneratorNext), 1);
                return true;
            }
            if (met == elemprof::kNativeIter) {
                const Id next = callC(ty::Obj, reinterpret_cast<std::uint64_t>(&graphNativeNext), {CCallee::kVm, 0}, o);
                def(o, 0);
                def(next, 1);
                return true;
            }
            if (met != elemprof::kTableIter || op != Op::IterInit)
                return false;
            const Id state = make(NOp::TabWalk, ty::Int, o, kNo, ckCell(o));
            def(o, 0);
            def(state, 1);
            return true;
        }
        if (op == Op::IterNext) {
            const Id at0 = asI32(reg(in.b + 1u), false);
            const std::uint32_t test = in.c ? ~0u : stepTest(in.a, 1);
            if ((in.c || test != ~0u) && walksValues(in.b)) {
                const Id tok = ckCls(o, ObjClass::Array), len = make(NOp::LdLen, ty::Int, o, tok), els = make(NOp::LdElems, 0, o, tok);
                if (in.c)
                    def(walked(els, at0, len, here()), 0);
                else
                    steps_.push_back({b_, test, G.blocks[b_].succs[0], cmp(NOp::CmpI, GE, at0, len), F.real(defAt_), els, at0, len, ElemKind::Int8, here()});
                def(make(NOp::AddI, ty::Int, at0, kint(1)), 1);
                return true;
            }
            const Id v = make(NOp::LdElemAny, ty::Any & ~(ty::Uninit | ty::Box | (in.c ? ty::Hole : 0)), o, at0, ckCell(o));
            at(v).aux = elemprof::kArray | elemprof::kIntArray | elemprof::kNumArray;
            at(v).cond = in.c ? 2 : 1;  // (past the end: undefined, or the mark of the end)
            // Past the end, which only a pattern asks for again, the index is `kIterEnded`.
            def(v, 0);
            if (!in.c) {
                def(make(NOp::AddI, ty::Int, at0, kint(1)), 1);
                return true;
            }
            const Id one = cmp(NOp::CmpI, GT, make(NOp::LdLenAny, ty::Int, o, ckCell(o)), at0);
            const Id ended = make(NOp::AndI, ty::Int, make(NOp::SubI, ty::Int, one, kint(1)), kint(kIterEnded));
            def(make(NOp::OrI, ty::Int, make(NOp::AddI, ty::Int, at0, one), ended), 1);
            return true;
        }
        // A plain array of the shape arrays start with, or a match's, while arrays iterate as made.
        VM& vm = B.vm_;
        if (!vm.arrayRootShape)
            vm.arrayRootShape = vm.rootShapeFor(vm.protos.array, 0)->id;
        JSObject* const family = vm.protos.iteratorFamilies[bi::kArrayIterator];
        const JSValue* iter = vm.protos.array->findOwn(vm, vm.atoms.symIterator);
        const JSValue* next = family->findOwn(vm, vm.atoms.next);
        ValidityCell* const ofArray = vm.validityOf(vm.protos.array);
        ValidityCell* const ofNext = vm.validityOf(family);
        if (!iter || !next || *iter != vm.origArrayValues || *next != vm.origIteratorNext || !ofArray->valid || !ofNext->valid ||
            hasReturn(vm, family))
            return false;
        const Id shape = ckShape(o, i_ < code.prof.size() && (code.prof[i_] & 4) && vm.matchShape ? vm.matchShape : vm.arrayRootShape);
        if (i_ < code.prof.size() && !(code.prof[i_] & 3) && !noted(i_, note::Ran))
            ckCls(o, ObjClass::Array);
        else
            make(NOp::LdLenAny, ty::Int, o, shape);  // (an array of some class: its length is not wanted)
        const auto still = [&](ValidityCell* cell, const JSValue* slot, JSValue value) {
            const Id v = make(NOp::CkMem, 0, ckValid(cell));
            at(v).imm = reinterpret_cast<std::uint64_t>(slot);
            at(v).aux = std::uint32_t(G.callees.size());
            G.callees.push_back(CCallee{value.bits, {}});
        };
        still(ofArray, iter, vm.origArrayValues);
        still(ofNext, next, vm.origIteratorNext);
        def(o, 0);
        def(kint(0), 1);
        return true;
    }

    /// `KeysOf` of a plain object whose names are all its own.
    bool ownNames()
    {
        using namespace graph;
        const Ins& in = code.code[i_];
        if ((code.flags & (CodeBlock::kGenerator | CodeBlock::kAsync)) || noted(i_, note::Shape | note::Miss))
            return false;
        const Id o = asTag(reg(in.b));
        ckObj(o);
        const Id names = callC(ty::Obj, reinterpret_cast<std::uint64_t>(&graphOwnNames), {CCallee::kVm, 0}, o);
        const Id shape = make(NOp::LdShape, ty::Int, o, ckObj(o));
        lists_.push_back({names, o, shape});
        def(names, 0);
        def(o, 1);
        def(shape, 2);
        return true;
    }
    /// `o[k]` where `k` is the name a `for...in` over `o` is at, and `o` has the shape it had when that began. `own`: only whether `o` has it.
    Id listed(Id o, Id k, bool own = false)
    {
        using namespace graph;
        if (at(k).op != NOp::LdElemAny || noted(i_, own ? note::Other : note::Shape | note::Other))
            return kNo;
        for (const Listed& l : lists_)
            if (l.names == at(k).in[0] && l.object == o) {
                const Id s = make(NOp::LdShape, ty::Int, o, ckObj(o));
                const Id same = make(NOp::CkI, 0, s, l.shape);
                at(same).cond = EQ;
                at(same).flag = own ? kFFirst : 0;  // (`note::Other`)
                const Id all = make(NOp::CkListed, 0, l.shape);
                if (own)
                    return konst(JSValue::boolean(true));
                const Id v = make(NOp::LdNth, ty::Any & ~(ty::Hole | ty::Uninit | ty::Box), o, at(k).in[1], same);
                at(v).in[3] = all;
                return v;
            }
        return kNo;
    }
    struct Listed
    {
        Id names, object, shape;
    };
    std::vector<Listed> lists_;

    // ---- elements ----
    /// (A site that has met a whole number kept as a double takes both.)
    Id index(unsigned r)
    {
        const bool dbl = noted(i_, graph::note::NotInt) && !within(typeReg(r), graph::ty::Int);
        return asI32(dbl ? asF64(reg(r)) : reg(r), false, true);
    }
    /// What the element access in hand is taken to meet. An array goes from int32s to doubles to values and never back, and where
    /// such are made the next start as those (`VM::arraySites_`): of several kinds of plain arrays it is the last, until a way
    /// out finds another (noted Overflow alone).
    std::uint16_t elemKinds() const
    {
        using namespace elemprof;
        const std::uint16_t ep = i_ < code.elemProf.size() ? code.elemProf[i_] : 0;
        if ((ep & ~(kArray | kIntArray | kNumArray)) || noted(i_, graph::note::Miss | graph::note::Overflow))
            return ep;
        return ep & kArray ? kArray : ep & kNumArray ? kNumArray : ep;
    }
    /// The one kind of typed array that `met` names, and nothing else.
    static bool oneTyped(std::uint16_t met, ElemKind* kind)
    {
        *kind = met == elemprof::kUint8 ? ElemKind::Uint8 : met == elemprof::kInt32 ? ElemKind::Int32 : ElemKind::Float64;
        return met == elemprof::kUint8 || met == elemprof::kInt32 || met == elemprof::kFloat64;
    }
    /// The kinds of plain array the site has met: one class of them, or none for several.
    static bool oneClass(std::uint16_t ep, ObjClass* cls)
    {
        *cls = ep == elemprof::kIntArray ? ObjClass::IntArray : ep == elemprof::kNumArray ? ObjClass::NumArray : ObjClass::Array;
        return ep == 0 || ep == elemprof::kArray || ep == elemprof::kIntArray || ep == elemprof::kNumArray;
    }
    /// Whether an element's place has seen arrays of several classes and nothing else: a check that failed for one of them is learned from.
    bool severalClasses() const
    {
        const std::uint16_t ep = i_ < code.elemProf.size() ? code.elemProf[i_] : 0;
        ObjClass cls;
        return !(ep & ~(elemprof::kArray | elemprof::kIntArray | elemprof::kNumArray)) && !oneClass(ep, &cls);
    }
    /// What the place in hand found last under a private name, while objects of that shape live; null for no such place.
    const PrivateCache* privateSite()
    {
        if (!(code.flags & CodeBlock::kPrivate))
            return nullptr;
        const PrivateCache* const pc = code.privCacheAt(i_);
        return pc && pc->key && pc->shape && B.liveShape(pc->shape) ? pc : nullptr;
    }
    /// The object of a private name's place, its name and shape looked at; the check of the shape goes to `tok`.
    Id privateBase(const PrivateCache& pc, unsigned object, unsigned name, Id* tok)
    {
        const JSValue key = JSValue::cell(reinterpret_cast<CellPtr>(const_cast<void*>(pc.key)));
        B.holdValue(key);
        ckBits(asTag(reg(name)), key.bits);
        const Id o = asTag(reg(object));
        *tok = ckShape(o, pc.shape);
        return o;
    }
    /// Whether plain objects of shape `s` are lists of a length alone (`{ length: n }`): they have no name that a whole number could
    /// be, but on `Object.prototype`. (What has no `length` is a table that is being filled.)
    bool noNumbers(const Shape& s) const
    {
        bool list = false;
        if (s.isDictionary() || s.proto != B.vm_.protos.object)
            return false;
        for (const Shape* q = &s; q->count; q = q->parent) {
            list |= q->key == B.vm_.atoms.length;
            if (isString(JSValue::cell(q->key)))
                if (const StringView name = asString(JSValue::cell(q->key))->text(); name.empty() || name[0] < u'A')
                    return false;
        }
        return list;
    }
    /// What the place `o[k]` in hand found under one symbol or name in objects of one shape (`ElemCache`), while such objects live. Null
    /// for a place that has met more, and where `k` need not be a symbol.
    const ElemCache* keyedSite(Id k)
    {
        using namespace graph;
        if (i_ >= code.elemSite.size() || !code.elemSite[i_] || noted(i_, note::NotNum | note::Shape | note::Other | note::Miss))
            return nullptr;
        const ElemCache* one = nullptr;
        const ElemCache* const ways = &code.elemCaches[code.elemSite[i_] - 1];
        for (const ElemCache* w = ways; w != ways + ElemCache::kWays; ++w)
            if (w->key) {
                if (one)
                    return nullptr;
                one = w;
            }
        if (!one || one->getter || (one->validity && !one->validity->valid) || !B.liveShape(one->shape) || (one->next && !B.liveShape(one->next)))
            return nullptr;
        const JSValue key = JSValue::cell(one->key);
        if (at(k).op == NOp::KTag ? at(k).imm != key.bits : !isSymbol(key))
            return nullptr;
        B.holdValue(key);
        ckBits(k, key.bits);
        return one;
    }
    /// `#x = v` of a class body, and a private method: the field added the way the place added it last.
    bool defPrivate()
    {
        using namespace graph;
        const Ins& in = code.code[i_];
        const PrivateCache* pc = noted(i_, note::Shape | note::Other | note::Miss) ? nullptr : privateSite();
        if (!pc || !pc->next || !B.liveShape(pc->next) || pc->index >= B.liveShape(pc->shape)->aux)
            return false;
        Id tok;
        const Id o = privateBase(*pc, in.a, in.b, &tok);
        make1(NOp::CkFlags, 0, o, 0, cellflags::kIsProto | cellflags::kNotExtensible, tok);
        const Id v = make(NOp::StAdd, 0, o, asTag(reg(in.c)), tok);
        at(v).imm = std::uint64_t(pc->shape) << 32 | pc->index;
        at(v).aux = pc->next;
        return true;
    }
    /// Whether the getter `f` gives its `this` and does nothing else (`static get [Symbol.species]() { return this; }`).
    static bool givesThis(JSValue f)
    {
        if (!isFunction(f) || (static_cast<JSFunction*>(asObject(f))->flags & JSFunction::kNative))
            return false;
        const CodeBlock* const c = static_cast<JSFunction*>(asObject(f))->code;
        return (c->flags & CodeBlock::kStrict) && !(c->flags & (CodeBlock::kLazy | CodeBlock::kGenerator | CodeBlock::kAsync)) && c->code.size() >= 2 &&
               c->code[0].opcode() == Op::Mov && c->code[0].b == 0 && c->code[1].opcode() == Op::Ret && c->code[1].a == c->code[0].a;
    }
    /// `f[key]` of a function and a symbol, both known here: a data property, or a getter that gives `f`.
    bool symbolRead()
    {
        using namespace graph;
        const Ins& in = code.code[i_];
        const Id o = asTag(reg(in.b)), k = asTag(reg(in.c));
        if (at(o).op != NOp::KTag || at(k).op != NOp::KTag || !isSymbol(JSValue::raw(at(k).imm)) || !isFunction(JSValue::raw(at(o).imm)) ||
            noted(i_, note::Shape))
            return false;
        VM& vm = B.vm_;
        JSObject* const f = asObject(JSValue::raw(at(o).imm));
        const Key key = JSValue::raw(at(k).imm).asCell();
        JSObject* holder = f;
        std::uint8_t attrs = 0;
        const JSValue* slot = nullptr;
        for (; holder; holder = holder->proto(vm)) {
            if (holder->cls() != ObjClass::Function || holder->isDictionary(vm) || (static_cast<JSFunction*>(holder)->flags & JSFunction::kLazyProps))
                return false;
            if ((slot = holder->findOwn(vm, key, &attrs)))
                break;
        }
        if (!slot)
            return false;
        const JSValue got = (attrs & attr::kAccessor) ? reinterpret_cast<const GetterSetter*>(slot->asCell())->getter : *slot;
        if ((attrs & attr::kAccessor) && !givesThis(got))
            return false;
        const Id tok = ckShape(o, f->h.shape);
        const std::uint32_t index = std::uint32_t(holder->shapeOf(vm)->indexOf(key));
        Id v;
        if (holder == f) {
            v = ldSlot(o, f->h.shape, index, f->h.aux, tok);
        } else {
            const Id ok = ckValid(vm.validityOf(f->proto(vm)));
            B.holdValue(toJSValue(holder));
            v = ldSlot(konst(toJSValue(holder)), 0, index, holder->h.aux, ok);
        }
        if (attrs & attr::kAccessor) {
            B.holdValue(got);
            make1(NOp::CkPair, 0, v, got.bits, std::uint32_t(kGsGetter));
            v = o;
        }
        def(v);
        return true;
    }
    bool getElem()
    {
        using namespace graph;
        const Ins& in = code.code[i_];
        if (i_ == notGiven_) {
            def(konst(JSValue::undefined()));
            return true;
        }
        if (symbolRead())
            return true;
        if (const JSValue* const k = constant(asTag(reg(in.c))); k && isString(*k) && asString(*k)->interned) {
            std::uint32_t place;  // (`module.exports[name]` in a getter of a constant object)
            if (!arrayIndexOf(k->asCell(), &place) && constantRead(in.b, k->asCell(), -1))
                return true;
        }
        const std::uint16_t ep = elemKinds();
        const std::uint16_t named = elemprof::kNamed | elemprof::kOther;
        const std::uint16_t plain = elemprof::kArray | elemprof::kIntArray | elemprof::kNumArray;
        if (noted(i_, note::NotNum) && !noted(i_, note::Miss | note::Other) && ep && !(ep & ~plain) && (think(in.c) & ty::Str)) {
            // Arrays by names that are numbers (`for (i in a) a[i]`).
            def(callC(ty::Any & ~(ty::Hole | ty::Uninit | ty::Box), reinterpret_cast<std::uint64_t>(&graphReadKeyed), {CCallee::kVm, 0, 1}, asTag(reg(in.b)), asTag(reg(in.c))));
            return true;
        }
        if (const PrivateCache* pc = noted(i_, note::Other | note::Miss) ? nullptr : privateSite()) {
            if ((noted(i_, note::Shape) || pc->several) && B.megaTable()) {
                // Objects of several shapes (of classes that extend the one with the name): by the table.
                const Id o = asTag(reg(in.b));
                def(readTable(o, asTag(reg(in.c)), ckObj(o), 0));
                return true;
            }
            Id tok;
            const Id o = privateBase(*pc, in.b, in.c, &tok);
            def(ldSlot(o, pc->shape, pc->index, B.liveShape(pc->shape)->aux, tok));
            return true;
        }
        if (const ElemCache* const ec = keyedSite(asTag(reg(in.c)))) {
            const Id o = asTag(reg(in.b)), tok = ckShape(o, ec->shape);
            if (ec->holder && ec->holder == B.vm_.protos.array && ec->key == B.vm_.atoms.symIterator && B.liveShape(ec->shape)->proto == ec->holder && arraysWatched()) {
                const JSValue walk = *ec->holder->slotAt(ec->index);
                B.holdValue(walk);
                ckEpoch();
                def(konst(walk));
            } else if (ec->holder) {
                const Id ok = ckValid(ec->validity);
                B.holdValue(toJSValue(ec->holder));
                def(ldSlot(konst(toJSValue(ec->holder)), 0, ec->index, ec->holder->h.aux, ok));
            } else {
                def(ldSlot(o, ec->shape, ec->index, B.liveShape(ec->shape)->aux, tok));
            }
            return true;
        }
        if (noted(i_, note::Shape) && !noted(i_, note::NotNum | note::Other | note::Miss) && (ep & named) && !(ep & ~(named | plain)) && B.megaTable() &&
            (think(in.c) & (ty::Str | ty::Sym))) {
            // Objects of several shapes: by the table (the guess of one shape, `keyedSite`, may have come first).
            const Id o = asTag(reg(in.b));
            const Id v = readTable(o, asTag(reg(in.c)), ckType(o, ty::Cell), 0);
            at(v).cond = ep & plain ? kArrays : 0;
            def(v);
            return true;
        }
        if (noted(i_, note::NotNum | note::Other) || (noted(i_, note::Shape) && !severalClasses()))
            return false;
        const Id o = asTag(reg(in.b));
        if (ep == elemprof::kString) {
            if (noted(i_, note::Miss))
                return false;
            const Id s = ckType(o, ty::Str);
            const Id c = unitAt(o, index(in.c), s);
            def(make(NOp::CharStr, ty::Str, c));
            return true;
        }
        ElemKind kind;
        if (typedPastEnd(i_, false, &kind)) {
            const Id idx = index(in.c);
            Id data;
            const Id len = lengthTyped(o, kind, false, &data);
            const Id x = make(NOp::LdTypedOr, ty::Num, data, idx, len);
            at(x).aux = std::uint32_t(kind);
            at(x).flag = kFDirty;
            const Id v = make(NOp::NumOrUndef, ty::Num | ty::Undef, x, idx, len);
            pastEnd_.emplace_back(v, x);
            def(v);
            return true;
        }
        if (B.typedSiteKind(i_, false, &kind) && (kind >= ElemKind::BigInt64 || !noted(i_, note::Miss))) {
            if (kind >= ElemKind::BigInt64)
                return false;
            const Id idx = index(in.c);
            Id data;
            const Id in1 = inTyped(o, kind, idx, false, &data);
            def(ldTyped(data, idx, kind, in1, smallWords(i_)));
            return true;
        }
        if (const Id nth = listed(o, asTag(reg(in.c))); nth != kNo) {
            def(nth);
            return true;
        }
        if (ep && !(ep & ~named) && within(think(in.c), ty::Int) && !noted(i_, note::Miss | note::Shape)) {
            // A table of whole numbers. What is not in it is undefined while `Object.prototype` has no such name.
            const Id idx = index(in.c);
            const Id tok = ckCls(o, ObjClass::Plain);
            const bool bare = B.vm_.realms_.empty() && B.vm_.plainHoleStores();
            if (bare)
                ckValid(B.vm_.holeStoreCell());
            if (const Shape* const made = bare ? B.liveShape(shapeMade(in.b)) : nullptr; made && noNumbers(*made)) {
                // (`{ length: n }` made here has none.)
                ckShape(o, made->id);
                def(konst(JSValue::undefined()));
                return true;
            }
            const Id v = make(NOp::LdInt, ty::Any & ~(ty::Hole | ty::Uninit | ty::Box), o, idx, make(NOp::LdDict, 0, o, tok));
            at(v).in[3] = tok;
            at(v).aux = bare;
            def(v);
            return true;
        }
        if ((ep & named) && (ep & plain) && !(ep & ~(named | plain)) && (think(in.c) & (ty::Str | ty::Sym)) && !noted(i_, note::Miss)) {
            if (B.megaTable() && !noted(i_, note::Shape)) {
                const Id v = readTable(o, asTag(reg(in.c)), ckObj(o), 0);
                at(v).cond = kArrays;
                def(v);
                return true;
            }
            // Arrays and other objects by their names (`for (k in o) o[k]`).
            def(callC(ty::Any & ~(ty::Hole | ty::Uninit | ty::Box), reinterpret_cast<std::uint64_t>(&graphReadKeyed), {CCallee::kVm, 0, 1}, o, asTag(reg(in.c))));
            return true;
        }
        if (ep && !(ep & ~named)) {
            if (noted(i_, note::Miss) || !B.megaTable())
                return false;
            const Id tok = ckObj(o);
            def(readTable(o, asTag(reg(in.c)), tok, 0));
            return true;
        }
        const std::uint16_t numbers = elemprof::kFloat64 | elemprof::kInt32 | elemprof::kUint8 | elemprof::kOtherTyped;
        if (ep & ~(plain | numbers))
            return false;
        ObjClass cls;
        if (!oneClass(ep, &cls) || noted(i_, note::Miss)) {
            if (noted(i_, note::Miss) && noted(i_, note::Overflow))
                return false;
            // Of several classes, or with places nothing is at: one node looks at it all.
            const Id v = make(NOp::LdElemAny, ty::Any & ~(ty::Hole | ty::Uninit | ty::Box), o, index(in.c), ckCell(o));
            at(v).aux = ep & plain ? std::uint32_t(ep) : ep | std::uint32_t(elemprof::kArray);
            def(v);
            return true;
        }
        const Id idx = index(in.c);
        const Id tok = ckCls(o, cls);
        const Id len = make(NOp::LdLen, ty::Int, o, tok);
        const Id in1 = make(NOp::CkBound, 0, idx, len);
        const Id els = make(NOp::LdElems, 0, o, tok);
        if (cls == ObjClass::NumArray) {
            const Id v = make(NOp::LdElemF, ty::Num, els, idx, in1);
            make(NOp::CkHoleF, 0, v);
            def(v);
            return true;
        }
        const std::uint16_t t = cls == ObjClass::IntArray ? ty::Int | ty::Hole : (ty::Any & ~(ty::Uninit | ty::Box));
        const Id v = make(NOp::LdElem, t, els, idx, in1);
        const Id c = ckNot(v, kHole);
        if (cls == ObjClass::IntArray)
            def(make(NOp::UntagI32, ty::Int, v, c));
        else
            def(v);
        return true;
    }
    /// `{ [k]: v }` with a name: what the store of a name does, by the table, for an object that this code made. (A class's object may
    /// have a property that a store keeps as it is and a definition does not.)
    bool initElem()
    {
        using namespace graph;
        const Ins& in = code.code[i_];
        const Id o = asTag(reg(in.a));
        if (noted(i_, note::Miss) || at(o).op != NOp::NewObj || !(think(in.b) & (ty::Str | ty::Sym)))
            return false;
        storeByKey(o, 1);
        return true;
    }
    /// The object's property under the key in the register `b` gets the value in `c`: by the table, or the runtime.
    void storeByKey(graph::Id o, std::uint8_t how)
    {
        using namespace graph;
        const Ins& in = code.code[i_];
        const Id k = asTag(reg(in.b)), x = asTag(reg(in.c));
        const Id v = make(NOp::StPoly, 0, o, x, how == 1 && (think(in.b) & (ty::Str | ty::Sym)) ? ckType(o, ty::Cell) : ckObj(o));
        at(v).in[3] = k;
        at(v).aux = std::uint32_t(G.puts.size());
        at(v).cond = how;
        at(v).flag = kFMega;  // (`imm` 0: by the key)
        at(v).state = here();
        G.puts.emplace_back();
    }
    bool putElem()
    {
        using namespace graph;
        const Ins& in = code.code[i_];
        if (const PrivateCache* pc = noted(i_, note::Other | note::Miss) ? nullptr : privateSite()) {
            if (noted(i_, note::Shape) || pc->several)
                return false;
            Id tok;
            const Id o = privateBase(*pc, in.a, in.b, &tok);
            const std::uint32_t inside = B.liveShape(pc->shape)->aux;
            const Id x = asTag(reg(in.c));
            const Id out = pc->index >= inside ? make(NOp::LdOut, 0, o, tok) : kNo;
            const Id v = make(NOp::StSlot, 0, o, x, tok);
            at(v).in[3] = out;
            at(v).imm = std::uint64_t(pc->shape) << 32 | pc->index;
            at(v).aux = inside;
            return true;
        }
        if (const ElemCache* const ec = keyedSite(asTag(reg(in.b))); ec && (!ec->next || ec->index < B.liveShape(ec->shape)->aux)) {
            const Id o = asTag(reg(in.a)), x = asTag(reg(in.c)), tok = ckShape(o, ec->shape);
            const std::uint32_t inside = B.liveShape(ec->shape)->aux;
            if (ec->next) {
                if (ec->validity)
                    ckValid(ec->validity);
                make1(NOp::CkFlags, 0, o, 0, cellflags::kIsProto | cellflags::kNotExtensible, tok);
            }
            const Id out = !ec->next && ec->index >= inside ? make(NOp::LdOut, 0, o, tok) : kNo;
            const Id v = make(ec->next ? NOp::StAdd : NOp::StSlot, 0, o, x, tok);
            at(v).in[3] = out;
            at(v).imm = std::uint64_t(ec->shape) << 32 | ec->index;
            at(v).aux = ec->next ? ec->next : inside;
            if (ec->next)
                madeNow(in.a, ec->next);
            return true;
        }
        const std::uint16_t ep = elemKinds();
        const std::uint16_t plain = elemprof::kArray | elemprof::kIntArray | elemprof::kNumArray;
        const bool both = (ep & elemprof::kOther) && (ep & plain) && !(ep & ~(elemprof::kOther | plain));  // (`copy[key] = v` of arrays and objects)
        const bool byName = ep == elemprof::kOther && (think(in.b) & (ty::Str | ty::Sym));  // (objects of several shapes: by the table)
        if (noted(i_, note::NotNum | note::Other) || (noted(i_, note::Shape) && !severalClasses() && !byName))
            return false;
        const Id o = asTag(reg(in.a));
        ElemKind kind;
        if (B.typedSiteKind(i_, true, &kind)) {
            const bool past = typedPastEnd(i_, true, &kind);
            if ((noted(i_, note::Miss) && !past) || kind >= ElemKind::BigInt64 || kind == ElemKind::Uint8Clamped)
                return false;
            const bool flt = kind == ElemKind::Float32 || kind == ElemKind::Float64;
            if (!within(think(in.c), ty::Num | ty::Bool) && !(think(in.c) & ty::Num))
                return false;
            const Id idx = index(in.b);
            const Id x = flt ? asF64(reg(in.c)) : asBits(reg(in.c));
            Id data;
            const Id len = lengthTyped(o, kind, true, &data);
            if (!past)
                make(NOp::CkBound, 0, idx, len);
            const Id v = make(past ? NOp::StTypedOr : NOp::StTyped, 0, data, idx, x);
            if (past)
                at(v).in[3] = len;
            at(v).aux = std::uint32_t(kind);
            return true;
        }
        if (ep == elemprof::kOther || both) {
            // Objects without elements: by the table under the key, or the runtime.
            if (noted(i_, note::Miss))
                return false;
            if (!both && within(think(in.b), ty::Int) && !noted(i_, note::Shape)) {
                const Id idx = index(in.b), n = asTag(reg(in.c));
                const Id d = make(NOp::LdDict, 0, o, ckCls(o, ObjClass::Plain));
                const Id v = make(NOp::StInt, 0, o, idx, n);
                at(v).in[3] = d;
                at(v).state = here();
                return true;
            }
            storeByKey(o, both ? 2 : 1);
            return true;
        }
        ObjClass cls;
        const std::uint16_t numbers = elemprof::kFloat64 | elemprof::kInt32 | elemprof::kUint8 | elemprof::kOtherTyped;
        if (ep == (elemprof::kInt32 | elemprof::kUint8) && !noted(i_, note::Miss) && (think(in.c) & ty::Num)) {
            const Id idx = index(in.b);
            const Id x = asBits(reg(in.c));
            const Id tok = ckCell(o);
            const Id v = make(NOp::StTypedAny, 0, o, idx, x);
            at(v).in[3] = tok;
            at(v).state = here();
            return true;
        }
        if ((ep & ~(plain | numbers)) || (ep && !(ep & plain)))
            return false;
        const std::uint16_t tx = think(in.c);
        if (!oneClass(ep, &cls)) {
            // The most general of them in place (what arrays of whole numbers turn into), the others by the runtime.
            // (A way out of this very node notes both; a hole met by the node for one class is stored into here.)
            if (noted(i_, note::Miss) && noted(i_, note::Shape))
                return false;
            const Id idx = index(in.b);
            const Id x = asTag(reg(in.c));
            const Id tok = ckCell(o);
            const std::uint8_t rest = restHoles();
            const Id v = make(NOp::PutElem, 0, o, idx, x);
            at(v).flag |= rest;
            at(v).in[3] = tok;
            at(v).aux = 3;
            at(v).cond = std::uint8_t(ep & elemprof::kArray ? ObjClass::Array : ep & elemprof::kNumArray ? ObjClass::NumArray : ObjClass::IntArray);
            at(v).state = here();
            return true;
        }
        if (cls != ObjClass::Array && !noted(i_, note::Miss) && !(i_ < code.prof.size() && (code.prof[i_] & opt::kProfAppends))) {
            // A number over a number: no more than the store.
            const bool dbl = cls == ObjClass::NumArray;
            if (within(tx, dbl ? ty::Num : ty::Int)) {
                const Id idx = index(in.b);
                const Id x = dbl ? asF64(reg(in.c)) : asI32(reg(in.c), false);
                const Id tok = ckCls(o, cls);
                const Id in1 = make(NOp::CkBound, 0, idx, make(NOp::LdLen, ty::Int, o, tok));
                const Id els = make(NOp::LdElems, 0, o, tok);
                const Id old = make(dbl ? NOp::LdElemF : NOp::LdElem, dbl ? ty::Num : ty::Int | ty::Hole, els, idx, in1);
                if (i_ < code.prof.size() && (code.prof[i_] & opt::kProfFills))
                    make1(NOp::CkFill, 0, old, 0, dbl, o);
                else if (dbl)
                    make(NOp::CkHoleF, 0, old);
                else
                    ckNot(old, kHole);
                if (dbl)
                    make(NOp::CkHoleF, 0, x);  // (a hole's bits are those of a NaN)
                make(dbl ? NOp::StElemF : NOp::StElemI, 0, els, idx, x);
                return true;
            }
        }
        if (noted(i_, note::Miss) && noted(i_, note::Overflow))
            return false;
        const Id idx = index(in.b);
        // (A number leaves an array of numbers of its kind what it is.)
        const Node y = at(reg(in.c));
        const bool stays = cls == ObjClass::NumArray ? y.rep == Rep::F64 || within(y.type, ty::Num) : cls == ObjClass::IntArray ? y.type == ty::Int : true;
        const Id x = cls == ObjClass::NumArray && stays ? asF64(reg(in.c)) : asTag(reg(in.c));
        const Id tok = ckCls(o, cls);
        const std::uint8_t rest = restHoles();
        const Id v = make(NOp::PutElem, 0, o, idx, x);
        at(v).flag |= rest;
        at(v).in[3] = tok;
        at(v).aux = !stays;
        at(v).cond = std::uint8_t(cls);
        at(v).state = here();
        return true;
    }

    // ---- variables of closures ----
    std::vector<std::uint8_t> written_;  ///< per captured variable: the code writes it
    bool writesUpval(std::uint32_t k)
    {
        if (written_.empty()) {
            written_.assign(1, 0);
            for (std::uint32_t i = 0; i < code.code.size(); i = opt::nextOf(code, i))
                if (code.code[i].opcode() == Op::PutUpval) {
                    const std::size_t at = code.code[i].a & 0xFFFF;
                    written_.resize(std::max(written_.size(), at + 1));
                    written_[at] = 1;
                }
        }
        return (k & 0xFFFF) < written_.size() && written_[k & 0xFFFF];
    }
    bool getBox()
    {
        using namespace graph;
        const Ins& in = code.code[i_];
        std::uint64_t bits = 0;
        if (!(in.opcode() == Op::GetUpval && writesUpval(in.b)) && B.ssaUpvalConst(i_, &bits)) {
            ckEpoch();
            def(konst(JSValue::raw(bits)));
            return true;
        }
        const Id box = in.opcode() == Op::GetUpval ? make1(NOp::LdUpBox, ty::Box, kNo, in.b) : asTag(reg(in.b));
        if (const JSValue* const k = constant(box); k && !noted(i_, note::Shape | note::Miss)) {
            Box* const b = reinterpret_cast<Box*>(k->asCell());
            const JSValue v = b->value;
            if (!v.isUndefined() && !v.isHole() && !v.isUninit() && watchBox(b, v.bits)) {
                if (v.isCell())
                    B.holdValue(v);
                def(konst(v));
                return true;
            }
        }
        def(make(NOp::LdBox, ty::Any & ~ty::Box, box));
        return true;
    }
    bool putBox()
    {
        using namespace graph;
        const Ins& in = code.code[i_];
        const Id box = in.opcode() == Op::PutUpval ? make1(NOp::LdUpBox, ty::Box, kNo, in.a) : asTag(reg(in.a));
        const Id v = make(NOp::StBox, 0, box, asTag(reg(in.b)));
        at(v).state = here();
        return true;
    }
    /// Reads and writes of a generator's state. They stay where they are, in their order: nothing else in the graph knows it.
    void generatorState()
    {
        using namespace graph;
        const Ins& in = code.code[i_];
        const GenLayout& L = genLayout();
        const Op op = in.opcode();
        const bool reads = op == Op::GenAt || op == Op::GenGet || op == Op::GenFn;
        const Id gen = asTag(reg(reads ? in.b : in.a));
        const auto store = [&](std::int32_t field, unsigned bytes, std::uint64_t word, Id v = kNo) {
            const Id s = make1(NOp::StGen, 0, gen, word, std::uint32_t(field), v);
            at(s).cond = std::uint8_t(bytes);
        };
        switch (op) {
        case Op::GenAt: {
            const Id v = make1(NOp::LdGen, ty::Int, gen, 0, std::uint32_t(L.pcIndex));
            at(v).cond = 1;
            def(v);
            return;
        }
        case Op::GenGet: def(make1(NOp::LdGen, ty::Any, gen, 0, std::uint32_t(L.regs + 8 * in.c))); return;
        case Op::GenFn: def(make1(NOp::LdGen, ty::Any, gen, 0, std::uint32_t(L.callee))); return;
        case Op::GenPut: store(L.regs + 8 * in.b, 8, 0, asTag(reg(in.c))); return;
        case Op::GenRun: store(L.state, 1, L.running); return;
        case Op::GenRaw: store(L.raw, 1, 0, cmpBits(EQ, asTag(reg(in.b)), JSValue::int32(2).bits)); return;
        case Op::GenStop: store(L.pcIndex, 8, genStopWord(in.b, in.c & 0x7FFF, (in.c & 0x8000) != 0)); return;
        default:
            store(L.count, 4, 0);
            store(L.callee, 8, kUndefined);
            store(L.state, 1, L.done);
        }
    }
    bool getGlobal()
    {
        using namespace graph;
        std::uint64_t bits = 0;
        if (B.ssaGlobalConst(i_, &bits)) {
            ckEpoch();
            def(konst(JSValue::raw(bits)));
            return true;
        }
        if (!B.ssaGlobalFast(i_))
            return false;
        JSObject* g = B.vm_.global;
        std::uint8_t attrs = 0;
        JSValue* slot = B.vm_.globalVar(code, code.atoms[code.code[i_].b], &attrs);
        if (!slot || (attrs & attr::kAccessor))
            return false;
        JSValue* inl = g->inl();
        const std::uint32_t index = slot >= inl && slot < inl + g->h.aux ? std::uint32_t(slot - inl) : std::uint32_t(slot - g->slots) + g->h.aux;
        const Id tok = ckEpoch();
        def(ldSlot(konst(toJSValue(g)), 0, index, g->h.aux, tok));
        return true;
    }

    /// Whether the object that holds what a direct `eval` declares, or the global scope (null), has a variable.
    bool envHas()
    {
        using namespace graph;
        const Ins& in = code.code[i_];
        VM& vm = B.vm_;
        const Key name = code.atoms[in.c];
        const Id env = asTag(reg(in.b));
        if (noted(i_, note::Shape))
            return false;
        if (at(env).op == NOp::KTag && JSValue::raw(at(env).imm).isNull()) {
            if (!vm.globalVar(code, name))
                return false;
            ckEpoch();
            def(konst(JSValue::boolean(true)));
            return true;
        }
        // What `eval` declares in a function: most often nothing. Its shape says so.
        const JSValue now = at(env).op == NOp::KTag ? JSValue::raw(at(env).imm) : B.guessBefore(i_, in.b);
        if (!isObject(now) || asObject(now)->isDictionary(vm))
            return false;
        ckShape(env, asObject(now)->h.shape);
        def(konst(JSValue::boolean(asObject(now)->findOwn(vm, name) != nullptr)));
        return true;
    }

    /// A write of a global that has run here and that no code takes for a constant: from now on none will.
    bool putGlobal()
    {
        using namespace graph;
        VM& vm = B.vm_;
        const Ins& in = code.code[i_];
        std::uint8_t attrs = 0;
        JSObject* const g = vm.global;
        JSValue* const slot = vm.globalVar(code, code.atoms[in.a], &attrs);
        if (!slot || !(attrs & attr::kWritable) || (attrs & attr::kAccessor) || !code.globalRecAt(i_) || code.globalRecAt(i_)->epoch == kNo ||
            (g->rare() && g->rare()->watched))
            return false;
        const std::uint32_t index = vm.globalSlotIndex(slot);
        if (vm.globalWatch && index < VM::kWatchable) {
            if (vm.globalWatch[index] & VM::kWatched)
                return false;
            vm.globalWatch[index] |= VM::kNotConstant;
        }
        const Id tok = ckEpoch(), o = konst(toJSValue(g)), x = asTag(reg(in.b));
        const Id v = make(NOp::StSlot, 0, o, x, tok);
        const Id out = index >= g->h.aux ? ldOut(o, tok, v) : kNo;
        at(v).in[3] = out;
        at(v).imm = index;
        at(v).aux = g->h.aux;
        return true;
    }

    // ---- calls ----
    /// The native the call in hand most likely calls: a method of a string or a number, or what the register was read from.
    JSFunction* nativeGuess()
    {
        using namespace graph;
        const Ins& in = code.code[i_];
        if (in.opcode() != Op::Call && in.opcode() != Op::CallSpread)
            return nullptr;
        const Id fv = reg(in.b);  // (a method the shape of its object settles)
        JSValue g = at(fv).op == NOp::KTag ? JSValue::raw(at(fv).imm) : B.guessBefore(i_, in.b);
        for (std::uint32_t j = i_; !isFunction(g) && j-- > 0;) {
            if (code.code[j].opcode() == Op::Cache)
                continue;
            const auto& wr = F.eff[j].wr;
            if (std::find(wr.begin(), wr.end(), std::uint16_t(in.b)) == wr.end())
                continue;
            if (code.code[j].opcode() != Op::GetProp)
                break;
            const std::uint16_t t = think(in.b + 1u);
            const JSValue base = B.guessBefore(j, code.code[j].b);
            JSObject* const o = isObject(base) ? asObject(base) : within(t, ty::Str) ? B.vm_.protos.string : within(t, ty::Num) ? B.vm_.protos.number : nullptr;
            std::uint8_t attrs = 0;
            const JSValue* slot = o ? o->findOwn(B.vm_, code.atoms[code.code[j].c], &attrs) : nullptr;
            // `re.exec`, `text.match`: what has the method is not known, but few others have one of that name.
            for (JSObject* const proto : {B.vm_.protos.regexp, B.vm_.protos.string}) {
                if (slot || !proto || !(t & (proto == B.vm_.protos.regexp ? ty::Obj : ty::Str)))
                    continue;
                slot = proto->findOwn(B.vm_, code.atoms[code.code[j].c], &attrs);
                if (slot && !(isFunction(*slot) && asObject(*slot)->rare() && regexpCallOf(static_cast<JSFunction*>(asObject(*slot)), in.c)))
                    slot = nullptr;
            }
            if (slot && !(attrs & attr::kAccessor))
                g = *slot;
            break;
        }
        if (!isFunction(g))
            return nullptr;
        auto* f = static_cast<JSFunction*>(asObject(g));
        return (f->flags & JSFunction::kNative) && !otherRealm(B.vm_, f) && f->rare() && f->rare()->boundTarget.isUndefined() ? f : nullptr;
    }
    static SCRIPT_JIT_ABI std::uint64_t graphObjectToString(VM* vm, std::uint64_t self) noexcept
    {
        const JSValue w[1] = {JSValue::raw(self)};
        return scriptVmObjectToString(vm, w, 0);
    }
    Id hasOwn(Id o, Id key)
    {
        if (const Id yes = listed(o, key, true); yes != graph::kNo)
            return yes;
        const Id tok = ckObj(o);
        return make(graph::NOp::HasOwn, graph::ty::Bool, o, key, tok);
    }
    /// The iterator that the native `f` makes for the array or other object `self`.
    void arrayIterator(JSFunction* f, Id self)
    {
        ckObj(self);
        def(callC(graph::ty::Obj, reinterpret_cast<std::uint64_t>(&bi::newArrayIterator),
                  {graph::CCallee::kVm, 0, graph::CCallee::kImm + std::int64_t(reinterpret_cast<std::intptr_t>(f->rare()->nativeData))}, self));
    }
    /// The one function known that the ways to a join bring to the register `r`, if there is one.
    JSValue broughtTo(unsigned r) const
    {
        const Id v = F.real(name_[r]);
        JSValue f = JSValue::undefined();
        for (const Input& x : inputs_)
            if (x.phi == v && G.nodes[x.value].op == graph::NOp::KTag && isFunction(JSValue::raw(G.nodes[x.value].imm))) {
                if (isFunction(f) && f.bits != G.nodes[x.value].imm)
                    return JSValue::undefined();
                f = JSValue::raw(G.nodes[x.value].imm);
            }
        return f;
    }
    /// `f.call(that, ...)` of a native `f` that is asked in place: `hasOwnProperty` and `toString` of `Object.prototype`, and
    /// the iterators of arrays.
    bool viaCall()
    {
        using namespace graph;
        const Ins& in = code.code[i_];
        if (noted(i_, note::Shape | note::Miss) || in.c < 1 || in.c > 2 || !B.vm_.protos.function)
            return false;
        const Node& fn = at(reg(in.b + 1u));
        JSValue g = fn.op == NOp::KTag ? JSValue::raw(fn.imm) : B.guessBefore(i_, in.b + 1u);
        if (!isFunction(g))
            g = broughtTo(in.b + 1u);
        if (!isFunction(g) || !(static_cast<JSFunction*>(asObject(g))->flags & JSFunction::kNative) || otherRealm(B.vm_, static_cast<JSFunction*>(asObject(g))))
            return false;
        const Rare* const r = static_cast<JSFunction*>(asObject(g))->rare();
        const bool own = r && r->direct == scriptVmHasOwnProperty && in.c == 2;
        const bool walk = r && r->native == bi::arrayIteratorNative() && in.c == 1 && (think(in.b + 2u) & ty::Obj);
        if (!own && !walk && !(r && r->direct == scriptVmObjectToString && in.c == 1))
            return false;
        const JSValue* const call = B.vm_.protos.function->findOwn(B.vm_, asCell(B.vm_.ctx.intern(StringView(u"call"))));
        if (!call || !isFunction(*call) || !asObject(*call)->rare() || asObject(*call)->rare()->native != B.vm_.functionCallNative)
            return false;
        B.holdValue(*call);
        B.holdValue(g);
        ckBits(asTag(reg(in.b)), call->bits);
        ckBits(asTag(reg(in.b + 1u)), g.bits);
        const Id self = asTag(reg(in.b + 2u));
        if (walk)
            return arrayIterator(static_cast<JSFunction*>(asObject(g)), self), true;
        def(own ? hasOwn(self, asTag(reg(in.b + 3u)))
                : callC(ty::Str, reinterpret_cast<std::uint64_t>(&graphObjectToString), {CCallee::kVm, 0}, self));
        return true;
    }
    /// A function without arguments of its own to put first that `bind` made: its call is one of what it is bound to, on what it is
    /// bound to. The two registers of the call's window say so from here to its end, and the code as it was for an exit.
    void bareCall()
    {
        using namespace graph;
        const Ins& in = code.code[i_];
        if (in.opcode() != Op::Call || noted(i_, note::Shape))
            return;
        const Node fn = at(reg(in.b));
        const JSValue g = fn.op == NOp::KTag ? JSValue::raw(fn.imm) : B.guessBefore(i_, in.b);
        if (!isFunction(g) || !(static_cast<JSFunction*>(asObject(g))->flags & JSFunction::kNative) || otherRealm(B.vm_, static_cast<JSFunction*>(asObject(g))))
            return;
        const Rare* const r = static_cast<JSFunction*>(asObject(g))->rare();
        if (!r || !isFunction(r->boundTarget) || (r->boundArgs && r->boundArgs->length) || otherRealm(B.vm_, static_cast<JSFunction*>(asObject(r->boundTarget))) ||
            (i_ && code.code[i_ - 1u].opcode() == Op::SetEvalScope))
            return;
        B.holdValue(g);
        ckBits(asTag(reg(in.b)), g.bits);
        tell(in.b, r->boundTarget, r->boundThis);
    }
    void tell(unsigned r, JSValue a, JSValue b)
    {
        const Id x = konst(a), y = konst(b);
        B.toldAt_ = i_;
        B.toldReg_ = toldReg_ = r;
        B.told_[0] = a;
        B.told_[1] = b;
        told_[0] = x;
        told_[1] = y;
    }
    void untell()
    {
        B.toldAt_ = ~0u;
        toldReg_ = ~2u;
    }
    /// `f.call(that, ...)` of a native `f`: what the call of `f` itself is made into, whose window begins one register later.
    bool nativeVia()
    {
        using namespace graph;
        const Ins& in = code.code[i_];
        if (in.opcode() != Op::Call || noted(i_, note::Shape | note::Miss) || in.c < 1 || !isCall(reg(in.b)))
            return false;
        const Node fn = at(reg(in.b + 1u));
        const JSValue g = fn.op == NOp::KTag ? JSValue::raw(fn.imm) : B.guessBefore(i_, in.b + 1u);
        if (!isFunction(g) || !(static_cast<JSFunction*>(asObject(g))->flags & JSFunction::kNative) || otherRealm(B.vm_, static_cast<JSFunction*>(asObject(g))) ||
            !static_cast<JSFunction*>(asObject(g))->rare() || !static_cast<JSFunction*>(asObject(g))->rare()->boundTarget.isUndefined())
            return false;
        const JSValue call = B.guessBefore(i_, in.b);
        B.holdValue(call);
        B.holdValue(g);
        ckBits(asTag(reg(in.b)), call.bits);
        ckBits(asTag(reg(in.b + 1u)), g.bits);
        const unsigned from = toldReg_;
        const Id was0 = told_[0], was1 = told_[1], that = reg(in.b + 2u);
        tell(in.b + 1u, g, JSValue::undefined());
        told_[1] = that;
        B.told_[1] = at(that).op == NOp::KTag ? JSValue::raw(at(that).imm) : JSValue::undefined();
        bool done;
        {
            // (No other thread reads the instruction now but for a job that was dropped.)
            struct Window
            {
                Ins& now;
                const Ins was;
                ~Window() { now = was; }
            } w{const_cast<Ins&>(in), in};
            ++w.now.b;
            --w.now.c;
            done = mathCall() || nativeCall() || tameCall() || directCall();
        }
        if (!done) {
            untell();
            toldReg_ = from;
            told_[0] = was0;
            told_[1] = was1;
        }
        return done;
    }
    /// Whether `v` is `Function.prototype.call`, as far as anyone knows.
    bool isCall(Id v)
    {
        const JSValue* const call = B.vm_.protos.function ? B.vm_.protos.function->findOwn(B.vm_, asCell(B.vm_.ctx.intern(StringView(u"call")))) : nullptr;
        const JSValue g = at(v).op == graph::NOp::KTag ? JSValue::raw(at(v).imm) : B.guessBefore(i_, code.code[i_].b);
        return call && isFunction(*call) && g.bits == call->bits && asObject(*call)->rare() && asObject(*call)->rare()->native == B.vm_.functionCallNative;
    }
    /// A native that runs no script here: what is known of memory stays.
    bool tameCall()
    {
        using namespace graph;
        const Ins& in = code.code[i_];
        JSFunction* const f = noted(i_, note::Shape) || in.c > 4 ? nullptr : nativeGuess();
        if (!f || !(f->flags & (JSFunction::kLeaf | JSFunction::kTame)))
            return false;
        const bool leaf = (f->flags & JSFunction::kLeaf) != 0;
        if ((leaf || in.c > 2) && B.toldAt_ == i_)
            return false;  // (`quiet` runs the instruction as it is)
        for (unsigned k = 1; k < in.c + 2u && !leaf; ++k)
            if (!(think(in.b + k) & ty::Prim))
                return false;
        B.holdValue(toJSValue(f));
        ckBits(asTag(reg(in.b)), toJSValue(f).bits);
        if (f->rare()->native == mathRandomNative()) {
            def(make(NOp::RandomF, ty::Num));
            return true;
        }
        for (unsigned k = 1; k < in.c + 2u && !leaf; ++k)
            prim(in.b + k);
        if (!leaf && in.c <= 2) {
            const auto arg = [&](unsigned k) { return k <= in.c ? asTag(reg(in.b + 1u + k)) : konst(JSValue::undefined()); };
            static constexpr std::uint16_t kTypes[] = {ty::Prim, ty::Str, ty::Bool, ty::Num};
            const bool slice = f->rare()->native == stringSliceNative();
            const auto fn = slice ? kSlices[reinterpret_cast<std::uintptr_t>(f->rare()->nativeData)] : &graphTame;
            const Id v = pureC(kTypes[tameAnswers(f)], reinterpret_cast<std::uint64_t>(fn),
                               {CCallee::kVm, 0, 1, 2, CCallee::kImm + std::int64_t(reinterpret_cast<std::uint64_t>(f)), CCallee::kImm + in.c}, arg(0), arg(1), arg(2));
            if (slice && in.c && (think(in.b + 1u) & ty::Str) && (think(in.b + 2u) & ty::Num) && (in.c == 1 || (think(in.b + 3u) & (ty::Num | ty::Undef))))
                at(v).imm = 1 + std::uint64_t(reinterpret_cast<std::uintptr_t>(f->rare()->nativeData));  // (`sliceTests`)
            at(v).cond = slice && within(at(arg(1)).type | at(arg(2)).type, ty::Int | ty::Undef);  // (it throws for no such place)
            def(v);
            return true;
        }
        quiet(ty::Prim);
        return true;
    }
    bool mathCall()
    {
        using namespace graph;
        const Ins& in = code.code[i_];
        JSFunction* f = noted(i_, note::Shape | note::NotNum) ? nullptr : B.ssaMathCallee(i_);
        if (!f && in.c && in.c <= 3 && !noted(i_, note::Shape | note::NotNum)) {
            f = nativeGuess();
            const MathOp m = f ? mathOp(f->rare()->native, f->rare()->nativeData) : MathOp::None;
            if (m == MathOp::None || m >= MathOp::Min || m == MathOp::Imul)
                f = nullptr;
        }
        if (!f && in.c == 1 && !noted(i_, note::Shape | note::NotNum) && !nativeGuess() && !isFunction(B.guessBefore(i_, in.b)) && i_ < code.callProf.size() && !code.callProf[i_] &&
            (prof(i_) & 3) &&  // (it has given a number)
            (think(in.b) & ty::Obj) && (think(in.b + 2u) & ty::Num)) {
            // A variable's, never a script function so far: the functions of `Math` are the ones worth a guess.
            const Id fn = make(NOp::MathFn, 0, asTag(reg(in.b)));
            const Id v = make(NOp::CallF1, ty::Num, asF64(reg(in.b + 2u)), fn);
            at(v).flag |= kFDirty | kFImm;
            def(v);
            return true;
        }
        if (!f && in.c == 2 && !noted(i_, note::Shape | note::NotNum) && (think(in.b + 2u) & ty::Num) && (think(in.b + 3u) & ty::Num)) {
            JSFunction* const g = nativeGuess();
            const FastNative nat = g ? g->rare()->native : nullptr;
            const std::uint64_t two = !g ? 0 : nat == mathPowNative() ? reinterpret_cast<std::uint64_t>(&graphPower)  // (`powerOf`)
                                             : nat == mathAtan2Native() ? reinterpret_cast<std::uint64_t>(&mathAtan2Of)
                                             : nat == mathHypotNative() ? reinterpret_cast<std::uint64_t>(&mathHypotOf) : 0;
            if (two) {
                B.holdValue(toJSValue(g));
                ckBits(asTag(reg(in.b)), toJSValue(g).bits);
                const Id x = asF64(reg(in.b + 2u)), y = asF64(reg(in.b + 3u));
                Id v = kNo;
                if (nat == mathPowNative()) {
                    v = powerOf(x, y);
                } else {
                    v = make(NOp::CallF2, ty::Num, x, y);
                    at(v).imm = two;
                }
                def(prof(i_) == 1 && !noted(i_, note::NotInt | note::Overflow) ? make(NOp::F2I, ty::Int, v) : v);
                return true;
            }
        }
        if (!f)
            return false;
        const MathOp m = mathOp(f->rare()->native, f->rare()->nativeData);
        if (m == MathOp::None)
            return false;
        const unsigned given = m == MathOp::Min || m == MathOp::Max || m == MathOp::Imul ? in.c : 1u;  // (what it looks at)
        for (unsigned k = 0; k < given; ++k)
            if (!(think(in.b + 2u + k) & (ty::Num | ty::Bool)))
                return false;
        B.holdValue(toJSValue(f));
        ckBits(asTag(reg(in.b)), toJSValue(f).bits);
        const unsigned r = in.b + 2u;
        if (m == MathOp::Imul) {
            def(make(NOp::MulI, ty::Int, asBits(reg(r)), asBits(reg(r + 1))));
            return true;
        }
        if (m == MathOp::Clz32) {
            def(make(NOp::ClzI, ty::Int, asBits(reg(r))));
            return true;
        }
        bool ints = !noted(i_, note::NotInt | note::Overflow);
        for (unsigned k = 0; k < given; ++k)
            ints = ints && within(think(r + k), ty::Int);
        if (m == MathOp::Min || m == MathOp::Max) {
            const bool less = m == MathOp::Min;
            Id v = ints ? asI32(reg(r)) : asF64(reg(r));
            for (unsigned k = 1; k < in.c; ++k)
                v = ints ? make(less ? NOp::MinI : NOp::MaxI, ty::Int, v, asI32(reg(r + k))) : make(less ? NOp::MinF : NOp::MaxF, ty::Num, v, asF64(reg(r + k)));
            def(v);
            return true;
        }
        if (ints && (m == MathOp::Floor || m == MathOp::Ceil || m == MathOp::Trunc || m == MathOp::Round)) {
            def(asI32(reg(r)));
            return true;
        }
        if (ints && m == MathOp::Abs) {
            def(make(NOp::AbsIO, ty::Int, asI32(reg(r))));
            return true;
        }
        const Id x = asF64(reg(r));
        NOp op = NOp::Dead;
        switch (m) {
        case MathOp::Floor: op = NOp::FloorF; break;
        case MathOp::Ceil: op = NOp::CeilF; break;
        case MathOp::Trunc: op = NOp::TruncFF; break;
        case MathOp::Round: op = NOp::RoundF; break;
        case MathOp::Sqrt: op = NOp::SqrtF; break;
        case MathOp::Abs: op = NOp::AbsF; break;
        case MathOp::Fround: op = NOp::FroundF; break;
        default: break;
        }
        Id v;
        if (op == NOp::Dead) {
            v = make(NOp::CallF1, ty::Num, x);
            at(v).imm = reinterpret_cast<std::uint64_t>(f->rare()->nativeData);
            at(v).flag |= kFDirty;
        } else {
            v = make(op, ty::Num, x);
        }
        // What it has made so far is an int32 each time: one from here on.
        if (prof(i_) == 1 && !noted(i_, note::NotInt | note::Overflow) && (op == NOp::FloorF || op == NOp::CeilF || op == NOp::TruncFF || op == NOp::RoundF))
            v = make(NOp::F2I, ty::Int, v);
        def(v);
        return true;
    }
    /// Whether `v` is the RegExp of a literal's site, as `literalRegExp` gives it.
    bool ofSite(Id v)
    {
        RegExpKnown known;
        return at(v).op == NOp::KTag && regexpKnown(JSValue::raw(at(v).imm), &known);
    }
    /// Notes for the emitter that the call `v` is `exec` (1), `test` (2) or `match` (3) of the RegExp `re`.
    void regexpCall(Id v, std::uint8_t kind, Id re)
    {
        graph::CCallee& c = G.callees[at(v).aux];
        c.regexp = kind;
        c.header = regexpHeader(B.vm_);
        RegExpKnown known;
        if (at(re).op == graph::NOp::KTag && regexpKnown(JSValue::raw(at(re).imm), &known) && !known.moves) {
            c.site = true;
            c.starts = known.starts;
            if (c.starts)
                std::copy_n(c.starts, std::size(c.units), c.units);
        }
    }
    /// The one RegExp of a literal's site as a constant: for `test` or `exec` (`SharedRegExp`), or as the first argument of a
    /// method of strings that does not show it to the program.
    bool literalRegExp()
    {
        using namespace graph;
        const Ins& in = code.code[i_];
        const bool shared = in.opcode() == Op::SharedRegExp;
        const JSValue pattern = code.consts[in.b], flags = code.consts[in.c];
        if (noted(i_, note::Shape))
            return false;
        if (!shared) {
            if (!B.vm_.shareMatchLiterals || !regExpArgument(&in) || asString(flags)->text().find(u'y') != StringView::npos)
                return false;
            const Node f = at(asTag(reg(in.a - 2u)));
            if (f.op != NOp::KTag || std::none_of(std::begin(B.vm_.regexpTakers), std::end(B.vm_.regexpTakers), [&](JSValue t) { return t.bits == f.imm; }))
                return false;
        }
        JSValue site;
        if (!regexpOfSite(B.vm_, pattern, flags, &site))
            return false;
        if (!shared)
            ckType(asTag(reg(in.a - 1u)), ty::Str);
        B.holdValue(site);
        ckEpoch();
        def(konst(site));
        return true;
    }
    /// The call of a function of numbers through its second way in, when what the arguments have been are numbers.
    bool numberCall(JSFunction* f, const Context::NumberEntry& entry)
    {
        using namespace graph;
        using Entry = Context::NumberEntry;
#if defined(_WIN32) && defined(__x86_64__)
        return false;  // (the call passes its arguments in the System V registers)
#endif
        const Ins& in = code.code[i_];
        for (unsigned k = 0; k < entry.count; ++k)
            if (!(think(in.b + 2u + k) & ty::Num) || at(reg(in.b + 2u + k)).type == ty::Bool || noted(i_, note::NotNum))
                return false;
        B.holdValue(toJSValue(f));
        ckBits(asTag(reg(in.b)), toJSValue(f).bits);
        graph::List<Id> args;
        for (unsigned k = 0; k < entry.count; ++k)
            args.push_back(entry.params[k] == Entry::Int32 ? asBits(reg(in.b + 2u + k)) : asF64(reg(in.b + 2u + k)));
        const std::uint16_t type = entry.result == Entry::Int32 ? ty::Int : entry.result == Entry::Bool ? ty::Bool : ty::Num;
        const Id v = make(NOp::CallN, entry.result == Entry::None ? 0 : type);
        at(v).imm = reinterpret_cast<std::uint64_t>(&entry);
        at(v).ext = std::uint32_t(G.lists.size());
        G.lists.push_back(std::move(args));
        if (entry.result != Entry::None)
            at(v).rep = type == ty::Num ? Rep::F64 : Rep::I32;
        if (type == ty::Num)
            at(v).flag |= kFDirty;
        def(entry.result == Entry::None ? konst(JSValue::undefined()) : v);
        return true;
    }
    Id callC(std::uint16_t type, std::uint64_t fn, graph::List<std::int64_t> args, Id a, Id b = kNo, Id c = kNo, Id d = kNo)
    {
        using namespace graph;
        const Id v = make(NOp::CallC, type, a, b, c, d);
        at(v).aux = std::uint32_t(G.callees.size());
        G.callees.push_back(CCallee{fn, std::move(args)});
        return v;
    }
    /// The same of a function that reads and changes nothing a program can change (`Op::PureC`): one call for all that are given the same.
    Id pureC(std::uint16_t type, std::uint64_t fn, graph::List<std::int64_t> args, Id a, Id b = kNo, Id c = kNo, Id d = kNo)
    {
        const Id v = make(graph::NOp::PureC, type, a, b, c, d);
        const auto same = std::find_if(G.callees.begin(), G.callees.end(), [&](const graph::CCallee& x) { return x.fn == fn && x.args == args; });
        at(v).aux = std::uint32_t(same - G.callees.begin());
        if (same == G.callees.end())
            G.callees.push_back(graph::CCallee{fn, std::move(args)});
        return v;
    }
    /// A native that runs no script for what is no object (`JSFunction::kTame`) called with such values: 0 when it threw (the call
    /// is then made again outside).
    static SCRIPT_JIT_ABI std::uint64_t graphTame(VM* vm, std::uint64_t self, std::uint64_t a, std::uint64_t b, std::uint64_t f, std::uint64_t argc) noexcept
    {
        auto* const fn = reinterpret_cast<JSFunction*>(f);
        const Rare* const r = fn->rare();
        const JSValue all[3] = {JSValue::raw(self), JSValue::raw(a), JSValue::raw(b)};
        if (r->direct)
            if (const std::uint64_t answer = r->direct(vm, all, std::uint32_t(argc)))
                return answer;
        const JSValue saved = std::exchange(vm->newTarget, JSValue::undefined());
        vm->nativeCallee = fn;
        std::uint64_t answer = 0;
        try {
            const JSValue v = r->native(*vm, all[0], all + 1, std::uint32_t(argc), r->nativeData);
            if (v.isException())
                vm->clearException();
            else
                answer = v.bits;
        } catch (...) {
        }
        vm->newTarget = saved;
        return answer;
    }
    /// `graphTame` of `slice`, `substring` and `substr`: with whole numbers no native is called.
    template <int How>
    static SCRIPT_JIT_ABI std::uint64_t graphSlice(VM* vm, std::uint64_t self, std::uint64_t a, std::uint64_t b, std::uint64_t f, std::uint64_t argc) noexcept
    {
        const std::uint64_t part = bi::sliceOf<How>(*vm, JSValue::raw(self), JSValue::raw(a), JSValue::raw(b));
        return part ? part : graphTame(vm, self, a, b, f, argc);
    }
    static constexpr std::uint64_t (SCRIPT_JIT_ABI *kSlices[])(VM*, std::uint64_t, std::uint64_t, std::uint64_t, std::uint64_t, std::uint64_t) noexcept = {
        &graphSlice<0>, &graphSlice<1>, &graphSlice<2>};
    /// The unit of the string `s` at `at`, inside it (`tok` says that it is a string): its length and the place of its text are values
    /// of their own, which a loop has before it and the next read has already.
    Id unitAt(Id s, Id at, Id tok)
    {
        const Id in1 = make(NOp::CkBound, 0, at, make(NOp::LdStrLen, graph::ty::Int, s, tok));
        const Id v = make(NOp::LdUnit, graph::ty::Int, make(NOp::LdText, 0, s, tok), at, in1);
        this->at(v).in[3] = s;
        return v;
    }
    /// A primitive value as a piece of a template: a name, but for a string and a number.
    static SCRIPT_JIT_ABI std::uint64_t graphPiece(VM* vm, std::uint64_t a) noexcept
    {
        const JSValue v = JSValue::raw(a);
        return v.isNumber() || v.isCell() ? a : toStringValue(*vm, v).bits;
    }
    /// `Number(a)`: 0 for a symbol, a BigInt and an object.
    static SCRIPT_JIT_ABI std::uint64_t graphToNumber(VM* vm, std::uint64_t a) noexcept
    {
        const JSValue v = JSValue::raw(a);
        double d;
        if (v.isNumber())
            return a;
        if (v.isCell() && !isString(v))
            return 0;
        if (const StringCell* const s = v.isCell() ? asString(v) : nullptr; s && s->length && s->length < 9 && !(s->bits & (StringCell::kRope | StringCell::kLatin1))) {
            // A few digits.
            const Char* const text = s->text().data();
            std::uint32_t k = 0, i = 0;
            for (; i < s->length && std::uint32_t(text[i] - u'0') < 10; ++i)
                k = k * 10 + std::uint32_t(text[i] - u'0');
            if (i == s->length)
                return JSValue::int32(std::int32_t(k)).bits;
        }
        try {
            return toNumber(*vm, v, &d) ? JSValue::boxNumber(d).bits : 0;
        } catch (...) {
            return 0;
        }
    }
    /// `Math.max` (`max`) or `Math.min` of the elements of a plain array: a number, or 0 for a list that is not one of numbers.
    static SCRIPT_JIT_ABI std::uint64_t graphMostOf(VM* vm, std::uint64_t list, std::uint64_t max) noexcept
    {
        const JSValue v = JSValue::raw(list);
        if (!arrayIterationIntact(*vm, v))
            return 0;
        const auto* const a = static_cast<const JSArray*>(asObject(v));
        if (a->boxed() && a->packed < a->length)
            return 0;
        double most = max ? -INFINITY : INFINITY;
        for (std::uint32_t i = 0; i < a->length; ++i) {
            const JSValue x = a->get(i);
            if (x.isHole())
                return 0;
            const double d = x.asNumber();
            if (d != d)
                return JSValue::boxNumber(d).bits;
            if (max ? d > most || (d == most && !std::signbit(d)) : d < most || (d == most && std::signbit(d)))
                most = d;
        }
        return JSValue::boxNumber(most).bits;
    }
    /// `Math.max(...list)`: the array of all arguments (`CallSpread` with 0), or the list itself.
    bool spreadCall()
    {
        using namespace graph;
        const Ins& in = code.code[i_];
        if (in.c > 1 || noted(i_, note::Shape | note::Miss))
            return false;
        JSFunction* const f = nativeGuess();
        const MathOp op = f && f->rare() ? mathOp(f->rare()->native, f->rare()->nativeData) : MathOp::None;
        if (op != MathOp::Max && op != MathOp::Min)
            return false;
        B.holdValue(toJSValue(f));
        ckBits(asTag(reg(in.b)), toJSValue(f).bits);
        def(callC(ty::Num, reinterpret_cast<std::uint64_t>(&graphMostOf), {CCallee::kVm, 0, CCallee::kImm + (op == MathOp::Max)}, asTag(reg(in.b + 2u))));
        return true;
    }
    /// `i.next()` of the iterator in the register after the callee's, where `f` is the `next` of the iterators of `family`.
    bool nextOf(JSFunction* f, int family)
    {
        using namespace graph;
        const unsigned callee = code.code[i_].b;
        const Id o = asTag(reg(callee + 1u));
        B.holdValue(toJSValue(f));
        ckBits(asTag(reg(callee)), toJSValue(f).bits);
        Id v;
        if (family == bi::kArrayIterator && !noted(i_, note::Other)) {
            // Along the values of an array: in place.
            const ArrayIterLayout A = bi::arrayIterLayout();
            const auto is = [&](std::int32_t field, int value) {
                const Id c = make(NOp::CkI, 0, asI32(iterField(o, field, 2)), kint(value));
                at(c).cond = EQ;
                at(c).flag |= kFFirst;  // (`note::Other`)
            };
            ckCls(o, ObjClass::Iterator);
            make1(NOp::CkFlags, 0, o, 0, cellflags::kHasRare);  // (its state is in its cell)
            is(iterLayout().how, A.arrayValues);
            is(A.finished, 0);
            const Id a = iterField(o, A.target, 0), at0 = asI32(iterField(o, A.index, 1));
            v = make(NOp::LdElemAny, ty::Any & ~(ty::Uninit | ty::Box), a, at0, ckCell(a));
            at(v).aux = elemprof::kArray | elemprof::kIntArray | elemprof::kNumArray;
            at(v).cond = 1;
            const Id none = cmpBits(EQ, v, kHole), after = make(NOp::AddI, ty::Int, at0, make(NOp::XorI, ty::Int, none, kint(1)));
            at(make1(NOp::StGen, 0, o, 0, std::uint32_t(A.index), after)).cond = 4;
            at(make1(NOp::StGen, 0, o, 0, std::uint32_t(A.finished), none)).cond = 1;
        } else {
            v = callC(ty::Any & ~(ty::Uninit | ty::Box), reinterpret_cast<std::uint64_t>(&bi::iteratorStepTame), {CCallee::kVm, 0, CCallee::kImm + family}, o);
        }
        const Id given[2] = {make(NOp::Unhole, ty::Any & ~(ty::Hole | ty::Uninit | ty::Box), v), asTag(cmpBits(EQ, v, kHole))};
        const std::uint32_t shape = B.vm_.iterResultShape;
        const Id r = newObject(shape, 2 | 3u << 8);
        for (std::uint32_t k = 0; k < 2; ++k) {
            const Id s = make(NOp::StSlot, 0, r, given[k]);
            at(s).imm = std::uint64_t(shape) << 32 | k;
            at(s).aux = 2;
            at(s).flag |= kFNum;
        }
        return true;
    }
    /// The methods of the runtime done in place or by a plain C call.
    bool nativeCall()
    {
        using namespace graph;
        constexpr std::int64_t kVm = CCallee::kVm, kImm = CCallee::kImm;
        const Ins& in = code.code[i_];
        if (JSFunction* const f = noted(i_, note::Shape) ? nullptr : B.ssaLeafCallee(i_))
            if (const Context::NumberEntry* const entry = host::numberEntry(f))
                return numberCall(f, *entry);
        if (noted(i_, note::Shape | note::Miss) || in.c > 4)
            return false;
        const auto arg = [&](unsigned k) { return asTag(reg(in.b + 1u + k)); };  // (0: the receiver)
        const auto callee = [&](JSFunction* f) {
            B.holdValue(toJSValue(f));
            ckBits(asTag(reg(in.b)), toJSValue(f).bits);
        };
        if (in.c >= 3)
            if (JSFunction* f = nativeGuess(); f && f->rare()->native == reflectOpNative() && f->rare()->nativeData == reinterpret_cast<void*>(1)) {
                callee(f);
                const Id self = arg(in.c == 4 ? 4 : 1);  // (before the call)
                const Id v = callC(ty::Bool, reinterpret_cast<std::uint64_t>(&scriptVmReflectSet), {kVm, 0, 1, 2, 3}, arg(1), arg(2), arg(3));
                at(v).in[3] = self;
                at(v).cond = 2;
                def(v);
                return true;
            }
        if (in.c > 3)
            return false;
        if (JSFunction* const f = !in.c && B.vm_.iterResultShape && inPlace() ? nativeGuess() : nullptr) {
            // `i.next()` along an array, a string, a Map or a Set.
            const JSValue* const nexts = B.vm_.origNativeNext;
            const auto family = std::find_if(nexts + bi::kArrayIterator, nexts + bi::kSetIterator + 1, [&](JSValue n) { return n.bits == toJSValue(f).bits; }) - nexts;
            if (family <= bi::kSetIterator)
                return nextOf(f, int(family));
        }
        if (JSFunction* const f = !in.c && (think(in.b + 1u) & ty::Obj) ? nativeGuess() : nullptr; f && f->rare() && f->rare()->native == bi::arrayIteratorNative()) {
            callee(f);
            arrayIterator(f, arg(0));
            return true;
        }
        // `Array(n)`: as `new Array(n)`.
        if (in.c <= 1 && !noted(i_, note::NotInt | note::NotNum) && (!in.c || (think(in.b + 2u) & ty::Int)) && inPlace())
            if (JSFunction* const f = nativeGuess(); f && toJSValue(f).bits == B.vm_.arrayConstructor.bits) {
                callee(f);
                newArray();
                return true;
            }
        if (in.c == 1 && within(think(in.b + 2u), ty::Null) && inPlace())
            if (JSFunction* const f = nativeGuess(); f && f->rare() && f->rare()->native == objectCreateNative()) {
                // `Object.create(null)`: a literal under no prototype.
                callee(f);
                ckBits(arg(1), JSValue::null().bits);
                newObject(B.vm_.rootShapeFor(nullptr, 3)->id, 3 | 0xFFFFFFu << 8);
                return true;
            }
        if (JSFunction* const f = in.c == 1 && (think(in.b + 2u) & ty::Obj) ? nativeGuess() : nullptr; f && f->rare() && !otherRealm(B.vm_, f)) {
            if (f->rare()->native == objectNative()) {
                // `Object(o)` of an object: that one.
                callee(f);
                const Id o = arg(1);
                ckObj(o);
                def(o);
                return true;
            }
            if (f->rare()->native == objectCreateNative()) {
                callee(f);
                const Id p = arg(1);
                if (const JSValue proto = JSValue::raw(at(p).imm); at(p).op == NOp::KTag && isObject(proto) && inPlace()) {
                    // Of one known object: made here, as a literal's.
                    B.holdValue(proto);
                    const std::uint8_t slots = B.vm_.createSlots(asObject(proto));
                    newObject(B.vm_.rootShapeFor(asObject(proto), slots)->id, slots);
                    return true;
                }
                def(callC(ty::Obj, reinterpret_cast<std::uint64_t>(&graphCreate), {kVm, 0}, p));
                G.callees.back().made = true;
                return true;
            }
            if (f->rare()->native == ownNamesNative() && f->rare()->nativeData) {
                callee(f);
                def(callC(ty::Obj, reinterpret_cast<std::uint64_t>(&graphNoSymbols), {kVm, 0}, arg(1)));
                G.callees.back().made = true;
                return true;
            }
        }
        if (JSFunction* f = in.c == 1 || in.c == 2 ? nativeGuess() : nullptr; f && f->rare())
            if (const ArrayHelper* const h = arrayHelperOf(f->rare()->native); h && h->args == in.c) {
                callee(f);
                if (h->asks) {
                    const Id o = arg(1);
                    def(make1(NOp::IsCls, ty::Bool, o, 0, 256 | std::uint32_t(ObjClass::Array), ckObj(o)));
                    return true;
                }
                if (h->zeros == 1 || (h->zeros == 2 && !noted(i_, note::Shape) && speciesWatched())) {
                    Id n = h->zeros == 1 ? asI32(reg(in.b + 2u)) : kNo;
                    if (n == kNo) {
                        // (Of an array that has the shape and the species of all, as `arraySpeciesPristine` asks.)
                        const Id o = arg(1);
                        ckEpoch();
                        ckShape(o, B.vm_.arraySpeciesShape);
                        n = make(NOp::NonNeg, ty::Int, make(NOp::LdLen, ty::Int, o, ckClsMask(o, ObjClass::Array)));
                    }
                    const Id v = make(NOp::NewArr, ty::Obj, n);
                    at(v).aux = std::uint32_t(ObjClass::Array);
                    at(v).cond = 1;
                    at(v).state = here();
                    def(v);
                    return true;
                }
                const Id v = callC(ty::Any & ~(ty::Hole | ty::Uninit | ty::Box), reinterpret_cast<std::uint64_t>(h->fn), {kVm, 0, 1}, arg(1),
                                   in.c == 2 ? arg(2) : konst(JSValue::undefined()));
                at(v).cond = h->writes ? 2 : 0;
                G.callees.back().made = h->makes;
                def(v);
                return true;
            }
        // `Object.keys(o).length`: the number, where nothing else reads the array.
        if (const std::uint32_t next = opt::nextOf(code, i_); in.c == 1 && next < F.blocks[b_].end && code.code[next].opcode() == Op::GetProp &&
                                                              code.code[next].b == in.a && code.atoms[code.code[next].c] == B.vm_.atoms.length &&
                                                              (code.code[next].a == in.a || !ssa::bitTest(afterOf(k_ + 1), in.a)))
            if (JSFunction* const f = nativeGuess(); f && f->rare()->native == objectKeysNative() && (think(in.b + 2u) & ty::Obj)) {
                callee(f);
                def(callC(ty::Int, reinterpret_cast<std::uint64_t>(&graphKeyCount), {kVm, 0}, arg(1)));
                counted_ = next;
                return true;
            }
        if (JSFunction* f = B.ssaArrayCallee(i_)) {
            callee(f);
            const Id o = arg(0);
            const Id tok = ckObj(o);
            // (What is no number goes into a plain array: that is looked at first.)
            const std::uint8_t rest = in.c && (think(in.b + 2u) & ~ty::Num) ? restHoles() & graph::kFRest : 0;
            const Id v = make(NOp::ArrCall, in.c ? std::uint16_t(ty::Num) : std::uint16_t(ty::Any & ~(ty::Hole | ty::Uninit | ty::Box)), o, in.c ? arg(1) : kNo, tok);
            at(v).aux = in.c;
            at(v).flag |= rest;
            at(v).state = here();
            def(v);
            return true;
        }
        if (JSFunction* const f = in.c == 2 && ((think(in.b + 2u) | think(in.b + 3u)) & ~ty::Num) ? nativeGuess() : nullptr;
            f && f->rare() && f->rare()->native == arrayPushNative() && !otherRealm(B.vm_, f) && (restHoles() & graph::kFRest)) {
            // `push(a, b)`: both into a plain array that has the room.
            callee(f);
            const Id o = arg(0);
            const Id second = arg(2);
            const Id v = make(NOp::ArrCall, ty::Num, o, arg(1), ckObj(o));
            at(v).in[3] = second;
            at(v).aux = 2;
            at(v).flag |= graph::kFRest;
            at(v).state = here();
            def(v);
            return true;
        }
        if (JSFunction* f = B.ssaCharCodeCallee(i_)) {
            const FastNative nat = f->rare()->native;
            if (nat == stringCompareNative()) {
                callee(f);
                const Id v = make(NOp::StrOrder, ty::Int, arg(0), arg(1));
                at(v).aux = !localeByUnits();
                def(v);
                return true;
            }
            if (nat == stringCharNative()) {
                callee(f);
                const Id s = arg(0);
                const Id tok = ckType(s, ty::Str);
                def(unitAt(s, index(in.b + 2u), tok));
                return true;
            }
            if (nat == stringCodePointNative()) {
                callee(f);
                const Id s = arg(0);
                const Id tok = ckType(s, ty::Str);
                const Id v = make(NOp::LdChar, ty::Int, s, index(in.b + 2u), tok);
                at(v).aux = 1;
                def(v);
                return true;
            }
            return false;
        }
        if (JSFunction* f = B.ssaViewCallee(i_)) {
            const FastNative nat = f->rare()->native;
            if (nat == tableGetNative() || nat == tableHasNative()) {
                callee(f);
                const bool has = nat == tableHasNative();
                const Id o = arg(0);
                const Id tok = ckObj(o);
                const Id e = make(NOp::TabFind, 0, o, arg(1), tok);
                at(e).aux = std::uint32_t(tableClassOf(f->rare()->nativeData));
                // (The value takes the key too: a weak table keeps an entry only while its key lives.)
                def(has ? cmpBits(NE, e, 0) : make(NOp::TabVal, ty::Any & ~(ty::Hole | ty::Uninit | ty::Box), e, o, arg(1)));
                return true;
            }
            if (nat == hasOwnPropertyNative() || nat == objectHasOwnNative()) {
                callee(f);
                const unsigned from = nat == objectHasOwnNative() ? 1 : 0;
                def(hasOwn(arg(from), arg(from + 1)));
                return true;
            }
            if (nat == tableSetNative() || nat == tableDeleteNative()) {
                callee(f);
                const bool pair = nat == tableSetNative() && in.c == 2;
                const Id v = callC(nat == tableSetNative() ? ty::Obj : ty::Bool, reinterpret_cast<std::uint64_t>(&scriptVmTablePut),
                                   {kVm, 0, 1, pair ? 2 : kImm, kImm + (std::int64_t(tableClassOf(f->rare()->nativeData)) << 1 | (nat == tableDeleteNative()))},
                                   arg(0), arg(1), pair ? arg(2) : kNo);
                at(v).cond = 3;
                def(v);
                return true;
            }
            if (nat == typedArraySetNative() && in.c < 3 && !noted(i_, note::Miss)) {
                callee(f);
                const JSValue was = B.guessBefore(i_, in.b + 1u);
                if (isObject(was) && asObject(was)->h.cls == std::uint8_t(ObjClass::TypedArray) && !noted(i_, note::NotInt)) {
                    // Of the kind it was called on, from one of the same: the bytes (`setBytes`; what is empty may have lost its buffer).
                    const ElemKind kind = static_cast<const JSTypedArray*>(asObject(was))->kind;
                    const Id o = arg(0), from = arg(1);
                    const Id at0 = in.c > 1 ? asI32(reg(in.b + 3u)) : kNo;
                    Id to, data;
                    const Id room = lengthTyped(o, kind, true, &to), count = lengthTyped(from, kind, false, &data);
                    make(NOp::CkBound, 0, kint(0), count);
                    Id last = make(NOp::SubI, ty::Int, count, kint(1));
                    if (at0 != kNo)
                        last = make(NOp::AddIO, ty::Int, make(NOp::NonNeg, ty::Int, at0), last);
                    make(NOp::CkBound, 0, last, room);
                    const Id v = make(NOp::MoveB, 0, to, data, count);
                    at(v).in[3] = at0;
                    at(v).aux = std::uint32_t(__builtin_ctz(kElemSize[std::size_t(kind)]));
                    def(konst(JSValue::undefined()));
                    return true;
                }
                const Id v = callC(ty::Undef, reinterpret_cast<std::uint64_t>(&scriptVmTypedSet), {0, 1, 2}, arg(0), arg(1), in.c > 1 ? arg(2) : konst(JSValue::undefined()));
                at(v).cond = 4;
                def(v);
                return true;
            }
            if (nat == dataViewAccessNative())
                return viewCall(f);
            return false;
        }
        if (JSFunction* f = in.c == 1 ? nativeGuess() : nullptr; f && f->rare() && f->rare()->native == stringFromCodePointNative() && !otherRealm(B.vm_, f)) {
            // (A character that has no kept string leaves the code, and the place is the runtime's from then on.)
            callee(f);
            B.ssaSmallStrings();
            def(pureC(ty::Str, reinterpret_cast<std::uint64_t>(&graphFromCodePoint), {kVm, 0}, arg(1)));
            return true;
        }
        // (`list.map(Number)` gives them more, which they do not look at.)
        if (JSFunction* f = in.c ? nativeGuess() : nullptr; f && f->rare() && !otherRealm(B.vm_, f)) {
            if (f->rare()->native == booleanCtorNative()) {
                callee(f);
                def(asBool(reg(in.b + 2u)));
                return true;
            }
            // `Number(x)` of a number: that number; of another primitive what it stands for (else 0: the code is left).
            if (const std::uint16_t t = think(in.b + 2u); f->rare()->native == numberCtorNative() && (t & (ty::Prim & ~(ty::Sym | ty::Big)))) {
                callee(f);
                const Id v = reg(in.b + 2u);
                if (at(v).rep == Rep::F64 || (at(v).rep == Rep::I32 && at(v).type != ty::Bool))
                    def(v);
                else if (at(v).type == ty::Bool)
                    def(make(NOp::AndI, ty::Int, asI32(v), kint(1)));
                else if (within(t, ty::Num) && !noted(i_, note::NotNum))
                    def(within(t, ty::Int) && !noted(i_, note::NotInt) ? asI32(v) : asF64(v));
                else
                    def(pureC(ty::Num, reinterpret_cast<std::uint64_t>(&graphToNumber), {CCallee::kVm, 0}, asTag(v)));
                return true;
            }
        }
        if (JSFunction* f = nativeGuess(); f && f->rare() && f->rare()->native == numberTextNative(in.c != 0) && !otherRealm(B.vm_, f)) {
            // `String(n)` and `n.toString()` of a number, and `String(s)` of a string.
            const unsigned of = in.b + (in.c ? 2u : 1u);
            const std::uint16_t t = think(of);
            const bool text = in.c && (t & (ty::Num | ty::Str)) == ty::Str;
            if ((text || (t & ty::Num)) && !noted(i_, note::Shape | note::Miss)) {
                callee(f);
                const Id v = asTag(reg(of));
                ckType(v, text ? ty::Str : ty::Num);
                def(text ? v : pureC(ty::Str, reinterpret_cast<std::uint64_t>(&graphNumberText), {kVm, 0}, v));
                return true;
            }
        }
        if (JSFunction* f = in.c == 1 || in.c == 2 ? nativeGuess() : nullptr) {
            const bool global = f->rare() && tameAnswers(f) == 2;  // (the functions of the global object: of a number the same)
            if (f->rare() && (f->rare()->native == numberIsNative() || (global && (think(in.b + 2u) & ty::Num) && !noted(i_, note::NotNum))) && in.c == 1 &&
                !otherRealm(B.vm_, f)) {
                // `Number.isInteger(x)` (0), `isNaN` (1), `isFinite` (2) of a number: a whole one says all.
                const int mode = global ? 1 + globalIsFinite(f) : int(reinterpret_cast<std::intptr_t>(f->rare()->nativeData));
                const std::uint16_t tx = think(in.b + 2u);
                const Id v = reg(in.b + 2u);
                const bool whole = at(v).rep == Rep::I32 || (at(v).rep == Rep::Tag && (tx & ty::Int) && !noted(i_, note::NotInt));
                callee(f);
                if (mode > 2 || !(tx & ty::Num) || noted(i_, note::NotNum)) {
                    def(pureC(ty::Bool, reinterpret_cast<std::uint64_t>(&graphNumberIs), {0, kImm + std::int64_t(mode)}, asTag(v)));
                    return true;
                }
                if (whole) {
                    if (at(v).rep == Rep::Tag) {
                        make(NOp::CkInt, 0, v);
                        def(konst(JSValue::boolean(mode != 1)));
                    } else {
                        def(cmp(NOp::CmpI, mode != 1 ? EQ : NE, v, v));  // (what is made of this holds the checks behind `v`)
                    }
                    return true;
                }
                const Id x = asF64(reg(in.b + 2u));
                const Id d = mode == 1 ? x : make(NOp::SubF, ty::Num, mode ? x : make(NOp::TruncFF, ty::Num, x), x);  // (0; an infinity: NaN)
                const Id is = cmp(NOp::CmpF, EQ, d, mode == 1 ? x : kdbl(0));
                def(mode == 1 ? make(NOp::NotB, ty::Bool, is) : is);
                return true;
            }
            if (global && in.c == 1 && !noted(i_, note::Shape | note::Miss) && !otherRealm(B.vm_, f)) {
                // The same of undefined or a text, as a number.
                callee(f);
                def(pureC(ty::Bool, reinterpret_cast<std::uint64_t>(&graphGlobalIs), {kVm, 0, kImm + std::int64_t(1 + globalIsFinite(f))}, asTag(reg(in.b + 2u))));
                return true;
            }
            if (f->rare() && f->rare()->native == parseIntNative() && !otherRealm(B.vm_, f) && !noted(i_, note::NotInt | note::NotNum) &&
                (think(in.b + 2u) & (ty::Int | ty::Str)) == ty::Int && (in.c == 1 || (constant(reg(in.b + 3u)) && constant(reg(in.b + 3u))->bits == JSValue::int32(10).bits))) {
                // Of a whole number: that number.
                const Id v = reg(in.b + 2u);
                if (at(v).rep == Rep::I32 ? at(v).type != ty::Bool : at(v).rep == Rep::Tag) {
                    callee(f);
                    def(at(v).rep == Rep::I32 ? v : make(NOp::UntagI32, ty::Int, v, make(NOp::CkInt, 0, v)));
                    return true;
                }
            }
            const WholeCall whole = regexpCallOf(f, in.c);
            const std::uint16_t two = think(in.b + 1u) | think(in.b + 2u);  // (the text and the expression)
            if (whole && (two & ty::Str) && (in.c == 1 ? two & ty::Obj : think(in.b + 3u) & ty::Str)) {
                callee(f);
                const std::uint8_t kind = in.c != 1 ? 0 : f->rare()->native == regexpExecNative() ? 1 : f->rare()->native == regexpTestNative() ? 2 : 3;
                if (kind) {
                    if (ofSite(arg(kind == 3)))
                        ckEpoch();
                    ckObj(arg(kind == 3));
                    ckType(arg(kind != 3), ty::Str);
                }
                const Id v = callC(kind == 2 ? ty::Bool : kind ? ty::Obj | ty::Null : ty::Str, reinterpret_cast<std::uint64_t>(whole),
                                   kind ? graph::List<std::int64_t>{kVm, 0, 1} : graph::List<std::int64_t>{kVm, 0, 1, 2}, arg(0), arg(1), kind ? kNo : arg(2));
                at(v).cond = 1;
                if (kind)
                    regexpCall(v, kind, arg(kind == 3));
                if (const Node re = at(arg(1)); kind == 3 && re.op == NOp::KTag)
                    at(v).imm = reinterpret_cast<std::uint64_t>(matchCountOf(JSValue::raw(re.imm)));
                def(v);
                return true;
            }
        }
        JSFunction* f = B.ssaLeafCallee(i_);
        if (JSFunction* const g = f || !in.c ? nullptr : nativeGuess(); g && g->rare()->native == arrayIsArrayNative())
            f = g;  // (`list.some(Array.isArray)`)
        if (!f)
            return false;
        const FastNative nat = f->rare()->native;
        const auto data = reinterpret_cast<std::uintptr_t>(f->rare()->nativeData);
        if (nat == reflectOpNative() && !data && in.c > 1 && B.megaTable() && !opt::afterReflectRead(code, i_)) {
            callee(f);
            const Id o = arg(1), v = readTable(o, arg(2), ckObj(o), 0);
            at(v).cond = kReflects;
            def(v);
            return true;
        }
        if (!in.c && nat != dateGetTimeNative() && nat != dateGetterNative())
            return false;  // (what is below looks at the first argument)
        if (nat == reflectOpNative() || nat == reflectProtoNative()) {
            callee(f);
            const std::int64_t how = nat == reflectOpNative() ? std::int64_t(data) : 16;
            if (how == 2 && in.c > 1) {
                const Id v = hasOwn(arg(1), arg(2));
                at(v).cond = 1;
                def(v);
                return true;
            }
            def(callC(how == 2 ? ty::Bool : how ? ty::Obj | ty::Null : ty::Any & ~(ty::Hole | ty::Uninit | ty::Box),
                      reinterpret_cast<std::uint64_t>(&scriptVmReflect), {kVm, 0, 1, kImm + how}, arg(1),
                      in.c > 1 ? arg(2) : konst(JSValue::undefined())));
            return true;
        }
        if (nat == arrayIsArrayNative()) {
            callee(f);
            def(make(NOp::IsArray, ty::Bool, arg(1)));
            return true;
        }
        if (nat == objectIsNative() && in.c == 2) {
            callee(f);
            def(pureC(ty::Bool, reinterpret_cast<std::uint64_t>(&graphObjectIs), {0, 1}, arg(1), arg(2)));
            return true;
        }
        if (nat == numberIsNative() && in.c == 1) {
            callee(f);
            def(pureC(ty::Bool, reinterpret_cast<std::uint64_t>(&graphNumberIs), {0, kImm + std::int64_t(data)}, arg(1)));
            return true;
        }
        if (nat == regexpTestNative()) {
            callee(f);
            const Id o = arg(0), s = arg(1);
            if (ofSite(o))
                ckEpoch();
            ckObj(o);
            ckType(s, ty::Str);
            const Id v = callC(ty::Bool, reinterpret_cast<std::uint64_t>(regexpCallOf(f, 1)), {kVm, 0, 1}, o, s);
            at(v).cond = 1;
            regexpCall(v, 2, o);
            def(v);
            return true;
        }
        if (nat == stringCharNative()) {
            callee(f);
            B.ssaSmallStrings();
            const Id s = arg(0);
            const Id tok = ckType(s, ty::Str);
            if ((think(in.b + 2u) & ty::Int) && !noted(i_, note::Miss | note::NotInt | note::NotNum))
                // (Past the end it is left once: the answer there is no character.)
                def(make(NOp::CharStr, ty::Str, unitAt(s, index(in.b + 2u), tok)));
            else
                def(pureC(ty::Str, reinterpret_cast<std::uint64_t>(&graphCharAt), {kVm, 0, 1}, s, arg(1)));
            return true;
        }
        if (nat == stringFromCharCodeNative()) {
            callee(f);
            B.ssaSmallStrings();
            if (within(at(arg(1)).type, ty::Int) && !noted(i_, note::Miss))
                def(make(NOp::CharStr, ty::Str, asI32(arg(1))));
            else
                def(pureC(ty::Str, reinterpret_cast<std::uint64_t>(&graphFromCharCode), {kVm, 0}, arg(1)));
            return true;
        }
        if (nat == stringIndexOfNative() && (think(in.b + 1u) & think(in.b + 2u) & ty::Str)) {
            // (Strings do not change: one search for all that are the same.)
            callee(f);
            const Id s = arg(0), k = arg(1);
            ckType(s, ty::Str);
            if (const JSValue* const c = constant(k); c && data > 2 && in.c == 1 && !noted(i_, note::Miss) && isString(*c) &&
                asString(*c)->length - 1u < 8 && !(asString(*c)->bits & StringCell::kRope)) {
                const StringView text = asString(*c)->text();
                if (std::all_of(text.begin(), text.end(), [](Char u) { return u < 256; })) {
                    std::uint64_t bytes = 0;
                    for (std::size_t u = 0; u < text.size(); ++u)
                        bytes |= std::uint64_t(text[u]) << (8 * u);
                    def(make1(NOp::HasText, ty::Bool, s, bytes, std::uint32_t(text.size()) << 1 | (data == 4)));
                    return true;
                }
            }
            if (const JSValue* const c = constant(k); c && !data && isString(*c) && asString(*c)->length == 1) {
                def(pureC(ty::Int, reinterpret_cast<std::uint64_t>(&findUnitFrom), {0, kImm + std::int64_t(asString(*c)->text()[0]), 1}, s,
                          in.c > 1 ? arg(2) : konst(JSValue::undefined())));
                return true;
            }
            ckType(k, ty::Str);
            def(pureC(data < 2 ? ty::Int : ty::Bool, reinterpret_cast<std::uint64_t>(&scriptVmSsaSearch),
                      {kVm, 0, 1, 2, kImm + std::int64_t(data)}, s, k, in.c > 1 ? arg(2) : konst(JSValue::undefined())));
            return true;
        }
        if (nat == stringIndexOfNative() || nat == arrayIndexOfNative()) {
            callee(f);
            const bool array = nat == arrayIndexOfNative();
            const Id v = callC((array ? data != 0 : data < 2) ? ty::Int : ty::Bool, array ? reinterpret_cast<std::uint64_t>(&scriptVmArraySearch) : reinterpret_cast<std::uint64_t>(&scriptVmSsaSearch),
                               {kVm, 0, 1, 2, kImm + std::int64_t(array ? !data : data)}, arg(0), arg(1),
                               in.c > 1 ? arg(2) : konst(JSValue::undefined()));
            G.callees[at(v).aux].reads = true;
            def(v);
            return true;
        }
        if (nat == dateGetTimeNative() || nat == dateGetterNative()) {
            callee(f);
            const Id o = arg(0);
            ckObj(o);
            const Id v = pureC(ty::Num, nat == dateGetterNative() ? reinterpret_cast<std::uint64_t>(&scriptVmSsaDatePart) : reinterpret_cast<std::uint64_t>(&scriptVmSsaDateTime),
                               {0, kImm + std::int64_t(data)}, o);
            at(v).op = NOp::LdC;  // (its time changes in calls)
            def(v);
            return true;
        }
        if (nat == parseIntNative()) {
            callee(f);
            const Id s = arg(1);
            ckType(s, ty::Prim);  // (numbers are answered too)
            def(pureC(ty::Num, reinterpret_cast<std::uint64_t>(&scriptVmSsaParseInt), {kVm, 0, 1}, s, in.c > 1 ? asTag(asI32(reg(in.b + 3u))) : konst(JSValue::undefined())));
            return true;
        }
        return false;
    }
    /// `view.getFloat64(i, little)` and the others: the bytes read or written here.
    bool viewCall(JSFunction* f)
    {
        using namespace graph;
        const Ins& in = code.code[i_];
        const auto bits = reinterpret_cast<std::intptr_t>(f->rare()->nativeData);
        const ElemKind kind = ElemKind(bits & 255);
        const bool set = (bits & 256) != 0, flt = kind == ElemKind::Float32 || kind == ElemKind::Float64;
        const int size = int(kElemSize[std::size_t(kind)]);
        const unsigned most = set ? 3 : 2;
        if (kind >= ElemKind::BigInt64 || in.c + 1u < most || in.c > most)
            return false;
        if (set && !(think(in.b + 3u) & ty::Num))
            return false;
        // The order: known here, or a boolean.
        const Id l = in.c == most ? asTag(reg(in.b + 1u + most)) : kNo;
        std::uint8_t little = l == kNo ? 2 : 0;  // (1 little, 2 big, 0 as `l` says)
        if (l != kNo && at(l).op == NOp::KTag) {
            const JSValue k = JSValue::raw(at(l).imm);
            if (!k.isBool() && !k.isUndefined())
                return false;
            little = k.isBool() && k.asBool() ? 1 : 2;
        }
        B.holdValue(toJSValue(f));
        ckBits(asTag(reg(in.b)), toJSValue(f).bits);
        if (!little)
            ckType(l, ty::Bool);
        const Id o = asTag(reg(in.b + 1u));
        const Id idx = index(in.b + 2u);
        const Id x = !set ? kNo : flt ? asF64(reg(in.b + 3u)) : asBits(reg(in.b + 3u));
        const Id tok = make(NOp::CkView, 0, o, ckCell(o));
        const Id len = make(NOp::LdViewLen, ty::Int, o, tok);
        at(len).aux = std::uint32_t(size);
        const Id in1 = make(NOp::CkBound, 0, idx, len);
        const Id data = make(NOp::LdViewData, 0, o, tok);
        Node n;
        n.op = set ? NOp::StView : NOp::LdView;
        n.aux = std::uint32_t(kind);
        n.cond = little;
        n.in[0] = data;
        n.in[1] = idx;
        n.in[2] = set ? x : in1;
        n.in[3] = little ? kNo : l;
        n.imm = little ? little : std::uint64_t(l) << 8;  // (tells one read from another: `placeOf`)
        if (!set) {
            n.rep = flt ? Rep::F64 : Rep::I32;
            n.type = flt ? ty::Num : ty::Int;
            n.flag = flt ? kFDirty : 0;
        }
        const Id v = put(n);
        def(set ? konst(JSValue::undefined()) : kind == ElemKind::Uint32 ? make(NOp::U2F, ty::Num, v) : v);
        return true;
    }
    /// What the native getter `view` (`Baseline::ssaViewGetter`) says of a cell of its class: 0 when it has to say more.
    template <std::uint32_t view>
    static SCRIPT_JIT_ABI std::uint64_t graphViewGet(VM* vm, std::uint64_t cell) noexcept
    {
        JSObject* const o = asObject(JSValue::raw(cell));
        const ObjClass cls = o->cls();
        if (view == 2 && cls == ObjClass::DataView) {
            const auto* s = (o->h.flags & cellflags::kHasRare) ? static_cast<const ViewState*>(o->rare()->ext) : nullptr;
            const auto* b = s && !s->tracking && s->buffer.isCell() ? static_cast<const BufferState*>(asObject(s->buffer)->rare()->ext) : nullptr;
            return b && !b->detached && std::size_t(s->offset) + s->length <= b->size ? JSValue::boxNumber(double(s->offset)).bits : 0;
        }
        if ((view == 3 || view == 4) && (cls == ObjClass::TypedArray || cls == ObjClass::FixedTypedArray)) {
            const auto* t = static_cast<const JSTypedArray*>(o);
            if (view == 3)
                return JSValue::boxNumber(double(t->length) * kElemSize[std::size_t(t->kind)]).bits;
            if (t->length || t->ownsBytes())
                return JSValue::boxNumber(double(t->byteOffset)).bits;
            const auto* b = isObject(t->buffer) ? static_cast<const BufferState*>(asObject(t->buffer)->rare()->ext) : nullptr;
            return b && !b->detached && !b->resizable ? JSValue::boxNumber(double(t->byteOffset)).bits : 0;
        }
        if (view == 7 && cls == ObjClass::ArrayBuffer) {
            const auto* b = (o->h.flags & cellflags::kHasRare) ? static_cast<const BufferState*>(o->rare()->ext) : nullptr;
            return b && !b->shared ? JSValue::boxNumber(double(b->size)).bits : 0;
        }
        if ((view == 5 && cls == ObjClass::Map) || (view == 6 && cls == ObjClass::Set))
            return JSValue::boxNumber(double(tableSizeOf(o))).bits;
        (void)vm;
        return 0;
    }
    /// The `buffer` of a typed array, made when it has none yet; 0 for another object, or without the memory.
    static SCRIPT_JIT_ABI std::uint64_t graphBufferOf(VM* vm, std::uint64_t cell) noexcept
    {
        JSObject* const o = asObject(JSValue::raw(cell));
        if (o->cls() != ObjClass::TypedArray && o->cls() != ObjClass::FixedTypedArray)
            return 0;
        try {
            JSObject* const b = vm->bufferOfTyped(static_cast<JSTypedArray*>(o));
            return b ? toJSValue(b).bits : 0;
        } catch (...) {
            return 0;
        }
    }
    static SCRIPT_JIT_ABI std::uint64_t graphObjectIs(std::uint64_t a, std::uint64_t b) noexcept
    {
        const JSValue x = JSValue::raw(a), y = JSValue::raw(b);
        if (x.isNumber() && y.isNumber()) {
            const double d = x.asNumber(), e = y.asNumber();
            return JSValue::boolean(d != d ? e != e : d == e && std::signbit(d) == std::signbit(e)).bits;
        }
        try {
            return JSValue::boolean(strictEquals(x, y)).bits;
        } catch (...) {
            return 0;
        }
    }
    /// `Number.isInteger` (0), `isNaN` (1), `isFinite` (2), `isSafeInteger` (3).
    static SCRIPT_JIT_ABI std::uint64_t graphNumberIs(std::uint64_t x, std::uint64_t mode) noexcept
    {
        const JSValue v = JSValue::raw(x);
        const double d = v.isNumber() ? v.asNumber() : 0;
        return JSValue::boolean(v.isNumber() && (mode == 1   ? d != d
                                                 : mode == 2 ? std::isfinite(d)
                                                             : std::isfinite(d) && std::trunc(d) == d && (!mode || std::fabs(d) <= 9007199254740991.0)))
            .bits;
    }
    /// `isNaN(x)` (1) and `isFinite(x)` (2): 0 for a symbol, a BigInt and an object.
    static SCRIPT_JIT_ABI std::uint64_t graphGlobalIs(VM* vm, std::uint64_t x, std::uint64_t mode) noexcept
    {
        const std::uint64_t n = graphToNumber(vm, x);
        return n ? graphNumberIs(n, mode) : 0;
    }
    static SCRIPT_JIT_ABI std::uint64_t graphCharAt(VM* vm, std::uint64_t s, std::uint64_t at) noexcept
    {
        const JSValue i = JSValue::raw(at);
        return i.isInt32() ? scriptVmSsaCharAt(vm, asString(JSValue::raw(s)), std::uint32_t(i.asInt32())) : 0;
    }
    static SCRIPT_JIT_ABI std::uint64_t graphNumberText(VM* vm, std::uint64_t n) noexcept
    {
        const JSValue v = JSValue::raw(n);
        // (`toStringValue`: a small number whose atom is there already.)
        if (const std::uint32_t i = std::uint32_t(v.asInt32()); v.isInt32() && i < VM::kSmallIndexKeys && vm->smallIndexKeys[i])
            return JSValue::cell(vm->smallIndexKeys[i]).bits;
        try {
            return toStringValue(*vm, v).bits;
        } catch (...) {
            return 0;
        }
    }
    static SCRIPT_JIT_ABI std::uint64_t graphFromCodePoint(VM* vm, std::uint64_t c) noexcept
    {
        const JSValue i = JSValue::raw(c);
        return i.isInt32() && std::uint32_t(i.asInt32()) < 256 ? vm->smallStrings[std::uint32_t(i.asInt32())].bits : 0;
    }
    static SCRIPT_JIT_ABI std::uint64_t graphFromCharCode(VM* vm, std::uint64_t c) noexcept
    {
        const JSValue i = JSValue::raw(c);
        return i.isInt32() && (std::uint32_t(i.asInt32()) & 0xFFFF) < 256 ? vm->smallStrings[std::uint32_t(i.asInt32()) & 0xFF].bits : 0;
    }
    bool call()
    {
        using namespace graph;
        if (mathCall() || walkCall() || nativeCall() || tameCall() || viaCall() || nativeVia() || unboundCall() || shiftedCall() || directCall())
            return true;
        const Ins& in = code.code[i_];
        CodeBlock* C = B.ssaDirectCallee(i_, inPlace());
        if (const Node fn = at(reg(in.b)); toldReg_ == in.b && fn.op == NOp::KTag && !(static_cast<JSFunction*>(asObject(JSValue::raw(fn.imm)))->flags & JSFunction::kNative)) {
            C = static_cast<JSFunction*>(asObject(JSValue::raw(fn.imm)))->code;
            def(callJs(B.callsPlainly(C, in.c, inPlace()) ? C : nullptr, asTag(reg(in.b)), asTag(reg(in.b + 1u)), ty::Any & ~(ty::Hole | ty::Uninit | ty::Box)));
            return true;
        }
        if (i_ < code.callTargetAt.size() && code.callTargetAt[i_] && in.opcode() == Op::Call) {
            // More functions than are kept, or none that is likely: whichever it is.
            const CodeBlock::CallTargets& t = code.callTargets[code.callTargetAt[i_] - 1];
            if ((t.more || (!C && t.uid[0])) && !t.viaCall && !t.viaApply && !t.viaBound) {
                def(callJs(nullptr, asTag(reg(in.b)), asTag(reg(in.b + 1u)), ty::Any & ~(ty::Hole | ty::Uninit | ty::Box)));
                return true;
            }
        }
        if (!C) {
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
            static const bool list = std::getenv("GRAPH_CALLS") != nullptr;
            if (list) {
                const JSValue g = B.guessBefore(i_, in.b);
                const JSFunction* f = isFunction(g) ? static_cast<JSFunction*>(asObject(g)) : nullptr;
                const JSValue nm = f && f->code && f->code->name ? JSValue::cell(reinterpret_cast<CellPtr>(f->code->name)) : JSValue::undefined();
                std::string at = "?";
                for (std::uint32_t j = i_; j-- > 0;)
                    if (code.code[j].opcode() == Op::GetProp && code.code[j].a == in.b) {
                        const JSValue k = JSValue::cell(reinterpret_cast<CellPtr>(const_cast<void*>(static_cast<const void*>(code.atoms[code.code[j].c]))));
                        at = isString(k) ? "." + toUtf8(asStringCell(k.asCell())->text()) : "[symbol]";
                        break;
                    }
                std::fprintf(stderr, "graph call %u %s %s%s argc %u prof %d\n", 1u << (3 * std::min(3u, F.blocks[b_].depth)), at.c_str(),
                             !f ? "unknown" : f->flags & JSFunction::kNative ? "native" : "script ", isString(nm) ? toUtf8(asStringCell(nm.asCell())->text()).c_str() : "", in.c, int(prof(i_)));
            }
#endif
            return false;
        }
        def(callJs(C, asTag(reg(in.b)), asTag(reg(in.b + 1u)), ty::Any & ~(ty::Hole | ty::Uninit | ty::Box)));
        return true;
    }
    /// `fn` (a `DirectNative`) of `self` and up to three arguments.
    static SCRIPT_JIT_ABI std::uint64_t graphDirect(VM* vm, std::uint64_t self, std::uint64_t a, std::uint64_t b, std::uint64_t c, std::uint64_t fn, std::uint64_t argc) noexcept
    {
        const JSValue all[4] = {JSValue::raw(self), JSValue::raw(a), JSValue::raw(b), JSValue::raw(c)};
        return reinterpret_cast<DirectNative>(fn)(vm, all, std::uint32_t(argc));
    }
    /// A native whose usual case runs no script (`Rare::direct`). Where it is another case, the call is made again outside.
    bool directCall()
    {
        using namespace graph;
        const Ins& in = code.code[i_];
        JSFunction* const f = noted(i_, note::Shape | note::Miss) || in.c > 3 ? nullptr : nativeGuess();
        const Rare* const r = f && !otherRealm(B.vm_, f) ? f->rare() : nullptr;
        // (`apply` of a native only.)
        if (!r || !r->direct || (i_ < code.callTargetAt.size() && code.callTargetAt[i_] && code.callTargets[code.callTargetAt[i_] - 1].viaApply))
            return false;
        B.holdValue(toJSValue(f));
        ckBits(asTag(reg(in.b)), toJSValue(f).bits);
        const auto arg = [&](unsigned k) { return k <= in.c ? asTag(reg(in.b + 1u + k)) : konst(JSValue::undefined()); };
        const Id last = arg(3);  // (before the call)
        const Id v = callC(ty::Any & ~(ty::Hole | ty::Uninit | ty::Box), reinterpret_cast<std::uint64_t>(&graphDirect),
                           {CCallee::kVm, 0, 1, 2, 3, CCallee::kImm + std::int64_t(reinterpret_cast<std::uint64_t>(r->direct)), CCallee::kImm + in.c}, arg(0), arg(1), arg(2));
        at(v).in[3] = last;
        at(v).cond = 2;
        def(v);
        return true;
    }
    /// `f.call(that, ...)` or `f.apply(that)` of functions in JavaScript: the call of `f`, whose window begins one register later.
    bool shiftedCall()
    {
        using namespace graph;
        const Ins& in = code.code[i_];
        if (in.opcode() != Op::Call || in.c < 1 || i_ >= code.callTargetAt.size() || !code.callTargetAt[i_] || noted(i_, note::Shape) || !B.vm_.protos.function)
            return false;
        if (const Node fn = at(reg(in.b + 1u)); toldReg_ == in.b && fn.op == NOp::KTag && isCall(reg(in.b)) && isFunction(JSValue::raw(fn.imm)) &&
                                                !(static_cast<JSFunction*>(asObject(JSValue::raw(fn.imm)))->flags & JSFunction::kNative)) {
            CodeBlock* const C = static_cast<JSFunction*>(asObject(JSValue::raw(fn.imm)))->code;
            def(callJs(B.callsPlainly(C, in.c - 1u, inPlace()) ? C : nullptr, asTag(reg(in.b + 1u)), asTag(reg(in.b + 2u)), ty::Any & ~(ty::Hole | ty::Uninit | ty::Box), 1));
            return true;
        }
        const CodeBlock::CallTargets& t = code.callTargets[code.callTargetAt[i_] - 1];
        const bool apply = t.viaApply && in.c == 1;
        if (t.viaCall == apply || t.viaBound || !t.viaUid)
            return false;
        const JSValue* const call = B.vm_.protos.function->findOwn(B.vm_, asCell(B.vm_.ctx.intern(apply ? StringView(u"apply") : StringView(u"call"))));
        if (!call || !isFunction(*call) || !asObject(*call)->rare() || asObject(*call)->rare()->native != (apply ? B.vm_.functionApplyNative : B.vm_.functionCallNative))
            return false;
        const bool one = t.viaUid != ~std::uint64_t(0) && !t.viaMore[0];
        CodeBlock* C = one ? B.vm_.codeByUid(t.viaUid) : nullptr;
        if (C && !B.callsPlainly(C, in.c - 1u, inPlace()))
            C = nullptr;
        B.holdValue(*call);
        ckBits(asTag(reg(in.b)), call->bits);
        def(callJs(C, asTag(reg(in.b + 1u)), asTag(reg(in.b + 2u)), ty::Any & ~(ty::Hole | ty::Uninit | ty::Box), 1));
        return true;
    }
    /// `f(that, ...)` of `f = call.bind(g)`, `Function.prototype.call` bound to a function: the call of `g` on `that`.
    bool unboundCall()
    {
        using namespace graph;
        const Ins& in = code.code[i_];
        if (in.opcode() != Op::Call || in.c < 1 || in.c > 4 || noted(i_, note::Shape | note::Miss))
            return false;
        const JSValue f = at(reg(in.b)).op == NOp::KTag ? JSValue::raw(at(reg(in.b)).imm) : B.guessBefore(i_, in.b);
        const Rare* const r = isFunction(f) && (static_cast<JSFunction*>(asObject(f))->flags & JSFunction::kNative) ? asObject(f)->rare() : nullptr;
        if (!r || !isFunction(r->boundTarget) || !isFunction(r->boundThis) || (r->boundArgs && r->boundArgs->length))
            return false;
        auto* const call = static_cast<JSFunction*>(asObject(r->boundTarget));
        auto* const g = static_cast<JSFunction*>(asObject(r->boundThis));
        if (!call->rare() || call->rare()->native != B.vm_.functionCallNative || otherRealm(B.vm_, call) || otherRealm(B.vm_, g))
            return false;
        B.holdValue(f);
        ckBits(asTag(reg(in.b)), f.bits);
        const auto arg = [&](unsigned k) { return k <= in.c ? asTag(reg(in.b + 1u + k)) : konst(JSValue::undefined()); };
        const Rare* const of = (g->flags & JSFunction::kNative) ? g->rare() : nullptr;
        if (of && of->direct == scriptVmHasOwnProperty && in.c == 2) {
            def(hasOwn(arg(1), arg(2)));
            return true;
        }
        if (of && of->direct) {
            const Id last = arg(4);  // (before the call)
            const Id v = callC(ty::Any & ~(ty::Hole | ty::Uninit | ty::Box), reinterpret_cast<std::uint64_t>(&graphDirect),
                               {CCallee::kVm, 0, 1, 2, 3, CCallee::kImm + std::int64_t(reinterpret_cast<std::uint64_t>(of->direct)), CCallee::kImm + in.c - 1}, arg(1), arg(2), arg(3));
            at(v).in[3] = last;
            at(v).cond = 2;
            def(v);
            return true;
        }
        // (Where the bound function's `this` would be, which `call` does not look at, lies what is called.)
        CodeBlock* const C = of || !g->code || !B.callsPlainly(g->code, in.c - 1u) ? nullptr : g->code;
        def(callJs(C, konst(r->boundThis), arg(1), ty::Any & ~(ty::Hole | ty::Uninit | ty::Box), 1));
        return true;
    }
    std::uint32_t& need;  ///< `lowerGraph`
    bool newThis()
    {
        using namespace graph;
        Baseline::SsaNew p;
        const Ins& in = code.code[i_];
        if (noted(i_, note::Shape) || !B.ssaNewPlan(i_, &p))
            return false;
        newGuards(asTag(reg(in.b)), p);
        newObject(p.shape, p.aux);
        return true;
    }
    /// A captured variable that holds `bits`, taken for a constant from now on; false when it is written too often.
    bool watchBox(Box* box, std::uint64_t bits)
    {
        if ((box->h.aux & Box::kNotConstant) || (box->h.aux & Box::kWrites) == Box::kWrites || box->value.bits != bits)
            return false;
        B.vm_.watchBox(box);
        ckEpoch();
        return true;
    }
    /// `ssaNewGuards`; the constructor and the token of its shape (kNo: not looked at).
    std::pair<Id, Id> newGuards(Id callee, Baseline::SsaNew& p)
    {
        using namespace graph;
        B.holdValue(p.fn);
        B.holdValue(p.proto);
        ckBits(callee, p.fn.bits);
        const Id f = konst(p.fn);
        // (A class's `prototype` is there to stay. What a derived one calls for `super` is in its shape.)
        const Entry proto = asObject(p.fn)->shapeOf(B.vm_)->entryAt(2);
        const bool fixed = proto.key == B.vm_.atoms.prototype && !(proto.attrs & (attr::kWritable | attr::kConfigurable)) &&
                           !(static_cast<JSFunction*>(asObject(p.fn))->code->flags & CodeBlock::kDerived);
        const bool own = std::any_of(p.stores.begin(), p.stores.end(), [](const auto& st) { return st.own != nullptr; });
        // (Another function's is watched, while nobody has written to a property of the function.)
        JSObject* const fn = asObject(p.fn);
        const bool watched = !fixed && !own && !fn->rareOf(B.vm_).watchBroken && B.vm_.watchMethod(fn, fn);
        if (watched)
            ckEpoch();
        const Id tok = (fixed || watched) && !own ? kNo : ckShape(f, p.fnShape);
        if (!fixed && !watched)
            ckBits(ldSlot(f, p.fnShape, 2, fn->h.aux, tok), p.proto.bits);
        std::sort(p.cells.begin(), p.cells.end());
        p.cells.erase(std::unique(p.cells.begin(), p.cells.end()), p.cells.end());
        for (ValidityCell* c : p.cells)
            ckValid(c);
        const auto boxHolds = [&](const Box* c, std::uint64_t bits) {
            Box* const box = const_cast<Box*>(c);
            if (watchBox(box, bits))
                return;
            const Id b = make1(NOp::KTag, ty::Box, kNo, JSValue::cell(reinterpret_cast<CellPtr>(box)).bits);
            ckBits(make(NOp::LdBox, ty::Any, b), bits);
        };
        for (const Box* box : p.selfBoxes)
            boxHolds(box, p.fn.bits);
        for (const auto& [box, bits] : p.keyBoxes) {
            B.holdValue(JSValue::raw(bits));
            boxHolds(box, bits);
        }
        return {f, tok};
    }
    /// `new` of a constructor that only stores (`ssaNewPlan`): the object, then its slots.
    bool newOf()
    {
        using namespace graph;
        const Ins& in = code.code[i_];
        Baseline::SsaNew p;
        if (noted(i_, note::Shape) || !B.ssaNewPlan(i_, &p))
            return false;
        const auto [f, tok] = newGuards(asTag(reg(in.b)), p);
        auto* const fn = static_cast<JSFunction*>(asObject(p.fn));
        graph::List<Id> xs;
        std::uint32_t mask = 0;  // the slots stored just after: not made undefined first
        for (const Baseline::SsaNew::Store& st : p.stores) {
            if (st.index < 24)
                mask |= 1u << st.index;
            if (st.own) {
                JSValue* const inl = fn->inl();
                const bool inside = st.own >= inl && st.own < inl + fn->h.aux;
                xs.push_back(ldSlot(f, p.fnShape, inside ? std::uint32_t(st.own - inl) : fn->h.aux + std::uint32_t(st.own - fn->slots), fn->h.aux, tok));
            } else if (st.arg < 0) {
                if (st.c.isCell())
                    B.holdValue(st.c);
                xs.push_back(konst(st.c));
            } else {
                xs.push_back(asTag(reg(in.b + 2u + unsigned(st.arg))));
            }
        }
        const Id v = newObject(p.shape, p.aux | mask << 8);
        for (std::size_t k = 0; k < xs.size(); ++k) {
            const Id s = make(NOp::StSlot, 0, v, xs[k]);
            at(s).imm = std::uint64_t(p.shape) << 32 | p.stores[k].index;
            at(s).aux = p.aux;
            at(s).flag |= kFNum;
        }
        return true;
    }
    /// `new` of a constructor in script that runs as it is: its object made here, then a direct call.
    bool construct()
    {
        using namespace graph;
        const Ins& in = code.code[i_];
        if (noted(i_, note::Shape) || !inPlace() || i_ >= code.callProf.size() || !code.callProf[i_])
            return false;
        JSFunction* const f = onlyFunctionOf(B.vm_.codeByUid(code.callProf[i_]));
        CodeBlock* const C = f ? f->code : nullptr;
        if (!C || (C->flags & (CodeBlock::kImplicit | CodeBlock::kProgram)) || capturesArgs(C, in.c))
            return false;
        Baseline::SsaNew p;
        if (!B.ssaNewPlan(i_, &p, f))
            return false;
        newGuards(asTag(reg(in.b)), p);
        const Id t = make(NOp::NewObj, ty::Obj);
        at(t).imm = p.shape;
        at(t).aux = p.aux;
        at(t).state = here();
        const Id v = callJs(C, konst(p.fn), t, ty::Obj);
        at(v).cond = 1;
        def(v);
        return true;
    }
    /// The direct call of code `C` (null: of any that needs nothing special) with the window of the instruction in hand, or one
    /// that begins `shift` registers later: `f` on `t`.
    Id callJs(const CodeBlock* C, Id f, Id t, std::uint16_t type, unsigned shift = 0)
    {
        using namespace graph;
        const Ins& in = code.code[i_];
        const std::uint32_t c = callFrame(in.b, shift ? f : kNo);
        // `this` and two arguments go in registers too.
        const Id x = in.c >= 1 + shift ? asTag(reg(in.b + 2u + shift)) : konst(JSValue::undefined());
        const Id y = in.c >= 2 + shift ? asTag(reg(in.b + 3u + shift)) : konst(JSValue::undefined());
        const Id v = make(NOp::CallJs, type, f, t, x);
        at(v).in[3] = y;
        at(v).aux = c;
        at(v).cond = shift ? graph::kShifted : 0;
        at(v).imm = C ? C->uid : 0;
        at(v).state = here();
        need = std::max(need, in.b + shift + 1u + std::max(C ? C->nregs : 0u, kAnyCalleeRegs) + 1u);
        return v;
    }
    /// `aux`: the slots in the object, and from bit 8 on a bit for each that is stored just after.
    Id newObject(std::uint32_t shape, std::uint32_t aux)
    {
        const Id v = make(NOp::NewObj, graph::ty::Obj);
        at(v).imm = shape;
        at(v).aux = aux;
        at(v).state = here();
        def(v);
        made_.push_back({F.real(defAt_), shape});
        return v;
    }

    /// Whether cells are made in place here.
    bool inPlace() const { return mem::LocalHeap::kCanPopInline && !B.vm_.ctx.options.memoryLimit; }
    /// Array literals being made: the array, how many elements it has, whether all are numbers.
    std::uint32_t notGiven_ = ~0u;  ///< the read of an argument the call did not give (`NewArray` before it)
    Id spread_ = kNo;  ///< the array made last with what its literal begins with (`scriptVmSpreadNew`)
    struct Literal
    {
        Id array;
        std::uint32_t n;
        bool numbers;
        std::uint32_t end;
        std::uint32_t room;
        std::uint32_t whole = 0;  ///< how many it will have, while all are constants
        std::vector<JSValue> values{};  ///< those so far
    };
    std::map<unsigned, Literal> literals_;
    /// `new Array(n)`.
    bool newNative()
    {
        using namespace graph;
        const Ins& in = code.code[i_];
        JSValue f = noted(i_, note::Shape | note::NotInt | note::NotNum) || !inPlace() ? JSValue::undefined() : B.ssaNewArrayPlan(i_);
        const JSValue guess = in.c == 2 && !noted(i_, note::Shape | note::Miss) && inPlace() ? B.guessBefore(i_, in.b) : JSValue::undefined();
        if (isFunction(guess) && (static_cast<JSFunction*>(asObject(guess))->flags & JSFunction::kNative) &&
            static_cast<JSFunction*>(asObject(guess))->rare()->native == proxyCtorNative() &&
            !otherRealm(B.vm_, static_cast<JSFunction*>(asObject(guess)))) {
            B.holdValue(guess);
            ckBits(asTag(reg(in.b)), guess.bits);
            def(callC(ty::Obj, reinterpret_cast<std::uint64_t>(&scriptVmGraphNewProxy), {CCallee::kVm, 0, 1}, asTag(reg(in.b + 2u)), asTag(reg(in.b + 3u))));
            return true;
        }
        if (const JSValue g = in.c == 1 && !noted(i_, note::Shape | note::Miss) && inPlace() ? B.guessBefore(i_, in.b) : JSValue::undefined();
            isFunction(g) && (static_cast<JSFunction*>(asObject(g))->flags & JSFunction::kNative) &&
            static_cast<JSFunction*>(asObject(g))->rare()->native == tableCtorNative() && B.vm_.prototypeAt2(static_cast<JSFunction*>(asObject(g))) &&
            !otherRealm(B.vm_, static_cast<JSFunction*>(asObject(g)))) {
            B.holdValue(g);
            ckBits(asTag(reg(in.b)), g.bits);
            def(callC(ty::Obj, reinterpret_cast<std::uint64_t>(&scriptVmGraphNewTable), {CCallee::kVm, 0, 1}, asTag(reg(in.b)), asTag(reg(in.b + 2u))));
            return true;
        }
        // (`new date.constructor(value)` too, whose function is no global.)
        if (const JSValue g = in.c <= 3 && f.isUndefined() && !noted(i_, note::Shape | note::Miss) && inPlace() ? (at(reg(in.b)).op == NOp::KTag ? JSValue::raw(at(reg(in.b)).imm) : B.guessBefore(i_, in.b)) : JSValue::undefined();
            isFunction(g) && (static_cast<JSFunction*>(asObject(g))->flags & JSFunction::kNative) &&
            static_cast<JSFunction*>(asObject(g))->rare()->native == dateCtorNative() && !otherRealm(B.vm_, static_cast<JSFunction*>(asObject(g)))) {
            if (in.c > 1) {
                B.holdValue(g);
                ckBits(asTag(reg(in.b)), g.bits);
                def(callC(ty::Obj, reinterpret_cast<std::uint64_t>(&scriptVmGraphNewDate), {CCallee::kVm, 0, 1, 2, CCallee::kImm + in.c}, asTag(reg(in.b + 2u)),
                          asTag(reg(in.b + 3u)), in.c > 2 ? asTag(reg(in.b + 4u)) : konst(JSValue::undefined())));
                return true;
            }
            f = g;
        }
        if (isFunction(f) && !noted(i_, note::Miss) && static_cast<JSFunction*>(asObject(f))->rare()->native == tableCtorNative()) {
            B.holdValue(f);
            ckBits(asTag(reg(in.b)), f.bits);
            def(callC(ty::Obj, reinterpret_cast<std::uint64_t>(&scriptVmSsaNewTable), {CCallee::kVm, 0}, asTag(reg(in.b))));
            return true;
        }
        if (isFunction(f) && !noted(i_, note::Miss) && f.bits != B.vm_.arrayConstructor.bits) {
            // A Date, or a typed array of a length.
            B.holdValue(f);
            ckBits(asTag(reg(in.b)), f.bits);
            def(callC(ty::Obj, reinterpret_cast<std::uint64_t>(&scriptVmSsaNewNative), {CCallee::kVm, 0, 1, CCallee::kImm + in.c}, asTag(reg(in.b)),
                      in.c ? asTag(reg(in.b + 2u)) : konst(JSValue::undefined())));
            return true;
        }
        if (f.isUndefined() || f.bits != B.vm_.arrayConstructor.bits)
            return false;
        ckBits(asTag(reg(in.b)), f.bits);
        newArray();
        return true;
    }
    /// `super(...)` where `Object` or `Array` is what runs in the end.
    bool superCall()
    {
        using namespace graph;
        const Ins& in = code.code[i_];
        const Id v = asTag(reg(in.b));
        if (at(v).op != NOp::KTag || !isFunction(JSValue::raw(at(v).imm)) || noted(i_, note::Shape))
            return false;
        // (Classes with no constructor of their own pass the arguments on: the parent of each is in its shape.)
        auto* f = static_cast<JSFunction*>(asObject(JSValue::raw(at(v).imm)));
        graph::List<JSFunction*> passed;
        while (!(f->flags & JSFunction::kNative)) {
            JSObject* const up = f->isDictionary(B.vm_) ? nullptr : f->proto(B.vm_);
            const bool init = (f->h.flags & cellflags::kHasRare) && isFunction(f->rare()->fieldInit);
            if (!(f->code->flags & CodeBlock::kImplicit) || init || !up || up->cls() != ObjClass::Function)
                return false;
            passed.push_back(f);
            f = static_cast<JSFunction*>(up);
        }
        const bool array = toJSValue(f).bits == B.vm_.arrayConstructor.bits;
        if (!array && f->rare()->native != objectCtorNative())
            return false;
        Baseline::SsaNew p;
        if (array && !superArray(&p))
            return false;
        for (JSFunction* c : passed) {
            B.holdValue(toJSValue(c));
            ckShape(konst(toJSValue(c)), c->h.shape);
        }
        const Id t = asTag(reg(in.b + 1u));
        if (array) {
            // The array, with the prototype `this` was made with.
            ckShape(t, p.shape);
            const Id made = newArray();
            at(made).imm = std::uint64_t(B.vm_.rootShapeFor(asObject(p.proto), 0)->id) << 32;
        } else {
            defAs(in.b + 1u);  // (`Object` leaves the object as it is)
        }
        if (F.eff[i_].wr.size() > 1)
            def(t, 1);
        return true;
    }
    /// Whether `super(n)` of `Array` is made here, for the object of `p`.
    bool superArray(Baseline::SsaNew* p)
    {
        using namespace graph;
        const Ins& in = code.code[i_];
        JSFunction* const only = onlyFunctionOf(&code);
        if (in.c > 1 || noted(i_, note::Shape | note::NotInt | note::NotNum) || !inPlace() || !only ||
            !B.ssaNewPlan(i_, p, only))
            return false;
        B.holdValue(p->proto);
        return true;
    }
    /// The array `Array` makes with the instruction's arguments.
    Id newArray()
    {
        using namespace graph;
        const Ins& in = code.code[i_];
        const Id n = in.c ? asI32(reg(in.b + 2u), false) : kNo;
        const std::uint16_t ep = i_ < code.elemProf.size() ? code.elemProf[i_] : 0;
        const Id v = make(NOp::NewArr, ty::Obj, n);
        at(v).aux = std::uint32_t(!B.vm_.arrayKinds || (ep & elemprof::kArray) ? ObjClass::Array : ep & elemprof::kNumArray ? ObjClass::NumArray : ObjClass::IntArray);
        at(v).state = here();
        def(v);
        return v;
    }
    /// `key in o`: what the shape of a known object says, or what `Reflect.has` does (by the megamorphic table).
    bool inObject()
    {
        using namespace graph;
        const Ins& in = code.code[i_];
        const std::uint16_t met = i_ < code.elemProf.size() ? code.elemProf[i_] : 0;  // (of whole numbers only: `jitIn`)
        constexpr std::uint16_t kinds = elemprof::kArray | elemprof::kIntArray | elemprof::kNumArray;
        ObjClass cls;
        if (met && !(met & ~kinds) && (think(in.b) & ty::Int) && !noted(i_, note::Overflow) && (noted(i_, note::Shape | note::Miss) || !oneClass(met, &cls))) {
            // Of arrays of several classes, or where there was nothing in one.
            const Id o = asTag(reg(in.c)), v = make(NOp::LdElemAny, ty::Any & ~(ty::Uninit | ty::Box), o, index(in.b), ckCell(o));
            at(v).aux = met;
            at(v).cond = 3;
            def(cmpBits(NE, v, kHole));
            return true;
        }
        if (noted(i_, note::Miss) || !(think(in.c) & ty::Obj))
            return false;
        const bool shapes = !noted(i_, note::Shape);
        const Id key = asTag(reg(in.b)), o = asTag(reg(in.c));
        const JSValue *const k = constant(key), *const known = constant(o);
        if (shapes && k && known && isObject(*known) && asObject(*known)->cls() == ObjClass::Plain && (isSymbol(*k) || (isString(*k) && asString(*k)->interned)) &&
            !asObject(*known)->isDictionary(B.vm_) && asObject(*known)->findOwn(B.vm_, k->asCell())) {
            ckShape(o, asObject(*known)->h.shape);
            def(konst(JSValue::boolean(true)));
            return true;
        }
        // `k in a` of an array, and `v !== undefined || k in a` right after `v = a[k]`: the place holds something, as it did so far.
        if (met && !shapes)
            return false;
        const bool number = shapes && !noted(i_, note::NotInt | note::NotNum) && (within(think(in.b), ty::Int) || (met && (think(in.b) & ty::Int)));
        bool dense = number && met && oneClass(met, &cls);
        for (std::uint32_t j = i_; number && !dense && j-- > 0 && i_ - j < 8;)
            if (const Ins& read = code.code[j]; read.opcode() == Op::GetElem && read.b == in.c && read.c == in.b && j < code.elemProf.size())
                dense = code.elemProf[j] && oneClass(met ? met : code.elemProf[j], &cls);
        if (dense) {
            const Id idx = index(in.b), tok = ckCls(o, cls);
            const Id in1 = make(NOp::CkBound, 0, idx, make(NOp::LdLen, ty::Int, o, tok)), els = make(NOp::LdElems, 0, o, tok);
            if (cls == ObjClass::NumArray)
                make(NOp::CkHoleF, 0, make(NOp::LdElemF, ty::Num, els, idx, in1));
            else
                ckNot(make(NOp::LdElem, cls == ObjClass::IntArray ? ty::Int | ty::Hole : (ty::Any & ~(ty::Uninit | ty::Box)), els, idx, in1), kHole);
            def(konst(JSValue::boolean(true)));
            return true;
        }
        if (met == elemprof::kOther && number && B.vm_.realms_.empty() && B.vm_.plainHoleStores()) {
            // A whole number in a table of them, or in no object's prototype.
            const Id idx = index(in.b), tok = ckCls(o, ObjClass::Plain);
            ckValid(B.vm_.holeStoreCell());
            const Id v = make(NOp::LdInt, ty::Any & ~(ty::Uninit | ty::Box), o, idx, make(NOp::LdDict, 0, o, tok));
            at(v).in[3] = tok;
            at(v).aux = 3;
            const Id has = cmpBits(NE, v, kHole);
            def(has);
            return true;
        }
        // (A symbol may be a private name, which no prototype and no trap is asked for.)
        if (!(think(in.b) & ty::Str) || met)
            return false;
        if (const int seen = shapes && k ? hadAtRead(o, in.c, *k) : -1; seen >= 0) {
            def(konst(JSValue::boolean(seen != 0)));
            return true;
        }
        if (!shapes && !within(think(in.b), ty::Str))
            return false;  // (a symbol came, and leaves at the look below each time)
        ckType(key, ty::Str);
        const Id v = hasOwn(o, key);
        if (at(v).op == NOp::HasOwn)
            at(v).cond = 2;
        def(v);
        return true;
    }
    /// `o[k]` and then `k in o`: whether `o`, in register `r`, has or inherits `k`, as the shapes say that a read of it before met,
    /// which are checked. -1: not known.
    int hadAtRead(Id o, unsigned r, JSValue k)
    {
        for (std::uint32_t j = i_, most = 200; j-- > 0 && most--;) {
            const Ins& read = code.code[j];
            if (read.opcode() != Op::GetProp || read.b != r || reinterpret_cast<const void*>(code.atoms[read.c]) != k.asCell())
                continue;
            if (code.code[j + 1].opcode() != Op::Cache || code.code[j + 1].a == kNoCache || (code.caches[code.code[j + 1].a].flags & InlineCache::kMegaSite))
                return -1;
            const std::vector<Baseline::ReadEntry> es = B.ssaReadEntries(j);
            if (es.empty() || std::any_of(es.begin(), es.end(), [&](const Baseline::ReadEntry& e) { return e.watched || e.view || e.absent != es[0].absent || !B.liveShape(e.shape); }))
                return -1;
            es.size() == 1 ? ckShape(o, es[0].shape) : ckShapes(o, es);
            for (const Baseline::ReadEntry& e : es)
                if (e.validity)
                    ckValid(e.validity);
            return !es[0].absent;
        }
        return -1;
    }
    /// `v instanceof f` for a function whose `prototype` is where it is made: a walk along the shapes' prototypes.
    bool instanceOf()
    {
        using namespace graph;
        const Ins& in = code.code[i_];
        VM& vm = B.vm_;
        if (vm.proxyAsProto || noted(i_, note::Shape))
            return false;
        const Id fv = asTag(reg(in.c));
        const JSValue g = at(fv).op == NOp::KTag ? JSValue::raw(at(fv).imm) : B.guessBefore(i_, in.c);
        if (!isFunction(g))
            return false;
        auto* const f = static_cast<JSFunction*>(asObject(g));
        if ((f->flags & (JSFunction::kLazyProps | JSFunction::kBound)) || !vm.prototypeAt2(f) || !isObject(*f->slotAt(2)) ||
            (vm.hasInstanceSeen && vm.inheritsHasInstance(f)))
            return false;
        const JSValue want = *f->slotAt(2);
        B.holdValue(g);
        B.holdValue(want);
        // As for a `new` (`newGuards`): a class keeps its `prototype`, another function's is watched. A check of the shape would
        // fail for good once a `new` compiled later has the function watched, which gives it a shape of its own.
        const Entry proto = f->shapeOf(vm)->entryAt(2);
        const bool fixed = proto.key == vm.atoms.prototype && !(proto.attrs & (attr::kWritable | attr::kConfigurable));
        const bool watched = !fixed && !f->rareOf(vm).watchBroken && vm.watchMethod(f, f);
        ckEpoch();
        ckBits(fv, g.bits);
        if (!fixed && !watched) {
            const Id k = konst(g);
            const Id tok = ckShape(k, f->h.shape);
            ckBits(ldSlot(k, f->h.shape, 2, f->h.aux, tok), want.bits);
        }
        const Id v = make1(NOp::InstOf, ty::Bool, asTag(reg(in.b)), reinterpret_cast<std::uint64_t>(asObject(want)) | std::uint64_t(vm.instanceNumber(asObject(want))) << 48);
        // A shape of its objects that the code meets, the next one if it can be: compared first.
        for (std::size_t k = 0, n = code.code.size(); k < n && !at(v).aux; ++k) {
            const Ins& c = code.code[(i_ + k) % n];
            if (c.opcode() == Op::Cache && std::size_t(c.a) < code.caches.size() && code.caches[c.a].shape)
                if (const Shape* const s = B.liveShape(code.caches[c.a].shape); s && s->proto == asObject(want))
                    at(v).aux = s->id;
        }
        def(v);
        return true;
    }

    // ---- the ends of blocks ----
    void branch(Id c, bool jumpWhen)
    {
        graph::GBlock& b = G.blocks[b_];
        if (b.succs.size() < 2) {
            // The way the jump would go is not in this code.
            const Id k = make(NOp::CkI, 0, c);
            at(k).cond = jumpWhen ? graph::EQ : graph::NE;
            at(k).flag |= graph::kFImm;
            return;
        }
        // succs[0] of the front is the way on, succs[1] the jump's.
        make(NOp::Br, 0, c);
        if (jumpWhen)
            std::swap(b.succs[0], b.succs[1]);
        ended_ = true;
    }
    /// Out, always: the way on of the block is one nothing takes.
    void never()
    {
        const Id k = make(NOp::CkI, 0, kint(0));
        at(k).cond = graph::NE;
        at(k).flag |= graph::kFImm;
    }
    void branchGeneric(bool calm = false)
    {
        using namespace graph;
        GBlock& b = G.blocks[b_];
        if (b.succs.size() < 2)
            return never();
        const std::uint32_t c = callFrame(code.nregs);
        const Id v = make(NOp::BrGen, 0);
        at(v).aux = c;
        at(v).cond = calm;
        std::swap(b.succs[0], b.succs[1]);  // (taken when the jump is)
        ended_ = true;
    }
    void compareJump(Op op, unsigned ra, unsigned rb, bool imm, std::int32_t k, bool jumpWhen)
    {
        const Id c = compare(op, ra, rb, imm, k);
        if (c == kNo)
            branchGeneric(G.blocks[b_].succs.size() > 1 && prim(ra) && (imm || prim(rb)));
        else
            branch(c, jumpWhen);
    }
    /// The name of slot `index` of `o`, or null.
    static Key nameAt(JSObject* o, std::uint32_t index, VM& vm)
    {
        const Shape* s = o->shapeOf(vm);
        while (s && !s->isDictionary() && s->count > index + 1)
            s = s->parent;
        return s && !s->isDictionary() && s->count == index + 1 ? s->key : nullptr;
    }
    /// Whether what `key` reads on `cell` calls the getter `fn`.
    static SCRIPT_JIT_ABI std::uint64_t graphGetterIs(VM* vm, std::uint64_t cell, Key key, std::uint64_t fn) noexcept
    {
        const JSValue v = JSValue::raw(cell);
        const GetterSetter* const pair = isObject(v) ? accessorOf(*vm, asObject(v), key) : nullptr;
        return JSValue::boolean(pair && pair->getter.bits == fn).bits;
    }
    /// The test of a getter or a setter of an object known here: a constant while the object and its prototypes are watched. (The
    /// body may read a constant of the same object, whose watch gives it a new shape.)
    bool constantGetter(Id v)
    {
        using namespace graph;
        const Ins& in = code.code[i_];
        const bool set = in.opcode() == Op::JNotSetter;
        const Ins& access = code.code[i_ + 1 + std::uint32_t(std::int32_t(in.jump16()))];
        const JSValue* const k = constant(v);
        if (!k || !isObject(*k) || access.opcode() != (set ? Op::PutProp : Op::GetProp))
            return false;
        JSObject* const o = asObject(*k);
        for (JSObject* holder = o; holder; holder = holder->proto(B.vm_)) {
            if (holder->cls() != ObjClass::Plain || holder == B.vm_.global || (holder->rare() && holder->rare()->watchBroken))
                return false;
            std::uint8_t attrs = 0;
            const JSValue* const slot = holder->findOwn(B.vm_, code.atoms[set ? access.b : access.c], &attrs);
            if (!slot)
                continue;
            if (!(attrs & attr::kAccessor))
                return false;
            const auto* const pair = reinterpret_cast<const GetterSetter*>(slot->asCell());
            if ((set ? pair->setter : pair->getter).bits != code.consts[in.b].bits || !B.vm_.watchMethod(o, holder))
                return false;
            ckEpoch();
            if (G.blocks[b_].succs.size() >= 2)
                branch(kint(1), false);
            return true;
        }
        return false;
    }
    /// The object of a getter's or a setter's test may have another shape since the test's cache was made (`VM::ownTree`). Then the access
    /// on the other way has learned it: the first entry of its cache that the test's cache does not have becomes the
    /// first of that. (Of an own accessor the code made looks at the function itself.) Whether there was one.
    bool learnPair()
    {
        const Ins& in = code.code[i_];
        const bool set = in.opcode() == Op::JNotSetter;
        const std::uint32_t j = i_ + 1 + std::uint32_t(std::int32_t(in.jump16()));
        if (j + 1 >= code.code.size() || code.code[j].opcode() != (set ? Op::PutProp : Op::GetProp) || code.code[j + 1].opcode() != Op::Cache)
            return false;
        const auto polyOf = [&](std::uint32_t at) -> PolyCache* {
            const std::uint16_t id = code.code[at].a;
            const InlineCache* const ic = id < code.caches.size() ? &code.caches[id] : nullptr;
            return ic && !ic->shape && ic->pad && ic->pad <= code.poly.size() ? const_cast<PolyCache*>(&code.poly[ic->pad - 1]) : nullptr;
        };
        PolyCache *const to = polyOf(i_ + 1), *const from = polyOf(j + 1);
        for (std::uint8_t k = 0; to && from && k < from->n; ++k) {
            const PolyEntry e = from->e[k];
            if (e.kind == PolyEntry::ProtoAccessor) {
                if (!e.validity || !e.validity->valid)
                    continue;
                const auto* const pair = reinterpret_cast<const GetterSetter*>(e.holder->slotAt(e.index)->asCell());
                if ((set ? pair->setter : pair->getter).bits != code.consts[in.b].bits)
                    continue;
            } else if (e.kind != PolyEntry::OwnAccessor || !B.vm_.shapeById(e.shape) || B.vm_.shapeById(e.shape)->id != e.shape) {
                continue;
            }
            if (std::any_of(to->e, to->e + to->n, [&](const PolyEntry& x) { return x.shape == e.shape; }))
                continue;
            if (e.validity)
                B.vm_.retainValidity(e.validity);
            if (to->n < std::size(to->e))
                ++to->n;
            else if (to->e[to->n - 1].validity)
                B.vm_.releaseValidity(to->e[to->n - 1].validity);
            std::copy_backward(to->e, to->e + to->n - 1, to->e + to->n);
            to->e[0] = e;
            return true;
        }
        return false;
    }
    /// The list of `f.apply(that, list)` or `f(...list)`: checked to be a plain array of the kind its elements were read from here,
    /// as long as the call was merged for. (The call the long way is then no way through the loop it is in.)
    bool listAsSeen(Id v)
    {
        using namespace graph;
        const Ins& in = code.code[i_];
        std::uint32_t j = i_ + 1;
        while (j < code.code.size() && j < i_ + 8 && code.code[j].opcode() != Op::GetElem)
            ++j;
        const std::uint16_t ep = j < code.elemProf.size() && code.code[j].opcode() == Op::GetElem ? code.elemProf[j] : 0;
        ObjClass cls;
        if (!B.vm_.arrayRootShape)
            B.vm_.arrayRootShape = B.vm_.rootShapeFor(B.vm_.protos.array, 0)->id;
        const std::uint32_t root = B.vm_.arrayRootShape;
        if (!oneClass(ep, &cls) || ((in.b & 0x8000u) && !arraysWatched()))
            return false;
        if (in.b & 0x8000u)
            ckEpoch();
        const Id len = make(NOp::CkI, 0, make(NOp::LdLen, ty::Int, v, make1(NOp::CkCls, 0, v, 0, std::uint32_t(cls), ckShape(v, root))), kint(in.b & 0x7FFF));
        at(len).cond = EQ;
        if (G.blocks[b_].succs.size() >= 2)
            branch(kint(1), false);
        return true;
    }
    /// `kind` 0: the test of a getter or a setter (`getterTest`), 1: `scriptFnTest`, 2: `argsListTest`.
    void testJump(std::uint32_t kind)
    {
        using namespace graph;
        const Ins& in = code.code[i_];
        const Id v = asTag(reg(in.a));
        const auto pairIs = [&](Id pair) {
            make1(NOp::CkPair, 0, pair, code.consts[in.b].bits, std::uint32_t(in.opcode() == Op::JNotSetter ? kGsSetter : kGsGetter));
        };
        if (kind == 0 && constantGetter(v))
            return;
        if (kind == 0) {
            const bool learned = learnPair();
            List<PolyEntry> es;
            for (std::uint32_t k = 0; k < std::size(PolyCache{}.e); ++k)
                if (const PolyEntry* const e = B.getterEntry(i_, k))
                    es.push_back(*e);
            const std::uint16_t id = code.code[i_ + 1].a;
            const bool mega = !es.empty() && (code.caches[id].flags & InlineCache::kMegaSite);
            // The same function for more shapes than the cache has: `VM::accessors` says what an object has.
            const Key name = mega && es[0].holder ? nameAt(es[0].holder, es[0].index, B.vm_) : nullptr;
            if (name && in.opcode() == Op::JNotGetter) {
                const Id is = callC(ty::Bool, reinterpret_cast<std::uint64_t>(&graphGetterIs),
                                    {CCallee::kVm, 0, CCallee::kImm + std::int64_t(reinterpret_cast<std::uint64_t>(name)),
                                     CCallee::kImm + std::int64_t(code.consts[in.b].bits)}, v);
                branch(cmpBits(EQ, is, JSValue::boolean(true).bits), false);
                return;
            }
            const auto placeOf = [&](const PolyEntry& x) { return x.kind == PolyEntry::OwnAccessor ? std::uint64_t(x.index) << 32 | B.liveShape(x.shape)->aux : ~std::uint64_t(0); };
            if ((learned || !noted(i_, note::Shape)) && !mega && !es.empty() && std::all_of(es.begin(), es.end(), [&](const PolyEntry& x) { return placeOf(x) == placeOf(es[0]); })) {
                // Guards the getter's body gains from too.
                const PolyEntry* const e = &es[0];
                if (e->kind == PolyEntry::OwnAccessor) {
                    const Id tok = es.size() == 1 ? ckShape(v, e->shape) : ckShapes(v, es);
                    pairIs(ldSlot(v, e->shape, e->index, B.liveShape(e->shape)->aux, tok));
                } else {
                    if (es.size() == 1)
                        ckShape(v, e->shape);
                    else
                        ckShapes(v, es);
                    bool watched = false;
                    for (std::size_t k = 0; k < es.size(); ++k) {
                        const auto same = [&](const PolyEntry& x) { return x.validity == es[k].validity && x.holder == es[k].holder && x.index == es[k].index; };
                        if (std::any_of(es.begin(), es.begin() + std::ptrdiff_t(k), same))
                            continue;
                        // On a prototype that is watched it is a constant, as a method is.
                        const auto* const now = reinterpret_cast<const GetterSetter*>(es[k].holder->slotAt(es[k].index)->asCell());
                        const Shape* const from = B.liveShape(es[k].shape);
                        if (from && es[k].validity->valid && (in.opcode() == Op::JNotSetter ? now->setter : now->getter).bits == code.consts[in.b].bits &&
                            B.vm_.watchMethod(from->proto, es[k].holder)) {
                            watched = true;
                            continue;
                        }
                        const Id tok = ckValid(es[k].validity);
                        B.holdValue(toJSValue(es[k].holder));
                        pairIs(ldSlot(konst(toJSValue(es[k].holder)), es[k].holder->h.shape, es[k].index, es[k].holder->h.aux, tok));
                    }
                    if (watched)
                        ckEpoch();
                }
                if (G.blocks[b_].succs.size() >= 2)
                    branch(kint(1), false);
                return;
            }
        }
        if (kind == 2 && !noted(i_, note::Shape) && listAsSeen(v))
            return;
        // Always the jump: of what is no object no script function, and `IterInit` takes what never ran the way on here as well.
        const auto& to = G.blocks[b_].succs;
        if (to.size() > 1 && ((kind == 1 && !(typeReg(in.a) & ty::Obj)) || (kind == 3 && F.blocks[to[0]].cold)))
            return branch(kint(0), false);
        const Id c = make1(NOp::IsTest, ty::Bool, v, kind == 0 ? i_ : kind == 2 ? in.b : 0, kind);
        branch(c, false);
    }
    /// Whether block `d` runs before the block in hand each time.
    bool dominated(std::uint32_t d) const
    {
        std::uint32_t b = b_;
        while (b != kNo && b != d)
            b = G.blocks[b].idom;
        return b == d;
    }
    bool codeTest()
    {
        using namespace graph;
        const Ins& in = code.code[i_];
        const JSValue want = code.consts[in.b];
        const Id v = asTag(reg(in.a));
        const bool exits = G.blocks[b_].succs.size() < 2;
        CodeBlock* C = want.isInt32() ? B.vm_.codeByUid(std::uint64_t(want.asInt32())) : static_cast<JSFunction*>(asObject(want))->code;
        // A loose function takes an object only as its `this` as it is: the call the long way makes one.
        Id self = kNo;
        if (!C || !(C->flags & (CodeBlock::kStrict | CodeBlock::kArrow | CodeBlock::kNoThis))) {
            self = asTag(reg(in.a + 1u));
            if (at(self).type && !(at(self).type & ty::Obj)) {
                if (exits)
                    return never(), true;
                return branch(kint(0), false), true;
            }
            if (within(at(self).type, ty::Obj)) {
                self = kNo;
            } else if (exits) {
                ckObj(self);
                self = kNo;
            }
        }
        auto fork = [&](Id is) {
            if (self != kNo) {
                const Id obj = make(NOp::IsType, ty::Bool, self);
                at(obj).aux = ty::Obj;
                is = make(NOp::AndI, ty::Bool, is, obj);
            }
            if (C)
                fnForks_.push_back({v, G.blocks[b_].succs[0], C});
            branch(is, false);
        };
        if (!want.isInt32()) {
            if (exits)
                fnChecks_.push_back(ckBits(v, want.bits));
            else
                fork(cmpBits(EQ, v, want.bits));
            return true;
        }
        if (!C) {
            if (exits)
                return never(), true;
            return branch(kint(0), false), true;
        }
        if (const JSValue* k = constant(v); k && isFunction(*k)) {
            const CodeBlock* now = static_cast<JSFunction*>(asObject(*k))->code;
            const bool same = now && now->rootUid == C->rootUid;
            // (The code a function runs is only ever changed for a copy of itself.)
            if (same) {
                if (!exits)
                    fork(kint(1));
                return true;
            }
        }
        if (at(v).op == NOp::NewClos) {
            const bool same = at(v).imm == C->rootUid;
            if (exits)
                return same ? true : (never(), true);
            fork(kint(same));
            return true;
        }
        // One of the functions known of the shapes read: it is that very one, or none of this code.
        if (const Node& r = at(v); r.op == NOp::LdPoly) {
            std::uint64_t found = 0;
            bool plain = !(r.flag & kFTable);
            for (const GetEntry& e : G.gets[r.aux]) {
                plain = plain && e.constant;
                if (e.code != C->rootUid)
                    continue;
                plain = plain && (!found || found == e.constant);
                found = e.constant;
            }
            if (plain) {
                if (exits) {
                    if (!found)
                        return never(), true;
                    fnChecks_.push_back(ckBits(v, found));
                    return true;
                }
                fork(found ? cmpBits(EQ, v, found) : kint(0));
                return true;
            }
        }
        // (One handed in is asked for its code alone: the next call may hand in another, and the test stands before a loop.)
        JSFunction* const one = at(v).op == NOp::Param ? nullptr : onlyFunctionOf(C);
        if (one && !noted(i_, note::Shape)) {
            B.holdValue(toJSValue(one));
            if (exits) {
                fnChecks_.push_back(ckBits(v, toJSValue(one).bits));
                return true;
            }
        }
        if (exits) {
            fnChecks_.push_back(make1(NOp::CkFn, 0, v, C->rootUid, 0, ckCell(v)));
            return true;
        }
        const Id c = make1(NOp::IsFn, ty::Bool, v, C->rootUid);
        at(c).aux = 1;
        fork(c);
        return true;
    }

    void instruction()
    {
        using namespace graph;
        const Ins& in = code.code[i_];
        const Op op = in.opcode();
        auto imm16 = [&]() { return std::int32_t(std::int16_t(in.c)); };
        #if defined(SCRIPT_JIT_ENV_OVERRIDE)
        // GRAPH_GEN=from,to,compile: the property, element and call instructions there the generic way, in that compile on.
        static const char* const gen = std::getenv("GRAPH_GEN");
        if (gen) {
            static const std::vector<unsigned> g = [] {
                std::vector<unsigned> v(3, 0);
                std::sscanf(gen, "%u,%u,%u", &v[0], &v[1], &v[2]);
                return v;
            }();
            const bool some = op == Op::GetProp || op == Op::PutProp || op == Op::InitProp || op == Op::GetElem || op == Op::PutElem || op == Op::PutUpval ||
                              op == Op::PutBox || op == Op::GetGlobal || op == Op::Call || op == Op::NewThis || op == Op::GetUpval || op == Op::GetBox;
            if (some && unsigned(graphCount) >= g[2] && i_ >= g[0] && i_ < g[1])
                return generic();
        }
#endif
        switch (op) {
        case Op::Nop: return;
        case Op::LoadK: def(konst(code.consts[in.kIndex()])); return;
        case Op::LoadInt: def(konst(JSValue::int32(in.imm()))); return;
        case Op::LoadUndef: def(konst(JSValue::undefined())); return;
        case Op::LoadNull: def(konst(JSValue::null())); return;
        case Op::LoadTrue: def(konst(JSValue::boolean(true))); return;
        case Op::LoadFalse: def(konst(JSValue::boolean(false))); return;
        case Op::LoadHole: def(konst(JSValue::raw(kHole))); return;
        case Op::LoadUninit: def(konst(JSValue::raw(kUninit))); return;
        case Op::CheckInit: {
            const Id v = asTag(reg(in.a));
            if (at(v).type & ty::Uninit)
                ckNot(v, kUninit);
            return;
        }
        case Op::CheckObject:
            if (noted(i_, note::Shape))
                return generic();
            ckObj(asTag(reg(in.a)));
            return;
        case Op::Add: case Op::Sub: case Op::Mul: case Op::Div: case Op::Mod: arithmetic(op, in.b, in.c, false, 0); return;
        case Op::Exp: arithmetic(op, in.b, in.c, false, 0); return;
        case Op::AddI: arithmetic(Op::Add, in.b, 0, true, imm16()); return;
        case Op::SubI: arithmetic(Op::Sub, in.b, 0, true, imm16()); return;
        case Op::MulI: arithmetic(Op::Mul, in.b, 0, true, imm16()); return;
        case Op::ModI: arithmetic(Op::Mod, in.b, 0, true, imm16()); return;
        case Op::Inc: arithmetic(Op::Add, in.b, 0, true, 1); return;
        case Op::Dec: arithmetic(Op::Sub, in.b, 0, true, 1); return;
        case Op::Neg: {
            const Arith how = arith(i_, op, think(in.b), ty::Int);
            if (how == kGeneric)
                return operatorOf(op, in.b, code.nregs);
            if (how == kInt) {
                const Id a = asI32(reg(in.b));
                const Id z = make(NOp::CkI, 0, a);  // (zero makes a double)
                at(z).cond = NE;
                at(z).flag |= kFImm;
                def(make(NOp::SubIO, ty::Int, kint(0), a));
                return;
            }
            def(make(NOp::NegF, ty::Num, asF64(reg(in.b))));
            return;
        }
        case Op::ToNumber: case Op::ToNumeric: {
            if (within(typeReg(in.b), ty::Num))
                return def(reg(in.b));
            if (typeReg(in.b) == ty::Bool)
                return def(make(NOp::AndI, ty::Int, asI32(reg(in.b)), kint(1)));
            const Arith how = arith(i_, op, think(in.b), ty::Int);
            if (how == kGeneric) {
                if (op == Op::ToNumeric && !noted(i_, note::Shape) && (think(in.b) & ty::Big) && prof(i_) == 8) {
                    ckType(asTag(reg(in.b)), ty::Big);
                    return def(reg(in.b));
                }
                if ((think(in.b) & ty::Str) && !noted(i_, note::Shape | note::Miss)) {
                    // (A symbol and a BigInt leave.)
                    const Id v = asTag(reg(in.b));
                    ckType(v, ty::Prim);
                    return def(pureC(ty::Num, reinterpret_cast<std::uint64_t>(&graphToNumber), {CCallee::kVm, 0}, v));
                }
                if (op == Op::ToNumber && prim(in.b))
                    return def(pureC(ty::Num, reinterpret_cast<std::uint64_t>(&graphToNumber), {CCallee::kVm, 0}, asTag(reg(in.b))));
                return operatorOf(Op::Sub, in.b, code.nregs);
            }
            def(how == kInt ? asI32(reg(in.b), false) : asF64(reg(in.b)));
            return;
        }
        case Op::BitAnd: case Op::BitOr: case Op::BitXor: case Op::Shl: case Op::Shr: case Op::UShr:
        case Op::BitAndI: case Op::BitOrI: case Op::BitXorI: case Op::ShlI: case Op::ShrI: case Op::UShrI: case Op::BitNot: {
            const bool imm = op != Op::BitAnd && op != Op::BitOr && op != Op::BitXor && op != Op::Shl && op != Op::Shr && op != Op::UShr;
            const std::uint16_t ta = think(in.b), tb = imm ? std::uint16_t(ty::Int) : think(in.c);
            if (noted(i_, note::NotNum) || (prof(i_) & 8) || !(ta & (ty::Num | ty::Bool | ty::Undef | ty::Null)) || !(tb & (ty::Num | ty::Bool | ty::Undef | ty::Null)))
                return operatorOf(op, in.b, imm ? code.nregs : in.c);
            const Id a = asBits(reg(in.b));
            const Id b = op == Op::BitNot ? kint(-1) : imm ? kint(imm16()) : asBits(reg(in.c));
            NOp what = NOp::XorI;
            switch (op) {
            case Op::BitAnd: case Op::BitAndI: what = NOp::AndI; break;
            case Op::BitOr: case Op::BitOrI: what = NOp::OrI; break;
            case Op::Shl: case Op::ShlI: what = NOp::ShlI; break;
            case Op::Shr: case Op::ShrI: what = NOp::ShrI; break;
            case Op::UShr: case Op::UShrI: what = NOp::UShrI; break;
            default: break;
            }
            const Id v = make(what, ty::Int, a, b);
            if (what != NOp::UShrI || !(F.wants[i_] & want::Exact))
                return def(v);
            const bool wide = noted(i_, note::Overflow) || (prof(i_) & 2);
            def(wide ? make(NOp::U2F, ty::Num, v) : make(NOp::NonNeg, ty::Int, v));
            return;
        }
        case Op::Lt: case Op::Le: case Op::Gt: case Op::Ge: case Op::Eq: case Op::StrictEq: {
            const Id c = compare(op, in.b, in.c, false, 0);
            return c != kNo ? def(c) : prim(in.b) && prim(in.c) ? quiet(ty::Bool) : generic();
        }
        case Op::Ne: case Op::StrictNe: {
            const Id c = compare(op, in.b, in.c, false, 0);
            return c != kNo ? def(make(NOp::NotB, ty::Bool, c)) : prim(in.b) && prim(in.c) ? quiet(ty::Bool) : generic();
        }
        case Op::Not: def(make(NOp::NotB, ty::Bool, asBool(reg(in.b)))); return;
        case Op::GetProp:
            if (!getProp()) {
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
                static const bool reads = std::getenv("GRAPH_READS") != nullptr;
                if (reads) {
                    const std::uint16_t id = code.code[i_ + 1].opcode() == Op::Cache ? code.code[i_ + 1].a : kNoCache;
                    const InlineCache* ic = id == kNoCache ? nullptr : &code.caches[id];
                    std::string kinds;
                    bool dead = false;
                    if (ic && ic->pad && ic->pad <= code.poly.size())
                        for (std::uint8_t k = 0; k < code.poly[ic->pad - 1].n; ++k) {
                            kinds += std::to_string(int(code.poly[ic->pad - 1].e[k].kind)) + (code.poly[ic->pad - 1].e[k].validity && !code.poly[ic->pad - 1].e[k].validity->valid ? "x " : " ");
                            dead = dead || !B.liveShape(code.poly[ic->pad - 1].e[k].shape);
                        }
                    std::fprintf(stderr, "generic read %s@%u .%s depth %u prof %u notes %u entries %zu%s: shape %u next %u holder %d poly %s\n", mapName(&code).c_str(), i_,
                                 toUtf8(asStringCell(code.atoms[in.c])->text()).c_str(), G.blocks[b_].depth, unsigned(i_ < code.prof.size() ? code.prof[i_] : 0),
                                 unsigned(i_ < notes.size() ? notes[i_] : 0), B.ssaReadEntries(i_).size(), dead ? " dead" : "", ic ? ic->shape : 0, ic ? ic->next : 0, ic && ic->holder ? 1 : 0, kinds.c_str());
                }
#endif
                generic();
            }
            return;
        case Op::DefPrivate: case Op::DefPrivMethod:
            if (!defPrivate())
                generic();
            return;
        case Op::PutProp: case Op::InitProp:
            if (!putProp()) {
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
                static const bool puts = std::getenv("GRAPH_PUTS") != nullptr;
                if (puts) {
                    const std::uint16_t id = code.code[i_ + 1].a;
                    const InlineCache* ic = id == kNoCache ? nullptr : &code.caches[id];
                    std::fprintf(stderr, "generic put %s of %s depth %u prof %u notes %u: %s", mapName(&code).c_str(), toUtf8(asStringCell(code.atoms[in.b])->text()).c_str(),
                                 G.blocks[b_].depth, unsigned(i_ < code.prof.size() ? code.prof[i_] : 0), unsigned(i_ < notes.size() ? notes[i_] : 0), ic ? "" : "no cache");
                    if (ic) {
                        std::fprintf(stderr, "shape %u next %u holder %d flags %u", ic->shape, ic->next, ic->holder != nullptr, unsigned(ic->flags));
                        for (unsigned k = 0; ic->pad && k < code.poly[ic->pad - 1].n; ++k)
                            std::fprintf(stderr, " kind%d", int(code.poly[ic->pad - 1].e[k].kind));
                    }
                    std::fprintf(stderr, "\n");
                }
#endif
                generic();
            }
            return;
        case Op::GetElem:
            if (!getElem())
                generic();
            return;
        case Op::PutElem:
            if (!putElem())
                generic();
            return;
        case Op::ToKey:
            // (A name is its own key.)
            if (noted(i_, note::Shape) || !(think(in.b) & (ty::Str | ty::Sym)))
                return generic();
            ckType(asTag(reg(in.b)), think(in.b) & ty::Str ? ty::Str : ty::Sym);
            def(asTag(reg(in.b)));
            return;
        case Op::InitElem:
            if (!initElem())
                generic();
            return;
        case Op::NewObject:
            if (in.c || !inPlace())
                return quiet(ty::Obj);
            newObject(B.vm_.rootShapeFor(B.vm_.protos.object, std::uint8_t(in.b))->id, in.b | 0xFFFFFFu << 8);
            return;
        case Op::NewBox: {
            if (!inPlace())
                return quiet(ty::Box);
            const Id v = make(NOp::NewBox, ty::Box, asTag(reg(in.a)));
            at(v).state = here();
            def(v);
            return;
        }
        case Op::CopyBox: {
            if (!inPlace())
                return quiet(ty::Box);
            const Id v = make(NOp::NewBox, ty::Box, make(NOp::LdBox, ty::Any & ~ty::Box, asTag(reg(in.a))));
            at(v).state = here();
            def(v);
            return;
        }
        case Op::Closure: {
            const CodeBlock* child = code.children[in.b];
            const std::uint32_t n = std::uint32_t(child->upvals.size());
            // (Nor one of which not two were made: a function that is left out here is not counted, and `VM::sharedBox` would take
            // the variables of the one made for those of all.)
            if (!inPlace() || JSFunction::bytesFor(n) > 512 || JSFunction::outOfLine(n) || (child->flags & CodeBlock::kGenerator) || !child->tries.bornMore)
                return quiet(ty::Obj);
            graph::List<Id> boxes;
            for (const UpvalDesc& d : child->upvals)
                boxes.push_back(d.fromParentLocal ? asTag(reg(d.index + closureBase(in)))
                                : closureFn(in) >= 0 ? fnBox(unsigned(closureFn(in)), d.index) : make1(NOp::LdUpBox, ty::Box, kNo, d.index));
            const Id v = make(NOp::NewClos, ty::Obj);
            at(v).imm = child->rootUid;
            at(v).aux = closureFn(in) >= 0;  // (the frame may not hold that function, one never made)
            at(v).state = here();
            at(v).ext = std::uint32_t(G.lists.size());
            G.lists.push_back(std::move(boxes));
            def(v);
            return;
        }
        case Op::NewArray: {
            literals_.erase(in.a);
            if (const Ins &at1 = code.code[i_ + 1], &at2 = code.code[i_ + 2]; in.c == 2 && !in.b && at1.opcode() == Op::LoadInt && at1.a != in.a && at2.opcode() == Op::GetElem &&
                                                                              at2.b == in.a && at2.c == at1.a && !noted(i_, note::Shape | note::Miss) && B.vm_.plainHoleStores()) {
                // `arguments[2]` of a call that gave no third one: `Object.prototype` has no such name either.
                ckValid(B.vm_.holeStoreCell());
                notGiven_ = i_ + 2;
            }
            if (const Ins& next = code.code[i_ + 1]; Op(next.op) == Op::SpreadArr && next.b == in.a && next.c != in.a && inPlace() && !noted(i_, note::Shape | note::Miss))
                return def(spread_ = callC(ty::Obj, reinterpret_cast<std::uint64_t>(&scriptVmSpreadNew), {CCallee::kVm, 0, CCallee::kImm + in.b}, asTag(reg(next.c))));
            if (!inPlace() || in.b > (in.c ? JSArray::kSmall : numberLiteralAt(code, i_) ? 16u : JSArray::kMostSmall))
                return quiet(ty::Obj);
            const std::uint16_t ep = i_ < code.elemProf.size() ? code.elemProf[i_] : 0;
            const bool grows = in.c == 1 && B.vm_.arrayKinds;
            const ObjClass cls = in.c == 2                       ? ObjClass::Arguments
                                 : !grows || (ep & elemprof::kArray) ? ObjClass::Array
                                 : ep & elemprof::kNumArray      ? ObjClass::NumArray
                                                                 : ObjClass::IntArray;
            const Id v = make(NOp::NewArr, ty::Obj);
            at(v).aux = std::uint32_t(cls);
            at(v).imm = VM::literalPlaces(in, ep);
            at(v).state = here();
            def(v);
            if (in.c == 0 || in.c == 2) {
                // (Up to the next loop: a spread pushes in one.)
                std::uint32_t end = std::uint32_t(code.code.size());
                for (const FBlock& f : F.blocks)
                    if (f.header && f.start > i_)
                        end = std::min(end, f.start);
                literals_[in.a] = Literal{v, 0, true, end, std::uint32_t(at(v).imm), in.c ? 0u : in.b};
            }
            return;
        }
        case Op::SpreadArr:
            literals_.erase(in.b);
            if (reg(in.b) == spread_) {
                spread_ = kNo;  // (the literal was made with it; not with another spread that follows)
                return def(konst(JSValue::hole()));
            }
            return def(callC(ty::Hole | ty::Undef, reinterpret_cast<std::uint64_t>(&scriptVmSpreadArray), {CCallee::kVm, 0, 1}, asTag(reg(in.b)), asTag(reg(in.c))));
        case Op::ArrayPush: {
            const auto it = literals_.find(in.a);
            if (it == literals_.end() || it->second.array != reg(in.a) || i_ >= it->second.end || it->second.n >= it->second.room) {
                if (numberLiteralPush(code, i_))
                    return;  // (the array was made with it: `jitNewArrayFilled`)
                if (!inPlace())
                    return quiet(ty::Any, mm::Elem | mm::Len);
                const Id v = make(NOp::PushLit, 0, asTag(reg(in.a)), asTag(reg(in.b)));
                at(v).state = here();
                return;
            }
            Literal& l = it->second;
            const Id x = asTag(reg(in.b));
            const JSValue* const k = l.whole && !(at(x).type & ty::Hole) ? constant(x) : nullptr;
            l.whole = k ? l.whole : 0;
            if (k)
                l.values.push_back(*k);
            Id same = kNo;
            if (k && l.n + 1 == l.whole) {
                // (One array of them, for a literal that is only read: `Pass::literals`.)
                JSArray* const one = B.vm_.newArray(B.vm_.protos.array, 0, l.whole);
                one->appendAll(B.vm_, l.values.data(), l.whole);
                B.holdValue(toJSValue(one));
                same = konst(toJSValue(one));
            }
            const Id v = make(NOp::StLit, 0, l.array, x, same);
            at(v).aux = l.n++;
            at(v).cond = l.numbers;
            at(v).imm = 1;
            l.numbers = l.numbers && within(at(x).type, ty::Num);
            return;
        }
        case Op::Append: case Op::Unshare:
            // (`s += x` in place; or the array a spread goes into: a new one's, but what it takes may run script.)
            literals_.erase(in.a);
            if (!noted(i_, note::Shape) && within(think(in.a), ty::Str) && (op == Op::Unshare || prim(in.b))) {
                const Id s = asTag(reg(in.a));
                ckType(s, ty::Str);
                if (op == Op::Unshare) {
                    make(NOp::Unshare, 0, s);
                    return;
                }
                const Id t = asTag(reg(in.b));
                // (Of a character its code: the string of it is made only when it is needed.)
                const bool unit = at(t).op == NOp::CharStr;
                const Id v = make(NOp::Append, ty::Str, s, unit ? at(t).in[0] : t);
                at(v).aux = unit;
                return def(v);
            }
            return !noted(i_, note::Shape) && within(think(in.a), ty::Str) && prim(in.a) && (op == Op::Unshare || prim(in.b)) ? quiet() : generic();
        case Op::ToString: case Op::ToConcat:
            // (A number stays one: `StrCat` writes its digits.)
            if (const std::uint16_t t = think(in.b); within(t, ty::Prim & ~(ty::Sym | ty::Big)) && !noted(i_, note::Shape)) {
                const bool text = within(t, ty::Str | ty::Num);
                const Id v = asTag(reg(in.b));
                ckType(v, text ? ty::Str | ty::Num : ty::Prim & ~(ty::Sym | ty::Big));
                return def(text ? v : pureC(ty::Str | ty::Num, reinterpret_cast<std::uint64_t>(&graphPiece), {CCallee::kVm, 0}, v));
            }
            return prim(in.b) ? quiet(op == Op::ToString ? ty::Str | ty::Num : ty::Any) : generic();
        case Op::StrCat: {
            if (in.c == 1 && within(think(in.b), ty::Str) && !noted(i_, note::Shape)) {
                const Id v = asTag(reg(in.b));
                ckType(v, ty::Str);
                return def(v);
            }
            if (!noted(i_, note::Shape) && in.c == 2) {
                const std::uint16_t x = think(in.b), y = think(in.b + 1u);
                if (within(x, ty::Str | ty::Num) && within(y, ty::Str | ty::Num) && (within(x, ty::Str) || within(y, ty::Str))) {
                    const Id v = asTag(reg(in.b)), w = asTag(reg(in.b + 1u));
                    ckType(v, x);
                    ckType(w, y);
                    return def(make(NOp::Join, ty::Str, v, w));
                }
            }
            if (!noted(i_, note::Shape) && in.c >= 3 && in.c <= 8) {
                bool ok = within(think(in.b), ty::Str) || within(think(in.b + 1u), ty::Str);
                for (std::uint32_t k = 0; ok && k < in.c; ++k)
                    ok = within(think(in.b + k), ty::Str | ty::Num);
                if (ok) {
                    Id p[8];
                    for (std::uint32_t k = 0; k < in.c; ++k) {
                        p[k] = asTag(reg(in.b + k));
                        ckType(p[k], think(in.b + k));
                    }
                    const auto cat3 = [&](Id a, Id b, Id c) {
                        return pureC(ty::Str, reinterpret_cast<std::uint64_t>(&graphStrCat3), {CCallee::kVm, 0, 1, 2}, a, b, c);
                    };
                    const auto cat4 = [&](Id a, Id b, Id c, Id d) {
                        return pureC(ty::Str, reinterpret_cast<std::uint64_t>(&graphStrCat4), {CCallee::kVm, 0, 1, 2, 3}, a, b, c, d);
                    };
                    if (in.c == 3)
                        return def(cat3(p[0], p[1], p[2]));
                    Id acc = cat4(p[0], p[1], p[2], p[3]);
                    if (in.c == 5)
                        acc = make(NOp::Join, ty::Str, acc, p[4]);
                    else if (in.c == 6)
                        acc = cat3(acc, p[4], p[5]);
                    else if (in.c == 7)
                        acc = cat4(acc, p[4], p[5], p[6]);
                    else if (in.c == 8)
                        acc = make(NOp::Join, ty::Str, cat4(acc, p[4], p[5], p[6]), p[7]);
                    return def(acc);
                }
            }
            return quiet(ty::Str);
        }
        case Op::NewRegExp: case Op::SharedRegExp: return literalRegExp() ? void() : quiet(ty::Obj);
        case Op::InstanceOf:
            if (!instanceOf())
                generic();
            return;
        case Op::In:
            if (!inObject())
                generic();
            return;
        case Op::SpreadObj: {
            if (noted(i_, note::Shape | note::Miss))
                return generic();
            const Id v = callC(ty::Bool, reinterpret_cast<std::uint64_t>(&graphSpread), {CCallee::kVm, 0, 1}, asTag(reg(in.a)), asTag(reg(in.b)));
            at(v).cond = 2;
            return;
        }
        case Op::DelProp: case Op::DelElem: {
            // Of a plain object, by a name.
            if (noted(i_, note::Shape | note::Miss) || (op == Op::DelElem && !(think(in.c) & (ty::Str | ty::Sym))))
                return generic();
            const Id v = callC(ty::Bool, reinterpret_cast<std::uint64_t>(&graphDelete), {CCallee::kVm, 0, 1}, asTag(reg(in.b)),
                               op == Op::DelElem ? asTag(reg(in.c)) : konst(JSValue::cell(reinterpret_cast<CellPtr>(code.atoms[in.c]))));
            at(v).cond = 2;
            return def(v);
        }
        case Op::ArgCount: def(make(NOp::LdArgc, ty::Int)); return;
        case Op::CheckBound: case Op::CheckUnbound: {
            const Id v = asTag(reg(in.a));
            if (noted(i_, note::Shape | note::Miss))
                return generic();
            if (op == Op::CheckBound)
                ckBits(v, JSValue::boolean(true).bits);
            else
                ckNot(v, JSValue::boolean(true).bits);
            return;
        }
        case Op::GetSuperCtorOf: {
            // The parent is in the shape of the class.
            const Id v = asTag(reg(in.b));
            const JSValue f = at(v).op == NOp::KTag ? JSValue::raw(at(v).imm) : B.guessBefore(i_, in.b);
            JSObject* const up = isFunction(f) && !noted(i_, note::Shape) && !asObject(f)->isDictionary(B.vm_) ? asObject(f)->proto(B.vm_) : nullptr;
            if (!up || up->cls() != ObjClass::Function || !constructorFunction(static_cast<JSFunction*>(up))) {
                if (noted(i_, note::Shape | note::Miss))
                    return generic();
                ckObj(v);
                def(callC(ty::Obj, reinterpret_cast<std::uint64_t>(&graphParentOf), {CCallee::kVm, 0}, v));
                return;
            }
            B.holdValue(f);
            B.holdValue(toJSValue(up));
            ckBits(v, f.bits);
            ckShape(konst(f), asObject(f)->h.shape);
            def(konst(toJSValue(up)));
            return;
        }
        case Op::GetSuperCtor: {
            // (As in the baseline code: a function of that shape has that parent.)
            const JSFunction* only = onlyFunctionOf(&code);
            JSObject* const up = only && !noted(i_, note::Shape) && !only->isDictionary(B.vm_) ? only->proto(B.vm_) : nullptr;
            if (!up || up->cls() != ObjClass::Function || !constructorFunction(static_cast<JSFunction*>(up)))
                return generic();
            B.holdValue(toJSValue(only));
            B.holdValue(toJSValue(up));
            ckShape(make(NOp::LdFn, ty::Obj), only->h.shape);
            def(konst(toJSValue(up)));
            return;
        }
        case Op::SetNewTarget: make(NOp::StTarget, 0, asTag(reg(in.a))); return;
        case Op::SuperCall:
            if (!superCall())
                generic();
            return;
        case Op::CheckDerivedRet: {
            const Id v = asTag(reg(in.a));
            if (at(v).type == ty::Obj)
                return;
            if (noted(i_, note::Shape))
                return generic();
            if (at(v).type != ty::Undef) {
                ckObj(v);
                return;
            }
            ckBits(asTag(reg(in.b)), JSValue::boolean(true).bits);
            return;
        }
        case Op::FreshThisIfBound: {
            const Id v = asTag(reg(in.b));
            if (at(v).op == NOp::KTag && at(v).imm != JSValue::boolean(true).bits)
                return defAs(in.a);
            generic();
            return;
        }
        case Op::FieldInit: {
            // The function running is most often the only one of its code: what it has is a constant then.
            const JSFunction* only = onlyFunctionOf(&code);
            if (!only || noted(i_, note::Shape))
                return quiet();
            B.holdValue(toJSValue(only));
            ckBits(make(NOp::LdFn, ty::Obj), toJSValue(only).bits);
            const JSValue init = only->h.flags & cellflags::kHasRare ? const_cast<JSFunction*>(only)->rare()->fieldInit : JSValue::undefined();
            const bool some = isFunction(init);
            if (some)
                B.holdValue(init);
            def(konst(some ? init : JSValue::undefined()));
            return;
        }
        case Op::TypeOf: def(make(NOp::TypeOf, ty::Str, asTag(reg(in.b)))); return;
        case Op::GetUpval: case Op::GetBox: getBox(); return;
        case Op::PutUpval: case Op::PutBox: putBox(); return;
        case Op::ProxyPart:
            def(make1(NOp::PxPart, ty::Any & ~(ty::Hole | ty::Uninit | ty::Box), asTag(reg(in.b)), 0, in.c));
            return;
        case Op::ReflectRead: {
            const Id o = asTag(reg(in.b));
            if (noted(i_, note::Shape | note::Miss) || !B.megaTable())
                return def(konst(JSValue::raw(kHole)));
            const Id v = readTable(o, asTag(reg(in.c)), ckObj(o), 0);
            at(v).cond = kReflectsOr;
            at(v).type = ty::Any & ~(ty::Uninit | ty::Box);
            def(v);
            return;
        }
        case Op::TrapResult:
            // (In the block where the trap was found to be known: only there is this a proxy.)
            if (noted(i_, note::Miss))
                return generic();
            at(make1(NOp::PxOpen, 0, asTag(reg(in.b)), reinterpret_cast<std::uint64_t>(code.atoms[in.c]))).flag |= kFPin;
            return;
        case Op::FnBox: return def(fnBox(in.b, in.c));
        case Op::GenAt: case Op::GenGet: case Op::GenFn: case Op::GenPut: case Op::GenRun: case Op::GenStop: case Op::GenRaw:
        case Op::GenEnd:
            generatorState();
            return;
        case Op::LoadCallee: def(make(NOp::LdFn, ty::Obj)); return;
        case Op::NewTarget: def(make(NOp::LdTarget, ty::Any)); return;
        case Op::GetGlobal: case Op::GetGlobalOrUndef:
            if (!getGlobal())
                generic();
            return;
        case Op::EnvHas:
            if (!envHas())
                generic();
            return;
        case Op::PutGlobal:
            if (!putGlobal())
                generic();
            return;
        case Op::Call:
            bareCall();
            if (!call())
                generic();
            return untell();
        case Op::CallSpread:
            if (!spreadCall())
                generic();
            return;
        case Op::NewThis:
            if (!newThis())
                generic();
            return;
        case Op::New:
            if (!newOf() && !newNative() && !construct())
                generic();
            return;
        // ---- jumps ----
        case Op::Jmp: return;  // (the block's one way on)
        case Op::JTrue: case Op::JFalse: branch(asBool(reg(in.a)), op == Op::JTrue); return;
        case Op::JNullish: case Op::JNotNullish: branch(make(NOp::Nullish, ty::Bool, asTag(reg(in.a))), op == Op::JNullish); return;
        case Op::JUndefined: case Op::JNotUndefined: branch(cmpBits(EQ, asTag(reg(in.a)), kUndefined), op == Op::JUndefined); return;
        case Op::IterInit: case Op::IterNext: case Op::IterClose:
            if (!iterate(op))
                generic();
            return;
        case Op::GetIteratorObj:
            if (!iterate(op))
                generic();
            return;
        case Op::JNotPairs: {
            if (walksArray(in.a) >= 0) {
                ckEpoch();
                branch(kint(1), false);
                return;
            }
            if ((alongEntries(i_) || alongTypedEntries(i_)) && arraysWatched()) {
                const Id o = asTag(reg(in.a)), next = asTag(reg(in.a + 1u));
                ckEpoch();
                ckArrayIter(o, next, bi::arrayIterLayout().arrayPairs);
                branch(kint(1), false);
                return;
            }
            // The walk of a Map, while arrays iterate as made; an array's has a number for its state too.
            if (!(within(typeReg(in.a + 1u), ty::Int) || walksMap(i_)) || noted(i_, note::Shape) || !arraysWatched())
                return branchGeneric();
            const int how = walkGives(in.a);
            const Id o = asTag(reg(in.a)), state = asI32(reg(in.a + 1u), false);
            if (!how || F.root)
                at(make(NOp::CkI, 0, state, kint(0))).cond = how > 1 ? LT : GE;
            if (how > 1)
                return branch(kint(0), false);
            ckEpoch();
            branch(make1(NOp::IsCls, ty::Bool, o, 0, std::uint32_t(ObjClass::Map), ckCell(o)), false);
            return;
        }
        case Op::IterPair: {
            if (const int kind = walksArray(in.b); kind >= 0) {
                arrayWalkStep(kind, 2);
                return;
            }
            if (const std::uint32_t test = alongEntries(i_ - 1) && arraysWatched() ? stepTest(in.a, 2) : ~0u; test != ~0u) {
                const Id o = asTag(reg(in.b));
                Id at0, v;
                steps_.push_back({b_, test, 0, arrayStep(o, false, &at0, &v), kNo, kNo, kNo, kNo, ElemKind::Int8});
                def(at0, 0);
                def(v, 1);
                def(reg(in.b + 1u), 2);
                return;
            }
            if (const std::uint32_t test = alongTypedEntries(i_ - 1) && arraysWatched() ? stepTest(in.a, 2) : ~0u; test != ~0u) {
                const Id o = asTag(reg(in.b)), at0 = asI32(iterField(o, bi::arrayIterLayout().index, 1));
                const Id v = callC(ty::Any & ~(ty::Uninit | ty::Box), reinterpret_cast<std::uint64_t>(&graphPairStep), {CCallee::kVm, 0}, o);
                steps_.push_back({b_, test, 0, cmpBits(EQ, v, kHole), kNo, kNo, kNo, kNo, ElemKind::Int8});
                def(at0, 0);
                def(v, 1);
                def(reg(in.b + 1u), 2);
                return;
            }
            if (!(within(typeReg(in.b + 1u), ty::Int) || walksMap(i_ - 1)) || noted(i_, note::Shape) || !tableLayout().ok)
                return generic();
            const Id o = asTag(reg(in.b));
            ckCls(o, ObjClass::Map);
            Id state;
            const Id e = walkStep(in.b, &state);
            def(ofEntry(e, o, true), 0);
            def(ofEntry(e, o, false), 1);
            def(state, 2);
            return;
        }
        case Op::JNotArrayIter:
            if (!arraysWatched())
                return branchGeneric();
            ckEpoch();
            branch(kint(1), false);
            return;
        case Op::JNotRest:
            branch(cmp(NOp::CmpI, in.a ? EQ : LE, make(NOp::LdArgc, ty::Int), kint(std::int32_t(restFrom(&code) + in.a))), false);
            return;
        case Op::KeysOf:
            if (!ownNames())
                generic();
            return;
        case Op::ForInHas: {
            // The object as the loop found it: it has every name still.
            const bool own = within(typeReg(in.b + 1u), ty::Int);
            if (noted(i_, note::Shape) || (i_ < code.prof.size() && (code.prof[i_] & opt::kProfFailed)) || (!own && !B.vm_.chainMark))
                return branchGeneric();
            const Id o = asTag(reg(in.b));
            if (!own) {
                // (Names it inherits too, `forInMark`.)
                ckValid(B.vm_.chainNames());
                make1(NOp::CkChain, 0, make(NOp::LdShape, ty::Int, o, ckObj(o)), B.vm_.chainMark, 0, asTag(reg(in.b + 1u)));
                branch(kint(1), false);
                return;
            }
            const Id same = make(NOp::CkI, 0, make(NOp::LdShape, ty::Int, o, ckObj(o)), asI32(reg(in.b + 1u), false));
            at(same).cond = EQ;
            branch(kint(1), false);
            return;
        }
        case Op::JHole:
            for (const Step& s : steps_)
                if (s.block == b_ && s.test == i_)
                    return branch(s.none, true);
            branch(cmpBits(EQ, asTag(reg(in.a)), kHole), true);
            return;
        case Op::JNotCallee: branch(cmp(NOp::CmpT, EQ, asTag(reg(in.a)), make(NOp::LdFn, ty::Obj)), false); return;
        case Op::JNotCode: codeTest(); return;
        case Op::JNotGen:
            branch(make1(NOp::IsGen, ty::Bool, asTag(reg(in.a)), std::uint32_t(code.consts[in.b].asInt32()), 0, asTag(reg(in.a + 1u))), false);
            return;
        case Op::JNotGetter: case Op::JNotSetter: testJump(0); return;
        case Op::JNotScriptFn: testJump(1); return;
        case Op::JNotArgs: testJump(2); return;
        case Op::JNotPlainIter:
            if (i_ == walkTest_)
                return branch(kint(0), false);
            testJump(3);
            return;
        case Op::JLt: compareJump(Op::Lt, in.a, in.b, false, 0, true); return;
        case Op::JLe: compareJump(Op::Le, in.a, in.b, false, 0, true); return;
        case Op::JGt: compareJump(Op::Gt, in.a, in.b, false, 0, true); return;
        case Op::JGe: compareJump(Op::Ge, in.a, in.b, false, 0, true); return;
        case Op::JNotLt: compareJump(Op::Lt, in.a, in.b, false, 0, false); return;
        case Op::JNotLe: compareJump(Op::Le, in.a, in.b, false, 0, false); return;
        case Op::JNotGt: compareJump(Op::Gt, in.a, in.b, false, 0, false); return;
        case Op::JNotGe: compareJump(Op::Ge, in.a, in.b, false, 0, false); return;
        case Op::JStrictEq: compareJump(Op::StrictEq, in.a, in.b, false, 0, true); return;
        case Op::JStrictNe: compareJump(Op::StrictEq, in.a, in.b, false, 0, false); return;
        case Op::JEq: compareJump(Op::Eq, in.a, in.b, false, 0, true); return;
        case Op::JNe: compareJump(Op::Eq, in.a, in.b, false, 0, false); return;
        case Op::JLtI: compareJump(Op::Lt, in.a, 0, true, in.imm(), true); return;
        case Op::JLeI: compareJump(Op::Le, in.a, 0, true, in.imm(), true); return;
        case Op::JGtI: compareJump(Op::Gt, in.a, 0, true, in.imm(), true); return;
        case Op::JGeI: compareJump(Op::Ge, in.a, 0, true, in.imm(), true); return;
        case Op::JNotLtI: compareJump(Op::Lt, in.a, 0, true, in.imm(), false); return;
        case Op::JNotLeI: compareJump(Op::Le, in.a, 0, true, in.imm(), false); return;
        case Op::JNotGtI: compareJump(Op::Gt, in.a, 0, true, in.imm(), false); return;
        case Op::JNotGeI: compareJump(Op::Ge, in.a, 0, true, in.imm(), false); return;
        case Op::JStrictEqI: compareJump(Op::StrictEq, in.a, 0, true, in.imm(), true); return;
        case Op::JStrictNeI: compareJump(Op::StrictEq, in.a, 0, true, in.imm(), false); return;
        case Op::Ret: {
            const bool ctor = ssa::constructs(code);
            make(NOp::Ret, 0, asTag(reg(in.a)), ctor && in.a != 0 ? asTag(reg(0)) : kNo);
            ended_ = true;
            return;
        }
        case Op::IterRest:
            if (!within(typeReg(in.b + 1u), ty::Int) || noted(i_, note::Shape | note::Miss))
                return generic();
            def(callC(ty::Obj, reinterpret_cast<std::uint64_t>(&scriptVmArrayRest), {CCallee::kVm, 0, 1}, asTag(reg(in.b)), asI32(reg(in.b + 1u), false)), 0);
            def(kint(kIterEnded), 1);
            return;
        case Op::Throw: case Op::ThrowError: {
            const std::uint32_t c = callFrame(code.nregs);
            const Id v = make(NOp::Generic, 0);
            at(v).aux = c;
            make(NOp::Stop, 0);
            ended_ = true;
            return;
        }
        default:
            if (opt::jumpTarget(code, i_) >= 0)
                return branchGeneric();
            generic();
        }
    }

    /// The whole of it: null, or why not.
    /// Checked at once, a value taken for a number of which some instruction asks the kind: all of them have the answer then.
    /// `teach`: whose note a failed check is; `state`: the registers with the value in its own.
    void settleKind(Id fv, std::uint32_t teach, std::uint32_t state)
    {
        using namespace graph;
        fv = F.real(fv);
        const Id v = nodeOf_[fv];
        if (v == kNo || !asked_[fv] || !within(guess_[fv], ty::Num) || at(v).rep != Rep::Tag || within(at(v).type, ty::Num) || at(v).op == NOp::KTag)
            return;
        Node n;
        n.op = guess_[fv] == ty::Int ? NOp::UnboxI32 : NOp::UnboxNum;
        n.type = guess_[fv];
        n.in[0] = v;
        n.state = state;
        const std::uint32_t i = i_;
        i_ = teach;
        nodeOf_[fv] = put(n);
        i_ = i;
    }
    const char* run()
    {
        using namespace graph;
        words_ = F.facts->words;
        guess();
        const std::uint32_t nb = std::uint32_t(F.blocks.size());
        G.blocks.resize(nb);
        nodeOf_.assign(F.vals.size(), kNo);
        for (std::uint32_t b = 0; b < nb; ++b) {
            const FBlock& f = F.blocks[b];
            GBlock& g = G.blocks[b];
            g.preds.assign(f.preds.begin(), f.preds.end());
            g.succs.assign(f.succs.begin(), f.succs.end());
            g.idom = f.idom;
            g.loop = f.loop;
            g.depth = f.depth;
            g.header = f.header;
            g.bc = f.start;
        }
        graph::List<Id> phiNode(F.vals.size(), kNo);
        for (std::uint32_t b = 0; b < nb; ++b) {
            const FBlock& f = F.blocks[b];
            b_ = b;
            i_ = f.start;
            k_ = 0;
            state_ = kNo;
            ended_ = false;
            name_.assign(f.nameIn, f.nameIn + code.nregs);
            for (Id v : f.phis) {
                if (F.vals[v].alias != kNo)
                    continue;
                Node n;
                n.op = NOp::Phi;
                const std::uint16_t t = guess_[v];
                n.rep = t == ty::Int || t == ty::Bool ? Rep::I32 : within(t, ty::Num) ? Rep::F64 : Rep::Tag;
                n.type = n.rep == Rep::Tag ? std::uint16_t(ty::Any) : t;
                n.ext = std::uint32_t(G.lists.size());
                n.aux = F.vals[v].reg;
                G.lists.emplace_back(f.preds.size(), kNo);
                nodeOf_[v] = phiNode[v] = put(n);
            }
            // (Behind the phis, which are at a block's start.)
            for (Id v : f.phis)
                if (const Id k = f.header || F.vals[v].alias != kNo ? kNo : sameConstant(v, f.preds.size()); k != kNo)
                    nodeOf_[v] = put(at(k));
            if (f.cold) {
                // What has not run as far as the site's own caches say: out, and next time it is taken in. (Where a generator stops
                // there is nothing to take in.)
                Node n;
                n.op = NOp::Leave;
                n.aux = ssa::stops(code.code[f.start].opcode()) ? 0 : note::Ran;
                n.state = liveState(f.start, 1, f.liveIn, f.nameIn);
                put(n);
                G.blocks[b].succs.clear();
                continue;
            }
            F.liveAfter(b, after_);
            defAt_ = f.defs;
            stepValue();
            for (std::uint32_t i = f.start; i < f.end && !ended_; i = opt::nextOf(code, i), ++k_) {
                i_ = i;
                state_ = kNo;
                const Ins& in = code.code[i];
                if (in.opcode() == Op::Mov) {
                    name_[in.a] = name_[in.b];
                    continue;
                }
                instruction();
                const Id made = defAt_;
                for (std::uint16_t r : F.eff[i].wr)
                    name_[r] = defAt_++;
                // (Not of a value `stepValue` makes.)
                if (!ended_ && defAt_ != made && (steps_.empty() || steps_.back().v != F.real(made)) && asked_[F.real(made)] && within(guessOf(made), ty::Num))
                    settleKind(made, i, liveState(opt::nextOf(code, i), 1, afterOf(k_), name_.data()));
            }
            if (ended_)
                continue;
            if (G.blocks[b].succs.size() != 1)
                return "an end that is no jump";
            // The way on: the phis' values as the phis are held, then the jump.
            const std::uint32_t s = f.succs[0];
            const FBlock& to = F.blocks[s];
            i_ = to.start;
            state_ = edgeState(s, b, {});
            if (b == 0)
                for (std::uint32_t r = 0; r < code.nregs; ++r)
                    if (const Id v = f.nameOut[r]; v != kNo && F.vals[F.real(v)].kind == FVal::Entry && ssa::bitTest(to.liveIn, r))
                        settleKind(v, std::uint32_t(code.code.size() + F.vals[F.real(v)].reg), state_);
            const std::size_t way = std::size_t(std::find(to.preds.begin(), to.preds.end(), b) - to.preds.begin());
            graph::List<std::pair<std::uint16_t, Id>> fixed;
            for (Id v : to.phis) {
                if (F.vals[v].alias != kNo)
                    continue;
                const Id in = F.real(F.in(v)[way]);
                const FVal& from = F.vals[in];
                const std::uint32_t teach = from.kind == FVal::Def ? from.at : from.kind == FVal::Entry ? std::uint32_t(code.code.size() + from.reg) : to.start;
                const std::uint16_t t = guess_[v];
                const Rep rep = t == ty::Int || t == ty::Bool ? Rep::I32 : within(t, ty::Num) ? Rep::F64 : Rep::Tag;
                i_ = teach;
                const std::uint32_t kept = state_;
                const Id x = as(val(in), rep, t);
                state_ = kept;
                i_ = to.start;
                inputs_.push_back({v, way, x});
                if (rep != Rep::Tag)
                    fixed.emplace_back(F.vals[v].reg, x);
            }
            const Id j = make(NOp::Jump, 0);
            if (to.header) {
                const std::uint32_t st = edgeState(s, b, fixed);
                if (s <= b)
                    at(j).state = st;  // round again: where a look at the host's flag would leave
                else
                    G.blocks[b].state = st;
            }
        }
        for (const Input& x : inputs_)
            G.lists[G.nodes[phiNode[x.phi]].ext][x.way] = x.value;
        for (Node& n : G.nodes)
            if (n.op == NOp::Phi)
                for (Id& x : G.lists[n.ext])
                    if (x == kNo)
                        return "a phi has no value";
        return G.why;
    }
    struct Input { Id phi; std::size_t way; Id value; };
    graph::List<Input> inputs_;
    /// The constant that every way in brings to the phi `v`, or none.
    Id sameConstant(Id v, std::size_t ways) const
    {
        using namespace graph;
        Id k = kNo;
        for (std::size_t i = inputs_.size(); ways && i-- > 0;) {
            if (inputs_[i].phi != v)
                continue;
            const Node& n = G.nodes[inputs_[i].value];
            if ((n.op != NOp::KTag && n.op != NOp::KI32 && n.op != NOp::KF64) || (k != kNo && (G.nodes[k].op != n.op || G.nodes[k].imm != n.imm || G.nodes[k].type != n.type)))
                return kNo;
            k = inputs_[i].value;
            --ways;
        }
        return ways ? kNo : k;
    }
};

SCRIPT_JIT_ABI std::uint64_t graphIsArray(std::uint64_t x) noexcept
{
    JSValue v = JSValue::raw(x);
    while (isObject(v) && proxyOf(asObject(v))) {
        const ProxyState* const ps = proxyOf(asObject(v));
        if (!isObject(ps->handler))
            return 0;
        v = ps->target;
    }
    return JSValue::boolean(isArrayExotic(v)).bits;
}

/// Whether x < y (`op` 0), x <= y, x > y or x >= y, for two strings or two of numbers, undefined, null and truth values: 1 or 0;
/// 2 for others.
SCRIPT_JIT_ABI std::uint64_t graphOrder(std::uint64_t x, std::uint64_t y, std::uint64_t op) noexcept
{
    const JSValue a = JSValue::raw(x), b = JSValue::raw(y);
    if (isString(a) && isString(b))
        return JSValue::int32(0b110'100'011'001 >> (3 * int(op) + compareStrings(a, b) + 1) & 1).bits;
    const JSValue m = JSValue::raw(GraphLower::graphPlainNumber(x)), n = JSValue::raw(GraphLower::graphPlainNumber(y));
    if (!m.bits || !n.bits)
        return JSValue::int32(2).bits;
    const double p = m.asNumber(), q = n.asNumber();
    return JSValue::int32(op == 0 ? p < q : op == 1 ? p <= q : op == 2 ? p > q : p >= q).bits;
}

const char* lowerGraph(Baseline& base, const graph::Front& f, std::vector<std::uint8_t>& notes, const WaitingFrame& waiting, graph::Graph& G,
                       std::uint32_t& need)
{
    return GraphLower(base, f, notes, waiting, G, need).run();
}

}  // namespace vm
}  // namespace internal
}  // namespace script

#endif
