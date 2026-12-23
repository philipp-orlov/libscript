// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Classes and interfaces (what they extend, implement, override and leave uninitialized), overloads, decorators, the types
// that iteration gives, and "await". The other statements are in statements.cpp.
#include "script/internal/tsc/checker.hpp"

#include "calls.hpp"

#include <algorithm>
#include <cmath>

namespace script {
namespace internal {
namespace tsc {

namespace {

bool isErrorType(Checker& c, Type* type)
{
    return type == c.errorType || ((type->flags & TypeFlags::Any) && type->aliasSymbol);
}

bool containsUndefinedType(Checker& c, Type* type)
{
    return c.someType(type, [](Type* t) { return (t->flags & TypeFlags::Undefined) != 0; });
}

/// The symbol a property was instantiated from.
Symbol* getTargetSymbol(Checker& c, Symbol* s)
{
    return (s->checkFlags & CheckFlags::Instantiated) ? c.getSymbolLinks(s).target : s;
}

bool isPrototypeProperty(const Symbol* symbol)
{
    return (symbol->flags & SymbolFlags::Method) ||
           (symbol->checkFlags & CheckFlags::SyntheticMethod);
}

bool isReferenceToType(Checker& c, Type* type, Type* target)
{
    return type && target && (type->objectFlags & ObjectFlags::Reference) &&
           c.getTargetOfReference(type) == target && target != c.emptyGenericType;
}

Node* findConstructorDeclaration(const Node* classLike)
{
    for (Node* member : classLike->list)
        if (member->is(Kind::Constructor) && nodeIsPresent(member->body))
            return member;
    return nullptr;
}

bool isPropertyNameLiteral(const Node* name)
{
    return name->is(Kind::Identifier) || isStringLiteralLike(name) ||
           name->is(Kind::NumericLiteral);
}

Node* firstDecoratorOf(const Node* node)
{
    for (Node* modifier : node->modifiers)
        if (modifier->is(Kind::Decorator))
            return modifier;
    return nullptr;
}

/// What names the declaration in an error about it.
Node* nameOrNode(Node* node)
{
    Node* const name = getNameOfDeclaration(node);
    return name ? name : node;
}

}  // namespace

// ------------------------------------------------------------------ overloads ---

namespace {

constexpr std::uint32_t kOverloadFlags = ModifierFlags::Export | ModifierFlags::Ambient |
                                         ModifierFlags::Private | ModifierFlags::Protected |
                                         ModifierFlags::Abstract;

/// The declaration all overloads are compared with: the one with the body, unless it is somewhere else (a library file).
Node* getCanonicalOverload(const PoolVector<Node*>& overloads, Node* implementation)
{
    return implementation && implementation->parent == overloads[0]->parent ? implementation
                                                                            : overloads[0];
}

void checkFlagAgreementBetweenOverloads(Checker& c, const PoolVector<Node*>& overloads,
                                        Node* implementation)
{
    const std::uint32_t canonicalFlags = c.getEffectiveDeclarationFlags(
        getCanonicalOverload(overloads, implementation), kOverloadFlags);
    std::vector<std::pair<SourceFile*, PoolVector<Node*>>> files;
    for (Node* o : overloads) {
        SourceFile* const file = getSourceFileOfNode(o);
        const auto it = std::find_if(files.begin(), files.end(),
                                     [&](const auto& f) { return f.first == file; });
        if (it == files.end())
            files.push_back({file, {o}});
        else
            it->second.push_back(o);
    }
    for (const auto& f : files) {
        const std::uint32_t canonicalFlagsForFile = c.getEffectiveDeclarationFlags(
            getCanonicalOverload(f.second, implementation), kOverloadFlags);
        for (Node* o : f.second) {
            const std::uint32_t flags = c.getEffectiveDeclarationFlags(o, kOverloadFlags);
            const std::uint32_t deviation = flags ^ canonicalFlags,
                                deviationInFile = flags ^ canonicalFlagsForFile;
            if (deviationInFile & ModifierFlags::Export)
                c.error(getNameOfDeclaration(o),
                        Diagnostics::Overload_signatures_must_all_be_exported_or_non_exported);
            else if (deviationInFile & ModifierFlags::Ambient)
                c.error(getNameOfDeclaration(o),
                        Diagnostics::Overload_signatures_must_all_be_ambient_or_non_ambient);
            else if (deviation & (ModifierFlags::Private | ModifierFlags::Protected))
                c.error(nameOrNode(o),
                        Diagnostics::Overload_signatures_must_all_be_public_private_or_protected);
            else if (deviation & ModifierFlags::Abstract)
                c.error(getNameOfDeclaration(o),
                        Diagnostics::Overload_signatures_must_all_be_abstract_or_non_abstract);
        }
    }
}

/// True when "next" is the first thing after "node", with nothing between that could not be parsed.
bool isDirectlyAfter(const Node* node, const Node* next)
{
    return skipTrivia(getSourceFileOfNode(node)->text, node->end) == next->pos ||
           (next->flags & NodeFlags::Reparsed);
}

void reportImplementationExpectedError(Checker& c, Node* node, bool isConstructor)
{
    if (node->name && nodeIsMissing(node->name))
        return;
    bool seen = false;
    Node* subsequentNode = nullptr;
    forEachChild(node->parent, [&](Node* child) {
        if (seen) {
            subsequentNode = child;
            return true;
        }
        seen = child == node;
        return false;
    });
    if (subsequentNode && isDirectlyAfter(node, subsequentNode) &&
        subsequentNode->kind == node->kind) {
        Node* const subsequentName = subsequentNode->name;
        Node* const errorNode = subsequentName ? subsequentName : subsequentNode;
        if (node->name && subsequentName) {
            const bool sameName =
                (isPrivateIdentifier(node->name) && isPrivateIdentifier(subsequentName) &&
                 node->name->text == subsequentName->text) ||
                (node->name->is(Kind::ComputedPropertyName) &&
                 subsequentName->is(Kind::ComputedPropertyName) &&
                 c.isTypeIdenticalTo(c.checkComputedPropertyName(node->name),
                                     c.checkComputedPropertyName(subsequentName))) ||
                (isPropertyNameLiteral(node->name) && isPropertyNameLiteral(subsequentName) &&
                 node->name->text == subsequentName->text);
            if (sameName) {
                // One of them is static and the other is not; for any other reason the binder has reported the name.
                if ((node->is(Kind::MethodDeclaration) || node->is(Kind::MethodSignature)) &&
                    isStatic(node) != isStatic(subsequentNode))
                    c.error(errorNode, isStatic(node)
                                           ? Diagnostics::Function_overload_must_be_static
                                           : Diagnostics::Function_overload_must_not_be_static);
                return;
            }
        }
        if (nodeIsPresent(subsequentNode->body) && !hasSyntacticModifier(node, ModifierFlags::Abstract)) {
            c.error(errorNode, Diagnostics::Function_implementation_name_must_be_0,
                    {declarationNameToString(node->name)});
            return;
        }
    }
    c.error(
        node->name ? node->name : node,
        isConstructor ? Diagnostics::Constructor_implementation_is_missing
        : hasSyntacticModifier(node, ModifierFlags::Abstract)
            ? Diagnostics::All_declarations_of_an_abstract_method_must_be_consecutive
            : Diagnostics::
                  Function_implementation_is_missing_or_not_immediately_following_the_declaration);
}

}  // namespace

void Checker::checkFunctionOrConstructorSymbol(Symbol* symbol)
{
    std::uint32_t someNodeFlags = 0, allNodeFlags = kOverloadFlags;
    bool someHaveQuestionToken = false, allHaveQuestionToken = true, hasOverloads = false;
    Node *bodyDeclaration = nullptr, *lastSeenNonAmbientDeclaration = nullptr,
         *previousDeclaration = nullptr;
    const bool isConstructor = (symbol->flags & SymbolFlags::Constructor) != 0;
    bool duplicateFunctionDeclaration = false, multipleConstructorImplementation = false,
         hasNonAmbientClass = false;
    PoolVector<Node*> functionDeclarations;
    for (Node* node : symbol->declarations) {
        const bool inAmbientContext = isInAmbientContext(node);
        const bool inAmbientContextOrInterface =
            inAmbientContext || (node->parent && (node->parent->is(Kind::InterfaceDeclaration) ||
                                                  node->parent->is(Kind::TypeLiteral)));
        if (inAmbientContextOrInterface)
            previousDeclaration = nullptr;  // only what has a body somewhere must be consecutive
        if (isClassLike(node) && !inAmbientContext)
            hasNonAmbientClass = true;
        if (!node->is(Kind::FunctionDeclaration) && !node->is(Kind::MethodDeclaration) &&
            !node->is(Kind::MethodSignature) && !node->is(Kind::Constructor))
            continue;
        functionDeclarations.push_back(node);
        const std::uint32_t currentNodeFlags = getEffectiveDeclarationFlags(node, kOverloadFlags);
        someNodeFlags |= currentNodeFlags;
        allNodeFlags &= currentNodeFlags;
        someHaveQuestionToken = someHaveQuestionToken || hasQuestionToken(node);
        allHaveQuestionToken = allHaveQuestionToken && hasQuestionToken(node);
        const bool bodyIsPresent = nodeIsPresent(node->body);
        if (bodyIsPresent && bodyDeclaration)
            (isConstructor ? multipleConstructorImplementation : duplicateFunctionDeclaration) =
                true;
        else if (previousDeclaration && previousDeclaration->parent == node->parent &&
                 !isDirectlyAfter(previousDeclaration, node) &&
                 !(previousDeclaration->flags & NodeFlags::Reparsed))
            reportImplementationExpectedError(*this, previousDeclaration, isConstructor);
        if (!bodyIsPresent)
            hasOverloads = true;
        else if (!bodyDeclaration)
            bodyDeclaration = node;
        previousDeclaration = node;
        if (!inAmbientContextOrInterface)
            lastSeenNonAmbientDeclaration = node;
    }
    if (multipleConstructorImplementation)
        for (Node* d : functionDeclarations)
            error(d, Diagnostics::Multiple_constructor_implementations_are_not_allowed);
    if (duplicateFunctionDeclaration)
        for (Node* d : functionDeclarations)
            error(nameOrNode(d), Diagnostics::Duplicate_function_implementation);
    if (hasNonAmbientClass && !isConstructor && (symbol->flags & SymbolFlags::Function)) {
        for (Node* d : symbol->declarations) {
            if (!d->is(Kind::ClassDeclaration) && !d->is(Kind::FunctionDeclaration))
                continue;
            Diagnostic* const diagnostic =
                error(nameOrNode(d),
                      d->is(Kind::ClassDeclaration)
                          ? Diagnostics::Class_declaration_cannot_implement_overload_list_for_0
                          : Diagnostics::
                                Function_with_bodies_can_only_merge_with_classes_that_are_ambient,
                      {symbolName(symbol)});
            for (Node* cls : symbol->declarations)
                if (cls->is(Kind::ClassDeclaration))
                    addRelatedInfo(
                        diagnostic,
                        createDiagnosticForNode(
                            cls, Diagnostics::Consider_adding_a_declare_modifier_to_this_class));
        }
    }
    // An abstract method needs no body, an optional one neither.
    if (lastSeenNonAmbientDeclaration && !lastSeenNonAmbientDeclaration->body &&
        !hasSyntacticModifier(lastSeenNonAmbientDeclaration, ModifierFlags::Abstract) &&
        !hasQuestionToken(lastSeenNonAmbientDeclaration) &&
        !(lastSeenNonAmbientDeclaration->flags & NodeFlags::Reparsed))
        reportImplementationExpectedError(*this, lastSeenNonAmbientDeclaration, isConstructor);
    if (!hasOverloads)
        return;
    if (someNodeFlags != allNodeFlags)
        checkFlagAgreementBetweenOverloads(*this, symbol->declarations, bodyDeclaration);
    if (someHaveQuestionToken != allHaveQuestionToken) {
        const bool canonicalHasQuestionToken =
            hasQuestionToken(getCanonicalOverload(symbol->declarations, bodyDeclaration));
        for (Node* o : symbol->declarations)
            if (hasQuestionToken(o) != canonicalHasQuestionToken)
                error(getNameOfDeclaration(o),
                      Diagnostics::Overload_signatures_must_all_be_optional_or_required);
    }
    if (!bodyDeclaration)
        return;
    Signature* const bodySignature = getSignatureFromDeclaration(bodyDeclaration);
    for (Signature* signature : getSignaturesOfSymbol(symbol))
        if (!isImplementationCompatibleWithOverload(bodySignature, signature)) {
            addRelatedInfo(
                error(
                    signature->declaration,
                    Diagnostics::
                        This_overload_signature_is_not_compatible_with_its_implementation_signature),
                createDiagnosticForNode(
                    bodyDeclaration, Diagnostics::The_implementation_signature_is_declared_here));
            break;
        }
}

// ------------------------------------------------------------------ members ---

/// Private names are written with a WeakMap for older targets: the scopes around the class must not have that name.
void Checker::setNodeLinksForPrivateIdentifierScope(Node* node)
{
    if (!isPrivateIdentifier(node->name) ||
        (languageVersion >= ScriptTarget::ES2022 && getUseDefineForClassFields(options)))
        return;
    for (const Node* scope = getEnclosingBlockScopeContainer(node); scope;
         scope = getEnclosingBlockScopeContainer(scope))
        containsClassWithPrivateIdentifiers.insert(scope);
}

void Checker::checkPropertyDeclaration(Node* node)
{
    if (!checkGrammarModifiers(node) && !checkGrammarProperty(node))
        checkGrammarComputedPropertyName(node->name);
    checkVariableLikeDeclaration(node);
    setNodeLinksForPrivateIdentifierScope(node);
    if (node->is(Kind::PropertyDeclaration) &&
        hasSyntacticModifier(node, ModifierFlags::Abstract) && node->initializer)
        error(node,
              Diagnostics::Property_0_cannot_have_an_initializer_because_it_is_marked_abstract,
              {declarationNameToString(node->name)});
}

void Checker::checkPropertySignature(Node* node)
{
    if (isPrivateIdentifier(node->name))
        error(node, Diagnostics::Private_identifiers_are_not_allowed_outside_class_bodies);
    checkPropertyDeclaration(node);
}

void Checker::checkMethodDeclaration(Node* node)
{
    if (!checkGrammarMethod(node)) {
        checkGrammarComputedPropertyName(node->name);
        if (node->is(Kind::MethodDeclaration) && node->expression && node->name->is(Kind::Identifier) &&
            str(node->name->text) == "constructor")
            error(node->name, Diagnostics::Class_constructor_may_not_be_a_generator);
    }
    checkFunctionOrMethodDeclaration(node);
    if (node->is(Kind::MethodDeclaration) && hasSyntacticModifier(node, ModifierFlags::Abstract) &&
        node->body)
        error(node,
              Diagnostics::Method_0_cannot_have_an_implementation_because_it_is_marked_abstract,
              {declarationNameToString(node->name)});
    if (isPrivateIdentifier(node->name) && !getContainingClass(node))
        error(node, Diagnostics::Private_identifiers_are_not_allowed_outside_class_bodies);
    setNodeLinksForPrivateIdentifierScope(node);
}

namespace {

Node* findFirstSuperCall(Node* node)
{
    if (isSuperCall(node))
        return node;
    if (isFunctionLike(node))
        return nullptr;
    Node* found = nullptr;
    forEachChild(node, [&](Node* child) { return (found = findFirstSuperCall(child)) != nullptr; });
    return found;
}

bool isThisContainerOrFunctionBlock(const Node* node)
{
    switch (node->kind) {
        case Kind::ArrowFunction:
        case Kind::FunctionDeclaration:
        case Kind::FunctionExpression:
        case Kind::PropertyDeclaration: return true;
        case Kind::Block:
            return node->parent->is(Kind::Constructor) || isMethodOrAccessor(node->parent);
        default: return false;
    }
}

bool nodeImmediatelyReferencesSuperOrThis(const Node* node)
{
    if (node->is(Kind::SuperKeyword) || node->is(Kind::ThisKeyword))
        return true;
    return !isThisContainerOrFunctionBlock(node) && forEachChild(node, [](Node* child) {
        return nodeImmediatelyReferencesSuperOrThis(child);
    });
}

bool isInstancePropertyWithInitializerOrPrivateIdentifierProperty(const Node* n)
{
    return isPrivateIdentifierClassElementDeclaration(n) ||
           (n->is(Kind::PropertyDeclaration) && !isStatic(n) && n->initializer);
}

}  // namespace

void Checker::checkConstructorDeclaration(Node* node)
{
    checkSignatureDeclaration(node);
    if (!checkGrammarConstructorTypeParameters(node))
        checkGrammarConstructorTypeAnnotation(node);
    checkSourceElement(node->body);
    Symbol* const symbol = getSymbolOfDeclaration(node);
    if (getDeclarationOfKind(symbol, node->kind) == node)
        checkFunctionOrConstructorSymbol(symbol);
    if (nodeIsMissing(node->body))
        return;
    Node* const containingClassDecl = node->parent;
    if (!getClassExtendsHeritageElement(containingClassDecl))
        return;
    const bool extendsNull = classExtendsNull(containingClassDecl);
    Node* const superCall = findFirstSuperCall(node->body);
    if (!superCall) {
        if (!extendsNull)
            error(node, Diagnostics::Constructors_for_derived_classes_must_contain_a_super_call);
        return;
    }
    if (extendsNull)
        error(superCall,
              Diagnostics::A_constructor_cannot_contain_a_super_call_when_its_class_extends_null);
    // Properties that are assigned in the constructor when it is compiled are assigned right after "super()".
    bool superCallShouldBeRootLevel = false;
    if (!emitStandardClassFields) {
        for (const Node* member : containingClassDecl->list)
            superCallShouldBeRootLevel =
                superCallShouldBeRootLevel ||
                isInstancePropertyWithInitializerOrPrivateIdentifierProperty(member);
        for (const Node* parameter : node->list)
            superCallShouldBeRootLevel =
                superCallShouldBeRootLevel ||
                hasSyntacticModifier(parameter, ModifierFlags::ParameterPropertyModifier);
    }
    if (!superCallShouldBeRootLevel)
        return;
    const Node* superCallParent = walkUpParenthesizedExpressions(superCall->parent);
    if (!superCallParent->is(Kind::ExpressionStatement) || superCallParent->parent != node->body) {
        error(
            superCall,
            Diagnostics::
                A_super_call_must_be_a_root_level_statement_within_a_constructor_of_a_derived_class_that_contains_initialized_properties_parameter_properties_or_private_identifiers);
        return;
    }
    for (const Node* statement : node->body->list) {
        if (statement->is(Kind::ExpressionStatement) &&
            isSuperCall(skipOuterExpressions(statement->expression)))
            return;
        if (nodeImmediatelyReferencesSuperOrThis(statement))
            break;
    }
    error(
        node,
        Diagnostics::
            A_super_call_must_be_the_first_statement_in_the_constructor_to_refer_to_super_or_this_when_a_derived_class_contains_initialized_properties_parameter_properties_or_private_identifiers);
}

void Checker::checkAccessorDeclaration(Node* node)
{
    if (!checkGrammarFunctionLikeDeclaration(node) && !checkGrammarAccessor(node))
        checkGrammarComputedPropertyName(node->name);
    if (isClassLike(node->parent) && node->name->is(Kind::Identifier) &&
        str(node->name->text) == "constructor")
        error(node->name, Diagnostics::Class_constructor_may_not_be_an_accessor);
    checkDecorators(node);
    checkSignatureDeclaration(node);
    if (node->is(Kind::GetAccessor) && !isInAmbientContext(node) && nodeIsPresent(node->body) &&
        (node->flags & NodeFlags::HasImplicitReturn) &&
        !(node->flags & NodeFlags::HasExplicitReturn))
        error(node->name, Diagnostics::A_get_accessor_must_return_a_value);
    if (node->name->is(Kind::ComputedPropertyName))
        checkComputedPropertyName(node->name);
    if (hasBindableName(node)) {
        Symbol* const symbol = getSymbolOfDeclaration(node);
        Node* const getter = getDeclarationOfKind(symbol, Kind::GetAccessor);
        Node* const setter = getDeclarationOfKind(symbol, Kind::SetAccessor);
        if (getter && setter && !(getNodeLinks(getter).flags & NodeCheckFlags::TypeChecked)) {
            getNodeLinks(getter).flags |= NodeCheckFlags::TypeChecked;
            const std::uint32_t getterFlags = getEffectiveModifierFlags(getter),
                                setterFlags = getEffectiveModifierFlags(setter);
            if ((getterFlags & ModifierFlags::Abstract) !=
                (setterFlags & ModifierFlags::Abstract)) {
                error(getter->name, Diagnostics::Accessors_must_both_be_abstract_or_non_abstract);
                error(setter->name, Diagnostics::Accessors_must_both_be_abstract_or_non_abstract);
            }
            if (((getterFlags & ModifierFlags::Protected) &&
                 !(setterFlags & (ModifierFlags::Protected | ModifierFlags::Private))) ||
                ((getterFlags & ModifierFlags::Private) &&
                 !(setterFlags & ModifierFlags::Private))) {
                error(getter->name,
                      Diagnostics::A_get_accessor_must_be_at_least_as_accessible_as_the_setter);
                error(setter->name,
                      Diagnostics::A_get_accessor_must_be_at_least_as_accessible_as_the_setter);
            }
        }
    }
    Type* const returnType = getTypeOfAccessors(getSymbolOfDeclaration(node));
    if (node->is(Kind::GetAccessor))
        checkAllCodePathsInNonVoidFunctionReturnOrThrow(node, returnType);
    checkSourceElement(node->body);
    setNodeLinksForPrivateIdentifierScope(node);
}

// ------------------------------------------------------------------ classes ---

void Checker::checkClassDeclaration(Node* node)
{
    Node* const firstDecorator = firstDecoratorOf(node);
    if (legacyDecorators && firstDecorator)
        for (const Node* member : node->list)
            if (hasStaticModifier(member) && isPrivateIdentifierClassElementDeclaration(member)) {
                grammarErrorOnNode(
                    firstDecorator,
                    Diagnostics::
                        Class_decorators_can_t_be_used_with_static_private_identifier_Consider_removing_the_experimental_decorator);
                break;
            }
    if (!allowsBlockDeclarations(node->parent))
        grammarErrorOnNode(node, Diagnostics::_0_declarations_can_only_be_declared_inside_a_block,
                           {"class"});
    if (!node->name && !hasSyntacticModifier(node, ModifierFlags::Default))
        grammarErrorOnFirstToken(
            node, Diagnostics::A_class_declaration_without_the_default_modifier_must_have_a_name);
    checkClassLikeDeclaration(node);
    checkSourceElements(node->list);
    registerForUnusedIdentifiersCheck(node);
}

namespace {

/// The static side of a class without its constructors, for the comparison with another static side.
Type* getTypeWithoutSignatures(Checker& c, Type* type)
{
    if (type->flags & TypeFlags::Object) {
        ResolvedMembers* const resolved = c.resolveStructuredTypeMembers(type);
        if (!resolved->constructSignatures.empty() || !resolved->callSignatures.empty())
            return c.createAnonymousType(type->symbol, resolved->members, {}, {}, {});
    } else if (type->flags & TypeFlags::Intersection) {
        TypeVec types;
        for (Type* t : static_cast<IntersectionType*>(type)->types)
            types.push_back(getTypeWithoutSignatures(c, t));
        return c.getIntersectionType(types);
    }
    return type;
}

}  // namespace

void Checker::checkClassLikeDeclaration(Node* node)
{
    checkGrammarClassLikeDeclaration(node);
    checkDecorators(node);
    checkCollisionsForDeclarationName(node, node->name);
    checkTypeParameters(getEffectiveTypeParameterDeclarations(node));
    checkExportsOnMergedDeclarations(node);
    Symbol* const symbol = getSymbolOfDeclaration(node);
    InterfaceType* const type = getDeclaredTypeOfClassOrInterface(symbol);
    Type* const typeWithThis = getTypeWithThisArgument(type);
    Type* const staticType = getTypeOfSymbol(symbol);
    checkTypeParameterListsIdentical(symbol);
    checkFunctionOrConstructorSymbol(symbol);
    checkObjectTypeForDuplicateDeclarations(node, /*checkPrivateNames*/ true);
    if (!isInAmbientContext(node))
        checkClassForStaticPropertyNameConflicts(node);
    if (Node* const baseTypeNode = getClassExtendsHeritageElement(node)) {
        checkSourceElements(baseTypeNode->typeArguments());
        const TypeVec baseTypes = getBaseTypes(type);
        if (!baseTypes.empty()) {
            checkJSDocAugmentsTags(node, baseTypes[0]);
            checkBaseClass(node, type, typeWithThis, staticType, baseTypeNode, baseTypes[0]);
        }
    }
    checkMembersForOverrideModifier(node, type, typeWithThis, staticType);
    for (Node* typeRefNode : getEffectiveImplementsTypeNodes(node)) {
        if (!isEntityNameExpression(typeRefNode->expression) ||
            isOptionalChain(typeRefNode->expression))
            error(
                typeRefNode->expression,
                Diagnostics::
                    A_class_can_only_implement_an_identifier_Slashqualified_name_with_optional_type_arguments);
        checkTypeReferenceNode(typeRefNode);
        Type* const t = getReducedType(getTypeFromTypeNode(typeRefNode));
        if (isErrorType(*this, t))
            continue;
        if (!isValidBaseType(t)) {
            error(
                typeRefNode,
                Diagnostics::
                    A_class_can_only_implement_an_object_type_or_intersection_of_object_types_with_statically_known_members);
            continue;
        }
        Type* const baseWithThis = getTypeWithThisArgument(t, type->thisType);
        if (!checkTypeAssignableTo(typeWithThis, baseWithThis, nullptr))
            issueMemberSpecificError(
                node, typeWithThis, baseWithThis,
                t->symbol && (t->symbol->flags & SymbolFlags::Class)
                    ? Diagnostics::
                          Class_0_incorrectly_implements_class_1_Did_you_mean_to_extend_1_and_inherit_its_members_as_a_subclass
                    : Diagnostics::Class_0_incorrectly_implements_interface_1);
    }
    checkIndexConstraints(type, symbol);
    checkIndexConstraints(staticType, symbol, /*isStaticIndex*/ true);
    checkTypeForDuplicateIndexSignatures(node);
    checkPropertyInitialization(node);
    // "this.x = ..." in JavaScript: nobody else may ask for the type, which tells of an implicit any.
    if (isInJSFile(node))
        for (SymbolTable* const members : std::initializer_list<SymbolTable*>{symbol->members, symbol->exports})
            if (members)
                for (const auto& member : *members) {
                    const Node* const declaration = member.second->valueDeclaration;
                    if (declaration && declaration->is(Kind::BinaryExpression) && !hasDynamicName(declaration) &&
                        getAssignmentDeclarationKind(declaration) == AssignmentDeclarationKind::ThisProperty)
                        getTypeOfSymbol(member.second);
                }
}

void Checker::checkBaseClass(Node* node, InterfaceType* type, Type* typeWithThis, Type* staticType,
                             Node* baseTypeNode, Type* baseType)
{
    Type* const baseConstructorType = getBaseConstructorTypeOfClass(type);
    Type* const staticBaseType = getApparentType(baseConstructorType);
    Node* const errorNode = node->name ? node->name : node;

    const SignatureVec staticSignatures =
        getSignaturesOfType(staticBaseType, SignatureKind::Construct);
    if (Signature* const inaccessible =
            getInaccessibleConstructor(baseTypeNode, staticSignatures, ModifierFlags::Private))
        error(baseTypeNode,
              Diagnostics::Cannot_extend_a_class_0_Class_constructor_is_marked_as_private,
              {getFullyQualifiedName(getSymbolOfDeclaration(inaccessible->declaration->parent))});

    checkSourceElement(baseTypeNode->expression);
    const NodeList typeArgumentNodes = baseTypeNode->typeArguments();
    TypeVec typeArguments;
    for (Node* n : typeArgumentNodes)
        typeArguments.push_back(getTypeFromTypeNode(n));
    if (!typeArguments.empty())
        for (Signature* constructor :
             getConstructorsForTypeArguments(staticBaseType, &typeArguments))
            if (constructor->typeParameters &&
                !checkTypeArgumentConstraints(baseTypeNode, *constructor->typeParameters))
                break;
    Type* const baseWithThis = getTypeWithThisArgument(baseType, type->thisType);
    if (!checkTypeAssignableTo(typeWithThis, baseWithThis, nullptr))
        issueMemberSpecificError(node, typeWithThis, baseWithThis,
                                 Diagnostics::Class_0_incorrectly_extends_base_class_1);
    else  // the static side only when the instances fit
        checkTypeAssignableTo(
            staticType, getTypeWithoutSignatures(*this, staticBaseType), errorNode,
            &Diagnostics::Class_static_side_0_incorrectly_extends_base_class_static_side_1);
    if (baseConstructorType->flags & TypeFlags::TypeVariable) {
        if (!isMixinConstructorType(staticType)) {
            error(
                errorNode,
                Diagnostics::
                    A_mixin_class_must_have_a_constructor_with_a_single_rest_parameter_of_type_any);
        } else if (!hasSyntacticModifier(node, ModifierFlags::Abstract)) {
            const SignatureVec signatures =
                getSignaturesOfType(baseConstructorType, SignatureKind::Construct);
            if (std::any_of(signatures.begin(), signatures.end(), [](const Signature* s) {
                    return (s->flags & SignatureFlags::Abstract) != 0;
                }))
                error(
                    errorNode,
                    Diagnostics::
                        A_mixin_class_that_extends_from_a_type_variable_containing_an_abstract_construct_signature_must_also_be_declared_abstract);
        }
    } else if (!(staticBaseType->symbol && (staticBaseType->symbol->flags & SymbolFlags::Class))) {
        // A value that makes objects and is no class: all of its construct signatures must make the same.
        for (Signature* sig : getInstantiatedConstructorsForTypeArguments(
                 staticBaseType, typeArgumentNodes.present() ? &typeArguments : nullptr,
                 baseTypeNode)) {
            const bool isJSConstructor = sig->declaration && isInJSFile(sig->declaration) &&
                                         isFunctionLikeDeclaration(sig->declaration) &&
                                         !sig->declaration->is(Kind::Constructor);
            if (!isJSConstructor && !isTypeIdenticalTo(getReturnTypeOfSignature(sig), baseType)) {
                error(baseTypeNode->expression,
                      Diagnostics::Base_constructors_must_all_have_the_same_return_type);
                break;
            }
        }
    }
    checkKindsOfPropertyMemberOverrides(type, baseType);
}

/// Reports each member that does not fit, or the whole class when it is no single member.
void Checker::issueMemberSpecificError(Node* node, Type* typeWithThis, Type* baseWithThis,
                                       const Message& broadDiag)
{
    bool issuedMemberError = false;
    for (Node* member : node->list) {
        if (hasStaticModifier(member) || !member->name)
            continue;
        Symbol* const declaredProp = getSymbolOfDeclaration(member);
        if (!declaredProp)
            continue;
        Symbol* const prop = getPropertyOfType(typeWithThis, declaredProp->escapedName);
        Symbol* const baseProp = getPropertyOfType(baseWithThis, declaredProp->escapedName);
        if (!prop || !baseProp)
            continue;
        const auto rootChain = [&] {
            return chainDiagnosticMessages(
                nullptr,
                Diagnostics::
                    Property_0_in_type_1_is_not_assignable_to_the_same_property_in_base_type_2,
                {symbolToString(declaredProp), typeToString(typeWithThis),
                 typeToString(baseWithThis)});
        };
        if (!checkTypeAssignableTo(getTypeOfSymbol(prop), getTypeOfSymbol(baseProp), member->name,
                                   nullptr, rootChain))
            issuedMemberError = true;
    }
    if (!issuedMemberError)
        checkTypeAssignableTo(typeWithThis, baseWithThis, node->name ? node->name : node,
                              &broadDiag);
}

void Checker::checkClassForStaticPropertyNameConflicts(Node* node)
{
    for (const Node* member : node->list) {
        if (!member->name || !isStatic(member))
            continue;
        const std::string_view name = str(getPropertyNameForPropertyNameNode(member->name));
        const bool isOfFunction =
            name == "name" || name == "length" || name == "caller" || name == "arguments";
        // A field that is defined, not assigned, may replace the properties of a function; "prototype" cannot be replaced.
        if (name == "prototype" || (isOfFunction && !getUseDefineForClassFields(options)))
            error(
                member->name,
                Diagnostics::
                    Static_property_0_conflicts_with_built_in_property_Function_0_of_constructor_function_1,
                {name, getNameOfSymbolAsWritten(getSymbolOfDeclaration(node))});
    }
}

/// Two properties of one name in one body. The binder reports those of different kinds, and overloads are checked elsewhere.
void Checker::checkObjectTypeForDuplicateDeclarations(Node* node, bool checkPrivateNames)
{
    std::vector<std::pair<Symbol*, PoolVector<Node*>>> properties;
    std::unordered_map<Symbol*, std::size_t> indices;
    std::unordered_map<Atom, unsigned>
        privateNames;  // 1: as an instance member, 2: as a static one
    const auto add = [&](Node* declaration) {
        Symbol* const symbol = getSymbolOfDeclaration(declaration);
        const auto it = indices.emplace(symbol, properties.size());
        if (it.second)
            properties.push_back({symbol, {}});
        properties[it.first->second].second.push_back(declaration);
    };
    for (Node* member : node->list) {
        if (member->is(Kind::Constructor)) {
            for (Node* parameter : member->list)
                if (isParameterPropertyDeclaration(parameter, member) &&
                    !isBindingPattern(parameter->name))
                    add(parameter);
            continue;
        }
        if (checkPrivateNames && member->name && isPrivateIdentifier(member->name))
            privateNames[member->name->text] |= isStatic(member) ? 2 : 1;
        if ((member->is(Kind::PropertyDeclaration) || member->is(Kind::PropertySignature) ||
             isAccessor(member)) &&
            hasBindableName(member))
            add(member);
    }
    for (const auto& p : properties)
        if (p.second.size() > 1 && !std::all_of(p.second.begin(), p.second.end(),
                                                [](const Node* d) { return isAccessor(d); }))
            for (Node* declaration : p.second)
                error(declaration->name, Diagnostics::Duplicate_identifier_0,
                      {symbolToString(p.first)});
    for (const Node* member : node->list)
        if (checkPrivateNames && member->name && isPrivateIdentifier(member->name) &&
            privateNames[member->name->text] == 3)
            error(
                member->name,
                Diagnostics::
                    Duplicate_identifier_0_Static_and_instance_elements_cannot_share_the_same_private_name,
                {member->name->text});
}

/// All declarations of a class or an interface must have the same type parameters.
void Checker::checkTypeParameterListsIdentical(Symbol* symbol)
{
    if (symbol->declarations.size() == 1 || !typeParametersChecked.insert(symbol).second)
        return;
    PoolVector<Node*> declarations;
    std::vector<PoolVector<Node*>> lists;
    for (Node* d : symbol->declarations)
        if (d->is(Kind::ClassDeclaration) || d->is(Kind::InterfaceDeclaration)) {
            declarations.push_back(d);
            const NodeList typeParameters = getEffectiveTypeParameterDeclarations(d);
            lists.emplace_back(typeParameters.begin(), typeParameters.end());
        }
    if (declarations.size() <= 1 ||
        areTypeParametersIdentical(lists,
                                   getDeclaredTypeOfClassOrInterface(symbol)->localTypeParameters))
        return;
    const std::string name = symbolToString(symbol);
    for (Node* d : declarations)
        error(d->name, Diagnostics::All_declarations_of_0_must_have_identical_type_parameters,
              {name});
}

namespace {

bool isPropertyAbstractOrInterface(const Node* declaration, std::uint32_t baseDeclarationFlags)
{
    return ((baseDeclarationFlags & ModifierFlags::Abstract) &&
            (!declaration->is(Kind::PropertyDeclaration) || !declaration->initializer)) ||
           declaration->parent->is(Kind::InterfaceDeclaration);
}

std::string quotedNames(const std::vector<std::string>& names, std::size_t count)
{
    std::string result;
    for (std::size_t i = 0; i < count; ++i)
        result += (i ? ", '" : "'") + names[i] + "'";
    return result;
}

}  // namespace

/// Properties must not become methods, nor accessors properties; and what is abstract must be implemented.
void Checker::checkKindsOfPropertyMemberOverrides(InterfaceType* type, Type* baseType)
{
    std::vector<std::string> missedProperties;
    Node* const derivedClassDecl = getClassLikeDeclarationOfSymbol(type->symbol);
    for (Symbol* baseProperty : getPropertiesOfType(baseType)) {
        Symbol* const base = getTargetSymbol(*this, baseProperty);
        if (base->flags & SymbolFlags::Prototype)
            continue;
        Symbol* const baseSymbol = getPropertyOfObjectType(type, base->escapedName);
        if (!baseSymbol)
            continue;
        Symbol* const derived = getTargetSymbol(*this, baseSymbol);
        const std::uint32_t baseDeclarationFlags = getDeclarationModifierFlagsFromSymbol(base);
        if (derived == base) {
            // Inherited: an abstract one is missing, unless an interface of the class's own name declares it.
            if (!(baseDeclarationFlags & ModifierFlags::Abstract) ||
                (derivedClassDecl &&
                 hasSyntacticModifier(derivedClassDecl, ModifierFlags::Abstract)))
                continue;
            bool isElsewhere = false;
            for (Type* otherBaseType : getBaseTypes(type)) {
                Symbol* const other =
                    otherBaseType == baseType
                        ? nullptr
                        : getPropertyOfObjectType(otherBaseType, base->escapedName);
                isElsewhere = isElsewhere || (other && getTargetSymbol(*this, other) != base);
            }
            if (!isElsewhere)
                missedProperties.push_back(symbolToString(baseProperty));
            continue;
        }
        const std::uint32_t derivedDeclarationFlags =
            getDeclarationModifierFlagsFromSymbol(derived);
        if ((baseDeclarationFlags | derivedDeclarationFlags) & ModifierFlags::Private)
            continue;
        Node* const errorNode =
            derived->valueDeclaration ? nameOrNode(derived->valueDeclaration) : nullptr;
        const std::uint32_t basePropertyFlags = base->flags & SymbolFlags::PropertyOrAccessor;
        const std::uint32_t derivedPropertyFlags = derived->flags & SymbolFlags::PropertyOrAccessor;
        if (basePropertyFlags && derivedPropertyFlags) {
            checkPropertyOverride(type, baseType, base, derived, baseDeclarationFlags,
                                  derivedDeclarationFlags, errorNode);
            continue;
        }
        const Message* errorMessage;
        if (isPrototypeProperty(base)) {
            if (isPrototypeProperty(derived) || (derived->flags & SymbolFlags::Property))
                continue;
            errorMessage =
                &Diagnostics::
                    Class_0_defines_instance_member_function_1_but_extended_class_2_defines_it_as_instance_member_accessor;
        } else if (base->flags & SymbolFlags::Accessor) {
            errorMessage =
                &Diagnostics::
                    Class_0_defines_instance_member_accessor_1_but_extended_class_2_defines_it_as_instance_member_function;
        } else {
            errorMessage =
                &Diagnostics::
                    Class_0_defines_instance_member_property_1_but_extended_class_2_defines_it_as_instance_member_function;
        }
        error(errorNode, *errorMessage,
              {typeToString(baseType), symbolToString(base), typeToString(type)});
    }
    if (!missedProperties.empty())
        reportMissingAbstractMembers(derivedClassDecl, type, baseType, missedProperties);
}

/// A property or accessor that a derived class declares again as a property or accessor.
void Checker::checkPropertyOverride(InterfaceType* type, Type* baseType, Symbol* base,
                                    Symbol* derived, std::uint32_t baseDeclarationFlags,
                                    std::uint32_t derivedDeclarationFlags, Node* errorNode)
{
    const auto isAbstractOrInterface = [&](const Node* d) {
        return isPropertyAbstractOrInterface(d, baseDeclarationFlags);
    };
    const PoolVector<Node*>& declarations = base->declarations;
    // An abstract member and one of an interface say nothing about how it is stored. Of an intersection, one is enough.
    if (((base->checkFlags & CheckFlags::Synthetic)
             ? std::any_of(declarations.begin(), declarations.end(), isAbstractOrInterface)
             : std::all_of(declarations.begin(), declarations.end(), isAbstractOrInterface)) ||
        (base->checkFlags & CheckFlags::Mapped) ||
        (derived->valueDeclaration && derived->valueDeclaration->is(Kind::BinaryExpression)))
        return;
    const bool baseIsProperty =
        (base->flags & SymbolFlags::PropertyOrAccessor) == SymbolFlags::Property;
    const bool derivedIsProperty =
        (derived->flags & SymbolFlags::PropertyOrAccessor) == SymbolFlags::Property;
    if (baseIsProperty != derivedIsProperty) {
        error(
            errorNode,
            derivedIsProperty
                ? Diagnostics::
                      _0_is_defined_as_an_accessor_in_class_1_but_is_overridden_here_in_2_as_an_instance_property
                : Diagnostics::
                      _0_is_defined_as_a_property_in_class_1_but_is_overridden_here_in_2_as_an_accessor,
            {symbolToString(base), typeToString(baseType), typeToString(type)});
        return;
    }
    if (!getUseDefineForClassFields(options))
        return;
    // "x: string;" without a value defines "x" as undefined, after the base constructor has set it.
    Node* uninitialized = nullptr;
    bool isAmbient = false;
    for (Node* d : derived->declarations) {
        if (!uninitialized && d->is(Kind::PropertyDeclaration) && !d->initializer)
            uninitialized = d;
        isAmbient = isAmbient || isInAmbientContext(d);
    }
    if (!uninitialized || (derived->flags & SymbolFlags::Transient) ||
        ((baseDeclarationFlags | derivedDeclarationFlags) & ModifierFlags::Abstract) || isAmbient)
        return;
    Node* const constructor =
        findConstructorDeclaration(getClassLikeDeclarationOfSymbol(type->symbol));
    Node* const propName = uninitialized->name;
    const bool hasExclamation =
        uninitialized->token && uninitialized->token->is(Kind::ExclamationToken);
    if (hasExclamation || !constructor || !propName->is(Kind::Identifier) || !strictNullChecks ||
        !isPropertyInitializedInConstructor(propName, type, constructor))
        error(
            errorNode,
            Diagnostics::
                Property_0_will_overwrite_the_base_property_in_1_If_this_is_intentional_add_an_initializer_Otherwise_add_a_declare_modifier_or_remove_the_redundant_declaration,
            {symbolToString(base), typeToString(baseType)});
}

void Checker::reportMissingAbstractMembers(Node* classNode, Type* type, Type* baseType,
                                           const std::vector<std::string>& missedProperties)
{
    const std::string baseTypeName = typeToString(baseType), typeName = typeToString(type);
    const bool isExpressionClass = classNode && classNode->is(Kind::ClassExpression);
    const std::size_t count = missedProperties.size();
    if (count == 1) {
        if (isExpressionClass)
            error(
                classNode,
                Diagnostics::
                    Non_abstract_class_expression_does_not_implement_inherited_abstract_member_0_from_class_1,
                {missedProperties[0], baseTypeName});
        else
            error(
                classNode,
                Diagnostics::
                    Non_abstract_class_0_does_not_implement_inherited_abstract_member_1_from_class_2,
                {typeName, missedProperties[0], baseTypeName});
    } else if (count > 5) {
        const std::string names = quotedNames(missedProperties, 4);
        if (isExpressionClass)
            error(
                classNode,
                Diagnostics::
                    Non_abstract_class_expression_is_missing_implementations_for_the_following_members_of_0_Colon_1_and_2_more,
                {baseTypeName, names, count - 4});
        else
            error(
                classNode,
                Diagnostics::
                    Non_abstract_class_0_is_missing_implementations_for_the_following_members_of_1_Colon_2_and_3_more,
                {typeName, baseTypeName, names, count - 4});
    } else {
        const std::string names = quotedNames(missedProperties, count);
        if (isExpressionClass)
            error(
                classNode,
                Diagnostics::
                    Non_abstract_class_expression_is_missing_implementations_for_the_following_members_of_0_Colon_1,
                {baseTypeName, names});
        else
            error(
                classNode,
                Diagnostics::
                    Non_abstract_class_0_is_missing_implementations_for_the_following_members_of_1_Colon_2,
                {typeName, baseTypeName, names});
    }
}

/// "override", and with noImplicitOverride its absence.
void Checker::checkMembersForOverrideModifier(Node* node, InterfaceType* type, Type* typeWithThis,
                                              Type* staticType)
{
    const TypeVec baseTypes = getClassExtendsHeritageElement(node) ? getBaseTypes(type) : TypeVec();
    Type* const baseWithThis =
        baseTypes.empty() ? nullptr : getTypeWithThisArgument(baseTypes[0], type->thisType);
    Type* const baseStaticType = getBaseConstructorTypeOfClass(type);
    for (Node* member : node->list) {
        if (hasAmbientModifier(member))
            continue;
        if (member->is(Kind::Constructor))
            for (Node* param : member->list)
                if (isParameterPropertyDeclaration(param, member))
                    checkMemberForOverrideModifier(node, type, typeWithThis, staticType,
                                                   baseWithThis, baseStaticType, param, true);
        checkMemberForOverrideModifier(node, type, typeWithThis, staticType, baseWithThis,
                                       baseStaticType, member, false);
    }
}

void Checker::checkMemberForOverrideModifier(Node* node, InterfaceType* type, Type* typeWithThis,
                                             Type* staticType, Type* baseWithThis,
                                             Type* baseStaticType, Node* member,
                                             bool memberIsParameterProperty)
{
    Symbol* const symbol =
        (member->name && !isBindingPattern(member->name)) || member->is(Kind::IndexSignature)
            ? getSymbolOfDeclaration(member)
            : nullptr;
    if (!symbol)
        return;
    const bool isJs = isInJSFile(node);
    const bool hasOverride = hasOverrideModifier(member);
    if (hasOverride && isClassElement(member) && isDynamicName(member->name) &&
        !isLateBindableName(member->name)) {
        error(
            member,
            isJs
                ? Diagnostics::
                      This_member_cannot_have_a_JSDoc_comment_with_an_override_tag_because_its_name_is_dynamic
                : Diagnostics::
                      This_member_cannot_have_an_override_modifier_because_its_name_is_dynamic);
        return;
    }
    if (!baseWithThis) {
        if (hasOverride)
            error(
                member,
                isJs
                    ? Diagnostics::
                          This_member_cannot_have_a_JSDoc_comment_with_an_override_tag_because_its_containing_class_0_does_not_extend_another_class
                    : Diagnostics::
                          This_member_cannot_have_an_override_modifier_because_its_containing_class_0_does_not_extend_another_class,
                {typeToString(type)});
        return;
    }
    if (!hasOverride && !isTrue(options.noImplicitOverride))
        return;
    const bool memberIsStatic = isStatic(member);
    Type* const baseType = memberIsStatic ? baseStaticType : baseWithThis;
    Symbol* const prop =
        getPropertyOfType(memberIsStatic ? staticType : typeWithThis, symbol->escapedName);
    Symbol* const baseProp = getPropertyOfType(baseType, symbol->escapedName);
    if (!prop)
        return;
    const std::string baseClassName = typeToString(baseWithThis);
    if (!baseProp) {
        if (!hasOverride)
            return;
        if (Symbol* const suggestion = getSpellingSuggestionForName(
                symbolName(symbol), getPropertiesOfType(baseType), SymbolFlags::ClassMember))
            error(
                member,
                isJs
                    ? Diagnostics::
                          This_member_cannot_have_a_JSDoc_comment_with_an_override_tag_because_it_is_not_declared_in_the_base_class_0_Did_you_mean_1
                    : Diagnostics::
                          This_member_cannot_have_an_override_modifier_because_it_is_not_declared_in_the_base_class_0_Did_you_mean_1,
                {baseClassName, symbolToString(suggestion)});
        else
            error(
                member,
                isJs
                    ? Diagnostics::
                          This_member_cannot_have_a_JSDoc_comment_with_an_override_tag_because_it_is_not_declared_in_the_base_class_0
                    : Diagnostics::
                          This_member_cannot_have_an_override_modifier_because_it_is_not_declared_in_the_base_class_0,
                {baseClassName});
        return;
    }
    if (hasOverride || baseProp->declarations.empty() || isInAmbientContext(node))
        return;
    const bool baseHasAbstract =
        std::any_of(baseProp->declarations.begin(), baseProp->declarations.end(),
                    [](const Node* d) { return hasAbstractModifier(d); });
    if (!baseHasAbstract) {
        const Message& message =
            memberIsParameterProperty
                ? (isJs
                       ? Diagnostics::
                             This_parameter_property_must_have_a_JSDoc_comment_with_an_override_tag_because_it_overrides_a_member_in_the_base_class_0
                       : Diagnostics::
                             This_parameter_property_must_have_an_override_modifier_because_it_overrides_a_member_in_base_class_0)
                : (isJs
                       ? Diagnostics::
                             This_member_must_have_a_JSDoc_comment_with_an_override_tag_because_it_overrides_a_member_in_the_base_class_0
                       : Diagnostics::
                             This_member_must_have_an_override_modifier_because_it_overrides_a_member_in_the_base_class_0);
        error(member, message, {baseClassName});
    } else if (hasAbstractModifier(member)) {
        // What implements an abstract member needs no "override"; what declares it again does.
        error(
            member,
            Diagnostics::
                This_member_must_have_an_override_modifier_because_it_overrides_an_abstract_method_that_is_declared_in_the_base_class_0,
            {baseClassName});
    }
}

/// strictPropertyInitialization: a property needs a value when the constructor ends, or "undefined" in its type.
void Checker::checkPropertyInitialization(Node* node)
{
    if (!strictNullChecks || !strictPropertyInitialization || isInAmbientContext(node))
        return;
    Node* const constructor = findConstructorDeclaration(node);
    for (Node* member : node->list) {
        if (!member->is(Kind::PropertyDeclaration) || member->initializer || isStatic(member) ||
            hasAbstractModifier(member) ||
            (getEffectiveModifierFlags(member) & ModifierFlags::Ambient) ||
            (member->token && member->token->is(Kind::ExclamationToken)))
            continue;
        Node* const propName = member->name;
        if (!propName->is(Kind::Identifier) && !isPrivateIdentifier(propName) &&
            !propName->is(Kind::ComputedPropertyName))
            continue;
        Type* const type = getTypeOfSymbol(getSymbolOfDeclaration(member));
        if ((type->flags & TypeFlags::AnyOrUnknown) || containsUndefinedType(*this, type))
            continue;
        if (!constructor || !isPropertyInitializedInConstructor(propName, type, constructor))
            error(
                propName,
                Diagnostics::
                    Property_0_has_no_initializer_and_is_not_definitely_assigned_in_the_constructor,
                {declarationNameToString(propName)});
    }
}

/// Asks the flow analysis what "this.x" is where the constructor ends.
bool Checker::isPropertyInitializedInConstructor(Node* propName, Type* propType, Node* constructor)
{
    const auto makeNode = [&](Kind kind, Node* parent) {
        Node* const n = arena.make<Node>();
        n->kind = kind;
        n->flags = propName->flags | NodeFlags::Synthesized;
        n->pos = propName->pos;
        n->end = propName->end;
        n->parent = parent;
        return n;
    };
    const bool isComputed = propName->is(Kind::ComputedPropertyName);
    Node* const reference = makeNode(
        isComputed ? Kind::ElementAccessExpression : Kind::PropertyAccessExpression, constructor);
    reference->expression = makeNode(Kind::ThisKeyword, reference);
    if (isComputed)
        reference->initializer = propName->expression;
    else
        reference->name = propName;
    reference->flowNode = constructor->ext ? constructor->ext->returnFlowNode : nullptr;
    return !containsUndefinedType(
        *this, getFlowTypeOfReference(reference, propType, getOptionalType(propType)));
}

// ------------------------------------------------------------------ interfaces and index signatures ---

void Checker::checkInterfaceDeclaration(Node* node)
{
    if (!checkGrammarModifiers(node))
        checkGrammarInterfaceDeclaration(node);
    if (!allowsBlockDeclarations(node->parent))
        grammarErrorOnNode(node, Diagnostics::_0_declarations_can_only_be_declared_inside_a_block,
                           {"interface"});
    checkTypeParameters(node->typeParameters);
    checkTypeNameIsReserved(node->name, Diagnostics::Interface_name_cannot_be_0);
    checkExportsOnMergedDeclarations(node);
    Symbol* const symbol = getSymbolOfDeclaration(node);
    checkTypeParameterListsIdentical(symbol);
    if (getDeclarationOfKind(symbol, Kind::InterfaceDeclaration) == node) {
        InterfaceType* const type = getDeclaredTypeOfClassOrInterface(symbol);
        Type* const typeWithThis = getTypeWithThisArgument(type);
        if (checkInheritedPropertiesAreIdentical(type, node->name)) {
            const TypeVec baseTypes = getBaseTypes(type);
            for (Type* baseType : baseTypes)
                checkTypeAssignableTo(typeWithThis,
                                      getTypeWithThisArgument(baseType, type->thisType), node->name,
                                      baseType->flags & TypeFlags::TypeParameter
                                          ? &Diagnostics::Interface_0_cannot_extend_type_parameter_1
                                          : &Diagnostics::Interface_0_incorrectly_extends_interface_1);
            checkIndexConstraints(type, symbol);
        }
    }
    checkObjectTypeForDuplicateDeclarations(node, /*checkPrivateNames*/ false);
    for (Node* heritageElement : getInterfaceBaseTypeNodes(node)) {
        if (!isEntityNameExpression(heritageElement->expression) ||
            isOptionalChain(heritageElement->expression))
            error(
                heritageElement->expression,
                Diagnostics::
                    An_interface_can_only_extend_an_identifier_Slashqualified_name_with_optional_type_arguments);
        checkTypeReferenceNode(heritageElement);
    }
    checkSourceElements(node->list);
    checkTypeForDuplicateIndexSignatures(node);
    registerForUnusedIdentifiersCheck(node);
}

bool Checker::checkInheritedPropertiesAreIdentical(InterfaceType* type, Node* typeNode)
{
    const TypeVec baseTypes = getBaseTypes(type);
    if (baseTypes.size() < 2)
        return true;
    std::unordered_map<Atom, std::pair<Symbol*, Type*>> seen;
    for (Symbol* p : resolveDeclaredMembers(type)->declaredProperties)
        seen.emplace(p->escapedName, std::pair<Symbol*, Type*>(p, type));
    bool ok = true;
    for (Type* base : baseTypes) {
        for (Symbol* prop : getPropertiesOfType(getTypeWithThisArgument(base, type->thisType))) {
            const auto existing =
                seen.emplace(prop->escapedName, std::pair<Symbol*, Type*>(prop, base));
            if (existing.second)
                continue;
            const std::pair<Symbol*, Type*> first = existing.first->second;
            // A property of the interface itself is compared with each base type instead.
            if (first.second == type || isPropertyIdenticalTo(first.first, prop))
                continue;
            ok = false;
            const std::string typeName1 = typeToString(first.second),
                              typeName2 = typeToString(base);
            DiagnosticMessageChain* errorInfo = chainDiagnosticMessages(
                nullptr, Diagnostics::Named_property_0_of_types_1_and_2_are_not_identical,
                {symbolToString(prop), typeName1, typeName2});
            errorInfo = chainDiagnosticMessages(
                errorInfo, Diagnostics::Interface_0_cannot_simultaneously_extend_types_1_and_2,
                {typeToString(type), typeName1, typeName2});
            addDiagnostic(createDiagnosticForNodeFromMessageChain(typeNode, errorInfo));
        }
    }
    return ok;
}

void Checker::checkTypeForDuplicateIndexSignatures(Node* node)
{
    Symbol* const nodeSymbol = getSymbolOfDeclaration(node);
    // Of an interface with many declarations, at the first one.
    if (node->is(Kind::InterfaceDeclaration) && !nodeSymbol->declarations.empty() &&
        nodeSymbol->declarations[0] != node)
        return;
    Symbol* const indexSymbol = getIndexSymbol(nodeSymbol);
    if (!indexSymbol)
        return;
    std::vector<std::pair<Type*, PoolVector<Node*>>> signatures;
    for (Node* declaration : indexSymbol->declarations) {
        if (!declaration->is(Kind::IndexSignature) || declaration->list.size() != 1 ||
            !declaration->list[0]->type)
            continue;
        forEachType(getTypeFromTypeNode(declaration->list[0]->type), [&](Type* type) {
            if (type->flags & TypeFlags::Never)
                return;  // no types at all
            const auto it = std::find_if(signatures.begin(), signatures.end(),
                                         [&](const auto& s) { return s.first == type; });
            if (it == signatures.end())
                signatures.push_back({type, {declaration}});
            else
                it->second.push_back(declaration);
        });
    }
    for (const auto& s : signatures)
        if (s.second.size() > 1)
            for (Node* declaration : s.second)
                error(declaration, Diagnostics::Duplicate_index_signature_for_type_0,
                      {typeToString(s.first)});
}

/// Every property and index signature must fit the index signatures that apply to its name.
void Checker::checkIndexConstraints(Type* type, Symbol* symbol, bool isStaticIndex)
{
    const IndexInfoVec indexInfos = getIndexInfosOfType(type);
    if (indexInfos.empty())
        return;
    const SymbolVec properties = getPropertiesOfObjectType(type);
    for (Symbol* prop : properties)
        if (!(isStaticIndex && (prop->flags & SymbolFlags::Prototype)))
            checkIndexConstraintForProperty(
                type, prop,
                getLiteralTypeFromProperty(prop, TypeFlags::StringOrNumberLiteralOrUnique,
                                           /*includeNonPublic*/ true),
                getNonMissingTypeOfSymbol(prop));
    // Computed names that are not known have no property; those with an index signature of their own are not here either.
    if (symbol && symbol->valueDeclaration && isClassLike(symbol->valueDeclaration))
        for (Node* member : symbol->valueDeclaration->list)
            if (isStatic(member) == isStaticIndex && member->name &&
                member->name->is(Kind::ComputedPropertyName) && !hasBindableName(member)) {
                Symbol* const memberSymbol = getSymbolOfDeclaration(member);
                checkIndexConstraintForProperty(type, memberSymbol,
                                                getTypeOfExpression(member->name->expression),
                                                getNonMissingTypeOfSymbol(memberSymbol));
            }
    if (indexInfos.size() > 1)
        for (IndexInfo* info : indexInfos)
            checkIndexConstraintForIndexSignature(type, info);
}

/// The declaration of an index signature when "type" declares it itself.
Node* Checker::getLocalIndexDeclaration(Type* type, IndexInfo* info)
{
    return info->declaration &&
                   getParentOfSymbol(getSymbolOfDeclaration(info->declaration)) == type->symbol
               ? info->declaration
               : nullptr;
}

void Checker::checkIndexConstraintForProperty(Type* type, Symbol* prop, Type* propNameType,
                                              Type* propType)
{
    Node* const declaration = prop->valueDeclaration;
    Node* const name = declaration ? getNameOfDeclaration(declaration) : nullptr;
    if (name && isPrivateIdentifier(name))
        return;
    Node* const interfaceDeclaration =
        (type->objectFlags & ObjectFlags::Interface)
            ? getDeclarationOfKind(type->symbol, Kind::InterfaceDeclaration)
            : nullptr;
    Node* const propDeclaration = declaration && (declaration->is(Kind::BinaryExpression) ||
                                                  (name && name->is(Kind::ComputedPropertyName)))
                                      ? declaration
                                      : nullptr;
    Node* const localPropDeclaration =
        getParentOfSymbol(prop) == type->symbol ? declaration : nullptr;
    for (IndexInfo* info : getApplicableIndexInfos(type, propNameType)) {
        // At the property, at the index signature, or at an interface that gets the two from different base types.
        Node* errorNode =
            localPropDeclaration ? localPropDeclaration : getLocalIndexDeclaration(type, info);
        if (!errorNode && interfaceDeclaration) {
            const TypeVec baseTypes = getBaseTypes(static_cast<InterfaceType*>(type));
            if (std::none_of(baseTypes.begin(), baseTypes.end(), [&](Type* base) {
                    return getPropertyOfObjectType(base, prop->escapedName) &&
                           getIndexTypeOfType(base, info->keyType);
                }))
                errorNode = interfaceDeclaration;
        }
        if (!errorNode || isTypeAssignableTo(propType, info->type))
            continue;
        Diagnostic diagnostic = createError(
            errorNode, Diagnostics::Property_0_of_type_1_is_not_assignable_to_2_index_type_3,
            {symbolToString(prop), typeToString(propType), typeToString(info->keyType),
             typeToString(info->type)});
        if (propDeclaration && errorNode != propDeclaration)
            addRelatedInfo(&diagnostic, createDiagnosticForNode(propDeclaration,
                                                                Diagnostics::_0_is_declared_here,
                                                                {symbolToString(prop)}));
        addDiagnostic(std::move(diagnostic));
    }
}

void Checker::checkIndexConstraintForIndexSignature(Type* type, IndexInfo* checkInfo)
{
    Node* const interfaceDeclaration =
        (type->objectFlags & ObjectFlags::Interface)
            ? getDeclarationOfKind(type->symbol, Kind::InterfaceDeclaration)
            : nullptr;
    Node* const localCheckDeclaration = getLocalIndexDeclaration(type, checkInfo);
    for (IndexInfo* info : getApplicableIndexInfos(type, checkInfo->keyType)) {
        if (info == checkInfo)
            continue;
        Node* errorNode =
            localCheckDeclaration ? localCheckDeclaration : getLocalIndexDeclaration(type, info);
        if (!errorNode && interfaceDeclaration) {
            const TypeVec baseTypes = getBaseTypes(static_cast<InterfaceType*>(type));
            if (std::none_of(baseTypes.begin(), baseTypes.end(), [&](Type* base) {
                    return getIndexInfoOfType(base, checkInfo->keyType) &&
                           getIndexTypeOfType(base, info->keyType);
                }))
                errorNode = interfaceDeclaration;
        }
        if (errorNode && !isTypeAssignableTo(checkInfo->type, info->type))
            error(errorNode, Diagnostics::_0_index_type_1_is_not_assignable_to_2_index_type_3,
                  {typeToString(checkInfo->keyType), typeToString(checkInfo->type),
                   typeToString(info->keyType), typeToString(info->type)});
    }
}

// ------------------------------------------------------------------ decorators ---

namespace {

bool nodeCanBeDecorated(bool useLegacyDecorators, const Node* node)
{
    const Node* parent = node->parent;
    if (useLegacyDecorators && node->name && isPrivateIdentifier(node->name))
        return false;
    switch (node->kind) {
        case Kind::ClassDeclaration: return true;
        case Kind::ClassExpression: return !useLegacyDecorators;
        case Kind::PropertyDeclaration:
            return useLegacyDecorators ? parent->is(Kind::ClassDeclaration)
                                       : isClassLike(parent) && !hasAbstractModifier(node) &&
                                             !hasAmbientModifier(node);
        case Kind::GetAccessor:
        case Kind::SetAccessor:
        case Kind::MethodDeclaration:
            return node->body &&
                   (useLegacyDecorators ? parent->is(Kind::ClassDeclaration) : isClassLike(parent));
        case Kind::Parameter:
            return useLegacyDecorators && parent->body &&
                   (parent->is(Kind::Constructor) || parent->is(Kind::MethodDeclaration) ||
                    parent->is(Kind::SetAccessor)) &&
                   getThisParameter(parent) != node && parent->parent->is(Kind::ClassDeclaration);
        default: return false;
    }
}

Node* getEntityNameForDecoratorMetadata(Checker& c, Node* node);

/// The one name that all types of a union have, but for "null" and the like.
Node* getEntityNameForDecoratorMetadataFromTypeList(Checker& c, const PoolVector<Node*>& types)
{
    Node* commonEntityName = nullptr;
    for (Node* typeNode : types) {
        while (typeNode->is(Kind::ParenthesizedType) || typeNode->is(Kind::NamedTupleMember))
            typeNode = typeNode->type;
        const bool isNull =
            typeNode->is(Kind::LiteralType) && typeNode->expression->is(Kind::NullKeyword);
        if (typeNode->is(Kind::NeverKeyword) ||
            (!c.strictNullChecks && (isNull || typeNode->is(Kind::UndefinedKeyword))))
            continue;
        Node* const entityName = getEntityNameForDecoratorMetadata(c, typeNode);
        if (!entityName)
            return nullptr;
        if (!commonEntityName)
            commonEntityName = entityName;
        else if (!commonEntityName->is(Kind::Identifier) || !entityName->is(Kind::Identifier) ||
                 commonEntityName->text != entityName->text)
            return nullptr;
    }
    return commonEntityName;
}

/// The name that "emitDecoratorMetadata" would write for a type.
Node* getEntityNameForDecoratorMetadata(Checker& c, Node* node)
{
    if (!node)
        return nullptr;
    switch (node->kind) {
        case Kind::IntersectionType:
        case Kind::UnionType:
            return getEntityNameForDecoratorMetadataFromTypeList(
                c, PoolVector<Node*>(node->list.begin(), node->list.end()));
        case Kind::ConditionalType:
            return getEntityNameForDecoratorMetadataFromTypeList(c,
                                                                 {node->initializer, node->body});
        case Kind::ParenthesizedType:
        case Kind::NamedTupleMember: return getEntityNameForDecoratorMetadata(c, node->type);
        case Kind::TypeReference: return node->name;
        default: return nullptr;
    }
}

Node* getParameterTypeNodeForDecoratorCheck(Node* parameter)
{
    Node* const typeNode = getEffectiveTypeAnnotationNode(parameter);
    if (!parameter->token || !typeNode)
        return typeNode;
    // Of a rest parameter, the type of its elements.
    if (typeNode->is(Kind::ArrayType))
        return typeNode->type;
    return typeNode->is(Kind::TypeReference) && typeNode->typeArguments().size() == 1
               ? typeNode->typeArguments()[0]
               : nullptr;
}

}  // namespace

void Checker::checkDecorators(Node* node)
{
    if (!firstDecoratorOf(node) || !nodeCanBeDecorated(legacyDecorators, node))
        return;
    Node* const firstDecorator = firstDecoratorOf(node);
    if (legacyDecorators) {
        checkExternalEmitHelpers(firstDecorator, node->is(Kind::Parameter) ? EmitHelpers::Decorate | EmitHelpers::Param
                                                                           : EmitHelpers::Decorate);
    } else if (languageVersion < ScriptTarget::ESNext) {
        std::uint32_t helpers = EmitHelpers::ESDecorateAndRunInitializers;
        if (node->is(Kind::ClassDeclaration)) {
            if (!node->name || getFirstTransformableStaticClassElement(node))
                helpers |= EmitHelpers::SetFunctionName;
        } else if (!node->is(Kind::ClassExpression)) {
            if (isPrivateIdentifier(node->name) &&
                (isMethodOrAccessor(node) || isAutoAccessorPropertyDeclaration(node)))
                helpers |= EmitHelpers::SetFunctionName;
            if (node->name->is(Kind::ComputedPropertyName))
                helpers |= EmitHelpers::PropKey;
        }
        checkExternalEmitHelpers(firstDecorator, helpers);
    }
    if (isTrue(options.emitDecoratorMetadata)) {
        checkExternalEmitHelpers(firstDecorator, EmitHelpers::Metadata);
        checkDecoratorMetadataOfNode(node);
    }
    for (Node* modifier : node->modifiers)
        if (modifier->is(Kind::Decorator))
            checkDecorator(modifier);
}

// ------------------------------------------------- the helpers of the emit ---

/// With "importHelpers", an error when "tslib" lacks a function that the JavaScript of "location" would call.
void Checker::checkExternalEmitHelpers(Node* location, std::uint32_t helpers)
{
    if (!isTrue(options.importHelpers) || isInAmbientContext(location))
        return;
    SourceFile* const file = getSourceFileOfNode(location);
    if (!isEffectiveExternalModule(file, options))
        return;
    EmitHelpers& links = emitHelpersOfFile[file];
    if (!links.module) {
        Symbol* const module = resolveExternalModule(
            file->node, "tslib", &Diagnostics::This_syntax_requires_an_imported_helper_but_module_0_cannot_be_found,
            location, /*isForAugmentation*/ false);
        links.module = module ? module : unknownSymbol;
    }
    if (links.module == unknownSymbol)
        return;
    static constexpr struct
    {
        std::uint32_t helper;
        const char* name;
        int parameters;  // the least number that will do
    } kHelpers[] = {
        {EmitHelpers::Rest, "__rest", 0},
        {EmitHelpers::Decorate, "__decorate", 0},
        {EmitHelpers::Metadata, "__metadata", 0},
        {EmitHelpers::Param, "__param", 0},
        {EmitHelpers::Awaiter, "__awaiter", 0},
        {EmitHelpers::Await, "__await", 0},
        {EmitHelpers::AsyncGenerator, "__asyncGenerator", 0},
        {EmitHelpers::AsyncDelegator, "__asyncDelegator", 0},
        {EmitHelpers::AsyncValues, "__asyncValues", 0},
        {EmitHelpers::ExportStar, "__exportStar", 0},
        {EmitHelpers::ImportStar, "__importStar", 0},
        {EmitHelpers::ImportDefault, "__importDefault", 0},
        {EmitHelpers::ClassPrivateFieldGet, "__classPrivateFieldGet", 4},
        {EmitHelpers::ClassPrivateFieldSet, "__classPrivateFieldSet", 5},
        {EmitHelpers::ClassPrivateFieldIn, "__classPrivateFieldIn", 0},
        {EmitHelpers::SetFunctionName, "__setFunctionName", 0},
        {EmitHelpers::PropKey, "__propKey", 0},
        {EmitHelpers::AddDisposableResourceAndDisposeResources, "__addDisposableResource", 0},
        {EmitHelpers::AddDisposableResourceAndDisposeResources, "__disposeResources", 0},
        {EmitHelpers::RewriteRelativeImportExtension, "__rewriteRelativeImportExtension", 0},
        {EmitHelpers::ESDecorateAndRunInitializers, "__esDecorate", 0},
        {EmitHelpers::ESDecorateAndRunInitializers, "__runInitializers", 0},
    };
    const std::uint32_t unchecked = helpers & ~links.requested;
    links.requested |= helpers;
    Symbol* const module = links.module;
    for (const auto& h : kHelpers) {
        if (!(unchecked & h.helper))
            continue;
        Symbol* const symbol =
            resolveSymbol(getSymbol(getExportsOfModule(module), intern(h.name), SymbolFlags::Value));
        if (!symbol) {
            error(location,
                  Diagnostics::
                      This_syntax_requires_an_imported_helper_named_1_which_does_not_exist_in_0_Consider_upgrading_your_version_of_0,
                  {"tslib", h.name});
        } else if (h.parameters) {
            const SignatureVec& signatures = getSignaturesOfSymbol(symbol);
            if (std::none_of(signatures.begin(), signatures.end(),
                             [&](Signature* s) { return getParameterCount(s) >= h.parameters; }))
                error(
                    location,
                    Diagnostics::
                        This_syntax_requires_an_imported_helper_named_1_with_2_parameters_which_is_not_compatible_with_the_one_in_0_Consider_upgrading_your_version_of_0,
                    {"tslib", h.name, std::to_string(h.parameters)});
        }
    }
}

/// The first static member that is moved out of its class for this target: the class then loses the name it would get.
Node* Checker::getFirstTransformableStaticClassElement(Node* node)
{
    if (languageVersion >= ScriptTarget::ESNext)
        return nullptr;
    const bool isDecorated = !legacyDecorators && firstDecoratorOf(node) && nodeCanBeDecorated(false, node);
    for (Node* member : node->list) {
        if (isDecorated && firstDecoratorOf(member) && nodeCanBeDecorated(false, member))
            return firstDecoratorOf(member);
        if (member->is(Kind::ClassStaticBlockDeclaration) ||
            (isStatic(member) &&
             (isPrivateIdentifierClassElementDeclaration(member) ||
              (!emitStandardClassFields && member->is(Kind::PropertyDeclaration) && member->initializer))))
            return member;
    }
    return nullptr;
}

/// A class without a name takes that of the variable or the property it is given to. When the class is rewritten, a helper does it.
void Checker::checkClassExpressionExternalHelpers(Node* node)
{
    if (node->name)
        return;
    const Node* const parent = walkUpOuterExpressions(node);
    const auto isNamedEvaluationSource = [parent] {
        switch (parent->kind) {
            case Kind::PropertyAssignment:
                return !((parent->name->is(Kind::Identifier) || isStringLiteralLike(parent->name)) &&
                         str(parent->name->text) == "__proto__");
            case Kind::ShorthandPropertyAssignment:
            case Kind::PropertyDeclaration: return parent->initializer != nullptr;
            case Kind::VariableDeclaration:
            case Kind::Parameter:
            case Kind::BindingElement: return parent->name->is(Kind::Identifier) && parent->initializer && !parent->token;
            case Kind::BinaryExpression:
                return parent->expression->is(Kind::Identifier) &&
                       (parent->token->is(Kind::EqualsToken) || parent->token->is(Kind::AmpersandAmpersandEqualsToken) ||
                        parent->token->is(Kind::BarBarEqualsToken) || parent->token->is(Kind::QuestionQuestionEqualsToken));
            case Kind::ExportAssignment: return true;
            default: return false;
        }
    };
    if (!parent || !isNamedEvaluationSource())
        return;
    Node* location = !legacyDecorators && languageVersion < ScriptTarget::ESNext ? firstDecoratorOf(node) : nullptr;
    if (!location)
        location = getFirstTransformableStaticClassElement(node);
    if (!location)
        return;
    checkExternalEmitHelpers(location, EmitHelpers::SetFunctionName);
    if ((parent->is(Kind::PropertyAssignment) || parent->is(Kind::PropertyDeclaration)) &&
        parent->name->is(Kind::ComputedPropertyName))
        checkExternalEmitHelpers(location, EmitHelpers::PropKey);
}

/// The types that the metadata of a decorated node names are used at run time.
void Checker::checkDecoratorMetadataOfNode(Node* node)
{
    const auto markParameters = [&](Node* func) {
        for (Node* parameter : func->list)
            checkDecoratorMetadataTypeNode(getParameterTypeNodeForDecoratorCheck(parameter));
    };
    switch (node->kind) {
        case Kind::ClassDeclaration:
            if (Node* const constructor = getFirstConstructorWithBody(node))
                markParameters(constructor);
            break;
        case Kind::GetAccessor:
        case Kind::SetAccessor: {
            Node* typeNode = getAnnotatedAccessorTypeNode(node);
            if (!typeNode)
                if (Node* const other = getDeclarationOfKind(
                        getSymbolOfDeclaration(node),
                        node->is(Kind::GetAccessor) ? Kind::SetAccessor : Kind::GetAccessor))
                    typeNode = getAnnotatedAccessorTypeNode(other);
            checkDecoratorMetadataTypeNode(typeNode);
            break;
        }
        case Kind::MethodDeclaration:
            markParameters(node);
            checkDecoratorMetadataTypeNode(getEffectiveReturnTypeNode(node));
            break;
        case Kind::PropertyDeclaration:
            checkDecoratorMetadataTypeNode(getEffectiveTypeAnnotationNode(node));
            break;
        case Kind::Parameter:
            checkDecoratorMetadataTypeNode(getParameterTypeNodeForDecoratorCheck(node));
            markParameters(node->parent);
            checkDecoratorMetadataTypeNode(getEffectiveReturnTypeNode(node->parent));
            break;
        default: break;
    }
}

void Checker::checkDecoratorMetadataTypeNode(Node* typeNode)
{
    Node* const typeName = getEntityNameForDecoratorMetadata(*this, typeNode);
    if (!typeName || !isEntityName(typeName))
        return;
    Node* const rootName = getFirstIdentifier(typeName);
    const std::uint32_t meaning =
        (typeName->is(Kind::Identifier) ? SymbolFlags::Type : SymbolFlags::Namespace) |
        SymbolFlags::Alias;
    Symbol* const rootSymbol =
        resolveName(rootName, rootName->text, meaning, nullptr, /*isUse*/ true);
    if (!rootSymbol || !(rootSymbol->flags & SymbolFlags::Alias) || symbolIsValue(rootSymbol) ||
        !getIsolatedModules(options) || getEmitModuleKind(options) < ModuleKind::ES2015)
        return;
    Node* aliasDeclaration = nullptr;
    for (Node* d : rootSymbol->declarations) {
        if (isTypeOnlyImportOrExportDeclaration(d))
            return;
        if (!aliasDeclaration && isAliasSymbolDeclaration(d))
            aliasDeclaration = d;
    }
    const std::uint32_t start = typeName->pos;
    for (const Node* reported : metadataTypesReported)
        if (reported == typeName)
            return;  // a parameter with a decorator looks at all parameters of its function
    metadataTypesReported.push_back(typeName);
    Diagnostic* const diagnostic = errorAt(
        getSourceFileOfNode(typeName), start, typeName->end - start,
        Diagnostics::
            A_type_referenced_in_a_decorated_signature_must_be_imported_with_import_type_or_a_namespace_import_when_isolatedModules_and_emitDecoratorMetadata_are_enabled);
    if (aliasDeclaration)
        addRelatedInfo(diagnostic,
                       createDiagnosticForNode(aliasDeclaration, Diagnostics::_0_was_imported_here,
                                               {rootName->text}));
}

// ------------------------------------------------------------------ iteration ---

/// What differs between Iterable and AsyncIterable.
struct Checker::IterationTypesResolver
{
    bool isAsync;
    const char* iteratorSymbolName;
    Type* (Checker::*getGlobalIteratorType)(bool);
    Type* (Checker::*getGlobalIterableType)(bool);
    Type* (Checker::*getGlobalIterableIteratorType)(bool);
    Type* (Checker::*getGlobalIteratorObjectType)(bool);
    Type* (Checker::*getGlobalGeneratorType)(bool);
    const TypeVec& (Checker::*getGlobalBuiltinIteratorTypes)();
    const Message* mustHaveANextMethodDiagnostic;
    const Message* mustBeAMethodDiagnostic;
    const Message* mustHaveAValueDiagnostic;
};

const Checker::IterationTypesResolver& Checker::iterationTypesResolver(bool isAsync)
{
    static const IterationTypesResolver kAsync = {
        true,
        "asyncIterator",
        &Checker::getGlobalAsyncIteratorType,
        &Checker::getGlobalAsyncIterableType,
        &Checker::getGlobalAsyncIterableIteratorType,
        &Checker::getGlobalAsyncIteratorObjectType,
        &Checker::getGlobalAsyncGeneratorType,
        &Checker::getGlobalBuiltinAsyncIteratorTypes,
        &Diagnostics::An_async_iterator_must_have_a_next_method,
        &Diagnostics::The_0_property_of_an_async_iterator_must_be_a_method,
        &Diagnostics::
            The_type_returned_by_the_0_method_of_an_async_iterator_must_be_a_promise_for_a_type_with_a_value_property,
    };
    static const IterationTypesResolver kSync = {
        false,
        "iterator",
        &Checker::getGlobalIteratorType,
        &Checker::getGlobalIterableType,
        &Checker::getGlobalIterableIteratorType,
        &Checker::getGlobalIteratorObjectType,
        &Checker::getGlobalGeneratorType,
        &Checker::getGlobalBuiltinIteratorTypes,
        &Diagnostics::An_iterator_must_have_a_next_method,
        &Diagnostics::The_0_property_of_an_iterator_must_be_a_method,
        &Diagnostics::The_type_returned_by_the_0_method_of_an_iterator_must_have_a_value_property,
    };
    return isAsync ? kAsync : kSync;
}

/// The value of an async iterator is awaited, that of an iterator is not.
Type* Checker::resolveIterationType(const IterationTypesResolver& resolver, Type* type,
                                    Node* errorNode)
{
    return resolver.isAsync
               ? getAwaitedType(
                     type, errorNode,
                     &Diagnostics::
                         Type_of_await_operand_must_either_be_a_valid_promise_or_must_not_contain_a_callable_then_member)
               : type;
}

/// What is left out is "never", and "unknown" for the type of "next".
IterationTypes* Checker::createIterationTypes(Type* yieldType, Type* returnType, Type* nextType)
{
    IterationTypes* const types = arena.make<IterationTypes>();
    types->yieldType = yieldType;
    types->returnType = returnType;
    types->nextType = nextType;
    return types;
}

IterationTypes* Checker::getAnyIterationTypes()
{
    if (!anyIterationTypes)
        anyIterationTypes = createIterationTypes(anyType, anyType, anyType);
    return anyIterationTypes;
}

/// Combines what the methods of an iterator, or the members of a union, say. "noIterationTypes" and null say nothing.
IterationTypes* Checker::combineIterationTypes(const std::vector<IterationTypes*>& array)
{
    TypeVec yieldTypes, returnTypes, nextTypes;
    for (IterationTypes* types : array) {
        if (!types || types == &noIterationTypes)
            continue;
        if (types == getAnyIterationTypes())
            return types;
        if (types->yieldType)
            yieldTypes.push_back(types->yieldType);
        if (types->returnType)
            returnTypes.push_back(types->returnType);
        if (types->nextType)
            nextTypes.push_back(types->nextType);
    }
    if (yieldTypes.empty() && returnTypes.empty() && nextTypes.empty())
        return &noIterationTypes;
    // (What nothing is known about stays null.)
    const auto unionOf = [&](const TypeVec& types) { return types.empty() ? nullptr : getUnionType(types); };
    return createIterationTypes(unionOf(yieldTypes), unionOf(returnTypes), unionOf(nextTypes));
}

Type* Checker::checkRightHandSideOfForOf(Node* statement)
{
    return checkIteratedTypeOrElementType(
        statement->token ? IterationUse::ForAwaitOf : IterationUse::ForOf,
        checkNonNullExpression(statement->expression), undefinedType, statement->expression);
}

Type* Checker::checkIteratedTypeOrElementType(std::uint32_t use, Type* inputType, Type* sentType,
                                              Node* errorNode)
{
    if (isTypeAny(inputType))
        return inputType;
    Type* const type = getIteratedTypeOrElementType(use, inputType, sentType, errorNode,
                                                    /*checkAssignability*/ true);
    return type ? type : anyType;
}

/// What iterating over "inputType" gives, or null when it cannot be iterated over (and that was reported at "errorNode").
/// What a loop over an array or a string gives.
namespace {

/// What can be iterated since ES2015, though the library of ES5 has it already.
bool isES2015OrLaterIterable(std::string_view name)
{
    static constexpr std::string_view kNames[] = {"Float32Array", "Float64Array", "Int16Array",  "Int32Array",
                                                  "Int8Array",    "NodeList",     "Uint16Array", "Uint32Array",
                                                  "Uint8Array",   "Uint8ClampedArray"};
    return std::find(std::begin(kNames), std::end(kNames), name) != std::end(kNames);
}

}  // namespace

Type* Checker::getElementTypeOfArrayOrString(std::uint32_t use, Type* inputType, Node* errorNode)
{
    const bool possibleOutOfBounds = noUncheckedIndexedAccess && (use & IterationUse::PossiblyOutOfBounds);
    const auto withUndefined = [&](Type* type) {
        return possibleOutOfBounds && type ? includeUndefinedInIndexSignature(type) : type;
    };
    Type* arrayType = inputType;
    if (use & IterationUse::AllowsStringInputFlag)
        arrayType = filterType(inputType, [](Type* t) { return !(t->flags & TypeFlags::StringLike); });
    const bool hasStringConstituent = arrayType != inputType;
    if (hasStringConstituent && (arrayType->flags & TypeFlags::Never))
        return withUndefined(stringType);
    if (!calls::isArrayLikeType(*this, arrayType)) {
        if (errorNode) {
            const bool hasYieldType = getIterationTypesOfIterable(inputType, use, nullptr) != nullptr;
            const bool isIterable =
                hasYieldType || (inputType->symbol && isES2015OrLaterIterable(str(inputType->symbol->escapedName)));
            errorAndMaybeSuggestAwait(
                errorNode, !hasYieldType && calls::getAwaitedTypeOfPromise(*this, arrayType) != nullptr,
                isIterable
                    ? Diagnostics::
                          Type_0_can_only_be_iterated_through_when_using_the_downlevelIteration_flag_or_with_a_target_of_es2015_or_higher
                : (use & IterationUse::AllowsStringInputFlag) && !hasStringConstituent
                    ? Diagnostics::Type_0_is_not_an_array_type_or_a_string_type
                    : Diagnostics::Type_0_is_not_an_array_type,
                {typeToString(arrayType)});
        }
        return hasStringConstituent ? withUndefined(stringType) : nullptr;
    }
    Type* const elementType = getIndexTypeOfType(arrayType, numberType);
    if (hasStringConstituent && elementType)
        return getUnionType(possibleOutOfBounds ? TypeVec{elementType, stringType, undefinedType} : TypeVec{elementType, stringType},
                            UnionReduction::Subtype);
    return withUndefined(elementType);
}

Type* Checker::getIteratedTypeOrElementType(std::uint32_t use, Type* inputType, Type* sentType,
                                            Node* errorNode, bool checkAssignability)
{
    if (inputType == neverType) {
        if (errorNode)
            reportTypeNotIterableError(errorNode, inputType,
                                       (use & IterationUse::AllowsAsyncIterablesFlag) != 0);
        return nullptr;
    }
    // Without a global "Iterable" only arrays and strings can be iterated.
    const bool hasIterables = getGlobalIterableType(/*reportErrors*/ false) != emptyGenericType;
    IterationTypes* const iterationTypes =
        hasIterables || (use & IterationUse::AllowsAsyncIterablesFlag)
            ? getIterationTypesOfIterable(inputType, use, hasIterables ? errorNode : nullptr)
            : nullptr;
    if (!iterationTypes)
        return hasIterables ? nullptr : getElementTypeOfArrayOrString(use, inputType, errorNode);
    if (checkAssignability) {
        const Message* const diagnostic =
            (use & IterationUse::ForOfFlag)
                ? &Diagnostics::
                      Cannot_iterate_value_because_the_next_method_of_its_iterator_expects_type_1_but_for_of_will_always_send_0
            : (use & IterationUse::SpreadFlag)
                ? &Diagnostics::
                      Cannot_iterate_value_because_the_next_method_of_its_iterator_expects_type_1_but_array_spread_will_always_send_0
            : (use & IterationUse::DestructuringFlag)
                ? &Diagnostics::
                      Cannot_iterate_value_because_the_next_method_of_its_iterator_expects_type_1_but_array_destructuring_will_always_send_0
            : (use & IterationUse::YieldStarFlag)
                ? &Diagnostics::
                      Cannot_delegate_iteration_to_value_because_the_next_method_of_its_iterator_expects_type_1_but_the_containing_generator_will_always_send_0
                : nullptr;
        if (diagnostic && iterationTypes->nextType)
            checkTypeAssignableTo(sentType, iterationTypes->nextType, errorNode, diagnostic);
    }
    if (!iterationTypes->yieldType)
        return hasIterables ? nullptr : getElementTypeOfArrayOrString(use, inputType, errorNode);
    return noUncheckedIndexedAccess && (use & IterationUse::PossiblyOutOfBounds)
               ? includeUndefinedInIndexSignature(iterationTypes->yieldType)
               : iterationTypes->yieldType;
}

IterationTypes* Checker::getIterationTypesOfIterable(Type* type, std::uint32_t use, Node* errorNode)
{
    type = getReducedType(type);
    if (type == silentNeverType) {
        if (!silentNeverIterationTypes)
            silentNeverIterationTypes =
                createIterationTypes(silentNeverType, silentNeverType, silentNeverType);
        return silentNeverIterationTypes;
    }
    if (isTypeAny(type))
        return getAnyIterationTypes();
    const bool isAsync = (use & IterationUse::AllowsAsyncIterablesFlag) != 0;
    // Tries one type. What was found wrong with its iterator goes below the error that it is not iterable.
    const auto worker = [&](Type* constituent) {
        ErrorOutputContainer errorOutput;
        errorOutput.skipLogging = true;
        IterationTypes* const types = getIterationTypesOfIterableWorker(
            constituent, use, errorNode, errorNode ? &errorOutput : nullptr);
        if (types == &noIterationTypes) {
            if (errorNode) {
                Diagnostic* const rootDiag = reportTypeNotIterableError(errorNode, type, isAsync);
                for (Diagnostic& d : errorOutput.errors)
                    addRelatedInfo(rootDiag, std::move(d));
            }
        } else {
            for (Diagnostic& d : errorOutput.errors)
                addDiagnostic(std::move(d));
        }
        return types;
    };
    if (!(type->flags & TypeFlags::Union)) {
        IterationTypes* const types = worker(type);
        return types == &noIterationTypes ? nullptr : types;
    }
    std::vector<IterationTypes*> allIterationTypes;
    for (Type* constituent : static_cast<UnionType*>(type)->types) {
        IterationTypes* const types = worker(constituent);
        if (types == &noIterationTypes)
            return nullptr;
        allIterationTypes.push_back(types);
    }
    IterationTypes* const result = combineIterationTypes(allIterationTypes);
    return result == &noIterationTypes ? nullptr : result;
}

/// "for await" over an iterable of promises awaits each of them.
IterationTypes* Checker::getAsyncFromSyncIterationTypes(IterationTypes* types, Node* errorNode)
{
    if (types == &noIterationTypes || types == getAnyIterationTypes())
        return types;
    if (errorNode)
        getGlobalAwaitedSymbol(/*reportErrors*/ true);
    const auto awaited = [&](Type* type) {
        Type* const result = type ? getAwaitedType(
            type, errorNode,
            &Diagnostics::
                Type_of_await_operand_must_either_be_a_valid_promise_or_must_not_contain_a_callable_then_member) : nullptr;
        return result ? result : anyType;
    };
    return createIterationTypes(awaited(types->yieldType), awaited(types->returnType), types->nextType);
}

/// For one type that is no union; the answer is "noIterationTypes" when it cannot be iterated over.
IterationTypes* Checker::getIterationTypesOfIterableWorker(Type* type, std::uint32_t use,
                                                           Node* errorNode,
                                                           ErrorOutputContainer* errorOutput)
{
    if (isTypeAny(type))
        return getAnyIterationTypes();
    // What is wrong with an iterator is reported once for each kind of use. That a type cannot be iterated over is reported
    // each time, and for that the work is done again.
    const bool isForOf = (use & IterationUse::ForOfFlag) != 0;
    const bool allowsAsync = (use & IterationUse::AllowsAsyncIterablesFlag) != 0,
               allowsSync = (use & IterationUse::AllowsSyncIterablesFlag) != 0;
    const std::uint64_t key = std::uint64_t(type->id) << 3 | (isForOf ? 4 : 0) |
                              (allowsAsync ? 2 : 0) | (allowsSync ? 1 : 0);
    const auto cached = iterationTypesOfIterable.find(key);
    if (cached != iterationTypesOfIterable.end() &&
        !(cached->second == &noIterationTypes && errorNode))
        return cached->second;
    const auto compute = [&] {
        if (allowsAsync)
            if (IterationTypes* const types =
                    getIterationTypesOfIterableFast(type, iterationTypesResolver(true)))
                return isForOf ? getAsyncFromSyncIterationTypes(types, errorNode) : types;
        if (allowsSync)
            if (IterationTypes* const types =
                    getIterationTypesOfIterableFast(type, iterationTypesResolver(false)))
                return allowsAsync ? getAsyncFromSyncIterationTypes(types, errorNode) : types;
        if (allowsAsync) {
            IterationTypes* const types = getIterationTypesOfIterableSlow(
                type, iterationTypesResolver(true), errorNode, errorOutput);
            if (types != &noIterationTypes)
                return types;
        }
        if (allowsSync) {
            IterationTypes* const types = getIterationTypesOfIterableSlow(
                type, iterationTypesResolver(false), errorNode, errorOutput);
            if (types != &noIterationTypes)
                return allowsAsync ? getAsyncFromSyncIterationTypes(types, errorNode) : types;
        }
        return &noIterationTypes;
    };
    IterationTypes* const types = compute();
    iterationTypesOfIterable[key] = types;
    return types;
}

/// The type arguments of a reference to a library type, padded so that there are always three.
static void iterationTypeArguments(Checker& c, Type* type, Type* (&out)[3])
{
    const TypeVec typeArguments = c.getTypeArguments(type);
    for (std::size_t i = 0; i < 3; ++i)
        out[i] = i < typeArguments.size() ? typeArguments[i] : i == 2 ? c.unknownType : c.anyType;
}

/// Array and the other types of the library: their type arguments are the answer.
IterationTypes* Checker::getIterationTypesOfIterableFast(Type* type,
                                                         const IterationTypesResolver& resolver)
{
    Type* args[3];
    Type *yieldType = nullptr, *returnType = nullptr, *nextType = nullptr;
    if (isReferenceToType(*this, type, (this->*resolver.getGlobalIterableType)(false)) ||
        isReferenceToType(*this, type, (this->*resolver.getGlobalIteratorObjectType)(false)) ||
        isReferenceToType(*this, type, (this->*resolver.getGlobalIterableIteratorType)(false)) ||
        isReferenceToType(*this, type, (this->*resolver.getGlobalGeneratorType)(false))) {
        iterationTypeArguments(*this, type, args);
        yieldType = args[0];
        returnType = args[1];
        nextType = args[2];
    } else if (isReferenceToBuiltinIterator(type, resolver)) {
        iterationTypeArguments(*this, type, args);
        yieldType = args[0];
        returnType = strictBuiltinIteratorReturn ? undefinedType : anyType;
        nextType = unknownType;
    } else {
        return nullptr;
    }
    Type* const resolvedYieldType = resolveIterationType(resolver, yieldType, nullptr);
    Type* const resolvedReturnType = resolveIterationType(resolver, returnType, nullptr);
    return createIterationTypes(resolvedYieldType ? resolvedYieldType : yieldType,
                                resolvedReturnType ? resolvedReturnType : returnType, nextType);
}

bool Checker::isReferenceToBuiltinIterator(Type* type, const IterationTypesResolver& resolver)
{
    if (!(type->objectFlags & ObjectFlags::Reference))
        return false;
    const TypeVec& types = (this->*resolver.getGlobalBuiltinIteratorTypes)();
    return std::any_of(types.begin(), types.end(),
                       [&](Type* t) { return isReferenceToType(*this, type, t); });
}

/// The name of the property "[Symbol.iterator]".
Atom Checker::getPropertyNameForKnownSymbolName(const char* symbolName)
{
    if (Symbol* const ctorSymbol = getGlobalESSymbolConstructorSymbol(/*reportErrors*/ false)) {
        Type* const uniqueType =
            getTypeOfPropertyOfType(getTypeOfSymbol(ctorSymbol), intern(symbolName));
        if (uniqueType && (uniqueType->flags & TypeFlags::StringOrNumberLiteralOrUnique))
            return getPropertyNameFromType(uniqueType);
    }
    return intern(std::string("__@") + symbolName);
}

IterationTypes* Checker::getIterationTypesOfIterableSlow(Type* type,
                                                         const IterationTypesResolver& resolver,
                                                         Node* errorNode,
                                                         ErrorOutputContainer* errorOutput)
{
    Symbol* const method =
        getPropertyOfType(type, getPropertyNameForKnownSymbolName(resolver.iteratorSymbolName));
    Type* const methodType =
        method && !(method->flags & SymbolFlags::Optional) ? getTypeOfSymbol(method) : nullptr;
    if (isTypeAny(methodType))
        return getAnyIterationTypes();
    const SignatureVec allSignatures =
        methodType ? getSignaturesOfType(methodType, SignatureKind::Call) : SignatureVec();
    TypeVec returnTypes;
    for (Signature* signature : allSignatures)
        if (getMinArgumentCount(signature) == 0)
            returnTypes.push_back(getReturnTypeOfSignature(signature));
    if (returnTypes.empty()) {
        // The method needs arguments, and iteration gives none.
        if (errorNode && !allSignatures.empty())
            checkTypeAssignableTo(type, (this->*resolver.getGlobalIterableType)(true), errorNode,
                                  nullptr, nullptr, errorOutput);
        return &noIterationTypes;
    }
    IterationTypes* const types = getIterationTypesOfIteratorWorker(
        getIntersectionType(returnTypes), resolver, errorNode, errorOutput);
    return types ? types : &noIterationTypes;
}

Diagnostic* Checker::reportTypeNotIterableError(Node* errorNode, Type* type,
                                                bool allowAsyncIterables)
{
    const Message& message =
        allowAsyncIterables
            ? Diagnostics::
                  Type_0_must_have_a_Symbol_asyncIterator_method_that_returns_an_async_iterator
            : Diagnostics::Type_0_must_have_a_Symbol_iterator_method_that_returns_an_iterator;
    // "for (const x of promise)", and "for (const x of asyncIterable)" without "await".
    bool suggestAwait = false;
    if (Type* const promisedType = getPromisedTypeOfPromise(type))
        suggestAwait = getAwaitedType(promisedType) != nullptr;
    if (!suggestAwait && !allowAsyncIterables && errorNode->parent &&
        errorNode->parent->is(Kind::ForOfStatement) && errorNode->parent->expression == errorNode) {
        Type* const asyncIterable = getGlobalAsyncIterableType(/*reportErrors*/ false);
        suggestAwait = asyncIterable != emptyGenericType &&
                       isTypeAssignableTo(type, createTypeFromGenericGlobalType(
                                                    asyncIterable, {anyType, anyType, anyType}));
    }
    return errorAndMaybeSuggestAwait(errorNode, suggestAwait, message, {typeToStringLater(type)});
}

IterationTypes* Checker::getIterationTypesOfIterator(Type* type, std::uint32_t use, Node* errorNode,
                                                     ErrorOutputContainer* errorOutput)
{
    return getIterationTypesOfIteratorWorker(
        type, iterationTypesResolver((use & IterationUse::AllowsAsyncIterablesFlag) != 0),
        errorNode, errorOutput);
}

/// Null when "type" is no iterator.
IterationTypes* Checker::getIterationTypesOfIteratorWorker(Type* type,
                                                           const IterationTypesResolver& resolver,
                                                           Node* errorNode,
                                                           ErrorOutputContainer* errorOutput)
{
    if (isTypeAny(type))
        return getAnyIterationTypes();
    Type* args[3];
    if (isReferenceToType(*this, type, (this->*resolver.getGlobalIterableIteratorType)(false)) ||
        isReferenceToType(*this, type, (this->*resolver.getGlobalIteratorType)(false)) ||
        isReferenceToType(*this, type, (this->*resolver.getGlobalIteratorObjectType)(false)) ||
        isReferenceToType(*this, type, (this->*resolver.getGlobalGeneratorType)(false))) {
        iterationTypeArguments(*this, type, args);
        return createIterationTypes(args[0], args[1], args[2]);
    }
    if (isReferenceToBuiltinIterator(type, resolver)) {
        iterationTypeArguments(*this, type, args);
        return createIterationTypes(args[0], strictBuiltinIteratorReturn ? undefinedType : anyType,
                                    unknownType);
    }
    IterationTypes* const next =
        getIterationTypesOfMethod(type, resolver, "next", errorNode, errorOutput);
    IterationTypes* const returns =
        getIterationTypesOfMethod(type, resolver, "return", errorNode, errorOutput);
    IterationTypes* const throws =
        getIterationTypesOfMethod(type, resolver, "throw", errorNode, errorOutput);
    IterationTypes* const types = combineIterationTypes({next, returns, throws});
    return types == &noIterationTypes ? nullptr : types;
}

/// The types in "{ done: false, value: Y } | { done: true, value: R }".
IterationTypes* Checker::getIterationTypesOfIteratorResult(Type* type)
{
    if (isTypeAny(type))
        return getAnyIterationTypes();
    const auto cached = iterationTypesOfIteratorResult.find(type->id);
    if (cached != iterationTypesOfIteratorResult.end())
        return cached->second;
    const auto finish = [&](IterationTypes* types) {
        return iterationTypesOfIteratorResult[type->id] = types;
    };
    if (isReferenceToType(*this, type, getGlobalIteratorYieldResultType(false)))
        return finish(createIterationTypes(getTypeArguments(type)[0], nullptr, nullptr));
    if (isReferenceToType(*this, type, getGlobalIteratorReturnResultType(false)))
        return finish(createIterationTypes(nullptr, getTypeArguments(type)[0], nullptr));
    static const Atom kDone = intern("done"), kValue = intern("value");
    // Without "done" it is as if it were false.
    const auto valueOf = [&](Type* doneType) -> Type* {
        Type* const results = filterType(type, [&](Type* t) {
            Type* const done = getTypeOfPropertyOfType(t, kDone);
            return isTypeAssignableTo(doneType, done ? done : falseType);
        });
        return results == neverType ? nullptr : getTypeOfPropertyOfType(results, kValue);
    };
    Type* const yieldType = valueOf(falseType);
    Type* const returnType = valueOf(trueType);
    if (!yieldType && !returnType)
        return finish(&noIterationTypes);
    // An iterator that returns nothing may leave "value" out.
    return finish(createIterationTypes(yieldType, returnType ? returnType : voidType, nullptr));
}

/// What "next", "return" or "throw" of an iterator says; null when there is no such method and none is needed.
IterationTypes* Checker::getIterationTypesOfMethod(Type* type,
                                                   const IterationTypesResolver& resolver,
                                                   const char* methodName, Node* errorNode,
                                                   ErrorOutputContainer* errorOutput)
{
    const bool isNext = std::string_view(methodName) == "next",
               isThrow = std::string_view(methodName) == "throw";
    Symbol* const method = getPropertyOfType(type, intern(methodName));
    if (!method && !isNext)
        return nullptr;
    Type* methodType = nullptr;
    if (method && !(isNext && (method->flags & SymbolFlags::Optional)))
        methodType = isNext
                         ? getTypeOfSymbol(method)
                         : getTypeWithFacts(getTypeOfSymbol(method), TypeFacts::NEUndefinedOrNull);
    if (isTypeAny(methodType))
        return getAnyIterationTypes();
    const auto report = [&](const Message& message) {
        if (!errorNode)
            return;
        if (errorOutput)
            errorOutput->errors.push_back(
                createDiagnosticForNode(errorNode, message, {methodName}));
        else
            error(errorNode, message, {methodName});
    };
    const SignatureVec methodSignatures =
        methodType ? getSignaturesOfType(methodType, SignatureKind::Call) : SignatureVec();
    if (methodSignatures.empty()) {
        report(isNext ? *resolver.mustHaveANextMethodDiagnostic
                      : *resolver.mustBeAMethodDiagnostic);
        return isNext ? &noIterationTypes : nullptr;
    }
    // The method of Iterator or Generator itself, inherited: its type arguments, without the "undefined" of its signature.
    if (methodType->symbol && methodSignatures.size() == 1) {
        for (Type* globalType : {(this->*resolver.getGlobalGeneratorType)(false),
                                 (this->*resolver.getGlobalIteratorType)(false)}) {
            if (!globalType->symbol || !globalType->symbol->members ||
                getMergedSymbol(globalType->symbol->members->get(intern(methodName))) !=
                    methodType->symbol)
                continue;
            const TypeVec* const typeParameters =
                static_cast<InterfaceType*>(globalType)->typeParameters;
            TypeMapper* const mapper = static_cast<ObjectType*>(methodType)->mapper;
            if (!typeParameters || typeParameters->size() < 3)
                break;
            const auto mapped = [&](std::size_t i) {
                return mapper ? getMappedType((*typeParameters)[i], mapper) : (*typeParameters)[i];
            };
            return createIterationTypes(mapped(0), mapped(1), isNext ? mapped(2) : nullptr);
        }
    }
    TypeVec methodParameterTypes, methodReturnTypes, returnTypes;
    for (Signature* signature : methodSignatures) {
        if (!isThrow && !signature->parameters.empty())
            methodParameterTypes.push_back(getTypeAtPosition(signature, 0));
        methodReturnTypes.push_back(getReturnTypeOfSignature(signature));
    }
    Type* nextType = nullptr;
    if (!isThrow) {
        Type* const methodParameterType =
            methodParameterTypes.empty() ? unknownType : getUnionType(methodParameterTypes);
        if (isNext) {
            nextType = methodParameterType;  // what is sent to "next" is not awaited
        } else {
            Type* const resolved = resolveIterationType(resolver, methodParameterType, errorNode);
            returnTypes.push_back(resolved ? resolved : anyType);
        }
    }
    Type* const resolvedReturnType =
        resolveIterationType(resolver, getIntersectionType(methodReturnTypes), errorNode);
    IterationTypes* const iterationTypes =
        getIterationTypesOfIteratorResult(resolvedReturnType ? resolvedReturnType : anyType);
    Type* yieldType = anyType;
    if (iterationTypes == &noIterationTypes) {
        report(*resolver.mustHaveAValueDiagnostic);
        returnTypes.push_back(anyType);
    } else {
        yieldType = iterationTypes->yieldType;
        if (iterationTypes->returnType)
            returnTypes.push_back(iterationTypes->returnType);
    }
    return createIterationTypes(yieldType, returnTypes.empty() ? nullptr : getUnionType(returnTypes), nextType);
}

namespace {

Type* iterationTypeOfKind(const IterationTypes* types, IterationTypeKind kind)
{
    return !types                              ? nullptr
           : kind == IterationTypeKind::Yield  ? types->yieldType
           : kind == IterationTypeKind::Return ? types->returnType
                                               : types->nextType;
}

}  // namespace

Type* Checker::getIterationTypeOfIterable(std::uint32_t use, IterationTypeKind typeKind,
                                          Type* inputType, Node* errorNode)
{
    return isTypeAny(inputType)
               ? nullptr
               : iterationTypeOfKind(getIterationTypesOfIterable(inputType, use, errorNode),
                                     typeKind);
}

Type* Checker::getIterationTypeOfGeneratorFunctionReturnType(IterationTypeKind kind,
                                                             Type* returnType,
                                                             bool isAsyncGenerator)
{
    return isTypeAny(returnType)
               ? nullptr
               : iterationTypeOfKind(
                     getIterationTypesOfGeneratorFunctionReturnType(returnType, isAsyncGenerator),
                     kind);
}

IterationTypes* Checker::getIterationTypesOfGeneratorFunctionReturnType(Type* type,
                                                                        bool isAsyncGenerator)
{
    if (isTypeAny(type))
        return getAnyIterationTypes();
    const std::uint32_t use = isAsyncGenerator ? IterationUse::AsyncGeneratorReturnType
                                               : IterationUse::GeneratorReturnType;
    IterationTypes* const types = getIterationTypesOfIterable(type, use, nullptr);
    return types ? types : getIterationTypesOfIterator(type, use, nullptr);
}

// ------------------------------------------------------------------ await ---

/// The T of Promise<T>, or of anything else whose "then" calls back with a T. Null when it is no promise.
Type* Checker::getPromisedTypeOfPromise(Type* type, Node* errorNode, Type** thisTypeForError)
{
    if (isTypeAny(type))
        return nullptr;
    const auto cached = promisedTypeOfPromise.find(type->id);
    if (cached != promisedTypeOfPromise.end())
        return cached->second;
    if (isReferenceToType(*this, type, getGlobalPromiseType(/*reportErrors*/ false)))
        return promisedTypeOfPromise[type->id] = getTypeArguments(type)[0];
    // A primitive is not unwrapped, whatever its "then" is.
    if (allTypesAssignableToKind(getBaseConstraintOrType(type),
                                 TypeFlags::Primitive | TypeFlags::Never))
        return nullptr;
    static const Atom kThen = intern("then");
    Type* const thenFunction = getTypeOfPropertyOfType(type, kThen);
    if (isTypeAny(thenFunction))
        return nullptr;
    const SignatureVec thenSignatures =
        thenFunction ? getSignaturesOfType(thenFunction, SignatureKind::Call) : SignatureVec();
    if (thenSignatures.empty())
        return nullptr;
    const auto firstParameterType = [&](Signature* s) {
        return s->parameters.empty() ? neverType : getTypeAtPosition(s, 0);
    };
    Type* wrongThisType = nullptr;
    TypeVec onfulfilledTypes;
    for (Signature* thenSignature : thenSignatures) {
        Type* const thisType = getThisTypeOfSignature(thenSignature);
        if (thisType && thisType != voidType && !isTypeSubtypeOf(type, thisType))
            wrongThisType = thisType;
        else
            onfulfilledTypes.push_back(firstParameterType(thenSignature));
    }
    if (onfulfilledTypes.empty()) {
        if (thisTypeForError)
            *thisTypeForError = wrongThisType;
        if (errorNode)
            error(errorNode,
                  Diagnostics::
                      The_this_context_of_type_0_is_not_assignable_to_method_s_this_of_type_1,
                  {typeToString(type), typeToString(wrongThisType)});
        return nullptr;
    }
    Type* const onfulfilledParameterType =
        getTypeWithFacts(getUnionType(onfulfilledTypes), TypeFacts::NEUndefinedOrNull);
    if (isTypeAny(onfulfilledParameterType))
        return nullptr;
    TypeVec valueTypes;
    for (Signature* s :
         SignatureVec(getSignaturesOfType(onfulfilledParameterType, SignatureKind::Call)))
        valueTypes.push_back(firstParameterType(s));
    if (valueTypes.empty())
        return nullptr;
    return promisedTypeOfPromise[type->id] = getUnionType(valueTypes, UnionReduction::Subtype);
}

Type* Checker::checkAwaitedType(Type* type, bool withAlias, Node* errorNode, const Message& message,
                                const MessageArgs& args)
{
    Type* const awaitedType = withAlias ? getAwaitedType(type, errorNode, &message, args)
                                        : getAwaitedTypeNoAlias(type, errorNode, &message, args);
    return awaitedType ? awaitedType : errorType;
}

/// True for what "await" would call "then" of.
bool Checker::isThenableType(Type* type)
{
    if (allTypesAssignableToKind(getBaseConstraintOrType(type),
                                 TypeFlags::Primitive | TypeFlags::Never))
        return false;
    Type* const thenFunction = getTypeOfPropertyOfType(type, intern("then"));
    return thenFunction &&
           !getSignaturesOfType(getTypeWithFacts(thenFunction, TypeFacts::NEUndefinedOrNull),
                                SignatureKind::Call)
                .empty();
}

bool Checker::isAwaitedTypeInstantiation(Type* type)
{
    if (!(type->flags & TypeFlags::Conditional))
        return false;
    Symbol* const awaitedSymbol = getGlobalAwaitedSymbol(/*reportErrors*/ false);
    return awaitedSymbol && type->aliasSymbol == awaitedSymbol && type->aliasTypeArguments &&
           type->aliasTypeArguments->size() == 1;
}

/// T of Awaited<T>.
Type* Checker::unwrapAwaitedType(Type* type)
{
    if (type->flags & TypeFlags::Union)
        return mapType(type, [this](Type* t) { return unwrapAwaitedType(t); });
    return isAwaitedTypeInstantiation(type) ? (*type->aliasTypeArguments)[0] : type;
}

/// Awaited<T> is only for a T that may be a promise when it is known.
bool Checker::isAwaitedTypeNeeded(Type* type)
{
    if (isTypeAny(type) || isAwaitedTypeInstantiation(type) || !isGenericObjectType(type))
        return false;
    Type* const baseConstraint = getBaseConstraintOfType(type);
    return baseConstraint
               ? (baseConstraint->flags & TypeFlags::AnyOrUnknown) ||
                     isEmptyObjectType(baseConstraint) ||
                     someType(baseConstraint, [this](Type* t) { return isThenableType(t); })
               : maybeTypeOfKind(type, TypeFlags::TypeVariable);
}

Type* Checker::createAwaitedTypeIfNeeded(Type* type)
{
    if (isAwaitedTypeNeeded(type))
        if (Symbol* const awaitedSymbol = getGlobalAwaitedSymbol(/*reportErrors*/ true)) {
            // Awaited<Awaited<T>> is Awaited<T>.
            const TypeVec typeArguments{unwrapAwaitedType(type)};
            if (Type* const awaitedType = getTypeAliasInstantiation(awaitedSymbol, &typeArguments))
                return awaitedType;
        }
    return type;
}

/// The type of "await x", or null when it has none: a "then" that never ends, or that cannot be called.
Type* Checker::getAwaitedType(Type* type, Node* errorNode, const Message* message,
                              const MessageArgs& args)
{
    Type* const awaitedType = getAwaitedTypeNoAlias(type, errorNode, message, args);
    return awaitedType ? createAwaitedTypeIfNeeded(awaitedType) : nullptr;
}

Type* Checker::getAwaitedTypeNoAlias(Type* type, Node* errorNode, const Message* message,
                                     const MessageArgs& args)
{
    if (isTypeAny(type) || isAwaitedTypeInstantiation(type))
        return type;
    const auto cached = awaitedTypeOfType.find(type->id);
    if (cached != awaitedTypeOfType.end() && cached->second)
        return cached->second;
    const auto isInProgress = [&] {
        return std::find(awaitedTypeStack.begin(), awaitedTypeStack.end(), type->id) !=
               awaitedTypeStack.end();
    };
    const auto reportCycle = [&]() -> Type* {
        if (errorNode)
            error(
                errorNode,
                Diagnostics::
                    Type_is_referenced_directly_or_indirectly_in_the_fulfillment_callback_of_its_own_then_method);
        return nullptr;
    };
    if (type->flags & TypeFlags::Union) {
        if (isInProgress())
            return reportCycle();
        awaitedTypeStack.push_back(type->id);
        Type* const mapped = mapType(
            type, [&](Type* t) { return getAwaitedTypeNoAlias(t, errorNode, message, args); });
        awaitedTypeStack.pop_back();
        return awaitedTypeOfType[type->id] = mapped;
    }
    if (isAwaitedTypeNeeded(type))
        return awaitedTypeOfType[type->id] = type;
    Type* thisTypeForError = nullptr;
    if (Type* const promisedType = getPromisedTypeOfPromise(type, nullptr, &thisTypeForError)) {
        // A promise of itself: "await" would never end.
        if (type->id == promisedType->id || isInProgress())
            return reportCycle();
        awaitedTypeStack.push_back(type->id);
        Type* const awaitedType = getAwaitedTypeNoAlias(promisedType, errorNode, message, args);
        awaitedTypeStack.pop_back();
        return awaitedType ? awaitedTypeOfType[type->id] = awaitedType : nullptr;
    }
    // No promise, and yet "then" can be called: a value of this type never comes out of an "await".
    if (isThenableType(type)) {
        if (errorNode && message) {
            DiagnosticMessageChain* chain = nullptr;
            if (thisTypeForError)
                chain = chainDiagnosticMessages(
                    chain,
                    Diagnostics::
                        The_this_context_of_type_0_is_not_assignable_to_method_s_this_of_type_1,
                    {typeToString(type), typeToString(thisTypeForError)});
            addDiagnostic(createDiagnosticForNodeFromMessageChain(
                errorNode, chainDiagnosticMessages(chain, *message, args)));
        }
        return nullptr;
    }
    return awaitedTypeOfType[type->id] = type;
}

namespace {

/// True in "(x = await y) => ...": the initializer is outside the function it belongs to.
bool isInParameterInitializerBeforeContainingFunction(const Node* node)
{
    bool inBindingInitializer = false;
    for (; node->parent && !isFunctionLike(node->parent); node = node->parent) {
        if (node->parent->is(Kind::Parameter) &&
            (inBindingInitializer || node->parent->initializer == node))
            return true;
        if (node->parent->is(Kind::BindingElement) && node->parent->initializer == node)
            inBindingInitializer = true;
    }
    return false;
}

}  // namespace

/// "node" is an "await" expression or the list of an "await using". True when it is in a wrong place.
bool Checker::checkAwaitGrammar(Node* node)
{
    bool hasError = false;
    const bool isAwait = node->is(Kind::AwaitExpression);
    const Node* container = getContainingFunctionOrClassStaticBlock(node);
    SourceFile* const file = getSourceFileOfNode(node);
    if (container && container->is(Kind::ClassStaticBlockDeclaration)) {
        // Also in a file that could not be parsed: the parser has no error for it.
        error(node,
              isAwait
                  ? Diagnostics::await_expression_cannot_be_used_inside_a_class_static_block
                  : Diagnostics::await_using_statements_cannot_be_used_inside_a_class_static_block);
        hasError = true;
    } else if (!(node->flags & NodeFlags::AwaitContext) && !hasParseDiagnostics(file)) {
        std::uint32_t start = 0, length = 0;
        getSpanOfTokenAtPosition(file, node->pos, start, length);
        if (!isInTopLevelContext(node)) {
            Diagnostic* const diagnostic = errorAt(
                file, start, length,
                isAwait
                    ? Diagnostics::
                          await_expressions_are_only_allowed_within_async_functions_and_at_the_top_levels_of_modules
                    : Diagnostics::
                          await_using_statements_are_only_allowed_within_async_functions_and_at_the_top_levels_of_modules);
            const Node* func = getContainingFunction(node);
            if (func && !func->is(Kind::Constructor))
                addRelatedInfo(diagnostic,
                               createDiagnosticForNode(
                                   func, Diagnostics::Did_you_mean_to_mark_this_function_as_async));
            hasError = true;
        } else {
            if (!isEffectiveExternalModule(file, options)) {
                errorAt(
                    file, start, length,
                    isAwait
                        ? Diagnostics::
                              await_expressions_are_only_allowed_at_the_top_level_of_a_file_when_that_file_is_a_module_but_this_file_has_no_imports_or_exports_Consider_adding_an_empty_export_to_make_this_file_a_module
                        : Diagnostics::
                              await_using_statements_are_only_allowed_at_the_top_level_of_a_file_when_that_file_is_a_module_but_this_file_has_no_imports_or_exports_Consider_adding_an_empty_export_to_make_this_file_a_module);
                hasError = true;
            }
            const bool isNodeModule =
                moduleKind >= ModuleKind::Node16 && moduleKind <= ModuleKind::NodeNext;
            const bool supportsTopLevelAwait = isNodeModule || moduleKind == ModuleKind::ES2022 ||
                                               moduleKind == ModuleKind::ESNext ||
                                               moduleKind == ModuleKind::Preserve ||
                                               moduleKind == ModuleKind::System;
            if (isNodeModule && file->impliedNodeFormat == ModuleFormat::CommonJS) {
                errorAt(
                    file, start, length,
                    Diagnostics::
                        The_current_file_is_a_CommonJS_module_and_cannot_use_await_at_the_top_level);
                hasError = true;
            } else if (!supportsTopLevelAwait || languageVersion < ScriptTarget::ES2017) {
                errorAt(
                    file, start, length,
                    isAwait
                        ? Diagnostics::
                              Top_level_await_expressions_are_only_allowed_when_the_module_option_is_set_to_es2022_esnext_system_node16_node18_node20_nodenext_or_preserve_and_the_target_option_is_set_to_es2017_or_higher
                        : Diagnostics::
                              Top_level_await_using_statements_are_only_allowed_when_the_module_option_is_set_to_es2022_esnext_system_node16_node18_node20_nodenext_or_preserve_and_the_target_option_is_set_to_es2017_or_higher);
                hasError = true;
            }
        }
    }
    if (isAwait && isInParameterInitializerBeforeContainingFunction(node)) {
        error(node, Diagnostics::await_expressions_cannot_be_used_in_a_parameter_initializer);
        hasError = true;
    }
    return hasError;
}

}  // namespace tsc
}  // namespace internal
}  // namespace script
