// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Lua lowering: the Lua syntax tree of parser.hpp in, the engine's ECMAScript syntax tree out.
//
// The shapes it writes:
//   a chunk               (function main chunk(... va) { ... })()
//   local x = e           let x = e
//   t.name                (t1 = t) != null && (t2 = t1.name) !== undefined ? t2 : __lua.index(t1, "name")
//   t[k], t.k = v         __lua.index(t, k), __lua.setfield(t, "k", v)
//   f(a, g())             (typeof f === "function" ? f : __lua.callable(f, "global 'f'"))(a, ...__lua.mv(g()))
//   o:m(a)                (t1 = o, __lua.method(t1, "m"))(t1, a)
//   x = f()               x = __lua.first(f())   (several results travel as a `Multi`, an array)
//   a + b, a .. b, a < b  __lua.add(a, b), __lua.concat(a, b), __lua.lt(a, b)
//   if x then             if (x != null && x !== false)
//   x == nil              x == null
//   goto continue         a labelled block left with `break`, or a labelled loop entered again with `continue`
#include <cmath>

#include "script/error.hpp"
#include "script/internal/lua/parser.hpp"

namespace script {
namespace internal {
namespace lua {

namespace {

using ecmascript::NK;
using ecmascript::Node;
using ecmascript::NodePtr;
using ecmascript::VarKind;
using JTok = ecmascript::Tok;

/// Property names a string, a number, a boolean, a function or a plain object answers on its own: a read of one is
/// never compiled to the plain property read (it would find the JavaScript method), but goes through `__lua.index`.
const char* const kUnsafeFields[] = {
    "length", "constructor", "toString", "valueOf", "toLocaleString", "at", "charAt", "charCodeAt",
    "codePointAt", "concat", "endsWith", "includes", "indexOf", "lastIndexOf", "localeCompare", "match",
    "matchAll", "normalize", "padEnd", "padStart", "repeat", "replace", "replaceAll", "search", "slice",
    "split", "startsWith", "substring", "substr", "toLowerCase", "toUpperCase", "toLocaleLowerCase",
    "toLocaleUpperCase", "trim", "trimStart", "trimEnd", "trimLeft", "trimRight", "anchor", "big", "blink",
    "bold", "fixed", "fontcolor", "fontsize", "italics", "link", "small", "strike", "sub", "sup",
    "isWellFormed", "toWellFormed", "toFixed", "toExponential", "toPrecision", "apply", "bind", "call", "name",
    "arguments", "caller", "hasOwnProperty", "isPrototypeOf", "propertyIsEnumerable", "__proto__",
    "__defineGetter__", "__defineSetter__", "__lookupGetter__", "__lookupSetter__", nullptr,
};

/// A string key that is stored as a property of its own: not an array index (those are the sequence part's) and not
/// one of the names above.
bool plainField(const String& key)
{
    if (key.empty())
        return false;
    bool digits = true;
    for (Char c : key)
        digits = digits && c >= u'0' && c <= u'9';
    if (digits)
        return false;
    for (const char* const* n = kUnsafeFields; *n; ++n) {
        if (key == ascii(*n))
            return false;
    }
    return true;
}

bool isMulti(const Expr& e) noexcept
{
    return e.kind == EK::Call || e.kind == EK::Method || e.kind == EK::Vararg;
}

bool isLiteral(const Expr& e) noexcept
{
    switch (e.kind) {
        case EK::Nil:
        case EK::True:
        case EK::False:
        case EK::Number:
        case EK::String: return true;
        default: return false;
    }
}

bool boolish(const Expr& e) noexcept
{
    switch (e.kind) {
        case EK::True:
        case EK::False: return true;
        case EK::Unary: return e.op == Op::Not;
        case EK::Binary:
            switch (e.op) {
                case Op::Eq:
                case Op::Ne:
                case Op::Lt:
                case Op::Le:
                case Op::Gt:
                case Op::Ge: return true;
                case Op::And:
                case Op::Or: return boolish(*e.a) && boolish(*e.b);
                default: return false;
            }
        default: return false;
    }
}

bool containsGoto(const Block& block, const String& label);

bool containsGoto(const Stat& s, const String& label)
{
    switch (s.kind) {
        case SK::Goto: return s.label == label;
        case SK::Do:
        case SK::While:
        case SK::Repeat:
        case SK::NumFor:
        case SK::GenFor: return containsGoto(s.body, label);
        case SK::If: {
            if (containsGoto(s.body, label) || containsGoto(s.orElse, label))
                return true;
            for (const auto& e : s.elseIfs) {
                if (containsGoto(e.second, label))
                    return true;
            }
            return false;
        }
        default: return false;
    }
}

bool containsGoto(const Block& block, const String& label)
{
    for (const StatPtr& s : block) {
        if (containsGoto(*s, label))
            return true;
    }
    return false;
}

class Lowerer
{
public:
    explicit Lowerer(std::string name) : name_(std::move(name)) {}

    NodePtr program(Chunk& chunk)
    {
        NodePtr main = function(*chunk.main);
        NodePtr program = make(NK::Program, 1);
        program->list.push_back(exprStatement(call(std::move(main), {}, 1)));
        return program;
    }

private:
    struct LoopEntry
    {
        bool synthetic = false;
        String label;
        bool used = false;
    };
    struct LabelEntry
    {
        String name;
        String js;
        bool isContinue = false;
    };
    struct Fn
    {
        std::vector<String> temps;
        std::vector<bool> busy;
        std::vector<LoopEntry> loops;
        std::vector<LabelEntry> labels;
    };
    std::vector<Fn> fns_;
    int tempCounter_ = 0;
    int labelCounter_ = 0;
    std::string name_;

    /// A temporary of the function being lowered, free again when this goes out of scope.
    class Temp
    {
    public:
        explicit Temp(Lowerer& l) : owner_(l), fn_(l.fns_.size() - 1)
        {
            Fn& f = l.fns_[fn_];
            for (index_ = 0; index_ < f.busy.size() && f.busy[index_]; ++index_) {
            }
            if (index_ == f.busy.size()) {
                f.temps.push_back(ascii(" t" + std::to_string(++l.tempCounter_)));
                f.busy.push_back(false);
            }
            f.busy[index_] = true;
        }
        ~Temp() { owner_.fns_[fn_].busy[index_] = false; }
        Temp(const Temp&) = delete;
        Temp& operator=(const Temp&) = delete;
        NodePtr id(std::uint32_t at) const { return ident(owner_.fns_[fn_].temps[index_], at); }

    private:
        Lowerer& owner_;
        std::size_t fn_;
        std::size_t index_ = 0;
    };

    [[noreturn]] void fail(std::uint32_t line, const std::string& message) const
    {
        Lexer::fail(name_, line, message);
    }

    // ------------------------------------------------------------ nodes ---

    static NodePtr make(NK kind, std::uint32_t at) { return ecmascript::makeNode(kind, at); }
    static NodePtr ident(StringView name, std::uint32_t at)
    {
        NodePtr n = make(NK::Identifier, at);
        n->text = String(name);
        return n;
    }
    static NodePtr member(NodePtr object, StringView name, std::uint32_t at)
    {
        NodePtr n = make(NK::Member, at);
        n->a = std::move(object);
        n->text = String(name);
        return n;
    }
    static NodePtr element(NodePtr object, NodePtr key, std::uint32_t at)
    {
        NodePtr n = make(NK::Member, at);
        n->a = std::move(object);
        n->b = std::move(key);
        n->computed = true;
        return n;
    }
    static NodePtr call(NodePtr callee, std::vector<NodePtr> args, std::uint32_t at)
    {
        NodePtr n = make(NK::Call, at);
        n->a = std::move(callee);
        n->list = std::move(args);
        return n;
    }
    static NodePtr helper(const char* name, std::vector<NodePtr> args, std::uint32_t at)
    {
        return call(member(ident(u"__lua", at), ascii(name), at), std::move(args), at);
    }
    template <class... Args>
    static NodePtr helperOf(const char* name, std::uint32_t at, Args... args)
    {
        std::vector<NodePtr> list;
        (list.push_back(std::move(args)), ...);
        return helper(name, std::move(list), at);
    }
    static NodePtr number(double value, std::uint32_t at)
    {
        NodePtr n = make(NK::NumberLit, at);
        n->number = value;
        return n;
    }
    static NodePtr string(const String& text, std::uint32_t at)
    {
        NodePtr n = make(NK::StringLit, at);
        n->text = text;
        return n;
    }
    static NodePtr boolean(bool value, std::uint32_t at)
    {
        NodePtr n = make(NK::BoolLit, at);
        n->number = value ? 1 : 0;
        return n;
    }
    static NodePtr nil(std::uint32_t at) { return ident(u"undefined", at); }
    static NodePtr null(std::uint32_t at) { return make(NK::NullLit, at); }
    static NodePtr binary(JTok op, NodePtr a, NodePtr b, std::uint32_t at)
    {
        NodePtr n = make(NK::Binary, at);
        n->op = op;
        n->a = std::move(a);
        n->b = std::move(b);
        return n;
    }
    static NodePtr logical(JTok op, NodePtr a, NodePtr b, std::uint32_t at)
    {
        NodePtr n = make(NK::Logical, at);
        n->op = op;
        n->a = std::move(a);
        n->b = std::move(b);
        return n;
    }
    static NodePtr unary(JTok op, NodePtr a, std::uint32_t at)
    {
        NodePtr n = make(NK::Unary, at);
        n->op = op;
        n->a = std::move(a);
        return n;
    }
    static NodePtr assign(NodePtr target, NodePtr value, std::uint32_t at)
    {
        NodePtr n = make(NK::Assign, at);
        n->op = JTok::Assign;
        n->a = std::move(target);
        n->b = std::move(value);
        return n;
    }
    static NodePtr conditional(NodePtr test, NodePtr then, NodePtr otherwise, std::uint32_t at)
    {
        NodePtr n = make(NK::Conditional, at);
        n->a = std::move(test);
        n->b = std::move(then);
        n->c = std::move(otherwise);
        return n;
    }
    static NodePtr sequence(std::vector<NodePtr> list, std::uint32_t at)
    {
        NodePtr n = make(NK::Sequence, at);
        n->list = std::move(list);
        return n;
    }
    static NodePtr spread(NodePtr argument, std::uint32_t at)
    {
        NodePtr n = make(NK::Spread, at);
        n->a = std::move(argument);
        return n;
    }
    static NodePtr exprStatement(NodePtr e)
    {
        NodePtr n = make(NK::ExprStatement, e->line);
        n->a = std::move(e);
        return n;
    }
    static NodePtr blockOf(std::vector<NodePtr> statements, std::uint32_t at)
    {
        NodePtr n = make(NK::Block, at);
        n->list = std::move(statements);
        return n;
    }
    static NodePtr letOne(const String& name, NodePtr init, std::uint32_t at)
    {
        NodePtr decl = make(NK::VarDecl, at);
        decl->varKind = VarKind::Let;
        NodePtr d = make(NK::Declarator, at);
        d->a = ident(name, at);
        d->b = std::move(init);
        decl->list.push_back(std::move(d));
        return decl;
    }
    static NodePtr breakTo(const String& label, std::uint32_t at)
    {
        NodePtr n = make(NK::BreakStmt, at);
        n->text = label;
        return n;
    }
    static NodePtr labeled(const String& label, NodePtr body, std::uint32_t at)
    {
        NodePtr n = make(NK::Labeled, at);
        n->text = label;
        n->d = std::move(body);
        return n;
    }
    /// `x != null && x !== false`: Lua truth, for an operand that may be read twice.
    static NodePtr truthOf(NodePtr first, NodePtr second, std::uint32_t at)
    {
        return logical(JTok::AndAnd, binary(JTok::NotEq, std::move(first), null(at), at),
                       binary(JTok::NotEqEq, std::move(second), boolean(false, at), at), at);
    }
    String newLabel() { return ascii(" L" + std::to_string(++labelCounter_)); }
    static NodePtr vararg(std::uint32_t at) { return ident(u" va", at); }

    // ------------------------------------------------------ expressions ---

    /// A call of a `local function` that is never assigned and gives one result at most: no unpacking, no check.
    static bool knownFunction(const Expr& callee) noexcept
    {
        return callee.kind == EK::Local && callee.local->function && !callee.local->assigned;
    }
    static bool knownSingle(const Expr& e) noexcept
    {
        return e.kind == EK::Call && knownFunction(*e.a) && e.a->local->function->singleResult;
    }

    /// One value.
    NodePtr expr(Expr& e)
    {
        const std::uint32_t at = e.line;
        switch (e.kind) {
            case EK::Nil: return nil(at);
            case EK::True: return boolean(true, at);
            case EK::False: return boolean(false, at);
            case EK::Number: return number(e.number, at);
            case EK::String: return string(e.text, at);
            case EK::Vararg: return element(vararg(at), number(0, at), at);
            case EK::Function: return function(*e.function);
            case EK::Table: return table(e);
            case EK::Local: return ident(e.local->js, at);
            case EK::Global: return member(ident(u"__luaG", at), e.text, at);
            case EK::Index: return index(e);
            case EK::Call:
            case EK::Method: {
                if (knownSingle(e))
                    return callRaw(e);
                return helperOf("first", at, callRaw(e));
            }
            case EK::Paren: return expr(*e.a);
            case EK::Binary: return binaryExpr(e);
            case EK::Unary: return unaryExpr(e);
        }
        return nil(at);
    }

    /// Every value of a call or of `...`, as something to spread.
    NodePtr values(Expr& e)
    {
        if (e.kind == EK::Vararg)
            return vararg(e.line);
        return helperOf("mv", e.line, callRaw(e));
    }

    std::vector<NodePtr> arguments(std::vector<ExprPtr>& list)
    {
        std::vector<NodePtr> out;
        for (std::size_t i = 0; i < list.size(); ++i) {
            Expr& e = *list[i];
            if (i + 1 == list.size() && isMulti(e) && !knownSingle(e))
                out.push_back(spread(values(e), e.line));
            else
                out.push_back(expr(e));
        }
        return out;
    }

    static String describe(const Expr& callee)
    {
        switch (callee.kind) {
            case EK::Global: return ascii("global '") + callee.text + ascii("'");
            case EK::Local: return ascii("local '") + callee.local->name + ascii("'");
            case EK::Index:
                if (callee.b->kind == EK::String)
                    return ascii("field '") + callee.b->text + ascii("'");
                return String();
            case EK::Method: return ascii("method '") + callee.text + ascii("'");
            default: return String();
        }
    }

    /// A call as JavaScript calls it: its value is one result, or a `Multi` of several.
    NodePtr callRaw(Expr& e)
    {
        const std::uint32_t at = e.line;
        if (e.kind == EK::Method) {
            NodePtr object = expr(*e.a);
            std::vector<NodePtr> rest = arguments(e.list);
            Temp self(*this);
            std::vector<NodePtr> seq;
            seq.push_back(assign(self.id(at), std::move(object), at));
            seq.push_back(helperOf("method", at, self.id(at), string(e.text, at)));
            std::vector<NodePtr> args;
            args.push_back(self.id(at));
            for (NodePtr& a : rest)
                args.push_back(std::move(a));
            return call(sequence(std::move(seq), at), std::move(args), at);
        }
        Expr& callee = *e.a;
        if (knownFunction(callee))
            return call(ident(callee.local->js, at), arguments(e.list), at);
        const String what = describe(callee);
        if (callee.kind == EK::Local || callee.kind == EK::Global) {
            // Read twice: a name has no side effect.
            NodePtr test = binary(JTok::EqEqEq, unary(JTok::TypeOf, expr(callee), at), string(u"function", at), at);
            NodePtr f = conditional(std::move(test), expr(callee),
                                    helperOf("callable", at, expr(callee), string(what, at)), at);
            std::vector<NodePtr> args = arguments(e.list);
            return call(std::move(f), std::move(args), at);
        }
        NodePtr fn = expr(callee);
        std::vector<NodePtr> args = arguments(e.list);
        Temp t(*this);
        NodePtr test = binary(JTok::EqEqEq, unary(JTok::TypeOf, t.id(at), at), string(u"function", at), at);
        std::vector<NodePtr> seq;
        seq.push_back(assign(t.id(at), std::move(fn), at));
        seq.push_back(conditional(std::move(test), t.id(at), helperOf("callable", at, t.id(at), string(what, at)), at));
        return call(sequence(std::move(seq), at), std::move(args), at);
    }

    NodePtr index(Expr& e)
    {
        const std::uint32_t at = e.line;
        if (e.b->kind == EK::String && plainField(e.b->text)) {
            // (t = a) != null && (v = t.k) !== undefined ? v : __lua.index(t, "k")
            NodePtr object = expr(*e.a);
            Temp t(*this);
            Temp v(*this);
            NodePtr test = logical(
                JTok::AndAnd, binary(JTok::NotEq, assign(t.id(at), std::move(object), at), null(at), at),
                binary(JTok::NotEqEq, assign(v.id(at), member(t.id(at), e.b->text, at), at), nil(at), at), at);
            return conditional(std::move(test), v.id(at), helperOf("index", at, t.id(at), string(e.b->text, at)), at);
        }
        NodePtr object = expr(*e.a);
        NodePtr key = expr(*e.b);
        return helperOf("index", at, std::move(object), std::move(key));
    }

    NodePtr shortCircuit(Expr& e)
    {
        const std::uint32_t at = e.line;
        const bool isOr = e.op == Op::Or;
        if (boolish(*e.a))
            return logical(isOr ? JTok::OrOr : JTok::AndAnd, expr(*e.a), expr(*e.b), at);
        NodePtr right = expr(*e.b);
        if (e.a->kind == EK::Local) {
            NodePtr test = truthOf(expr(*e.a), expr(*e.a), at);
            return isOr ? conditional(std::move(test), expr(*e.a), std::move(right), at)
                        : conditional(std::move(test), std::move(right), expr(*e.a), at);
        }
        NodePtr left = expr(*e.a);
        Temp t(*this);
        NodePtr test = truthOf(assign(t.id(at), std::move(left), at), t.id(at), at);
        return isOr ? conditional(std::move(test), t.id(at), std::move(right), at)
                    : conditional(std::move(test), std::move(right), t.id(at), at);
    }

    NodePtr binaryExpr(Expr& e)
    {
        const std::uint32_t at = e.line;
        switch (e.op) {
            case Op::And:
            case Op::Or: return shortCircuit(e);
            case Op::Eq:
            case Op::Ne: {
                const bool eq = e.op == Op::Eq;
                if (e.a->kind == EK::Nil || e.b->kind == EK::Nil)
                    return binary(eq ? JTok::EqEq : JTok::NotEq, expr(*e.a), expr(*e.b), at);
                if (isLiteral(*e.a) || isLiteral(*e.b))
                    return binary(eq ? JTok::EqEqEq : JTok::NotEqEq, expr(*e.a), expr(*e.b), at);
                NodePtr test = helperOf("eq", at, expr(*e.a), expr(*e.b));
                return eq ? std::move(test) : unary(JTok::Bang, std::move(test), at);
            }
            case Op::Lt:
            case Op::Le:
            case Op::Gt:
            case Op::Ge: {
                const char* name = e.op == Op::Lt ? "lt" : e.op == Op::Le ? "le" : e.op == Op::Gt ? "gt" : "ge";
                // A number literal against a local: typeof x === "number" ? x < 5 : __lua.lt(x, 5), so a string
                // or a table still meets Lua's rules.
                const bool aLiteral = e.a->kind == EK::Number, bLiteral = e.b->kind == EK::Number;
                if ((aLiteral || bLiteral) && (aLiteral ? e.b : e.a)->kind == EK::Local) {
                    const JTok op = e.op == Op::Lt   ? JTok::Lt
                                    : e.op == Op::Le ? JTok::Le
                                    : e.op == Op::Gt ? JTok::Gt
                                                     : JTok::Ge;
                    Expr& other = aLiteral ? *e.b : *e.a;
                    NodePtr test = binary(JTok::EqEqEq, unary(JTok::TypeOf, expr(other), at), string(u"number", at), at);
                    return conditional(std::move(test), binary(op, expr(*e.a), expr(*e.b), at),
                                       helperOf(name, at, expr(*e.a), expr(*e.b)), at);
                }
                if (aLiteral && bLiteral)
                    return binary(e.op == Op::Lt ? JTok::Lt : e.op == Op::Le ? JTok::Le : e.op == Op::Gt ? JTok::Gt : JTok::Ge,
                                  expr(*e.a), expr(*e.b), at);
                return helperOf(name, at, expr(*e.a), expr(*e.b));
            }
            default: break;
        }
        if (e.a->kind == EK::Number && e.b->kind == EK::Number) {
            const double x = e.a->number, y = e.b->number;
            switch (e.op) {
                case Op::Add: return number(x + y, at);
                case Op::Sub: return number(x - y, at);
                case Op::Mul: return number(x * y, at);
                case Op::Div: return number(x / y, at);
                case Op::Pow: return number(std::pow(x, y), at);
                default: break;
            }
        }
        const char* name = nullptr;
        switch (e.op) {
            case Op::Add: name = "add"; break;
            case Op::Sub: name = "sub"; break;
            case Op::Mul: name = "mul"; break;
            case Op::Div: name = "div"; break;
            case Op::IDiv: name = "idiv"; break;
            case Op::Mod: name = "mod"; break;
            case Op::Pow: name = "pow"; break;
            case Op::Concat: name = "concat"; break;
            case Op::BAnd: name = "band"; break;
            case Op::BOr: name = "bor"; break;
            case Op::BXor: name = "bxor"; break;
            case Op::Shl: name = "shl"; break;
            case Op::Shr: name = "shr"; break;
            default: name = "add"; break;
        }
        return helperOf(name, at, expr(*e.a), expr(*e.b));
    }

    NodePtr unaryExpr(Expr& e)
    {
        const std::uint32_t at = e.line;
        switch (e.op) {
            case Op::Not: return unary(JTok::Bang, truth(*e.a), at);
            case Op::Neg: return helperOf("neg", at, expr(*e.a));
            case Op::Len: return helperOf("len", at, expr(*e.a));
            case Op::BNot: return helperOf("bnot", at, expr(*e.a));
            default: return expr(*e.a);
        }
    }

    /// A JavaScript boolean: Lua truth of `e`.
    NodePtr truth(Expr& e)
    {
        const std::uint32_t at = e.line;
        if (boolish(e))
            return expr(e);
        switch (e.kind) {
            case EK::Nil: return boolean(false, at);
            case EK::Number:
            case EK::String:
            case EK::Function: return boolean(true, at);
            case EK::Local: return truthOf(expr(e), expr(e), at);
            default: break;
        }
        NodePtr value = expr(e);
        Temp t(*this);
        return truthOf(assign(t.id(at), std::move(value), at), t.id(at), at);
    }

    NodePtr table(Expr& e)
    {
        const std::uint32_t at = e.line;
        std::vector<NodePtr> items;
        bool keyed = false;
        for (std::size_t i = 0; i < e.fields.size(); ++i) {
            Field& f = e.fields[i];
            if (f.key) {
                keyed = true;
                continue;
            }
            if (i + 1 == e.fields.size() && isMulti(*f.value) && !knownSingle(*f.value))
                items.push_back(spread(values(*f.value), f.value->line));
            else
                items.push_back(expr(*f.value));
        }
        NodePtr list = make(NK::ArrayLit, at);
        list->list = std::move(items);
        NodePtr made = helperOf("T", at, std::move(list));
        if (!keyed)
            return made;
        Temp t(*this);
        std::vector<NodePtr> seq;
        seq.push_back(assign(t.id(at), std::move(made), at));
        for (Field& f : e.fields) {
            if (!f.key)
                continue;
            const std::uint32_t fat = f.value->line;
            if (f.key->kind == EK::String && plainField(f.key->text) && f.value->kind != EK::Nil) {
                seq.push_back(assign(member(t.id(fat), f.key->text, fat), expr(*f.value), fat));
            } else {
                NodePtr key = expr(*f.key);
                seq.push_back(helperOf("rawset", fat, t.id(fat), std::move(key), expr(*f.value)));
            }
        }
        seq.push_back(t.id(at));
        return sequence(std::move(seq), at);
    }

    NodePtr function(Function& f)
    {
        fns_.emplace_back();
        NodePtr fn = make(NK::FunctionExpr, f.line);
        fn->text = f.name;
        for (Local* p : f.params)
            fn->list.push_back(ident(p->js, f.line));
        if (f.vararg) {
            NodePtr rest = make(NK::RestElement, f.line);
            rest->a = vararg(f.line);
            fn->list.push_back(std::move(rest));
        }
        std::vector<NodePtr> body;
        lowerRange(f.body, 0, f.body.size(), body);
        Fn& state = fns_.back();
        if (!state.temps.empty()) {
            NodePtr decl = make(NK::VarDecl, f.line);
            decl->varKind = VarKind::Let;
            for (const String& t : state.temps) {
                NodePtr d = make(NK::Declarator, f.line);
                d->a = ident(t, f.line);
                decl->list.push_back(std::move(d));
            }
            body.insert(body.begin(), std::move(decl));
        }
        fn->d = blockOf(std::move(body), f.line);
        fns_.pop_back();
        return fn;
    }

    // ------------------------------------------------------- statements ---

    /// Statements [from, to) of a block, with its labels made into labelled blocks and loops.
    void lowerRange(Block& stats, std::size_t from, std::size_t to, std::vector<NodePtr>& out)
    {
        // The referenced label whose region starts first.
        std::size_t best = to, bestStart = to;
        bool bestBackward = false;
        for (std::size_t i = from; i < to; ++i) {
            if (stats[i]->kind != SK::Label)
                continue;
            const String& name = stats[i]->label;
            std::size_t start = i;
            for (std::size_t k = from; k < i; ++k) {
                if (containsGoto(*stats[k], name)) {
                    start = k;
                    break;
                }
            }
            bool backward = false;
            for (std::size_t k = i + 1; k < to && !backward; ++k)
                backward = containsGoto(*stats[k], name);
            if (start == i && !backward)
                continue;
            if (start < bestStart) {
                best = i;
                bestStart = start;
                bestBackward = backward;
            }
        }
        if (best == to) {
            for (std::size_t i = from; i < to; ++i) {
                Stat& s = *stats[i];
                if (s.kind == SK::Local && closes(s)) {
                    lowerClose(stats, i, to, out);
                    return;
                }
                statement(s, out);
            }
            return;
        }
        lowerRange(stats, from, bestStart, out);
        const Stat& label = *stats[best];
        const std::uint32_t at = label.line;
        if (bestStart < best) {
            const String js = newLabel();
            fns_.back().labels.push_back(LabelEntry{label.label, js, false});
            std::vector<NodePtr> inner;
            lowerRange(stats, bestStart, best, inner);
            fns_.back().labels.pop_back();
            out.push_back(labeled(js, blockOf(std::move(inner), at), at));
        }
        if (!bestBackward) {
            lowerRange(stats, best + 1, to, out);
            return;
        }
        // ::top:: rest  ->  top: while (true) { rest; break; }, and `goto top` continues it.
        const String js = newLabel();
        fns_.back().labels.push_back(LabelEntry{label.label, js, true});
        fns_.back().loops.push_back(LoopEntry{true, String(), false});
        std::vector<NodePtr> inner;
        lowerRange(stats, best + 1, to, inner);
        inner.push_back(breakTo(String(), at));
        fns_.back().loops.pop_back();
        fns_.back().labels.pop_back();
        NodePtr loop = make(NK::While, at);
        loop->a = boolean(true, at);
        loop->d = blockOf(std::move(inner), at);
        out.push_back(labeled(js, std::move(loop), at));
    }

    static bool closes(const Stat& s)
    {
        for (Local* l : s.locals) {
            if (l->close)
                return true;
        }
        return false;
    }

    /// `local x <close> = v` and the rest of its block: try { rest } finally { __lua.close(x) }.
    void lowerClose(Block& stats, std::size_t i, std::size_t to, std::vector<NodePtr>& out)
    {
        Stat& s = *stats[i];
        statement(s, out);
        Local* closing = nullptr;
        for (Local* l : s.locals) {
            if (l->close)
                closing = l;
        }
        const std::uint32_t at = s.line;
        out.push_back(exprStatement(helperOf("checkclose", at, ident(closing->js, at), string(closing->name, at))));
        std::vector<NodePtr> rest;
        lowerRange(stats, i + 1, to, rest);
        NodePtr n = make(NK::Try, at);
        n->a = blockOf(std::move(rest), at);
        std::vector<NodePtr> fin;
        fin.push_back(exprStatement(helperOf("close", at, ident(closing->js, at))));
        n->d = blockOf(std::move(fin), at);
        out.push_back(std::move(n));
    }

    NodePtr blockNode(Block& stats, std::uint32_t at)
    {
        std::vector<NodePtr> out;
        lowerRange(stats, 0, stats.size(), out);
        return blockOf(std::move(out), at);
    }

    /// A Lua loop: `body` is lowered with the loop on the stack, and the loop is labelled when a `break` inside had to
    /// name it (a `goto` loop stands between).
    template <class Build>
    NodePtr loop(std::uint32_t at, Build build)
    {
        fns_.back().loops.push_back(LoopEntry{});
        NodePtr n = build();
        LoopEntry entry = fns_.back().loops.back();
        fns_.back().loops.pop_back();
        if (entry.used)
            return labeled(entry.label, std::move(n), at);
        return n;
    }

    void statement(Stat& s, std::vector<NodePtr>& out)
    {
        const std::uint32_t at = s.line;
        switch (s.kind) {
            case SK::Local: localStatement(s, out); return;
            case SK::LocalFunction: out.push_back(letOne(s.locals[0]->js, expr(*s.values[0]), at)); return;
            case SK::Assign: assignStatement(s, out); return;
            case SK::Call: out.push_back(exprStatement(callRaw(*s.values[0]))); return;
            case SK::Do: out.push_back(blockNode(s.body, at)); return;
            case SK::While:
                out.push_back(loop(at, [&] {
                    NodePtr n = make(NK::While, at);
                    n->a = truth(*s.cond);
                    n->d = blockNode(s.body, at);
                    return n;
                }));
                return;
            case SK::Repeat:
                out.push_back(loop(at, [&] {
                    // while (true) { body; if (cond) break; }: the condition sees the body's locals.
                    std::vector<NodePtr> body;
                    lowerRange(s.body, 0, s.body.size(), body);
                    NodePtr stop = make(NK::If, s.cond->line);
                    stop->a = truth(*s.cond);
                    stop->b = breakTo(String(), s.cond->line);
                    body.push_back(std::move(stop));
                    NodePtr n = make(NK::While, at);
                    n->a = boolean(true, at);
                    n->d = blockOf(std::move(body), at);
                    return n;
                }));
                return;
            case SK::If: out.push_back(ifStatement(s)); return;
            case SK::NumFor: out.push_back(numericFor(s)); return;
            case SK::GenFor: out.push_back(genericFor(s)); return;
            case SK::Return: out.push_back(returnStatement(s)); return;
            case SK::Break: {
                std::vector<LoopEntry>& loops = fns_.back().loops;
                std::size_t k = loops.size();
                while (k > 0 && loops[k - 1].synthetic)
                    --k;
                if (k == 0)
                    fail(at, "break outside a loop");
                if (k == loops.size()) {
                    out.push_back(breakTo(String(), at));
                    return;
                }
                LoopEntry& target = loops[k - 1];
                if (target.label.empty())
                    target.label = newLabel();
                target.used = true;
                out.push_back(breakTo(target.label, at));
                return;
            }
            case SK::Goto: {
                const std::vector<LabelEntry>& labels = fns_.back().labels;
                for (auto it = labels.rbegin(); it != labels.rend(); ++it) {
                    if (it->name != s.label)
                        continue;
                    NodePtr n = make(it->isContinue ? NK::ContinueStmt : NK::BreakStmt, at);
                    n->text = it->js;
                    out.push_back(std::move(n));
                    return;
                }
                fail(at, "no visible label '" + toUtf8(s.label) + "' for goto");
            }
            case SK::Label: return;
        }
    }

    void localStatement(Stat& s, std::vector<NodePtr>& out)
    {
        const std::uint32_t at = s.line;
        const std::size_t n = s.locals.size(), m = s.values.size();
        NodePtr decl = make(NK::VarDecl, at);
        decl->varKind = VarKind::Let;
        auto declare = [&](Local* local, NodePtr init) {
            NodePtr d = make(NK::Declarator, at);
            d->a = ident(local->js, at);
            d->b = std::move(init);
            decl->list.push_back(std::move(d));
        };
        if (m == 0 || m >= n || !isMulti(*s.values[m - 1]) || knownSingle(*s.values[m - 1])) {
            for (std::size_t i = 0; i < n; ++i)
                declare(s.locals[i], i < m ? expr(*s.values[i]) : nullptr);
            out.push_back(std::move(decl));
            for (std::size_t i = n; i < m; ++i)
                out.push_back(exprStatement(isMulti(*s.values[i]) && s.values[i]->kind != EK::Vararg
                                                ? callRaw(*s.values[i])
                                                : expr(*s.values[i])));
            return;
        }
        for (std::size_t i = 0; i + 1 < m; ++i)
            declare(s.locals[i], expr(*s.values[i]));
        NodePtr all = values(*s.values[m - 1]);
        Temp t(*this);
        declare(s.locals[m - 1], element(assign(t.id(at), std::move(all), at), number(0, at), at));
        for (std::size_t i = m; i < n; ++i)
            declare(s.locals[i], element(t.id(at), number(double(i - m + 1), at), at));
        out.push_back(std::move(decl));
    }

    NodePtr assignTo(Expr& target, NodePtr value)
    {
        const std::uint32_t at = target.line;
        switch (target.kind) {
            case EK::Local: return assign(ident(target.local->js, at), std::move(value), at);
            case EK::Global: return helperOf("setglobal", at, string(target.text, at), std::move(value));
            default: break;
        }
        NodePtr object = expr(*target.a);
        if (target.b->kind == EK::String && plainField(target.b->text))
            return helperOf("setfield", at, std::move(object), string(target.b->text, at), std::move(value));
        NodePtr key = expr(*target.b);
        return helperOf("settable", at, std::move(object), std::move(key), std::move(value));
    }

    void assignStatement(Stat& s, std::vector<NodePtr>& out)
    {
        const std::uint32_t at = s.line;
        if (s.targets.size() == 1 && s.values.size() == 1) {
            NodePtr value = expr(*s.values[0]);
            out.push_back(exprStatement(assignTo(*s.targets[0], std::move(value))));
            return;
        }
        // Every table and key on the left, then every value, then the stores.
        const std::size_t n = s.targets.size(), m = s.values.size();
        std::vector<std::unique_ptr<Temp>> objects(n), keys(n), held(n);
        for (std::size_t i = 0; i < n; ++i) {
            Expr& t = *s.targets[i];
            if (t.kind != EK::Index)
                continue;
            NodePtr object = expr(*t.a);
            objects[i] = std::make_unique<Temp>(*this);
            out.push_back(exprStatement(assign(objects[i]->id(at), std::move(object), at)));
            if (!(t.b->kind == EK::String || t.b->kind == EK::Number)) {
                NodePtr key = expr(*t.b);
                keys[i] = std::make_unique<Temp>(*this);
                out.push_back(exprStatement(assign(keys[i]->id(at), std::move(key), at)));
            }
        }
        const bool expands = m < n && isMulti(*s.values[m - 1]) && !knownSingle(*s.values[m - 1]);
        std::unique_ptr<Temp> rest;
        for (std::size_t i = 0; i < m; ++i) {
            Expr& v = *s.values[i];
            if (i + 1 == m && expands) {
                NodePtr all = values(v);
                rest = std::make_unique<Temp>(*this);
                out.push_back(exprStatement(assign(rest->id(at), std::move(all), at)));
            } else if (i < n) {
                NodePtr value = expr(v);
                held[i] = std::make_unique<Temp>(*this);
                out.push_back(exprStatement(assign(held[i]->id(at), std::move(value), at)));
            } else {
                out.push_back(exprStatement(isMulti(v) && v.kind != EK::Vararg ? callRaw(v) : expr(v)));
            }
        }
        for (std::size_t i = 0; i < n; ++i) {
            NodePtr value;
            if (held[i])
                value = held[i]->id(at);
            else if (rest)
                value = element(rest->id(at), number(double(i - (m - 1)), at), at);
            else
                value = nil(at);
            Expr& t = *s.targets[i];
            if (t.kind != EK::Index) {
                out.push_back(exprStatement(assignTo(t, std::move(value))));
                continue;
            }
            const std::uint32_t tat = t.line;
            if (t.b->kind == EK::String && plainField(t.b->text))
                out.push_back(exprStatement(helperOf("setfield", tat, objects[i]->id(tat), string(t.b->text, tat), std::move(value))));
            else
                out.push_back(exprStatement(helperOf("settable", tat, objects[i]->id(tat),
                                                     keys[i] ? keys[i]->id(tat) : expr(*t.b), std::move(value))));
        }
    }

    NodePtr ifStatement(Stat& s)
    {
        NodePtr head = make(NK::If, s.line);
        head->a = truth(*s.cond);
        head->b = blockNode(s.body, s.line);
        NodePtr* tail = &head->c;
        for (auto& e : s.elseIfs) {
            NodePtr n = make(NK::If, e.first->line);
            n->a = truth(*e.first);
            n->b = blockNode(e.second, e.first->line);
            *tail = std::move(n);
            tail = &(*tail)->c;
        }
        if (s.hasElse)
            *tail = blockNode(s.orElse, s.line);
        return head;
    }

    NodePtr numericFor(Stat& s)
    {
        const std::uint32_t at = s.line;
        Expr& start = *s.values[0];
        Expr& limit = *s.values[1];
        Expr* step = s.values.size() > 2 ? s.values[2].get() : nullptr;
        auto checked = [&](Expr& e, const char* what) {
            if (e.kind == EK::Number)
                return expr(e);
            return helperOf("fornum", e.line, expr(e), string(ascii(what), e.line));
        };
        const bool stepKnown = !step || step->kind == EK::Number;
        const double stepValue = step ? step->number : 1;
        // The loop's temporaries are taken first: the three expressions are evaluated while they are live.
        Temp counter(*this);
        std::unique_ptr<Temp> bound, stride;
        if (limit.kind != EK::Number)
            bound = std::make_unique<Temp>(*this);
        if (!stepKnown || stepValue == 0)
            stride = std::make_unique<Temp>(*this);
        NodePtr startNode = checked(start, "initial");
        NodePtr limitNode = checked(limit, "limit");
        NodePtr stepNode = step ? checked(*step, "step") : nullptr;
        if (stepKnown && stepValue == 0)
            stepNode = helperOf("fornum", at, number(0, at), string(u"step", at));
        std::vector<NodePtr> init;
        init.push_back(assign(counter.id(at), std::move(startNode), at));
        if (bound)
            init.push_back(assign(bound->id(at), std::move(limitNode), at));
        if (stride)
            init.push_back(assign(stride->id(at), std::move(stepNode), at));
        auto limitRef = [&]() { return bound ? bound->id(at) : number(limit.number, at); };
        NodePtr test;
        if (stepKnown && stepValue != 0) {
            test = binary(stepValue > 0 ? JTok::Le : JTok::Ge, counter.id(at), limitRef(), at);
        } else {
            test = conditional(binary(JTok::Gt, stride->id(at), number(0, at), at),
                               binary(JTok::Le, counter.id(at), limitRef(), at),
                               binary(JTok::Ge, counter.id(at), limitRef(), at), at);
        }
        NodePtr update = make(NK::Assign, at);
        update->op = JTok::PlusAssign;
        update->a = counter.id(at);
        update->b = stride ? stride->id(at) : number(stepValue, at);
        return loop(at, [&] {
            std::vector<NodePtr> body;
            body.push_back(letOne(s.locals[0]->js, counter.id(at), at));
            lowerRange(s.body, 0, s.body.size(), body);
            NodePtr n = make(NK::For, at);
            n->varKind = VarKind::None;
            n->a = exprStatement(sequence(std::move(init), at));
            n->b = std::move(test);
            n->c = std::move(update);
            n->d = blockOf(std::move(body), at);
            return n;
        });
    }

    NodePtr genericFor(Stat& s)
    {
        const std::uint32_t at = s.line;
        // The iterator, its state and the control value: f, s, c = explist.
        NodePtr all;
        if (s.values.size() == 1 && isMulti(*s.values[0])) {
            all = values(*s.values[0]);
        } else {
            NodePtr list = make(NK::ArrayLit, at);
            list->list = arguments(s.values);
            all = std::move(list);
        }
        Temp f(*this), state(*this), control(*this), results(*this);
        std::vector<NodePtr> init;
        init.push_back(assign(f.id(at), std::move(all), at));
        init.push_back(assign(state.id(at), element(f.id(at), number(1, at), at), at));
        init.push_back(assign(control.id(at), element(f.id(at), number(2, at), at), at));
        init.push_back(assign(f.id(at), helperOf("iterator", at, element(f.id(at), number(0, at), at)), at));
        return loop(at, [&] {
            std::vector<NodePtr> body;
            std::vector<NodePtr> args;
            args.push_back(state.id(at));
            args.push_back(control.id(at));
            NodePtr next = call(f.id(at), std::move(args), at);
            const std::size_t count = s.locals.size();
            if (count == 1) {
                body.push_back(letOne(s.locals[0]->js, helperOf("first", at, std::move(next)), at));
            } else {
                body.push_back(exprStatement(assign(results.id(at), helperOf("mv", at, std::move(next)), at)));
                NodePtr decl = make(NK::VarDecl, at);
                decl->varKind = VarKind::Let;
                for (std::size_t i = 0; i < count; ++i) {
                    NodePtr d = make(NK::Declarator, at);
                    d->a = ident(s.locals[i]->js, at);
                    d->b = element(results.id(at), number(double(i), at), at);
                    decl->list.push_back(std::move(d));
                }
                body.push_back(std::move(decl));
            }
            NodePtr stop = make(NK::If, at);
            stop->a = binary(JTok::EqEq, ident(s.locals[0]->js, at), null(at), at);
            stop->b = breakTo(String(), at);
            body.push_back(std::move(stop));
            body.push_back(exprStatement(assign(control.id(at), ident(s.locals[0]->js, at), at)));
            lowerRange(s.body, 0, s.body.size(), body);
            NodePtr n = make(NK::For, at);
            n->varKind = VarKind::None;
            n->a = exprStatement(sequence(std::move(init), at));
            n->d = blockOf(std::move(body), at);
            return n;
        });
    }

    NodePtr returnStatement(Stat& s)
    {
        const std::uint32_t at = s.line;
        NodePtr n = make(NK::ReturnStmt, at);
        const std::size_t m = s.values.size();
        if (m == 0)
            return n;
        if (m == 1) {
            Expr& v = *s.values[0];
            if (v.kind == EK::Call || v.kind == EK::Method)
                n->a = callRaw(v);
            else if (v.kind == EK::Vararg)
                n->a = helperOf("ret", at, vararg(at));
            else
                n->a = expr(v);
            return n;
        }
        NodePtr list = make(NK::ArrayLit, at);
        list->list = arguments(s.values);
        n->a = helperOf("M", at, std::move(list));
        return n;
    }
};

}  // namespace

ecmascript::NodePtr lower(Chunk& chunk, const std::string& name)
{
    Lowerer lowerer(name);
    return lowerer.program(chunk);
}

ecmascript::NodePtr compile(std::string_view source, const std::string& name)
{
    Parser parser(source, name);
    Chunk chunk = parser.parse();
    return lower(chunk, name);
}

}  // namespace lua
}  // namespace internal
}  // namespace script
