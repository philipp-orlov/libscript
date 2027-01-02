// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// AST to register bytecode (ls-jsc.md, C-3). Expressions are compiled towards a destination register the caller chose,
// so `x = a + b` for a local `x` is one `Add`. A variable a nested function reads or writes lives in a `Box`, held in its
// register; every other local is just its register. Top-level declarations are properties of the global object.
//
// Not compiled yet, and refused with `NotSupported`: async generators and `for await`, BigInt literals, `with`, `super()`
// and `new.target` inside arrows, and computed names of `super[...]` reads.
#include "script/internal/stack_guard.hpp"
#include "script/internal/ecmascript/parser.hpp"
#include "script/internal/vm/compiler.hpp"
#include "script/config.hpp"
#if SCRIPT_LANG_TYPESCRIPT
#include "script/internal/ecmascript/erase.hpp"
#include "script/internal/ecmascript/function_texts.hpp"
#endif
#include "script/internal/vm/operators.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <tuple>

#include "script/internal/vm/convert.hpp"
#include "script/internal/vm/object.hpp"

namespace script {
namespace internal {
namespace vm {

struct VM::CodeArrays
{
    LeanVec<Ins> code;
    LeanVec<JSValue> consts;
    LeanVec<Key> atoms;
    LeanVec<std::uint32_t> lines;
};

namespace {

using ecmascript::Node;
using ecmascript::NK;
using ecmascript::Tok;
using ecmascript::VarKind;
using ecmascript::PropKind;

[[noreturn]] void unsupported(const Node& n, const char* what)
{
    throw Error(ErrorCode::NotSupported, std::string("vm core: ") + what + " is not supported yet (line " + std::to_string(n.line) + ")");
}

[[noreturn]] void syntaxError(const Node& n, const std::string& what)
{
    throw Error(ErrorCode::SyntaxError, what + " (line " + std::to_string(n.line) + ")");
}

enum class BKind : std::uint8_t
{
    Var,
    Let,
    Const,
    Param,
    Function,
    Class,
    FnName,
};

using ecmascript::Name;
using ecmascript::NameRef;
using ecmascript::Names;

/// The name of a variable: the one `Name` of its text in the table of the tree that is compiled.
class Id
{
public:
    Id() = default;
    Id(Name* name) noexcept : name_(name) {}
    Id(const NameRef& name) : name_(name.name() && !name.name()->only ? tree().name(name) : name.name()) {}
    Id(const String& text) : name_(text.empty() ? nullptr : tree().name(text)) {}
    Id(const Char* text) : name_(tree().name(text)) {}

    Name* name() const noexcept { return name_; }
    const String& str() const noexcept { return NameRef(name_).str(); }
    operator const String&() const noexcept { return str(); }
    operator StringView() const noexcept { return str(); }
    Char operator[](std::size_t i) const noexcept { return str()[i]; }
    bool empty() const noexcept { return !name_ || name_->text.empty(); }
    friend bool operator==(Id a, Id b) noexcept { return a.name_ == b.name_; }
    friend bool operator!=(Id a, Id b) noexcept { return a.name_ != b.name_; }
    friend bool operator==(const NameRef& a, Id b) noexcept { return a == NameRef(b.name_); }
    template <std::size_t N>
    friend bool operator==(Id a, const Char (&b)[N]) noexcept
    {
        return NameRef(a.name_) == b;
    }

private:
    static ecmascript::NameTable& tree() { return ecmascript::TreeMemory::current().names(); }
    Name* name_ = nullptr;
};
using Ids = Vec<Id>;

/// What is known of some names, in the order they came in.
template <class T>
class IdMap
{
public:
    T* find(Id name) noexcept
    {
        if (slots_.empty()) {
            for (auto& item : items_)
                if (item.first == name)
                    return &item.second;
            return nullptr;
        }
        const std::uint32_t at = slots_[slot(name)];
        return at ? &items_[at - 1].second : nullptr;
    }
    /// Adds `name`, unless it is there; whether it was not.
    bool put(Id name, T value)
    {
        if (find(name))
            return false;
        items_.emplace_back(name, value);
        if (items_.size() * 2 > slots_.size() && items_.size() > kScan) {
            slots_.assign(items_.size() * 4, 0);
            std::size_t n = 1;
            while (n < slots_.size())
                n *= 2;
            slots_.assign(n, 0);
            for (std::size_t i = 0; i < items_.size(); ++i)
                slots_[slot(items_[i].first)] = std::uint32_t(i + 1);
        } else if (!slots_.empty()) {
            slots_[slot(name)] = std::uint32_t(items_.size());
        }
        return true;
    }
    const Vec<std::pair<Id, T>>& items() const noexcept { return items_; }

private:
    static constexpr std::size_t kScan = 8;
    /// Where `name` is in `slots_`, or would be.
    std::size_t slot(Id name) const noexcept
    {
        std::size_t i = name.name() ? name.name()->hash : 0;
        for (;; ++i) {
            i &= slots_.size() - 1;
            if (!slots_[i] || items_[slots_[i] - 1].first == name)
                return i;
        }
    }

    Vec<std::pair<Id, T>> items_;
    Vec<std::uint32_t> slots_;  ///< with more than a few names: a table of their places in `items_`, from 1 on
};

class IdSet
{
public:
    bool count(Id name) const noexcept
    {
        const char* in = const_cast<IdMap<char>&>(map_).find(name);
        return in && *in;
    }
    /// Whether it was not there.
    bool insert(Id name)
    {
        char* in = map_.find(name);
        return in ? !std::exchange(*in, 1) : map_.put(name, 1);
    }
    void insert(const Ids& names)
    {
        for (const Id name : names)
            insert(name);
    }
    void erase(Id name) noexcept
    {
        if (char* in = map_.find(name))
            *in = 0;
    }
    /// The names by their text: the order in which a program can see them made.
    Ids sorted() const
    {
        Ids out;
        for (const auto& [name, in] : map_.items())
            if (in)
                out.push_back(name);
        std::sort(out.begin(), out.end(), [](Id a, Id b) { return a.str() < b.str(); });
        return out;
    }

private:
    IdMap<char> map_;
};

/// The words strict code may not use as names; a test on the length first, since this runs for every name in strict code.
inline bool isStrictReserved(const String& s) noexcept
{
    switch (s.size()) {
        case 3: return s == u"let";
        case 5: return s == u"yield";
        case 6: return s == u"public" || s == u"static";
        case 7: return s == u"package" || s == u"private";
        case 9: return s == u"interface" || s == u"protected";
        case 10: return s == u"implements";
        default: return false;
    }
}

struct Binding
{
    Id name;
    std::uint16_t reg = 0;
    bool boxed = false;
    BKind kind = BKind::Var;
    bool tdz = false;          ///< `LoadUninit` at scope entry: a read before the declaration needs a check
    bool initialized = false;  ///< the declaration has run, on the path being compiled
    /// A binding a module imports (a parameter of the module's function, `Node::importBinding`): the variable holds the
    /// namespace object of the module it comes from, and a read of the name is a read of this property of it.
    Id importName;
    /// A parameter of a sloppy function whose arguments object maps it (`Op::ArgMap`): its index; reads and stores go
    /// through the object, which `Fn::margsName` holds.
    std::int16_t mapIndex = -1;
    Id margs;                 ///< in the scopes around eval code: that variable (none: `Fn::margsName`)
    bool passedOn = false;    ///< a rest parameter that is only passed on (`CodeBlock::kRestRegs`): the register is where its array would be
    bool madeLate = false;    ///< a rest parameter that is only read in branches: so is this one's, and a read makes the array
    bool catchParam = false;  ///< the name of `catch (e)`: a function of a block inside is still a `var` outside it
};

struct Scope
{
    Vec<Binding> bindings;
    std::uint16_t baseTop = 0;
    /// The scope of a `with` statement's body: the hidden variable that holds its object.
    Id withName;

    /// The first binding of this name. A scope of many names (a bundle's module function) is looked up through an index
    /// that takes in the bindings added since the last lookup; bindings are only ever appended.
    Binding* find(Id name)
    {
        if (bindings.size() <= kScan) {
            for (Binding& b : bindings)
                if (b.name == name)
                    return &b;
            return nullptr;
        }
        for (; indexed < bindings.size(); ++indexed)
            index.put(bindings[indexed].name, std::uint32_t(indexed));
        const std::uint32_t* at = index.find(name);
        return at ? &bindings[*at] : nullptr;
    }

private:
    static constexpr std::size_t kScan = 16;
    IdMap<std::uint32_t> index;
    std::size_t indexed = 0;
};
// `scopes_` grows while a `Binding*` of one of its scopes is held: the move keeps the bindings where they are.
static_assert(std::is_nothrow_move_constructible_v<Scope>, "a scope's bindings must stay put when the scopes grow");

struct FusionOverflow
{
};

struct Label
{
    Vec<std::uint32_t> patches;
    Vec<std::uint32_t> patches16;  ///< fused compare-and-jumps
    std::int64_t target = -1;
};

struct TryCtx
{
    const Node* finallyBody = nullptr;
    std::size_t scopeDepth = 0;  ///< the scopes of the try statement: a finally copy sees their names only
    std::size_t jumpDepth = 0;   ///< and what a `break` can leave there
    bool closesIterator = false;  ///< a `for...of` loop: leaving it early closes its iterator
    bool closesAsync = false;     ///< it is a `for await`, which waits for what `return` gives
    bool disposes = false;        ///< a block with `using` declarations: leaving it disposes of `iterReg`'s resources
    bool disposesAsync = false;   ///< ... one of them an `await using`
    std::uint16_t iterReg = 0;  ///< null for the catch part: nothing to run on the way out
    std::uint32_t start = 0;
    Vec<std::pair<std::uint32_t, std::uint32_t>> holes;
};

struct JumpCtx
{
    Ids labels;
    bool isLoop = false;
    bool isSwitch = false;
    Label* breakTo = nullptr;
    Label* continueTo = nullptr;
    std::size_t tryDepth = 0;
    std::size_t breakDepth = 0;  ///< the `tries` a `break` leaves from: a `for...of` closes its iterator on the way out
};

struct Fn
{
    Fn* parent = nullptr;
    CodeBlock* block = nullptr;
    IdSet captured;
    IdSet appended;  ///< the variables that build a string piece by piece (`appendedNames`)
    std::uint32_t serial = 0;   ///< its number in `Name::atomOf`, once it has an atom
    std::uint32_t bound = ~0u;  ///< the last place a label was bound at
    Vec<Scope> scopes;
    std::uint16_t top = 1;
    bool isArrow = false;
    IdSet annexB;   ///< the functions of blocks that are `var`s of this function too (`annexBNames`)
    bool argsPassedOn = false;  ///< `arguments` is only passed on (`appliesList`), and there is no object of it
    bool isProgram = false;
    bool isEval = false;       ///< the text of a direct `eval`: arrow-like, with a completion value
    Id margsName;      ///< a function whose arguments object maps its parameters: the hidden variable that holds the object
    Id evalEnvName;            ///< a sloppy function with a direct `eval` in it: the hidden variable that holds its eval object
    bool isMethodFn = false;   ///< a method, accessor, class constructor or field initialiser: `super.x` is allowed in it
    bool evalOuter = false;    ///< the stand-in for the variables around a direct `eval`
    bool dynamicVars = false;  ///< sloppy eval code: its `var`s and functions go to the caller's eval object or the global
    bool completion = false;   ///< expression statements leave their value in `resultReg`
    Label derivedExit;         ///< a derived constructor: where a `return` goes, to the check of what it returns
    int derivedRet = -1;       ///< and the register with that value
    bool strict = false;
    std::size_t varScope = 0;  ///< the scope `var` and the function's own names live in
    std::uint16_t resultReg = 0;
    Vec<JumpCtx> jumps;
    Vec<TryCtx> tries;
    /// The executors of `new Promise` being compiled in place in this function, innermost last: where a `return` of
    /// one goes, and how many `tries` it leaves alone (`Compiler::promiseInPlace`).
    Vec<std::pair<Label*, std::size_t>> executorReturns;
    std::uint32_t caches = 0;  ///< the caches its code names: made when it is complete (`Compiler::endCode`)
    IdMap<std::uint16_t> upvalIndex;
    PoolMap<Key, std::uint16_t> atomIndex;
    PoolMap<std::uint64_t, std::uint32_t> constIndex;
};

/// A node that stands at no column.
ecmascript::NodePtr newNode(NK kind, std::uint32_t line)
{
    ecmascript::NodePtr n = ecmascript::makeNode(kind, line);
    n->col = 0;
    return n;
}

bool isFunctionNode(const Node& n) noexcept
{
    return n.kind == NK::FunctionExpr || n.kind == NK::ArrowExpr;
}

/// The names a function's nested functions mention, and whether an arrow inside it reads `this`: those variables
/// live in boxes. A name used by any nested function counts, whichever scope declares it, which over-approximates.
///
/// Every function's compile asks this of its body, so what a nested function contributes is kept (`CaptureCache`, by node,
/// as names of one table) and a function nested d deep is walked a few times, not d times.
struct CaptureCache
{
    explicit CaptureCache(ecmascript::NameTable& table) : names(table) {}
    Name* name(std::u16string_view text) { return names.name(text); }
    Name* name(const ecmascript::NameRef& text) { return text.name() && text.name()->only ? text.name() : names.name(text); }

    void unique(Names& list, const Ids& gone, std::size_t from = 0)
    {
        Names out;
        for (const Id g : gone)
            out.push_back(g.name());
        names.unique(list, out, from);
    }

    PoolMap<const Node*, Names> below[2];  ///< by the arrow chain the node is reached with
    ecmascript::NameTable& names;
};

struct FunctionNames;
void capturedWalk(const Node& n, Names& out, bool nested, bool arrowChain, CaptureCache& cache, bool self, FunctionNames* stores = nullptr);

void collectPatternNames(const Node& n, Ids& out);
void collectVars(const Node& n, Ids& out);

/// The names function `n` declares in its own function-level scope, which every reference inside it (a nested function's
/// too) finds there and never in the code around: its simple parameters, its own name when it is a function expression, and
/// the `var`s, function declarations, classes and top-level `let`/`const` of its body. False when a parameter is a pattern
/// or has a default, whose expressions run before the body's names exist.
bool declaredByFunction(const Node& n, Ids& out)
{
    for (const ecmascript::NodePtr& p : n.list)
        if (p->kind != NK::Identifier)
            return false;
    for (const ecmascript::NodePtr& p : n.list)
        out.push_back(p->text);
    if (n.kind == NK::FunctionExpr && n.namedExpr && !n.text.empty())
        out.push_back(n.text);
    if (!n.d || (n.d->kind != NK::Block && n.d->kind != NK::Program))
        return true;
    collectVars(*n.d, out);
    for (const ecmascript::NodePtr& s : n.d->list) {
        if (s->kind == NK::FunctionDecl || s->kind == NK::ClassDecl) {
            out.push_back(s->text);
        } else if (s->kind == NK::VarDecl && s->varKind != VarKind::Var) {
            for (const ecmascript::NodePtr& d : s->list)
                collectPatternNames(*d->a, out);
        }
    }
    return true;
}

/// The names a node at nested depth contributes, with everything inside it.
const Names& capturedBelow(const Node& n, bool arrowChain, CaptureCache& cache)
{
    // Only an arrow passes the arrow chain on to its body: any other boundary has one summary.
    auto& slot = cache.below[arrowChain && n.kind == NK::ArrowExpr ? 1 : 0];
    if (const auto it = slot.find(&n); it != slot.end())
        return it->second;
    if (const ecmascript::FunctionSummary* known = n.extra().known; known && known->names == &cache.names)
        return known->mentioned;
    Names names;
    if (const ecmascript::FunctionSummary* known = n.extra().known) {
        for (const Name* name : known->mentioned)
            names.push_back(cache.name(name->text));
        return slot.emplace(&n, std::move(names)).first->second;
    }
    capturedWalk(n, names, true, arrowChain, cache, true);
    // What the function declares for itself is not captured from outside, whichever scope of its body mentions it.
    Ids own;
    if (isFunctionNode(n) && !declaredByFunction(n, own))
        own.clear();
    cache.unique(names, own);
    names.shrink_to_fit();
    return slot.emplace(&n, std::move(names)).first->second;  // references into an unordered_map survive rehashing
}

/// What `capturedWalk` finds besides for a function whose tree is to go: the names that code in it stores to (`storesToAny`).
struct FunctionNames
{
    Names stored;
    bool any = false;  ///< that may be any name
    Ids bound;
};

bool storesHere(const Node& n, Ids& bound);

void capturedWalk(const Node& n, Names& out, bool nested, bool arrowChain, CaptureCache& cache, bool self, FunctionNames* stores)
{
    checkNativeStack();
    if (stores) {
        if (const ecmascript::FunctionSummary* known = n.hasExtra() ? n.extra().known : nullptr) {
            const bool same = known->names == &cache.names;
            for (Name* name : known->mentioned)
                out.push_back(same ? name : cache.name(name->text));
            for (Name* name : known->stored)
                stores->stored.push_back(same ? name : cache.name(name->text));
            return;
        }
        stores->any |= storesHere(n, stores->bound);
        for (const Id name : stores->bound)
            stores->stored.push_back(name.name());
        stores->bound.clear();
    }
    const bool boundary = isFunctionNode(n) || n.kind == NK::FieldDef || n.kind == NK::StaticBlock;
    // (The decorators of a field are code of the function the class is in, not of the function that runs the field.)
    if (n.kind == NK::FieldDef && n.d && !self)
        capturedWalk(*n.d, out, nested, arrowChain, cache, false, stores);
    // A boundary node adds nothing itself and its children are nested either way, so the summary serves at any depth.
    if (boundary && !self && stores) {
        const std::size_t from = out.size();
        capturedWalk(n, out, true, arrowChain, cache, true, stores);
        Ids own;
        if (isFunctionNode(n) && !declaredByFunction(n, own))
            own.clear();
        cache.unique(out, own, from);
        return;
    }
    if (boundary && !self) {
        const Names& names = capturedBelow(n, arrowChain, cache);
        out.insert(out.end(), names.begin(), names.end());
        return;
    }
    if (n.kind == NK::Identifier && nested)
        out.push_back(cache.name(n.text));
    if ((n.kind == NK::ThisExpr || n.kind == NK::SuperExpr) && nested && arrowChain) {
        out.push_back(cache.name(u"this"));
        out.push_back(cache.name(u"%bound"));
    }
    if (n.kind == NK::NewTarget && nested && arrowChain)
        out.push_back(cache.name(u"%newtarget"));
    // A direct `eval` can name any variable around it, so none of them may live in a bare register.
    if (n.kind == NK::Call && n.a && n.a->kind == NK::Identifier && n.a->text == u"eval") {
        out.push_back(cache.name(u"%all"));
        out.push_back(cache.name(u"%newtarget"));
        out.push_back(cache.name(u"%callee"));  // (for a `super()` in the eval code of a derived constructor)
    }
    // `super()` in an arrow function needs the constructor around it and its new.target.
    if (n.kind == NK::Call && n.a && n.a->kind == NK::SuperExpr && nested && arrowChain) {
        out.push_back(cache.name(u"%callee"));
        out.push_back(cache.name(u"%newtarget"));
    }
    bool childNested = nested, childArrow = arrowChain;
    if (isFunctionNode(n)) {
        childNested = true;
        childArrow = arrowChain && n.kind == NK::ArrowExpr;
    } else if (n.kind == NK::FieldDef || n.kind == NK::StaticBlock) {
        // Run by a function of their own, with `this` of their own.
        childNested = true;
        childArrow = false;
    }
    for (const ecmascript::NodePtr* child : {&n.a, &n.b, &n.c, &n.d})
        if (*child)
            capturedWalk(**child, out, childNested, childArrow, cache, false, stores);
    for (const ecmascript::NodePtr& child : n.list)
        capturedWalk(*child, out, childNested, childArrow, cache, false, stores);
}

void collectCaptured(const Node& n, IdSet& out, CaptureCache& cache)
{
    Names names;
    capturedWalk(n, names, false, true, cache, false);
    cache.unique(names, {});
    for (Name* name : names)
        out.insert(name);
}

/// The names `var` declares in a statement list, looking through blocks but not into functions.
void collectVars(const Node& n, Ids& out);

void collectPatternNames(const Node& n, Ids& out)
{
    checkNativeStack();
    switch (n.kind) {
        case NK::Identifier: out.push_back(n.text); break;
        case NK::AssignPattern: collectPatternNames(*n.a, out); break;
        case NK::RestElement: collectPatternNames(*n.a, out); break;
        case NK::ArrayPattern:
            for (const ecmascript::NodePtr& e : n.list)
                if (e && e->kind != NK::Hole)
                    collectPatternNames(*e, out);
            break;
        case NK::ObjectPattern:
            for (const ecmascript::NodePtr& p : n.list) {
                if (p->kind == NK::RestElement)
                    collectPatternNames(*p->a, out);
                else if (p->b)
                    collectPatternNames(*p->b, out);
            }
            break;
        default: break;
    }
}

void collectVars(const Node& n, Ids& out)
{
    checkNativeStack();
    switch (n.kind) {
        case NK::VarDecl:
            if (n.varKind == VarKind::Var)
                for (const ecmascript::NodePtr& d : n.list)
                    collectPatternNames(*d->a, out);
            break;
        case NK::Block:
        case NK::Program:
        case NK::SwitchCase:
            for (const ecmascript::NodePtr& s : n.list)
                collectVars(*s, out);
            break;
        case NK::Switch:
            for (const ecmascript::NodePtr& s : n.list)
                collectVars(*s, out);
            break;
        case NK::If:
            collectVars(*n.b, out);
            if (n.c)
                collectVars(*n.c, out);
            break;
        case NK::For:
            if (n.a)
                collectVars(*n.a, out);
            if (n.d)
                collectVars(*n.d, out);
            break;
        case NK::ForIn:
        case NK::ForOf:
            if (n.a && n.varKind == VarKind::Var)
                collectPatternNames(*n.a, out);
            collectVars(*n.d, out);
            break;
        case NK::While:
        case NK::DoWhile:
        case NK::Labeled:
        case NK::With:
            collectVars(*n.d, out);
            break;
        case NK::Try:
            collectVars(*n.a, out);
            if (n.c)
                collectVars(*n.c, out);
            if (n.d)
                collectVars(*n.d, out);
            break;
        default: break;
    }
}

/// Whether `arguments` is read by the code of `n`, in arrow functions too, which have none of their own.
bool containsArguments(const Node& n)
{
    checkNativeStack();
    if (n.kind == NK::FunctionExpr)
        return false;
    if (n.kind == NK::Identifier && n.text == u"arguments")
        return true;
    if (const ecmascript::FunctionSummary* known = n.extra().known)
        return std::any_of(known->mentioned.begin(), known->mentioned.end(), [](const Name* name) { return name->text == u"arguments"; });
    for (const ecmascript::NodePtr* child : {&n.a, &n.b, &n.c, &n.d})
        if (*child && containsArguments(**child))
            return true;
    for (const ecmascript::NodePtr& child : n.list)
        if (child && containsArguments(*child))
            return true;
    return false;
}

// Annex B.3.3: a function declared in a block of sloppy code is also a `var` of the function around it, unless a `let`,
// `const` or class of an enclosing block (or the top of the function) would clash with that `var`.
void annexBScan(const Node& s, const IdSet& lexical, IdSet& out);

void annexBList(const ecmascript::NodeList& list, const IdSet& outer, IdSet& out, bool top)
{
    IdSet inner = outer;
    for (const ecmascript::NodePtr& s : list) {
        if ((s->kind == NK::VarDecl && s->varKind != VarKind::Var)) {
            Ids names;
            for (const ecmascript::NodePtr& d : s->list)
                collectPatternNames(*d->a, names);
            inner.insert(names);
        } else if (s->kind == NK::ClassDecl || (!top && s->kind == NK::FunctionDecl)) {
            inner.insert(s->text);
        }
    }
    if (!top)
        for (const ecmascript::NodePtr& s : list)
            if (s->kind == NK::FunctionDecl && s->a && !s->a->isGenerator && !s->a->isAsync && !outer.count(s->text))
                out.insert(s->text);
    for (const ecmascript::NodePtr& s : list)
        annexBScan(*s, inner, out);
}

void annexBSub(const ecmascript::NodePtr& body, const IdSet& lexical, IdSet& out)
{
    if (!body)
        return;
    if (body->kind == NK::FunctionDecl) {
        // `if (x) function f() {}`: a block of its own.
        if (body->a && !body->a->isGenerator && !body->a->isAsync && !lexical.count(body->text))
            out.insert(body->text);
        return;
    }
    annexBScan(*body, lexical, out);
}

void annexBScan(const Node& s, const IdSet& lexical, IdSet& out)
{
    checkNativeStack();
    switch (s.kind) {
        case NK::Block: annexBList(s.list, lexical, out, false); break;
        case NK::If:
            annexBSub(s.b, lexical, out);
            annexBSub(s.c, lexical, out);
            break;
        case NK::For:
        case NK::ForIn:
        case NK::ForOf: {
            IdSet inner = lexical;
            Ids names;
            if (s.kind == NK::For && s.a && s.a->kind == NK::VarDecl && s.a->varKind != VarKind::Var)
                for (const ecmascript::NodePtr& d : s.a->list)
                    collectPatternNames(*d->a, names);
            if (s.kind != NK::For && s.a && s.varKind != VarKind::None && s.varKind != VarKind::Var)
                collectPatternNames(*s.a, names);
            inner.insert(names);
            annexBSub(s.d, inner, out);
            break;
        }
        case NK::While:
        case NK::DoWhile:
        case NK::Labeled:
        case NK::With: annexBSub(s.d, lexical, out); break;
        case NK::Try: {
            annexBSub(s.a, lexical, out);
            // (The name of `catch (e)` is no obstacle; the names of a pattern are.)
            IdSet inner = lexical;
            if (s.b && s.b->kind != NK::Identifier) {
                Ids names;
                collectPatternNames(*s.b, names);
                inner.insert(names);
            }
            annexBSub(s.c, inner, out);
            annexBSub(s.d, lexical, out);
            break;
        }
        case NK::Switch: {
            IdSet inner = lexical;
            for (const ecmascript::NodePtr& c : s.list)
                for (const ecmascript::NodePtr& st : c->list) {
                    if (st->kind == NK::VarDecl && st->varKind != VarKind::Var) {
                        Ids names;
                        for (const ecmascript::NodePtr& d : st->list)
                            collectPatternNames(*d->a, names);
                        inner.insert(names);
                    } else if (st->kind == NK::ClassDecl || st->kind == NK::FunctionDecl) {
                        inner.insert(st->text);
                    }
                }
            for (const ecmascript::NodePtr& c : s.list)
                for (const ecmascript::NodePtr& st : c->list) {
                    if (st->kind == NK::FunctionDecl && st->a && !st->a->isGenerator && !st->a->isAsync && !lexical.count(st->text))
                        out.insert(st->text);
                    annexBScan(*st, inner, out);
                }
            break;
        }
        default: break;
    }
}

/// The names of the functions in blocks of `body` that are `var`s too, for sloppy code.
void annexBNames(const ecmascript::NodeList& body, IdSet& out)
{
    IdSet top;
    annexBList(body, top, out, true);
}

bool mentions(const Node& n, Id name)
{
    checkNativeStack();
    if (n.kind == NK::Identifier && n.text == name)
        return true;
    if (const ecmascript::FunctionSummary* known = n.extra().known)
        return std::any_of(known->mentioned.begin(), known->mentioned.end(), [&](const Name* m) { return m->text == name; });
    for (const ecmascript::NodePtr* child : {&n.a, &n.b, &n.c, &n.d})
        if (*child && mentions(**child, name))
            return true;
    for (const ecmascript::NodePtr& child : n.list)
        if (child && mentions(*child, name))
            return true;
    return false;
}

/// Whether an expression that pattern `n` runs, a default or a computed key, reads `name`.
bool patternReads(const Node& n, Id name)
{
    checkNativeStack();
    if (n.kind == NK::AssignPattern)
        return mentions(*n.b, name) || patternReads(*n.a, name);
    if (n.kind == NK::RestElement)
        return patternReads(*n.a, name);
    if (n.kind == NK::Property)
        return (n.computed && n.a && mentions(*n.a, name)) || (n.b && patternReads(*n.b, name));
    return (n.kind == NK::ArrayPattern || n.kind == NK::ObjectPattern) &&
           std::any_of(n.list.begin(), n.list.end(), [&](const ecmascript::NodePtr& e) { return e && patternReads(*e, name); });
}

/// Whether pattern `n` runs an expression while its names are given their values: a default, or a computed key.
bool patternEvaluates(const Node& n)
{
    checkNativeStack();
    if (n.kind == NK::AssignPattern)
        return true;
    if (n.kind == NK::RestElement)
        return patternEvaluates(*n.a);
    for (const ecmascript::NodePtr& e : n.list) {
        if (n.kind == NK::ArrayPattern && e && patternEvaluates(*e))
            return true;
        if (n.kind == NK::ObjectPattern &&
            (e->kind == NK::RestElement ? patternEvaluates(*e->a) : e->computed || (e->b && patternEvaluates(*e->b))))
            return true;
    }
    return false;
}

/// `f.apply(that, name)`.
bool appliesList(const Node& n, Id name)
{
    return n.kind == NK::Call && !n.optional && n.a && n.a->kind == NK::Member && !n.a->computed && !n.a->optional && n.a->text == u"apply" &&
           n.a->a && n.a->a->kind != NK::SuperExpr && n.list.size() == 2 && n.list[0] && n.list[0]->kind != NK::Spread && n.list[1] &&
           n.list[1]->kind == NK::Identifier && n.list[1]->text == name;
}

/// Whether the rest parameter `name` is only passed on in `n`, each time as the last argument of a call and the only spread
/// one, or as the list of `f.apply(that, name)`: `calls` counts them. (Not looked for inside functions: `Fn::captured` tells of
/// those.)
bool onlyPassedOn(const Node& n, Id name, unsigned& calls)
{
    checkNativeStack();
    if (n.kind == NK::Identifier || n.kind == NK::FunctionDecl || n.kind == NK::ClassDecl) {
        if (n.text == name)
            return false;
    }
    if (n.kind == NK::With)
        return false;
    if (isFunctionNode(n))
        return true;
    std::size_t args = n.list.size();
    if ((n.kind == NK::Call || n.kind == NK::NewExpr) && args && n.list.back() && n.list.back()->kind == NK::Spread && !n.list.back()->declared &&
        n.list.back()->a->kind == NK::Identifier && n.list.back()->a->text == name) {
        for (std::size_t i = 0; i + 1 < args; ++i)
            if (!n.list[i] || n.list[i]->kind == NK::Spread)
                return false;
        ++calls;
        --args;
    } else if (appliesList(n, name)) {
        ++calls;
        --args;
    }
    for (const ecmascript::NodePtr* child : {&n.a, &n.b, &n.c, &n.d})
        if (*child && !onlyPassedOn(**child, name, calls))
            return false;
    for (std::size_t i = 0; i < args; ++i)
        if (n.list[i] && !onlyPassedOn(*n.list[i], name, calls))
            return false;
    return true;
}

/// Whether `arguments` is only passed on in `n`, each time so: `calls` counts them. (As `onlyPassedOn`.)
bool onlyApplies(const Node& n, unsigned& calls)
{
    checkNativeStack();
    if ((n.kind == NK::Identifier || n.kind == NK::FunctionDecl || n.kind == NK::ClassDecl) && n.text == u"arguments")
        return false;
    if (n.kind == NK::With)
        return false;
    if (isFunctionNode(n))
        return true;
    std::size_t args = n.list.size();
    if (appliesList(n, Id(u"arguments"))) {
        ++calls;
        --args;
    }
    for (const ecmascript::NodePtr* child : {&n.a, &n.b, &n.c, &n.d})
        if (*child && !onlyApplies(**child, calls))
            return false;
    for (std::size_t i = 0; i < args; ++i)
        if (n.list[i] && !onlyApplies(*n.list[i], calls))
            return false;
    return true;
}

/// Whether evaluating a node can assign to a variable of this function.
bool hasAssignment(const Node& n)
{
    checkNativeStack();
    if (n.kind == NK::Assign || n.kind == NK::Update)
        return true;
    if (isFunctionNode(n))
        return false;
    for (const ecmascript::NodePtr* child : {&n.a, &n.b, &n.c, &n.d})
        if (*child && hasAssignment(**child))
            return true;
    for (const ecmascript::NodePtr& child : n.list)
        if (child && hasAssignment(*child))
            return true;
    return false;
}

/// Whether evaluating a node can assign to the variable `name` of this function by an assignment or update in the node
/// itself (an assignment to a member, or to another name, cannot).
bool assignsName(const Node& n, Id name)
{
    checkNativeStack();
    if (n.kind == NK::Assign || n.kind == NK::Update) {
        if (!n.a || (n.a->kind != NK::Member && n.a->kind != NK::Identifier))
            return true;
        if (n.a->kind == NK::Identifier && n.a->text == name)
            return true;
    }
    if (isFunctionNode(n))
        return false;
    for (const ecmascript::NodePtr* child : {&n.a, &n.b, &n.c, &n.d})
        if (*child && assignsName(**child, name))
            return true;
    for (const ecmascript::NodePtr& child : n.list)
        if (child && assignsName(*child, name))
            return true;
    return false;
}

/// Whether the value of `first`, evaluated into a register it may share with a local, is still that value after `later`
/// runs: a name only an assignment in `later` itself can change (a local that a closure writes is in a box, and is read
/// into a register of its own).
bool stableAcross(const Node& first, const Node& later)
{
    return first.kind == NK::Identifier ? !assignsName(later, first.text) : !hasAssignment(later);
}

/// Whether the text says that a node makes a string: a string literal, a template, or a sum with one of them.
bool makesString(const Node& n)
{
    if (n.kind == NK::Binary && n.op == Tok::Plus)
        return makesString(*n.a) || makesString(*n.b);
    return n.kind == NK::StringLit || n.kind == NK::TemplateLit;
}

/// The names this function's own code adds to (`s += x`, `s = s + x`), and those it gives a string.
void appendedNames(const Node& n, IdSet& added, IdSet& strings)
{
    checkNativeStack();
    if (n.kind == NK::Assign && n.a->kind == NK::Identifier) {
        const bool plain = n.op == Tok::Assign;
        const Node* sum = plain && n.b->kind == NK::Binary && n.b->op == Tok::Plus ? n.b.get() : nullptr;
        while (sum && sum->a->kind == NK::Binary && sum->a->op == Tok::Plus)  // (`s = s + '-' + x`)
            sum = sum->a.get();
        if (n.op == Tok::PlusAssign || (sum && sum->a->kind == NK::Identifier && sum->a->text == n.a->text))
            added.insert(n.a->text);
        if ((plain || n.op == Tok::PlusAssign) && makesString(*n.b))
            strings.insert(n.a->text);
    }
    if (n.kind == NK::VarDecl)
        for (const ecmascript::NodePtr& d : n.list)
            if (d->a && d->a->kind == NK::Identifier && d->b && makesString(*d->b))
                strings.insert(d->a->text);
    if (isFunctionNode(n))
        return;
    for (const ecmascript::NodePtr* child : {&n.a, &n.b, &n.c, &n.d})
        if (*child)
            appendedNames(**child, added, strings);
    for (const ecmascript::NodePtr& child : n.list)
        if (child)
            appendedNames(*child, added, strings);
}

/// Whether a direct `eval` call is in this function's own code: its parameters and body, not a function inside them.
bool containsDirectEval(const Node& n)
{
    checkNativeStack();
    if (n.kind == NK::Call && n.a && n.a->kind == NK::Identifier && n.a->text == u"eval")
        return true;
    if (isFunctionNode(n) || n.kind == NK::FieldDef || n.kind == NK::StaticBlock)
        return false;
    for (const ecmascript::NodePtr* child : {&n.a, &n.b, &n.c, &n.d})
        if (*child && containsDirectEval(**child))
            return true;
    for (const ecmascript::NodePtr& child : n.list)
        if (child && containsDirectEval(*child))
            return true;
    return false;
}

bool isEvalEnvName(const String& name) { return name.size() > 9 && name.compare(0, 9, u"%evalenv#") == 0; }

/// Whether `arguments` is read in a function's body or in an arrow inside it (not in another function, which has its own).
bool usesArguments(const Node& n)
{
    checkNativeStack();
    if (n.kind == NK::Identifier && n.text == u"arguments")
        return true;
    if (n.kind == NK::FunctionExpr)
        return false;
    for (const ecmascript::NodePtr* child : {&n.a, &n.b, &n.c, &n.d})
        if (*child && usesArguments(**child))
            return true;
    for (const ecmascript::NodePtr& child : n.list)
        if (child && usesArguments(*child))
            return true;
    return false;
}

/// The names a target binds: of an assignment, a declaration or the head of a `for`-`in`/`of`. A member expression binds none.
void targetNames(const Node& n, Ids& out)
{
    checkNativeStack();
    switch (n.kind) {
    case NK::Identifier:
        out.push_back(n.text);
        return;
    case NK::ArrayPattern: case NK::ObjectPattern: case NK::ArrayLit: case NK::ObjectLit: case NK::VarDecl:
        for (const ecmascript::NodePtr& child : n.list)
            if (child)
                targetNames(*child, out);
        return;
    case NK::Property:
        if (n.b)
            targetNames(*n.b, out);
        else if (n.a)
            targetNames(*n.a, out);
        return;
    case NK::AssignPattern: case NK::RestElement: case NK::Spread: case NK::Declarator:
        if (n.a)
            targetNames(*n.a, out);
        return;
    default:
        return;
    }
}

/// The names that node `n` itself stores to. True for one that may store to any: a direct `eval`, a `with`.
bool storesHere(const Node& n, Ids& bound)
{
    switch (n.kind) {
    case NK::Assign: case NK::Update: case NK::ForIn: case NK::ForOf:
        if (n.a)
            targetNames(*n.a, bound);
        break;
    case NK::Declarator:
        if (n.a && n.b)
            targetNames(*n.a, bound);
        break;
    case NK::FunctionDecl:
        bound.push_back(n.text);
        break;
    case NK::With:
        return true;
    case NK::Call:
        if (n.a && n.a->kind == NK::Identifier && n.a->text == u"eval")
            return true;
        break;
    default:
        break;
    }
    return false;
}

/// Whether code in `n`, the functions inside it too, may store to a variable whose name `hit` is true for: an assignment,
/// `++`, a `for` head, a `var` with a value, a function declaration, or a direct `eval` or `with`.
template <class Hit>
bool storesToAny(const Node& n, const Hit& hit)
{
    checkNativeStack();
    if (const ecmascript::FunctionSummary* known = n.extra().known)
        return std::any_of(known->stored.begin(), known->stored.end(), [&](const Name* name) { return hit(name->text); });
    Ids bound;
    if (storesHere(n, bound))
        return true;
    for (const Id b : bound)
        if (hit(b))
            return true;
    for (const ecmascript::NodePtr* child : {&n.a, &n.b, &n.c, &n.d})
        if (*child && storesToAny(**child, hit))
            return true;
    for (const ecmascript::NodePtr& child : n.list)
        if (child && storesToAny(*child, hit))
            return true;
    return false;
}

/// The same for a variable of one of `names` (a parameter).
bool storesTo(const Node& n, const Ids& names)
{
    return storesToAny(n, [&](Id b) { return std::find(names.begin(), names.end(), b) != names.end(); });
}

bool isArgumentsName(const Node& n)
{
    return n.kind == NK::Identifier && n.text == u"arguments";
}

/// Whether a target holds a member of `arguments` (`[arguments[0]] = x`).
bool targetsArguments(const Node& n)
{
    checkNativeStack();
    if (n.kind == NK::Member)
        return n.a && isArgumentsName(*n.a);
    for (const ecmascript::NodePtr* child : {&n.a, &n.b})
        if (*child && targetsArguments(**child))
            return true;
    for (const ecmascript::NodePtr& child : n.list)
        if (child && targetsArguments(*child))
            return true;
    return false;
}

/// Whether the arguments object of a function (`arguments` in its body and its arrows) may be written or reach other
/// code: anything but reads of its members. `f.apply(t, arguments)` and `x.slice.call(arguments, ...)` (as
/// `Array.prototype.slice.call(arguments)`) copy the elements and count as reads.
bool argumentsEscape(const Node& n)
{
    checkNativeStack();
    if (n.kind == NK::FunctionExpr)
        return false;  // its own arguments
    if (isArgumentsName(n))
        return true;  // bare: passed, kept, returned, called with
    if (n.kind == NK::Member && n.a && isArgumentsName(*n.a))
        return n.computed && n.b && argumentsEscape(*n.b);
    if ((n.kind == NK::Assign || n.kind == NK::Update || n.kind == NK::ForIn || n.kind == NK::ForOf ||
         (n.kind == NK::Unary && n.op == Tok::Delete)) &&
        n.a && targetsArguments(*n.a))
        return true;
    if (n.kind == NK::Call && n.a && n.a->kind == NK::Member) {
        const Node& callee = *n.a;
        if (callee.a && isArgumentsName(*callee.a))
            return true;  // `arguments.f()`: the object is `this`
        const bool slice = callee.a && callee.a->kind == NK::Member && !callee.a->computed && callee.a->text == u"slice";
        if (!callee.computed && (callee.text == u"apply" || (callee.text == u"call" && slice))) {
            const std::size_t copied = callee.text == u"apply" ? 1 : 0;
            if (callee.a && argumentsEscape(*callee.a))
                return true;
            for (std::size_t k = 0; k < n.list.size(); ++k)
                if (n.list[k] && !(k == copied && isArgumentsName(*n.list[k])) && argumentsEscape(*n.list[k]))
                    return true;
            return false;
        }
    }
    for (const ecmascript::NodePtr* child : {&n.a, &n.b, &n.c, &n.d})
        if (*child && argumentsEscape(**child))
            return true;
    for (const ecmascript::NodePtr& child : n.list)
        if (child && argumentsEscape(*child))
            return true;
    return false;
}

/// `arguments.length`, read as written: no computed key, no `?.`.
bool isArgumentsLength(const Node& n)
{
    return n.kind == NK::Member && !n.computed && !n.optional && n.a && n.a->kind == NK::Identifier &&
           n.a->text == u"arguments" && n.text == u"length";
}

/// The k of `arguments[k]`, a number below 16 as it is written; -1 for anything else.
int argumentAt(const Node& n)
{
    if (n.kind != NK::Member || !n.computed || n.optional || !n.a || n.a->kind != NK::Identifier || n.a->text != u"arguments" || !n.b ||
        n.b->kind != NK::NumberLit || !(n.b->number >= 0 && n.b->number < 16) || n.b->number != int(n.b->number))
        return -1;
    return int(n.b->number);
}

/// Whether every `arguments` a function's body names (outside the functions inside it) is a read of `arguments.length` or of
/// `arguments[k]` (`argumentAt`; bit k of `at` is set): none in an arrow or a pattern (`nested`), none written, deleted,
/// counted up or called.
bool onlyArgumentsRead(const Node& n, bool nested, std::uint32_t& at)
{
    checkNativeStack();
    if (n.kind == NK::FunctionExpr)
        return true;
    if (n.kind == NK::Identifier)
        return n.text != u"arguments";
    const auto inPlace = [](const Node& m) { return isArgumentsLength(m) || argumentAt(m) >= 0; };
    if (inPlace(n)) {
        if (const int k = argumentAt(n); k >= 0)
            at |= 1u << k;
        return !nested;
    }
    // Called (`arguments.length()`, a tagged template): the call compiles its receiver, the bare `arguments`.
    if (n.kind == NK::Call && n.a && inPlace(*n.a))
        return false;
    if ((n.kind == NK::Assign || n.kind == NK::Update || n.kind == NK::ForIn || n.kind == NK::ForOf ||
         (n.kind == NK::Unary && n.op == Tok::Delete)) &&
        n.a && inPlace(*n.a))
        return false;
    const bool inner = nested || n.kind == NK::ArrowExpr || n.kind == NK::ArrayPattern || n.kind == NK::ObjectPattern ||
                       n.kind == NK::AssignPattern || n.kind == NK::RestElement;
    for (const ecmascript::NodePtr* child : {&n.a, &n.b, &n.c, &n.d})
        if (*child && !onlyArgumentsRead(**child, inner, at))
            return false;
    for (const ecmascript::NodePtr& child : n.list)
        if (child && !onlyArgumentsRead(*child, inner, at))
            return false;
    return true;
}

bool usesSuper(const Node& n)
{
    checkNativeStack();
    if (n.kind == NK::SuperExpr)
        return true;
    if (n.kind == NK::FunctionExpr)
        return false;
    if (n.kind == NK::Call && n.a && n.a->kind == NK::Identifier && n.a->text == u"eval")
        return true;  // a direct eval may say `super` too
    for (const ecmascript::NodePtr* child : {&n.a, &n.b, &n.c, &n.d})
        if (*child && usesSuper(**child))
            return true;
    for (const ecmascript::NodePtr& child : n.list)
        if (child && usesSuper(*child))
            return true;
    return false;
}

/// The same for the function `fn` itself: its body and the default values of its parameters.
bool functionUsesSuper(const Node& fn)
{
    if (const ecmascript::FunctionSummary* known = fn.extra().known)
        return known->usesSuper;
    if (fn.d && usesSuper(*fn.d))
        return true;
    for (const ecmascript::NodePtr& p : fn.list)
        if (p && usesSuper(*p))
            return true;
    return false;
}

/// Whether the member or call chain `n` has an optional link (`?.`) in it.
bool hasOptionalLink(const Node& n)
{
    checkNativeStack();
    for (const Node* p = &n; p; p = p->a.get()) {
        if (p->optional)
            return true;
        if (p->kind != NK::Member && p->kind != NK::Call)
            return false;
    }
    return false;
}

/// The parameters of function `n` before a rest parameter, which arrive in registers of their own (the rest are taken from the
/// arguments array), and its `length`.
std::pair<std::uint16_t, std::uint16_t> parametersOf(const Node& n)
{
    if (const ecmascript::FunctionSummary* known = n.extra().known)
        return {known->nparams, known->length};
    const auto rest = std::find_if(n.list.begin(), n.list.end(), [](const ecmascript::NodePtr& p) { return p->kind == NK::RestElement; });
    const auto end = std::find_if(n.list.begin(), rest, [](const ecmascript::NodePtr& p) { return p->kind == NK::AssignPattern; });
    return {std::uint16_t(rest - n.list.begin()), std::uint16_t(end - n.list.begin())};
}

bool hasUseStrict(const Node& body)
{
    for (const ecmascript::NodePtr& s : body.list) {
        if (s->kind != NK::ExprStatement || !s->a || s->a->kind != NK::StringLit)
            return false;
        if (s->a->text == u"use strict" && !s->a->computed)  // (written with an escape, it is no directive)
            return true;
    }
    return false;
}

/// Whether evaluating a node can neither change a variable nor call anything.
bool isPure(const Node& n) noexcept
{
    switch (n.kind) {
        case NK::NumberLit:
        case NK::StringLit:
        case NK::BoolLit:
        case NK::NullLit:
        case NK::Identifier:
        case NK::ThisExpr: return true;
        case NK::FunctionExpr:
        case NK::ArrowExpr: return true;
        default: return false;
    }
}

/// Whether the body of an arrow or anonymous function expression may be compiled as a block of the function around it:
/// nothing in it declares a name for the whole function (`var`, a function declaration), no direct `eval` looks at its
/// scope, and a non-arrow function does not use its own `this`, `super`, `new.target` or `arguments`.
bool executorFits(const Node& n, bool isArrow = true)
{
    checkNativeStack();
    if (n.kind == NK::FunctionDecl || (n.kind == NK::VarDecl && n.varKind == VarKind::Var))
        return false;
    if (n.kind == NK::Call && n.a && n.a->kind == NK::Identifier && n.a->text == u"eval")
        return false;
    if (!isArrow) {
        if (n.kind == NK::ThisExpr || n.kind == NK::SuperExpr || n.kind == NK::NewTarget ||
            (n.kind == NK::Identifier && n.text == u"arguments"))
            return false;
        if (n.kind == NK::FunctionExpr || n.kind == NK::FieldDef || n.kind == NK::StaticBlock)
            return true;
    } else if (isFunctionNode(n) || n.kind == NK::FieldDef || n.kind == NK::StaticBlock) {
        return true;
    }
    for (const ecmascript::NodePtr* child : {&n.a, &n.b, &n.c, &n.d})
        if (*child && !executorFits(**child, isArrow))
            return false;
    for (const ecmascript::NodePtr& child : n.list)
        if (child && !executorFits(*child, isArrow))
            return false;
    return true;
}

/// How `name`, a parameter of an executor, is used in `n`: bit 0 as the callee of a plain call in the executor itself
/// (`name(x)`, no spread, not optional), bit 1 read in any other way, bit 2 assigned, declared again, or bound by a
/// pattern (a binding is a write).
void executorUses(const Node& n, Id name, unsigned& out, bool nested, bool binding)
{
    checkNativeStack();
    if (n.kind == NK::Identifier) {
        if (n.text == name)
            out |= binding ? 4u : 2u;
        return;
    }
    if ((n.kind == NK::ClassExpr || n.kind == NK::ClassDecl || n.kind == NK::FunctionExpr || n.kind == NK::FunctionDecl) &&
        n.text == name)
        out |= 4u;
    if (const ecmascript::FunctionSummary* known = n.extra().known) {
        const auto in = [&](const Names& names) {
            return std::any_of(names.begin(), names.end(), [&](const Name* m) { return m->text == name; });
        };
        out |= (in(known->mentioned) ? 2u : 0u) | (in(known->stored) ? 4u : 0u);
        return;
    }
    if (n.kind == NK::Call && !nested && !n.optional && n.a && n.a->kind == NK::Identifier && n.a->text == name) {
        bool spread = false;
        for (const ecmascript::NodePtr& arg : n.list)
            spread = spread || (arg && arg->kind == NK::Spread);
        out |= spread ? 2u : 1u;
        for (const ecmascript::NodePtr& arg : n.list)
            if (arg)
                executorUses(*arg, name, out, nested, false);
        return;
    }
    const bool inner = nested || isFunctionNode(n) || n.kind == NK::FieldDef || n.kind == NK::StaticBlock;
    if (isFunctionNode(n))
        for (const ecmascript::NodePtr& p : n.list)
            if (p)
                executorUses(*p, name, out, true, true);
    // What a declaration, an assignment, a catch clause or a loop head binds.
    const bool bindsA = n.kind == NK::Declarator || n.kind == NK::Assign || n.kind == NK::ForIn || n.kind == NK::ForOf ||
                        n.kind == NK::Update || n.kind == NK::AssignPattern || n.kind == NK::RestElement;
    for (const ecmascript::NodePtr* child : {&n.a, &n.b, &n.c, &n.d}) {
        if (!*child)
            continue;
        const bool bind = (bindsA && child == &n.a) || (n.kind == NK::Try && child == &n.b) ||
                          ((n.kind == NK::ArrayPattern || n.kind == NK::ObjectPattern) && binding) ||
                          (n.kind == NK::Property && binding && child == &n.b);
        executorUses(**child, name, out, inner, bind);
    }
    if (!isFunctionNode(n))
        for (const ecmascript::NodePtr& child : n.list)
            if (child)
                executorUses(*child, name, out, inner,
                             binding && (n.kind == NK::ArrayPattern || n.kind == NK::ObjectPattern));
}

/// Whether every use of `name` in `n` (not looked for inside functions) is in a branch, and in no loop.
bool onlyInBranches(const Node& n, Id name, bool branch = false)
{
    checkNativeStack();
    if (n.kind == NK::Identifier && n.text == name)
        return branch;
    if (isFunctionNode(n))
        return true;
    const bool loop = n.kind == NK::For || n.kind == NK::ForIn || n.kind == NK::ForOf || n.kind == NK::While || n.kind == NK::DoWhile;
    const bool splits = n.kind == NK::If || n.kind == NK::Conditional || n.kind == NK::Logical;
    if (loop) {
        unsigned uses = 0;
        executorUses(n, name, uses, false, false);
        return !uses;
    }
    for (const ecmascript::NodePtr* child : {&n.a, &n.b, &n.c, &n.d})
        if (*child && !onlyInBranches(**child, name, branch || (splits && child != &n.a)))
            return false;
    for (const ecmascript::NodePtr& child : n.list)
        if (child && !onlyInBranches(*child, name, branch))
            return false;
    return true;
}

/// The bytes of a program that leaves functions to compile.
std::size_t lazyProgramBytes() noexcept
{
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
    // SCRIPT_VM_LAZY=1: every function that qualifies, whatever the sizes, so the test suites run through the stubs.
    // SCRIPT_VM_LAZY=0: none.
    if (const char* t = std::getenv("SCRIPT_VM_LAZY"); t && (*t == '1' || *t == '0'))
        return *t == '1' ? 0 : ~std::size_t(0);
#endif
    return ecmascript::FunctionTexts::kLateBytes;
}

/// The bytes of a program whose functions are read without a tree (`ecmascript::PreParser`), and left to compile if that finds
/// nothing wrong. So a program too small for `lazyProgramBytes` has each error reported when it always was.
std::size_t skimProgramBytes(std::size_t bytes) noexcept
{
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
    // SCRIPT_VM_LAZY=2: every program, and every function in it.
    if (const char* t = std::getenv("SCRIPT_VM_LAZY"); t && *t >= '0' && *t <= '2')
        return *t == '0' ? ~std::size_t(0) : 0;
#endif
    return bytes;
}

/// The table for the functions of a program.
std::shared_ptr<ecmascript::ProgramFunctions> programFunctions()
{
    auto functions = std::allocate_shared<ecmascript::ProgramFunctions>(PoolAlloc<ecmascript::ProgramFunctions>());
    functions->least = ecmascript::FunctionTexts::kFunctionBytes;
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
    if (const char* t = std::getenv("SCRIPT_VM_LAZY"); t && (*t == '1' || *t == '2'))
        functions->least = 0;
#endif
    return functions;
}

/// Whether `n`, with the names `names` it and what it contains mention, can be parsed again by itself and mean the same, and
/// has `least` bytes.
bool mayWait(const Node& n, const Names& names, std::size_t least)
{
    const bool arrow = n.kind == NK::ArrowExpr;
    // An arrow with a body in braces is parsed again from its text; one with an expression for a body can end where the
    // context decides (`in` in a `for` head), and one that names `super` needs the method around it.
    if ((n.kind != NK::FunctionExpr && !arrow) || (arrow && (n.arrowExprBody || functionUsesSuper(n))) || (n.isMethod && !n.extra().known) ||
        n.propKind == PropKind::Constructor || n.propKind == PropKind::Getter || n.propKind == PropKind::Setter || (!n.d && !n.extra().known))
        return false;
    if (n.srcEnd <= n.srcStart || n.srcEnd < n.srcStart + least)
        return false;
    for (const Name* name : names)
        if (!name->text.empty() && name->text[0] == u'%' && name->text != u"%newtarget")
            return false;  // `%all` (a direct `eval` inside), `%callee` and the hidden names of classes and derived constructors
    return true;
}

class Compiler
{
public:
    Compiler(VM& vm, std::string_view file, std::shared_ptr<const std::string_view> source, bool lazy = false, bool typescript = false,
             bool hostScope = false, std::shared_ptr<ecmascript::ProgramFunctions> functions = nullptr)
        : vm_(vm), ctx_(vm.ctx), file_(std::allocate_shared<const String>(PoolAlloc<String>(), fromUtf8(file))), source_(std::move(source)), lazy_(lazy), typescript_(typescript), hostScope_(hostScope),
          functions_(functions ? std::move(functions) : programFunctions())
    {
    }

    /// Fill `stub` from `n`, the function parsed again from its text.
    void resume(const Node& n, CodeBlock* stub);

    CodeBlock* program(const Node& program);
    CodeBlock* evalProgram(const Node& program, const Ids& names, bool strict, std::uint8_t home,
                           const Vec<std::uint16_t>& depths, const Ids& params,
                           const Vec<std::uint8_t>& flags, const Vec<EvalMapped>& mapped)
    {
        evalMapped_ = &mapped;
        evalHome_ = (home & 1) != 0;
        evalDerived_ = (home & 2) != 0;
        evalFlags_ = &flags;
        for (std::size_t i = 0; i < flags.size(); ++i)
            if (flags[i] & EvalVar::kOuter)
                evalOuters_.insert(names[i]);
        for (std::size_t i = 0; i < flags.size(); ++i)
            if (flags[i] & EvalVar::kCatch)
                evalCatch_.insert(names[i]);
        return evalOnce(program, names, strict, depths, params);
    }

private:
    VM& vm_;
    ContextImpl& ctx_;
    ContextImpl::NoCollectScope noCollect_{ctx_};  ///< the names and constants of the blocks being made are in tables of this
    std::shared_ptr<const String> file_;
    std::shared_ptr<const std::string_view> source_;
    Fn* fn_ = nullptr;
    std::uint32_t line_ = 0;
    std::uint32_t col_ = 0;  ///< the column of what is being compiled (0: not known)
    Label* chain_ = nullptr;
    bool chainUsed_ = false;
    bool noFuse_ = false;
    bool looked_ = false;  ///< the variable about to be read is only looked at (`exprLooked`)
    bool lazy_ = false;                ///< functions that qualify are left as stubs (`lazyStub`)
    bool typescript_ = false;          ///< the source is TypeScript: what a stub records for its second parse
    bool hostScope_ = false;           ///< `CodeBlock::kHostScope`
    PoolSet<const Node*> calledAtOnce_;  ///< function expressions called where they stand: compiled at once
    bool discard_ = false;  ///< the expression about to be compiled has its value thrown away
    std::shared_ptr<ecmascript::ProgramFunctions> functions_;  ///< `LazyInfo::functions`
    CaptureCache captures_{ecmascript::TreeMemory::current().names()};  ///< what each nested function captures, by node, for the whole tree being compiled

    // ---------------------------------------------------------------- emit ---
    std::uint32_t pc() const noexcept { return std::uint32_t(fn_->block->code.size()); }

    void emit(Op op, std::uint32_t a = 0, std::uint32_t b = 0, std::uint32_t c = 0)
    {
        if (a > 0xFFFF || b > 0xFFFF || c > 0xFFFF)
            throw Error(ErrorCode::NotSupported, "vm core: function too large (operand over 65535)");
        fn_->block->code.push_back(Ins::make(op, std::uint16_t(a), std::uint16_t(b), std::uint16_t(c)));
        fn_->block->lines.push_back(packPosition(line_, col_));
    }

    /// A property instruction and the word after it that names its cache.
    void emitCached(Op op, std::uint32_t a, std::uint32_t b, std::uint32_t c, std::uint32_t field = 0)
    {
        emit(op, a, b, c);
        emit(Op::Cache, fn_->caches < kNoCache ? fn_->caches++ : kNoCache, field);
    }

    /// Before the first instruction of `block`, and after the last one of `f`: the arrays that grow with the code are filled
    /// in memory that was used before, and the block gets a copy of the right size.
    void beginCode(CodeBlock* block)
    {
        if (!vm_.spareArrays)
            vm_.spareArrays = std::allocate_shared<internal::Vec<VM::CodeArrays>>(PoolAlloc<internal::Vec<VM::CodeArrays>>());
        if (vm_.spareArrays->empty())
            return;
        swapArrays(block, vm_.spareArrays->back());
        vm_.spareArrays->pop_back();
    }
    /// Object literals get room in their cells for the names that the code after them gives them too (`const o = {}; o.a = 1;`).
    static void roomForLater(CodeBlock& block)
    {
        constexpr std::uint32_t kLook = 4000, kSome = 7, kMost = kMostInPlace;  // (instructions; names, where some may not be given; names)
        std::size_t left = 40000;  // (looks at instructions, in a function of many literals)
        for (std::size_t at = 0; at < block.code.size(); ++at) {
            if (block.code[at].opcode() != Op::NewObject || block.code[at].c != 0)
                continue;
            std::uint32_t in[2] = {block.code[at].a, block.code[at].a}, n = 0, most = kMost;
            std::uint16_t names[kMost];
            const std::size_t end = std::min<std::size_t>(block.code.size(), at + kLook);
            for (std::size_t i = at + 1; i < end && n < most && left; ++i, --left) {
                const Ins& x = block.code[i];
                const Op op = x.opcode();
                if (op == Op::Mov && in[0] == in[1] && x.b == in[0]) {
                    in[1] = x.a;
                } else if (op == Op::Call && !n && in[0] > x.b + 1u && in[0] <= x.b + 1u + x.c) {
                    // (An empty one handed to a function is what that gives back, often: `make(options, {})`.)
                    in[0] = in[1] = x.a;
                    most = kSome;
                } else if (x.a != in[0] && x.a != in[1]) {
                    if (op == Op::Jmp || op == Op::JTrue || op == Op::JFalse || (op >= Op::JLt && op <= Op::JStrictEqI))
                        most = kSome;
                } else if (op == Op::PutProp || op == Op::InitProp) {
                    if (std::find(names, names + n, x.b) == names + n)
                        names[n++] = x.b;
                } else if (op != Op::PutElem && op != Op::InitElem && op != Op::Cache) {
                    // (The register gets something else.)
                    if (in[0] == in[1])
                        break;
                    in[0] = in[1] = x.a == in[0] ? in[1] : in[0];
                }
            }
            block.code[at].b = std::max<std::uint16_t>(block.code[at].b, std::uint16_t(n | 1u));
        }
    }
    void endCode(Fn& f)
    {
        constexpr std::size_t kMost = 4, kLargest = 1 << 15;
        roomForLater(*f.block);
        VM::CodeArrays exact;
        copyExact(exact.code, f.block->code);
        copyExact(exact.consts, f.block->consts);
        copyExact(exact.atoms, f.block->atoms);
        copyExact(exact.lines, f.block->lines.all());
        f.block->caches.resize(f.caches);
        for (CodeBlock* child : f.block->children)
            child->parent = f.block;
        swapArrays(f.block, exact);
        if (vm_.spareArrays->size() == kMost || exact.code.capacity() > kLargest)
            return;
        exact.code.clear();
        exact.consts.clear();
        exact.atoms.clear();
        exact.lines.clear();
        vm_.spareArrays->push_back(std::move(exact));
    }
    static void swapArrays(CodeBlock* block, VM::CodeArrays& a) noexcept
    {
        block->code.swap(a.code);
        block->consts.swap(a.consts);
        block->atoms.swap(a.atoms);
        block->lines.all().swap(a.lines);
    }
    template <class T>
    static void copyExact(LeanVec<T>& to, const LeanVec<T>& from)
    {
        to.resize(from.size());
        std::copy(from.begin(), from.end(), to.begin());
    }

    /// `op a, b` and a jump to `label`, in one instruction: the distance has 16 bits, and a function with a jump that
    /// is longer is compiled again without these.
    void emitFusedJump(Op op, std::uint32_t a, std::uint32_t b, Label& label)
    {
        const std::uint32_t at = pc();
        emit(op, a, b, 0);
        if (label.target >= 0)
            patch16(at, label.target);
        else
            label.patches16.push_back(at);
    }
    void patch16(std::uint32_t at, std::int64_t target)
    {
        const std::int64_t offset = target - (at + 1);
        if (offset < -32768 || offset > 32767)
            throw FusionOverflow();
        fn_->block->code[at].c = std::uint16_t(std::int16_t(offset));
    }

    /// The class's field initialisers run on `self`: a call of the function that holds them, when there is one (an ordinary
    /// call, which compiled code makes and can inline).
    void fieldInit(std::uint16_t self)
    {
        const std::uint16_t at = fn_->top;
        const std::uint16_t f = temp();
        temp();
        Label none;
        emit(Op::FieldInit, f);
        emitJump(Op::JUndefined, f, none);
        emit(Op::Mov, f + 1u, self);
        emit(Op::Call, f, f, 0);
        bind(none);
        fn_->top = at;
    }

    std::uint32_t emitJump(Op op, std::uint32_t reg, Label& label)
    {
        const std::uint32_t at = pc();
        emit(op, reg);
        if (label.target >= 0)
            fn_->block->code[at].setJump(std::int32_t(label.target - (at + 1)));
        else
            label.patches.push_back(at);
        return at;
    }
    void jump(Label& label) { emitJump(Op::Jmp, 0, label); }
    /// `reg += v`, for a variable that builds a string (`Op::Append`); the temporaries from `mark` on are the value's. Pieces
    /// joined just now into one of those (`StrCat`) are appended themselves.
    void append(std::uint16_t reg, std::uint16_t v, std::uint16_t mark)
    {
        Ins& last = fn_->block->code.back();
        if (last.opcode() == Op::StrCat && last.a == v && v >= mark && fn_->bound != pc())
            last = Ins::make(Op::AppendAll, reg, last.b, last.c);
        else
            emit(Op::Append, reg, v);
    }
    void bind(Label& label)
    {
        label.target = fn_->bound = pc();
        for (std::uint32_t at : label.patches)
            fn_->block->code[at].setJump(std::int32_t(label.target - (at + 1)));
        label.patches.clear();
        for (std::uint32_t at : label.patches16)
            patch16(at, label.target);
        label.patches16.clear();
    }

    std::uint16_t temp()
    {
        if (fn_->top >= 0xFFF0)
            throw Error(ErrorCode::NotSupported, "vm core: function needs too many registers");
        const std::uint16_t r = fn_->top++;
        if (fn_->top > fn_->block->nregs)
            fn_->block->nregs = fn_->top;
        return r;
    }
    std::uint16_t temps(std::uint32_t n)
    {
        const std::uint16_t first = fn_->top;
        for (std::uint32_t i = 0; i < n; ++i)
            temp();
        return first;
    }

    /// Whether `atom(name)` has an index to give.
    /// Whether `name` has an index in the function's names, or may get one with `spare` of them left for others. Keys of
    /// object literals ask with a quarter spare: a table of tens of thousands of keys leaves room for the names the code
    /// reads after it (globals, properties), whose instructions have no other way.
    bool roomForName(const String& name, std::size_t spare = 0)
    {
        if (fn_->block->atoms.size() + spare < 0xFFFF)
            return true;
        Key key = vm_.internKey(name);
        const bool known = fn_->atomIndex.count(key) != 0;
        detail::decRef(key);
        return known;
    }
    std::uint16_t atom(const String& name) { return atom(vm_.internKey(name)); }
    std::uint16_t atom(const NameRef& name) { return atom(Id(name)); }
    std::uint16_t atom(Id name)
    {
        Name* const n = name.name();
        if (!n)
            return atom(String());
        if (!fn_->serial)
            fn_->serial = captures_.names.newMark();
        if (n->atomOf != fn_->serial) {
            n->atom = atom(n->text);
            n->atomOf = fn_->serial;
        }
        return n->atom;
    }
    /// The same of a name or a symbol whose count the block takes.
    std::uint16_t atom(Key key)
    {
        // A name the source spells: there are only as many as the source has, so objects keyed by it may grow shapes
        // freely (Shape::after limits the transitions of names made at run time).
        if (cellKind(key) == detail::CellKind::String)
            asStringCell(key)->markInSource();
        auto it = fn_->atomIndex.find(key);
        if (it != fn_->atomIndex.end()) {
            detail::decRef(key);
            return it->second;
        }
        const std::size_t index = fn_->block->atoms.size();
        if (index > 0xFFFF)
            throw Error(ErrorCode::NotSupported, "vm core: too many names in one function");
        fn_->block->atoms.push_back(key);
        fn_->atomIndex[key] = std::uint16_t(index);
        vm_.dirtyCode(fn_->block);
        return std::uint16_t(index);
    }
    /// The index of a constant in the block's table: up to 2^32 for LoadK (`emitLoadK`), up to 65535 for the
    /// instructions that name a constant in one operand (`constant`).
    std::uint32_t constantIndex(JSValue owned)
    {
        auto it = fn_->constIndex.find(owned.bits);
        if (it != fn_->constIndex.end()) {
            release(owned);
            return it->second;
        }
        const std::size_t index = fn_->block->consts.size();
        if (index > 0xFFFFFFFEu)
            throw Error(ErrorCode::NotSupported, "vm core: too many constants in one function");
        fn_->block->consts.push_back(owned);
        fn_->constIndex[owned.bits] = std::uint32_t(index);
        if (owned.isCell())
            vm_.dirtyCode(fn_->block);
        return std::uint32_t(index);
    }
    std::uint16_t constant(JSValue owned)
    {
        const std::uint32_t index = constantIndex(owned);
        if (index > 0xFFFF)
            throw Error(ErrorCode::NotSupported, "vm core: too many constants in one function");
        return std::uint16_t(index);
    }
    /// LoadK names its constant with two operands, low half first.
    void emitLoadK(std::uint32_t dst, JSValue owned)
    {
        const std::uint32_t index = constantIndex(owned);
        emit(Op::LoadK, dst, index & 0xFFFF, index >> 16);
    }

    void loadNumber(std::uint16_t dst, double d)
    {
        if (d >= -32768 && d <= 32767 && d == double(std::int16_t(d)) && !(d == 0 && std::signbit(d)))
            emit(Op::LoadInt, dst, std::uint16_t(std::int16_t(d)));
        else
            emitLoadK(dst, (JSValue::boxNumber(d)));
    }
    /// The name of the member `n` as the text gives it: `o.name`, and `o["name"]` for a name that is no number. Else null: the
    /// key is a value.
    static const ecmascript::NameRef* memberName(const Node& n) noexcept
    {
        if (!n.computed)
            return &n.text;
        if (n.a->kind == NK::SuperExpr || n.b->kind != NK::StringLit || n.b->text.empty())
            return nullptr;
        const char16_t c = StringView(n.b->text)[0];
        return (c >= u'a' && c <= u'z') || (c >= u'A' && c <= u'Z') || c == u'_' || c == u'$' ? &n.b->text : nullptr;
    }
    /// `o.name = value` or `o[k] = value` for the member `target`; through `super`, `o` is `this` and the store starts at
    /// the prototype of the home object.
    void emitMemberPut(const Node& target, std::uint16_t o, std::uint16_t k, std::uint16_t value)
    {
        if (target.a->kind == NK::SuperExpr) {
            const std::uint16_t mark = fn_->top;
            if (!target.computed) {
                k = temp();
                loadString(k, target.text);
            }
            emit(Op::PutSuperElem, k, value, o);
            fn_->top = mark;
        } else if (const ecmascript::NameRef* name = memberName(target)) {
            emitCached(Op::PutProp, o, atom(*name), value);
        } else {
            emit(Op::PutElem, o, k, value);
        }
    }
    /// After the read (at `read`) and the store of one member by one expression: its key is made once (`keyPairs`).
    void pairKey(const Node& target, std::uint32_t read)
    {
        if (!target.computed || target.b->kind == NK::NumberLit || target.b->kind == NK::StringLit)
            return;
        const auto& code = fn_->block->code;
        if (code[read].opcode() == Op::GetElem && code.back().opcode() == Op::PutElem)
            vm_.keyPairs[fn_->block].push_back({read, pc() - 1, ++vm_.lastKeyPair});
    }
    /// The read of the same member.
    void emitMemberGet(const Node& target, std::uint16_t into, std::uint16_t o, std::uint16_t k)
    {
        if (target.a->kind == NK::SuperExpr) {
            if (target.computed)
                emit(Op::GetSuperElem, into, k, o);
            else
                emit(Op::GetSuperProp, into, atom(target.text), o);
        } else if (const ecmascript::NameRef* name = memberName(target)) {
            emitCached(Op::GetProp, into, o, atom(*name));
        } else {
            emit(Op::GetElem, into, o, k);
        }
    }
    /// Equal literals are one string, of whatever length: a table finds a key that is one by its address, and data in a program's
    /// text repeats its long strings.
    void loadString(std::uint16_t dst, const String& text)
    {
        emitLoadK(dst, fromValue(vm_, detail::Access::make(Type::String, ctx_.intern(text))));
    }

    /// A string of the program's text. A long one stays bytes, as a file's text does, and is no name: equal ones of one text are
    /// one string all the same.
    void loadLiteral(std::uint16_t dst, const ecmascript::NameRef& text)
    {
        const std::string_view bytes = text.bytes();
        if (bytes.empty())
            return loadString(dst, text);
        StringCell* cell = nullptr;
        for (StringCell* const s : longTexts_)
            if (s->length == bytes.size() && s->latin1() && std::memcmp(s->latin1(), bytes.data(), bytes.size()) == 0)
                cell = s;
        if (!cell) {
            cell = ctx_.newStringLatin1(bytes.size());
            std::memcpy(const_cast<std::uint8_t*>(cell->latin1()), bytes.data(), bytes.size());
            longTexts_.push_back(cell);
        }
        emitLoadK(dst, fromValue(vm_, detail::Access::make(Type::String, cell)));
    }
    Vec<StringCell*> longTexts_;  ///< (constants of the blocks being made)

    // ---------------------------------------------------------------- scopes ---
    Binding* findInScopes(Fn& fn, Id name)
    {
        for (std::size_t i = fn.scopes.size(); i-- > 0;)
            if (Binding* b = fn.scopes[i].find(name))
                return b;
        return nullptr;
    }

    void pushScope()
    {
        fn_->scopes.emplace_back();
        fn_->scopes.back().baseTop = fn_->top;
    }
    void popScope()
    {
        fn_->top = fn_->scopes.back().baseTop;
        fn_->scopes.pop_back();
    }

    bool isCaptured(Id name) const
    {
        return fn_->captured.count(name) || fn_->captured.count(captures_.names.all);
    }

    Binding& declare(Id name, BKind kind)
    {
        Scope& scope = fn_->scopes.back();
        if (Binding* b = scope.find(name))
            return *b;  // a second `var` or function of the same name is the first one
        Binding b;
        b.name = name;
        b.kind = kind;
        b.reg = temp();
        b.boxed = isCaptured(name);
        scope.bindings.push_back(b);
        return scope.bindings.back();
    }

    /// What a name means from here: a binding of this function, one of an enclosing function (an upvalue), or a global.
    struct Ref
    {
        enum Kind { Local, Upval, Global } kind = Global;
        Binding* binding = nullptr;  ///< for Local
        std::uint16_t upval = 0;
        bool checked = false;  ///< a read needs the hole check
        bool isConst = false;
        bool isFnName = false;  ///< a named function expression's own name: stores are ignored (an error in strict code)
        Id importName;                       ///< an imported binding: what to read of the namespace object it holds
        std::int16_t mapIndex = -1;          ///< a mapped parameter (`Binding::mapIndex`)
        Id margs;                            ///< and the hidden variable that holds its arguments object
    };

    Ref resolve(Id name)
    {
        return resolveIn(*fn_, name);
    }

    Ref resolveIn(Fn& fn, Id name)
    {
        Ref r;
        if (Binding* b = findInScopes(fn, name)) {
            r.kind = Ref::Local;
            r.binding = b;
            r.isConst = b->kind == BKind::Const;
            r.isFnName = b->kind == BKind::FnName;
            r.checked = b->tdz && !b->initialized;
            r.importName = b->importName;
            if (b->mapIndex >= 0) {
                r.mapIndex = b->mapIndex;
                r.margs = b->margs.empty() ? fn.margsName : b->margs;
            }
            return r;
        }
        if (!fn.parent || (fn.isProgram))
            return r;
        // `this` of an arrow is its parent's; every other name is looked for outwards.
        Ref outer = resolveIn(*fn.parent, name);
        if (outer.kind == Ref::Global)
            return r;
        std::uint16_t index;
        if (const std::uint16_t* known = fn.upvalIndex.find(name)) {
            index = *known;
        } else {
            UpvalDesc d;
            if (outer.kind == Ref::Local) {
                if (!outer.binding->boxed)
                    throw Error(ErrorCode::NotSupported, "vm core: internal error: an unboxed variable is captured");
                d.index = outer.binding->reg;
                d.fromParentLocal = true;
            } else {
                d.index = outer.upval;
                d.fromParentLocal = false;
            }
            if (fn.block->upvals.size() == 0xFFFF)
                throw Error(ErrorCode::NotSupported, "vm core: too many captured variables in one function");
            index = std::uint16_t(fn.block->upvals.size());
            fn.block->upvals.push_back(d);
            fn.upvalIndex.put(name, index);
        }
        r.kind = Ref::Upval;
        r.upval = index;
        r.isConst = outer.isConst;
        r.isFnName = outer.isFnName;
        r.checked = outer.checked;
        r.importName = outer.importName;
        r.mapIndex = outer.mapIndex;
        r.margs = outer.margs;
        return r;
    }

    /// A mapped parameter `r` read into `d` (its own value there already) or stored from `src`: through its arguments
    /// object.
    void argLoad(const Ref& r, std::uint16_t d)
    {
        const std::uint16_t mark = fn_->top;
        emit(Op::ArgLoad, d, margsReg(r), std::uint32_t(r.mapIndex));
        fn_->top = mark;
    }
    void argStore(const Ref& r, std::uint16_t src)
    {
        const std::uint16_t mark = fn_->top;
        emit(Op::ArgStore, margsReg(r), std::uint32_t(r.mapIndex), src);
        fn_->top = mark;
    }
    std::uint16_t margsReg(const Ref& r)
    {
        const Ref m = resolve(r.margs);
        if (m.kind == Ref::Local && !m.binding->boxed)
            return m.binding->reg;
        const std::uint16_t t = temp();
        emit(m.kind == Ref::Local ? Op::GetBox : Op::GetUpval, t, m.kind == Ref::Local ? m.binding->reg : m.upval);
        return t;
    }

    // ------------------------------------------------------ eval variables ---
    /// The eval objects a name that is not declared anywhere may live on, innermost first: one for each sloppy function around
    /// this code that has a direct `eval` in it, and the ones of the code a direct `eval` runs in.
    /// With `declared`, a name that a function around this code declares: only the eval objects of the functions inside
    /// that one, where a `var` of eval code can hide the name.
    Vec<Ref> evalEnvRefs(Id declared = {})
    {
        Vec<Ref> refs;
        if (heldLookup_ || (!declared.empty() && (declared[0] == u'%' || declared == u"this")))
            return refs;
        for (Fn* f = fn_; f; f = f->parent) {
            if (!declared.empty() && !f->evalOuter && findInScopes(*f, declared))
                break;
            if (!f->evalEnvName.empty())
                refs.push_back(resolve(f->evalEnvName));
            if (f->evalOuter)
                for (std::size_t i = f->scopes.size(); i-- > 0;) {  // the caller's scopes, made again: innermost first
                    if (!declared.empty() && f->scopes[i].find(declared))
                        return refs;
                    for (const Binding& b : f->scopes[i].bindings)
                        if (isEvalEnvName(b.name))
                            refs.push_back(resolve(b.name));
                }
        }
        return refs;
    }
    /// The read of `name` from the first of the eval objects `envs` that has it, into `d`; then a jump to `done`.
    void envLoads(const Vec<Ref>& envs, Id name, std::uint16_t d, Label& done)
    {
        const std::uint16_t mark = fn_->top;
        for (const Ref& e : envs) {
            const std::uint16_t env = loadEnv(e), flag = temp();
            emit(Op::EnvHas, flag, env, atom(name));
            Label next;
            emitJump(Op::JFalse, flag, next);
            emit(Op::EnvGet, d, env, atom(name));
            jump(done);
            bind(next);
            fn_->top = mark;
        }
    }
    bool tail_ = false;                ///< the next expression is in tail position (`expr`)
    const Node* tailNode_ = nullptr;   ///< the conditional, logical or comma expression whose last operand is
    bool heldLookup_ = false;       ///< the objects that could bind the name were looked in already (`withHolder`)
    IdSet evalOuters_;  ///< eval code: the names of the functions around the one that called `eval`
    IdSet evalCatch_;   ///< eval code: the parameters of the catch clauses around the call
    const Vec<EvalMapped>* evalMapped_ = nullptr;  ///< and which of them are mapped parameters
    const Vec<std::uint8_t>* evalFlags_ = nullptr;  ///< eval code: EvalVar::flags of each of the caller's names
    /// The eval object of `e` in a register of its own.
    std::uint16_t loadEnv(const Ref& e)
    {
        const std::uint16_t t = temp();
        emit(e.kind == Ref::Local ? Op::GetBox : Op::GetUpval, t, e.kind == Ref::Local ? e.binding->reg : e.upval);
        return t;
    }

    // -------------------------------------------------------------- variables ---
    /// For the object of each `with` statement around a use of `name`, innermost first: the test whether it binds the
    /// name, `found(register of the object)` when it does, and a jump to `done`. What follows runs when none binds it.
    template <class Found>
    void withLookup(const Vec<Ref>& withs, Id name, Label& done, Found&& found)
    {
        const std::uint16_t mark = fn_->top;
        for (const Ref& w : withs) {
            const std::uint16_t obj = loadEnv(w), flag = temp();
            emit(Op::WithHas, flag, obj, atom(name));
            Label next;
            emitJump(Op::JFalse, flag, next);
            found(obj);
            jump(done);
            bind(next);
            fn_->top = mark;
        }
    }

    /// A read or a store of `name` on the `with` object `obj`, which was found to bind it: the object is asked once more
    /// whether it has the property. Strict code throws when it has not; sloppy code reads undefined, or stores.
    void withStill(std::uint16_t obj, Id name)
    {
        const std::uint16_t mark = fn_->top;
        const std::uint16_t still = temp();
        emit(Op::WithStill, still, obj, atom(name));
        if (fn_->strict) {
            Label there;
            emitJump(Op::JTrue, still, there);
            emit(Op::ThrowError, std::uint32_t(ErrorCode::ReferenceError), constant(fromValue(vm_, ctx_.str(name.str() + u" is not defined"))));
            bind(there);
        }
        fn_->top = mark;
    }

    /// Read `name` into `dst` (or a register of its own, when `dst` is negative and the variable lives in one).
    std::uint16_t loadVar(Id name, int dst, const Node& at, bool forTypeof = false)
    {
        if (fn_->strict && isStrictReserved(name))
            syntaxError(at, "Unexpected strict mode reserved word");
        if (BASE_UNLIKELY(!manyPrivates_.empty())) {
            if (const ManyPrivates* many = manyPrivate(name); many && resolve(name).kind == Ref::Global) {
                const std::uint16_t d = dst >= 0 ? std::uint16_t(dst) : temp();
                const std::uint16_t mark = fn_->top;
                const std::uint16_t all = loadVar(many->holder, -1, at);
                const std::uint16_t k = temp();
                loadNumber(k, double(many->index.at(name)));
                emit(Op::GetElem, d, all, k);
                fn_->top = mark;
                return d;
            }
        }
        if (openWiths_ && !inWithLookup_) {
            Vec<Ref> withs = withRefs(name);
            if (!withs.empty()) {
                // In each object first (`name in object`), then the binding the name has without them.
                const std::uint16_t d = dst >= 0 ? std::uint16_t(dst) : temp();
                Label done;
                withLookup(withs, name, done, [&](std::uint16_t obj) {
                    withStill(obj, name);
                    emitCached(Op::GetProp, d, obj, atom(name));
                });
                inWithLookup_ = true;
                loadVar(name, d, at, forTypeof);
                inWithLookup_ = false;
                bind(done);
                looked_ = false;
                return d;
            }
        }
        Ref r = resolve(name);
        const bool looked = std::exchange(looked_, false);
        if (!r.importName.empty()) {
            // The property of the namespace object the binding holds: a live binding of the exporting module.
            const Id exported = r.importName;
            const std::uint16_t d = dst >= 0 ? std::uint16_t(dst) : temp();
            std::uint16_t ns = d;
            if (r.kind == Ref::Local && !r.binding->boxed)
                ns = r.binding->reg;
            else
                emit(r.kind == Ref::Local ? Op::GetBox : Op::GetUpval, d, r.kind == Ref::Local ? r.binding->reg : r.upval);
            emitCached(Op::GetProp, d, ns, atom(exported));
            return d;
        }
        if (r.kind == Ref::Local && r.binding->madeLate) {
            const std::uint16_t d = dst >= 0 ? std::uint16_t(dst) : temp();
            emit(Op::RestList, r.binding->reg, d, CodeBlock::kRestItself);
            return d;
        }
        if (r.kind == Ref::Local && !r.binding->boxed) {
            if (dst != r.binding->reg && !looked && !forTypeof && fn_->appended.count(name))
                emit(Op::Unshare, r.binding->reg);
            if (r.checked) {
                const std::uint16_t d = dst >= 0 ? std::uint16_t(dst) : r.binding->reg;
                emit(Op::CheckInit, r.binding->reg, atom(name));
                if (dst >= 0 && dst != r.binding->reg)
                    emit(Op::Mov, d, r.binding->reg);
                return d;
            }
            if (dst >= 0 && dst != r.binding->reg) {
                emit(Op::Mov, std::uint16_t(dst), r.binding->reg);
                return std::uint16_t(dst);
            }
            return r.binding->reg;
        }
        const std::uint16_t d = dst >= 0 ? std::uint16_t(dst) : temp();
        if (r.kind == Ref::Local) {
            emit(Op::GetBox, d, r.binding->reg);
            if (r.checked)
                emit(Op::CheckInit, d, atom(name));
            if (r.mapIndex >= 0)
                argLoad(r, d);
        } else if (r.kind == Ref::Upval) {
            // A `var` of eval code in a function between here and the variable hides it.
            const Vec<Ref> envs = evalEnvRefs(name);
            Label done;
            envLoads(envs, name, d, done);
            emit(Op::GetUpval, d, r.upval);
            if (r.checked)
                emit(Op::CheckInit, d, atom(name));
            if (r.mapIndex >= 0)
                argLoad(r, d);
            bind(done);
        } else {
            if (name == u"undefined") {
                emit(Op::LoadUndef, d);
            } else {
                const Vec<Ref> envs = evalEnvRefs();
                Label done;
                const std::uint16_t mark = fn_->top;
                for (const Ref& e : envs) {
                    const std::uint16_t env = loadEnv(e), flag = temp();
                    emit(Op::EnvHas, flag, env, atom(name));
                    Label next;
                    emitJump(Op::JFalse, flag, next);
                    emit(Op::EnvGet, d, env, atom(name));
                    jump(done);
                    bind(next);
                    fn_->top = mark;
                }
                emitCached(forTypeof ? Op::GetGlobalOrUndef : Op::GetGlobal, d, atom(name), 0);
                bind(done);
            }
        }
        (void)at;
        return d;
    }

    /// Store `src` in the variable `name`; `init` for the statement that declares it.
    void storeVar(Id name, std::uint16_t src, bool init, const Node& at)
    {
        if (!init && fn_->strict && (name == u"eval" || name == u"arguments"))
            syntaxError(at, "Unexpected eval or arguments in strict mode");
        if (fn_->strict && isStrictReserved(name))
            syntaxError(at, "Unexpected strict mode reserved word");
        if (openWiths_ && !inWithLookup_) {
            Vec<Ref> withs = withRefs(name);
            if (!withs.empty()) {
                Label done;
                withLookup(withs, name, done, [&](std::uint16_t obj) {
                    withStill(obj, name);
                    emitCached(Op::PutProp, obj, atom(name), src);
                });
                inWithLookup_ = true;
                storeVar(name, src, init, at);
                inWithLookup_ = false;
                bind(done);
                return;
            }
        }
        Ref r = resolve(name);
        if (!init && r.isFnName) {
            if (fn_->strict)
                emit(Op::ThrowError, std::uint32_t(ErrorCode::TypeError), constant(fromValue(vm_, ctx_.str("Assignment to constant variable."))));
            return;
        }
        if (!init && r.isConst) {
            emit(Op::ThrowError, std::uint32_t(ErrorCode::TypeError), constant(fromValue(vm_, ctx_.str("Assignment to constant variable."))));
            return;
        }
        if (r.kind == Ref::Local) {
            Binding& b = *r.binding;
            if (!init && r.checked) {
                // Assigning to a `let` still in its dead zone is an error.
                const std::uint16_t t = temp();
                if (b.boxed)
                    emit(Op::GetBox, t, b.reg);
                else
                    emit(Op::Mov, t, b.reg);
                emit(Op::CheckInit, t, atom(name));
                fn_->top--;
            }
            if (b.boxed)
                emit(Op::PutBox, b.reg, src);
            else if (b.reg != src)
                emit(Op::Mov, b.reg, src);
            if (init)
                b.initialized = true;
            if (r.mapIndex >= 0)
                argStore(r, src);
        } else if (r.kind == Ref::Upval) {
            if (init && fn_->dynamicVars && evalOuters_.count(name)) {
                // A function or `var` of sloppy eval code with the name of a variable of a function around the caller.
                const std::uint16_t mark = fn_->top;
                const std::uint16_t env = loadEnv(evalEnvRefs().front());
                emit(Op::DefEnv, env, atom(name), src);
                fn_->top = mark;
                return;
            }
            Label done;
            if (!init) {
                const std::uint16_t mark = fn_->top;
                for (const Ref& e : evalEnvRefs(name)) {
                    const std::uint16_t env = loadEnv(e), flag = temp();
                    emit(Op::EnvHas, flag, env, atom(name));
                    Label next;
                    emitJump(Op::JFalse, flag, next);
                    emit(Op::EnvSet, env, atom(name), src);
                    jump(done);
                    bind(next);
                    fn_->top = mark;
                }
            }
            if (r.checked) {
                const std::uint16_t t = temp();
                emit(Op::GetUpval, t, r.upval);
                emit(Op::CheckInit, t, atom(name));
                fn_->top--;
            }
            emit(Op::PutUpval, r.upval, src);
            if (r.mapIndex >= 0)
                argStore(r, src);
            bind(done);
        } else {
            const Vec<Ref> envs = evalEnvRefs();
            const std::uint16_t mark = fn_->top;
            if (init && fn_->dynamicVars && !envs.empty()) {
                // A function or `var` of sloppy eval code goes to the eval object of the function that called it.
                const std::uint16_t env = loadEnv(envs.front());
                emit(Op::DefEnv, env, atom(name), src);
                fn_->top = mark;
            } else if (init && fn_->isProgram && globalLexicals_.count(name)) {
                emit(Op::InitLexical, atom(name), src, has(globalConsts_, name) ? 1 : 0);
            } else if (init) {
                emit(Op::DefGlobal, atom(name), src, fn_->dynamicVars ? 1 : 0);
            } else if (envs.empty() && has(globalConsts_, name)) {
                emit(Op::ThrowError, std::uint32_t(ErrorCode::TypeError), constant(fromValue(vm_, ctx_.str("Assignment to constant variable."))));
            } else {
                Label done;
                for (const Ref& e : envs) {
                    const std::uint16_t env = loadEnv(e), flag = temp();
                    emit(Op::EnvHas, flag, env, atom(name));
                    Label next;
                    emitJump(Op::JFalse, flag, next);
                    emit(Op::EnvSet, env, atom(name), src);
                    jump(done);
                    bind(next);
                    fn_->top = mark;
                }
                emitCached(Op::PutGlobal, atom(name), src, 0);
                bind(done);
            }
        }
        (void)at;
    }

    // ----------------------------------------------------------- expressions ---
    std::uint16_t expr(const Node& n, int dst = -1);
    std::uint16_t exprTemp(const Node& n)
    {
        const std::uint16_t d = temp();
        expr(n, d);
        return d;
    }
    /// A register holding the value, which may be a local's own register: not to be kept across code that can assign.
    std::uint16_t exprAny(const Node& n) { return expr(n, -1); }
    /// The same for an instruction that only looks at the value: no other register gets it (`Op::Unshare`).
    std::uint16_t exprLooked(const Node& n)
    {
        looked_ = n.kind == NK::Identifier;
        const std::uint16_t r = exprAny(n);
        looked_ = false;
        return r;
    }
    /// `null`, the global `undefined` or `void 0`: what a loose compare with is a test for null or undefined.
    bool nullishLiteral(const Node& n)
    {
        if (n.kind == NK::NullLit)
            return true;
        if (n.kind == NK::Identifier && n.text == u"undefined")
            return resolve(n.text).kind == Ref::Global;
        return n.kind == NK::Unary && n.op == Tok::Void && n.a && n.a->kind == NK::NumberLit;
    }
    std::uint16_t dest(int dst) { return dst >= 0 ? std::uint16_t(dst) : temp(); }
    /// For constructs that write their destination before they are done (a literal, a condition): through a temporary
    /// unless the caller gave a register that nothing else reads.

    std::uint16_t member(const Node& n, int dst);
    std::uint16_t call(const Node& n, int dst, bool isNew);
    /// `new Promise(executor)` with an arrow function as the executor, whose body runs in place when `Promise` is
    /// %Promise%: no closure, no call, and no resolve or reject function for a parameter that is only called.
    bool promiseInPlaceFits(const Node& n);
    std::uint16_t promiseInPlace(const Node& n, int dst);
    /// `Promise.withResolvers()`: while the method and its `this` are the built-ins, the promise and its functions made
    /// in place and the object made as a literal `{promise, resolve, reject}` is.
    std::uint16_t withResolversInPlace(const Node& n, int dst);
    std::uint16_t applyInPlace(const Node& n, std::uint16_t list, int dst);
    /// A parameter of such an executor that is only ever its resolve (or reject) function: a call of it settles the
    /// promise in `promise` (`Op::PromiseSettle`).
    struct Settler
    {
        String name;
        std::uint16_t reg = 0;  ///< the parameter's register, which tells its binding from another of the name
        std::uint16_t promise = 0;
        bool reject = false;
    };
    Vec<Settler> settlers_;
    const Settler* settlerFor(const Node& call);
    /// Whether the body of an executor compiled in place can throw: not when all it does is call its resolve or reject
    /// function (as `settlerFor` finds them) with literals and initialized variables of this function.
    bool executorMayThrow(const Node& body);
    std::uint16_t chainRoot(const Node& n, int dst, bool isNew);
    const Node* sharedLiteral_ = nullptr;  ///< the RegExp literal that is the receiver of the `test` or `exec` being compiled
    std::uint16_t unary(const Node& n, int dst);
    std::uint16_t update(const Node& n, int dst, bool discard);
    std::uint16_t binary(const Node& n, int dst);
    bool growsAt(const Node& n, int reg);
    std::uint16_t binaryStep(const Node& n, int dst, int left);
    std::uint16_t logical(const Node& n, int dst);
    std::uint16_t assign(const Node& n, int dst, bool unused = false);
    std::uint16_t conditional(const Node& n, int dst);
    std::uint16_t objectLit(const Node& n, int dst);
    std::uint16_t arrayLit(const Node& n, int dst);
    std::uint16_t templateLit(const Node& n, int dst);
    std::uint16_t function(const Node& n, const String& inferredName, int dst, bool exactName = false);
    void condJump(const Node& cond, Label& whenFalse);
    void condJumpTrue(const Node& cond, Label& whenTrue);
    /// In eval code, or in an arrow function of it: `arguments` there is that of the code that called `eval`.
    bool inEvalThroughArrows() const
    {
        for (const Fn* f = fn_; f; f = f->parent) {
            if (f->isEval)
                return true;
            if (!f->isArrow)
                return false;
        }
        return false;
    }
    bool isAnonymousFunction(const Node& n) const
    {
        return isFunctionNode(n) && n.text.empty() && !n.isMethod;
    }
    std::uint16_t exprNamed(const Node& n, int dst, Id binding)
    {
        // (`export default` of an expression is held in `%default`: the name it gives is "default".)
        static const String kDefault = u"default";
        const String& name = binding == u"%default" ? kDefault : binding.str();
        if (isAnonymousFunction(n))
            return function(n, name, dst);
        if (n.kind == NK::ClassExpr && n.text.empty())
            return classExpr(n, dst, name);
        return expr(n, dst);
    }

    // ------------------------------------------------------------ statements ---
    void statement(const Node& n);
    void statements(const ecmascript::NodeList& list);
    void blockScoped(const ecmascript::NodeList& list, bool newScope);
    void declareLexical(const ecmascript::NodeList& list);
    void declareHead(const Ids& names, BKind kind, bool early);
    void hoistFunctions(const ecmascript::NodeList& list);
    void annexBCopy(const Node& n);
    void branch(const Node& n);
    void varDecl(const Node& n);
    void ifStatement(const Node& n);
    void forStatement(const Node& n);
    void forInOf(const Node& n, bool isOf);
    void iterBegin(std::uint16_t it, std::uint16_t src, bool delegate = false);
    void iterStep(std::uint16_t v, std::uint16_t it, Label& end);
    void iterEnd(std::uint16_t it);
    void asyncIterEnd(std::uint16_t it, bool thrown);
    void whileStatement(const Node& n);
    void doWhile(const Node& n);
    void returnStatement(const Node& n);
    void breakContinue(const Node& n, bool isBreak);
    void tryStatement(const Node& n);
    void switchStatement(const Node& n);
    void labeled(const Node& n);
    void withStatement(const Node& n);
    /// The `with` objects a name is looked up on before its own binding, innermost first: those of the `with`
    /// statements around this code that are nearer than any scope binding the name.
    Vec<Ref> withRefs(Id name);
    /// Whether a `with` object may take this name: then the fast paths that write a local's register directly do not
    /// apply.
    bool viaWith(Id name) { return openWiths_ && !inWithLookup_ && !withRefs(name).empty(); }
    /// For a name that is read and then stored (or stored after the value is evaluated), with a `with` around it: a
    /// register with the object that binds the name, or undefined when none does, so that the lookup is made once.
    /// Negative when no `with` is around the name.
    int withHolder(Id name)
    {
        const Vec<Ref> withs = openWiths_ && !inWithLookup_ ? withRefs(name) : Vec<Ref>();
        // (The same for the eval objects: a `var` that eval code of the right side declares does not move the target.)
        const Ref r = resolve(name);
        const Vec<Ref> envs = r.kind == Ref::Local ? Vec<Ref>() : evalEnvRefs(r.kind == Ref::Upval ? name : Id());
        if (withs.empty() && envs.empty())
            return -1;
        const std::uint16_t holder = temp();
        Label done;
        if (!withs.empty())
            withLookup(withs, name, done, [&](std::uint16_t obj) { emit(Op::Mov, holder, obj); });
        const std::uint16_t mark = fn_->top;
        for (const Ref& e : envs) {
            const std::uint16_t env = loadEnv(e), flag = temp();
            emit(Op::EnvHas, flag, env, atom(name));
            Label next;
            emitJump(Op::JFalse, flag, next);
            emit(Op::Mov, holder, env);
            jump(done);
            bind(next);
            fn_->top = mark;
        }
        emit(Op::LoadUndef, holder);
        bind(done);
        return holder;
    }
    void loadHeld(int holder, Id name, std::uint16_t dst, const Node& at)
    {
        if (holder < 0) {
            loadVar(name, dst, at);
            return;
        }
        Label object, end;
        emitJump(Op::JNotUndefined, std::uint16_t(holder), object);
        const bool wasIn = inWithLookup_;
        inWithLookup_ = heldLookup_ = true;
        loadVar(name, dst, at);
        inWithLookup_ = wasIn;
        heldLookup_ = false;
        jump(end);
        bind(object);
        withStill(std::uint16_t(holder), name);
        emitCached(Op::GetProp, dst, std::uint16_t(holder), atom(name));
        bind(end);
    }
    void storeHeld(int holder, Id name, std::uint16_t src, const Node& at)
    {
        if (holder < 0) {
            storeVar(name, src, false, at);
            return;
        }
        Label object, end;
        emitJump(Op::JNotUndefined, std::uint16_t(holder), object);
        const bool wasIn = inWithLookup_;
        inWithLookup_ = heldLookup_ = true;
        storeVar(name, src, false, at);
        inWithLookup_ = wasIn;
        heldLookup_ = false;
        jump(end);
        bind(object);
        // (Strict code inside the `with` of sloppy code: a name the object no longer has cannot be stored.)
        withStill(std::uint16_t(holder), name);
        emitCached(Op::PutProp, std::uint16_t(holder), atom(name), src);
        bind(end);
    }
    std::uint32_t openWiths_ = 0;  ///< `with` bodies being compiled (in this function or one around it)
    bool inWithLookup_ = false;
    void loopBody(const Node& body, Label& breakL, Label& continueL, Ids labels);
    void emitFinallyFor(std::size_t fromDepth);
    /// A list of statements with `using` declarations of its own: 0 for none, 2 when one is an `await using`, else 1.
    static int usingsIn(const ecmascript::NodeList& list)
    {
        int found = 0;
        for (const ecmascript::NodePtr& s : list)
            if (s->kind == NK::VarDecl && ecmascript::isUsing(s->varKind))
                found = std::max(found, s->varKind == VarKind::AwaitUsing ? 2 : 1);
        return found;
    }
    static BKind bindingKind(VarKind kind) { return kind == VarKind::Const || ecmascript::isUsing(kind) ? BKind::Const : BKind::Let; }
    void openDisposal(bool async);
    void closeDisposal();
    void emitDispose(std::uint16_t scope, bool async);
    void bindPattern(const Node& target, std::uint16_t value, bool init, VarKind kind);
    bool bindLiteral(const Node& target, const Node& literal, bool init, VarKind kind);
    void bindTarget(const Node& target, std::uint16_t value, bool init, VarKind kind, const std::uint16_t* ref = nullptr);
    /// Annex B: a call as the target of an assignment, an update or a `for` head is no early error in sloppy code. The
    /// call is made, and then a ReferenceError is thrown. (Not a call of `import`, and not a tagged template.)
    bool callTarget(const Node& t) const
    {
        return !fn_->strict && t.kind == NK::Call && !t.optional &&
               !(t.a && t.a->kind == NK::Member && t.a->a && t.a->a->kind == NK::Identifier && t.a->a->text == u"%module") &&
               !(!t.list.empty() && t.list[0]->kind == NK::TemplateObject);
    }
    void throwCallTarget(const Node& t)
    {
        const std::uint16_t mark = fn_->top;
        exprAny(t);
        emit(Op::ThrowError, std::uint32_t(ErrorCode::ReferenceError), constant(fromValue(vm_, ctx_.str("Invalid left-hand side in assignment"))));
        fn_->top = mark;
    }
    bool targetRef(const Node& element, std::uint16_t ref[2]);
    void closeTry(TryCtx& ctx, std::uint32_t end, std::uint32_t target, std::uint16_t reg, bool isCatch = false);
    /// A generator: its `return` leaves a pattern or a `for...of` as a `return` statement there would, not as an exception
    /// (the handler of exceptions is then a catch, which that `return` passes over, and a second handler takes it).
    bool returnCloses() const { return (fn_->block->flags & CodeBlock::kGenerator) != 0; }
    void finallyCopy(const Node& body);
    /// Whether statements leave their value in `resultReg`: a program's and an eval's do.
    bool valued() const { return (fn_->isProgram || fn_->completion) && fn_->executorReturns.empty(); }

    Ids pendingLabels_;
    bool evalHome_ = false;  ///< compiling eval code that was called from inside a method
    bool evalDerived_ = false;  ///< ... from inside a derived constructor, or an arrow function of one
    /// The `const` names of the program's top level: properties of the global object here (writable, so that a later
    /// program of the same context, a REPL line say, may declare the name again), and an assignment to one anywhere in this
    /// program is the TypeError of a constant.
    /// The private names of a class with more than `kManyPrivates` of them (`classExpr`): the hidden variable with their
    /// array, and the place of each in it. Innermost class last.
    struct ManyPrivates
    {
        String holder;
        PoolMap<String, std::uint32_t> index;
    };
    static constexpr std::size_t kManyPrivates = 256;
    Vec<ManyPrivates> manyPrivates_;
    const ManyPrivates* manyPrivate(Id name) const
    {
        for (std::size_t i = manyPrivates_.size(); i-- > 0;)
            if (manyPrivates_[i].index.count(name))
                return &manyPrivates_[i];
        return nullptr;
    }
    static bool has(const std::shared_ptr<const PoolSet<String>>& names, Id name) { return names && names->count(name); }
    std::shared_ptr<const PoolSet<String>> globalConsts_;  ///< shared with lazy stubs; null when there are none
    PoolSet<String> globalLexicals_;  ///< the `let`, `const` and `class` names of the program's top level
    /// Every name the program's top level declares (`var`, function, `let`, `const`, `class`): a binding of the global
    /// scope that cannot go away. Shared with lazy stubs; null when there are none.
    std::shared_ptr<const PoolSet<String>> globalDeclared_;
    int classDepth_ = 0;  ///< inside a class body, all of which is strict
    /// While a parameter's default is worked out: the parameters not yet initialised, which may not be read.
    struct ParamTdz
    {
        const Fn* fn = nullptr;
        PoolOrderedMap<String, std::size_t> index;
        std::size_t current = 0;
    } paramTdz_;
    bool beforeItsTurn(Id name) const
    {
        if (paramTdz_.fn != fn_)
            return false;
        const auto it = paramTdz_.index.find(name);
        return it != paramTdz_.index.end() && it->second >= paramTdz_.current;
    }
    bool loopGuard_ = false;  ///< the next loop body sits inside the iterator-closing guard of a `for...of`
    bool loopDisposes_ = false;  ///< ... and inside the disposal of a `for (using x of ...)` pass

    CodeBlock* compileFunction(const Node& n, const String& name);
    CodeBlock* compileFunctionOnce(const Node& n, const String& name, std::uint32_t extraFlags);
    /// `stub`: a head only (`VM::newCodeStub`), for whoever gives it a place in a list of children.
    CodeBlock* functionHeader(const Node& n, const String& name, std::uint32_t extraFlags, bool stub = false);
    void functionCode(const Node& n, CodeBlock* block, std::uint32_t extraFlags, const LazyInfo* resuming = nullptr);
    bool lazyEligible(const Node& n, const Names& names) const;
    /// `n`, or what the parser makes of its text when it stepped over it (`NodeExtra::known`).
    const Node& whole(const Node& n);
    ecmascript::NodeList parsedAgain_;
    CodeBlock* lazyStub(const Node& n, const String& name);
    std::uint32_t pendingFlags_ = 0;  ///< flags for the next function compiled: a class constructor's
    std::uint16_t classExpr(const Node& cls, int dst, const String& inferredName, bool innerBinding = true);
    CodeBlock* compileInitFunction(const Vec<const Node*>& items, bool isStatic);
    CodeBlock* compileInitOnce(const Vec<const Node*>& items, bool isStatic);
    /// What `classExpr` keeps of a class with decorators or with `accessor` fields.
    struct Decorated
    {
        Decorated*& slot;
        Decorated* outer;
        bool any = false;            ///< the class or one of its elements has a decorator
        bool instanceExtra = false;  ///< a method of the instances has one: the initializers it adds run before the fields
        bool markerPushed = false;
        Node marker{NK::Empty};      ///< stands among the fields of an instance for those initializers
        String extraName;            ///< the hidden variable with their list
        std::uint16_t classList = 0;      ///< the registers: with the decorators of the class,
        std::uint16_t metadata = 0;       ///< with its metadata object,
        std::uint16_t staticExtra = 0;    ///< with the initializers that the decorators of static methods add,
        std::uint16_t classExtra = 0;     ///< and with the ones that the decorators of the class add
        PoolOrderedMap<const Node*, std::uint16_t> lists;     ///< the register with the decorators of an element
        PoolOrderedMap<const Node*, std::uint16_t> keys;      ///< the register with the computed key of a public method
        PoolOrderedMap<const Node*, std::uint16_t> inits;     ///< the boxed register with the initializers of a field or accessor
        PoolOrderedMap<const Node*, String> storage;          ///< the private name of the slot of an accessor
        PoolOrderedMap<const Node*, std::pair<const Node*, const Node*>> accessors;  ///< its getter and its setter, in `made`
        ecmascript::NodeList made;
        Vec<const Node*> elements;  ///< the methods and accessors: defined after all keys, static ones first
        Vec<const Node*> fields;    ///< the fields with decorators
        explicit Decorated(Decorated*& s) : slot(s), outer(s) { slot = this; }
        ~Decorated() { slot = outer; }
    };
    Decorated* decorated_ = nullptr;  ///< of the class being compiled
    static String decoratorName(const Node& n, const char16_t* what)
    {
        return String(u"%") + what + fromUtf8(std::to_string(reinterpret_cast<std::uintptr_t>(&n)));
    }
    /// A hidden variable of the class's scope that the functions of the class read; the caller sets its register, then
    /// makes the box.
    std::uint16_t hiddenBox(Id name)
    {
        fn_->captured.insert(name);
        Binding& b = declare(name, BKind::Const);
        b.initialized = true;
        return b.reg;
    }
    void decoratedClass(const Node& cls, Decorated& dec);
    void decoratedStart(Decorated& dec, int parent);
    std::uint16_t decoratorList(const Node* list);
    bool decoratedMember(const Node& m, Decorated& dec, std::uint16_t f, std::uint16_t proto, Vec<const Node*>& instanceFields,
                         Vec<const Node*>& staticItems);
    void makeAccessor(const Node& m, Decorated& dec);
    void decoratedElement(const Node& m, Decorated& dec, std::uint16_t f, std::uint16_t proto);
    std::uint16_t decorate(const char16_t* kind, const Node& m, Decorated& dec, int value, int target);
    void decoratedApply(Decorated& dec, Id name, std::uint16_t f, std::uint16_t proto, Vec<const Node*>& staticItems);
    void runInitializers(std::uint16_t receiver, int initializers, int value, int extra);
    bool decoratedInit(const Node& item, bool isStatic);
    void storeThis(std::uint16_t src);
    static String computedKeyName(const Node& field)
    {
        return u"%key" + fromUtf8(std::to_string(reinterpret_cast<std::uintptr_t>(&field)));
    }
    /// A method of an object literal that mentions `super` looks the prototype up from the literal.
    void homeFor(const Node& value, std::uint16_t fnReg, std::uint16_t object)
    {
        if (value.kind == NK::FunctionExpr && value.isMethod && functionUsesSuper(value))
            emit(Op::SetHome, fnReg, object);
    }
    /// The function that owns `this` reads it from register 0 even when an arrow captured it: only a derived constructor,
    /// where `super()` writes it, goes through the box.
    bool thisInRegister()
    {
        return !fn_->isArrow && (!thisBindsLate() || !findInScopes(*fn_, Id(u"this")));
    }
    /// A register holding `this`: register 0, or a copy of the captured one inside an arrow.
    std::uint16_t thisRegister()
    {
        checkThisBound(Node(NK::ThisExpr));
        if (thisInRegister())
            return 0;
        const std::uint16_t t = temp();
        loadVar(Id(u"this"), t, Node(NK::ThisExpr));
        return t;
    }
    /// In a derived constructor, and the arrows inside it, `this` is not there until `super()` has returned.
    bool thisBindsLate() const
    {
        const Fn* f = fn_;
        while (f->isArrow && f->parent)
            f = f->parent;
        if (f->evalOuter)
            return evalDerived_;
        return !f->isArrow && !f->isProgram && (f->block->flags & CodeBlock::kDerived);
    }
    void checkThisBound(const Node& at)
    {
        if (!thisBindsLate())
            return;
        const std::uint16_t mark = fn_->top;
        const std::uint16_t flag = loadVar(Id(u"%bound"), -1, at);
        emit(Op::CheckBound, flag);
        fn_->top = mark;
    }
    /// Return `r`; a derived constructor checks what it returns first.
    void emitReturn(std::uint16_t r)
    {
        if (!fn_->isArrow && (fn_->block->flags & CodeBlock::kDerived)) {
            const std::uint16_t mark = fn_->top;
            const std::uint16_t flag = loadVar(Id(u"%bound"), -1, Node(NK::ThisExpr));
            emit(Op::CheckDerivedRet, r, flag);
            fn_->top = mark;
            // An arrow function may have made `this`, which lives in its box.
            if (Binding* b = findInScopes(*fn_, Id(u"this")))
                emit(Op::GetBox, 0, b->reg);
        }
        emit(Op::Ret, r);
    }
    // ---------------------------------------------------------- early errors ---
    void checkDeclarations(const ecmascript::NodeList& statements, bool functionTop, const Ids* params = nullptr);
    void checkDeclarations(const Vec<const Node*>& statements, bool functionTop, const Ids* params = nullptr);
    void checkBindingName(Id name, const Node& at);
    void checkPatternNames(const Node& target);  ///< checkBindingName for every name a declaration's target binds
    /// The early errors of the names `let`, `const`, `using` or a catch parameter declare: none is `let`, none is
    /// declared twice, and none is a `var` of `body` (a loop's or a catch clause's), when one is given.
    void checkLexicalNames(const Ids& names, const Node& at, const Node* body);
    void checkParams(const Node& fn, Ids& names);
    void checkClassMembers(const Node& cls);
    CodeBlock* programOnce(const Node& program);
    CodeBlock* evalOnce(const Node& program, const Ids& names, bool strict, const Vec<std::uint16_t>& depths,
                        const Ids& params);
    void emitEvalScope();
    void functionBody(const Node& n, CodeBlock* block);
};


// ======================================================================= expressions ===

std::uint16_t Compiler::expr(const Node& n, int dst)
{
    checkNativeStack();
    const bool discard = discard_;
    discard_ = false;
    // The value of `n` is what the function returns: a call that makes it returns at once (a tail call for the
    // interpreter). The mark goes on to the operands in the same position and to no other.
    const bool tail = tail_;
    tail_ = false;
    if (tail) {
        if (n.kind == NK::Conditional || n.kind == NK::Logical || n.kind == NK::Sequence) {
            tailNode_ = &n;
        } else if (n.kind == NK::Call && !n.optional) {
            const std::uint16_t r = expr(n, dst);
            emit(Op::Ret, r);
            return r;
        }
    }
    const std::uint32_t savedLine = line_;
    const std::uint32_t savedCol = col_;
    if (n.line) {
        line_ = n.line;
        col_ = n.col;
    }
    struct Restore
    {
        std::uint32_t& line;
        std::uint32_t saved;
        std::uint32_t& col;
        std::uint32_t savedCol;
        ~Restore()
        {
            line = saved;
            col = savedCol;
        }
    } restore{line_, savedLine, col_, savedCol};
    // Only a member or a call is a link of the chain being compiled: any other expression (an array or object literal,
    // a template, an operator) is a value of its own, and a `?.` inside it short-circuits no further than its own chain.
    struct ChainScope
    {
        Label*& chain;
        Label* saved;
        ~ChainScope() { chain = saved; }
    } chainScope{chain_, chain_};
    if ((n.kind != NK::Member && n.kind != NK::Call) || n.parenthesized)
        chain_ = nullptr;

    switch (n.kind) {
        case NK::NumberLit: {
            if (n.legacyOctal && fn_->strict)
                syntaxError(n, "Octal literals are not allowed in strict mode");
            const std::uint16_t d = dest(dst);
            loadNumber(d, n.number);
            return d;
        }
        case NK::StringLit: {
            if (n.legacyOctal && fn_->strict)
                syntaxError(n, "Octal escape sequences are not allowed in strict mode");
            const std::uint16_t d = dest(dst);
            loadLiteral(d, n.text);
            return d;
        }
        case NK::BoolLit: {
            const std::uint16_t d = dest(dst);
            emit(n.number != 0 ? Op::LoadTrue : Op::LoadFalse, d);
            return d;
        }
        case NK::NullLit: {
            const std::uint16_t d = dest(dst);
            emit(Op::LoadNull, d);
            return d;
        }
        case NK::Identifier:
            if (beforeItsTurn(n.text)) {
                const std::uint16_t d = dest(dst);
                emit(Op::ThrowError, std::uint32_t(ErrorCode::ReferenceError),
                     constant(fromValue(vm_, ctx_.str(StringView(u"Cannot access '" + n.text + u"' before initialization")))));
                emit(Op::LoadUndef, d);
                return d;
            }
            if (n.isPrivate && resolve(n.text).kind == Ref::Global && !manyPrivate(n.text))
                syntaxError(n, "Private field '" + toUtf8(n.text) + "' must be declared in an enclosing class");
            if (n.isPrivate)
                fn_->block->flags |= CodeBlock::kPrivate;
            if (fn_->strict && !n.isPrivate)
                if (isStrictReserved(n.text))
                    syntaxError(n, "Unexpected strict mode reserved word");
            // A field initialiser has no `arguments`, and eval code in one may not name it.
            if (n.text == u"arguments" && inEvalThroughArrows() && resolve(n.text).kind == Ref::Global && resolve(Id(u"%noargs")).kind != Ref::Global)
                syntaxError(n, "'arguments' is not allowed in class field initializer or static initialization block");
            return loadVar(n.text, dst, n);
        case NK::ThisExpr: {
            checkThisBound(n);
            if (inEvalThroughArrows() && resolve(Id(u"this")).kind == Ref::Global)
                return loadVar(Id(u"globalThis"), dst, n);
            if (!thisInRegister())
                return loadVar(Id(u"this"), dst, n);
            if (dst >= 0 && dst != 0) {
                emit(Op::Mov, std::uint16_t(dst), 0);
                return std::uint16_t(dst);
            }
            return 0;
        }
        case NK::TemplateLit: return templateLit(n, dst);
        case NK::ArrayLit: return arrayLit(n, dst);
        case NK::ObjectLit: return objectLit(n, dst);
        case NK::FunctionExpr:
        case NK::ArrowExpr: return function(n, n.text, dst);
        case NK::Unary: return unary(n, dst);
        case NK::Update: return update(n, dst, discard);
        case NK::Binary: return binary(n, dst);
        case NK::Logical: return logical(n, dst);
        case NK::Assign: return assign(n, dst, discard);
        case NK::Conditional: return conditional(n, dst);
        case NK::Call: return chainRoot(n, dst, false);
        case NK::NewExpr: return call(n, dst, true);
        case NK::Member:
            // (Its own `arguments`, unless a variable or parameter of this function has the name; an outer function's
            // `arguments` is no other's, and the function's own name gives way to it. Looked up in this function's scopes
            // only: `resolve` would capture an outer one.)
            if (const int k = argumentAt(n); (fn_->block->flags & CodeBlock::kArgCount) && (k >= 0 || isArgumentsLength(n))) {
                const Binding* own = findInScopes(*fn_, Id(u"arguments"));
                if (k >= 0 && (!own || own->kind == BKind::FnName)) {
                    // Its register, unless the call gave none: then what an arguments object inherits under that name.
                    const std::uint16_t d = dest(dst), from = std::uint16_t(1 + k), mark = fn_->top;
                    Label given, done;
                    emitJump(Op::JNotUndefined, from, given);
                    const std::uint16_t t = temps(2);
                    emit(Op::ArgCount, t);
                    emitFusedJump(Op::JGtI, t, std::uint16_t(k), given);
                    emit(Op::NewArray, t, 0, 2);
                    loadNumber(std::uint16_t(t + 1), k);
                    emit(Op::GetElem, d, t, std::uint16_t(t + 1));
                    jump(done);
                    bind(given);
                    emit(Op::Mov, d, from);
                    bind(done);
                    fn_->top = mark;
                    return d;
                }
                if (!own || own->kind == BKind::FnName) {
                    const std::uint16_t d = dest(dst);
                    emit(Op::ArgCount, d);
                    return d;
                }
            }
            return chainRoot(n, dst, false);
        case NK::Sequence: {
            const std::uint16_t mark = fn_->top;
            const bool tailHere = tailNode_ == &n;
            for (std::size_t i = 0; i + 1 < n.list.size(); ++i) {
                expr(*n.list[i], -1);
                fn_->top = mark;
            }
            tail_ = tailHere;
            return expr(*n.list.back(), dst);
        }
        case NK::SuperExpr: {
            // Only as the object of `super.x = v` and the like, which store on `this`.
            checkThisBound(n);
            const std::uint16_t d = dest(dst);
            if (!thisInRegister())
                loadVar(Id(u"this"), d, n);
            else
                emit(Op::Mov, d, 0);
            return d;
        }
        case NK::Spread: unsupported(n, "spread");
        case NK::Yield: {
            if (!(fn_->block->flags & CodeBlock::kGenerator))
                syntaxError(n, "Yield expression not allowed in formal parameter or static block");
            const std::uint16_t mark = fn_->top;
            const std::uint16_t d = dest(dst);
            const std::uint16_t inner = fn_->top;
            const bool asyncGen = (fn_->block->flags & CodeBlock::kAsyncGen) != 0;
            if (n.prefix && asyncGen) {
                // `yield*` in an async generator: the inner iterator's results are awaited, and what comes out is each value.
                const std::uint16_t src = exprAny(*n.a);
                const std::uint16_t it = temps(2);
                const std::uint16_t recv = temps(2);
                const std::uint16_t res = temp();
                const std::uint16_t flag = temp();
                const std::uint16_t v = temp();
                Label top, finished, noReturn, end, proceed;
                emit(Op::AsyncIterInit, it, src);
                emit(Op::LoadUndef, recv);
                loadNumber(std::uint16_t(recv + 1), 0);
                bind(top);
                emit(Op::DelegateCallAsync, res, it, recv);
                emitJump(Op::JHole, res, noReturn);
                emit(Op::Await, res, res);
                emit(Op::DelegateDone, flag, res);
                emitJump(Op::JTrue, flag, finished);
                // An iterator without `throw` was closed and its answer awaited: that is the TypeError.
                loadNumber(flag, 3);
                emit(Op::StrictEq, flag, std::uint16_t(recv + 1), flag);
                emitJump(Op::JFalse, flag, proceed);
                emit(Op::ThrowError, std::uint32_t(ErrorCode::TypeError), constant(fromValue(vm_, ctx_.str("The iterator does not provide a 'throw' method"))));
                bind(proceed);
                emitCached(Op::GetProp, v, res, atom(String(u"value")));
                emit(Op::YieldDelegate, recv, v, 1);
                jump(top);
                bind(finished);
                emitCached(Op::GetProp, v, res, atom(String(u"value")));
                loadNumber(flag, 2);
                emit(Op::StrictEq, flag, std::uint16_t(recv + 1), flag);
                emitJump(Op::JFalse, flag, end);
                emit(Op::Await, v, v);
                emitFinallyFor(0);
                emitReturn(v);
                bind(noReturn);
                emit(Op::Mov, v, recv);
                emit(Op::Await, v, v);
                emitFinallyFor(0);
                emitReturn(v);
                bind(end);
                emit(Op::Mov, d, v);
            } else if (n.prefix) {
                // `yield*`: each resumption goes to the inner iterator's next, throw or return, whose result is given out as
                // it is; when it says it is done its value is the value of the expression (or, for a return, the return).
                const std::uint16_t src = exprAny(*n.a);
                const std::uint16_t it = temps(2);
                const std::uint16_t recv = temps(2);
                const std::uint16_t res = temp();
                Label top, finished, returned;
                iterBegin(it, src, true);
                emit(Op::LoadUndef, recv);
                loadNumber(std::uint16_t(recv + 1), 0);
                bind(top);
                // (What came is in `recv + 1`: opcodes.def. `GenStepper` knows these four instructions.)
                emit(Op::DelegateCall, res, it, recv);
                emitFusedJump(Op::JStrictEqI, std::uint16_t(recv + 1), 1, finished);
                emitFusedJump(Op::JStrictEqI, std::uint16_t(recv + 1), 3, returned);
                emit(Op::YieldDelegate, recv, res);
                jump(top);
                bind(returned);
                emitFinallyFor(0);
                emitReturn(res);
                bind(finished);
                emit(Op::Mov, d, res);
            } else {
                std::uint16_t v;
                if (n.a) {
                    v = exprAny(*n.a);
                } else {
                    v = temp();
                    emit(Op::LoadUndef, v);
                }
                // In an async generator the value is awaited first.
                if (asyncGen)
                    emit(Op::Await, v, v);
                emit(Op::Yield, d, v);
            }
            fn_->top = inner;
            (void)mark;
            return d;
        }
        case NK::Await: {
            if (!(fn_->block->flags & CodeBlock::kAsync))
                syntaxError(n, "await is only valid in async functions");
            const std::uint16_t mark = fn_->top;
            const std::uint16_t d = dest(dst);
            const std::uint16_t inner = fn_->top;
            const std::uint16_t v = exprAny(*n.a);
            emit(Op::Await, d, v, v >= inner);
            fn_->top = inner;
            (void)mark;
            return d;
        }
        case NK::ClassExpr: return classExpr(n, dst, String());
        case NK::BigIntLit: {
            bool ok = false;
            JSValue v = bigintFromText(vm_, n.text, &ok);
            if (!ok)
                syntaxError(n, "Invalid BigInt literal");
            const std::uint16_t d = dest(dst);
            emitLoadK(d, (v));
            return d;
        }
        case NK::RegExpLit: {
            const std::uint16_t d = dest(dst);
            const std::uint16_t pattern = constant(fromValue(vm_, ctx_.str(n.text)));
            const std::uint16_t flags = constant(fromValue(vm_, ctx_.str(n.extra().strs[0])));
            emit(&n == sharedLiteral_ ? Op::SharedRegExp : Op::NewRegExp, d, pattern, flags);
            return d;
        }
        case NK::NewTarget: {
            if (fn_->isProgram)
                syntaxError(n, "new.target expression is not allowed here");
            if (fn_->isArrow) {
                if (resolve(Id(u"%newtarget")).kind == Ref::Global)
                    syntaxError(n, "new.target expression is not allowed here");
                return loadVar(Id(u"%newtarget"), dst, n);
            }
            const std::uint16_t d = dest(dst);
            emit(Op::NewTarget, d);
            return d;
        }
        case NK::TemplateObject: {
            // One frozen array for the place in the source, with its `raw` twin.
            auto frozenArray = [&](const auto& items, const ecmascript::TreeSpan<std::uint8_t>* none = nullptr) {
                JSArray* a = vm_.newArray(vm_.protos.array, 0, std::uint32_t(items.size()));
                JSValue handle = toJSValue(a);
                for (std::size_t i = 0; i < items.size(); ++i)
                    a->append(vm_, none && i < none->size() && (*none)[i] ? JSValue::undefined() : fromValue(vm_, ctx_.str(items[i])));
                a->h.flags |= cellflags::kFrozen | cellflags::kNotExtensible;
                a->packed = 0;
                return handle;
            };
            JSValue cooked = frozenArray(n.extra().strs, &n.extra().noCooked);
            JSValue raw = frozenArray(n.extra().raws);
            {
                Key rawKey = vm_.internKey(std::string_view("raw"));
                asObject(cooked)->putOwn(vm_, rawKey, raw, 0);
                detail::decRef(rawKey);
            }
            const std::uint16_t d = dest(dst);
            emitLoadK(d, (cooked));
            return d;
        }
        default: unsupported(n, "this expression");
    }
}

std::uint16_t Compiler::templateLit(const Node& n, int dst)
{
    const std::uint16_t mark = fn_->top;
    const std::uint16_t t = temp();
    // The pieces in the registers after `t`, each a string where it is evaluated, joined by one `StrCat` (sixteen at a
    // time, as many as `concatAll` joins at once). A substitution that is a string literal (`${'x'}`) joins the text
    // around it here, so the run of constant text is one piece. The pieces of a template in a template are pieces of the outer one.
    std::uint32_t count = 1;
    bool first = true;  // (`t` not loaded yet)
    bool value = false;  // (a substitution is in `t`: `ToString` leaves a number as it is, `StrCat` makes the string)
    String text;
    const auto room = [&] {
        if (count < 16)
            return;
        emit(Op::StrCat, t, t, std::uint16_t(count));
        fn_->top = std::uint16_t(t + 1);
        count = 1;
        value = false;
    };
    const auto flush = [&] {
        if (first) {
            loadString(t, text);
            first = false;
        } else if (!text.empty()) {
            room();
            loadString(temp(), text);
            ++count;
        }
        text.clear();
    };
    const auto pieces = [&](const auto& self, const Node& from) -> void {
        const auto& strs = from.extra().strs;
        if (!strs.empty())
            text += strs[0];
        for (std::size_t i = 0; i < from.list.size(); ++i) {
            const Node& e = *from.list[i];
            if (e.kind == NK::StringLit && !e.legacyOctal) {
                text += e.text;
            } else if (e.kind == NK::TemplateLit) {
                self(self, e);
            } else if (first && text.empty()) {
                const std::uint16_t v = exprAny(e);
                emit(Op::ToString, t, v);
                fn_->top = std::uint16_t(t + 1);
                first = false;
                value = true;
            } else {
                flush();
                room();
                const std::uint16_t s = temp();
                const std::uint16_t v = exprAny(e);
                emit(Op::ToString, s, v);
                fn_->top = std::uint16_t(s + 1);
                ++count;
            }
            if (i + 1 < strs.size())
                text += strs[i + 1];
        }
    };
    pieces(pieces, n);
    flush();
    if (count > 1 || value)
        emit(Op::StrCat, t, t, std::uint16_t(count));
    fn_->top = std::uint16_t(t + 1);
    if (dst >= 0) {
        emit(Op::Mov, std::uint16_t(dst), t);
        fn_->top = mark;
        return std::uint16_t(dst);
    }
    fn_->top = mark + 1;
    // The register `t` was the first temp at `mark`; it is the result.
    return t;
}

std::uint16_t Compiler::arrayLit(const Node& n, int dst)
{
    const std::uint16_t mark = fn_->top;
    const std::uint16_t t = temp();
    // (An empty literal says so: it is a program's own array, which starts as one of int32s.)
    // (What a literal begins with by a spread is read before the array is made: compiled code makes both at once.)
    const std::uint16_t inner = fn_->top;
    const bool spreads = !n.list.empty() && n.list.front()->kind == NK::Spread;
    const std::uint16_t first = spreads ? exprAny(*n.list.front()->a) : 0;
    emit(Op::NewArray, t, std::uint32_t(std::min<std::size_t>(n.list.size(), 0xFFFF)), n.list.empty());
    for (const ecmascript::NodePtr& e : n.list) {
        if (e->kind == NK::Hole) {
            const std::uint16_t h = temp();
            emit(Op::LoadHole, h);
            emit(Op::ArrayPush, t, h);
        } else if (e->kind == NK::NumberRun) {
            // An array of them that nobody else sees, copied at once as a spread one is; one by one where that says no.
            const Vec<double>& numbers = *e->numbers;
            JSArray* const all = vm_.newArray(vm_.protos.array, 0, std::uint32_t(numbers.size()));
            const JSValue held = toJSValue(all);
            for (const double d : numbers)
                all->append(vm_, JSValue::boxNumber(d));
            const std::uint16_t src = temps(4), v = std::uint16_t(src + 1), i = std::uint16_t(src + 2), end = std::uint16_t(src + 3);
            emitLoadK(src, held);
            Label top, done;
            emit(Op::SpreadArr, v, t, src);
            emitJump(Op::JHole, v, done);
            loadNumber(i, 0);
            loadNumber(end, double(numbers.size()));
            bind(top);
            emit(Op::GetElem, v, src, i);
            emit(Op::ArrayPush, t, v);
            emit(Op::Inc, i, i);
            emitFusedJump(Op::JLt, i, end, top);
            bind(done);
        } else if (e->kind == NK::Spread) {
            const std::uint16_t src = spreads && &e == &n.list.front() ? first : exprAny(*e->a);
            const std::uint16_t it = temps(2);
            const std::uint16_t v = temp();
            Label top, done;
            // (A plain array is copied at once, and says so with a hole.)
            emit(Op::SpreadArr, v, t, src);
            emitJump(Op::JHole, v, done);
            iterBegin(it, src);
            bind(top);
            iterStep(v, it, done);
            emit(Op::ArrayPush, t, v);
            jump(top);
            bind(done);
        } else {
            const std::uint16_t v = exprAny(*e);
            emit(Op::ArrayPush, t, v);
        }
        fn_->top = inner;
    }
    if (dst >= 0) {
        emit(Op::Mov, std::uint16_t(dst), t);
        fn_->top = mark;
        return std::uint16_t(dst);
    }
    fn_->top = mark + 1;
    return t;
}

std::uint16_t Compiler::objectLit(const Node& n, int dst)
{
    const std::uint16_t mark = fn_->top;
    const std::uint16_t t = temp();
    // Room for the literal's properties, an odd count so that the cell is a multiple of 16 bytes (4.4).
    std::uint32_t inlineSlots = std::max<std::size_t>(3, n.list.size());
    // A spread brings properties the literal does not name: room for a few of them too, so that what follows is not
    // written out of line.
    for (const ecmascript::NodePtr& p : n.list)
        if (p->propKind == PropKind::Spread) {
            inlineSlots = std::max<std::uint32_t>(inlineSlots, 7);
            break;
        }
    const std::uint32_t dictHint =
        n.list.size() > kMaxFastProperties ? std::uint32_t(std::min<std::size_t>(n.list.size(), 0xFFFF)) : 0;
    inlineSlots = dictHint ? 3u : std::min<std::uint32_t>(inlineSlots | 1u, kMostInPlace);
    emit(Op::NewObject, t, inlineSlots, dictHint);
    for (const ecmascript::NodePtr& p : n.list) {
        const std::uint16_t inner = fn_->top;
        line_ = p->line ? p->line : line_;
        if (p->propKind == PropKind::Spread) {
            const std::uint16_t v = exprAny(*p->a);
            emit(Op::SpreadObj, t, v);
            fn_->top = inner;
            continue;
        }
        if (p->setsProto) {
            const std::uint16_t v = exprAny(*p->b);
            emit(Op::SetProto, t, v);
            fn_->top = inner;
            continue;
        }
        if (p->computed) {
            const std::uint16_t k = exprTemp(*p->a);
            // The key becomes a property key before the value is worked out.
            emit(Op::ToKey, k, k);
            if (p->propKind == PropKind::Getter || p->propKind == PropKind::Setter) {
                const std::uint16_t f = temp();
                function(*p->b, String(), f);
                homeFor(*p->b, f, t);
                emit(p->propKind == PropKind::Getter ? Op::InitGetterElem : Op::InitSetterElem, t, k, f);
            } else {
                const std::uint16_t v = temp();
                if (isAnonymousFunction(*p->b))
                    function(*p->b, String(), v);
                else
                    expr(*p->b, v);
                homeFor(*p->b, v, t);
                emit(Op::InitElem, t, k, v);
                if ((isFunctionNode(*p->b) || p->b->kind == NK::ClassExpr) && p->b->text.empty())
                    emit(Op::SetFnName, v, k);
            }
        } else {
            const Id name = p->text;
            if (p->propKind == PropKind::Getter || p->propKind == PropKind::Setter) {
                const std::uint16_t f = temp();
                function(*p->b, (p->propKind == PropKind::Getter ? u"get " : u"set ") + name.str(), f, true);
                homeFor(*p->b, f, t);
                emit(p->propKind == PropKind::Getter ? Op::InitGetter : Op::InitSetter, t, atom(name), f);
            } else if (!roomForName(name.str(), 0x4000)) {
                // The function's names are used up (an object literal of tens of thousands of keys): the key as a
                // constant in a register.
                const std::uint16_t k = temp();
                loadString(k, name.str());
                const std::uint16_t v = temp();
                exprNamed(*p->b, v, name);
                homeFor(*p->b, v, t);
                emit(Op::InitElem, t, k, v);
            } else {
                const std::uint16_t v = temp();
                exprNamed(*p->b, v, name);
                homeFor(*p->b, v, t);
                if (dictHint) {
                    emit(Op::InitProp, t, atom(name), v);
                    emit(Op::Cache, kNoCache);
                } else {
                    emitCached(Op::InitProp, t, atom(name), v);
                }
            }
        }
        fn_->top = inner;
    }
    if (dst >= 0) {
        emit(Op::Mov, std::uint16_t(dst), t);
        fn_->top = mark;
        return std::uint16_t(dst);
    }
    fn_->top = mark + 1;
    return t;
}

std::uint16_t Compiler::function(const Node& n, const String& inferredName, int dst, bool exactName)
{
    const String& childName = n.text.empty() || exactName ? inferredName : n.text;
    CodeBlock* child = lazyStub(n, childName);
    if (!child)
        child = compileFunction(whole(n), childName);
    const std::size_t index = fn_->block->children.size();
    fn_->block->children.push_back(child);
    if (child->flags & CodeBlock::kSmall)
        child->stubIndex = std::uint32_t(index);
    const std::uint16_t d = dest(dst);
    emit(Op::Closure, d, std::uint32_t(index));
    if (n.kind == NK::ArrowExpr && functionUsesSuper(n)) {
        // `super.x` inside the arrow means what it means in the method around it.
        const std::uint16_t h = temp();
        emit(Op::GetHome, h);
        emit(Op::SetHome, d, h);
        fn_->top = h;
    }
    return d;
}

void Compiler::storeThis(std::uint16_t src)
{
    if (fn_->isArrow) {
        storeVar(Id(u"this"), src, true, Node(NK::ThisExpr));
        return;
    }
    if (src != 0)
        emit(Op::Mov, 0, src);
    if (Binding* b = findInScopes(*fn_, Id(u"this"))) {
        if (b->boxed)
            emit(Op::PutBox, b->reg, 0);
        else
            emit(Op::Mov, b->reg, 0);
    }
}

void Compiler::checkClassMembers(const Node& n)
{
    bool hasConstructor = false;
    for (const ecmascript::NodePtr& m : n.list) {
        if ((m->kind == NK::FieldDef && m->b && containsArguments(*m->b)) || (m->kind == NK::StaticBlock && m->d && containsArguments(*m->d)))
            syntaxError(*m, "'arguments' is not allowed in class field initializer or static initialization block");
        if ((m->kind != NK::MethodDef && m->kind != NK::FieldDef) || m->computed || m->isPrivate || !m->a)
            continue;
        const bool isCtorName = m->a->text == u"constructor";
        if (m->kind == NK::FieldDef) {
            if (isCtorName || (m->isStatic && m->a->text == u"prototype"))
                syntaxError(*m, "Classes may not have a field named '" + toUtf8(m->a->text) + "'");
            continue;
        }
        if (m->isStatic && m->a->text == u"prototype")
            syntaxError(*m, "Classes may not have a static property named 'prototype'");
        if (m->propKind == PropKind::Constructor) {
            if (hasConstructor)
                syntaxError(*m, "A class may only have one constructor");
            hasConstructor = true;
            if (m->b->isGenerator || m->b->isAsync)
                syntaxError(*m, "Class constructor may not be a generator or async");
        } else if (isCtorName && !m->isStatic) {
            syntaxError(*m, "Class constructor may not be an accessor, a generator or async");
        }
    }
    // Private names: one declaration each, except a getter and a setter of the same kind of member.
    PoolOrderedMap<String, int> kinds;  // 1 getter, 2 setter, 4 anything else, 8 static
    for (const ecmascript::NodePtr& m : n.list) {
        if ((m->kind != NK::MethodDef && m->kind != NK::FieldDef) || !m->isPrivate)
            continue;
        Id pn = m->a->text;
        if (pn == u"#constructor")
            syntaxError(*m, "Classes may not have a private field named '#constructor'");
        const int kind = m->kind == NK::MethodDef && m->propKind == PropKind::Getter ? 1
                         : m->kind == NK::MethodDef && m->propKind == PropKind::Setter ? 2 : 4;
        const auto seen = kinds.find(pn);
        if (seen != kinds.end() && (kind == 4 || (seen->second & 7 & kind) || (seen->second & 4) || bool(seen->second & 8) != m->isStatic))
            syntaxError(*m, "Identifier '" + toUtf8(pn) + "' has already been declared");
        kinds[pn] |= kind | (m->isStatic ? 8 : 0);
    }
}

std::uint16_t Compiler::classExpr(const Node& cls, int dst, const String& inferredName, bool innerBinding)
{
    const String name = cls.text.empty() ? inferredName : cls.text;
    const bool derived = cls.a != nullptr;
    // A class's own name is bound in strict code, whatever surrounds the class.
    if (!cls.text.empty() && (cls.text == u"eval" || cls.text == u"arguments" || isStrictReserved(cls.text)))
        syntaxError(cls, cls.text == u"eval" || cls.text == u"arguments" ? "Unexpected eval or arguments in strict mode"
                                                                         : "Unexpected strict mode reserved word");
    struct ClassDepth
    {
        int& depth;
        explicit ClassDepth(int& d) : depth(d) { ++depth; }
        ~ClassDepth() { --depth; }
    } classDepth(classDepth_);
    checkClassMembers(cls);
    const Node* ctor = nullptr;
    for (const ecmascript::NodePtr& m : cls.list)
        if (m->kind == NK::MethodDef && m->propKind == PropKind::Constructor && !m->declared)
            ctor = m.get();
    for (const ecmascript::NodePtr& m : cls.list) {
        if ((m->kind == NK::MethodDef || m->kind == NK::FieldDef) && !m->computed && m->a && m->a->kind != NK::Identifier &&
            m->a->kind != NK::StringLit && m->a->kind != NK::NumberLit)
            unsupported(*m, "this class member name");
    }

    const std::uint16_t d = dest(dst);
    const std::uint16_t inner = fn_->top;
    Decorated decorated(decorated_);
    decoratedClass(cls, decorated);
    const bool scoped = innerBinding && !cls.text.empty();
    // The class's private names, each a binding of the scope the class's functions see; the fields and the methods
    // that use them are other functions, so each is captured.
    Ids privateNames;
    for (const ecmascript::NodePtr& m : cls.list)
        if (m->isPrivate && !m->declared && m->a && std::find(privateNames.begin(), privateNames.end(), Id(m->a->text)) == privateNames.end())
            privateNames.push_back(m->a->text);
    for (const auto& slot : decorated.storage)
        privateNames.push_back(slot.second);
    const bool anyScope = scoped || !privateNames.empty() || decorated.any;
    if (anyScope)
        pushScope();
    if (scoped) {
        // The name is in its dead zone until the class is made: `class C extends C {}` or a computed key reading `C` is
        // a ReferenceError. Only then is it checked, so methods that name their class read it without a test.
        // (A decorator can call a function that reads the name.)
        bool early = decorated.any || (derived && mentions(*cls.a, cls.text));
        for (const ecmascript::NodePtr& m : cls.list)
            early = early || ((m->kind == NK::MethodDef || m->kind == NK::FieldDef) && m->computed && m->a && mentions(*m->a, cls.text));
        Binding& b = declare(cls.text, BKind::Const);
        b.tdz = early;
        b.initialized = !early;
        emit(early ? Op::LoadUninit : Op::LoadUndef, b.reg);
        if (b.boxed)
            emit(Op::NewBox, b.reg);
    }
    // The heritage is outside the private names of the class (it sees the class name, in its dead zone): it is worked out
    // before they are declared.
    std::uint16_t heritage = 0;
    if (derived) {
        heritage = temp();
        expr(*cls.a, heritage);
    }
    if (decorated.any)
        decoratedStart(decorated, derived ? heritage : -1);
    // A class with very many private names keeps them in one array, not in a variable each: a function captures a
    // variable for each name it could use, and a function object has room for about a thousand.
    struct PopManyPrivates
    {
        Vec<ManyPrivates>* list = nullptr;
        ~PopManyPrivates()
        {
            if (list)
                list->pop_back();
        }
    } popManyPrivates;
    if (privateNames.size() > kManyPrivates) {
        ManyPrivates many;
        many.holder = u"%privates#" + fromUtf8(std::to_string(pc()));
        fn_->captured.insert(many.holder);
        Binding& b = declare(many.holder, BKind::Const);
        b.initialized = true;
        const std::uint16_t all = b.reg;
        emit(Op::NewArray, all, 0);
        const std::uint16_t one = temp();
        for (const Id pn : privateNames) {
            many.index.emplace(pn, std::uint32_t(many.index.size()));
            emit(Op::NewPrivateName, one, atom(pn));
            emit(Op::ArrayPush, all, one);
        }
        fn_->top--;
        if (b.boxed)
            emit(Op::NewBox, b.reg);
        manyPrivates_.push_back(std::move(many));
        popManyPrivates.list = &manyPrivates_;
        privateNames.clear();
    }
    for (const Id pn : privateNames) {
        fn_->captured.insert(pn);
        Binding& b = declare(pn, BKind::Const);
        b.initialized = true;
        emit(Op::NewPrivateName, b.reg, atom(pn));
        if (b.boxed)
            emit(Op::NewBox, b.reg);
    }
    const std::uint16_t f = temp();
    std::uint16_t sup = 0;
    if (derived) {
        sup = temp();
        emit(Op::Mov, sup, heritage);
    }

    // The constructor: the one written, or the one the class gets without it.
    ecmascript::NodePtr made;
    const Node* ctorFn = nullptr;
    if (ctor) {
        ctorFn = ctor->b.get();
    } else {
        made = newNode(NK::FunctionExpr, cls.line);
        made->isMethod = true;
        made->d = newNode(NK::Block, cls.line);
        if (derived) {
            ecmascript::NodePtr rest = newNode(NK::RestElement, cls.line);
            rest->a = newNode(NK::Identifier, cls.line);
            rest->a->text = u"args";
            made->list.push_back(std::move(rest));
            ecmascript::NodePtr call = newNode(NK::Call, cls.line);
            call->a = newNode(NK::SuperExpr, cls.line);
            ecmascript::NodePtr spread = newNode(NK::Spread, cls.line);
            spread->a = newNode(NK::Identifier, cls.line);
            spread->a->text = u"args";
            spread->declared = true;  // the rest array is passed on as it is, not iterated
            call->list.push_back(std::move(spread));
            ecmascript::NodePtr stmt = newNode(NK::ExprStatement, cls.line);
            stmt->a = std::move(call);
            made->d->list.push_back(std::move(stmt));
        }
        ctorFn = made.get();
    }
    if (ctorFn->isAsync || ctorFn->isGenerator)
        unsupported(*ctorFn, "this constructor");
    pendingFlags_ = std::uint32_t(CodeBlock::kClassConstructor) | (derived ? std::uint32_t(CodeBlock::kDerived) : 0u) |
                    (cls.text.empty() ? std::uint32_t(CodeBlock::kInferredName) : 0u) |
                    (derived && !ctor ? std::uint32_t(CodeBlock::kImplicit) : 0u);
    CodeBlock* ctorCode = compileFunction(*ctorFn, name);
    if (cls.srcEnd) {
        // A class's text is its constructor's.
        ctorCode->srcStart = cls.srcStart;
        ctorCode->srcEnd = cls.srcEnd;
    }
    {
        const std::size_t index = fn_->block->children.size();
        fn_->block->children.push_back(ctorCode);
        emit(Op::NewClass, f, std::uint32_t(index), derived ? std::uint32_t(sup) + 1 : 0);
    }

    const std::uint16_t proto = temp();
    emitCached(Op::GetProp, proto, f, atom(String(u"prototype")));

    Vec<const Node*> instanceFields, staticItems;
    for (const ecmascript::NodePtr& m : cls.list) {
        if (m->declared)
            continue;
        if ((decorated.any || m->isAccessor) && decoratedMember(*m, decorated, f, proto, instanceFields, staticItems))
            continue;
        if (m->kind == NK::FieldDef) {
            if (m->computed) {
                // The key is worked out here, once, in the order the class is written.
                const String holder = computedKeyName(*m);
                fn_->captured.insert(holder);
                Binding& hb = declare(holder, BKind::Const);
                hb.initialized = true;
                const std::uint16_t at = fn_->top;
                const std::uint16_t t = temp();
                expr(*m->a, t);
                emit(Op::ToKey, t, t);
                emit(Op::Mov, hb.reg, t);
                if (hb.boxed)
                    emit(Op::NewBox, hb.reg);
                fn_->top = at;
            }
            (m->isStatic ? staticItems : instanceFields).push_back(m.get());
            continue;
        }
        if (m->kind == NK::StaticBlock) {
            staticItems.push_back(m.get());
            continue;
        }
        if (m->kind != NK::MethodDef || m->propKind == PropKind::Constructor)
            continue;
        const std::uint16_t target = m->isStatic ? f : proto;
        if (m->isPrivate) {
            // Made once here; each instance (or the class, if static) gets it where its fields are set up.
            const String& pn = m->a->text;
            const Id holder = pn + (m->propKind == PropKind::Getter ? u" get" : m->propKind == PropKind::Setter ? u" set" : u" method");
            fn_->captured.insert(holder);
            Binding& hb = declare(holder, BKind::Const);
            hb.initialized = true;
            const std::uint16_t at = fn_->top;
            const std::uint16_t t = temp();
            function(*m->b, m->propKind == PropKind::Getter ? u"get " + pn : m->propKind == PropKind::Setter ? u"set " + pn : pn, t, true);
            emit(Op::SetHome, t, target);
            emit(Op::Mov, hb.reg, t);
            if (hb.boxed)
                emit(Op::NewBox, hb.reg);
            fn_->top = at;
            (m->isStatic ? staticItems : instanceFields).push_back(m.get());
            continue;
        }
        const std::uint16_t at = fn_->top;
        const Op plain = m->propKind == PropKind::Getter ? (m->computed ? Op::DefGetterElem : Op::DefGetter)
                         : m->propKind == PropKind::Setter ? (m->computed ? Op::DefSetterElem : Op::DefSetter)
                                                           : (m->computed ? Op::DefMethodElem : Op::DefMethod);
        if (m->computed) {
            const std::uint16_t k = exprTemp(*m->a);
            const std::uint16_t t = temp();
            function(*m->b, String(), t);
            emit(plain, target, k, t);
        } else {
            const std::uint16_t t = temp();
            function(*m->b, m->propKind == PropKind::Getter ? u"get " + m->a->text : m->propKind == PropKind::Setter ? u"set " + m->a->text : m->a->text, t, true);
            emit(plain, target, atom(m->a->text), t);
        }
        fn_->top = at;
    }
    if (!instanceFields.empty()) {
        const std::uint16_t at = fn_->top;
        const std::uint16_t t = temp();
        CodeBlock* init = compileInitFunction(instanceFields, false);
        const std::size_t index = fn_->block->children.size();
        fn_->block->children.push_back(init);
        emit(Op::Closure, t, std::uint32_t(index));
        emit(Op::SetHome, t, proto);
        emit(Op::SetFieldInit, f, t);
        fn_->top = at;
    }
    if (decorated.any)
        decoratedApply(decorated, name, f, proto, staticItems);
    if (scoped)
        storeVar(cls.text, f, true, cls);
    if (decorated.any)
        runInitializers(f, -1, -1, decorated.staticExtra);
    if (!staticItems.empty()) {
        const std::uint16_t at = fn_->top;
        const std::uint16_t base = temps(2);
        CodeBlock* init = compileInitFunction(staticItems, true);
        const std::size_t index = fn_->block->children.size();
        fn_->block->children.push_back(init);
        emit(Op::Closure, base, std::uint32_t(index));
        emit(Op::SetHome, base, f);
        emit(Op::Mov, base + 1, f);
        emit(Op::Call, base, base, 0);
        fn_->top = at;
    }
    if (decorated.any)
        runInitializers(f, -1, -1, decorated.classExtra);
    emit(Op::Mov, d, f);
    if (anyScope)
        popScope();
    fn_->top = inner;
    return d;
}

CodeBlock* Compiler::compileInitFunction(const Vec<const Node*>& items, bool isStatic)
{
    const bool saved = noFuse_;
    for (;;) {
        try {
            CodeBlock* block = compileInitOnce(items, isStatic);
            noFuse_ = saved;
            return block;
        } catch (const FusionOverflow&) {
            if (noFuse_) {
                noFuse_ = saved;
                throw;
            }
            noFuse_ = true;
        } catch (...) {
            noFuse_ = saved;
            throw;
        }
    }
}

/// What runs a class's fields (and, for a static one, its static blocks): a method-like function whose `this` is the
/// instance, or the class.
CodeBlock* Compiler::compileInitOnce(const Vec<const Node*>& items, bool isStatic)
{
    CodeBlock* block = vm_.newCodeBlock(nullptr, 0, false);
    block->flags |= CodeBlock::kStrict;
    block->file = file_;
    Fn child;
    child.isMethodFn = true;
    child.parent = fn_;
    child.block = block;
    child.strict = true;
    for (const Node* item : items) {
        if (item->kind == NK::FieldDef) {
            if (item->b)
                collectCaptured(*item->b, child.captured, captures_);
        } else if (item->kind == NK::StaticBlock) {
            collectCaptured(*item->d, child.captured, captures_);
        }
    }
    Fn* saved = fn_;
    const std::uint32_t savedLine = line_;
    Label* savedChain = chain_;
    chain_ = nullptr;
    Ids savedLabels;
    savedLabels.swap(pendingLabels_);
    fn_ = &child;
    try {
        fn_->top = 1;
        beginCode(block);
        block->nregs = 1;
        pushScope();
        if (isCaptured(Id(u"this"))) {
            Binding& b = declare(Id(u"this"), BKind::Var);
            emit(Op::Mov, b.reg, 0);
            if (b.boxed)
                emit(Op::NewBox, b.reg);
        }
        if (isCaptured(Id(u"%newtarget"))) {
            Binding& b = declare(Id(u"%newtarget"), BKind::Var);
            emit(Op::LoadUndef, b.reg);
            if (b.boxed)
                emit(Op::NewBox, b.reg);
        }
        if (isCaptured(Id(u"%all"))) {
            Binding& b = declare(Id(u"%noargs"), BKind::Var);
            emit(Op::LoadUndef, b.reg);
            if (b.boxed)
                emit(Op::NewBox, b.reg);
        }
        // Private methods go on first, then fields and blocks in the order they were written.
        Vec<const Node*> ordered;
        for (const Node* item : items)
            if (item->kind == NK::MethodDef)
                ordered.push_back(item);
        for (const Node* item : items)
            if (item->kind != NK::MethodDef)
                ordered.push_back(item);
        for (const Node* item : ordered) {
            line_ = item->line;
            const std::uint16_t mark = fn_->top;
            if (item->kind == NK::MethodDef) {
                const String& pn = item->a->text;
                const Id holder = pn + (item->propKind == PropKind::Getter ? u" get" : item->propKind == PropKind::Setter ? u" set" : u" method");
                const std::uint16_t sym = temp();
                loadVar(pn, sym, *item);
                const std::uint16_t fnReg = temp();
                loadVar(holder, fnReg, *item);
                emit(item->propKind == PropKind::Getter ? Op::DefPrivGetter : item->propKind == PropKind::Setter ? Op::DefPrivSetter : Op::DefPrivMethod,
                     0, sym, fnReg);
            } else if (item->kind == NK::StaticBlock) {
                // A static block is as the body of a function: its `var`s are its own.
                pushScope();
                const std::size_t outerVars = fn_->varScope;
                fn_->varScope = fn_->scopes.size() - 1;
                Ids vars;
                collectVars(*item->d, vars);
                for (const Id v : vars) {
                    Binding& b = declare(v, BKind::Var);
                    emit(Op::LoadUndef, b.reg);
                    if (b.boxed)
                        emit(Op::NewBox, b.reg);
                }
                statement(*item->d);
                fn_->varScope = outerVars;
                popScope();
            } else if (decoratedInit(*item, isStatic)) {
                // A field with decorators, or an accessor.
            } else if (item->isPrivate) {
                const std::uint16_t sym = temp();
                loadVar(item->a->text, sym, *item);
                const std::uint16_t v = temp();
                if (item->b)
                    exprNamed(*item->b, v, item->a->text);
                else
                    emit(Op::LoadUndef, v);
                emit(Op::DefPrivate, 0, sym, v);
                fn_->block->flags |= CodeBlock::kPrivate;
            } else if (item->computed) {
                const std::uint16_t key = temp();
                loadVar(computedKeyName(*item), key, *item);
                const std::uint16_t v = temp();
                if (item->b)
                    expr(*item->b, v);
                else
                    emit(Op::LoadUndef, v);
                emit(Op::InitElem, 0, key, v);
                if (item->b && (isFunctionNode(*item->b) || item->b->kind == NK::ClassExpr) && item->b->text.empty())
                    emit(Op::SetFnName, v, key);
            } else {
                const String key = item->a->text;
                const std::uint16_t v = temp();
                if (item->b)
                    exprNamed(*item->b, v, key);
                else
                    emit(Op::LoadUndef, v);
                if (isStatic) {
                    emit(Op::InitProp, 0, atom(key), v);
                    emit(Op::Cache, kNoCache);
                } else {
                    emitCached(Op::InitProp, 0, atom(key), v, 1);
                }
            }
            fn_->top = mark;
        }
        const std::uint16_t r = temp();
        emit(Op::LoadUndef, r);
        emit(Op::Ret, r);
        fn_->scopes.pop_back();
        endCode(child);
    } catch (...) {
        fn_ = saved;
        line_ = savedLine;
        chain_ = savedChain;
        pendingLabels_.swap(savedLabels);
        vm_.releaseCode(block);
        throw;
    }
    fn_ = saved;
    line_ = savedLine;
    chain_ = savedChain;
    pendingLabels_.swap(savedLabels);
    return block;
}

// ---------------------------------------------------------------------- decorators ---
// A class with decorators is made in the order of the proposal: the decorators and the computed keys are evaluated as
// they are written; then the decorators of the static methods and accessors are applied and these are defined, then those
// of the instances; then the decorators of the static fields and of the instance fields; then the decorators of the
// class. The engine's functions of `Op::Decorator` (builtins_script.cpp) call the decorators and run the initializers.

/// Looks at the class: whether it has decorators, and the private name of the slot of each `accessor` field. Evaluates
/// the decorators of the class, which are outside the scope of the class.
void Compiler::decoratedClass(const Node& cls, Decorated& dec)
{
    dec.any = cls.d != nullptr;
    dec.extraName = decoratorName(cls, u"extra");
    std::size_t index = 0;
    for (const ecmascript::NodePtr& m : cls.list) {
        ++index;
        if (m->declared || (m->kind != NK::MethodDef && m->kind != NK::FieldDef))
            continue;
        dec.any = dec.any || m->d;
        dec.instanceExtra = dec.instanceExtra || (m->d && m->kind == NK::MethodDef && !m->isStatic);
        if (m->isAccessor)
            dec.storage[m.get()] = u"#accessor " + fromUtf8(std::to_string(index));
    }
    if (dec.any)
        dec.classList = decoratorList(cls.d.get());
}

/// The decorators of a list, evaluated: an array with each decorator and the `this` of its call (the object of `@a.b`).
std::uint16_t Compiler::decoratorList(const Node* list)
{
    const std::uint16_t all = temp();
    emit(Op::NewArray, all, 0);
    if (!list)
        return all;
    for (const ecmascript::NodePtr& d : list->list) {
        const std::uint16_t mark = fn_->top;
        const std::uint16_t base = temps(2);
        bool member = d->kind == NK::Member && d->a->kind != NK::SuperExpr;
        for (const Node* link = d.get(); link && (link->kind == NK::Member || link->kind == NK::Call); link = link->a.get())
            member = member && !link->optional;
        if (member) {
            expr(*d->a, base + 1);
            emitMemberGet(*d, base, base + 1, d->computed ? exprAny(*d->b) : 0);
        } else {
            expr(*d, base);
            emit(Op::LoadUndef, base + 1);
        }
        emit(Op::ArrayPush, all, base);
        emit(Op::ArrayPush, all, base + 1);
        fn_->top = mark;
    }
    return all;
}

/// After the heritage (in register `parent`, or -1): the metadata object and the lists of the added initializers.
void Compiler::decoratedStart(Decorated& dec, int parent)
{
    dec.metadata = temp();
    dec.staticExtra = temp();
    dec.classExtra = temp();
    emit(Op::NewArray, dec.staticExtra, 0);
    emit(Op::NewArray, dec.classExtra, 0);
    const std::uint16_t mark = fn_->top;
    const std::uint16_t base = temps(3);
    emit(Op::Decorator, base, 2);
    emit(Op::LoadUndef, base + 1);
    if (parent >= 0)
        emit(Op::Mov, base + 2, std::uint16_t(parent));
    else
        emit(Op::LoadUndef, base + 2);
    emit(Op::Call, dec.metadata, base, 1);
    fn_->top = mark;
    if (dec.instanceExtra) {
        const std::uint16_t extra = hiddenBox(dec.extraName);
        emit(Op::NewArray, extra, 0);
        emit(Op::NewBox, extra);
    }
}

/// A member of a class with decorators or of a class with an accessor, where the class is written: its decorators and
/// its key are evaluated. True when the member needs nothing more from `classExpr`.
bool Compiler::decoratedMember(const Node& m, Decorated& dec, std::uint16_t f, std::uint16_t proto,
                               Vec<const Node*>& instanceFields, Vec<const Node*>& staticItems)
{
    if (dec.instanceExtra && !dec.markerPushed) {
        instanceFields.push_back(&dec.marker);
        dec.markerPushed = true;
    }
    if ((m.kind != NK::MethodDef && m.kind != NK::FieldDef) || m.propKind == PropKind::Constructor)
        return false;
    if (m.d) {
        dec.lists[&m] = decoratorList(m.d.get());
        if (m.kind == NK::FieldDef) {
            const std::uint16_t inits = hiddenBox(decoratorName(m, u"inits"));
            emit(Op::LoadUndef, inits);
            emit(Op::NewBox, inits);
            dec.inits[&m] = inits;
            const std::uint16_t extra = hiddenBox(decoratorName(m, u"extra"));
            emit(Op::NewArray, extra, 0);
            emit(Op::NewBox, extra);
            if (!m.isAccessor)
                dec.fields.push_back(&m);
        }
    }
    if (m.kind == NK::FieldDef && !m.isAccessor)
        return false;
    if (m.kind == NK::MethodDef) {
        dec.elements.push_back(&m);
        if (m.isPrivate)
            return false;  // (its function is made where it is written, as without decorators)
        if (m.computed) {
            const std::uint16_t k = temp();
            expr(*m.a, k);
            emit(Op::ToKey, k, k);
            dec.keys[&m] = k;
        }
        return true;
    }
    // An accessor: its key, then its getter and its setter.
    if (m.computed) {
        const std::uint16_t key = hiddenBox(computedKeyName(m));
        const std::uint16_t at = fn_->top;
        const std::uint16_t t = temp();
        expr(*m.a, t);
        emit(Op::ToKey, t, t);
        emit(Op::Mov, key, t);
        emit(Op::NewBox, key);
        fn_->top = at;
    }
    makeAccessor(m, dec);
    Vec<const Node*>& items = m.isStatic ? staticItems : instanceFields;
    if (m.isPrivate) {
        const auto& [getter, setter] = dec.accessors.at(&m);
        for (const char16_t* half : {u" get", u" set"}) {
            const std::uint16_t holder = hiddenBox(m.a->text + half);
            emit(Op::LoadUndef, holder);
            emit(Op::NewBox, holder);
        }
        items.push_back(getter);
        items.push_back(setter);
    }
    items.push_back(&m);
    if (dec.any)
        dec.elements.push_back(&m);
    else
        decoratedElement(m, dec, f, proto);
    return true;
}

/// The getter and the setter of an accessor: `get() { return this.#slot; }` and `set(value) { this.#slot = value; }`.
void Compiler::makeAccessor(const Node& m, Decorated& dec)
{
    const auto slot = [&] {
        ecmascript::NodePtr member = newNode(NK::Member, m.line);
        member->a = newNode(NK::ThisExpr, m.line);
        member->computed = true;
        member->b = newNode(NK::Identifier, m.line);
        member->b->text = dec.storage.at(&m);
        member->b->isPrivate = true;
        return member;
    };
    const auto method = [&](PropKind kind) {
        ecmascript::NodePtr fn = newNode(NK::FunctionExpr, m.line);
        fn->isMethod = true;
        fn->d = newNode(NK::Block, m.line);
        ecmascript::NodePtr statement;
        if (kind == PropKind::Getter) {
            statement = newNode(NK::ReturnStmt, m.line);
            statement->a = slot();
        } else {
            fn->list.push_back(newNode(NK::Identifier, m.line));
            fn->list.back()->text = u"value";
            ecmascript::NodePtr assign = newNode(NK::Assign, m.line);
            assign->op = Tok::Assign;
            assign->a = slot();
            assign->b = newNode(NK::Identifier, m.line);
            assign->b->text = u"value";
            statement = newNode(NK::ExprStatement, m.line);
            statement->a = std::move(assign);
        }
        fn->d->list.push_back(std::move(statement));
        ecmascript::NodePtr def = newNode(NK::MethodDef, m.line);
        def->propKind = kind;
        def->isStatic = m.isStatic;
        def->isPrivate = m.isPrivate;
        if (m.isPrivate) {
            def->a = newNode(NK::StringLit, m.line);
            def->a->text = m.a->text;
        }
        def->b = std::move(fn);
        dec.made.push_back(std::move(def));
        return static_cast<const Node*>(dec.made.back().get());
    };
    const Node* getter = method(PropKind::Getter);
    dec.accessors[&m] = {getter, method(PropKind::Setter)};
}

/// A method or an accessor gets its functions, its decorators are applied, and it is defined.
void Compiler::decoratedElement(const Node& m, Decorated& dec, std::uint16_t f, std::uint16_t proto)
{
    const std::uint16_t mark = fn_->top;
    const std::uint16_t target = m.isStatic ? f : proto;
    const bool has = dec.lists.count(&m) != 0;
    // The function of a public element, or of an accessor. With decorators its name is set now, for the decorators to see.
    const auto make = [&](const Node& fn, PropKind kind, std::uint16_t key, std::uint16_t dst) {
        if (m.computed) {
            function(fn, String(), dst);
            if (has)
                emit(Op::SetFnName, dst, key, kind == PropKind::Getter ? 1 : kind == PropKind::Setter ? 2 : 0);
        } else {
            function(fn, (kind == PropKind::Getter ? u"get " : kind == PropKind::Setter ? u"set " : u"") + m.a->text, dst, true);
        }
        if (has)
            emit(Op::SetHome, dst, target);
    };
    const auto define = [&](PropKind kind, std::uint16_t key, std::uint16_t value) {
        if (m.computed)
            emit(kind == PropKind::Getter ? Op::DefGetterElem : kind == PropKind::Setter ? Op::DefSetterElem : Op::DefMethodElem, target, key, value);
        else
            emit(kind == PropKind::Getter ? Op::DefGetter : kind == PropKind::Setter ? Op::DefSetter : Op::DefMethod, target, atom(m.a->text), value);
    };
    // The hidden variable with a private method, or with one half of a private accessor.
    const auto holder = [&](PropKind kind) {
        return findInScopes(*fn_, m.a->text + (kind == PropKind::Getter ? u" get" : kind == PropKind::Setter ? u" set" : u" method"));
    };
    const auto keep = [&](PropKind kind, std::uint16_t value) {
        const Binding* b = holder(kind);
        emit(b->boxed ? Op::PutBox : Op::Mov, b->reg, value);
    };
    if (m.kind == NK::FieldDef) {
        const auto& [getter, setter] = dec.accessors.at(&m);
        std::uint16_t key = 0;
        if (m.computed && !m.isPrivate) {
            key = temp();
            emit(Op::GetBox, key, findInScopes(*fn_, computedKeyName(m))->reg);
        }
        const std::uint16_t g = temp(), s = temp();
        make(*getter->b, PropKind::Getter, key, g);
        make(*setter->b, PropKind::Setter, key, s);
        if (has) {
            const std::uint16_t pair = temp();
            emit(Op::NewArray, pair, 0);
            emit(Op::ArrayPush, pair, g);
            emit(Op::ArrayPush, pair, s);
            const std::uint16_t inits = decorate(u"accessor", m, dec, pair, m.isPrivate ? -1 : target);
            emit(Op::PutBox, dec.inits.at(&m), inits);
            if (m.isPrivate) {
                const std::uint16_t k = temp();
                emit(Op::LoadInt, k, 0);
                emit(Op::GetElem, g, pair, k);
                emit(Op::LoadInt, k, 1);
                emit(Op::GetElem, s, pair, k);
            }
        } else if (!m.isPrivate) {
            define(PropKind::Getter, key, g);
            define(PropKind::Setter, key, s);
        }
        if (m.isPrivate) {
            keep(PropKind::Getter, g);
            keep(PropKind::Setter, s);
        }
    } else if (m.isPrivate) {
        if (has) {
            const Binding* b = holder(m.propKind);
            const std::uint16_t t = temp();
            emit(b->boxed ? Op::GetBox : Op::Mov, t, b->reg);
            keep(m.propKind, decorate(m.propKind == PropKind::Getter ? u"getter" : m.propKind == PropKind::Setter ? u"setter" : u"method", m, dec, t, -1));
        }
    } else {
        const std::uint16_t key = m.computed ? dec.keys.at(&m) : 0;
        const std::uint16_t t = temp();
        make(*m.b, m.propKind, key, t);
        if (has)
            decorate(m.propKind == PropKind::Getter ? u"getter" : m.propKind == PropKind::Setter ? u"setter" : u"method", m, dec, t, target);
        else
            define(m.propKind, key, t);
    }
    fn_->top = mark;
}

/// A call of the engine's function that applies the decorators of element `m`, of kind `kind`, to the value in register
/// `value` (-1: none). The function defines the element on the object in register `target` (-1: the caller does it).
/// The result is in the register that comes back.
std::uint16_t Compiler::decorate(const char16_t* kind, const Node& m, Decorated& dec, int value, int target)
{
    const std::uint16_t base = temps(12);
    emit(Op::Decorator, base, 0);
    emit(Op::LoadUndef, base + 1);
    loadString(base + 2, kind);
    emit(Op::Mov, base + 3, dec.lists.at(&m));
    // The name the decorator sees, and the key: the private name itself for a private element.
    if (m.isPrivate) {
        loadString(base + 4, m.a->text);
        loadVar(m.a->text, base + 5, m);
        fn_->block->flags |= CodeBlock::kPrivate;
    } else {
        if (!m.computed)
            loadString(base + 4, m.a->text);
        else if (m.kind == NK::MethodDef)
            emit(Op::Mov, base + 4, dec.keys.at(&m));
        else
            emit(Op::GetBox, base + 4, findInScopes(*fn_, computedKeyName(m))->reg);
        emit(Op::Mov, base + 5, base + 4);
    }
    emit(m.isStatic ? Op::LoadTrue : Op::LoadFalse, base + 6);
    emit(m.isPrivate ? Op::LoadTrue : Op::LoadFalse, base + 7);
    emit(Op::Mov, base + 8, dec.metadata);
    // Where addInitializer puts a function: a list of the field or accessor, or the list of the class's methods.
    if (m.kind == NK::FieldDef)
        emit(Op::GetBox, base + 9, findInScopes(*fn_, decoratorName(m, u"extra"))->reg);
    else if (m.isStatic)
        emit(Op::Mov, base + 9, dec.staticExtra);
    else
        emit(Op::GetBox, base + 9, findInScopes(*fn_, dec.extraName)->reg);
    if (value >= 0)
        emit(Op::Mov, base + 10, std::uint16_t(value));
    else
        emit(Op::LoadUndef, base + 10);
    if (target >= 0)
        emit(Op::Mov, base + 11, std::uint16_t(target));
    else
        emit(Op::LoadUndef, base + 11);
    emit(Op::Call, base, base, 10);
    return base;
}

/// After the body of the class: the decorators are applied. The class in `f` is then the one its decorators gave.
void Compiler::decoratedApply(Decorated& dec, Id name, std::uint16_t f, std::uint16_t proto, Vec<const Node*>& staticItems)
{
    const std::uint16_t mark = fn_->top;
    for (const Node* m : dec.elements)
        if (m->isStatic)
            decoratedElement(*m, dec, f, proto);
    // The private methods of the class itself go on the class as it is before its decorators.
    Vec<const Node*> methods;
    for (const Node* item : staticItems)
        if (item->kind == NK::MethodDef)
            methods.push_back(item);
    if (!methods.empty()) {
        staticItems.erase(std::remove_if(staticItems.begin(), staticItems.end(), [](const Node* item) { return item->kind == NK::MethodDef; }),
                          staticItems.end());
        const std::uint16_t base = temps(2);
        CodeBlock* init = compileInitFunction(methods, true);
        const std::size_t index = fn_->block->children.size();
        fn_->block->children.push_back(init);
        emit(Op::Closure, base, std::uint32_t(index));
        emit(Op::SetHome, base, f);
        emit(Op::Mov, base + 1, f);
        emit(Op::Call, base, base, 0);
        fn_->top = mark;
    }
    for (const Node* m : dec.elements)
        if (!m->isStatic)
            decoratedElement(*m, dec, f, proto);
    for (const bool isStatic : {true, false})
        for (const Node* m : dec.fields)
            if (m->isStatic == isStatic) {
                emit(Op::PutBox, dec.inits.at(m), decorate(u"field", *m, dec, -1, -1));
                fn_->top = mark;
            }
    const std::uint16_t base = temps(12);
    emit(Op::Decorator, base, 0);
    emit(Op::LoadUndef, base + 1);
    loadString(base + 2, u"class");
    emit(Op::Mov, base + 3, dec.classList);
    loadString(base + 4, name);
    emit(Op::LoadUndef, base + 5);
    emit(Op::LoadFalse, base + 6);
    emit(Op::LoadFalse, base + 7);
    emit(Op::Mov, base + 8, dec.metadata);
    emit(Op::Mov, base + 9, dec.classExtra);
    emit(Op::Mov, base + 10, f);
    emit(Op::LoadUndef, base + 11);
    emit(Op::Call, f, base, 10);
    fn_->top = mark;
}

/// A call of the engine's function that runs initializers on `receiver`: the ones in register `initializers` make the
/// value in register `value` anew, and the ones in register `extra` run after them. -1: none.
void Compiler::runInitializers(std::uint16_t receiver, int initializers, int value, int extra)
{
    const std::uint16_t mark = fn_->top;
    const std::uint16_t base = temps(6);
    emit(Op::Decorator, base, 1);
    emit(Op::LoadUndef, base + 1);
    emit(Op::Mov, base + 2, receiver);
    int at = base + 3;
    for (const int r : {initializers, value, extra}) {
        if (r >= 0)
            emit(Op::Mov, std::uint16_t(at), std::uint16_t(r));
        else
            emit(Op::LoadUndef, std::uint16_t(at));
        ++at;
    }
    emit(Op::Call, value >= 0 ? std::uint16_t(value) : base, base, 4);
    fn_->top = mark;
}

/// In the function that runs the fields: a field with decorators or an accessor is set up on `this`, and the
/// initializers that decorators added run. False for another field.
bool Compiler::decoratedInit(const Node& item, bool isStatic)
{
    if (item.kind == NK::Empty) {
        const std::uint16_t extra = temp();
        loadVar(decorated_->extraName, extra, item);
        runInitializers(0, -1, -1, extra);
        return true;
    }
    if (item.kind != NK::FieldDef || (!item.d && !item.isAccessor))
        return false;
    const std::uint16_t v = temp();
    if (!item.b) {
        emit(Op::LoadUndef, v);
    } else if (item.computed) {
        expr(*item.b, v);
        if ((isFunctionNode(*item.b) || item.b->kind == NK::ClassExpr) && item.b->text.empty())
            emit(Op::SetFnName, v, loadVar(computedKeyName(item), -1, item));
    } else {
        exprNamed(*item.b, v, item.a->text);
    }
    if (item.d)
        runInitializers(0, loadVar(decoratorName(item, u"inits"), -1, item), v, -1);
    if (item.isAccessor || item.isPrivate) {
        const std::uint16_t sym = loadVar(item.isAccessor ? decorated_->storage.at(&item) : item.a->text, -1, item);
        emit(Op::DefPrivate, 0, sym, v);
        fn_->block->flags |= CodeBlock::kPrivate;
    } else if (item.computed) {
        emit(Op::InitElem, 0, loadVar(computedKeyName(item), -1, item), v);
    } else if (isStatic) {
        emit(Op::InitProp, 0, atom(item.a->text), v);
        emit(Op::Cache, kNoCache);
    } else {
        emitCached(Op::InitProp, 0, atom(item.a->text), v);
    }
    if (item.d)
        runInitializers(0, -1, -1, loadVar(decoratorName(item, u"extra"), -1, item));
    return true;
}

std::uint16_t Compiler::unary(const Node& n, int dst)
{
    const std::uint16_t mark = fn_->top;
    switch (n.op) {
        case Tok::Bang:
        case Tok::Minus:
        case Tok::Plus:
        case Tok::Tilde: {
            if (n.op == Tok::Minus && n.a->kind == NK::NumberLit) {
                const std::uint16_t d = dest(dst);
                loadNumber(d, -n.a->number);
                return d;
            }
            const std::uint16_t v = exprLooked(*n.a);
            fn_->top = mark;
            const std::uint16_t d = dest(dst);
            emit(n.op == Tok::Bang ? Op::Not : n.op == Tok::Minus ? Op::Neg : n.op == Tok::Plus ? Op::ToNumber : Op::BitNot, d, v);
            return d;
        }
        case Tok::TypeOf: {
            std::uint16_t v;
            if (n.a->kind == NK::Identifier && !beforeItsTurn(n.a->text))
                v = loadVar(n.a->text, -1, *n.a, /*forTypeof=*/true);
            else
                v = exprAny(*n.a);
            fn_->top = mark;
            const std::uint16_t d = dest(dst);
            emit(Op::TypeOf, d, v);
            return d;
        }
        case Tok::Void: {
            exprAny(*n.a);
            fn_->top = mark;
            const std::uint16_t d = dest(dst);
            emit(Op::LoadUndef, d);
            return d;
        }
        case Tok::Delete: {
            const Node& target = *n.a;
            if (target.kind == NK::Identifier && fn_->strict)
                syntaxError(n, "Delete of an unqualified identifier in strict mode.");
            if (target.kind == NK::Member && target.computed && target.b && target.b->kind == NK::Identifier && target.b->isPrivate)
                syntaxError(n, "Private fields can not be deleted");
            if (target.kind == NK::Member && target.a->kind == NK::SuperExpr) {
                // `delete super.x`: `this` is looked at, the key is evaluated (and not made a key), then a ReferenceError.
                exprAny(*target.a);
                if (target.computed)
                    exprAny(*target.b);
                fn_->top = mark;
                emit(Op::ThrowError, std::uint32_t(ErrorCode::ReferenceError), constant(fromValue(vm_, ctx_.str("Unsupported reference to 'super'"))));
                const std::uint16_t d = dest(dst);
                emit(Op::LoadFalse, d);
                return d;
            }
            if ((target.kind == NK::Member || target.kind == NK::Call) && hasOptionalLink(target)) {
                // `delete a?.b`: a chain that stops at a `?.` deletes nothing and gives true.
                const std::uint16_t d = dst >= 0 ? std::uint16_t(dst) : temp();
                Label stopped, end;
                Label* savedChain = chain_;
                const bool savedUsed = chainUsed_;
                chain_ = &stopped;
                if (target.kind == NK::Call) {
                    call(target, -1, false);
                    emit(Op::LoadTrue, d);
                } else {
                    const std::uint16_t o = exprTemp(*target.a);
                    if (target.optional)
                        emitJump(Op::JNullish, o, stopped);
                    if (target.computed) {
                        chain_ = nullptr;
                        const std::uint16_t k = exprAny(*target.b);
                        emit(Op::DelElem, d, o, k);
                    } else {
                        emit(Op::DelProp, d, o, atom(target.text));
                    }
                }
                chain_ = savedChain;
                chainUsed_ = savedUsed;
                jump(end);
                bind(stopped);
                emit(Op::LoadTrue, d);
                bind(end);
                fn_->top = dst >= 0 ? mark : std::uint16_t(d + 1);
                return d;
            }
            if (target.kind == NK::Member) {
                const std::uint16_t o = exprTemp(*target.a);
                if (target.computed) {
                    const std::uint16_t k = exprAny(*target.b);
                    fn_->top = mark;
                    const std::uint16_t d = dest(dst);
                    emit(Op::DelElem, d, o, k);
                    return d;
                }
                fn_->top = mark;
                const std::uint16_t d = dest(dst);
                emit(Op::DelProp, d, o, atom(target.text));
                return d;
            }
            // A name that the object of a `with` around it has is deleted from that object.
            const Vec<Ref> withs = target.kind == NK::Identifier && openWiths_ ? withRefs(target.text) : Vec<Ref>();
            const Vec<Ref> hiders = target.kind == NK::Identifier && resolve(target.text).kind == Ref::Upval ? evalEnvRefs(target.text) : Vec<Ref>();
            if (target.kind == NK::Identifier && (!withs.empty() || !hiders.empty() || resolve(target.text).kind == Ref::Global)) {
                // An eval-declared variable can be deleted; so can a configurable property of the global object.
                const bool global = resolve(target.text).kind == Ref::Global;
                const Vec<Ref> envs = global ? evalEnvRefs() : hiders;
                const std::uint16_t d = dst >= 0 ? std::uint16_t(dst) : temp();
                const std::uint16_t inner = fn_->top;
                Label done;
                withLookup(withs, target.text, done, [&](std::uint16_t obj) { emit(Op::DelProp, d, obj, atom(target.text)); });
                for (const Ref& e : envs) {
                    const std::uint16_t env = loadEnv(e), flag = temp();
                    emit(Op::EnvHas, flag, env, atom(target.text));
                    Label next;
                    emitJump(Op::JFalse, flag, next);
                    emit(Op::DelProp, d, env, atom(target.text));
                    jump(done);
                    bind(next);
                    fn_->top = inner;
                }
                if (global)
                    emit(Op::DelGlobal, d, atom(target.text));
                else
                    emit(Op::LoadFalse, d);
                bind(done);
                fn_->top = dst >= 0 ? mark : std::uint16_t(d + 1);
                return d;
            }
            if (target.kind != NK::Identifier)
                exprAny(target);
            fn_->top = mark;
            const std::uint16_t d = dest(dst);
            emit(target.kind == NK::Identifier ? Op::LoadFalse : Op::LoadTrue, d);
            return d;
        }
        default: unsupported(n, "this unary operator");
    }
}

namespace {

Op binaryOp(Tok t, bool* ok)
{
    *ok = true;
    switch (t) {
        case Tok::Plus: return Op::Add;
        case Tok::Minus: return Op::Sub;
        case Tok::Star: return Op::Mul;
        case Tok::Slash: return Op::Div;
        case Tok::Percent: return Op::Mod;
        case Tok::StarStar: return Op::Exp;
        case Tok::Amp: return Op::BitAnd;
        case Tok::Pipe: return Op::BitOr;
        case Tok::Caret: return Op::BitXor;
        case Tok::Shl: return Op::Shl;
        case Tok::Shr: return Op::Shr;
        case Tok::UShr: return Op::UShr;
        case Tok::Lt: return Op::Lt;
        case Tok::Gt: return Op::Gt;
        case Tok::Le: return Op::Le;
        case Tok::Ge: return Op::Ge;
        case Tok::EqEq: return Op::Eq;
        case Tok::NotEq: return Op::Ne;
        case Tok::EqEqEq: return Op::StrictEq;
        case Tok::NotEqEq: return Op::StrictNe;
        case Tok::In: return Op::In;
        case Tok::InstanceOf: return Op::InstanceOf;
        default: *ok = false; return Op::Nop;
    }
}

Op compoundOp(Tok t, bool* ok)
{
    switch (t) {
        case Tok::PlusAssign: return binaryOp(Tok::Plus, ok);
        case Tok::MinusAssign: return binaryOp(Tok::Minus, ok);
        case Tok::StarAssign: return binaryOp(Tok::Star, ok);
        case Tok::SlashAssign: return binaryOp(Tok::Slash, ok);
        case Tok::PercentAssign: return binaryOp(Tok::Percent, ok);
        case Tok::StarStarAssign: return binaryOp(Tok::StarStar, ok);
        case Tok::ShlAssign: return binaryOp(Tok::Shl, ok);
        case Tok::ShrAssign: return binaryOp(Tok::Shr, ok);
        case Tok::UShrAssign: return binaryOp(Tok::UShr, ok);
        case Tok::AmpAssign: return binaryOp(Tok::Amp, ok);
        case Tok::PipeAssign: return binaryOp(Tok::Pipe, ok);
        case Tok::CaretAssign: return binaryOp(Tok::Caret, ok);
        default: *ok = false; return Op::Nop;
    }
}

/// The form of an arithmetic or bitwise operator that takes a small integer constant, or Nop.
Op immediateOp(Op op) noexcept
{
    switch (op) {
        case Op::Mul: return Op::MulI;
        case Op::Mod: return Op::ModI;
        case Op::BitAnd: return Op::BitAndI;
        case Op::BitOr: return Op::BitOrI;
        case Op::BitXor: return Op::BitXorI;
        case Op::Shl: return Op::ShlI;
        case Op::Shr: return Op::ShrI;
        case Op::UShr: return Op::UShrI;
        default: return Op::Nop;
    }
}

Op immediateJump(Op op) noexcept
{
    switch (op) {
        case Op::JLt: return Op::JLtI;
        case Op::JLe: return Op::JLeI;
        case Op::JGt: return Op::JGtI;
        case Op::JGe: return Op::JGeI;
        case Op::JNotLt: return Op::JNotLtI;
        case Op::JNotLe: return Op::JNotLeI;
        case Op::JNotGt: return Op::JNotGtI;
        case Op::JNotGe: return Op::JNotGeI;
        case Op::JStrictNe: return Op::JStrictNeI;
        case Op::JStrictEq: return Op::JStrictEqI;
        default: return Op::Nop;
    }
}

/// 1 when a test is a literal that is always true (`true`, a non-zero number), 0 when always false, -1 otherwise.
int constantTest(const Node& n) noexcept
{
    if (n.kind == NK::BoolLit)
        return n.number != 0 ? 1 : 0;
    if (n.kind == NK::NumberLit)
        return n.number != 0 && n.number == n.number ? 1 : 0;
    return -1;
}

bool smallInt(const Node& n) noexcept
{
    return n.kind == NK::NumberLit && n.number >= -32768 && n.number <= 32767 && n.number == double(std::int16_t(n.number)) &&
           !(n.number == 0 && std::signbit(n.number));
}

}  // namespace

std::uint16_t Compiler::binary(const Node& n, int dst)
{
    if (n.a->kind != NK::Binary)
        return binaryStep(n, dst, -1);
    // `a + b + c + ...` leans to the left: a loop over the spine keeps a long chain off the native stack.
    Vec<const Node*> spine;
    for (const Node* cur = &n; cur->kind == NK::Binary; cur = cur->a.get())
        spine.push_back(cur);
    const std::uint32_t savedLine = line_;
    int result = -1;
    // A run of sums whose left side is a string by then, `'a' + x + 'b' + y`: operand k of the chain is `spine[m - k]->b`
    // (operand 0 is the innermost left side). `from` is the first operand that is added to a string, `to` the last
    // of the run. With two or more of them, each is made a string where it is evaluated (`ToConcat`, which is what
    // `+` does to its right side when its left side is a string) and one `StrCat` joins them: one new string,
    // where a sum for each made one each.
    const std::size_t m = spine.size();
    const auto operand = [&](std::size_t k) -> const Node& { return k == 0 ? *spine[m - 1]->a : *spine[m - k]->b; };
    const auto plus = [&](std::size_t k) { return spine[m - k]->op == Tok::Plus; };
    // Operands `first` to `last`, each made a string, in the next registers.
    const auto pieces = [&](std::size_t first, std::size_t last) {
        for (std::size_t k = first; k <= last; ++k) {
            if (spine[m - k]->line)
                line_ = spine[m - k]->line;
            const Node& piece = operand(k);
            const std::uint16_t r = temp();
            expr(piece, r);
            fn_->top = std::uint16_t(r + 1);
            if (!makesString(piece))
                emit(Op::ToConcat, r, r);
        }
    };
    std::size_t from = 0, to = 0;
    bool convert = false;  // (`x + '-' + y`: x is made a string first, since the literal beside it does nothing)
    if (plus(1) && makesString(operand(0))) {
        from = 1;
    } else {
        for (std::size_t k = 1; k < m && !from; ++k)
            if (plus(k) && makesString(operand(k))) {
                convert = operand(k).kind == NK::StringLit;
                from = convert ? k : k + 1;
            }
    }
    if (from) {
        to = from;
        while (to <= m && plus(to))
            ++to;
        --to;
    }
    if (!from || to < from + 1) {
        for (std::size_t i = spine.size(); i-- > 0;) {
            if (spine[i]->line)
                line_ = spine[i]->line;
            result = binaryStep(*spine[i], i == 0 ? dst : -1, result);
        }
        line_ = savedLine;
        return std::uint16_t(result);
    }
    static constexpr std::uint32_t kWindow = 16;  // (as many as `concatAll` joins at once)
    if (convert && from == 1 && to == m && m <= kWindow && dst >= 0 && growsAt(operand(0), dst)) {
        bool stable = true;
        for (std::size_t k = 2; k <= m && stable; ++k)
            stable = stableAcross(operand(0), operand(k));
        if (stable) {
            // `s = s + '-' + x`: s as a string, and the rest goes to its end.
            const std::uint16_t s = temp();
            emit(Op::ToConcat, s, std::uint16_t(dst));
            pieces(1, m);
            emit(Op::Mov, std::uint16_t(dst), s);
            emit(Op::AppendAll, std::uint16_t(dst), std::uint16_t(s + 1), std::uint16_t(m));
            fn_->top = s;
            line_ = savedLine;
            return std::uint16_t(dst);
        }
    }
    // The sum up to the run, in a temporary of its own (the first register of the window).
    if (from == 1) {
        result = temp();
        expr(operand(0), result);
    } else {
        for (std::size_t k = 1; k < from; ++k) {
            if (spine[m - k]->line)
                line_ = spine[m - k]->line;
            result = binaryStep(*spine[m - k], -1, result);
        }
    }
    const std::uint16_t base = std::uint16_t(result);
    fn_->top = std::uint16_t(base + 1);
    if (convert)
        emit(Op::ToConcat, base, base);
    std::uint32_t count = 1;
    for (std::size_t k = from; k <= to; ++k) {
        if (count == kWindow) {
            emit(Op::StrCat, base, base, std::uint16_t(count));
            fn_->top = std::uint16_t(base + 1);
            count = 1;
        }
        pieces(k, k);
        ++count;
    }
    fn_->top = base;
    if (to == m) {
        const std::uint16_t d = dest(dst);
        emit(Op::StrCat, d, base, std::uint16_t(count));
        line_ = savedLine;
        return d;
    }
    emit(Op::StrCat, base, base, std::uint16_t(count));
    fn_->top = std::uint16_t(base + 1);
    result = base;
    for (std::size_t k = to + 1; k <= m; ++k) {
        if (spine[m - k]->line)
            line_ = spine[m - k]->line;
        result = binaryStep(*spine[m - k], k == m ? dst : -1, result);
    }
    line_ = savedLine;
    return std::uint16_t(result);
}

/// Whether `n` names a variable that builds a string (`appendedNames`) and is in register `reg`.
bool Compiler::growsAt(const Node& n, int reg)
{
    if (n.kind != NK::Identifier || !fn_->appended.count(n.text))
        return false;
    const Ref r = resolve(n.text);
    return r.kind == Ref::Local && !r.binding->boxed && !r.checked && !r.isConst && r.binding->reg == reg && !viaWith(n.text);
}

/// One binary operator; `left`, when not -1, is the register that already holds the left operand.
std::uint16_t Compiler::binaryStep(const Node& n, int dst, int left)
{
    bool ok;
    const Op op = binaryOp(n.op, &ok);
    if (!ok)
        unsupported(n, "this binary operator");
    const std::uint16_t mark = left >= 0 ? std::uint16_t(left) : fn_->top;
    if (left >= 0)
        fn_->top = std::uint16_t(left + 1);
    auto leftOperand = [&](bool keep) -> std::uint16_t {
        if (left >= 0)
            return std::uint16_t(left);
        return keep ? exprAny(*n.a) : exprTemp(*n.a);
    };
    if ((op == Op::Add || op == Op::Sub) && smallInt(*n.b)) {
        const std::uint16_t a = leftOperand(true);
        fn_->top = mark;
        const std::uint16_t d = dest(dst);
        const int imm = int(n.b->number);
        emit(op == Op::Add ? Op::AddI : Op::SubI, d, a, std::uint16_t(std::int16_t(imm)));
        return d;
    }
    if (smallInt(*n.b) && immediateOp(op) != Op::Nop) {
        const std::uint16_t a = leftOperand(true);
        fn_->top = mark;
        const std::uint16_t d = dest(dst);
        emit(immediateOp(op), d, a, std::uint16_t(std::int16_t(int(n.b->number))));
        return d;
    }
    const bool stable = stableAcross(*n.a, *n.b);
    if (op == Op::Add && dst >= 0 && left < 0 && stable && growsAt(*n.a, dst)) {
        // `s = s + x`
        const std::uint16_t v = exprAny(*n.b);
        fn_->top = mark;
        append(std::uint16_t(dst), v, mark);
        return std::uint16_t(dst);
    }
    // A comparison takes no value anywhere; a sum with an empty string is the other operand.
    const bool looks = op == Op::Lt || op == Op::Le || op == Op::Gt || op == Op::Ge || op == Op::Eq || op == Op::Ne ||
                       op == Op::StrictEq || op == Op::StrictNe;
    const std::uint16_t a = looks && left < 0 && stable ? exprLooked(*n.a) : leftOperand(stable);
    const std::uint16_t b = looks ? exprLooked(*n.b) : exprAny(*n.b);
    fn_->top = mark;
    const std::uint16_t d = dest(dst);
    emit(op, d, a, b);
    return d;
}

std::uint16_t Compiler::logical(const Node& n, int dst)
{
    const bool tailHere = tailNode_ == &n;
    const std::uint16_t mark = fn_->top;
    const std::uint16_t t = temp();
    expr(*n.a, t);
    Label end;
    emitJump(n.op == Tok::AndAnd ? Op::JFalse : n.op == Tok::OrOr ? Op::JTrue : Op::JNotNullish, t, end);
    tail_ = tailHere;
    expr(*n.b, t);
    bind(end);
    if (dst >= 0) {
        emit(Op::Mov, std::uint16_t(dst), t);
        fn_->top = mark;
        return std::uint16_t(dst);
    }
    fn_->top = mark + 1;
    return t;
}

std::uint16_t Compiler::conditional(const Node& n, int dst)
{
    const bool tailHere = tailNode_ == &n;
    const std::uint16_t mark = fn_->top;
    const std::uint16_t t = temp();
    Label elseL, end;
    condJump(*n.a, elseL);
    tail_ = tailHere;
    expr(*n.b, t);
    jump(end);
    bind(elseL);
    tail_ = tailHere;
    expr(*n.c, t);
    bind(end);
    if (dst >= 0) {
        emit(Op::Mov, std::uint16_t(dst), t);
        fn_->top = mark;
        return std::uint16_t(dst);
    }
    fn_->top = mark + 1;
    return t;
}

void Compiler::condJumpTrue(const Node& cond, Label& whenTrue)
{
    checkNativeStack();
    // `while (true)`: no value made and nothing tested.
    if (const int k = constantTest(cond); k >= 0) {
        if (k)
            emitJump(Op::Jmp, 0, whenTrue);
        return;
    }
    // Only the jumps matter in a test: `&&`, `||` and `!` become control flow, no value made.
    if (cond.kind == NK::Logical && cond.op == Tok::AndAnd) {
        Label no;
        condJump(*cond.a, no);
        condJumpTrue(*cond.b, whenTrue);
        bind(no);
        return;
    }
    if (cond.kind == NK::Logical && cond.op == Tok::OrOr) {
        condJumpTrue(*cond.a, whenTrue);
        condJumpTrue(*cond.b, whenTrue);
        return;
    }
    if (cond.kind == NK::Unary && cond.op == Tok::Bang) {
        condJump(*cond.a, whenTrue);
        return;
    }
    if (cond.kind == NK::Binary && !noFuse_ && !ctx_.options.htmlDDA && (cond.op == Tok::EqEq || cond.op == Tok::NotEq) &&
        (nullishLiteral(*cond.b) || nullishLiteral(*cond.a))) {
        // `x == null` and `x != null` (or `undefined`, either side): one test of the value, no boolean.
        // (Not where an object can be loosely equal to null, `Context::Options::htmlDDA`.)
        const std::uint16_t mark = fn_->top;
        const std::uint16_t a = exprLooked(nullishLiteral(*cond.b) ? *cond.a : *cond.b);
        emitJump(cond.op == Tok::EqEq ? Op::JNullish : Op::JNotNullish, a, whenTrue);
        fn_->top = mark;
        return;
    }
    if (cond.kind == NK::Binary && !noFuse_) {
        Op fused = Op::Nop;
        switch (cond.op) {
            case Tok::Lt: fused = Op::JLt; break;
            case Tok::Le: fused = Op::JLe; break;
            case Tok::Gt: fused = Op::JGt; break;
            case Tok::Ge: fused = Op::JGe; break;
            case Tok::EqEqEq: fused = Op::JStrictEq; break;
            case Tok::NotEqEq: fused = Op::JStrictNe; break;
            case Tok::EqEq: fused = Op::JEq; break;
            case Tok::NotEq: fused = Op::JNe; break;
            default: break;
        }
        if (fused != Op::Nop) {
            const std::uint16_t mark = fn_->top;
            if (smallInt(*cond.b) && immediateJump(fused) != Op::Nop) {
                const std::uint16_t a = exprLooked(*cond.a);
                emitFusedJump(immediateJump(fused), a, std::uint16_t(std::int16_t(int(cond.b->number))), whenTrue);
                fn_->top = mark;
                return;
            }
            const std::uint16_t a = isPure(*cond.b) || (cond.a->kind == NK::Identifier && stableAcross(*cond.a, *cond.b))
                                        ? exprLooked(*cond.a) : exprTemp(*cond.a);
            const std::uint16_t b = exprLooked(*cond.b);
            emitFusedJump(fused, a, b, whenTrue);
            fn_->top = mark;
            return;
        }
    }
    const std::uint16_t mark = fn_->top;
    const std::uint16_t r = exprLooked(cond);
    emitJump(Op::JTrue, r, whenTrue);
    fn_->top = mark;
}

void Compiler::condJump(const Node& cond, Label& whenFalse)
{
    checkNativeStack();
    if (const int k = constantTest(cond); k >= 0) {
        if (!k)
            emitJump(Op::Jmp, 0, whenFalse);
        return;
    }
    if (cond.kind == NK::Logical && cond.op == Tok::AndAnd) {
        condJump(*cond.a, whenFalse);
        condJump(*cond.b, whenFalse);
        return;
    }
    if (cond.kind == NK::Logical && cond.op == Tok::OrOr) {
        Label yes;
        condJumpTrue(*cond.a, yes);
        condJump(*cond.b, whenFalse);
        bind(yes);
        return;
    }
    if (cond.kind == NK::Unary && cond.op == Tok::Bang) {
        condJumpTrue(*cond.a, whenFalse);
        return;
    }
    if (cond.kind == NK::Binary && !noFuse_ && !ctx_.options.htmlDDA && (cond.op == Tok::EqEq || cond.op == Tok::NotEq) &&
        (nullishLiteral(*cond.b) || nullishLiteral(*cond.a))) {
        // `x == null` and `x != null` (or `undefined`, either side): one test of the value, no boolean.
        // (Not where an object can be loosely equal to null, `Context::Options::htmlDDA`.)
        const std::uint16_t mark = fn_->top;
        const std::uint16_t a = exprLooked(nullishLiteral(*cond.b) ? *cond.a : *cond.b);
        emitJump(cond.op == Tok::EqEq ? Op::JNotNullish : Op::JNullish, a, whenFalse);
        fn_->top = mark;
        return;
    }
    if (cond.kind == NK::Binary && !noFuse_) {
        Op fused = Op::Nop;
        switch (cond.op) {
            case Tok::Lt: fused = Op::JNotLt; break;
            case Tok::Le: fused = Op::JNotLe; break;
            case Tok::Gt: fused = Op::JNotGt; break;
            case Tok::Ge: fused = Op::JNotGe; break;
            case Tok::EqEqEq: fused = Op::JStrictNe; break;
            case Tok::NotEqEq: fused = Op::JStrictEq; break;
            case Tok::EqEq: fused = Op::JNe; break;
            case Tok::NotEq: fused = Op::JEq; break;
            default: break;
        }
        if (fused != Op::Nop) {
            const std::uint16_t mark = fn_->top;
            if (smallInt(*cond.b) && immediateJump(fused) != Op::Nop) {
                const std::uint16_t a = exprLooked(*cond.a);
                emitFusedJump(immediateJump(fused), a, std::uint16_t(std::int16_t(int(cond.b->number))), whenFalse);
                fn_->top = mark;
                return;
            }
            const std::uint16_t a = isPure(*cond.b) || (cond.a->kind == NK::Identifier && stableAcross(*cond.a, *cond.b))
                                        ? exprLooked(*cond.a) : exprTemp(*cond.a);
            const std::uint16_t b = exprLooked(*cond.b);
            emitFusedJump(fused, a, b, whenFalse);
            fn_->top = mark;
            return;
        }
    }
    const std::uint16_t mark = fn_->top;
    const std::uint16_t r = exprLooked(cond);
    emitJump(Op::JFalse, r, whenFalse);
    fn_->top = mark;
}

std::uint16_t Compiler::update(const Node& n, int dst, bool discard)
{
    const std::uint16_t mark = fn_->top;
    const Node& target = *n.a;
    const Op step = n.op == Tok::PlusPlus ? Op::Inc : Op::Dec;
    if (callTarget(target)) {
        throwCallTarget(target);
        return dest(dst);
    }
    if (target.kind == NK::Identifier) {
        if (fn_->strict && (target.text == u"eval" || target.text == u"arguments"))
            syntaxError(target, "Unexpected eval or arguments in strict mode");
        Ref r = resolve(target.text);
        if (r.kind == Ref::Local && !r.binding->boxed && !r.checked && !r.isConst && !r.isFnName && !viaWith(target.text)) {
            const std::uint16_t reg = r.binding->reg;
            if (n.prefix || discard) {
                emit(step, reg, reg);
                if (dst >= 0 && dst != reg) {
                    emit(Op::Mov, std::uint16_t(dst), reg);
                    return std::uint16_t(dst);
                }
                return reg;
            }
            const std::uint16_t d = dest(dst);
            emit(Op::ToNumeric, d, reg);
            emit(step, reg, d);
            return d;
        }
        const int holder = withHolder(target.text);
        const std::uint16_t old = temp();
        loadHeld(holder, target.text, old, target);
        if (!n.prefix && !discard)
            emit(Op::ToNumeric, old, old);
        const std::uint16_t fresh = temp();
        emit(step, fresh, old);
        storeHeld(holder, target.text, fresh, target);
        fn_->top = mark;
        if (discard && dst < 0)
            return fresh;
        const std::uint16_t d = dest(dst);
        emit(Op::Mov, d, n.prefix ? fresh : old);
        return d;
    }
    if (target.kind == NK::Member) {
        // Nothing after the key's evaluation can assign a local: the object and the key need no copies unless the key
        // assigns the object's name.
        const bool named = memberName(target) != nullptr;
        const std::uint16_t o = named || stableAcross(*target.a, *target.b) ? exprAny(*target.a) : exprTemp(*target.a);
        std::uint16_t k = 0;
        if (!named)
            k = exprAny(*target.b);
        const std::uint16_t old = temp();
        emitMemberGet(target, old, o, k);
        const std::uint32_t read = pc() - 1;
        if (!n.prefix && !discard)
            emit(Op::ToNumeric, old, old);
        const std::uint16_t fresh = temp();
        emit(step, fresh, old);
        emitMemberPut(target, o, k, fresh);
        pairKey(target, read);
        fn_->top = mark;
        if (discard && dst < 0)
            return fresh;
        const std::uint16_t d = dest(dst);
        emit(Op::Mov, d, n.prefix ? fresh : old);
        return d;
    }
    syntaxError(n, "Invalid left-hand side expression in " + std::string(n.prefix ? "prefix" : "postfix") + " operation");
}

std::uint16_t Compiler::assign(const Node& n, int dst, bool unused)
{
    const std::uint16_t mark = fn_->top;
    const Node& target = *n.a;
    bool isCompound;
    const Op op = compoundOp(n.op, &isCompound);
    const bool isLogical = n.op == Tok::AndAssign || n.op == Tok::OrAssign || n.op == Tok::NullishAssign;
    if (fn_->strict && target.kind == NK::Identifier && (target.text == u"eval" || target.text == u"arguments"))
        syntaxError(target, "Unexpected eval or arguments in strict mode");
    if (!isLogical && callTarget(target)) {
        throwCallTarget(target);
        return dest(dst);
    }

    auto finish = [&](std::uint16_t value) -> std::uint16_t {
        if (unused && dst < 0) {
            // Nobody looks at the value.
            fn_->top = mark;
            return value >= mark ? mark : value;
        }
        if (dst >= 0) {
            if (dst != value)
                emit(Op::Mov, std::uint16_t(dst), value);
            fn_->top = mark;
            return std::uint16_t(dst);
        }
        // The value lives in a temporary above `mark`; keep one register for it.
        if (value >= mark) {
            if (value != mark)
                emit(Op::Mov, mark, value);
            fn_->top = mark;
            temp();
            return mark;
        }
        fn_->top = mark;
        return value;
    };

    if (target.kind == NK::ArrayPattern || target.kind == NK::ObjectPattern) {
        if (n.op != Tok::Assign)
            syntaxError(n, "Invalid destructuring assignment target");
        if (unused && dst < 0 && bindLiteral(target, *n.b, false, VarKind::None))
            return finish(mark);
        const std::uint16_t v = exprTemp(*n.b);
        bindPattern(target, v, false, VarKind::None);
        return finish(v);
    }

    if (target.kind == NK::Identifier) {
        // The name an anonymous function or class of the right side takes: none from a target in parentheses.
        static const String kNone;
        const String& given = target.parenthesized ? kNone : target.text;
        if (paramTdz_.fn == fn_) {
            // A parameter that has no value yet: the read of a compound assignment fails, and so does the store of a plain one.
            const auto it = paramTdz_.index.find(target.text);
            if (it != paramTdz_.index.end() && it->second >= paramTdz_.current) {
                const std::uint16_t v = n.op == Tok::Assign ? exprNamed(*n.b, -1, given) : temp();
                emit(Op::ThrowError, std::uint32_t(ErrorCode::ReferenceError),
                     constant(fromValue(vm_, ctx_.str(StringView(u"Cannot access '" + target.text + u"' before initialization")))));
                if (n.op != Tok::Assign)
                    emit(Op::LoadUndef, v);
                return finish(v);
            }
        }
        if (n.op == Tok::Assign) {
            Ref r = resolve(target.text);
            if (r.kind == Ref::Local && !r.binding->boxed && !r.checked && !r.isConst && !r.isFnName && !viaWith(target.text) &&
                (n.b->kind == NK::NumberLit || n.b->kind == NK::StringLit || n.b->kind == NK::Binary ||
                 n.b->kind == NK::Call || n.b->kind == NK::Identifier || n.b->kind == NK::Unary ||
                 n.b->kind == NK::Member || n.b->kind == NK::FunctionExpr || n.b->kind == NK::ArrowExpr ||
                 n.b->kind == NK::BoolLit || n.b->kind == NK::NullLit || n.b->kind == NK::NewExpr)) {
                const std::uint16_t reg = r.binding->reg;
                exprNamed(*n.b, reg, given);
                if (!(unused && dst < 0) && fn_->appended.count(target.text))
                    emit(Op::Unshare, reg);
                return finish(reg);
            }
            const int holder = withHolder(target.text);
            // Strict code: the name is looked for before the right side runs. No binding of the global scope then is a
            // ReferenceError after it, also when the right side made one. (A name the program declares is always one; a
            // literal or a function makes none.)
            int had = -1;
            if (fn_->strict && r.kind == Ref::Global && !has(globalDeclared_, target.text) && n.b->kind != NK::NumberLit &&
                n.b->kind != NK::StringLit && n.b->kind != NK::BoolLit && n.b->kind != NK::NullLit && !isFunctionNode(*n.b) &&
                evalEnvRefs().empty()) {
                had = temp();
                emit(Op::LoadNull, std::uint16_t(had));
                emit(Op::EnvHas, std::uint16_t(had), std::uint16_t(had), atom(target.text));
            }
            const std::uint16_t v = exprNamed(*n.b, -1, given);
            if (had >= 0) {
                Label bound;
                emitJump(Op::JTrue, std::uint16_t(had), bound);
                emit(Op::ThrowError, std::uint32_t(ErrorCode::ReferenceError),
                     constant(fromValue(vm_, ctx_.str(StringView(target.text + u" is not defined")))));
                bind(bound);
            }
            storeHeld(holder, target.text, v, target);
            return finish(v);
        }
        if (isLogical) {
            const int holder = withHolder(target.text);
            const std::uint16_t t = temp();
            loadHeld(holder, target.text, t, target);
            Label end;
            emitJump(n.op == Tok::AndAssign ? Op::JFalse : n.op == Tok::OrAssign ? Op::JTrue : Op::JNotNullish, t, end);
            exprNamed(*n.b, t, given);
            storeHeld(holder, target.text, t, target);
            bind(end);
            return finish(t);
        }
        if (!isCompound)
            unsupported(n, "this assignment operator");
        {
            // A local no other function can see, updated in place: no copy out and back.
            Ref r = resolve(target.text);
            if (r.kind == Ref::Local && !r.binding->boxed && !r.checked && !r.isConst && !r.isFnName && !viaWith(target.text) && !hasAssignment(*n.b)) {
                const std::uint16_t reg = r.binding->reg;
                if ((op == Op::Add || op == Op::Sub) && smallInt(*n.b))
                    emit(op == Op::Add ? Op::AddI : Op::SubI, reg, reg, std::uint16_t(std::int16_t(n.b->number)));
                else if (smallInt(*n.b) && immediateOp(op) != Op::Nop)
                    emit(immediateOp(op), reg, reg, std::uint16_t(std::int16_t(n.b->number)));
                else {
                    const std::uint16_t first = fn_->top;
                    const std::uint16_t v = exprAny(*n.b);
                    if (op == Op::Add && fn_->appended.count(target.text)) {
                        append(reg, v, first);
                        if (!(unused && dst < 0))
                            emit(Op::Unshare, reg);
                    } else {
                        emit(op, reg, reg, v);
                    }
                }
                return finish(reg);
            }
        }
        const int holder = withHolder(target.text);
        const std::uint16_t old = temp();
        loadHeld(holder, target.text, old, target);
        const std::uint16_t v = exprAny(*n.b);
        emit(op, old, old, v);
        storeHeld(holder, target.text, old, target);
        return finish(old);
    }

    if (target.kind == NK::Member) {
        // A local the right side cannot assign needs no copy.
        const bool computed = !memberName(target);
        const bool objectStable = stableAcross(*target.a, *n.b) && (!computed || stableAcross(*target.a, *target.b));
        const bool keyStable = !computed || stableAcross(*target.b, *n.b);
        const bool stable = objectStable && keyStable;
        const std::uint16_t o = objectStable ? exprAny(*target.a) : exprTemp(*target.a);
        std::uint16_t k = 0;
        if (computed)
            k = keyStable ? exprAny(*target.b) : exprTemp(*target.b);
        std::uint32_t read = 0;
        auto put = [&](std::uint16_t value) {
            emitMemberPut(target, o, k, value);
            if (n.op != Tok::Assign)
                pairKey(target, read);
        };
        auto get = [&](std::uint16_t into) {
            emitMemberGet(target, into, o, k);
            read = pc() - 1;
        };
        if (n.op == Tok::Assign) {
            const std::uint16_t v = stable ? exprAny(*n.b) : temp();
            if (!stable)
                expr(*n.b, v);
            put(v);
            return finish(v);
        }
        const std::uint16_t t = temp();
        get(t);
        if (isLogical) {
            Label end;
            emitJump(n.op == Tok::AndAssign ? Op::JFalse : n.op == Tok::OrAssign ? Op::JTrue : Op::JNotNullish, t, end);
            expr(*n.b, t);
            put(t);
            bind(end);
            return finish(t);
        }
        if (!isCompound)
            unsupported(n, "this assignment operator");
        const std::uint16_t v = exprAny(*n.b);
        emit(op, t, t, v);
        put(t);
        return finish(t);
    }
    syntaxError(n, "Invalid left-hand side in assignment");
}

// Member access and calls share the optional-chain machinery: the outermost link of a chain owns the label that every
// `?.` in it jumps to when its object is null or undefined, and the whole chain then yields undefined.
std::uint16_t Compiler::chainRoot(const Node& n, int dst, bool isNew)
{
    const bool root = chain_ == nullptr;
    Label shortCircuit;
    Label* saved = chain_;
    const bool savedUsed = chainUsed_;
    if (root) {
        chain_ = &shortCircuit;
        chainUsed_ = false;
    }
    const std::uint16_t mark = fn_->top;
    // Without a `?.` in it nothing can short-circuit, so the result goes straight to where it is wanted.
    const bool direct = dst >= 0 && !hasOptionalLink(n);
    const std::uint16_t t = direct ? std::uint16_t(dst) : temp();
    if (n.kind == NK::Call)
        call(n, t, isNew);
    else
        member(n, t);
    const bool used = chainUsed_;
    if (root) {
        chain_ = saved;
        chainUsed_ = savedUsed;
        if (used) {
            Label end;
            jump(end);
            bind(shortCircuit);
            emit(Op::LoadUndef, t);
            bind(end);
        }
    }
    if (direct) {
        fn_->top = mark;
        return std::uint16_t(dst);
    }
    if (dst >= 0) {
        emit(Op::Mov, std::uint16_t(dst), t);
        fn_->top = mark;
        return std::uint16_t(dst);
    }
    fn_->top = mark + 1;
    return t;
}

std::uint16_t Compiler::member(const Node& n, int dst)
{
    if (n.a->kind == NK::SuperExpr) {
        // `super.x` needs a method around it: a program, or eval code that runs outside any function, has none.
        {
            const Fn* holder = fn_;
            while (holder && holder->isArrow)
                holder = holder->parent;
            if (holder && (holder->evalOuter ? !evalHome_ : (holder->isProgram || !holder->isMethodFn)))
                syntaxError(n, "'super' keyword unexpected here");
        }
        const std::uint16_t at = fn_->top;
        if (n.computed) {
            const std::uint16_t self = thisRegister();
            const std::uint16_t key = exprAny(*n.b);
            fn_->top = at;
            const std::uint16_t d = dest(dst);
            emit(Op::GetSuperElem, d, key, self);
            return d;
        }
        const std::uint16_t d = dest(dst);
        const std::uint16_t inner = fn_->top;
        emit(Op::GetSuperProp, d, atom(n.text), thisRegister());
        fn_->top = inner;
        return d;
    }
    const std::uint16_t mark = fn_->top;
    const bool constantKey = n.computed && n.b->kind == NK::StringLit;
    const bool indexAssigns = n.computed && !constantKey &&
                              (n.a->kind == NK::Identifier ? assignsName(*n.b, n.a->text) : hasAssignment(*n.b));
    const std::uint16_t o = indexAssigns                                                       ? exprTemp(*n.a)
                            : !n.computed && !n.bindMethod && !n.optional && n.text == u"length" ? exprLooked(*n.a)
                                                                                               : exprAny(*n.a);
    if (n.optional) {
        emitJump(Op::JNullish, o, *chain_);
        chainUsed_ = true;
    }
    if (n.computed && !constantKey) {
        Label* savedChain = chain_;
        chain_ = nullptr;
        const std::uint16_t k = exprAny(*n.b);
        chain_ = savedChain;
        fn_->top = mark;
        const std::uint16_t d = dest(dst);
        emit(Op::GetElem, d, o, k);
        return d;
    }
    fn_->top = mark;
    const std::uint16_t d = dest(dst);
    if (n.bindMethod) {
        emit(Op::GetPropBound, d, o, atom(constantKey ? n.b->text : n.text));
        return d;
    }
    emitCached(Op::GetProp, d, o, atom(constantKey ? n.b->text : n.text));
    return d;
}

bool Compiler::promiseInPlaceFits(const Node& n)
{
    if (n.optional || n.list.size() != 1 || !n.a || n.a->kind != NK::Identifier || n.a->text != u"Promise" || openWiths_)
        return false;
    const Node& f = *n.list[0];
    const bool isArrow = f.kind == NK::ArrowExpr;
    if ((!isArrow && (f.kind != NK::FunctionExpr || !f.text.empty() || f.isGenerator)) ||
        f.isAsync || !f.d || f.list.size() > 2 || f.srcEnd - f.srcStart > 4096)
        return false;
    for (const ecmascript::NodePtr& p : f.list)
        if (!p || p->kind != NK::Identifier || p->text == u"arguments" || p->text == u"eval")
            return false;
    if (f.list.size() == 2 && f.list[0]->text == f.list[1]->text)
        return false;
    if (!fn_->strict && (hasUseStrict(*f.d) || classDepth_ > 0))
        return false;
    return resolve(Id(u"Promise")).kind == Ref::Global && executorFits(*f.d, isArrow);
}

const Compiler::Settler* Compiler::settlerFor(const Node& n)
{
    if (settlers_.empty() || n.optional || !n.a || n.a->kind != NK::Identifier)
        return nullptr;
    for (const ecmascript::NodePtr& arg : n.list)
        if (arg && arg->kind == NK::Spread)
            return nullptr;
    for (std::size_t k = settlers_.size(); k-- > 0;) {
        if (settlers_[k].name != n.a->text)
            continue;
        const Ref r = resolve(n.a->text);
        return r.kind == Ref::Local && r.binding->reg == settlers_[k].reg ? &settlers_[k] : nullptr;
    }
    return nullptr;
}

bool Compiler::executorMayThrow(const Node& body)
{
    auto plain = [&](const Node& a) {
        switch (a.kind) {
        case NK::NumberLit: case NK::StringLit: case NK::BoolLit: case NK::NullLit:
            return true;
        case NK::Identifier: {
            const Ref r = resolve(a.text);
            return r.kind == Ref::Local ? !r.checked && r.importName.empty() : r.kind == Ref::Global && a.text == u"undefined";
        }
        default:
            return false;
        }
    };
    auto settles = [&](const Node& e) {
        if (e.kind != NK::Call || !settlerFor(e))
            return false;
        for (const ecmascript::NodePtr& arg : e.list)
            if (!arg || !plain(*arg))
                return false;
        return true;
    };
    if (body.kind != NK::Block)
        return !settles(body);
    for (const ecmascript::NodePtr& s : body.list)
        if (!s || s->kind != NK::ExprStatement || !s->a || !settles(*s->a))
            return true;
    return false;
}

std::uint16_t Compiler::promiseInPlace(const Node& n, int dst)
{
    const Node& f = *n.list[0];
    const std::uint16_t mark = fn_->top;
    const std::uint16_t base = temps(2);
    {
        Label* savedChain = chain_;
        chain_ = nullptr;
        expr(*n.a, base);
        chain_ = savedChain;
    }
    const std::uint16_t d = dst >= 0 ? std::uint16_t(dst) : base;
    Label slow, done;
    emitJump(Op::JNotPromise, base, slow);

    // The functions a parameter needs made: one read other than by a call of it. A parameter never written settles the
    // promise where it is called.
    unsigned mask = 0;
    bool settles[2] = {false, false};
    Ids params;
    for (std::size_t k = 0; k < f.list.size(); ++k) {
        unsigned uses = 0;
        executorUses(*f.d, f.list[k]->text, uses, false, false);
        if (uses & 6u)
            mask |= 1u << k;
        settles[k] = !(uses & 4u);
        params.push_back(f.list[k]->text);
    }
    const std::uint16_t promise = temps(3);
    emit(Op::PromiseNew, promise, mask);

    // The names closures inside the executor take from its own scope live in boxes too.
    Ids added;
    {
        IdSet inner;
        collectCaptured(*f.d, inner, captures_);
        for (const Id name : inner.sorted())
            if (fn_->captured.insert(name))
                added.push_back(name);
    }
    pushScope();
    const std::size_t settlersBefore = settlers_.size();
    for (std::size_t k = 0; k < f.list.size(); ++k) {
        Binding& b = declare(f.list[k]->text, BKind::Let);
        b.initialized = true;
        if (mask & (1u << k))
            emit(Op::Mov, b.reg, std::uint32_t(promise + 1 + k));
        else
            emit(Op::LoadUndef, b.reg);
        if (b.boxed)
            emit(Op::NewBox, b.reg);
        if (settles[k])
            settlers_.push_back(Settler{f.list[k]->text, b.reg, promise, k == 1});
    }
    // The body, as a block whose `return` ends it; labels and loops of the function around are not its own. What it
    // throws rejects the promise, unless it was settled before.
    Vec<JumpCtx> savedJumps;
    savedJumps.swap(fn_->jumps);
    Ids savedLabels;
    savedLabels.swap(pendingLabels_);
    Label* savedChain = std::exchange(chain_, nullptr);
    const bool savedDiscard = std::exchange(discard_, false);
    const bool mayThrow = executorMayThrow(*f.d);
    const std::uint16_t catchReg = temp();
    Label after;
    if (mayThrow) {
        TryCtx c;
        c.start = pc();
        fn_->tries.push_back(std::move(c));
    }
    fn_->executorReturns.emplace_back(&after, fn_->tries.size());
    if (f.d->kind == NK::Block) {
        checkDeclarations(f.d->list, true, &params);
        blockScoped(f.d->list, true);
    } else {
        const std::uint16_t at = fn_->top;
        discard_ = true;
        expr(*f.d, -1);
        discard_ = false;
        fn_->top = at;
    }
    fn_->executorReturns.pop_back();
    if (mayThrow) {
        TryCtx body = std::move(fn_->tries.back());
        fn_->tries.pop_back();
        const std::uint32_t bodyEnd = pc();
        jump(after);
        const std::uint32_t catchStart = pc();
        closeTry(body, bodyEnd, catchStart, catchReg, true);
        emit(Op::PromiseSettle, promise, catchReg, 1);
    }
    bind(after);
    discard_ = savedDiscard;
    chain_ = savedChain;
    pendingLabels_.swap(savedLabels);
    fn_->jumps.swap(savedJumps);
    settlers_.resize(settlersBefore);
    popScope();
    for (const Id name : added)
        fn_->captured.erase(name);
    emit(Op::Mov, d, promise);
    jump(done);

    // Another `Promise`: the executor made, and `new` as anywhere.
    bind(slow);
    fn_->top = std::uint16_t(base + 2);
    emit(Op::LoadUndef, base + 1);
    const std::uint16_t arg = temp();
    expr(f, arg);
    emit(Op::New, d, base, 1);
    bind(done);
    fn_->top = mark;
    if (dst < 0) {
        fn_->top = mark + 1;
        if (fn_->top > fn_->block->nregs)
            fn_->block->nregs = fn_->top;
    }
    return d;
}

std::uint16_t Compiler::withResolversInPlace(const Node& n, int dst)
{
    const std::uint16_t mark = fn_->top;
    const std::uint16_t base = temps(2);
    {
        Label* savedChain = chain_;
        chain_ = nullptr;
        expr(*n.a->a, base + 1);
        chain_ = savedChain;
    }
    emitCached(Op::GetProp, base, base + 1, atom(String(u"withResolvers")));
    const std::uint16_t d = dst >= 0 ? std::uint16_t(dst) : base;
    Label slow, done;
    emitJump(Op::JNotPromise, base + 1, slow);
    emitFusedJump(Op::JNotBuiltin, base, 0, slow);
    const std::uint16_t made = temps(3);
    const std::uint16_t o = temp();
    emit(Op::PromiseNew, made, 3);
    emit(Op::NewObject, o, 3);
    emitCached(Op::InitProp, o, atom(String(u"promise")), made);
    emitCached(Op::InitProp, o, atom(String(u"resolve")), made + 1u);
    emitCached(Op::InitProp, o, atom(String(u"reject")), made + 2u);
    emit(Op::Mov, d, o);
    jump(done);
    bind(slow);
    emit(Op::Call, d, base, 0);
    bind(done);
    fn_->top = mark;
    if (dst < 0) {
        fn_->top = mark + 1;
        if (fn_->top > fn_->block->nregs)
            fn_->block->nregs = fn_->top;
    }
    return d;
}

/// `f.apply(that, arguments)` in a function with no parameter that uses its arguments in no other way (`kRestRegs`), or
/// `f.apply(that, rest)` of a rest parameter that is only passed on: `f` is called with the registers before `list`, which have
/// them, unless `apply` is another function or the count is a new one.
std::uint16_t Compiler::applyInPlace(const Node& n, std::uint16_t list, int dst)
{
    const std::uint16_t mark = fn_->top;
    const std::uint16_t base = temps(3);
    const Node& callee = *n.a;
    if (isFunctionNode(*callee.a))
        calledAtOnce_.insert(callee.a.get());
    expr(*callee.a, base + 1);
    emitCached(Op::GetProp, base, base + 1, atom(callee.text));
    Label* savedChain = chain_;
    chain_ = nullptr;
    expr(*n.list[0], base + 2);
    chain_ = savedChain;
    const std::uint16_t d = dst >= 0 ? std::uint16_t(dst) : base;
    const std::uint16_t first = temps(CodeBlock::kRestRoom);
    Label slow, done;
    for (std::uint32_t k = 0; k < CodeBlock::kRestRoom; ++k)
        emit(Op::Mov, std::uint16_t(first + k), std::uint16_t(list - CodeBlock::kRestRoom + k));
    emitFusedJump(Op::JNotBuiltin, base, 1, slow);
    emitJump(Op::JNotRest, 0, slow);
    emit(Op::Call, d, base + 1u, 0);
    jump(done);
    bind(slow);
    emit(Op::RestList, list, first, CodeBlock::kRestItself);
    emit(Op::Call, d, base, 2);
    bind(done);
    fn_->top = mark;
    if (dst < 0) {
        fn_->top = mark + 1;
        if (fn_->top > fn_->block->nregs)
            fn_->block->nregs = fn_->top;
    }
    return d;
}

std::uint16_t Compiler::call(const Node& n, int dst, bool isNew)
{
    if (!isNew && (fn_->block->flags & CodeBlock::kRestRegs) && n.list.size() == 2 && n.list[1]->kind == NK::Identifier && appliesList(n, n.list[1]->text)) {
        const Binding* const b = findInScopes(*fn_, n.list[1]->text);
        if (fn_->argsPassedOn && n.list[1]->text == u"arguments")
            return applyInPlace(n, 1 + CodeBlock::kRestRoom, dst);
        if (b && b->passedOn)
            return applyInPlace(n, b->reg, dst);
    }
    if (isNew && promiseInPlaceFits(n))
        return promiseInPlace(n, dst);
    if (!isNew && !n.optional && n.list.empty() && n.a && n.a->kind == NK::Member && !n.a->computed && !n.a->optional &&
        n.a->text == u"withResolvers" && n.a->a && n.a->a->kind == NK::Identifier && n.a->a->text == u"Promise" &&
        !openWiths_ && resolve(Id(u"Promise")).kind == Ref::Global)
        return withResolversInPlace(n, dst);
    if (!isNew) {
        if (const Settler* s = settlerFor(n)) {
            // A call of the executor's resolve or reject function: its arguments, then the promise settled.
            const Settler settler = *s;
            const std::uint16_t mark = fn_->top;
            std::uint16_t value = 0;
            for (std::size_t k = 0; k < n.list.size(); ++k) {
                const std::uint16_t r = exprTemp(*n.list[k]);
                if (k == 0)
                    value = r;
            }
            if (n.list.empty()) {
                value = temp();
                emit(Op::LoadUndef, value);
            }
            emit(Op::PromiseSettle, settler.promise, value, settler.reject ? 1 : 0);
            fn_->top = mark;
            const std::uint16_t d = dst >= 0 ? std::uint16_t(dst) : temp();
            emit(Op::LoadUndef, d);
            return d;
        }
    }
    const std::uint16_t mark = fn_->top;
    const std::uint16_t base = temps(2);
    const Node& callee = *n.a;
    {
        // A function expression called where it stands runs at once: it is compiled with what is around it.
        const Node* target = &callee;
        if (target->kind == NK::Member && !target->computed && (target->text == u"call" || target->text == u"apply"))
            target = target->a.get();
        if (target && isFunctionNode(*target))
            calledAtOnce_.insert(target);
    }
    // `/^b/.test(s)`: the literal is the receiver of this call and nothing else, and without `g` and `y` the call leaves
    // it as it was. It is the one RegExp of its site (`Op::SharedRegExp`).
    if (!isNew && !n.optional && callee.kind == NK::Member && !callee.computed && !callee.optional && callee.a &&
        callee.a->kind == NK::RegExpLit && (callee.text == u"test" || callee.text == u"exec") && callee.a->hasExtra() &&
        !callee.a->extra().strs.empty() && callee.a->extra().strs[0].find(u'g') == String::npos &&
        callee.a->extra().strs[0].find(u'y') == String::npos)
        sharedLiteral_ = callee.a.get();
    const bool superCall = callee.kind == NK::SuperExpr;
    if (superCall && (isNew || (fn_->isArrow ? resolve(Id(u"%callee")).kind == Ref::Global
                                              : !((fn_->block->flags & CodeBlock::kClassConstructor) && (fn_->block->flags & CodeBlock::kDerived)))))
        syntaxError(n, "'super' keyword unexpected here");
    if (superCall && fn_->isArrow && !thisBindsLate())
        syntaxError(n, "'super' keyword unexpected here");  // (eval code of a function that is no derived constructor)
    if (!isNew && callee.kind == NK::Member && callee.a->kind == NK::SuperExpr) {
        const std::uint16_t at = fn_->top;
        const std::uint16_t self = thisRegister();
        if (callee.computed) {
            const std::uint16_t key = exprAny(*callee.b);
            emit(Op::GetSuperElem, base, key, self);
        } else {
            emit(Op::GetSuperProp, base, atom(callee.text), self);
        }
        emit(Op::Mov, base + 1, self);
        fn_->top = at;
    } else if (superCall && fn_->isArrow) {
        const std::uint16_t at = fn_->top;
        const std::uint16_t calleeFn = loadVar(Id(u"%callee"), -1, n);
        emit(Op::GetSuperCtorOf, base, calleeFn);
        fn_->top = at;
        loadVar(Id(u"this"), base + 1, n);
        const std::uint16_t target = loadVar(Id(u"%newtarget"), -1, n);
        emit(Op::SetNewTarget, target);
        fn_->top = at;
    } else if (superCall) {
        emit(Op::GetSuperCtor, base);
        emit(Op::Mov, base + 1, 0);
    } else if (!isNew && callee.kind == NK::Member) {
        expr(*callee.a, base + 1);
        if (callee.optional) {
            emitJump(Op::JNullish, base + 1, *chain_);
            chainUsed_ = true;
        }
        if (const ecmascript::NameRef* name = memberName(callee)) {
            emitCached(Op::GetProp, base, base + 1, atom(*name));
        } else {
            Label* savedChain = chain_;
            chain_ = nullptr;
            const std::uint16_t k = exprAny(*callee.b);
            chain_ = savedChain;
            emit(Op::GetElem, base, base + 1, k);
            fn_->top = base + 2;
        }
    } else {
        Label* savedChain = chain_;
        // `a?.b()` is one chain with the call inside it; the callee of a plain call or `new` is its own.
        if (callee.kind != NK::Member && callee.kind != NK::Call)
            chain_ = nullptr;
        Vec<Ref> withs;
        if (!isNew && callee.kind == NK::Identifier && openWiths_ && !inWithLookup_)
            withs = withRefs(callee.text);
        if (!withs.empty()) {
            // A function that is a property of a `with` object is called on that object.
            Label done;
            withLookup(withs, callee.text, done, [&](std::uint16_t obj) {
                withStill(obj, callee.text);
                emitCached(Op::GetProp, base, obj, atom(callee.text));
                emit(Op::Mov, base + 1, obj);
            });
            inWithLookup_ = true;
            expr(callee, base);
            inWithLookup_ = false;
            emit(Op::LoadUndef, base + 1);
            bind(done);
        } else {
            expr(callee, base);
            emit(Op::LoadUndef, base + 1);
        }
        chain_ = savedChain;
    }
    if (n.optional) {
        emitJump(Op::JNullish, base, *chain_);
        chainUsed_ = true;
    }
    Label* savedChain = chain_;
    chain_ = nullptr;
    bool spread = false;
    for (const ecmascript::NodePtr& arg : n.list)
        spread = spread || arg->kind == NK::Spread;
    std::uint32_t argc = std::uint32_t(n.list.size());
    // `f(x, ...rest)` of a rest parameter that is only passed on: x, then the registers that have its arguments.
    std::uint16_t passed = 0;
    if (spread && (fn_->block->flags & CodeBlock::kRestRegs) && n.list.back()->kind == NK::Spread && !n.list.back()->declared &&
        n.list.back()->a->kind == NK::Identifier)
        if (const Binding* b = findInScopes(*fn_, n.list.back()->a->text); b && b->passedOn)
            passed = b->reg;
    if (passed) {
        --argc;
        for (std::uint32_t i = 0; i < argc; ++i) {
            const std::uint16_t r = temp();
            expr(*n.list[i], r);
        }
    } else if (spread && n.list.back()->kind == NK::Spread && !n.list.back()->declared && n.list.size() < 0x4000 &&
               std::none_of(n.list.begin(), n.list.end() - 1, [](const ecmascript::NodePtr& arg) { return arg->declared || arg->kind == NK::Spread; })) {
        // `f(a, b, ...src)`: the arguments before it, then the source itself, which the call (count 1, and 2 for each argument
        // before it) spreads as it is when it is a plain array, or makes the array of what it iterates.
        for (const ecmascript::NodePtr& arg : n.list) {
            const std::uint16_t r = temp();
            expr(arg->kind == NK::Spread ? *arg->a : *arg, r);
        }
        argc = 2 * argc - 1;
        // (Room for a few elements in the frame: more go past its registers, which the runtime sees to.)
        const std::uint16_t inner = fn_->top;
        temps(4);
        fn_->top = inner;
    } else if (spread) {
        // The arguments are collected into an array, which the call spreads over its window.
        const std::uint16_t arr = temp();
        if (n.list.size() == 1 && n.list[0]->declared) {
            expr(*n.list[0]->a, arr);
        } else {
            emit(Op::NewArray, arr, 0);
        }
        for (const ecmascript::NodePtr& arg : n.list) {
            if (arg->declared)
                continue;
            const std::uint16_t inner = fn_->top;
            if (arg->kind == NK::Spread) {
                const std::uint16_t src = exprAny(*arg->a);
                const std::uint16_t it = temps(2);
                const std::uint16_t v = temp();
                Label top, done;
                iterBegin(it, src);
                bind(top);
                iterStep(v, it, done);
                emit(Op::ArrayPush, arr, v);
                jump(top);
                bind(done);
            } else {
                const std::uint16_t v = exprAny(*arg);
                emit(Op::ArrayPush, arr, v);
            }
            fn_->top = inner;
        }
        argc = 0;
    } else {
        for (const ecmascript::NodePtr& arg : n.list) {
            const std::uint16_t r = temp();
            expr(*arg, r);
        }
    }
    chain_ = savedChain;
    const std::uint16_t d = dst >= 0 ? std::uint16_t(dst) : base;
    if (!isNew && !n.optional && callee.kind == NK::Identifier && callee.text == u"eval")
        emitEvalScope();
    if (superCall && thisBindsLate()) {
        const std::uint16_t at = fn_->top;
        const std::uint16_t flag = loadVar(Id(u"%bound"), -1, n);
        emit(Op::FreshThisIfBound, std::uint16_t(base + 1), flag);
        fn_->top = at;
    }
    Label called;
    if (passed) {
        // The usual way: as many as the calls of this function pass (`learnRest`), and nobody sees an array iterated.
        const std::uint16_t arr = passed, first = temps(CodeBlock::kRestRoom);
        Label slow;
        for (std::uint32_t k = 0; k < CodeBlock::kRestRoom; ++k)
            emit(Op::Mov, std::uint16_t(first + k), std::uint16_t(arr - CodeBlock::kRestRoom + k));
        emitJump(Op::JNotArrayIter, 0, slow);
        emitJump(Op::JNotRest, 0, slow);
        emit(superCall ? Op::SuperCall : isNew ? Op::New : Op::Call, d, base, argc);
        jump(called);
        bind(slow);
        emit(Op::RestList, arr, std::uint16_t(base + 2), argc);
        argc = 0;
    }
    emit(spread ? (superCall ? Op::SuperSpread : isNew ? Op::NewSpread : Op::CallSpread)
                : (superCall ? Op::SuperCall : isNew ? Op::New : Op::Call),
         d, base, argc);
    bind(called);
    if (superCall && thisBindsLate()) {
        // A second `super()` runs the parent constructor again and is an error once it has returned.
        const std::uint16_t at = fn_->top;
        const std::uint16_t flag = loadVar(Id(u"%bound"), -1, n);
        emit(Op::CheckUnbound, flag);
        fn_->top = at;
    }
    if (superCall) {
        // The constructor's `this` is what the parent made; the fields of this class are initialised now.
        const std::uint16_t at = fn_->top;
        storeThis(d);
        if (thisBindsLate()) {
            const std::uint16_t t = temp();
            emit(Op::LoadTrue, t);
            storeVar(Id(u"%bound"), t, true, n);
            fn_->top = at;
        }
        if (fn_->isArrow) {
            const std::uint16_t calleeFn = loadVar(Id(u"%callee"), -1, n);
            const std::uint16_t self = loadVar(Id(u"this"), -1, n);
            emit(Op::InitFieldsOf, calleeFn, self);
            fn_->top = at;
        } else {
            fieldInit(d);
        }
    }
    fn_->top = mark;
    if (dst < 0) {
        fn_->top = mark + 1;
        if (fn_->top > fn_->block->nregs)
            fn_->block->nregs = fn_->top;
    }
    return d;
}

// ======================================================================= statements ===

void Compiler::statements(const ecmascript::NodeList& list)
{
    for (const ecmascript::NodePtr& s : list)
        statement(*s);
}

/// Declare the `let`, `const` and `class` names of a statement list in the current scope, and emit what a binding needs at
/// scope entry: a hole where a read can precede the declaration, and a fresh box where a closure captures it.
void Compiler::declareLexical(const ecmascript::NodeList& list)
{
    for (std::size_t i = 0; i < list.size(); ++i) {
        const Node& s = *list[i];
        if (s.kind == NK::ClassDecl) {
            Binding& b = declare(s.text, BKind::Let);
            b.tdz = true;
            b.initialized = false;
            emit(Op::LoadUninit, b.reg);
            if (b.boxed)
                emit(Op::NewBox, b.reg);
            continue;
        }
        if (s.kind != NK::VarDecl || s.varKind == VarKind::Var)
            continue;
        Ids names;
        for (const ecmascript::NodePtr& d : s.list)
            collectPatternNames(*d->a, names);
        for (const Id name : names) {
            Binding& b = declare(name, bindingKind(s.varKind));
            b.tdz = true;
            b.initialized = false;
            emit(Op::LoadUninit, b.reg);
            if (b.boxed)
                emit(Op::NewBox, b.reg);
        }
    }
}

/// Declare the names a loop's head or a `catch` gives its values to next. `early`: what runs before may read them.
void Compiler::declareHead(const Ids& names, BKind kind, bool early)
{
    for (const Id name : names) {
        Binding& b = declare(name, kind);
        b.tdz = early;
        if (early) {
            b.initialized = false;
            emit(Op::LoadUninit, b.reg);
        } else if (b.boxed) {
            emit(Op::LoadUndef, b.reg);  // (`NewBox` reads the register: nothing an earlier use left there)
        }
        if (b.boxed)
            emit(Op::NewBox, b.reg);
    }
}

/// Function declarations are made when their scope is entered.
void Compiler::hoistFunctions(const ecmascript::NodeList& list)
{
    const bool global = (fn_->isProgram && fn_->scopes.size() == 1) || (fn_->dynamicVars && fn_->scopes.size() == 1);
    // Declare every name first, so that a function can see its siblings; then make each closure.
    if (!global) {
        for (const ecmascript::NodePtr& s : list)
            if (s->kind == NK::FunctionDecl) {
                Binding& b = declare(s->text, BKind::Function);
                if (b.boxed && b.kind == BKind::Function)
                    emit(Op::NewBox, b.reg);
            }
    }
    for (const ecmascript::NodePtr& s : list) {
        if (s->kind != NK::FunctionDecl)
            continue;
        if (fn_->strict)
            checkBindingName(s->text, *s);
        const std::uint16_t mark = fn_->top;
        const std::uint16_t t = function(*s->a, s->text, -1);
        storeVar(s->text, t, true, *s);
        fn_->top = mark;
    }
}

/// A name declared twice in one scope, or both lexically and by a `var` that passes through it. At the top of a function or
/// program a function declaration counts as a `var`; in a block it is lexical, and only plain ones may repeat in code that
/// is not strict.
void Compiler::checkDeclarations(const ecmascript::NodeList& statements, bool functionTop, const Ids* params)
{
    Vec<const Node*> plain;
    plain.reserve(statements.size());
    for (const ecmascript::NodePtr& s : statements)
        plain.push_back(s.get());
    checkDeclarations(plain, functionTop, params);
}

void Compiler::checkDeclarations(const Vec<const Node*>& statements, bool functionTop, const Ids* params)
{
    if (statements.empty())
        return;
    IdSet lexical, plainFunctions, vars;
    const auto declareName = [&](Id name, const Node& at) {
        if (!lexical.insert(name))
            syntaxError(at, "Identifier '" + toUtf8(name) + "' has already been declared");
    };
    for (const Node* s : statements) {
        Ids names;
        if (s->kind == NK::VarDecl && s->varKind != VarKind::Var) {
            for (const ecmascript::NodePtr& d : s->list)
                if (d->a)
                    collectPatternNames(*d->a, names);
            for (const Id name : names) {
                if (name == u"let")
                    syntaxError(*s, "let is disallowed as a lexically bound name");
                declareName(name, *s);
            }
        } else if (s->kind == NK::ClassDecl) {
            declareName(s->text, *s);
        } else if (s->kind == NK::FunctionDecl) {
            if (functionTop) {
                vars.insert(s->text);
            } else if (!fn_->strict && s->a && !s->a->isGenerator && !s->a->isAsync) {
                if (!plainFunctions.insert(s->text))
                    continue;
                if (lexical.count(s->text))
                    syntaxError(*s, "Identifier '" + toUtf8(s->text) + "' has already been declared");
                lexical.insert(s->text);
            } else {
                declareName(s->text, *s);
            }
        } else {
            collectVars(*s, names);
            vars.insert(names);
        }
    }
    for (const Id name : vars.sorted())
        if (lexical.count(name))
            syntaxError(*statements.front(), "Identifier '" + toUtf8(name) + "' has already been declared");
    if (params)
        for (const Id name : *params)
            if (lexical.count(name))
                syntaxError(*statements.front(), "Identifier '" + toUtf8(name) + "' has already been declared");
}

void Compiler::checkBindingName(Id name, const Node& at)
{
    if (!fn_->strict)
        return;
    if (name == u"eval" || name == u"arguments")
        syntaxError(at, "Unexpected eval or arguments in strict mode");
    if (isStrictReserved(name))
        syntaxError(at, "Unexpected strict mode reserved word");
}

void Compiler::checkLexicalNames(const Ids& names, const Node& at, const Node* body)
{
    Ids vars;
    if (body)
        collectVars(*body, vars);
    for (std::size_t i = 0; i < names.size(); ++i) {
        if (names[i] == u"let")
            syntaxError(at, "let is disallowed as a lexically bound name");
        if (std::find(names.begin(), names.begin() + std::ptrdiff_t(i), names[i]) != names.begin() + std::ptrdiff_t(i) ||
            std::find(vars.begin(), vars.end(), names[i]) != vars.end())
            syntaxError(at, "Identifier '" + toUtf8(names[i]) + "' has already been declared");
    }
}

void Compiler::checkPatternNames(const Node& target)
{
    if (!fn_->strict)
        return;
    if (target.kind == NK::Identifier) {
        checkBindingName(target.text, target);
        return;
    }
    Ids names;
    collectPatternNames(target, names);
    for (const Id name : names)
        checkBindingName(name, target);
}

/// The names the parameters bind; a duplicate is an error in strict code, with a non-simple list, in an arrow and in a method.
void Compiler::checkParams(const Node& fn, Ids& names)
{
    bool simple = true;
    for (const ecmascript::NodePtr& p : fn.list) {
        simple = simple && p->kind == NK::Identifier;
        collectPatternNames(*p, names);
    }
    if (!simple && fn.d && hasUseStrict(*fn.d))
        syntaxError(fn, "Illegal 'use strict' directive in function with non-simple parameter list");
    IdSet seen;
    for (const Id name : names) {
        checkBindingName(name, fn);
        if (!seen.insert(name) && (fn_->strict || !simple || fn_->isArrow || fn.isMethod))
            syntaxError(fn, "Duplicate parameter name not allowed in this context");
    }
    if (!fn.text.empty() && fn.kind == NK::FunctionExpr && !fn.isMethod)
        checkBindingName(fn.text, fn);
}

/// A function declared in a block, once evaluated, is copied to the `var` of the same name outside it (Annex B.3.3).
void Compiler::annexBCopy(const Node& n)
{
    if (fn_->strict || !n.a || n.a->isGenerator || n.a->isAsync || fn_->scopes.size() <= fn_->varScope + 1)
        return;
    Id name = n.text;
    Binding* own = nullptr;
    for (Binding& b : fn_->scopes.back().bindings)
        if (b.name == name && b.kind == BKind::Function)
            own = &b;
    if (!own || !fn_->annexB.count(name))
        return;
    for (std::size_t i = fn_->scopes.size() - 1; i-- > fn_->varScope;)
        for (const Binding& b : fn_->scopes[i].bindings)
            if (b.name == name && !b.catchParam && (i > fn_->varScope || b.kind == BKind::Let || b.kind == BKind::Const || b.kind == BKind::Class))
                return;
    const std::uint16_t mark = fn_->top;
    const std::uint16_t t = temp();
    loadVar(name, t, n);
    Vec<Scope> hidden(std::make_move_iterator(fn_->scopes.begin() + std::ptrdiff_t(fn_->varScope) + 1),
                              std::make_move_iterator(fn_->scopes.end()));
    fn_->scopes.erase(fn_->scopes.begin() + std::ptrdiff_t(fn_->varScope) + 1, fn_->scopes.end());
    // (The store is to the variable of the function: no object of a `with` takes it.)
    const std::uint32_t withs = openWiths_;
    openWiths_ = 0;
    storeVar(name, t, false, n);
    openWiths_ = withs;
    for (Scope& s : hidden)
        fn_->scopes.push_back(std::move(s));
    fn_->top = mark;
}

void Compiler::blockScoped(const ecmascript::NodeList& list, bool newScope)
{
    if (newScope) {
        if (!list.empty())
            checkDeclarations(list, false);
        pushScope();
    }
    const int usings = usingsIn(list);
    if (usings)
        openDisposal(usings == 2);
    declareLexical(list);
    hoistFunctions(list);
    statements(list);
    if (usings)
        closeDisposal();
    if (newScope)
        popScope();
}

void Compiler::statement(const Node& n)
{
    checkNativeStack();
    if (n.line) {
        line_ = n.line;
        col_ = n.col;
    }
    const std::uint16_t mark = fn_->top;
    switch (n.kind) {
        case NK::If: case NK::For: case NK::ForIn: case NK::ForOf: case NK::While: case NK::DoWhile: case NK::Try:
        case NK::Switch: case NK::With:
            // The value of one of these is undefined unless a statement inside it gives one.
            if (valued())
                emit(Op::LoadUndef, fn_->resultReg);
            break;
        default: break;
    }
    switch (n.kind) {
        case NK::Empty: break;
        case NK::FunctionDecl:
            if (fn_->strict && n.prefix)  // (it had a label)
                syntaxError(n, "In strict mode code, functions can only be declared at top level or inside a block");
            annexBCopy(n);
            break;
        case NK::ExprStatement:
            if (valued()) {
                expr(*n.a, fn_->resultReg);
            } else {
                discard_ = true;
                expr(*n.a, -1);
                discard_ = false;
            }
            break;
        case NK::VarDecl: varDecl(n); break;
        case NK::Block: blockScoped(n.list, true); break;
        case NK::If: ifStatement(n); break;
        case NK::For: forStatement(n); break;
        case NK::ForIn: forInOf(n, false); break;
        case NK::ForOf: forInOf(n, true); break;
        case NK::While: whileStatement(n); break;
        case NK::DoWhile: doWhile(n); break;
        case NK::ReturnStmt: returnStatement(n); break;
        case NK::BreakStmt: breakContinue(n, true); break;
        case NK::ContinueStmt: breakContinue(n, false); break;
        case NK::ThrowStmt: {
            const std::uint16_t r = exprAny(*n.a);
            emit(Op::Throw, r);
            break;
        }
        case NK::Try: tryStatement(n); break;
        case NK::Switch: switchStatement(n); break;
        case NK::Labeled: labeled(n); break;
        case NK::With: withStatement(n); break;
        case NK::ClassDecl: {
            const std::uint16_t v = classExpr(*n.a, -1, n.text);
            storeVar(n.text, v, true, n);
            break;
        }
        default: unsupported(n, "this statement");
    }
    fn_->top = mark;
}

void Compiler::varDecl(const Node& n)
{
    if (n.parenthesized && fn_->strict)  // (the parser's mark of `for (var a = 1 in o)`)
        syntaxError(n, "for-in loop variable declaration may not have an initializer");
    for (const ecmascript::NodePtr& d : n.list) {
        const Node& target = *d->a;
        checkPatternNames(target);
        const bool lexical = n.varKind != VarKind::Var;
        if (target.kind == NK::Identifier) {
            const std::uint16_t mark = fn_->top;
            if (d->b) {
                Ref r = resolve(target.text);
                const NK k = d->b->kind;
                if (r.kind == Ref::Local && !r.binding->boxed && !r.isFnName && !viaWith(target.text) &&
                    (k == NK::NumberLit || k == NK::StringLit || k == NK::Binary || k == NK::Call || k == NK::Identifier ||
                     k == NK::Unary || k == NK::Member || k == NK::FunctionExpr || k == NK::ArrowExpr || k == NK::BoolLit ||
                     k == NK::NullLit || k == NK::NewExpr || k == NK::ThisExpr)) {
                    // Straight into the variable's register.
                    exprNamed(*d->b, r.binding->reg, target.text);
                    if (ecmascript::isUsing(n.varKind))
                        emit(Op::DisposeAdd, fn_->tries.back().iterReg, r.binding->reg, n.varKind == VarKind::AwaitUsing);
                    r.binding->initialized = true;
                    fn_->top = mark;
                    continue;
                }
                // (A `var` in a `with`: the object that binds the name is found before the initializer runs.)
                const int holder = lexical ? -1 : withHolder(target.text);
                const std::uint16_t v = exprNamed(*d->b, -1, target.text);
                if (ecmascript::isUsing(n.varKind))
                    emit(Op::DisposeAdd, fn_->tries.back().iterReg, v, n.varKind == VarKind::AwaitUsing);
                if (holder >= 0)
                    storeHeld(holder, target.text, v, target);
                else
                    storeVar(target.text, v, lexical, target);
            } else if (lexical) {
                const std::uint16_t v = temp();
                emit(Op::LoadUndef, v);
                storeVar(target.text, v, true, target);
            }
            fn_->top = mark;
        } else {
            if (!d->b)
                syntaxError(*d, "Missing initializer in destructuring declaration");
            if (bindLiteral(target, *d->b, lexical, n.varKind))
                continue;
            const std::uint16_t mark = fn_->top;
            const std::uint16_t v = exprTemp(*d->b);
            bindPattern(target, v, lexical, n.varKind);
            fn_->top = mark;
        }
    }
}

/// The object and the key of a pattern's element whose target is a member (`[a.b] = v`, `{ x: a[k] = 1 } = v`), where
/// the language evaluates them: before the value for it is taken. False for any other target.
bool Compiler::targetRef(const Node& element, std::uint16_t ref[2])
{
    const Node& t = element.kind == NK::AssignPattern ? *element.a : element;
    if (t.kind != NK::Member)
        return false;
    ref[0] = exprTemp(*t.a);
    if (!memberName(t))
        ref[1] = exprTemp(*t.b);
    return true;
}

void Compiler::bindTarget(const Node& target, std::uint16_t value, bool init, VarKind kind, const std::uint16_t* ref)
{
    checkNativeStack();
    if (target.kind == NK::Member && ref) {
        emitMemberPut(target, ref[0], ref[1], value);
        return;
    }
    if (target.kind == NK::Identifier) {
        storeVar(target.text, value, init, target);
    } else if (target.kind == NK::ArrayPattern || target.kind == NK::ObjectPattern) {
        bindPattern(target, value, init, kind);
    } else if (target.kind == NK::Member) {
        const std::uint16_t mark = fn_->top;
        const std::uint16_t o = exprTemp(*target.a);
        const std::uint16_t k = memberName(target) ? std::uint16_t(0) : exprAny(*target.b);
        emitMemberPut(target, o, k, value);
        fn_->top = mark;
    } else {
        syntaxError(target, "Invalid destructuring assignment target");
    }
}

namespace {
/// A target or a default a pattern may be compiled with twice: names and literals, members of such, sums of such.
bool isPlain(const Node& n, int depth = 0)
{
    if (depth > 4)
        return false;
    switch (n.kind) {
    case NK::Identifier: case NK::NumberLit: case NK::StringLit: case NK::BoolLit: case NK::NullLit: case NK::ThisExpr: return true;
    case NK::Member: return !n.optional && isPlain(*n.a, depth + 1) && (!n.computed || isPlain(*n.b, depth + 1));
    case NK::Binary: return isPlain(*n.a, depth + 1) && isPlain(*n.b, depth + 1);
    default: return false;
    }
}
}  // namespace

/// `[a, b] = [x, y]` of a few values and plain targets, where nothing looks at the array: the values first, then each target
/// takes its own, as long as arrays are iterated as the language made them; else the array is made and taken apart. False,
/// with nothing done, for anything else.
bool Compiler::bindLiteral(const Node& target, const Node& literal, bool init, VarKind kind)
{
    if (target.kind != NK::ArrayPattern || literal.kind != NK::ArrayLit || target.list.empty() || target.list.size() > 6 ||
        literal.list.size() > 6)
        return false;
    for (const ecmascript::NodePtr& e : literal.list)
        if (e->kind == NK::Hole || e->kind == NK::Spread || e->kind == NK::NumberRun)
            return false;
    for (const ecmascript::NodePtr& e : target.list) {
        const Node& t = e->kind == NK::AssignPattern ? *e->a : *e;
        if ((t.kind != NK::Identifier && t.kind != NK::Member) || !isPlain(t) || (e->kind == NK::AssignPattern && !isPlain(*e->b)))
            return false;
    }
    const std::uint16_t mark = fn_->top;
    std::uint16_t values[6];
    for (std::size_t k = 0; k < literal.list.size(); ++k)
        values[k] = exprTemp(*literal.list[k]);
    Label slow, after;
    emitJump(Op::JNotArrayIter, 0, slow);
    for (std::size_t k = 0; k < target.list.size(); ++k) {
        const std::uint16_t inner = fn_->top;
        const Node* t = target.list[k].get();
        std::uint16_t ref[2];
        const bool hasRef = !init && targetRef(*t, ref);
        std::uint16_t v;
        if (k < literal.list.size()) {
            v = values[k];
        } else {
            v = temp();
            emit(Op::LoadUndef, v);
        }
        if (t->kind == NK::AssignPattern) {
            Label has;
            emitJump(Op::JNotUndefined, v, has);
            exprNamed(*t->b, v, String());
            bind(has);
            t = t->a.get();
        }
        bindTarget(*t, v, init, kind, hasRef ? ref : nullptr);
        fn_->top = inner;
    }
    jump(after);
    bind(slow);
    const std::uint16_t a = temp();
    emit(Op::NewArray, a, std::uint32_t(literal.list.size()), literal.list.empty());
    for (std::size_t k = 0; k < literal.list.size(); ++k)
        emit(Op::ArrayPush, a, values[k]);
    bindPattern(target, a, init, kind);
    bind(after);
    fn_->top = mark;
    return true;
}

void Compiler::bindPattern(const Node& target, std::uint16_t value, bool init, VarKind kind)
{
    checkNativeStack();
    const std::uint16_t mark = fn_->top;
    if (target.kind == NK::ObjectPattern) {
        const Node* const first = target.list.empty() ? nullptr : target.list.front().get();
        const Node* const into = !first || !first->b ? nullptr : first->b->kind == NK::AssignPattern ? first->b->a.get() : first->b.get();
        if (!first || first->computed || (!init && into && into->kind == NK::Member)) {
            // Null and undefined are refused (RequireObjectCoercible) before a computed key, or the object that is stored to,
            // is worked out; and by `{}`, which reads nothing.
            Label ok;
            emitJump(Op::JNotNullish, value, ok);
            emit(Op::ThrowError, std::uint32_t(ErrorCode::TypeError),
                 constant(fromValue(vm_, ctx_.str("Cannot destructure null or undefined"))));
            bind(ok);
            fn_->top = mark;
            if (!first)
                return;
        }
        // Reading a property of null or undefined is the TypeError a destructuring of it should raise.
        // The names taken so far, for a rest element that gets the others.
        const std::uint16_t taken = temp();
        bool needTaken = false;
        for (const ecmascript::NodePtr& p : target.list)
            needTaken = needTaken || p->kind == NK::RestElement;
        if (needTaken)
            emit(Op::NewArray, taken, 0);
        for (const ecmascript::NodePtr& p : target.list) {
            if (p->kind == NK::RestElement) {
                const std::uint16_t inner = fn_->top;
                std::uint16_t ref[2];
                const bool hasRef = !init && targetRef(*p->a, ref);
                const std::uint16_t v = temp();
                emit(Op::ObjRest, v, value, taken);
                bindTarget(*p->a, v, init, kind, hasRef ? ref : nullptr);
                fn_->top = inner;
                continue;
            }
            const std::uint16_t inner = fn_->top;
            // A computed key is evaluated, and made a key, once: the read and the rest element both go by it.
            std::uint16_t k = 0;
            if (p->computed) {
                k = exprTemp(*p->a);
                emit(Op::ToKey, k, k);
            }
            if (needTaken) {
                if (!p->computed) {
                    k = temp();
                    loadString(k, p->text);
                }
                emit(Op::ArrayPush, taken, k);
            }
            std::uint16_t ref[2];
            const bool hasRef = !init && targetRef(*p->b, ref);
            // (A name that an object of a `with` could bind is looked for before the property is read.)
            const Node* named = p->b->kind == NK::AssignPattern ? p->b->a.get() : p->b.get();
            const int holder = named->kind == NK::Identifier && (!init || kind == VarKind::Var) ? withHolder(named->text) : -1;
            const std::uint16_t v = temp();
            if (p->computed)
                emit(Op::GetElem, v, value, k);
            else
                emitCached(Op::GetProp, v, value, atom(p->text));
            const Node* t = p->b.get();
            if (t->kind == NK::AssignPattern) {
                Label has;
                emitJump(Op::JNotUndefined, v, has);
                exprNamed(*t->b, v, t->a->kind == NK::Identifier ? t->a->text : String());
                bind(has);
                t = t->a.get();
            }
            if (holder >= 0)
                storeHeld(holder, t->text, v, *t);
            else
                bindTarget(*t, v, init, kind, hasRef ? ref : nullptr);
            fn_->top = inner;
        }
    } else {
        const std::uint16_t it = temps(2);
        emit(Op::IterInit, it, value);
        // A default value, a target that is not a plain variable, or a `yield` in either can end the pattern early: the
        // iterator is then closed, as a `for...of` closes its own. A list of variables that take any value needs no guard.
        bool guarded = false;
        for (const ecmascript::NodePtr& e : target.list) {
            const Node* t = e->kind == NK::RestElement ? e->a.get() : e.get();
            if (t->kind == NK::Hole)
                continue;
            if (t->kind != NK::Identifier) {
                guarded = true;
            } else if (!init) {
                const Ref r = resolve(t->text);
                guarded = guarded || r.kind != Ref::Local || r.checked || r.isConst || r.isFnName || viaWith(t->text);
            }
        }
        if (guarded) {
            TryCtx guard;
            guard.start = pc();
            fn_->tries.push_back(std::move(guard));
        }
        for (const ecmascript::NodePtr& e : target.list) {
            const std::uint16_t inner = fn_->top;
            if (e->kind == NK::Hole) {
                const std::uint16_t v = temp();
                emit(Op::IterNext, v, it, 1);
                fn_->top = inner;
                continue;
            }
            std::uint16_t ref[2];
            const bool hasRef = !init && targetRef(e->kind == NK::RestElement ? *e->a : *e, ref);
            if (e->kind == NK::RestElement) {
                const std::uint16_t r = temp();
                emit(Op::IterRest, r, it);
                bindTarget(*e->a, r, init, kind, hasRef ? ref : nullptr);
                fn_->top = inner;
                continue;
            }
            const std::uint16_t v = temp();
            emit(Op::IterNext, v, it, 1);
            const Node* t = e.get();
            if (t->kind == NK::AssignPattern) {
                Label has;
                emitJump(Op::JNotUndefined, v, has);
                exprNamed(*t->b, v, t->a->kind == NK::Identifier ? t->a->text : String());
                bind(has);
                t = t->a.get();
            }
            bindTarget(*t, v, init, kind, hasRef ? ref : nullptr);
            fn_->top = inner;
        }
        if (guarded) {
            TryCtx done = std::move(fn_->tries.back());
            fn_->tries.pop_back();
            const std::uint32_t end = pc();
            Label after;
            jump(after);
            // An exception out of the pattern: close the iterator, then throw it again.
            const std::uint32_t handler = pc();
            const std::uint16_t exc = temp();
            closeTry(done, end, handler, exc, returnCloses());
            emit(Op::IterClose, it, 1);
            emit(Op::Throw, exc);
            if (returnCloses()) {
                // The `return` of a generator suspended in the pattern: what the iterator's own `return` throws or gives
                // back counts, as at any other early end.
                closeTry(done, end, pc(), exc);
                emit(Op::IterClose, it, 0);
                emit(Op::Throw, exc);
            }
            bind(after);
        }
        // An iterator the pattern did not use up is closed.
        emit(Op::IterClose, it, 0);
    }
    fn_->top = mark;
}

/// A branch of an `if`: a function declaration there (sloppy code only) is as if in a block of its own.
void Compiler::branch(const Node& n)
{
    if (n.kind != NK::FunctionDecl) {
        statement(n);
        return;
    }
    if (fn_->strict || n.a->isGenerator || n.a->isAsync)
        syntaxError(n, "In strict mode code, functions can only be declared at top level or inside a block");
    pushScope();
    Binding& b = declare(n.text, BKind::Function);
    if (b.boxed)
        emit(Op::NewBox, b.reg);
    const std::uint16_t mark = fn_->top;
    const std::uint16_t t = function(*n.a, n.text, -1);
    storeVar(n.text, t, true, n);
    fn_->top = mark;
    annexBCopy(n);
    popScope();
}

void Compiler::ifStatement(const Node& n)
{
    Label elseL, end;
    condJump(*n.a, elseL);
    branch(*n.b);
    if (n.c) {
        jump(end);
        bind(elseL);
        branch(*n.c);
        bind(end);
    } else {
        bind(elseL);
    }
}

void Compiler::loopBody(const Node& body, Label& breakL, Label& continueL, Ids labels)
{
    JumpCtx ctx;
    ctx.labels = std::move(labels);
    ctx.isLoop = true;
    ctx.breakTo = &breakL;
    ctx.continueTo = &continueL;
    ctx.tryDepth = fn_->tries.size();
    ctx.breakDepth = ctx.tryDepth - (loopGuard_ ? 1 : 0) - (loopDisposes_ ? 1 : 0);
    loopGuard_ = loopDisposes_ = false;
    fn_->jumps.push_back(std::move(ctx));
    statement(body);
    fn_->jumps.pop_back();
}

void Compiler::whileStatement(const Node& n)
{
    Ids labels;
    labels.swap(pendingLabels_);
    // The test is made once before the loop and once at the bottom of each pass, so a pass has one jump, not two.
    Label body, cont, end;
    condJump(*n.a, end);
    bind(body);
    loopBody(*n.d, end, cont, std::move(labels));
    bind(cont);
    condJumpTrue(*n.a, body);
    bind(end);
}

void Compiler::doWhile(const Node& n)
{
    Ids labels;
    labels.swap(pendingLabels_);
    Label top, cont, end;
    bind(top);
    loopBody(*n.d, end, cont, std::move(labels));
    bind(cont);
    condJumpTrue(*n.a, top);
    bind(end);
}

void Compiler::forStatement(const Node& n)
{
    Ids labels;
    labels.swap(pendingLabels_);
    pushScope();
    Vec<Binding*> perIteration;
    const bool lexical = n.a && n.a->kind == NK::VarDecl && n.a->varKind != VarKind::Var;
    // `for (using x = ...;;)`: the resources live as long as the loop does.
    const bool usings = lexical && ecmascript::isUsing(n.a->varKind);
    if (usings)
        openDisposal(n.a->varKind == VarKind::AwaitUsing);
    if (lexical) {
        Ids names;
        for (const ecmascript::NodePtr& d : n.a->list)
            collectPatternNames(*d->a, names);
        checkLexicalNames(names, *n.a, n.d.get());
        const bool early = std::any_of(n.a->list.begin(), n.a->list.end(), [&](const ecmascript::NodePtr& d) {
            return patternEvaluates(*d->a) ||
                   (d->b && std::any_of(names.begin(), names.end(), [&](Id name) { return mentions(*d->b, name); }));
        });
        declareHead(names, bindingKind(n.a->varKind), early);
    }
    if (n.a) {
        if (n.a->kind == NK::VarDecl)
            varDecl(*n.a);
        else {
            const std::uint16_t mark = fn_->top;
            // The parser keeps an expression here as a statement.
            expr(n.a->kind == NK::ExprStatement ? *n.a->a : *n.a, -1);
            fn_->top = mark;
        }
    }
    // A closure made by an initializer keeps the variables as the initializers left them: the first iteration starts
    // from a copy too.
    if (lexical)
        for (Binding& b : fn_->scopes.back().bindings)
            if (b.boxed)
                emit(Op::CopyBox, b.reg);
    Label top, cont, end;
    if (n.b)
        condJump(*n.b, end);
    bind(top);
    loopBody(*n.d, end, cont, std::move(labels));
    bind(cont);
    // A closure made in one iteration keeps that iteration's variable: the next one starts from a copy.
    if (lexical)
        for (Binding& b : fn_->scopes.back().bindings)
            if (b.boxed)
                emit(Op::CopyBox, b.reg);
    if (n.c) {
        const std::uint16_t mark = fn_->top;
        discard_ = true;
        expr(*n.c, -1);
        discard_ = false;
        fn_->top = mark;
    }
    if (n.b)
        condJumpTrue(*n.b, top);
    else
        jump(top);
    bind(end);
    if (usings)
        closeDisposal();
    popScope();
}

/// `IterInit` (for a `yield*`, `GetIteratorObj`), with the functions of a program's own iterable called as any other, so that
/// they can run in place.
void Compiler::iterBegin(std::uint16_t it, std::uint16_t src, bool delegate)
{
    const std::uint16_t m = temps(2);
    Label native, method, mark, begun;
    emitJump(Op::JNotPlainIter, src, native);
    detail::incRef(vm_.atoms.symIterator);
    emitCached(Op::GetProp, m, src, atom(vm_.atoms.symIterator));
    emit(Op::Mov, m + 1u, src);
    emitJump(Op::JNotScriptFn, m, method);
    emit(Op::Call, it, m, 0);
    emit(Op::CheckObject, it, 2);
    emitCached(Op::GetProp, it + 1u, it, atom(String(u"next")));
    if (!delegate) {
        emitJump(Op::JNotScriptFn, it + 1u, mark);
        jump(begun);
        bind(mark);
        emit(Op::IterBegin, it, it, 1);
    }
    jump(begun);
    bind(method);
    emit(Op::IterBegin, it, m, delegate ? 2 : 0);
    jump(begun);
    bind(native);
    emit(delegate ? Op::GetIteratorObj : Op::IterInit, it, src);
    bind(begun);
    fn_->top = m;
}

/// The next item into `v`, or on at `end`.
void Compiler::iterStep(std::uint16_t v, std::uint16_t it, Label& end)
{
    // An iterator of the program's: its `next` called as any function, so that the call can run in place and its result
    // need not be made. (No `next` in the iterator's register while it runs: what it throws does not close the iterator.)
    Label native, stepped;
    const std::uint16_t inner = fn_->top;
    emitJump(Op::JNotScriptFn, it + 1u, native);
    const std::uint16_t next = temp();
    const std::uint16_t call = temps(2);
    emit(Op::Mov, next, it + 1u);
    emit(Op::Mov, call, next);
    emit(Op::Mov, call + 1u, it);
    emit(Op::LoadUndef, it + 1u);
    emit(Op::Call, v, call, 0);
    emit(Op::CheckObject, v, 0);
    emitCached(Op::GetProp, call, v, atom(String(u"done")));
    emitJump(Op::JTrue, call, end);
    emitCached(Op::GetProp, v, v, atom(String(u"value")));
    emit(Op::Mov, it + 1u, next);
    jump(stepped);
    fn_->top = inner;
    bind(native);
    emit(Op::IterNext, v, it, 0);
    emitJump(Op::JHole, v, end);
    bind(stepped);
}

/// `IterClose` where a jump leaves the iteration: `return` called as any function.
void Compiler::iterEnd(std::uint16_t it)
{
    const std::uint16_t r = temps(2);
    Label native, closed;
    emitJump(Op::JNotScriptFn, it + 1u, native);
    emit(Op::LoadUndef, it + 1u);
    emitCached(Op::GetProp, r, it, atom(String(u"return")));
    emitJump(Op::JNullish, r, closed);
    emit(Op::Mov, r + 1u, it);
    emit(Op::Call, r, r, 0);
    emit(Op::CheckObject, r, 3);
    jump(closed);
    bind(native);
    emit(Op::IterClose, it, 0);
    bind(closed);
    fn_->top = r;
}

/// The end of a `for await` before its iterator's: `return` is called and what it gives waited for (AsyncIteratorClose).
/// After an exception (`thrown`) what comes of that is nothing to the program.
void Compiler::asyncIterEnd(std::uint16_t it, bool thrown)
{
    const std::uint16_t r = temps(2);
    Label closed;
    const std::uint32_t start = pc();
    emitCached(Op::GetProp, r, it, atom(String(u"return")));
    emitJump(Op::JNullish, r, closed);
    emit(Op::Mov, r + 1u, it);
    emit(Op::Call, r, r, 0);
    emit(Op::Await, r, r);
    if (!thrown)
        emit(Op::CheckObject, r, 3);
    bind(closed);
    if (thrown)
        fn_->block->handlers.push_back(Handler{start, pc(), pc(), r, true});
    fn_->top = r;
}

void Compiler::forInOf(const Node& n, bool isOf)
{
    checkNativeStack();
    if (n.isAsync && !(fn_->block->flags & CodeBlock::kAsync))
        unsupported(n, "for await here");
    Ids labels;
    labels.swap(pendingLabels_);
    const std::uint16_t mark = fn_->top;
    // `for (const x of given(iterator, next))` in a built-in function: an iteration begun already.
    const bool given = isOf && (fn_->block->flags & CodeBlock::kBuiltin) && n.b->kind == NK::Call && n.b->a->kind == NK::Identifier && n.b->a->text == u"given";
    const std::uint16_t src = temp();
    if (!given) {
        // A name the head declares is declared, and not yet readable, where the collection is evaluated:
        // `for (let x of [x])` is a ReferenceError and reads no `x` from around the loop.
        Ids names;
        if (n.varKind != VarKind::None && n.varKind != VarKind::Var)
            collectPatternNames(*n.a, names);
        names.erase(std::remove_if(names.begin(), names.end(), [&](Id name) { return !mentions(*n.b, name); }), names.end());
        if (!names.empty())
            pushScope();
        for (const Id name : names) {
            Binding& b = declare(name, BKind::Let);
            b.tdz = true;
            b.initialized = false;
            emit(Op::LoadUninit, b.reg);
            if (b.boxed)
                emit(Op::NewBox, b.reg);
        }
        expr(*n.b, src);
        if (!names.empty())
            popScope();
    }
    const std::uint16_t it = temps(2);
    std::uint16_t fi = 0;
    if (isOf && n.isAsync) {
        // The method and `next` read through caches, as a program's own; what has no method goes to the sync iterator.
        const std::uint16_t inner = fn_->top;
        const std::uint16_t m = temps(2);
        Label general, open;
        emit(Op::LoadUndef, m);
        emitJump(Op::JNullish, src, general);
        emit(Op::Mov, m + 1u, src);
        detail::incRef(vm_.atoms.symAsyncIterator);
        emitCached(Op::GetProp, m, src, atom(vm_.atoms.symAsyncIterator));
        emitJump(Op::JNullish, m, general);
        emit(Op::Call, it, m, 0);
        emit(Op::CheckObject, it, 1);
        emitCached(Op::GetProp, it + 1u, it, atom(String(u"next")));
        jump(open);
        bind(general);
        emit(Op::AsyncIterInit, it, src, m);
        bind(open);
        fn_->top = inner;
    } else if (given) {
        expr(*n.b->list[0], it);
        expr(*n.b->list[1], it + 1);
    } else if (isOf) {
        iterBegin(it, src);
    } else {
        // The keys into the iterator's register and the index 0: an engine array no program sees, walked by index (not by
        // the iteration protocol, which a program may replace). (`fi`, `fi + 1`: the object and its shape id, which
        // `ForInHas` reads while the loop runs.)
        fi = temps(2);
        emit(Op::KeysOf, it, src, fi);
        emit(Op::LoadInt, it + 1u, 0);
    }
    // `for (const [k, v] of src)` (or `let`, or `var`) where `src` is a map, a set or what their `entries()` give
    // (`JNotPairs`): each pair into the two registers, without the array that would hold it; anything else takes the
    // general way to them. (Both values are taken before either name is assigned, as the array would hold them.)
    const Node& head = *n.a;
    const bool pair = isOf && !n.isAsync && !noFuse_ &&
                      (n.varKind == VarKind::Let || n.varKind == VarKind::Const || n.varKind == VarKind::Var) &&
                      head.kind == NK::ArrayPattern && head.list.size() == 2 && head.list[0]->kind == NK::Identifier &&
                      head.list[1]->kind == NK::Identifier;
    Label top, end, unpacked;
    bind(top);
    const std::uint16_t v = pair ? temps(2) : temp();
    if (pair) {
        Label general;
        emitJump(Op::JNotPairs, it, general);
        emit(Op::IterPair, v, it);
        emitJump(Op::JHole, v, end);
        jump(unpacked);
        bind(general);
    }
    Label stepped;
    if (n.isAsync) {
        const std::uint16_t inner = fn_->top;
        const std::uint16_t call = temps(2);
        Label waits;
        emit(Op::AsyncGenNext, v, it, call);
        emitFusedJump(Op::JStrictEqI, call, 0, stepped);
        emitFusedJump(Op::JStrictEqI, call, 1, end);
        emitFusedJump(Op::JStrictEqI, call, 3, waits);
        emit(Op::Mov, call, it + 1u);
        emit(Op::Mov, call + 1u, it);
        emit(Op::Call, v, call, 0);
        bind(waits);
        emit(Op::Await, v, v);
        emit(Op::CheckObject, v, 0);
        emitCached(Op::GetProp, call, v, atom(String(u"done")));
        emitJump(Op::JTrue, call, end);
        emitCached(Op::GetProp, v, v, atom(String(u"value")));
        fn_->top = inner;
    } else if (isOf) {
        iterStep(v, it, end);
    } else {
        emit(Op::IterNext, v, it, 0);
        emitJump(Op::JHole, v, end);
    }
    bind(stepped);
    if (!isOf)
        emitFusedJump(Op::ForInHas, v, fi, top);  // (`top` is a few instructions back: the distance always fits)
    // From here an early way out (`break`, `return`, an exception) closes the iterator.
    TryCtx guard;
    if (isOf) {
        guard.closesIterator = true;
        guard.closesAsync = n.isAsync;
        guard.iterReg = it;
        guard.start = pc();
        fn_->tries.push_back(std::move(guard));
        loopGuard_ = true;
    }
    if (pair) {
        // The general way: the item taken apart as the pattern would, its two elements where the pair's go.
        const std::uint16_t inner = fn_->top;
        const std::uint16_t t = temps(2);
        emit(Op::IterInit, t, v);
        emit(Op::IterNext, v, t, 1);
        emit(Op::IterNext, v + 1, t, 1);
        emit(Op::IterClose, t, 0);
        fn_->top = inner;
        bind(unpacked);
    }
    pushScope();
    const Node& left = *n.a;
    // `for (using x of ...)`: each pass has its own resource, disposed of when the pass ends, however it ends.
    const bool usings = ecmascript::isUsing(n.varKind);
    Label passEnd;
    if (usings)
        openDisposal(n.varKind == VarKind::AwaitUsing);
    if (n.varKind != VarKind::None) {
        checkPatternNames(left);
        // The parser keeps the declaration's kind on the loop and the target as its head.
        const bool lexical = n.varKind != VarKind::Var;
        if (lexical) {
            Ids names;
            collectPatternNames(left, names);
            checkLexicalNames(names, left, n.d.get());
            declareHead(names, bindingKind(n.varKind), patternEvaluates(left));
        }
        if (pair) {
            bindTarget(*left.list[0], v, lexical, n.varKind);
            bindTarget(*left.list[1], std::uint16_t(v + 1), lexical, n.varKind);
        } else {
            if (usings)
                emit(Op::DisposeAdd, fn_->tries.back().iterReg, v, n.varKind == VarKind::AwaitUsing);
            bindTarget(left, v, lexical, n.varKind);
        }
    } else {
        if (callTarget(left))
            throwCallTarget(left);
        else
            bindTarget(left, v, false, VarKind::None);
    }
    loopDisposes_ = usings;
    loopBody(*n.d, end, usings ? passEnd : top, std::move(labels));
    if (usings) {
        bind(passEnd);
        closeDisposal();
    }
    popScope();
    if (isOf) {
        TryCtx done = std::move(fn_->tries.back());
        fn_->tries.pop_back();
        const std::uint32_t bodyEnd = pc();
        jump(top);
        // An exception out of the body: close the iterator, then throw it again.
        const std::uint32_t excStart = pc();
        const std::uint16_t exc = temp();
        closeTry(done, bodyEnd, excStart, exc, returnCloses());
        if (n.isAsync)
            asyncIterEnd(it, true);
        else
            emit(Op::IterClose, it, 1);
        emit(Op::Throw, exc);
        if (returnCloses()) {
            closeTry(done, bodyEnd, pc(), exc);
            if (n.isAsync)
                asyncIterEnd(it, false);
            else
                emit(Op::IterClose, it, 0);
            emit(Op::Throw, exc);
        }
    } else {
        jump(top);
    }
    bind(end);
    fn_->top = mark;
}

void Compiler::emitFinallyFor(std::size_t fromDepth)
{
    // Leaving `tries` from the innermost one out to `fromDepth`: each finally block runs where the jump is, outside the
    // range its own try protects, and inside the ranges of the tries around it.
    Vec<TryCtx> saved = std::move(fn_->tries);
    fn_->tries.clear();
    for (std::size_t i = saved.size(); i-- > fromDepth;) {
        // While a finally copy runs, only the tries outside it are active.
        fn_->tries.assign(std::make_move_iterator(saved.begin()), std::make_move_iterator(saved.begin() + i));
        const Node* body = saved[i].finallyBody;
        if (body || saved[i].closesIterator || saved[i].disposes) {
            const std::uint32_t start = pc();
            if (body) {
                // The copy sees the names of the try statement, not those of the blocks the jump leaves (a `let` in the
                // try block can hide an outer one of the same name). Only the names go: the registers above stay as
                // they are, as the jump may carry a value in them.
                const std::size_t depth = std::min(saved[i].scopeDepth, fn_->scopes.size());
                Vec<Scope> inner(std::make_move_iterator(fn_->scopes.begin() + std::ptrdiff_t(depth)),
                                         std::make_move_iterator(fn_->scopes.end()));
                fn_->scopes.erase(fn_->scopes.begin() + std::ptrdiff_t(depth), fn_->scopes.end());
                // (Nor does a `break` of the copy leave a loop within the try block.)
                Vec<JumpCtx> within(std::make_move_iterator(fn_->jumps.begin() + std::ptrdiff_t(saved[i].jumpDepth)), std::make_move_iterator(fn_->jumps.end()));
                fn_->jumps.resize(saved[i].jumpDepth);
                finallyCopy(*body);
                fn_->jumps.insert(fn_->jumps.end(), std::make_move_iterator(within.begin()), std::make_move_iterator(within.end()));
                fn_->scopes.insert(fn_->scopes.end(), std::make_move_iterator(inner.begin()), std::make_move_iterator(inner.end()));
            } else if (saved[i].disposes) {
                emitDispose(saved[i].iterReg, saved[i].disposesAsync);
            } else if (saved[i].closesAsync) {
                asyncIterEnd(saved[i].iterReg, false);
            } else {
                iterEnd(saved[i].iterReg);
            }
            const std::uint32_t endPc = pc();
            for (std::size_t j = i; j < saved.size(); ++j)
                saved[j].holes.push_back({start, endPc});
        }
        // Put the tries back, as the copy may have grown their holes.
        for (std::size_t j = 0; j < i; ++j)
            saved[j] = std::move(fn_->tries[j]);
        fn_->tries.clear();
    }
    fn_->tries = std::move(saved);
}

/// The start of a block with `using` declarations: a list for its resources, and from here every way out of the block
/// disposes of them.
void Compiler::openDisposal(bool async)
{
    TryCtx guard;
    guard.disposes = true;
    guard.disposesAsync = async;
    guard.iterReg = temp();
    emit(Op::DisposeNew, guard.iterReg);
    guard.start = pc();
    fn_->tries.push_back(std::move(guard));
}

void Compiler::closeDisposal()
{
    TryCtx done = std::move(fn_->tries.back());
    fn_->tries.pop_back();
    const std::uint32_t bodyEnd = pc();
    Label end;
    emitDispose(done.iterReg, done.disposesAsync);
    jump(end);
    // An exception out of the block: it is the error the disposal ends with, unless a disposer throws another over it.
    const std::uint32_t excStart = pc();
    const std::uint16_t exc = temp();
    closeTry(done, bodyEnd, excStart, exc);
    emit(Op::DisposeFail, done.iterReg, exc);
    emitDispose(done.iterReg, done.disposesAsync);
    emit(Op::Throw, exc);  // not reached: the last step threw
    bind(end);
}

/// Dispose of a list's resources where control is. With an `await using` among them the steps stop at each await, which
/// is made here, in the function's own code; an awaited rejection is one more error for the list.
void Compiler::emitDispose(std::uint16_t scope, bool async)
{
    const std::uint16_t mark = fn_->top;
    const std::uint16_t r = temp();
    if (!async) {
        emit(Op::DisposeStep, r, scope);
        fn_->top = mark;
        return;
    }
    Label loop, done;
    bind(loop);
    emit(Op::DisposeStep, r, scope);
    emitJump(Op::JHole, r, done);
    TryCtx c;
    c.start = pc();
    fn_->tries.push_back(std::move(c));
    emit(Op::Await, r, r);
    TryCtx awaited = std::move(fn_->tries.back());
    fn_->tries.pop_back();
    const std::uint32_t tryEnd = pc();
    jump(loop);
    closeTry(awaited, tryEnd, pc(), r, true);
    emit(Op::DisposeFail, scope, r);
    jump(loop);
    bind(done);
    fn_->top = mark;
}

void Compiler::returnStatement(const Node& n)
{
    if (!fn_->executorReturns.empty()) {
        // The end of an executor run in place (`promiseInPlace`): its value is not wanted.
        const std::uint16_t at = fn_->top;
        if (n.a) {
            discard_ = true;
            expr(*n.a, -1);
            discard_ = false;
        }
        fn_->top = at;
        emitFinallyFor(fn_->executorReturns.back().second);
        jump(*fn_->executorReturns.back().first);
        return;
    }
    if (fn_->isProgram || fn_->isEval)
        syntaxError(n, "Illegal return statement");
    const std::uint16_t mark = fn_->top;
    std::uint16_t r;
    if (n.a) {
        // (Strict code, no generator, no constructor that checks its result, and no handler or block to leave.)
        tail_ = fn_->strict && !(fn_->block->flags & (CodeBlock::kGenerator | CodeBlock::kAsync | CodeBlock::kDerived | CodeBlock::kClassConstructor)) &&
                fn_->tries.empty() && !fn_->completion;
        r = exprTemp(*n.a);
        tail_ = false;
    } else {
        r = temp();
        emit(Op::LoadUndef, r);
    }
    if (n.a && (fn_->block->flags & CodeBlock::kAsyncGen))  // (a `return` with no value awaits nothing)
        emit(Op::Await, r, r);
    emitFinallyFor(0);
    if (fn_->derivedRet >= 0 && !fn_->isArrow) {
        emit(Op::Mov, std::uint16_t(fn_->derivedRet), r);
        jump(fn_->derivedExit);
    } else {
        emitReturn(r);
    }
    fn_->top = mark;
}

void Compiler::breakContinue(const Node& n, bool isBreak)
{
    JumpCtx* target = nullptr;
    for (std::size_t i = fn_->jumps.size(); i-- > 0;) {
        JumpCtx& c = fn_->jumps[i];
        if (!n.text.empty()) {
            if (std::find(c.labels.begin(), c.labels.end(), Id(n.text)) != c.labels.end() && (isBreak || c.isLoop)) {
                target = &c;
                break;
            }
        } else if (isBreak ? (c.isLoop || c.isSwitch) : c.isLoop) {
            target = &c;
            break;
        }
    }
    if (!target)
        syntaxError(n, isBreak ? "Illegal break statement" : "Illegal continue statement");
    // (A `finally` with a loop in it may move `jumps`.)
    Label& to = isBreak ? *target->breakTo : *target->continueTo;
    emitFinallyFor(isBreak ? target->breakDepth : target->tryDepth);
    jump(to);
}

void Compiler::withStatement(const Node& n)
{
    if (fn_->strict)
        syntaxError(n, "Strict mode code may not include a with statement");
    const std::uint16_t mark = fn_->top;
    const std::uint16_t obj = exprTemp(*n.a);
    emit(Op::ToObject, obj, obj);
    pushScope();
    // A hidden variable holds the object; closures in the body reach it as they reach any variable.
    const String name = u"%with#" + fromUtf8(std::to_string(++vm_.evalEnvSerial));
    fn_->captured.insert(name);
    Binding& b = declare(name, BKind::Var);
    emit(Op::Mov, b.reg, obj);
    if (b.boxed)
        emit(Op::NewBox, b.reg);
    b.initialized = true;
    fn_->scopes.back().withName = name;
    ++openWiths_;
    try {
        statement(*n.d);
    } catch (...) {
        --openWiths_;
        throw;
    }
    --openWiths_;
    popScope();
    fn_->top = mark;
}

Vec<Compiler::Ref> Compiler::withRefs(Id name)
{
    Vec<Ref> out;
    // `this` (a variable only in eval code and arrows) and the engine's hidden names are never an object's property.
    if (name == u"this" || (!name.empty() && name[0] == u'%'))
        return out;
    for (Fn* f = fn_; f; f = f->parent) {
        for (std::size_t i = f->scopes.size(); i-- > 0;) {
            Scope& scope = f->scopes[i];
            if (!scope.withName.empty()) {
                if (f == fn_)
                    out.push_back(resolve(scope.withName));
                else
                    out.push_back(resolveIn(*fn_, scope.withName));
            }
            if (scope.find(name))
                return out;
        }
    }
    return out;
}

void Compiler::labeled(const Node& n)
{
    const Node& body = *n.d;
    if (fn_->strict && isStrictReserved(n.text))
        syntaxError(n, "Unexpected strict mode reserved word");
    pendingLabels_.push_back(n.text);
    const bool isLoop = body.kind == NK::For || body.kind == NK::ForIn || body.kind == NK::ForOf || body.kind == NK::While ||
                        body.kind == NK::DoWhile;
    if (isLoop || body.kind == NK::Labeled || body.kind == NK::Switch) {
        // The loop or switch takes the labels, so `continue label` and `break label` find it.
        statement(body);
        pendingLabels_.clear();
        return;
    }
    Label end;
    JumpCtx ctx;
    ctx.labels.swap(pendingLabels_);
    ctx.breakTo = &end;
    ctx.tryDepth = fn_->tries.size();
    ctx.breakDepth = ctx.tryDepth;
    fn_->jumps.push_back(std::move(ctx));
    statement(body);
    fn_->jumps.pop_back();
    bind(end);
}

void Compiler::switchStatement(const Node& n)
{
    Ids labels;
    labels.swap(pendingLabels_);
    const std::uint16_t mark = fn_->top;
    const std::uint16_t disc = exprTemp(*n.a);
    pushScope();
    // The cases share one block scope: gather their declarations the way a block's are.
    Vec<const Node*> bodies;
    for (const ecmascript::NodePtr& c : n.list)
        for (const ecmascript::NodePtr& s : c->list)
            bodies.push_back(s.get());
    checkDeclarations(bodies, false);
    // `declareLexical` and `hoistFunctions` take owning lists; walk the cases by hand with the same rules.
    for (const Node* s : bodies) {
        if (s->kind == NK::ClassDecl) {
            Binding& b = declare(s->text, BKind::Let);
            b.tdz = true;
            emit(Op::LoadUninit, b.reg);
            if (b.boxed)
                emit(Op::NewBox, b.reg);
        }
        if (s->kind == NK::VarDecl && s->varKind != VarKind::Var) {
            Ids names;
            for (const ecmascript::NodePtr& d : s->list)
                collectPatternNames(*d->a, names);
            for (const Id name : names) {
                Binding& b = declare(name, bindingKind(s->varKind));
                b.tdz = true;
                emit(Op::LoadUninit, b.reg);
                if (b.boxed)
                    emit(Op::NewBox, b.reg);
            }
        }
    }
    for (const Node* s : bodies) {
        if (s->kind == NK::FunctionDecl) {
            Binding& b = declare(s->text, BKind::Function);
            if (b.boxed)
                emit(Op::NewBox, b.reg);
            const std::uint16_t m2 = fn_->top;
            const std::uint16_t t = function(*s->a, s->text, -1);
            storeVar(s->text, t, true, *s);
            fn_->top = m2;
        }
    }
    Vec<Label> caseLabels(n.list.size());
    Label end;
    int defaultIndex = -1;
    for (std::size_t i = 0; i < n.list.size(); ++i) {
        const Node& c = *n.list[i];
        if (!c.a) {
            defaultIndex = int(i);
            continue;
        }
        const std::uint16_t m2 = fn_->top;
        if (!noFuse_) {
            // One compare-and-jump per case: no boolean made, and a case read from a variable is compared where it is.
            if (smallInt(*c.a)) {
                emitFusedJump(Op::JStrictEqI, disc, std::uint16_t(std::int16_t(int(c.a->number))), caseLabels[i]);
            } else {
                const std::uint16_t t = exprAny(*c.a);
                emitFusedJump(Op::JStrictEq, disc, t, caseLabels[i]);
            }
            fn_->top = m2;
            continue;
        }
        const std::uint16_t t = temp();
        expr(*c.a, t);
        emit(Op::StrictEq, t, disc, t);
        emitJump(Op::JTrue, t, caseLabels[i]);
        fn_->top = m2;
    }
    jump(defaultIndex >= 0 ? caseLabels[std::size_t(defaultIndex)] : end);
    JumpCtx ctx;
    ctx.labels = std::move(labels);
    ctx.isSwitch = true;
    ctx.breakTo = &end;
    ctx.tryDepth = fn_->tries.size();
    ctx.breakDepth = ctx.tryDepth;
    fn_->jumps.push_back(std::move(ctx));
    for (std::size_t i = 0; i < n.list.size(); ++i) {
        bind(caseLabels[i]);
        // Control reaches a case by a jump, not from the case above it: what an earlier case declared has not run.
        for (Binding& b : fn_->scopes.back().bindings)
            if (b.tdz)
                b.initialized = false;
        statements(n.list[i]->list);
    }
    fn_->jumps.pop_back();
    bind(end);
    popScope();
    fn_->top = mark;
}

void Compiler::closeTry(TryCtx& ctx, std::uint32_t end, std::uint32_t target, std::uint16_t reg, bool isCatch)
{
    // The protected range with the finally copies cut out of it.
    Vec<std::pair<std::uint32_t, std::uint32_t>> holes = ctx.holes;
    std::sort(holes.begin(), holes.end());
    std::uint32_t from = ctx.start;
    for (const auto& h : holes) {
        if (h.first > from)
            fn_->block->handlers.push_back(Handler{from, h.first, target, reg, isCatch});
        from = std::max(from, h.second);
    }
    if (end > from)
        fn_->block->handlers.push_back(Handler{from, end, target, reg, isCatch});
}

/// A finally block where control goes on after it: the value of the statement stays what the try or the catch made it,
/// unless the block itself leaves early.
void Compiler::finallyCopy(const Node& body)
{
    if (!valued()) {
        statement(body);
        return;
    }
    const std::uint16_t mark = fn_->top;
    const std::uint16_t kept = temp();
    emit(Op::Mov, kept, fn_->resultReg);
    emit(Op::LoadUndef, fn_->resultReg);  // (a block that leaves early with no value of its own gives undefined)
    statement(body);
    emit(Op::Mov, fn_->resultReg, kept);
    fn_->top = mark;
}

void Compiler::tryStatement(const Node& n)
{
    const std::uint16_t mark = fn_->top;
    const bool hasCatch = n.c != nullptr;
    const Node* finallyBody = n.d.get();
    const std::uint16_t catchReg = temp();
    const std::uint16_t finallyReg = temp();

    if (finallyBody) {
        TryCtx f;
        f.finallyBody = finallyBody;
        f.scopeDepth = fn_->scopes.size();
        f.jumpDepth = fn_->jumps.size();
        f.start = pc();
        fn_->tries.push_back(std::move(f));
    }
    const std::size_t finallyIndex = fn_->tries.size() - 1;

    Label afterCatch, finNormal, end;
    if (hasCatch) {
        TryCtx c;
        c.start = pc();
        fn_->tries.push_back(std::move(c));
        statement(*n.a);
        TryCtx done = std::move(fn_->tries.back());
        fn_->tries.pop_back();
        const std::uint32_t tryEnd = pc();
        jump(afterCatch);
        const std::uint32_t catchStart = pc();
        closeTry(done, tryEnd, catchStart, catchReg, true);
        // The catch clause: its parameter, then its body.
        if (valued())
            emit(Op::LoadUndef, fn_->resultReg);  // (the value is that of the catch clause, not what the block had so far)
        if (n.b && n.c) {
            // A name of the parameter cannot be declared again by a let, const, class or function of the block.
            Ids params, declared;
            collectPatternNames(*n.b, params);
            for (const ecmascript::NodePtr& s : n.c->list) {
                if (s->kind == NK::VarDecl && s->varKind != VarKind::Var)
                    for (const ecmascript::NodePtr& d : s->list)
                        collectPatternNames(*d->a, declared);
                else if (s->kind == NK::ClassDecl || s->kind == NK::FunctionDecl)
                    declared.push_back(s->text);
            }
            for (const Id name : params)
                if (std::find(declared.begin(), declared.end(), name) != declared.end())
                    syntaxError(*n.b, "Identifier '" + toUtf8(name) + "' has already been declared");
        }
        pushScope();
        if (n.b) {
            checkPatternNames(*n.b);
            if (n.b->kind == NK::Identifier) {
                Binding& b = declare(n.b->text, BKind::Let);
                b.initialized = true;
                b.catchParam = true;
                if (b.boxed) {
                    emit(Op::Mov, b.reg, catchReg);
                    emit(Op::NewBox, b.reg);
                } else {
                    emit(Op::Mov, b.reg, catchReg);
                }
            } else {
                Ids names;
                collectPatternNames(*n.b, names);
                checkLexicalNames(names, *n.b, n.c.get());
                declareHead(names, BKind::Let, patternEvaluates(*n.b));
                bindPattern(*n.b, catchReg, true, VarKind::Let);
            }
        }
        statement(*n.c);
        popScope();
        bind(afterCatch);
    } else {
        statement(*n.a);
    }

    if (finallyBody) {
        TryCtx f = std::move(fn_->tries.back());
        fn_->tries.pop_back();
        (void)finallyIndex;
        const std::uint32_t protectedEnd = pc();
        // Normal completion: the finally block runs, and control goes on.
        finallyCopy(*finallyBody);
        jump(end);
        // An exception out of the try or the catch: run the finally block, then throw it again.
        const std::uint32_t excStart = pc();
        closeTry(f, protectedEnd, excStart, finallyReg);
        statement(*finallyBody);
        emit(Op::Throw, finallyReg);
        bind(end);
    } else {
        (void)finNormal;
    }
    fn_->top = mark;
}

// ======================================================================= functions ===

CodeBlock* Compiler::compileFunction(const Node& n, const String& name)
{
    const bool saved = noFuse_;
    noFuse_ = false;  // a function inside one that needed it does not: its jumps are its own
    const std::uint32_t extra = pendingFlags_;
    pendingFlags_ = 0;
    for (;;) {
        try {
            CodeBlock* block = compileFunctionOnce(n, name, extra);
            noFuse_ = saved;
            return block;
        } catch (const FusionOverflow&) {
            if (noFuse_) {
                noFuse_ = saved;
                throw;
            }
            noFuse_ = true;
        } catch (...) {
            noFuse_ = saved;
            throw;
        }
    }
}

CodeBlock* Compiler::functionHeader(const Node& n, const String& name, std::uint32_t extraFlags, bool stub)
{
    const bool arrow = n.kind == NK::ArrowExpr;
    Key nameKey = name.empty() ? nullptr : vm_.internKey(StringView(name));
    const bool constructor = !arrow && !n.isGenerator && !n.isAsync && (!n.isMethod || (extraFlags & CodeBlock::kClassConstructor));
    CodeBlock* block = stub ? vm_.newCodeStub(nameKey, constructor) : vm_.newCodeBlock(nameKey, 0, constructor);
    if (stub)
        ctx_.hastenCollection(sizeof(CodeHead) + sizeof(LazyInfo));
    if (n.isGenerator || n.isAsync)
        block->flags |= CodeBlock::kGenerator;
    if (n.isAsync)
        block->flags |= CodeBlock::kAsync;
    if (n.isAsync && n.isGenerator)
        block->flags |= CodeBlock::kAsyncGen;
    // A function inside a function of the engine written in JavaScript is the engine's too, and one of the host's the host's.
    if (fn_ && fn_->block)
        block->flags |= fn_->block->flags & (CodeBlock::kBuiltin | CodeBlock::kHostScope);
    if (nameKey)
        detail::decRef(nameKey);  // the block took its own count
    block->flags |= extraFlags;
    block->file = file_;
    block->source = source_;
    block->srcStart = n.srcStart;
    block->srcEnd = n.srcEnd;
    std::tie(block->nparams, block->length) = parametersOf(n);
    return block;
}

CodeBlock* Compiler::compileFunctionOnce(const Node& n, const String& name, std::uint32_t extraFlags)
{
    CodeBlock* block = functionHeader(n, name, extraFlags);
    try {
        functionCode(n, block, extraFlags);
    } catch (...) {
        vm_.releaseCode(block);
        throw;
    }
    return block;
}

/// The code of function `n` in `block`, whose header is made; the function around it is `fn_`.
void Compiler::functionCode(const Node& n, CodeBlock* block, std::uint32_t extraFlags, const LazyInfo* resuming)
{
    const bool arrow = n.kind == NK::ArrowExpr;
    Fn child;
    child.isMethodFn = n.isMethod || (extraFlags & CodeBlock::kClassConstructor) != 0;
    child.parent = fn_;
    child.block = block;
    child.isArrow = arrow;
    child.strict = fn_->strict || (n.d && hasUseStrict(*n.d)) || (extraFlags & CodeBlock::kClassConstructor) != 0 || classDepth_ > 0;
    if (child.strict)
        block->flags |= CodeBlock::kStrict;
    if (arrow)
        block->flags |= CodeBlock::kArrow;
    if (resuming) {
        // The closures of this function exist: their upvalues are in this order.
        for (std::size_t i = 0; i < resuming->upvalNames.size(); ++i)
            child.upvalIndex.put(String(resuming->upvalNames[i].data(), resuming->upvalNames[i].size()), std::uint16_t(i));
    }
    if (!n.noFunctions) {
        collectCaptured(*n.d, child.captured, captures_);
        for (const ecmascript::NodePtr& p : n.list)
            collectCaptured(*p, child.captured, captures_);
    }

    Fn* saved = fn_;
    const std::uint32_t savedLine = line_;
    Label* savedChain = chain_;
    chain_ = nullptr;
    Ids savedLabels;
    savedLabels.swap(pendingLabels_);
    fn_ = &child;
    try {
        beginCode(block);
        functionBody(n, block);
        endCode(child);
    } catch (...) {
        fn_ = saved;
        line_ = savedLine;
        chain_ = savedChain;
        pendingLabels_.swap(savedLabels);
        throw;
    }
    fn_ = saved;
    line_ = savedLine;
    chain_ = savedChain;
    pendingLabels_.swap(savedLabels);
}

/// Whether `n` is left to compile when it is first called: a plain function in a big program, whose names mean the same then
/// as now, or a method that the parser stepped over. Nothing near a direct `eval`. Compiling later also
/// reports what the language forbids later, so a small function (and every program of the conformance suites) is compiled at
/// once.
bool Compiler::lazyEligible(const Node& n, const Names& names) const
{
    if (!lazy_ || pendingFlags_ != 0)
        return false;
    // (A private name that no class around has is an error now, as `new.target` of no function; the names of a class with very
    // many are not variables.)
    for (const Name* name : names)
        if (!name->text.empty() && ((name->text[0] == u'#' && !manyPrivates_.empty()) ||
                                    ((name->text[0] == u'#' || name->text == u"%newtarget") && const_cast<Compiler*>(this)->resolve(name->text).kind == Ref::Global)))
            return false;
    if (!source_ || (source_->size() < lazyProgramBytes() && !n.extra().known) || n.srcEnd > source_->size() || calledAtOnce_.count(&n) || openWiths_)
        return false;
    // (The code of an indirect `eval` has no caller: a function of it is as a program's, but an arrow of its top level.)
    for (const Fn* f = fn_; f; f = f->parent)
        if (f->isEval ? n.kind == NK::ArrowExpr && inEvalThroughArrows() : (!f->evalOuter && (f->dynamicVars || !f->evalEnvName.empty())))
            return false;
    return mayWait(n, names, functions_->least);
}

/// A function left to compile: its header and what makes a closure of it. It captures every variable around it that its
/// text names, and the body may then use fewer. Null when it does not qualify.
CodeBlock* Compiler::lazyStub(const Node& n, const String& name)
{
    if (!lazy_)
        return nullptr;
    // An arrow's `this`, `arguments` and `new.target` are those of the function around it.
    const Names& names = capturedBelow(n, n.kind == NK::ArrowExpr, captures_);
    if (!lazyEligible(n, names))
        return nullptr;
    Vec<UpvalDesc> descs;
    auto info = std::make_unique<LazyInfo>();
    Id margs;  // the arguments object of the mapped parameters it captures, if any
    Names all = names;
    for (std::size_t k = 0; k < all.size(); ++k) {
        const Ref r = resolve(all[k]);
        if (r.kind == Ref::Global)
            continue;
        if (r.mapIndex >= 0) {
            // The function reads and stores the parameter through the object: it captures the object's variable too.
            if (!margs.empty() && margs != r.margs)
                return nullptr;  // two functions' mapped parameters: compiled at once
            if (margs.empty()) {
                margs = r.margs;
                all.push_back(margs.name());
            }
            info->upvalMapIndex.resize(info->upvalNames.size() + 1, -1);
            info->upvalMapIndex.back() = r.mapIndex;
        }
        UpvalDesc d;
        if (r.kind == Ref::Local) {
            if (!r.binding->boxed)
                return nullptr;  // not a variable a closure can capture: compile it at once, which says what is wrong
            d.index = r.binding->reg;
            d.fromParentLocal = true;
        } else {
            d.index = r.upval;
            d.fromParentLocal = false;
        }
        descs.push_back(d);
        info->upvalNames.emplace_back(all[k]->text.data(), all[k]->text.size());
        info->upvalBits.push_back(std::uint8_t((r.isConst ? 1 : 0) | (r.isFnName ? 2 : 0) | (r.checked ? 4 : 0)));
        if (!r.importName.empty()) {
            info->upvalImports.resize(info->upvalNames.size());
            info->upvalImports.back() = String(r.importName.str().data(), r.importName.str().size());
        }
    }
    if (!info->upvalImports.empty())
        info->upvalImports.resize(info->upvalNames.size());
    if (!margs.empty()) {
        info->upvalMapIndex.resize(info->upvalNames.size(), -1);
        info->margsName.assign(margs.str().data(), margs.str().size());
    }
    info->line = n.line;
    info->isDeclaration = !n.namedExpr && !n.text.empty();
    info->isArrow = n.kind == NK::ArrowExpr;
    info->isMethod = n.isMethod;
    info->strictOuter = fn_->strict || classDepth_ > 0;
    info->typescript = typescript_;
    info->globalConsts = globalConsts_;
    info->globalDeclared = globalDeclared_;
    CodeBlock* block = functionHeader(n, name, 0, /*stub=*/true);
    for (const UpvalDesc& d : descs)
        block->upvals.push_back(d);
    block->flags |= CodeBlock::kLazy;
    if (info->strictOuter || (n.extra().known ? n.extra().known->strict : hasUseStrict(*n.d)))
        block->flags |= CodeBlock::kStrict;
    if (!typescript_)
        info->functions = functions_;
    block->lazy = info.release();
    return block;
}

const Node& Compiler::whole(const Node& n)
{
    if (!n.extra().known)
        return n;
    ecmascript::Parser parser(*source_, toUtf8(*file_), /*typescript=*/false);
    parser.useKnown(functions_.get());
    parser.useNumberRuns();
    parsedAgain_.push_back(n.isMethod ? parser.parseMethodAt(n.srcStart, n.line)
                           : n.kind == NK::ArrowExpr ? parser.parseArrowAt(n.srcStart, n.line)
                                                     : parser.parseFunctionAt(n.srcStart, n.line, !n.namedExpr && !n.text.empty()));
    return *parsedAgain_.back();
}

void Compiler::resume(const Node& n, CodeBlock* stub)
{
    const LazyInfo& info = *stub->lazy;
    globalConsts_ = info.globalConsts;
    globalDeclared_ = info.globalDeclared;
    // The function around it, as the stub saw it: one box for each name it captured.
    Fn outer;
    outer.isProgram = true;
    outer.strict = info.strictOuter;
    outer.scopes.emplace_back();
    for (std::size_t i = 0; i < info.upvalNames.size(); ++i) {
        Binding b;
        b.name = String(info.upvalNames[i].data(), info.upvalNames[i].size());
        b.reg = std::uint16_t(i);
        b.boxed = true;
        const std::uint8_t bits = info.upvalBits[i];
        b.kind = (bits & 1) ? BKind::Const : (bits & 2) ? BKind::FnName : BKind::Var;
        b.tdz = (bits & 4) != 0;
        b.initialized = false;
        if (i < info.upvalImports.size() && !info.upvalImports[i].empty())
            b.importName = String(info.upvalImports[i].data(), info.upvalImports[i].size());
        if (i < info.upvalMapIndex.size())
            b.mapIndex = info.upvalMapIndex[i];
        outer.scopes.back().bindings.push_back(b);
    }
    if (!info.margsName.empty())
        outer.margsName = String(info.margsName.data(), info.margsName.size());
    fn_ = &outer;
    const std::size_t upvals = stub->upvals.size();
    for (;;) {
        // Into a block of its own: a function with a far jump is compiled again without fused jumps, from nothing.
        CodeBlock* made = functionHeader(n, String(), 0);
        made->flags |= stub->flags & (CodeBlock::kBuiltin | CodeBlock::kHostScope);  // (the functions inside it take it from here)
        for (const UpvalDesc& d : stub->upvals)
            made->upvals.push_back(d);
        const bool savedFuse = noFuse_;
        try {
            functionCode(n, made, 0, &info);
        } catch (const FusionOverflow&) {
            vm_.releaseCode(made);
            if (noFuse_) {
                noFuse_ = savedFuse;
                fn_ = nullptr;
                throw;
            }
            noFuse_ = true;
            continue;
        } catch (...) {
            vm_.releaseCode(made);
            fn_ = nullptr;
            throw;
        }
        fn_ = nullptr;
        if (made->upvals.size() != upvals) {
            vm_.releaseCode(made);
            throw Error(ErrorCode::NotSupported, "vm core: internal error: a function that was left to compile captured more than it said");
        }
        stub->code.swap(made->code);
        stub->consts.swap(made->consts);
        stub->atoms.swap(made->atoms);
        stub->children.swap(made->children);
        for (CodeBlock* child : stub->children)
                child->parent = stub;
        stub->evalScopes.swap(made->evalScopes);
        stub->evalHome.swap(made->evalHome);
        stub->handlers.swap(made->handlers);
        stub->lines.all().swap(made->lines.all());
        stub->caches.swap(made->caches);
        if (const auto pairs = vm_.keyPairs.extract(made); !pairs.empty())
            vm_.keyPairs[stub] = std::move(pairs.mapped());
        stub->nregs = made->nregs;
        stub->nparams = made->nparams;
        stub->flags |= made->flags;
        stub->flags &= ~std::uint32_t(CodeBlock::kLazy);
        vm_.dirtyCode(stub);
        vm_.releaseCode(made);
        delete stub->lazy;
        stub->lazy = nullptr;
        return;
    }
}

void Compiler::functionBody(const Node& n, CodeBlock* block)
{
    const bool arrow = fn_->isArrow;
    const std::size_t nparams = n.list.size();
    const std::size_t fixed = block->nparams;
    if (!n.noAppends) {
        IdSet added, strings;
        appendedNames(*n.d, added, strings);
        for (const Id name : added.sorted())
            if (strings.count(name))
                fn_->appended.insert(name);
    }
    const bool hasRest = fixed < nparams;
    // Only `arguments.length`, in a function that a call starts (no generator) and no direct `eval` reaches: the frame's
    // count, and no array.
    // Whether the body or a parameter's default names `arguments`, and whether every such use is `arguments.length`.
    const bool mayUse = !arrow && !n.noArguments;
    bool argsUsed = mayUse && usesArguments(*n.d);
    for (const ecmascript::NodePtr& p : n.list)
        argsUsed = argsUsed || (mayUse && p && usesArguments(*p));
    // (Only asked when it is named: most functions do not.)
    std::uint32_t argsAt = 0;
    bool argsReadOnly = argsUsed && onlyArgumentsRead(*n.d, false, argsAt);
    for (const ecmascript::NodePtr& p : n.list)
        argsReadOnly = argsReadOnly && (!p || onlyArgumentsRead(*p, false, argsAt));
    // (Of a parameter: one that keeps its argument, in its register.)
    for (std::size_t i = 0; i < fixed && argsReadOnly && argsAt >> i; ++i) {
        if (!(argsAt >> i & 1u))
            continue;
        unsigned uses = 0;
        if (n.list[i]->kind == NK::Identifier && !fn_->captured.count(n.list[i]->text))
            executorUses(*n.d, n.list[i]->text, uses, false, false);
        else
            uses = 4u;
        for (const ecmascript::NodePtr& p : n.list)
            if (p && p->kind != NK::Identifier)
                executorUses(*p, n.list[i]->text, uses, false, true);
        argsReadOnly = !(uses & 4u);
    }
    const bool countOnly = !hasRest && !arrow && !fn_->captured.count(Id(u"%all")) &&
                           !(block->flags & (CodeBlock::kGenerator | CodeBlock::kAsync | CodeBlock::kAsyncGen)) &&
                           argsUsed && argsReadOnly && !(argsAt && n.evalInside);
    if (countOnly) {
        block->flags |= CodeBlock::kArgCount;
        // (Those past the parameters have registers as parameters do.)
        while (argsAt >> block->nparams)
            ++block->nparams;
    }
    bool needsArgs = hasRest || (!arrow && !countOnly && (argsUsed || fn_->captured.count(Id(u"%all"))));
    // A rest parameter and no `arguments`: the call makes the rest array itself, in the register after the parameters.
    const bool restOnly = hasRest && !(!arrow && (argsUsed || fn_->captured.count(Id(u"%all"))));
    // No array at all where the parameter is only passed on: its arguments have registers of their own (`kRestRegs`).
    bool passedOn = restOnly && n.list[fixed]->a->kind == NK::Identifier && !n.evalInside && !fn_->captured.count(n.list[fixed]->a->text) &&
                    !(block->flags & (CodeBlock::kGenerator | CodeBlock::kAsync | CodeBlock::kAsyncGen));
    bool inBranches = false;
    if (passedOn) {
        Id name = n.list[fixed]->a->text;
        unsigned calls = 0;
        for (std::size_t i = 0; i < fixed && passedOn; ++i)
            passedOn = onlyPassedOn(*n.list[i], name, calls);
        const bool inDefaults = !passedOn || calls;
        passedOn = !inDefaults && onlyPassedOn(*n.d, name, calls) && calls;
        // Nor where it is only read, in branches that a call may not take: the array is made there (`kRestItself`).
        if (!passedOn && !inDefaults) {
            unsigned uses = 0;
            executorUses(*n.d, name, uses, false, false);
            passedOn = inBranches = uses == 2u && onlyInBranches(*n.d, name);
        }
    }
    // The same for the arguments of a function with no parameter.
    if (needsArgs && !hasRest && n.list.empty() && argsUsed && !n.evalInside && !fn_->captured.count(Id(u"%all")) &&
        !fn_->captured.count(Id(u"arguments")) && !(block->flags & (CodeBlock::kGenerator | CodeBlock::kAsync | CodeBlock::kAsyncGen))) {
        unsigned calls = 0;
        fn_->argsPassedOn = onlyApplies(*n.d, calls) && calls;
    }
    if (passedOn || fn_->argsPassedOn) {
        needsArgs = false;
        block->flags |= CodeBlock::kRestRegs | (passedOn ? CodeBlock::kRestOnly : fn_->strict ? 0u : CodeBlock::kArgsCallee);
        block->nparams = std::uint16_t(fixed + CodeBlock::kRestRoom + 1);
        fn_->top = std::uint16_t(1 + block->nparams);
    } else
    // `this`, the fixed parameters, then (if any) the arguments array.
    fn_->top = std::uint16_t(1 + block->nparams + (needsArgs ? 1 : 0));
    block->nregs = fn_->top;
    if (needsArgs) {
        block->flags |= CodeBlock::kNeedsArgs;
        if (restOnly)
            block->flags |= CodeBlock::kRestOnly;
        bool simple = !hasRest && !arrow && !fn_->strict && fixed == n.list.size();
        for (std::size_t i = 0; simple && i < fixed; ++i)
            simple = n.list[i]->kind == NK::Identifier;
        if (simple)
            block->flags |= CodeBlock::kArgsCallee;
        fn_->scopes.reserve(0);
    }

    // A named function expression sees its own name; the scope is outside the function's own so a parameter or variable
    // of the same name wins.
    if (n.kind == NK::FunctionExpr && n.namedExpr && !n.text.empty()) {
        pushScope();
        Binding& b = declare(n.text, BKind::FnName);
        emit(Op::LoadCallee, b.reg);
        if (b.boxed)
            emit(Op::NewBox, b.reg);
    }
    pushScope();
    // A sloppy function with simple parameters: its arguments object maps them (a store to one is seen in the other), where
    // that can be seen at all: a parameter is stored to, or the object may be written or reach other code.
    bool mapped = false;
    if (needsArgs && !arrow && !hasRest && !restOnly && !fn_->strict && fixed > 0 && fixed <= 31) {
        Ids names;
        bool simpleParams = true;
        for (std::size_t i = 0; i < fixed; ++i) {
            simpleParams = simpleParams && n.list[i]->kind == NK::Identifier && !n.list[i]->importBinding;
            if (simpleParams)
                names.push_back(n.list[i]->text);
        }
        mapped = simpleParams && (fn_->captured.count(Id(u"%all")) || storesTo(*n.d, names) || argumentsEscape(*n.d));
        if (mapped) {
            fn_->margsName = u"%margs#" + fromUtf8(std::to_string(++vm_.evalEnvSerial));
            bool reached = fn_->captured.count(Id(u"%all")) != 0;
            for (const Id name : names)
                reached = reached || fn_->captured.count(name);
            if (reached)
                fn_->captured.insert(fn_->margsName);  // a function inside reads or stores a parameter
            Binding& m = declare(fn_->margsName, BKind::Var);
            emit(Op::Mov, m.reg, std::uint16_t(1 + fixed));
            emit(Op::ArgMap, m.reg, std::uint32_t(fixed));
            if (m.boxed)
                emit(Op::NewBox, m.reg);
        }
    }
    if (needsArgs && !arrow) {
        // `arguments` is the array the call made, in the register after the parameters.
        Scope& scope = fn_->scopes.back();
        Binding b;
        b.name = Id(u"arguments");
        b.kind = BKind::Var;
        b.reg = std::uint16_t(1 + fixed);
        b.boxed = isCaptured(b.name);
        scope.bindings.push_back(b);
        if (b.boxed)
            emit(Op::NewBox, b.reg);
    }
    // `this` for the arrows inside.
    if (!arrow && isCaptured(Id(u"this"))) {
        Binding& b = declare(Id(u"this"), BKind::Var);
        emit(Op::Mov, b.reg, 0);
        if (b.boxed)
            emit(Op::NewBox, b.reg);
    }
    if (!arrow && fn_->captured.count(Id(u"%newtarget"))) {
        Binding& b = declare(Id(u"%newtarget"), BKind::Var);
        emit(Op::NewTarget, b.reg);
        if (b.boxed)
            emit(Op::NewBox, b.reg);
    }
    if (!arrow && fn_->captured.count(Id(u"%callee"))) {
        Binding& b = declare(Id(u"%callee"), BKind::Var);
        emit(Op::LoadCallee, b.reg);
        if (b.boxed)
            emit(Op::NewBox, b.reg);
    }
    if (!fn_->strict) {
        bool hasEval = n.evalInside != 0 && containsDirectEval(*n.d);
        for (const ecmascript::NodePtr& p : n.list)
            hasEval = hasEval || (n.evalInside != 0 && containsDirectEval(*p));
        if (hasEval) {
            // The variables a direct `eval` in here declares go to this object, which the code inside reaches by name.
            fn_->evalEnvName = u"%evalenv#" + fromUtf8(std::to_string(++vm_.evalEnvSerial));
            fn_->captured.insert(fn_->evalEnvName);
            Binding& b = declare(fn_->evalEnvName, BKind::Var);
            emit(Op::NewEnv, b.reg);
            if (b.boxed)
                emit(Op::NewBox, b.reg);
        }
    }
    if (block->flags & CodeBlock::kDerived) {
        // Whether `super()` has returned.
        Binding& b = declare(Id(u"%bound"), BKind::Var);
        emit(Op::LoadUndef, b.reg);
        if (b.boxed)
            emit(Op::NewBox, b.reg);
        // What a `return` gives: the check of it is at the end of the function, outside every handler, so that the
        // TypeError of the check is not caught by the constructor itself.
        fn_->derivedRet = temp();
        emit(Op::LoadUndef, std::uint16_t(fn_->derivedRet));
    }
    if ((block->flags & CodeBlock::kClassConstructor) && !(block->flags & CodeBlock::kDerived))
        fieldInit(0);
    // Parameters: the first registers after `this`.
    Vec<Binding*> simple;
    for (std::size_t i = 0; i < fixed; ++i) {
        const Node& p = *n.list[i];
        const Node* target = p.kind == NK::AssignPattern ? p.a.get() : &p;
        if (target->kind == NK::Identifier) {
            Scope& scope = fn_->scopes.back();
            Binding b;
            b.name = target->text;
            b.kind = BKind::Param;
            if (target->importBinding) {
                b.kind = BKind::Const;
                if (!target->extra().strs.empty())
                    b.importName = Id(String(target->extra().strs.front()));
            }
            b.reg = std::uint16_t(i + 1);
            b.boxed = isCaptured(b.name) || mapped;  // (a mapped one is read and stored only through its box: `argLoad`)
            if (mapped)
                b.mapIndex = std::int16_t(i);
            bool duplicate = false;
            for (Binding& e : scope.bindings)
                if (e.name == b.name) {
                    // `function f(a, a)`: the last one wins.
                    e.reg = b.reg;
                    e.boxed = b.boxed;
                    e.mapIndex = b.mapIndex;
                    duplicate = true;
                }
            if (!duplicate)
                scope.bindings.push_back(b);
        }
    }
    bool nonSimple = false;
    for (std::size_t i = 0; i < fixed; ++i)
        nonSimple = nonSimple || n.list[i]->kind != NK::Identifier;
    nonSimple = nonSimple || (hasRest && n.list[fixed]->a->kind != NK::Identifier);
    ParamTdz around = std::exchange(paramTdz_, ParamTdz());  // (this function may stand in a default of the one around it)
    if (nonSimple) {
        paramTdz_.fn = fn_;
        for (std::size_t i = 0; i < nparams; ++i) {
            Ids names;
            collectPatternNames(n.list[i]->kind == NK::AssignPattern || n.list[i]->kind == NK::RestElement ? *n.list[i]->a : *n.list[i], names);
            for (const Id name : names)
                paramTdz_.index.emplace(name, i);
        }
    }
    // With a default or a pattern among the parameters, a closure or an `eval` in one of them can reach a parameter that
    // comes after it, so every captured parameter has its box from the start. One that they can read before its turn, or in
    // it, has no value until then: the argument waits elsewhere.
    Vec<bool> earlyBox(fixed, false);
    Vec<std::uint16_t> waits(fixed, 0);
    if (nonSimple) {
        const auto readEarly = [&](std::size_t turn, Id name) {
            return std::any_of(n.list.begin(), n.list.begin() + std::ptrdiff_t(turn) + 1, [&](const ecmascript::NodePtr& q) {
                return patternReads(*q, name) || (n.evalInside && patternReads(*q, Id(u"eval")));
            });
        };
        for (std::size_t i = 0; i < nparams && !(i == fixed && passedOn); ++i) {
            const Node& p = *n.list[i];
            const Node* target = p.kind == NK::AssignPattern || p.kind == NK::RestElement ? p.a.get() : &p;
            if (i < fixed && target->kind == NK::Identifier) {
                Binding* b = findInScopes(*fn_, target->text);
                if (b && b->reg == std::uint16_t(i + 1) && b->boxed) {
                    b->tdz = readEarly(i, b->name);
                    b->initialized = !b->tdz;
                    if (b->tdz) {
                        waits[i] = temp();
                        emit(Op::Mov, waits[i], b->reg);
                        emit(Op::LoadUninit, b->reg);
                    }
                    emit(Op::NewBox, b->reg);
                    earlyBox[i] = true;
                }
                continue;
            }
            Ids names;
            collectPatternNames(*target, names);
            for (const Id name : names) {
                if (!readEarly(i, name))
                    continue;
                Binding& b = declare(name, BKind::Let);
                b.tdz = true;
                emit(Op::LoadUninit, b.reg);
                if (b.boxed)
                    emit(Op::NewBox, b.reg);
            }
        }
    }
    // The names of a pattern that nothing reads before they have their values.
    const auto declareRest = [&](const Node& target) {
        Ids names;
        collectPatternNames(target, names);
        for (const Id name : names) {
            const Vec<Binding>& there = fn_->scopes.back().bindings;
            if (std::any_of(there.begin(), there.end(), [&](const Binding& b) { return b.name == name && b.kind == BKind::Let; }))
                continue;
            Binding& b = declare(name, BKind::Let);
            b.initialized = true;
            if (b.boxed)
                emit(Op::NewBox, b.reg);
        }
    };
    for (std::size_t i = 0; i < fixed; ++i) {
        const Node& p = *n.list[i];
        const std::uint16_t reg = std::uint16_t(i + 1);
        const Node* target = &p;
        if (p.kind == NK::AssignPattern) {
            Label has;
            paramTdz_.current = i;
            if (earlyBox[i]) {
                const std::uint16_t mark = fn_->top;
                const std::uint16_t t = waits[i] ? waits[i] : temp();
                if (!waits[i])
                    emit(Op::GetBox, t, reg);
                emitJump(Op::JNotUndefined, t, has);
                exprNamed(*p.b, t, p.a->kind == NK::Identifier ? p.a->text : String());
                if (!waits[i])
                    emit(Op::PutBox, reg, t);
                fn_->top = mark;
            } else {
                emitJump(Op::JNotUndefined, reg, has);
                exprNamed(*p.b, reg, p.a->kind == NK::Identifier ? p.a->text : String());
            }
            bind(has);
            target = p.a.get();
        }
        paramTdz_.current = i + 1;
        if (target->kind == NK::Identifier) {
            Binding* b = findInScopes(*fn_, target->text);
            if (waits[i]) {
                emit(Op::PutBox, reg, waits[i]);
                b->initialized = true;
            }
            if (b && b->reg == reg && b->boxed && !earlyBox[i])
                emit(Op::NewBox, reg);
        } else {
            declareRest(*target);
            bindPattern(*target, reg, true, VarKind::Let);
        }
    }

    if (passedOn) {
        Binding b;
        b.name = n.list[fixed]->a->text;
        b.kind = BKind::Let;
        b.reg = std::uint16_t(fixed + CodeBlock::kRestRoom + 1);
        b.initialized = true;
        (inBranches ? b.madeLate : b.passedOn) = true;
        fn_->scopes.back().bindings.push_back(b);
    } else if (hasRest) {
        const Node& rest = *n.list[fixed];
        const Node& target = *rest.a;
        declareRest(target);
        const std::uint16_t mark = fn_->top;
        const std::uint16_t v = temp();
        if (restOnly) {
            emit(Op::Mov, v, std::uint16_t(1 + fixed));
        } else {
            // (The register holds the box of `arguments` when a function inside, or eval code, can reach it.)
            const Binding* args = arrow ? nullptr : findInScopes(*fn_, Id(u"arguments"));
            const bool boxed = args && args->reg == std::uint16_t(1 + fixed) && args->boxed;
            if (boxed)
                emit(Op::GetBox, v, std::uint16_t(1 + fixed));
            emit(Op::RestSlice, v, boxed ? v : std::uint16_t(1 + fixed), std::uint32_t(fixed));
        }
        paramTdz_.current = nparams;
        bindTarget(target, v, true, VarKind::Let);
        fn_->top = mark;
    }
    paramTdz_ = std::move(around);

    {
        Ids paramNames;
        checkParams(n, paramNames);
        checkDeclarations(n.d->list, true, &paramNames);
    }
    // `var` names and function declarations of the whole body, then the block's own `let`s.
    Ids vars;
    collectVars(*n.d, vars);
    fn_->varScope = fn_->scopes.size() - 1;
    if (!fn_->strict) {
        IdSet blockFunctions;
        annexBNames(n.d->list, blockFunctions);
        // (Not one with the name of a parameter.)
        Ids params;
        for (const ecmascript::NodePtr& p : n.list)
            if (p)
                collectPatternNames(p->kind == NK::AssignPattern ? *p->a : *p, params);
        for (const Id name : params)
            blockFunctions.erase(name);
        if (!arrow)
            blockFunctions.erase(Id(u"arguments"));  // (nor one named as the arguments object)
        const Ids more = blockFunctions.sorted();
            vars.insert(vars.end(), more.begin(), more.end());
        fn_->annexB = std::move(blockFunctions);
    }
    for (const Id v : vars) {
        const bool known = findInScopes(*fn_, v) && fn_->scopes.back().bindings.end() !=
                                                       std::find_if(fn_->scopes.back().bindings.begin(), fn_->scopes.back().bindings.end(),
                                                                    [&](const Binding& b) { return b.name == v; });
        if (known)
            continue;
        const std::uint16_t used = block->nregs;
        Binding& b = declare(v, BKind::Var);
        if (b.reg < used)
            emit(Op::LoadUndef, b.reg);  // (what the parameters' defaults and patterns left there)
        if (b.boxed)
            emit(Op::NewBox, b.reg);
    }
    declareLexical(n.d->list);
    hoistFunctions(n.d->list);
    // The parameters and the declarations are done when a generator is called, not when it is first resumed. So is the
    // `%module.export(...)` of a module's function (`ModuleInfo::twoStep`), the statement after its "use strict".
    std::size_t done = 0;
    if ((block->flags & CodeBlock::kGenerator) && (!(block->flags & CodeBlock::kAsync) || (block->flags & CodeBlock::kAsyncGen))) {
        const auto& list = n.d->list;
        if (list.size() >= 2 && list[1]->kind == NK::ExprStatement && list[1]->a && list[1]->a->kind == NK::Call &&
            list[1]->a->a->kind == NK::Member && list[1]->a->a->a->kind == NK::Identifier && list[1]->a->a->a->text == u"%module" &&
            list[1]->a->a->text == u"export")
            for (; done < 2; ++done)
                statement(*list[done]);
        emit(Op::GenStart);
    }
    const int usings = usingsIn(n.d->list);
    if (usings)
        openDisposal(usings == 2);
    for (std::size_t i = done; i < n.d->list.size(); ++i)
        statement(*n.d->list[i]);
    if (usings)
        closeDisposal();
    const std::uint16_t r = temp();
    emit(Op::LoadUndef, r);
    if (fn_->derivedRet >= 0) {
        emit(Op::Mov, std::uint16_t(fn_->derivedRet), r);
        bind(fn_->derivedExit);
        emitReturn(std::uint16_t(fn_->derivedRet));
    } else {
        emitReturn(r);
    }
    if (n.kind == NK::FunctionExpr && n.namedExpr && !n.text.empty())
        fn_->scopes.pop_back();
    fn_->scopes.pop_back();
}

/// Tell a direct `eval` call about the variables around it: what `SetEvalScope` names is a table in the code block.
void Compiler::emitEvalScope()
{
    Ids names;
    for (Fn* f = fn_; f; f = f->parent)
        for (const Scope& scope : f->scopes)
            for (const Binding& b : scope.bindings)
                if (std::find(names.begin(), names.end(), b.name) == names.end())
                    names.push_back(b.name);
    // Each scope's place, outermost first; a name's depth is that of the scope its lookup finds it in.
    Vec<Fn*> chain;
    for (Fn* f = fn_; f; f = f->parent)
        chain.insert(chain.begin(), f);
    auto depthOf = [&](Id name) -> std::uint16_t {
        std::size_t base = 0;
        Vec<std::size_t> bases;
        for (Fn* f : chain) {
            bases.push_back(base);
            base += f->scopes.size();
        }
        for (std::size_t k = chain.size(); k-- > 0;)
            for (std::size_t i = chain[k]->scopes.size(); i-- > 0;)
                if (chain[k]->scopes[i].find(name))
                    return std::uint16_t(std::min<std::size_t>(bases[k] + i, 0xFFFF));
        return 0;
    };
    Vec<EvalVar> vars;
    for (const Id name : names) {
        const Ref r = resolve(name);
        if (r.kind == Ref::Global || (r.kind == Ref::Local && !r.binding->boxed))
            continue;
        EvalVar v;
        v.atom = atom(name);
        v.local = r.kind == Ref::Local;
        v.index = v.local ? r.binding->reg : r.upval;
        v.depth = depthOf(name);
        if (r.mapIndex >= 0) {
            v.mapIndex = r.mapIndex;
            v.margs = atom(r.margs);
        }
        // (In sloppy eval code, the variables of the function that called it are as its own.)
        if (r.kind != Ref::Local &&
            !(fn_->dynamicVars && fn_->parent && fn_->parent->evalOuter && findInScopes(*fn_->parent, name) && !evalOuters_.count(name)))
            v.flags |= EvalVar::kOuter;
        v.flags |= (r.isConst ? EvalVar::kConst : 0) | (r.isFnName ? EvalVar::kFnName : 0) | (r.checked ? EvalVar::kChecked : 0);
        if (r.kind == Ref::Local && r.binding->catchParam)
            v.flags |= EvalVar::kCatch;
        v.param = paramTdz_.fn == fn_ && r.kind == Ref::Local &&
                  (paramTdz_.index.count(name) || (!fn_->isArrow && name == u"arguments"));
        // (The same for a lexical declaration of this function around the call: a `var` does not pass it.)
        if (r.kind == Ref::Local && !r.binding->catchParam &&
            (r.binding->kind == BKind::Let || r.binding->kind == BKind::Const || r.binding->kind == BKind::Class))
            v.param = true;
        vars.push_back(v);
    }
    fn_->block->evalScopes.push_back(std::move(vars));
    {
        const Fn* holder = fn_;
        while (holder && holder->isArrow)
            holder = holder->parent;
        // In eval code, whatever its caller allowed.
        fn_->block->evalHome.push_back(std::uint8_t((holder && (holder->isMethodFn || (holder->evalOuter && evalHome_)) ? 1 : 0) |
                                                    (thisBindsLate() ? 2 : 0)));
    }
    emit(Op::SetEvalScope, std::uint16_t(fn_->block->evalScopes.size() - 1));
}

CodeBlock* Compiler::evalOnce(const Node& program, const Ids& names, bool strict, const Vec<std::uint16_t>& depths,
                              const Ids& params)
{
    CodeBlock* block = vm_.newCodeBlock(nullptr, 0, false);
    block->file = file_;
    block->source = source_;
    block->flags |= CodeBlock::kArrow;
    // The caller's variables, each a box the eval code reaches as an upvalue.
    Fn outer;
    outer.isProgram = true;
    outer.evalOuter = true;
    // The caller's scopes again, as deep as its variables were: a `with` scope holds its object's hidden variable.
    std::uint16_t deepest = 0;
    for (std::uint16_t d : depths)
        deepest = std::max(deepest, d);
    try {
        outer.scopes.resize(std::size_t(deepest) + 1);
        for (std::size_t i = 0; i < names.size(); ++i) {
            Binding b;
            b.name = names[i];
            b.reg = std::uint16_t(i);
            b.boxed = true;
            if (evalFlags_ && i < evalFlags_->size()) {
                const std::uint8_t bits = (*evalFlags_)[i];
                b.kind = (bits & EvalVar::kFnName) ? BKind::FnName : (bits & EvalVar::kConst) ? BKind::Const : BKind::Var;
                b.tdz = (bits & EvalVar::kChecked) != 0;
            }
            if (evalMapped_ && i < evalMapped_->size() && (*evalMapped_)[i].index >= 0) {
                b.mapIndex = (*evalMapped_)[i].index;
                b.margs = (*evalMapped_)[i].margs;
            }
            Scope& scope = outer.scopes[i < depths.size() ? depths[i] : 0];
            if (names[i].str().rfind(u"%with#", 0) == 0) {
                scope.withName = names[i];
                ++openWiths_;  // the eval code is inside those `with` bodies: its names are looked up on their objects
            }
            scope.bindings.push_back(b);
        }
    } catch (...) {
        vm_.releaseCode(block);  // (out of memory)
        throw;
    }
    Fn top;
    top.parent = &outer;
    top.block = block;
    top.isArrow = true;
    top.isEval = true;
    top.completion = true;
    top.strict = strict || hasUseStrict(program);
    if (top.strict)
        block->flags |= CodeBlock::kStrict;
    fn_ = &top;
    try {
        // (Inside: it throws for a tree nested too deeply, and the block is let go below.)
        collectCaptured(program, top.captured, captures_);
        top.top = 1;
        beginCode(block);
        block->nregs = 1;
        pushScope();
        top.resultReg = temp();
        emit(Op::LoadUndef, top.resultReg);
        Ids vars;
        collectVars(program, vars);
        top.varScope = fn_->scopes.size() - 1;
        if (!top.strict) {
            IdSet blockFunctions;
            annexBNames(program.list, blockFunctions);
            const Ids more = blockFunctions.sorted();
            vars.insert(vars.end(), more.begin(), more.end());
            fn_->annexB = std::move(blockFunctions);
        }
        // Sloppy eval code declares its `var`s and functions where its caller does: on the eval object of the function that
        // called it, or on the global object when it was called from global code.
        top.dynamicVars = !top.strict;
        // Called from a parameter's default value: a `var` cannot have the name of a parameter of that function.
        if (!top.strict)
            for (const Id v : vars)
                if (std::find(params.begin(), params.end(), v) != params.end())
                    throw Error(ErrorCode::SyntaxError, "eval cannot declare '" + toUtf8(v) + "', which the calling function's parameters or lexical declarations have");
        const Vec<Ref> callerEnvs = top.dynamicVars ? evalEnvRefs() : Vec<Ref>();
        if (top.dynamicVars && callerEnvs.empty()) {
            // Sloppy eval code of the global scope: every name is checked before one is declared, as for a script.
            for (const Id v : vars)
                if (std::find(names.begin(), names.end(), v) == names.end() && !fn_->annexB.count(v))
                    emit(Op::CheckGlobal, atom(v), 1);
            for (const ecmascript::NodePtr& s : program.list)
                if (s->kind == NK::FunctionDecl && std::find(names.begin(), names.end(), Id(s->text)) == names.end())
                    emit(Op::CheckGlobal, atom(s->text), 2);
        }
        for (const Id v : vars) {
            // `var x` of a name the caller has is that variable (strict eval code has variables of its own).
            if ((top.dynamicVars && std::find(names.begin(), names.end(), v) != names.end() && !evalOuters_.count(v) && !evalCatch_.count(v)) ||
                (findInScopes(*fn_, v) && fn_->scopes.back().bindings.end() != std::find_if(fn_->scopes.back().bindings.begin(), fn_->scopes.back().bindings.end(), [&](const Binding& b) { return b.name == v; })))
                continue;
            if (top.dynamicVars) {
                if (!callerEnvs.empty()) {
                    const std::uint16_t mark = fn_->top;
                    const std::uint16_t env = loadEnv(callerEnvs.front());
                    emit(Op::DeclEnv, env, atom(v));
                    fn_->top = mark;
                } else {
                    emit(Op::DeclGlobal, atom(v), 1);
                }
                continue;
            }
            Binding& b = declare(v, BKind::Var);
            if (b.boxed)
                emit(Op::NewBox, b.reg);
        }
        declareLexical(program.list);
        hoistFunctions(program.list);
        statements(program.list);
        emit(Op::Ret, top.resultReg);
        popScope();
        endCode(top);
    } catch (...) {
        fn_ = nullptr;
        vm_.releaseCode(block);
        throw;
    }
    fn_ = nullptr;
    return block;
}

CodeBlock* Compiler::program(const Node& program)
{
    noFuse_ = false;
    for (;;) {
        try {
            return programOnce(program);
        } catch (const FusionOverflow&) {
            if (noFuse_)
                throw;
            noFuse_ = true;
        }
    }
}

CodeBlock* Compiler::programOnce(const Node& program)
{
    CodeBlock* block = vm_.newCodeBlock(nullptr, 0, false);
    block->file = file_;
    block->source = source_;  // shared with its functions; an error's message reads it (callText)
    block->flags |= CodeBlock::kProgram | (hostScope_ ? std::uint32_t(CodeBlock::kHostScope) : 0u);
    Fn top;
    top.block = block;
    top.isProgram = true;
    top.strict = hasUseStrict(program);
    if (top.strict)
        block->flags |= CodeBlock::kStrict;
    fn_ = &top;
    try {
        // (Inside: it throws for a tree nested too deeply, and the block is let go below.)
        collectCaptured(program, top.captured, captures_);
        top.top = 1;
        beginCode(block);
        block->nregs = 1;
        pushScope();
        top.resultReg = temp();
        emit(Op::LoadUndef, top.resultReg);
        // `this` for arrows at the top of a program.
        if (isCaptured(Id(u"this"))) {
            Binding& b = declare(Id(u"this"), BKind::Var);
            emit(Op::Mov, b.reg, 0);
            if (b.boxed)
                emit(Op::NewBox, b.reg);
        }
        checkDeclarations(program.list, true);
        PoolSet<String> consts;
        for (const ecmascript::NodePtr& s : program.list)
            if (s->kind == NK::VarDecl && s->varKind == VarKind::Const) {
                Ids names;
                for (const ecmascript::NodePtr& d : s->list)
                    collectPatternNames(*d->a, names);
                consts.insert(names.begin(), names.end());
            }
        if (!consts.empty())
            globalConsts_ = std::allocate_shared<const PoolSet<String>>(PoolAlloc<PoolSet<String>>(), std::move(consts));
        // Declarations of the top level are properties of the global object.
        Ids vars;
        collectVars(program, vars);
        top.varScope = fn_->scopes.size() - 1;
        if (!top.strict) {
            IdSet blockFunctions;
            annexBNames(program.list, blockFunctions);
            const Ids more = blockFunctions.sorted();
            vars.insert(vars.end(), more.begin(), more.end());
            fn_->annexB = std::move(blockFunctions);
        }
        // The lexical declarations of the top level are bindings of the global scope, no properties (`VM::lexicalKeys`).
        Ids lexical;
        for (const ecmascript::NodePtr& s : program.list) {
            if (s->kind == NK::ClassDecl)
                lexical.push_back(s->text);
            else if (s->kind == NK::VarDecl && s->varKind != VarKind::Var)
                for (const ecmascript::NodePtr& d : s->list)
                    collectPatternNames(*d->a, lexical);
        }
        globalLexicals_.insert(lexical.begin(), lexical.end());
        PoolSet<String> declared(lexical.begin(), lexical.end());
        declared.insert(vars.begin(), vars.end());
        for (const ecmascript::NodePtr& s : program.list)
            if (s->kind == NK::FunctionDecl)
                declared.insert(s->text);
        if (!declared.empty())
            globalDeclared_ = std::allocate_shared<const PoolSet<String>>(PoolAlloc<PoolSet<String>>(), std::move(declared));
        // Every name is checked before one is declared: a script that cannot declare all of its names declares none.
        for (const Id v : lexical)
            emit(Op::CheckGlobal, atom(v), 0);
        for (const Id v : vars)
            emit(Op::CheckGlobal, atom(v), 1);
        for (const ecmascript::NodePtr& s : program.list) {
            if (s->kind == NK::FunctionDecl)
                emit(Op::CheckGlobal, atom(s->text), 2);
        }
        for (const Id v : lexical)
            emit(Op::DeclLexical, atom(v));
        for (const Id v : vars)
            emit(Op::DeclGlobal, atom(v));
        for (const ecmascript::NodePtr& s : program.list) {
            if (s->kind == NK::FunctionDecl)
                emit(Op::DeclGlobal, atom(s->text));
        }
        hoistFunctions(program.list);
        statements(program.list);
        emit(Op::Ret, top.resultReg);
        popScope();
        endCode(top);
    } catch (...) {
        fn_ = nullptr;
        vm_.releaseCode(block);
        throw;
    }
    fn_ = nullptr;
    return block;
}

}  // namespace

CodeBlock* compileEval(VM& vm, const ecmascript::Node& program, std::string_view file, std::shared_ptr<const std::string_view> source,
                       const Vec<String>& names, bool strict, std::uint8_t home, const Vec<std::uint16_t>& depths,
                       const Vec<String>& params, const Vec<std::uint8_t>& flags, bool lazy,
                       const Vec<EvalMapped>& mapped, std::shared_ptr<ecmascript::ProgramFunctions> functions)
{
    Compiler compiler(vm, file, std::move(source), lazy, false, false, std::move(functions));
    return compiler.evalProgram(program, Ids(names.begin(), names.end()), strict, home, depths, Ids(params.begin(), params.end()), flags, mapped);
}

CodeBlock* compileProgram(VM& vm, const ecmascript::Node& program, std::string_view file, std::shared_ptr<const std::string_view> source, bool lazy,
                          bool typescript, bool hostScope, std::shared_ptr<ecmascript::ProgramFunctions> functions)
{
    Compiler compiler(vm, file, std::move(source), lazy, typescript, hostScope, std::move(functions));
    return compiler.program(program);
}

FunctionNotes::FunctionNotes(std::string_view source, std::size_t from)
{
    if (source.size() >= skimProgramBytes(from))
        functions_ = programFunctions();
}

void FunctionNotes::watch(ecmascript::Parser& parser)
{
    if (!functions_)
        return;
    parser.skim(*functions_);
    if (parser.sourceBytes() >= lazyProgramBytes())
        parser.useSink(this);
}

const ecmascript::FunctionSummary* FunctionNotes::functionRead(const Node& n)
{
    if (n.srcEnd < n.srcStart + functions_->least || n.evalInside || n.text == u"yield" || n.text == u"await")
        return nullptr;  // (a name that some code around it cannot have is checked where the parser reads it)
    const bool arrow = n.kind == NK::ArrowExpr;
    CaptureCache cache(functions_->names);
    Names names;
    FunctionNames stores;
    capturedWalk(n, names, true, arrow, cache, true, &stores);
    Ids own;
    if (!declaredByFunction(n, own))
        own.clear();
    cache.unique(names, own);
    if (!mayWait(n, names, functions_->least) || (arrow && std::any_of(names.begin(), names.end(), [](const Name* m) { return m->text == u"arguments"; })))
        return nullptr;
    if (stores.any)
        return nullptr;
    ecmascript::FunctionSummary s;
    cache.unique(stores.stored, {});
    s.stored = std::move(stores.stored);
    s.names = &functions_->names;
    s.start = n.srcStart;
    s.size = n.srcEnd - n.srcStart;
    s.lines = n.nameCol;
    s.name = n.text.name();
    s.isArrow = arrow;
    s.isDeclaration = !arrow && !n.namedExpr && !n.text.empty();
    s.namedExpr = n.namedExpr;
    s.isAsync = n.isAsync;
    s.isGenerator = n.isGenerator;
    s.strict = hasUseStrict(*n.d);
    std::tie(s.nparams, s.length) = parametersOf(n);
    s.mentioned.assign(names.begin(), names.end());
    return &(functions_->functions[n.srcStart] = std::move(s));
}

void compileLazy(VM& vm, CodeBlock* stub, bool lazy)
{
    const ContextImpl::Staying staying(vm.ctx);
    const bool typescript = stub->lazy->typescript;
    if (!stub->lazy->functions)
        stub->lazy->functions = programFunctions();
    const std::shared_ptr<ecmascript::ProgramFunctions> functions = stub->lazy->functions;
    ecmascript::TreeMemory memory(&functions->names);
    memory.large(stub->srcEnd - stub->srcStart >= kLargeSourceBytes);
    ecmascript::Parser parser(*stub->source, toUtf8(*stub->file), typescript);
    if (!typescript)
        parser.useNumberRuns();
    const std::uint32_t line = stub->lazy->line;
    std::size_t lineStart = std::size_t(-1);
    for (const VM::LazyLine& hint : vm.lazyLines)
        if (hint.line == line && hint.source.lock() == stub->source) {
            lineStart = hint.start;
            break;
        }
    FunctionNotes notes(functions);
    if (lazy && !typescript) {
        parser.useKnown(functions.get());
        parser.useSink(&notes);
    }
    ecmascript::NodePtr node = stub->lazy->isMethod ? parser.parseMethodAt(stub->srcStart, line, lineStart)
                               : stub->lazy->isArrow ? parser.parseArrowAt(stub->srcStart, line, lineStart)
                                                     : parser.parseFunctionAt(stub->srcStart, line, stub->lazy->isDeclaration, lineStart);
    // A line the lexer had to look back for, and long enough that the look cost something: keep where it starts.
    if (lineStart == std::size_t(-1) && parser.seekLineStart() != std::size_t(-1) &&
        stub->srcStart - parser.seekLineStart() >= 4096) {
        VM::LazyLine& hint = vm.lazyLines[vm.lazyLineNext++ % 8];
        hint.source = stub->source;
        hint.line = line;
        hint.start = parser.seekLineStart();
    }
#if SCRIPT_LANG_TYPESCRIPT
    if (typescript) {
        // As the whole program was: its types erased, through a program that holds just this function.
        ecmascript::NodePtr holder = ecmascript::makeNode(NK::Program, node->line);
        ecmascript::NodePtr st = ecmascript::makeNode(NK::ExprStatement, node->line);
        st->a = std::move(node);
        holder->list.push_back(std::move(st));
        ecmascript::erase(*holder);
        node = std::move(holder->list[0]->a);
    }
#endif
    Compiler compiler(vm, toUtf8(*stub->file), stub->source, lazy, typescript, false, functions);
    compiler.resume(*node, stub);
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
    if (std::getenv("SCRIPT_VM_DUMP")) {
        std::fprintf(stderr, "lazy compiled (upvals %zu):\n", stub->upvals.size());
        std::fputs(dump(*stub).c_str(), stderr);
    }
#endif
}

CodeBlock* lazyBuiltin(VM& vm, std::string_view text, std::shared_ptr<const String> file, std::string_view name,
                       std::uint32_t length, std::uint16_t nparams, const Vec<String>& upvalNames)
{
    Key nameKey = vm.internKey(name);
    CodeBlock* block = vm.newCodeBlock(nameKey, length, false);
    detail::decRef(nameKey);  // `newCodeBlock` took its own count
    block->flags |= CodeBlock::kLazy | CodeBlock::kBuiltin | CodeBlock::kStrict;
    block->file = std::move(file);
    block->source = std::allocate_shared<const std::string_view>(PoolAlloc<std::string_view>(), text);
    block->srcStart = 0;
    block->srcEnd = std::uint32_t(text.size());
    block->nparams = nparams;
    // Baseline code at the first call: these are loops the whole program shares, and the native methods they stand in
    // for had no time in the interpreter.
    block->hotness = 0x40000000u;
    auto info = std::make_unique<LazyInfo>();
    for (std::size_t i = 0; i < upvalNames.size(); ++i) {
        block->upvals.push_back(UpvalDesc{std::uint16_t(i), true});
        info->upvalNames.push_back(upvalNames[i]);
        info->upvalBits.push_back(1);
    }
    info->line = 1;
    info->strictOuter = true;
    block->lazy = info.release();
    return block;
}

}  // namespace vm
}  // namespace internal
}  // namespace script
