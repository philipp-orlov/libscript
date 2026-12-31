// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// "x.y", "x[y]" and "A.B": the property that is meant, whether it may be used there, and what to say when there is none.
#include "expressions.hpp"

#include "script/internal/tsc/loader.hpp"

#include <algorithm>

namespace script {
namespace internal {
namespace tsc {

using namespace exprs;

// ------------------------------------------------------------------ null, undefined, unknown and void ---

namespace {

constexpr std::size_t kMaxNameInMessage = 100;

/// The text of an entity name that is short enough for a message; "" for any other expression.
std::string nameForMessage(const Node* node)
{
    std::string text = isEntityNameExpression(node) ? entityNameToString(node) : std::string();
    return text.size() < kMaxNameInMessage ? text : std::string();
}

void reportObjectPossiblyNullOrUndefinedError(Checker& c, Node* node, std::uint32_t facts)
{
    const std::string nodeText = nameForMessage(node);
    if (node->kind == Kind::NullKeyword || (isIdentifier(node) && nodeText == "undefined")) {
        c.error(node, Diagnostics::The_value_0_cannot_be_used_here,
                {node->kind == Kind::NullKeyword ? "null" : "undefined"});
        return;
    }
    const bool isUndefined = (facts & TypeFacts::IsUndefined) != 0;
    const bool isNull = (facts & TypeFacts::IsNull) != 0;
    if (!nodeText.empty())
        c.error(node,
                isUndefined
                    ? (isNull ? Diagnostics::_0_is_possibly_null_or_undefined : Diagnostics::_0_is_possibly_undefined)
                    : Diagnostics::_0_is_possibly_null,
                {nodeText});
    else
        c.error(node, isUndefined ? (isNull ? Diagnostics::Object_is_possibly_null_or_undefined
                                            : Diagnostics::Object_is_possibly_undefined)
                                  : Diagnostics::Object_is_possibly_null);
}

}  // namespace

Type* Checker::checkNonNullExpression(Node* node)
{
    return checkNonNullType(checkExpression(node), node);
}

Type* Checker::checkNonNullType(Type* type, Node* node)
{
    if (strictNullChecks && (type->flags & TypeFlags::Unknown)) {
        const std::string nodeText = nameForMessage(node);
        if (!nodeText.empty())
            error(node, Diagnostics::_0_is_of_type_unknown, {nodeText});
        else
            error(node, Diagnostics::Object_is_of_type_unknown);
        return errorType;
    }
    const std::uint32_t facts = getTypeFacts(type, TypeFacts::IsUndefinedOrNull);
    if (!facts)
        return type;
    reportObjectPossiblyNullOrUndefinedError(*this, node, facts);
    Type* nonNullable = getNonNullableType(type);
    return nonNullable->flags & (TypeFlags::Nullable | TypeFlags::Never) ? errorType : nonNullable;
}

Type* Checker::checkNonNullNonVoidType(Type* type, Node* node)
{
    Type* nonNullType = checkNonNullType(type, node);
    if (nonNullType->flags & TypeFlags::Void) {
        const std::string nodeText = nameForMessage(node);
        if (isIdentifier(node) && nodeText == "undefined")
            error(node, Diagnostics::The_value_0_cannot_be_used_here, {nodeText});
        else if (!nodeText.empty())
            error(node, Diagnostics::_0_is_possibly_undefined, {nodeText});
        else
            error(node, Diagnostics::Object_is_possibly_undefined);
    }
    return nonNullType;
}

// ------------------------------------------------------------------ x.y ---

namespace {

bool isConstEnumObjectType(const Type* type)
{
    return (type->objectFlags & ObjectFlags::Anonymous) && type->symbol &&
           (type->symbol->flags & SymbolFlags::ConstEnum);
}

bool isThisProperty(const Node* node)
{
    return isAccessExpression(node) && node->expression->kind == Kind::ThisKeyword;
}

bool isAutoTypedProperty(Checker& c, const Symbol* symbol)
{
    // A property without a type and an initializer: its type comes from the assignments in the constructor.
    const Node* declaration = symbol->valueDeclaration;
    return declaration && declaration->kind == Kind::PropertyDeclaration &&
           !getEffectiveTypeAnnotationNode(declaration) && !declaration->initializer &&
           c.noImplicitAny;
}

bool isThisPropertyAccessInConstructor(Checker& c, Node* node, Symbol* prop)
{
    return (c.isConstructorDeclaredProperty(prop) || (isThisProperty(node) && isAutoTypedProperty(c, prop))) &&
           getThisContainer(node, true, false) == c.getDeclaringConstructor(prop);
}

}  // namespace

Type* Checker::checkPropertyAccessExpression(Node* node, std::uint32_t checkMode, bool writeOnly)
{
    if (!(node->flags & NodeFlags::OptionalChain))
        return checkPropertyAccessExpressionOrQualifiedName(
            node, node->expression, checkNonNullExpression(node->expression), node->name, checkMode, writeOnly);
    Type* leftType = checkExpression(node->expression);
    Type* nonOptionalType = getOptionalExpressionType(leftType, node->expression);
    Type* type = checkPropertyAccessExpressionOrQualifiedName(
        node, node->expression, checkNonNullType(nonOptionalType, node->expression), node->name, checkMode);
    return propagateOptionalTypeMarker(type, node, nonOptionalType != leftType);
}

bool Checker::isMethodAccessForCall(Node* node)
{
    while (node->parent->kind == Kind::ParenthesizedExpression)
        node = node->parent;
    return isCallOrNewExpression(node->parent) && node->parent->expression == node;
}

bool Checker::isSelfTypeAccess(Node* name, Symbol* parent)
{
    return name->kind == Kind::ThisKeyword ||
           (parent && isEntityNameExpression(name) && parent == getResolvedSymbol(getFirstIdentifier(name)));
}

Type* Checker::checkPropertyAccessExpressionOrQualifiedName(Node* node, Node* left, Type* leftType, Node* right,
                                                            std::uint32_t checkMode, bool writeOnly)
{
    Symbol* parentSymbol = getNodeLinks(left).resolvedSymbol;
    const AssignmentKind assignmentKind = getAssignmentTargetKind(node);
    Type* apparentType = getApparentType(
        assignmentKind != AssignmentKind::None || isMethodAccessForCall(node) ? getWidenedType(leftType) : leftType);
    const bool isAnyLike = isTypeAny(apparentType) || apparentType == silentNeverType;
    Symbol* prop = nullptr;
    if (isPrivateIdentifier(right)) {
        if (transformsPrivateNames()) {
            if (assignmentKind != AssignmentKind::None)
                checkExternalEmitHelpers(node, EmitHelpers::ClassPrivateFieldSet);
            if (assignmentKind != AssignmentKind::Definite)
                checkExternalEmitHelpers(node, EmitHelpers::ClassPrivateFieldGet);
        }
        Symbol* lexicallyScopedSymbol = lookupSymbolForPrivateIdentifierDeclaration(right->text, right);
        if (assignmentKind != AssignmentKind::None && lexicallyScopedSymbol &&
            lexicallyScopedSymbol->valueDeclaration &&
            lexicallyScopedSymbol->valueDeclaration->kind == Kind::MethodDeclaration)
            grammarErrorOnNode(right, Diagnostics::Cannot_assign_to_private_method_0_Private_methods_are_not_writable,
                               {right->text});
        if (isAnyLike) {
            if (lexicallyScopedSymbol)
                return isErrorType(*this, apparentType) ? errorType : apparentType;
            if (!getContainingClassExcludingClassDecorators(right)) {
                grammarErrorOnNode(right, Diagnostics::Private_identifiers_are_not_allowed_outside_class_bodies);
                return anyType;
            }
        }
        prop = lexicallyScopedSymbol ? getPrivateIdentifierPropertyOfType(leftType, lexicallyScopedSymbol) : nullptr;
        if (!prop) {
            if (checkPrivateIdentifierPropertyAccess(leftType, right, lexicallyScopedSymbol))
                return errorType;
            // JavaScript that is not checked gets no error for a missing property, but this one is a syntax error.
            const Node* containingClass = getContainingClassExcludingClassDecorators(right);
            if (containingClass && isPlainJSFile(getSourceFileOfNode(containingClass), options.checkJs))
                grammarErrorOnNode(right, Diagnostics::Private_field_0_must_be_declared_in_an_enclosing_class, {right->text});
        } else if ((prop->flags & SymbolFlags::SetAccessor) && !(prop->flags & SymbolFlags::GetAccessor) &&
                   assignmentKind != AssignmentKind::Definite) {
            error(node, Diagnostics::Private_accessor_was_defined_without_a_getter);
        }
    } else {
        if (isAnyLike)
            return isErrorType(*this, apparentType) ? errorType : apparentType;
        prop = getPropertyOfType(apparentType, right->text, isConstEnumObjectType(apparentType),
                                 node->kind == Kind::QualifiedName);
    }

    Type* propType;
    if (!prop) {
        IndexInfo* indexInfo =
            !isPrivateIdentifier(right) && (assignmentKind == AssignmentKind::None || !isGenericObjectType(leftType) ||
                                            isThisTypeParameter(leftType))
                ? getApplicableIndexInfoForName(apparentType, right->text)
                : nullptr;
        if (!indexInfo || !indexInfo->type) {
            if (isJSLiteralType(leftType))
                return anyType;
            if (leftType->symbol == globalThisSymbol) {
                // "let" and "const" at the top of a script are no properties of globalThis.
                const Symbol* global =
                    globalThisSymbol->exports ? globalThisSymbol->exports->get(right->text) : nullptr;
                if (global && (global->flags & SymbolFlags::BlockScoped))
                    error(right, Diagnostics::Property_0_does_not_exist_on_type_1,
                          {right->text, typeToString(leftType)});
                else if (noImplicitAny)
                    error(right, Diagnostics::Element_implicitly_has_an_any_type_because_type_0_has_no_index_signature,
                          {typeToString(leftType)});
                return anyType;
            }
            if (!str(right->text).empty() && !checkAndReportErrorForExtendingInterface(node))
                reportNonexistentProperty(right, isThisTypeParameter(leftType) ? apparentType : leftType, false);
            return errorType;
        }
        if (indexInfo->isReadonly && (isAssignmentTarget(node) || isDeleteTarget(node)))
            error(node, Diagnostics::Index_signature_in_type_0_only_permits_reading, {typeToString(apparentType)});
        propType = indexInfo->type;
        if (noUncheckedIndexedAccess && assignmentKind != AssignmentKind::Definite)
            propType = getUnionType({propType, missingType});
        if (isTrue(options.noPropertyAccessFromIndexSignature) && node->kind == Kind::PropertyAccessExpression)
            error(right, Diagnostics::Property_0_comes_from_an_index_signature_so_it_must_be_accessed_with_0,
                  {right->text});
    } else {
        checkPropertyNotUsedBeforeDeclaration(prop, node, right);
        markPropertyAsReferenced(prop, node, isSelfTypeAccess(left, parentSymbol));
        getNodeLinks(node).resolvedSymbol = prop;
        checkPropertyAccessibility(node, left->kind == Kind::SuperKeyword, isWriteAccess(node), apparentType, prop);
        if (isAssignmentToReadonlyEntity(node, prop, assignmentKind)) {
            error(right, Diagnostics::Cannot_assign_to_0_because_it_is_a_read_only_property, {right->text});
            return errorType;
        }
        propType = isThisPropertyAccessInConstructor(*this, node, prop) ? autoType
                   : writeOnly || isWriteOnlyAccess(node)               ? getWriteTypeOfSymbol(prop)
                                                                        : getTypeOfSymbol(prop);
    }
    return getFlowTypeOfAccessExpression(node, prop, propType, right, checkMode);
}

bool Checker::isAssignmentToReadonlyEntity(Node* expr, Symbol* symbol, AssignmentKind assignmentKind)
{
    if (assignmentKind == AssignmentKind::None)
        return false;
    // A CommonJS file may assign to all that it exports itself.
    if (isAccessExpression(expr)) {
        const Node* const object = skipParentheses(expr->expression);
        const Symbol* const resolved = object->kind == Kind::Identifier ? getNodeLinks(object).resolvedSymbol : nullptr;
        if (resolved && (resolved->flags & SymbolFlags::ModuleExports))
            return false;
    }
    if (isReadonlySymbol(symbol)) {
        // The constructor of the class that declares a property may assign it.
        if ((symbol->flags & SymbolFlags::Property) && isThisProperty(expr)) {
            const Node* ctor = getControlFlowContainer(expr);
            if (!ctor || ctor->kind != Kind::Constructor)
                return true;
            if (const Node* declaration = symbol->valueDeclaration) {
                const bool isLocalPropertyDeclaration = ctor->parent == declaration->parent;
                const bool isLocalParameterProperty = ctor == declaration->parent;
                const bool isLocalThisPropertyAssignment = declaration->kind == Kind::BinaryExpression &&
                                                           symbol->parent &&
                                                           symbol->parent->valueDeclaration == ctor->parent;
                return !(isLocalPropertyDeclaration || isLocalParameterProperty || isLocalThisPropertyAssignment);
            }
        }
        return true;
    }
    // The exports of a module are read only from outside: "ns.x = 1" after "import * as ns".
    if (isAccessExpression(expr)) {
        const Node* node = skipParentheses(expr->expression);
        if (node->kind == Kind::Identifier) {
            Symbol* resolved = getNodeLinks(node).resolvedSymbol;
            if (resolved && (resolved->flags & SymbolFlags::Alias)) {
                const Node* declaration = getDeclarationOfAliasSymbol(resolved);
                return declaration && declaration->kind == Kind::NamespaceImport;
            }
        }
    }
    return false;
}

// ------------------------------------------------------------------ private names ---

Symbol* Checker::lookupSymbolForPrivateIdentifierDeclaration(Atom propName, Node* location)
{
    for (Node* containingClass = getContainingClassExcludingClassDecorators(location); containingClass;
         containingClass = getContainingClass(containingClass)) {
        Symbol* symbol = containingClass->symbol;
        Atom name = getSymbolNameForPrivateIdentifier(symbol, propName);
        Symbol* prop = symbol->members ? symbol->members->get(name) : nullptr;
        if (!prop && symbol->exports)
            prop = symbol->exports->get(name);
        if (prop)
            return prop;
    }
    return nullptr;
}

Symbol* Checker::getPrivateIdentifierPropertyOfType(Type* leftType, Symbol* lexicallyScopedIdentifier)
{
    return getPropertyOfType(leftType, lexicallyScopedIdentifier->escapedName);
}

/// A private name alone: the left side of "#x in y".
Type* Checker::checkPrivateIdentifierExpression(Node* node)
{
    checkGrammarPrivateIdentifierExpression(node);
    if (isExpressionNode(node)) {
        NodeLinks& links = getNodeLinks(node);
        if (!links.resolvedSymbol)
            links.resolvedSymbol = lookupSymbolForPrivateIdentifierDeclaration(node->text, node);
        if (links.resolvedSymbol)
            markPropertyAsReferenced(links.resolvedSymbol, nullptr, false);
    }
    return anyType;
}

/// Reports a private name that is there, but not for this place.
bool Checker::checkPrivateIdentifierPropertyAccess(Type* leftType, Node* right, Symbol* lexicallyScopedIdentifier)
{
    Symbol* propertyOnType = nullptr;
    for (Symbol* symbol : getPropertiesOfType(leftType)) {
        const Node* declaration = symbol->valueDeclaration;
        if (declaration && isNamedDeclaration(declaration) && isPrivateIdentifier(declaration->name) &&
            declaration->name->text == right->text) {
            propertyOnType = symbol;
            break;
        }
    }
    if (!propertyOnType)
        return false;
    const std::string name = declarationNameToString(right);
    const Node* typeValueDeclaration = propertyOnType->valueDeclaration;
    Node* typeClass = getContainingClass(typeValueDeclaration);
    if (lexicallyScopedIdentifier && lexicallyScopedIdentifier->valueDeclaration) {
        const Node* lexicalValueDeclaration = lexicallyScopedIdentifier->valueDeclaration;
        if (isNodeDescendantOf(getContainingClass(lexicalValueDeclaration), typeClass)) {
            Diagnostic* diagnostic = error(
                right,
                Diagnostics::
                    The_property_0_cannot_be_accessed_on_type_1_within_this_class_because_it_is_shadowed_by_another_private_identifier_with_the_same_spelling,
                {name, typeToString(leftType)});
            addRelatedInfo(diagnostic, createDiagnosticForNode(
                                           lexicalValueDeclaration,
                                           Diagnostics::The_shadowing_declaration_of_0_is_defined_here, {name}));
            addRelatedInfo(
                diagnostic,
                createDiagnosticForNode(
                    typeValueDeclaration,
                    Diagnostics::The_declaration_of_0_that_you_probably_intended_to_use_is_defined_here, {name}));
            return true;
        }
    }
    error(right, Diagnostics::Property_0_is_not_accessible_outside_class_1_because_it_has_a_private_identifier,
          {name, symbolToString(typeClass->symbol)});
    return true;
}

// ------------------------------------------------------------------ use before the value is there ---

bool Checker::isPropertyDeclaredInAncestorClass(Symbol* prop)
{
    if (!prop->parent || !(prop->parent->flags & SymbolFlags::Class))
        return false;
    InterfaceType* classType = getDeclaredTypeOfClassOrInterface(prop->parent);
    for (;;) {
        // A class has one base type at the most.
        const TypeVec& baseTypes = getBaseTypes(classType);
        if (baseTypes.empty())
            return false;
        Type* superClass = baseTypes[0];
        const Symbol* superProperty = getPropertyOfType(superClass, prop->escapedName);
        if (superProperty && superProperty->valueDeclaration)
            return true;
        if (!superClass->symbol || !(superClass->symbol->flags & SymbolFlags::Class))
            return false;
        classType = getDeclaredTypeOfClassOrInterface(superClass->symbol);
    }
}

void Checker::checkPropertyNotUsedBeforeDeclaration(Symbol* prop, Node* node, Node* right)
{
    Node* valueDeclaration = prop->valueDeclaration;
    if (!valueDeclaration || getSourceFileOfNode(node)->isDeclarationFile)
        return;
    const bool isOptionalProperty = valueDeclaration->kind == Kind::PropertyDeclaration &&
                                    !hasAccessorModifier(valueDeclaration) && valueDeclaration->token &&
                                    valueDeclaration->token->kind == Kind::QuestionToken;
    Diagnostic* diagnostic = nullptr;
    if (isInPropertyInitializerOrClassStaticBlock(node, false) && !isOptionalProperty &&
        !(isAccessExpression(node) && isAccessExpression(node->expression)) &&
        !isBlockScopedNameDeclaredBeforeUse(valueDeclaration, right) &&
        !(valueDeclaration->kind == Kind::MethodDeclaration &&
          (getCombinedModifierFlags(valueDeclaration) & ModifierFlags::Static)) &&
        (getUseDefineForClassFields(options) || !isPropertyDeclaredInAncestorClass(prop)))
        diagnostic = error(right, Diagnostics::Property_0_is_used_before_its_initialization, {right->text});
    else if (valueDeclaration->kind == Kind::ClassDeclaration && node->parent->kind != Kind::TypeReference &&
             !(valueDeclaration->flags & NodeFlags::Ambient) &&
             !isBlockScopedNameDeclaredBeforeUse(valueDeclaration, right))
        diagnostic = error(right, Diagnostics::Class_0_used_before_its_declaration, {right->text});
    if (diagnostic)
        addRelatedInfo(diagnostic,
                       createDiagnosticForNode(valueDeclaration, Diagnostics::_0_is_declared_here, {right->text}));
}

void Checker::markPropertyAsReferenced(Symbol* prop, Node* nodeForCheckWriteOnly, bool isSelfTypeAccess)
{
    const Node* valueDeclaration = prop && (prop->flags & SymbolFlags::ClassMember) ? prop->valueDeclaration : nullptr;
    if (!valueDeclaration)
        return;
    const bool hasPrivateIdentifier =
        isNamedDeclaration(valueDeclaration) && isPrivateIdentifier(valueDeclaration->name);
    if (!hasEffectiveModifier(valueDeclaration, ModifierFlags::Private) && !hasPrivateIdentifier)
        return;
    if (nodeForCheckWriteOnly && isWriteOnlyAccess(nodeForCheckWriteOnly) && !(prop->flags & SymbolFlags::SetAccessor))
        return;
    if (isSelfTypeAccess) {
        // A method that only calls itself is not used.
        const Node* containingMethod =
            findAncestor(nodeForCheckWriteOnly, [](Node* n) { return isFunctionLikeDeclaration(n); });
        if (containingMethod && containingMethod->symbol == prop)
            return;
    }
    Symbol* target = prop->checkFlags & CheckFlags::Instantiated ? getSymbolLinks(prop).target : prop;
    markSymbolReferenced(target, SymbolFlags::All);
}

// ------------------------------------------------------------------ private, protected, abstract ---

namespace {

/// The first property that "test" is true for: of a union or an intersection, those of its members.
bool forEachPropertyPart(Checker& c, Symbol* prop, FunctionRef<bool(Symbol*)> test)
{
    if (!(prop->checkFlags & CheckFlags::Synthetic))
        return test(prop);
    for (Type* t : static_cast<UnionOrIntersectionType*>(c.getSymbolLinks(prop).property.read().containingType)->types) {
        Symbol* p = c.getPropertyOfType(t, prop->escapedName);
        if (p && forEachPropertyPart(c, p, test))
            return true;
    }
    return false;
}

Type* getDeclaringClass(Checker& c, Symbol* prop)
{
    return prop->parent && (prop->parent->flags & SymbolFlags::Class)
               ? c.getDeclaredTypeOfSymbol(c.getParentOfSymbol(prop))
               : nullptr;
}

bool symbolHasNonMethodDeclaration(Checker& c, Symbol* symbol)
{
    return forEachPropertyPart(c, symbol, [](Symbol* p) { return !(p->flags & SymbolFlags::Method); });
}

bool isClassInstanceProperty(const Node* node)
{
    // "this.x = 1" in the constructor of a class in a JavaScript file declares one too.
    if (isInJSFile(node) && node->kind == Kind::BinaryExpression)
        return getAssignmentDeclarationKind(node) == AssignmentDeclarationKind::ThisProperty;
    return node->parent && isClassLike(node->parent) && node->kind == Kind::PropertyDeclaration &&
           !hasAccessorModifier(node);
}

bool isNodeUsedDuringClassInitialization(const Node* node)
{
    for (const Node* n = node; n; n = n->parent) {
        if ((n->kind == Kind::Constructor && nodeIsPresent(n->body)) || n->kind == Kind::PropertyDeclaration)
            return true;
        if (isClassLike(n) || isFunctionLikeDeclaration(n))
            return false;
    }
    return false;
}

/// "{ x } = this" and "const { x } = this".
bool isPartOfPatternForThis(const Node* node)
{
    const Node* parent = node->parent;
    if (node->kind == Kind::ShorthandPropertyAssignment || node->kind == Kind::PropertyAssignment) {
        const Node* assignment = parent->parent;
        return assignment->kind == Kind::BinaryExpression && assignment->token->kind == Kind::EqualsToken &&
               assignment->initializer->kind == Kind::ThisKeyword;
    }
    return parent && parent->kind == Kind::ObjectBindingPattern && parent->parent->kind == Kind::VariableDeclaration &&
           parent->parent->initializer && parent->parent->initializer->kind == Kind::ThisKeyword;
}

}  // namespace

bool Checker::isClassDerivedFromDeclaringClasses(Type* checkClass, Symbol* prop, bool writing)
{
    return !forEachPropertyPart(*this, prop, [&](Symbol* p) {
        return (getDeclarationModifierFlagsFromSymbol(p, writing) & ModifierFlags::Protected) &&
               !hasBaseType(checkClass, getDeclaringClass(*this, p));
    });
}

/// The class that the declared or contextual "this" of the function around a node is an instance of.
Type* Checker::getEnclosingClassFromThisParameter(Node* node)
{
    Node* thisContainer = getThisContainer(node, false, false);
    if (!thisContainer || !isFunctionLike(thisContainer))
        return nullptr;
    const Node* thisParameter = getThisParameter(thisContainer);
    Type* thisType = thisParameter && thisParameter->type ? getTypeFromTypeNode(thisParameter->type) : nullptr;
    if (!thisType)
        thisType = getContextualThisParameterType(thisContainer);
    else if (thisType->flags & TypeFlags::TypeParameter)
        thisType = getConstraintOfTypeParameter(thisType);
    if (!thisType || !(thisType->objectFlags & (ObjectFlags::ClassOrInterface | ObjectFlags::Reference)))
        return nullptr;
    return thisType->objectFlags & ObjectFlags::Reference ? getTargetOfReference(thisType) : thisType;
}

bool Checker::checkPropertyAccessibility(Node* node, bool isSuper, bool writing, Type* type, Symbol* prop,
                                         bool reportError)
{
    Node* errorNode = nullptr;
    if (reportError)
        errorNode = node->kind == Kind::ImportType                           ? node
                    : node->kind == Kind::BindingElement && node->expression ? node->expression
                                                                             : node->name;
    return checkPropertyAccessibilityAtLocation(node, isSuper, writing, type, prop, errorNode);
}

bool Checker::checkPropertyAccessibilityAtLocation(Node* location, bool isSuper, bool writing, Type* containingType,
                                                   Symbol* prop, Node* errorNode)
{
    const std::uint32_t flags = getDeclarationModifierFlagsFromSymbol(prop, writing);
    const auto declaringClassName = [&] {
        Type* declaringClass = getDeclaringClass(*this, prop);
        return typeToString(declaringClass ? declaringClass : containingType);
    };
    if (isSuper) {
        if (flags & ModifierFlags::Abstract) {
            if (errorNode)
                error(errorNode, Diagnostics::Abstract_method_0_in_class_1_cannot_be_accessed_via_super_expression,
                      {symbolToString(prop), declaringClassName()});
            return false;
        }
        // A field is on the instance and not on the prototype that "super" stands for.
        if (!(flags & ModifierFlags::Static) &&
            std::any_of(prop->declarations.begin(), prop->declarations.end(), isClassInstanceProperty)) {
            if (errorNode)
                error(errorNode,
                      Diagnostics::
                          Class_field_0_defined_by_the_parent_class_is_not_accessible_in_the_child_class_via_super,
                      {symbolToString(prop)});
            return false;
        }
    }

    // While the constructor of the abstract class runs, the property has no value yet.
    if ((flags & ModifierFlags::Abstract) && symbolHasNonMethodDeclaration(*this, prop) &&
        (isThisProperty(location) || isPartOfPatternForThis(location))) {
        const Node* declaringClassDeclaration = getClassLikeDeclarationOfSymbol(getParentOfSymbol(prop));
        if (declaringClassDeclaration && isNodeUsedDuringClassInitialization(location)) {
            if (errorNode)
                error(
                    errorNode, Diagnostics::Abstract_property_0_in_class_1_cannot_be_accessed_in_the_constructor,
                    {symbolToString(prop), symbolToString(declaringClassDeclaration->symbol)});
            return false;
        }
    }

    if (!(flags & ModifierFlags::NonPublicAccessibilityModifier))
        return true;

    if (flags & ModifierFlags::Private) {
        const Node* declaringClassDeclaration = getClassLikeDeclarationOfSymbol(getParentOfSymbol(prop));
        for (const Node* cls = getContainingClass(location); cls; cls = getContainingClass(cls))
            if (cls == declaringClassDeclaration)
                return true;
        if (errorNode)
            error(errorNode, Diagnostics::Property_0_is_private_and_only_accessible_within_class_1,
                  {symbolToString(prop), declaringClassName()});
        return false;
    }

    // It is protected. Through "super" all of the base class's protected members can be used.
    if (isSuper)
        return true;

    // The innermost class around the use that is, or derives from, the class that declares the property.
    Type* enclosingClass = nullptr;
    for (const Node* cls = getContainingClass(location); cls && !enclosingClass; cls = getContainingClass(cls)) {
        Type* candidate = getDeclaredTypeOfSymbol(getSymbolOfDeclaration(cls));
        if (isClassDerivedFromDeclaringClasses(candidate, prop, writing))
            enclosingClass = candidate;
    }
    if (!enclosingClass) {
        // A function outside with "this: C" may use the protected members of C, but not the static ones.
        enclosingClass = getEnclosingClassFromThisParameter(location);
        if (enclosingClass && !isClassDerivedFromDeclaringClasses(enclosingClass, prop, writing))
            enclosingClass = nullptr;
        if ((flags & ModifierFlags::Static) || !enclosingClass) {
            if (errorNode)
                error(errorNode,
                      Diagnostics::Property_0_is_protected_and_only_accessible_within_class_1_and_its_subclasses,
                      {symbolToString(prop), declaringClassName()});
            return false;
        }
    }
    if (flags & ModifierFlags::Static)
        return true;
    if (containingType->flags & TypeFlags::TypeParameter)
        containingType = static_cast<TypeParameter*>(containingType)->isThisType
                             ? getConstraintOfTypeParameter(containingType)
                             : getBaseConstraintOfType(containingType);
    if (!containingType || !hasBaseType(containingType, enclosingClass)) {
        if (errorNode)
            error(
                errorNode,
                Diagnostics::
                    Property_0_is_protected_and_only_accessible_through_an_instance_of_class_1_This_is_an_instance_of_class_2,
                {symbolToString(prop), typeToString(enclosingClass),
                 containingType ? typeToString(containingType) : std::string()});
        return false;
    }
    return true;
}

bool Checker::isPropertyAccessible(Node* node, bool isSuper, bool isWrite, Type* containingType, Symbol* property)
{
    if (isTypeAny(containingType))
        return true;
    if (property->valueDeclaration && isPrivateIdentifierClassElementDeclaration(property->valueDeclaration))
        return !isOptionalChain(node) && isNodeDescendantOf(node, getContainingClass(property->valueDeclaration));
    return checkPropertyAccessibilityAtLocation(node, isSuper, isWrite, containingType, property);
}

// ------------------------------------------------------------------ x[y] ---

bool Checker::isForInVariableForNumericPropertyNames(Node* expr)
{
    // "for (const i in array) array[i]": i is a string, and yet the elements are meant.
    Node* e = skipParentheses(expr);
    if (e->kind != Kind::Identifier)
        return false;
    const Symbol* symbol = getResolvedSymbol(e);
    if (!(symbol->flags & SymbolFlags::Variable))
        return false;
    const Node* child = expr;
    for (Node* node = expr->parent; node; child = node, node = node->parent) {
        if (node->kind != Kind::ForInStatement || child != node->body)
            continue;
        Node* initializer = node->initializer;
        const Symbol* variable = nullptr;
        if (initializer->kind == Kind::VariableDeclarationList) {
            if (!initializer->list.empty() && !isBindingPattern(initializer->list[0]->name))
                variable = getSymbolOfDeclaration(initializer->list[0]);
        } else if (initializer->kind == Kind::Identifier) {
            variable = getResolvedSymbol(initializer);
        }
        if (variable != symbol)
            continue;
        Type* type = getTypeOfExpression(node->expression);
        if (getIndexInfosOfType(type).size() == 1 && getIndexInfoOfType(type, numberType))
            return true;
    }
    return false;
}

Type* Checker::checkIndexedAccess(Node* node, std::uint32_t checkMode)
{
    if (!(node->flags & NodeFlags::OptionalChain))
        return checkElementAccessExpression(node, checkNonNullExpression(node->expression), checkMode);
    Type* exprType = checkExpression(node->expression);
    Type* nonOptionalType = getOptionalExpressionType(exprType, node->expression);
    return propagateOptionalTypeMarker(
        checkElementAccessExpression(node, checkNonNullType(nonOptionalType, node->expression), checkMode), node,
        nonOptionalType != exprType);
}

Type* Checker::checkElementAccessExpression(Node* node, Type* exprType, std::uint32_t checkMode)
{
    const AssignmentKind assignmentKind = getAssignmentTargetKind(node);
    Type* objectType =
        assignmentKind != AssignmentKind::None || isMethodAccessForCall(node) ? getWidenedType(exprType) : exprType;
    Node* indexExpression = node->initializer;
    Type* indexType = checkExpression(indexExpression);
    if (isErrorType(*this, objectType) || objectType == silentNeverType)
        return objectType;
    if (isConstEnumObjectType(objectType) && !isStringLiteralLike(indexExpression)) {
        error(indexExpression, Diagnostics::A_const_enum_member_can_only_be_accessed_using_a_string_literal);
        return errorType;
    }
    Type* effectiveIndexType = isForInVariableForNumericPropertyNames(indexExpression) ? numberType : indexType;
    std::uint32_t accessFlags = AccessFlags::ExpressionPosition;
    if (assignmentKind != AssignmentKind::None) {
        // "T[K]" is written through the constraint only where that is "this".
        accessFlags =
            AccessFlags::Writing |
            (isGenericObjectType(objectType) && !isThisTypeParameter(objectType) ? AccessFlags::NoIndexSignatures : 0u);
        if (assignmentKind == AssignmentKind::Compound)
            accessFlags |= AccessFlags::ExpressionPosition;
    }
    Type* indexedAccessType = getIndexedAccessTypeOrUndefined(objectType, effectiveIndexType, accessFlags, node);
    if (!indexedAccessType)
        indexedAccessType = errorType;
    return checkIndexedAccessIndexType(getFlowTypeOfAccessExpression(node, getNodeLinks(node).resolvedSymbol,
                                                                     indexedAccessType, indexExpression, checkMode),
                                       node);
}

Type* Checker::checkIndexedAccessIndexType(Type* type, Node* accessNode)
{
    if (!(type->flags & TypeFlags::IndexedAccess))
        return type;
    // Whether the index is one of the keys, index signatures included.
    Type* objectType = static_cast<IndexedAccessType*>(type)->objectType;
    Type* indexType = static_cast<IndexedAccessType*>(type)->indexType;
    Type* objectIndexType =
        isGenericMappedType(objectType) &&
                getMappedTypeNameTypeKind(static_cast<MappedType*>(objectType)) == MappedTypeNameTypeKind::Remapping
            ? getIndexTypeForMappedType(static_cast<MappedType*>(objectType), IndexFlags::None)
            : getIndexType(objectType, IndexFlags::None);
    const bool hasNumberIndexInfo = getIndexInfoOfType(objectType, numberType) != nullptr;
    if (everyType(indexType, [&](Type* t) {
            return isTypeAssignableTo(t, objectIndexType) ||
                   (hasNumberIndexInfo && isApplicableIndexType(t, numberType));
        })) {
        if (accessNode->kind == Kind::ElementAccessExpression && isAssignmentTarget(accessNode) &&
            (objectType->objectFlags & ObjectFlags::Mapped) &&
            (getMappedTypeModifiers(static_cast<MappedType*>(objectType)) & MappedTypeModifiers::IncludeReadonly))
            error(accessNode, Diagnostics::Index_signature_in_type_0_only_permits_reading, {typeToString(objectType)});
        return type;
    }
    if (isGenericObjectType(objectType)) {
        Atom propertyName = isTypeUsableAsPropertyName(indexType) ? getPropertyNameFromType(indexType)
                            : isPropertyName(accessNode)          ? getPropertyNameForPropertyNameNode(accessNode)
                                                                  : nullptr;
        Symbol* propertySymbol = nullptr;
        if (propertyName)
            forEachType(getApparentType(objectType), [&](Type* t) {
                if (!propertySymbol)
                    propertySymbol = getPropertyOfType(t, propertyName);
            });
        if (propertySymbol &&
            (getDeclarationModifierFlagsFromSymbol(propertySymbol) & ModifierFlags::NonPublicAccessibilityModifier)) {
            error(accessNode, Diagnostics::Private_or_protected_member_0_cannot_be_accessed_on_a_type_parameter,
                  {propertyName});
            return errorType;
        }
    }
    error(accessNode, Diagnostics::Type_0_cannot_be_used_to_index_type_1,
          {typeToString(indexType), typeToString(objectType)});
    return errorType;
}

// ------------------------------------------------------------------ what is not there ---

namespace {

bool typeHasStaticProperty(Checker& c, Atom propName, const Type* containingType)
{
    const Symbol* prop =
        containingType->symbol ? c.getPropertyOfType(c.getTypeOfSymbol(containingType->symbol), propName) : nullptr;
    return prop && prop->valueDeclaration && isStatic(prop->valueDeclaration);
}

/// EventTarget, Node, Element, HTMLElement, HTMLDivElement...
bool isNameOfDomElement(std::string_view name)
{
    if (name == "EventTarget" || name == "Node" || name == "Element")
        return true;
    constexpr std::string_view kEnd = "Element";
    if (name.size() < 4 + kEnd.size() || name.substr(0, 4) != "HTML" || name.substr(name.size() - kEnd.size()) != kEnd)
        return false;
    return std::all_of(name.begin(), name.end(),
                       [](char ch) { return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z'); });
}

/// Packages declare "interface HTMLElement {}" for programs without the DOM: such a type is empty on purpose.
bool containerSeemsToBeEmptyDomElement(Checker& c, Type* containingType)
{
    if (!c.options.hasLib)
        return false;
    for (const std::string& lib : c.options.lib)
        if (lib == "dom" || lib == "lib.dom.d.ts")
            return false;
    return c.everyContainedType(containingType, [](Type* t) {
        return t->symbol && isNameOfDomElement(str(t->symbol->escapedName));
    }) && c.isEmptyObjectType(containingType);
}

/// The members of the global types that came after ES5, with the library that has them first. An entry without members says
/// from when the type itself is there. The first entry of a type is the oldest.
struct LibFeatures
{
    const char* type;
    const char* lib;
    const char* members;  ///< separated by blanks
};
constexpr LibFeatures kLibFeatures[] = {
    {"Map", "es2015", "entries keys values"},
    {"Map", "es2026", "getOrInsert getOrInsertComputed"},
    {"MapConstructor", "es2024", "groupBy"},
    {"WeakMap", "es2015", ""},
    {"WeakMap", "es2026", "getOrInsert getOrInsertComputed"},
    {"Set", "es2015", "entries keys values"},
    {"Set", "es2025", "union intersection difference symmetricDifference isSubsetOf isSupersetOf isDisjointFrom"},
    {"WeakSet", "es2015", ""},
    {"Iterator", "es2015", ""},
    {"AsyncIterator", "es2015", ""},
    {"IteratorConstructor", "es2026", "concat"},
    {"Array", "es2015", "find findIndex fill copyWithin entries keys values"},
    {"Array", "es2016", "includes"},
    {"Array", "es2019", "flatMap flat"},
    {"Array", "es2022", "at"},
    {"Array", "es2023", "findLast findLastIndex toReversed toSorted toSpliced with"},
    {"ArrayConstructor", "es2015", "from of"},
    {"ArrayConstructor", "es2026", "fromAsync"},
    {"Math", "es2015",
     "clz32 imul sign log10 log2 log1p expm1 cosh sinh tanh acosh asinh atanh hypot trunc fround cbrt"},
    {"Math", "es2025", "f16round"},
    {"Math", "es2026", "sumPrecise"},
    {"NumberConstructor", "es2015", "isFinite isInteger isNaN isSafeInteger parseFloat parseInt"},
    {"ObjectConstructor", "es2015", "assign getOwnPropertySymbols keys is setPrototypeOf"},
    {"ObjectConstructor", "es2017", "values entries getOwnPropertyDescriptors"},
    {"ObjectConstructor", "es2019", "fromEntries"},
    {"ObjectConstructor", "es2022", "hasOwn"},
    {"ObjectConstructor", "es2024", "groupBy"},
    {"RegExp", "es2015", "flags sticky unicode"},
    {"RegExp", "es2018", "dotAll"},
    {"RegExp", "es2024", "unicodeSets"},
    {"RegExpConstructor", "es2025", "escape"},
    {"RegExpMatchArray", "es2018", "groups"},
    {"RegExpExecArray", "es2018", "groups"},
    {"String", "es2015",
     "codePointAt includes endsWith normalize repeat startsWith anchor big blink bold fixed fontcolor fontsize italics "
     "link small strike sub sup"},
    {"String", "es2017", "padStart padEnd"},
    {"String", "es2019", "trimEnd trimStart trimLeft trimRight"},
    {"String", "es2020", "matchAll"},
    {"String", "es2021", "replaceAll"},
    {"String", "es2022", "at"},
    {"String", "es2024", "isWellFormed toWellFormed"},
    {"StringConstructor", "es2015", "fromCodePoint raw"},
    {"Symbol", "es2015", "for keyFor"},
    {"Symbol", "es2019", "description"},
    {"SymbolConstructor", "es2020", "matchAll"},
    {"SymbolConstructor", "esnext", "metadata dispose asyncDispose"},
    {"Promise", "es2015", ""},
    {"Promise", "es2018", "finally"},
    {"PromiseConstructor", "es2015", "all race reject resolve"},
    {"PromiseConstructor", "es2020", "allSettled"},
    {"PromiseConstructor", "es2021", "any"},
    {"PromiseConstructor", "es2024", "withResolvers"},
    {"PromiseConstructor", "es2025", "try"},
    {"Reflect", "es2015",
     "apply construct defineProperty deleteProperty get getOwnPropertyDescriptor getPrototypeOf has isExtensible "
     "ownKeys preventExtensions set setPrototypeOf"},
    {"AsyncIterable", "es2018", ""},
    {"AsyncIterableIterator", "es2018", ""},
    {"AsyncGenerator", "es2018", ""},
    {"AsyncGeneratorFunction", "es2018", ""},
    {"Date", "esnext", "toTemporalInstant"},
    {"JSON", "es2026", "rawJSON isRawJSON"},
    {"Error", "es2022", "cause"},
    {"ErrorConstructor", "es2026", "isError"},
    {"ArrayBuffer", "es2024", "maxByteLength resizable resize detached transfer transferToFixedLength"},
    {"SharedArrayBuffer", "es2017", "byteLength slice"},
    {"SharedArrayBuffer", "es2024", "growable maxByteLength grow"},
    {"Atomics", "es2017", "add and compareExchange exchange isLockFree load or store sub wait notify xor"},
    {"Atomics", "es2024", "waitAsync"},
    {"DataView", "es2020", "getBigInt64 getBigUint64 setBigInt64 setBigUint64"},
    {"DataView", "es2025", "getFloat16 setFloat16"},
    {"BigInt", "es2020", ""},
    {"BigInt64Array", "es2020", ""},
    {"BigUint64Array", "es2020", ""},
    {"Uint8Array", "es2026", "toBase64 setFromBase64 toHex setFromHex"},
    {"Uint8ArrayConstructor", "es2026", "fromBase64 fromHex"},
    {"Float16Array", "es2025", ""},
    {"Intl", "es2018", "PluralRules"},
    {"Intl", "es2020", "RelativeTimeFormat Locale DisplayNames"},
    {"Intl", "es2021", "ListFormat"},
    {"Intl", "es2022", "Segmenter"},
    {"Intl", "es2025", "DurationFormat"},
    {"DateTimeFormat", "es2017", "formatToParts"},
    {"NumberFormat", "es2018", "formatToParts"},
    {"RelativeTimeFormat", "es2020", "format formatToParts resolvedOptions"},
};
/// What every typed array has got since.
constexpr LibFeatures kTypedArrayFeatures[] = {
    {"", "es2022", "at"},
    {"", "es2023", "findLast findLastIndex toReversed toSorted toSpliced with"},
};

bool isInWords(std::string_view words, std::string_view word)
{
    while (!words.empty()) {
        const std::size_t blank = words.find(' ');
        if (words.substr(0, blank) == word)
            return true;
        words = blank == std::string_view::npos ? std::string_view() : words.substr(blank + 1);
    }
    return false;
}

bool isTypedArrayName(std::string_view name)
{
    return isInWords(
        "Int8Array Uint8Array Uint8ClampedArray Int16Array Uint16Array Int32Array Uint32Array Float32Array "
        "Float64Array BigInt64Array BigUint64Array",
        name);
}

}  // namespace

std::string Checker::getSuggestedLibForNonExistentName(std::string_view name)
{
    for (const LibFeatures& f : kLibFeatures)
        if (name == f.type)
            return f.lib;
    return isTypedArrayName(name) ? kTypedArrayFeatures[0].lib : "";
}

std::string Checker::getSuggestedLibForNonExistentProperty(std::string_view missingProperty, Type* containingType)
{
    const Symbol* container = getApparentType(containingType)->symbol;
    if (!container)
        return {};
    const std::string typeName = symbolName(container);
    if (isTypedArrayName(typeName))
        for (const LibFeatures& f : kTypedArrayFeatures)
            if (isInWords(f.members, missingProperty))
                return f.lib;
    for (const LibFeatures& f : kLibFeatures)
        if (typeName == f.type && isInWords(f.members, missingProperty))
            return f.lib;
    return {};
}

Symbol* Checker::getSuggestedSymbolForNonexistentProperty(Node* nameNode, Type* containingType)
{
    SymbolVec props = getPropertiesOfType(containingType);
    Node* parent = nameNode->parent;
    if (parent->kind == Kind::PropertyAccessExpression) {
        // Only what may be written there is worth a hint.
        const bool isSuper = parent->expression->kind == Kind::SuperKeyword;
        props.erase(std::remove_if(props.begin(), props.end(),
                                   [&](Symbol* prop) {
                                       return !isPropertyAccessible(parent, isSuper, false, containingType, prop);
                                   }),
                    props.end());
    }
    return getSpellingSuggestionForName(str(nameNode->text), props, SymbolFlags::Value);
}

Symbol* Checker::getSuggestedSymbolForNonexistentPropertyName(std::string_view name, Type* containingType)
{
    return getSpellingSuggestionForName(name, getPropertiesOfType(containingType), SymbolFlags::Value);
}

/// "isUncheckedJS" is for the suggestions in files that are not checked. This checker has none of those: such a call reports nothing.
void Checker::reportNonexistentProperty(Node* propNode, Type* containingType, bool isUncheckedJS)
{
    if (isUncheckedJS || !nonExistentPropCheckCache[propNode].insert(containingType->id).second)
        return;
    const std::string missingProperty = declarationNameToString(propNode);
    DiagnosticMessageChain* errorInfo = nullptr;
    // Of a union: the first member without the property.
    if (!isPrivateIdentifier(propNode) && (containingType->flags & TypeFlags::Union) &&
        !(containingType->flags & TypeFlags::Primitive))
        for (Type* subtype : static_cast<UnionType*>(containingType)->types)
            if (!getPropertyOfType(subtype, propNode->text) &&
                !getApplicableIndexInfoForName(subtype, propNode->text)) {
                errorInfo = chainDiagnosticMessages(errorInfo, Diagnostics::Property_0_does_not_exist_on_type_1,
                                                    {missingProperty, typeToStringLater(subtype)});
                break;
            }
    const std::string container = typeToStringLater(containingType);
    Diagnostic relatedInfo;
    bool hasRelatedInfo = false;
    Type* promisedType = nullptr;
    if (typeHasStaticProperty(*this, propNode->text, containingType)) {
        errorInfo = chainDiagnosticMessages(
            errorInfo,
            Diagnostics::Property_0_does_not_exist_on_type_1_Did_you_mean_to_access_the_static_member_2_instead,
            {missingProperty, container, container + "." + missingProperty});
    } else if ((promisedType = getPromisedTypeOfPromise(containingType)) &&
               getPropertyOfType(promisedType, propNode->text)) {
        errorInfo = chainDiagnosticMessages(errorInfo, Diagnostics::Property_0_does_not_exist_on_type_1,
                                            {missingProperty, container});
        relatedInfo = createDiagnosticForNode(propNode, Diagnostics::Did_you_forget_to_use_await);
        hasRelatedInfo = true;
    } else if (const std::string lib = getSuggestedLibForNonExistentProperty(missingProperty, containingType);
               !lib.empty()) {
        errorInfo = chainDiagnosticMessages(
            errorInfo,
            Diagnostics::
                Property_0_does_not_exist_on_type_1_Do_you_need_to_change_your_target_library_Try_changing_the_lib_compiler_option_to_2_or_later,
            {missingProperty, container, lib});
    } else if (const Symbol* suggestion = getSuggestedSymbolForNonexistentProperty(propNode, containingType)) {
        const std::string suggestedName = symbolName(suggestion);
        errorInfo = chainDiagnosticMessages(errorInfo, Diagnostics::Property_0_does_not_exist_on_type_1_Did_you_mean_2,
                                            {missingProperty, container, suggestedName});
        if (suggestion->valueDeclaration) {
            relatedInfo = createDiagnosticForNode(suggestion->valueDeclaration, Diagnostics::_0_is_declared_here,
                                                  {suggestedName});
            hasRelatedInfo = true;
        }
    } else {
        errorInfo = chainDiagnosticMessages(
            elaborateNeverIntersection(errorInfo, containingType),
            containerSeemsToBeEmptyDomElement(*this, containingType)
                ? Diagnostics::Property_0_does_not_exist_on_type_1_Try_changing_the_lib_compiler_option_to_include_dom
                : Diagnostics::Property_0_does_not_exist_on_type_1,
            {missingProperty, container});
    }
    Diagnostic* diagnostic = addDiagnostic(createDiagnosticForNodeFromMessageChain(propNode, errorInfo));
    if (hasRelatedInfo)
        addRelatedInfo(diagnostic, std::move(relatedInfo));
}

}  // namespace tsc
}  // namespace internal
}  // namespace script
