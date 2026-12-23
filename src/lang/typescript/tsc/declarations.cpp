// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The errors a declaration file would have: names it could not use and types it could not write. The walk is that of
// TypeScript's declaration emitter (transformers/declarations), without its output.
#include "declarations.hpp"

#include <algorithm>
#include <unordered_set>

namespace script {
namespace internal {
namespace tsc {

namespace {

using Accessibility = Checker::SymbolAccessibility;
using AccessibilityResult = Checker::SymbolAccessibilityResult;

/// The three messages of a place: for a name of a module that cannot be named, of a private module, and a private name.
struct Messages
{
    const Message* cannotBeNamed;
    const Message* privateModule;
    const Message* privateName;
    /// Where there is no message for a module that cannot be named, that for a private one stands.
    const Message& of(const AccessibilityResult& result) const
    {
        if (result.errorModuleName.empty())
            return *privateName;
        return result.accessibility == Accessibility::CannotBeNamed && cannotBeNamed ? *cannotBeNamed : *privateModule;
    }
};

struct AccessibilityDiagnostic
{
    const Message* message = nullptr;
    Node* errorNode = nullptr;
    Node* typeName = nullptr;
};

bool isInClass(const Node* member)
{
    return isClassLike(member->parent);
}

Messages getPropertyMessages(const Node* node)
{
    if (isStatic(node))
        return {&Diagnostics::Public_static_property_0_of_exported_class_has_or_is_using_name_1_from_external_module_2_but_cannot_be_named, &Diagnostics::Public_static_property_0_of_exported_class_has_or_is_using_name_1_from_private_module_2, &Diagnostics::Public_static_property_0_of_exported_class_has_or_is_using_private_name_1};
    if (isInClass(node) || node->kind == Kind::Parameter)
        return {&Diagnostics::Public_property_0_of_exported_class_has_or_is_using_name_1_from_external_module_2_but_cannot_be_named, &Diagnostics::Public_property_0_of_exported_class_has_or_is_using_name_1_from_private_module_2, &Diagnostics::Public_property_0_of_exported_class_has_or_is_using_private_name_1};
    return {nullptr, &Diagnostics::Property_0_of_exported_interface_has_or_is_using_name_1_from_private_module_2, &Diagnostics::Property_0_of_exported_interface_has_or_is_using_private_name_1};
}

Messages getReturnTypeMessages(const Node* node)
{
    switch (node->kind) {
        case Kind::ConstructSignature: return {nullptr, &Diagnostics::Return_type_of_constructor_signature_from_exported_interface_has_or_is_using_name_0_from_private_module_1, &Diagnostics::Return_type_of_constructor_signature_from_exported_interface_has_or_is_using_private_name_0};
        case Kind::CallSignature: return {nullptr, &Diagnostics::Return_type_of_call_signature_from_exported_interface_has_or_is_using_name_0_from_private_module_1, &Diagnostics::Return_type_of_call_signature_from_exported_interface_has_or_is_using_private_name_0};
        case Kind::IndexSignature: return {nullptr, &Diagnostics::Return_type_of_index_signature_from_exported_interface_has_or_is_using_name_0_from_private_module_1, &Diagnostics::Return_type_of_index_signature_from_exported_interface_has_or_is_using_private_name_0};
        case Kind::MethodDeclaration:
        case Kind::MethodSignature:
            if (isStatic(node))
                return {&Diagnostics::Return_type_of_public_static_method_from_exported_class_has_or_is_using_name_0_from_external_module_1_but_cannot_be_named, &Diagnostics::Return_type_of_public_static_method_from_exported_class_has_or_is_using_name_0_from_private_module_1, &Diagnostics::Return_type_of_public_static_method_from_exported_class_has_or_is_using_private_name_0};
            if (isInClass(node))
                return {&Diagnostics::Return_type_of_public_method_from_exported_class_has_or_is_using_name_0_from_external_module_1_but_cannot_be_named, &Diagnostics::Return_type_of_public_method_from_exported_class_has_or_is_using_name_0_from_private_module_1, &Diagnostics::Return_type_of_public_method_from_exported_class_has_or_is_using_private_name_0};
            return {nullptr, &Diagnostics::Return_type_of_method_from_exported_interface_has_or_is_using_name_0_from_private_module_1, &Diagnostics::Return_type_of_method_from_exported_interface_has_or_is_using_private_name_0};
        default: return {&Diagnostics::Return_type_of_exported_function_has_or_is_using_name_0_from_external_module_1_but_cannot_be_named, &Diagnostics::Return_type_of_exported_function_has_or_is_using_name_0_from_private_module_1, &Diagnostics::Return_type_of_exported_function_has_or_is_using_private_name_0};
    }
}

Messages getParameterMessages(const Node* function)
{
    switch (function->kind) {
        case Kind::Constructor: return {&Diagnostics::Parameter_0_of_constructor_from_exported_class_has_or_is_using_name_1_from_external_module_2_but_cannot_be_named, &Diagnostics::Parameter_0_of_constructor_from_exported_class_has_or_is_using_name_1_from_private_module_2, &Diagnostics::Parameter_0_of_constructor_from_exported_class_has_or_is_using_private_name_1};
        case Kind::ConstructSignature:
        case Kind::ConstructorType: return {nullptr, &Diagnostics::Parameter_0_of_constructor_signature_from_exported_interface_has_or_is_using_name_1_from_private_module_2, &Diagnostics::Parameter_0_of_constructor_signature_from_exported_interface_has_or_is_using_private_name_1};
        case Kind::CallSignature: return {nullptr, &Diagnostics::Parameter_0_of_call_signature_from_exported_interface_has_or_is_using_name_1_from_private_module_2, &Diagnostics::Parameter_0_of_call_signature_from_exported_interface_has_or_is_using_private_name_1};
        case Kind::IndexSignature: return {nullptr, &Diagnostics::Parameter_0_of_index_signature_from_exported_interface_has_or_is_using_name_1_from_private_module_2, &Diagnostics::Parameter_0_of_index_signature_from_exported_interface_has_or_is_using_private_name_1};
        case Kind::MethodDeclaration:
        case Kind::MethodSignature:
            if (isStatic(function))
                return {&Diagnostics::Parameter_0_of_public_static_method_from_exported_class_has_or_is_using_name_1_from_external_module_2_but_cannot_be_named, &Diagnostics::Parameter_0_of_public_static_method_from_exported_class_has_or_is_using_name_1_from_private_module_2, &Diagnostics::Parameter_0_of_public_static_method_from_exported_class_has_or_is_using_private_name_1};
            if (isInClass(function))
                return {&Diagnostics::Parameter_0_of_public_method_from_exported_class_has_or_is_using_name_1_from_external_module_2_but_cannot_be_named, &Diagnostics::Parameter_0_of_public_method_from_exported_class_has_or_is_using_name_1_from_private_module_2, &Diagnostics::Parameter_0_of_public_method_from_exported_class_has_or_is_using_private_name_1};
            return {nullptr, &Diagnostics::Parameter_0_of_method_from_exported_interface_has_or_is_using_name_1_from_private_module_2, &Diagnostics::Parameter_0_of_method_from_exported_interface_has_or_is_using_private_name_1};
        case Kind::GetAccessor:
        case Kind::SetAccessor: return {&Diagnostics::Parameter_0_of_accessor_has_or_is_using_name_1_from_external_module_2_but_cannot_be_named, &Diagnostics::Parameter_0_of_accessor_has_or_is_using_name_1_from_private_module_2, &Diagnostics::Parameter_0_of_accessor_has_or_is_using_private_name_1};
        default: return {&Diagnostics::Parameter_0_of_exported_function_has_or_is_using_name_1_from_external_module_2_but_cannot_be_named, &Diagnostics::Parameter_0_of_exported_function_has_or_is_using_name_1_from_private_module_2, &Diagnostics::Parameter_0_of_exported_function_has_or_is_using_private_name_1};
    }
}

const Message& getTypeParameterMessage(const Node* parent)
{
    switch (parent->kind) {
        case Kind::ClassExpression:
        case Kind::ClassDeclaration: return Diagnostics::Type_parameter_0_of_exported_class_has_or_is_using_private_name_1;
        case Kind::InterfaceDeclaration: return Diagnostics::Type_parameter_0_of_exported_interface_has_or_is_using_private_name_1;
        case Kind::MappedType: return Diagnostics::Type_parameter_0_of_exported_mapped_object_type_is_using_private_name_1;
        case Kind::ConstructorType:
        case Kind::ConstructSignature: return Diagnostics::Type_parameter_0_of_constructor_signature_from_exported_interface_has_or_is_using_private_name_1;
        case Kind::CallSignature: return Diagnostics::Type_parameter_0_of_call_signature_from_exported_interface_has_or_is_using_private_name_1;
        case Kind::MethodDeclaration:
        case Kind::MethodSignature: return isStatic(parent) ? Diagnostics::Type_parameter_0_of_public_static_method_from_exported_class_has_or_is_using_private_name_1 : isInClass(parent) ? Diagnostics::Type_parameter_0_of_public_method_from_exported_class_has_or_is_using_private_name_1 : Diagnostics::Type_parameter_0_of_method_from_exported_interface_has_or_is_using_private_name_1;
        case Kind::InferType: return Diagnostics::Extends_clause_for_inferred_type_0_has_or_is_using_private_name_1;
        case Kind::TypeAliasDeclaration: return Diagnostics::Type_parameter_0_of_exported_type_alias_has_or_is_using_private_name_1;
        default: return Diagnostics::Type_parameter_0_of_exported_function_has_or_is_using_private_name_1;
    }
}

bool canProduceDiagnostics(const Node* node)
{
    switch (node->kind) {
        case Kind::VariableDeclaration:
        case Kind::BindingElement:
        case Kind::PropertyDeclaration:
        case Kind::PropertySignature:
        case Kind::GetAccessor:
        case Kind::SetAccessor:
        case Kind::ConstructSignature:
        case Kind::CallSignature:
        case Kind::MethodDeclaration:
        case Kind::MethodSignature:
        case Kind::FunctionDeclaration:
        case Kind::Parameter:
        case Kind::TypeParameter:
        case Kind::ExpressionWithTypeArguments:
        case Kind::ImportEqualsDeclaration:
        case Kind::TypeAliasDeclaration:
        case Kind::Constructor:
        case Kind::IndexSignature:
        case Kind::PropertyAccessExpression:
        case Kind::ElementAccessExpression:
        case Kind::BinaryExpression:
        case Kind::CallExpression: return true;
        default: return false;
    }
}

/// The message for a name in the type of a declaration.
AccessibilityDiagnostic getDiagnosticForNode(Node* node, const AccessibilityResult& result)
{
    switch (node->kind) {
        case Kind::CallExpression:  // "Object.defineProperty(exports, "x", ...)"
        case Kind::VariableDeclaration:
        case Kind::BindingElement: {
            const Messages messages{&Diagnostics::Exported_variable_0_has_or_is_using_name_1_from_external_module_2_but_cannot_be_named,
                                    &Diagnostics::Exported_variable_0_has_or_is_using_name_1_from_private_module_2,
                                    &Diagnostics::Exported_variable_0_has_or_is_using_private_name_1};
            if (node->kind == Kind::CallExpression)
                return {&messages.of(result), node->list[1], node->list[1]};
            return {&messages.of(result), node->kind == Kind::BindingElement ? node->name : node, node->name};
        }
        case Kind::PropertyDeclaration:
        case Kind::PropertySignature: return {&getPropertyMessages(node).of(result), node, node->name};
        case Kind::PropertyAccessExpression:
        case Kind::ElementAccessExpression:
        case Kind::BinaryExpression: return {&getPropertyMessages(node).of(result), node, getNameOfDeclaration(node)};
        case Kind::SetAccessor: {
            const Messages messages = isStatic(node) ? Messages{nullptr, &Diagnostics::Parameter_type_of_public_static_setter_0_from_exported_class_has_or_is_using_name_1_from_private_module_2, &Diagnostics::Parameter_type_of_public_static_setter_0_from_exported_class_has_or_is_using_private_name_1} : Messages{nullptr, &Diagnostics::Parameter_type_of_public_setter_0_from_exported_class_has_or_is_using_name_1_from_private_module_2, &Diagnostics::Parameter_type_of_public_setter_0_from_exported_class_has_or_is_using_private_name_1};
            return {&messages.of(result), node->name, node->name};
        }
        case Kind::GetAccessor: {
            const Messages messages = isStatic(node) ? Messages{&Diagnostics::Return_type_of_public_static_getter_0_from_exported_class_has_or_is_using_name_1_from_external_module_2_but_cannot_be_named, &Diagnostics::Return_type_of_public_static_getter_0_from_exported_class_has_or_is_using_name_1_from_private_module_2, &Diagnostics::Return_type_of_public_static_getter_0_from_exported_class_has_or_is_using_private_name_1} : Messages{&Diagnostics::Return_type_of_public_getter_0_from_exported_class_has_or_is_using_name_1_from_external_module_2_but_cannot_be_named, &Diagnostics::Return_type_of_public_getter_0_from_exported_class_has_or_is_using_name_1_from_private_module_2, &Diagnostics::Return_type_of_public_getter_0_from_exported_class_has_or_is_using_private_name_1};
            return {&messages.of(result), node->name, node->name};
        }
        case Kind::ConstructSignature:
        case Kind::CallSignature:
        case Kind::IndexSignature:
        case Kind::MethodDeclaration:
        case Kind::MethodSignature:
        case Kind::FunctionDeclaration: return {&getReturnTypeMessages(node).of(result), node->name ? node->name : node, nullptr};
        case Kind::Parameter:
            if (isParameterPropertyDeclaration(node, node->parent) && hasSyntacticModifier(node->parent, ModifierFlags::Private))
                return {&getPropertyMessages(node).of(result), node, node->name};
            return {&getParameterMessages(node->parent).of(result), node, node->name};
        case Kind::TypeParameter: return {&getTypeParameterMessage(node->parent), node, node->name};
        case Kind::ExpressionWithTypeArguments: {
            const Node* const owner = node->parent->parent;
            if (!isClassLike(owner))
                return {&Diagnostics::extends_clause_of_exported_interface_0_has_or_is_using_private_name_1, node, owner->name};
            if (node->parent->op == Kind::ImplementsKeyword)
                return {&Diagnostics::Implements_clause_of_exported_class_0_has_or_is_using_private_name_1, node, owner->name};
            return {owner->name ? &Diagnostics::extends_clause_of_exported_class_0_has_or_is_using_private_name_1 : &Diagnostics::extends_clause_of_exported_class_has_or_is_using_private_name_0, node, owner->name};
        }
        case Kind::ImportEqualsDeclaration: return {&Diagnostics::Import_declaration_0_is_using_private_name_1, node, node->name};
        case Kind::TypeAliasDeclaration:
            return {result.errorModuleName.empty() ? &Diagnostics::Exported_type_alias_0_has_or_is_using_private_name_1 : &Diagnostics::Exported_type_alias_0_has_or_is_using_private_name_1_from_module_2, node->type, node->name};
        default: return {};
    }
}

/// The message for a name in the computed name of a declaration.
AccessibilityDiagnostic getDiagnosticForNodeName(Node* node, const AccessibilityResult& result)
{
    if (isAccessor(node))
        return {&getPropertyMessages(node).of(result), node, node->name};
    if (node->kind != Kind::MethodDeclaration && node->kind != Kind::MethodSignature)
        return getDiagnosticForNode(node, result);
    const Messages messages = isStatic(node)    ? Messages{&Diagnostics::Public_static_method_0_of_exported_class_has_or_is_using_name_1_from_external_module_2_but_cannot_be_named, &Diagnostics::Public_static_method_0_of_exported_class_has_or_is_using_name_1_from_private_module_2, &Diagnostics::Public_static_method_0_of_exported_class_has_or_is_using_private_name_1}
                              : isInClass(node) ? Messages{&Diagnostics::Public_method_0_of_exported_class_has_or_is_using_name_1_from_external_module_2_but_cannot_be_named, &Diagnostics::Public_method_0_of_exported_class_has_or_is_using_name_1_from_private_module_2, &Diagnostics::Public_method_0_of_exported_class_has_or_is_using_private_name_1}
                                                : Messages{nullptr, &Diagnostics::Method_0_of_exported_interface_has_or_is_using_name_1_from_private_module_2, &Diagnostics::Method_0_of_exported_interface_has_or_is_using_private_name_1};
    return {&messages.of(result), node, node->name};
}

// ------------------------------------------------------------------ isolated declarations ---

/// What an expression gives its type to; null when a statement is in between.
Node* findNearestDeclaration(const Node* node)
{
    Node* const result = findAncestor(node, [](const Node* n) {
        return n->kind == Kind::ExportAssignment || isStatement(n) || n->kind == Kind::VariableDeclaration ||
               n->kind == Kind::PropertyDeclaration || n->kind == Kind::Parameter;
    });
    if (!result || result->kind == Kind::ExportAssignment)
        return result;
    if (result->kind == Kind::ReturnStatement)
        return findAncestor(result, [](const Node* n) { return isFunctionLikeDeclaration(n) && n->kind != Kind::Constructor; });
    return isStatement(result) ? nullptr : result;
}

const Message* getAnnotationMessage(Kind kind)
{
    switch (kind) {
        case Kind::FunctionExpression:
        case Kind::ArrowFunction:
        case Kind::FunctionDeclaration:
        case Kind::ConstructSignature: return &Diagnostics::Function_must_have_an_explicit_return_type_annotation_with_isolatedDeclarations;
        case Kind::MethodDeclaration:
        case Kind::MethodSignature: return &Diagnostics::Method_must_have_an_explicit_return_type_annotation_with_isolatedDeclarations;
        case Kind::GetAccessor:
        case Kind::SetAccessor: return &Diagnostics::At_least_one_accessor_must_have_an_explicit_type_annotation_with_isolatedDeclarations;
        case Kind::VariableDeclaration: return &Diagnostics::Variable_must_have_an_explicit_type_annotation_with_isolatedDeclarations;
        case Kind::Parameter: return &Diagnostics::Parameter_must_have_an_explicit_type_annotation_with_isolatedDeclarations;
        case Kind::PropertyDeclaration:
        case Kind::PropertySignature: return &Diagnostics::Property_must_have_an_explicit_type_annotation_with_isolatedDeclarations;
        case Kind::ComputedPropertyName: return &Diagnostics::Computed_property_names_on_class_or_object_literals_cannot_be_inferred_with_isolatedDeclarations;
        case Kind::SpreadAssignment: return &Diagnostics::Objects_that_contain_spread_assignments_can_t_be_inferred_with_isolatedDeclarations;
        case Kind::ShorthandPropertyAssignment: return &Diagnostics::Objects_that_contain_shorthand_properties_can_t_be_inferred_with_isolatedDeclarations;
        case Kind::ArrayLiteralExpression: return &Diagnostics::Only_const_arrays_can_be_inferred_with_isolatedDeclarations;
        case Kind::SpreadElement: return &Diagnostics::Arrays_with_spread_elements_can_t_inferred_with_isolatedDeclarations;
        case Kind::BindingElement: return &Diagnostics::Binding_elements_with_initializers_can_t_be_exported_directly_with_isolatedDeclarations;
        case Kind::ClassExpression: return &Diagnostics::Inference_from_class_expressions_is_not_supported_with_isolatedDeclarations;
        case Kind::ExportAssignment: return &Diagnostics::Default_exports_can_t_be_inferred_with_isolatedDeclarations;
        default: return nullptr;
    }
}

/// What to do about an error, said at the declaration it is in.
void addParentDeclarationRelatedInfo(Node* declaration, Diagnostic& diagnostic)
{
    if (!declaration)
        return;
    const Message* message = nullptr;
    switch (declaration->kind) {
        case Kind::FunctionExpression:
        case Kind::ArrowFunction: message = &Diagnostics::Add_a_return_type_to_the_function_expression; break;
        case Kind::MethodDeclaration: message = &Diagnostics::Add_a_return_type_to_the_method; break;
        case Kind::GetAccessor: message = &Diagnostics::Add_a_return_type_to_the_get_accessor_declaration; break;
        case Kind::SetAccessor: message = &Diagnostics::Add_a_type_to_parameter_of_the_set_accessor_declaration; break;
        case Kind::FunctionDeclaration:
        case Kind::ConstructSignature: message = &Diagnostics::Add_a_return_type_to_the_function_declaration; break;
        case Kind::Parameter: message = &Diagnostics::Add_a_type_annotation_to_the_parameter_0; break;
        case Kind::VariableDeclaration: message = &Diagnostics::Add_a_type_annotation_to_the_variable_0; break;
        case Kind::PropertyDeclaration:
        case Kind::PropertySignature: message = &Diagnostics::Add_a_type_annotation_to_the_property_0; break;
        case Kind::ExportAssignment: message = &Diagnostics::Move_the_expression_in_default_export_to_a_variable_and_add_a_type_annotation_to_it; break;
        default: return;
    }
    const std::string name = declaration->kind == Kind::ExportAssignment || !declaration->name
                                 ? std::string()
                                 : std::string(getTextOfNode(declaration->name));
    diagnostic.relatedInformation.push_back(createDiagnosticForNode(declaration, *message, {name}));
}

/// "message" replaces the one that follows from the place of the expression.
Diagnostic createExpressionError(Node* node, const Message* message = nullptr)
{
    Node* const declaration = findNearestDeclaration(node);
    const Node* const parent = declaration ? findAncestor(node->parent, [](const Node* n) {
        return n->kind == Kind::ExportAssignment || isStatement(n) ||
               (n->kind != Kind::ParenthesizedExpression && !isAssertionExpression(n));
    }) : nullptr;
    if (declaration && declaration == parent) {
        Diagnostic diagnostic = createDiagnosticForNode(node, message ? *message : *getAnnotationMessage(declaration->kind));
        addParentDeclarationRelatedInfo(declaration, diagnostic);
        return diagnostic;
    }
    Diagnostic diagnostic =
        createDiagnosticForNode(node, message ? *message : Diagnostics::Expression_type_can_t_be_inferred_with_isolatedDeclarations);
    if (declaration) {
        addParentDeclarationRelatedInfo(declaration, diagnostic);
        diagnostic.relatedInformation.push_back(createDiagnosticForNode(node, Diagnostics::Add_satisfies_and_a_type_assertion_to_this_expression_satisfies_T_as_T_to_make_the_type_explicit));
    }
    return diagnostic;
}

Diagnostic createAccessorTypeError(Node* node)
{
    Node* const target = node->kind == Kind::SetAccessor && !node->list.empty() ? node->list[0] : node;
    Diagnostic diagnostic = createDiagnosticForNode(target, Diagnostics::At_least_one_accessor_must_have_an_explicit_type_annotation_with_isolatedDeclarations);
    for (const Kind kind : {Kind::SetAccessor, Kind::GetAccessor})
        if (Node* const accessor = node->symbol ? getDeclarationOfKind(node->symbol, kind) : nullptr)
            addParentDeclarationRelatedInfo(accessor, diagnostic);
    return diagnostic;
}

Diagnostic getIsolatedDeclarationError(Checker& c, Node* node)
{
    if (findAncestorKind(node, Kind::HeritageClause))
        return createDiagnosticForNode(node, Diagnostics::Extends_clause_can_t_contain_an_expression_with_isolatedDeclarations);
    if (isEntityNameExpression(node) || node->kind == Kind::QualifiedName) {
        Diagnostic diagnostic = createDiagnosticForNode(node, Diagnostics::Type_containing_private_name_0_can_t_be_used_with_isolatedDeclarations, {std::string(getTextOfNode(node))});
        addParentDeclarationRelatedInfo(findNearestDeclaration(node), diagnostic);
        return diagnostic;
    }
    switch (node->kind) {
        case Kind::GetAccessor:
        case Kind::SetAccessor: return createAccessorTypeError(node);
        case Kind::Parameter: {
            if (node->parent->kind == Kind::SetAccessor)
                return createAccessorTypeError(node->parent);
            const bool addUndefined = c.requiresAddingImplicitUndefined(node, nullptr);
            if (!addUndefined && node->initializer) {
                Diagnostic diagnostic = createDiagnosticForNode(node->initializer, Diagnostics::Parameter_must_have_an_explicit_type_annotation_with_isolatedDeclarations);
                addParentDeclarationRelatedInfo(node, diagnostic);
                return diagnostic;
            }
            Diagnostic diagnostic = createDiagnosticForNode(node, addUndefined ? Diagnostics::Declaration_emit_for_this_parameter_requires_implicitly_adding_undefined_to_its_type_This_is_not_supported_with_isolatedDeclarations : Diagnostics::Parameter_must_have_an_explicit_type_annotation_with_isolatedDeclarations);
            addParentDeclarationRelatedInfo(node, diagnostic);
            return diagnostic;
        }
        case Kind::PropertyAssignment: {
            Node* const value = skipParentheses(node->initializer);
            return value != node->initializer ? getIsolatedDeclarationError(c, value) : createExpressionError(value);
        }
        case Kind::VariableDeclaration:
        case Kind::PropertyDeclaration:
        case Kind::PropertySignature:
        case Kind::FunctionDeclaration: {
            Diagnostic diagnostic = createDiagnosticForNode(node, *getAnnotationMessage(node->kind));
            addParentDeclarationRelatedInfo(node, diagnostic);
            return diagnostic;
        }
        case Kind::BindingElement: return createDiagnosticForNode(node, *getAnnotationMessage(node->kind));
        case Kind::ClassExpression: return createExpressionError(node, getAnnotationMessage(node->kind));
        default: break;
    }
    const Message* const message = getAnnotationMessage(node->kind);
    if (!message)
        return createExpressionError(node);
    Diagnostic diagnostic = createDiagnosticForNode(node, *message);
    addParentDeclarationRelatedInfo(findNearestDeclaration(node), diagnostic);
    if (isFunctionLikeDeclaration(node))
        addParentDeclarationRelatedInfo(node, diagnostic);
    return diagnostic;
}

}  // namespace

// ------------------------------------------------------------------ the tracker ---

DeclarationTracker::DeclarationTracker(Checker& checker, SourceFile* sourceFile)
    : c(checker), file(sourceFile), isolatedDeclarations(isTrue(checker.options.isolatedDeclarations)),
      specifiers_(checker.program, *sourceFile)
{}

void DeclarationTracker::add(const Node* node, const Message& message, const std::vector<std::string>& args)
{
    diagnostics.push_back(createDiagnosticForNode(node, message, args));
}

bool DeclarationTracker::handleSymbolAccessibilityError(const AccessibilityResult& result)
{
    if (result.accessibility == Accessibility::Accessible) {
        for (Node* statement : result.aliasesToMakeVisible)
            if (std::find(lateMarkedStatements.begin(), lateMarkedStatements.end(), statement) == lateMarkedStatements.end())
                lateMarkedStatements.push_back(statement);
        return false;
    }
    if (result.accessibility == Accessibility::NotResolved)
        return false;
    AccessibilityDiagnostic info;
    switch (context.form) {
        case Context::None: return false;
        case Context::OfNode: info = getDiagnosticForNode(context.node, result); break;
        case Context::OfNodeName: info = getDiagnosticForNodeName(context.node, result); break;
        case Context::DefaultExport: info = {&Diagnostics::Default_export_of_the_module_has_or_is_using_private_name_0, context.node, nullptr}; break;
        case Context::ExtendsClause:
            info = {&Diagnostics::extends_clause_of_exported_class_0_has_or_is_using_private_name_1, context.node, context.node->parent->parent->name};
            if (!info.typeName)
                info.message = &Diagnostics::extends_clause_of_exported_class_has_or_is_using_private_name_0;
            break;
    }
    if (!info.message)
        return false;
    std::vector<std::string> args;
    if (info.typeName)
        args.emplace_back(getTextOfNode(info.typeName));
    args.push_back(result.errorSymbolName);
    args.push_back(result.errorModuleName);
    add(result.errorNode ? result.errorNode : info.errorNode, *info.message, args);
    return true;
}

bool DeclarationTracker::trackSymbol(Symbol* symbol, const Node* enclosingDeclaration, std::uint32_t meaning)
{
    if ((symbol->flags & SymbolFlags::TypeParameter) || symbol == watchedClassSymbol)
        return false;
    return handleSymbolAccessibilityError(
        c.isSymbolAccessible(symbol, enclosingDeclaration, meaning, /*shouldComputeAliasesToMakeVisible*/ true));
}

void DeclarationTracker::checkEntityNameVisibility(Node* entityName, const Node* enclosingDeclaration)
{
    handleSymbolAccessibilityError(c.isEntityNameVisible(entityName, enclosingDeclaration));
}

std::string DeclarationTracker::errorDeclarationNameWithFallback() const
{
    if (errorNameNode)
        return declarationNameToString(errorNameNode);
    if (errorFallbackNode && errorFallbackNode->kind == Kind::ExportAssignment)
        return errorFallbackNode->token ? "export=" : "default";
    if (const Node* const name = errorFallbackNode ? getNameOfDeclaration(errorFallbackNode) : nullptr)
        return declarationNameToString(name);
    return "(Missing)";
}

void DeclarationTracker::reportInaccessible(std::string_view what)
{
    if (errorNode())
        add(errorNode(), Diagnostics::The_inferred_type_of_0_references_an_inaccessible_1_type_A_type_annotation_is_necessary, {errorDeclarationNameWithFallback(), std::string(what)});
}

void DeclarationTracker::reportPrivateInBaseOfClassExpression(const std::string& propertyName)
{
    if (!errorNode())
        return;
    add(errorNode(), Diagnostics::Property_0_of_exported_anonymous_class_type_may_not_be_private_or_protected, {propertyName});
    if (errorNode()->parent->kind == Kind::VariableDeclaration)
        diagnostics.back().relatedInformation.push_back(
            createDiagnosticForNode(errorNode(), Diagnostics::Add_a_type_annotation_to_the_variable_0, {errorDeclarationNameWithFallback()}));
}

void DeclarationTracker::reportCyclicStructureError()
{
    if (errorNode())
        add(errorNode(), Diagnostics::The_inferred_type_of_0_references_a_type_with_a_cyclic_structure_which_cannot_be_trivially_serialized_A_type_annotation_is_necessary, {errorDeclarationNameWithFallback()});
}

void DeclarationTracker::reportTruncationError()
{
    if (errorNode())
        add(errorNode(), Diagnostics::The_inferred_type_of_this_node_exceeds_the_maximum_length_the_compiler_will_serialize_An_explicit_type_annotation_is_needed);
}

void DeclarationTracker::reportNonSerializableProperty(const std::string& propertyName)
{
    if (errorNode())
        add(errorNode(), Diagnostics::The_type_of_this_node_cannot_be_serialized_because_its_property_0_cannot_be_serialized, {propertyName});
}

void DeclarationTracker::reportLikelyUnsafeImportRequiredError(const std::string& specifier, const std::string& name)
{
    if (errorNode())
        add(errorNode(), Diagnostics::The_inferred_type_of_0_cannot_be_named_without_a_reference_to_2_from_1_This_is_likely_not_portable_A_type_annotation_is_necessary, {errorDeclarationNameWithFallback(), specifier, name});
}

void DeclarationTracker::checkModuleSpecifier(Symbol* symbol, const Node* enclosingDeclaration, std::uint32_t meaning)
{
    // What the file itself declares, or a file that is no module, has a name without import("...").
    for (const Node* declaration : symbol->declarations)
        if (const SourceFile* const declaredIn = getSourceFileOfNode(declaration);
            declaredIn == file || (declaredIn && !isExternalOrCommonJsModule(declaredIn) && !findAncestorKind(declaration, Kind::ModuleBlock)))
            return;
    const SymbolVec chain = c.getSymbolChainWithModule(symbol, enclosingDeclaration, meaning, [this](const Symbol* module) {
        return specifiers_.ofModule(module);
    });
    const auto isModule = [](const Node* d) {
        return d->kind == Kind::ModuleDeclaration ? d->name->kind == Kind::StringLiteral
                                                  : d->kind == Kind::SourceFile && isExternalOrCommonJsModule(getSourceFileOfNode(d));
    };
    if (chain.empty() || std::none_of(chain[0]->declarations.begin(), chain[0]->declarations.end(), isModule))
        return;
    constexpr std::string_view kNodeModules = "/node_modules/";
    const ModuleResolutionKind resolution = getEmitModuleResolutionKind(c.options);
    const bool nodeNext = resolution >= ModuleResolutionKind::Node16 && resolution <= ModuleResolutionKind::NodeNext;
    std::string specifier;
    if (nodeNext) {
        const Node* const target = getDeclarationOfKind(chain[0], Kind::SourceFile);
        if (target && getSourceFileOfNode(target)->impliedNodeFormat == ModuleFormat::ESM && file->impliedNodeFormat != ModuleFormat::ESM)
            specifier = specifiers_.ofModule(chain[0], ModuleFormat::ESM);
    }
    if (specifier.empty())
        specifier = specifiers_.ofModule(chain[0]);
    if (specifier.find(kNodeModules) == std::string::npos)
        return;
    // An import with the other "resolution-mode" may do.
    if (nodeNext && specifiers_.ofModule(chain[0], file->impliedNodeFormat == ModuleFormat::ESM ? ModuleFormat::CommonJS : ModuleFormat::ESM)
                            .find(kNodeModules) == std::string::npos)
        return;
    reportLikelyUnsafeImportRequiredError(specifier, symbolName(symbol));
}

void DeclarationTracker::reportInferenceFallback(Node* node)
{
    // What another file declares is for the errors of that file.
    if (isolatedDeclarations && !isSourceFileJS(file) && getSourceFileOfNode(node) == file)
        diagnostics.push_back(getIsolatedDeclarationError(c, node));
}

// ------------------------------------------------------------------ the walk ---

namespace {

class DeclarationTransformer
{
public:
    explicit DeclarationTransformer(DeclarationTracker& t) : tracker(t), c(t.c) {}
    void transformSourceFile();

private:
    DeclarationTracker& tracker;
    Checker& c;
    const Node* enclosingDeclaration = nullptr;
    /// Inside a type literal the message is that of the declaration around it.
    bool suppressNewDiagnosticContexts = false;
    std::unordered_set<Atom> seenCommonJSExports;
    std::unordered_set<const Symbol*> seenThisProperties;

    using Context = DeclarationTracker::Context;
    /// The state of the walk, put back when the scope ends.
    struct Scope
    {
        DeclarationTransformer& t;
        const Node* enclosingDeclaration;
        bool suppressNewDiagnosticContexts;
        Context context;
        Node *errorNameNode, *errorFallbackNode;
        explicit Scope(DeclarationTransformer& transformer)
            : t(transformer), enclosingDeclaration(t.enclosingDeclaration),
              suppressNewDiagnosticContexts(t.suppressNewDiagnosticContexts), context(t.tracker.context),
              errorNameNode(t.tracker.errorNameNode), errorFallbackNode(t.tracker.errorFallbackNode)
        {}
        ~Scope()
        {
            t.enclosingDeclaration = enclosingDeclaration;
            t.suppressNewDiagnosticContexts = suppressNewDiagnosticContexts;
            t.tracker.context = context;
            t.tracker.errorNameNode = errorNameNode;
            t.tracker.errorFallbackNode = errorFallbackNode;
        }
        Scope(const Scope&) = delete;
        Scope& operator=(const Scope&) = delete;
    };

    void visitDeclarationStatements(NodeList statements);
    void visitDeclarationStatement(Node* input);
    bool isImportOnlyForAugmentation(Node* input);
    void transformExportAssignment(Node* input, Node* assignment, Node* expression);
    void visitCommonJSExports(Node* node);
    void transformCommonJSExport(Node* input, const Node* name);
    void visitThisPropertyAssignments(Node* node, Node* cls);
    void ensureTypeOfAssignment(Node* node);
    void transformTopLevelDeclaration(Node* input);
    void transformAndReplaceLatePaintedStatements();
    void transformClassDeclaration(Node* input);
    void transformHeritageClauses(Node* input);
    void transformExpandoFunction(Node* declarations);
    void transformExpandoProperties(const Symbol* symbol);
    void visitDeclarationSubtree(Node* input);
    void visitSubtrees(NodeList nodes);
    void visitChildren(Node* input);
    void ensureType(Node* node, bool ignorePrivate = false);
    void ensureParameter(Node* parameter);
    void updateParamsList(Node* node);
    void checkComputedNamesOfPattern(Node* name);
    void checkName(Node* node);
    void visitBindingPattern(Node* pattern);
    bool getBindingNameVisible(Node* element);
    bool isDeclarationAndNotVisible(Node* node);
    bool shouldStripInternal(const Node* node);
    bool shouldPrintWithInitializer(Node* node);
    void setContext(Node* node)
    {
        if (!suppressNewDiagnosticContexts && canProduceDiagnostics(node))
            tracker.context = {Context::OfNode, node};
    }
};

bool isEnclosingDeclaration(const Node* node)
{
    switch (node->kind) {
        case Kind::SourceFile:
        case Kind::TypeAliasDeclaration:
        case Kind::ModuleDeclaration:
        case Kind::ClassDeclaration:
        case Kind::InterfaceDeclaration:
        case Kind::IndexSignature:
        case Kind::MappedType: return true;
        default: return isFunctionLike(node);
    }
}

bool hasExpandoProperties(const Symbol* symbol)
{
    if (!symbol || !symbol->exports)
        return false;
    const SymbolTable& members = *symbol->exports;
    return std::any_of(members.begin(), members.end(), [](const auto& m) { return (m.second->flags & SymbolFlags::Assignment) != 0; });
}

/// True for "const f = () => 1" where "f.x = 1" follows. (With a type annotation, the type says it all.)
bool isExpandoFunction(const Node* variable)
{
    return !variable->type && variable->initializer && isFunctionExpressionOrArrowFunction(variable->initializer) &&
           hasExpandoProperties(variable->initializer->symbol);
}

/// True for "{ a, b: [c = 1] }".
bool hasInitializerInPattern(const Node* name)
{
    return isBindingPattern(name) && std::any_of(name->list.begin(), name->list.end(), [](const Node* element) {
               return element->kind != Kind::OmittedExpression && (element->initializer || hasInitializerInPattern(element->name));
           });
}

bool isOverloadedImplementation(Checker& c, const Node* node)
{
    if (!isFunctionLike(node) || !node->body || !node->symbol)
        return false;
    return c.isImplementationOfOverload(node);
}

void DeclarationTransformer::transformSourceFile()
{
    enclosingDeclaration = tracker.file->node;
    c.markLinkedAliases(tracker.file->node);
    if (tracker.file->commonJsModuleIndicator)
        visitCommonJSExports(tracker.file->node);
    visitDeclarationStatements(tracker.file->node->list);
    transformAndReplaceLatePaintedStatements();
    const Symbol* const module = tracker.file->node->symbol;
    if (!isSourceFileJS(tracker.file) || !module || !module->exports)
        return;
    const Symbol* const exportEquals = module->exports->get(InternalSymbolName::ExportEquals);
    if (exportEquals && exportEquals->declarations.size() > 1)
        for (Node* declaration : exportEquals->declarations)
            tracker.diagnostics.push_back(createDiagnosticForNode(declaration, Diagnostics::Multiple_module_exports_assignments_cannot_be_serialized_for_declaration_emit));
}

/// "module.exports = x", "exports.x = 1" and "Object.defineProperty(exports, "x", ...)", wherever they stand.
void DeclarationTransformer::visitCommonJSExports(Node* node)
{
    switch (getAssignmentDeclarationKind(node)) {
        case AssignmentDeclarationKind::ModuleExports: transformExportAssignment(node->parent, node, node->initializer); break;
        case AssignmentDeclarationKind::ExportsProperty:
            transformCommonJSExport(node, node->expression->kind == Kind::ElementAccessExpression ? node->expression->initializer
                                                                                                  : node->expression->name);
            break;
        case AssignmentDeclarationKind::ObjectDefinePropertyExports: transformCommonJSExport(node, node->list[1]); break;
        default: break;
    }
    forEachChild(node, [this](Node* child) { return visitCommonJSExports(child), false; });
}

void DeclarationTransformer::transformCommonJSExport(Node* input, const Node* name)
{
    if (!seenCommonJSExports.insert(name->text).second)
        return;
    Node* const value = input->kind == Kind::BinaryExpression ? input->initializer : static_cast<Node*>(nullptr);
    // "export { source as name }"
    if (value && value->kind == Kind::Identifier && input->symbol && input->symbol->declarations.size() == 1 &&
        input->parent->kind == Kind::ExpressionStatement && input->parent->parent->kind == Kind::SourceFile)
        return tracker.checkEntityNameVisibility(value, enclosingDeclaration);
    Node* const expression = value ? skipParentheses(value) : nullptr;
    if (expression && expression->kind == Kind::ClassExpression) {
        tracker.watchedClassSymbol = expression->name ? expression->symbol : static_cast<Symbol*>(nullptr);
        transformClassDeclaration(expression);
        tracker.watchedClassSymbol = nullptr;
        return;
    }
    ensureTypeOfAssignment(input);
}

/// The type of "exports.x = 1" or "this.x = 1".
void DeclarationTransformer::ensureTypeOfAssignment(Node* node)
{
    const Scope scope(*this);
    setContext(node);
    tracker.errorNameNode = nullptr;
    tracker.errorFallbackNode = node;
    serializeTypeOfDeclaration(tracker, node, enclosingDeclaration);
}

/// The properties that "this.x = 1" declares in a class of a JavaScript file.
void DeclarationTransformer::visitThisPropertyAssignments(Node* node, Node* cls)
{
    if (getThisContainer(node, false, false)->parent != cls)
        return;
    if (getAssignmentDeclarationKind(node) == AssignmentDeclarationKind::ThisProperty && !hasDynamicName(node)) {
        Symbol* const symbol = c.getSymbolOfDeclaration(node);
        if (symbol && symbol->valueDeclaration && seenThisProperties.insert(symbol).second &&
            str(symbol->escapedName) != "constructor" && !c.isInheritedThisProperty(symbol))
            ensureTypeOfAssignment(node);
    }
    forEachChild(node, [&](Node* child) { return visitThisPropertyAssignments(child, cls), false; });
}

void DeclarationTransformer::transformAndReplaceLatePaintedStatements()
{
    while (!tracker.lateMarkedStatements.empty()) {
        Node* const statement = tracker.lateMarkedStatements.front();
        tracker.lateMarkedStatements.erase(tracker.lateMarkedStatements.begin());
        const Scope scope(*this);
        tracker.context = {};
        suppressNewDiagnosticContexts = false;
        enclosingDeclaration = findAncestor(statement->parent, isEnclosingDeclaration);
        transformTopLevelDeclaration(statement);
    }
}

void DeclarationTransformer::visitDeclarationStatements(NodeList statements)
{
    for (Node* statement : statements)
        visitDeclarationStatement(statement);
}

void DeclarationTransformer::visitDeclarationStatement(Node* input)
{
    switch (input->kind) {
        case Kind::ExportAssignment:
            if (!shouldStripInternal(input))
                transformExportAssignment(input, input, input->expression);
            return;
        case Kind::FunctionDeclaration:
        case Kind::ModuleDeclaration:
        case Kind::ImportEqualsDeclaration:
        case Kind::InterfaceDeclaration:
        case Kind::ClassDeclaration:
        case Kind::TypeAliasDeclaration:
        case Kind::EnumDeclaration:
        case Kind::VariableStatement: return transformTopLevelDeclaration(input);
        case Kind::ImportDeclaration:
            if (tracker.isolatedDeclarations && !shouldStripInternal(input) && isImportOnlyForAugmentation(input))
                tracker.diagnostics.push_back(createDiagnosticForNode(input, Diagnostics::Declaration_emit_for_this_file_requires_preserving_this_import_for_augmentations_This_is_not_supported_with_isolatedDeclarations));
            return;
        default: return;
    }
}

/// True for "import { x }" where no other declaration needs a name of it yet, from a file that adds to an export of this one.
bool DeclarationTransformer::isImportOnlyForAugmentation(Node* input)
{
    const Node* const clause = input->body;
    if (!clause || !clause->body || clause->body->kind != Kind::NamedImports || (clause->name && c.isDeclarationVisible(clause)))
        return false;
    for (const Node* specifier : clause->body->list)
        if (c.isDeclarationVisible(specifier))
            return false;
    Symbol* const module = tracker.file->node->symbol;
    Symbol* const target = module ? c.resolveExternalModuleName(input->expression, input->expression, /*ignoreErrors*/ true) : nullptr;
    const Node* const targetFile = target ? getDeclarationOfKind(target, Kind::SourceFile) : nullptr;
    if (!targetFile || targetFile == tracker.file->node)
        return false;
    for (const auto& entry : *c.getExportsOfModule(module)) {
        const Symbol* const merged = c.getMergedSymbol(entry.second);
        if (merged != entry.second)
            for (const Node* declaration : merged->declarations)
                if (getSourceFileOfNode(declaration)->node == targetFile)
                    return true;
    }
    return false;
}

/// "export default x", or "module.exports = x" with the statement as "input".
void DeclarationTransformer::transformExportAssignment(Node* input, Node* assignment, Node* expression)
{
    if (expression->kind == Kind::Identifier && (input->parent->kind == Kind::SourceFile || input->parent->kind == Kind::ModuleBlock))
        return;
    const Scope scope(*this);
    tracker.context = {Context::DefaultExport, input};
    tracker.errorNameNode = nullptr;
    tracker.errorFallbackNode = assignment;
    Node* const unwrapped = skipOuterExpressions(expression, OuterExpressionKinds::Parentheses | OuterExpressionKinds::Satisfies);
    if (unwrapped->kind == Kind::ClassExpression)
        return transformClassDeclaration(unwrapped);
    if (assignment != input)
        return ensureTypeOfAssignment(assignment);
    serializeTypeOfExpression(tracker, expression, enclosingDeclaration);
}

/// True for a comment "@internal" before a declaration, with the option "stripInternal".
bool DeclarationTransformer::shouldStripInternal(const Node* node)
{
    if (!isTrue(c.options.stripInternal) || !node->parent)
        return false;
    std::uint32_t before = 0;
    bool isFirst = true;
    forEachChild(node->parent, [&](Node* child) {
        if (child->pos >= node->pos)
            return true;
        before = child->end;
        isFirst = false;
        return false;
    });
    const std::string_view text = tracker.file->text;
    if (isFirst && node->parent->kind != Kind::SourceFile)
        before = node->parent->pos;
    const std::string_view trivia = text.substr(before, node->pos - before);
    const std::size_t comment = std::max(trivia.rfind("/*") + 1, trivia.rfind("//") + 1);
    return comment != 0 && trivia.find("@internal", comment - 1) != std::string_view::npos;
}

bool DeclarationTransformer::getBindingNameVisible(Node* element)
{
    if (element->kind == Kind::OmittedExpression)
        return false;
    if (isBindingPattern(element->name))
        return std::any_of(element->name->list.begin(), element->name->list.end(),
                           [this](Node* e) { return getBindingNameVisible(e); });
    return c.isDeclarationVisible(element);
}

bool DeclarationTransformer::isDeclarationAndNotVisible(Node* node)
{
    switch (node->kind) {
        case Kind::FunctionDeclaration:
        case Kind::ModuleDeclaration:
        case Kind::InterfaceDeclaration:
        case Kind::ClassDeclaration:
        case Kind::TypeAliasDeclaration:
        case Kind::EnumDeclaration: return !c.isDeclarationVisible(node);
        case Kind::VariableDeclaration: return !getBindingNameVisible(node);
        case Kind::ClassStaticBlockDeclaration: return true;
        default: return false;
    }
}

void DeclarationTransformer::transformTopLevelDeclaration(Node* input)
{
    PoolVector<Node*>& late = tracker.lateMarkedStatements;
    late.erase(std::remove(late.begin(), late.end(), input), late.end());
    if (shouldStripInternal(input) || isDeclarationAndNotVisible(input) || isOverloadedImplementation(c, input))
        return;
    if (input->kind == Kind::ClassDeclaration)
        return transformClassDeclaration(input);
    const Scope scope(*this);
    if (isEnclosingDeclaration(input))
        enclosingDeclaration = input;
    setContext(input);
    switch (input->kind) {
        case Kind::ImportEqualsDeclaration:
            if (c.isDeclarationVisible(input) && !isExternalModuleReference(input->type))
                tracker.checkEntityNameVisibility(input->type, enclosingDeclaration);
            return;
        case Kind::TypeAliasDeclaration:
            visitSubtrees(input->typeParameters);
            return visitDeclarationSubtree(input->type);
        case Kind::InterfaceDeclaration:
            visitSubtrees(input->typeParameters);
            transformHeritageClauses(input);
            return visitSubtrees(input->list);
        case Kind::FunctionDeclaration:
            visitSubtrees(input->typeParameters);
            updateParamsList(input);
            ensureType(input);
            if (const Symbol* const symbol = c.getSymbolOfDeclaration(input))
                transformExpandoProperties(symbol);
            return;
        case Kind::ModuleDeclaration:
            if (input->body && input->body->kind == Kind::ModuleBlock)
                visitDeclarationStatements(input->body->list);
            else if (input->body)
                visitDeclarationStatement(input->body);
            return;
        case Kind::VariableStatement:
            if (std::any_of(input->body->list.begin(), input->body->list.end(), isExpandoFunction))
                return transformExpandoFunction(input->body);
            for (Node* declaration : input->body->list)
                if (getBindingNameVisible(declaration))
                    visitDeclarationSubtree(declaration);
            return;
        case Kind::EnumDeclaration:
            if (tracker.isolatedDeclarations)
                for (Node* member : input->list)
                    if (member->initializer && member->name->kind != Kind::ComputedPropertyName &&
                        c.getEnumMemberValue(member).hasExternalReferences)
                        tracker.diagnostics.push_back(createDiagnosticForNode(member, Diagnostics::Enum_member_initializers_must_be_computable_without_references_to_external_symbols_with_isolatedDeclarations));
            return;
        default: return;
    }
}

void DeclarationTransformer::transformHeritageClauses(Node* input)
{
    for (Node* clause : heritageClauses(input))
        for (Node* type : clause->list)
            if (isEntityNameExpression(type->expression) || type->expression->kind == Kind::NullKeyword)
                visitDeclarationSubtree(type);
}

void DeclarationTransformer::transformClassDeclaration(Node* input)
{
    const Scope scope(*this);
    enclosingDeclaration = input;
    tracker.errorNameNode = input->name;
    tracker.errorFallbackNode = input;
    visitSubtrees(input->typeParameters);
    if (Node* const constructor = getFirstConstructorWithBody(input))
        for (Node* parameter : constructor->list) {
            if (!hasSyntacticModifier(parameter, ModifierFlags::ParameterPropertyModifier) || shouldStripInternal(parameter))
                continue;
            const Scope parameterScope(*this);
            setContext(parameter);
            ensureType(parameter);
        }
    serializeLateBoundIndexSignatures(tracker, input, enclosingDeclaration);
    if (isInJSFile(input)) {
        for (const Node* member : input->list)
            seenThisProperties.insert(member->symbol);
        for (Node* member : input->list)
            visitThisPropertyAssignments(member, input);
    }
    visitSubtrees(input->list);
    Node* const extended = getClassExtendsHeritageElement(input);
    if (extended && !isEntityNameExpression(extended->expression) && extended->expression->kind != Kind::NullKeyword) {
        // It is written as a variable that the class extends.
        const Scope extendsScope(*this);
        tracker.context = {Context::ExtendsClause, extended};
        serializeTypeOfExtended(tracker, extended->expression, input);
        setContext(extended);
        visitSubtrees(extended->typeArguments());
    }
    transformHeritageClauses(input);
}

/// "const f = () => 1" is written as "function f()" with a namespace when properties are added to it. What else the statement
/// declares is not written.
void DeclarationTransformer::transformExpandoFunction(Node* declarations)
{
    bool isFirst = true;
    for (Node* variable : declarations->list) {
        if (!isExpandoFunction(variable))
            continue;
        Node* const function = variable->initializer;
        if (isFirst) {
            const Scope scope(*this);
            setContext(variable);
            visitSubtrees(function->typeParameters);
            updateParamsList(function);
            if (function->type)
                visitDeclarationSubtree(function->type);
            else
                serializeReturnTypeOfSignature(tracker, function, tracker.file->node);
            isFirst = false;
        }
        transformExpandoProperties(function->symbol);
    }
}

/// "f.x = 1" makes a namespace beside the function, which knows the names of the file and not those around the function.
void DeclarationTransformer::transformExpandoProperties(const Symbol* symbol)
{
    if (!symbol->exports)
        return;
    const SymbolTable& members = *symbol->exports;
    for (const auto& member : members) {
        if (!(member.second->flags & SymbolFlags::Assignment))
            continue;
        Node* const declaration = member.second->valueDeclaration;
        if (!declaration || declaration->kind != Kind::BinaryExpression)
            continue;
        if (tracker.isolatedDeclarations && getSourceFileOfNode(declaration) == tracker.file)
            tracker.diagnostics.push_back(createDiagnosticForNode(declaration->expression, Diagnostics::Assigning_properties_to_functions_without_declaring_them_is_not_supported_with_isolatedDeclarations_Add_an_explicit_declaration_for_the_properties_assigned_to_this_function));
        const Scope scope(*this);
        setContext(declaration);
        // "f.x = y" is written as "export { y as x }".
        Node* const value = declaration->initializer;
        Symbol* const alias = value->kind == Kind::Identifier ? c.getResolvedSymbol(value) : nullptr;
        if (alias && alias != c.unknownSymbol)
            tracker.trackSymbol(alias, value, SymbolFlags::Value);
        else
            serializeTypeOfDeclaration(tracker, declaration, tracker.file->node);
    }
}

void DeclarationTransformer::visitSubtrees(NodeList nodes)
{
    for (Node* node : nodes)
        visitDeclarationSubtree(node);
}

void DeclarationTransformer::visitChildren(Node* input)
{
    forEachChild(input, [this](Node* child) { return visitDeclarationSubtree(child), false; });
}

void DeclarationTransformer::checkName(Node* node)
{
    const Scope scope(*this);
    if (!suppressNewDiagnosticContexts)
        tracker.context = {Context::OfNodeName, node};
    tracker.errorNameNode = node->name;
    tracker.checkEntityNameVisibility(node->name->expression, enclosingDeclaration);
}

void DeclarationTransformer::visitDeclarationSubtree(Node* input)
{
    if (shouldStripInternal(input))
        return;
    const bool isDynamic = isDeclaration(input) && hasDynamicName(input);
    if (isDeclaration(input)) {
        if (isDeclarationAndNotVisible(input))
            return;
        if (isDynamic && tracker.isolatedDeclarations) {
            if (!c.isDefinitelyReferenceToGlobalSymbolObject(input->name->expression)) {
                if (isClassLike(input->parent) || input->parent->kind == Kind::ObjectLiteralExpression) {
                    if (!hasEffectiveModifier(input, ModifierFlags::Private))
                        tracker.diagnostics.push_back(createDiagnosticForNode(input, Diagnostics::Computed_property_names_on_class_or_object_literals_cannot_be_inferred_with_isolatedDeclarations));
                    return;
                }
                if (!isEntityNameExpression(input->name->expression)) {
                    tracker.diagnostics.push_back(createDiagnosticForNode(input, Diagnostics::Computed_properties_must_be_number_or_string_literals_variables_or_dotted_expressions_with_isolatedDeclarations));
                    return;
                }
            }
        } else if (isDynamic && (!c.hasLateBindableName(input) || !isEntityNameExpression(input->name->expression))) {
            return;
        }
    }
    if (isOverloadedImplementation(c, input) || input->kind == Kind::SemicolonClassElement)
        return;
    if (input->name && input->name->kind == Kind::PrivateIdentifier && isClassElement(input))
        return;
    const Scope scope(*this);
    if (isEnclosingDeclaration(input))
        enclosingDeclaration = input;
    // A private method is written as a property without a type.
    if ((input->kind == Kind::MethodDeclaration || input->kind == Kind::MethodSignature) &&
        hasEffectiveModifier(input, ModifierFlags::Private))
        return;
    setContext(input);
    const Context own = tracker.context;
    if ((input->kind == Kind::TypeLiteral || input->kind == Kind::MappedType) &&
        input->parent->kind != Kind::TypeAliasDeclaration)
        suppressNewDiagnosticContexts = true;
    switch (input->kind) {
        case Kind::ExpressionWithTypeArguments:
            if (isEntityNameExpression(input->expression))
                tracker.checkEntityNameVisibility(input->expression, enclosingDeclaration);
            return visitSubtrees(input->typeArguments());
        case Kind::TypeReference:
        case Kind::TypeQuery:
            if (input->name->kind == Kind::ImportType)
                visitDeclarationSubtree(input->name);
            else
                tracker.checkEntityNameVisibility(input->name, enclosingDeclaration);
            // The file shows a private member without its type.
            for (Node* name = input->name; name->kind == Kind::QualifiedName; name = name->expression)
                if (name->name->kind == Kind::PrivateIdentifier)
                    tracker.diagnostics.push_back(createDiagnosticForNode(name, Diagnostics::Declaration_emit_elides_private_members_but_0_refers_to_a_private_member_Write_an_explicit_type_here, {std::string(str(name->name->text))}));
            return visitSubtrees(input->typeArguments());
        case Kind::Constructor: updateParamsList(input); break;
        case Kind::ConstructSignature:
        case Kind::MethodDeclaration:
        case Kind::MethodSignature:
        case Kind::CallSignature:
            visitSubtrees(input->typeParameters);
            updateParamsList(input);
            ensureType(input);
            break;
        case Kind::GetAccessor:
        case Kind::SetAccessor:
            updateParamsList(input);
            if (input->kind == Kind::GetAccessor)
                ensureType(input);
            break;
        case Kind::PropertyDeclaration:
        case Kind::PropertySignature: ensureType(input); break;
        case Kind::IndexSignature:
            updateParamsList(input);
            if (input->type)
                visitDeclarationSubtree(input->type);
            break;
        case Kind::VariableDeclaration:
            if (hasInitializerInPattern(input->name))
                return visitBindingPattern(input->name);
            suppressNewDiagnosticContexts = true;
            ensureType(input);
            break;
        case Kind::TypeParameter:
            if (input->parent->kind == Kind::MethodDeclaration && hasEffectiveModifier(input->parent, ModifierFlags::Private))
                return;
            visitChildren(input);
            return;
        case Kind::ConditionalType: {
            visitDeclarationSubtree(input->expression);
            visitDeclarationSubtree(input->type);
            // The names of "infer" are known in the true branch.
            const Node* const saved = enclosingDeclaration;
            enclosingDeclaration = input->initializer;
            visitDeclarationSubtree(input->initializer);
            enclosingDeclaration = saved;
            return visitDeclarationSubtree(input->body);
        }
        case Kind::FunctionType:
        case Kind::ConstructorType:
            visitSubtrees(input->typeParameters);
            updateParamsList(input);
            if (input->type)
                visitDeclarationSubtree(input->type);
            return;
        case Kind::ImportType: return visitSubtrees(input->typeArguments());
        default: return visitChildren(input);
    }
    if (isDynamic && own.form != Context::None)
        checkName(input);
}

/// "const { a = 1, b: [c] } = x" is written as "const a: ..., c: ...". Without a default value the pattern stays.
void DeclarationTransformer::visitBindingPattern(Node* pattern)
{
    for (Node* element : pattern->list) {
        if (element->kind == Kind::OmittedExpression || !getBindingNameVisible(element))
            continue;
        if (isBindingPattern(element->name))
            visitBindingPattern(element->name);
        else {
            const Scope scope(*this);
            setContext(element);
            tracker.errorNameNode = element->name;
            serializeTypeOfDeclaration(tracker, element, enclosingDeclaration);
        }
    }
}

void DeclarationTransformer::checkComputedNamesOfPattern(Node* name)
{
    if (!isBindingPattern(name))
        return;
    for (Node* element : name->list) {
        if (element->kind == Kind::OmittedExpression)
            continue;
        const Node* const propertyName = element->expression;
        if (propertyName && propertyName->kind == Kind::ComputedPropertyName && isEntityNameExpression(propertyName->expression))
            tracker.checkEntityNameVisibility(propertyName->expression, enclosingDeclaration);
        checkComputedNamesOfPattern(element->name);
    }
}

void DeclarationTransformer::ensureParameter(Node* parameter)
{
    const Scope scope(*this);
    setContext(parameter);
    checkComputedNamesOfPattern(parameter->name);
    ensureType(parameter, /*ignorePrivate*/ true);
}

void DeclarationTransformer::updateParamsList(Node* node)
{
    if (hasEffectiveModifier(node, ModifierFlags::Private))
        return;
    for (Node* parameter : node->list)
        ensureParameter(parameter);
}

/// "const x = 1", which keeps its value and gets no type.
bool DeclarationTransformer::shouldPrintWithInitializer(Node* node)
{
    if (!node->initializer || isBindingPattern(node->name) || hasEffectiveModifier(node, ModifierFlags::Private))
        return false;
    if (node->kind != Kind::PropertyDeclaration && node->kind != Kind::VariableDeclaration)
        return false;
    if (node->type || !(getCombinedModifierFlags(node) & ModifierFlags::Readonly ||
                        (node->kind == Kind::VariableDeclaration && isVarConst(node))))
        return false;
    return c.isFreshLiteralType(c.getTypeOfSymbol(c.getSymbolOfDeclaration(node)));
}

void DeclarationTransformer::ensureType(Node* node, bool ignorePrivate)
{
    if (!ignorePrivate && hasEffectiveModifier(node, ModifierFlags::Private))
        return;
    if (shouldPrintWithInitializer(node)) {
        if (!isPrimitiveLiteralValue(skipParentheses(node->initializer)))
            tracker.reportInferenceFallback(node);
        return serializeLiteralConstValue(tracker, node, enclosingDeclaration);
    }
    if (node->type &&
        (node->kind != Kind::Parameter || !c.requiresAddingImplicitUndefined(node, enclosingDeclaration)))
        return visitDeclarationSubtree(node->type);
    const Scope scope(*this);
    tracker.errorNameNode = node->name;
    setContext(node);
    if (isFunctionLike(node) && !isAccessor(node))
        return serializeReturnTypeOfSignature(tracker, node, enclosingDeclaration);
    serializeTypeOfDeclaration(tracker, node, enclosingDeclaration);
}

}  // namespace

// ------------------------------------------------------------------ the checker's functions ---

std::vector<Diagnostic> Checker::getDeclarationDiagnostics(SourceFile* file)
{
    usesDeclaredVisibility = true;
    DeclarationTracker tracker(*this, file);
    DeclarationTransformer(tracker).transformSourceFile();
    usesDeclaredVisibility = false;
    sortAndDeduplicateDiagnostics(tracker.diagnostics);
    return std::move(tracker.diagnostics);
}

/// True when "this.x = 1" in a class of a JavaScript file says nothing that the base class does not say.
bool Checker::isInheritedThisProperty(Symbol* symbol)
{
    if (!symbol->parent)
        return false;
    for (Type* base : getBaseTypes(static_cast<InterfaceType*>(getDeclaredTypeOfSymbol(symbol->parent)))) {
        Symbol* const inherited = getPropertyOfType(base, symbol->escapedName);
        if (!inherited)
            continue;
        if (inherited->flags & (SymbolFlags::Accessor | SymbolFlags::Method | SymbolFlags::Function))
            return true;
        if (isReadonlySymbol(inherited) == isReadonlySymbol(symbol) &&
            (inherited->flags & SymbolFlags::Optional) == (symbol->flags & SymbolFlags::Optional) &&
            isTypeIdenticalTo(getTypeOfSymbol(symbol), getTypeOfSymbol(inherited)))
            return true;
    }
    return false;
}

/// What "export { x }" and "export default x" name is visible too, and so is what an alias there stands for.
void Checker::markLinkedAliases(Node* node)
{
    constexpr std::uint32_t meaning = SymbolFlags::Value | SymbolFlags::Type | SymbolFlags::Namespace;
    Symbol* exportSymbol = nullptr;
    switch (node->kind) {
        case Kind::SourceFile:
        case Kind::ModuleBlock:
            for (Node* statement : node->list)
                markLinkedAliases(statement);
            return;
        case Kind::ModuleDeclaration:
            if (node->body)
                markLinkedAliases(node->body);
            return;
        case Kind::ExportDeclaration:
            if (node->body && node->body->kind == Kind::NamedExports && !node->expression)
                for (Node* specifier : node->body->list)
                    markLinkedAliases(specifier);
            return;
        case Kind::ExportAssignment:
            if (node->expression->kind == Kind::Identifier)
                exportSymbol = resolveName(node->expression, node->expression->text, meaning | SymbolFlags::Alias, nullptr, false);
            break;
        case Kind::ExpressionStatement: {
            // "module.exports = x", "exports.x = x"
            const Node* const assignment = node->expression;
            const AssignmentDeclarationKind kind = getAssignmentDeclarationKind(assignment);
            if (node->parent->kind == Kind::SourceFile && getSourceFileOfNode(node)->commonJsModuleIndicator &&
                (kind == AssignmentDeclarationKind::ModuleExports || kind == AssignmentDeclarationKind::ExportsProperty) &&
                assignment->initializer->kind == Kind::Identifier)
                exportSymbol = resolveName(assignment->initializer, assignment->initializer->text, meaning | SymbolFlags::Alias, nullptr, false);
            break;
        }
        case Kind::ExportSpecifier: exportSymbol = getTargetOfExportSpecifier(node, meaning | SymbolFlags::Alias); break;
        default: return;
    }
    std::unordered_set<const Symbol*> visited;
    while (exportSymbol && visited.insert(exportSymbol).second) {
        Symbol* next = nullptr;
        for (Node* declaration : exportSymbol->declarations) {
            declaredVisibility[declaration] = 1;
            if (isInternalModuleImportEqualsDeclaration(declaration)) {
                const Node* const first = getFirstIdentifier(declaration->type);
                next = resolveName(declaration, first->text, meaning, nullptr, false);
            }
        }
        exportSymbol = next;
    }
}

/// Whether the first name of an entity name can be used in a declaration file, where it stands now.
Checker::SymbolAccessibilityResult Checker::isEntityNameVisible(Node* entityName, const Node* enclosingDeclaration)
{
    const Node* const parent = entityName->parent;
    std::uint32_t meaning = SymbolFlags::Type;
    if (parent->kind == Kind::TypeQuery || parent->kind == Kind::ComputedPropertyName ||
        (parent->kind == Kind::ExpressionWithTypeArguments && !isPartOfTypeNode(parent)))
        meaning = SymbolFlags::Value | SymbolFlags::ExportValue;
    else if (entityName->kind == Kind::QualifiedName || entityName->kind == Kind::PropertyAccessExpression ||
             parent->kind == Kind::ImportEqualsDeclaration)
        meaning = SymbolFlags::Namespace;
    Node* const firstIdentifier = getFirstIdentifier(entityName);
    Symbol* const symbol = resolveName(enclosingDeclaration, firstIdentifier->text, meaning, nullptr, /*isUse*/ false);
    SymbolAccessibilityResult result;
    if (symbol && (symbol->flags & SymbolFlags::TypeParameter) && (meaning & SymbolFlags::Type))
        return result;
    if (!symbol && isThisIdentifier(firstIdentifier))
        return result;
    if (symbol && hasVisibleDeclarations(symbol, &result.aliasesToMakeVisible))
        return result;
    result.aliasesToMakeVisible.clear();
    result.accessibility = symbol ? SymbolAccessibility::NotAccessible : SymbolAccessibility::NotResolved;
    result.errorSymbolName = std::string(getTextOfNode(firstIdentifier));
    result.errorNode = firstIdentifier;
    return result;
}

/// True for a parameter that callers may leave out or give undefined, when its type does not say so.
bool Checker::requiresAddingImplicitUndefined(Node* parameter, const Node* enclosingDeclaration)
{
    if (!strictNullChecks || parameter->kind != Kind::Parameter)
        return false;
    const bool isProperty = hasSyntacticModifier(parameter, ModifierFlags::ParameterPropertyModifier);
    const bool isRequiredInitialized = !isOptionalParameter(parameter) && parameter->initializer &&
                                       (!isProperty || (enclosingDeclaration && isFunctionLikeDeclaration(enclosingDeclaration)));
    const bool isOptionalUninitializedProperty = isOptionalParameter(parameter) && !parameter->initializer && isProperty;
    if (!isRequiredInitialized && !isOptionalUninitializedProperty)
        return false;
    Node* const typeNode = getEffectiveTypeAnnotationNode(parameter);
    if (!typeNode)
        return true;
    Type* const type = getTypeFromTypeNode(typeNode);
    return type != errorType && !maybeTypeOfKind(type, TypeFlags::Undefined);
}

bool Checker::isImplementationOfOverload(const Node* node)
{
    if (!nodeIsPresent(node->body) || node->kind == Kind::GetAccessor || node->kind == Kind::SetAccessor)
        return false;
    const SignatureVec signaturesOfSymbol = getSignaturesOfSymbol(getSymbolOfDeclaration(node));
    return signaturesOfSymbol.size() > 1 ||
           (signaturesOfSymbol.size() == 1 && signaturesOfSymbol[0]->declaration != node);
}

/// "Symbol", or a name that leads to it from "globalThis".
bool Checker::isDefinitelyReferenceToGlobalSymbolObject(Node* node)
{
    if (node->kind != Kind::PropertyAccessExpression || node->name->kind != Kind::Identifier)
        return false;
    const Node* const left = node->expression;
    if (left->kind == Kind::Identifier)
        return str(left->text) == "Symbol" &&
               getResolvedSymbol(node->expression) == getGlobalSymbol(intern("Symbol"), SymbolFlags::Value, nullptr);
    return left->kind == Kind::PropertyAccessExpression && left->expression->kind == Kind::Identifier &&
           str(left->name->text) == "Symbol" && str(left->expression->text) == "globalThis" &&
           getResolvedSymbol(left->expression) == globalThisSymbol;
}

}  // namespace tsc
}  // namespace internal
}  // namespace script
