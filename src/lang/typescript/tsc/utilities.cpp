// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Questions about nodes that need no types: TypeScript's utilities.ts and utilitiesPublic.ts.
//
// What kind of thing a node is comes from one table of bits per kind, because the binder and the checker ask it for
// every node, often several times.
#include "script/internal/tsc/utilities.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <unordered_map>

#include "base/utf16.hpp"
#include "script/internal/common.hpp"
#include "script/internal/ecmascript/numconv.hpp"
#include "script/internal/ecmascript/unicode.hpp"
#include "script/internal/tsc/scanner.hpp"

namespace script {
namespace internal {
namespace tsc {

namespace {

/// The questions take const nodes and answer with ones that can be bound.
Node* mut(const Node* n) noexcept { return const_cast<Node*>(n); }

bool textIs(const Node* n, std::string_view text) noexcept { return str(n->text) == text; }

namespace KindBits {
enum : std::uint32_t
{
    FunctionLike = 1u << 0, FunctionLikeDeclaration = 1u << 1, ClassElement = 1u << 2, TypeElement = 1u << 3,
    ObjectLiteralElement = 1u << 4, TypeNode = 1u << 5, LeftHandSide = 1u << 6, Unary = 1u << 7, Expression = 1u << 8,
    PlainStatement = 1u << 9, DeclarationStatement = 1u << 10, Declaration = 1u << 11, Modifier = 1u << 12,
    /// The field "name" is the "name" TypeScript's node has. (Other kinds keep something else there.)
    Named = 1u << 13,
    /// The field "type" is the type annotation of a declaration.
    TypeAnnotated = 1u << 14,
};
}

constexpr std::uint32_t bitsOfKind(Kind k)
{
    using namespace KindBits;
    constexpr std::uint32_t leftHandSide = LeftHandSide | Unary | Expression;
    switch (k) {
        case Kind::FunctionDeclaration:
            return FunctionLike | FunctionLikeDeclaration | DeclarationStatement | Declaration | Named;
        case Kind::MethodDeclaration:
        case Kind::GetAccessor:
        case Kind::SetAccessor:
            return FunctionLike | FunctionLikeDeclaration | ClassElement | ObjectLiteralElement | Declaration | Named | TypeAnnotated |
                   (k == Kind::MethodDeclaration ? 0u : TypeElement);
        case Kind::Constructor:
            return FunctionLike | FunctionLikeDeclaration | ClassElement | Declaration | Named | TypeAnnotated;
        case Kind::FunctionExpression:
            return FunctionLike | FunctionLikeDeclaration | Declaration | leftHandSide | Named | TypeAnnotated;
        case Kind::ArrowFunction:
            return FunctionLike | FunctionLikeDeclaration | Declaration | Expression | Named | TypeAnnotated;
        case Kind::MethodSignature: return FunctionLike | TypeElement | Declaration | Named | TypeAnnotated;
        case Kind::CallSignature:
        case Kind::ConstructSignature: return FunctionLike | TypeElement | TypeAnnotated;
        case Kind::IndexSignature: return FunctionLike | TypeElement | ClassElement | TypeAnnotated;
        case Kind::FunctionType:
        case Kind::ConstructorType: return FunctionLike | TypeNode | TypeAnnotated;
        case Kind::PropertyDeclaration: return ClassElement | Declaration | Named | TypeAnnotated;
        case Kind::PropertySignature: return TypeElement | Declaration | Named | TypeAnnotated;
        case Kind::ClassStaticBlockDeclaration: return ClassElement | Declaration;
        case Kind::SemicolonClassElement: return ClassElement;
        // (These have a type annotation only where a JavaScript file has a "@type" comment.)
        case Kind::PropertyAssignment:
        case Kind::ShorthandPropertyAssignment: return ObjectLiteralElement | Declaration | Named | TypeAnnotated;
        case Kind::SpreadAssignment: return ObjectLiteralElement;

        case Kind::PropertyAccessExpression:
        case Kind::MetaProperty: return leftHandSide | Named;
        case Kind::ClassExpression: return leftHandSide | Declaration | Named;
        case Kind::ElementAccessExpression:
        case Kind::NewExpression:
        case Kind::CallExpression:
        case Kind::JsxElement:
        case Kind::JsxSelfClosingElement:
        case Kind::JsxFragment:
        case Kind::TaggedTemplateExpression:
        case Kind::ArrayLiteralExpression:
        case Kind::ParenthesizedExpression:
        case Kind::ObjectLiteralExpression:
        case Kind::Identifier:
        case Kind::PrivateIdentifier:
        case Kind::RegularExpressionLiteral:
        case Kind::NumericLiteral:
        case Kind::BigIntLiteral:
        case Kind::StringLiteral:
        case Kind::NoSubstitutionTemplateLiteral:
        case Kind::TemplateExpression:
        case Kind::FalseKeyword:
        case Kind::NullKeyword:
        case Kind::ThisKeyword:
        case Kind::TrueKeyword:
        case Kind::SuperKeyword:
        case Kind::NonNullExpression:
        case Kind::ImportKeyword: return leftHandSide;
        case Kind::MissingDeclaration: return leftHandSide | DeclarationStatement;
        case Kind::ExpressionWithTypeArguments: return leftHandSide | TypeNode;
        case Kind::TypeAssertionExpression: return Unary | Expression | TypeAnnotated;
        case Kind::PrefixUnaryExpression:
        case Kind::PostfixUnaryExpression:
        case Kind::DeleteExpression:
        case Kind::TypeOfExpression:
        case Kind::VoidExpression:
        case Kind::AwaitExpression: return Unary | Expression;
        case Kind::AsExpression:
        case Kind::SatisfiesExpression: return Expression | TypeAnnotated;
        case Kind::BinaryExpression: return Expression | TypeAnnotated;
        case Kind::ConditionalExpression:
        case Kind::YieldExpression:
        case Kind::SpreadElement:
        case Kind::OmittedExpression:
        case Kind::SyntheticExpression: return Expression;

        case Kind::BreakStatement:
        case Kind::ContinueStatement:
        case Kind::DebuggerStatement:
        case Kind::DoStatement:
        case Kind::ExpressionStatement:
        case Kind::EmptyStatement:
        case Kind::ForInStatement:
        case Kind::ForOfStatement:
        case Kind::ForStatement:
        case Kind::IfStatement:
        case Kind::LabeledStatement:
        case Kind::ReturnStatement:
        case Kind::SwitchStatement:
        case Kind::ThrowStatement:
        case Kind::TryStatement:
        case Kind::VariableStatement:
        case Kind::WhileStatement:
        case Kind::WithStatement: return PlainStatement;

        case Kind::ClassDeclaration:
        case Kind::InterfaceDeclaration:
        case Kind::EnumDeclaration:
        case Kind::ModuleDeclaration:
        case Kind::ImportEqualsDeclaration:
        case Kind::NamespaceExportDeclaration: return DeclarationStatement | Declaration | Named;
        case Kind::TypeAliasDeclaration: return DeclarationStatement | Declaration | Named | TypeAnnotated;
        case Kind::ImportDeclaration:
        case Kind::ExportDeclaration: return DeclarationStatement;
        case Kind::ExportAssignment: return DeclarationStatement | TypeAnnotated;

        case Kind::Parameter:
        case Kind::VariableDeclaration:
        case Kind::NamedTupleMember: return Declaration | Named | TypeAnnotated | (k == Kind::NamedTupleMember ? TypeNode : 0u);
        case Kind::TypeParameter:
        case Kind::BindingElement:
        case Kind::EnumMember:
        case Kind::ExportSpecifier:
        case Kind::ImportClause:
        case Kind::ImportSpecifier:
        case Kind::JsxAttribute:
        case Kind::NamespaceImport:
        case Kind::NamespaceExport: return Declaration | Named;
        case Kind::ImportAttribute:
        case Kind::JsxNamespacedName: return Named;
        case Kind::JSDocParameterTag: return Declaration | Named;

        case Kind::AnyKeyword:
        case Kind::UnknownKeyword:
        case Kind::NumberKeyword:
        case Kind::BigIntKeyword:
        case Kind::ObjectKeyword:
        case Kind::BooleanKeyword:
        case Kind::StringKeyword:
        case Kind::SymbolKeyword:
        case Kind::VoidKeyword:
        case Kind::UndefinedKeyword:
        case Kind::NeverKeyword:
        case Kind::IntrinsicKeyword: return TypeNode;
        case Kind::TypePredicate:
        case Kind::ParenthesizedType:
        case Kind::TypeOperator:
        case Kind::OptionalType:
        case Kind::RestType:
        case Kind::MappedType:
        case Kind::JSDocNullableType:
        case Kind::JSDocNonNullableType:
        case Kind::JSDocOptionalType:
        case Kind::JSDocVariadicType: return TypeNode | TypeAnnotated;
        case Kind::JSDocAllType: return TypeNode;
        case Kind::JSDocTypeExpression: return TypeAnnotated;

        case Kind::AbstractKeyword:
        case Kind::AccessorKeyword:
        case Kind::AsyncKeyword:
        case Kind::ConstKeyword:
        case Kind::DeclareKeyword:
        case Kind::DefaultKeyword:
        case Kind::ExportKeyword:
        case Kind::InKeyword:
        case Kind::PublicKeyword:
        case Kind::PrivateKeyword:
        case Kind::ProtectedKeyword:
        case Kind::ReadonlyKeyword:
        case Kind::StaticKeyword:
        case Kind::OutKeyword:
        case Kind::OverrideKeyword: return Modifier;
        default: return k >= Kind::FirstTypeNode && k <= Kind::LastTypeNode ? TypeNode : 0u;
    }
}

constexpr std::size_t kKinds = std::size_t(Kind::Count);
constexpr std::array<std::uint32_t, kKinds> makeKindTable()
{
    std::array<std::uint32_t, kKinds> table{};
    for (std::size_t i = 0; i < kKinds; ++i)
        table[i] = bitsOfKind(Kind(i));
    return table;
}
constexpr std::array<std::uint32_t, kKinds> kKindTable = makeKindTable();

bool has(const Node* n, std::uint32_t bits) noexcept { return n && (kKindTable[std::size_t(n->kind)] & bits) != 0; }

bool isAny(const Node*) noexcept { return false; }
template <class... Rest>
bool isAny(const Node* n, Kind k, Rest... rest) noexcept
{
    return n && (n->kind == k || isAny(n, rest...));
}

/// What TypeScript's "node.name" is; null for a kind that has no "name" there.
Node* nameOf(const Node* n) noexcept { return has(n, KindBits::Named) ? n->name : static_cast<Node*>(nullptr); }

bool contains(NodeList list, const Node* n) noexcept { return std::find(list.begin(), list.end(), n) != list.end(); }

/// A clause's class or interface. (The list of clauses is itself a node in between.)
Node* ownerOfHeritageClause(const Node* clause) noexcept
{
    Node* p = clause->parent;
    while (p && p->kind == Kind::HeritageClause)
        p = p->parent;
    return p;
}

}  // namespace

// ------------------------------------------------------------------ walking ---

namespace {

template <class F>
bool visit(Node* n, F& each)
{
    return n && each(n);
}
template <class F>
bool visit(NodeList list, F& each)
{
    for (Node* n : list)
        if (n && each(n))
            return true;
    return false;
}

template <class F>
bool forEachChildWorker(const Node* n, F& each)
{
    switch (n->kind) {
        case Kind::QualifiedName: return visit(n->expression, each) || visit(n->name, each);
        case Kind::ComputedPropertyName:
        case Kind::Decorator: return visit(n->expression, each);
        case Kind::TypeParameter:
            return visit(n->modifiers, each) || visit(n->name, each) || visit(n->type, each) || visit(n->initializer, each) ||
                   visit(n->expression, each);
        case Kind::Parameter:
            return visit(n->modifiers, each) || visit(n->token, each) || visit(n->name, each) || visit(n->body, each) ||
                   visit(n->type, each) || visit(n->initializer, each);
        case Kind::PropertySignature:
        case Kind::PropertyDeclaration:
        case Kind::VariableDeclaration:
            return visit(n->modifiers, each) || visit(n->name, each) || visit(n->token, each) || visit(n->type, each) ||
                   visit(n->initializer, each);
        case Kind::PropertyAssignment:
        case Kind::ShorthandPropertyAssignment:
            return visit(n->modifiers, each) || visit(n->name, each) || visit(n->token, each) || visit(n->type, each) ||
                   visit(n->initializer, each);
        case Kind::MethodSignature:
        case Kind::MethodDeclaration:
        case Kind::Constructor:
        case Kind::GetAccessor:
        case Kind::SetAccessor:
        case Kind::CallSignature:
        case Kind::ConstructSignature:
        case Kind::FunctionType:
        case Kind::ConstructorType:
        case Kind::FunctionDeclaration:
        case Kind::FunctionExpression:
            return visit(n->modifiers, each) || visit(n->expression, each) || visit(n->name, each) || visit(n->token, each) ||
                   visit(n->typeParameters, each) || visit(n->list, each) || visit(n->type, each) ||
                   visit(n->ext ? n->ext->fullSignature : nullptr, each) || visit(n->body, each);
        case Kind::ArrowFunction:
            return visit(n->modifiers, each) || visit(n->typeParameters, each) || visit(n->list, each) || visit(n->type, each) ||
                   visit(n->ext ? n->ext->fullSignature : nullptr, each) || visit(n->token, each) || visit(n->body, each);
        case Kind::IndexSignature: return visit(n->modifiers, each) || visit(n->list, each) || visit(n->type, each);
        case Kind::ClassStaticBlockDeclaration: return visit(n->modifiers, each) || visit(n->body, each);
        case Kind::TypePredicate: return visit(n->token, each) || visit(n->name, each) || visit(n->type, each);
        case Kind::TypeReference:
        case Kind::TypeQuery: return visit(n->name, each) || visit(n->typeParameters, each);
        case Kind::ArrayType:
        case Kind::OptionalType:
        case Kind::RestType:
        case Kind::ParenthesizedType:
        case Kind::TypeOperator:
        case Kind::JSDocTypeExpression:
        case Kind::JSDocNullableType:
        case Kind::JSDocNonNullableType:
        case Kind::JSDocOptionalType:
        case Kind::JSDocVariadicType:
        case Kind::JSDocTypeTag:
        case Kind::JSDocReturnTag:
        case Kind::JSDocSatisfiesTag:
        case Kind::JSDocThisTag: return visit(n->type, each);
        case Kind::TypeLiteral:
        case Kind::TupleType:
        case Kind::UnionType:
        case Kind::IntersectionType:
        case Kind::ObjectBindingPattern:
        case Kind::ArrayBindingPattern:
        case Kind::ArrayLiteralExpression:
        case Kind::ObjectLiteralExpression:
        case Kind::Block:
        case Kind::ModuleBlock:
        case Kind::CaseBlock:
        case Kind::VariableDeclarationList:
        case Kind::NamedImports:
        case Kind::NamedExports:
        case Kind::ImportAttributes:
        case Kind::JsxAttributes:
        case Kind::DefaultClause:
        case Kind::HeritageClause:
        case Kind::JSDoc: return visit(n->list, each);
        case Kind::SourceFile: return visit(n->list, each) || visit(n->token, each);
        case Kind::NamedTupleMember:
            return visit(n->token, each) || visit(n->name, each) || visit(n->body, each) || visit(n->type, each);
        case Kind::ConditionalType:
            return visit(n->expression, each) || visit(n->type, each) || visit(n->initializer, each) || visit(n->body, each);
        case Kind::InferType:
        case Kind::MetaProperty:
        case Kind::ContinueStatement:
        case Kind::BreakStatement:
        case Kind::NamespaceExportDeclaration:
        case Kind::NamespaceImport:
        case Kind::NamespaceExport:
        case Kind::JsxClosingElement: return visit(n->name, each);
        case Kind::IndexedAccessType: return visit(n->type, each) || visit(n->initializer, each);
        case Kind::MappedType:
            return visit(n->token, each) || visit(n->name, each) || visit(n->expression, each) || visit(n->body, each) ||
                   visit(n->type, each) || visit(n->list, each);
        case Kind::LiteralType:
        case Kind::ParenthesizedExpression:
        case Kind::DeleteExpression:
        case Kind::TypeOfExpression:
        case Kind::VoidExpression:
        case Kind::AwaitExpression:
        case Kind::SpreadElement:
        case Kind::NonNullExpression:
        case Kind::PrefixUnaryExpression:
        case Kind::PostfixUnaryExpression:
        case Kind::ExpressionStatement:
        case Kind::ThrowStatement:
        case Kind::ReturnStatement:
        case Kind::ExternalModuleReference:
        case Kind::JsxSpreadAttribute:
        case Kind::SpreadAssignment:
        case Kind::JSDocAugmentsTag:
        case Kind::JSDocImplementsTag: return visit(n->expression, each);
        case Kind::TemplateLiteralType:
        case Kind::TemplateExpression:
        case Kind::CaseClause: return visit(n->expression, each) || visit(n->list, each);
        case Kind::TemplateLiteralTypeSpan: return visit(n->type, each) || visit(n->name, each);
        case Kind::TemplateSpan:
        case Kind::JsxNamespacedName: return visit(n->expression, each) || visit(n->name, each);
        case Kind::ImportType:
            return visit(n->expression, each) || visit(n->initializer, each) || visit(n->name, each) ||
                   visit(n->typeParameters, each);
        case Kind::BindingElement:
            return visit(n->token, each) || visit(n->expression, each) || visit(n->name, each) || visit(n->initializer, each);
        case Kind::PropertyAccessExpression: return visit(n->expression, each) || visit(n->token, each) || visit(n->name, each);
        case Kind::ElementAccessExpression:
            return visit(n->expression, each) || visit(n->token, each) || visit(n->initializer, each);
        case Kind::BinaryExpression:
            return visit(n->expression, each) || visit(n->type, each) || visit(n->token, each) || visit(n->initializer, each);
        case Kind::CallExpression:
        case Kind::NewExpression:
            return visit(n->expression, each) || visit(n->token, each) || visit(n->typeParameters, each) || visit(n->list, each);
        case Kind::TaggedTemplateExpression:
            return visit(n->expression, each) || visit(n->token, each) || visit(n->typeParameters, each) || visit(n->body, each);
        case Kind::TypeAssertionExpression: return visit(n->type, each) || visit(n->expression, each);
        case Kind::AsExpression:
        case Kind::SatisfiesExpression: return visit(n->expression, each) || visit(n->type, each);
        case Kind::ConditionalExpression:
            return visit(n->expression, each) || visit(n->token, each) || visit(n->initializer, each) || visit(n->name, each) ||
                   visit(n->body, each);
        case Kind::YieldExpression:
        case Kind::JsxExpression: return visit(n->token, each) || visit(n->expression, each);
        case Kind::ClassExpression:
        case Kind::ClassDeclaration:
        case Kind::InterfaceDeclaration:
            return visit(n->modifiers, each) || visit(n->name, each) || visit(n->typeParameters, each) ||
                   visit(heritageClauses(n), each) || visit(n->list, each);
        case Kind::ExpressionWithTypeArguments: return visit(n->expression, each) || visit(n->typeParameters, each);
        case Kind::VariableStatement: return visit(n->modifiers, each) || visit(n->body, each);
        case Kind::IfStatement: return visit(n->expression, each) || visit(n->body, each) || visit(n->initializer, each);
        case Kind::DoStatement: return visit(n->body, each) || visit(n->expression, each);
        case Kind::WhileStatement:
        case Kind::WithStatement:
        case Kind::SwitchStatement: return visit(n->expression, each) || visit(n->body, each);
        case Kind::ForStatement:
            return visit(n->initializer, each) || visit(n->expression, each) || visit(n->type, each) || visit(n->body, each);
        case Kind::ForInStatement:
        case Kind::ForOfStatement:
            return visit(n->token, each) || visit(n->initializer, each) || visit(n->expression, each) || visit(n->body, each);
        case Kind::LabeledStatement:
        case Kind::CatchClause: return visit(n->name, each) || visit(n->body, each);
        case Kind::TryStatement: return visit(n->body, each) || visit(n->initializer, each) || visit(n->expression, each);
        case Kind::TypeAliasDeclaration:
            return visit(n->modifiers, each) || visit(n->name, each) || visit(n->typeParameters, each) || visit(n->type, each);
        case Kind::EnumDeclaration: return visit(n->modifiers, each) || visit(n->name, each) || visit(n->list, each);
        case Kind::EnumMember:
        case Kind::ImportAttribute:
        case Kind::JsxAttribute: return visit(n->name, each) || visit(n->initializer, each);
        case Kind::ModuleDeclaration: return visit(n->modifiers, each) || visit(n->name, each) || visit(n->type, each) || visit(n->body, each);
        case Kind::ImportEqualsDeclaration: return visit(n->modifiers, each) || visit(n->name, each) || visit(n->type, each);
        case Kind::ImportDeclaration:
        case Kind::ExportDeclaration:
            return visit(n->modifiers, each) || visit(n->body, each) || visit(n->expression, each) || visit(n->initializer, each);
        case Kind::ImportClause: return visit(n->name, each) || visit(n->body, each);
        case Kind::ImportSpecifier:
        case Kind::ExportSpecifier: return visit(n->expression, each) || visit(n->name, each);
        case Kind::ExportAssignment: return visit(n->modifiers, each) || visit(n->type, each) || visit(n->expression, each);
        case Kind::MissingDeclaration: return visit(n->modifiers, each);
        case Kind::JsxElement:
        case Kind::JsxFragment: return visit(n->expression, each) || visit(n->list, each) || visit(n->body, each);
        case Kind::JsxOpeningElement:
        case Kind::JsxSelfClosingElement:
            return visit(n->name, each) || visit(n->typeParameters, each) || visit(n->body, each);
        case Kind::JSDocParameterTag: return visit(n->name, each) || visit(n->type, each) || visit(n->initializer, each);
        case Kind::JSDocTemplateTag: return visit(n->type, each) || visit(n->typeParameters, each);
        case Kind::JSDocTypedefTag:
        case Kind::JSDocCallbackTag:
        case Kind::JSDocOverloadTag:
        case Kind::JSDocImportTag:
            return visit(n->name, each) || visit(n->typeParameters, each) || visit(n->list, each) || visit(n->type, each) ||
                   visit(n->body, each) || visit(n->expression, each) || visit(n->initializer, each);
        default: return false;
    }
}

}  // namespace

bool forEachChild(const Node* node, const std::function<bool(Node*)>& each) { return node && forEachChildWorker(node, each); }

bool forEachReturnStatement(Node* body, const std::function<bool(Node*)>& each)
{
    if (!body)
        return false;
    switch (body->kind) {
        case Kind::ReturnStatement: return each(body);
        case Kind::CaseBlock:
        case Kind::Block:
        case Kind::IfStatement:
        case Kind::DoStatement:
        case Kind::WhileStatement:
        case Kind::ForStatement:
        case Kind::ForInStatement:
        case Kind::ForOfStatement:
        case Kind::WithStatement:
        case Kind::SwitchStatement:
        case Kind::CaseClause:
        case Kind::DefaultClause:
        case Kind::LabeledStatement:
        case Kind::TryStatement:
        case Kind::CatchClause: {
            auto next = [&each](Node* child) { return forEachReturnStatement(child, each); };
            return forEachChildWorker(body, next);
        }
        default: return false;
    }
}

void forEachYieldExpression(Node* body, const std::function<void(Node*)>& each)
{
    if (!body)
        return;
    switch (body->kind) {
        case Kind::YieldExpression:
            each(body);
            forEachYieldExpression(body->expression, each);
            return;
        case Kind::EnumDeclaration:
        case Kind::InterfaceDeclaration:
        case Kind::ModuleDeclaration:
        case Kind::TypeAliasDeclaration:
            // These cannot stand in a generator; what is in them is none of its business.
            return;
        default:
            if (isFunctionLike(body)) {
                // A computed name is evaluated outside of the function it names.
                if (body->name && body->name->kind == Kind::ComputedPropertyName)
                    forEachYieldExpression(body->name->expression, each);
            } else if (!isPartOfTypeNode(body)) {
                auto next = [&each](Node* child) {
                    forEachYieldExpression(child, each);
                    return false;
                };
                forEachChildWorker(body, next);
            }
    }
}

// ------------------------------------------------------------------ kinds ---

bool isKeyword(Kind k) { return k >= Kind::FirstKeyword && k <= Kind::LastKeyword; }
bool isTokenKind(Kind k) { return k <= Kind::LastKeyword; }
bool isAssignmentOperator(Kind k) { return k >= Kind::FirstAssignment && k <= Kind::LastAssignment; }
bool isCompoundAssignment(Kind k) { return k >= Kind::FirstCompoundAssignment && k <= Kind::LastCompoundAssignment; }
bool isLogicalOrCoalescingAssignmentOperator(Kind k)
{
    return k == Kind::BarBarEqualsToken || k == Kind::AmpersandAmpersandEqualsToken || k == Kind::QuestionQuestionEqualsToken;
}
bool isLogicalOrCoalescingBinaryOperator(Kind k)
{
    return k == Kind::BarBarToken || k == Kind::AmpersandAmpersandToken || k == Kind::QuestionQuestionToken;
}
bool isEqualityOperatorKind(Kind k) { return k >= Kind::EqualsEqualsToken && k <= Kind::ExclamationEqualsEqualsToken; }
bool isModifierKind(Kind k) { return (kKindTable[std::size_t(k)] & KindBits::Modifier) != 0; }

const char* tokenToString(Kind k)
{
    if (isKeyword(k))
        return keywordText(k);
    static const char* const kPunctuation[] = {
        "{", "}", "(", ")", "[", "]", ".", "...", ";", ",", "?.", "<", "</", ">", "<=", ">=", "==", "!=", "===", "!==", "=>", "+",
        "-", "*", "**", "/", "%", "++", "--", "<<", ">>", ">>>", "&", "|", "^", "!", "~", "&&", "||", "?", ":", "@", "??",
        "`", "#", "=", "+=", "-=", "*=", "**=", "/=", "%=", "<<=", ">>=", ">>>=", "&=", "|=", "||=", "&&=", "?\?=", "^=",
    };
    static_assert(sizeof(kPunctuation) / sizeof(kPunctuation[0]) ==
                      std::size_t(Kind::CaretEqualsToken) - std::size_t(Kind::OpenBraceToken) + 1,
                  "one text for each token from { to ^=");
    if (k >= Kind::OpenBraceToken && k <= Kind::CaretEqualsToken)
        return kPunctuation[std::size_t(k) - std::size_t(Kind::OpenBraceToken)];
    return "";
}

bool isIdentifier(const Node* n) { return isAny(n, Kind::Identifier); }
bool isPrivateIdentifier(const Node* n) { return isAny(n, Kind::PrivateIdentifier); }
bool isMemberName(const Node* n) { return isAny(n, Kind::Identifier, Kind::PrivateIdentifier); }
bool isStringLiteralLike(const Node* n) { return isAny(n, Kind::StringLiteral, Kind::NoSubstitutionTemplateLiteral); }
bool isStringOrNumericLiteralLike(const Node* n) { return isStringLiteralLike(n) || isAny(n, Kind::NumericLiteral); }
bool isSignedNumericLiteral(const Node* n)
{
    return isAny(n, Kind::PrefixUnaryExpression) && (n->op == Kind::PlusToken || n->op == Kind::MinusToken) &&
           isAny(n->expression, Kind::NumericLiteral);
}
bool isLiteralExpression(const Node* n)
{
    return n && n->kind >= Kind::NumericLiteral && n->kind <= Kind::NoSubstitutionTemplateLiteral;
}
bool isPropertyName(const Node* n)
{
    return isAny(n, Kind::Identifier, Kind::PrivateIdentifier, Kind::StringLiteral, Kind::NumericLiteral, Kind::ComputedPropertyName);
}
bool isEntityName(const Node* n) { return isAny(n, Kind::Identifier, Kind::QualifiedName); }
bool isFunctionLike(const Node* n) { return has(n, KindBits::FunctionLike); }
bool isFunctionLikeDeclaration(const Node* n) { return has(n, KindBits::FunctionLikeDeclaration); }
bool isFunctionExpressionOrArrowFunction(const Node* n) { return isAny(n, Kind::FunctionExpression, Kind::ArrowFunction); }
bool isFunctionOrModuleBlock(const Node* n) { return isAny(n, Kind::SourceFile, Kind::ModuleBlock) || isFunctionBlock(n); }
bool isFunctionBlock(const Node* n) { return isAny(n, Kind::Block) && isFunctionLike(n->parent); }
bool isObjectLiteralMethod(const Node* n)
{
    return isAny(n, Kind::MethodDeclaration) && isAny(n->parent, Kind::ObjectLiteralExpression);
}
bool isObjectLiteralOrClassExpressionMethodOrAccessor(const Node* n)
{
    return isMethodOrAccessor(n) && isAny(n->parent, Kind::ObjectLiteralExpression, Kind::ClassExpression);
}
bool isMethodOrAccessor(const Node* n) { return isAny(n, Kind::MethodDeclaration, Kind::GetAccessor, Kind::SetAccessor); }
bool isAccessor(const Node* n) { return isAny(n, Kind::GetAccessor, Kind::SetAccessor); }
bool isClassLike(const Node* n) { return isAny(n, Kind::ClassDeclaration, Kind::ClassExpression); }
bool isClassElement(const Node* n) { return has(n, KindBits::ClassElement); }
bool isClassOrInterfaceLike(const Node* n) { return isClassLike(n) || isAny(n, Kind::InterfaceDeclaration); }
bool isObjectTypeDeclaration(const Node* n) { return isClassOrInterfaceLike(n) || isAny(n, Kind::TypeLiteral); }
bool isTypeElement(const Node* n) { return has(n, KindBits::TypeElement); }
bool isObjectLiteralElementLike(const Node* n) { return has(n, KindBits::ObjectLiteralElement); }
bool isTypeNode(const Node* n) { return has(n, KindBits::TypeNode); }
bool isBindingPattern(const Node* n) { return isAny(n, Kind::ObjectBindingPattern, Kind::ArrayBindingPattern); }
bool isAssignmentPattern(const Node* n) { return isAny(n, Kind::ArrayLiteralExpression, Kind::ObjectLiteralExpression); }
bool isArrayBindingElement(const Node* n) { return isAny(n, Kind::BindingElement, Kind::OmittedExpression); }
bool isStatement(const Node* n)
{
    if (has(n, KindBits::PlainStatement | KindBits::DeclarationStatement))
        return true;
    // A block is a statement unless it is the body of a function or a part of "try".
    return isAny(n, Kind::Block) && !isAny(n->parent, Kind::TryStatement, Kind::CatchClause) && !isFunctionBlock(n);
}
bool isDeclaration(const Node* n)
{
    if (isAny(n, Kind::TypeParameter))
        return !isAny(n->parent, Kind::JSDocTemplateTag) || isInJSFile(n);
    return has(n, KindBits::Declaration);
}
bool isDeclarationStatement(const Node* n) { return has(n, KindBits::DeclarationStatement); }
bool isExpression(const Node* n) { return has(n, KindBits::Expression); }
bool isLeftHandSideExpression(const Node* n) { return has(n, KindBits::LeftHandSide); }
bool isUnaryExpression(const Node* n) { return has(n, KindBits::Unary); }
bool isAssertionExpression(const Node* n) { return isAny(n, Kind::TypeAssertionExpression, Kind::AsExpression); }
bool isConstTypeReference(const Node* type)
{
    return isAny(type, Kind::TypeReference) && isIdentifier(type->name) && textIs(type->name, "const") && type->typeParameters.empty();
}
bool isConstAssertion(const Node* n) { return isAssertionExpression(n) && isConstTypeReference(n->type); }
bool isIterationStatement(const Node* n, bool lookInLabeledStatements)
{
    for (; lookInLabeledStatements && isAny(n, Kind::LabeledStatement); n = n->body) {
    }
    return isAny(n, Kind::ForStatement, Kind::ForInStatement, Kind::ForOfStatement, Kind::DoStatement, Kind::WhileStatement);
}
bool isBlockScope(const Node* n, const Node* parent)
{
    if (!n)
        return false;
    switch (n->kind) {
        case Kind::SourceFile:
        case Kind::CaseBlock:
        case Kind::CatchClause:
        case Kind::ModuleDeclaration:
        case Kind::ForStatement:
        case Kind::ForInStatement:
        case Kind::ForOfStatement:
        case Kind::Constructor:
        case Kind::MethodDeclaration:
        case Kind::GetAccessor:
        case Kind::SetAccessor:
        case Kind::FunctionDeclaration:
        case Kind::FunctionExpression:
        case Kind::ArrowFunction:
        case Kind::PropertyDeclaration:
        case Kind::ClassStaticBlockDeclaration: return true;
        case Kind::Block:
            // The body of a function has the scope of the function: parameters and variables are in one.
            return !isFunctionLike(parent) && !isAny(parent, Kind::ClassStaticBlockDeclaration);
        default: return false;
    }
}
bool isForInOrOfStatement(const Node* n) { return isAny(n, Kind::ForInStatement, Kind::ForOfStatement); }
bool isPropertyAccessOrQualifiedName(const Node* n) { return isAny(n, Kind::PropertyAccessExpression, Kind::QualifiedName); }
bool isCallOrNewExpression(const Node* n) { return isAny(n, Kind::CallExpression, Kind::NewExpression); }
bool isCallOrConstructSignatureDeclaration(const Node* n) { return isAny(n, Kind::CallSignature, Kind::ConstructSignature); }
bool isAccessExpression(const Node* n) { return isAny(n, Kind::PropertyAccessExpression, Kind::ElementAccessExpression); }
bool isPropertyAccessChain(const Node* n) { return isAny(n, Kind::PropertyAccessExpression) && isOptionalChain(n); }
bool isElementAccessChain(const Node* n) { return isAny(n, Kind::ElementAccessExpression) && isOptionalChain(n); }
bool isCallChain(const Node* n) { return isAny(n, Kind::CallExpression) && isOptionalChain(n); }
bool isOptionalChain(const Node* n)
{
    return n && (n->flags & NodeFlags::OptionalChain) &&
           isAny(n, Kind::PropertyAccessExpression, Kind::ElementAccessExpression, Kind::CallExpression, Kind::NonNullExpression);
}
bool isOptionalChainRoot(const Node* n) { return isOptionalChain(n) && n->kind != Kind::NonNullExpression && n->token; }
bool isExpressionOfOptionalChainRoot(const Node* n)
{
    return n && isOptionalChainRoot(n->parent) && n->parent->expression == n;
}
bool isOutermostOptionalChain(const Node* n)
{
    // The end of a chain is where the next access is none of it, starts a new one ("a?.b?.c") or has it as an argument.
    return n && (!isOptionalChain(n->parent) || isOptionalChainRoot(n->parent) || n != n->parent->expression);
}
bool isNullishCoalesce(const Node* n) { return isAny(n, Kind::BinaryExpression) && n->token->kind == Kind::QuestionQuestionToken; }
bool isJsxElementLike(const Node* n) { return isAny(n, Kind::JsxElement, Kind::JsxSelfClosingElement, Kind::JsxFragment); }
bool isJsxOpeningLikeElement(const Node* n) { return isAny(n, Kind::JsxOpeningElement, Kind::JsxSelfClosingElement); }
bool isJsxAttributeLike(const Node* n) { return isAny(n, Kind::JsxAttribute, Kind::JsxSpreadAttribute); }
bool isJsxCallLike(const Node* n) { return isJsxOpeningLikeElement(n) || isAny(n, Kind::JsxOpeningFragment); }
bool isIntrinsicJsxName(std::string_view name)
{
    return !name.empty() && ((name[0] >= 'a' && name[0] <= 'z') || name.find('-') != std::string_view::npos);
}
bool isJsxIntrinsicTagName(const Node* tagName)
{
    return (isIdentifier(tagName) && isIntrinsicJsxName(str(tagName->text))) || isAny(tagName, Kind::JsxNamespacedName);
}
bool isParameterPropertyDeclaration(const Node* n, const Node* parent)
{
    return isAny(n, Kind::Parameter) && hasSyntacticModifier(n, ModifierFlags::ParameterPropertyModifier) &&
           isAny(parent, Kind::Constructor);
}
bool isAutoAccessorPropertyDeclaration(const Node* n) { return isAny(n, Kind::PropertyDeclaration) && hasAccessorModifier(n); }
bool isPropertyDeclarationLike(const Node* n) { return isAny(n, Kind::PropertyDeclaration, Kind::PropertySignature); }
bool isPrivateIdentifierClassElementDeclaration(const Node* n)
{
    return (isAny(n, Kind::PropertyDeclaration) || isMethodOrAccessor(n)) && isPrivateIdentifier(n->name);
}
bool isNamedDeclaration(const Node* n) { return nameOf(n) != nullptr; }
bool isImportOrExportSpecifier(const Node* n) { return isAny(n, Kind::ImportSpecifier, Kind::ExportSpecifier); }
bool isTypeOnlyImportDeclaration(const Node* n)
{
    if (!n)
        return false;
    switch (n->kind) {
        case Kind::ImportSpecifier: return n->op == Kind::TypeKeyword || n->parent->parent->op == Kind::TypeKeyword;
        case Kind::NamespaceImport: return n->parent->op == Kind::TypeKeyword;
        case Kind::ImportClause:
        case Kind::ImportEqualsDeclaration: return n->op == Kind::TypeKeyword;
        default: return false;
    }
}
bool isTypeOnlyExportDeclaration(const Node* n)
{
    if (!n)
        return false;
    switch (n->kind) {
        case Kind::ExportSpecifier: return n->op == Kind::TypeKeyword || n->parent->parent->op == Kind::TypeKeyword;
        case Kind::ExportDeclaration: return n->op == Kind::TypeKeyword && n->expression && !n->body;
        case Kind::NamespaceExport: return n->parent->op == Kind::TypeKeyword;
        default: return false;
    }
}
bool isTypeOnlyImportOrExportDeclaration(const Node* n) { return isTypeOnlyImportDeclaration(n) || isTypeOnlyExportDeclaration(n); }

namespace {
bool isPartOfTypeExpressionWithTypeArguments(const Node* n)
{
    return isAny(n->parent, Kind::JSDocImplementsTag, Kind::JSDocAugmentsTag) ||
           (isAny(n->parent, Kind::HeritageClause) && !isExpressionWithTypeArgumentsInClassExtendsClause(n));
}
bool isJSXTagName(const Node* n)
{
    return isAny(n->parent, Kind::JsxOpeningElement, Kind::JsxSelfClosingElement, Kind::JsxClosingElement) && n->parent->name == n;
}
}  // namespace

bool isPartOfTypeNode(const Node* n)
{
    if (!n)
        return false;
    if (n->kind >= Kind::FirstTypeNode && n->kind <= Kind::LastTypeNode)
        return true;
    switch (n->kind) {
        case Kind::AnyKeyword:
        case Kind::UnknownKeyword:
        case Kind::NumberKeyword:
        case Kind::BigIntKeyword:
        case Kind::StringKeyword:
        case Kind::BooleanKeyword:
        case Kind::SymbolKeyword:
        case Kind::ObjectKeyword:
        case Kind::UndefinedKeyword:
        case Kind::NullKeyword:
        case Kind::NeverKeyword: return true;
        case Kind::VoidKeyword: return !isAny(n->parent, Kind::VoidExpression);
        case Kind::ExpressionWithTypeArguments: return isPartOfTypeExpressionWithTypeArguments(n);
        case Kind::TypeParameter: return isAny(n->parent, Kind::MappedType, Kind::InferType);
        case Kind::Identifier:
            // On the right of a dot a name is a type when the whole is.
            if (isPropertyAccessOrQualifiedName(n->parent) && n->parent->name == n)
                n = n->parent;
            break;
        case Kind::QualifiedName:
        case Kind::PropertyAccessExpression:
        case Kind::ThisKeyword: break;
        default: return false;
    }
    const Node* parent = n->parent;
    if (!parent || parent->kind == Kind::TypeQuery)
        return false;
    if (parent->kind == Kind::ImportType)
        return parent->op != Kind::TypeOfKeyword;
    // Not "isPartOfTypeNode(parent)": in "let a: typeof A.B" the name "A.B" is no type.
    if (parent->kind >= Kind::FirstTypeNode && parent->kind <= Kind::LastTypeNode)
        return true;
    switch (parent->kind) {
        case Kind::ExpressionWithTypeArguments: return isPartOfTypeExpressionWithTypeArguments(parent);
        case Kind::TypeParameter:
        case Kind::JSDocTemplateTag:
        case Kind::PropertyDeclaration:
        case Kind::PropertySignature:
        case Kind::Parameter:
        case Kind::VariableDeclaration:
        case Kind::FunctionDeclaration:
        case Kind::FunctionExpression:
        case Kind::ArrowFunction:
        case Kind::Constructor:
        case Kind::MethodDeclaration:
        case Kind::MethodSignature:
        case Kind::GetAccessor:
        case Kind::SetAccessor:
        case Kind::CallSignature:
        case Kind::ConstructSignature:
        case Kind::IndexSignature:
        case Kind::TypeAssertionExpression: return n == parent->type;
        case Kind::CallExpression:
        case Kind::NewExpression:
        case Kind::TaggedTemplateExpression: return contains(parent->typeArguments(), n);
        default: return false;
    }
}
bool isPartOfTypeQuery(const Node* n)
{
    while (isEntityName(n))
        n = n->parent;
    return isAny(n, Kind::TypeQuery);
}
bool isInTypeQuery(const Node* n) { return isPartOfTypeQuery(n); }
bool isPartOfTypeOnlyImportOrExportDeclaration(const Node* n)
{
    for (; n; n = n->parent)
        if (isTypeOnlyImportOrExportDeclaration(n))
            return true;
    return false;
}
bool isPartOfParameterDeclaration(const Node* n) { return isAny(getRootDeclaration(mut(n)), Kind::Parameter); }

bool isExpressionNode(const Node* n)
{
    if (!n)
        return false;
    switch (n->kind) {
        case Kind::SuperKeyword:
        case Kind::NullKeyword:
        case Kind::TrueKeyword:
        case Kind::FalseKeyword:
        case Kind::RegularExpressionLiteral:
        case Kind::ArrayLiteralExpression:
        case Kind::ObjectLiteralExpression:
        case Kind::PropertyAccessExpression:
        case Kind::ElementAccessExpression:
        case Kind::CallExpression:
        case Kind::NewExpression:
        case Kind::TaggedTemplateExpression:
        case Kind::AsExpression:
        case Kind::TypeAssertionExpression:
        case Kind::SatisfiesExpression:
        case Kind::NonNullExpression:
        case Kind::ParenthesizedExpression:
        case Kind::FunctionExpression:
        case Kind::ClassExpression:
        case Kind::ArrowFunction:
        case Kind::VoidExpression:
        case Kind::DeleteExpression:
        case Kind::TypeOfExpression:
        case Kind::PrefixUnaryExpression:
        case Kind::PostfixUnaryExpression:
        case Kind::BinaryExpression:
        case Kind::ConditionalExpression:
        case Kind::SpreadElement:
        case Kind::TemplateExpression:
        case Kind::OmittedExpression:
        case Kind::JsxElement:
        case Kind::JsxSelfClosingElement:
        case Kind::JsxFragment:
        case Kind::YieldExpression:
        case Kind::AwaitExpression: return true;
        case Kind::MetaProperty: return !isImportCall(n->parent) || n->parent->expression != n;
        case Kind::ExpressionWithTypeArguments: return !isAny(n->parent, Kind::HeritageClause, Kind::JSDocAugmentsTag);
        case Kind::QualifiedName:
            while (isAny(n->parent, Kind::QualifiedName))
                n = n->parent;
            return isAny(n->parent, Kind::TypeQuery) || isJSXTagName(n);
        case Kind::PrivateIdentifier:
            return isAny(n->parent, Kind::BinaryExpression) && n->parent->expression == n &&
                   n->parent->token->kind == Kind::InKeyword;
        case Kind::Identifier:
            if (isAny(n->parent, Kind::TypeQuery) || isJSXTagName(n))
                return true;
            return isInExpressionContext(n);
        case Kind::NumericLiteral:
        case Kind::BigIntLiteral:
        case Kind::StringLiteral:
        case Kind::NoSubstitutionTemplateLiteral:
        case Kind::ThisKeyword: return isInExpressionContext(n);
        default: return false;
    }
}
bool isInExpressionContext(const Node* n)
{
    const Node* parent = n ? n->parent : nullptr;
    if (!parent)
        return false;
    switch (parent->kind) {
        case Kind::VariableDeclaration:
        case Kind::Parameter:
        case Kind::PropertyDeclaration:
        case Kind::PropertySignature:
        case Kind::EnumMember:
        case Kind::PropertyAssignment:
        case Kind::BindingElement:
        case Kind::ShorthandPropertyAssignment: return parent->initializer == n;
        case Kind::ExpressionStatement:
        case Kind::IfStatement:
        case Kind::DoStatement:
        case Kind::WhileStatement:
        case Kind::ReturnStatement:
        case Kind::WithStatement:
        case Kind::SwitchStatement:
        case Kind::CaseClause:
        case Kind::ThrowStatement:
        case Kind::TypeAssertionExpression:
        case Kind::AsExpression:
        case Kind::SatisfiesExpression:
        case Kind::TemplateSpan:
        case Kind::ComputedPropertyName: return parent->expression == n;
        case Kind::ForStatement:
            return (parent->initializer == n && n->kind != Kind::VariableDeclarationList) || parent->expression == n || parent->type == n;
        case Kind::ForInStatement:
        case Kind::ForOfStatement:
            return (parent->initializer == n && n->kind != Kind::VariableDeclarationList) || parent->expression == n;
        case Kind::Decorator:
        case Kind::JsxExpression:
        case Kind::JsxSpreadAttribute:
        case Kind::SpreadAssignment: return true;
        case Kind::ExpressionWithTypeArguments: return parent->expression == n && !isPartOfTypeNode(parent);
        default: return isExpressionNode(parent);
    }
}
bool isDottedName(const Node* n)
{
    while (isAny(n, Kind::PropertyAccessExpression, Kind::ParenthesizedExpression))
        n = n->expression;
    return isAny(n, Kind::Identifier, Kind::ThisKeyword, Kind::SuperKeyword, Kind::MetaProperty);
}
bool isEntityNameExpression(const Node* n) { return isIdentifier(n) || isPropertyAccessEntityNameExpression(n); }
bool isPropertyAccessEntityNameExpression(const Node* n)
{
    return isAny(n, Kind::PropertyAccessExpression) && isIdentifier(n->name) && isEntityNameExpression(n->expression);
}
bool isPushOrUnshiftIdentifier(const Node* n) { return isIdentifier(n) && (textIs(n, "push") || textIs(n, "unshift")); }
bool isRightSideOfQualifiedNameOrPropertyAccess(const Node* n)
{
    return n && isAny(n->parent, Kind::QualifiedName, Kind::PropertyAccessExpression, Kind::MetaProperty) && n->parent->name == n;
}
bool isExpressionWithTypeArgumentsInClassExtendsClause(const Node* n)
{
    return isAny(n, Kind::ExpressionWithTypeArguments) && isAny(n->parent, Kind::HeritageClause) &&
           n->parent->op == Kind::ExtendsKeyword && isClassLike(ownerOfHeritageClause(n->parent));
}
bool isInJSFile(const Node* n) { return n && (n->flags & NodeFlags::JavaScriptFile); }
bool isInJsonFile(const Node* n) { return n && isJsonSourceFile(getSourceFileOfNode(n)); }
bool isSourceFileJS(const SourceFile* f) { return f && (f->scriptKind == ScriptKind::JS || f->scriptKind == ScriptKind::JSX); }
bool isJsonSourceFile(const SourceFile* f) { return f && f->scriptKind == ScriptKind::JSON; }
bool isExternalModule(const SourceFile* f) { return f && f->externalModuleIndicator; }
bool isExternalOrCommonJsModule(const SourceFile* f) { return f && (f->externalModuleIndicator || f->commonJsModuleIndicator); }
bool isImplicitlyExportedJSDocDeclaration(const Node* n)
{
    return isAny(n, Kind::TypeAliasDeclaration, Kind::ModuleDeclaration) && (n->flags & NodeFlags::Reparsed) &&
           isInJSFile(n) && n->parent->is(Kind::SourceFile) && isExternalOrCommonJsModule(getSourceFileOfNode(n));
}
bool isGlobalSourceFile(const Node* n) { return isAny(n, Kind::SourceFile) && !isExternalOrCommonJsModule(getSourceFileOfNode(n)); }
bool isExternalModuleImportEqualsDeclaration(const Node* n)
{
    return isAny(n, Kind::ImportEqualsDeclaration) && isExternalModuleReference(n->type);
}
bool isInternalModuleImportEqualsDeclaration(const Node* n)
{
    return isAny(n, Kind::ImportEqualsDeclaration) && !isExternalModuleReference(n->type);
}
bool isExternalModuleReference(const Node* n) { return isAny(n, Kind::ExternalModuleReference); }
bool isRequireCall(const Node* n, bool requireStringLiteralLikeArgument)
{
    return isAny(n, Kind::CallExpression) && isIdentifier(n->expression) && textIs(n->expression, "require") && n->list.size() == 1 &&
           (!requireStringLiteralLikeArgument || isStringLiteralLike(n->list[0]));
}
bool isVariableDeclarationInitializedToRequire(const Node* n)
{
    // (A type on it makes it an ordinary variable. "require('x').y" is one too, since TypeScript 7.)
    return isInJSFile(n) && n->kind == Kind::VariableDeclaration && !n->type && isRequireCall(n->initializer, true);
}
bool isImportCall(const Node* n)
{
    if (!isAny(n, Kind::CallExpression))
        return false;
    const Node* e = n->expression;
    return isAny(e, Kind::ImportKeyword) || (isAny(e, Kind::MetaProperty) && e->op == Kind::ImportKeyword && (textIs(e->name, "defer") || textIs(e->name, "source")));
}
bool isSuperCall(const Node* n) { return isAny(n, Kind::CallExpression) && isAny(n->expression, Kind::SuperKeyword); }
bool isSuperProperty(const Node* n) { return isAccessExpression(n) && isAny(n->expression, Kind::SuperKeyword); }
bool isAmbientModule(const Node* n)
{
    return isAny(n, Kind::ModuleDeclaration) && (isAny(n->name, Kind::StringLiteral) || isGlobalScopeAugmentation(n));
}
bool isGlobalScopeAugmentation(const Node* n)
{
    return isAny(n, Kind::ModuleDeclaration) && (n->flags & NodeFlags::GlobalAugmentation);
}
bool isModuleAugmentationExternal(const Node* n)
{
    // An ambient module is an augmentation when it is at the top of a module, or in an ambient module at the top of a script.
    const Node* parent = n ? n->parent : nullptr;
    if (isAny(parent, Kind::SourceFile))
        return isExternalModule(getSourceFileOfNode(parent));
    return isAny(parent, Kind::ModuleBlock) && isAmbientModule(parent->parent) && isAny(parent->parent->parent, Kind::SourceFile) &&
           !isExternalModule(getSourceFileOfNode(parent));
}
bool isExternalModuleAugmentation(const Node* n) { return isAmbientModule(n) && isModuleAugmentationExternal(n); }
bool isModuleWithStringLiteralName(const Node* n) { return isAny(n, Kind::ModuleDeclaration) && isAny(n->name, Kind::StringLiteral); }
bool isShorthandAmbientModuleSymbol(const Symbol* s)
{
    return s && isAny(s->valueDeclaration, Kind::ModuleDeclaration) && !s->valueDeclaration->body;
}
bool isEffectiveExternalModule(const SourceFile* f, const CompilerOptions& o)
{
    if (isExternalModule(f))
        return true;
    const ModuleKind kind = getEmitModuleKind(o);
    return f && f->commonJsModuleIndicator && (kind == ModuleKind::CommonJS || (kind >= ModuleKind::Node16 && kind <= ModuleKind::NodeNext));
}
bool isConstantVariableDeclaration(const Node* n) { return isAny(n, Kind::VariableDeclaration) && isVarConst(n); }
bool isEnumConst(const Node* n) { return n && (getCombinedModifierFlags(n) & ModifierFlags::Const); }
bool isEnumDeclaration(const Node* n) { return isAny(n, Kind::EnumDeclaration); }
bool isCatchClauseVariableDeclarationOrBindingElement(const Node* n)
{
    const Node* root = getRootDeclaration(mut(n));
    return isAny(root, Kind::VariableDeclaration) && isAny(root->parent, Kind::CatchClause);
}
bool isGeneratorFunction(const Node* n)
{
    return isAny(n, Kind::FunctionDeclaration, Kind::FunctionExpression, Kind::MethodDeclaration) && n->expression;
}
unsigned getFunctionFlags(const Node* n)
{
    if (!n)
        return FunctionFlags::Invalid;
    unsigned flags = FunctionFlags::Normal;
    if (isGeneratorFunction(n))
        flags |= FunctionFlags::Generator;
    if (isAny(n, Kind::FunctionDeclaration, Kind::FunctionExpression, Kind::MethodDeclaration, Kind::ArrowFunction) &&
        hasSyntacticModifier(n, ModifierFlags::Async))
        flags |= FunctionFlags::Async;
    if (!isFunctionLike(n) || !n->body)
        flags |= FunctionFlags::Invalid;
    return flags;
}

// ------------------------------------------------------------------ modifiers ---

bool hasModifier(const Node* n, std::uint32_t flags) { return (getSyntacticModifierFlags(n) & flags) != 0; }
bool hasSyntacticModifier(const Node* n, std::uint32_t flags) { return (getSyntacticModifierFlags(n) & flags) != 0; }
bool hasEffectiveModifier(const Node* n, std::uint32_t flags) { return (getEffectiveModifierFlags(n) & flags) != 0; }
std::uint32_t getSyntacticModifierFlags(const Node* n)
{
    if (!n)
        return 0;
    // In "namespace a.b {}" the inner one is exported without saying so.
    return n->modifierFlags | (n->flags & NodeFlags::NestedNamespace ? std::uint32_t(ModifierFlags::Export) : 0u);
}
std::uint32_t getEffectiveModifierFlags(const Node* n) { return getSyntacticModifierFlags(n); }
std::uint32_t modifierToFlag(Kind k)
{
    switch (k) {
        case Kind::StaticKeyword: return ModifierFlags::Static;
        case Kind::PublicKeyword: return ModifierFlags::Public;
        case Kind::ProtectedKeyword: return ModifierFlags::Protected;
        case Kind::PrivateKeyword: return ModifierFlags::Private;
        case Kind::AbstractKeyword: return ModifierFlags::Abstract;
        case Kind::AccessorKeyword: return ModifierFlags::Accessor;
        case Kind::ExportKeyword: return ModifierFlags::Export;
        case Kind::DeclareKeyword: return ModifierFlags::Ambient;
        case Kind::ConstKeyword: return ModifierFlags::Const;
        case Kind::DefaultKeyword: return ModifierFlags::Default;
        case Kind::AsyncKeyword: return ModifierFlags::Async;
        case Kind::ReadonlyKeyword: return ModifierFlags::Readonly;
        case Kind::OverrideKeyword: return ModifierFlags::Override;
        case Kind::InKeyword: return ModifierFlags::In;
        case Kind::OutKeyword: return ModifierFlags::Out;
        case Kind::Decorator: return ModifierFlags::Decorator;
        default: return ModifierFlags::None;
    }
}
bool hasStaticModifier(const Node* n) { return hasSyntacticModifier(n, ModifierFlags::Static); }
bool hasOverrideModifier(const Node* n) { return hasEffectiveModifier(n, ModifierFlags::Override); }
bool hasAbstractModifier(const Node* n) { return hasSyntacticModifier(n, ModifierFlags::Abstract); }
bool hasAmbientModifier(const Node* n) { return hasSyntacticModifier(n, ModifierFlags::Ambient); }
bool hasAccessorModifier(const Node* n) { return hasSyntacticModifier(n, ModifierFlags::Accessor); }
bool hasReadonlyModifier(const Node* n) { return hasEffectiveModifier(n, ModifierFlags::Readonly); }
bool isStatic(const Node* n)
{
    return (isClassElement(n) && hasStaticModifier(n)) || isAny(n, Kind::ClassStaticBlockDeclaration);
}
bool hasDecorators(const Node* n)
{
    if (n)
        for (const Node* m : n->modifiers)
            if (m->kind == Kind::Decorator)
                return true;
    return false;
}
namespace {
template <class F>
std::uint32_t getCombinedFlags(const Node* n, F&& flagsOf)
{
    if (isAny(n, Kind::BindingElement))
        n = walkUpBindingElementsAndPatterns(mut(n));
    if (!n)
        return 0;
    std::uint32_t flags = flagsOf(n);
    if (n->kind == Kind::VariableDeclaration)
        n = n->parent;
    if (isAny(n, Kind::VariableDeclarationList)) {
        flags |= flagsOf(n);
        n = n->parent;
    }
    if (isAny(n, Kind::VariableStatement))
        flags |= flagsOf(n);
    return flags;
}
}  // namespace

std::uint32_t getCombinedNodeFlags(const Node* n)
{
    return getCombinedFlags(n, [](const Node* x) { return x->flags; });
}
std::uint32_t getCombinedModifierFlags(const Node* n)
{
    return getCombinedFlags(n, [](const Node* x) { return getEffectiveModifierFlags(x); });
}
bool isVarConst(const Node* n)
{
    const std::uint32_t scoped = getCombinedNodeFlags(n) & NodeFlags::BlockScoped;
    return scoped == NodeFlags::Const || scoped == NodeFlags::Using || scoped == NodeFlags::AwaitUsing;
}
bool isVarConstLike(const Node* n) { return isVarConst(n); }
bool isVarConstOnly(const Node* n) { return (getCombinedNodeFlags(n) & NodeFlags::BlockScoped) == NodeFlags::Const; }
bool isVarUsing(const Node* n) { return (getCombinedNodeFlags(n) & NodeFlags::BlockScoped) == NodeFlags::Using; }
bool isVarAwaitUsing(const Node* n) { return (getCombinedNodeFlags(n) & NodeFlags::BlockScoped) == NodeFlags::AwaitUsing; }
bool isLet(const Node* n) { return (getCombinedNodeFlags(n) & NodeFlags::BlockScoped) == NodeFlags::Let; }
bool isBlockOrCatchScoped(const Node* n)
{
    return (getCombinedNodeFlags(n) & NodeFlags::BlockScoped) != 0 || isCatchClauseVariableDeclarationOrBindingElement(n);
}

// ------------------------------------------------------------------ parts of declarations ---

namespace {

/// The name an access writes: "x" of "a.x" and of a["x"]; null when it is computed.
Node* getElementOrPropertyAccessName(const Node* access) noexcept
{
    if (isAny(access, Kind::PropertyAccessExpression))
        return access->name;
    if (!isAny(access, Kind::ElementAccessExpression))
        return nullptr;
    Node* argument = skipParentheses(access->initializer);
    return isStringOrNumericLiteralLike(argument) ? argument : nullptr;
}
/// The same, or the whole access when it is computed: "isDynamicName" says yes to that.
Node* getElementOrPropertyAccessArgumentExpressionOrName(const Node* access) noexcept
{
    Node* name = getElementOrPropertyAccessName(access);
    return name ? name : mut(access);
}

Node* getAssignedName(const Node* n)
{
    const Node* parent = n->parent;
    if (isAny(parent, Kind::PropertyAssignment, Kind::BindingElement))
        return parent->name;
    if (isAny(parent, Kind::BinaryExpression) && parent->initializer == n) {
        if (isIdentifier(parent->expression))
            return parent->expression;
        if (isAccessExpression(parent->expression))
            return getElementOrPropertyAccessArgumentExpressionOrName(parent->expression);
    } else if (isAny(parent, Kind::VariableDeclaration) && isIdentifier(parent->name)) {
        return parent->name;
    }
    return nullptr;
}

}  // namespace

Node* getNonAssignedNameOfDeclaration(const Node* n)
{
    if (!n)
        return nullptr;
    switch (n->kind) {
        case Kind::Identifier: return mut(n);
        case Kind::CallExpression:
        case Kind::BinaryExpression:
            switch (getAssignmentDeclarationKind(n)) {
                case AssignmentDeclarationKind::ExportsProperty:
                case AssignmentDeclarationKind::ThisProperty:
                case AssignmentDeclarationKind::Property:
                case AssignmentDeclarationKind::PrototypeProperty:
                    return getElementOrPropertyAccessArgumentExpressionOrName(n->expression);
                case AssignmentDeclarationKind::ObjectDefinePropertyValue:
                case AssignmentDeclarationKind::ObjectDefinePropertyExports:
                case AssignmentDeclarationKind::ObjectDefinePrototypeProperty: return n->list[1];
                default: return nullptr;
            }
        case Kind::ExportAssignment: return isIdentifier(n->expression) ? n->expression : static_cast<Node*>(nullptr);
        case Kind::ElementAccessExpression: return getElementOrPropertyAccessName(n);
        default: return nameOf(n);
    }
}
Node* getNameOfDeclaration(const Node* n)
{
    if (Node* name = getNonAssignedNameOfDeclaration(n))
        return name;
    return isAny(n, Kind::FunctionExpression, Kind::ArrowFunction, Kind::ClassExpression) ? getAssignedName(n) : nullptr;
}
bool isDynamicName(const Node* name)
{
    if (!isAny(name, Kind::ComputedPropertyName, Kind::ElementAccessExpression))
        return false;
    const Node* e = name->kind == Kind::ElementAccessExpression ? skipParentheses(name->initializer) : name->expression;
    return !isStringOrNumericLiteralLike(e) && !isSignedNumericLiteral(e);
}
bool hasDynamicName(const Node* declaration) { return isDynamicName(getNameOfDeclaration(declaration)); }
bool isLateVisibilityPaintedStatement(const Node* n)
{
    return isAny(n, Kind::ImportDeclaration, Kind::ImportEqualsDeclaration, Kind::VariableStatement, Kind::ClassDeclaration,
                 Kind::FunctionDeclaration, Kind::ModuleDeclaration, Kind::TypeAliasDeclaration, Kind::InterfaceDeclaration,
                 Kind::EnumDeclaration);
}

Atom getPropertyNameForPropertyNameNode(const Node* name)
{
    if (!name)
        return nullptr;
    switch (name->kind) {
        case Kind::Identifier:
        case Kind::PrivateIdentifier:
        case Kind::StringLiteral:
        case Kind::NoSubstitutionTemplateLiteral:
        case Kind::NumericLiteral:
        case Kind::BigIntLiteral: return name->text;
        case Kind::ComputedPropertyName: {
            const Node* e = name->expression;
            if (isStringOrNumericLiteralLike(e))
                return e->text;
            if (isSignedNumericLiteral(e))
                return e->op == Kind::MinusToken ? intern(std::string("-").append(str(e->expression->text))) : e->expression->text;
            return nullptr;
        }
        case Kind::JsxNamespacedName: return getTextOfPropertyName(name);
        default: return nullptr;
    }
}
Atom getTextOfPropertyName(const Node* name)
{
    if (!name)
        return nullptr;
    switch (name->kind) {
        case Kind::ComputedPropertyName: return isStringOrNumericLiteralLike(name->expression) ? name->expression->text : static_cast<Atom>(nullptr);
        case Kind::JsxNamespacedName:
            return intern(std::string(str(name->expression->text)).append(":").append(str(name->name->text)));
        default: return name->text;
    }
}
std::string declarationNameToString(const Node* name)
{
    return !name || name->pos == name->end ? "(Missing)" : std::string(getTextOfNode(name));
}
std::string entityNameToString(const Node* name)
{
    if (!name)
        return std::string();
    switch (name->kind) {
        case Kind::ThisKeyword: return "this";
        case Kind::QualifiedName:
        case Kind::PropertyAccessExpression: return entityNameToString(name->expression) + "." + entityNameToString(name->name);
        case Kind::JsxNamespacedName: return entityNameToString(name->expression) + ":" + entityNameToString(name->name);
        default: return name->pos == name->end ? std::string(str(name->text)) : std::string(getTextOfNode(name));
    }
}

Node* getEffectiveTypeAnnotationNode(const Node* n)
{
    // (In a JavaScript file the parser has put the type of a JSDoc comment where a type annotation would be.)
    return has(n, KindBits::TypeAnnotated) ? n->type : static_cast<Node*>(nullptr);
}
Node* getEffectiveReturnTypeNode(const Node* n) { return isFunctionLike(n) ? n->type : static_cast<Node*>(nullptr); }
NodeList getEffectiveTypeParameterDeclarations(const Node* n)
{
    // (Of a reference or a call the same field holds type arguments.)
    return isFunctionLike(n) || isClassOrInterfaceLike(n) || isAny(n, Kind::TypeAliasDeclaration, Kind::JSDocTemplateTag)
               ? n->typeParameters
               : NodeList();
}
Node* getEffectiveConstraintOfTypeParameter(const Node* n) { return isAny(n, Kind::TypeParameter) ? n->type : static_cast<Node*>(nullptr); }

Node* getEffectiveInitializer(const Node* n)
{
    if (!hasInitializer(n))
        return nullptr;
    return n->initializer;
}
bool hasOnlyExpressionInitializer(const Node* n)
{
    return isAny(n, Kind::VariableDeclaration, Kind::Parameter, Kind::BindingElement, Kind::PropertyDeclaration,
                 Kind::PropertySignature, Kind::PropertyAssignment, Kind::EnumMember);
}
bool hasInitializer(const Node* n)
{
    return (hasOnlyExpressionInitializer(n) || isAny(n, Kind::PropertySignature, Kind::ForStatement, Kind::ForInStatement,
                                                     Kind::ForOfStatement, Kind::JsxAttribute)) &&
           n->initializer;
}
bool hasQuestionToken(const Node* n)
{
    if (isAny(n, Kind::Parameter))
        return n->body != nullptr;
    return isAny(n, Kind::MethodDeclaration, Kind::MethodSignature, Kind::ShorthandPropertyAssignment, Kind::PropertyAssignment,
                 Kind::PropertyDeclaration, Kind::PropertySignature) &&
           isAny(n->token, Kind::QuestionToken);
}
bool isRestParameter(const Node* n)
{
    return isAny(n, Kind::Parameter) && isAny(n->token, Kind::DotDotDotToken);
}
bool isOptionalDeclaration(const Node* n)
{
    if (isAny(n, Kind::JSDocParameterTag))
        return n->token || (n->type && isAny(n->type->type, Kind::JSDocOptionalType));
    return isAny(n, Kind::PropertyDeclaration, Kind::PropertySignature, Kind::Parameter) &&
           (hasQuestionToken(n) || (n->kind == Kind::Parameter && isAny(n->type, Kind::JSDocOptionalType)));
}
bool hasRestParameter(const Node* signature)
{
    return isFunctionLike(signature) && !signature->list.empty() && isRestParameter(signature->list.back());
}
Node* getThisParameter(const Node* signature)
{
    return isFunctionLike(signature) && !signature->list.empty() && parameterIsThisKeyword(signature->list[0]) ? signature->list[0]
                                                                                                                : nullptr;
}
bool parameterIsThisKeyword(const Node* parameter) { return parameter && isThisIdentifier(parameter->name); }
bool isThisIdentifier(const Node* n) { return isIdentifier(n) && textIs(n, "this"); }
bool isThisInTypeQuery(const Node* n)
{
    if (!isThisIdentifier(n) && !isAny(n, Kind::ThisKeyword))
        return false;
    while (isAny(n->parent, Kind::QualifiedName) && n->parent->expression == n)
        n = n->parent;
    return isAny(n->parent, Kind::TypeQuery);
}
Node* getRootDeclaration(Node* n)
{
    while (isAny(n, Kind::BindingElement))
        n = n->parent->parent;
    return n;
}
bool isPartOfDeclarationWithName(const Node* n) { return isDeclarationName(n); }
Node* getFirstConstructorWithBody(const Node* cls)
{
    if (isClassLike(cls))
        for (Node* member : cls->list)
            if (member->kind == Kind::Constructor && nodeIsPresent(member->body))
                return member;
    return nullptr;
}
Node* getSetAccessorValueParameter(const Node* accessor)
{
    if (!accessor || accessor->list.empty())
        return nullptr;
    const bool hasThis = accessor->list.size() == 2 && parameterIsThisKeyword(accessor->list[0]);
    return accessor->list[hasThis ? 1 : 0];
}
Node* getHeritageClause(NodeList clauses, Kind kind)
{
    for (Node* clause : clauses)
        if (clause->op == kind)
            return clause;
    return nullptr;
}
Node* getClassExtendsHeritageElement(const Node* cls)
{
    if (!isClassLike(cls))
        return nullptr;
    const Node* clause = getHeritageClause(heritageClauses(cls), Kind::ExtendsKeyword);
    return clause && !clause->list.empty() ? clause->list[0] : nullptr;
}
PoolVector<Node*> getEffectiveImplementsTypeNodes(const Node* cls)
{
    const Node* clause = isClassLike(cls) ? getHeritageClause(heritageClauses(cls), Kind::ImplementsKeyword) : nullptr;
    return clause ? PoolVector<Node*>(clause->list.begin(), clause->list.end()) : PoolVector<Node*>();
}
PoolVector<Node*> getInterfaceBaseTypeNodes(const Node* n)
{
    const Node* clause = isAny(n, Kind::InterfaceDeclaration) ? getHeritageClause(heritageClauses(n), Kind::ExtendsKeyword) : nullptr;
    return clause ? PoolVector<Node*>(clause->list.begin(), clause->list.end()) : PoolVector<Node*>();
}
Node* getExternalModuleName(const Node* n)
{
    if (!n)
        return nullptr;
    switch (n->kind) {
        case Kind::ImportDeclaration:
        case Kind::ExportDeclaration: return n->expression;
        case Kind::ImportEqualsDeclaration: return getExternalModuleImportEqualsDeclarationExpression(n);
        case Kind::ImportType:
            return isAny(n->expression, Kind::LiteralType) && isAny(n->expression->expression, Kind::StringLiteral)
                       ? n->expression->expression
                       : static_cast<Node*>(nullptr);
        case Kind::CallExpression: return n->list.empty() ? nullptr : n->list[0];
        case Kind::ModuleDeclaration: return isAny(n->name, Kind::StringLiteral) ? n->name : static_cast<Node*>(nullptr);
        default: return nullptr;
    }
}
Node* getExternalModuleImportEqualsDeclarationExpression(const Node* n)
{
    return isExternalModuleImportEqualsDeclaration(n) ? n->type->expression : static_cast<Node*>(nullptr);
}
Node* getNamespaceDeclarationNode(const Node* n)
{
    if (isAny(n, Kind::ImportDeclaration))
        return n->body && isAny(n->body->body, Kind::NamespaceImport) ? n->body->body : static_cast<Node*>(nullptr);
    if (isAny(n, Kind::ImportEqualsDeclaration))
        return mut(n);
    return isAny(n, Kind::ExportDeclaration) && isAny(n->body, Kind::NamespaceExport) ? n->body : static_cast<Node*>(nullptr);
}
bool isDefaultImport(const Node* n) { return isAny(n, Kind::ImportDeclaration) && n->body && n->body->name; }
Node* getImmediatelyInvokedFunctionExpression(const Node* func)
{
    if (!isFunctionExpressionOrArrowFunction(func))
        return nullptr;
    const Node* last = func;
    Node* parent = func->parent;
    for (; isAny(parent, Kind::ParenthesizedExpression); parent = parent->parent)
        last = parent;
    return isAny(parent, Kind::CallExpression) && parent->expression == last ? parent : nullptr;
}

namespace {
template <class F>
Node* findDeclaration(const Symbol* s, F&& test)
{
    if (s)
        for (Node* d : s->declarations)
            if (test(d))
                return d;
    return nullptr;
}
}  // namespace

Node* getDeclarationOfKind(const Symbol* s, Kind kind)
{
    return findDeclaration(s, [kind](const Node* d) { return d->kind == kind; });
}
Node* getClassLikeDeclarationOfSymbol(const Symbol* s) { return findDeclaration(s, isClassLike); }
bool isBodylessFunctionLike(const Node* n) { return isFunctionLike(n) && nodeIsMissing(n->body); }
bool nodeIsMissing(const Node* n) { return !n || (n->pos == n->end && n->kind != Kind::EndOfFileToken); }
bool nodeIsPresent(const Node* n) { return !nodeIsMissing(n); }
bool nodeIsSynthesized(const Node* n) { return n && (n->id == 0 || (n->flags & NodeFlags::Synthesized)); }
bool isComputedNonLiteralName(const Node* name)
{
    return isAny(name, Kind::ComputedPropertyName) && !isStringOrNumericLiteralLike(name->expression);
}
bool isDeclarationName(const Node* n)
{
    return n && n->kind != Kind::SourceFile && !isBindingPattern(n) && isDeclaration(n->parent) && nameOf(n->parent) == n;
}
bool isDeclarationNameOrImportPropertyName(const Node* n)
{
    if (n && isImportOrExportSpecifier(n->parent))
        return isAny(n, Kind::Identifier, Kind::StringLiteral);
    return isDeclarationName(n);
}
bool isIdentifierName(const Node* n)
{
    const Node* parent = n ? n->parent : nullptr;
    if (!parent)
        return false;
    switch (parent->kind) {
        case Kind::PropertyDeclaration:
        case Kind::PropertySignature:
        case Kind::MethodDeclaration:
        case Kind::MethodSignature:
        case Kind::GetAccessor:
        case Kind::SetAccessor:
        case Kind::EnumMember:
        case Kind::PropertyAssignment:
        case Kind::PropertyAccessExpression:
        case Kind::QualifiedName: return parent->name == n;
        case Kind::BindingElement:
        case Kind::ImportSpecifier: return parent->expression == n;
        case Kind::ExportSpecifier:
        case Kind::JsxAttribute:
        case Kind::JsxSelfClosingElement:
        case Kind::JsxOpeningElement:
        case Kind::JsxClosingElement: return true;
        default: return false;
    }
}

namespace {
/// "export = a.b" and "exports.x = a" give another name to what they name, and so does a class without one.
bool isAliasableExpression(const Node* e) { return isEntityNameExpression(e) || isAny(e, Kind::ClassExpression); }
}  // namespace

bool isAliasSymbolDeclaration(const Node* n)
{
    if (!n)
        return false;
    switch (n->kind) {
        case Kind::ImportEqualsDeclaration:
        case Kind::NamespaceExportDeclaration:
        case Kind::NamespaceImport:
        case Kind::NamespaceExport:
        case Kind::ImportSpecifier:
        case Kind::ExportSpecifier: return true;
        case Kind::ImportClause: return n->name != nullptr;
        case Kind::ExportAssignment: return isAliasableExpression(n->expression);
        case Kind::VariableDeclaration: return isVariableDeclarationInitializedToRequire(n);
        case Kind::BindingElement: return isVariableDeclarationInitializedToRequire(n->parent->parent);
        case Kind::BinaryExpression: {
            const AssignmentDeclarationKind kind = isInJSFile(n) ? getAssignmentDeclarationKind(n) : AssignmentDeclarationKind::None;
            return (kind == AssignmentDeclarationKind::ModuleExports || kind == AssignmentDeclarationKind::ExportsProperty) &&
                   isAliasableExpression(n->initializer);
        }
        default: return false;
    }
}
Node* getAliasDeclarationFromName(const Node* n)
{
    if (!n || !n->parent)
        return nullptr;
    while (n->parent->kind == Kind::QualifiedName)
        n = n->parent;
    return isAny(n->parent, Kind::ImportClause, Kind::ImportSpecifier, Kind::NamespaceImport, Kind::ExportSpecifier,
                 Kind::ExportAssignment, Kind::ImportEqualsDeclaration, Kind::NamespaceExport)
               ? n->parent
               : nullptr;
}
bool isSingleOrDoubleQuote(int c) { return c == '\'' || c == '"'; }

// ------------------------------------------------------------------ around a node ---

Node* findAncestor(const Node* n, const std::function<bool(Node*)>& test)
{
    for (Node* p = mut(n); p; p = p->parent)
        if (test(p))
            return p;
    return nullptr;
}
Node* findAncestorKind(const Node* n, Kind kind)
{
    while (n && n->kind != kind)
        n = n->parent;
    return mut(n);
}
bool isNodeDescendantOf(const Node* n, const Node* ancestor)
{
    for (; n; n = n->parent)
        if (n == ancestor)
            return true;
    return false;
}

namespace {
/// The nearest node around this one that passes.
Node* outer(const Node* n, bool (*test)(const Node*))
{
    for (n = n ? n->parent : nullptr; n; n = n->parent)
        if (test(n))
            return mut(n);
    return nullptr;
}
bool isFunctionLikeOrClassStaticBlockDeclaration(const Node* n) { return isFunctionLike(n) || isAny(n, Kind::ClassStaticBlockDeclaration); }

/// Where to go on from a decorator: "this" in one means what it means around what it decorates.
const Node* stepOutOfDecorator(const Node* decorator)
{
    const Node* parent = decorator->parent;
    if (isAny(parent, Kind::Parameter) && isClassElement(parent->parent))
        return parent->parent;
    return isClassElement(parent) ? parent : decorator;
}
}  // namespace

Node* getContainingFunction(const Node* n) { return outer(n, isFunctionLike); }
Node* getContainingFunctionDeclaration(const Node* n) { return outer(n, isFunctionLikeDeclaration); }
Node* getContainingFunctionOrClassStaticBlock(const Node* n) { return outer(n, isFunctionLikeOrClassStaticBlockDeclaration); }
Node* getContainingClass(const Node* n) { return outer(n, isClassLike); }
Node* getContainingClassExcludingClassDecorators(const Node* n)
{
    const Node* decorator = outer(n, [](const Node* p) { return isClassLike(p) || p->kind == Kind::Decorator; });
    if (!isAny(decorator, Kind::Decorator))
        return getContainingClass(n);
    return getContainingClass(isClassLike(decorator->parent) ? decorator->parent : decorator);
}
Node* getThisContainer(const Node* n, bool includeArrowFunctions, bool includeClassComputedPropertyName)
{
    for (n = n ? n->parent : nullptr; n; n = n->parent) {
        switch (n->kind) {
            case Kind::ComputedPropertyName:
                // The name of a class member is evaluated in the class, that of an object literal's is outside of it.
                if (includeClassComputedPropertyName && isClassLike(n->parent->parent))
                    return mut(n);
                n = n->parent->parent;
                break;
            case Kind::Decorator: n = stepOutOfDecorator(n); break;
            case Kind::ArrowFunction:
                if (includeArrowFunctions)
                    return mut(n);
                break;
            case Kind::FunctionDeclaration:
            case Kind::FunctionExpression:
            case Kind::ModuleDeclaration:
            case Kind::ClassStaticBlockDeclaration:
            case Kind::PropertyDeclaration:
            case Kind::PropertySignature:
            case Kind::MethodDeclaration:
            case Kind::MethodSignature:
            case Kind::Constructor:
            case Kind::GetAccessor:
            case Kind::SetAccessor:
            case Kind::CallSignature:
            case Kind::ConstructSignature:
            case Kind::IndexSignature:
            case Kind::EnumDeclaration:
            case Kind::SourceFile: return mut(n);
            default: break;
        }
    }
    return nullptr;
}
Node* getSuperContainer(const Node* n, bool stopOnFunctions)
{
    for (n = n ? n->parent : nullptr; n; n = n->parent) {
        switch (n->kind) {
            case Kind::ComputedPropertyName: n = n->parent; break;
            case Kind::Decorator: n = stepOutOfDecorator(n); break;
            case Kind::FunctionDeclaration:
            case Kind::FunctionExpression:
            case Kind::ArrowFunction:
                if (stopOnFunctions)
                    return mut(n);
                break;
            case Kind::PropertyDeclaration:
            case Kind::PropertySignature:
            case Kind::MethodDeclaration:
            case Kind::MethodSignature:
            case Kind::Constructor:
            case Kind::GetAccessor:
            case Kind::SetAccessor:
            case Kind::ClassStaticBlockDeclaration: return mut(n);
            default: break;
        }
    }
    return nullptr;
}
Node* getNewTargetContainer(const Node* n)
{
    Node* container = getThisContainer(n, false, false);
    return isAny(container, Kind::Constructor, Kind::FunctionDeclaration, Kind::FunctionExpression) ? container : nullptr;
}
Node* getEnclosingBlockScopeContainer(const Node* n)
{
    return outer(n, [](const Node* p) { return isBlockScope(p, p->parent); });
}
Node* walkUpParenthesizedTypes(Node* n)
{
    while (isAny(n, Kind::ParenthesizedType))
        n = n->parent;
    return n;
}
Node* walkUpParenthesizedExpressions(Node* n)
{
    while (isAny(n, Kind::ParenthesizedExpression))
        n = n->parent;
    return n;
}
Node* walkUpBindingElementsAndPatterns(Node* n)
{
    // From an element to the variable or the parameter: element, pattern, element, pattern, declaration.
    Node* p = n ? n->parent : nullptr;
    while (p && isAny(p->parent, Kind::BindingElement))
        p = p->parent->parent;
    return p ? p->parent : nullptr;
}

namespace {
bool isOuterExpression(const Node* n, unsigned kinds)
{
    if (!n)
        return false;
    switch (n->kind) {
        case Kind::ParenthesizedExpression: return kinds & OuterExpressionKinds::Parentheses;
        case Kind::TypeAssertionExpression:
        case Kind::AsExpression: return kinds & OuterExpressionKinds::TypeAssertions;
        case Kind::SatisfiesExpression: return kinds & (OuterExpressionKinds::TypeAssertions | OuterExpressionKinds::Satisfies);
        case Kind::ExpressionWithTypeArguments: return kinds & OuterExpressionKinds::ExpressionsWithTypeArguments;
        case Kind::NonNullExpression: return kinds & OuterExpressionKinds::NonNullAssertions;
        default: return false;
    }
}
}  // namespace

Node* walkUpOuterExpressions(Node* n)
{
    Node* parent = n ? n->parent : nullptr;
    while (isOuterExpression(parent, OuterExpressionKinds::All))
        parent = parent->parent;
    return parent;
}
Node* skipParentheses(const Node* n)
{
    while (isAny(n, Kind::ParenthesizedExpression))
        n = n->expression;
    return mut(n);
}
Node* skipTypeParentheses(const Node* n)
{
    while (isAny(n, Kind::ParenthesizedType))
        n = n->type;
    return mut(n);
}
Node* skipOuterExpressions(const Node* n, unsigned kinds)
{
    while (isOuterExpression(n, kinds))
        n = n->expression;
    return mut(n);
}
/// Where an error about an expression goes: inside of its parentheses, but not into "/** @type {T} */ (x)".
Node* getEffectiveCheckNode(const Node* n)
{
    while (isOuterExpression(n, OuterExpressionKinds::Parentheses | OuterExpressionKinds::Satisfies) &&
           !(n->is(Kind::ParenthesizedExpression) && n->expression->is(Kind::AsExpression) &&
             (n->expression->type->flags & NodeFlags::Reparsed)))
        n = n->expression;
    return mut(n);
}
Node* getFirstIdentifier(const Node* entityName)
{
    while (isPropertyAccessOrQualifiedName(entityName))
        entityName = entityName->expression;
    return mut(entityName);
}
Node* getLeftmostAccessExpression(const Node* n)
{
    while (isAccessExpression(n))
        n = n->expression;
    return mut(n);
}
Node* getLeftmostExpression(const Node* n, bool stopAtCallExpressions)
{
    while (n) {
        switch (n->kind) {
            case Kind::CallExpression:
                if (stopAtCallExpressions)
                    return mut(n);
                break;
            case Kind::PostfixUnaryExpression:
            case Kind::BinaryExpression:
            case Kind::ConditionalExpression:
            case Kind::TaggedTemplateExpression:
            case Kind::AsExpression:
            case Kind::ElementAccessExpression:
            case Kind::PropertyAccessExpression:
            case Kind::NonNullExpression:
            case Kind::SatisfiesExpression: break;
            default: return mut(n);
        }
        n = n->expression;
    }
    return nullptr;
}
bool isInsideWithStatement(const Node* n) { return n && (n->flags & NodeFlags::InWithStatement); }
bool isInTopLevelContext(const Node* n)
{
    // The name of a function or a class is outside of it.
    if (isIdentifier(n) && isAny(n->parent, Kind::ClassDeclaration, Kind::FunctionDeclaration) && n->parent->name == n)
        n = n->parent;
    return isAny(getThisContainer(n, true, false), Kind::SourceFile);
}

// ------------------------------------------------------------------ assignments ---

Node* getAssignmentTarget(const Node* n)
{
    if (!n)
        return nullptr;
    for (Node* parent = n->parent; parent; parent = n->parent) {
        switch (parent->kind) {
            case Kind::BinaryExpression:
                return isAssignmentOperator(parent->token->kind) && parent->expression == n ? parent : nullptr;
            case Kind::PrefixUnaryExpression:
            case Kind::PostfixUnaryExpression:
                return parent->op == Kind::PlusPlusToken || parent->op == Kind::MinusMinusToken ? parent : nullptr;
            case Kind::ForInStatement:
            case Kind::ForOfStatement: return parent->initializer == n ? parent : nullptr;
            case Kind::ParenthesizedExpression:
            case Kind::ArrayLiteralExpression:
            case Kind::SpreadElement:
            case Kind::NonNullExpression: n = parent; break;
            case Kind::SpreadAssignment: n = parent->parent; break;
            case Kind::ShorthandPropertyAssignment:
                if (parent->name != n)
                    return nullptr;
                n = parent->parent;
                break;
            case Kind::PropertyAssignment:
                if (parent->name == n)
                    return nullptr;
                n = parent->parent;
                break;
            default: return nullptr;
        }
    }
    return nullptr;
}
AssignmentKind getAssignmentTargetKind(const Node* n)
{
    const Node* target = getAssignmentTarget(n);
    if (!target)
        return AssignmentKind::None;
    if (target->kind == Kind::BinaryExpression) {
        const Kind op = target->token->kind;
        return op == Kind::EqualsToken || isLogicalOrCoalescingAssignmentOperator(op) ? AssignmentKind::Definite : AssignmentKind::Compound;
    }
    return isForInOrOfStatement(target) ? AssignmentKind::Definite : AssignmentKind::Compound;
}
bool isAssignmentTarget(const Node* n) { return getAssignmentTarget(n) != nullptr; }
bool isAssignmentExpression(const Node* n, bool excludeCompoundAssignment)
{
    return isAny(n, Kind::BinaryExpression) &&
           (excludeCompoundAssignment ? n->token->kind == Kind::EqualsToken : isAssignmentOperator(n->token->kind)) &&
           isLeftHandSideExpression(n->expression);
}
bool isDestructuringAssignment(const Node* n) { return isAssignmentExpression(n, true) && isAssignmentPattern(n->expression); }
bool isInCompoundLikeAssignment(const Node* n)
{
    // "x = x + 1" is as good as "x += 1".
    const Node* target = getAssignmentTarget(n);
    if (!isAssignmentExpression(target, true))
        return false;
    const Node* right = skipParentheses(target->initializer);
    if (!isAny(right, Kind::BinaryExpression))
        return false;
    switch (right->token->kind) {
        case Kind::AsteriskAsteriskToken:
        case Kind::AsteriskToken:
        case Kind::SlashToken:
        case Kind::PercentToken:
        case Kind::PlusToken:
        case Kind::MinusToken:
        case Kind::LessThanLessThanToken:
        case Kind::GreaterThanGreaterThanToken:
        case Kind::GreaterThanGreaterThanGreaterThanToken: return true;
        default: return false;
    }
}
AccessKind accessKind(const Node* n)
{
    const Node* parent = n ? n->parent : nullptr;
    if (!parent)
        return AccessKind::Read;
    switch (parent->kind) {
        case Kind::ParenthesizedExpression:
        case Kind::ArrayLiteralExpression: return accessKind(parent);
        case Kind::PrefixUnaryExpression:
        case Kind::PostfixUnaryExpression:
            return parent->op == Kind::PlusPlusToken || parent->op == Kind::MinusMinusToken ? AccessKind::ReadWrite : AccessKind::Read;
        case Kind::BinaryExpression:
            if (parent->expression != n || !isAssignmentOperator(parent->token->kind))
                return AccessKind::Read;
            return parent->token->kind == Kind::EqualsToken ? AccessKind::Write : AccessKind::ReadWrite;
        case Kind::PropertyAccessExpression: return parent->name != n ? AccessKind::Read : accessKind(parent);
        case Kind::PropertyAssignment: {
            // In "({ x: variable }) = { x: 1 }" the property is read and the variable is written.
            const AccessKind around = accessKind(parent->parent);
            if (parent->name != n || around == AccessKind::ReadWrite)
                return around;
            return around == AccessKind::Read ? AccessKind::Write : AccessKind::Read;
        }
        case Kind::ShorthandPropertyAssignment:
            // (It is the variable that is meant, because nobody reports a public property as not used.)
            return parent->initializer == n ? AccessKind::Read : accessKind(parent->parent);
        case Kind::ForInStatement:
        case Kind::ForOfStatement: return parent->initializer == n ? AccessKind::Write : AccessKind::Read;
        default: return AccessKind::Read;
    }
}
bool isWriteAccess(const Node* n) { return accessKind(n) != AccessKind::Read; }
bool isWriteOnlyAccess(const Node* n) { return accessKind(n) == AccessKind::Write; }
bool isDeleteTarget(const Node* n)
{
    return isAccessExpression(n) && isAny(walkUpParenthesizedExpressions(n->parent), Kind::DeleteExpression);
}
namespace {

/// "module.exports", also as module["exports"].
bool isModuleExportsAccessExpression(const Node* n)
{
    const Node* name = isAccessExpression(n) && isIdentifier(n->expression) && textIs(n->expression, "module")
                           ? getElementOrPropertyAccessName(n)
                           : nullptr;
    return name && textIs(name, "exports");
}
bool isExportsIdentifier(const Node* n) { return isIdentifier(n) && textIs(n, "exports"); }

/// A name with dots, where a JavaScript file may also write a["b"].
bool isBindableStaticNameExpression(const Node* n, bool js)
{
    while (isAny(n, Kind::PropertyAccessExpression, Kind::ElementAccessExpression)) {
        if (n->kind == Kind::PropertyAccessExpression ? !isIdentifier(n->name) : !js || !getElementOrPropertyAccessName(n))
            return false;
        n = n->expression;
    }
    return isIdentifier(n);
}

}  // namespace

AssignmentDeclarationKind getAssignmentDeclarationKind(const Node* n)
{
    using K = AssignmentDeclarationKind;
    if (isAny(n, Kind::CallExpression)) {
        // Object.defineProperty(target, "name", descriptor), in JavaScript files only.
        const Node* callee = n->expression;
        if (!isInJSFile(n) || n->list.size() != 3 || !isAny(callee, Kind::PropertyAccessExpression) || !isIdentifier(callee->expression) ||
            !textIs(callee->expression, "Object") || !textIs(callee->name, "defineProperty") ||
            !isStringOrNumericLiteralLike(n->list[1]) || !isBindableStaticNameExpression(n->list[0], true))
            return K::None;
        const Node* target = n->list[0];
        if (isExportsIdentifier(target) || isModuleExportsAccessExpression(target))
            return K::ObjectDefinePropertyExports;
        const Node* name = getElementOrPropertyAccessName(target);
        return name && textIs(name, "prototype") ? K::ObjectDefinePrototypeProperty : K::ObjectDefinePropertyValue;
    }
    if (!isAny(n, Kind::BinaryExpression) || n->token->kind != Kind::EqualsToken || !isAccessExpression(n->expression))
        return K::None;
    const Node* left = n->expression;
    const bool js = isInJSFile(left);
    if (js) {
        if (isModuleExportsAccessExpression(left) && !isExportsIdentifier(n->initializer))
            return K::ModuleExports;
        if ((isModuleExportsAccessExpression(left->expression) || isExportsIdentifier(left->expression)) &&
            getElementOrPropertyAccessName(left) && !(left->name && left->name->kind == Kind::PrivateIdentifier))
            return K::ExportsProperty;
        if (left->expression->kind == Kind::ThisKeyword)
            return K::ThisProperty;
    }
    // "F.x = ..." and F[x] = ..., in TypeScript files too. "F.prototype = ..." is no other than these since TypeScript 7.
    return (left->kind == Kind::ElementAccessExpression || isIdentifier(left->name)) && isBindableStaticNameExpression(left->expression, js)
               ? K::Property
               : K::None;
}

// ------------------------------------------------------------------ modules ---

namespace {

/// Whether a namespace makes something that runs. An export may name what is declared around it, so the answers so far are
/// kept: "not yet known" counts as no.
class ModuleInstanceStates
{
public:
    ModuleInstanceState ofModule(const Node* module) { return module->body ? of(module->body) : ModuleInstanceState::Instantiated; }

private:
    ModuleInstanceState of(const Node* n)
    {
        const auto known = visited_.find(n);
        if (known != visited_.end())
            return known->second;
        visited_.emplace(n, ModuleInstanceState::NonInstantiated);
        const ModuleInstanceState state = work(n);
        visited_[n] = state;
        return state;
    }

    ModuleInstanceState work(const Node* n)
    {
        switch (n->kind) {
            // 1. interfaces and type aliases
            case Kind::InterfaceDeclaration:
            case Kind::TypeAliasDeclaration: return ModuleInstanceState::NonInstantiated;
            // 2. const enums
            case Kind::EnumDeclaration: return isEnumConst(n) ? ModuleInstanceState::ConstEnumOnly : ModuleInstanceState::Instantiated;
            // 3. imports that are not exported again
            case Kind::ImportDeclaration:
            case Kind::ImportEqualsDeclaration:
                return hasSyntacticModifier(n, ModifierFlags::Export) ? ModuleInstanceState::Instantiated
                                                                       : ModuleInstanceState::NonInstantiated;
            // 4. exports of names, when what they name is one of these
            case Kind::ExportDeclaration: {
                if (n->expression || !isAny(n->body, Kind::NamedExports))
                    return ModuleInstanceState::Instantiated;
                ModuleInstanceState state = ModuleInstanceState::NonInstantiated;
                for (const Node* specifier : n->body->list) {
                    const ModuleInstanceState target = ofAliasTarget(specifier);
                    if (target > state)
                        state = target;
                    if (state == ModuleInstanceState::Instantiated)
                        break;
                }
                return state;
            }
            // 5. namespaces of these
            case Kind::ModuleBlock: {
                ModuleInstanceState state = ModuleInstanceState::NonInstantiated;
                for (const Node* statement : n->list) {
                    const ModuleInstanceState child = of(statement);
                    if (child == ModuleInstanceState::Instantiated)
                        return child;
                    if (child == ModuleInstanceState::ConstEnumOnly)
                        state = child;
                }
                return state;
            }
            case Kind::ModuleDeclaration: return ofModule(n);
            default: return ModuleInstanceState::Instantiated;
        }
    }

    ModuleInstanceState ofAliasTarget(const Node* specifier)
    {
        const Node* name = specifier->expression ? specifier->expression : specifier->name;
        if (!isIdentifier(name))
            return ModuleInstanceState::Instantiated;
        for (const Node* p = specifier->parent; p; p = p->parent) {
            if (!isAny(p, Kind::Block, Kind::ModuleBlock, Kind::SourceFile))
                continue;
            bool found = false;
            ModuleInstanceState state = ModuleInstanceState::NonInstantiated;
            for (const Node* statement : p->list) {
                if (!nodeHasName(statement, name))
                    continue;
                const ModuleInstanceState s = of(statement);
                if (!found || s > state)
                    state = s;
                found = true;
                if (state == ModuleInstanceState::Instantiated)
                    return state;
                if (statement->kind == Kind::ImportEqualsDeclaration)
                    state = ModuleInstanceState::Instantiated;  // it may stand for anything
            }
            if (found)
                return state;
        }
        return ModuleInstanceState::Instantiated;  // not found: it may stand for a value
    }

    static bool nodeHasName(const Node* statement, const Node* name)
    {
        const Node* own = nameOf(statement);
        if (isIdentifier(own) && own->text == name->text)
            return true;
        if (statement->kind == Kind::VariableStatement)
            for (const Node* d : statement->body->list)
                if (nodeHasName(d, name))
                    return true;
        return false;
    }

    std::unordered_map<const Node*, ModuleInstanceState> visited_;
};

}  // namespace

ModuleInstanceState getModuleInstanceState(const Node* moduleDeclaration) { return ModuleInstanceStates().ofModule(moduleDeclaration); }

bool isExternalModuleNameRelative(std::string_view name)
{
    const auto isSlash = [&name](std::size_t i) { return i < name.size() && (name[i] == '/' || name[i] == '\\'); };
    if (isSlash(0))
        return true;
    // "." and "..", alone or before a slash
    const std::size_t dots = name.substr(0, 2) == ".." ? 2 : name.substr(0, 1) == "." ? 1 : 0;
    if (dots && (name.size() == dots || isSlash(dots)))
        return true;
    // "c:/" of Windows
    return name.size() >= 2 && name[1] == ':' && std::isalpha(static_cast<unsigned char>(name[0])) && (name.size() == 2 || isSlash(2));
}

// ------------------------------------------------------------------ positions and text ---

std::uint32_t skipTrivia(std::string_view text, std::uint32_t pos) { return skipBlanksAndComments(text, pos); }

std::string_view getSourceTextOfNode(const SourceFile* f, const Node* n)
{
    if (!f || !n || n->pos >= n->end || n->end > f->text.size())
        return {};
    return f->text.substr(n->pos, n->end - n->pos);
}
std::string_view getTextOfNode(const Node* n)
{
    if (!n)
        return {};
    // A node a checker made is in no file.
    return n->id ? getSourceTextOfNode(getSourceFileOfNode(n), n) : str(n->text);
}

void getSpanOfTokenAtPosition(const SourceFile* f, std::uint32_t pos, std::uint32_t& start, std::uint32_t& length)
{
    Arena arena;  // (the file's own is not for the threads that check)
    Scanner scanner(f->text, arena, nullptr, nullptr);
    scanner.setLanguageVariant(f->languageVariant);
    scanner.resetTokenState(pos);
    scanner.scan();
    start = scanner.tokenStart();
    length = scanner.tokenEnd() - start;
}

namespace {

std::size_t lineOf(const SourceFile* f, std::uint32_t pos)
{
    const auto next = std::upper_bound(f->lineStarts.begin(), f->lineStarts.end(), pos);
    return next == f->lineStarts.begin() ? 0 : std::size_t(next - f->lineStarts.begin()) - 1;
}

/// How many bytes the line break that ends before "end" takes; 0: none ends there.
std::uint32_t lineBreakBefore(std::string_view text, std::uint32_t end)
{
    if (!end)
        return 0;
    if (text[end - 1] == '\n' || text[end - 1] == '\r')
        return 1;
    // U+2028 and U+2029
    return end >= 3 && text[end - 3] == '\xE2' && text[end - 2] == '\x80' && (text[end - 1] == '\xA8' || text[end - 1] == '\xA9') ? 3 : 0;
}

void getErrorSpanForArrowFunction(const SourceFile* f, const Node* n, std::uint32_t& start, std::uint32_t& length)
{
    start = n->pos;
    length = n->end - start;
    if (!isAny(n->body, Kind::Block))
        return;
    const std::size_t startLine = lineOf(f, n->token ? n->token->end : n->body->pos);
    if (startLine >= lineOf(f, n->body->end))
        return;
    // It goes over several lines: the first one is enough.
    std::uint32_t end = f->lineStarts[startLine + 1];
    while (const std::uint32_t size = lineBreakBefore(f->text, end)) {
        if (end < start + size)
            break;
        end -= size;
    }
    length = end > start ? end - start : 0;
}

}  // namespace

void getErrorSpanForNode(const SourceFile* f, const Node* n, std::uint32_t& start, std::uint32_t& length)
{
    if (isAny(n, Kind::FunctionDeclaration, Kind::MethodDeclaration, Kind::Constructor) && (n->flags & NodeFlags::Reparsed)) {
        start = n->pos;  // "@overload"
        length = n->end - n->pos;
        return;
    }
    const Node* errorNode = n;
    switch (n->kind) {
        case Kind::SourceFile: {
            const std::uint32_t pos = skipTrivia(f->text, 0);
            if (pos >= f->text.size()) {
                start = length = 0;
                return;
            }
            return getSpanOfTokenAtPosition(f, pos, start, length);
        }
        case Kind::VariableDeclaration:
        case Kind::BindingElement:
        case Kind::ClassDeclaration:
        case Kind::ClassExpression:
        case Kind::InterfaceDeclaration:
        case Kind::ModuleDeclaration:
        case Kind::EnumDeclaration:
        case Kind::EnumMember:
        case Kind::FunctionDeclaration:
        case Kind::MethodDeclaration:
        case Kind::GetAccessor:
        case Kind::SetAccessor:
        case Kind::TypeAliasDeclaration:
        case Kind::PropertyDeclaration:
        case Kind::PropertySignature:
        case Kind::NamespaceImport: errorNode = n->name; break;
        case Kind::FunctionExpression: errorNode = getNameOfDeclaration(n); break;
        case Kind::ArrowFunction: return getErrorSpanForArrowFunction(f, n, start, length);
        case Kind::CaseClause:
        case Kind::DefaultClause: {
            start = n->pos;
            const std::uint32_t end = n->list.empty() ? n->end : n->list.pos() ? n->list.pos() : n->list[0]->pos;
            length = end - start;
            return;
        }
        case Kind::ReturnStatement:
        case Kind::YieldExpression: return getSpanOfTokenAtPosition(f, n->pos, start, length);
        case Kind::SatisfiesExpression: return getSpanOfTokenAtPosition(f, n->expression->end, start, length);
        case Kind::Constructor: {
            // From its first modifier to the word "constructor".
            const std::uint32_t word = n->modifiers.empty() ? n->pos : n->modifiers.back()->end;
            getSpanOfTokenAtPosition(f, word, start, length);
            length += start - n->pos;
            start = n->pos;
            return;
        }
        default: break;
    }
    if (!errorNode)
        // What has no name: its first token, such as "class" or "function".
        return getSpanOfTokenAtPosition(f, n->pos, start, length);
    start = errorNode->pos;
    length = errorNode->end - errorNode->pos;
}

Diagnostic createFileDiagnostic(SourceFile* f, std::uint32_t start, std::uint32_t length, const Message& message,
                                const std::vector<std::string>& args)
{
    Diagnostic d;
    d.file = f;
    d.start = start;
    d.length = length;
    d.code = message.code;
    d.category = message.category;
    d.messageText = formatMessage(message, args);
    return d;
}
Diagnostic createDiagnosticForNode(const Node* n, const Message& message, const std::vector<std::string>& args)
{
    SourceFile* f = getSourceFileOfNode(n);
    std::uint32_t start = 0, length = 0;
    if (f)
        getErrorSpanForNode(f, n, start, length);
    return createFileDiagnostic(f, start, length, message, args);
}

namespace {

template <class T>
int compareValues(const T& a, const T& b)
{
    return a < b ? -1 : b < a ? 1 : 0;
}

/// The longer list of details comes first, and so does the deeper one.
int compareMessageChainSize(const std::vector<DiagnosticMessageChain>& a, const std::vector<DiagnosticMessageChain>& b)
{
    if (const int byCount = compareValues(b.size(), a.size()))
        return byCount;
    for (std::size_t i = 0; i < a.size(); ++i)
        if (const int c = compareMessageChainSize(a[i].next, b[i].next))
            return c;
    return 0;
}
/// (Of two lists of the same shape.)
int compareMessageChainContent(const std::vector<DiagnosticMessageChain>& a, const std::vector<DiagnosticMessageChain>& b)
{
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (const int c = compareValues(a[i].messageText, b[i].messageText))
            return c;
        if (const int c = compareMessageChainContent(a[i].next, b[i].next))
            return c;
    }
    return 0;
}

/// The arguments of a message are compared one by one: "'A'" comes before "'A | B'". So the quote that ends one comes first.
int compareMessageTexts(const std::string& a, const std::string& b)
{
    const auto differ = std::mismatch(a.begin(), a.begin() + std::ptrdiff_t(std::min(a.size(), b.size())), b.begin());
    if (differ.first != a.end() && differ.second != b.end() && (*differ.first == '\'') != (*differ.second == '\''))
        return *differ.first == '\'' ? -1 : 1;
    return compareValues(a, b);
}

int compareDiagnosticsSkipRelatedInformation(const Diagnostic& a, const Diagnostic& b)
{
    // An error about no file comes first.
    const int byFile = a.file == b.file ? 0
                       : !a.file        ? -1
                       : !b.file        ? 1
                                        : compareValues(a.file->path, b.file->path);
    if (byFile)
        return byFile;
    if (const int c = compareValues(a.start, b.start))
        return c;
    if (const int c = compareValues(a.length, b.length))
        return c;
    if (const int c = compareValues(a.code, b.code))
        return c;
    if (a.code == Diagnostics::The_inferred_type_of_0_cannot_be_named_without_a_reference_to_2_from_1_This_is_likely_not_portable_A_type_annotation_is_necessary.code) {
        // The module is argument 1, and comes last in the text.
        const auto moduleOf = [](const Diagnostic& d) { return d.messageText.substr(std::min(d.messageText.rfind("' from '"), d.messageText.size())); };
        if (const int c = compareMessageTexts(moduleOf(a), moduleOf(b)))
            return c;
    }
    if (const int c = compareMessageTexts(a.messageText, b.messageText))
        return c;
    if (const int c = compareMessageChainSize(a.next, b.next))
        return c;
    return compareMessageChainContent(a.next, b.next);
}

}  // namespace

int compareDiagnostics(const Diagnostic& a, const Diagnostic& b)
{
    if (const int c = compareDiagnosticsSkipRelatedInformation(a, b))
        return c;
    if (const int byCount = compareValues(b.relatedInformation.size(), a.relatedInformation.size()))
        return byCount;
    for (std::size_t i = 0; i < a.relatedInformation.size(); ++i)
        if (const int c = compareDiagnostics(a.relatedInformation[i], b.relatedInformation[i]))
            return c;
    return 0;
}
void sortAndDeduplicateDiagnostics(std::vector<Diagnostic>& list)
{
    std::stable_sort(list.begin(), list.end(), [](const Diagnostic& a, const Diagnostic& b) { return compareDiagnostics(a, b) < 0; });
    // The same error found twice is one error, with what either of them points to.
    std::size_t kept = 0;
    for (std::size_t i = 0; i < list.size(); ++i) {
        if (kept && compareDiagnosticsSkipRelatedInformation(list[kept - 1], list[i]) == 0) {
            std::vector<Diagnostic>& related = list[kept - 1].relatedInformation;
            if (!list[i].relatedInformation.empty()) {
                related.insert(related.end(), std::make_move_iterator(list[i].relatedInformation.begin()),
                               std::make_move_iterator(list[i].relatedInformation.end()));
                sortAndDeduplicateDiagnostics(related);
            }
            continue;
        }
        if (kept != i)
            list[kept] = std::move(list[i]);
        ++kept;
    }
    list.resize(kept);
}

namespace {
void flattenChain(const std::vector<DiagnosticMessageChain>& chain, std::size_t indent, std::string& out)
{
    for (const DiagnosticMessageChain& c : chain) {
        out.append("\n").append(indent * 2, ' ').append(c.messageText);
        flattenChain(c.next, indent + 1, out);
    }
}
}  // namespace

std::string flattenDiagnosticMessageText(const Diagnostic& d)
{
    std::string text = d.messageText;
    flattenChain(d.next, 1, text);
    return text;
}

// ------------------------------------------------------------------ strings and numbers ---

std::string numberToString(double value) { return toUtf8(internal::numberToString(value)); }
double stringToNumber(std::string_view text) { return ecmascript::stringToNumber(fromUtf8(text)); }
bool isNumericLiteralName(std::string_view name)
{
    // What a number prints as starts with a digit, "-", "Infinity" or "NaN".
    if (name.empty() || !((name[0] >= '0' && name[0] <= '9') || name[0] == '-' || name[0] == 'I' || name[0] == 'N'))
        return false;
    return tsc::numberToString(tsc::stringToNumber(name)) == name;
}
std::string escapeString(std::string_view text, char quote, bool asciiOnly)
{
    static const char* const kDigits = "0123456789ABCDEF";
    std::string out;
    out.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        const unsigned char u = static_cast<unsigned char>(c);
        switch (c) {
            case '\\': out += "\\\\"; continue;
            case '\t': out += "\\t"; continue;
            case '\v': out += "\\v"; continue;
            case '\f': out += "\\f"; continue;
            case '\b': out += "\\b"; continue;
            case '\r': out += "\\r"; continue;
            case '\n':
                // A template string keeps its simple line breaks.
                out += quote == '`' && (i == 0 || text[i - 1] != '\r') ? "\n" : "\\n";
                continue;
            case '\0':
                // "\0" before a digit would be another character.
                out += i + 1 < text.size() && text[i + 1] >= '0' && text[i + 1] <= '9' ? "\\x00" : "\\0";
                continue;
            default: break;
        }
        if (c == quote) {
            out += '\\';
            out += c;
        } else if (u < 0x20) {
            out.append("\\u00") += kDigits[u >> 4];
            out += kDigits[u & 15];
        } else if (text.compare(i, 3, "\xE2\x80\xA8") == 0 || text.compare(i, 3, "\xE2\x80\xA9") == 0) {
            out += text[i + 2] == '\xA8' ? "\\u2028" : "\\u2029";
            i += 2;
        } else if (text.compare(i, 2, "\xC2\x85") == 0) {
            out += "\\u0085";
            ++i;
        } else if (u >= 0x80 && (asciiOnly || (u == 0xED && i + 1 < text.size() && static_cast<unsigned char>(text[i + 1]) >= 0xA0))) {
            // (Half of a surrogate pair is always escaped.)
            const auto unit = [&](char32_t v) {
                out += "\\u";
                for (int shift = 12; shift >= 0; shift -= 4)
                    out += kDigits[(v >> shift) & 15];
            };
            std::uint32_t size = 1;
            const char32_t ch = decodeCharacter(text, std::uint32_t(i), size);
            if (ch > 0xFFFF) {
                unit(base::kFirstSurrogate + ((ch - 0x10000) >> 10));
                unit(base::kFirstLowSurrogate + ((ch - 0x10000) & 0x3FF));
            } else {
                unit(ch);
            }
            i += size - 1;
        } else {
            out += c;
        }
    }
    return out;
}
bool isIdentifierText(std::string_view name)
{
    if (name.empty())
        return false;
    std::uint32_t size = 0;
    for (std::uint32_t i = 0; i < name.size(); i += size) {
        const char32_t c = decodeCharacter(name, i, size);
        if (!(i ? isIdentifierPart(c) : isIdentifierStart(c)))
            return false;
    }
    return true;
}

namespace {

std::u32string characters(std::string_view text)
{
    std::u32string out;
    out.reserve(text.size());
    std::uint32_t size = 0;
    for (std::uint32_t i = 0; i < text.size(); i += size)
        out += decodeCharacter(text, std::uint32_t(i), size);
    return out;
}

/// The distance between two names, or -1 when it is more than "max". A letter in the other case costs a tenth, another
/// letter two: replacing one is no better than taking it out and putting the other in.
double levenshteinWithMax(const std::u32string& a, const std::u32string& b, double max)
{
    std::vector<double> previous(b.size() + 1), current(b.size() + 1);
    const double big = max + 0.01;
    for (std::size_t j = 0; j <= b.size(); ++j)
        previous[j] = double(j);
    for (std::size_t i = 1; i <= a.size(); ++i) {
        const char32_t c = a[i - 1];
        const std::size_t minJ = std::size_t(std::ceil(double(i) > max ? double(i) - max : 1));
        const std::size_t maxJ = std::size_t(std::floor(double(b.size()) > max + double(i) ? max + double(i) : double(b.size())));
        current[0] = double(i);
        double columnMin = double(i);
        for (std::size_t j = 1; j < minJ && j <= b.size(); ++j)
            current[j] = big;
        for (std::size_t j = minJ; j <= maxJ; ++j) {
            const bool sameLetter = ecmascript::unicode::simpleLower(c) == ecmascript::unicode::simpleLower(b[j - 1]);
            const double substitution = previous[j - 1] + (sameLetter ? 0.1 : 2);
            const double distance = c == b[j - 1] ? previous[j - 1]
                                                  : std::min(std::min(previous[j] + 1, current[j - 1] + 1), substitution);
            current[j] = distance;
            columnMin = std::min(columnMin, distance);
        }
        for (std::size_t j = maxJ + 1; j <= b.size(); ++j)
            current[j] = big;
        if (columnMin > max)
            return -1;
        std::swap(previous, current);
    }
    return previous[b.size()] > max ? -1 : previous[b.size()];
}

bool equalIgnoringCase(const std::u32string& a, const std::u32string& b)
{
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](char32_t x, char32_t y) {
               return ecmascript::unicode::simpleFold(x) == ecmascript::unicode::simpleFold(y);
           });
}

}  // namespace

int getSpellingSuggestion(std::string_view name, std::size_t count, const std::function<std::string_view(std::size_t)>& candidateName)
{
    const std::u32string wanted = characters(name);
    const std::size_t maximumLengthDifference = std::max<std::size_t>(2, std::size_t(double(wanted.size()) * 0.34));
    double bestDistance = std::floor(double(wanted.size()) * 0.4) + 1;  // a worse one is not worth a question
    int best = -1;
    for (std::size_t i = 0; i < count; ++i) {
        const std::string_view text = candidateName(i);
        if (text.empty() || text == name)
            continue;
        const std::u32string candidate = characters(text);
        if ((candidate.size() > wanted.size() ? candidate.size() - wanted.size() : wanted.size() - candidate.size()) >
            maximumLengthDifference)
            continue;
        // One or two letters are close to everything, so only the case may differ.
        if (candidate.size() < 3 && !equalIgnoringCase(candidate, wanted))
            continue;
        const double distance = levenshteinWithMax(wanted, candidate, bestDistance - 0.1);
        if (distance < 0)
            continue;
        bestDistance = distance;
        best = int(i);
    }
    return best;
}

// ------------------------------------------------------------------ symbols ---

std::string symbolName(const Symbol* s)
{
    if (!s)
        return std::string();
    if (isPrivateIdentifierClassElementDeclaration(s->valueDeclaration))
        return std::string(str(s->valueDeclaration->name->text));
    // The names no program can write start with a byte no UTF-8 text has; TypeScript shows them as "__call".
    const std::string_view text = str(s->escapedName);
    return !text.empty() && text[0] == '\xFE' ? std::string("__").append(text.substr(1)) : std::string(text);
}
bool isPrivateIdentifierSymbol(const Symbol* s) { return s && str(s->escapedName).substr(0, 2) == "\xFE#"; }
bool isKnownSymbolName(Atom name) { return str(name).substr(0, 2) == "\xFE@"; }

std::uint32_t getExcludedSymbolFlags(std::uint32_t flags)
{
    using namespace SymbolFlags;
    // A property and an accessor of one name are no conflict since TypeScript 7: the checker compares the members itself.
    constexpr std::uint32_t propertyExcludes = Value & ~(Property | Accessor);
    std::uint32_t result = 0;
    if (flags & BlockScopedVariable)
        result |= BlockScopedVariableExcludes;
    if (flags & FunctionScopedVariable)
        result |= FunctionScopedVariableExcludes;
    if (flags & Property)
        result |= propertyExcludes;
    if (flags & EnumMember)
        result |= EnumMemberExcludes;
    if (flags & Function)
        result |= FunctionExcludes;
    if (flags & Class)
        result |= ClassExcludes;
    if (flags & Interface)
        result |= InterfaceExcludes;
    if (flags & RegularEnum)
        result |= RegularEnumExcludes;
    if (flags & ConstEnum)
        result |= ConstEnumExcludes;
    if (flags & ValueModule)
        result |= ValueModuleExcludes;
    if (flags & Method)
        result |= MethodExcludes;
    if (flags & GetAccessor)
        result |= GetAccessorExcludes & ~Property;
    if (flags & SetAccessor)
        result |= SetAccessorExcludes & ~Property;
    if (flags & TypeParameter)
        result |= TypeParameterExcludes;
    if (flags & TypeAlias)
        result |= TypeAliasExcludes;
    if (flags & Alias)
        result |= AliasExcludes;
    return result;
}

void setValueDeclaration(Symbol* s, Node* n)
{
    const Node* old = s->valueDeclaration;
    const auto isAssignmentDeclaration = [](const Node* d) {
        return isAny(d, Kind::BinaryExpression, Kind::CallExpression, Kind::Identifier) || isAccessExpression(d);
    };
    const bool ambientOverReal = (n->flags & NodeFlags::Ambient) && !isInJSFile(n) && old && !(old->flags & NodeFlags::Ambient);
    // Another declaration of a value goes before a namespace, and before an assignment that declares.
    if (!old || (!ambientOverReal && isAssignmentDeclaration(old) && !isAssignmentDeclaration(n)) ||
        (old->kind != n->kind && isAny(old, Kind::ModuleDeclaration, Kind::Identifier)))
        s->valueDeclaration = n;
}
void addDeclarationToSymbol(Symbol* s, Node* declaration, std::uint32_t flags)
{
    // (Neither "declaration->symbol" is set nor are tables made: the tree is shared, and the binder does that for its own.)
    s->flags |= flags;
    if (std::find(s->declarations.begin(), s->declarations.end(), declaration) == s->declarations.end())
        s->declarations.push_back(declaration);
    if (s->constEnumOnlyModule && (s->flags & (SymbolFlags::Function | SymbolFlags::Class | SymbolFlags::RegularEnum)))
        s->constEnumOnlyModule = false;
    if (flags & SymbolFlags::Value)
        setValueDeclaration(s, declaration);
}

}  // namespace tsc
}  // namespace internal
}  // namespace script
