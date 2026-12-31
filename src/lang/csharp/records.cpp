// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Records, and the members a record declaration stands for.
//
// `record Point(int X, int Y);` is shorthand. The members it stands for are
// built here as the trees that the parser makes of written ones, so a
// synthesized member goes through exactly the same checking.
#include "script/internal/typed/checker.hpp"

namespace script {
namespace internal {
namespace typed {

namespace {

/// Makes the nodes of the members, all at the line of the declaration.
class Builder
{
public:
    Builder(Arena& arena, std::uint32_t line) : arena_(arena), line_(line) {}

    TypeRef* type(const TypeRef* from)
    {
        TypeRef* ref = arena_.make<TypeRef>();
        ref->line = from->line;
        ref->column = from->column;
        ref->predefined = from->predefined;
        ref->path = from->path;
        for (const TypeRef* arg : from->typeArgs)
            ref->typeArgs.push_back(type(arg));
        ref->arrayRank = from->arrayRank;
        ref->isTuple = from->isTuple;
        if (from->isTuple)
            ref->tupleNames.resize(from->typeArgs.size());
        return ref;
    }
    TypeRef* type(Tok predefined)
    {
        TypeRef* ref = arena_.make<TypeRef>();
        ref->line = line_;
        ref->predefined = predefined;
        return ref;
    }
    TypeRef* type(const String& name)
    {
        TypeRef* ref = arena_.make<TypeRef>();
        ref->line = line_;
        ref->path.push_back(name);
        return ref;
    }

    Expr* name(const String& text)
    {
        NameExpr* node = make<NameExpr>();
        node->name = text;
        return node;
    }
    Expr* member(Expr* target, const String& text)
    {
        MemberAccessExpr* node = make<MemberAccessExpr>();
        node->target = target;
        node->name = text;
        return node;
    }
    Expr* ofThis(const String& text) { return member(make<ThisExpr>(), text); }
    Expr* null() { return make<LiteralExpr>(); }
    Expr* integer(int value)
    {
        LiteralExpr* node = make<LiteralExpr>();
        node->literal = LiteralKind::Int;
        node->intValue = value;
        return node;
    }
    Expr* boolean(bool value)
    {
        LiteralExpr* node = make<LiteralExpr>();
        node->literal = LiteralKind::Bool;
        node->intValue = value;
        return node;
    }
    Expr* string(String text)
    {
        LiteralExpr* node = make<LiteralExpr>();
        node->literal = LiteralKind::String;
        node->text = std::move(text);
        return node;
    }
    Expr* binary(BinaryOp op, Expr* left, Expr* right)
    {
        BinaryExpr* node = make<BinaryExpr>();
        node->op = op;
        node->left = left;
        node->right = right;
        return node;
    }
    Expr* conditional(Expr* condition, Expr* whenTrue, Expr* whenFalse)
    {
        ConditionalExpr* node = make<ConditionalExpr>();
        node->condition = condition;
        node->whenTrue = whenTrue;
        node->whenFalse = whenFalse;
        return node;
    }
    Expr* negate(Expr* operand)
    {
        UnaryExpr* node = make<UnaryExpr>();
        node->op = UnaryOp::Not;
        node->operand = operand;
        return node;
    }
    static Argument argument(Expr* value)
    {
        Argument arg;
        arg.value = value;
        return arg;
    }
    InvocationExpr* call(Expr* callee)
    {
        InvocationExpr* node = make<InvocationExpr>();
        node->callee = callee;
        return node;
    }

    Stmt* assign(Expr* target, Expr* value)
    {
        AssignmentExpr* node = make<AssignmentExpr>();
        node->target = target;
        node->value = value;
        ExprStmt* statement = make<ExprStmt>();
        statement->expr = node;
        return statement;
    }
    Stmt* local(TypeRef* type, const String& name, Expr* init)
    {
        LocalDeclStmt* node = make<LocalDeclStmt>();
        node->typeRef = type;
        VarDeclarator var;
        var.line = line_;
        var.name = name;
        var.init = init;
        node->vars.push_back(std::move(var));
        return node;
    }
    Stmt* result(Expr* value)
    {
        ReturnStmt* node = make<ReturnStmt>();
        node->value = value;
        return node;
    }
    Stmt* returnFalseIf(Expr* condition)
    {
        IfStmt* node = make<IfStmt>();
        node->condition = condition;
        node->thenBranch = result(boolean(false));
        return node;
    }

    ParamDecl param(const String& name, TypeRef* type, ParamMode mode = ParamMode::Value)
    {
        ParamDecl param;
        param.line = line_;
        param.name = name;
        param.typeRef = type;
        param.mode = mode;
        return param;
    }
    /// A public method of `owner`, whose statements go to `body`.
    MethodDecl* method(TypeDecl* owner, const char* name, TypeRef* returnType, BlockStmt*& body, std::uint16_t modifiers = 0)
    {
        MethodDecl* method = arena_.make<MethodDecl>();
        method->line = line_;
        method->name = ascii(name);
        method->modifiers = std::uint16_t(ModPublic | modifiers);
        method->returnTypeRef = returnType;
        method->owner = owner;
        method->body = body = make<BlockStmt>();
        owner->methods.push_back(method);
        return method;
    }

    template <class T>
    T* make()
    {
        T* node = arena_.make<T>();
        node->line = line_;
        if constexpr (std::is_base_of_v<Expr, T>)
            node->column = 1;
        return node;
    }

private:
    Arena& arena_;
    std::uint32_t line_;
};

}  // namespace

void Checker::synthesizeRecord(TypeDecl* decl)
{
    if (!decl->isRecord && !decl->isPrimaryConstructed)
        return;

    // The members a record gets are the ones it did not write for itself.
    const auto declares = [decl](const char* member) {
        const String wanted = ascii(member);
        for (const MethodDecl* method : decl->methods) {
            if (method->name == wanted)
                return true;
        }
        return false;
    };
    const auto declaresProperty = [decl](const String& wanted) {
        for (const PropertyDecl& prop : decl->props) {
            if (prop.name == wanted)
                return true;
        }
        for (const FieldDecl& field : decl->fields) {
            if (field.name == wanted)
                return true;
        }
        return false;
    };

    Builder b(arena_, decl->line);
    // The parameters are only ever shorthand for the members below.
    const Vec<ParamDecl> params = std::move(decl->params);
    decl->params.clear();

    // What a record compares and prints is its state: the positional
    // parameters and any field or settable property it declared. A
    // computed property is not state and is left out, the way C# does.
    struct Member
    {
        String name;
        bool settable;
    };
    Vec<Member> members;
    for (const ParamDecl& param : params)
        members.push_back({param.name, true});
    const auto addMember = [&members](const String& name, bool settable) {
        for (const Member& seen : members) {
            if (seen.name == name)
                return;
        }
        members.push_back({name, settable});
    };
    for (const PropertyDecl& prop : decl->props) {
        if (prop.hasGetter && prop.hasSetter && prop.autoProperty)
            addMember(prop.name, true);
    }
    for (const FieldDecl& field : decl->fields) {
        if (!(field.modifiers & (ModStatic | ModConst)))
            addMember(field.name, (field.modifiers & ModReadonly) == 0);
    }

    // One init-only property per primary constructor parameter. A non-record
    // primary constructor keeps its parameters private.
    Vec<const ParamDecl*> undeclared;
    for (const ParamDecl& param : params) {
        if (!declaresProperty(param.name))
            undeclared.push_back(&param);
    }
    for (const ParamDecl* param : undeclared) {
        if (decl->isRecord) {
            PropertyDecl prop;
            prop.line = decl->line;
            prop.name = param->name;
            prop.modifiers = ModPublic;
            prop.typeRef = b.type(param->typeRef);
            prop.hasGetter = prop.hasSetter = prop.autoProperty = prop.isInitOnly = true;
            decl->props.push_back(std::move(prop));
        } else {
            FieldDecl field;
            field.line = decl->line;
            field.name = param->name;
            field.modifiers = ModPrivate | ModReadonly;
            field.typeRef = b.type(param->typeRef);
            decl->fields.push_back(std::move(field));
        }
    }

    BlockStmt* body = nullptr;
    // The constructor that fills them.
    if (!params.empty() && !declares(".ctor")) {
        MethodDecl* ctor = b.method(decl, ".ctor", nullptr, body);
        ctor->isConstructor = true;
        for (const ParamDecl& param : params) {
            const String local = param.name + u"__";
            ctor->params.push_back(b.param(local, b.type(param.typeRef)));
            body->statements.push_back(b.assign(b.ofThis(param.name), b.name(local)));
        }
    }
    if (!decl->isRecord)
        return;

    if (!params.empty() && !declares("Deconstruct")) {
        MethodDecl* method = b.method(decl, "Deconstruct", b.type(Tok::Void), body);
        for (const ParamDecl& param : params) {
            const String local = param.name + u"__";
            method->params.push_back(b.param(local, b.type(param.typeRef), ParamMode::Out));
            body->statements.push_back(b.assign(b.name(local), b.ofThis(param.name)));
        }
    }

    if (!declares("ToString")) {
        b.method(decl, "ToString", b.type(Tok::StringKw), body, ModOverride);
        String text = decl->name + u" { ";
        Expr* sum = nullptr;
        for (const Member& member : members) {
            if (sum)
                text = u", ";
            Expr* label = b.string(text + member.name + u" = ");
            sum = b.binary(BinaryOp::Add, sum ? b.binary(BinaryOp::Add, sum, label) : label, b.name(member.name));
        }
        body->statements.push_back(b.result(sum ? b.binary(BinaryOp::Add, sum, b.string(u" }")) : b.string(text + u"}")));
    }

    if (!declares("Equals")) {
        MethodDecl* method = b.method(decl, "Equals", b.type(Tok::Bool), body, ModOverride);
        method->params.push_back(b.param(u"other__", b.type(Tok::Object)));
        TypeTestExpr* as = b.make<TypeTestExpr>();
        as->isAs = true;
        as->operand = b.name(u"other__");
        as->typeRef = b.type(decl->name);
        body->statements.push_back(b.local(b.type(decl->name), u"o__", as));
        body->statements.push_back(b.returnFalseIf(b.binary(BinaryOp::Equal, b.name(u"o__"), b.null())));
        for (const Member& member : members) {
            InvocationExpr* same = b.call(b.member(b.name(u"object"), u"Equals"));
            same->args.push_back(b.argument(b.ofThis(member.name)));
            same->args.push_back(b.argument(b.member(b.name(u"o__"), member.name)));
            body->statements.push_back(b.returnFalseIf(b.negate(same)));
        }
        body->statements.push_back(b.result(b.boolean(true)));
    }

    if (!declares("GetHashCode")) {
        // h__ = h__ * 31 + (member == null ? 0 : member.GetHashCode())
        b.method(decl, "GetHashCode", b.type(Tok::Int), body, ModOverride);
        body->statements.push_back(b.local(b.type(Tok::Int), u"h__", b.integer(17)));
        for (const Member& member : members) {
            Expr* hash = b.conditional(b.binary(BinaryOp::Equal, b.name(member.name), b.null()), b.integer(0),
                                       b.call(b.member(b.name(member.name), u"GetHashCode")));
            body->statements.push_back(
                b.assign(b.name(u"h__"),
                         b.binary(BinaryOp::Add, b.binary(BinaryOp::Multiply, b.name(u"h__"), b.integer(31)), hash)));
        }
        body->statements.push_back(b.result(b.name(u"h__")));
    }

    // `with` copies through this, then overwrites what was named.
    b.method(decl, kRecordClone, b.type(decl->name), body);
    ObjectCreationExpr* copy = b.make<ObjectCreationExpr>();
    copy->typeRef = b.type(decl->name);
    for (const ParamDecl& param : params)
        copy->args.push_back(b.argument(b.ofThis(param.name)));
    body->statements.push_back(b.local(b.type(decl->name), u"c__", copy));
    for (std::size_t i = params.size(); i < members.size(); ++i) {
        if (members[i].settable)
            body->statements.push_back(b.assign(b.member(b.name(u"c__"), members[i].name), b.ofThis(members[i].name)));
    }
    body->statements.push_back(b.result(b.name(u"c__")));
}

}  // namespace typed
}  // namespace internal
}  // namespace script
