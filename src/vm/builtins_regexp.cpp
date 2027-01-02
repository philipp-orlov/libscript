// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// RegExp over the shared matching engine (src/lang/ecmascript/regexp.cpp), and the String methods that hand over to it.

#if defined(__aarch64__)
#include <arm_neon.h>
#endif

#include <algorithm>
#include <atomic>
#include <map>
#include <mutex>

#include "script/internal/ecmascript/regexp.hpp"
#include "script/internal/ecmascript/regexp_program.hpp"
#include "script/internal/vm/jit.hpp"
#include <cstring>

#include "base/hash.hpp"
#include "base/utf16.hpp"

#include "builtins_util.hpp"
#include "script/internal/code_region.hpp"
#include "jit/regexp_jit.hpp"
#include "parts.hpp"

#if defined(__GNUC__)
#pragma GCC diagnostic ignored "-Winvalid-offsetof"  // (`regexpPlaces`)
#endif

namespace script {
namespace internal {
namespace vm {
namespace bi {

namespace regex = ecmascript::regex;

namespace {

/// What every RegExp a literal makes has in common, and one made any other way has to itself. Counted by this VM's objects.
struct RegExpText
{
    /// Never the number of another one: what is known of a pattern outlives it (`VM::replaceHits`).
    const std::uint64_t id = [] {
        static std::atomic<std::uint64_t> last{0};
        return last.fetch_add(1, std::memory_order_relaxed) + 1;
    }();
    std::uint32_t refs = 1;
    unsigned flags = 0;
    /// Null until it is first matched (`compile`): the pattern has been checked, and a program makes many at its start that it
    /// never uses.
    std::shared_ptr<const regex::Program> program;
    /// `program`, when it is there and has no flag d.
    const regex::Program* plain = nullptr;
    bool moves = false;  ///< with `plain`: whether `lastIndex` counts (flag g or y)
    bool asWritten = false;  ///< whether `source` is what the property `source` gives, once that was asked for (`shownSource`)
    String source;
    /// Of a RegExp the constructor made: what its program may take outside the heap, charged to `vm`, so that a collection
    /// comes before many of them wait for one.
    VM* vm = nullptr;
    std::size_t charge = 0;
    void compile();
    void setProgram(std::shared_ptr<const regex::Program> p)
    {
        program = std::move(p);
        plain = program && !(flags & regex::kHasIndices) ? program.get() : nullptr;
        moves = (flags & (regex::kGlobal | regex::kSticky)) != 0;
    }
    void release() noexcept
    {
        if (--refs != 0)
            return;
        if (vm)
            vm->unchargeExternal(charge);
        delete this;
    }
    // One per `new RegExp`: from the payload pool, not the general allocator.
    static void* operator new(std::size_t bytes) { return payload_cache::take(bytes); }
    static void operator delete(void* p, std::size_t bytes) noexcept { payload_cache::give(p, bytes); }
};

struct RegExpData : NativeState
{
    RegExpText* text;  ///< counted
    bool legacy = true;  ///< made by the RegExp constructor itself, so it may be recompiled
    bool shared = false;  ///< the one RegExp of a literal's site (`sharedRegExpLiteral`): the program never saw it
    std::uint8_t realm = 0;  ///< the realm that made it: only that realm's `compile` takes it

    explicit RegExpData(RegExpText* t) noexcept : text(t) {}
    ~RegExpData() override { text->release(); }
    RegExpData(const RegExpData&) = delete;
    RegExpData& operator=(const RegExpData&) = delete;
    const regex::Program& program() const
    {
        if (BASE_UNLIKELY(!text->program))
            text->compile();
        return *text->program;
    }
    const String& source() const noexcept { return text->source; }
    unsigned flags() const noexcept { return text->flags; }
};
static_assert(sizeof(RegExpData) <= JSObject::kRegExpStateBytes && alignof(RegExpData) <= 8, "a RegExp's state fits in its cell");

/// `regex::exec`, natively where the context lets code be compiled.
bool execProgram(VM& vm, const regex::Program& program, StringView s, std::size_t start, regex::Matcher& matcher)
{
    if (!vm.tier1Threshold)
        return regex::exec(program, s, start, matcher);
    const jit::CodeLimit within(vm.ctx.options.jit.codeCacheLimit);
    return jit::regexExec(program, s, start, matcher, vm.ctx.options.helperThreads && vm.tier1Threshold >= CodeBlock::kHelperFrom);
}

/// The same for the loops over the matches of a text: straight into the native matcher while there is one that is set up.
[[gnu::always_inline]] inline bool execNext(VM& vm, const regex::Program& program, StringView s, std::size_t start, regex::Matcher& matcher)
{
    const int found = jit::regexRun(program, s, std::uint32_t(start), matcher);
    return found >= 0 ? found != 0 : execProgram(vm, program, s, start, matcher);
}

/// What matches run in: its registers are read before anything else can match. Shared, since a literal in a loop makes a
/// RegExp every time round.
regex::Matcher& scratch();
/// `scratch()` of this thread once it has been asked for: read without the test whether it is made.
thread_local regex::Matcher* scratchNow = nullptr;

regex::Matcher& scratch()
{
    thread_local struct Owner
    {
        regex::Matcher matcher;
        ~Owner() { scratchNow = nullptr; }
    } owner;
    regex::Matcher& matcher = owner.matcher;
    scratchNow = &matcher;
    constexpr std::size_t kKept = std::size_t(1) << 18;
    if (matcher.stack.size() > kKept) {
        matcher.stack.resize(kKept);  // what one hard match needed is not kept for good
        matcher.stack.shrink_to_fit();
        matcher.room = 0;
    }
    return matcher;
}

std::shared_ptr<const regex::Program> programForShared(StringView source, unsigned flags, std::string& error);

/// A program this thread asked for lately.
struct Recent
{
    static constexpr std::size_t kLongest = 256;
    String source;
    unsigned flags = 0;
    std::shared_ptr<const regex::Program> program;
    bool is(StringView s, unsigned f) const noexcept { return program && flags == f && StringView(source) == s; }
};
Recent& recentFor(StringView source, unsigned flags)
{
    static constexpr std::size_t kRecent = 64;
    thread_local Recent recent[kRecent];
    return recent[(std::hash<StringView>()(source) ^ flags * 0x9E3779B1u) & (kRecent - 1)];
}

/// The compiled program for a pattern: a literal in a loop makes a RegExp every time round, so a small direct-mapped cache of
/// this thread's answers is looked at first, which neither allocates nor locks.
std::shared_ptr<const regex::Program> programFor(StringView source, unsigned flags, std::string& error)
{
    Recent& r = recentFor(source, flags);
    if (r.is(source, flags))
        return r.program;
    auto program = programForShared(source, flags, error);
    if (program && source.size() <= Recent::kLongest) {
        r.source.assign(source);
        r.flags = flags;
        r.program = program;
    }
    return program;
}

std::size_t chargeOf(const regex::Program& program) noexcept
{
    return sizeof(regex::Program) + 4 * program.code.capacity() + sizeof(regex::CodeSet) * program.sets.capacity();
}

void RegExpText::compile()
{
    std::string error;
    setProgram(programFor(StringView(source), flags, error));
    if (!program)  // (a pattern the parser took: this does not happen) one that matches nothing
        setProgram(programFor(StringView(u"(?!)"), 0, error));
    if (vm) {  // (no `chargeExternal`: a collection or an error has no place in the middle of a match)
        const std::size_t more = chargeOf(*program);
        charge += more;
        vm->ctx.charge(more);
    }
}

std::shared_ptr<const regex::Program> programForShared(StringView source, unsigned flags, std::string& error)
{
    // Four places for each of 128 hashes, the last taken first: a new pattern takes the place of the one of its hash that
    // was asked for the longest ago, so what the cache holds stays where it is however many patterns a program makes (a map
    // emptied whole when full went up and down by 512 programs).
    struct Entry
    {
        String source;
        unsigned flags = 0;
        std::shared_ptr<const regex::Program> program;
    };
    static constexpr std::size_t kEntries = 512, kWays = 4, kLongest = 8192;
    static std::mutex lock;
    static Entry* const cache = new Entry[kEntries];  // (never destroyed: the pool its texts are in may be gone first)
    Entry* const set = &cache[((std::hash<StringView>()(source) ^ flags * 0x9E3779B1u) & (kEntries / kWays - 1)) * kWays];
    {
        std::lock_guard<std::mutex> guard(lock);
        for (Entry* e = set; e < set + kWays; ++e)
            if (e->program && e->flags == flags && StringView(e->source) == source) {
                std::rotate(set, e, e + 1);
                return set->program;
            }
    }
    auto program = regex::compile(source, flags, error);
    if (!program || source.size() > kLongest)
        return program;
    std::shared_ptr<const regex::Program> old;  // let go of outside the lock
    std::lock_guard<std::mutex> guard(lock);
    Entry* const last = set + kWays - 1;
    last->source.assign(source);
    last->flags = flags;
    old = std::exchange(last->program, program);
    std::rotate(set, last, last + 1);
    return program;
}

RegExpData* dataOf(JSValue v)
{
    if (!isObject(v))
        return nullptr;
    JSObject* o = asObject(v);
    if (o->cls() == ObjClass::RegExpCell)
        return static_cast<RegExpData*>(o->embeddedState());
    if (o->cls() == ObjClass::RegExp)
        if (Rare* r = o->rare())
            return static_cast<RegExpData*>(r->ext);
    return nullptr;
}

RegExpData* thisRegExp(VM& vm, JSValue self, const char* method)
{
    if (RegExpData* d = dataOf(self))
        return d;
    typeError(vm, std::string("RegExp.prototype.") + method + " requires that 'this' be a RegExp object");
    return nullptr;
}

bool initializeWith(VM& vm, JSObject* o, RegExpText* text);
void settleLegacy(VM& vm, RealmState& s);

/// The state of a RegExp for `pattern` and `flags`, with one count; null with an exception pending.
RegExpText* textFor(VM& vm, StringView pattern, StringView flagText)
{
    unsigned bits = 0;
    if (!regex::parseFlags(flagText, bits)) {
        vm.throwError(ErrorCode::SyntaxError, "Invalid regular expression flags");
        return nullptr;
    }
    void** place = nullptr;
    if (pattern.size() <= Recent::kLongest) {
        if (!vm.madeRegExps)
            vm.madeRegExps = std::make_unique<void*[]>(VM::kMadeRegExps);
        place = &vm.madeRegExps[(std::hash<StringView>()(pattern) ^ bits * 0x9E3779B1u) % VM::kMadeRegExps];
        if (auto* made = static_cast<RegExpText*>(*place); made && made->flags == bits && StringView(made->source) == pattern) {
            ++made->refs;
            return made;
        }
    }
    // A pattern is only checked here, unless its program is there: many are made that nothing is matched with.
    std::string error;
    std::shared_ptr<const regex::Program> program;
    if (const Recent& r = recentFor(pattern, bits); r.is(pattern, bits))
        program = r.program;
    else if (pattern.size() > Recent::kLongest)
        program = programFor(pattern, bits, error);
    if (!program && (!error.empty() || regex::literalError(pattern, flagText, error))) {
        vm.throwError(ErrorCode::SyntaxError, "Invalid regular expression: /" + toUtf8(pattern) + "/: " + error);
        return nullptr;
    }
    const std::size_t charge = 256 + sizeof(Char) * pattern.size() + (program ? chargeOf(*program) : 0);
    vm.chargeExternal(charge);
    auto* text = new RegExpText();
    text->vm = &vm;
    text->charge = charge;
    text->source = String(pattern);
    text->flags = bits;
    if (program)
        text->setProgram(std::move(program));
    if (place) {
        if (*place)
            static_cast<RegExpText*>(*place)->release();
        *place = text;
        ++text->refs;
    }
    return text;
}

/// Set up `o` as a RegExp for `pattern` and `flags`; false with an exception pending.
bool initialize(VM& vm, JSObject* o, StringView pattern, StringView flagText)
{
    RegExpText* const text = textFor(vm, pattern, flagText);
    return text && initializeWith(vm, o, text);
}

/// A RegExp object, its state (of `text`, whose count it takes) in its own cell, with the shape `shape` (the root, when
/// null), whose slots it leaves to the caller.
constexpr std::uint8_t kRegExpSlots = 3;
JSObject* newRegExpCell(VM& vm, RegExpText* text, const Shape* shape)
{
    constexpr std::uint8_t aux = kRegExpSlots;
    JSObject* o;
    try {
        o = static_cast<JSObject*>(
            vm.allocCell(JSObject::bytesFor(aux) + JSObject::kRegExpStateBytes, Kind::Object, ObjClass::RegExpCell, aux));
    } catch (...) {
        text->release();
        throw;
    }
    o->h.shape = (shape ? shape : vm.rootShapeFor(vm.protos.regexp, aux))->id;
    o->slots = nullptr;
    ::new (static_cast<void*>(o->embeddedState())) RegExpData(text);
    static_cast<RegExpData*>(o->embeddedState())->realm = std::uint8_t(vm.realmBits >> JSFunction::kRealmShift);
    vm.needsFinalizer(o);  // (its count of `text`)
    return o;
}

/// A RegExp of `text` (whose count it takes) as a literal makes it, `lastIndex` 0. Owned.
JSValue newRegExpOf(VM& vm, RegExpText* text)
{
    JSObject* o = newRegExpCell(vm, text, vm.regexpLiteralShape);
    if (vm.regexpLiteralShape) {
        *o->slotAt(0) = JSValue::int32(0);
        return toJSValue(o);
    }
    Handle keep = Handle::adopt(toJSValue(o));
    o->putOwn(vm, vm.atoms.lastIndex, JSValue::int32(0), attr::kWritable);
    vm.regexpLiteralShape = vm.shapeById(o->h.shape);
    return keep.take();
}

/// Set up `o` as a RegExp of `text`, whose count it takes.
bool initializeWith(VM& vm, JSObject* o, RegExpText* text)
{
    if (o->cls() == ObjClass::RegExpCell) {
        auto* data = static_cast<RegExpData*>(o->embeddedState());
        // (The last match may have been one of the pattern that goes.)
        settleLegacy(vm, vm);
        for (VM::RealmSlot& slot : vm.realms_)
            if (slot.state)
                settleLegacy(vm, *slot.state);
        data->text->release();
        data->text = text;
    } else {
        auto* data = new RegExpData(text);
        data->realm = std::uint8_t(vm.realmBits >> JSFunction::kRealmShift);
        o->h.cls = std::uint8_t(ObjClass::RegExp);
        Rare& rare = o->rareOf(vm);
        delete rare.ext;
        rare.ext = data;
    }
    if (!o->findOwn(vm, vm.atoms.lastIndex)) {
        o->putOwn(vm, vm.atoms.lastIndex, JSValue::int32(0), attr::kWritable);
        return true;
    }
    return setProperty(vm, toJSValue(o), vm.atoms.lastIndex, JSValue::int32(0), true);
}

/// ToLength of a value; false with an exception pending.
bool toLengthOf(VM& vm, JSValue v, double* out)
{
    if (v.isInt32()) {
        *out = v.asInt32() < 0 ? 0 : double(v.asInt32());
        return true;
    }
    double d = 0;
    if (!toNumber(vm, v, &d))
        return false;
    d = d != d ? 0 : std::trunc(d);
    *out = d <= 0 ? 0 : std::min(d, 9007199254740991.0);
    return true;
}

/// Whether `o` is a RegExp of the shape a literal's has (`newRegExpLiteral`), or of the last one found as good
/// (`ownNamesPlain`): under `RegExp.prototype`, with a writable `lastIndex` in its first slot.
inline bool shapeAsMade(const VM& vm, const JSObject* o) noexcept
{
    return ((vm.regexpLiteralShape && o->h.shape == vm.regexpLiteralShape->id) || o->h.shape == vm.regexpOwnShape) && o->cls() == ObjClass::RegExpCell;
}

/// `ToLength(rx.lastIndex)`; false with an exception pending.
/// Where a RegExp whose one property is `lastIndex` keeps it, if it is writable; else null.
JSValue* ownLastIndex(VM& vm, JSObject* o)
{
    if (o->cls() != ObjClass::RegExpCell)
        return nullptr;
    // Without a look into the shape table.
    if (shapeAsMade(vm, o))
        return o->slotAt(0);
    const Shape* own = vm.shapeById(o->h.shape);
    return own->count == 1 && own->key == vm.atoms.lastIndex && own->attrs == attr::kWritable ? o->slotAt(0) : nullptr;
}

bool readLastIndex(VM& vm, JSObject* o, double* out)
{
    if (JSValue* slot = ownLastIndex(vm, o); slot && slot->isInt32()) {
        *out = slot->asInt32() < 0 ? 0 : double(slot->asInt32());
        return true;
    }
    JSValue* slot = o->findOwn(vm, vm.atoms.lastIndex);
    return toLengthOf(vm, slot ? *slot : JSValue::undefined(), out);
}

/// `rx.lastIndex = v`, throwing when it cannot be written; false with the exception pending.
bool writeLastIndex(VM& vm, JSObject* o, double v)
{
    // A RegExp's own writable `lastIndex` (as it always starts): stored in place.
    if (JSValue* slot = ownLastIndex(vm, o); slot && slot->isNumber()) {
        *slot = JSValue::boxNumber(v);
        return true;
    }
    std::uint8_t attrs = 0;
    if ((o->cls() == ObjClass::RegExp || o->cls() == ObjClass::RegExpCell) && !proxyOf(o))
        if (JSValue* slot = o->findOwn(vm, vm.atoms.lastIndex, &attrs); slot && !(attrs & attr::kAccessor) && (attrs & attr::kWritable)) {
            const JSValue old = *slot;
            *slot = JSValue::boxNumber(v);
            release(old);
            return true;
        }
    return setProperty(vm, toJSValue(o), vm.atoms.lastIndex, JSValue::boxNumber(v), true);
}

/// The capture bounds of the last successful match.
struct Bounds
{
    static constexpr std::size_t kInline = 20;  // a match with up to nine groups needs no allocation
    std::int32_t small[kInline];
    Vec<std::int32_t> big;
    std::size_t n = 0;
    std::size_t size() const { return n; }
    std::int32_t* data() { return big.empty() ? small : big.data(); }
    const std::int32_t* data() const { return big.empty() ? small : big.data(); }
    std::int32_t operator[](std::size_t i) const { return data()[i]; }
    void assign(const std::int32_t* from, std::size_t count)
    {
        n = count;
        if (count <= kInline) {
            big.clear();
            for (std::size_t i = 0; i < count; ++i)
                small[i] = from[i];
        } else {
            big.assign(from, from + count);
        }
    }
};

struct Match
{
    Bounds bounds;  // two per group
    std::size_t groups() const { return bounds.size() / 2; }
    std::int32_t start() const { return bounds[0]; }
    std::int32_t end() const { return bounds[1]; }
};

bool runExec(VM& vm, RegExpData* d, StringView s, std::size_t start, Match* out)
{
    regex::Matcher& matcher = scratch();
    if (!execProgram(vm, d->program(), s, start, matcher))
        return false;
    const std::size_t n = d->program().groups;
    out->bounds.assign(matcher.registers.data(), 2 * n);
    return true;
}

JSValue captureString(VM& vm, JSValue whole, StringView s, const Match& m, std::size_t g)
{
    if (m.bounds[2 * g] < 0)
        return JSValue::undefined();
    return partOf(vm, whole, s, std::size_t(m.bounds[2 * g]), std::size_t(m.bounds[2 * g + 1] - m.bounds[2 * g]));
}

/// The `groups` object of a match, or undefined when the pattern names none. Owned.
JSValue namedGroupsObject(VM& vm, RegExpData* d, JSValue whole, StringView s, const Match& m)
{
    const auto& names = d->program().names;
    if (names.empty())
        return JSValue::undefined();
    JSObject* g = vm.newObject(static_cast<JSObject*>(nullptr));
    Handle keep = Handle::adopt(toJSValue(g));
    for (const regex::NamedGroup& ng : names) {
        JSValue v = JSValue::undefined();
        for (std::uint32_t group : ng.groups)
            if (m.bounds[2 * group] >= 0) {
                v = captureString(vm, whole, s, m, group);
                break;
            }
        Key k = vm.internKey(StringView(ng.name));
        g->putOwn(vm, k, v, attr::kDefault);
        detail::decRef(k);
    }
    return keep.take();
}

JSValue matchArray(VM& vm, RegExpData* d, JSValue input, StringView s, const Match& m);

/// The three properties of a match array, which takes the count of `groups`; the first such array says what shape they make.
void noteMatchProperties(VM& vm, JSArray* a, std::int32_t index, JSValue input, JSValue groups)
{
    retain(input);
    const std::uint32_t root = a->h.shape;
    if (root == vm.matchRoot) {
        // The same three properties in the same order: the shape they made before.
        a->reserveSlot(vm, 2);
        a->slots[0] = JSValue::int32(index);
        a->slots[1] = input;
        a->slots[2] = groups;
        a->h.shape = vm.matchShape;
        vm.writeBarrier(a);
        return;
    }
    a->putOwn(vm, vm.atoms.index, JSValue::int32(index), attr::kDefault);
    a->putOwn(vm, vm.atoms.input, input, attr::kDefault);
    a->putOwn(vm, vm.atoms.groups, groups, attr::kDefault);
    if (a->h.aux == 0 && !a->isDictionary(vm)) {
        vm.matchRoot = root;
        vm.matchShape = a->h.shape;
    }
}

/// The `groups` object of the match array `a` of a pattern that has names, from the texts in the array.
[[gnu::noinline]] void addGroups(VM& vm, const RegExpText& text, JSArray* a)
{
    const auto& names = text.program->names;
    const auto valueOf = [&](const regex::NamedGroup& ng) {
        for (const std::uint32_t group : ng.groups)
            if (const JSValue v = a->get(group); !v.isUndefined())
                return v;
        return JSValue::undefined();
    };
    JSObject* const g = vm.newObject(static_cast<JSObject*>(nullptr));
    const Handle keep = Handle::adopt(toJSValue(g));
    VM::GroupsShape& known = vm.groupsShapes[text.id % std::size(vm.groupsShapes)];
    const std::uint32_t root = g->h.shape, n = std::uint32_t(names.size());
    if (known.pattern == text.id && known.root == root) {
        if (n > g->h.aux)
            g->reserveSlot(vm, n - 1);
        for (std::uint32_t k = 0; k < n; ++k)
            retain(*g->slotAt(k) = valueOf(names[k]));
        g->h.shape = known.shape;
        vm.writeBarrier(g);
    } else {
        for (const regex::NamedGroup& ng : names) {
            const JSValue v = valueOf(ng);
            retain(v);
            const Key k = vm.internKey(StringView(ng.name));
            g->putOwn(vm, k, v, attr::kDefault);
            detail::decRef(k);
        }
        if (const Shape* const s = g->shapeOf(vm); !s->isDictionary() && s->count == n) {
            known = {text.id, root, s->id};
            vm.takenIds |= std::uint64_t(1) << (root & 63) | std::uint64_t(1) << (s->id & 63);
        }
    }
    retain(keep.get());
    if (a->h.shape == vm.matchShape) {
        a->slots[2] = keep.get();
        vm.writeBarrier(a);
    } else
        a->putOwn(vm, vm.atoms.groups, keep.get(), attr::kDefault);
}

/// The array a match makes, from the matcher's registers (two for each of `groups`), for a pattern without the `d`
/// flag. Nothing matches while it is made, so the registers stay as they are. Owned; or
/// (`Direct`) handed over to compiled code (`directResult`), young when it can be.
template <bool Direct = false>
JSValue matchArrayPlain(VM& vm, const RegExpText& text, JSValue input, StringView s, const std::int32_t* bounds)
{
    const std::size_t groups = text.program->groups;
    constexpr std::uint32_t kProperties = 4;  // (`JSObject::growSlots` gives no fewer)
    constexpr std::size_t kPlaces = 16;
    if (BASE_UNLIKELY(!vm.matchRoot)) {
        JSArray* a = vm.newArray(vm.protos.array, 0, std::uint32_t(groups));
        Handle keep = Handle::adopt(toJSValue(a));
        for (std::size_t g = 0; g < groups; ++g)
            a->append(vm, bounds[2 * g] < 0 ? JSValue::undefined()
                                            : partOf(vm, input, s, std::size_t(bounds[2 * g]), std::size_t(bounds[2 * g + 1] - bounds[2 * g])));
        noteMatchProperties(vm, a, bounds[0], input, JSValue::undefined());
        if (!text.program->names.empty())
            addGroups(vm, text, a);
        if (Direct)
            return JSValue::raw(directResult(vm, keep.take()));
        return keep.take();
    }
    // `VM::newArray` for an array of the usual prototype (its shape is `matchRoot`), and the three properties in the order
    // that made `matchShape`.
    // The slots are in the cell too, behind the elements when those are not too many.
    const std::uint32_t places = groups <= kPlaces ? std::max(JSArray::kSmall, std::uint32_t(groups + 1) & ~1u) : JSArray::kSmall;
    const std::size_t bytes = JSArray::bytesFor(places);
    auto* a = static_cast<JSArray*>(vm.allocCell(bytes + sizeof(SlotsHeader) + 8u * kProperties, Kind::Object, ObjClass::Array, 0));
    auto* const header = reinterpret_cast<SlotsHeader*>(reinterpret_cast<char*>(a) + bytes);
    header->rare = nullptr;
    header->capacity = kProperties;
    header->pad = 2;
    a->h.shape = vm.matchRoot;
    a->slots = reinterpret_cast<JSValue*>(header + 1);
    a->store = a->small;
    a->length = 0;
    a->packed = 0;
    a->site = 0;
    a->capacity = places;
    try {
        if (groups > places)
            a->reserve(vm, std::uint32_t(groups));
        for (std::size_t g = 0; g < groups; ++g) {
            const std::int32_t from = bounds[2 * g], to = bounds[2 * g + 1];
            // (The length goes up with each element: the array is whole whenever the next string is made.)
            if (from < 0) {
                a->store[g] = JSValue::undefined();
            } else if (g && from == bounds[0] && to == bounds[1]) {
                a->store[g] = a->store[0];  // (`/^([0-9]+)/`: the same text)
                retain(a->store[0]);
            } else {
                a->store[g] = partOf(vm, input, s, std::size_t(from), std::size_t(to - from));
            }
            a->length = std::uint32_t(g + 1);
        }
    } catch (...) {
        release(toJSValue(a));
        throw;
    }
    a->slots[0] = JSValue::int32(bounds[0]);
    a->slots[1] = input;
    a->slots[2] = a->slots[3] = JSValue::undefined();
    a->h.shape = vm.matchShape;
    vm.writeBarrier(a);
    retain(input);
    if (!text.program->names.empty()) {
        const Handle keep = Handle::adopt(toJSValue(a));
        addGroups(vm, text, a);
        retain(keep.get());
    }
    return Direct ? JSValue::raw(directResult(vm, toJSValue(a))) : toJSValue(a);
}

/// The array a match makes. Owned.
JSValue matchArray(VM& vm, RegExpData* d, JSValue input, StringView s, const Match& m)
{
    JSArray* a = vm.newArray(vm.protos.array, 0, std::uint32_t(m.groups()));
    Handle keep = Handle::adopt(toJSValue(a));
    for (std::size_t g = 0; g < m.groups(); ++g)
        a->append(vm, captureString(vm, input, s, m, g));
    Handle groupsObject = Handle::adopt(namedGroupsObject(vm, d, input, s, m));
    noteMatchProperties(vm, a, m.start(), input, groupsObject.take());
    if (d->flags() & regex::kHasIndices) {
        JSArray* idx = vm.newArray(vm.protos.array, 0, std::uint32_t(m.groups()));
        Handle idxKeep = Handle::adopt(toJSValue(idx));
        for (std::size_t g = 0; g < m.groups(); ++g) {
            if (m.bounds[2 * g] < 0) {
                idx->append(vm, JSValue::undefined());
                continue;
            }
            JSArray* pair = vm.newArray(vm.protos.array, 0, 2);
            pair->append(vm, JSValue::int32(m.bounds[2 * g]));
            pair->append(vm, JSValue::int32(m.bounds[2 * g + 1]));
            idx->append(vm, toJSValue(pair));
        }
        const auto& names = d->program().names;
        JSValue groupsValue = JSValue::undefined();
        if (!names.empty()) {
            JSObject* g = vm.newObject(static_cast<JSObject*>(nullptr));
            groupsValue = toJSValue(g);
            for (const regex::NamedGroup& ng : names) {
                JSValue v = JSValue::undefined();
                for (std::uint32_t group : ng.groups)
                    if (m.bounds[2 * group] >= 0) {
                        v = idx->at(group);
                        break;
                    }
                retain(v);
                Key k = vm.internKey(StringView(ng.name));
                g->putOwn(vm, k, v, attr::kDefault);
                detail::decRef(k);
            }
        }
        idx->putOwn(vm, vm.atoms.groups, groupsValue, attr::kDefault);
        retain(idxKeep.get());
        a->putOwn(vm, vm.atoms.indices, idxKeep.get(), attr::kDefault);
    }
    return keep.take();
}

/// What `RegExp.lastMatch` and its kin report: a match of a RegExp made by the constructor itself replaces them, and one of a
/// subclass instance makes them throw.
[[gnu::always_inline]] inline void noteLegacyBounds(VM& vm, const RegExpData* d, JSValue text, const std::int32_t* bounds, std::size_t groups)
{
    if (!d->legacy) {
        vm.legacyInvalid = true;
        return;
    }
    vm.legacyInput = vm.legacyText = text;
    vm.legacyRegExp = JSValue::undefined();
    vm.legacyInvalid = false;
    vm.legacyGroups = std::uint8_t(std::min<std::size_t>(groups, 10));
    for (std::size_t i = 0; i < 2u * vm.legacyGroups; ++i)
        vm.legacyBounds[i] = bounds[i];
}

/// The same for a match of `re`, whose state is `d`, that began to look at `at`: hardly any program asks for the groups, so they
/// are found when one does.
[[gnu::always_inline]] inline void noteLegacyLate(VM& vm, const RegExpData* d, JSValue re, JSValue text, std::uint32_t at)
{
    if (BASE_UNLIKELY(!d->legacy)) {
        vm.legacyInvalid = true;
        return;
    }
    vm.legacyInput = vm.legacyText = text;
    vm.legacyRegExp = re;
    vm.legacyAt = at;
    vm.legacyInvalid = false;
}

/// The groups of the last match of the realm of `s` into `legacyBounds`.
void settleLegacy(VM& vm, RealmState& s)
{
    if (!isObject(s.legacyRegExp))
        return;
    const regex::Program& program = dataOf(s.legacyRegExp)->program();
    regex::Matcher& matcher = scratch();
    execProgram(vm, program, asString(s.legacyText)->text(), s.legacyAt, matcher);
    s.legacyGroups = std::uint8_t(std::min<std::uint32_t>(program.groups, 10));
    std::copy_n(matcher.registers.data(), 2u * s.legacyGroups, s.legacyBounds);
    s.legacyRegExp = JSValue::undefined();
}

void noteLegacyMatch(VM& vm, const RegExpData* d, JSValue text, const Match& m)
{
    noteLegacyBounds(vm, d, text, m.bounds.data(), m.groups());
}

/// RegExpBuiltinExec: a match array, null, or the exception sentinel.
JSValue builtinExec(VM& vm, JSValue re, JSValue input)
{
    RegExpData* d = dataOf(re);
    JSObject* o = asObject(re);
    // The usual call: a RegExp with the shape it was made with (its one property is a writable `lastIndex`, in its
    // first slot) that holds an int32, a string to look in, and a match array of the shape such arrays have. The
    // steps are the ones below, with no conversion and no count taken of the string: the caller holds it.
    if (BASE_LIKELY(isString(input) && shapeAsMade(vm, o) && o->slotAt(0)->isInt32())) {
        const regex::Program& program = d->program();
        const unsigned flags = d->flags();
        if (!(flags & regex::kHasIndices)) {
            JSValue* const lastIndex = o->slotAt(0);
            const bool useIndex = (flags & (regex::kGlobal | regex::kSticky)) != 0;
            const StringView s = asString(input)->text();
            const std::int32_t last = useIndex && lastIndex->asInt32() > 0 ? lastIndex->asInt32() : 0;
            regex::Matcher& matcher = scratch();
            if (std::size_t(last) > s.size() || !execProgram(vm, program, s, std::size_t(last), matcher)) {
                if (useIndex)
                    *lastIndex = JSValue::int32(0);
                return JSValue::null();
            }
            const std::int32_t* const bounds = matcher.registers.data();
            const std::size_t groups = program.groups;
            if (useIndex)
                *lastIndex = JSValue::int32(bounds[1]);
            noteLegacyBounds(vm, d, input, bounds, groups);
            return matchArrayPlain(vm, *d->text, input, s, bounds);
        }
    }
    Handle text = Handle::adopt(toStringValue(vm, input));
    if (text.get().isException())
        return JSValue::exception();
    StringView s = asString(text.get())->text();
    double last = 0;
    if (!readLastIndex(vm, o, &last))
        return JSValue::exception();
    // (The pattern and the flags as they are now: the conversion of `lastIndex` can call `compile`.)
    d = dataOf(re);
    const bool useIndex = (d->flags() & (regex::kGlobal | regex::kSticky)) != 0;
    if (!useIndex)
        last = 0;
    if (last > double(s.size())) {
        if (useIndex && !writeLastIndex(vm, o, 0))
            return JSValue::exception();
        return JSValue::null();
    }
    Match m;
    if (!runExec(vm, d, s, std::size_t(last), &m)) {
        if (useIndex && !writeLastIndex(vm, o, 0))
            return JSValue::exception();
        return JSValue::null();
    }
    if (useIndex && !writeLastIndex(vm, o, m.end()))
        return JSValue::exception();
    noteLegacyMatch(vm, d, text.get(), m);
    return matchArray(vm, d, text.get(), s, m);
}

/// `builtinExec` for a caller that wants to know only whether it matched: no match array, no capture strings, no vector of
/// bounds (the matcher's registers are read where they are). 1 a match, 0 none, -1 an exception.
int builtinTest(VM& vm, JSValue re, JSValue input)
{
    RegExpData* d = dataOf(re);
    JSObject* o = asObject(re);
    // The usual call, as in `builtinExec`.
    if (BASE_LIKELY(isString(input) && shapeAsMade(vm, o) && o->slotAt(0)->isInt32())) {
        const regex::Program& program = d->program();
        JSValue* const lastIndex = o->slotAt(0);
        const bool useIndex = (d->flags() & (regex::kGlobal | regex::kSticky)) != 0;
        const StringView s = asString(input)->text();
        const std::int32_t last = useIndex && lastIndex->asInt32() > 0 ? lastIndex->asInt32() : 0;
        regex::Matcher& matcher = scratch();
        if (std::size_t(last) > s.size() || !execProgram(vm, program, s, std::size_t(last), matcher)) {
            if (useIndex)
                *lastIndex = JSValue::int32(0);
            return 0;
        }
        if (useIndex)
            *lastIndex = JSValue::int32(matcher.registers[1]);
        noteLegacyBounds(vm, d, input, matcher.registers.data(), program.groups);
        return 1;
    }
    Handle text = Handle::adopt(toStringValue(vm, input));
    if (text.get().isException())
        return -1;
    StringView s = asString(text.get())->text();
    double last = 0;
    if (!readLastIndex(vm, o, &last))
        return -1;
    d = dataOf(re);  // (as in `builtinExec`)
    const bool useIndex = (d->flags() & (regex::kGlobal | regex::kSticky)) != 0;
    if (!useIndex)
        last = 0;
    regex::Matcher& matcher = scratch();
    if (last > double(s.size()) || !execProgram(vm, d->program(), s, std::size_t(last), matcher)) {
        if (useIndex && !writeLastIndex(vm, o, 0))
            return -1;
        return 0;
    }
    if (useIndex && !writeLastIndex(vm, o, matcher.registers[1]))
        return -1;
    noteLegacyBounds(vm, d, text.get(), matcher.registers.data(), d->program().groups);
    return 1;
}

std::size_t advance(StringView s, std::size_t i, bool unicode)
{
    if (unicode && i + 1 < s.size() && base::isHighSurrogate(s[i]) && base::isLowSurrogate(s[i + 1]))
        return i + 2;
    return i + 1;
}

String escapeSource(const String& source)
{
    if (source.empty())
        return u"(?:)";
    String out;
    bool inClass = false;
    // (Not on past what a string may be: what is made of it is then refused.)
    for (std::size_t i = 0; i < source.size() && out.size() <= ContextImpl::kMaxStringLength; ++i) {
        const char16_t c = source[i];
        if (c == u'\\' && i + 1 < source.size()) {
            const char16_t e = source[i + 1];
            if (e == u'\n' || e == u'\r' || e == 0x2028 || e == 0x2029)
                continue;  // a line terminator after a backslash: its escape below is the same character
            out.push_back(c);
            out.push_back(source[++i]);
            continue;
        }
        if (c == u'[')
            inClass = true;
        else if (c == u']')
            inClass = false;
        if (c == u'/' && !inClass)
            out += u"\\/";
        else if (c == u'\n')
            out += u"\\n";
        else if (c == u'\r')
            out += u"\\r";
        else if (c == 0x2028)
            out += u"\\u2028";
        else if (c == 0x2029)
            out += u"\\u2029";
        else
            out.push_back(c);
    }
    return out;
}

/// What the property `source` of `d` gives: its own text, or that with some of it escaped in `room`.
StringView shownSource(const RegExpData* d, String& room)
{
    RegExpText& text = *d->text;
    if (!text.asWritten) {
        room = escapeSource(text.source);
        text.asWritten = room == text.source;
        if (!text.asWritten)
            return room;
    }
    return text.source;
}

String flagString(unsigned f)
{
    String out;
    if (f & regex::kHasIndices) out.push_back(u'd');
    if (f & regex::kGlobal) out.push_back(u'g');
    if (f & regex::kIgnoreCase) out.push_back(u'i');
    if (f & regex::kMultiline) out.push_back(u'm');
    if (f & regex::kDotAll) out.push_back(u's');
    if (f & regex::kUnicode) out.push_back(u'u');
    if (f & regex::kUnicodeSets) out.push_back(u'v');
    if (f & regex::kSticky) out.push_back(u'y');
    return out;
}

// ------------------------------------------------------------- the generic path ---
// What the specification does with any object that has `exec`, `flags` and `lastIndex`. A plain RegExp whose prototype
// is as it was made takes the shorter way below.

struct Name
{
    Key key;
    Name(VM& vm, const char* text) : key(vm.internKey(std::string_view(text))) {}
    Name(const Name&) = delete;
    Name& operator=(const Name&) = delete;
    ~Name() { detail::decRef(key); }
};

bool sameValueOf(JSValue a, JSValue b)
{
    if (a.isNumber() && b.isNumber()) {
        const double x = a.asNumber(), y = b.asNumber();
        if (x != x && y != y)
            return true;
        return x == y && std::signbit(x) == std::signbit(y);
    }
    return sameValueZero(a, b);
}

/// IsRegExp: an object with a truthy `Symbol.match`, or else one that is a RegExp. False with `*ok` false on an exception.
bool isRegExpArg(VM& vm, JSValue v, bool* ok)
{
    *ok = true;
    if (!isObject(v))
        return false;
    Handle matcher = Handle::adopt(getProperty(vm, v, vm.atoms.symMatch));
    if (matcher.get().isException()) {
        *ok = false;
        return false;
    }
    if (!matcher.get().isUndefined())
        return toBoolean(matcher.get());
    return dataOf(v) != nullptr;
}

/// The text of `flags` for these flag bits, in the order the getter gives them (the bits are in that order).
String flagLetters(unsigned flags)
{
    String out;
    for (unsigned bit = 0; bit < 8; ++bit)
        if (flags & (1u << bit))
            out.push_back(u"dgimsuvy"[bit]);
    return out;
}

/// Where a recorded property of the RegExp prototype or constructor is now: at the index it had while its owner keeps the shape
/// it had, or, in a dictionary, while the entry at that index is still its key; else found again, and remembered.
JSValue* recordedSlot(VM& vm, VM::RegExpSlot& s)
{
    JSObject* o = s.owner;
    if (o->h.shape == s.shape)
        return o->slotAt(s.index);
    if (s.shape == VM::kNoShape) {
        // Recorded on a dictionary (the prototype is one): its entry, without looking up the shape.
        if (Rare* r = o->rare(); r && r->dict && s.index < r->dict->entries.size() && r->dict->entries[s.index].key == s.key)
            return o->slotAt(s.index);
    }
    Shape* shape = o->shapeOf(vm);
    if (shape->isDictionary()) {
        const Dictionary& d = *o->rare()->dict;
        if (s.index < d.entries.size() && d.entries[s.index].key == s.key)
            return o->slotAt(s.index);
        const std::int32_t i = d.find(s.key);
        if (i < 0)
            return nullptr;
        s.index = std::uint32_t(i);
        return o->slotAt(s.index);
    }
    const std::int32_t i = shape->indexOf(s.key, nullptr);
    if (i < 0)
        return nullptr;
    s.shape = o->h.shape;
    s.index = std::uint32_t(i);
    return o->slotAt(s.index);
}

bool methodsPristine(VM& vm);

/// A literal's RegExp as it was made (the shape says its prototype and its one property), while nothing of
/// `RegExp.prototype` has changed since all of it was found as made: no more to look at.
inline bool asMade(VM& vm, JSValue rx)
{
    if (!isObject(rx))
        return false;
    JSObject* o = asObject(rx);
    return shapeAsMade(vm, o) && o->slotAt(0)->isNumber() && vm.regexpEpoch == vm.globalEpoch;
}

/// Whether `o`, a RegExp, has a writable number for `lastIndex` and no other property of its own that stands before one of
/// `VM::regexpSlots`: what else a program keeps on it no match reads.
bool ownNamesPlain(VM& vm, JSObject* o)
{
    if (o->h.shape != vm.regexpOwnShape) {
        Shape* const own = vm.shapeById(o->h.shape);
        if (own->isDictionary() || !own->count)
            return false;
        if (const Entry first = own->entryAt(0); first.key != vm.atoms.lastIndex || first.attrs != attr::kWritable)
            return false;
        for (std::uint32_t i = 1; i < own->count; ++i)
            for (const VM::RegExpSlot& s : vm.regexpSlots)
                if (s.key == own->entryAt(i).key)
                    return false;
        vm.regexpOwnShape = o->h.shape;
    }
    return o->slotAt(0)->isNumber();
}

/// A plain RegExp made by this engine, with nothing on it or its prototype that a match could notice.
/// As `pristine`, for what reads only `exec` (RegExpExec, `test`): that one original checked, not all.
bool execPristineLong(VM& vm, JSValue rx)
{
    if (!isObject(rx))
        return false;
    JSObject* o = asObject(rx);
    RegExpData* d = dataOf(rx);
    if (!d)
        return false;
    if (o->proto(vm) != vm.protos.regexp)
        return false;
    if (!ownNamesPlain(vm, o))
        return false;
    if (vm.regexpEpoch == vm.globalEpoch)
        return true;
    // All of them as they were made, most often: found once, and watched from then on (`VM::regexpEpoch`).
    if (methodsPristine(vm) && vm.regexpEpoch == vm.globalEpoch)
        return true;
    for (VM::RegExpSlot& s : vm.regexpSlots) {
        if (s.key != vm.atoms.exec || s.owner != vm.protos.regexp)
            continue;
        JSValue* now = recordedSlot(vm, s);
        return now && now->bits == s.value.bits;
    }
    return false;
}

inline bool execPristine(VM& vm, JSValue rx)
{
    return asMade(vm, rx) || execPristineLong(vm, rx);
}

/// Whether the methods and accessors of `RegExp.prototype` and the constructor's are the ones the runtime made.
bool methodsPristine(VM& vm)
{
    if (vm.regexpEpoch == vm.globalEpoch)
        return true;
    const JSObject* owner = nullptr;
    const Dictionary* dict = nullptr;
    for (VM::RegExpSlot& s : vm.regexpSlots) {
        if (s.owner != owner) {
            owner = s.owner;
            Rare* r = s.owner->rare();
            dict = r ? r->dict : nullptr;
        }
        // Where it was the last time, mostly.
        if (dict ? s.index < dict->entries.size() && dict->entries[s.index].key == s.key : s.owner->h.shape == s.shape)
            if (s.owner->slotAt(s.index)->bits == s.value.bits)
                continue;
        JSValue* now = recordedSlot(vm, s);
        if (!now || now->bits != s.value.bits)
            return false;
    }
    JSObject* ctor = asObject(vm.regexpCtor);
    if (vm.watchMethod(vm.protos.regexp, vm.protos.regexp) && vm.watchMethod(ctor, ctor))
        vm.regexpEpoch = vm.globalEpoch;
    return true;
}

/// A shared literal's RegExp is about to reach the program (a replaced `exec` gets it as `this`): no site hands one out
/// again, so the program sees each such object once, as it would a new one.
void unshareLiterals(VM& vm)
{
    for (VM::RegExpLiteral& l : vm.regexpLiterals)
        if (l.shared.bits) {
            release(l.shared);
            l.shared = JSValue::raw(0);
        }
}

/// `rx` is about to be seen by the program.
inline void beforeSeen(VM& vm, JSValue rx)
{
    if (const RegExpData* d = dataOf(rx); d && d->shared)
        unshareLiterals(vm);
}

bool pristineLong(VM& vm, JSValue rx)
{
    if (!isObject(rx))
        return false;
    JSObject* o = asObject(rx);
    RegExpData* d = dataOf(rx);
    if (!d)
        return false;
    if (o->proto(vm) != vm.protos.regexp)
        return false;
    if (!ownNamesPlain(vm, o))
        return false;
    return methodsPristine(vm);
}

inline bool pristine(VM& vm, JSValue rx)
{
    return asMade(vm, rx) || pristineLong(vm, rx);
}

/// `ToLength(rx.lastIndex)`, read as the language does.
bool getLastIndex(VM& vm, JSValue rx, double* out)
{
    Handle v = Handle::adopt(getProperty(vm, rx, vm.atoms.lastIndex));
    if (v.get().isException())
        return false;
    return toLengthOf(vm, v.get(), out);
}

/// The text of `rx.flags`; false with an exception pending.
bool flagsOf(VM& vm, JSValue rx, String* out)
{
    if (pristine(vm, rx)) {
        *out = flagLetters(dataOf(rx)->flags());
        return true;
    }
    Name flags(vm, "flags");
    Handle v = Handle::adopt(getProperty(vm, rx, flags.key));
    if (v.get().isException())
        return false;
    Handle text = Handle::adopt(toStringValue(vm, v.get()));
    if (text.get().isException())
        return false;
    *out = String(asString(text.get())->text());
    return true;
}

/// RegExpExec: `rx.exec(S)`, or the built-in when `rx` has none.
JSValue regExpExec(VM& vm, JSValue rx, JSValue S)
{
    if (execPristine(vm, rx))
        return builtinExec(vm, rx, S);
    Handle fn = Handle::adopt(getProperty(vm, rx, vm.atoms.exec));
    if (fn.get().isException())
        return fn.get();
    if (isFunction(fn.get())) {
        if (fn.get().bits == vm.regexpExec.bits && dataOf(rx))
            return builtinExec(vm, rx, S);
        JSValue r = vm.call(fn.get(), rx, &S, 1);
        if (r.isException())
            return r;
        if (!isObject(r) && !r.isNull()) {
            release(r);
            return typeError(vm, "the result of exec must be an object or null");
        }
        return r;
    }
    if (!dataOf(rx))
        return typeError(vm, "RegExp.prototype.exec requires that 'this' be a RegExp object");
    return builtinExec(vm, rx, S);
}

/// `ToString(result[0])`.
bool matchedText(VM& vm, JSValue result, Handle* out)
{
    Handle first = Handle::adopt(getIndex(vm, result, 0));
    if (first.get().isException())
        return false;
    *out = Handle::adopt(toStringValue(vm, first.get()));
    return !out->get().isException();
}

/// After an empty match of a global search: `rx.lastIndex` moves on by one character.
bool stepPastEmpty(VM& vm, JSValue rx, StringView s, bool unicode)
{
    double at = 0;
    if (!getLastIndex(vm, rx, &at))
        return false;
    const double next = at >= double(s.size()) ? at + 1 : double(advance(s, std::size_t(at), unicode));
    return writeLastIndex(vm, asObject(rx), next);
}

NATIVE(regexpCtor)
{
    UNUSED();
    const JSValue pattern = arg(args, argc, 0), flags = arg(args, argc, 1);
    const bool called = vm.newTarget.isUndefined();
    bool ok = true;
    const bool patternIsRegExp = isRegExpArg(vm, pattern, &ok);
    if (!ok)
        return JSValue::exception();
    if (called && patternIsRegExp && flags.isUndefined()) {
        Name ctorName(vm, "constructor");
        Handle pc = Handle::adopt(getProperty(vm, pattern, ctorName.key));
        if (pc.get().isException())
            return pc.get();
        if (sameValueOf(vm.regexpCtor, pc.get())) {
            retain(pattern);
            return pattern;
        }
    }
    Handle sourceValue, flagValue;
    if (RegExpData* d = dataOf(pattern)) {
        sourceValue = Handle::adopt(makeString(vm, StringView(d->source())));
        flagValue = flags.isUndefined() ? Handle::adopt(makeString(vm, StringView(flagString(d->flags())))) : Handle::retained(flags);
    } else if (patternIsRegExp) {
        Name source(vm, "source");
        sourceValue = Handle::adopt(getProperty(vm, pattern, source.key));
        if (sourceValue.get().isException())
            return sourceValue.get();
        if (flags.isUndefined()) {
            Name flagsName(vm, "flags");
            flagValue = Handle::adopt(getProperty(vm, pattern, flagsName.key));
            if (flagValue.get().isException())
                return flagValue.get();
        } else {
            flagValue = Handle::retained(flags);
        }
    } else {
        sourceValue = Handle::retained(pattern);
        flagValue = Handle::retained(flags);
    }
    JSObject* o = nullptr;
    Handle keep;
    const bool plain = called || sameValueOf(vm.newTarget, vm.regexpCtor);
    if (plain) {
        // (`RegExp.prototype` cannot be replaced: the object is one as a literal makes it.)
    } else if (!isObject(self)) {
        // Another new target (`VM::construct`, `kLateThis`): its `prototype` is read after the source of the pattern is.
        keep = Handle::adopt(lateThis(vm, static_cast<JSFunction*>(asObject(vm.regexpCtor))));
        if (keep.get().isException())
            return JSValue::exception();
        o = asObject(keep.get());
    } else {
        o = asObject(self);
        keep = Handle::retained(self);
    }
    StringView source, flagText;
    if (!sourceValue.get().isUndefined()) {
        sourceValue = Handle::adopt(toStringValue(vm, sourceValue.get()));
        if (sourceValue.get().isException())
            return sourceValue.get();
        source = asString(sourceValue.get())->text();
    }
    if (!flagValue.get().isUndefined()) {
        flagValue = Handle::adopt(toStringValue(vm, flagValue.get()));
        if (flagValue.get().isException())
            return flagValue.get();
        flagText = asString(flagValue.get())->text();
    }
    if (plain)
        return newRegExp(vm, source, flagText);
    if (!initialize(vm, o, source, flagText))
        return JSValue::exception();
    dataOf(keep.get())->legacy = false;
    return keep.take();
}

NATIVE(regexpCompile)
{
    UNUSED();
    if (!dataOf(self))
        return typeError(vm, "RegExp.prototype.compile requires that 'this' be a RegExp object");
    // Only a RegExp made by the RegExp constructor itself may be recompiled: a subclass would lose what it was made as.
    if (!dataOf(self)->legacy || dataOf(self)->realm != std::uint8_t(vm.realmBits >> JSFunction::kRealmShift))
        return typeError(vm, "RegExp.prototype.compile called on an incompatible receiver");
    const JSValue pattern = arg(args, argc, 0), flags = arg(args, argc, 1);
    String source, flagText;
    if (RegExpData* d = dataOf(pattern)) {
        if (!flags.isUndefined())
            return typeError(vm, "flags must be undefined when the pattern is a RegExp");
        source = d->source();
        flagText = flagString(d->flags());
    } else {
        if (!pattern.isUndefined()) {
            JSValue t = toStringValue(vm, pattern);
            if (t.isException())
                return t;
            source = String(asString(t)->text());
            release(t);
        }
        if (!flags.isUndefined()) {
            JSValue t = toStringValue(vm, flags);
            if (t.isException())
                return t;
            flagText = String(asString(t)->text());
            release(t);
        }
    }
    if (!initialize(vm, asObject(self), StringView(source), StringView(flagText)))
        return JSValue::exception();
    dataOf(self)->legacy = true;
    retain(self);
    return self;
}

NATIVE(regexpExec)
{
    UNUSED();
    if (!thisRegExp(vm, self, "exec"))
        return JSValue::exception();
    return builtinExec(vm, self, arg(args, argc, 0));
}

[[gnu::noinline]] bool readTried(VM::TriedText& t, StringView s) noexcept
{
    constexpr std::size_t kLongest = 4096;
    if (s.size() > kLongest || ++t.times * 32 < s.size() + 64)
        return false;
    try {
        if (!t.pairs)
            t.pairs = std::make_shared<regex::TextPairs>();
    } catch (...) {
        return false;
    }
    t.pairs->read(s);
    return t.read = true;
}

/// Whether no match of `program` can be in the text `s` of `input`, by the pairs of units in it. A program that tries many patterns on
/// one text (what browser, what language) finds most of them not there: from the time that as many were tried as the reading costs.
[[gnu::always_inline]] inline bool textLacks(VM& vm, const regex::Program& program, JSValue input, StringView s) noexcept
{
    if (!program.needed.ways)
        return false;
    VM::TriedText& t = vm.tried;
    if (t.text != input.bits || t.length != s.size() || t.collections != vm.collections) {
        t.text = input.bits;  // (an address is another string's only after a collection)
        t.length = std::uint32_t(s.size());
        t.collections = vm.collections;
        t.times = 0;
        t.read = false;
        return false;
    }
    if (BASE_UNLIKELY(!t.read && !readTried(t, s)))
        return false;
    return !program.needed.in(*t.pairs);
}

/// The match itself, for `execDirect` and `execKnown`. `looked`: the first unit at `at` was found to fit.
template <bool TestOnly>
[[gnu::always_inline]] inline std::uint64_t matchDirect(VM& vm, JSValue re, const RegExpData* d, const regex::Program* program,
                                                       JSValue* lastIndex, JSValue input, StringView s, std::uint32_t at, bool useIndex, bool looked) noexcept
{
    regex::Matcher& matcher = *scratchNow;
    const int found = at > s.size() || (!useIndex && textLacks(vm, *program, input, s)) ? 0 : looked ? jit::regexRunAt(*program, s, at, matcher) : jit::regexRun(*program, s, at, matcher);
    if (found <= 0) {
        if (BASE_UNLIKELY(found < 0))
            return 0;
        if (useIndex)
            *lastIndex = JSValue::int32(0);
        return TestOnly ? JSValue::boolean(false).bits : JSValue::null().bits;
    }
    const std::int32_t* const bounds = matcher.registers.data();
    if (useIndex)
        *lastIndex = JSValue::int32(bounds[1]);
    noteLegacyLate(vm, d, re, input, at);
    if (TestOnly)
        return JSValue::boolean(true).bits;
    try {
        return matchArrayPlain<true>(vm, *d->text, input, s, bounds).bits;
    } catch (...) {
        if (useIndex)
            *lastIndex = JSValue::int32(std::int32_t(at));  // (no memory: the native does it all again, and throws)
        return 0;
    }
}

/// `re.exec(s)`, `s.match(re)` or (`TestOnly`) `re.test(s)` of a RegExp as a literal makes it and a string, once the pattern
/// has a native matcher: the steps of `builtinExec` with nothing between them. 0: not that case.
/// `Match`: for `match`, whose steps are other ones with the flag g.
template <bool TestOnly, bool Match = false>
[[gnu::always_inline]] inline std::uint64_t execDirect(VM& vm, JSValue re, JSValue input) noexcept
{
    if (BASE_UNLIKELY(!isObject(re) || !isString(input)))
        return 0;
    JSObject* const o = asObject(re);
    if (BASE_UNLIKELY(!shapeAsMade(vm, o) || !scratchNow))
        return 0;
    // (Its state is right after its slots in place, `embeddedState` without the class tests.)
    const RegExpData* const d = reinterpret_cast<RegExpData*>(reinterpret_cast<char*>(o) + JSObject::bytesFor(o->h.aux));
    const regex::Program* const program = TestOnly ? d->text->program.get() : d->text->plain;
    JSValue* const lastIndex = o->slotAt(0);
    const unsigned flags = d->flags();
    if (BASE_UNLIKELY(!program || !lastIndex->isInt32() || (Match && (flags & regex::kGlobal))))
        return 0;
    const bool useIndex = (flags & (regex::kGlobal | regex::kSticky)) != 0;
    StringCell* const text = asString(input);
    if (BASE_UNLIKELY(text->bits & StringCell::kOutOfLine)) {
        try {
            (void)text->text();
        } catch (...) {
            return 0;
        }
    }
    const StringView s = text->text();
    const std::uint32_t at = useIndex ? std::uint32_t(std::max(lastIndex->asInt32(), 0)) : 0;
    return matchDirect<TestOnly>(vm, re, d, program, lastIndex, input, s, at, useIndex, false);
}

/// `execDirect` when compiled code has made its checks (`GraphEmit::refuses`): a RegExp as a literal makes it, with an int32
/// in `lastIndex` and a program that is `plain`, and a string whose units are there.
template <bool TestOnly>
[[gnu::always_inline]] inline std::uint64_t execKnown(VM& vm, JSValue re, JSValue input) noexcept
{
    if (BASE_UNLIKELY(!scratchNow))
        return 0;
    JSObject* const o = asObject(re);
    const auto* const d = reinterpret_cast<const RegExpData*>(reinterpret_cast<char*>(o) + JSObject::bytesFor(kRegExpSlots));
    JSValue* const lastIndex = o->inl();
    const RegExpText* const t = d->text;
    const std::uint32_t at = t->moves ? std::uint32_t(std::max(lastIndex->asInt32(), 0)) : 0;
    return matchDirect<TestOnly>(vm, re, d, t->plain, lastIndex, input, asString(input)->text(), at, t->moves, true);
}

/// `re.test(s)` of a RegExp made by a literal (its shape as made, `exec` the original) and a string, as in `builtinExec`:
/// the steps of `builtinTest` in line. 1 or 0 for its answer, -1 when it is not that case.
int regexpTestQuick(VM& vm, JSValue self, JSValue str)
{
    if (vm.regexpEpoch != vm.globalEpoch)
        return -1;
    if (const std::uint64_t quick = execDirect<true>(vm, self, str); BASE_LIKELY(quick))
        return quick == JSValue::boolean(true).bits;
    if (!isObject(self) || !isString(str))
        return -1;
    JSObject* const o = asObject(self);
    if (BASE_UNLIKELY(!shapeAsMade(vm, o) || !o->slotAt(0)->isInt32()))
        return -1;
    // (A RegExp cell: its state right after its slots in place, `embeddedState` without the class tests.)
    const RegExpData* const d = reinterpret_cast<RegExpData*>(reinterpret_cast<char*>(o) + JSObject::bytesFor(o->h.aux));
    const regex::Program& program = d->program();
    JSValue* const lastIndex = o->slotAt(0);
    const bool useIndex = (d->flags() & (regex::kGlobal | regex::kSticky)) != 0;
    const StringView s = asString(str)->text();
    const std::int32_t last = useIndex && lastIndex->asInt32() > 0 ? lastIndex->asInt32() : 0;
    regex::Matcher& matcher = scratch();
    if (std::size_t(last) > s.size() || !execProgram(vm, program, s, std::size_t(last), matcher)) {
        if (useIndex)
            *lastIndex = JSValue::int32(0);
        return 0;
    }
    if (useIndex)
        *lastIndex = JSValue::int32(matcher.registers[1]);
    noteLegacyBounds(vm, d, str, matcher.registers.data(), program.groups);
    return 1;
}

extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmRegexpExec(VM* vm, const JSValue* thisAndArgs, std::uint32_t argc) noexcept
{
    return argc ? execDirect<false>(*vm, thisAndArgs[0], thisAndArgs[1]) : 0;
}

extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmRegexpTest(VM* vm, const JSValue* thisAndArgs, std::uint32_t argc) noexcept
{
    return argc && vm->regexpEpoch == vm->globalEpoch ? execDirect<true>(*vm, thisAndArgs[0], thisAndArgs[1]) : 0;
}

extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmStringMatch(VM* vm, const JSValue* thisAndArgs, std::uint32_t argc) noexcept
{
    return argc && vm->regexpEpoch == vm->globalEpoch ? execDirect<false, true>(*vm, thisAndArgs[1], thisAndArgs[0]) : 0;
}

NATIVE(regexpTest)
{
    UNUSED();
    if (!isObject(self))
        return typeError(vm, "RegExp.prototype.test requires that 'this' be an Object");
    if (argc) {
        // The usual call, while `exec` is the original.
        if (const int quick = bi::regexpTestQuick(vm, self, args[0]); BASE_LIKELY(quick >= 0))
            return JSValue::boolean(quick != 0);
    }
    Handle text = Handle::adopt(toStringValue(vm, arg(args, argc, 0)));
    if (text.get().isException())
        return JSValue::exception();
    if (execPristine(vm, self)) {
        const int hit = builtinTest(vm, self, text.get());
        return hit < 0 ? JSValue::exception() : JSValue::boolean(hit != 0);
    }
    beforeSeen(vm, self);
    JSValue r = regExpExec(vm, self, text.get());
    if (r.isException())
        return r;
    const bool hit = !r.isNull();
    release(r);
    return JSValue::boolean(hit);
}

NATIVE(regexpToString)
{
    UNUSED();
    if (!isObject(self))
        return typeError(vm, "RegExp.prototype.toString requires that 'this' be an Object");
    Name source(vm, "source"), flags(vm, "flags");
    Handle src = Handle::adopt(getProperty(vm, self, source.key));
    if (src.get().isException())
        return src.get();
    Handle srcText = Handle::adopt(toStringValue(vm, src.get()));
    if (srcText.get().isException())
        return srcText.get();
    if (pristine(vm, self)) {
        const StringView pattern = asString(srcText.get())->text();
        String text;
        text.reserve(pattern.size() + 16);
        return makeString(vm, StringView(text.append(1, u'/').append(pattern).append(1, u'/').append(flagLetters(dataOf(self)->flags()))));
    }
    Handle fl = Handle::adopt(getProperty(vm, self, flags.key));
    if (fl.get().isException())
        return fl.get();
    Handle flText = Handle::adopt(toStringValue(vm, fl.get()));
    if (flText.get().isException())
        return flText.get();
    return makeString(vm, StringView(u"/" + String(asString(srcText.get())->text()) + u"/" + String(asString(flText.get())->text())));
}

constexpr std::intptr_t kFlagsGetter = 1 << 20;

NATIVE(regexpFlagGetter)
{
    UNUSED();
    const std::intptr_t which = reinterpret_cast<std::intptr_t>(data);  // 0 source, kFlagsGetter flags, else the bit
    if (!isObject(self))
        return typeError(vm, "RegExp.prototype getter requires that 'this' be an Object");
    if (which == kFlagsGetter) {
        if (pristine(vm, self))
            return makeString(vm, StringView(flagLetters(dataOf(self)->flags())));
        // Read through the flag properties, so a subclass or an object of its own is heard.
        struct Flag
        {
            const char* name;
            char16_t letter;
        };
        String out;
        for (const Flag& f : {Flag{"hasIndices", u'd'}, Flag{"global", u'g'}, Flag{"ignoreCase", u'i'}, Flag{"multiline", u'm'},
                              Flag{"dotAll", u's'}, Flag{"unicode", u'u'}, Flag{"unicodeSets", u'v'}, Flag{"sticky", u'y'}}) {
            Name key(vm, f.name);
            Handle v = Handle::adopt(getProperty(vm, self, key.key));
            if (v.get().isException())
                return v.get();
            if (toBoolean(v.get()))
                out.push_back(f.letter);
        }
        return makeBuilt(vm, out);
    }
    RegExpData* d = dataOf(self);
    String room;
    if (!d) {
        if (asObject(self) == vm.protos.regexp)
            return which == 0 ? makeString(vm, std::string_view("(?:)")) : JSValue::undefined();
        return typeError(vm, "RegExp.prototype getter requires that 'this' be a RegExp object");
    }
    if (which == 0)
        return makeString(vm, shownSource(d, room));
    return JSValue::boolean((d->flags() & unsigned(which)) != 0);
}

// ----------------------------------------------------------------- replace ---

/// GetSubstitution: `$1`, `$<name>`, `$&` and the rest.
void expand(String& out, StringView templ, StringView s, const std::int32_t* bounds, std::size_t groups, RegExpData* d)
{
    for (std::size_t i = 0; i < templ.size(); ++i) {
        const char16_t c = templ[i];
        if (c != u'$' || i + 1 >= templ.size()) {
            out.push_back(c);
            continue;
        }
        if (out.size() > ContextImpl::kMaxStringLength)
            return;  // too long for a string already: the caller throws
        const char16_t n = templ[i + 1];
        if (n == u'$') {
            out.push_back(u'$');
            ++i;
        } else if (n == u'&') {
            out += s.substr(std::size_t(bounds[0]), std::size_t(bounds[1] - bounds[0]));
            ++i;
        } else if (n == u'`') {
            out += s.substr(0, std::size_t(bounds[0]));
            ++i;
        } else if (n == u'\'') {
            out += s.substr(std::size_t(bounds[1]));
            ++i;
        } else if (n >= u'0' && n <= u'9') {
            std::size_t g = n - u'0';
            std::size_t used = 1;
            if (i + 2 < templ.size() && templ[i + 2] >= u'0' && templ[i + 2] <= u'9') {
                const std::size_t two = g * 10 + (templ[i + 2] - u'0');
                if (two >= 1 && two < groups) {
                    g = two;
                    used = 2;
                }
            }
            if (g >= 1 && g < groups) {
                if (bounds[2 * g] >= 0)
                    out += s.substr(std::size_t(bounds[2 * g]), std::size_t(bounds[2 * g + 1] - bounds[2 * g]));
                i += used;
            } else {
                out.push_back(c);
            }
        } else if (n == u'<' && d && !d->program().names.empty()) {
            const std::size_t close = templ.find(u'>', i + 2);
            if (close == StringView::npos) {
                out.push_back(c);
                continue;
            }
            const StringView name = templ.substr(i + 2, close - i - 2);
            for (const regex::NamedGroup& ng : d->program().names)
                if (StringView(ng.name) == name)
                    for (std::uint32_t g : ng.groups)
                        if (bounds[2 * g] >= 0) {
                            out += s.substr(std::size_t(bounds[2 * g]), std::size_t(bounds[2 * g + 1] - bounds[2 * g]));
                            break;
                        }
            i = close;
        } else {
            out.push_back(c);
        }
    }
}

/// GetSubstitution over captures that are values: what the generic path has instead of match bounds.
bool substitute(VM& vm, String& out, StringView matched, StringView s, std::size_t position, const Vec<Handle>& captures,
                JSValue named, StringView templ)
{
    const std::size_t m = captures.size();
    const std::size_t tail = std::min(position + matched.size(), s.size());
    for (std::size_t i = 0; i < templ.size(); ++i) {
        const char16_t c = templ[i];
        if (c != u'$' || i + 1 >= templ.size()) {
            out.push_back(c);
            continue;
        }
        if (out.size() > ContextImpl::kMaxStringLength)
            return true;  // too long for a string already: the caller throws
        const char16_t n = templ[i + 1];
        if (n == u'$') {
            out.push_back(u'$');
            ++i;
        } else if (n == u'&') {
            out += matched;
            ++i;
        } else if (n == u'`') {
            out += s.substr(0, std::min(position, s.size()));
            ++i;
        } else if (n == u'\'') {
            out += s.substr(tail);
            ++i;
        } else if (n >= u'0' && n <= u'9') {
            const bool two = i + 2 < templ.size() && templ[i + 2] >= u'0' && templ[i + 2] <= u'9';
            std::size_t index = two ? std::size_t(n - u'0') * 10 + (templ[i + 2] - u'0') : std::size_t(n - u'0');
            std::size_t digits = two ? 2 : 1;
            if (two && index > m) {
                digits = 1;
                index = std::size_t(n - u'0');
            }
            if (index >= 1 && index <= m) {
                const JSValue cap = captures[index - 1].get();
                if (isString(cap))
                    out += asString(cap)->text();
                i += digits;
            } else {
                out.push_back(c);
            }
        } else if (n == u'<') {
            const std::size_t close = named.isUndefined() ? StringView::npos : templ.find(u'>', i + 2);
            if (close == StringView::npos) {
                out.push_back(c);
                continue;
            }
            Key key = vm.internKey(templ.substr(i + 2, close - i - 2));
            Handle v = Handle::adopt(getProperty(vm, named, key));
            detail::decRef(key);
            if (v.get().isException())
                return false;
            if (!v.get().isUndefined()) {
                Handle text = Handle::adopt(toStringValue(vm, v.get()));
                if (text.get().isException())
                    return false;
                out += asString(text.get())->text();
            }
            i = close;
        } else {
            out.push_back(c);
        }
    }
    return true;
}

template <bool Counts = false>
JSValue globalMatch(VM& vm, JSValue re, JSValue text);

/// Symbol.replace for a plain RegExp: the matches first, then what replaces them.
JSValue fastReplace(VM& vm, JSValue self, RegExpData* d, JSValue textValue, JSValue replacement, bool functional, JSValue templValue)
{
    JSObject* o = asObject(self);
    StringView s = asString(textValue)->text();
    const bool global = (d->flags() & regex::kGlobal) != 0, sticky = (d->flags() & regex::kSticky) != 0;
    const bool unicode = (d->flags() & (regex::kUnicode | regex::kUnicodeSets)) != 0;
    std::size_t at = 0;
    if (global) {
        if (!writeLastIndex(vm, o, 0))
            return JSValue::exception();
    } else if (sticky) {
        double last = 0;
        if (!readLastIndex(vm, o, &last))
            return JSValue::exception();
        at = last > double(s.size()) ? s.size() + 1 : std::size_t(last);
    }
    if (!functional && global && asString(templValue)->text().find(u'$') == StringView::npos) {
        // The same text for every match: written as the matches are found.
        // The places first, then the text written once into a string of the length they give.
        const StringView with = asString(templValue)->text();
        struct Span
        {
            std::uint32_t from, to;
        };
        constexpr std::size_t kFew = 16;
        Span few[kFew];
        Vec<Span> more;
        std::size_t count = 0, total = s.size();
        Bounds lastMatch;
        regex::Matcher& matcher = scratch();
        const std::size_t groups = d->program().groups;
        while (at <= s.size() && execNext(vm, d->program(), s, at, matcher)) {
            const std::size_t ms = std::size_t(matcher.registers[0]), me = std::size_t(matcher.registers[1]);
            lastMatch.assign(matcher.registers.data(), 2 * groups);
            if (count < kFew) {
                few[count] = Span{std::uint32_t(ms), std::uint32_t(me)};
            } else {
                if (count == kFew)
                    more.assign(few, few + kFew);
                more.push_back(Span{std::uint32_t(ms), std::uint32_t(me)});
            }
            ++count;
            total = total - (me - ms) + with.size();
            at = me == ms ? advance(s, me, unicode) : me;
        }
        // (`lastIndex` is 0 since the start: nothing of the program ran.)
        if (!count) {
            retain(textValue);
            return textValue;
        }
        noteLegacyBounds(vm, d, textValue, lastMatch.data(), groups);
        if (total > ContextImpl::kMaxStringLength)
            return vm.throwError(ErrorCode::RangeError, "Invalid string length");
        Char small[ContextImpl::kInternedLength];
        StringCell* cell = total > std::size(small) ? vm.ctx.newStringUnset(total) : nullptr;
        Char* out = cell ? cell->mutableChars() : small;
        const Span* spans = count <= kFew ? few : more.data();
        std::size_t copied = 0;
        for (std::size_t i = 0; i < count; ++i) {
            std::memcpy(out, s.data() + copied, (spans[i].from - copied) * sizeof(Char));
            out += spans[i].from - copied;
            if (with.size() == 1)
                *out = with[0];
            else
                std::memcpy(out, with.data(), with.size() * sizeof(Char));
            out += with.size();
            copied = spans[i].to;
        }
        std::memcpy(out, s.data() + copied, (s.size() - copied) * sizeof(Char));
        return cell ? fromValue(vm, detail::Access::adopt(Type::String, asCell(cell))) : makeString(vm, StringView(small, total));
    }
    // The bounds of every match, one match after another: a few of them without an allocation.
    const std::size_t groups = d->program().groups, width = 2 * groups;
    constexpr std::size_t kFew = 40;
    std::int32_t few[kFew];
    Vec<std::int32_t> more;
    std::size_t count = 0;
    regex::Matcher& matcher = scratch();
    for (;;) {
        if (at > s.size() || !execNext(vm, d->program(), s, at, matcher)) {
            if ((sticky || global) && !writeLastIndex(vm, o, 0))
                return JSValue::exception();
            break;
        }
        const std::int32_t* const found = matcher.registers.data();
        const std::size_t ms = std::size_t(found[0]), me = std::size_t(found[1]);
        if (more.empty() && (count + 1) * width <= kFew) {
            std::copy(found, found + width, few + count * width);
        } else {
            if (more.empty())
                more.assign(few, few + count * width);
            more.insert(more.end(), found, found + width);
        }
        ++count;
        if (!global) {
            if (sticky && !writeLastIndex(vm, o, double(me)))
                return JSValue::exception();
            break;
        }
        at = me == ms ? advance(s, me, unicode) : me;
    }
    if (!count) {
        retain(textValue);
        return textValue;
    }
    const std::int32_t* const all = more.empty() ? few : more.data();
    noteLegacyBounds(vm, d, textValue, all + (count - 1) * width, groups);
    String out;
    out.reserve(s.size());
    std::size_t copied = 0;
    const VM::RepeatedCall call = vm.prepareCall(functional ? replacement : JSValue::undefined(), JSValue::undefined());
    const bool named = !d->program().names.empty();
    // The arguments of the function: the groups, the place, the text, and the named groups when there are any.
    constexpr std::size_t kFewArgs = 8;
    Handle fewHeld[kFewArgs];
    JSValue fewRaw[kFewArgs];
    Vec<Handle> moreHeld;
    Vec<JSValue> moreRaw;
    const std::size_t argCount = groups + 2 + (named ? 1 : 0);
    if (functional && argCount > kFewArgs) {
        moreHeld.resize(argCount);
        moreRaw.resize(argCount);
    }
    Handle* const callArgs = argCount > kFewArgs ? moreHeld.data() : fewHeld;
    JSValue* const raw = argCount > kFewArgs ? moreRaw.data() : fewRaw;
    for (std::size_t i = 0; i < count; ++i) {
        const std::int32_t* const bounds = all + i * width;
        const std::size_t ms = std::size_t(bounds[0]), me = std::size_t(bounds[1]);
        if (ms < copied)
            continue;
        out += s.substr(copied, ms - copied);
        if (functional) {
            for (std::size_t g = 0; g < groups; ++g) {
                callArgs[g] = Handle::adopt(bounds[2 * g] < 0 ? JSValue::undefined()
                                                              : partOf(vm, textValue, s, std::size_t(bounds[2 * g]),
                                                                       std::size_t(bounds[2 * g + 1] - bounds[2 * g])));
                raw[g] = callArgs[g].get();
            }
            raw[groups] = JSValue::int32(std::int32_t(ms));
            raw[groups + 1] = textValue;
            if (named) {
                Match m;
                m.bounds.assign(bounds, width);
                callArgs[groups] = Handle::adopt(namedGroupsObject(vm, d, textValue, s, m));
                raw[groups + 2] = callArgs[groups].get();
            }
            JSValue r = vm.callRepeated(call, raw, std::uint32_t(argCount));
            if (r.isException())
                return r;
            JSValue rs = toStringValue(vm, r);
            release(r);
            if (rs.isException())
                return rs;
            out += asString(rs)->text();
            release(rs);
        } else {
            expand(out, asString(templValue)->text(), s, bounds, groups, d);
        }
        if (out.size() > ContextImpl::kMaxStringLength)
            return vm.throwError(ErrorCode::RangeError, "Invalid string length");
        copied = me;
    }
    if (copied < s.size())
        out += s.substr(copied);
    return makeBuilt(vm, out);
}

/// The rest of `replaceMade` for a text `s` where a first match was just found, and one, `w`, with no `$`; `*where` gets where
/// the last match began to look. 0: a match failed, with nothing done that a second try would not do.
[[gnu::noinline]] std::uint64_t replaceFound(VM& vm, JSValue re, const RegExpData* d, const regex::Program* program, JSValue input, StringView s,
                                             StringView w, std::uint32_t* where)
{
    regex::Matcher& matcher = *scratchNow;
    const unsigned flags = d->flags();
    const bool global = flags & regex::kGlobal;
    int found = 1;
    const auto same = [&] {
        return input.bits;
    };
    // What stays: the pieces between the matches. Each is noted, then all are written at once.
    struct Piece
    {
        std::uint32_t from, size;
    };
    constexpr std::size_t kFew = 24;
    Piece few[kFew];
    Vec<Piece> more;
    std::uint32_t at = 0, lastAt = 0;  // (where the match to look for, and the last one found, began to look)
    std::size_t count = 0, kept = 0, stays = 0;  // (`stays`: the pieces that have something)
    std::uint32_t from = 0;
    const auto note = [&](std::uint32_t to) {
        const Piece piece{from, to - from};
        if (count == kFew && more.empty())
            more.assign(few, few + kFew);
        if (count < kFew)
            few[count] = piece;
        else
            more.push_back(piece);
        ++count;
        kept += piece.size;
        stays += piece.size != 0;
    };
    do {
        lastAt = at;
        const std::uint32_t begin = std::uint32_t(matcher.registers[0]);
        note(begin);
        from = std::uint32_t(matcher.registers[1]);
        if (!global)
            break;
        at = begin == from ? std::uint32_t(advance(s, from, flags & (regex::kUnicode | regex::kUnicodeSets))) : from;
        found = at > s.size() ? 0 : jit::regexRun(*program, s, at, matcher);
        if (found < 0)
            return 0;
    } while (found);
    *where = lastAt;
    noteLegacyLate(vm, d, re, input, lastAt);
    note(std::uint32_t(s.size()));
    if (w.empty()) {
        if (kept == s.size())
            return same();
        if (stays <= 1) {
            // One piece is left (a trimmed text), or none.
            const Piece* const all = more.empty() ? few : more.data();
            std::size_t k = 0;
            while (k + 1 < count && !all[k].size)
                ++k;
            return directResult(vm, partOf(vm, input, s, all[k].from, all[k].size));
        }
    }
    const std::size_t total = kept + (count - 1) * w.size();
    if (total > ContextImpl::kMaxStringLength)
        return 0;
    Char small[ContextImpl::kInternedLength];
    StringCell* const cell = total > std::size(small) ? vm.ctx.newStringUnset(total) : nullptr;
    Char* to = cell ? cell->mutableChars() : small;
    const Piece* const all = more.empty() ? few : more.data();
    for (std::size_t k = 0; k < count; ++k) {
        if (k) {
            copyUnits(to, w.data(), w.size());
            to += w.size();
        }
        copyUnits(to, s.data() + all[k].from, all[k].size);
        to += all[k].size;
    }
    return directResult(vm, cell ? JSValue::cell(cell) : textOnce(vm, StringView(small, total)));
}

/// `input.replace(re, with)` of a RegExp that is `asMade` and two strings: 0 when that failed. `hot`: a call of optimized code.
std::uint64_t replaceMade(VM& vm, JSValue re, JSValue input, JSValue with, bool hot)
{
    JSObject* const o = asObject(re);
    const RegExpData* const d = reinterpret_cast<RegExpData*>(reinterpret_cast<char*>(o) + JSObject::bytesFor(o->h.aux));
    const unsigned flags = d->flags();
    if (hot && !vm.replaceHits)
        vm.replaceHits = std::make_unique<VM::ReplaceHit[]>(VM::kReplaceHits);
    constexpr std::size_t kWays = VM::ReplaceHit::kWays;
    VM::ReplaceHit* hit = nullptr;
    if (vm.replaceHits) {
        const std::uint64_t key = (input.bits ^ d->text->id << 13 ^ with.bits << 27) * base::kGoldenRatio64;
        // (The many short texts do not push out the long ones, which are what costs.)
        const bool longText = asString(input)->text().size() >= VM::ReplaceHit::kLong;
        VM::ReplaceHit* const set = &vm.replaceHits[(longText ? VM::kReplaceHits / 2 : 0) + (key >> 55) * kWays];
        hit = std::find_if(set, set + kWays, [&](const VM::ReplaceHit& h) { return h.text == input.bits && h.re == d->text->id && h.with == with.bits; });
        if (hit != set + kWays) {
            if (flags & regex::kGlobal)
                *o->slotAt(0) = JSValue::int32(0);
            if (hit->at != VM::ReplaceHit::kNoMatch)
                noteLegacyLate(vm, d, re, input, hit->at);
            hit->again = true;
            return directResult(vm, JSValue::raw(hit->result));
        }
        // A free place, or one of them in turn.
        hit = std::find_if(set, set + kWays, [](const VM::ReplaceHit& h) { return !h.text; });
        if (hit == set + kWays)
            hit = set + (vm.replaceTurn++ & (kWays - 1));
    }
    const regex::Program* const program = d->text->program.get();
    if (BASE_LIKELY(program && scratchNow && !(flags & regex::kSticky))) {
        const StringView s = asString(input)->text(), w = asString(with)->text();
        int found = jit::regexRun(*program, s, 0, *scratchNow);
        // (A match before this one needed more stack, and the frame is to be made again: what is found is still to be kept.)
        if (found < 0 && program->native.load(std::memory_order_acquire))
            found = execProgram(vm, *program, s, 0, *scratchNow);
        if (found == 0 || (found > 0 && w.find(u'$') == StringView::npos)) {
            if (flags & regex::kGlobal)
                *o->slotAt(0) = JSValue::int32(0);
            std::uint32_t at = VM::ReplaceHit::kNoMatch;
            const std::uint64_t result = found ? replaceFound(vm, re, d, program, input, s, w, &at) : directResult(vm, input);
            if (result) {
                // (Making the result may have emptied the table; it is never made anew.)
                if (hit)
                    *hit = {input.bits, d->text->id, with.bits, result, at};
                return result;
            }
        }
    }
    const JSValue r = fastReplace(vm, re, dataOf(re), input, with, false, with);
    if (!r.isException())
        return directResult(vm, r);
    vm.clearException();  // (too long a text: the native throws it)
    return 0;
}

/// `s.replace(re, text)` of strings and a RegExp as a literal makes it.
extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmStringReplace(VM* vm, const JSValue* thisAndArgs, std::uint32_t argc) noexcept
{
    if (argc != 2 || !isString(thisAndArgs[0]) || !isString(thisAndArgs[2]))
        return 0;
    try {
        if (isString(thisAndArgs[1])) {
            // The first place that has a text, by one with no `$`.
            const StringView s = asString(thisAndArgs[0])->text(), sub = asString(thisAndArgs[1])->text(),
                             with = asString(thisAndArgs[2])->text();
            const std::size_t at = findUnits(s, sub, 0);
            if (at == StringView::npos) {
                return thisAndArgs[0].bits;
            }
            const std::size_t rest = at + sub.size(), total = s.size() - sub.size() + with.size();
            if (total > ContextImpl::kMaxStringLength || with.find(u'$') != StringView::npos)
                return 0;
            StringCell* const cell = vm->ctx.newStringUnset(total);
            Char* const to = cell->mutableChars();
            std::memcpy(to, s.data(), at * sizeof(Char));
            std::memcpy(to + at, with.data(), with.size() * sizeof(Char));
            std::memcpy(to + at + with.size(), s.data() + rest, (s.size() - rest) * sizeof(Char));
            return directResult(*vm, JSValue::cell(cell));
        }
        if (!asMade(*vm, thisAndArgs[1]))
            return 0;
        return replaceMade(*vm, thisAndArgs[1], thisAndArgs[0], thisAndArgs[2], false);
    } catch (...) {
    }
    return 0;
}

/// `f`, whose result compiled code gets in a register (`WholeCall`).
template <class F>
inline std::uint64_t wholeCall(VM* vm, F&& f) noexcept
{
    try {
        const JSValue r = f();
        if (!r.isException())
            return r.bits;
        vm->clearException();  // (no memory: the native does it again, and throws)
    } catch (...) {
    }
    return 0;
}

/// Whether `rx` is a RegExp as a literal makes it, and a match of it, by whichever method, runs nothing of the program.
inline bool quietRegExp(VM& vm, JSValue rx)
{
    return asMade(vm, rx) || (isObject(rx) && shapeAsMade(vm, asObject(rx)) && methodsPristine(vm) && asMade(vm, rx));
}

SCRIPT_JIT_ABI std::uint64_t wholeExec(VM* vm, std::uint64_t re, std::uint64_t s, std::uint64_t known) noexcept
{
    const JSValue rx = JSValue::raw(re), text = JSValue::raw(s);
    if (BASE_LIKELY(known))
        if (const std::uint64_t quick = execKnown<false>(*vm, rx, text); BASE_LIKELY(quick))
            return quick;
    if (const std::uint64_t quick = execDirect<false>(*vm, rx, text); BASE_LIKELY(quick))
        return quick;
    if (!isObject(rx) || !isString(text) || !shapeAsMade(*vm, asObject(rx)) || !asObject(rx)->slotAt(0)->isNumber())
        return 0;
    return wholeCall(vm, [&] { return builtinExec(*vm, rx, text); });
}

SCRIPT_JIT_ABI std::uint64_t wholeTest(VM* vm, std::uint64_t re, std::uint64_t s, std::uint64_t known) noexcept
{
    if (BASE_LIKELY(known))
        if (const std::uint64_t quick = execKnown<true>(*vm, JSValue::raw(re), JSValue::raw(s)); BASE_LIKELY(quick))
            return quick;
    if (!methodsPristine(*vm))
        return 0;
    try {
        const int r = bi::regexpTestQuick(*vm, JSValue::raw(re), JSValue::raw(s));
        return r < 0 ? 0 : JSValue::boolean(r != 0).bits;
    } catch (...) {
        return 0;
    }
}

SCRIPT_JIT_ABI std::uint64_t wholeMatch(VM* vm, std::uint64_t s, std::uint64_t re, std::uint64_t known) noexcept
{
    const JSValue rx = JSValue::raw(re), text = JSValue::raw(s);
    if (known)
        if (const std::uint64_t quick = execKnown<false>(*vm, rx, text); BASE_LIKELY(quick))
            return quick;
    if (BASE_UNLIKELY(!quietRegExp(*vm, rx) || !isString(text)))
        return 0;
    if (const std::uint64_t quick = execDirect<false, true>(*vm, rx, text); BASE_LIKELY(quick))
        return quick;
    return wholeCall(vm, [&] { return dataOf(rx)->flags() & regex::kGlobal ? globalMatch(*vm, rx, text) : builtinExec(*vm, rx, text); });
}

/// How many matches `wholeMatch` would list, of a RegExp with `g`.
SCRIPT_JIT_ABI std::uint64_t wholeCount(VM* vm, std::uint64_t s, std::uint64_t re, std::uint64_t) noexcept
{
    const JSValue rx = JSValue::raw(re), text = JSValue::raw(s);
    if (BASE_UNLIKELY(!quietRegExp(*vm, rx) || !isString(text)))
        return 0;
    return wholeCall(vm, [&] { return globalMatch<true>(*vm, rx, text); });
}

SCRIPT_JIT_ABI std::uint64_t wholeReplace(VM* vm, std::uint64_t s, std::uint64_t what, std::uint64_t with) noexcept
{
    const JSValue args[3] = {JSValue::raw(s), JSValue::raw(what), JSValue::raw(with)};
    if (!isString(args[1])) {
        if (BASE_UNLIKELY(!quietRegExp(*vm, args[1]) || !isString(args[0]) || !isString(args[2])))
            return 0;
        try {
            return replaceMade(*vm, args[1], args[0], args[2], true);
        } catch (...) {
            return 0;
        }
    }
    return scriptVmStringReplace(vm, args, 2);
}

JSValue genericReplace(VM& vm, JSValue rx, JSValue S, JSValue replaceValue, bool functional, JSValue templValue)
{
    StringView s = asString(S)->text();
    String flags;
    if (!flagsOf(vm, rx, &flags))
        return JSValue::exception();
    const bool global = flags.find(u'g') != String::npos;
    const bool unicode = flags.find(u'u') != String::npos || flags.find(u'v') != String::npos;
    if (global && !writeLastIndex(vm, asObject(rx), 0))
        return JSValue::exception();
    Vec<Handle> results;
    for (;;) {
        JSValue r = regExpExec(vm, rx, S);
        if (r.isException())
            return r;
        if (r.isNull())
            break;
        results.push_back(Handle::adopt(r));
        if (!global)
            break;
        Handle matched;
        if (!matchedText(vm, r, &matched))
            return JSValue::exception();
        if (asString(matched.get())->length == 0 && !stepPastEmpty(vm, rx, s, unicode))
            return JSValue::exception();
    }
    Name lengthName(vm, "length"), indexName(vm, "index"), groupsName(vm, "groups");
    String out;
    std::size_t next = 0;
    for (const Handle& rh : results) {
        const JSValue result = rh.get();
        Handle lengthValue = Handle::adopt(getProperty(vm, result, lengthName.key));
        if (lengthValue.get().isException())
            return lengthValue.get();
        double resultLength = 0;
        if (!toLengthOf(vm, lengthValue.get(), &resultLength))
            return JSValue::exception();
        const double nCaptures = std::max(resultLength - 1, 0.0);
        Handle matched;
        if (!matchedText(vm, result, &matched))
            return JSValue::exception();
        const StringView matchedView = asString(matched.get())->text();
        Handle indexValue = Handle::adopt(getProperty(vm, result, indexName.key));
        if (indexValue.get().isException())
            return indexValue.get();
        double position = 0;
        if (!toNumber(vm, indexValue.get(), &position))
            return JSValue::exception();
        position = position != position ? 0 : std::trunc(position);
        position = std::max(0.0, std::min(position, double(s.size())));
        Vec<Handle> captures;
        for (double n = 1; n <= nCaptures; ++n) {
            Handle cap = Handle::adopt(getIndex(vm, result, std::uint32_t(n)));
            if (cap.get().isException())
                return cap.get();
            if (!cap.get().isUndefined()) {
                cap = Handle::adopt(toStringValue(vm, cap.get()));
                if (cap.get().isException())
                    return cap.get();
            }
            captures.push_back(std::move(cap));
        }
        Handle named = Handle::adopt(getProperty(vm, result, groupsName.key));
        if (named.get().isException())
            return named.get();
        String replacement;
        if (functional) {
            Vec<JSValue> callArgs;
            callArgs.push_back(matched.get());
            for (const Handle& c : captures)
                callArgs.push_back(c.get());
            callArgs.push_back(JSValue::boxNumber(position));
            callArgs.push_back(S);
            if (!named.get().isUndefined())
                callArgs.push_back(named.get());
            JSValue r = vm.call(replaceValue, JSValue::undefined(), callArgs.data(), std::uint32_t(callArgs.size()));
            if (r.isException())
                return r;
            Handle rs = Handle::adopt(toStringValue(vm, r));
            release(r);
            if (rs.get().isException())
                return rs.get();
            replacement = String(asString(rs.get())->text());
        } else {
            if (!named.get().isUndefined()) {
                named = Handle::adopt(toObject(vm, named.get()));
                if (named.get().isException())
                    return named.get();
            }
            if (!substitute(vm, replacement, matchedView, s, std::size_t(position), captures, named.get(), asString(templValue)->text()))
                return JSValue::exception();
        }
        if (std::size_t(position) >= next) {
            out += s.substr(next, std::size_t(position) - next);
            out += replacement;
            next = std::size_t(position) + matchedView.size();
        }
        if (out.size() > ContextImpl::kMaxStringLength)
            return vm.throwError(ErrorCode::RangeError, "Invalid string length");
    }
    if (next < s.size())
        out += s.substr(next);
    return makeBuilt(vm, out);
}

NATIVE(regexpReplace)
{
    UNUSED();
    if (!isObject(self))
        return typeError(vm, "RegExp.prototype[Symbol.replace] requires that 'this' be an Object");
    Handle text = Handle::adopt(toStringValue(vm, arg(args, argc, 0)));
    if (text.get().isException())
        return JSValue::exception();
    const JSValue replacement = arg(args, argc, 1);
    const bool functional = isFunction(replacement);
    Handle templ;
    if (!functional) {
        templ = Handle::adopt(toStringValue(vm, replacement));
        if (templ.get().isException())
            return JSValue::exception();
    }
    if (pristine(vm, self))
        return fastReplace(vm, self, dataOf(self), text.get(), replacement, functional, templ.get());
    beforeSeen(vm, self);
    return genericReplace(vm, self, text.get(), replacement, functional, templ.get());
}

/// `match` of a plain global RegExp: each match's text goes straight into the array, with no match array made for it. What
/// the generic steps leave behind is left: `lastIndex` is 0 at the end, and the legacy `RegExp.$1` kin read the last match.
/// The one character a pattern matches when it is that character and nothing else (`a`, `\n`, `\.`), else -1.
int literalChar(StringView source, unsigned flags)
{
    if (flags & (regex::kIgnoreCase | regex::kSticky))
        return -1;
    static constexpr std::u16string_view kMeta = u"^$\\.*+?()[]{}|/";
    if (source.size() == 1 && kMeta.find(source[0]) == std::u16string_view::npos && (source[0] < base::kFirstSurrogate || source[0] > base::kLastSurrogate))
        return source[0];
    if (source.size() != 2 || source[0] != u'\\')
        return -1;
    switch (source[1]) {
    case u'n': return '\n';
    case u'r': return '\r';
    case u't': return '\t';
    case u'f': return '\f';
    case u'v': return '\v';
    default: return source[1] < 128 && kMeta.find(source[1]) != std::u16string_view::npos ? int(source[1]) : -1;
    }
}

/// How many units of `s` are `unit`. `last`: the place of the last one, when there is one.
std::uint32_t countUnit(StringView s, Char unit, std::size_t* last) noexcept
{
    constexpr std::size_t kBlock = 4096;
    std::uint32_t n = 0;
    std::size_t from = 0, to = 0;  // the last block that has one
    for (std::size_t k = 0; k < s.size(); k += kBlock) {
        const std::size_t end = std::min(k + kBlock, s.size());
        std::size_t i = k;
        std::uint32_t here = 0;
#if defined(__aarch64__)
        uint16x8_t sum = vdupq_n_u16(0);
        for (; i + 8 <= end; i += 8)
            sum = vsubq_u16(sum, vceqq_u16(vld1q_u16(reinterpret_cast<const std::uint16_t*>(s.data() + i)), vdupq_n_u16(unit)));
        here = vaddlvq_u16(sum);
#endif
        for (; i < end; ++i)
            here += s[i] == unit;
        if (here) {
            n += here;
            from = k;
            to = end;
        }
    }
    while (to > from && s[to - 1] != unit)
        --to;
    *last = to ? to - 1 : 0;
    return n;
}

/// The same of the string `cell`, whose units are `s`: of another beginning of the text counted last only the difference is counted.
std::uint32_t countAgain(VM& vm, StringCell* cell, StringView s, Char unit, std::size_t* last) noexcept
{
    if (s.size() < 256)
        return countUnit(s, unit, last);
    VM::UnitCount& seen = vm.unitCount;
    if (seen.chars != s.data() || seen.unit != unit || seen.length > 2 * s.size() || seen.whole != cell->whole())
        seen = {cell->whole(), s.data(), 0, 0, 0, unit};
    if (seen.length > s.size()) {
        std::size_t at = 0;
        seen.count -= countUnit(StringView(seen.chars + s.size(), seen.length - s.size()), unit, &at);
        seen.length = s.size();
        if (seen.count)
            for (seen.last = std::min(seen.last, s.size() - 1); s[seen.last] != unit;)
                --seen.last;
    }
    std::size_t at = 0;
    if (const std::uint32_t n = countUnit(s.substr(seen.length), unit, &at)) {
        seen.count += n;
        seen.last = seen.length + at;
    }
    seen.length = s.size();
    *last = seen.last;
    return seen.count;
}

/// The matches of a RegExp with `g`, or only how many (`Counts`: a number).
template <bool Counts>
JSValue globalMatch(VM& vm, JSValue re, JSValue text)
{
    RegExpData* d = dataOf(re);
    JSObject* o = asObject(re);
    const bool unicode = (d->flags() & (regex::kUnicode | regex::kUnicodeSets)) != 0;
    StringView s = asString(text)->text();
    const std::size_t groups = d->program().groups;
    std::size_t last = 0;
    bool any = false;
    Bounds lastMatch;  // a failing attempt at the end leaves the registers in no state to read
    if (const int c = groups == 1 ? literalChar(StringView(d->source()), d->flags()) : -1; c >= 0) {
        // One character: each match is that character, so their number says it all.
        std::size_t at = 0;
        const std::uint32_t n = countAgain(vm, asString(text), s, Char(c), &at);
        if (n) {
            const std::int32_t bounds[2] = {std::int32_t(at), std::int32_t(at) + 1};
            lastMatch.assign(bounds, 2);
            noteLegacyBounds(vm, d, text, lastMatch.data(), groups);
        }
        if (!writeLastIndex(vm, o, 0))
            return JSValue::exception();
        if (Counts)
            return JSValue::int32(std::int32_t(n));
        if (!n)
            return JSValue::null();
        const Char one[1] = {Char(c)};
        const JSValue piece = makeString(vm, StringView(one, 1));
        JSArray* const all = vm.newArray(vm.protos.array, 0, n);  // (nothing is made from here on)
        std::fill_n(all->store, n, piece);
        all->length = n;
        return toJSValue(all);
    }
    JSArray* out = Counts ? nullptr : vm.newArray(vm.protos.array);
    Handle keep = Counts ? Handle() : Handle::adopt(toJSValue(out));
    std::int32_t count = 0;
    regex::Matcher& matcher = scratch();
    while (last <= s.size() && execNext(vm, d->program(), s, last, matcher)) {
        const std::int32_t from = matcher.registers[0], to = matcher.registers[1];
        if (Counts)
            ++count;
        else
            out->append(vm, partOf(vm, text, s, std::size_t(from), std::size_t(to - from)));
        lastMatch.assign(matcher.registers.data(), 2 * groups);
        any = true;
        last = to == from ? advance(s, std::size_t(to), unicode) : std::size_t(to);
    }
    if (any)
        noteLegacyBounds(vm, d, text, lastMatch.data(), groups);
    if (!writeLastIndex(vm, o, 0))
        return JSValue::exception();
    if (Counts)
        return JSValue::int32(count);
    return any ? keep.take() : JSValue::null();
}

NATIVE(regexpMatch)
{
    UNUSED();
    if (!isObject(self))
        return typeError(vm, "RegExp.prototype[Symbol.match] requires that 'this' be an Object");
    Handle text = Handle::adopt(toStringValue(vm, arg(args, argc, 0)));
    if (text.get().isException())
        return JSValue::exception();
    if (pristine(vm, self)) {
        // Its flags and its exec as they were: one look decides.
        if (dataOf(self)->flags() & regex::kGlobal)
            return globalMatch(vm, self, text.get());
        return builtinExec(vm, self, text.get());
    }
    String flags;
    if (!flagsOf(vm, self, &flags))
        return JSValue::exception();
    if (flags.find(u'g') == String::npos)
        return regExpExec(vm, self, text.get());
    const bool unicode = flags.find(u'u') != String::npos || flags.find(u'v') != String::npos;
    StringView s = asString(text.get())->text();
    if (!writeLastIndex(vm, asObject(self), 0))
        return JSValue::exception();
    JSArray* out = vm.newArray(vm.protos.array);
    Handle keep = Handle::adopt(toJSValue(out));
    for (;;) {
        JSValue r = regExpExec(vm, self, text.get());
        if (r.isException())
            return r;
        if (r.isNull())
            return out->length == 0 ? JSValue::null() : keep.take();
        Handle result = Handle::adopt(r);
        Handle matched;
        if (!matchedText(vm, r, &matched))
            return JSValue::exception();
        retain(matched.get());
        out->append(vm, matched.get());
        if (asString(matched.get())->length == 0 && !stepPastEmpty(vm, self, s, unicode))
            return JSValue::exception();
    }
}

/// `search` of a plain RegExp: a search from the start, with no result object. Its lastIndex ends as it was.
JSValue plainSearch(VM& vm, RegExpData* d, JSValue text)
{
    regex::Matcher& matcher = scratch();
    if (!execProgram(vm, d->program(), asString(text)->text(), 0, matcher))
        return JSValue::int32(-1);
    noteLegacyBounds(vm, d, text, matcher.registers.data(), d->program().groups);
    return JSValue::int32(matcher.registers[0]);
}

NATIVE(regexpSearch)
{
    UNUSED();
    if (!isObject(self))
        return typeError(vm, "RegExp.prototype[Symbol.search] requires that 'this' be an Object");
    Handle text = Handle::adopt(toStringValue(vm, arg(args, argc, 0)));
    if (text.get().isException())
        return JSValue::exception();
    if (pristine(vm, self))
        return plainSearch(vm, dataOf(self), text.get());
    beforeSeen(vm, self);
    Handle previous = Handle::adopt(getProperty(vm, self, vm.atoms.lastIndex));
    if (previous.get().isException())
        return previous.get();
    if (!sameValueOf(previous.get(), JSValue::int32(0)) && !setProperty(vm, self, vm.atoms.lastIndex, JSValue::int32(0), true))
        return JSValue::exception();
    JSValue r = regExpExec(vm, self, text.get());
    if (r.isException())
        return r;
    Handle result = Handle::adopt(r);
    Handle current = Handle::adopt(getProperty(vm, self, vm.atoms.lastIndex));
    if (current.get().isException())
        return current.get();
    if (!sameValueOf(current.get(), previous.get()) && !setProperty(vm, self, vm.atoms.lastIndex, previous.get(), true))
        return JSValue::exception();
    if (result.get().isNull())
        return JSValue::int32(-1);
    return getProperty(vm, result.get(), vm.atoms.index);
}

/// Symbol.split for a plain RegExp: searches ahead for the next match rather than trying every position.
JSValue fastSplit(VM& vm, RegExpData* d, JSValue text, double limit)
{
    const StringView s = asString(text)->text();
    JSArray* out = vm.newArray(vm.protos.array);
    Handle keep = Handle::adopt(toJSValue(out));
    if (limit == 0)
        return keep.take();
    // The engine matches at or after a position; a sticky pattern would match only at it, so run a copy without that.
    std::shared_ptr<const regex::Program> plain;
    const regex::Program* program = &d->program();
    if (d->flags() & regex::kSticky) {
        std::string error;
        plain = programFor(StringView(d->source()), d->flags() & ~unsigned(regex::kSticky), error);
        program = plain.get();
    }
    regex::Matcher& matcher = scratch();
    const std::size_t groups = program->groups;
    const bool unicode = (d->flags() & (regex::kUnicode | regex::kUnicodeSets)) != 0;
    if (s.empty()) {
        if (!execNext(vm, *program, s, 0, matcher) || matcher.registers[1] != 0)
            out->append(vm, makeString(vm, s));
        return keep.take();
    }
    std::size_t p = 0, q = 0;
    while (q < s.size()) {
        if (!execNext(vm, *program, s, q, matcher))
            break;
        // (Nothing matches while the pieces are made: the registers stay as they are.)
        const std::int32_t* const bounds = matcher.registers.data();
        const std::size_t ms = std::size_t(bounds[0]);
        const std::size_t end = std::min<std::size_t>(std::size_t(bounds[1]), s.size());
        if (ms >= s.size())
            break;
        if (end == p && ms == p) {
            q = advance(s, ms, unicode);
            continue;
        }
        if (end == ms && ms == p) {
            q = advance(s, ms, unicode);
            continue;
        }
        out->append(vm, partOf(vm, text, s, p, ms - p));
        if (double(out->length) == limit)
            return keep.take();
        for (std::size_t g = 1; g < groups; ++g) {
            out->append(vm, bounds[2 * g] < 0 ? JSValue::undefined()
                                              : partOf(vm, text, s, std::size_t(bounds[2 * g]), std::size_t(bounds[2 * g + 1] - bounds[2 * g])));
            if (double(out->length) == limit)
                return keep.take();
        }
        p = end;
        q = p == ms ? advance(s, p, unicode) : p;
    }
    out->append(vm, partOf(vm, text, s, p, s.size() - p));
    return keep.take();
}

NATIVE(regexpSplit)
{
    UNUSED();
    if (!isObject(self))
        return typeError(vm, "RegExp.prototype[Symbol.split] requires that 'this' be an Object");
    Handle text = Handle::adopt(toStringValue(vm, arg(args, argc, 0)));
    if (text.get().isException())
        return JSValue::exception();
    StringView s = asString(text.get())->text();
    // (A limit that is no number can run code that compiles the RegExp anew: the copy below is made before that.)
    if (pristine(vm, self) && (arg(args, argc, 1).isUndefined() || args[1].isNumber())) {
        double limit = 4294967295.0;
        if (!arg(args, argc, 1).isUndefined()) {
            double l;
            if (!toNumber(vm, args[1], &l))
                return JSValue::exception();
            limit = double(toUint32(l));
        }
        // (`VM::splitHits`)
        VM::SplitHit* const hit = limit == 4294967295.0 ? vm.splitHit(text.get(), JSValue::raw(dataOf(self)->text->id)) : nullptr;
        if (hit && hit->pieces)
            return toJSValue(arrayOfCells(vm, hit->pieces->store, hit->pieces->length));
        const JSValue made = fastSplit(vm, dataOf(self), text.get(), limit);
        if (hit && isObject(made))
            if (const JSArray* const a = static_cast<JSArray*>(asObject(made)); a->length <= VM::kSplitPieces)
                hit->pieces = arrayOfCells(vm, a->store, a->length);
        return made;
    }
    beforeSeen(vm, self);
    Handle ctor = Handle::adopt(speciesConstructor(vm, self, vm.regexpCtor));
    if (ctor.get().isException())
        return ctor.get();
    String flags;
    if (!flagsOf(vm, self, &flags))
        return JSValue::exception();
    const bool unicode = flags.find(u'u') != String::npos || flags.find(u'v') != String::npos;
    const String newFlags = flags.find(u'y') != String::npos ? flags : flags + u"y";
    Handle flagsValue = Handle::adopt(makeString(vm, StringView(newFlags)));
    const JSValue ctorArgs[2] = {self, flagsValue.get()};
    Handle splitter = Handle::adopt(vm.construct(ctor.get(), ctorArgs, 2));
    if (splitter.get().isException())
        return splitter.get();
    double limit = 4294967295.0;
    if (!arg(args, argc, 1).isUndefined()) {
        double l;
        if (!toNumber(vm, args[1], &l))
            return JSValue::exception();
        limit = double(toUint32(l));
    }
    JSArray* out = vm.newArray(vm.protos.array);
    Handle keep = Handle::adopt(toJSValue(out));
    if (limit == 0)
        return keep.take();
    if (s.empty()) {
        JSValue z = regExpExec(vm, splitter.get(), text.get());
        if (z.isException())
            return z;
        const bool matched = !z.isNull();
        release(z);
        if (!matched)
            out->append(vm, makeString(vm, s));
        return keep.take();
    }
    std::size_t p = 0, q = 0;
    Name lengthName(vm, "length");
    while (q < s.size()) {
        if (!writeLastIndex(vm, asObject(splitter.get()), double(q)))
            return JSValue::exception();
        JSValue z = regExpExec(vm, splitter.get(), text.get());
        if (z.isException())
            return z;
        if (z.isNull()) {
            q = advance(s, q, unicode);
            continue;
        }
        Handle result = Handle::adopt(z);
        double e = 0;
        if (!getLastIndex(vm, splitter.get(), &e))
            return JSValue::exception();
        e = std::min(e, double(s.size()));
        if (std::size_t(e) == p) {
            q = advance(s, q, unicode);
            continue;
        }
        out->append(vm, makeString(vm, s.substr(p, q - p)));
        if (double(out->length) == limit)
            return keep.take();
        p = std::size_t(e);
        Handle lengthValue = Handle::adopt(getProperty(vm, z, lengthName.key));
        if (lengthValue.get().isException())
            return lengthValue.get();
        double count = 0;
        if (!toLengthOf(vm, lengthValue.get(), &count))
            return JSValue::exception();
        for (double i = 1; i < count; ++i) {
            JSValue cap = getIndex(vm, z, std::uint32_t(i));
            if (cap.isException())
                return cap;
            out->append(vm, cap);
            if (double(out->length) == limit)
                return keep.take();
        }
        q = p;
    }
    out->append(vm, makeString(vm, s.substr(p)));
    return keep.take();
}

struct MatchAllIter : IteratorState
{
    JSValue re, text;
    bool global, unicode;
    bool done = false;
    MatchAllIter(JSValue r, JSValue t, bool g, bool u) : re(r), text(t), global(g), unicode(u)
    {
        retain(re);
        retain(text);
    }
    ~MatchAllIter() override { clear_(); }
    std::size_t cellBytes() const override { return sizeof *this; }
    void clear(VM&) noexcept override { clear_(); }
    void clear_() noexcept
    {
        release(re);
        release(text);
        re = text = JSValue::undefined();
    }
    void values(Vec<JSValue>& out) const override
    {
        out.push_back(re);
        out.push_back(text);
    }
    int step(VM& vm, JSValue* out) override
    {
        if (done)
            return 0;
        // (A plain RegExp runs no code of the program: what it is stays so over the match.)
        const bool plain = execPristine(vm, re);
        const std::uint64_t quick = plain ? execDirect<false>(vm, re, text) : 0;
        JSValue r = quick ? JSValue::raw(quick) : plain ? builtinExec(vm, re, text) : regExpExec(vm, re, text);
        if (r.isException()) {
            done = true;
            return -1;
        }
        if (r.isNull()) {
            done = true;
            return 0;
        }
        if (!global) {
            done = true;
        } else if (JSValue* const slot = plain ? ownLastIndex(vm, asObject(re)) : nullptr; slot && slot->isInt32()) {
            // Its own `lastIndex` and the built-in's array, whose first element is the text matched: read where they are.
            if (asString(static_cast<JSArray*>(asObject(r))->store[0])->length == 0) {
                const StringView s = asString(text)->text();
                const std::size_t at = std::size_t(slot->asInt32());
                *slot = JSValue::int32(std::int32_t(at >= s.size() ? at + 1 : advance(s, at, unicode)));
            }
        } else {
            Handle matched;
            if (!matchedText(vm, r, &matched) || (asString(matched.get())->length == 0 && !stepPastEmpty(vm, re, asString(text)->text(), unicode))) {
                release(r);
                done = true;
                return -1;
            }
        }
        *out = r;
        return 1;
    }
};

NATIVE(regexpMatchAll)
{
    UNUSED();
    if (!isObject(self))
        return typeError(vm, "RegExp.prototype[Symbol.matchAll] requires that 'this' be an Object");
    Handle text = Handle::adopt(toStringValue(vm, arg(args, argc, 0)));
    if (text.get().isException())
        return JSValue::exception();
    if (vm.regexpLiteralShape && pristine(vm, self)) {
        // A plain RegExp: its constructor, its species and its flags are as made, so the copy the steps construct is a
        // RegExp of the same text, made here with nothing looked up. `lastIndex` is its own number.
        RegExpData* d = dataOf(self);
        double last = 0;
        if (!toLengthOf(vm, *asObject(self)->slotAt(0), &last))
            return JSValue::exception();
        ++d->text->refs;
        JSObject* copy = newRegExpCell(vm, d->text, vm.regexpLiteralShape);
        *copy->slotAt(0) = JSValue::boxNumber(last);
        Handle matcher = Handle::adopt(toJSValue(copy));
        return newNativeIterator<MatchAllIter>(vm, kRegExpStringIterator, matcher.get(), text.get(), (d->flags() & regex::kGlobal) != 0,
                                               (d->flags() & (regex::kUnicode | regex::kUnicodeSets)) != 0);
    }
    beforeSeen(vm, self);
    Handle ctor = Handle::adopt(speciesConstructor(vm, self, vm.regexpCtor));
    if (ctor.get().isException())
        return ctor.get();
    String flags;
    if (!flagsOf(vm, self, &flags))
        return JSValue::exception();
    Handle flagsValue = Handle::adopt(makeString(vm, StringView(flags)));
    const JSValue ctorArgs[2] = {self, flagsValue.get()};
    Handle matcher = Handle::adopt(vm.construct(ctor.get(), ctorArgs, 2));
    if (matcher.get().isException())
        return matcher.get();
    double last = 0;
    if (!getLastIndex(vm, self, &last))
        return JSValue::exception();
    if (!setProperty(vm, matcher.get(), vm.atoms.lastIndex, JSValue::boxNumber(last), true))
        return JSValue::exception();
    return newNativeIterator<MatchAllIter>(vm, kRegExpStringIterator, matcher.get(), text.get(), flags.find(u'g') != String::npos,
                                           flags.find(u'u') != String::npos || flags.find(u'v') != String::npos);
}

// ------------------------------------------------------------------ String ---

/// `String.prototype.match`, `search` and `matchAll`: a pattern that is not a RegExp is made into one.
NATIVE(stringMatchOrSearch)
{
    UNUSED();
    if (self.isNullish())
        return typeError(vm, "String.prototype method called on null or undefined");
    const int mode = int(reinterpret_cast<std::intptr_t>(data));  // 0 match, 1 search, 2 matchAll
    const JSValue pattern = arg(args, argc, 0);
    Key symbol = mode == 0 ? vm.atoms.symMatch : mode == 1 ? vm.atoms.symSearch : vm.atoms.symMatchAll;
    if (pristine(vm, pattern)) {
        // A plain RegExp: its `Symbol.match` and its kin and its `flags` are the originals, so its own flags say
        // what the steps would read, and a string goes to what the method would do with it.
        RegExpData* d = dataOf(pattern);
        if (mode == 2 && !(d->flags() & regex::kGlobal))
            return typeError(vm, "String.prototype.matchAll called with a non-global RegExp argument");
        if (isString(self) && mode == 0)
            return d->flags() & regex::kGlobal ? globalMatch(vm, pattern, self) : builtinExec(vm, pattern, self);
        if (isString(self) && mode == 1)
            return plainSearch(vm, d, self);
    } else if (mode == 2 && isObject(pattern)) {
        bool ok = true;
        if (isRegExpArg(vm, pattern, &ok)) {
            Name flagsName(vm, "flags");
            Handle flags = Handle::adopt(getProperty(vm, pattern, flagsName.key));
            if (flags.get().isException())
                return flags.get();
            if (flags.get().isNullish())
                return typeError(vm, "String.prototype.matchAll called with a RegExp whose flags are missing");
            Handle text = Handle::adopt(toStringValue(vm, flags.get()));
            if (text.get().isException())
                return text.get();
            if (asString(text.get())->text().find(u'g') == StringView::npos)
                return typeError(vm, "String.prototype.matchAll called with a non-global RegExp argument");
        } else if (!ok) {
            return JSValue::exception();
        }
    }
    bool handled = false;
    JSValue r = callSymbolMethod(vm, pattern, symbol, self, nullptr, 0, &handled);
    if (handled)
        return r;
    Handle text = Handle::adopt(toStringValue(vm, self));
    if (text.get().isException())
        return JSValue::exception();
    // A pattern that is not a RegExp is made into one.
    String source;
    if (!pattern.isUndefined()) {
        JSValue pt = toStringValue(vm, pattern);
        if (pt.isException())
            return pt;
        source = String(asString(pt)->text());
        release(pt);
    }
    JSObject* re = vm.newObject(vm.protos.regexp);
    Handle reKeep = Handle::adopt(toJSValue(re));
    if (!initialize(vm, re, StringView(source), mode == 2 ? StringView(u"g") : StringView()))
        return JSValue::exception();
    JSValue method = getProperty(vm, reKeep.get(), symbol);
    if (method.isException())
        return method;
    Handle methodKeep = Handle::adopt(method);
    const JSValue callArgs[1] = {text.get()};
    return vm.call(method, reKeep.get(), callArgs, 1);
}

}  // namespace

JSValue callSymbolMethod(VM& vm, JSValue pattern, Key symbol, JSValue string, const JSValue* extra, std::uint32_t extraCount,
                         bool* handled)
{
    *handled = false;
    if (!isObject(pattern))
        return JSValue::undefined();
    if (pristine(vm, pattern)) {
        // A RegExp as they come: its methods are the originals, called without a look for them.
        *handled = true;
        const JSValue callArgs[3] = {string, extraCount > 0 ? extra[0] : JSValue::undefined(), extraCount > 1 ? extra[1] : JSValue::undefined()};
        FastNative fn = symbol == vm.atoms.symMatch      ? regexpMatch
                        : symbol == vm.atoms.symReplace  ? regexpReplace
                        : symbol == vm.atoms.symSplit    ? regexpSplit
                        : symbol == vm.atoms.symSearch   ? regexpSearch
                        : symbol == vm.atoms.symMatchAll ? regexpMatchAll
                                                         : nullptr;
        if (fn)
            return fn(vm, pattern, callArgs, 1 + extraCount, nullptr);
        *handled = false;
    }
    JSValue method = getProperty(vm, pattern, symbol);
    if (method.isException()) {
        *handled = true;
        return method;
    }
    Handle keep = Handle::adopt(method);
    if (method.isNullish())
        return JSValue::undefined();
    if (!isFunction(method)) {
        *handled = true;
        return typeError(vm, "Symbol method is not a function");
    }
    *handled = true;
    JSValue callArgs[3] = {string, extraCount > 0 ? extra[0] : JSValue::undefined(), extraCount > 1 ? extra[1] : JSValue::undefined()};
    return vm.call(method, pattern, callArgs, 1 + extraCount);
}

bool isRegExpValue(VM& vm, JSValue v, bool* ok)
{
    return isRegExpArg(vm, v, ok);
}

void forgetRegExps(VM& vm) noexcept
{
    for (std::size_t k = 0; vm.madeRegExps && k < VM::kMadeRegExps; ++k)
        if (void* const made = vm.madeRegExps[k])
            static_cast<RegExpText*>(made)->release();
    vm.madeRegExps.reset();
}

JSValue newRegExp(VM& vm, StringView pattern, StringView flags)
{
    RegExpText* const text = textFor(vm, pattern, flags);
    return text ? newRegExpOf(vm, text) : JSValue::exception();
}

JSValue cloneRegExp(VM& vm, JSObject* from)
{
    RegExpText* const text = dataOf(toJSValue(from))->text;
    ++text->refs;
    return newRegExpOf(vm, text);
}

JSValue newRegExpLiteral(VM& vm, JSValue pattern, JSValue flags)
{
    VM::RegExpLiteral& l = vm.regexpLiteral(pattern, flags);
    if (l.pattern.bits != pattern.bits || l.flags.bits != flags.bits) {
        unsigned bits = 0;
        if (!regex::parseFlags(asString(flags)->text(), bits))
            return newRegExp(vm, asString(pattern)->text(), asString(flags)->text());  // the error, as it would be
        retain(pattern);
        retain(flags);
        if (l.pattern.bits)
            release(l.pattern);
        if (l.flags.bits)
            release(l.flags);
        if (l.shared.bits)  // the RegExp of the literal that had this entry
            release(l.shared);
        l.shared = JSValue::raw(0);
        l.pattern = pattern;
        l.flags = flags;
        auto* made = new RegExpText();
        made->source = String(asString(pattern)->text());
        made->flags = bits;
        l.text = std::shared_ptr<void>(made, [](void* t) { static_cast<RegExpText*>(t)->release(); });
    }
    auto* text = static_cast<RegExpText*>(l.text.get());
    ++text->refs;
    return newRegExpOf(vm, text);
}

JSValue sharedRegExpLiteral(VM& vm, JSValue pattern, JSValue flags)
{
    VM::RegExpLiteral& l = vm.regexpLiteral(pattern, flags);
    // The instruction after this one reads `test` or `exec` from the object: with the originals there, the object goes to
    // the runtime only. (`regexpTest` lets go of the shared objects before a replaced `exec` can see one.)
    const bool intact = methodsPristine(vm);
    if (intact && l.shared.bits && l.pattern.bits == pattern.bits && l.flags.bits == flags.bits) {
        retain(l.shared);
        return l.shared;
    }
    JSValue made = newRegExpLiteral(vm, pattern, flags);
    if (made.isException() || !intact || l.pattern.bits != pattern.bits || l.flags.bits != flags.bits)
        return made;
    RegExpData* d = dataOf(made);
    if (!d || asObject(made)->h.shape != (vm.regexpLiteralShape ? vm.regexpLiteralShape->id : 0))
        return made;
    if (l.shared.bits)
        release(l.shared);
    d->shared = true;
    l.shared = made;
    retain(made);
    return made;
}

JSValue argRegExpLiteral(VM& vm, JSValue callee, JSValue self, JSValue pattern, JSValue flags)
{
    // (A global one is left with `lastIndex` 0, as it was; a sticky one is not.)
    if (vm.shareMatchLiterals && isString(self) && asString(flags)->text().find(u'y') == StringView::npos)
        for (const JSValue v : vm.regexpTakers)
            if (v == callee)
                return sharedRegExpLiteral(vm, pattern, flags);
    return newRegExpLiteral(vm, pattern, flags);
}

void installRegExp(VM& vm)
{
    JSObject* proto = vm.newObject(vm.protos.object);
    vm.setIntrinsic(&vm.protos.regexp, proto);
    release(toJSValue(proto));
    JSFunction* ctor = constructor(vm, "RegExp", regexpCtor, 2, proto);
    ctor->flags |= JSFunction::kLateThis;
    vm.regexpCtor = toJSValue(ctor);
    retain(vm.regexpCtor);
    JSFunction* exec = method(vm, proto, "exec", regexpExec, 1);
    exec->rare()->direct = scriptVmRegexpExec;
    vm.regexpExec = toJSValue(exec);
    retain(vm.regexpExec);
    method(vm, proto, "compile", regexpCompile, 2);
    method(vm, proto, "test", regexpTest, 1)->rare()->direct = scriptVmRegexpTest;
    method(vm, proto, "toString", regexpToString, 0);
    symbolMethod(vm, proto, vm.atoms.symMatch, "[Symbol.match]", regexpMatch, 1);
    symbolMethod(vm, proto, vm.atoms.symMatchAll, "[Symbol.matchAll]", regexpMatchAll, 1);
    symbolMethod(vm, proto, vm.atoms.symReplace, "[Symbol.replace]", regexpReplace, 2);
    symbolMethod(vm, proto, vm.atoms.symSearch, "[Symbol.search]", regexpSearch, 1);
    symbolMethod(vm, proto, vm.atoms.symSplit, "[Symbol.split]", regexpSplit, 2);
    struct Getter
    {
        const char* name;
        std::intptr_t which;
    };
    for (const Getter& g : {Getter{"dotAll", regex::kDotAll}, Getter{"flags", kFlagsGetter}, Getter{"global", regex::kGlobal},
                            Getter{"hasIndices", regex::kHasIndices}, Getter{"ignoreCase", regex::kIgnoreCase},
                            Getter{"multiline", regex::kMultiline}, Getter{"source", 0}, Getter{"sticky", regex::kSticky},
                            Getter{"unicode", regex::kUnicode}, Getter{"unicodeSets", regex::kUnicodeSets}}) {
        Key key = vm.internKey(std::string_view(g.name));
        Key fnName = vm.internKey(std::string_view(std::string("get ") + g.name));
        JSFunction* getter = vm.newNativeFunction(vm.protos.function, regexpFlagGetter, reinterpret_cast<void*>(g.which), fnName, 0);
        Handle keep = Handle::adopt(toJSValue(getter));
        defineAccessor(vm, proto, key, toJSValue(getter), JSValue::undefined(), attr::kConfigurable);
        detail::decRef(key);
        detail::decRef(fnName);
    }
    JSObject* sp = vm.protos.string;
    JSFunction* match = method(vm, sp, "match", stringMatchOrSearch, 1, reinterpret_cast<void*>(0));
    match->rare()->direct = scriptVmStringMatch;
    method(vm, sp, "search", stringMatchOrSearch, 1, reinterpret_cast<void*>(1));
    method(vm, sp, "matchAll", stringMatchOrSearch, 1, reinterpret_cast<void*>(2));
    std::size_t takers = 0;
    for (const char* name : {"match", "search", "matchAll", "replace", "replaceAll", "split"}) {
        const JSValue f = *sp->findOwn(vm, Name(vm, name).key);
        vm.regexpTakers[takers++] = f;
        retain(f);
    }
    static_cast<JSFunction*>(asObject(vm.regexpTakers[3]))->rare()->direct = scriptVmStringReplace;
}

/// The getters of `RegExp.$1` to `RegExp.$9` (data 1 to 9), `input` (0), `lastMatch` (10), `lastParen` (11), `leftContext` (12) and
/// `rightContext` (13).
NATIVE(regexpLegacyGet)
{
    UNUSED();
    if (self.bits != vm.regexpCtor.bits)
        return typeError(vm, "RegExp legacy static accessors require the RegExp constructor as the receiver");
    if (vm.legacyInvalid)
        return typeError(vm, "RegExp legacy static properties are not available after a subclass match");
    const int which = int(reinterpret_cast<std::intptr_t>(data));
    if (which == 0) {
        if (isString(vm.legacyInput)) {
            retain(vm.legacyInput);
            return vm.legacyInput;
        }
        return makeString(vm, StringView());
    }
    if (!isString(vm.legacyText))
        return makeString(vm, StringView());
    settleLegacy(vm, vm);
    const StringView text = asString(vm.legacyText)->text();
    auto slice = [&](std::int32_t from, std::int32_t to) {
        return makeString(vm, text.substr(std::size_t(from), std::size_t(to - from)));
    };
    auto group = [&](std::size_t g) {
        if (g >= vm.legacyGroups || vm.legacyBounds[2 * g] < 0)
            return makeString(vm, StringView());
        return slice(vm.legacyBounds[2 * g], vm.legacyBounds[2 * g + 1]);
    };
    if (which <= 9)
        return group(std::size_t(which));
    switch (which) {
        case 10: return group(0);
        case 11: return vm.legacyGroups > 1 ? group(vm.legacyGroups - 1u) : makeString(vm, StringView());
        case 12: return slice(0, vm.legacyBounds[0]);
        default: return slice(vm.legacyBounds[1], std::int32_t(text.size()));
    }
}

NATIVE(regexpLegacyInputSet)
{
    UNUSED();
    if (self.bits != vm.regexpCtor.bits)
        return typeError(vm, "RegExp legacy static accessors require the RegExp constructor as the receiver");
    JSValue text = toStringValue(vm, arg(args, argc, 0));
    if (text.isException())
        return text;
    release(vm.legacyInput);
    vm.legacyInput = text;
    return JSValue::undefined();
}

/// `RegExp.escape(string)`: the text as a pattern that matches just it.
NATIVE(regexpEscape)
{
    UNUSED();
    const JSValue v = arg(args, argc, 0);
    if (!isString(v))
        return typeError(vm, "RegExp.escape requires a string");
    const StringView text = asString(v)->text();
    String out;
    auto hex = [&](std::uint32_t value, int digits) {
        static const char16_t kDigits[] = u"0123456789abcdef";
        for (int shift = (digits - 1) * 4; shift >= 0; shift -= 4)
            out.push_back(kDigits[(value >> shift) & 15]);
    };
    for (std::size_t i = 0; i < text.size();) {
        if (out.size() > ContextImpl::kMaxStringLength)
            return vm.throwError(ErrorCode::RangeError, "Invalid string length");
        std::uint32_t cp = text[i];
        std::size_t width = 1;
        if (base::isHighSurrogate(cp) && i + 1 < text.size() && base::isLowSurrogate(text[i + 1])) {
            cp = base::joinSurrogates(cp, text[i + 1]);
            width = 2;
        }
        const bool alnum = (cp >= '0' && cp <= '9') || (cp >= 'a' && cp <= 'z') || (cp >= 'A' && cp <= 'Z');
        if (i == 0 && alnum) {
            out += u"\\x";
            hex(cp, 2);
        } else if (cp < 128 && std::strchr("^$\\.*+?()[]{}|/", int(cp)) && cp != 0) {
            out.push_back(u'\\');
            out.push_back(char16_t(cp));
        } else if (cp == '\t' || cp == '\n' || cp == 0x0B || cp == '\f' || cp == '\r') {
            out.push_back(u'\\');
            out.push_back(cp == '\t' ? u't' : cp == '\n' ? u'n' : cp == 0x0B ? u'v' : cp == '\f' ? u'f' : u'r');
        } else if ((cp < 128 && cp != 0 && std::strchr(",-=<>#&!%:;@~'`\"", int(cp))) || cp == ' ' || cp == 0xA0 || cp == 0xFEFF ||
                   cp == 0x1680 || (cp >= 0x2000 && cp <= 0x200A) || cp == 0x202F || cp == 0x205F || cp == 0x3000 ||
                   cp == 0x2028 || cp == 0x2029 || (cp >= base::kFirstSurrogate && cp <= base::kLastSurrogate)) {
            if (cp <= 0xFF) {
                out += u"\\x";
                hex(cp, 2);
            } else {
                out += u"\\u";
                hex(cp, 4);
            }
        } else {
            out += text.substr(i, width);
        }
        i += width;
    }
    return makeBuilt(vm, out);
}

void installRegExpLegacy(VM& vm)
{
    JSObject* ctor = asObject(vm.regexpCtor);
    method(vm, ctor, "escape", regexpEscape, 1);
    struct Spec
    {
        const char* name;
        const char* alias;
        int which;
    };
    static const Spec specs[] = {{"input", "$_", 0}, {"$1", nullptr, 1}, {"$2", nullptr, 2}, {"$3", nullptr, 3},
                                 {"$4", nullptr, 4}, {"$5", nullptr, 5}, {"$6", nullptr, 6}, {"$7", nullptr, 7},
                                 {"$8", nullptr, 8}, {"$9", nullptr, 9}, {"lastMatch", "$&", 10}, {"lastParen", "$+", 11},
                                 {"leftContext", "$`", 12}, {"rightContext", "$'", 13}};
    for (const Spec& spec : specs) {
        for (const char* name : {spec.name, spec.alias}) {
            if (!name)
                continue;
            Key key = vm.internKey(std::string_view(name));
            Key getName = vm.internKey(std::string_view(std::string("get ") + name));
            JSFunction* getter = vm.newNativeFunction(vm.protos.function, regexpLegacyGet, reinterpret_cast<void*>(std::intptr_t(spec.which)), getName, 0);
            Handle getKeep = Handle::adopt(toJSValue(getter));
            JSValue setter = JSValue::undefined();
            Handle setKeep;
            if (spec.which == 0) {
                Key setName = vm.internKey(std::string_view(std::string("set ") + name));
                JSFunction* fn = vm.newNativeFunction(vm.protos.function, regexpLegacyInputSet, nullptr, setName, 1);
                setKeep = Handle::adopt(toJSValue(fn));
                setter = setKeep.get();
                detail::decRef(setName);
            }
            defineAccessor(vm, ctor, key, toJSValue(getter), setter, attr::kConfigurable);
            detail::decRef(key);
            detail::decRef(getName);
        }
    }
}

/// What a plain RegExp counts on staying as it is, taken once everything that goes on the prototype and the constructor is there.
void recordRegExpOriginals(VM& vm)
{
    installRegExpLegacy(vm);
    JSObject* proto = vm.protos.regexp;
    JSObject* ctor = asObject(vm.regexpCtor);
    const char* const names[] = {"exec", "test", "constructor", "flags", "global", "ignoreCase", "multiline", "dotAll", "unicode",
                                 "unicodeSets", "sticky", "hasIndices"};
    auto add = [&](JSObject* owner, Key key) {
        JSValue* slot = owner->findOwn(vm, key);
        if (!slot)
            return;
        retain(*slot);
        retain(toJSValue(owner));
        detail::incRef(key);
        Shape* shape = owner->shapeOf(vm);
        const bool fixed = !shape->isDictionary();
        const std::int32_t index = fixed ? shape->indexOf(key, nullptr) : owner->rare()->dict->find(key);
        vm.regexpSlots.push_back(VM::RegExpSlot{owner, key, *slot, fixed ? owner->h.shape : VM::kNoShape, std::uint32_t(index)});
    };
    for (const char* name : names) {
        Key key = vm.internKey(std::string_view(name));
        add(proto, key);
        detail::decRef(key);
    }
    add(ctor, vm.atoms.symSpecies);
    for (Key key : {vm.atoms.symMatch, vm.atoms.symReplace, vm.atoms.symSplit, vm.atoms.symMatchAll, vm.atoms.symSearch})
        add(proto, key);
}

}  // namespace bi

FastNative regexpTestNative() noexcept
{
    return bi::regexpTest;
}

FastNative regexpExecNative() noexcept
{
    return bi::regexpExec;
}

int regexpTestQuick(VM& vm, JSValue self, JSValue str)
{
    return bi::regexpTestQuick(vm, self, str);
}

std::uint64_t regexpHeader(VM& vm) noexcept
{
    if (!vm.regexpLiteralShape)
        return 0;
    CellHeader h{};
    h.shape = vm.regexpLiteralShape->id;
    h.cls = std::uint8_t(ObjClass::RegExpCell);
    h.aux = bi::kRegExpSlots;
    h.kind = std::uint8_t(0x80 | std::uint8_t(Kind::Object));
    std::uint64_t bits;
    std::memcpy(&bits, &h, sizeof bits);
    return bits;
}

RegExpPlaces regexpPlaces() noexcept
{
    RegExpPlaces p;
    p.lastIndex = std::int32_t(JSObject::kHeaderBytes);
    p.text = std::int32_t(JSObject::bytesFor(bi::kRegExpSlots)) + std::int32_t(offsetof(bi::RegExpData, text));
    p.moves = std::int32_t(offsetof(bi::RegExpText, moves));
    p.plain = std::int32_t(offsetof(bi::RegExpText, plain));
    p.oneStart = std::int32_t(offsetof(ecmascript::regex::Program, oneStart));
    p.starts = std::int32_t(offsetof(ecmascript::regex::Program, starts));
    return p;
}

bool regexpOfSite(VM& vm, JSValue pattern, JSValue flags, JSValue* out)
{
    const VM::RegExpLiteral& l = vm.regexpLiteral(pattern, flags);
    if (!l.shared.bits || l.pattern.bits != pattern.bits || l.flags.bits != flags.bits || !bi::methodsPristine(vm))
        return false;
    JSObject* const ctor = asObject(vm.regexpCtor);
    if (!vm.watchMethod(vm.protos.regexp, vm.protos.regexp) || !vm.watchMethod(ctor, ctor))
        return false;
    *out = l.shared;
    return true;
}

bool regexpKnown(JSValue re, RegExpKnown* out) noexcept
{
    const bi::RegExpData* const d = bi::dataOf(re);
    if (!d || !d->shared || !d->text->plain)
        return false;
    out->starts = d->text->plain->oneStart ? d->text->plain->starts : nullptr;
    out->moves = d->text->moves;
    return true;
}

WholeCall matchCountOf(JSValue re) noexcept
{
    const bi::RegExpData* const d = bi::dataOf(re);
    return d && d->flags() & ecmascript::regex::kGlobal ? bi::wholeCount : nullptr;
}

WholeCall regexpCallOf(JSFunction* f, std::uint32_t argc) noexcept
{
    const FastNative nat = f->rare()->native;
    if (nat == bi::regexpExec && argc == 1)
        return bi::wholeExec;
    if (nat == bi::regexpTest && argc == 1)
        return bi::wholeTest;
    if (nat == bi::stringMatchOrSearch && !f->rare()->nativeData && argc == 1)
        return bi::wholeMatch;
    return f->rare()->direct == bi::scriptVmStringReplace && argc == 2 ? bi::wholeReplace : nullptr;
}

}  // namespace vm
}  // namespace internal
}  // namespace script
