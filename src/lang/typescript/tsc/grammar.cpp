// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The grammar checks of the checker: what the parser accepts and the language does not (TypeScript's checkGrammar functions).
// The patterns of regular expressions are in grammar_regexp.cpp.

#include "script/internal/tsc/checker.hpp"

namespace script {
namespace internal {
namespace tsc {

namespace {

std::string_view textOfFile(const Node* node)
{
    return getSourceFileOfNode(node)->text;
}

Node* questionTokenOf(const Node* node)
{
    Node* const token = node->is(Kind::Parameter) ? node->body : node->token;
    return token && token->is(Kind::QuestionToken) ? token : nullptr;
}

Node* exclamationTokenOf(const Node* node)
{
    return node->token && node->token->is(Kind::ExclamationToken) ? node->token : static_cast<Node*>(nullptr);
}

bool isModifierNode(const Node* node)
{
    return !node->is(Kind::Decorator);
}

bool isAccessorKind(const Node* node)
{
    return node->is(Kind::GetAccessor) || node->is(Kind::SetAccessor);
}

bool isSourceFileOrModuleBlock(const Node* node)
{
    return node->is(Kind::SourceFile) || node->is(Kind::ModuleBlock);
}

bool isFunctionLikeOrClassStaticBlockDeclaration(const Node* node)
{
    return isFunctionLike(node) || node->is(Kind::ClassStaticBlockDeclaration);
}

bool isCommaSequence(const Node* node)
{
    return node->is(Kind::BinaryExpression) && node->token->is(Kind::CommaToken);
}

// ---- modifiers ----

Node* findModifier(const Node* node)
{
    for (Node* const m : node->modifiers)
        if (isModifierNode(m))
            return m;
    return nullptr;
}

Node* findFirstModifierExcept(const Node* node, Kind allowedModifier)
{
    Node* const modifier = findModifier(node);
    return modifier && !modifier->is(allowedModifier) ? modifier : nullptr;
}

Node* findFirstIllegalModifier(const Node* node)
{
    switch (node->kind) {
        case Kind::GetAccessor:
        case Kind::SetAccessor:
        case Kind::Constructor:
        case Kind::PropertyDeclaration:
        case Kind::PropertySignature:
        case Kind::MethodDeclaration:
        case Kind::MethodSignature:
        case Kind::IndexSignature:
        case Kind::ModuleDeclaration:
        case Kind::ImportDeclaration:
        case Kind::ImportEqualsDeclaration:
        case Kind::ExportDeclaration:
        case Kind::ExportAssignment:
        case Kind::FunctionExpression:
        case Kind::ArrowFunction:
        case Kind::Parameter:
        case Kind::TypeParameter: return nullptr;
        case Kind::ClassStaticBlockDeclaration:
        case Kind::PropertyAssignment:
        case Kind::ShorthandPropertyAssignment:
        case Kind::NamespaceExportDeclaration:
        case Kind::MissingDeclaration: return findModifier(node);
        default: break;
    }
    if (isSourceFileOrModuleBlock(node->parent))
        return nullptr;
    switch (node->kind) {
        case Kind::FunctionDeclaration: return findFirstModifierExcept(node, Kind::AsyncKeyword);
        case Kind::ClassDeclaration:
        case Kind::ConstructorType: return findFirstModifierExcept(node, Kind::AbstractKeyword);
        case Kind::VariableStatement:
            return node->body->flags & NodeFlags::Using ? findFirstModifierExcept(node, Kind::AwaitKeyword) : findModifier(node);
        case Kind::EnumDeclaration: return findFirstModifierExcept(node, Kind::ConstKeyword);
        default: return findModifier(node);
    }
}

bool canHaveIllegalDecorators(const Node* node)
{
    switch (node->kind) {
        case Kind::PropertyAssignment:
        case Kind::ShorthandPropertyAssignment:
        case Kind::FunctionDeclaration:
        case Kind::Constructor:
        case Kind::IndexSignature:
        case Kind::ClassStaticBlockDeclaration:
        case Kind::MissingDeclaration:
        case Kind::VariableStatement:
        case Kind::InterfaceDeclaration:
        case Kind::TypeAliasDeclaration:
        case Kind::EnumDeclaration:
        case Kind::ModuleDeclaration:
        case Kind::ImportEqualsDeclaration:
        case Kind::ImportDeclaration:
        case Kind::NamespaceExportDeclaration:
        case Kind::ExportDeclaration:
        case Kind::ExportAssignment: return true;
        default: return false;
    }
}

bool nodeCanBeDecorated(bool useLegacyDecorators, const Node* node, const Node* parent, const Node* grandparent)
{
    // Legacy decorators have no way to reach a private member.
    if (useLegacyDecorators && isPrivateIdentifier(node->name))
        return false;
    switch (node->kind) {
        case Kind::ClassDeclaration: return true;
        case Kind::ClassExpression: return !useLegacyDecorators;
        case Kind::PropertyDeclaration:
            return parent && (useLegacyDecorators ? parent->is(Kind::ClassDeclaration)
                                                  : isClassLike(parent) && !hasAbstractModifier(node) && !hasAmbientModifier(node));
        case Kind::GetAccessor:
        case Kind::SetAccessor:
        case Kind::MethodDeclaration:
            return node->body && parent && (useLegacyDecorators ? parent->is(Kind::ClassDeclaration) : isClassLike(parent));
        case Kind::Parameter:
            return useLegacyDecorators && parent && parent->body &&
                   (parent->is(Kind::Constructor) || parent->is(Kind::MethodDeclaration) || parent->is(Kind::SetAccessor)) &&
                   getThisParameter(parent) != node && grandparent && grandparent->is(Kind::ClassDeclaration);
        default: return false;
    }
}

/// The get and set accessors of one property, in the order of the source.
void getAllAccessorDeclarations(const Symbol* symbol, Node*& firstAccessor, Node*& secondAccessor)
{
    firstAccessor = secondAccessor = nullptr;
    if (symbol)
        for (Node* const d : symbol->declarations) {
            if (!isAccessorKind(d))
                continue;
            if (!firstAccessor) {
                firstAccessor = d;
            } else {
                secondAccessor = d;
                return;
            }
        }
}

bool checkGrammarAsyncModifier(Checker& c, const Node* node, const Node* asyncModifier)
{
    switch (node->kind) {
        case Kind::MethodDeclaration:
        case Kind::FunctionDeclaration:
        case Kind::FunctionExpression:
        case Kind::ArrowFunction: return false;
        default: return c.grammarErrorOnNode(asyncModifier, Diagnostics::_0_modifier_cannot_be_used_here, {"async"});
    }
}

// ---- functions ----

bool isUseStrictPrologue(const Node* statement)
{
    return statement->expression->text && str(statement->expression->text) == "use strict";
}

Node* findUseStrictPrologue(NodeList statements)
{
    for (Node* const statement : statements) {
        if (!statement->is(Kind::ExpressionStatement) || !statement->expression->is(Kind::StringLiteral))
            return nullptr;
        if (isUseStrictPrologue(statement))
            return statement;
    }
    return nullptr;
}

bool checkGrammarForUseStrictSimpleParameterList(Checker& c, Node* node)
{
    if (c.languageVersion < ScriptTarget::ES2016)
        return false;
    Node* const useStrictDirective = node->body && node->body->is(Kind::Block) ? findUseStrictPrologue(node->body->list) : nullptr;
    if (!useStrictDirective)
        return false;
    PoolVector<Node*> nonSimpleParameters;
    for (Node* const parameter : node->list)
        if (parameter->initializer || isBindingPattern(parameter->name) || isRestParameter(parameter))
            nonSimpleParameters.push_back(parameter);
    if (nonSimpleParameters.empty())
        return false;
    for (Node* const parameter : nonSimpleParameters)
        Checker::addRelatedInfo(c.error(parameter, Diagnostics::This_parameter_is_not_allowed_with_use_strict_directive), c.createDiagnosticForNode(useStrictDirective, Diagnostics::use_strict_directive_used_here));
    Diagnostic* const diagnostic = c.error(useStrictDirective, Diagnostics::use_strict_directive_cannot_be_used_with_non_simple_parameter_list);
    for (std::size_t i = 0; i < nonSimpleParameters.size(); ++i)
        Checker::addRelatedInfo(diagnostic, c.createDiagnosticForNode(nonSimpleParameters[i], i ? Diagnostics::and_here : Diagnostics::Non_simple_parameter_declared_here));
    return true;
}

/// The end of the token before the "=>" of an arrow function.
std::uint32_t endOfTokenBeforeArrow(const Node* node, std::string_view text)
{
    if (node->type && !(node->type->flags & NodeFlags::Reparsed))
        return node->type->end;
    // The ")" of the parameters is not in the tree. A parameter without parentheses has none.
    std::uint32_t end = node->list.empty() ? node->list.endPos() : node->list.back()->end;
    for (std::uint32_t p = skipTrivia(text, end); p < text.size() && p < node->token->pos; p = skipTrivia(text, end)) {
        if (text[p] != ',' && text[p] != ')' && text[p] != '(')
            break;
        end = p + 1;
    }
    return end;
}

// ---- types ----

bool checkGrammarIndexSignatureParameters(Checker& c, Node* node)
{
    Node* const parameter = node->list.empty() ? nullptr : node->list[0];
    if (node->list.size() != 1)
        return c.grammarErrorOnNode(parameter ? parameter->name : node, Diagnostics::An_index_signature_must_have_exactly_one_parameter);
    c.checkGrammarForDisallowedTrailingComma(node->list, Diagnostics::An_index_signature_cannot_have_a_trailing_comma);
    if (parameter->token)
        return c.grammarErrorOnNode(parameter->token, Diagnostics::An_index_signature_cannot_have_a_rest_parameter);
    if (parameter->modifierFlags & ~ModifierFlags::Decorator)
        return c.grammarErrorOnNode(parameter->name, Diagnostics::An_index_signature_parameter_cannot_have_an_accessibility_modifier);
    if (parameter->body)
        return c.grammarErrorOnNode(parameter->body, Diagnostics::An_index_signature_parameter_cannot_have_a_question_mark);
    if (parameter->initializer)
        return c.grammarErrorOnNode(parameter->name, Diagnostics::An_index_signature_parameter_cannot_have_an_initializer);
    if (!parameter->type)
        return c.grammarErrorOnNode(parameter->name, Diagnostics::An_index_signature_parameter_must_have_a_type_annotation);
    Type* const type = c.getTypeFromTypeNode(parameter->type);
    if (c.someType(type, [](Type* t) { return (t->flags & TypeFlags::StringOrNumberLiteralOrUnique) != 0; }) || c.isGenericType(type))
        return c.grammarErrorOnNode(parameter->name, Diagnostics::An_index_signature_parameter_type_cannot_be_a_literal_type_or_generic_type_Consider_using_a_mapped_object_type_instead);
    if (!c.everyType(type, [&](Type* t) { return c.isValidIndexKeyType(t); }))
        return c.grammarErrorOnNode(parameter->name, Diagnostics::An_index_signature_parameter_type_must_be_string_number_symbol_or_a_template_literal_type);
    return false;
}

bool checkGrammarForAtLeastOneTypeArgument(Checker& c, Node* node, NodeList typeArguments)
{
    if (!typeArguments.present() || !typeArguments.empty())
        return false;
    const std::uint32_t start = typeArguments.pos() - 1;
    const std::uint32_t end = skipTrivia(textOfFile(node), typeArguments.endPos()) + 1;
    return c.grammarErrorAtPos(node, start, end - start, Diagnostics::Type_argument_list_cannot_be_empty);
}

bool checkGrammarHeritageClause(Checker& c, Node* node)
{
    if (c.checkGrammarForDisallowedTrailingComma(node->list))
        return true;
    if (node->list.empty()) {
        const std::string_view keyword = tokenToString(node->op);
        return c.grammarErrorAtPos(node, node->pos + std::uint32_t(keyword.size()), 0, Diagnostics::_0_list_cannot_be_empty, {keyword});
    }
    for (Node* const type : node->list)
        if (c.checkGrammarExpressionWithTypeArguments(type))
            return true;
    return false;
}

// ---- declarations ----

bool isNumericLiteralWithSign(const Node* expr, Kind literal)
{
    return expr->is(literal) ||
           (expr->is(Kind::PrefixUnaryExpression) && expr->op == Kind::MinusToken && expr->expression->is(literal));
}

bool isStringOrNumberLiteralExpression(const Node* expr)
{
    return isStringOrNumericLiteralLike(expr) || isNumericLiteralWithSign(expr, Kind::NumericLiteral);
}

bool isSimpleLiteralEnumReference(Checker& c, Node* expr)
{
    const bool isAccess = expr->is(Kind::PropertyAccessExpression) ||
                          (expr->is(Kind::ElementAccessExpression) && isStringOrNumberLiteralExpression(expr->initializer));
    return isAccess && isEntityNameExpression(expr->expression) &&
           (c.checkExpressionCached(expr)->flags & TypeFlags::EnumLike) != 0;
}

bool checkAmbientInitializer(Checker& c, Node* node)
{
    Node* const initializer = node->initializer;
    if (!initializer)
        return false;
    const bool isInvalidInitializer =
        !(isStringOrNumberLiteralExpression(initializer) || isSimpleLiteralEnumReference(c, initializer) ||
          initializer->is(Kind::TrueKeyword) || initializer->is(Kind::FalseKeyword) ||
          isNumericLiteralWithSign(initializer, Kind::BigIntLiteral));
    const bool isConstOrReadonly = (getCombinedModifierFlags(node) & ModifierFlags::Readonly &&
                                    !isParameterPropertyDeclaration(node, node->parent)) ||
                                   (node->is(Kind::VariableDeclaration) && isVarConstLike(node));
    if (!isConstOrReadonly || node->type)
        return c.grammarErrorOnNode(initializer, Diagnostics::Initializers_are_not_allowed_in_ambient_contexts);
    return isInvalidInitializer && c.grammarErrorOnNode(initializer, Diagnostics::A_const_initializer_in_an_ambient_context_must_be_a_string_or_numeric_literal_or_literal_enum_reference);
}

const Message& messageForExclamationToken(const Node* node)
{
    return node->initializer ? Diagnostics::Declarations_with_initializers_cannot_also_have_definite_assignment_assertions : !node->type ? Diagnostics::Declarations_with_definite_assignment_assertions_must_also_have_type_annotations : Diagnostics::A_definite_assignment_assertion_is_not_permitted_in_this_context;
}

bool checkESModuleMarker(Checker& c, Node* name)
{
    if (name->is(Kind::Identifier))
        // It is about the JavaScript that is written, so TypeScript does not say it when it writes none.
        return !isTrue(c.options.noEmit) && str(name->text) == "__esModule" && c.grammarErrorOnNode(name, Diagnostics::Identifier_expected_esModule_is_reserved_as_an_exported_marker_when_transforming_ECMAScript_modules);
    for (Node* const element : name->list)
        if (!element->is(Kind::OmittedExpression))
            return checkESModuleMarker(c, element->name);
    return false;
}

bool checkGrammarNameInLetOrConstDeclarations(Checker& c, Node* name)
{
    if (name->is(Kind::Identifier))
        return str(name->text) == "let" && c.grammarErrorOnNode(name, Diagnostics::let_is_not_allowed_to_be_used_as_a_name_in_let_or_const_declarations);
    for (Node* const element : name->list)
        if (!element->is(Kind::OmittedExpression))
            checkGrammarNameInLetOrConstDeclarations(c, element->name);
    return false;
}

bool allowBlockDeclarations(const Node* parent)
{
    switch (parent->kind) {
        case Kind::IfStatement:
        case Kind::DoStatement:
        case Kind::WhileStatement:
        case Kind::WithStatement:
        case Kind::ForStatement:
        case Kind::ForInStatement:
        case Kind::ForOfStatement: return false;
        case Kind::LabeledStatement: return allowBlockDeclarations(parent->parent);
        default: return true;
    }
}

bool doesAccessorHaveCorrectParameterCount(const Node* accessor)
{
    const std::size_t expected = accessor->is(Kind::GetAccessor) ? 0 : 1;
    return accessor->list.size() == expected || (accessor->list.size() == expected + 1 && getThisParameter(accessor));
}

bool checkGrammarTopLevelElementForRequiredDeclareModifier(Checker& c, Node* node)
{
    // "interface", "type", "import", "export" and "export as namespace" need no "declare".
    switch (node->kind) {
        case Kind::InterfaceDeclaration:
        case Kind::TypeAliasDeclaration:
        case Kind::ImportDeclaration:
        case Kind::ImportEqualsDeclaration:
        case Kind::ExportDeclaration:
        case Kind::ExportAssignment:
        case Kind::NamespaceExportDeclaration: return false;
        default: break;
    }
    if (hasSyntacticModifier(node, ModifierFlags::Ambient | ModifierFlags::Export | ModifierFlags::Default))
        return false;
    return c.grammarErrorOnFirstToken(node, Diagnostics::Top_level_declarations_in_d_ts_files_must_start_with_either_a_declare_or_export_modifier);
}

// ---- JSX ----

bool checkGrammarJsxName(Checker& c, Node* node)
{
    if (node->is(Kind::PropertyAccessExpression) && node->expression->is(Kind::JsxNamespacedName))
        return c.grammarErrorOnNode(node->expression, Diagnostics::JSX_property_access_expressions_cannot_include_JSX_namespace_names);
    const JsxEmit jsx = c.options.jsx;
    const bool jsxTransformEnabled = jsx == JsxEmit::React || jsx == JsxEmit::ReactJSX || jsx == JsxEmit::ReactJSXDev;
    if (node->is(Kind::JsxNamespacedName) && jsxTransformEnabled && !isIntrinsicJsxName(str(node->expression->text)))
        return c.grammarErrorOnNode(node, Diagnostics::React_components_cannot_include_JSX_namespace_names);
    return false;
}

/// "using" or "await using" of a declaration list.
const char* blockScopeKindText(std::uint32_t blockScopeKind)
{
    switch (blockScopeKind) {
        case NodeFlags::Let: return "let";
        case NodeFlags::Const: return "const";
        case NodeFlags::Using: return "using";
        case NodeFlags::AwaitUsing: return "await using";
        default: return "";
    }
}

/// What an object literal has under one name so far.
namespace DeclarationMeaning {
enum : unsigned { GetAccessor = 1, SetAccessor = 2, PropertyAssignment = 4, Method = 8, GetOrSetAccessor = GetAccessor | SetAccessor };
}

}  // namespace

// -------------------------------------------------------------------------------------------------------------- reporting ---

bool Checker::hasParseDiagnostics(SourceFile* file)
{
    return !file->parseDiagnostics.empty();
}

bool Checker::grammarErrorOnFirstToken(const Node* node, const Message& message, const MessageArgs& args)
{
    SourceFile* const sourceFile = getSourceFileOfNode(node);
    if (hasParseDiagnostics(sourceFile))
        return false;
    std::uint32_t start = 0, length = 0;
    getSpanOfTokenAtPosition(sourceFile, node->pos, start, length);
    errorAt(sourceFile, start, length, message, args);
    return true;
}

bool Checker::grammarErrorAtPos(const Node* nodeForSourceFile, std::uint32_t start, std::uint32_t length, const Message& message, const MessageArgs& args)
{
    SourceFile* const sourceFile = getSourceFileOfNode(nodeForSourceFile);
    if (hasParseDiagnostics(sourceFile))
        return false;
    errorAt(sourceFile, start, length, message, args);
    return true;
}

bool Checker::grammarErrorOnNode(const Node* node, const Message& message, const MessageArgs& args)
{
    if (hasParseDiagnostics(getSourceFileOfNode(node)))
        return false;
    error(node, message, args);
    return true;
}

// -------------------------------------------------------------------------------------------------------------- modifiers ---

bool Checker::checkGrammarModifiers(Node* node)
{
    if (canHaveIllegalDecorators(node))
        for (Node* const m : node->modifiers)
            if (m->is(Kind::Decorator))
                return grammarErrorOnFirstToken(m, Diagnostics::Decorators_are_not_valid_here);
    if (!node->modifiers.present())
        return false;
    if (Node* const modifier = findFirstIllegalModifier(node))
        return grammarErrorOnFirstToken(modifier, Diagnostics::Modifiers_cannot_appear_here);

    if (node->is(Kind::Parameter) && parameterIsThisKeyword(node))
        return grammarErrorOnFirstToken(node, Diagnostics::Neither_decorators_nor_modifiers_may_be_applied_to_this_parameters);

    const std::uint32_t blockScopeKind = node->is(Kind::VariableStatement) ? node->body->flags & NodeFlags::BlockScoped : 0;
    Node *lastStatic = nullptr, *lastDeclare = nullptr, *lastAsync = nullptr, *lastOverride = nullptr, *firstDecorator = nullptr;
    std::uint32_t flags = 0;
    // Decorators can come before the modifiers or after "export" and "default", not at both places.
    bool hasLeadingDecorators = false;
    const auto alreadySeen = [&](Node* modifier) {
        return grammarErrorOnNode(modifier, Diagnostics::_0_modifier_already_seen, {tokenToString(modifier->kind)});
    };
    const auto mustPrecede = [&](Node* modifier, const char* first, const char* second) {
        return grammarErrorOnNode(modifier, Diagnostics::_0_modifier_must_precede_1_modifier, {first, second});
    };
    const auto cannotBeUsedWith = [&](Node* modifier, const char* one, const char* other) {
        return grammarErrorOnNode(modifier, Diagnostics::_0_modifier_cannot_be_used_with_1_modifier, {one, other});
    };
    const auto cannotAppearOnUsing = [&](Node* modifier) {
        return grammarErrorOnNode(modifier, blockScopeKind == NodeFlags::Using ? Diagnostics::_0_modifier_cannot_appear_on_a_using_declaration : Diagnostics::_0_modifier_cannot_appear_on_an_await_using_declaration, {tokenToString(modifier->kind)});
    };
    const bool isUsing = blockScopeKind == NodeFlags::Using || blockScopeKind == NodeFlags::AwaitUsing;
    for (Node* const modifier : node->modifiers) {
        if (modifier->is(Kind::Decorator)) {
            if (!nodeCanBeDecorated(legacyDecorators, node, node->parent, node->parent->parent)) {
                if (node->is(Kind::MethodDeclaration) && !nodeIsPresent(node->body))
                    return grammarErrorOnFirstToken(node, Diagnostics::A_decorator_can_only_decorate_a_method_implementation_not_an_overload);
                return grammarErrorOnFirstToken(node, Diagnostics::Decorators_are_not_valid_here);
            }
            if (legacyDecorators && isAccessorKind(node)) {
                Node *firstAccessor = nullptr, *secondAccessor = nullptr;
                getAllAccessorDeclarations(getSymbolOfDeclaration(node), firstAccessor, secondAccessor);
                if (hasDecorators(firstAccessor) && node == secondAccessor)
                    return grammarErrorOnFirstToken(node, Diagnostics::Decorators_cannot_be_applied_to_multiple_get_Slashset_accessors_of_the_same_name);
            }
            if (flags & ~(ModifierFlags::ExportDefault | ModifierFlags::Decorator))
                return grammarErrorOnNode(modifier, Diagnostics::Decorators_are_not_valid_here);
            if (hasLeadingDecorators && flags & ~ModifierFlags::Decorator) {
                if (hasParseDiagnostics(getSourceFileOfNode(modifier)))
                    return false;
                addRelatedInfo(error(modifier, Diagnostics::Decorators_may_not_appear_after_export_or_export_default_if_they_also_appear_before_export), createDiagnosticForNode(firstDecorator, Diagnostics::Decorator_used_before_export_here));
                return true;
            }
            flags |= ModifierFlags::Decorator;
            if (!(flags & ~ModifierFlags::Decorator))
                hasLeadingDecorators = true;
            if (!firstDecorator)
                firstDecorator = modifier;
            continue;
        }
        const char* const text = tokenToString(modifier->kind);
        if (!modifier->is(Kind::ReadonlyKeyword)) {
            if (node->is(Kind::PropertySignature) || node->is(Kind::MethodSignature))
                return grammarErrorOnNode(modifier, Diagnostics::_0_modifier_cannot_appear_on_a_type_member, {text});
            if (node->is(Kind::IndexSignature) && (!modifier->is(Kind::StaticKeyword) || !isClassLike(node->parent)))
                return grammarErrorOnNode(modifier, Diagnostics::_0_modifier_cannot_appear_on_an_index_signature, {text});
        }
        if (!modifier->is(Kind::InKeyword) && !modifier->is(Kind::OutKeyword) && !modifier->is(Kind::ConstKeyword) &&
            node->is(Kind::TypeParameter))
            return grammarErrorOnNode(modifier, Diagnostics::_0_modifier_cannot_appear_on_a_type_parameter, {text});
        const Node* const parent = node->parent;
        const bool isWritten = !(modifier->flags & NodeFlags::Reparsed);  // (those of a comment come last, in any order)
        switch (modifier->kind) {
            case Kind::ConstKeyword:
                if (!node->is(Kind::EnumDeclaration) && !node->is(Kind::TypeParameter))
                    return grammarErrorOnNode(node, Diagnostics::A_class_member_cannot_have_the_0_keyword, {text});
                if (node->is(Kind::TypeParameter) &&
                    !(isFunctionLikeDeclaration(parent) || isClassLike(parent) || parent->is(Kind::FunctionType) ||
                      parent->is(Kind::ConstructorType) || parent->is(Kind::CallSignature) ||
                      parent->is(Kind::ConstructSignature) || parent->is(Kind::MethodSignature)))
                    return grammarErrorOnNode(modifier, Diagnostics::_0_modifier_can_only_appear_on_a_type_parameter_of_a_function_method_or_class, {text});
                break;
            case Kind::OverrideKeyword:
                // On a parameter that is no parameter property it is checkParameter that reports.
                if (flags & ModifierFlags::Override)
                    return alreadySeen(modifier);
                if (flags & ModifierFlags::Ambient)
                    return cannotBeUsedWith(modifier, "override", "declare");
                if (flags & ModifierFlags::Readonly && isWritten)
                    return mustPrecede(modifier, "override", "readonly");
                if (flags & ModifierFlags::Accessor && isWritten)
                    return mustPrecede(modifier, "override", "accessor");
                if (flags & ModifierFlags::Async && isWritten)
                    return mustPrecede(modifier, "override", "async");
                flags |= ModifierFlags::Override;
                lastOverride = modifier;
                break;
            case Kind::PublicKeyword:
            case Kind::ProtectedKeyword:
            case Kind::PrivateKeyword:
                if (flags & ModifierFlags::AccessibilityModifier)
                    return grammarErrorOnNode(modifier, Diagnostics::Accessibility_modifier_already_seen);
                if (flags & ModifierFlags::Override && isWritten)
                    return mustPrecede(modifier, text, "override");
                if (flags & ModifierFlags::Static && isWritten)
                    return mustPrecede(modifier, text, "static");
                if (flags & ModifierFlags::Accessor && isWritten)
                    return mustPrecede(modifier, text, "accessor");
                if (flags & ModifierFlags::Readonly && isWritten)
                    return mustPrecede(modifier, text, "readonly");
                if (flags & ModifierFlags::Async && isWritten)
                    return mustPrecede(modifier, text, "async");
                if (isSourceFileOrModuleBlock(parent))
                    return grammarErrorOnNode(modifier, Diagnostics::_0_modifier_cannot_appear_on_a_module_or_namespace_element, {text});
                if (flags & ModifierFlags::Abstract)
                    return modifier->is(Kind::PrivateKeyword) ? cannotBeUsedWith(modifier, text, "abstract")
                                                              : mustPrecede(modifier, text, "abstract");
                if (isPrivateIdentifierClassElementDeclaration(node))
                    return grammarErrorOnNode(modifier, Diagnostics::An_accessibility_modifier_cannot_be_used_with_a_private_identifier);
                flags |= modifierToFlag(modifier->kind);
                break;
            case Kind::StaticKeyword:
                if (flags & ModifierFlags::Static)
                    return alreadySeen(modifier);
                if (flags & ModifierFlags::Readonly)
                    return mustPrecede(modifier, "static", "readonly");
                if (flags & ModifierFlags::Async)
                    return mustPrecede(modifier, "static", "async");
                if (flags & ModifierFlags::Accessor)
                    return mustPrecede(modifier, "static", "accessor");
                if (isSourceFileOrModuleBlock(parent))
                    return grammarErrorOnNode(modifier, Diagnostics::_0_modifier_cannot_appear_on_a_module_or_namespace_element, {text});
                if (node->is(Kind::Parameter))
                    return grammarErrorOnNode(modifier, Diagnostics::_0_modifier_cannot_appear_on_a_parameter, {text});
                if (flags & ModifierFlags::Abstract)
                    return cannotBeUsedWith(modifier, "static", "abstract");
                if (flags & ModifierFlags::Override)
                    return mustPrecede(modifier, "static", "override");
                flags |= ModifierFlags::Static;
                lastStatic = modifier;
                break;
            case Kind::AccessorKeyword:
                if (flags & ModifierFlags::Accessor)
                    return alreadySeen(modifier);
                if (flags & ModifierFlags::Readonly)
                    return cannotBeUsedWith(modifier, "accessor", "readonly");
                if (flags & ModifierFlags::Ambient)
                    return cannotBeUsedWith(modifier, "accessor", "declare");
                if (!node->is(Kind::PropertyDeclaration))
                    return grammarErrorOnNode(modifier, Diagnostics::accessor_modifier_can_only_appear_on_a_property_declaration);
                flags |= ModifierFlags::Accessor;
                break;
            case Kind::ReadonlyKeyword:
                if (flags & ModifierFlags::Readonly)
                    return alreadySeen(modifier);
                if (!node->is(Kind::PropertyDeclaration) && !node->is(Kind::PropertySignature) &&
                    !node->is(Kind::IndexSignature) && !node->is(Kind::Parameter))
                    return grammarErrorOnNode(modifier, Diagnostics::readonly_modifier_can_only_appear_on_a_property_declaration_or_index_signature);
                if (flags & ModifierFlags::Accessor)
                    return cannotBeUsedWith(modifier, "readonly", "accessor");
                flags |= ModifierFlags::Readonly;
                break;
            case Kind::ExportKeyword:
                if (isTrue(options.verbatimModuleSyntax) && !(node->flags & NodeFlags::Ambient) &&
                    !node->is(Kind::TypeAliasDeclaration) && !node->is(Kind::InterfaceDeclaration) &&
                    // whether a namespace has values is looked at later
                    !node->is(Kind::ModuleDeclaration) && parent->is(Kind::SourceFile) &&
                    program.getEmitModuleFormatOfFile(getSourceFileOfNode(node)) == ModuleKind::CommonJS)
                    return grammarErrorOnNode(modifier, Diagnostics::A_top_level_export_modifier_cannot_be_used_on_value_declarations_in_a_CommonJS_module_when_verbatimModuleSyntax_is_enabled);
                if (flags & ModifierFlags::Export)
                    return alreadySeen(modifier);
                if (flags & ModifierFlags::Ambient)
                    return mustPrecede(modifier, "export", "declare");
                if (flags & ModifierFlags::Abstract)
                    return mustPrecede(modifier, "export", "abstract");
                if (flags & ModifierFlags::Async)
                    return mustPrecede(modifier, "export", "async");
                if (isClassLike(parent))
                    return grammarErrorOnNode(modifier, Diagnostics::_0_modifier_cannot_appear_on_class_elements_of_this_kind, {text});
                if (node->is(Kind::Parameter))
                    return grammarErrorOnNode(modifier, Diagnostics::_0_modifier_cannot_appear_on_a_parameter, {text});
                if (isUsing)
                    return cannotAppearOnUsing(modifier);
                flags |= ModifierFlags::Export;
                break;
            case Kind::DefaultKeyword: {
                const Node* const container = parent->is(Kind::SourceFile) ? parent : parent->parent;
                if (container && container->is(Kind::ModuleDeclaration) && !isAmbientModule(container))
                    return grammarErrorOnNode(modifier, Diagnostics::A_default_export_can_only_be_used_in_an_ECMAScript_style_module);
                if (isUsing)
                    return cannotAppearOnUsing(modifier);
                if (!(flags & ModifierFlags::Export))
                    return mustPrecede(modifier, "export", "default");
                flags |= ModifierFlags::Default;
                break;
            }
            case Kind::DeclareKeyword:
                if (flags & ModifierFlags::Ambient)
                    return alreadySeen(modifier);
                if (flags & ModifierFlags::Abstract)
                    return mustPrecede(modifier, "declare", "abstract");
                if (flags & ModifierFlags::Async)
                    return grammarErrorOnNode(modifier, Diagnostics::_0_modifier_cannot_be_used_in_an_ambient_context, {"async"});
                if (flags & ModifierFlags::Override)
                    return grammarErrorOnNode(modifier, Diagnostics::_0_modifier_cannot_be_used_in_an_ambient_context, {"override"});
                if (isClassLike(parent) && !node->is(Kind::PropertyDeclaration))
                    return grammarErrorOnNode(modifier, Diagnostics::_0_modifier_cannot_appear_on_class_elements_of_this_kind, {text});
                if (node->is(Kind::Parameter))
                    return grammarErrorOnNode(modifier, Diagnostics::_0_modifier_cannot_appear_on_a_parameter, {text});
                if (isUsing)
                    return cannotAppearOnUsing(modifier);
                if (parent->flags & NodeFlags::Ambient && parent->is(Kind::ModuleBlock))
                    return grammarErrorOnNode(modifier, Diagnostics::A_declare_modifier_cannot_be_used_in_an_already_ambient_context);
                if (isPrivateIdentifierClassElementDeclaration(node))
                    return grammarErrorOnNode(modifier, Diagnostics::_0_modifier_cannot_be_used_with_a_private_identifier, {text});
                if (flags & ModifierFlags::Accessor)
                    return cannotBeUsedWith(modifier, "declare", "accessor");
                flags |= ModifierFlags::Ambient;
                lastDeclare = modifier;
                break;
            case Kind::AbstractKeyword:
                if (flags & ModifierFlags::Abstract)
                    return alreadySeen(modifier);
                if (!node->is(Kind::ClassDeclaration) && !node->is(Kind::ConstructorType)) {
                    if (!node->is(Kind::MethodDeclaration) && !node->is(Kind::PropertyDeclaration) && !isAccessorKind(node))
                        return grammarErrorOnNode(modifier, Diagnostics::abstract_modifier_can_only_appear_on_a_class_method_or_property_declaration);
                    if (!parent->is(Kind::ClassDeclaration) || !hasSyntacticModifier(parent, ModifierFlags::Abstract))
                        return grammarErrorOnNode(modifier, node->is(Kind::PropertyDeclaration) ? Diagnostics::Abstract_properties_can_only_appear_within_an_abstract_class : Diagnostics::Abstract_methods_can_only_appear_within_an_abstract_class);
                    if (flags & ModifierFlags::Static)
                        return cannotBeUsedWith(modifier, "static", "abstract");
                    if (flags & ModifierFlags::Private)
                        return cannotBeUsedWith(modifier, "private", "abstract");
                    if (flags & ModifierFlags::Async && lastAsync)
                        return cannotBeUsedWith(lastAsync, "async", "abstract");
                    if (flags & ModifierFlags::Override)
                        return mustPrecede(modifier, "abstract", "override");
                    if (flags & ModifierFlags::Accessor)
                        return mustPrecede(modifier, "abstract", "accessor");
                }
                if (isPrivateIdentifier(node->name))
                    return grammarErrorOnNode(modifier, Diagnostics::_0_modifier_cannot_be_used_with_a_private_identifier, {text});
                flags |= ModifierFlags::Abstract;
                break;
            case Kind::AsyncKeyword:
                if (flags & ModifierFlags::Async)
                    return alreadySeen(modifier);
                if (flags & ModifierFlags::Ambient || parent->flags & NodeFlags::Ambient)
                    return grammarErrorOnNode(modifier, Diagnostics::_0_modifier_cannot_be_used_in_an_ambient_context, {text});
                if (node->is(Kind::Parameter))
                    return grammarErrorOnNode(modifier, Diagnostics::_0_modifier_cannot_appear_on_a_parameter, {text});
                if (flags & ModifierFlags::Abstract)
                    return cannotBeUsedWith(modifier, "async", "abstract");
                flags |= ModifierFlags::Async;
                lastAsync = modifier;
                break;
            case Kind::InKeyword:
            case Kind::OutKeyword: {
                const std::uint32_t inOutFlag = modifier->is(Kind::InKeyword) ? ModifierFlags::In : ModifierFlags::Out;
                if (!node->is(Kind::TypeParameter) || !(parent->is(Kind::InterfaceDeclaration) || isClassLike(parent) ||
                                                        parent->is(Kind::TypeAliasDeclaration) || parent->is(Kind::JSDocTypedefTag)))
                    return grammarErrorOnNode(modifier, Diagnostics::_0_modifier_can_only_appear_on_a_type_parameter_of_a_class_interface_or_type_alias, {text});
                if (flags & inOutFlag)
                    return alreadySeen(modifier);
                if (inOutFlag == ModifierFlags::In && flags & ModifierFlags::Out)
                    return mustPrecede(modifier, "in", "out");
                flags |= inOutFlag;
                break;
            }
            default: break;
        }
    }

    if (node->is(Kind::Constructor)) {
        if (flags & ModifierFlags::Static)
            return grammarErrorOnNode(lastStatic, Diagnostics::_0_modifier_cannot_appear_on_a_constructor_declaration, {"static"});
        if (flags & ModifierFlags::Override)
            return grammarErrorOnNode(lastOverride, Diagnostics::_0_modifier_cannot_appear_on_a_constructor_declaration, {"override"});
        if (flags & ModifierFlags::Async)
            return grammarErrorOnNode(lastAsync, Diagnostics::_0_modifier_cannot_appear_on_a_constructor_declaration, {"async"});
        return false;
    }
    if ((node->is(Kind::ImportDeclaration) || node->is(Kind::ImportEqualsDeclaration)) && flags & ModifierFlags::Ambient)
        return grammarErrorOnNode(lastDeclare, Diagnostics::A_0_modifier_cannot_be_used_with_an_import_declaration, {"declare"});
    if (node->is(Kind::Parameter) && flags & ModifierFlags::ParameterPropertyModifier) {
        if (isBindingPattern(node->name))
            return grammarErrorOnNode(node, Diagnostics::A_parameter_property_may_not_be_declared_using_a_binding_pattern);
        if (node->token)
            return grammarErrorOnNode(node, Diagnostics::A_parameter_property_cannot_be_declared_using_a_rest_parameter);
    }
    if (flags & ModifierFlags::Async)
        return checkGrammarAsyncModifier(*this, node, lastAsync);
    return false;
}

// ------------------------------------------------------------------------------------------ lists, functions, classes ---

bool Checker::checkGrammarForDisallowedTrailingComma(NodeList list, const Message& message)
{
    if (!list.hasTrailingComma() || list.empty())
        return false;
    return grammarErrorAtPos(list[0], skipTrivia(textOfFile(list[0]), list.back()->end), 1, message);
}

bool Checker::checkGrammarTypeParameterList(NodeList typeParameters, SourceFile* file)
{
    if (!typeParameters.present() || !typeParameters.empty())
        return false;
    const std::uint32_t start = typeParameters.pos() - 1;
    const std::uint32_t end = skipTrivia(file->text, typeParameters.endPos()) + 1;
    return grammarErrorAtPos(file->node, start, end - start, Diagnostics::Type_parameter_list_cannot_be_empty);
}

bool Checker::checkGrammarParameterList(NodeList parameters)
{
    bool seenOptionalParameter = false;
    const std::size_t parameterCount = parameters.size();
    for (std::size_t i = 0; i < parameterCount; ++i) {
        Node* const parameter = parameters[i];
        if (parameter->token) {
            if (i != parameterCount - 1)
                return grammarErrorOnNode(parameter->token, Diagnostics::A_rest_parameter_must_be_last_in_a_parameter_list);
            // In an ambient context "...rest," is allowed.
            if (!(parameter->flags & NodeFlags::Ambient))
                checkGrammarForDisallowedTrailingComma(parameters, Diagnostics::A_rest_parameter_or_binding_pattern_may_not_have_a_trailing_comma);
            if (parameter->body)
                return grammarErrorOnNode(parameter->body, Diagnostics::A_rest_parameter_cannot_be_optional);
            if (parameter->initializer)
                return grammarErrorOnNode(parameter->name, Diagnostics::A_rest_parameter_cannot_have_an_initializer);
        } else if (isOptionalParameter(parameter)) {
            seenOptionalParameter = true;
            // A "?" that a JSDoc comment stands for may go with an initializer.
            if (parameter->body && !(parameter->body->flags & NodeFlags::Reparsed) && parameter->initializer)
                return grammarErrorOnNode(parameter->name, Diagnostics::Parameter_cannot_have_question_mark_and_initializer);
        } else if (seenOptionalParameter && !parameter->initializer) {
            return grammarErrorOnNode(parameter->name, Diagnostics::A_required_parameter_cannot_follow_an_optional_parameter);
        }
    }
    return false;
}

bool Checker::checkGrammarFunctionLikeDeclaration(Node* node)
{
    SourceFile* const file = getSourceFileOfNode(node);
    return checkGrammarModifiers(node) || checkGrammarTypeParameterList(node->typeParameters, file) ||
           checkGrammarParameterList(node->list) || checkGrammarArrowFunction(node, file) ||
           (isFunctionLikeDeclaration(node) && checkGrammarForUseStrictSimpleParameterList(*this, node));
}

bool Checker::checkGrammarClassLikeDeclaration(Node* node)
{
    return checkGrammarClassDeclarationHeritageClauses(node) ||
           checkGrammarTypeParameterList(node->typeParameters, getSourceFileOfNode(node));
}

bool Checker::checkGrammarArrowFunction(Node* node, SourceFile* file)
{
    if (!node->is(Kind::ArrowFunction))
        return false;
    const NodeList typeParameters = node->typeParameters;
    if (typeParameters.size() == 1 && !typeParameters.hasTrailingComma() && !typeParameters[0]->type) {
        const std::string_view name = file->fileName;
        const std::string_view extension = name.size() > 4 ? name.substr(name.size() - 4) : std::string_view();
        if (extension == ".mts" || extension == ".cts")
            grammarErrorOnNode(typeParameters[0], Diagnostics::This_syntax_is_reserved_in_files_with_the_mts_or_cts_extension_Add_a_trailing_comma_or_explicit_constraint);
    }
    // TypeScript compares the line on which the token's leading blanks start with the line of its end.
    std::uint32_t startLine = 0, endLine = 0, column = 0;
    file->lineAndColumn(endOfTokenBeforeArrow(node, file->text), startLine, column);
    file->lineAndColumn(node->token->end, endLine, column);
    return startLine != endLine && grammarErrorOnNode(node->token, Diagnostics::Line_terminator_not_permitted_before_arrow);
}

bool Checker::checkGrammarIndexSignature(Node* node)
{
    const bool isWrong = checkGrammarModifiers(node) || checkGrammarIndexSignatureParameters(*this, node);
    if (!node->type && noImplicitAny)
        return grammarErrorOnNode(node, Diagnostics::Index_signature_which_lacks_type_annotation_implicitly_has_an_any_type);
    return isWrong;
}

bool Checker::checkGrammarTypeArguments(Node* node, NodeList typeArguments)
{
    return checkGrammarForDisallowedTrailingComma(typeArguments) || checkGrammarForAtLeastOneTypeArgument(*this, node, typeArguments);
}

bool Checker::checkGrammarTaggedTemplateChain(Node* node)
{
    return (node->token || node->flags & NodeFlags::OptionalChain) && grammarErrorOnNode(node->body, Diagnostics::Tagged_template_expressions_are_not_permitted_in_an_optional_chain);
}

bool Checker::checkGrammarExpressionWithTypeArguments(Node* node)
{
    if (node->is(Kind::ExpressionWithTypeArguments) && node->expression->is(Kind::ImportKeyword) && node->typeArguments().present())
        return grammarErrorOnNode(node, Diagnostics::This_use_of_import_is_invalid_import_calls_can_be_written_but_they_must_have_parentheses_and_cannot_have_type_arguments);
    return checkGrammarTypeArguments(node, node->typeArguments());
}

bool Checker::checkGrammarClassDeclarationHeritageClauses(Node* node)
{
    if (checkGrammarModifiers(node))
        return false;
    bool seenExtendsClause = false, seenImplementsClause = false;
    for (Node* const heritageClause : heritageClauses(node)) {
        if (heritageClause->op == Kind::ExtendsKeyword) {
            if (seenExtendsClause)
                return grammarErrorOnFirstToken(heritageClause, Diagnostics::extends_clause_already_seen);
            if (seenImplementsClause)
                return grammarErrorOnFirstToken(heritageClause, Diagnostics::extends_clause_must_precede_implements_clause);
            if (heritageClause->list.size() > 1)
                return grammarErrorOnFirstToken(heritageClause->list[1], Diagnostics::Classes_can_only_extend_a_single_class);
            seenExtendsClause = true;
        } else {
            if (seenImplementsClause)
                return grammarErrorOnFirstToken(heritageClause, Diagnostics::implements_clause_already_seen);
            seenImplementsClause = true;
        }
        checkGrammarHeritageClause(*this, heritageClause);
    }
    return false;
}

bool Checker::checkGrammarInterfaceDeclaration(Node* node)
{
    bool seenExtendsClause = false;
    for (Node* const heritageClause : heritageClauses(node)) {
        if (heritageClause->op != Kind::ExtendsKeyword)
            return grammarErrorOnFirstToken(heritageClause, Diagnostics::Interface_declaration_cannot_have_implements_clause);
        if (seenExtendsClause)
            return grammarErrorOnFirstToken(heritageClause, Diagnostics::extends_clause_already_seen);
        seenExtendsClause = true;
        checkGrammarHeritageClause(*this, heritageClause);
    }
    return false;
}

bool Checker::checkGrammarComputedPropertyName(Node* node)
{
    return node->is(Kind::ComputedPropertyName) && isCommaSequence(node->expression) && grammarErrorOnNode(node->expression, Diagnostics::A_comma_expression_is_not_allowed_in_a_computed_property_name);
}

bool Checker::checkGrammarForGenerator(Node* node)
{
    Node* const asteriskToken = node->expression;
    if (!asteriskToken)
        return false;
    if (node->flags & NodeFlags::Ambient)
        return grammarErrorOnNode(asteriskToken, Diagnostics::Generators_are_not_allowed_in_an_ambient_context);
    return !node->body && grammarErrorOnNode(asteriskToken, Diagnostics::An_overload_signature_cannot_be_declared_as_a_generator);
}

bool Checker::checkGrammarForInvalidQuestionMark(Node* questionToken, const Message& message)
{
    return questionToken && grammarErrorOnNode(questionToken, message);
}

bool Checker::checkGrammarForInvalidExclamationToken(Node* exclamationToken, const Message& message)
{
    return exclamationToken && grammarErrorOnNode(exclamationToken, message);
}

bool Checker::checkGrammarObjectLiteralExpression(Node* node, bool inDestructuring)
{
    std::unordered_map<Atom, unsigned> seen;
    for (Node* const prop : node->list) {
        if (prop->is(Kind::SpreadAssignment)) {
            if (inDestructuring) {
                const Node* const expression = skipParentheses(prop->expression);
                if (expression->is(Kind::ArrayLiteralExpression) || expression->is(Kind::ObjectLiteralExpression))
                    return grammarErrorOnNode(prop->expression, Diagnostics::A_rest_element_cannot_contain_a_binding_pattern);
            }
            continue;
        }
        Node* const name = prop->name;
        checkGrammarComputedPropertyName(name);
        if (prop->is(Kind::ShorthandPropertyAssignment) && !inDestructuring && prop->initializer)
            grammarErrorAtPos(prop, skipTrivia(textOfFile(prop), prop->token ? prop->token->end : name->end), 1, Diagnostics::Did_you_mean_to_use_a_Colon_An_can_only_follow_a_property_name_when_the_containing_object_literal_is_part_of_a_destructuring_pattern);
        if (name->is(Kind::PrivateIdentifier))
            grammarErrorOnNode(name, Diagnostics::Private_identifiers_are_not_allowed_outside_class_bodies);
        // "async" on a method is the only modifier there is here.
        for (Node* const mod : prop->modifiers)
            if (isModifierNode(mod) && (!mod->is(Kind::AsyncKeyword) || !prop->is(Kind::MethodDeclaration)))
                grammarErrorOnNode(mod, Diagnostics::_0_modifier_cannot_be_used_here, {getTextOfNode(mod)});

        unsigned currentKind = 0;
        switch (prop->kind) {
            case Kind::ShorthandPropertyAssignment:
            case Kind::PropertyAssignment:
                checkGrammarForInvalidExclamationToken(exclamationTokenOf(prop), Diagnostics::A_definite_assignment_assertion_is_not_permitted_in_this_context);
                checkGrammarForInvalidQuestionMark(questionTokenOf(prop), Diagnostics::An_object_member_cannot_be_declared_optional);
                if (name->is(Kind::NumericLiteral))
                    checkGrammarNumericLiteral(name);
                if (name->is(Kind::BigIntLiteral))
                    error(name, Diagnostics::A_bigint_literal_cannot_be_used_as_a_property_name);
                currentKind = DeclarationMeaning::PropertyAssignment;
                break;
            case Kind::MethodDeclaration: currentKind = DeclarationMeaning::Method; break;
            case Kind::GetAccessor: currentKind = DeclarationMeaning::GetAccessor; break;
            case Kind::SetAccessor: currentKind = DeclarationMeaning::SetAccessor; break;
            default: continue;
        }
        if (inDestructuring)
            continue;
        // getEffectivePropertyNameForPropertyNameNode: a computed name counts when its type is a literal type.
        Atom effectiveName = getPropertyNameForPropertyNameNode(name);
        if (!effectiveName && name->is(Kind::ComputedPropertyName)) {
            Type* const nameType = getTypeOfExpression(name->expression);
            if (nameType->flags & TypeFlags::StringOrNumberLiteralOrUnique)
                effectiveName = getPropertyNameFromType(nameType);
        }
        if (!effectiveName)
            continue;
        unsigned& existingKind = seen[effectiveName];
        const auto both = [&](unsigned kind) { return currentKind & kind && existingKind & kind; };
        if (!existingKind) {
            existingKind = currentKind;
        } else if (both(DeclarationMeaning::Method)) {
            grammarErrorOnNode(name, Diagnostics::Duplicate_identifier_0, {getTextOfNode(name)});
        } else if (both(DeclarationMeaning::PropertyAssignment)) {
            grammarErrorOnNode(name, Diagnostics::An_object_literal_cannot_have_multiple_properties_with_the_same_name, {getTextOfNode(name)});
        } else if (both(DeclarationMeaning::GetOrSetAccessor)) {
            if (existingKind == DeclarationMeaning::GetOrSetAccessor || currentKind == existingKind)
                return grammarErrorOnNode(name, Diagnostics::An_object_literal_cannot_have_multiple_get_Slashset_accessors_with_the_same_name);
            existingKind |= currentKind;
        } else {
            return grammarErrorOnNode(name, Diagnostics::An_object_literal_cannot_have_property_and_accessor_with_the_same_name);
        }
    }
    return false;
}

bool Checker::checkGrammarJsxElement(Node* node)
{
    checkGrammarJsxName(*this, node->name);
    checkGrammarTypeArguments(node, node->typeArguments());
    std::unordered_set<std::string> seen;
    for (Node* const attr : node->body->list) {
        if (attr->is(Kind::JsxSpreadAttribute))
            continue;
        Node* const name = attr->name;
        std::string text;
        if (name->is(Kind::JsxNamespacedName))
            text = std::string(str(name->expression->text)) + ":";
        text += str(name->is(Kind::JsxNamespacedName) ? name->name->text : name->text);
        if (!seen.insert(std::move(text)).second)
            return grammarErrorOnNode(name, Diagnostics::JSX_elements_cannot_have_multiple_attributes_with_the_same_name);
        Node* const initializer = attr->initializer;
        if (initializer && initializer->is(Kind::JsxExpression) && !initializer->expression)
            return grammarErrorOnNode(initializer, Diagnostics::JSX_attributes_must_only_be_assigned_a_non_empty_expression);
    }
    return false;
}

bool Checker::checkGrammarJsxExpression(Node* node)
{
    return node->expression && isCommaSequence(node->expression) && grammarErrorOnNode(node->expression, Diagnostics::JSX_expressions_may_not_use_the_comma_operator_Did_you_mean_to_write_an_array);
}

// -------------------------------------------------------------------------------------------------------------- statements ---

bool Checker::checkGrammarForInOrForOfStatement(Node* forInOrOfStatement)
{
    Node* const node = forInOrOfStatement;
    if (checkGrammarStatementInAmbientContext(node))
        return true;
    const bool isForIn = node->is(Kind::ForInStatement);
    Node* const awaitModifier = isForIn ? static_cast<Node*>(nullptr) : node->token;
    if (awaitModifier && !(node->flags & NodeFlags::AwaitContext)) {
        SourceFile* const sourceFile = getSourceFileOfNode(node);
        if (isInTopLevelContext(node)) {
            if (!hasParseDiagnostics(sourceFile)) {
                if (!isEffectiveExternalModule(sourceFile, options))
                    error(awaitModifier, Diagnostics::for_await_loops_are_only_allowed_at_the_top_level_of_a_file_when_that_file_is_a_module_but_this_file_has_no_imports_or_exports_Consider_adding_an_empty_export_to_make_this_file_a_module);
                bool isAllowed = false;
                switch (moduleKind) {
                    case ModuleKind::Node16:
                    case ModuleKind::Node18:
                    case ModuleKind::Node20:
                    case ModuleKind::NodeNext:
                        if (sourceFile->impliedNodeFormat == ModuleFormat::CommonJS) {
                            error(awaitModifier, Diagnostics::The_current_file_is_a_CommonJS_module_and_cannot_use_await_at_the_top_level);
                            isAllowed = true;  // that is all there is to say
                            break;
                        }
                        [[fallthrough]];
                    case ModuleKind::ES2022:
                    case ModuleKind::ESNext:
                    case ModuleKind::Preserve:
                    case ModuleKind::System: isAllowed = languageVersion >= ScriptTarget::ES2017; break;
                    default: break;
                }
                if (!isAllowed)
                    error(awaitModifier, Diagnostics::Top_level_for_await_loops_are_only_allowed_when_the_module_option_is_set_to_es2022_esnext_system_node16_node18_node20_nodenext_or_preserve_and_the_target_option_is_set_to_es2017_or_higher);
            }
        } else if (!hasParseDiagnostics(sourceFile)) {
            // "for await" in a function that is not async
            Diagnostic* const diagnostic = error(awaitModifier, Diagnostics::for_await_loops_are_only_allowed_within_async_functions_and_at_the_top_levels_of_modules);
            const Node* const func = getContainingFunction(node);
            if (func && !func->is(Kind::Constructor))
                addRelatedInfo(diagnostic, createDiagnosticForNode(func, Diagnostics::Did_you_mean_to_mark_this_function_as_async));
            return true;
        }
    }
    Node* const initializer = node->initializer;
    if (!isForIn && !(node->flags & NodeFlags::AwaitContext) && initializer->is(Kind::Identifier) &&
        str(initializer->text) == "async") {
        grammarErrorOnNode(initializer, Diagnostics::The_left_hand_side_of_a_for_of_statement_may_not_be_async);
        return false;
    }
    if (!initializer->is(Kind::VariableDeclarationList) || checkGrammarVariableDeclarationList(initializer))
        return false;
    const NodeList declarations = initializer->list;
    if (declarations.empty())
        return false;
    if (declarations.size() > 1)
        return grammarErrorOnFirstToken(declarations[1], isForIn ? Diagnostics::Only_a_single_variable_declaration_is_allowed_in_a_for_in_statement : Diagnostics::Only_a_single_variable_declaration_is_allowed_in_a_for_of_statement);
    Node* const firstDeclaration = declarations[0];
    if (firstDeclaration->initializer)
        return grammarErrorOnNode(firstDeclaration->name, isForIn ? Diagnostics::The_variable_declaration_of_a_for_in_statement_cannot_have_an_initializer : Diagnostics::The_variable_declaration_of_a_for_of_statement_cannot_have_an_initializer);
    if (firstDeclaration->type)
        return grammarErrorOnNode(firstDeclaration, isForIn ? Diagnostics::The_left_hand_side_of_a_for_in_statement_cannot_use_a_type_annotation : Diagnostics::The_left_hand_side_of_a_for_of_statement_cannot_use_a_type_annotation);
    return false;
}

bool Checker::checkGrammarAccessor(Node* accessor)
{
    const bool isInTypeOrInterface = accessor->parent->is(Kind::TypeLiteral) || accessor->parent->is(Kind::InterfaceDeclaration);
    if (!(accessor->flags & NodeFlags::Ambient) && !isInTypeOrInterface) {
        if (!accessor->body && !hasSyntacticModifier(accessor, ModifierFlags::Abstract))
            return grammarErrorAtPos(accessor, accessor->end - 1, 1, Diagnostics::_0_expected, {"{"});
    }
    if (accessor->body) {
        if (hasSyntacticModifier(accessor, ModifierFlags::Abstract))
            return grammarErrorOnNode(accessor, Diagnostics::An_abstract_accessor_cannot_have_an_implementation);
        if (isInTypeOrInterface)
            return grammarErrorOnNode(accessor->body, Diagnostics::An_implementation_cannot_be_declared_in_ambient_contexts);
    }
    if (accessor->typeParameters.present())
        return grammarErrorOnNode(accessor->name, Diagnostics::An_accessor_cannot_have_type_parameters);
    if (!doesAccessorHaveCorrectParameterCount(accessor))
        return grammarErrorOnNode(accessor->name, accessor->is(Kind::GetAccessor) ? Diagnostics::A_get_accessor_cannot_have_parameters : Diagnostics::A_set_accessor_must_have_exactly_one_parameter);
    if (accessor->is(Kind::SetAccessor)) {
        if (accessor->type)
            return grammarErrorOnNode(accessor->name, Diagnostics::A_set_accessor_cannot_have_a_return_type_annotation);
        const Node* const parameter = getSetAccessorValueParameter(accessor);
        if (parameter->token)
            return grammarErrorOnNode(parameter->token, Diagnostics::A_set_accessor_cannot_have_rest_parameter);
        if (parameter->body)
            return grammarErrorOnNode(parameter->body, Diagnostics::A_set_accessor_cannot_have_an_optional_parameter);
        if (parameter->initializer)
            return grammarErrorOnNode(accessor->name, Diagnostics::A_set_accessor_parameter_cannot_have_an_initializer);
    }
    return false;
}

bool Checker::checkGrammarTypeOperatorNode(Node* node)
{
    if (node->op == Kind::UniqueKeyword) {
        if (!node->type->is(Kind::SymbolKeyword))
            return grammarErrorOnNode(node->type, Diagnostics::_0_expected, {tokenToString(Kind::SymbolKeyword)});
        const Node* const parent = walkUpParenthesizedTypes(node->parent);
        switch (parent->kind) {
            case Kind::VariableDeclaration:
                if (!parent->name->is(Kind::Identifier))
                    return grammarErrorOnNode(node, Diagnostics::unique_symbol_types_may_not_be_used_on_a_variable_declaration_with_a_binding_name);
                if (!parent->parent->is(Kind::VariableDeclarationList) || !parent->parent->parent->is(Kind::VariableStatement))
                    return grammarErrorOnNode(node, Diagnostics::unique_symbol_types_are_only_allowed_on_variables_in_a_variable_statement);
                if (!(parent->parent->flags & NodeFlags::Const))
                    return grammarErrorOnNode(parent->name, Diagnostics::A_variable_whose_type_is_a_unique_symbol_type_must_be_const);
                return false;
            case Kind::PropertyDeclaration:
                return (!isStatic(parent) || !hasReadonlyModifier(parent)) && grammarErrorOnNode(parent->name, Diagnostics::A_property_of_a_class_whose_type_is_a_unique_symbol_type_must_be_both_static_and_readonly);
            case Kind::PropertySignature:
                return !hasSyntacticModifier(parent, ModifierFlags::Readonly) && grammarErrorOnNode(parent->name, Diagnostics::A_property_of_an_interface_or_type_literal_whose_type_is_a_unique_symbol_type_must_be_readonly);
            default: return grammarErrorOnNode(node, Diagnostics::unique_symbol_types_are_not_allowed_here);
        }
    }
    if (node->op == Kind::ReadonlyKeyword && !node->type->is(Kind::ArrayType) && !node->type->is(Kind::TupleType))
        return grammarErrorOnFirstToken(node, Diagnostics::readonly_type_modifier_is_only_permitted_on_array_and_tuple_literal_types, {tokenToString(Kind::SymbolKeyword)});
    return false;
}

bool Checker::checkGrammarForInvalidDynamicName(Node* node, const Message& message)
{
    // A name that is not known is allowed as "a.b.c": it stands for an index signature then.
    if (!isDynamicName(node) || isLateBindableName(node))
        return false;
    const Node* const expression = node->is(Kind::ElementAccessExpression) ? skipParentheses(node->initializer) : node->expression;
    return !isEntityNameExpression(expression) && grammarErrorOnNode(node, message);
}

bool Checker::checkGrammarMethod(Node* node)
{
    if (checkGrammarFunctionLikeDeclaration(node))
        return true;
    const Node* const parent = node->parent;
    if (node->is(Kind::MethodDeclaration)) {
        if (parent->is(Kind::ObjectLiteralExpression)) {
            if (node->modifiers.present() && !(node->modifiers.size() == 1 && node->modifiers[0]->is(Kind::AsyncKeyword)))
                return grammarErrorOnFirstToken(node, Diagnostics::Modifiers_cannot_appear_here);
            if (checkGrammarForInvalidQuestionMark(questionTokenOf(node), Diagnostics::An_object_member_cannot_be_declared_optional) ||
                checkGrammarForInvalidExclamationToken(exclamationTokenOf(node), Diagnostics::A_definite_assignment_assertion_is_not_permitted_in_this_context))
                return true;
            if (!node->body)
                return grammarErrorAtPos(node, node->end - 1, 1, Diagnostics::_0_expected, {"{"});
        }
        if (checkGrammarForGenerator(node))
            return true;
    }
    if (isClassLike(parent)) {
        // Names that are not known are allowed neither in properties nor in accessors of an ambient class. Those have
        // checks of their own.
        if (node->flags & NodeFlags::Ambient)
            return checkGrammarForInvalidDynamicName(node->name, Diagnostics::A_computed_property_name_in_an_ambient_context_must_refer_to_an_expression_whose_type_is_a_literal_type_or_a_unique_symbol_type);
        return node->is(Kind::MethodDeclaration) && !node->body && checkGrammarForInvalidDynamicName(node->name, Diagnostics::A_computed_property_name_in_a_method_overload_must_refer_to_an_expression_whose_type_is_a_literal_type_or_a_unique_symbol_type);
    }
    if (parent->is(Kind::InterfaceDeclaration))
        return checkGrammarForInvalidDynamicName(node->name, Diagnostics::A_computed_property_name_in_an_interface_must_refer_to_an_expression_whose_type_is_a_literal_type_or_a_unique_symbol_type);
    return parent->is(Kind::TypeLiteral) && checkGrammarForInvalidDynamicName(node->name, Diagnostics::A_computed_property_name_in_a_type_literal_must_refer_to_an_expression_whose_type_is_a_literal_type_or_a_unique_symbol_type);
}

bool Checker::checkGrammarBreakOrContinueStatement(Node* node)
{
    const bool isBreak = node->is(Kind::BreakStatement);
    for (const Node* current = node; current; current = current->parent) {
        if (isFunctionLikeOrClassStaticBlockDeclaration(current))
            return grammarErrorOnNode(node, Diagnostics::Jump_target_cannot_cross_function_boundary);
        if (current->is(Kind::LabeledStatement)) {
            if (node->name && current->name->text == node->name->text) {
                // "continue" can only jump to the label of a loop
                return !isBreak && !isIterationStatement(current->body, true) && grammarErrorOnNode(node, Diagnostics::A_continue_statement_can_only_jump_to_a_label_of_an_enclosing_iteration_statement);
            }
        } else if (current->is(Kind::SwitchStatement)) {
            if (isBreak && !node->name)
                return false;
        } else if (isIterationStatement(current, false) && !node->name) {
            return false;
        }
    }
    if (node->name)
        return grammarErrorOnNode(node, isBreak ? Diagnostics::A_break_statement_can_only_jump_to_a_label_of_an_enclosing_statement : Diagnostics::A_continue_statement_can_only_jump_to_a_label_of_an_enclosing_iteration_statement);
    return grammarErrorOnNode(node, isBreak ? Diagnostics::A_break_statement_can_only_be_used_within_an_enclosing_iteration_or_switch_statement : Diagnostics::A_continue_statement_can_only_be_used_within_an_enclosing_iteration_statement);
}

bool Checker::checkGrammarBindingElement(Node* node)
{
    if (isPrivateIdentifier(node->expression))
        return grammarErrorOnNode(node->expression, Diagnostics::Private_identifiers_cannot_be_used_in_destructuring_patterns);
    if (!node->token)
        return false;
    const NodeList elements = node->parent->list;
    if (node != elements.back())
        return grammarErrorOnNode(node, Diagnostics::A_rest_element_must_be_last_in_a_destructuring_pattern);
    checkGrammarForDisallowedTrailingComma(elements, Diagnostics::A_rest_parameter_or_binding_pattern_may_not_have_a_trailing_comma);
    if (node->expression)
        return grammarErrorOnNode(node->name, Diagnostics::A_rest_element_cannot_have_a_property_name);
    return node->initializer && grammarErrorAtPos(node, skipTrivia(textOfFile(node), node->name->end), 1, Diagnostics::A_rest_element_cannot_have_an_initializer);
}

bool Checker::checkGrammarVariableDeclaration(Node* node)
{
    const std::uint32_t nodeFlags = getCombinedNodeFlags(node);
    const std::uint32_t blockScopeKind = nodeFlags & NodeFlags::BlockScoped;
    const bool isUsing = blockScopeKind == NodeFlags::Using || blockScopeKind == NodeFlags::AwaitUsing;
    const Node* const statement = node->parent->parent;
    if (isBindingPattern(node->name) && isUsing)
        return grammarErrorOnNode(node, Diagnostics::_0_declarations_may_not_have_binding_patterns, {blockScopeKindText(blockScopeKind)});
    if (!statement->is(Kind::ForInStatement) && !statement->is(Kind::ForOfStatement)) {
        if (nodeFlags & NodeFlags::Ambient) {
            checkAmbientInitializer(*this, node);
        } else if (!node->initializer) {
            if (isBindingPattern(node->name) && !isBindingPattern(node->parent))
                return grammarErrorOnNode(node, Diagnostics::A_destructuring_declaration_must_have_an_initializer);
            if (isUsing || blockScopeKind == NodeFlags::Const)
                return grammarErrorOnNode(node, Diagnostics::_0_declarations_must_be_initialized, {blockScopeKindText(blockScopeKind)});
        }
    }
    if (exclamationTokenOf(node) &&
        (!statement->is(Kind::VariableStatement) || !node->type || node->initializer || nodeFlags & NodeFlags::Ambient))
        return grammarErrorOnNode(node->token, messageForExclamationToken(node));
    if (program.getEmitModuleFormatOfFile(getSourceFileOfNode(node)) < ModuleKind::System &&
        !(statement->flags & NodeFlags::Ambient) && hasSyntacticModifier(statement, ModifierFlags::Export))
        checkESModuleMarker(*this, node->name);
    // "let" is no name for what "let" and "const" declare.
    return blockScopeKind && checkGrammarNameInLetOrConstDeclarations(*this, node->name);
}

bool Checker::checkGrammarVariableDeclarationList(Node* declarationList)
{
    if (checkGrammarForDisallowedTrailingComma(declarationList->list))
        return true;
    if (declarationList->list.empty())
        return grammarErrorAtPos(declarationList, declarationList->end, 0, Diagnostics::Variable_declaration_list_cannot_be_empty);
    const std::uint32_t blockScopeFlags = declarationList->flags & NodeFlags::BlockScoped;
    const bool isUsing = blockScopeFlags == NodeFlags::Using;
    if (isUsing || blockScopeFlags == NodeFlags::AwaitUsing) {
        const Node* const parent = declarationList->parent;
        if (parent->is(Kind::ForInStatement))
            return grammarErrorOnNode(declarationList, isUsing ? Diagnostics::The_left_hand_side_of_a_for_in_statement_cannot_be_a_using_declaration : Diagnostics::The_left_hand_side_of_a_for_in_statement_cannot_be_an_await_using_declaration);
        if (declarationList->flags & NodeFlags::Ambient)
            return grammarErrorOnNode(declarationList, isUsing ? Diagnostics::using_declarations_are_not_allowed_in_ambient_contexts : Diagnostics::await_using_declarations_are_not_allowed_in_ambient_contexts);
        if (parent->is(Kind::VariableStatement) && (parent->parent->is(Kind::CaseClause) || parent->parent->is(Kind::DefaultClause)))
            return grammarErrorOnNode(declarationList, isUsing ? Diagnostics::using_declarations_are_not_allowed_in_case_or_default_clauses_unless_contained_within_a_block : Diagnostics::await_using_declarations_are_not_allowed_in_case_or_default_clauses_unless_contained_within_a_block);
    }
    return blockScopeFlags == NodeFlags::AwaitUsing && checkAwaitGrammar(declarationList);
}

bool Checker::checkGrammarForDisallowedBlockScopedVariableStatement(Node* node)
{
    if (allowBlockDeclarations(node->parent))
        return false;
    const std::uint32_t blockScopeKind = getCombinedNodeFlags(node->body) & NodeFlags::BlockScoped;
    if (!blockScopeKind)
        return false;
    error(node, Diagnostics::_0_declarations_can_only_be_declared_inside_a_block, {blockScopeKindText(blockScopeKind)});
    return true;
}

bool Checker::checkGrammarMetaProperty(Node* node)
{
    const std::string_view name = str(node->name->text);
    if (node->op == Kind::NewKeyword)
        return name != "target" && grammarErrorOnNode(node->name, Diagnostics::_0_is_not_a_valid_meta_property_for_keyword_1_Did_you_mean_2, {name, "new", "target"});
    if (name == "meta")
        return false;
    const bool isCallee = node->parent->is(Kind::CallExpression) && node->parent->expression == node;
    if (name == "defer" || name == "source")
        return !isCallee && grammarErrorAtPos(node, node->end, 0, Diagnostics::_0_expected, {"("});
    if (isCallee)
        return grammarErrorOnNode(node->name, Diagnostics::_0_is_not_a_valid_meta_property_for_keyword_import_Did_you_mean_meta_defer_or_source, {name});
    return grammarErrorOnNode(node->name, Diagnostics::_0_is_not_a_valid_meta_property_for_keyword_1_Did_you_mean_2, {name, "import", "meta"});
}

bool Checker::checkGrammarConstructorTypeParameters(Node* node)
{
    const NodeList range = node->typeParameters;
    if (!range.present())
        return false;
    if (range.empty())
        return grammarErrorAtPos(node, range.pos(), 0, Diagnostics::Type_parameters_cannot_appear_on_a_constructor_declaration);
    std::uint32_t end = range.back()->end;
    if (range.hasTrailingComma())
        end = skipTrivia(textOfFile(node), end) + 1;
    // (The range of those from a comment starts at the "@template".)
    const std::uint32_t start = (range[0]->flags & NodeFlags::Reparsed) ? range.pos() : range[0]->pos;
    return grammarErrorAtPos(node, start, end - start, Diagnostics::Type_parameters_cannot_appear_on_a_constructor_declaration);
}

bool Checker::checkGrammarConstructorTypeAnnotation(Node* node)
{
    const Node* const type = node->type ? node->type : getEffectiveReturnTypeNode(node);
    return type && grammarErrorOnNode(type, Diagnostics::Type_annotation_cannot_appear_on_a_constructor_declaration);
}

bool Checker::checkGrammarProperty(Node* node)
{
    Node* const name = node->name;
    const Node* const parent = node->parent;
    if (name->is(Kind::ComputedPropertyName) && name->expression->is(Kind::BinaryExpression) &&
        name->expression->token->is(Kind::InKeyword))
        return grammarErrorOnNode(parent->list[0], Diagnostics::A_mapped_type_may_not_declare_properties_or_methods);
    if (isClassLike(parent)) {
        if (name->is(Kind::StringLiteral) && str(name->text) == "constructor")
            return grammarErrorOnNode(name, Diagnostics::Classes_may_not_have_a_field_named_constructor);
        if (checkGrammarForInvalidDynamicName(name, Diagnostics::A_computed_property_name_in_a_class_property_declaration_must_have_a_simple_literal_type_or_a_unique_symbol_type))
            return true;
        if (isAutoAccessorPropertyDeclaration(node) && checkGrammarForInvalidQuestionMark(questionTokenOf(node), Diagnostics::An_accessor_property_cannot_be_declared_optional))
            return true;
    } else if (parent->is(Kind::InterfaceDeclaration)) {
        if (checkGrammarForInvalidDynamicName(name, Diagnostics::A_computed_property_name_in_an_interface_must_refer_to_an_expression_whose_type_is_a_literal_type_or_a_unique_symbol_type))
            return true;
        if (node->initializer)
            return grammarErrorOnNode(node->initializer, Diagnostics::An_interface_property_cannot_have_an_initializer);
    } else if (parent->is(Kind::TypeLiteral)) {
        if (checkGrammarForInvalidDynamicName(name, Diagnostics::A_computed_property_name_in_a_type_literal_must_refer_to_an_expression_whose_type_is_a_literal_type_or_a_unique_symbol_type))
            return true;
        if (node->initializer)
            return grammarErrorOnNode(node->initializer, Diagnostics::A_type_literal_property_cannot_have_an_initializer);
    }
    if (node->flags & NodeFlags::Ambient)
        checkAmbientInitializer(*this, node);
    return node->is(Kind::PropertyDeclaration) && exclamationTokenOf(node) &&
           (!isClassLike(parent) || !node->type || node->initializer || node->flags & NodeFlags::Ambient || isStatic(node) ||
            hasAbstractModifier(node)) &&
           grammarErrorOnNode(node->token, messageForExclamationToken(node));
}

bool Checker::checkGrammarSourceFile(SourceFile* file)
{
    if (!(file->node->flags & NodeFlags::Ambient))
        return false;
    for (Node* const statement : file->node->list)
        if ((isDeclaration(statement) || statement->is(Kind::VariableStatement)) &&
            checkGrammarTopLevelElementForRequiredDeclareModifier(*this, statement))
            return true;
    return false;
}

bool Checker::checkGrammarStatementInAmbientContext(Node* node)
{
    if (!(node->flags & NodeFlags::Ambient))
        return false;
    Node* const parent = node->parent;
    bool& hasReported = getNodeLinks(node).hasReportedStatementInAmbientContext;
    if (!hasReported && isFunctionLike(parent))
        return (hasReported = grammarErrorOnFirstToken(node, Diagnostics::An_implementation_cannot_be_declared_in_ambient_contexts));
    // Report one statement of a block. A statement inside another one needs no report of its own.
    if (parent->is(Kind::Block) || isSourceFileOrModuleBlock(parent)) {
        bool& hasBlockReported = getNodeLinks(parent).hasReportedStatementInAmbientContext;
        if (!hasBlockReported)
            return (hasBlockReported = grammarErrorOnFirstToken(node, Diagnostics::Statements_are_not_allowed_in_ambient_contexts));
    }
    return false;
}

void Checker::checkGrammarNumericLiteral(Node*)
{
    // TypeScript only has a suggestion here, for integers of 2^53 and more.
}

bool Checker::checkGrammarBigIntLiteral(Node* node)
{
    const Node* const parent = node->parent;
    const bool isLiteralType =
        parent->is(Kind::LiteralType) || (parent->is(Kind::PrefixUnaryExpression) && parent->parent->is(Kind::LiteralType));
    return !isLiteralType && !(node->flags & NodeFlags::Ambient) && languageVersion < ScriptTarget::ES2020 &&
           grammarErrorOnNode(node, Diagnostics::BigInt_literals_are_not_available_when_targeting_lower_than_ES2020);
}

bool Checker::checkGrammarPrivateIdentifierExpression(Node* node)
{
    if (!getContainingClass(node))
        return grammarErrorOnNode(node, Diagnostics::Private_identifiers_are_not_allowed_outside_class_bodies);
    if (node->parent->is(Kind::ForInStatement))
        return false;
    if (!isExpressionNode(node))
        return grammarErrorOnNode(node, Diagnostics::Private_identifiers_are_only_allowed_in_class_bodies_and_may_only_be_used_as_part_of_a_class_member_declaration_property_access_or_on_the_left_hand_side_of_an_in_expression);
    const bool isInOperation = node->parent->is(Kind::BinaryExpression) && node->parent->token->is(Kind::InKeyword);
    return !isInOperation && !lookupSymbolForPrivateIdentifierDeclaration(node->text, node) &&
           grammarErrorOnNode(node, Diagnostics::Cannot_find_name_0, {str(node->text)});
}

// ----------------------------------------------------------------------------------------------- imports and exports ---

bool Checker::checkGrammarModuleElementContext(Node* node, const Message& message)
{
    const bool isInAppropriateContext = isSourceFileOrModuleBlock(node->parent) || node->parent->is(Kind::ModuleDeclaration);
    if (!isInAppropriateContext) {
        grammarErrorOnFirstToken(node, message);
        // In a block of the file itself the names belong to the file, and so the module is looked for. The program did not
        // load it for this declaration.
        const Node* const container = findAncestor(node, [](Node* n) {
            return n->is(Kind::SourceFile) || n->is(Kind::ModuleDeclaration) || n->is(Kind::ClassStaticBlockDeclaration) || isFunctionLike(n);
        });
        Node* const specifier = getExternalModuleName(node);
        const bool isSideEffectImport = node->is(Kind::ImportDeclaration) && !node->body;
        if (container && container->is(Kind::SourceFile) && specifier && !isSideEffectImport)
            resolveExternalModuleName(node, specifier);
    }
    return !isInAppropriateContext;
}

bool Checker::checkGrammarNamedImportsOrExports(Node* namedBindings)
{
    for (Node* const specifier : namedBindings->list)
        if (specifier->op == Kind::TypeKeyword)
            return grammarErrorOnFirstToken(specifier, specifier->is(Kind::ImportSpecifier) ? Diagnostics::The_type_modifier_cannot_be_used_on_a_named_import_when_import_type_is_used_on_its_import_statement : Diagnostics::The_type_modifier_cannot_be_used_on_a_named_export_when_export_type_is_used_on_its_export_statement);
    return false;
}

bool Checker::checkGrammarExportDeclaration(Node* node)
{
    return node->op == Kind::TypeKeyword && node->body && node->body->is(Kind::NamedExports) &&
           checkGrammarNamedImportsOrExports(node->body);
}

bool Checker::checkGrammarMappedType(Node* node)
{
    return !node->list.empty() && grammarErrorOnNode(node->list[0], Diagnostics::A_mapped_type_may_not_declare_properties_or_methods);
}

bool Checker::checkGrammarImportClause(Node* node)
{
    Node* const namedBindings = node->body;
    const bool hasNamedImports = namedBindings && namedBindings->is(Kind::NamedImports);
    if (node->op == Kind::TypeKeyword) {
        if (node->name && namedBindings)
            return grammarErrorOnNode(node, Diagnostics::A_type_only_import_can_specify_a_default_import_or_named_bindings_but_not_both);
        return hasNamedImports && checkGrammarNamedImportsOrExports(namedBindings);
    }
    if (node->op == Kind::DeferKeyword) {
        if (node->name)
            return grammarErrorOnNode(node, Diagnostics::Default_imports_are_not_allowed_in_a_deferred_import);
        if (hasNamedImports)
            return grammarErrorOnNode(node, Diagnostics::Named_imports_are_not_allowed_in_a_deferred_import);
        if (!namedBindings)
            return grammarErrorOnNode(node, Diagnostics::A_deferred_import_must_specify_a_namespace_binding);
        return moduleKind != ModuleKind::ESNext && moduleKind != ModuleKind::Preserve && grammarErrorOnNode(node, Diagnostics::Deferred_imports_are_only_supported_when_the_module_flag_is_set_to_esnext_or_preserve);
    }
    // "import source x from": there is no kind for "source", the parser sets Identifier.
    if (node->op == Kind::Identifier) {
        if (namedBindings)
            return grammarErrorOnNode(node, Diagnostics::Named_and_namespace_imports_are_not_allowed_in_a_source_phase_import);
        if (!node->name)
            return grammarErrorOnNode(node, Diagnostics::A_source_phase_import_must_specify_a_local_binding);
        if (moduleKind != ModuleKind::ESNext && moduleKind != ModuleKind::NodeNext && moduleKind != ModuleKind::Preserve)
            return grammarErrorOnNode(node, Diagnostics::Source_phase_imports_are_only_supported_when_the_module_option_is_set_to_esnext_nodenext_or_preserve);
        return program.getEmitSyntaxForUsageLocation(getSourceFileOfNode(node), node->parent->expression) == ModuleFormat::CommonJS &&
               grammarErrorOnNode(node, Diagnostics::Source_phase_imports_are_not_allowed_on_statements_that_compile_to_CommonJS_require_calls);
    }
    return false;
}

bool Checker::checkGrammarImportCallExpression(Node* node)
{
    if (isTrue(options.verbatimModuleSyntax) && moduleKind == ModuleKind::CommonJS) {
        // getVerbatimModuleSyntaxErrorMessage
        const std::string_view name = getSourceFileOfNode(node)->fileName;
        const std::string_view extension = name.size() > 4 ? name.substr(name.size() - 4) : std::string_view();
        return grammarErrorOnNode(node, extension == ".cts" || extension == ".cjs" ? Diagnostics::ECMAScript_imports_and_exports_cannot_be_written_in_a_CommonJS_file_under_verbatimModuleSyntax : Diagnostics::ECMAScript_imports_and_exports_cannot_be_written_in_a_CommonJS_file_under_verbatimModuleSyntax_Adjust_the_type_field_in_the_nearest_package_json_to_make_this_file_an_ECMAScript_module_or_adjust_your_verbatimModuleSyntax_module_and_moduleResolution_settings_in_TypeScript);
    }
    if (node->expression->is(Kind::MetaProperty)) {
        const bool isBundlerModule = moduleKind == ModuleKind::ESNext || moduleKind == ModuleKind::Preserve;
        if (str(node->expression->name->text) == "source") {
            if (!isBundlerModule && moduleKind != ModuleKind::NodeNext)
                return grammarErrorOnNode(node, Diagnostics::Source_phase_imports_are_only_supported_when_the_module_option_is_set_to_esnext_nodenext_or_preserve);
        } else if (!isBundlerModule) {
            return grammarErrorOnNode(node, Diagnostics::Deferred_imports_are_only_supported_when_the_module_flag_is_set_to_esnext_or_preserve);
        }
    } else if (moduleKind == ModuleKind::ES2015) {
        return grammarErrorOnNode(node, Diagnostics::Dynamic_imports_are_only_supported_when_the_module_flag_is_set_to_es2020_es2022_esnext_commonjs_amd_system_umd_node16_node18_node20_or_nodenext);
    }
    if (node->typeArguments().present())
        return grammarErrorOnNode(node, Diagnostics::This_use_of_import_is_invalid_import_calls_can_be_written_but_they_must_have_parentheses_and_cannot_have_type_arguments);
    const NodeList nodeArguments = node->list;
    if (!(ModuleKind::Node16 <= moduleKind && moduleKind <= ModuleKind::NodeNext) && moduleKind != ModuleKind::ESNext &&
        moduleKind != ModuleKind::Preserve) {
        // A trailing comma came with import attributes.
        checkGrammarForDisallowedTrailingComma(nodeArguments);
        if (nodeArguments.size() > 1)
            return grammarErrorOnNode(nodeArguments[1], Diagnostics::Dynamic_imports_only_support_a_second_argument_when_the_module_option_is_set_to_esnext_node16_node18_node20_nodenext_or_preserve);
    }
    if (nodeArguments.empty() || nodeArguments.size() > 2)
        return grammarErrorOnNode(node, Diagnostics::Dynamic_imports_can_only_accept_a_module_specifier_and_an_optional_set_of_attributes_as_arguments);
    for (Node* const argument : nodeArguments)
        if (argument->is(Kind::SpreadElement))
            return grammarErrorOnNode(argument, Diagnostics::Argument_of_dynamic_import_cannot_be_spread_element);
    return false;
}

}  // namespace tsc
}  // namespace internal
}  // namespace script
