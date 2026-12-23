// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Type erasure and the lowering of the three constructs that survive it.

#include <algorithm>
#include <cmath>
#include <map>
#include <utility>

#include "script/internal/common.hpp"
#include "script/internal/ecmascript/erase.hpp"

namespace script {
namespace internal {
namespace ecmascript {

namespace {

NodePtr identifier(const String& name, std::uint32_t line)
{
    NodePtr n = makeNode(NK::Identifier, line);
    n->text = name;
    return n;
}

NodePtr stringLiteral(const String& value, std::uint32_t line)
{
    NodePtr n = makeNode(NK::StringLit, line);
    n->text = value;
    return n;
}

/// `object[key]`, always computed so that a member name the grammar would not
/// accept as an identifier still works.
NodePtr indexOf(NodePtr object, NodePtr key, std::uint32_t line)
{
    NodePtr n = makeNode(NK::Member, line);
    n->computed = true;
    n->a = std::move(object);
    n->b = std::move(key);
    return n;
}

NodePtr assignment(NodePtr target, NodePtr value, std::uint32_t line)
{
    NodePtr n = makeNode(NK::Assign, line);
    n->op = Tok::Assign;
    n->a = std::move(target);
    n->b = std::move(value);
    NodePtr statement = makeNode(NK::ExprStatement, line);
    statement->a = std::move(n);
    return statement;
}

NodePtr declare(const String& name, NodePtr value, VarKind kind, std::uint32_t line)
{
    NodePtr declarator = makeNode(NK::Declarator, line);
    declarator->a = identifier(name, line);
    declarator->b = std::move(value);
    NodePtr n = makeNode(NK::VarDecl, line);
    n->varKind = kind;
    n->list.push_back(std::move(declarator));
    return n;
}

String latin(const char* text) { return String(text, text + std::char_traits<char>::length(text)); }

/// The value of an enum member, when the source says what it is.
struct Constant
{
    enum Kind { None, Number, Text } kind = None;
    double number = 0;
    String text;

    Constant() = default;
    Constant(double n) : kind(std::isfinite(n) ? Number : None), number(n) {}
    Constant(String t) : kind(Text), text(std::move(t)) {}
    String toText() const { return kind == Text ? text : numberToString(number); }
    std::uint32_t bits() const
    {
        const double m = std::fmod(std::trunc(number), 4294967296.0);
        return std::uint32_t(std::int64_t(m));
    }
};

/// The names a binding pattern or a variable statement declares.
void declaredNames(const Node& n, std::vector<String>& out)
{
    switch (n.kind) {
        case NK::Identifier: out.push_back(n.text); return;
        case NK::Declarator: case NK::AssignPattern: case NK::RestElement:
            if (n.a)
                declaredNames(*n.a, out);
            return;
        case NK::Property:
            if (n.b)
                declaredNames(*n.b, out);
            return;
        case NK::VarDecl: case NK::ArrayPattern: case NK::ObjectPattern:
            for (const NodePtr& e : n.list)
                if (e)
                    declaredNames(*e, out);
            return;
        default: return;
    }
}

/// The object that a namespace's body fills: a parameter, whatever the body itself declares.
const char* const kNamespaceObject = "%ns";

NodePtr arrow(NodePtr body, bool isExpression, std::uint32_t line)
{
    NodePtr fn = makeNode(NK::ArrowExpr, line);
    fn->arrowExprBody = isExpression;
    fn->evalInside = 0;
    fn->d = makeNode(NK::Block, line);
    if (isExpression) {
        NodePtr ret = makeNode(NK::ReturnStmt, line);
        ret->a = std::move(body);
        body = std::move(ret);
    }
    fn->d->list.push_back(std::move(body));
    return fn;
}

/// `({}).constructor.defineProperty(%ns, "x", { get: () => x, set: (%v) => { x = %v; }, ... })`: for a variable, which
/// may change after the namespace is made.
NodePtr exportVariable(const String& name, std::uint32_t line)
{
    NodePtr object = makeNode(NK::Member, line);
    object->a = makeNode(NK::ObjectLit, line);
    object->text = latin("constructor");
    NodePtr call = makeNode(NK::Call, line);
    call->a = makeNode(NK::Member, line);
    call->a->a = std::move(object);
    call->a->text = latin("defineProperty");
    call->list.push_back(identifier(latin(kNamespaceObject), line));
    call->list.push_back(stringLiteral(name, line));
    NodePtr descriptor = makeNode(NK::ObjectLit, line);
    const auto add = [&](const char* key, NodePtr value) {
        NodePtr property = makeNode(NK::Property, line);
        property->text = latin(key);
        property->b = std::move(value);
        descriptor->list.push_back(std::move(property));
    };
    const auto yes = [&] {
        NodePtr n = makeNode(NK::BoolLit, line);
        n->number = 1;
        return n;
    };
    add("get", arrow(identifier(name, line), true, line));
    NodePtr set = arrow(assignment(identifier(name, line), identifier(latin("%v"), line), line), false, line);
    set->list.push_back(identifier(latin("%v"), line));
    add("set", std::move(set));
    add("enumerable", yes());
    add("configurable", yes());
    call->list.push_back(std::move(descriptor));
    NodePtr statement = makeNode(NK::ExprStatement, line);
    statement->a = std::move(call);
    return statement;
}

class Eraser
{
public:
    /// `inBlock`: the list is that of a block, not of a function or a program.
    void statements(std::vector<NodePtr>& list, bool inBlock = false);
    void expression(NodePtr& slot);
    void statement(NodePtr& slot);

private:
    /// The members of the enums so far, by the enum's name: a member's value may name them.
    std::map<String, std::map<String, Constant>> enums_;

    Constant evaluate(const Node& n, const std::map<String, Constant>& members) const;
    static void nameMembers(NodePtr& slot, const String& enumName, const std::map<String, Constant>& members);
    void lowerEnum(const Node& n, std::vector<NodePtr>& out);
    void lowerNamespace(Node& n, std::vector<NodePtr>& out);
    void lowerClass(Node& cls);
    void legacyDecorators(Node& cls, const String& name, std::vector<NodePtr>& before, std::vector<NodePtr>& after);
    std::uint32_t keys_ = 0;  ///< how many computed keys of decorated members have a name
    void stripTypes(Node& n);
};

void Eraser::stripTypes(Node& n)
{
    n.type.reset();
    if (n.hasExtra())
        n.writeExtra().typeParams.clear();
}

void Eraser::statements(std::vector<NodePtr>& list, bool inBlock)
{
    std::vector<NodePtr> out;
    out.reserve(list.size());
    // An enum or a namespace goes on with what has its name already: an enum, a namespace, a function or a class.
    std::vector<String> objects;
    const auto object = [&](const Node& n) {
        const bool isThere =
            std::find(objects.begin(), objects.end(), n.text) != objects.end() ||
            std::any_of(out.begin(), out.end(), [&](const NodePtr& s) {
                return (s->kind == NK::FunctionDecl || s->kind == NK::ClassDecl) && s->text == n.text;
            });
        if (isThere)
            return;
        objects.push_back(n.text);
        enums_.erase(n.text);
        out.push_back(declare(n.text, makeNode(NK::ObjectLit, n.line), inBlock ? VarKind::Let : VarKind::Var, n.line));
    };
    for (NodePtr& s : list) {
        if (!s)
            continue;
        switch (s->kind) {
            case NK::TypeAlias:
            case NK::InterfaceDecl:
            case NK::TypeMember: continue;
            case NK::EnumDecl:
                if (!s->declared) {
                    object(*s);
                    lowerEnum(*s, out);
                }
                continue;
            case NK::ModuleDecl:
                if (!s->declared) {
                    object(*s);
                    lowerNamespace(*s, out);
                }
                continue;
            default: break;
        }
        // `declare function f(): void;` and `declare class C {}` describe
        // something the host provides; they emit nothing.
        if (s->declared &&
            (s->kind == NK::FunctionDecl || s->kind == NK::ClassDecl || s->kind == NK::VarDecl))
            continue;
        std::vector<NodePtr> after;
        if (s->kind == NK::ClassDecl)
            legacyDecorators(*s->a, s->text, out, after);
        statement(s);
        if (s)
            out.push_back(std::move(s));
        for (NodePtr& call : after) {
            statement(call);
            out.push_back(std::move(call));
        }
    }
    list = std::move(out);
}

Constant Eraser::evaluate(const Node& n, const std::map<String, Constant>& members) const
{
    const auto valueOf = [](const std::map<String, Constant>& in, const String& name) {
        const auto at = in.find(name);
        return at == in.end() ? Constant() : at->second;
    };
    switch (n.kind) {
        case NK::NumberLit: return Constant(n.number);
        case NK::StringLit: return Constant(n.text);
        case NK::AsExpr: case NK::NonNull: return evaluate(*n.a, members);
        case NK::Identifier: return valueOf(members, n.text);
        case NK::Member: {
            if (!n.a || n.a->kind != NK::Identifier || (n.computed && (!n.b || n.b->kind != NK::StringLit)))
                return Constant();
            const auto owner = enums_.find(n.a->text);
            return owner == enums_.end() ? Constant() : valueOf(owner->second, n.computed ? n.b->text : n.text);
        }
        case NK::TemplateLit: {
            String text = n.extra().strs[0];
            for (std::size_t i = 0; i < n.list.size(); ++i) {
                const Constant part = evaluate(*n.list[i], members);
                if (part.kind == Constant::None)
                    return part;
                text += part.toText();
                text += n.extra().strs[i + 1];
            }
            return Constant(std::move(text));
        }
        case NK::Unary: {
            const Constant a = evaluate(*n.a, members);
            if (a.kind != Constant::Number)
                return Constant();
            return n.op == Tok::Minus   ? Constant(-a.number)
                   : n.op == Tok::Plus  ? a
                   : n.op == Tok::Tilde ? Constant(double(std::int32_t(~a.bits())))
                                        : Constant();
        }
        case NK::Binary: {
            const Constant a = evaluate(*n.a, members), b = evaluate(*n.b, members);
            if (a.kind == Constant::None || b.kind == Constant::None)
                return Constant();
            if (a.kind == Constant::Text || b.kind == Constant::Text)
                return n.op == Tok::Plus ? Constant(a.toText() + b.toText()) : Constant();
            const std::uint32_t x = a.bits(), y = b.bits();
            switch (n.op) {
                case Tok::Plus: return Constant(a.number + b.number);
                case Tok::Minus: return Constant(a.number - b.number);
                case Tok::Star: return Constant(a.number * b.number);
                case Tok::Slash: return Constant(a.number / b.number);
                case Tok::Percent: return Constant(std::fmod(a.number, b.number));
                case Tok::StarStar: return Constant(std::pow(a.number, b.number));
                case Tok::Shl: return Constant(double(std::int32_t(x << (y & 31))));
                case Tok::Shr: return Constant(double(std::int32_t(x) >> (y & 31)));
                case Tok::UShr: return Constant(double(x >> (y & 31)));
                case Tok::Amp: return Constant(double(std::int32_t(x & y)));
                case Tok::Pipe: return Constant(double(std::int32_t(x | y)));
                case Tok::Caret: return Constant(double(std::int32_t(x ^ y)));
                default: return Constant();
            }
        }
        default: return Constant();
    }
}

/// A member's name in the value of another member stands for `Enum.name`.
void Eraser::nameMembers(NodePtr& slot, const String& enumName, const std::map<String, Constant>& members)
{
    if (!slot)
        return;
    if (slot->kind == NK::Identifier && members.count(slot->text)) {
        const std::uint32_t line = slot->line;
        slot = indexOf(identifier(enumName, line), stringLiteral(slot->text, line), line);
        return;
    }
    for (NodePtr* child : {&slot->a, &slot->b, &slot->c, &slot->d})
        nameMembers(*child, enumName, members);
    for (NodePtr& child : slot->list)
        nameMembers(child, enumName, members);
}

void Eraser::lowerEnum(const Node& n, std::vector<NodePtr>& out)
{
    const std::uint32_t line = n.line;
    std::map<String, Constant>& members = enums_[n.text];
    const auto place = [&](const Node& member) {
        return indexOf(identifier(n.text, line), stringLiteral(member.text, line), line);
    };
    Constant before(-1.0);
    for (const NodePtr& member : n.list) {
        Constant constant;
        NodePtr value;
        if (!member->a) {
            constant = before.kind == Constant::Number ? Constant(before.number + 1) : Constant();
            // (After a value that only the program knows, a member without one is an error for the checker.)
            value = makeNode(NK::NumberLit, line);
            value->number = constant.number;
        } else {
            constant = evaluate(*member->a, members);
            value = std::move(member->a);
            nameMembers(value, n.text, members);
            expression(value);
        }
        members[member->text] = constant;
        before = constant;
        out.push_back(assignment(place(*member), std::move(value), line));
        if (constant.kind == Constant::Text)
            continue;
        // `Enum[0] === "Red"`. The reverse mapping reads the value back rather than recomputing it,
        // so an initialiser with a side effect still runs exactly once.
        out.push_back(assignment(indexOf(identifier(n.text, line), place(*member), line),
                                 stringLiteral(member->text, line), line));
    }
}

/// `(function (%ns) { <the body, with %ns.x = x for what it exports> })(Name);`
void Eraser::lowerNamespace(Node& n, std::vector<NodePtr>& out)
{
    const std::uint32_t line = n.line;
    const auto exportName = [&](const String& name) {
        return assignment(indexOf(identifier(latin(kNamespaceObject), line), stringLiteral(name, line), line),
                          identifier(name, line), line);
    };
    NodePtr body = makeNode(NK::Block, line);
    // The functions are there before anything runs, and the variables are read when they are asked for.
    for (const NodePtr& s : n.list) {
        if (!s->exported || s->declared)
            continue;
        if (s->kind == NK::FunctionDecl)
            body->list.push_back(exportName(s->text));
        if (s->kind == NK::VarDecl && s->varKind != VarKind::Const) {
            std::vector<String> names;
            declaredNames(*s, names);
            for (const String& name : names)
                body->list.push_back(exportVariable(name, line));
        }
    }
    for (NodePtr& s : n.list) {
        std::vector<String> names;
        if (s->exported && !s->declared) {
            if (s->kind == NK::ClassDecl || s->kind == NK::EnumDecl || s->kind == NK::ModuleDecl)
                names.push_back(s->text);
            else if (s->kind == NK::VarDecl && s->varKind == VarKind::Const)
                declaredNames(*s, names);
        }
        body->list.push_back(std::move(s));
        for (const String& name : names)
            body->list.push_back(exportName(name));
    }
    statements(body->list);

    NodePtr fn = makeNode(NK::FunctionExpr, line);
    fn->list.push_back(identifier(latin(kNamespaceObject), line));
    fn->d = std::move(body);
    NodePtr call = makeNode(NK::Call, line);
    call->a = std::move(fn);
    call->list.push_back(identifier(n.text, line));
    NodePtr statement = makeNode(NK::ExprStatement, line);
    statement->a = std::move(call);
    out.push_back(std::move(statement));
}

/// TypeScript's old decorators, as Bun does them: calls of `__legacyDecorateClassTS` after the class. A decorated field is
/// no field: its value is assigned, after the other fields, so that an accessor its decorator put there gets it.
void Eraser::legacyDecorators(Node& cls, const String& name, std::vector<NodePtr>& before, std::vector<NodePtr>& after)
{
    const std::uint32_t line = cls.line;
    const auto call = [&](const char* function, std::vector<NodePtr> arguments) {
        NodePtr n = makeNode(NK::Call, line);
        n->a = identifier(latin(function), line);
        n->list = std::move(arguments);
        return n;
    };
    const auto statementOf = [&](NodePtr expression) {
        NodePtr n = makeNode(NK::ExprStatement, line);
        n->a = std::move(expression);
        return n;
    };
    /// Its own decorators, then those of the parameters, then the metadata; null for no decorator.
    const auto decorators = [&](NodePtr& own, Node* fn) {
        NodePtr all = makeNode(NK::ArrayLit, line);
        const auto isMetadata = [](const NodePtr& d) {
            return d->kind == NK::Call && d->a->kind == NK::Identifier && d->a->text == latin("__legacyMetadataTS");
        };
        std::vector<NodePtr> none;
        std::vector<NodePtr>& mine = own ? own->list : none;
        const auto metadata = std::find_if(mine.begin(), mine.end(), isMetadata);
        std::move(mine.begin(), metadata, std::back_inserter(all->list));
        for (std::size_t i = 0; fn && i < fn->list.size(); ++i) {
            if (!fn->list[i]->d)
                continue;
            for (NodePtr& d : fn->list[i]->d->list) {
                std::vector<NodePtr> arguments;
                arguments.push_back(makeNode(NK::NumberLit, line));
                arguments[0]->number = double(i);
                arguments.push_back(std::move(d));
                all->list.push_back(call("__legacyDecorateParamTS", std::move(arguments)));
            }
            fn->list[i]->d.reset();
        }
        std::move(metadata, mine.end(), std::back_inserter(all->list));
        own.reset();
        return all->list.empty() ? NodePtr() : std::move(all);
    };

    if (cls.d && !cls.d->prefix)
        return;
    Node* constructor = nullptr;
    std::vector<NodePtr> members, statics, values, staticValues;
    for (NodePtr& m : cls.list) {
        if (m->kind == NK::MethodDef && m->propKind == PropKind::Constructor && m->b->d)
            constructor = m->b.get();
        const bool isField = m->kind == NK::FieldDef;
        NodePtr all;
        if ((isField || (m->kind == NK::MethodDef && m->propKind != PropKind::Constructor && m->b->d)) &&
            !(m->d && !m->d->prefix) && !m->declared && !m->isAbstract)
            all = decorators(m->d, isField ? nullptr : m->b.get());
        if (!all) {
            members.push_back(std::move(m));
            continue;
        }
        // The key, which is computed once.
        String keyName;
        if (m->computed && m->a->kind != NK::StringLit && m->a->kind != NK::NumberLit) {
            keyName = latin("%key") + numberToString(double(keys_++));
            NodePtr variable = declare(keyName, nullptr, VarKind::Let, line);
            before.push_back(std::move(variable));
        }
        const auto key = [&]() -> NodePtr {
            if (!keyName.empty())
                return identifier(keyName, line);
            NodePtr n = makeNode(m->a->kind, line);
            n->text = m->a->text;
            n->number = m->a->number;
            return n;
        };
        std::vector<NodePtr> arguments;
        arguments.push_back(std::move(all));
        arguments.push_back(identifier(name, line));
        if (!m->isStatic) {
            NodePtr prototype = makeNode(NK::Member, line);
            prototype->a = std::move(arguments[1]);
            prototype->text = latin("prototype");
            arguments[1] = std::move(prototype);
        }
        arguments.push_back(key());
        if (isField) {
            arguments.push_back(makeNode(NK::Unary, line));
            arguments[3]->op = Tok::Void;
            arguments[3]->a = makeNode(NK::NumberLit, line);
        } else {
            arguments.push_back(makeNode(NK::NullLit, line));
        }
        (m->isStatic ? statics : after).push_back(statementOf(call("__legacyDecorateClassTS", std::move(arguments))));
        if (isField && m->b)
            (m->isStatic ? staticValues : values)
                .push_back(assignment(indexOf(makeNode(NK::ThisExpr, m->line), key(), m->line), std::move(m->b), m->line));
        if (!keyName.empty()) {
            NodePtr set = std::move(assignment(identifier(keyName, line), std::move(m->a), line)->a);
            if (isField) {
                // A static block runs after all keys are there, and before anything makes an object.
                staticValues.insert(staticValues.begin() + std::ptrdiff_t(m->isStatic && m->b ? staticValues.size() - 1 : staticValues.size()),
                                    statementOf(std::move(set)));
            } else {
                m->a = std::move(set);
            }
        }
        if (!isField)
            members.push_back(std::move(m));
    }
    cls.list = std::move(members);
    if (!values.empty()) {
        // One private field sets them all.
        NodePtr sequence = makeNode(NK::Sequence, line);
        for (NodePtr& v : values)
            sequence->list.push_back(std::move(v->a));
        NodePtr field = makeNode(NK::FieldDef, line);
        field->isPrivate = true;
        field->a = stringLiteral(latin("#__decoratedFields"), line);
        field->b = std::move(sequence);
        cls.list.push_back(std::move(field));
    }
    if (!staticValues.empty()) {
        NodePtr block = makeNode(NK::StaticBlock, line);
        block->isStatic = true;
        block->d = makeNode(NK::Block, line);
        block->d->list = std::move(staticValues);
        cls.list.push_back(std::move(block));
    }
    std::move(statics.begin(), statics.end(), std::back_inserter(after));
    if (NodePtr all = decorators(cls.d, constructor)) {
        std::vector<NodePtr> arguments;
        arguments.push_back(std::move(all));
        arguments.push_back(identifier(name, line));
        after.push_back(assignment(identifier(name, line), call("__legacyDecorateClassTS", std::move(arguments)), line));
    }
}

void Eraser::lowerClass(Node& cls)
{
    cls.c.reset();  // the `implements` clause
    std::vector<NodePtr> members;
    members.reserve(cls.list.size());
    for (NodePtr& member : cls.list) {
        if (member->kind == NK::TypeMember || member->declared || member->isAbstract)
            continue;
        if (member->kind == NK::MethodDef && (!member->b || !member->b->d))
            continue;  // an overload signature
        members.push_back(std::move(member));
    }
    cls.list = std::move(members);
    if (cls.d && cls.d->prefix)
        cls.d.reset();  // of a class expression, where they mean nothing
    expression(cls.d);

    std::vector<NodePtr> fields;  // of the parameter properties: they come before the others
    for (NodePtr& member : cls.list) {
        stripTypes(*member);
        if (member->computed)
            expression(member->a);
        if (member->d && member->d->prefix)
            member->d.reset();
        expression(member->d);
        if (member->kind == NK::FieldDef) {
            if (member->b)
                expression(member->b);
            continue;
        }
        if (member->kind == NK::StaticBlock) {
            statement(member->d);
            continue;
        }
        Node& fn = *member->b;
        if (member->propKind == PropKind::Constructor) {
            // `constructor(private x: T)` assigns the parameter to a field. The
            // assignments go after any `super(...)`, which has to run first.
            std::vector<NodePtr> prologue;
            for (NodePtr& param : fn.list) {
                if (!param->isParamProp)
                    continue;
                param->isParamProp = false;
                const Node* named = param->kind == NK::AssignPattern ? param->a.get() : param.get();
                if (!named || named->kind != NK::Identifier)
                    continue;
                NodePtr field = makeNode(NK::FieldDef, named->line);
                field->a = stringLiteral(named->text, named->line);
                fields.push_back(std::move(field));
                NodePtr target = makeNode(NK::Member, named->line);
                target->a = makeNode(NK::ThisExpr, named->line);
                target->text = named->text;
                prologue.push_back(assignment(std::move(target),
                                              identifier(named->text, named->line), named->line));
            }
            if (!prologue.empty() && fn.d) {
                std::size_t at = 0;
                for (std::size_t i = 0; i < fn.d->list.size() && !at; ++i) {
                    const Node& st = *fn.d->list[i];
                    if (st.kind == NK::ExprStatement && st.a && st.a->kind == NK::Call && st.a->a && st.a->a->kind == NK::SuperExpr)
                        at = i + 1;
                }
                fn.d->list.insert(fn.d->list.begin() + std::ptrdiff_t(at),
                                  std::make_move_iterator(prologue.begin()),
                                  std::make_move_iterator(prologue.end()));
            }
        }
        NodePtr held(member->b.release());
        expression(held);
        member->b = std::move(held);
    }
    cls.list.insert(cls.list.begin(), std::make_move_iterator(fields.begin()), std::make_move_iterator(fields.end()));
    if (cls.a)
        expression(cls.a);
    stripTypes(cls);
}

void Eraser::expression(NodePtr& slot)
{
    if (!slot)
        return;
    Node& n = *slot;
    switch (n.kind) {
        case NK::AsExpr:
        case NK::NonNull: {
            NodePtr inner = std::move(n.a);
            slot = std::move(inner);
            expression(slot);
            return;
        }
        case NK::ClassExpr: lowerClass(n); return;
        case NK::FunctionExpr:
        case NK::ArrowExpr:
            stripTypes(n);
            for (NodePtr& param : n.list) {
                param->type.reset();
                param->isParamProp = false;
                param->d.reset();
                if (param->kind == NK::AssignPattern)
                    expression(param->b);
            }
            if (n.d)
                statements(n.d->list);
            return;
        default: break;
    }
    stripTypes(n);
    expression(n.a);
    expression(n.b);
    expression(n.c);
    if (n.d) {
        if (n.d->kind == NK::Block)
            statements(n.d->list);
        else
            expression(n.d);
    }
    for (NodePtr& child : n.list)
        expression(child);
}

void Eraser::statement(NodePtr& slot)
{
    if (!slot)
        return;
    Node& n = *slot;
    stripTypes(n);
    switch (n.kind) {
        case NK::Program: statements(n.list); return;
        case NK::Block: statements(n.list, true); return;
        case NK::VarDecl:
            for (NodePtr& d : n.list) {
                d->type.reset();
                expression(d->b);
            }
            return;
        case NK::FunctionDecl: expression(n.a); return;
        case NK::ClassDecl: lowerClass(*n.a); return;
        case NK::If:
            expression(n.a);
            statement(n.b);
            statement(n.c);
            return;
        case NK::For:
            statement(n.a);
            expression(n.b);
            expression(n.c);
            statement(n.d);
            return;
        case NK::ForIn:
        case NK::ForOf:
            expression(n.a);
            expression(n.b);
            statement(n.d);
            return;
        case NK::While:
        case NK::DoWhile:
            expression(n.a);
            statement(n.d);
            return;
        case NK::Try:
            statement(n.a);
            if (n.b)
                n.b->type.reset();
            statement(n.c);
            statement(n.d);
            return;
        case NK::Switch:
            expression(n.a);
            for (NodePtr& clause : n.list) {
                expression(clause->a);
                statements(clause->list, true);
            }
            return;
        case NK::Labeled: statement(n.d); return;
        default: expression(slot); return;
    }
}

}  // namespace

void erase(Node& program)
{
    Eraser eraser;
    eraser.statements(program.list);
}

}  // namespace ecmascript
}  // namespace internal
}  // namespace script
