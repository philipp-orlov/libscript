// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Contextual types: what the place of an expression says about its type. The types that places have (an annotation, a
// parameter, a return type, a property of an object), the signatures functions get from them, "const" contexts, and which
// expressions depend on their context at all.
#include <algorithm>

#include "calls.hpp"

namespace script {
namespace internal {
namespace tsc {

namespace calls {

bool isErrorType(Checker& c, Type* type)
{
    // The only "any" types with an alias are those of unresolved type references: an error was reported for them too.
    return type == c.errorType || ((type->flags & TypeFlags::Any) && type->aliasSymbol);
}

bool isArrayLikeType(Checker& c, Type* type)
{
    // A type is array-like if it is a reference to the global Array or ReadonlyArray type, or if it is not null or
    // undefined and is assignable to ReadonlyArray<any>.
    return c.isArrayType(type) ||
           (!(type->flags & TypeFlags::Nullable) && c.isTypeAssignableTo(type, c.anyReadonlyArrayType));
}

bool isMutableArrayLikeType(Checker& c, Type* type)
{
    return c.isMutableArrayOrTuple(type) || (!(type->flags & (TypeFlags::Any | TypeFlags::Nullable | TypeFlags::Never)) &&
                                             c.isTypeAssignableTo(type, c.anyArrayType));
}

bool isTypeUsableAsPropertyName(Type* type)
{
    return (type->flags & TypeFlags::StringOrNumberLiteralOrUnique) != 0;
}

Type* getAwaitedTypeOfPromise(Checker& c, Type* type)
{
    Type* promisedType = c.getPromisedTypeOfPromise(type);
    return promisedType ? c.getAwaitedType(promisedType) : nullptr;
}

namespace {

/// Creates "PromiseLike<T>" for the type T.
Type* createPromiseLikeType(Checker& c, Type* promisedType)
{
    Type* globalPromiseLikeType = c.getGlobalPromiseLikeType(/*reportErrors*/ true);
    if (globalPromiseLikeType == c.emptyGenericType)
        return c.unknownType;
    // If the promised type is itself a promise, the type below it is meant.
    promisedType = c.getAwaitedTypeNoAlias(c.unwrapAwaitedType(promisedType));
    const TypeVec typeArguments{promisedType ? promisedType : c.unknownType};
    return c.createTypeReference(static_cast<InterfaceType*>(globalPromiseLikeType), &typeArguments);
}

/// The place of "node" in "list", or -1. The lists are in the order of the source, so that a long one is searched fast.
int indexOfNode(NodeList list, const Node* node)
{
    const auto byPosition = [](const Node* a, std::uint32_t pos) { return a->pos < pos; };
    for (auto it = std::lower_bound(list.begin(), list.end(), node->pos, byPosition); it != list.end(); ++it) {
        if (*it == node)
            return int(it - list.begin());
        if ((*it)->pos > node->pos)
            break;
    }
    // A node that has no text (an error of the syntax) may stand out of order.
    for (std::size_t i = 0; i < list.size(); ++i)
        if (list[i] == node)
            return int(i);
    return -1;
}

bool isPossiblyDiscriminantValue(const Node* node)
{
    switch (node->kind) {
        case Kind::StringLiteral:
        case Kind::NumericLiteral:
        case Kind::BigIntLiteral:
        case Kind::NoSubstitutionTemplateLiteral:
        case Kind::TemplateExpression:
        case Kind::TrueKeyword:
        case Kind::FalseKeyword:
        case Kind::NullKeyword:
        case Kind::Identifier:
        case Kind::UndefinedKeyword: return true;
        case Kind::PropertyAccessExpression:
        case Kind::ParenthesizedExpression: return isPossiblyDiscriminantValue(node->expression);
        case Kind::JsxExpression: return !node->expression || isPossiblyDiscriminantValue(node->expression);
        default: return false;
    }
}

/// The children of a JSX element that count: no empty expressions, no line breaks between tags.
bool hasSemanticJsxChildren(NodeList children)
{
    for (const Node* child : children) {
        if (child->is(Kind::JsxExpression) ? child->expression != nullptr
                                           : !child->is(Kind::JsxText) || child->op != Kind::JsxTextAllWhiteSpaces)
            return true;
    }
    return false;
}

Node* getContainingObjectLiteral(const Node* func)
{
    if (isMethodOrAccessor(func) && func->parent->is(Kind::ObjectLiteralExpression))
        return func->parent;
    if (func->is(Kind::FunctionExpression) && func->parent->is(Kind::PropertyAssignment))
        return func->parent->parent;
    return nullptr;
}

/// True when "this" is used below "node", and means what it means there.
bool usesThis(const Node* node)
{
    return forEachChild(node, [](Node* child) {
        switch (child->kind) {
            case Kind::ThisKeyword:
            case Kind::ThisType: return true;
            case Kind::FunctionDeclaration:
            case Kind::FunctionExpression:
            case Kind::MethodDeclaration:
            case Kind::Constructor:
            case Kind::GetAccessor:
            case Kind::SetAccessor:
            case Kind::ClassStaticBlockDeclaration:
            case Kind::InterfaceDeclaration: return false;
            case Kind::PropertyDeclaration:
                if (child->initializer)
                    return false;
                break;
            default: break;
        }
        return usesThis(child);
    });
}

bool isValidConstAssertionArgument(Checker& c, Node* node)
{
    switch (node->kind) {
        case Kind::StringLiteral:
        case Kind::NoSubstitutionTemplateLiteral:
        case Kind::NumericLiteral:
        case Kind::BigIntLiteral:
        case Kind::TrueKeyword:
        case Kind::FalseKeyword:
        case Kind::ArrayLiteralExpression:
        case Kind::ObjectLiteralExpression:
        case Kind::TemplateExpression: return true;
        case Kind::ParenthesizedExpression: return isValidConstAssertionArgument(c, node->expression);
        case Kind::PrefixUnaryExpression: {
            const Node* arg = node->expression;
            return (node->op == Kind::MinusToken && (arg->is(Kind::NumericLiteral) || arg->is(Kind::BigIntLiteral))) ||
                   (node->op == Kind::PlusToken && arg->is(Kind::NumericLiteral));
        }
        case Kind::PropertyAccessExpression:
        case Kind::ElementAccessExpression: {
            Node* expr = skipParentheses(node->expression);
            Symbol* symbol = isEntityNameExpression(expr)
                                 ? c.resolveEntityName(expr, SymbolFlags::Value, /*ignoreErrors*/ true)
                                 : nullptr;
            return symbol && (symbol->flags & SymbolFlags::Enum);
        }
        default: return false;
    }
}

}  // namespace
}  // namespace calls

using namespace calls;

// ------------------------------------------------- declarations ---

// In a variable, parameter or property declaration with a type annotation, the contextual type of the initializer is the
// type of the annotation; without one, it is what the place of the declaration says.
Type* Checker::getContextualTypeForVariableLikeDeclaration(Node* declaration, std::uint32_t contextFlags)
{
    if (Node* typeNode = getEffectiveTypeAnnotationNode(declaration))
        return getTypeFromTypeNode(typeNode);
    switch (declaration->kind) {
        case Kind::Parameter: return getContextuallyTypedParameterType(declaration);
        case Kind::BindingElement: return getContextualTypeForBindingElement(declaration, contextFlags);
        case Kind::PropertyDeclaration:
            if (isStatic(declaration))
                return getContextualTypeForStaticPropertyDeclaration(declaration, contextFlags);
            return nullptr;
        // By default there is none: only the cases above have a context that a parent implies.
        default: return nullptr;
    }
}

Type* Checker::getContextualTypeForBindingElement(Node* declaration, std::uint32_t contextFlags)
{
    Node* pattern = declaration->parent;
    Node* parent = pattern->parent;
    Node* name = declaration->expression ? declaration->expression : declaration->name;
    Type* parentType = getContextualTypeForVariableLikeDeclaration(parent, contextFlags);
    if (!parentType && !parent->is(Kind::BindingElement) && parent->initializer) {
        const std::uint32_t checkMode = declaration->token ? CheckMode::RestBindingElement : CheckMode::Normal;
        parentType = checkDeclarationInitializer(parent, checkMode);
    }
    if (!parentType || isBindingPattern(name) || isComputedNonLiteralName(name))
        return nullptr;
    if (parent->name->is(Kind::ArrayBindingPattern)) {
        const int index = indexOfNode(pattern->list, declaration);
        return index < 0 ? nullptr : getContextualTypeForElementExpression(parentType, index);
    }
    Type* nameType = getLiteralTypeFromNameNode(name);
    if (!calls::isTypeUsableAsPropertyName(nameType))
        return nullptr;
    return getTypeOfPropertyOfType(parentType, getPropertyNameFromType(nameType));
}

Type* Checker::getContextualTypeForStaticPropertyDeclaration(Node* declaration, std::uint32_t contextFlags)
{
    Type* parentType = isExpression(declaration->parent) ? getContextualType(declaration->parent, contextFlags) : nullptr;
    // Not by its own class: the type of that may be in work, which would look like a circle.
    if (!parentType || parentType->symbol == getSymbolOfDeclaration(declaration->parent))
        return nullptr;
    return getTypeOfPropertyOfContextualType(parentType, getSymbolOfDeclaration(declaration)->escapedName);
}

Type* Checker::getContextuallyTypedParameterType(Node* parameter)
{
    Node* func = parameter->parent;
    if (!hasContextSensitiveParameters(func))
        return nullptr;
    const int indexOfParameter = indexOfNode(func->list, parameter);
    Node* iife = getImmediatelyInvokedFunctionExpression(func);
    if (iife && iife->list.present()) {
        const PoolVector<Node*> args = getEffectiveCallArguments(iife);
        if (parameter->token)
            return getSpreadArgumentType(args, indexOfParameter, int(args.size()), anyType, nullptr, CheckMode::Normal);
        NodeLinks& links = getNodeLinks(iife);
        Signature* cached = links.resolvedSignature;
        links.resolvedSignature = anySignature;
        Type* type = nullptr;
        if (std::size_t(indexOfParameter) < args.size())
            type = getWidenedLiteralType(checkExpression(args[indexOfParameter]));
        else if (!parameter->initializer)
            type = undefinedWideningType;
        links.resolvedSignature = cached;
        return type;
    }
    Signature* contextualSignature = getContextualSignature(func);
    if (!contextualSignature)
        return nullptr;
    const int index = indexOfParameter - (getThisParameter(func) ? 1 : 0);
    return parameter->token && func->list.back() == parameter ? getRestTypeAtPosition(contextualSignature, index)
                                                              : tryGetTypeAtPosition(contextualSignature, index);
}

Type* Checker::getContextualTypeForInitializerExpression(Node* node, std::uint32_t contextFlags)
{
    Node* declaration = node->parent;
    if (declaration->initializer != node)
        return nullptr;
    if (Type* result = getContextualTypeForVariableLikeDeclaration(declaration, contextFlags))
        return result;
    if (!(contextFlags & ContextFlags::SkipBindingPatterns) && isBindingPattern(declaration->name) &&
        !declaration->name->list.empty())
        return getTypeFromBindingPattern(declaration->name, /*includePatternInType*/ true, /*reportErrors*/ false);
    return nullptr;
}

// ------------------------------------------------- return, await, yield ---

Type* Checker::getContextualTypeForReturnExpression(Node* node, std::uint32_t contextFlags)
{
    Node* func = getContainingFunction(node);
    if (!func)
        return nullptr;
    Type* contextualReturnType = getContextualReturnType(func, contextFlags);
    if (!contextualReturnType)
        return nullptr;
    const unsigned functionFlags = getFunctionFlags(func);
    const bool isAsync = (functionFlags & FunctionFlags::Async) != 0;
    if (functionFlags & FunctionFlags::Generator) {
        if (contextualReturnType->flags & TypeFlags::Union) {
            contextualReturnType = filterType(contextualReturnType, [&](Type* type) {
                return getIterationTypeOfGeneratorFunctionReturnType(IterationTypeKind::Return, type, isAsync) != nullptr;
            });
        }
        contextualReturnType =
            getIterationTypeOfGeneratorFunctionReturnType(IterationTypeKind::Return, contextualReturnType, isAsync);
        if (!contextualReturnType)
            return nullptr;
        // An asynchronous generator goes on below: its value may be a promise.
    }
    if (isAsync) {
        // The awaited type without the "Awaited<T>" alias.
        Type* contextualAwaitedType =
            mapType(contextualReturnType, [&](Type* type) { return getAwaitedTypeNoAlias(type); });
        return contextualAwaitedType
                   ? getUnionType({contextualAwaitedType, calls::createPromiseLikeType(*this, contextualAwaitedType)})
                   : nullptr;
    }
    return contextualReturnType;
}

Type* Checker::getContextualTypeForAwaitOperand(Node* node, std::uint32_t contextFlags)
{
    Type* contextualType = getContextualType(node, contextFlags);
    if (!contextualType)
        return nullptr;
    Type* contextualAwaitedType = getAwaitedTypeNoAlias(contextualType);
    return contextualAwaitedType
               ? getUnionType({contextualAwaitedType, calls::createPromiseLikeType(*this, contextualAwaitedType)})
               : nullptr;
}

Type* Checker::getContextualTypeForYieldOperand(Node* node, std::uint32_t contextFlags)
{
    Node* func = getContainingFunction(node);
    if (!func)
        return nullptr;
    const bool isAsyncGenerator = (getFunctionFlags(func) & FunctionFlags::Async) != 0;
    Type* contextualReturnType = getContextualReturnType(func, contextFlags);
    if (!contextualReturnType)
        return nullptr;
    if (node->token) {
        const IterationTypes* iterationTypes =
            getIterationTypesOfGeneratorFunctionReturnType(contextualReturnType, isAsyncGenerator);
        Type* yieldType = iterationTypes && iterationTypes->yieldType ? iterationTypes->yieldType : silentNeverType;
        Type* returnType = getContextualType(node, contextFlags);
        if (!returnType)
            returnType = silentNeverType;
        Type* nextType = iterationTypes && iterationTypes->nextType ? iterationTypes->nextType : unknownType;
        Type* generatorType = createGeneratorType(yieldType, returnType, nextType, /*isAsyncGenerator*/ false);
        if (!isAsyncGenerator)
            return generatorType;
        Type* asyncGeneratorType = createGeneratorType(yieldType, returnType, nextType, /*isAsyncGenerator*/ true);
        return getUnionType({generatorType, asyncGeneratorType});
    }
    if (contextualReturnType->flags & TypeFlags::Union) {
        contextualReturnType = filterType(contextualReturnType, [&](Type* type) {
            return getIterationTypeOfGeneratorFunctionReturnType(IterationTypeKind::Return, type, isAsyncGenerator) !=
                   nullptr;
        });
    }
    return getIterationTypeOfGeneratorFunctionReturnType(IterationTypeKind::Yield, contextualReturnType,
                                                         isAsyncGenerator);
}

Type* Checker::getContextualIterationType(IterationTypeKind kind, Node* functionDecl)
{
    const bool isAsync = (getFunctionFlags(functionDecl) & FunctionFlags::Async) != 0;
    Type* contextualReturnType = getContextualReturnType(functionDecl);
    return contextualReturnType ? getIterationTypeOfGeneratorFunctionReturnType(kind, contextualReturnType, isAsync)
                                : nullptr;
}

Type* Checker::getContextualReturnType(Node* functionDecl, std::uint32_t contextFlags)
{
    // If the function has a return type annotation, is a constructor, or is a getter whose setter has an annotation, the
    // values of its return statements have that type as context.
    if (Type* returnType = getReturnTypeFromAnnotation(functionDecl))
        return returnType;
    // Otherwise, if the function has a contextual signature that is not generic, they have its return type.
    Signature* signature = getContextualSignatureForFunctionLikeDeclaration(functionDecl);
    if (signature && !isResolvingReturnTypeOfSignature(signature)) {
        Type* returnType = getReturnTypeOfSignature(signature);
        const unsigned functionFlags = getFunctionFlags(functionDecl);
        constexpr std::uint32_t kept =
            TypeFlags::AnyOrUnknown | TypeFlags::Void | TypeFlags::InstantiableNonPrimitive;
        if (functionFlags & FunctionFlags::Generator) {
            return filterType(returnType, [&](Type* t) {
                return (t->flags & kept) || checkGeneratorInstantiationAssignabilityToReturnType(t, functionFlags, nullptr);
            });
        }
        if (functionFlags & FunctionFlags::Async) {
            return filterType(returnType,
                              [&](Type* t) { return (t->flags & kept) || calls::getAwaitedTypeOfPromise(*this, t); });
        }
        return returnType;
    }
    if (Node* iife = getImmediatelyInvokedFunctionExpression(functionDecl))
        return getContextualType(iife, contextFlags);
    return nullptr;
}

// ------------------------------------------------- arguments ---

// In a typed function call, an argument is contextually typed by the type of the parameter it is for.
Type* Checker::getContextualTypeForArgument(Node* callTarget, Node* arg)
{
    const PoolVector<Node*> args = getEffectiveCallArguments(callTarget);
    const auto it = std::find(args.begin(), args.end(), arg);
    // Not found: the expression of a call, or the tag of a template.
    return it == args.end() ? nullptr : getContextualTypeForArgumentAtIndex(callTarget, int(it - args.begin()));
}

Type* Checker::getContextualTypeForArgumentAtIndex(Node* callTarget, int argIndex)
{
    if (isImportCall(callTarget)) {
        return argIndex == 0   ? stringType
               : argIndex == 1 ? getGlobalImportCallOptionsType(/*reportErrors*/ false)
                               : anyType;
    }
    // If the signature is being resolved right now, it is not resolved again: that would not end.
    Signature* signature = getNodeLinks(callTarget).resolvedSignature == resolvingSignature
                               ? resolvingSignature
                               : getResolvedSignature(callTarget);
    if (isJsxOpeningLikeElement(callTarget) && argIndex == 0)
        return getEffectiveFirstArgForJsxSignature(signature, callTarget);
    const int restIndex = int(signature->parameters.size()) - 1;
    if ((signature->flags & SignatureFlags::HasRestParameter) && argIndex >= restIndex)
        return getIndexedAccessType(getTypeOfSymbol(signature->parameters[restIndex]),
                                    getNumberLiteralType(argIndex - restIndex), AccessFlags::Contextual);
    return getTypeAtPosition(signature, argIndex);
}

Type* Checker::getContextualTypeForDecorator(Node* decorator)
{
    Signature* signature = getDecoratorCallSignature(decorator);
    return signature ? getOrCreateTypeFromSignature(signature) : nullptr;
}

Type* Checker::getContextualTypeForSubstitutionExpression(Node* templateExpression, Node* substitutionExpression)
{
    if (templateExpression->parent->is(Kind::TaggedTemplateExpression))
        return getContextualTypeForArgument(templateExpression->parent, substitutionExpression);
    return nullptr;
}

// ------------------------------------------------- operators ---

Type* Checker::getContextualTypeForBinaryOperand(Node* node, std::uint32_t contextFlags)
{
    Node* binaryExpression = node->parent;
    Node* left = binaryExpression->expression;
    const bool isRight = node == binaryExpression->initializer;
    switch (binaryExpression->token->kind) {
        case Kind::EqualsToken:
        case Kind::AmpersandAmpersandEqualsToken:
        case Kind::BarBarEqualsToken:
        case Kind::QuestionQuestionEqualsToken:
            return isRight ? getContextualTypeForAssignmentExpression(binaryExpression) : nullptr;
        case Kind::BarBarToken:
        case Kind::QuestionQuestionToken: {
            // When an || expression has a contextual type, the operands have it too, except when it comes from a binding
            // pattern: then, and when there is none, the right operand has the type of the left one.
            Type* type = getContextualType(binaryExpression, contextFlags);
            const bool isFromPattern =
                type && (type->flags & TypeFlags::Object) && static_cast<ObjectType*>(type)->extra.read().pattern;
            return isRight && (!type || isFromPattern) ? getTypeOfExpression(left) : type;
        }
        case Kind::AmpersandAmpersandToken:
        case Kind::CommaToken: return isRight ? getContextualType(binaryExpression, contextFlags) : nullptr;
        default: return nullptr;
    }
}

// In an assignment the right side has the type of the left side as context. Left sides that are declared by this very
// assignment ("F.x = ...", and "this.x = ..." in JavaScript) have none, so that no type depends on itself.
Type* Checker::getContextualTypeForAssignmentExpression(Node* binary)
{
    // "/** @type {T} */ a.b = expr"
    if (binary->type)
        return getTypeFromTypeNode(binary->type);
    Node* left = binary->expression;
    // "exports = expr" has no contextual type, just as "module.exports = expr".
    Node* const target = getLeftmostExpression(left, false);
    if (isIdentifier(target) && (getResolvedSymbol(target)->flags & SymbolFlags::ModuleExports))
        return nullptr;
    if (!isAccessExpression(left))
        return getTypeOfExpression(left);
    Symbol* declared = binary->symbol ? binary->symbol : left->symbol;
    Node* expr = left->expression;
    if (expr->is(Kind::Identifier)) {
        Symbol* symbol = getExportSymbolOfValueSymbolIfExported(getResolvedSymbol(expr));
        // "module.exports = expr" has no contextual type.
        if (symbol->flags & SymbolFlags::ModuleExports)
            return nullptr;
        if (declared) {
            // If "F" of "F.x = expr" is a variable with an annotation, that type can be asked without a cycle.
            Node* declaration = symbol->valueDeclaration;
            Node* typeNode =
                declaration && declaration->is(Kind::VariableDeclaration) ? declaration->type : static_cast<Node*>(nullptr);
            if (!typeNode)
                return nullptr;
            if (left->is(Kind::PropertyAccessExpression))
                return getTypeOfPropertyOfContextualType(getTypeFromTypeNode(typeNode), left->name->text);
            Type* nameType = checkExpressionCached(left->initializer);
            if (calls::isTypeUsableAsPropertyName(nameType))
                return getTypeOfPropertyOfContextualType(getTypeFromTypeNode(typeNode), getPropertyNameFromType(nameType),
                                                         nameType);
        }
    } else if (expr->is(Kind::ThisKeyword)) {
        Type* thisType = getTypeOfExpression(expr);
        Symbol* symbol = nullptr;
        if (left->is(Kind::PropertyAccessExpression)) {
            Atom name = left->name->text;
            if (isPrivateIdentifier(left->name))
                name = thisType->symbol ? getSymbolNameForPrivateIdentifier(thisType->symbol, name) : nullptr;
            symbol = name ? getPropertyOfType(thisType, name) : nullptr;
        } else {
            Type* nameType = checkExpressionCached(left->initializer);
            if (calls::isTypeUsableAsPropertyName(nameType))
                symbol = getPropertyOfType(thisType, getPropertyNameFromType(nameType));
        }
        // The type of a property without annotation and initializer comes from the assignments in the constructor. To ask
        // for the type of the left side here would find a cycle that is none.
        if (Node* declaration = symbol ? symbol->valueDeclaration : nullptr) {
            if (declaration->is(Kind::PropertyDeclaration) || declaration->is(Kind::PropertySignature))
                return declaration->type || declaration->initializer ? getTypeOfExpression(left) : nullptr;
        }
        // The assignment declares the property.
        if (declared && declared->valueDeclaration && !getEffectiveTypeAnnotationNode(declared->valueDeclaration))
            return nullptr;
    } else if (declared) {
        return nullptr;
    }
    return getTypeOfExpression(left);
}

// ------------------------------------------------- object literals ---

Type* Checker::getTypeOfPropertyOfContextualType(Type* type, Atom name, Type* nameType)
{
    return mapType(
        type,
        [&](Type* t) -> Type* {
            if (!(t->flags & TypeFlags::Intersection))
                return t->flags & TypeFlags::Object ? getTypeOfPropertyOfContextualTypeMember(t, name, nameType) : nullptr;
            // "any" says nothing about the context, but it would take away what the other members say: "unknown" does not.
            TypeVec types;
            const auto append = [&](Type* constituent) {
                if (constituent)
                    types.push_back(constituent->flags & TypeFlags::Any ? unknownType : constituent);
            };
            TypeVec indexInfoCandidates;
            bool ignoreIndexInfos = false;
            const TypeVec constituents = static_cast<IntersectionType*>(t)->types;
            for (Type* constituentType : constituents) {
                if (!(constituentType->flags & TypeFlags::Object))
                    continue;
                if (isGenericMappedType(constituentType) &&
                    getMappedTypeNameTypeKind(static_cast<MappedType*>(constituentType)) !=
                        MappedTypeNameTypeKind::Remapping) {
                    append(getIndexedMappedTypeSubstitutedTypeOfContextualType(static_cast<MappedType*>(constituentType),
                                                                               name, nameType));
                    continue;
                }
                Type* typeOfConcreteProperty = getTypeOfConcretePropertyOfContextualType(constituentType, name);
                if (!typeOfConcreteProperty) {
                    if (!ignoreIndexInfos)
                        indexInfoCandidates.push_back(constituentType);
                    continue;
                }
                ignoreIndexInfos = true;
                indexInfoCandidates.clear();
                append(typeOfConcreteProperty);
            }
            for (Type* candidate : indexInfoCandidates)
                append(getTypeFromIndexInfosOfContextualType(candidate, name, nameType));
            return types.empty() ? nullptr : types.size() == 1 ? types[0] : getIntersectionType(types);
        },
        /*noReductions*/ true);
}

Type* Checker::getTypeOfPropertyOfContextualTypeMember(Type* type, Atom name, Type* nameType)
{
    if (isGenericMappedType(type) &&
        getMappedTypeNameTypeKind(static_cast<MappedType*>(type)) != MappedTypeNameTypeKind::Remapping)
        return getIndexedMappedTypeSubstitutedTypeOfContextualType(static_cast<MappedType*>(type), name, nameType);
    if (Type* concrete = getTypeOfConcretePropertyOfContextualType(type, name))
        return concrete;
    return getTypeFromIndexInfosOfContextualType(type, name, nameType);
}

bool Checker::isExcludedMappedPropertyName(Type* constraint, Type* propertyNameType)
{
    if (constraint->flags & TypeFlags::Conditional) {
        ConditionalType* type = static_cast<ConditionalType*>(constraint);
        return (getReducedType(getTrueTypeFromConditionalType(type))->flags & TypeFlags::Never) &&
               getActualTypeVariable(getFalseTypeFromConditionalType(type)) == getActualTypeVariable(type->checkType) &&
               isTypeAssignableTo(propertyNameType, type->extendsType);
    }
    if (constraint->flags & TypeFlags::Intersection) {
        const TypeVec types = static_cast<IntersectionType*>(constraint)->types;
        return std::any_of(types.begin(), types.end(),
                           [&](Type* t) { return isExcludedMappedPropertyName(t, propertyNameType); });
    }
    return false;
}

Type* Checker::getIndexedMappedTypeSubstitutedTypeOfContextualType(MappedType* type, Atom name, Type* nameType)
{
    Type* propertyNameType = nameType ? nameType : getStringLiteralType(name);
    Type* constraint = getConstraintTypeFromMappedType(type);
    // Conditional types that stand for "all but these" are a special case.
    Type* mappedNameType = getNameTypeFromMappedType(type);
    if ((mappedNameType && isExcludedMappedPropertyName(mappedNameType, propertyNameType)) ||
        isExcludedMappedPropertyName(constraint, propertyNameType))
        return nullptr;
    Type* constraintOfConstraint = getBaseConstraintOfType(constraint);
    if (!isTypeAssignableTo(propertyNameType, constraintOfConstraint ? constraintOfConstraint : constraint))
        return nullptr;
    return substituteIndexedMappedType(type, propertyNameType);
}

Type* Checker::getTypeOfConcretePropertyOfContextualType(Type* type, Atom name)
{
    Symbol* prop = getPropertyOfType(type, name);
    if (!prop)
        return nullptr;
    // isCircularMappedProperty: the type of the property is being worked out.
    if ((prop->checkFlags & CheckFlags::Mapped) && !getSymbolLinks(prop).type &&
        findResolutionCycleStartIndex(prop, TypeSystemPropertyName::Type) >= 0)
        return nullptr;
    return removeMissingType(getTypeOfSymbol(prop), (prop->flags & SymbolFlags::Optional) != 0);
}

Type* Checker::getTypeFromIndexInfosOfContextualType(Type* type, Atom name, Type* nameType)
{
    if (isTupleType(type) && isNumericLiteralName(str(name)) && stringToNumber(str(name)) >= 0) {
        const TupleType* target = static_cast<TupleType*>(getTargetOfReference(type));
        if (Type* restType = getElementTypeOfSliceOfTupleType(type, int(target->fixedLength), /*endSkipCount*/ 0,
                                                              /*writing*/ false, /*noReductions*/ true))
            return restType;
    }
    const IndexInfo* info = findApplicableIndexInfo(getIndexInfosOfStructuredType(type),
                                                    nameType ? nameType : getStringLiteralType(name));
    return info ? info->type : nullptr;
}

// A method of an object literal has the type of the property with its name in the contextual type of the literal.
Type* Checker::getContextualTypeForObjectLiteralMethod(Node* node, std::uint32_t contextFlags)
{
    return node->flags & NodeFlags::InWithStatement ? nullptr
                                                    : getContextualTypeForObjectLiteralElement(node, contextFlags);
}

Type* Checker::getContextualTypeForObjectLiteralElement(Node* element, std::uint32_t contextFlags)
{
    if (element->is(Kind::PropertyAssignment)) {
        if (Type* propertyAssignmentType = getContextualTypeForVariableLikeDeclaration(element, contextFlags))
            return propertyAssignmentType;
    }
    Type* type = getApparentTypeOfContextualType(element->parent, contextFlags);
    if (!type)
        return nullptr;
    // A computed name that is no literal and no unique symbol is in no table of members.
    if (hasBindableName(element))
        return getTypeOfPropertyOfContextualType(type, getSymbolOfDeclaration(element)->escapedName,
                                                 getSymbolLinks(getSymbolOfDeclaration(element)).property.read().nameType);
    if (hasDynamicName(element)) {
        const Node* name = getNameOfDeclaration(element);
        if (name && name->is(Kind::ComputedPropertyName)) {
            Type* exprType = checkExpression(name->expression);
            if (calls::isTypeUsableAsPropertyName(exprType)) {
                if (Type* propType = getTypeOfPropertyOfContextualType(type, getPropertyNameFromType(exprType)))
                    return propType;
            }
        }
    }
    if (!element->name)
        return nullptr;
    Type* nameType = getLiteralTypeFromNameNode(element->name);
    // getApplicableIndexInfo is not used here because it may have to reduce large intersections.
    return mapType(
        type,
        [&](Type* t) -> Type* {
            if (!(t->flags & TypeFlags::StructuredType))
                return nullptr;
            const IndexInfo* info = findApplicableIndexInfo(getIndexInfosOfStructuredType(t), nameType);
            return info ? info->type : nullptr;
        },
        /*noReductions*/ true);
}

// ------------------------------------------------- array literals ---

// In an array literal with the contextual type T, the element at N has the type of the property "N" of T, if there is one.
// Otherwise it has what one gets when one iterates over T.
Type* Checker::getContextualTypeForElementExpression(Type* type, int index, int length, int firstSpreadIndex,
                                                     int lastSpreadIndex)
{
    if (!type)
        return nullptr;
    return mapType(
        type,
        [&](Type* t) -> Type* {
            if (isTupleType(t)) {
                TupleType* target = static_cast<TupleType*>(getTargetOfReference(t));
                const int fixedLength = int(target->fixedLength);
                // Before any spread element, and in the fixed part of the tuple: that element of the tuple.
                if ((firstSpreadIndex < 0 || index < firstSpreadIndex) && index < fixedLength)
                    return removeMissingType(getTypeArguments(t)[index],
                                             (target->elementFlags[index] & ElementFlags::Optional) != 0);
                // When the length is known and the index is after all spread elements, the offset from the end counts.
                const int offset = length >= 0 && (lastSpreadIndex < 0 || index > lastSpreadIndex) ? length - index : 0;
                const int fixedEndLength = offset > 0 && (target->combinedFlags & ElementFlags::Variable)
                                               ? getEndElementCount(target, ElementFlags::Fixed)
                                               : 0;
                if (offset > 0 && offset <= fixedEndLength)
                    return getTypeArguments(t)[getTypeReferenceArity(t) - offset];
                // A union of the element types that are possible, without a reduction of subtypes.
                return getElementTypeOfSliceOfTupleType(
                    t, firstSpreadIndex < 0 ? fixedLength : std::min(fixedLength, firstSpreadIndex),
                    length < 0 || lastSpreadIndex < 0 ? fixedEndLength : std::min(fixedEndLength, length - lastSpreadIndex),
                    /*writing*/ false, /*noReductions*/ true);
            }
            // (An array literal that starts with a spread element counts as one without any: so does TypeScript.)
            if (firstSpreadIndex <= 0 || index < firstSpreadIndex) {
                if (Type* propertyType = getTypeOfPropertyOfContextualType(t, intern(std::to_string(index))))
                    return propertyType;
            }
            return getIteratedTypeOrElementType(IterationUse::Element, t, undefinedType, /*errorNode*/ nullptr,
                                                /*checkAssignability*/ false);
        },
        /*noReductions*/ true);
}

Type* Checker::getContextualImportAttributeType(Node* node)
{
    return getTypeOfPropertyOfContextualType(getGlobalImportAttributesType(/*reportErrors*/ false), node->name->text);
}

// ------------------------------------------------- unions as contexts ---

Type* Checker::discriminateContextualTypeByObjectMembers(Node* node, UnionType* contextualType)
{
    const std::uint64_t key = (std::uint64_t(node->id) << 32) | contextualType->id;
    const auto cached = discriminatedContextualTypes.find(key);
    if (cached != discriminatedContextualTypes.end())
        return cached->second;
    Type* result = getMatchingUnionConstituentForObjectLiteral(contextualType, node);
    if (!result) {
        std::vector<std::pair<PoolFunction<Type*()>, Atom>> discriminators;
        for (Node* p : node->list) {
            if (!p->symbol)
                continue;
            Node* value = p->is(Kind::PropertyAssignment)            ? p->initializer
                          : p->is(Kind::ShorthandPropertyAssignment) ? p->name
                                                                     : static_cast<Node*>(nullptr);
            if (!value || (p->is(Kind::PropertyAssignment) && !isPossiblyDiscriminantValue(value)) ||
                !isDiscriminantProperty(contextualType, p->symbol->escapedName))
                continue;
            discriminators.emplace_back([this, value] { return getContextFreeTypeOfExpression(value); },
                                        p->symbol->escapedName);
        }
        const SymbolTable* members = node->symbol ? node->symbol->members : static_cast<SymbolTable*>(nullptr);
        for (Symbol* s : getPropertiesOfType(contextualType)) {
            // (A table that is not there is an empty one here: the binder makes none for "{}".)
            if ((s->flags & SymbolFlags::Optional) && node->symbol && !(members && members->has(s->escapedName)) &&
                isDiscriminantProperty(contextualType, s->escapedName))
                discriminators.emplace_back([this] { return undefinedType; }, s->escapedName);
        }
        result = discriminateTypeByDiscriminableItems(contextualType, discriminators, [this](Type* s, Type* t) {
            return isTypeAssignableTo(s, t) ? Ternary::True : Ternary::False;
        });
    }
    return discriminatedContextualTypes[key] = result;
}

Type* Checker::discriminateContextualTypeByJSXAttributes(Node* node, UnionType* contextualType)
{
    const std::uint64_t key = (std::uint64_t(node->id) << 32) | contextualType->id;
    const auto cached = discriminatedContextualTypes.find(key);
    if (cached != discriminatedContextualTypes.end())
        return cached->second;
    const Atom jsxChildrenPropertyName = getJsxElementChildrenPropertyName(getJsxNamespaceAt(node));
    std::vector<std::pair<PoolFunction<Type*()>, Atom>> discriminators;
    for (Node* p : node->list) {
        if (!p->symbol || !p->is(Kind::JsxAttribute) || !isDiscriminantProperty(contextualType, p->symbol->escapedName) ||
            (p->initializer && !isPossiblyDiscriminantValue(p->initializer)))
            continue;
        Node* value = p->initializer;
        discriminators.emplace_back([this, value] { return value ? getContextFreeTypeOfExpression(value) : trueType; },
                                    p->symbol->escapedName);
    }
    const SymbolTable* members = node->symbol ? node->symbol->members : static_cast<SymbolTable*>(nullptr);
    const Node* element = node->parent->parent;
    for (Symbol* s : getPropertiesOfType(contextualType)) {
        if (!(s->flags & SymbolFlags::Optional) || !node->symbol)
            continue;
        if (s->escapedName == jsxChildrenPropertyName && element->is(Kind::JsxElement) &&
            hasSemanticJsxChildren(element->list))
            continue;
        if (!(members && members->has(s->escapedName)) && isDiscriminantProperty(contextualType, s->escapedName))
            discriminators.emplace_back([this] { return undefinedType; }, s->escapedName);
    }
    return discriminatedContextualTypes[key] =
               discriminateTypeByDiscriminableItems(contextualType, discriminators, [this](Type* s, Type* t) {
                   return isTypeAssignableTo(s, t) ? Ternary::True : Ternary::False;
               });
}

// The contextual type of an expression where the type parameters have become their constraints. The contextual type may not
// be the declared one: in a call of a generic function, type parameters are replaced by what is inferred so far.
Type* Checker::getApparentTypeOfContextualType(Node* node, std::uint32_t contextFlags)
{
    Type* contextualType = isObjectLiteralMethod(node) ? getContextualTypeForObjectLiteralMethod(node, contextFlags)
                                                       : getContextualType(node, contextFlags);
    Type* instantiatedContextualType = instantiateContextualType(contextualType, node, contextFlags);
    if (!instantiatedContextualType || ((contextFlags & ContextFlags::NoConstraints) &&
                                        (instantiatedContextualType->flags & TypeFlags::TypeVariable)))
        return nullptr;
    // A mapped type stays as it is: its apparent type would be that of its constraint.
    Type* apparentType = mapType(
        instantiatedContextualType,
        [&](Type* t) { return t->objectFlags & ObjectFlags::Mapped && t->flags & TypeFlags::Object ? t : getApparentType(t); },
        /*noReductions*/ true);
    if (apparentType && (apparentType->flags & TypeFlags::Union)) {
        if (node->is(Kind::ObjectLiteralExpression))
            return discriminateContextualTypeByObjectMembers(node, static_cast<UnionType*>(apparentType));
        if (node->is(Kind::JsxAttributes))
            return discriminateContextualTypeByJSXAttributes(node, static_cast<UnionType*>(apparentType));
    }
    return apparentType;
}

Type* Checker::instantiateContextualType(Type* contextualType, Node* node, std::uint32_t contextFlags)
{
    if (!contextualType || !maybeTypeOfKind(contextualType, TypeFlags::Instantiable))
        return contextualType;
    InferenceContext* inferenceContext = getInferenceContext(node);
    if (!inferenceContext)
        return contextualType;
    // If nothing is inferred yet, and no type parameter has a default, nothing is gained: the type parameters would become
    // their constraints, as in the apparent type.
    if ((contextFlags & ContextFlags::Signature) &&
        std::any_of(inferenceContext->inferences.begin(), inferenceContext->inferences.end(),
                    [&](const InferenceInfo* info) { return hasInferenceCandidatesOrDefault(info); })) {
        // For contextual signatures everything that is inferred so far counts, from the return type and from the arguments
        // to the left.
        Type* const type = instantiateInstantiableTypes(contextualType, inferenceContext->nonFixingMapper);
        if (!(type->flags & TypeFlags::AnyOrUnknown))
            return type;
    }
    if (inferenceContext->returnMapper) {
        // For other purposes (whether a literal keeps its literal type) only what is inferred from the return type counts.
        // "boolean" goes away, so that "true" and "false" become "boolean" there.
        Type* type = instantiateInstantiableTypes(contextualType, inferenceContext->returnMapper);
        if (type->flags & (TypeFlags::AnyOrUnknown | TypeFlags::Never))
            return contextualType;
        if (type->flags & TypeFlags::Union) {
            const TypeVec& types = static_cast<UnionType*>(type)->types;
            if (containsType(types, regularFalseType) && containsType(types, regularTrueType))
                return filterType(type, [&](Type* t) { return t != regularFalseType && t != regularTrueType; });
        }
        return type;
    }
    return contextualType;
}

// Replaces only the type parameters, conditional types and so on in the outer unions and intersections: what is inside
// object types stays, because an expression that has them as context is checked with a context of its own.
Type* Checker::instantiateInstantiableTypes(Type* type, TypeMapper* mapper)
{
    if (type->flags & TypeFlags::Instantiable)
        return instantiateType(type, mapper);
    if (!(type->flags & TypeFlags::UnionOrIntersection))
        return type;
    TypeVec types = static_cast<UnionOrIntersectionType*>(type)->types;
    for (Type*& t : types)
        t = instantiateInstantiableTypes(t, mapper);
    return type->flags & TypeFlags::Union ? getUnionType(types, UnionReduction::None) : getIntersectionType(types);
}

// ------------------------------------------------- the contextual type of a place ---

Type* Checker::getContextualType(Node* node, std::uint32_t contextFlags)
{
    if (node->flags & NodeFlags::InWithStatement)
        return nullptr;
    // Cached contextual types were found without flags, so they answer only questions without flags.
    const int index = findContextualNode(node, /*includeCaches*/ contextFlags == 0);
    if (index >= 0)
        return contextualInfos[index].type;
    Node* parent = node->parent;
    if (!parent)
        return nullptr;
    switch (parent->kind) {
        case Kind::VariableDeclaration:
        case Kind::Parameter:
        case Kind::PropertyDeclaration:
        case Kind::PropertySignature:
        case Kind::BindingElement: return getContextualTypeForInitializerExpression(node, contextFlags);
        case Kind::ArrowFunction:
        case Kind::ReturnStatement: return getContextualTypeForReturnExpression(node, contextFlags);
        case Kind::YieldExpression: return getContextualTypeForYieldOperand(parent, contextFlags);
        case Kind::AwaitExpression: return getContextualTypeForAwaitOperand(parent, contextFlags);
        case Kind::CallExpression:
        case Kind::NewExpression: return getContextualTypeForArgument(parent, node);
        case Kind::Decorator: return getContextualTypeForDecorator(parent);
        case Kind::TypeAssertionExpression:
        case Kind::AsExpression:
            return isConstAssertion(parent) ? getContextualType(parent, contextFlags) : getTypeFromTypeNode(parent->type);
        case Kind::BinaryExpression: return getContextualTypeForBinaryOperand(node, contextFlags);
        case Kind::PropertyAssignment:
        case Kind::ShorthandPropertyAssignment: return getContextualTypeForObjectLiteralElement(parent, contextFlags);
        case Kind::SpreadAssignment: return getContextualType(parent->parent, contextFlags);
        case Kind::ArrayLiteralExpression: {
            Type* type = getApparentTypeOfContextualType(parent, contextFlags);
            const auto added = spreadIndicesOfArrayLiterals.try_emplace(parent, -1, -1);
            std::pair<int, int>& spreadIndices = added.first->second;
            if (added.second) {
                for (std::size_t i = 0; i < parent->list.size(); ++i) {
                    if (parent->list[i]->is(Kind::SpreadElement)) {
                        if (spreadIndices.first < 0)
                            spreadIndices.first = int(i);
                        spreadIndices.second = int(i);
                    }
                }
            }
            const std::pair<int, int> spread = spreadIndices;
            return getContextualTypeForElementExpression(type, indexOfNode(parent->list, node), int(parent->list.size()),
                                                         spread.first, spread.second);
        }
        case Kind::ConditionalExpression:
            return node == parent->initializer || node == parent->body ? getContextualType(parent, contextFlags) : nullptr;
        case Kind::TemplateSpan: return getContextualTypeForSubstitutionExpression(parent->parent, node);
        case Kind::ParenthesizedExpression:
        case Kind::NonNullExpression: return getContextualType(parent, contextFlags);
        case Kind::SatisfiesExpression: return getTypeFromTypeNode(parent->type);
        case Kind::ExportAssignment: return tryGetTypeFromEffectiveTypeNode(parent);
        case Kind::JsxExpression: return getContextualTypeForJsxExpression(parent, contextFlags);
        case Kind::JsxAttribute:
        case Kind::JsxSpreadAttribute: return getContextualTypeForJsxAttribute(parent, contextFlags);
        case Kind::JsxOpeningElement:
        case Kind::JsxSelfClosingElement: return getContextualJsxElementAttributesType(parent, contextFlags);
        case Kind::ImportAttribute: return getContextualImportAttributeType(parent);
        default: return nullptr;
    }
}

void Checker::pushCachedContextualType(Node* node)
{
    pushContextualType(node, getContextualType(node), /*isCache*/ true);
}

void Checker::pushContextualType(Node* node, Type* type, bool isCache)
{
    contextualInfos.push_back({node, type, isCache});
}

void Checker::popContextualType()
{
    contextualInfos.pop_back();
}

int Checker::findContextualNode(const Node* node, bool includeCaches)
{
    for (int i = int(contextualInfos.size()) - 1; i >= 0; --i)
        if (contextualInfos[i].node == node && (includeCaches || !contextualInfos[i].isCache))
            return i;
    return -1;
}

void Checker::pushInferenceContext(Node* node, InferenceContext* inferenceContext)
{
    inferenceContextInfos.emplace_back(node, inferenceContext);
}

void Checker::popInferenceContext()
{
    inferenceContextInfos.pop_back();
}

InferenceContext* Checker::getInferenceContext(Node* node)
{
    for (std::size_t i = inferenceContextInfos.size(); i-- > 0;)
        if (isNodeDescendantOf(node, inferenceContextInfos[i].first))
            return inferenceContextInfos[i].second;
    return nullptr;
}

// ------------------------------------------------- contextual signatures ---

Signature* Checker::getIntersectedSignatures(const SignatureVec& signatures)
{
    if (!noImplicitAny || signatures.empty())
        return nullptr;
    Signature* result = signatures[0];
    for (std::size_t i = 1; i < signatures.size() && result; ++i) {
        if (result != signatures[i]) {
            result = compareTypeParametersIdentical(result->typeParameters, signatures[i]->typeParameters)
                         ? combineSignaturesOfIntersectionMembers(result, signatures[i])
                         : nullptr;
        }
    }
    return result;
}

Symbol* Checker::combineIntersectionThisParam(Symbol* left, Symbol* right, TypeMapper* mapper)
{
    if (!left || !right)
        return left ? left : right;
    // Signatures with different types of "this" could be refused here. To allow more calls, the types are united, as for
    // the signatures of a union.
    Type* thisType = getUnionType({getTypeOfSymbol(left), instantiateType(getTypeOfSymbol(right), mapper)});
    return createSymbolWithType(left, thisType);
}

SymbolVec Checker::combineIntersectionParameters(Signature* left, Signature* right, TypeMapper* mapper)
{
    const int leftCount = getParameterCount(left);
    const int rightCount = getParameterCount(right);
    Signature* longest = leftCount >= rightCount ? left : right;
    Signature* shorter = longest == left ? right : left;
    const int longestCount = longest == left ? leftCount : rightCount;
    const bool eitherHasEffectiveRest = hasEffectiveRestParameter(left) || hasEffectiveRestParameter(right);
    const bool needsExtraRestElement = eitherHasEffectiveRest && !hasEffectiveRestParameter(longest);
    SymbolVec params;
    for (int i = 0; i < longestCount; ++i) {
        Type* longestParamType = tryGetTypeAtPosition(longest, i);
        if (longest == right)
            longestParamType = instantiateType(longestParamType, mapper);
        Type* shorterParamType = tryGetTypeAtPosition(shorter, i);
        if (!shorterParamType)
            shorterParamType = unknownType;
        if (shorter == right)
            shorterParamType = instantiateType(shorterParamType, mapper);
        Type* unionParamType = getUnionType({longestParamType, shorterParamType});
        const bool isRestParam = eitherHasEffectiveRest && !needsExtraRestElement && i == longestCount - 1;
        const bool isOptional = i >= getMinArgumentCount(longest) && i >= getMinArgumentCount(shorter);
        const Atom leftName = i >= leftCount ? nullptr : getParameterNameAtPosition(left, i);
        const Atom rightName = i >= rightCount ? nullptr : getParameterNameAtPosition(right, i);
        const Atom paramName = leftName == rightName ? leftName : !leftName ? rightName : !rightName ? leftName : nullptr;
        Symbol* paramSymbol = createSymbol(
            SymbolFlags::FunctionScopedVariable | (isOptional && !isRestParam ? SymbolFlags::Optional : 0u),
            paramName ? paramName : intern("arg" + std::to_string(i)),
            isRestParam ? CheckFlags::RestParameter : isOptional ? CheckFlags::OptionalParameter : 0u);
        getSymbolLinks(paramSymbol).type = isRestParam ? createArrayType(unionParamType) : unionParamType;
        params.push_back(paramSymbol);
    }
    if (needsExtraRestElement) {
        Symbol* restParamSymbol =
            createSymbol(SymbolFlags::FunctionScopedVariable, intern("args"), CheckFlags::RestParameter);
        Type* restType = createArrayType(getTypeAtPosition(shorter, longestCount));
        getSymbolLinks(restParamSymbol).type = shorter == right ? instantiateType(restType, mapper) : restType;
        params.push_back(restParamSymbol);
    }
    return params;
}

Signature* Checker::combineSignaturesOfIntersectionMembers(Signature* left, Signature* right)
{
    TypeVec* typeParams = left->typeParameters ? left->typeParameters : right->typeParameters;
    // The defaults of the type parameters are those of the first signature.
    TypeMapper* paramMapper = left->typeParameters && right->typeParameters
                                  ? createTypeMapper(*right->typeParameters, left->typeParameters)
                                  : nullptr;
    std::uint32_t flags =
        (left->flags | right->flags) & (SignatureFlags::PropagatingFlags & ~std::uint32_t(SignatureFlags::HasRestParameter));
    SymbolVec params = combineIntersectionParameters(left, right, paramMapper);
    if (!params.empty() && (params.back()->checkFlags & CheckFlags::RestParameter))
        flags |= SignatureFlags::HasRestParameter;
    Symbol* thisParam = combineIntersectionThisParam(left->thisParameter, right->thisParameter, paramMapper);
    const int minArgCount = std::max(left->minArgumentCount, right->minArgumentCount);
    Signature* result = createSignature(left->declaration, typeParams, thisParam, std::move(params), nullptr, nullptr,
                                        minArgCount, flags);
    const bool leftIsIntersection = left->compositeKind == TypeFlags::Intersection && left->compositeSignatures;
    result->compositeKind = TypeFlags::Intersection;
    result->compositeSignatures =
        arena.make<SignatureVec>(leftIsIntersection ? *left->compositeSignatures : SignatureVec{left});
    result->compositeSignatures->push_back(right);
    if (paramMapper)
        result->mapper =
            leftIsIntersection && left->mapper ? combineTypeMappers(left->mapper, paramMapper) : paramMapper;
    return result;
}

// If the type has one call signature that takes as many arguments as the function has parameters, that one; of several,
// what they have in common.
Signature* Checker::getContextualCallSignature(Type* type, Node* node)
{
    SignatureVec applicableByArity;
    for (Signature* s : SignatureVec(getSignaturesOfType(type, SignatureKind::Call)))
        if (!isAritySmaller(s, node))
            applicableByArity.push_back(s);
    return applicableByArity.size() == 1 ? applicableByArity[0] : getIntersectedSignatures(applicableByArity);
}

Signature* Checker::getContextualSignatureForFunctionLikeDeclaration(Node* node)
{
    // Only function expressions, arrow functions and methods of object literals have a contextual type.
    return isFunctionExpressionOrArrowFunction(node) || isObjectLiteralMethod(node) ? getContextualSignature(node) : nullptr;
}

// The contextual signature of a function: that of its contextual type if this is no union. If it is one, the signatures of
// the members that have any must be the same but for their return types; the result returns the union of those.
Signature* Checker::getContextualSignature(Node* node)
{
    Type* type = getApparentTypeOfContextualType(node, ContextFlags::Signature);
    if (!type)
        return nullptr;
    if (!(type->flags & TypeFlags::Union))
        return getContextualCallSignature(type, node);
    SignatureVec signatureList;
    const TypeVec types = static_cast<UnionType*>(type)->types;
    for (Type* current : types) {
        Signature* signature = getContextualCallSignature(current, node);
        if (!signature)
            continue;
        if (!signatureList.empty() &&
            compareSignaturesIdentical(signatureList[0], signature, /*partialMatch*/ false, /*ignoreThisTypes*/ true,
                                       /*ignoreReturnTypes*/ true,
                                       [this](Type* s, Type* t) { return compareTypesIdentical(s, t); }) == Ternary::False)
            return nullptr;
        signatureList.push_back(signature);
    }
    if (signatureList.empty())
        return nullptr;
    return signatureList.size() == 1 ? signatureList[0] : createUnionSignature(signatureList[0], signatureList);
}

// ------------------------------------------------- "this" ---

Type* Checker::getThisTypeOfObjectLiteralFromContextualType(Node* containingLiteral, Type* contextualType)
{
    const auto getThisTypeArgument = [&](Type* type) -> Type* {
        return (type->flags & TypeFlags::Object) && (type->objectFlags & ObjectFlags::Reference) &&
                       getTargetOfReference(type) == globalThisType
                   ? getTypeArguments(type)[0]
                   : nullptr;
    };
    Node* literal = containingLiteral;
    Type* type = contextualType;
    while (type) {
        Type* thisType = mapType(type, [&](Type* t) -> Type* {
            if (!(t->flags & TypeFlags::Intersection))
                return getThisTypeArgument(t);
            for (Type* member : static_cast<IntersectionType*>(t)->types)
                if (Type* argument = getThisTypeArgument(member))
                    return argument;
            return nullptr;
        });
        if (thisType)
            return thisType;
        if (!literal->parent->is(Kind::PropertyAssignment))
            break;
        literal = literal->parent->parent;
        type = getApparentTypeOfContextualType(literal);
    }
    return nullptr;
}

Type* Checker::getContextualThisParameterType(Node* func)
{
    if (func->is(Kind::ArrowFunction))
        return nullptr;
    if (isContextSensitiveFunctionOrObjectLiteralMethod(func)) {
        const Signature* contextualSignature = getContextualSignature(func);
        if (contextualSignature && contextualSignature->thisParameter)
            return getTypeOfSymbol(contextualSignature->thisParameter);
    }
    const bool inJs = isInJSFile(func);
    if (!noImplicitThis && !inJs)
        return nullptr;
    if (Node* containingLiteral = getContainingObjectLiteral(func)) {
        // A method of an object literal. If the contextual type of the literal includes a ThisType<T>, "this" is T; the
        // literals around this one are asked too.
        Type* contextualType = getApparentTypeOfContextualType(containingLiteral);
        if (Type* thisType = getThisTypeOfObjectLiteralFromContextualType(containingLiteral, contextualType)) {
            const InferenceContext* context = getInferenceContext(containingLiteral);
            return context ? instantiateType(thisType, context->mapper) : thisType;
        }
        // Without one, "this" is the contextual type of the literal without null and undefined, or the literal's own type.
        return getWidenedType(contextualType ? getNonNullableType(contextualType)
                                             : checkExpressionCached(containingLiteral));
    }
    // In "obj.xxx = function () {...}" and "obj[xxx] = function () {...}", "this" is "obj".
    const Node* parent = walkUpParenthesizedExpressions(func->parent);
    if (isAssignmentExpression(parent) && isAccessExpression(parent->expression)) {
        Node* expression = parent->expression->expression;
        // But it is not "exports" in "exports.Point = function (x, y) { this.x = x; }", and not "module".
        if (inJs && isIdentifier(expression)) {
            const SourceFile* sourceFile = getSourceFileOfNode(parent);
            const Symbol* symbol = sourceFile->commonJsModuleIndicator ? getResolvedSymbol(expression) : nullptr;
            if (symbol && (symbol->flags & SymbolFlags::ModuleExports))
                return nullptr;
        }
        return getWidenedType(checkExpressionCached(expression));
    }
    return nullptr;
}

// ------------------------------------------------- context sensitivity ---

bool Checker::containsThis(Node* func)
{
    const auto added = functionsThatContainThis.try_emplace(func, false);
    if (added.second)
        added.first->second = usesThis(func);
    return added.first->second;
}

bool Checker::hasContextSensitiveParameters(const Node* node)
{
    // A function with type parameters or a whole signature in "@type" does not depend on its context.
    if (!node->typeParameters.empty() || (node->ext && node->ext->fullSignature))
        return false;
    // A parameter without an annotation does.
    for (const Node* p : node->list)
        if (!getEffectiveTypeAnnotationNode(p))
            return true;
    if (!node->is(Kind::ArrowFunction)) {
        // If the first parameter is not "this", the function has a "this" that gets its type from the context. That counts
        // only when it is used.
        if (node->list.empty() || !parameterIsThisKeyword(node->list[0]))
            return containsThis(const_cast<Node*>(node));
    }
    return false;
}

bool Checker::hasContextSensitiveReturnExpression(Node* node)
{
    if (!node->typeParameters.empty() || getEffectiveReturnTypeNode(node) || !node->body)
        return false;
    if (!node->body->is(Kind::Block))
        return isContextSensitive(node->body);
    return forEachReturnStatement(
        node->body, [this](Node* statement) { return statement->expression && isContextSensitive(statement->expression); });
}

bool Checker::hasContextSensitiveYieldExpression(Node* node)
{
    if (!(getFunctionFlags(node) & FunctionFlags::Generator) || !node->body)
        return false;
    bool result = false;
    forEachYieldExpression(node->body, [&](Node* yieldExpression) {
        result = result || (yieldExpression->expression && isContextSensitive(yieldExpression->expression));
    });
    return result;
}

bool Checker::isContextSensitiveFunctionLikeDeclaration(Node* node)
{
    return hasContextSensitiveParameters(node) || hasContextSensitiveReturnExpression(node) ||
           hasContextSensitiveYieldExpression(node);
}

bool Checker::isContextSensitiveFunctionOrObjectLiteralMethod(Node* func)
{
    return (isFunctionExpressionOrArrowFunction(func) || isObjectLiteralMethod(func)) &&
           isContextSensitiveFunctionLikeDeclaration(func);
}

// True for a function expression with parameters or a "this" that get their types from the context, and for an expression
// with such a function in a place that passes its context on.
bool Checker::isContextSensitive(Node* node)
{
    const auto some = [this](NodeList list) {
        return std::any_of(list.begin(), list.end(), [this](Node* n) { return isContextSensitive(n); });
    };
    switch (node->kind) {
        case Kind::FunctionExpression:
        case Kind::ArrowFunction:
        case Kind::MethodDeclaration:
        case Kind::FunctionDeclaration: return isContextSensitiveFunctionLikeDeclaration(node);
        case Kind::ObjectLiteralExpression:
        case Kind::ArrayLiteralExpression: return some(node->list);
        case Kind::ConditionalExpression: return isContextSensitive(node->initializer) || isContextSensitive(node->body);
        case Kind::BinaryExpression:
            return (node->token->is(Kind::BarBarToken) || node->token->is(Kind::QuestionQuestionToken)) &&
                   (isContextSensitive(node->expression) || isContextSensitive(node->initializer));
        case Kind::PropertyAssignment: return isContextSensitive(node->initializer);
        case Kind::ParenthesizedExpression: return isContextSensitive(node->expression);
        case Kind::JsxAttributes:
            return some(node->list) || (node->parent->is(Kind::JsxOpeningElement) && some(node->parent->parent->list));
        case Kind::JsxAttribute: return node->initializer && isContextSensitive(node->initializer);
        case Kind::JsxExpression:
        case Kind::YieldExpression: return node->expression && isContextSensitive(node->expression);
        default: return false;
    }
}

// ------------------------------------------------- "const" contexts ---

/// "{ type: "json" }" in "import("x", { with: { type: "json" } })".
static bool isImportCallAttributes(const Node* node)
{
    const Node* const property = node->parent;
    if (!node->is(Kind::ObjectLiteralExpression) || !property->is(Kind::PropertyAssignment) || !property->name->text ||
        str(property->name->text) != "with")
        return false;
    const Node* options = property->parent;
    while (options->parent->is(Kind::ParenthesizedExpression))
        options = options->parent;
    return isImportCall(options->parent) && options->parent->list.size() > 1 && options->parent->list[1] == options;
}

bool Checker::isConstContext(Node* node)
{
    Node* parent = node->parent;
    if (!parent)
        return false;
    if (isAssertionExpression(parent) && isConstTypeReference(parent->type))
        return true;
    if (calls::isValidConstAssertionArgument(*this, node) && isConstTypeVariable(getContextualType(node)))
        return true;
    if (isImportCallAttributes(node))
        return true;
    switch (parent->kind) {
        case Kind::ParenthesizedExpression:
        case Kind::ArrayLiteralExpression:
        case Kind::SpreadElement: return isConstContext(parent);
        case Kind::PropertyAssignment:
        case Kind::ShorthandPropertyAssignment:
        case Kind::TemplateSpan: return isConstContext(parent->parent);
        default: return false;
    }
}

bool Checker::isConstTypeVariable(Type* type, int depth)
{
    if (!type || depth >= 5)
        return false;
    if (type->flags & TypeFlags::TypeParameter) {
        return type->symbol &&
               std::any_of(type->symbol->declarations.begin(), type->symbol->declarations.end(),
                           [](const Node* d) { return hasSyntacticModifier(d, ModifierFlags::Const); });
    }
    if (type->flags & TypeFlags::UnionOrIntersection) {
        const TypeVec types = static_cast<UnionOrIntersectionType*>(type)->types;
        return std::any_of(types.begin(), types.end(), [&](Type* t) { return isConstTypeVariable(t, depth); });
    }
    if (type->flags & TypeFlags::IndexedAccess)
        return isConstTypeVariable(static_cast<IndexedAccessType*>(type)->objectType, depth + 1);
    if (type->flags & TypeFlags::Conditional)
        return isConstTypeVariable(getConstraintOfConditionalType(static_cast<ConditionalType*>(type)), depth + 1);
    if (type->flags & TypeFlags::Substitution)
        return isConstTypeVariable(static_cast<SubstitutionType*>(type)->baseType, depth);
    if (!(type->flags & TypeFlags::Object))
        return false;
    if (type->objectFlags & ObjectFlags::Mapped)
        return isConstTypeVariable(getHomomorphicTypeVariable(static_cast<MappedType*>(type)), depth);
    if (isGenericTupleType(type)) {
        const PoolVector<std::uint32_t>& elementFlags = static_cast<TupleType*>(getTargetOfReference(type))->elementFlags;
        const TypeVec elementTypes = getTypeArguments(type);
        for (std::size_t i = 0; i < elementFlags.size() && i < elementTypes.size(); ++i)
            if ((elementFlags[i] & ElementFlags::Variadic) && isConstTypeVariable(elementTypes[i], depth))
                return true;
    }
    return false;
}

}  // namespace tsc
}  // namespace internal
}  // namespace script
