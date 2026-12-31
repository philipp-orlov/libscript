// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Sorts that need not call their comparison. Most comparisons only compare one part of each side (`a.x - b.x`, `b[1] - a[1]`,
// `a.name < b.name ? -1 : 1`), or a second one when the first are the same: what they answer then depends on the order of
// the parts and on nothing else. Such a one is found by running its code on imagined pairs, one for each order. The parts
// are read once, and the sort compares them itself. No code of the program runs in this, so the program cannot tell.
#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>
#include <utility>

#include "builtins_util.hpp"

#include "script/internal/vm/convert.hpp"
#include "script/internal/vm/object.hpp"
#include "script/internal/vm/vm.hpp"

namespace script {
namespace internal {
namespace vm {
namespace bi {
namespace {

/// How the left part stands to the right one. `Neither`: one of them is NaN.
enum Order : unsigned { kBelow, kSame, kAbove, kNeither, kOrders };

/// The way from a value to its part: up to `kMost` names or indexes.
struct Path
{
    static constexpr unsigned kMost = 3;
    struct Step
    {
        Key name;  ///< null: the index
        std::uint32_t index;
        bool operator==(const Step& o) const noexcept { return name == o.name && index == o.index; }
    };
    Step steps[kMost];
    unsigned size = 0;
    bool operator==(const Path& o) const noexcept { return size == o.size && std::equal(steps, steps + size, o.steps); }
};

struct Comparison
{
    static constexpr unsigned kParts = 2;
    Path paths[kParts];
    unsigned parts = 0;
    bool numbers[kParts] = {};  ///< the answer is right for numbers only (it subtracts)
    bool less[kOrders][kOrders] = {};  ///< whether the answer is below 0, by the order of the first parts and of the second
    bool second[kOrders] = {};    ///< whether the second parts are asked for
};

/// Whether the comparison `c` answers below 0 for parts in the orders `orders`. False when it does anything else than
/// compare parts at `out->paths`, to which those it finds are added. `*asked`: it compared the second parts.
bool answerFor(const CodeBlock& c, const Order (&orders)[Comparison::kParts], Comparison* out, bool* less, bool* asked)
{
    struct Known
    {
        enum { Nothing, Side, Number, Sign, Undefined } kind = Nothing;  // (`Sign`: a difference, of which only the sign counts)
        unsigned side = 0;
        Path path;
        double number = 0;
    };
    constexpr unsigned kRegisters = 24;
    Known r[kRegisters];
    r[1].kind = r[2].kind = Known::Side;
    r[2].side = 1;
    const auto truth = [&](const Known& k, bool* is) {
        if (k.kind != Known::Number && k.kind != Known::Sign)
            return false;
        *is = k.number != 0 && k.number == k.number;
        return true;
    };
    // The order of two registers that hold parts, left to right as they stand; `*which` parts.
    const auto ordered = [&](const Known& x, const Known& y, Order* o, unsigned* which) {
        if (x.kind != Known::Side || y.kind != Known::Side || x.side == y.side || !(x.path == y.path))
            return false;
        unsigned k = 0;
        while (k < out->parts && !(out->paths[k] == x.path))
            ++k;
        if (k == Comparison::kParts)
            return false;
        if (k == out->parts)
            out->paths[out->parts++] = x.path;
        *asked = *asked || k == 1;
        *which = k;
        const Order as = orders[k];
        *o = x.side == 0 || as == kSame || as == kNeither ? as : as == kBelow ? kAbove : kBelow;
        return true;
    };
    const auto holds = [](Op op, Order o) {
        switch (op) {
        case Op::Lt: case Op::JLt: case Op::JNotLt: return o == kBelow;
        case Op::Le: case Op::JLe: case Op::JNotLe: return o == kBelow || o == kSame;
        case Op::Gt: case Op::JGt: case Op::JNotGt: return o == kAbove;
        case Op::Ge: case Op::JGe: case Op::JNotGe: return o == kAbove || o == kSame;
        case Op::Eq: case Op::StrictEq: case Op::JEq: case Op::JStrictEq: return o == kSame;
        default: return o != kSame;
        }
    };
    std::int64_t pc = 0;
    for (int ran = 0; ran < 64; ++ran) {
        if (pc < 0 || pc >= std::int64_t(c.code.size()))
            return false;
        const Ins& in = c.code[std::size_t(pc++)];
        const Op op = in.opcode();
        if (op == Op::Cache || op == Op::Nop)
            continue;
        if (op == Op::Jmp) {
            pc += in.jump();
            continue;
        }
        if (in.a >= kRegisters)
            return false;
        Known& to = r[in.a];
        switch (op) {
        case Op::Mov:
            if (in.b >= kRegisters)
                return false;
            to = Known(r[in.b]);
            break;
        case Op::LoadInt: to = Known{Known::Number, 0, {}, double(in.imm())}; break;
        case Op::LoadK: {
            const JSValue k = c.consts[in.kIndex()];
            if (!k.isNumber())
                return false;
            to = Known{Known::Number, 0, {}, k.asNumber()};
            break;
        }
        case Op::LoadFalse: to = Known{Known::Number, 0, {}, 0}; break;
        case Op::LoadTrue: to = Known{Known::Number, 0, {}, 1}; break;
        case Op::LoadUndef: to = Known{Known::Undefined, 0, {}, 0}; break;
        case Op::GetProp:
        case Op::GetElem: {
            if (in.b >= kRegisters || r[in.b].kind != Known::Side || r[in.b].path.size == Path::kMost)
                return false;
            Path::Step step{nullptr, 0};
            if (op == Op::GetProp) {
                step.name = c.atoms[in.c];
            } else {
                if (in.c >= kRegisters || r[in.c].kind != Known::Number || !(r[in.c].number >= 0 && r[in.c].number < 1e6) ||
                    r[in.c].number != std::floor(r[in.c].number))
                    return false;
                step.index = std::uint32_t(r[in.c].number);
            }
            Known part = r[in.b];
            part.path.steps[part.path.size++] = step;
            to = part;
            break;
        }
        case Op::Sub: {
            if (in.b >= kRegisters || in.c >= kRegisters)
                return false;
            Order o;
            unsigned which;
            if (r[in.b].kind == Known::Number && r[in.c].kind == Known::Number) {
                to = Known{Known::Number, 0, {}, r[in.b].number - r[in.c].number};
            } else if (ordered(r[in.b], r[in.c], &o, &which)) {
                out->numbers[which] = true;
                to = Known{Known::Sign, 0, {}, o == kBelow ? -1. : o == kAbove ? 1. : 0.};
            } else {
                return false;
            }
            break;
        }
        case Op::Neg:
            if (in.b >= kRegisters || (r[in.b].kind != Known::Number && r[in.b].kind != Known::Sign))
                return false;
            to = Known{r[in.b].kind, 0, {}, -r[in.b].number};
            break;
        case Op::Lt: case Op::Le: case Op::Gt: case Op::Ge: case Op::Eq: case Op::Ne: case Op::StrictEq: case Op::StrictNe: {
            Order o;
            unsigned which;
            if (in.b >= kRegisters || in.c >= kRegisters || !ordered(r[in.b], r[in.c], &o, &which))
                return false;
            to = Known{Known::Number, 0, {}, holds(op, o) ? 1. : 0.};
            break;
        }
        case Op::JTrue:
        case Op::JFalse: {
            bool is;
            if (!truth(to, &is))
                return false;
            if (is == (op == Op::JTrue))
                pc += in.jump();
            break;
        }
        case Op::JLt: case Op::JLe: case Op::JGt: case Op::JGe: case Op::JStrictEq: case Op::JStrictNe: case Op::JEq: case Op::JNe:
        case Op::JNotLt: case Op::JNotLe: case Op::JNotGt: case Op::JNotGe: {
            Order o;
            unsigned which;
            if (in.b >= kRegisters || !ordered(to, r[in.b], &o, &which))
                return false;
            const bool negated = op == Op::JNotLt || op == Op::JNotLe || op == Op::JNotGt || op == Op::JNotGe;
            if (holds(op, o) != negated)
                pc += in.jump16();
            break;
        }
        case Op::Ret:
            if (to.kind != Known::Number && to.kind != Known::Sign && to.kind != Known::Undefined)
                return false;
            *less = to.kind != Known::Undefined && to.number < 0;
            return true;
        default: return false;
        }
    }
    return false;
}

bool comparisonOf(VM& vm, JSValue compare, Comparison* out)
{
    if (!isFunction(compare))
        return false;
    auto* f = static_cast<JSFunction*>(asObject(compare));
    if ((f->flags & JSFunction::kNative) || !f->code)
        return false;
    if ((f->code->flags & CodeBlock::kLazy) && !vm.ensureCompiled(f)) {
        vm.clearException();  // (its first call throws it again)
        return false;
    }
    const CodeBlock& c = *f->code;
    // (A program sorts by the same comparison again and again: what the last one does is kept.)
    if (const auto* const known = static_cast<const Comparison*>(vm.comparison.get()); known && vm.comparisonUid == c.uid) {
        *out = *known;
        return out->parts != 0;
    }
    vm.comparisonUid = c.uid;
    auto kept = std::make_shared<Comparison>();
    vm.comparison = kept;
    if (c.nparams != 2 || (c.flags & (CodeBlock::kNeedsArgs | CodeBlock::kGenerator | CodeBlock::kAsync | CodeBlock::kLazy |
                                      CodeBlock::kAsyncGen | CodeBlock::kClassConstructor)))
        return false;
    for (unsigned first = 0; first < kOrders; ++first) {
        for (unsigned o = 0; o < kOrders; ++o) {
            if (!answerFor(c, {Order(first), Order(o)}, out, &out->less[first][o], &out->second[first]))
                return false;
            if (!out->second[first])
                break;
        }
    }
    *kept = *out;
    return out->parts != 0;
}

/// Where the last object asked for the name of a step had it: most items are of one shape.
struct Place
{
    std::uint32_t shape = 0, slot = 0;
};

/// The part of `v` at `path`, held by `v`: a hole when a step is no plain property or element of its own.
JSValue partAt(VM& vm, JSValue v, const Path& path, Place (&places)[Path::kMost])
{
    for (unsigned i = 0; i < path.size; ++i) {
        const Path::Step& step = path.steps[i];
        if (step.name && step.name == vm.atoms.length && isString(v)) {
            v = JSValue::int32(std::int32_t(asString(v)->length));
            continue;
        }
        if (!isObject(v))
            return JSValue::hole();
        JSObject* const o = asObject(v);
        if (o->cls() == ObjClass::Array) {
            JSArray* const a = static_cast<JSArray*>(o);
            if (!step.name)
                v = step.index < a->length ? a->get(step.index) : JSValue::hole();
            else if (step.name == vm.atoms.length)
                v = JSValue::boxNumber(double(a->length));
            else
                return JSValue::hole();
            if (v.isHole())
                return v;
            continue;
        }
        if (!step.name || o->cls() != ObjClass::Plain)
            return JSValue::hole();
        if (o->h.shape == places[i].shape) {
            v = *o->slotAt(places[i].slot);
            continue;
        }
        std::uint8_t attrs = 0;
        JSValue* const at = o->findOwn(vm, step.name, &attrs);
        if (!at || (attrs & attr::kAccessor))
            return JSValue::hole();
        if (!o->isDictionary(vm))
            places[i] = Place{o->h.shape, o->indexOfSlot(at)};
        v = *at;
    }
    return v;
}

template <class T>
void reorder(Vec<JSValue>& items, const Vec<T>& keys)
{
    const Vec<JSValue> old(items);
    for (std::size_t i = 0; i < keys.size(); ++i)
        items[i] = old[keys[i].at];
}

struct NumberKey
{
    double number;
    std::uint32_t at;
};
struct TextKey
{
    std::uint64_t head;  ///< the first four units, the first one highest
    std::uint32_t at;
};

/// The first four units of a string as one word, the first unit highest: two strings are in the order of their heads, when
/// these differ.
std::uint64_t headOf(JSValue text)
{
    const StringView s = asString(text)->text();
    std::uint64_t head = 0;
    for (std::size_t k = 0; k < 4; ++k)
        head = head << 16 | (k < s.size() ? s[k] : 0);
    return head;
}
Order orderOf(double x, double y) noexcept { return x < y ? kBelow : x > y ? kAbove : x == y ? kSame : kNeither; }
Order orderOf(const TextKey& x, const TextKey& y, const Vec<JSValue>& texts) noexcept
{
    if (BASE_LIKELY(x.head != y.head))
        return x.head < y.head ? kBelow : kAbove;
    const int c = compareStrings(texts[x.at], texts[y.at]);
    return c < 0 ? kBelow : c > 0 ? kAbove : kSame;
}

/// Sorts `items` by `texts`, strings all.
template <class Less>
void sortTexts(Vec<JSValue>& items, const Vec<JSValue>& texts, Less less)
{
    Vec<TextKey> keys(items.size());
    for (std::size_t i = 0; i < items.size(); ++i)
        keys[i] = TextKey{headOf(texts[i]), std::uint32_t(i)};
    mergeSort(keys.data(), keys.data() + keys.size(), [&](const TextKey& x, const TextKey& y) { return less(orderOf(x, y, texts)); });
    reorder(items, keys);
}

/// The parts of the items at one path, held by the items.
struct Column
{
    Vec<JSValue> parts;
    bool texts;  ///< strings all; else numbers, or booleans, which count as 0 and 1
    double number(std::size_t i) const noexcept { return parts[i].isBool() ? double(parts[i].asBool()) : parts[i].asNumber(); }
};
bool columnOf(VM& vm, const Vec<JSValue>& items, const Path& path, bool numbersOnly, Column* out)
{
    out->parts.resize(items.size());
    bool numbers = true, texts = !numbersOnly, truths = true;
    Place places[Path::kMost];
    for (std::size_t i = 0; i < items.size(); ++i) {
        const JSValue part = partAt(vm, items[i], path, places);
        numbers = numbers && part.isNumber();
        texts = texts && isString(part);
        truths = truths && part.isBool();
        if (!numbers && !texts && !truths)
            return false;
        out->parts[i] = part;
    }
    out->texts = texts;
    return true;
}

/// `Digit` bits at a time, for `n` keys that are worth the counting.
template <unsigned Digit, class Word>
void sortDigits(Vec<Word>& keys)
{
    constexpr unsigned kDigits = (8 * sizeof(Word) + Digit - 1) / Digit;
    constexpr std::size_t kValues = std::size_t(1) << Digit, kMask = kValues - 1;
    const std::size_t n = keys.size();
    Vec<std::uint32_t> counts(kDigits * kValues);
    for (const Word k : keys)
        for (unsigned d = 0; d < kDigits; ++d)
            ++counts[d * kValues + std::size_t(k >> (Digit * d) & kMask)];
    Vec<Word> other(n);
    for (unsigned d = 0; d < kDigits; ++d) {
        std::uint32_t* const count = &counts[d * kValues];
        if (count[std::size_t(keys[0] >> (Digit * d) & kMask)] == n)
            continue;  // (the same digit in all)
        std::uint32_t at = 0;
        for (std::size_t i = 0; i < kValues; ++i)
            at += std::exchange(count[i], at);
        for (const Word k : keys)
            other[count[std::size_t(k >> (Digit * d) & kMask)]++] = k;
        keys.swap(other);
    }
}

template <class Word>
void sortAnyWords(Vec<Word>& keys)
{
    const std::size_t n = keys.size();
    if (std::is_sorted(keys.begin(), keys.end()))
        return;
    if (n < 32 * sizeof(Word) || n > 0xFFFFFFFFu)
        std::sort(keys.begin(), keys.end());
    else if (n < 4096)
        sortDigits<8>(keys);
    else
        sortDigits<11>(keys);
}

}  // namespace

void sortWords(Vec<std::uint32_t>& keys) { sortAnyWords(keys); }
void sortWords(Vec<std::uint64_t>& keys) { sortAnyWords(keys); }

int numericComparator(JSValue compare)
{
    if (!isFunction(compare))
        return 0;
    auto* f = static_cast<JSFunction*>(asObject(compare));
    if ((f->flags & JSFunction::kNative) || !f->code)
        return 0;
    const CodeBlock* c = f->code;
    if (c->nparams != 2 || (c->flags & (CodeBlock::kNeedsArgs | CodeBlock::kGenerator | CodeBlock::kAsync | CodeBlock::kLazy |
                                        CodeBlock::kAsyncGen | CodeBlock::kClassConstructor)))
        return 0;  // (one not compiled or read yet has no code to look at)
    if (c->code.size() < 2)
        return 0;
    const Ins& sub = c->code[0];
    const Ins& ret = c->code[1];
    if (sub.opcode() != Op::Sub || ret.opcode() != Op::Ret || ret.a != sub.a)
        return 0;
    for (std::size_t j = 2; j < c->code.size(); ++j) {
        const Op op = c->code[j].opcode();
        if (op != Op::LoadUndef && op != Op::Ret && op != Op::Nop)
            return 0;
    }
    if (sub.b == 1 && sub.c == 2)
        return 1;
    if (sub.b == 2 && sub.c == 1)
        return -1;
    return 0;
}

bool sortByParts(VM& vm, Vec<JSValue>& items, JSValue compare)
{
    // (Few are sorted before the code has been looked at.)
    if (items.size() < 12 || items.size() > 0xFFFFFFFFu)
        return false;
    Comparison c;
    if (!comparisonOf(vm, compare, &c))
        return false;
    Column columns[Comparison::kParts];
    for (unsigned k = 0; k < c.parts; ++k)
        if (!columnOf(vm, items, c.paths[k], c.numbers[k], &columns[k]))
            return false;
    if (c.parts > 1) {
        struct Row
        {
            std::uint64_t parts[Comparison::kParts];  // a head, or the bits of a double
            std::uint32_t at;
        };
        Vec<Row> keys(items.size());
        for (std::size_t i = 0; i < items.size(); ++i) {
            keys[i].at = std::uint32_t(i);
            for (unsigned k = 0; k < c.parts; ++k) {
                if (columns[k].texts) {
                    keys[i].parts[k] = headOf(columns[k].parts[i]);
                } else {
                    const double d = columns[k].number(i);
                    std::memcpy(&keys[i].parts[k], &d, sizeof d);
                }
            }
        }
        const auto order = [&](unsigned k, const Row& x, const Row& y) {
            if (columns[k].texts)
                return orderOf(TextKey{x.parts[k], x.at}, TextKey{y.parts[k], y.at}, columns[k].parts);
            double p, q;
            std::memcpy(&p, &x.parts[k], sizeof p);
            std::memcpy(&q, &y.parts[k], sizeof q);
            return orderOf(p, q);
        };
        mergeSort(keys.data(), keys.data() + keys.size(), [&](const Row& x, const Row& y) {
            const Order first = order(0, x, y);
            return c.less[first][c.second[first] ? order(1, x, y) : kBelow];
        });
        reorder(items, keys);
        return true;
    }
    const auto less = [&](Order o) { return c.less[o][0]; };
    if (columns[0].texts) {
        sortTexts(items, columns[0].parts, less);
        return true;
    }
    Vec<NumberKey> keys(items.size());
    bool odd = false;
    for (std::size_t i = 0; i < items.size(); ++i) {
        const double d = columns[0].number(i);
        odd = odd || d != d;
        keys[i] = NumberKey{d, std::uint32_t(i)};
    }
    NumberKey* const first = keys.data();
    NumberKey* const last = first + keys.size();
    if (!odd && less(kBelow) && !less(kSame) && !less(kAbove))
        mergeSort(first, last, [](const NumberKey& x, const NumberKey& y) { return x.number < y.number; });
    else if (!odd && !less(kBelow) && !less(kSame) && less(kAbove))
        mergeSort(first, last, [](const NumberKey& x, const NumberKey& y) { return x.number > y.number; });
    else
        mergeSort(first, last, [&](const NumberKey& x, const NumberKey& y) { return less(orderOf(x.number, y.number)); });
    reorder(items, keys);
    return true;
}

bool sortAsTexts(VM& vm, Vec<JSValue>& items)
{
    if (items.size() > 0xFFFFFFFFu)
        return false;
    Vec<Handle> made;
    Vec<JSValue> texts(items.size());
    for (std::size_t i = 0; i < items.size(); ++i) {
        if (isString(items[i])) {
            texts[i] = items[i];
            continue;
        }
        if (!items[i].isNumber())
            return false;
        made.push_back(Handle::adopt(toStringValue(vm, items[i])));
        texts[i] = made.back().get();
        if (texts[i].isException())
            return false;
    }
    sortTexts(items, texts, [](Order o) { return o == kBelow; });
    return true;
}

}  // namespace bi
}  // namespace vm
}  // namespace internal
}  // namespace script
