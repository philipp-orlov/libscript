// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

#include "script/internal/tsc/erase.hpp"

#include "script/internal/tsc/program.hpp"
#include "script/internal/tsc/utilities.hpp"

#include <algorithm>
#include <memory>
#include <utility>
#include <vector>

namespace script {
namespace internal {
namespace tsc {

namespace {

constexpr std::string_view kMetadataPragma = "@emitDecoratorMetadata */";

/// As TypeScript's helpers __decorate, __param and __metadata, with Bun's names.
constexpr std::string_view kLegacyHelpers = R"(
function __legacyDecorateClassTS(decorators, target, key, desc) {
    const count = arguments.length;
    let r = count < 3 ? target : desc === null ? (desc = Object.getOwnPropertyDescriptor(target, key)) : desc;
    if (typeof Reflect === 'object' && typeof Reflect.decorate === 'function') r = Reflect.decorate(decorators, target, key, desc);
    else for (let i = decorators.length - 1; i >= 0; i--) {
        const d = decorators[i];
        if (d) r = (count < 3 ? d(r) : count > 3 ? d(target, key, r) : d(target, key)) || r;
    }
    if (count > 3 && r) Object.defineProperty(target, key, r);
    return r;
}
function __legacyDecorateParamTS(index, decorator) { return (target, key) => decorator(target, key, index); }
function __legacyMetadataTS(key, value) {
    if (typeof Reflect === 'object' && typeof Reflect.metadata === 'function') return Reflect.metadata(key, value);
}
)";

class Eraser
{
public:
    explicit Eraser(const SourceFile& file)
        : text_(file.text), out_(file.text), metadata_(text_.find(kMetadataPragma) != std::string_view::npos) {}

    std::string run(const Node* file)
    {
        visitChildren(file);
        if (decorated_ && legacyDecorators(text_))
            out_ += kLegacyHelpers;
        std::stable_sort(added_.begin(), added_.end(), [](const Added& a, const Added& b) { return a.at < b.at; });
        for (auto it = added_.rbegin(); it != added_.rend(); ++it)
            out_.insert(it->at, it->text);
        return std::move(out_);
    }

private:
    std::string_view text_;
    std::string out_;
    bool metadata_ = false;
    bool decorated_ = false;
    struct Added
    {
        std::uint32_t at;
        std::string text;
    };
    std::vector<Added> added_;
    std::uint32_t statementEnd_ = 0;  ///< of the statement or the field we are in

    void blank(std::uint32_t from, std::uint32_t to)
    {
        for (std::uint32_t i = from; i < to; ++i)
            if (out_[i] != '\n' && out_[i] != '\r')
                out_[i] = ' ';
    }
    /// A statement or a class member that is only a type. The ";" ends what is before it, as the declaration did.
    void drop(const Node* n)
    {
        blank(n->pos, n->end);
        out_[n->pos] = ';';
    }
    /// Blanks out the end of an expression. When the expression ends a statement, the next line does not go on with it.
    void blankTail(std::uint32_t from, const Node* n)
    {
        blank(from, n->end);
        if (n->end == statementEnd_)
            out_[from] = ';';
    }
    bool hasLineBreak(std::uint32_t from, std::uint32_t to) const
    {
        return text_.substr(from, to - from).find_first_of("\r\n") != std::string_view::npos;
    }
    /// The bracket that closes a list, after a comma that may be there.
    std::uint32_t closeOf(const NodeList& list) const
    {
        const std::uint32_t p = skipTrivia(text_, list.endPos());
        return p < text_.size() && text_[p] == ',' ? skipTrivia(text_, p + 1) : p;
    }
    /// The "<" before a list of type parameters or type arguments.
    std::uint32_t openOf(const NodeList& list) const { return std::uint32_t(text_.rfind('<', list.pos())); }

    void blankAngles(const NodeList& list)
    {
        if (list.present())
            blank(openOf(list), closeOf(list) + 1);
    }

    void visitChildren(const Node* n)
    {
        forEachChild(n, [this](Node* child) { return visit(child), false; });
    }

    void visit(const Node* n)
    {
        const std::uint32_t outer = statementEnd_;
        if (isStatement(n) || n->is(Kind::PropertyDeclaration))
            statementEnd_ = n->end;
        visitNode(n);
        statementEnd_ = outer;
    }

    void visitNode(const Node* n)
    {
        decorated_ |= n->is(Kind::Decorator);
        switch (n->kind) {
            case Kind::InterfaceDeclaration: case Kind::TypeAliasDeclaration: case Kind::NamespaceExportDeclaration:
            case Kind::IndexSignature:
                return drop(n);
            case Kind::ImportEqualsDeclaration: case Kind::ExportDeclaration:
                return n->op == Kind::TypeKeyword ? drop(n) : void();
            case Kind::ImportDeclaration:
                return n->body && n->body->op == Kind::TypeKeyword ? drop(n) : void();
            case Kind::ModuleDeclaration:
                if ((n->modifierFlags & ModifierFlags::Ambient) || getModuleInstanceState(n) == ModuleInstanceState::NonInstantiated)
                    return drop(n);
                break;
            case Kind::EnumDeclaration: case Kind::VariableStatement:
                if (n->modifierFlags & ModifierFlags::Ambient)
                    return drop(n);
                break;
            case Kind::ClassDeclaration: case Kind::ClassExpression:
                if (n->modifierFlags & ModifierFlags::Ambient)
                    return drop(n);
                if (n->is(Kind::ClassDeclaration))
                    classMetadata(n);
                modifiers(n, false);
                blankAngles(n->typeParameters);
                for (const Node* clause : heritageClauses(n))
                    if (clause->op == Kind::ImplementsKeyword)
                        blank(clause->pos, clause->end);
                    else
                        visitChildren(clause);
                for (const Node* member : n->list)
                    visit(member);
                return;
            case Kind::PropertyDeclaration: return field(n);
            case Kind::FunctionDeclaration: case Kind::FunctionExpression: case Kind::ArrowFunction: case Kind::MethodDeclaration:
            case Kind::Constructor: case Kind::GetAccessor: case Kind::SetAccessor:
                return function(n);
            case Kind::VariableDeclaration:
                if (n->type || n->token)
                    blank(n->name->end, n->type ? n->type->end : n->token->end);
                visit(n->name);
                return n->initializer ? visit(n->initializer) : void();
            case Kind::AsExpression: case Kind::SatisfiesExpression:
                visit(n->expression);
                return blankTail(skipTrivia(text_, n->expression->end), n);
            case Kind::NonNullExpression:
                visit(n->expression);
                return blankTail(n->end - 1, n);
            case Kind::TypeAssertionExpression:
                blank(n->pos, n->expression->pos);
                // "() => <T>{}" gives an object, and "return <T>" with its value on the next line gives the value.
                if (text_[n->expression->pos] == '{' || hasLineBreak(n->pos, n->expression->pos)) {
                    out_[n->pos] = '(';
                    visit(n->expression);
                    added_.push_back(Added{n->end, ")"});
                    return;
                }
                return visit(n->expression);
            case Kind::ExpressionWithTypeArguments:
                visit(n->expression);
                return n->typeParameters.present() ? blankTail(openOf(n->typeParameters), n) : void();
            case Kind::CallExpression: case Kind::NewExpression: case Kind::TaggedTemplateExpression:
            case Kind::JsxOpeningElement: case Kind::JsxSelfClosingElement:
                blankAngles(n->typeParameters);
                break;
            default: break;
        }
        if (!isTypeNode(n))
            visitChildren(n);
    }

    /// Blanks out the modifiers that only the type checker reads; the decorators are code.
    void modifiers(const Node* n, bool isMember)
    {
        bool decorated = isMember && memberMetadata(n);
        for (const Node* m : n->modifiers) {
            switch (m->kind) {
                case Kind::Decorator:
                    decorated = true;
                    visit(m);
                    break;
                case Kind::PublicKeyword: case Kind::PrivateKeyword: case Kind::ProtectedKeyword: case Kind::ReadonlyKeyword:
                case Kind::OverrideKeyword: case Kind::AbstractKeyword: case Kind::DeclareKeyword:
                    blank(m->pos, m->end);
                    // "a = 1", and on the next line "public [b] = 2".
                    if (isMember && !decorated && m->pos == n->pos)
                        out_[m->pos] = ';';
                    break;
                default: break;
            }
        }
    }

    // ---- the metadata of old decorators ----

    static bool isDecorated(const Node* n)
    {
        return std::any_of(n->modifiers.begin(), n->modifiers.end(), [](const Node* m) { return m->is(Kind::Decorator); });
    }
    static bool hasDecoratedParameter(const Node* n)
    {
        return std::any_of(n->list.begin(), n->list.end(), [](const Node* p) { return isDecorated(p); });
    }
    void addMetadata(const Node* n, const char* key, const std::string& value)
    {
        std::uint32_t at = n->pos;
        for (const Node* m : n->modifiers)
            if (m->is(Kind::Decorator))
                at = m->end;
        added_.push_back(Added{at, std::string(" @__legacyMetadataTS(\"design:") + key + "\", " + value + ") "});
    }
    void classMetadata(const Node* n)
    {
        if (!metadata_)
            return;
        for (const Node* m : n->list)
            if (m->is(Kind::Constructor) && m->body && (isDecorated(n) || hasDecoratedParameter(m)))
                addMetadata(n, "paramtypes", parameterTypes(m));
    }
    /// Whether the member got metadata.
    bool memberMetadata(const Node* n)
    {
        const bool own = isDecorated(n);
        if (!metadata_ || n->is(Kind::Constructor) || !(own || (!n->is(Kind::PropertyDeclaration) && hasDecoratedParameter(n))))
            return false;
        switch (n->kind) {
            case Kind::PropertyDeclaration: addMetadata(n, "type", n->type ? typeValue(n->type) : "Object"); break;
            case Kind::GetAccessor:
                addMetadata(n, "type", n->type ? typeValue(n->type) : "undefined");
                addMetadata(n, "paramtypes", "[]");
                break;
            case Kind::SetAccessor: {
                const std::string types = parameterTypes(n);
                addMetadata(n, "paramtypes", types);
                addMetadata(n, "type", types.substr(1, types.size() - 2));
                break;
            }
            default:
                addMetadata(n, "type", "Function");
                addMetadata(n, "paramtypes", parameterTypes(n));
                // (Without a type: what Bun gives.)
                addMetadata(n, "returntype", n->type                                     ? typeValue(n->type)
                                             : n->modifierFlags & ModifierFlags::Async ? "Promise"
                                             : own                                     ? "undefined"
                                                                                       : "Object");
        }
        return true;
    }
    std::string parameterTypes(const Node* fn) const
    {
        std::string out = "[";
        for (const Node* p : fn->list) {
            if (getTextOfNode(p->name) == "this")
                continue;
            out += out.size() > 1 ? ", " : "";
            out += p->type && !p->token ? typeValue(p->type) : "Object";
        }
        return out + "]";
    }
    /// The value that stands for a type at run time (TypeScript's serializeTypeNode, as Bun does it).
    std::string typeValue(const Node* t) const
    {
        switch (t->kind) {
            case Kind::ParenthesizedType: return typeValue(t->type);
            case Kind::TypeOperator: return t->op == Kind::ReadonlyKeyword ? typeValue(t->type) : "Object";
            case Kind::VoidKeyword: case Kind::UndefinedKeyword: case Kind::NullKeyword: case Kind::NeverKeyword:
                return "undefined";
            case Kind::FunctionType: case Kind::ConstructorType: return "Function";
            case Kind::ArrayType: case Kind::TupleType: return "Array";
            case Kind::StringKeyword: case Kind::TemplateLiteralType: return "String";
            case Kind::NumberKeyword: return "Number";
            case Kind::BooleanKeyword: return "Boolean";
            case Kind::BigIntKeyword: return "BigInt";
            case Kind::SymbolKeyword: return "Symbol";
            case Kind::LiteralType: {
                const Node* e = t->expression->is(Kind::PrefixUnaryExpression) ? t->expression->expression : t->expression;
                switch (e->kind) {
                    case Kind::NullKeyword: return "undefined";
                    case Kind::TrueKeyword: case Kind::FalseKeyword: return "Boolean";
                    case Kind::NumericLiteral: return "Number";
                    case Kind::BigIntLiteral: return "BigInt";
                    default: return "String";
                }
            }
            case Kind::UnionType: case Kind::IntersectionType: {
                std::string all = "undefined";
                for (const Node* part : t->list) {
                    const std::string value = typeValue(part);
                    if (value == "undefined" || value == all)
                        continue;
                    if (all != "undefined")
                        return "Object";
                    all = value;
                }
                return all;
            }
            case Kind::ConditionalType: {
                const std::string a = typeValue(t->initializer);
                return a == typeValue(t->body) ? a : "Object";
            }
            case Kind::TypeReference: {
                // A name may be a type only: each part of "a.b" is looked at first.
                const std::string name = entityNameToString(t->name);
                std::string test;
                for (std::size_t dot = name.find('.');; dot = name.find('.', dot + 1)) {
                    test += (test.empty() ? "typeof " : " || typeof ") + name.substr(0, dot) + " === \"undefined\"";
                    if (dot == std::string::npos)
                        break;
                }
                return "(" + test + " ? Object : " + name + ")";
            }
            default: return "Object";
        }
    }

    void field(const Node* n)
    {
        // (An old decorator runs for a field that is only declared.)
        const bool isDeclared = n->modifierFlags & (ModifierFlags::Ambient | ModifierFlags::Abstract);
        if (isDeclared && !(isDecorated(n) && legacyDecorators(text_)))
            return drop(n);
        modifiers(n, true);
        visit(n->name);
        const std::uint32_t end = n->type ? n->type->end : n->token ? n->token->end : n->name->end;
        blank(n->name->end, end);
        if (n->initializer)
            visit(n->initializer);
        else if (end != n->name->end)
            out_[n->name->end] = ';';  // "get: T", and a method on the next line
    }

    void function(const Node* n)
    {
        if (!n->body || (n->modifierFlags & ModifierFlags::Ambient))
            return drop(n);
        const bool isMember = isClassLike(n->parent);
        if (isMember)
            modifiers(n, true);
        if (n->name)
            visit(n->name);
        const bool isArrow = n->is(Kind::ArrowFunction);
        if (n->token && !isArrow)
            blank(n->token->pos, n->token->end);
        if (n->typeParameters.present()) {
            const std::uint32_t open = openOf(n->typeParameters), close = closeOf(n->typeParameters);
            blankAngles(n->typeParameters);
            // No line may end between "async" or "return" and the "(" of an arrow function.
            const std::uint32_t paren = skipTrivia(text_, close + 1);
            if (isArrow && hasLineBreak(open, paren)) {
                out_[open] = '(';
                out_[paren] = ' ';
            }
        }
        for (const Node* p : n->list) {
            if (p->name->is(Kind::Identifier) && text_.substr(p->name->pos, p->name->end - p->name->pos) == "this") {
                const std::uint32_t after = skipTrivia(text_, p->end);
                blank(p->pos, text_[after] == ',' ? after + 1 : p->end);
                continue;
            }
            for (const Node* m : p->modifiers)
                if (m->is(Kind::OverrideKeyword))
                    blank(m->pos, m->end);
                else if (m->is(Kind::Decorator))
                    visit(m);
            if (p->type || p->body)
                blank(p->name->end, p->type ? p->type->end : p->body->end);
            visit(p->name);
            if (p->initializer)
                visit(p->initializer);
        }
        if (n->type) {
            const std::uint32_t paren = closeOf(n->list);
            blank(paren + 1, n->type->end);
            // The ")" and the "=>" are on one line.
            if (isArrow && hasLineBreak(paren, n->type->end)) {
                out_[paren] = ' ';
                out_[n->type->end - 1] = ')';
            }
        }
        visit(n->body);
    }
};

}  // namespace

std::optional<std::string> eraseTypes(std::string_view source, std::string_view fileName)
{
    PoolMemory memory;
    const auto file = std::make_unique<SourceFile>();
    file->fileName = std::string(fileName);
    file->text = source;
    const bool isTsx = fileName.size() > 4 && fileName.substr(fileName.size() - 4) == ".tsx";
    file->scriptKind = isTsx ? ScriptKind::TSX : ScriptKind::TS;
    parseSourceFile(*file, CompilerOptions());
    if (!file->parseDiagnostics.empty())
        return std::nullopt;
    return Eraser(*file).run(file->node);
}

bool legacyDecorators(std::string_view source)
{
    return source.find("/* @experimentalDecorators */") != std::string_view::npos ||
           source.find("/* @experimentalDecorators @emitDecoratorMetadata */") != std::string_view::npos;
}

}  // namespace tsc
}  // namespace internal
}  // namespace script
