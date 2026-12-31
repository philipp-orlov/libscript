// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// What declarations declare: the types of variables, parameters, properties, accessors, functions, aliases and enum
// members, and the types that classes, interfaces, type aliases, enums and type parameters stand for.
// Members, properties, signatures and constraints are in declared2.cpp.
#include "script/internal/tsc/checker.hpp"

#include <algorithm>

namespace script {
namespace internal {
namespace tsc {

namespace {
/// Small functions of other parts of TypeScript's checker that no header declares. They have a namespace of their own, so
/// that a member of the same name in another part's declarations does not hide them.
namespace local {

bool isErrorType(Checker& c, Type* type)
{
    return type == c.errorType || ((type->flags & TypeFlags::Any) && type->aliasSymbol);
}

int indexOf(NodeList list, const Node* node)
{
    for (std::size_t i = 0; i < list.size(); ++i)
        if (list[i] == node)
            return int(i);
    return -1;
}

TypeVec* concatenate(Checker& c, TypeVec* a, TypeVec* b)
{
    if (!a || a->empty())
        return b && !b->empty() ? b : nullptr;
    if (!b || b->empty())
        return a;
    TypeVec* result = c.arena.make<TypeVec>(*a);
    result->insert(result->end(), b->begin(), b->end());
    return result;
}

/// The JSDoc tag of a kind before a declaration of a JavaScript file.
Node* getJSDocTag(const Node* host, Kind kind)
{
    if (!host || !host->ext)
        return nullptr;
    for (Node* doc : host->ext->jsDoc)
        for (Node* tag : doc->list)
            if (tag->kind == kind)
                return tag;
    return nullptr;
}

/// The type a "@type" tag gives to "this.x = ...", when the parser did not put it on the assignment itself.
Node* getTypeAnnotationOfAssignment(const Node* assignment)
{
    if (Node* type = getEffectiveTypeAnnotationNode(assignment))
        return type;
    if (!isInJSFile(assignment))
        return nullptr;
    Node* tag = getJSDocTag(assignment, Kind::JSDocTypeTag);
    if (!tag && assignment->parent && assignment->parent->is(Kind::ExpressionStatement))
        tag = getJSDocTag(assignment->parent, Kind::JSDocTypeTag);
    return tag && tag->type ? tag->type->type : static_cast<Node*>(nullptr);
}

/// What Object.defineProperty(x, "name", descriptor) says of the type of the property.
Type* getTypeFromPropertyDescriptor(Checker& c, Node* call)
{
    Type* descriptor = c.checkExpressionCached(call->list[2]);
    if (Type* valueType = c.getTypeOfPropertyOfType(descriptor, intern("value")))
        return valueType;
    if (Type* getter = c.getTypeOfPropertyOfType(descriptor, intern("get")))
        if (Signature* signature = c.getSingleCallSignature(getter))
            return c.getReturnTypeOfSignature(signature);
    if (Type* setter = c.getTypeOfPropertyOfType(descriptor, intern("set")))
        if (Signature* signature = c.getSingleCallSignature(setter))
            return signature->parameters.empty() ? c.anyType : c.getTypeOfSymbol(signature->parameters[0]);
    return c.anyType;
}

/// The assignment that is a declaration: the node itself, or what is around "a.b" on its left side.
Node* getAssignmentOfDeclaration(Node* declaration)
{
    if (declaration->is(Kind::BinaryExpression))
        return declaration;
    if (isAccessExpression(declaration) && declaration->parent && declaration->parent->is(Kind::BinaryExpression) &&
        declaration->parent->expression == declaration)
        return declaration->parent;
    return nullptr;
}

bool isPrivateWithinAmbient(const Node* node)
{
    return (hasEffectiveModifier(node, ModifierFlags::Private) || isPrivateIdentifierClassElementDeclaration(node)) &&
           (node->flags & NodeFlags::Ambient);
}

bool isArrayLikeType(Checker& c, Type* type)
{
    // A tuple or an array, or anything (but null and undefined) that can be used as one.
    return c.isArrayType(type) ||
           (!(type->flags & TypeFlags::Nullable) && c.isTypeAssignableTo(type, c.anyReadonlyArrayType));
}

bool isEmptyArrayLiteralType(Checker& c, Type* type)
{
    Type* elementType = c.getElementTypeOfArrayType(type);
    return elementType && elementType == (c.strictNullChecks ? c.implicitNeverType : c.undefinedWideningType);
}

bool isNullOrUndefined(Checker& c, Node* node)
{
    Node* expr = skipParentheses(node);
    return expr->is(Kind::NullKeyword) ||
           (expr->is(Kind::Identifier) && c.getResolvedSymbol(expr) == c.undefinedSymbol);
}

bool isEmptyArrayLiteral(Node* node)
{
    Node* expr = skipParentheses(node);
    return expr->is(Kind::ArrayLiteralExpression) && expr->list.empty();
}

Type* getLiteralTypeFromPropertyName(Checker& c, Node* name)
{
    if (name->is(Kind::PrivateIdentifier))
        return c.neverType;
    if (name->is(Kind::NumericLiteral))
        return c.getRegularTypeOfLiteralType(c.checkExpression(name));
    if (name->is(Kind::ComputedPropertyName))
        return c.getRegularTypeOfLiteralType(c.checkComputedPropertyName(name));
    if (Atom propertyName = getPropertyNameForPropertyNameNode(name))
        return c.getStringLiteralType(propertyName);
    if (isExpression(name))
        return c.getRegularTypeOfLiteralType(c.checkExpression(name));
    return c.neverType;
}

/// "getLiteralPropertyNameText": the text of a name that is a literal, or null.
Atom getLiteralPropertyNameText(Checker& c, Node* name)
{
    Type* type = getLiteralTypeFromPropertyName(c, name);
    return type->flags & (TypeFlags::StringLiteral | TypeFlags::NumberLiteral) ? c.getPropertyNameFromType(type)
                                                                               : nullptr;
}

Atom getDestructuringPropertyName(Checker& c, Node* node)
{
    Node* parent = node->parent;
    if (node->is(Kind::BindingElement) && parent->is(Kind::ObjectBindingPattern))
        return getLiteralPropertyNameText(c, node->expression ? node->expression : node->name);
    if (node->is(Kind::PropertyAssignment) || node->is(Kind::ShorthandPropertyAssignment))
        return getLiteralPropertyNameText(c, node->name);
    return intern(std::to_string(indexOf(parent->list, node)));
}

Node* getSyntheticElementAccess(Checker& c, Node* node);

Node* getParentElementAccess(Checker& c, Node* node)
{
    Node* ancestor = node->parent->parent;
    switch (ancestor->kind) {
        case Kind::BindingElement:
        case Kind::PropertyAssignment: return getSyntheticElementAccess(c, ancestor);
        case Kind::ArrayLiteralExpression: return getSyntheticElementAccess(c, node->parent);
        case Kind::VariableDeclaration:
        case Kind::BinaryExpression: return ancestor->initializer;
        default: return nullptr;
    }
}

/// The access "x[name]" that a part of a destructuring pattern stands for, so that narrowings of "x.name" count for it.
Node* getSyntheticElementAccess(Checker& c, Node* node)
{
    Node* parentAccess = getParentElementAccess(c, node);
    if (!parentAccess || !parentAccess->flowNode)
        return nullptr;
    Atom propName = getDestructuringPropertyName(c, node);
    if (!propName)
        return nullptr;
    const auto make = [&](Kind kind) {
        Node* n = c.arena.make<Node>();
        n->kind = kind;
        n->flags = NodeFlags::Synthesized;
        n->pos = node->pos;
        n->end = node->end;
        return n;
    };
    Node* literal = make(Kind::StringLiteral);
    literal->text = propName;
    Node* lhsExpr = parentAccess;
    if (!isLeftHandSideExpression(parentAccess)) {
        lhsExpr = make(Kind::ParenthesizedExpression);
        lhsExpr->expression = parentAccess;
    }
    Node* result = make(Kind::ElementAccessExpression);
    result->expression = lhsExpr;
    result->initializer = literal;
    literal->parent = result;
    result->parent = node;
    // The parent of the program's own expression stays what it is: trees are shared between threads.
    if (lhsExpr != parentAccess)
        lhsExpr->parent = result;
    result->flowNode = parentAccess->flowNode;
    return result;
}

Type* getFlowTypeOfDestructuring(Checker& c, Node* node, Type* declaredType)
{
    Node* reference = getSyntheticElementAccess(c, node);
    return reference ? c.getFlowTypeOfReference(reference, declaredType) : declaredType;
}

Type* checkPropertyAssignment(Checker& c, Node* node)
{
    if (node->name->is(Kind::ComputedPropertyName))
        c.checkComputedPropertyName(node->name);
    return c.checkExpressionForMutableDeclaration(node->initializer, CheckMode::Normal);
}

Type* checkObjectLiteralMethod(Checker& c, Node* node)
{
    c.checkGrammarMethod(node);
    if (node->name->is(Kind::ComputedPropertyName))
        c.checkComputedPropertyName(node->name);
    Type* uninstantiatedType = c.checkFunctionExpressionOrObjectLiteralMethod(node, CheckMode::Normal);
    return c.instantiateTypeWithSingleGenericCallSignature(node, uninstantiatedType, CheckMode::Normal);
}

bool isSpreadArgument(const Node* arg)
{
    return arg && (arg->is(Kind::SpreadElement) || arg->is(Kind::SyntheticExpression));
}

/// getSpreadArgumentType with "any" as the type of the rest parameter: for the arguments of a function that is called at
/// once, "((...args) => {})(1, 2)".
Type* getSpreadArgumentType(Checker& c, const PoolVector<Node*>& args, std::size_t index)
{
    const auto isSpread = [&](Node* arg) {
        return isSpreadArgument(arg) && (arg->is(Kind::SpreadElement) || c.getNodeLinks(arg).extra().isSpread);
    };
    const auto elementOfSpread = [&](Node* arg, Type* spreadType) {
        return c.checkIteratedTypeOrElementType(Checker::IterationUse::Spread, spreadType, c.undefinedType,
                                                arg->is(Kind::SpreadElement) ? arg->expression : arg);
    };
    const std::size_t argCount = args.size();
    if (argCount > 0 && index >= argCount - 1) {
        // We are inferring from a spread expression in the last argument position, i.e. both the parameter and the
        // argument are "...x" forms.
        Node* arg = args[argCount - 1];
        if (isSpread(arg)) {
            Type* spreadType =
                arg->is(Kind::SyntheticExpression)
                    ? c.getNodeLinks(arg).extra().type
                    : c.checkExpressionWithContextualType(arg->expression, c.anyType, nullptr, CheckMode::Normal);
            if (isArrayLikeType(c, spreadType))
                return c.mapType(spreadType, [&](Type* t) -> Type* {
                    if (t->flags & (TypeFlags::Any | TypeFlags::Instantiable) || c.isMutableArrayOrTuple(t))
                        return t;
                    if (c.isTupleType(t)) {
                        auto* target = static_cast<TupleType*>(c.getTargetOfReference(t));
                        return c.createTupleType(c.getTypeArguments(t), &target->elementFlags, false,
                                                 target->labeledElementDeclarations);
                    }
                    const PoolVector<std::uint32_t> variadic{ElementFlags::Variadic};
                    return c.createTupleType({t}, &variadic);
                });
            return c.createArrayType(elementOfSpread(arg, spreadType));
        }
    }
    TypeVec types;
    PoolVector<std::uint32_t> flags;
    PoolVector<Node*> names;
    for (std::size_t i = index; i < argCount; ++i) {
        Node* arg = args[i];
        if (isSpread(arg)) {
            Type* spreadType =
                arg->is(Kind::SyntheticExpression) ? c.getNodeLinks(arg).extra().type : c.checkExpression(arg->expression);
            if (isArrayLikeType(c, spreadType)) {
                types.push_back(spreadType);
                flags.push_back(ElementFlags::Variadic);
            } else {
                types.push_back(elementOfSpread(arg, spreadType));
                flags.push_back(ElementFlags::Rest);
            }
        } else {
            types.push_back(c.getWidenedLiteralType(
                c.checkExpressionWithContextualType(arg, c.anyType, nullptr, CheckMode::Normal)));
            flags.push_back(ElementFlags::Required);
        }
        names.push_back(arg->is(Kind::SyntheticExpression) ? c.getNodeLinks(arg).extra().tupleNameSource : nullptr);
    }
    return c.createTupleType(types, &flags, false, names);
}

/// The type a parameter without annotation gets from where its function is used, or null.
Type* getContextuallyTypedParameterType(Checker& c, Node* parameter)
{
    Node* func = parameter->parent;
    if (!c.isContextSensitiveFunctionOrObjectLiteralMethod(func))
        return nullptr;
    Node* iife = getImmediatelyInvokedFunctionExpression(func);
    if (iife && iife->list.present()) {
        const PoolVector<Node*> args = c.getEffectiveCallArguments(iife);
        const std::size_t indexOfParameter = std::size_t(indexOf(func->list, parameter));
        if (parameter->token)
            return getSpreadArgumentType(c, args, indexOfParameter);
        NodeLinks& links = c.getNodeLinks(iife);
        Signature* cached = links.resolvedSignature;
        links.resolvedSignature = c.anySignature;
        Type* type = indexOfParameter < args.size() ? c.getWidenedLiteralType(c.checkExpression(args[indexOfParameter]))
                     : parameter->initializer       ? nullptr
                                                    : c.undefinedWideningType;
        links.resolvedSignature = cached;
        return type;
    }
    if (Signature* contextualSignature = c.getContextualSignature(func)) {
        const int index = indexOf(func->list, parameter) - (getThisParameter(func) ? 1 : 0);
        return parameter->token && func->list.back() == parameter ? c.getRestTypeAtPosition(contextualSignature, index)
                                                                  : c.tryGetTypeAtPosition(contextualSignature, index);
    }
    return nullptr;
}

/// In a JavaScript file: what the function type of "@type" before a function says of a parameter.
Type* getParameterTypeOfTypeTag(Checker& c, Node* func, Node* parameter)
{
    Signature* signature = c.getSignatureOfTypeTag(func);
    if (!signature)
        return nullptr;
    const int pos = indexOf(func->list, parameter);
    return parameter->token ? c.getRestTypeAtPosition(signature, pos) : c.getTypeAtPosition(signature, pos);
}

bool isSpreadableProperty(Symbol* prop)
{
    for (Node* declaration : prop->declarations)
        if (isPrivateIdentifierClassElementDeclaration(declaration))
            return false;
    if (!(prop->flags & (SymbolFlags::Method | SymbolFlags::GetAccessor | SymbolFlags::SetAccessor)))
        return true;
    for (Node* declaration : prop->declarations)
        if (isClassLike(declaration->parent))
            return false;
    return true;
}

bool isParameterOfContextSensitiveSignature(Checker& c, Symbol* symbol)
{
    Node* decl = symbol->valueDeclaration;
    if (!decl)
        return false;
    if (decl->is(Kind::BindingElement))
        decl = walkUpBindingElementsAndPatterns(decl);
    return decl->is(Kind::Parameter) && c.isContextSensitiveFunctionOrObjectLiteralMethod(decl->parent);
}

bool isGlobalSymbolConstructor(Checker& c, Node* node)
{
    Symbol* symbol = c.getSymbolOfDeclaration(node);
    Symbol* globalSymbol = c.getGlobalESSymbolConstructorTypeSymbol(false);
    return globalSymbol && symbol && symbol == globalSymbol;
}

Type* getTypeOfParameter(Checker& c, Symbol* symbol)
{
    const Node* declaration = symbol->valueDeclaration;
    return c.addOptionality(c.getTypeOfSymbol(symbol), false,
                            declaration && (hasInitializer(declaration) || isOptionalDeclaration(declaration)));
}

/// True when "reference" is somewhere in "node", but not in a function there.
bool containsReference(Checker& c, Node* node, Node* reference)
{
    return c.isMatchingReference(reference, node) ||
           (!isFunctionLike(node) && forEachChild(node, [&](Node* child) { return containsReference(c, child, reference); }));
}

/// "const f = () => {}; f.x = 1": when the binder put "x" on the variable, the symbol of the function with it added.
Symbol* mergeExpandoOfInitializer(Checker& c, Symbol* symbol)
{
    Node* node = symbol->valueDeclaration;
    if (!node || !(isFunctionExpressionOrArrowFunction(node) || node->is(Kind::ClassExpression)))
        return symbol;
    Node* variable = node->parent;
    if (!variable || !variable->is(Kind::VariableDeclaration) || variable->initializer != node ||
        (!isInJSFile(node) && !(isVarConstLike(variable) && isFunctionLikeDeclaration(node))))
        return symbol;
    Symbol* expando = c.getSymbolOfDeclaration(variable);
    if (!expando || expando == symbol || !expando->exports || expando->exports->empty())
        return symbol;
    Symbol* merged = symbol->flags & SymbolFlags::Transient ? symbol : c.cloneSymbol(symbol);
    if (!merged->exports)
        merged->exports = c.createSymbolTable();
    c.mergeSymbolTable(merged->exports, expando->exports);
    return merged;
}

}  // namespace local
}  // namespace

// ------------------------------------------------------------------ binding patterns ---

/// The type of the parent of a binding element: what is known already, else what its declaration says.
Type* Checker::getTypeForBindingElementParent(Node* node, std::uint32_t checkMode)
{
    if (checkMode != CheckMode::Normal)
        return getTypeForVariableLikeDeclaration(node, false, checkMode);
    // (A type that was found before may have the "undefined" of an optional parameter.)
    if (Symbol* symbol = getSymbolOfDeclaration(node))
        if (Type* type = getSymbolLinks(symbol).type; type && !(strictNullChecks && isOptionalDeclaration(node)))
            return type;
    return getTypeForVariableLikeDeclaration(node, false, checkMode);
}

Type* Checker::getRestType(Type* source, const PoolVector<Node*>& properties, Symbol* symbol)
{
    source = filterType(source, [](Type* t) { return !(t->flags & TypeFlags::Nullable); });
    if (source->flags & TypeFlags::Never)
        return emptyObjectType;
    if (source->flags & TypeFlags::Union)
        return mapType(source, [&](Type* t) { return getRestType(t, properties, symbol); });
    TypeVec omittedKeys;
    for (Node* property : properties)
        omittedKeys.push_back(local::getLiteralTypeFromPropertyName(*this, property));
    Type* omitKeyType = getUnionType(omittedKeys);
    SymbolVec spreadableProperties;
    TypeVec unspreadableToRestKeys;
    for (Symbol* prop : getPropertiesOfType(source)) {
        Type* literalTypeFromProperty = getLiteralTypeFromProperty(prop, TypeFlags::StringOrNumberLiteralOrUnique);
        if (!isTypeAssignableTo(literalTypeFromProperty, omitKeyType) &&
            !(getDeclarationModifierFlagsFromSymbol(prop) & (ModifierFlags::Private | ModifierFlags::Protected)) &&
            local::isSpreadableProperty(prop))
            spreadableProperties.push_back(prop);
        else
            unspreadableToRestKeys.push_back(literalTypeFromProperty);
    }
    if (isGenericObjectType(source) || isGenericIndexType(omitKeyType)) {
        if (!unspreadableToRestKeys.empty()) {
            // Properties that cannot be spread into the rest type (getters, methods of classes) are left out here as they
            // are for a type that is not generic.
            TypeVec all{omitKeyType};
            all.insert(all.end(), unspreadableToRestKeys.begin(), unspreadableToRestKeys.end());
            omitKeyType = getUnionType(all);
        }
        if (omitKeyType->flags & TypeFlags::Never)
            return source;
        Symbol* omitTypeAlias = getGlobalOmitSymbol();
        if (!omitTypeAlias)
            return errorType;
        const TypeVec typeArguments{source, omitKeyType};
        return getTypeAliasInstantiation(omitTypeAlias, &typeArguments);
    }
    SymbolTable* members = createSymbolTable();
    for (Symbol* prop : spreadableProperties)
        members->set(prop->escapedName, getSpreadSymbol(prop, false));
    ObjectType* result = createAnonymousType(symbol, members, {}, {}, getIndexInfosOfType(source));
    result->objectFlags |= ObjectFlags::ObjectRestType;
    return result;
}

Type* Checker::getTypeForBindingElement(Node* declaration)
{
    const std::uint32_t checkMode = declaration->token ? CheckMode::RestBindingElement : CheckMode::Normal;
    Type* parentType = getTypeForBindingElementParent(declaration->parent->parent, checkMode);
    return parentType ? getBindingElementTypeFromParentType(declaration, parentType, false) : nullptr;
}

Type* Checker::getBindingElementTypeFromParentType(Node* declaration, Type* parentType, bool noTupleBoundsCheck)
{
    // If an any type was inferred for parent, infer that for the binding element
    if (isTypeAny(parentType))
        return parentType;
    Node* pattern = declaration->parent;
    if (strictNullChecks && (declaration->flags & NodeFlags::Ambient) && isPartOfParameterDeclaration(declaration)) {
        // Relax null check on ambient destructuring parameters, since the parameters have no implementation and are just
        // documentation
        parentType = getNonNullableType(parentType);
    } else if (strictNullChecks && pattern->parent->initializer &&
               !hasTypeFacts(getTypeOfInitializer(pattern->parent->initializer), TypeFacts::EQUndefined)) {
        // Filter "undefined" from the type we check against if the parent has an initializer and that initializer is not
        // possibly "undefined"
        parentType = getTypeWithFacts(parentType, TypeFacts::NEUndefined);
    }
    const std::uint32_t accessFlags = AccessFlags::ExpressionPosition |
                                      (noTupleBoundsCheck || declaration->initializer ? AccessFlags::AllowMissing : 0u);
    Type* type;
    if (pattern->is(Kind::ObjectBindingPattern)) {
        if (declaration->token) {
            parentType = getReducedType(parentType);
            if ((parentType->flags & TypeFlags::Unknown) || !isValidSpreadType(parentType)) {
                error(declaration, Diagnostics::Rest_types_may_only_be_created_from_object_types);
                return errorType;
            }
            PoolVector<Node*> literalMembers;
            for (Node* element : pattern->list)
                if (!element->token)
                    literalMembers.push_back(element->expression ? element->expression : element->name);
            type = getRestType(parentType, literalMembers, declaration->symbol);
        } else {
            // Use explicitly specified property name ({ p: xxx } form), or otherwise the implied name ({ p } form)
            Node* name = declaration->expression ? declaration->expression : declaration->name;
            Type* indexType = local::getLiteralTypeFromPropertyName(*this, name);
            Type* declaredType = getIndexedAccessType(parentType, indexType, accessFlags, name);
            type = local::getFlowTypeOfDestructuring(*this, declaration, declaredType);
        }
    } else {
        // This elementType will be used if the specific property corresponding to this index is not present (aka the tuple
        // element property). This call also checks that the parentType is in fact an iterable or array (depending on target
        // language).
        Type* elementType = checkIteratedTypeOrElementType(
            IterationUse::Destructuring | (declaration->token ? 0u : IterationUse::PossiblyOutOfBounds), parentType,
            undefinedType, pattern);
        const int index = local::indexOf(pattern->list, declaration);
        if (declaration->token) {
            // If the parent is a tuple type, the rest element has a tuple type of the remaining tuple element types.
            // Otherwise, the rest element has an array type with same element type as the parent type.
            Type* baseConstraint = mapType(parentType, [&](Type* t) {
                return t->flags & TypeFlags::InstantiableNonPrimitive ? getBaseConstraintOrType(t) : t;
            });
            type = everyType(baseConstraint, [&](Type* t) { return isTupleType(t); })
                       ? mapType(baseConstraint, [&](Type* t) { return sliceTupleType(t, index); })
                       : createArrayType(elementType);
        } else if (local::isArrayLikeType(*this, parentType)) {
            Type* indexType = getNumberLiteralType(index);
            Type* declaredType = getIndexedAccessTypeOrUndefined(parentType, indexType, accessFlags, declaration->name);
            type = local::getFlowTypeOfDestructuring(*this, declaration, declaredType ? declaredType : errorType);
        } else {
            type = elementType;
        }
    }
    if (!declaration->initializer)
        return type;
    if (getEffectiveTypeAnnotationNode(walkUpBindingElementsAndPatterns(declaration))) {
        // In strict null checking mode, if a default value of a non-undefined type is specified, remove undefined from the
        // final type.
        return strictNullChecks && !hasTypeFacts(checkDeclarationInitializer(declaration, CheckMode::Normal),
                                                 TypeFacts::IsUndefined)
                   ? getNonUndefinedType(type)
                   : type;
    }
    Type* nonUndefined = getNonUndefinedType(type);
    return widenTypeInferredFromInitializer(
        declaration, getUnionType({nonUndefined, checkDeclarationInitializer(declaration, CheckMode::Normal)},
                                  UnionReduction::Subtype));
}

Type* Checker::getTypeOfInitializer(Node* initializer)
{
    // Return the cached type if one is available. If the type of the variable was inferred from its initializer, we'll
    // already have cached the type. Otherwise we compute it now without caching such that transient types are reflected.
    Type* resolved = getNodeLinks(initializer).resolvedType;
    return resolved ? resolved : getTypeOfExpression(initializer);
}

/// The type implied by one element of a binding pattern, without its parent.
Type* Checker::getTypeFromBindingElement(Node* element, bool includePatternInType, bool reportErrors)
{
    if (element->initializer) {
        // The type implied by a binding pattern is independent of context, so we check the initializer with no contextual
        // type or, if the element itself is a binding pattern, with the type implied by that binding pattern.
        Type* contextualType =
            isBindingPattern(element->name) ? getTypeFromBindingPattern(element->name, true, false) : unknownType;
        return addOptionality(getWidenedLiteralTypeForInitializer(
            element, checkDeclarationInitializer(element, CheckMode::Normal, contextualType)));
    }
    if (isBindingPattern(element->name))
        return getTypeFromBindingPattern(element->name, includePatternInType, reportErrors);
    if (reportErrors && !declarationBelongsToPrivateAmbientMember(element))
        reportImplicitAny(element, anyType);
    // When we're including the pattern in the type (meaning we're obtaining a contextual type), we use a non-inferrable any
    // type. Inference will never directly infer this type, but it is possible to infer a type that contains it, e.g. for a
    // binding pattern like [foo] or { foo }. In such cases, widening of the binding pattern type substitutes a regular any
    // for the non-inferrable any.
    return includePatternInType ? nonInferrableAnyType : anyType;
}

Type* Checker::getTypeFromObjectBindingPattern(Node* pattern, bool includePatternInType, bool reportErrors)
{
    SymbolTable* members = createSymbolTable();
    IndexInfoVec indexInfos;
    std::uint32_t objectFlags = ObjectFlags::ObjectLiteral | ObjectFlags::ContainsObjectOrArrayLiteral;
    for (Node* e : pattern->list) {
        if (e->token) {
            indexInfos = {createIndexInfo(stringType, anyType, false)};
            continue;
        }
        Type* exprType = local::getLiteralTypeFromPropertyName(*this, e->expression ? e->expression : e->name);
        if (!(exprType->flags & TypeFlags::StringOrNumberLiteralOrUnique)) {
            // do not include computed properties in the implied type
            objectFlags |= ObjectFlags::ObjectLiteralPatternWithComputedProperties;
            continue;
        }
        Atom text = getPropertyNameFromType(exprType);
        Symbol* symbol = createSymbol(SymbolFlags::Property | (e->initializer ? SymbolFlags::Optional : 0u), text);
        getSymbolLinks(symbol).type = getTypeFromBindingElement(e, includePatternInType, reportErrors);
        members->set(text, symbol);
    }
    ObjectType* result = createAnonymousType(nullptr, members, {}, {}, std::move(indexInfos));
    result->objectFlags |= objectFlags;
    if (includePatternInType) {
        result->extra.write().pattern = pattern;
        result->objectFlags |= ObjectFlags::ContainsObjectOrArrayLiteral;
    }
    return result;
}

Type* Checker::getTypeFromArrayBindingPattern(Node* pattern, bool includePatternInType, bool reportErrors)
{
    const NodeList elements = pattern->list;
    Node* lastElement = elements.empty() ? nullptr : elements.back();
    Node* restElement =
        lastElement && lastElement->is(Kind::BindingElement) && lastElement->token ? lastElement : nullptr;
    if (elements.empty() || (elements.size() == 1 && restElement))
        return languageVersion >= ScriptTarget::ES2015
                   ? createTypeFromGenericGlobalType(getGlobalIterableType(true), {anyType, voidType, undefinedType})
                   : anyArrayType;
    TypeVec elementTypes;
    std::size_t minLength = 0;
    for (std::size_t i = 0; i < elements.size(); ++i) {
        Node* e = elements[i];
        const bool omitted = e->is(Kind::OmittedExpression);
        elementTypes.push_back(omitted ? anyType : getTypeFromBindingElement(e, includePatternInType, reportErrors));
        if (e != restElement && !omitted && !e->initializer)
            minLength = i + 1;
    }
    PoolVector<std::uint32_t> elementFlags;
    for (std::size_t i = 0; i < elements.size(); ++i)
        elementFlags.push_back(elements[i] == restElement ? ElementFlags::Rest
                               : i >= minLength           ? ElementFlags::Optional
                                                          : ElementFlags::Required);
    Type* result = createTupleType(elementTypes, &elementFlags);
    if (includePatternInType) {
        // cloneTypeReference: the pattern belongs to this type alone.
        auto* source = static_cast<TypeReference*>(result);
        auto* clone = arena.make<TypeReference>();
        createTypeWithId(clone, source->flags);
        clone->symbol = source->symbol;
        clone->target = source->target;
        clone->resolvedTypeArguments = source->resolvedTypeArguments;
        clone->extra.write().pattern = pattern;
        clone->objectFlags =
            (source->objectFlags & ~ObjectFlags::MembersResolved) | ObjectFlags::ContainsObjectOrArrayLiteral;
        return clone;
    }
    return result;
}

// Return the type implied by a binding pattern. This is the type implied purely by the binding pattern itself and without
// regard to its context (i.e. without regard any type annotation or initializer associated with the declaration in which the
// binding pattern is contained). For example, the implied type of [x, y] is [any, any] and the implied type of { x, y: z = 1 }
// is { x: any; y: number; }. The type implied by a binding pattern is used as the contextual type of an initializer
// associated with the binding pattern. Also, for a destructuring parameter with no type annotation or initializer, the type
// implied by the binding pattern becomes the type of the parameter.
Type* Checker::getTypeFromBindingPattern(Node* pattern, bool includePatternInType, bool reportErrors)
{
    if (includePatternInType)
        contextualBindingPatterns.push_back(pattern);
    Type* result = pattern->is(Kind::ObjectBindingPattern)
                       ? getTypeFromObjectBindingPattern(pattern, includePatternInType, reportErrors)
                       : getTypeFromArrayBindingPattern(pattern, includePatternInType, reportErrors);
    if (includePatternInType)
        contextualBindingPatterns.pop_back();
    return result;
}

// ------------------------------------------------------------------ variables, parameters, properties ---

Type* Checker::addOptionality(Type* type, bool isProperty, bool isOptional)
{
    return strictNullChecks && isOptional ? getOptionalType(type, isProperty) : type;
}

Type* Checker::tryGetTypeFromEffectiveTypeNode(Node* node)
{
    Node* typeNode = getEffectiveTypeAnnotationNode(node);
    return typeNode ? getTypeFromTypeNode(typeNode) : nullptr;
}

bool Checker::declarationBelongsToPrivateAmbientMember(const Node* declaration)
{
    const Node* root = getRootDeclaration(const_cast<Node*>(declaration));
    return local::isPrivateWithinAmbient(root->is(Kind::Parameter) ? root->parent : root);
}

/// The type of a variable, parameter, property or binding element as its declaration says or implies it. Null: nothing is
/// written and nothing can be inferred.
Type* Checker::getTypeForVariableLikeDeclaration(Node* declaration, bool includeOptionality, std::uint32_t checkMode)
{
    if (declaration->is(Kind::VariableDeclaration) && declaration->parent->parent->is(Kind::ForInStatement)) {
        // A variable declared in a for..in statement is of type string, or of type keyof T when the right hand expression is
        // of a type parameter type.
        Type* rightType = checkExpression(declaration->parent->parent->expression, checkMode);
        if (hasTypeFacts(rightType, TypeFacts::IsUndefinedOrNull))
            rightType = getNonNullableType(rightType);
        Type* indexType = getIndexType(rightType);
        return indexType->flags & (TypeFlags::TypeParameter | TypeFlags::Index) ? getExtractStringType(indexType)
                                                                                : stringType;
    }
    if (declaration->is(Kind::VariableDeclaration) && declaration->parent->parent->is(Kind::ForOfStatement)) {
        // checkRightHandSideOfForOf will return undefined if the for-of expression type was missing properties/signatures
        // required to get its iteratedType (like [Symbol.iterator] or next). This may be because we accessed properties from
        // anyType, or it may have led to an error inside getElementTypeOfIterable.
        Type* type = checkRightHandSideOfForOf(declaration->parent->parent);
        return type ? type : anyType;
    }
    if (isBindingPattern(declaration->parent))
        return getTypeForBindingElement(declaration);

    const bool isProperty = (declaration->is(Kind::PropertyDeclaration) && !hasAccessorModifier(declaration)) ||
                            declaration->is(Kind::PropertySignature);
    const bool isOptional = includeOptionality && isOptionalDeclaration(declaration);

    // Use type from type annotation if one is present
    Type* declaredType = tryGetTypeFromEffectiveTypeNode(declaration);
    if (isCatchClauseVariableDeclarationOrBindingElement(declaration)) {
        // If the catch clause is explicitly annotated with any or unknown, accept it, otherwise error.
        if (declaredType)
            return declaredType->flags & TypeFlags::AnyOrUnknown ? declaredType : errorType;
        // If the catch clause is not explicitly annotated, treat it as though it were explicitly annotated with unknown or
        // any, depending on useUnknownInCatchVariables.
        return useUnknownInCatchVariables ? unknownType : anyType;
    }
    if (declaredType)
        return addOptionality(declaredType, isProperty, isOptional);

    if (noImplicitAny && declaration->is(Kind::VariableDeclaration) &&
        !isBindingPattern(declaration->name) && !(getCombinedModifierFlags(declaration) & ModifierFlags::Export) &&
        !(declaration->flags & NodeFlags::Ambient)) {
        // If --noImplicitAny is on (since TypeScript 7 also in JavaScript files), use control flow tracked 'any' type for
        // non-ambient, non-exported var or variable with no initializer or a 'null' or 'undefined' initializer.
        if (!(getCombinedNodeFlags(declaration) & NodeFlags::Constant) &&
            (!declaration->initializer || local::isNullOrUndefined(*this, declaration->initializer)))
            return autoType;
        // Use control flow tracked 'any[]' type for non-ambient, non-exported variables with an empty array literal
        // initializer.
        if (declaration->initializer && local::isEmptyArrayLiteral(declaration->initializer))
            return autoArrayType;
    }

    if (declaration->is(Kind::Parameter)) {
        // parameters of function types defined in JSDoc don't have symbols
        if (!declaration->symbol)
            return nullptr;
        Node* func = declaration->parent;
        // For a parameter of a set accessor, use the type of the get accessor if one is present
        if (func->is(Kind::SetAccessor) && hasBindableName(func)) {
            if (Node* getter = getDeclarationOfKind(getSymbolOfDeclaration(func), Kind::GetAccessor)) {
                Signature* getterSignature = getSignatureFromDeclaration(getter);
                Node* thisParameter = getThisParameter(func);
                if (thisParameter && declaration == thisParameter && getterSignature->thisParameter)
                    return getTypeOfSymbol(getterSignature->thisParameter);
                return getReturnTypeOfSignature(getterSignature);
            }
        }
        if (Type* parameterTypeOfTypeTag = local::getParameterTypeOfTypeTag(*this, func, declaration))
            return parameterTypeOfTypeTag;
        // Use contextual parameter type if one is available
        Type* type = declaration->symbol->escapedName == InternalSymbolName::This
                         ? getContextualThisParameterType(func)
                         : local::getContextuallyTypedParameterType(*this, declaration);
        if (type)
            return addOptionality(type, false, isOptional);
    }

    // Use the type of the initializer expression if one is present and the declaration is not a parameter of a contextually
    // typed function
    if (hasOnlyExpressionInitializer(declaration) && declaration->initializer) {
        Type* type = widenTypeInferredFromInitializer(declaration, checkDeclarationInitializer(declaration, checkMode));
        return addOptionality(type, isProperty, isOptional);
    }

    if (declaration->is(Kind::PropertyDeclaration) && noImplicitAny) {
        // We have a property declaration with no type annotation or initializer, in noImplicitAny mode. Use control flow
        // analysis of this.xxx assignments in the constructor or static block to determine its type.
        Type* type = nullptr;
        PoolVector<Node*> staticBlocks;
        Node* constructor = nullptr;
        const bool isStaticProperty = hasStaticModifier(declaration);
        for (Node* member : declaration->parent->list) {
            if (isStaticProperty && member->is(Kind::ClassStaticBlockDeclaration))
                staticBlocks.push_back(member);
            else if (!isStaticProperty && !constructor && member->is(Kind::Constructor) && nodeIsPresent(member->body))
                constructor = member;
        }
        if (constructor)
            type = getFlowTypeInConstructor(declaration->symbol, constructor);
        else if (!staticBlocks.empty())
            type = getFlowTypeInStaticBlocks(declaration->symbol, staticBlocks);
        else if (getEffectiveModifierFlags(declaration) & ModifierFlags::Ambient)
            type = getTypeOfPropertyInBaseClass(declaration->symbol);
        return type ? addOptionality(type, true, isOptional) : nullptr;
    }

    // if a JSX attribute doesn't have an initializer, by default the attribute will have boolean value of true. I.e <Elem attr />
    // is sugar for <Elem attr={true} />
    if (declaration->is(Kind::JsxAttribute))
        return trueType;

    // If the declaration specifies a binding pattern and is not a parameter of a contextually typed function, use the type
    // implied by the binding pattern
    if (isBindingPattern(declaration->name))
        return getTypeFromBindingPattern(declaration->name, false, true);

    // No type specified and nothing can be inferred
    return nullptr;
}

Type* Checker::getWidenedTypeForVariableLikeDeclaration(Node* declaration, bool reportErrors)
{
    return widenTypeForVariableLikeDeclaration(getTypeForVariableLikeDeclaration(declaration, true, CheckMode::Normal),
                                               declaration, reportErrors);
}

Type* Checker::widenTypeForVariableLikeDeclaration(Type* type, Node* declaration, bool reportErrors)
{
    if (type) {
        // Libraries from before "unique symbol" declare the well-known symbols as "symbol".
        if ((type->flags & TypeFlags::ESSymbol) && local::isGlobalSymbolConstructor(*this, declaration->parent))
            type = getESSymbolLikeTypeForNode(declaration);
        if (reportErrors)
            reportErrorsFromWidening(declaration, type);
        // always widen a 'unique symbol' type gotten from somewhere else
        if ((type->flags & TypeFlags::UniqueESSymbol) &&
            (declaration->is(Kind::BindingElement) || !tryGetTypeFromEffectiveTypeNode(declaration)) &&
            type->symbol != getSymbolOfDeclaration(declaration))
            type = esSymbolType;
        return getWidenedType(type);
    }
    // Rest parameters default to type any[], other parameters default to type any
    type = declaration->is(Kind::Parameter) && declaration->token ? anyArrayType : anyType;
    // Report implicit any errors unless this is a private property within an ambient declaration
    if (reportErrors && !declarationBelongsToPrivateAmbientMember(declaration))
        reportImplicitAny(declaration, type);
    return type;
}

Type* Checker::getTypeOfVariableOrParameterOrProperty(Symbol* symbol)
{
    SymbolLinks& links = getSymbolLinks(symbol);
    if (links.type)
        return links.type;
    Type* type = getTypeOfVariableOrParameterOrPropertyWorker(symbol);
    // For a contextually typed parameter it is possible that a type has already been assigned (in
    // assignTypeToParameterAndFixTypeParameters), and we want to preserve this type. In fact, we need to _prefer_ that type,
    // but it won't be assigned until contextual typing is complete, so we need to defer in cases where contextual typing may
    // take place.
    if (!links.type && !local::isParameterOfContextSensitiveSignature(*this, symbol))
        links.type = type;
    // (A type that was found meanwhile, in a circle, is the one that stays.)
    return links.type ? links.type : type;
}

Type* Checker::getTypeOfVariableOrParameterOrPropertyWorker(Symbol* symbol)
{
    // Handle prototype property
    if (symbol->flags & SymbolFlags::Prototype)
        return getTypeOfPrototypeProperty(symbol);
    // CommonsJS require has type any.
    if (symbol == requireSymbol)
        return anyType;
    Node* declaration = symbol->valueDeclaration;
    if (!declaration)
        return errorType;
    if (symbol->flags & SymbolFlags::ModuleExports) {
        // "module" of a CommonJS file, an object with "exports": the exports of the file.
        if (symbol->members)
            return createAnonymousType(symbol, symbol->members, {}, {}, {});
        if (!pushTypeResolution(symbol, TypeSystemPropertyName::Type))
            return getTypeAfterCircularityError(symbol);
        Type* type = getTypeOfSymbol(resolveExternalModuleSymbol(declaration->symbol));
        return popTypeResolution() ? type : getTypeAfterCircularityError(symbol);
    }
    if (declaration->is(Kind::SourceFile) && isJsonSourceFile(getSourceFileOfNode(declaration))) {
        if (declaration->list.empty())
            return emptyObjectType;
        return getWidenedType(getWidenedLiteralType(checkExpression(declaration->list[0]->expression)));
    }

    // Symbol is property of some kind that is merged with something - should use getTypeOfFuncClassEnumModule and not
    // getTypeOfVariableOrParameterOrProperty
    const bool isMergedModule =
        (symbol->flags & SymbolFlags::ValueModule) && !(symbol->flags & SymbolFlags::Assignment);
    // Handle variable, parameter or property
    if (!pushTypeResolution(symbol, TypeSystemPropertyName::Type))
        return isMergedModule ? getTypeOfFuncClassEnumModule(symbol) : getTypeAfterCircularityError(symbol);
    Type* type = nullptr;
    switch (declaration->kind) {
        case Kind::Parameter:
        case Kind::PropertyDeclaration:
        case Kind::PropertySignature:
        case Kind::VariableDeclaration:
        case Kind::BindingElement: type = getWidenedTypeForVariableLikeDeclaration(declaration, true); break;
        case Kind::ExportAssignment:
            type = tryGetTypeFromEffectiveTypeNode(declaration);
            type = widenTypeForVariableLikeDeclaration(type ? type : checkExpressionCached(declaration->expression),
                                                       declaration, false);
            break;
        case Kind::BinaryExpression:
        case Kind::CallExpression: type = getWidenedTypeForAssignmentDeclaration(symbol); break;
        case Kind::PropertyAssignment:
            type = tryGetTypeFromEffectiveTypeNode(declaration);
            if (!type)
                type = local::checkPropertyAssignment(*this, declaration);
            break;
        case Kind::JsxAttribute:
            type = declaration->initializer
                       ? checkExpressionForMutableDeclaration(declaration->initializer, CheckMode::Normal)
                       : trueType;
            break;
        case Kind::ShorthandPropertyAssignment:
            type = tryGetTypeFromEffectiveTypeNode(declaration);
            if (!type)
                type = checkExpressionForMutableDeclaration(declaration->name, CheckMode::Normal);
            break;
        case Kind::EnumDeclaration: type = getTypeOfFuncClassEnumModule(symbol); break;
        case Kind::EnumMember: type = getTypeOfEnumMember(symbol); break;
        default:
            if (isObjectLiteralMethod(declaration)) {
                type = local::checkObjectLiteralMethod(*this, declaration);
            } else if (symbol->flags & (SymbolFlags::Function | SymbolFlags::Method | SymbolFlags::Class |
                                        SymbolFlags::Enum | SymbolFlags::ValueModule)) {
                type = getTypeOfFuncClassEnumModule(symbol);
            } else if (local::getAssignmentOfDeclaration(declaration)) {
                type = getWidenedTypeForAssignmentDeclaration(symbol);
            } else {
                type = tryGetTypeFromEffectiveTypeNode(declaration);
                if (!type)
                    type = anyType;
            }
            break;
    }
    if (!popTypeResolution())
        return isMergedModule ? getTypeOfFuncClassEnumModule(symbol) : getTypeAfterCircularityError(symbol);
    return type;
}

void Checker::reportCircularityError(Symbol* symbol)
{
    Node* declaration = symbol->valueDeclaration;
    if (declaration) {
        // Check if variable has type annotation that circularly references the variable itself
        if (getEffectiveTypeAnnotationNode(declaration)) {
            error(declaration, Diagnostics::_0_is_referenced_directly_or_indirectly_in_its_own_type_annotation,
                  {symbolToString(symbol)});
            return;
        }
        // Check if variable has initializer that circularly references the variable itself
        if (noImplicitAny && (!declaration->is(Kind::Parameter) || declaration->initializer))
            error(
                declaration,
                Diagnostics::
                    _0_implicitly_has_type_any_because_it_does_not_have_a_type_annotation_and_is_referenced_directly_or_indirectly_in_its_own_initializer,
                {symbolToString(symbol)});
    } else if (symbol->flags & SymbolFlags::Alias) {
        if (Node* node = getDeclarationOfAliasSymbol(symbol))
            error(node, Diagnostics::Circular_definition_of_import_alias_0, {symbolToString(symbol)});
    }
    // Circularities could also result from parameters in function expressions that end up having themselves as contextual
    // types following type argument inference. In those cases we have already reported an implicit any error so we don't
    // report anything here.
}

/// What reportCircularityError returns in TypeScript.
Type* Checker::getTypeAfterCircularityError(Symbol* symbol)
{
    reportCircularityError(symbol);
    return symbol->valueDeclaration && getEffectiveTypeAnnotationNode(symbol->valueDeclaration) ? errorType : anyType;
}

// ------------------------------------------------------------------ assignments that declare ---

/// The constructor in which one of the assignments "this.x = ..." of a JavaScript class is.
Node* Checker::getDeclaringConstructor(Symbol* symbol)
{
    for (Node* declaration : symbol->declarations) {
        Node* container = getThisContainer(declaration, false, false);
        if (container && container->is(Kind::Constructor))
            return container;
    }
    return nullptr;
}

/// True when all declarations are "this.x = ..." without a type, and at least one of them is in a constructor.
bool Checker::isConstructorDeclaredProperty(Symbol* symbol)
{
    if (!symbol->valueDeclaration || !symbol->valueDeclaration->is(Kind::BinaryExpression))
        return false;
    SymbolLinks& links = getSymbolLinks(symbol);
    if (!links.extra().isConstructorDeclaredPropertyComputed) {
        links.writeExtra().isConstructorDeclaredPropertyComputed = true;
        bool result = getDeclaringConstructor(symbol) != nullptr;
        for (Node* declaration : symbol->declarations) {
            if (!result)
                break;
            result = declaration->is(Kind::BinaryExpression) &&
                     getAssignmentDeclarationKind(declaration) == AssignmentDeclarationKind::ThisProperty &&
                     (!declaration->expression->is(Kind::ElementAccessExpression) ||
                      isStringOrNumericLiteralLike(declaration->expression->initializer)) &&
                     !local::getTypeAnnotationOfAssignment(declaration);
        }
        links.writeExtra().isConstructorDeclaredProperty = result;
    }
    return links.extra().isConstructorDeclaredProperty;
}

Type* Checker::getTypeOfPropertyInBaseClass(Symbol* property)
{
    Symbol* parent = property->parent ? getParentOfSymbol(property) : nullptr;
    if (!parent || !(parent->flags & SymbolFlags::Class))
        return nullptr;
    const TypeVec& baseTypes = getBaseTypes(getDeclaredTypeOfClassOrInterface(parent));
    return baseTypes.empty() ? nullptr : getTypeOfPropertyOfType(baseTypes[0], property->escapedName);
}

/// The type of what is declared by assignments: "f.x = 1" after a function, "this.x = 1" and "exports.x = 1" in JavaScript.
Type* Checker::getWidenedTypeForAssignmentDeclaration(Symbol* symbol)
{
    bool allThis = symbol->valueDeclaration && symbol->valueDeclaration->is(Kind::BinaryExpression);
    bool definedInConstructor = false, definedInMethod = false;
    Node* annotation = nullptr;
    PoolVector<Node*> assignments;
    for (Node* declaration : symbol->declarations) {
        Node* assignment = local::getAssignmentOfDeclaration(declaration);
        if (!assignment) {
            if (declaration->is(Kind::CallExpression))
                assignments.push_back(declaration);
            allThis = false;
            continue;
        }
        assignments.push_back(assignment);
        if (!annotation)
            annotation = local::getTypeAnnotationOfAssignment(assignment);
        Node* left = assignment->expression;
        if (getAssignmentDeclarationKind(assignment) == AssignmentDeclarationKind::ThisProperty &&
            (!left->is(Kind::ElementAccessExpression) || isStringOrNumericLiteralLike(left->initializer))) {
            Node* container = getThisContainer(assignment, false, false);
            if (container && container->is(Kind::Constructor))
                definedInConstructor = true;
            else
                definedInMethod = true;
        } else {
            allThis = false;
        }
    }
    Type* type = nullptr;
    if (annotation) {
        type = getTypeFromTypeNode(annotation);
    } else if (allThis) {
        if (Node* constructor = getDeclaringConstructor(symbol)) {
            type = getFlowTypeInConstructor(symbol, constructor);
        } else {
            // A property that only methods assign is the base class's when that has it.
            type = getTypeOfPropertyInBaseClass(symbol);
            if (type)
                definedInConstructor = true;
        }
    }
    if (!type) {
        TypeVec types;
        for (Node* assignment : assignments) {
            // "this.x = this.x || 1" says nothing without the type that is looked for.
            if (assignment->is(Kind::BinaryExpression) &&
                getAssignmentDeclarationKind(assignment) == AssignmentDeclarationKind::ThisProperty &&
                local::containsReference(*this, assignment->initializer, assignment->expression))
                continue;
            // Of "exports.a = exports.b = x" it is "x": what is assigned to on the way may be this very symbol.
            Node* value = assignment->initializer;
            while (value && value->is(Kind::BinaryExpression) && value->token->is(Kind::EqualsToken))
                value = value->initializer;
            Type* assigned = assignment->is(Kind::CallExpression)
                                 ? local::getTypeFromPropertyDescriptor(*this, assignment)
                                 : checkExpressionCached(value);
            // What a CommonJS file exports is as constant as "export const".
            const AssignmentDeclarationKind kind = getAssignmentDeclarationKind(assignment);
            const bool isExport = kind == AssignmentDeclarationKind::ExportsProperty ||
                                  kind == AssignmentDeclarationKind::ModuleExports ||
                                  kind == AssignmentDeclarationKind::ObjectDefinePropertyExports;
            // The annotation of the variable that gets the property is asked for: "const f: F = () => {}; f.x = 1;".
            Type* contextualType =
                kind == AssignmentDeclarationKind::Property ? getContextualType(value, ContextFlags::None) : nullptr;
            assigned = isExport         ? getRegularTypeOfLiteralType(assigned)
                       : contextualType ? getWidenedLiteralLikeTypeForContextualType(assigned, contextualType)
                                        : getWidenedUniqueESSymbolType(getWidenedLiteralType(assigned));
            if (!contextualType && local::isEmptyArrayLiteralType(*this, assigned)) {
                reportImplicitAny(assignment, anyArrayType);
                assigned = anyArrayType;
            }
            // The "exports.x = void 0;" at the start of what a compiler wrote only says that "x" will come.
            if (kind == AssignmentDeclarationKind::ExportsProperty && assignment == assignments[0] && assignments.size() > 1 &&
                (assigned->flags & TypeFlags::Undefined))
                continue;
            if (!containsType(types, assigned))
                types.push_back(assigned);
        }
        if (types.empty())
            return errorType;
        type = getUnionType(types);
    }
    Type* widened = getWidenedType(addOptionality(type, false, definedInMethod && !definedInConstructor && !annotation));
    // Report an all-nullable or empty union as an implicit any in JS files
    if (symbol->valueDeclaration && isInJSFile(symbol->valueDeclaration) &&
        filterType(widened, [](Type* t) { return (t->flags & ~TypeFlags::Nullable) != 0; }) == neverType) {
        reportImplicitAny(symbol->valueDeclaration, anyType);
        return anyType;
    }
    return widened;
}

// ------------------------------------------------------------------ accessors ---

Node* Checker::getAnnotatedAccessorTypeNode(const Node* accessor)
{
    if (accessor) {
        switch (accessor->kind) {
            case Kind::GetAccessor: return getEffectiveReturnTypeNode(accessor);
            case Kind::SetAccessor: {
                Node* parameter = getSetAccessorValueParameter(accessor);
                return parameter ? getEffectiveTypeAnnotationNode(parameter) : nullptr;
            }
            case Kind::PropertyDeclaration: return getEffectiveTypeAnnotationNode(accessor);
            default: break;
        }
    }
    return nullptr;
}

Type* Checker::getAnnotatedAccessorType(Node* accessor)
{
    Node* node = getAnnotatedAccessorTypeNode(accessor);
    return node ? getTypeFromTypeNode(node) : nullptr;
}

Type* Checker::getTypeOfAccessors(Symbol* symbol)
{
    SymbolLinks& links = getSymbolLinks(symbol);
    if (links.type)
        return links.type;
    if (!pushTypeResolution(symbol, TypeSystemPropertyName::Type))
        return errorType;
    Node* getter = getDeclarationOfKind(symbol, Kind::GetAccessor);
    Node* setter = getDeclarationOfKind(symbol, Kind::SetAccessor);
    const auto autoAccessor =
        std::find_if(symbol->declarations.begin(), symbol->declarations.end(), isAutoAccessorPropertyDeclaration);
    Node* accessor = autoAccessor != symbol->declarations.end() ? *autoAccessor : nullptr;
    // We try to resolve a getter type annotation, a setter type annotation, or a getter function body return type inference,
    // in that order.
    Type* type = getAnnotatedAccessorType(getter);
    if (!type)
        type = getAnnotatedAccessorType(setter);
    if (!type)
        type = getAnnotatedAccessorType(accessor);
    if (!type && getter && getter->body)
        type = getReturnTypeFromBody(getter);
    if (!type && accessor)
        type = getWidenedTypeForVariableLikeDeclaration(accessor, true);
    if (!type) {
        if (setter && !local::isPrivateWithinAmbient(setter))
            errorOrSuggestion(
                noImplicitAny, setter,
                Diagnostics::
                    Property_0_implicitly_has_type_any_because_its_set_accessor_lacks_a_parameter_type_annotation,
                {symbolToString(symbol)});
        else if (getter && !local::isPrivateWithinAmbient(getter))
            errorOrSuggestion(
                noImplicitAny, getter,
                Diagnostics::Property_0_implicitly_has_type_any_because_its_get_accessor_lacks_a_return_type_annotation,
                {symbolToString(symbol)});
        else if (accessor && !local::isPrivateWithinAmbient(accessor))
            errorOrSuggestion(noImplicitAny, accessor, Diagnostics::Member_0_implicitly_has_an_1_type,
                              {symbolToString(symbol), "any"});
        type = anyType;
    }
    if (!popTypeResolution()) {
        const Message& annotation = Diagnostics::_0_is_referenced_directly_or_indirectly_in_its_own_type_annotation;
        if (getAnnotatedAccessorTypeNode(getter))
            error(getter, annotation, {symbolToString(symbol)});
        else if (getAnnotatedAccessorTypeNode(setter))
            error(setter, annotation, {symbolToString(symbol)});
        else if (getAnnotatedAccessorTypeNode(accessor))
            error(accessor, annotation, {symbolToString(symbol)});
        else if (getter && noImplicitAny)
            error(
                getter,
                Diagnostics::
                    _0_implicitly_has_return_type_any_because_it_does_not_have_a_return_type_annotation_and_is_referenced_directly_or_indirectly_in_one_of_its_return_expressions,
                {symbolToString(symbol)});
        type = anyType;
    }
    if (!links.type)
        links.type = type;
    return links.type;
}

Type* Checker::getWriteTypeOfAccessors(Symbol* symbol)
{
    SymbolLinks& links = getSymbolLinks(symbol);
    if (links.property.read().writeType)
        return links.property.read().writeType;
    if (!pushTypeResolution(symbol, TypeSystemPropertyName::WriteType))
        return errorType;
    Node* setter = getDeclarationOfKind(symbol, Kind::SetAccessor);
    if (!setter) {
        setter = getDeclarationOfKind(symbol, Kind::PropertyDeclaration);
        if (setter && !isAutoAccessorPropertyDeclaration(setter))
            setter = nullptr;
    }
    Type* writeType = getAnnotatedAccessorType(setter);
    if (!popTypeResolution()) {
        if (getAnnotatedAccessorTypeNode(setter))
            error(setter, Diagnostics::_0_is_referenced_directly_or_indirectly_in_its_own_type_annotation,
                  {symbolToString(symbol)});
        writeType = anyType;
    }
    // Absent an explicit setter type annotation we use the read type of the accessor.
    if (!links.property.read().writeType) {
        if (!writeType)
            writeType = getTypeOfAccessors(symbol);
        links.property.write().writeType = writeType;
    }
    return links.property.read().writeType;
}

// ------------------------------------------------------------------ functions, classes, enums, modules, aliases ---

Type* Checker::getTypeOfPrototypeProperty(Symbol* prototype)
{
    // TypeScript 1.0 spec (April 2014): 8.4
    // Every class automatically contains a static property member named 'prototype', the type of which is an instantiation of
    // the class type with type Any supplied as a type argument for each type parameter.
    Type* declared = getDeclaredTypeOfSymbol(getParentOfSymbol(prototype));
    if (!(declared->objectFlags & ObjectFlags::ClassOrInterface))
        return declared;
    auto* classType = static_cast<InterfaceType*>(declared);
    if (!classType->typeParameters)
        return classType;
    const TypeVec typeArguments(classType->typeParameters->size(), anyType);
    return createTypeReference(classType, &typeArguments);
}

/// The type variable of the base of "class extends Base" where "Base" has the type of a type parameter.
Type* Checker::getBaseTypeVariableOfClass(Symbol* symbol)
{
    Type* baseConstructorType = getBaseConstructorTypeOfClass(getDeclaredTypeOfClassOrInterface(symbol));
    if (baseConstructorType->flags & TypeFlags::TypeVariable)
        return baseConstructorType;
    if (baseConstructorType->flags & TypeFlags::Intersection)
        for (Type* t : static_cast<IntersectionType*>(baseConstructorType)->types)
            if (t->flags & TypeFlags::TypeVariable)
                return t;
    return nullptr;
}

Type* Checker::getTypeOfFuncClassEnumModule(Symbol* symbol)
{
    SymbolLinks& originalLinks = getSymbolLinks(symbol);
    if (originalLinks.type)
        return originalLinks.type;
    symbol = local::mergeExpandoOfInitializer(*this, symbol);
    SymbolLinks& links = getSymbolLinks(symbol);
    const auto done = [&](Type* type) { return originalLinks.type = links.type = type; };
    Node* declaration = symbol->valueDeclaration;
    if ((symbol->flags & SymbolFlags::Module) && isShorthandAmbientModuleSymbol(symbol))
        return done(anyType);
    if (declaration && local::getAssignmentOfDeclaration(declaration))
        return done(getWidenedTypeForAssignmentDeclaration(symbol));
    if ((symbol->flags & SymbolFlags::ValueModule) && declaration && declaration->is(Kind::SourceFile) &&
        getSourceFileOfNode(declaration)->commonJsModuleIndicator) {
        Symbol* resolvedModule = resolveExternalModuleSymbol(symbol);
        if (resolvedModule != symbol)
            return done(getTypeOfSymbol(resolvedModule));
    }
    Type* type = createObjectType(ObjectFlags::Anonymous, symbol);
    if (symbol->flags & SymbolFlags::Class) {
        Type* baseTypeVariable = getBaseTypeVariableOfClass(symbol);
        return done(baseTypeVariable ? getIntersectionType({type, baseTypeVariable}) : type);
    }
    return done(strictNullChecks && (symbol->flags & SymbolFlags::Optional) ? getOptionalType(type, true) : type);
}

Type* Checker::getTypeOfEnumMember(Symbol* symbol)
{
    SymbolLinks& links = getSymbolLinks(symbol);
    if (!links.type)
        links.type = getDeclaredTypeOfEnumMember(symbol);
    return links.type;
}

Type* Checker::getTypeOfAlias(Symbol* symbol)
{
    SymbolLinks& links = getSymbolLinks(symbol);
    if (links.type)
        return links.type;
    if (!pushTypeResolution(symbol, TypeSystemPropertyName::Type))
        return errorType;
    Symbol* targetSymbol = resolveAlias(symbol);
    Node* aliasDeclaration = symbol->declarations.empty() ? nullptr : getDeclarationOfAliasSymbol(symbol);
    Symbol* exportSymbol = aliasDeclaration ? getTargetOfAliasDeclaration(aliasDeclaration, true) : nullptr;
    Type* declaredType = nullptr;
    if (exportSymbol)
        for (Node* d : exportSymbol->declarations)
            if (d->is(Kind::ExportAssignment) && (declaredType = tryGetTypeFromEffectiveTypeNode(d)))
                break;
    // It only makes sense to get the type of a value symbol. If the result of resolving the alias is not a value, then it has
    // no type. To get the type associated with a type symbol, call getDeclaredTypeOfSymbol. This check is important because
    // without it, a call to getTypeOfSymbol could end up recursively calling getTypeOfAlias, causing a stack overflow.
    if (!links.type) {
        Type* type = declaredType                                        ? declaredType
                     : getSymbolFlags(targetSymbol) & SymbolFlags::Value ? getTypeOfSymbol(targetSymbol)
                                                                         : errorType;
        if (!links.type)
            links.type = type;
    }
    if (!popTypeResolution()) {
        reportCircularityError(exportSymbol ? exportSymbol : symbol);
        if (!links.type)
            links.type = errorType;
    }
    return links.type;
}

// ------------------------------------------------------------------ symbols the checker made ---

Type* Checker::getTypeOfInstantiatedSymbol(Symbol* symbol)
{
    SymbolLinks& links = getSymbolLinks(symbol);
    if (!links.type) {
        Type* type = instantiateType(getTypeOfSymbol(links.target), links.mapper);
        links.type = type;
    }
    return links.type;
}

Type* Checker::getWriteTypeOfInstantiatedSymbol(Symbol* symbol)
{
    SymbolLinks& links = getSymbolLinks(symbol);
    if (!links.property.read().writeType) {
        Type* type = instantiateType(getWriteTypeOfSymbol(links.target), links.mapper);
        links.property.write().writeType = type;
    }
    return links.property.read().writeType;
}

Type* Checker::getTypeOfSymbolWithDeferredType(Symbol* symbol)
{
    SymbolLinks& links = getSymbolLinks(symbol);
    if (!links.type) {
        const TypeVec& constituents = links.extra().deferralConstituents ? *links.extra().deferralConstituents : noTypes;
        links.type = links.extra().deferralParent->flags & TypeFlags::Union ? getUnionType(constituents)
                                                                    : getIntersectionType(constituents);
    }
    return links.type;
}

/// Null when no constituent has a write type of its own.
Type* Checker::getWriteTypeOfSymbolWithDeferredType(Symbol* symbol)
{
    SymbolLinks& links = getSymbolLinks(symbol);
    if (!links.property.read().writeType && links.extra().deferralWriteConstituents)
        links.property.write().writeType = links.extra().deferralParent->flags & TypeFlags::Union
                              ? getUnionType(*links.extra().deferralWriteConstituents)
                              : getIntersectionType(*links.extra().deferralWriteConstituents);
    return links.property.read().writeType;
}

Type* Checker::getTypeOfMappedSymbol(Symbol* symbol)
{
    SymbolLinks& links = getSymbolLinks(symbol);
    if (links.type)
        return links.type;
    auto* mappedType = static_cast<MappedType*>(links.property.read().mappedType);
    if (!pushTypeResolution(symbol, TypeSystemPropertyName::Type)) {
        mappedType->containsError = true;
        return errorType;
    }
    Type* templateType =
        getTemplateTypeFromMappedType(mappedType->target ? static_cast<MappedType*>(mappedType->target) : mappedType);
    TypeMapper* mapper =
        appendTypeMapping(mappedType->mapper, getTypeParameterFromMappedType(mappedType), links.property.read().keyType);
    Type* propType = instantiateType(templateType, mapper);
    // When creating an optional property in strictNullChecks mode, if 'undefined' isn't assignable to the type, we include
    // 'undefined' in the type. Similarly, when creating a non-optional property in strictNullChecks mode, if the underlying
    // property is optional we remove 'undefined' from the type.
    Type* type = strictNullChecks && (symbol->flags & SymbolFlags::Optional) &&
                         !maybeTypeOfKind(propType, TypeFlags::Undefined | TypeFlags::Void)
                     ? getOptionalType(propType, true)
                 : symbol->checkFlags & CheckFlags::StripOptional ? removeMissingOrUndefinedType(propType)
                                                                  : propType;
    const bool isCircular = !popTypeResolution();
    if (!links.type)
        links.type = isCircular ? errorType : type;
    // (The text of the mapped type asks for the type of the property again.)
    if (isCircular)
        error(currentNode, Diagnostics::Type_of_property_0_circularly_references_itself_in_mapped_type_1,
              {symbolToString(symbol), typeToString(mappedType)});
    return links.type;
}

/// The type of a symbol when it is read.
Type* Checker::getTypeOfSymbol(Symbol* symbol)
{
    const std::uint32_t checkFlags = symbol->checkFlags;
    if (checkFlags & CheckFlags::DeferredType)
        return getTypeOfSymbolWithDeferredType(symbol);
    if (checkFlags & CheckFlags::Instantiated)
        return getTypeOfInstantiatedSymbol(symbol);
    if (checkFlags & CheckFlags::Mapped)
        return getTypeOfMappedSymbol(symbol);
    if (checkFlags & CheckFlags::ReverseMapped)
        return getTypeOfReverseMappedSymbol(symbol);
    // A property and an accessor of the same name (an error) are one symbol: the accessor says the type.
    if ((symbol->flags & SymbolFlags::Property) && (symbol->flags & SymbolFlags::Accessor))
        return getTypeOfAccessors(symbol);
    if (symbol->flags & (SymbolFlags::Variable | SymbolFlags::Property))
        return getTypeOfVariableOrParameterOrProperty(symbol);
    if (symbol->flags & (SymbolFlags::Function | SymbolFlags::Method | SymbolFlags::Class | SymbolFlags::Enum |
                         SymbolFlags::ValueModule))
        return getTypeOfFuncClassEnumModule(symbol);
    if (symbol->flags & SymbolFlags::EnumMember)
        return getTypeOfEnumMember(symbol);
    if (symbol->flags & SymbolFlags::Accessor)
        return getTypeOfAccessors(symbol);
    if (symbol->flags & SymbolFlags::Alias)
        return getTypeOfAlias(symbol);
    return errorType;
}

/// Distinct write types come only from set accessors, but synthetic union and intersection properties deriving from set
/// accessors will either pre-compute or defer the union or intersection of the writeTypes of their constituents.
Type* Checker::getWriteTypeOfSymbol(Symbol* symbol)
{
    const std::uint32_t checkFlags = symbol->checkFlags;
    if (checkFlags & CheckFlags::SyntheticProperty) {
        if (checkFlags & CheckFlags::DeferredType) {
            Type* writeType = getWriteTypeOfSymbolWithDeferredType(symbol);
            return writeType ? writeType : getTypeOfSymbolWithDeferredType(symbol);
        }
        SymbolLinks& links = getSymbolLinks(symbol);
        return links.property.read().writeType ? links.property.read().writeType : getTypeOfSymbol(symbol);
    }
    if (symbol->flags & SymbolFlags::Property)
        return removeMissingType(getTypeOfSymbol(symbol), (symbol->flags & SymbolFlags::Optional) != 0);
    if (symbol->flags & SymbolFlags::Accessor)
        return checkFlags & CheckFlags::Instantiated ? getWriteTypeOfInstantiatedSymbol(symbol)
                                                     : getWriteTypeOfAccessors(symbol);
    return getTypeOfSymbol(symbol);
}

Type* Checker::getNonMissingTypeOfSymbol(Symbol* symbol)
{
    return removeMissingType(getTypeOfSymbol(symbol), (symbol->flags & SymbolFlags::Optional) != 0);
}

Type* Checker::getTypeOfPropertyOfType(Type* type, Atom name)
{
    Symbol* prop = getPropertyOfType(type, name);
    return prop ? getTypeOfSymbol(prop) : nullptr;
}

/// Return the type of the matching index signature when there is no such property, with "undefined" added.
Type* Checker::getTypeOfPropertyOrIndexSignatureOfType(Type* type, Atom name)
{
    if (Type* propType = getTypeOfPropertyOfType(type, name))
        return propType;
    IndexInfo* info = getApplicableIndexInfoForName(type, name);
    return info ? addOptionality(info->type, true, true) : nullptr;
}

// ------------------------------------------------------------------ type parameters in scope ---

/// Appends the type parameters given by a list of declarations to a set of type parameters and returns the resulting set.
/// The function allocates a new array if the input type parameter set is undefined, but otherwise it modifies the set in place
/// in TypeScript; here a new one is made, since lists are shared.
TypeVec* Checker::appendTypeParameters(TypeVec* typeParameters, NodeList declarations)
{
    TypeVec* result = typeParameters;
    for (Node* declaration : declarations) {
        Type* typeParameter = getDeclaredTypeOfTypeParameter(getSymbolOfDeclaration(declaration));
        if (result && std::find(result->begin(), result->end(), typeParameter) != result->end())
            continue;
        if (result == typeParameters)
            result = typeParameters ? arena.make<TypeVec>(*typeParameters) : arena.make<TypeVec>();
        result->push_back(typeParameter);
    }
    return result;
}

/// Return the outer type parameters of a node or undefined if the node has no outer type parameters.
TypeVec* Checker::getOuterTypeParameters(Node* node, bool includeThisTypes)
{
    while (true) {
        node = node->parent;
        if (!node)
            return nullptr;
        const Kind kind = node->kind;
        switch (kind) {
            case Kind::ClassDeclaration:
            case Kind::ClassExpression:
            case Kind::InterfaceDeclaration:
            case Kind::CallSignature:
            case Kind::ConstructSignature:
            case Kind::MethodSignature:
            case Kind::FunctionType:
            case Kind::ConstructorType:
            case Kind::FunctionDeclaration:
            case Kind::MethodDeclaration:
            case Kind::FunctionExpression:
            case Kind::ArrowFunction:
            case Kind::TypeAliasDeclaration:
            case Kind::MappedType:
            case Kind::ConditionalType: break;
            default: continue;
        }
        TypeVec* outerTypeParameters = getOuterTypeParameters(node, includeThisTypes);
        if ((isFunctionExpressionOrArrowFunction(node) || isObjectLiteralMethod(node)) && isContextSensitive(node)) {
            const SignatureVec& signatures =
                getSignaturesOfType(getTypeOfSymbol(getSymbolOfDeclaration(node)), SignatureKind::Call);
            if (!signatures.empty() && signatures[0]->typeParameters)
                return local::concatenate(*this, outerTypeParameters, signatures[0]->typeParameters);
        }
        if (kind == Kind::MappedType) {
            TypeVec own{getDeclaredTypeOfTypeParameter(getSymbolOfDeclaration(node->name))};
            return local::concatenate(*this, outerTypeParameters, arena.make<TypeVec>(std::move(own)));
        }
        if (kind == Kind::ConditionalType)
            return local::concatenate(*this, outerTypeParameters, getInferTypeParameters(node));
        TypeVec* outerAndOwnTypeParameters =
            appendTypeParameters(outerTypeParameters, getEffectiveTypeParameterDeclarations(node));
        if (includeThisTypes && (isClassLike(node) || kind == Kind::InterfaceDeclaration))
            if (Type* thisType = getDeclaredTypeOfClassOrInterface(getSymbolOfDeclaration(node))->thisType)
                return local::concatenate(*this, outerAndOwnTypeParameters, arena.make<TypeVec>(TypeVec{thisType}));
        return outerAndOwnTypeParameters;
    }
}

/// The outer type parameters are those defined by enclosing generic classes, methods, or functions.
TypeVec* Checker::getOuterTypeParametersOfClassOrInterface(Symbol* symbol)
{
    Node* declaration = symbol->flags & (SymbolFlags::Class | SymbolFlags::Function)
                            ? symbol->valueDeclaration
                            : getDeclarationOfKind(symbol, Kind::InterfaceDeclaration);
    return declaration ? getOuterTypeParameters(declaration) : nullptr;
}

/// The local type parameters are the combined set of type parameters from all declarations of the class, interface, or type
/// alias.
TypeVec* Checker::getLocalTypeParametersOfClassOrInterfaceOrTypeAlias(Symbol* symbol)
{
    TypeVec* result = nullptr;
    for (Node* node : symbol->declarations)
        if (node->is(Kind::InterfaceDeclaration) || isClassLike(node) || node->is(Kind::TypeAliasDeclaration))
            result = appendTypeParameters(result, getEffectiveTypeParameterDeclarations(node));
    return result;
}

// ------------------------------------------------------------------ base types ---

/// A type is a mixin constructor if it has a single construct signature taking no type parameters and a single rest parameter
/// of type any[].
bool Checker::isMixinConstructorType(Type* type)
{
    const SignatureVec& signatures = getSignaturesOfType(type, SignatureKind::Construct);
    if (signatures.size() != 1)
        return false;
    Signature* s = signatures[0];
    if (s->typeParameters || s->parameters.size() != 1 || !(s->flags & SignatureFlags::HasRestParameter))
        return false;
    Type* paramType = local::getTypeOfParameter(*this, s->parameters[0]);
    return isTypeAny(paramType) || getElementTypeOfArrayType(paramType) == anyType;
}

bool Checker::isConstructorType(Type* type)
{
    if (!getSignaturesOfType(type, SignatureKind::Construct).empty())
        return true;
    if (type->flags & TypeFlags::TypeVariable) {
        Type* constraint = getBaseConstraintOfType(type);
        return constraint && isMixinConstructorType(constraint);
    }
    return false;
}

Node* Checker::getBaseTypeNodeOfClass(InterfaceType* type)
{
    Node* decl = getClassLikeDeclarationOfSymbol(type->symbol);
    return decl ? getClassExtendsHeritageElement(decl) : nullptr;
}

SignatureVec Checker::getConstructorsForTypeArguments(Type* type, const TypeVec* typeArguments)
{
    const std::size_t typeArgCount = typeArguments ? typeArguments->size() : 0;
    SignatureVec result;
    for (Signature* sig : getSignaturesOfType(type, SignatureKind::Construct))
        if (int(typeArgCount) >= getMinTypeArgumentCount(sig->typeParameters) &&
            typeArgCount <= (sig->typeParameters ? sig->typeParameters->size() : 0))
            result.push_back(sig);
    return result;
}

SignatureVec Checker::getInstantiatedConstructorsForTypeArguments(Type* type, const TypeVec* typeArguments,
                                                                  Node* location)
{
    SignatureVec signatures = getConstructorsForTypeArguments(type, typeArguments);
    for (Signature*& sig : signatures)
        if (sig->typeParameters && !sig->typeParameters->empty())
            sig = getSignatureInstantiation(sig, typeArguments, isInJSFile(location));
    return signatures;
}

/// The base constructor of a class can resolve to
/// * undefinedType if the class has no extends clause,
/// * errorType if an error occurred during resolution of the extends expression,
/// * nullType if the extends expression is the null value,
/// * anyType if the extends expression has type any, or
/// * an object type with at least one construct signature.
Type* Checker::getBaseConstructorTypeOfClass(InterfaceType* type)
{
    if (type->resolvedBaseConstructorType)
        return type->resolvedBaseConstructorType;
    const auto resolved = [&](Type* t) {
        if (!type->resolvedBaseConstructorType)
            type->resolvedBaseConstructorType = t;
        return type->resolvedBaseConstructorType;
    };
    Node* baseTypeNode = getBaseTypeNodeOfClass(type);
    if (!baseTypeNode)
        return resolved(undefinedType);
    if (!pushTypeResolution(type, TypeSystemPropertyName::ResolvedBaseConstructorType))
        return errorType;
    Type* baseConstructorType = checkExpression(baseTypeNode->expression);
    // Resolving the members of a class requires us to resolve the base class of that class. We force resolution here such that
    // we catch circularities now.
    if (baseConstructorType->flags & (TypeFlags::Object | TypeFlags::Intersection))
        resolveStructuredTypeMembers(baseConstructorType);
    if (!popTypeResolution()) {
        error(type->symbol->valueDeclaration,
              Diagnostics::_0_is_referenced_directly_or_indirectly_in_its_own_base_expression,
              {symbolToString(type->symbol)});
        return resolved(errorType);
    }
    if (!(baseConstructorType->flags & TypeFlags::Any) && baseConstructorType != nullWideningType &&
        !isConstructorType(baseConstructorType)) {
        Diagnostic* err = error(baseTypeNode->expression, Diagnostics::Type_0_is_not_a_constructor_function_type,
                                {typeToString(baseConstructorType)});
        if (baseConstructorType->flags & TypeFlags::TypeParameter) {
            Type* constraint = getConstraintFromTypeParameter(static_cast<TypeParameter*>(baseConstructorType));
            Type* ctorReturn = unknownType;
            if (constraint) {
                const SignatureVec& ctorSig = getSignaturesOfType(constraint, SignatureKind::Construct);
                if (!ctorSig.empty())
                    ctorReturn = getReturnTypeOfSignature(ctorSig[0]);
            }
            Symbol* symbol = baseConstructorType->symbol;
            if (err && symbol && !symbol->declarations.empty())
                addRelatedInfo(err, createDiagnosticForNode(
                                        symbol->declarations[0],
                                        Diagnostics::Did_you_mean_for_0_to_be_constrained_to_type_new_args_Colon_any_1,
                                        {symbolToString(symbol), typeToString(ctorReturn)}));
        }
        return resolved(errorType);
    }
    return resolved(baseConstructorType);
}

void Checker::reportCircularBaseType(Node* node, Type* type)
{
    error(node, Diagnostics::Type_0_recursively_references_itself_as_a_base_type,
          {typeToString(type, nullptr, TypeFormatFlags::WriteArrayAsGenericType)});
}

const TypeVec& Checker::getBaseTypes(InterfaceType* type)
{
    // (In a circle: what is known so far. The one that began it goes on.)
    if (!type->baseTypesResolved && pushTypeResolution(type, TypeSystemPropertyName::ResolvedBaseTypes)) {
        if (type->objectFlags & ObjectFlags::Tuple) {
            auto* tuple = static_cast<TupleType*>(type);
            TypeVec elementTypes;
            if (tuple->typeParameters)
                for (std::size_t i = 0; i < tuple->typeParameters->size(); ++i) {
                    Type* t = (*tuple->typeParameters)[i];
                    elementTypes.push_back(
                        tuple->elementFlags[i] & ElementFlags::Variadic ? getIndexedAccessType(t, numberType) : t);
                }
            type->resolvedBaseTypes =
                arena.make<TypeVec>(TypeVec{createArrayType(getUnionType(elementTypes), tuple->readonly)});
        } else if (type->symbol) {
            if (type->symbol->flags & SymbolFlags::Class)
                resolveBaseTypesOfClass(type);
            if (type->symbol->flags & SymbolFlags::Interface)
                resolveBaseTypesOfInterface(type);
        }
        if (!popTypeResolution() && type->symbol)
            for (Node* declaration : type->symbol->declarations)
                if (declaration->is(Kind::ClassDeclaration) || declaration->is(Kind::InterfaceDeclaration))
                    reportCircularBaseType(declaration, type);
        // Members that were asked for in a circle do not know the base types yet.
        type->resolved = nullptr;
        type->baseTypesResolved = true;
    }
    return type->resolvedBaseTypes ? *type->resolvedBaseTypes : noTypes;
}

void Checker::resolveBaseTypesOfClass(InterfaceType* type)
{
    TypeVec* resolving = arena.make<TypeVec>();
    type->resolvedBaseTypes = resolving;
    Type* baseConstructorType = getApparentType(getBaseConstructorTypeOfClass(type));
    if (!(baseConstructorType->flags & (TypeFlags::Object | TypeFlags::Intersection | TypeFlags::Any))) {
        type->resolvedBaseTypes = arena.make<TypeVec>();
        return;
    }
    Node* baseTypeNode = getBaseTypeNodeOfClass(type);
    Type* baseType;
    Symbol* baseSymbol = baseConstructorType->symbol;
    Type* originalBaseType = baseSymbol ? getDeclaredTypeOfSymbol(baseSymbol) : nullptr;
    if (baseSymbol && (baseSymbol->flags & SymbolFlags::Class) && areAllOuterTypeParametersApplied(originalBaseType)) {
        // When base constructor type is a class with no captured type arguments we know that the constructors all have the same
        // type parameters as the class and all return the instance type of the class. There is no need for further checks and
        // we can apply the type arguments in the same manner as a type reference to get the same error reporting experience.
        baseType = getTypeFromClassOrInterfaceReference(baseTypeNode, baseSymbol);
    } else if (baseConstructorType->flags & TypeFlags::Any) {
        baseType = baseConstructorType;
    } else {
        // The class derives from a "class-like" constructor function, check that we have at least one construct signature with
        // a matching number of type parameters and use the return type of the first instantiated signature as the base type.
        const TypeVec* typeArguments = typeArgumentsFromTypeReferenceNode(baseTypeNode);
        const SignatureVec constructors =
            getInstantiatedConstructorsForTypeArguments(baseConstructorType, typeArguments, baseTypeNode);
        if (constructors.empty()) {
            error(baseTypeNode->expression,
                  Diagnostics::No_base_constructor_has_the_specified_number_of_type_arguments);
            type->resolvedBaseTypes = arena.make<TypeVec>();
            return;
        }
        baseType = getReturnTypeOfSignature(constructors[0]);
    }
    if (local::isErrorType(*this, baseType)) {
        type->resolvedBaseTypes = arena.make<TypeVec>();
        return;
    }
    Type* reducedBaseType = getReducedType(baseType);
    if (!isValidBaseType(reducedBaseType)) {
        DiagnosticMessageChain* elaboration = elaborateNeverIntersection(nullptr, baseType);
        DiagnosticMessageChain* diagnostic = chainDiagnosticMessages(
            elaboration,
            Diagnostics::
                Base_constructor_return_type_0_is_not_an_object_type_or_intersection_of_object_types_with_statically_known_members,
            {typeToString(reducedBaseType)});
        addDiagnostic(createDiagnosticForNodeFromMessageChain(baseTypeNode->expression, diagnostic));
        type->resolvedBaseTypes = arena.make<TypeVec>();
        return;
    }
    if (type == reducedBaseType || hasBaseType(reducedBaseType, type)) {
        reportCircularBaseType(type->symbol->valueDeclaration, type);
        type->resolvedBaseTypes = arena.make<TypeVec>();
        return;
    }
    if (type->resolvedBaseTypes == resolving) {
        // Circular reference, likely through instantiation of default parameters (otherwise there'd be an error from
        // hasBaseType) - this is fine, but the members should be reset, as getIndexedAccessType via instantiateType via
        // getTypeFromClassOrInterfaceReference forces a partial instantiation of the members without the base types fully
        // resolved
        type->resolved = nullptr;
        type->objectFlags &= ~ObjectFlags::MembersResolved;
    }
    type->resolvedBaseTypes = arena.make<TypeVec>(TypeVec{reducedBaseType});
}

/// An unapplied type parameter has its symbol still the same as the matching argument symbol. Since parameters are applied
/// outer-to-inner, only the last outer parameter needs to be checked.
bool Checker::areAllOuterTypeParametersApplied(Type* type)
{
    if (!(type->objectFlags & ObjectFlags::ClassOrInterface))
        return true;
    TypeVec* outerTypeParameters = static_cast<InterfaceType*>(type)->outerTypeParameters;
    if (outerTypeParameters && !outerTypeParameters->empty()) {
        const std::size_t last = outerTypeParameters->size() - 1;
        const TypeVec& typeArguments = getTypeArguments(type);
        return (*outerTypeParameters)[last]->symbol != typeArguments[last]->symbol;
    }
    return true;
}

/// A valid base type is any, an object type, or an intersection of valid base types.
bool Checker::isValidBaseType(Type* type)
{
    if (type->flags & TypeFlags::TypeParameter)
        if (Type* constraint = getBaseConstraintOfType(type))
            return isValidBaseType(constraint);
    if (type->flags & (TypeFlags::Object | TypeFlags::NonPrimitive | TypeFlags::Any))
        return !isGenericMappedType(type);
    if (!(type->flags & TypeFlags::Intersection))
        return false;
    for (Type* t : static_cast<IntersectionType*>(type)->types)
        if (!isValidBaseType(t))
            return false;
    return true;
}

void Checker::resolveBaseTypesOfInterface(InterfaceType* type)
{
    if (!type->resolvedBaseTypes)
        type->resolvedBaseTypes = arena.make<TypeVec>();
    for (Node* declaration : type->symbol->declarations) {
        if (!declaration->is(Kind::InterfaceDeclaration))
            continue;
        for (Node* node : getInterfaceBaseTypeNodes(declaration)) {
            Type* baseType = getReducedType(getTypeFromTypeNode(node));
            if (local::isErrorType(*this, baseType))
                continue;
            if (!isValidBaseType(baseType)) {
                error(
                    node,
                    Diagnostics::
                        An_interface_can_only_extend_an_object_type_or_intersection_of_object_types_with_statically_known_members);
            } else if (type != baseType && !hasBaseType(baseType, type)) {
                // A new list each time: a caller may still be walking over the one it got.
                TypeVec* extended = arena.make<TypeVec>(*type->resolvedBaseTypes);
                extended->push_back(baseType);
                type->resolvedBaseTypes = extended;
            } else {
                reportCircularBaseType(declaration, type);
            }
        }
    }
}

bool Checker::hasBaseType(Type* type, Type* checkBase)
{
    PoolVector<Type*> visited;
    return hasBaseType(type, checkBase, visited);
}

/// "visited" has the types with more than one base type that were searched: without it, shared base types take time that is
/// exponential.
bool Checker::hasBaseType(Type* type, Type* checkBase, PoolVector<Type*>& visited)
{
    const auto isFirstVisit = [&](Type* t) {
        if (std::find(visited.begin(), visited.end(), t) != visited.end())
            return false;
        visited.push_back(t);
        return true;
    };
    if (type->objectFlags & (ObjectFlags::ClassOrInterface | ObjectFlags::Reference) &&
        (type->flags & TypeFlags::Object)) {
        InterfaceType* target =
            type->objectFlags & ObjectFlags::Reference ? getTargetOfReference(type) : static_cast<InterfaceType*>(type);
        if (target == checkBase)
            return true;
        const TypeVec baseTypes = getBaseTypes(target);
        if (baseTypes.size() < 2 || isFirstVisit(target))
            for (Type* base : baseTypes)
                if (hasBaseType(base, checkBase, visited))
                    return true;
        return false;
    }
    if ((type->flags & TypeFlags::Intersection) && isFirstVisit(type))
        for (Type* t : static_cast<IntersectionType*>(type)->types)
            if (hasBaseType(t, checkBase, visited))
                return true;
    return false;
}

// ------------------------------------------------------------------ declared types ---

/// Returns true if the interface given by the symbol is free of "this" references.
///
/// Specifically, the result is true if the interface itself contains no references to "this" in its body, if all base types are
/// interfaces, and if none of the base interfaces have a "this" type.
bool Checker::isThislessInterface(Symbol* symbol)
{
    for (Node* declaration : symbol->declarations) {
        if (!declaration->is(Kind::InterfaceDeclaration))
            continue;
        std::function<bool(Node*)> containsThis = [&](Node* n) {
            return n->is(Kind::ThisType) || forEachChild(n, containsThis);
        };
        if (forEachChild(declaration, containsThis))
            return false;
        for (Node* node : getInterfaceBaseTypeNodes(declaration)) {
            if (!isEntityNameExpression(node->expression))
                continue;
            Symbol* baseSymbol = resolveEntityName(node->expression, SymbolFlags::Type, true);
            if (!baseSymbol || !(baseSymbol->flags & SymbolFlags::Interface) ||
                getDeclaredTypeOfClassOrInterface(baseSymbol)->thisType)
                return false;
        }
    }
    return true;
}

InterfaceType* Checker::getDeclaredTypeOfClassOrInterface(Symbol* symbol)
{
    SymbolLinks& links = getSymbolLinks(symbol);
    if (links.extra().declaredType)
        return static_cast<InterfaceType*>(links.extra().declaredType);
    const std::uint32_t kind = symbol->flags & SymbolFlags::Class ? ObjectFlags::Class : ObjectFlags::Interface;
    auto* type = arena.make<InterfaceType>();
    createTypeWithId(type, TypeFlags::Object);
    type->objectFlags = kind;
    type->symbol = symbol;
    links.writeExtra().declaredType = type;
    TypeVec* outerTypeParameters = getOuterTypeParametersOfClassOrInterface(symbol);
    TypeVec* localTypeParameters = getLocalTypeParametersOfClassOrInterfaceOrTypeAlias(symbol);
    // A class or interface is generic if it has type parameters or a "this" type. We always give each class a "this" type
    // because it is not feasible to analyze all members to determine if the "this" type escapes the class (in particular,
    // property types inferred from initializers and method return types inferred from return statements are very hard to
    // exhaustively analyze). We give interfaces a "this" type if we can't definitely determine that they are free of "this"
    // references.
    if (outerTypeParameters || localTypeParameters || kind == ObjectFlags::Class || !isThislessInterface(symbol)) {
        type->objectFlags |= ObjectFlags::Reference;
        type->typeParameters = local::concatenate(*this, outerTypeParameters, localTypeParameters);
        type->outerTypeParameters = outerTypeParameters;
        type->localTypeParameters = localTypeParameters;
        type->instantiations = arena.make<IdMap<Type*>>();
        type->instantiations->emplace(getTypeListId(type->typeParameters), type);
        type->target = type;
        // An empty list, not none: "none" stands for arguments that are not resolved yet.
        type->resolvedTypeArguments = type->typeParameters ? type->typeParameters : arena.make<TypeVec>();
        TypeParameter* thisType = createTypeParameter(symbol);
        thisType->isThisType = true;
        thisType->constraint = type;
        type->thisType = thisType;
    }
    return type;
}

Type* Checker::getDeclaredTypeOfTypeAlias(Symbol* symbol)
{
    SymbolLinks& links = getSymbolLinks(symbol);
    if (links.extra().declaredType)
        return links.extra().declaredType;
    // Note that we use the links object as the target here because the symbol object is used as the unique identity for
    // resolution of the 'type' property in SymbolLinks.
    if (!pushTypeResolution(symbol, TypeSystemPropertyName::DeclaredType))
        return errorType;
    Node* declaration = getDeclarationOfKind(symbol, Kind::TypeAliasDeclaration);
    Type* type = declaration && declaration->type ? getTypeFromTypeNode(declaration->type) : errorType;
    if (popTypeResolution()) {
        if (TypeVec* typeParameters = getLocalTypeParametersOfClassOrInterfaceOrTypeAlias(symbol)) {
            // Initialize the instantiation cache for generic type aliases. The declared type corresponds to an instantiation of
            // the type alias with the type parameters supplied as type arguments.
            links.writeExtra().typeParameters = typeParameters;
            links.writeExtra().instantiations = arena.make<IdMap<Type*>>();
            links.extra().instantiations->emplace(getTypeListId(typeParameters), type);
        }
        if (type == intrinsicMarkerType && str(symbol->escapedName) == "BuiltinIteratorReturn")
            type = strictBuiltinIteratorReturn ? undefinedType : anyType;
    } else {
        type = errorType;
        error(declaration && declaration->name ? declaration->name : declaration,
              Diagnostics::Type_alias_0_circularly_references_itself, {symbolToString(symbol)});
    }
    if (!links.extra().declaredType)
        links.writeExtra().declaredType = type;
    return links.extra().declaredType;
}

/// The type of an enum, or of one member of it, whose value is known only when the program runs.
Type* Checker::createComputedEnumType(Symbol* symbol)
{
    auto* regularType = arena.make<LiteralType>();
    createTypeWithId(regularType, TypeFlags::Enum);
    regularType->symbol = symbol;
    auto* freshType = arena.make<LiteralType>();
    createTypeWithId(freshType, TypeFlags::Enum);
    freshType->symbol = symbol;
    regularType->regularType = freshType->regularType = regularType;
    regularType->freshType = freshType->freshType = freshType;
    return regularType;
}

Type* Checker::getDeclaredTypeOfEnum(Symbol* symbol)
{
    SymbolLinks& links = getSymbolLinks(symbol);
    if (links.extra().declaredType)
        return links.extra().declaredType;
    TypeVec memberTypeList;
    for (Node* declaration : symbol->declarations) {
        if (!declaration->is(Kind::EnumDeclaration))
            continue;
        for (Node* member : declaration->list) {
            if (hasDynamicName(member))
                continue;
            Symbol* memberSymbol = getSymbolOfDeclaration(member);
            const EvaluatorResult value = getEnumMemberValue(member);
            Type* memberType =
                value.kind == EvaluatorResult::Kind::None
                    ? createComputedEnumType(memberSymbol)
                    : getEnumLiteralType(value.string, value.number, value.kind == EvaluatorResult::Kind::String,
                                         symbol->id, memberSymbol);
            memberType = getFreshTypeOfLiteralType(memberType);
            getSymbolLinks(memberSymbol).writeExtra().declaredType = memberType;
            memberTypeList.push_back(getRegularTypeOfLiteralType(memberType));
        }
    }
    Type* enumType = memberTypeList.empty() ? createComputedEnumType(symbol)
                                            : getUnionType(memberTypeList, UnionReduction::Literal, symbol);
    if (enumType->flags & TypeFlags::Union) {
        enumType->flags |= TypeFlags::EnumLiteral;
        enumType->symbol = symbol;
    }
    return links.writeExtra().declaredType = enumType;
}

Type* Checker::getDeclaredTypeOfEnumMember(Symbol* symbol)
{
    SymbolLinks& links = getSymbolLinks(symbol);
    if (!links.extra().declaredType) {
        Type* enumType = getDeclaredTypeOfEnum(getParentOfSymbol(symbol));
        if (!links.extra().declaredType)
            links.writeExtra().declaredType = enumType;
    }
    return links.extra().declaredType;
}

TypeParameter* Checker::getDeclaredTypeOfTypeParameter(Symbol* symbol)
{
    // The types in an "@extends" tag are not bound, so a type parameter in them has no symbol.
    if (!symbol)
        symbol = unboundTypeParameter;
    SymbolLinks& links = getSymbolLinks(symbol);
    if (!links.extra().declaredType)
        links.writeExtra().declaredType = createTypeParameter(symbol);
    return static_cast<TypeParameter*>(links.extra().declaredType);
}

Type* Checker::getDeclaredTypeOfAlias(Symbol* symbol)
{
    SymbolLinks& links = getSymbolLinks(symbol);
    if (!links.extra().declaredType) {
        Type* type = getDeclaredTypeOfSymbol(resolveAlias(symbol));
        links.writeExtra().declaredType = type;
    }
    return links.extra().declaredType;
}

Type* Checker::getDeclaredTypeOfSymbol(Symbol* symbol)
{
    Type* type = tryGetDeclaredTypeOfSymbol(symbol);
    return type ? type : errorType;
}

Type* Checker::tryGetDeclaredTypeOfSymbol(Symbol* symbol)
{
    if (symbol->flags & (SymbolFlags::Class | SymbolFlags::Interface))
        return getDeclaredTypeOfClassOrInterface(symbol);
    if (symbol->flags & SymbolFlags::TypeAlias)
        return getDeclaredTypeOfTypeAlias(symbol);
    if (symbol->flags & SymbolFlags::TypeParameter)
        return getDeclaredTypeOfTypeParameter(symbol);
    if (symbol->flags & SymbolFlags::Enum)
        return getDeclaredTypeOfEnum(symbol);
    if (symbol->flags & SymbolFlags::EnumMember)
        return getDeclaredTypeOfEnumMember(symbol);
    if (symbol->flags & SymbolFlags::Alias)
        return getDeclaredTypeOfAlias(symbol);
    return nullptr;
}

}  // namespace tsc
}  // namespace internal
}  // namespace script
