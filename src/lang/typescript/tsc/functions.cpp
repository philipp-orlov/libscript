// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Functions: function expressions and the types they get from their context, return types and type predicates from bodies,
// generators, switch statements that leave nothing over, and the calls that decorators stand for.
#include <algorithm>

#include "calls.hpp"

namespace script {
namespace internal {
namespace tsc {

namespace calls {
namespace {

void pushIfUnique(TypeVec& types, Type* type)
{
    if (std::find(types.begin(), types.end(), type) == types.end())
        types.push_back(type);
}

/// Function expressions and methods of object literals may return "never" without saying so; declarations return void.
bool mayReturnNever(const Node* func)
{
    return isFunctionExpressionOrArrowFunction(func) ||
           (func->is(Kind::MethodDeclaration) && func->parent->is(Kind::ObjectLiteralExpression));
}

/// What is known when "typeof x" is none of the strings of a switch.
std::uint32_t getNotEqualFactsFromTypeofSwitch(const PoolVector<Atom>& witnesses)
{
    std::uint32_t facts = TypeFacts::None;
    for (const Atom witness : witnesses) {
        if (!witness)
            continue;
        const std::string_view name = str(witness);
        facts |= name == "string"      ? TypeFacts::TypeofNEString
                 : name == "number"    ? TypeFacts::TypeofNENumber
                 : name == "bigint"    ? TypeFacts::TypeofNEBigInt
                 : name == "boolean"   ? TypeFacts::TypeofNEBoolean
                 : name == "symbol"    ? TypeFacts::TypeofNESymbol
                 : name == "undefined" ? TypeFacts::NEUndefined
                 : name == "object"    ? TypeFacts::TypeofNEObject
                 : name == "function"  ? TypeFacts::TypeofNEFunction
                                       : TypeFacts::TypeofNEHostObject;
    }
    return facts;
}

Type* getParentTypeOfClassElement(Checker& c, Node* element)
{
    Symbol* classSymbol = c.getSymbolOfDeclaration(element->parent);
    return isStatic(element) ? c.getTypeOfSymbol(classSymbol) : c.getDeclaredTypeOfSymbol(classSymbol);
}

Type* getClassElementPropertyKeyType(Checker& c, Node* element)
{
    if (element->name->is(Kind::ComputedPropertyName)) {
        Type* nameType = c.checkComputedPropertyName(element->name);
        return c.isTypeAssignableToKind(nameType, TypeFlags::ESSymbolLike) ? nameType : c.stringType;
    }
    return element->name->text ? c.getStringLiteralType(element->name->text) : c.stringType;
}

}  // namespace
}  // namespace calls

using namespace calls;

// ------------------------------------------------- function expressions ---

Type* Checker::checkFunctionExpressionOrObjectLiteralMethod(Node* node, std::uint32_t checkMode)
{
    checkNodeDeferred(node);
    if (node->is(Kind::FunctionExpression))
        checkCollisionsForDeclarationName(node, node->name);

    // A function that depends on its context is left out for now: anyFunctionType fits everywhere.
    if ((checkMode & CheckMode::SkipContextSensitive) && isContextSensitive(node)) {
        // If only the body depends on the context, the return type keeps what does not: that is good for first inferences.
        if (!getEffectiveReturnTypeNode(node) && !hasContextSensitiveParameters(node)) {
            Signature* contextualSignature = getContextualSignature(node);
            if (contextualSignature && couldContainTypeVariables(getReturnTypeOfSignature(contextualSignature))) {
                NodeLinks& links = getNodeLinks(node);
                if (links.extra().contextFreeType)
                    return links.extra().contextFreeType;
                Type* returnType = getReturnTypeFromBody(node, checkMode);
                Signature* returnOnlySignature = createSignature(nullptr, nullptr, nullptr, {}, returnType, nullptr, 0,
                                                                 SignatureFlags::IsNonInferrable);
                Type* returnOnlyType = createAnonymousType(node->symbol, emptySymbols, {returnOnlySignature}, {}, {});
                returnOnlyType->objectFlags |= ObjectFlags::NonInferrableType;
                return links.writeExtra().contextFreeType = returnOnlyType;
            }
        }
        return anyFunctionType;
    }

    if (!checkGrammarFunctionLikeDeclaration(node) && node->is(Kind::FunctionExpression))
        checkGrammarForGenerator(node);
    contextuallyCheckFunctionExpressionOrObjectLiteralMethod(node, checkMode);
    return getTypeOfSymbol(getSymbolOfDeclaration(node));
}

void Checker::contextuallyCheckFunctionExpressionOrObjectLiteralMethod(Node* node, std::uint32_t checkMode)
{
    NodeLinks& links = getNodeLinks(node);
    if (links.flags & NodeCheckFlags::ContextChecked)
        return;
    Signature* contextualSignature = getContextualSignature(node);
    // When a check starts at a function that is an argument, to ask for its context resolves the call, and that comes back
    // here. Then the parameters have their types already.
    if (links.flags & NodeCheckFlags::ContextChecked)
        return;
    links.flags |= NodeCheckFlags::ContextChecked;
    const SignatureVec signatures =
        getSignaturesOfType(getTypeOfSymbol(getSymbolOfDeclaration(node)), SignatureKind::Call);
    if (signatures.empty())
        return;
    Signature* signature = signatures[0];
    if (isContextSensitive(node)) {
        if (contextualSignature) {
            InferenceContext* inferenceContext = getInferenceContext(node);
            Signature* instantiatedContextualSignature = nullptr;
            if (checkMode & CheckMode::Inferential) {
                inferFromAnnotatedParametersAndReturn(signature, contextualSignature, inferenceContext);
                Type* restType = getEffectiveRestType(contextualSignature);
                if (restType && (restType->flags & TypeFlags::TypeParameter))
                    instantiatedContextualSignature =
                        instantiateSignature(contextualSignature, inferenceContext->nonFixingMapper);
            }
            if (!instantiatedContextualSignature)
                instantiatedContextualSignature =
                    inferenceContext ? instantiateSignature(contextualSignature, inferenceContext->mapper)
                                     : contextualSignature;
            assignContextualParameterTypes(signature, instantiatedContextualSignature);
        } else {
            // The parameters get their types now, so that the missing context shows in the same way everywhere.
            assignNonContextualParameterTypes(signature);
        }
    } else if (contextualSignature && node->typeParameters.empty() && (checkMode & CheckMode::Inferential) &&
               contextualSignature->parameters.size() > node->list.size()) {
        inferFromAnnotatedParametersAndReturn(signature, contextualSignature, getInferenceContext(node));
    }
    if (contextualSignature && !getReturnTypeFromAnnotation(node) && !signature->resolvedReturnType) {
        // (This type stays: with SkipContextSensitive it could hold anyFunctionType.)
        Type* returnType = getReturnTypeFromBody(node, checkMode & ~std::uint32_t(CheckMode::SkipContextSensitive));
        if (!signature->resolvedReturnType)
            signature->resolvedReturnType = returnType;
    }
    checkSignatureDeclaration(node);
}

void Checker::checkFunctionExpressionOrObjectLiteralMethodDeferred(Node* node)
{
    Type* returnType = getReturnTypeFromAnnotation(node);
    checkAllCodePathsInNonVoidFunctionReturnOrThrow(node, returnType);
    if (!node->body)
        return;
    if (Node* const fullSignature = node->ext ? node->ext->fullSignature : nullptr) {
        checkSourceElement(fullSignature);
        if (!getContextualCallSignature(getTypeFromTypeNode(fullSignature), node))
            error(fullSignature, Diagnostics::A_JSDoc_type_tag_on_a_function_must_have_a_signature_with_the_correct_number_of_arguments);
    }
    // Without an annotation, the return type of the body is worked out here at the latest: that reports an implicit "any".
    if (!getEffectiveReturnTypeNode(node))
        getReturnTypeOfSignature(getSignatureFromDeclaration(node));
    if (node->body->is(Kind::Block)) {
        checkSourceElement(node->body);
        return;
    }
    // The expression of an arrow function is like the one of a return statement.
    Type* exprType = checkExpression(node->body);
    Type* returnOrPromisedType = returnType ? unwrapReturnType(returnType, getFunctionFlags(node)) : nullptr;
    if (returnOrPromisedType)
        checkReturnExpression(node, returnOrPromisedType, node->body, node->body, exprType);
}

// ------------------------------------------------- types of parameters ---

void Checker::inferFromAnnotatedParametersAndReturn(Signature* signature, Signature* context,
                                                    InferenceContext* inferenceContext)
{
    const std::size_t len = signature->parameters.size() - (signature->flags & SignatureFlags::HasRestParameter ? 1 : 0);
    for (std::size_t i = 0; i < len; ++i) {
        const Node* declaration = signature->parameters[i]->valueDeclaration;
        if (Node* typeNode = getEffectiveTypeAnnotationNode(declaration)) {
            Type* source = addOptionality(getTypeFromTypeNode(typeNode), /*isProperty*/ false,
                                          isOptionalDeclaration(declaration));
            inferTypes(inferenceContext->inferences, source, getTypeAtPosition(context, int(i)));
        }
    }
    if (Node* typeNode = getEffectiveReturnTypeNode(signature->declaration))
        inferTypes(inferenceContext->inferences, getTypeFromTypeNode(typeNode), getReturnTypeOfSignature(context));
}

void Checker::assignContextualParameterTypes(Signature* signature, Signature* context)
{
    if (context->typeParameters) {
        // A signature that has type parameters already was here before.
        if (signature->typeParameters)
            return;
        signature->typeParameters = context->typeParameters;
    }
    if (context->thisParameter) {
        const Symbol* parameter = signature->thisParameter;
        if (!parameter || (parameter->valueDeclaration && !parameter->valueDeclaration->type)) {
            if (!parameter)
                signature->thisParameter = createSymbolWithType(context->thisParameter, nullptr);
            assignParameterType(signature->thisParameter, getTypeOfSymbol(context->thisParameter));
        }
    }
    const bool hasRest = (signature->flags & SignatureFlags::HasRestParameter) != 0;
    const std::size_t len = signature->parameters.size() - (hasRest ? 1 : 0);
    for (std::size_t i = 0; i < len; ++i) {
        Symbol* parameter = signature->parameters[i];
        Node* declaration = parameter->valueDeclaration;
        if (getEffectiveTypeAnnotationNode(declaration))
            continue;
        Type* contextualType = tryGetTypeAtPosition(context, int(i));
        if (contextualType && declaration && declaration->initializer) {
            // A default value that does not fit the context, but has a wider type, gives its type to the parameter.
            Type* initializerType = checkDeclarationInitializer(declaration, CheckMode::Normal);
            if (!isTypeAssignableTo(initializerType, contextualType)) {
                initializerType = widenTypeInferredFromInitializer(declaration, initializerType);
                if (isTypeAssignableTo(contextualType, initializerType))
                    contextualType = initializerType;
            }
        }
        assignParameterType(parameter, contextualType);
    }
    if (hasRest) {
        // The parameter may be one that the use of "arguments" in a JavaScript function has made.
        Symbol* parameter = signature->parameters.back();
        if (parameter->valueDeclaration ? !getEffectiveTypeAnnotationNode(parameter->valueDeclaration)
                                        : (parameter->checkFlags & CheckFlags::DeferredType) != 0)
            assignParameterType(parameter, getRestTypeAtPosition(context, int(len)));
    }
}

void Checker::assignNonContextualParameterTypes(Signature* signature)
{
    if (signature->thisParameter)
        assignParameterType(signature->thisParameter);
    for (Symbol* parameter : signature->parameters)
        assignParameterType(parameter);
}

void Checker::assignParameterType(Symbol* parameter, Type* contextualType)
{
    if (getSymbolLinks(parameter).type)
        return;
    Node* declaration = parameter->valueDeclaration;
    Type* type = contextualType ? contextualType
                 : declaration  ? getWidenedTypeForVariableLikeDeclaration(declaration, /*reportErrors*/ true)
                                : getTypeOfSymbol(parameter);
    type = addOptionality(type, /*isProperty*/ false,
                          declaration && !declaration->initializer && isOptionalDeclaration(declaration));
    if (declaration && !declaration->name->is(Kind::Identifier)) {
        // If nothing is known, the pattern says what there must be at least.
        if (type == unknownType)
            type = getTypeFromBindingPattern(declaration->name);
        getSymbolLinks(parameter).type = type;
        assignBindingElementTypes(declaration->name, type);
        return;
    }
    getSymbolLinks(parameter).type = type;
}

void Checker::assignBindingElementTypes(Node* pattern, Type* parentType)
{
    for (Node* element : pattern->list) {
        if (element->is(Kind::OmittedExpression) || !element->name)
            continue;
        Type* type = getBindingElementTypeFromParentType(element, parentType);
        if (element->name->is(Kind::Identifier))
            getSymbolLinks(getSymbolOfDeclaration(element)).type = type;
        else
            assignBindingElementTypes(element->name, type);
    }
}

// ------------------------------------------------- return types ---

Type* Checker::unwrapReturnType(Type* returnType, unsigned functionFlags)
{
    const bool isAsync = (functionFlags & FunctionFlags::Async) != 0;
    if (functionFlags & FunctionFlags::Generator) {
        Type* returnIterationType =
            getIterationTypeOfGeneratorFunctionReturnType(IterationTypeKind::Return, returnType, isAsync);
        if (!returnIterationType)
            return errorType;
        return isAsync ? getAwaitedTypeNoAlias(unwrapAwaitedType(returnIterationType)) : returnIterationType;
    }
    if (!isAsync)
        return returnType;
    Type* awaitedType = getAwaitedTypeNoAlias(returnType);
    return awaitedType ? awaitedType : errorType;
}

Type* Checker::getReturnTypeFromBody(Node* func, std::uint32_t checkMode)
{
    if (!func->body)
        return errorType;
    const unsigned functionFlags = getFunctionFlags(func);
    const bool isAsync = (functionFlags & FunctionFlags::Async) != 0;
    const bool isGenerator = (functionFlags & FunctionFlags::Generator) != 0;
    Type* returnType = nullptr;
    Type* yieldType = nullptr;
    Type* nextType = nullptr;
    Type* fallbackReturnType = voidType;
    if (!func->body->is(Kind::Block)) {
        returnType = checkExpressionCached(func->body, checkMode & ~std::uint32_t(CheckMode::SkipGenericFunctions));
        if (isConstContext(func->body))
            returnType = getRegularTypeOfLiteralType(returnType);
        if (isAsync) {
            // What an async function returns is awaited: a promise of a promise is the same as the inner one.
            returnType = unwrapAwaitedType(checkAwaitedType(
                returnType, /*withAlias*/ false, func,
                Diagnostics::
                    The_return_type_of_an_async_function_must_either_be_a_valid_promise_or_must_not_contain_a_callable_then_member));
        }
    } else if (isGenerator) {
        const TypeVec* returnTypes = checkAndAggregateReturnExpressionTypes(func, checkMode);
        if (!returnTypes)
            fallbackReturnType = neverType;
        else if (!returnTypes->empty())
            returnType = getUnionType(*returnTypes, UnionReduction::Subtype);
        TypeVec yieldTypes, nextTypes;
        checkAndAggregateYieldOperandTypes(func, checkMode, yieldTypes, nextTypes);
        yieldType = yieldTypes.empty() ? nullptr : getUnionType(yieldTypes, UnionReduction::Subtype);
        nextType = nextTypes.empty() ? nullptr : getIntersectionType(nextTypes);
    } else {
        const TypeVec* types = checkAndAggregateReturnExpressionTypes(func, checkMode);
        // Without a reachable end and without values, the function never returns.
        if (!types)
            return isAsync ? createPromiseReturnType(func, neverType) : neverType;
        if (types->empty()) {
            // The result is "undefined" instead of "void" when the context asks for that.
            Type* contextualReturnType = getContextualReturnType(func);
            Type* unwrapped = contextualReturnType ? unwrapReturnType(contextualReturnType, functionFlags) : nullptr;
            Type* emptyReturnType =
                unwrapped && someType(unwrapped, [](Type* t) { return (t->flags & TypeFlags::Undefined) != 0; }) ? undefinedType
                                                                                                                : voidType;
            return isAsync ? createPromiseReturnType(func, emptyReturnType) : emptyReturnType;
        }
        returnType = getUnionType(*types, UnionReduction::Subtype);
    }

    if (yieldType)
        reportErrorsFromWidening(func, yieldType, WideningKind::GeneratorYield);
    if (returnType)
        reportErrorsFromWidening(func, returnType, WideningKind::FunctionReturn);
    if (nextType)
        reportErrorsFromWidening(func, nextType, WideningKind::GeneratorNext);
    if ((returnType && isUnitType(returnType)) || (yieldType && isUnitType(yieldType)) ||
        (nextType && isUnitType(nextType))) {
        // A literal keeps its type when the context asks for one.
        Signature* contextualSignature = getContextualSignatureForFunctionLikeDeclaration(func);
        Type* contextualType = nullptr;
        if (contextualSignature) {
            if (contextualSignature != getSignatureFromDeclaration(func))
                contextualType =
                    instantiateContextualType(getReturnTypeOfSignature(contextualSignature), func, ContextFlags::None);
            else if (!isGenerator)
                contextualType = returnType;
        }
        if (isGenerator) {
            yieldType = getWidenedLiteralLikeTypeForContextualIterationTypeIfNeeded(yieldType, contextualType,
                                                                                    IterationTypeKind::Yield, isAsync);
            returnType = getWidenedLiteralLikeTypeForContextualIterationTypeIfNeeded(returnType, contextualType,
                                                                                     IterationTypeKind::Return, isAsync);
            nextType = getWidenedLiteralLikeTypeForContextualIterationTypeIfNeeded(nextType, contextualType,
                                                                                   IterationTypeKind::Next, isAsync);
        } else {
            returnType = getWidenedLiteralLikeTypeForContextualReturnTypeIfNeeded(returnType, contextualType, isAsync);
        }
    }
    if (yieldType)
        yieldType = getWidenedType(yieldType);
    if (returnType)
        returnType = getWidenedType(returnType);
    if (nextType)
        nextType = getWidenedType(nextType);

    if (isGenerator) {
        if (!nextType)
            nextType = getContextualIterationType(IterationTypeKind::Next, func);
        return createGeneratorType(yieldType ? yieldType : neverType, returnType ? returnType : fallbackReturnType,
                                   nextType ? nextType : unknownType, isAsync);
    }
    // An async function gives a promise of its own, whatever kind of promise the body returns.
    if (!returnType)
        returnType = voidType;
    return isAsync ? createPromiseType(returnType) : returnType;
}

Type* Checker::createGeneratorType(Type* yieldType, Type* returnType, Type* nextType, bool isAsyncGenerator)
{
    if (isAsyncGenerator) {
        yieldType = getAwaitedType(yieldType);
        returnType = getAwaitedType(returnType);
    }
    const TypeVec typeArguments{yieldType ? yieldType : unknownType, returnType ? returnType : unknownType, nextType};
    Type* globalGeneratorType = isAsyncGenerator ? getGlobalAsyncGeneratorType(/*reportErrors*/ false)
                                                 : getGlobalGeneratorType(/*reportErrors*/ false);
    if (globalGeneratorType != emptyGenericType)
        return createTypeFromGenericGlobalType(globalGeneratorType, typeArguments);
    // A library without "Generator" may have "IterableIterator".
    const auto getIterableIteratorType = [&](bool reportErrors) {
        return isAsyncGenerator ? getGlobalAsyncIterableIteratorType(reportErrors)
                                : getGlobalIterableIteratorType(reportErrors);
    };
    Type* globalIterableIteratorType = getIterableIteratorType(false);
    if (globalIterableIteratorType != emptyGenericType)
        return createTypeFromGenericGlobalType(globalIterableIteratorType, typeArguments);
    getIterableIteratorType(true);
    return emptyObjectType;
}

bool Checker::checkGeneratorInstantiationAssignabilityToReturnType(Type* returnType, unsigned functionFlags,
                                                                   Node* errorNode)
{
    const bool isAsync = (functionFlags & FunctionFlags::Async) != 0;
    Type* yieldType = getIterationTypeOfGeneratorFunctionReturnType(IterationTypeKind::Yield, returnType, isAsync);
    if (!yieldType)
        yieldType = anyType;
    Type* generatorReturnType =
        getIterationTypeOfGeneratorFunctionReturnType(IterationTypeKind::Return, returnType, isAsync);
    Type* nextType = getIterationTypeOfGeneratorFunctionReturnType(IterationTypeKind::Next, returnType, isAsync);
    Type* generatorInstantiation = createGeneratorType(yieldType, generatorReturnType ? generatorReturnType : yieldType,
                                                       nextType ? nextType : unknownType, isAsync);
    return checkTypeAssignableTo(generatorInstantiation, returnType, errorNode);
}

Type* Checker::getYieldedTypeOfYieldExpression(Node* node, Type* expressionType, Type* sentType, bool isAsync)
{
    if (expressionType == silentNeverType)
        return silentNeverType;
    Node* errorNode = node->expression ? node->expression : node;
    // "yield*" gives what one gets when one iterates over the operand.
    Type* yieldedType = node->token
                            ? checkIteratedTypeOrElementType(isAsync ? IterationUse::AsyncYieldStar : IterationUse::YieldStar,
                                                             expressionType, sentType, errorNode)
                            : expressionType;
    if (!isAsync)
        return yieldedType;
    return getAwaitedType(
        yieldedType, errorNode,
        node->token
            ? &Diagnostics::
                  Type_of_iterated_elements_of_a_yield_Asterisk_operand_must_either_be_a_valid_promise_or_must_not_contain_a_callable_then_member
            : &Diagnostics::
                  Type_of_yield_operand_in_an_async_generator_must_either_be_a_valid_promise_or_must_not_contain_a_callable_then_member);
}

void Checker::checkAndAggregateYieldOperandTypes(Node* func, std::uint32_t checkMode, TypeVec& yieldTypes,
                                                 TypeVec& nextTypes)
{
    const bool isAsync = (getFunctionFlags(func) & FunctionFlags::Async) != 0;
    forEachYieldExpression(func->body, [&](Node* yieldExpression) {
        Node* operand = yieldExpression->expression;
        Type* operandType = operand ? checkExpression(operand, checkMode) : undefinedWideningType;
        if (operand && isConstContext(operand))
            operandType = getRegularTypeOfLiteralType(operandType);
        if (Type* yieldedType = getYieldedTypeOfYieldExpression(yieldExpression, operandType, anyType, isAsync))
            pushIfUnique(yieldTypes, yieldedType);
        Type* nextType = nullptr;
        if (yieldExpression->token) {
            const IterationTypes* iterationTypes = getIterationTypesOfIterable(
                operandType, isAsync ? IterationUse::AsyncYieldStar : IterationUse::YieldStar, operand);
            nextType = iterationTypes ? iterationTypes->nextType : nullptr;
        } else {
            nextType = getContextualType(yieldExpression);
        }
        if (nextType)
            pushIfUnique(nextTypes, nextType);
    });
}

// The types of the values a function returns; null when it never returns.
TypeVec* Checker::checkAndAggregateReturnExpressionTypes(Node* func, std::uint32_t checkMode)
{
    const bool isAsync = (getFunctionFlags(func) & FunctionFlags::Async) != 0;
    TypeVec types;
    bool hasReturnWithNoExpression = functionHasImplicitReturn(func);
    bool hasReturnOfTypeNever = false;
    forEachReturnStatement(func->body, [&](Node* returnStatement) {
        Node* expr = returnStatement->expression;
        if (!expr) {
            hasReturnWithNoExpression = true;
            return false;
        }
        expr = skipParentheses(expr);
        // A call of the function itself says nothing about its type. "return await" is the same as "return" here.
        if (isAsync && expr->is(Kind::AwaitExpression))
            expr = skipParentheses(expr->expression);
        if (expr->is(Kind::CallExpression) && expr->expression->is(Kind::Identifier) &&
            checkExpressionCached(expr->expression)->symbol == getMergedSymbol(func->symbol) &&
            (!isFunctionExpressionOrArrowFunction(func->symbol->valueDeclaration) ||
             isConstantReference(expr->expression))) {
            hasReturnOfTypeNever = true;
            return false;
        }
        Type* type = checkExpressionCached(expr, checkMode & ~std::uint32_t(CheckMode::SkipGenericFunctions));
        if (isAsync) {
            type = unwrapAwaitedType(checkAwaitedType(
                type, /*withAlias*/ false, func,
                Diagnostics::
                    The_return_type_of_an_async_function_must_either_be_a_valid_promise_or_must_not_contain_a_callable_then_member));
        }
        if (type->flags & TypeFlags::Never)
            hasReturnOfTypeNever = true;
        pushIfUnique(types, type);
        return false;
    });
    if (types.empty() && !hasReturnWithNoExpression && (hasReturnOfTypeNever || mayReturnNever(func)))
        return nullptr;
    if (strictNullChecks && !types.empty() && hasReturnWithNoExpression)
        pushIfUnique(types, undefinedType);
    return arena.make<TypeVec>(std::move(types));
}

bool Checker::functionHasImplicitReturn(const Node* func)
{
    return func->ext && func->ext->endFlowNode && isReachableFlowNode(func->ext->endFlowNode);
}

// TypeScript's rule: a function whose return type is not void, any or undefined must return a value on every path.
void Checker::checkAllCodePathsInNonVoidFunctionReturnOrThrow(Node* func, Type* returnType)
{
    Type* type = returnType ? unwrapReturnType(returnType, getFunctionFlags(func)) : nullptr;
    if (type && (maybeTypeOfKind(type, TypeFlags::Void) || (type->flags & (TypeFlags::Any | TypeFlags::Undefined))))
        return;
    // There is nothing to check in a signature and in an arrow function with an expression.
    if (func->is(Kind::MethodSignature) || nodeIsMissing(func->body) || !func->body->is(Kind::Block) ||
        !functionHasImplicitReturn(func))
        return;
    const bool hasExplicitReturn = (func->flags & NodeFlags::HasExplicitReturn) != 0;
    Node* returnTypeNode = getEffectiveReturnTypeNode(func);
    Node* errorNode = returnTypeNode ? returnTypeNode : func;
    if (type && (type->flags & TypeFlags::Never)) {
        error(errorNode, Diagnostics::A_function_returning_never_cannot_have_a_reachable_end_point);
    } else if (type && !hasExplicitReturn) {
        error(errorNode,
              Diagnostics::A_function_whose_declared_type_is_neither_undefined_void_nor_any_must_return_a_value);
    } else if (type && strictNullChecks && !isTypeAssignableTo(undefinedType, type)) {
        error(errorNode,
              Diagnostics::Function_lacks_ending_return_statement_and_return_type_does_not_include_undefined);
    } else if (isTrue(options.noImplicitReturns)) {
        if (!type) {
            // Without an annotation, the rule holds when a statement returns something and the type is not void or any.
            if (!hasExplicitReturn ||
                isUnwrappedReturnTypeUndefinedVoidOrAny(func, getReturnTypeOfSignature(getSignatureFromDeclaration(func))))
                return;
        }
        error(errorNode, Diagnostics::Not_all_code_paths_return_a_value);
    }
}

// ------------------------------------------------- switch statements ---

bool Checker::isExhaustiveSwitchStatement(Node* node)
{
    NodeLinks& links = getNodeLinks(node);
    if (links.isExhaustive == -1) {
        links.isExhaustive = 2;
        const bool exhaustive = computeExhaustiveSwitchStatement(node);
        // It may have been asked for in the meantime: then the answer was "no", and stays so.
        if (links.isExhaustive == 2)
            links.isExhaustive = exhaustive ? 1 : 0;
    } else if (links.isExhaustive == 2) {
        links.isExhaustive = 0;
    }
    return links.isExhaustive == 1;
}

bool Checker::computeExhaustiveSwitchStatement(Node* node)
{
    if (node->expression->is(Kind::TypeOfExpression)) {
        const PoolVector<Atom>* witnesses = getSwitchClauseTypeOfWitnesses(node);
        if (!witnesses)
            return false;
        Type* operandConstraint = getBaseConstraintOrType(checkExpressionCached(node->expression->expression));
        const std::uint32_t notEqualFacts = getNotEqualFactsFromTypeofSwitch(*witnesses);
        if (operandConstraint->flags & TypeFlags::AnyOrUnknown) {
            // These can be anything, so every string that "typeof" can give must be there.
            constexpr std::uint32_t allTypeofNE =
                TypeFacts::TypeofNEString | TypeFacts::TypeofNENumber | TypeFacts::TypeofNEBigInt |
                TypeFacts::TypeofNEBoolean | TypeFacts::TypeofNESymbol | TypeFacts::TypeofNEObject |
                TypeFacts::TypeofNEFunction | TypeFacts::NEUndefined;
            return (allTypeofNE & notEqualFacts) == allTypeofNE;
        }
        // A type that none of the clauses is for can have all of these facts.
        return !someType(operandConstraint,
                         [&](Type* t) { return getTypeFacts(t, notEqualFacts) == notEqualFacts; });
    }
    Type* type = getBaseConstraintOrType(checkExpressionCached(node->expression));
    if (!isLiteralType(type))
        return false;
    const TypeVec switchTypes = getSwitchClauseTypes(node);
    if (switchTypes.empty() || std::any_of(switchTypes.begin(), switchTypes.end(), [this](Type* t) {
            return !(t->flags & TypeFlags::Never) && !isUnitType(getRegularTypeOfLiteralType(t));
        }))
        return false;
    return everyType(mapType(type, [this](Type* t) { return getRegularTypeOfLiteralType(t); }), [&](Type* t) {
        return std::find(switchTypes.begin(), switchTypes.end(), t) != switchTypes.end();
    });
}

// ------------------------------------------------- type predicates from bodies ---

TypePredicate* Checker::getTypePredicateFromBody(Node* func)
{
    if (func->is(Kind::Constructor) || isAccessor(func) || !func->body ||
        getFunctionFlags(func) != FunctionFlags::Normal)
        return nullptr;
    // Only a function with exactly one "return" can have one.
    Node* singleReturn = nullptr;
    if (!func->body->is(Kind::Block)) {
        singleReturn = func->body;
    } else {
        const bool bailedEarly = forEachReturnStatement(func->body, [&](Node* returnStatement) {
            if (singleReturn || !returnStatement->expression)
                return true;
            singleReturn = returnStatement->expression;
            return false;
        });
        if (bailedEarly || !singleReturn || functionHasImplicitReturn(func))
            return nullptr;
    }
    return checkIfExpressionRefinesAnyParameter(func, singleReturn);
}

TypePredicate* Checker::checkIfExpressionRefinesAnyParameter(Node* func, Node* expr)
{
    expr = skipParentheses(expr);
    if (!(checkExpressionCached(expr)->flags & TypeFlags::Boolean))
        return nullptr;
    // (The index counts a "this" parameter too: TypeScript does the same, so such a function narrows nothing.)
    for (std::size_t i = 0; i < func->list.size(); ++i) {
        Node* param = func->list[i];
        Type* initType = getTypeOfSymbol(param->symbol);
        // To refine "x: boolean" to "x is true" would be of no use.
        if (!initType || (initType->flags & TypeFlags::Boolean) || !param->name->is(Kind::Identifier) ||
            isSymbolAssigned(param->symbol) || isRestParameter(param))
            continue;
        if (Type* refinedType = checkIfExpressionRefinesParameter(func, expr, param, initType))
            return createTypePredicate(TypePredicateKind::Identifier, param->name->text, int(i), refinedType);
    }
    return nullptr;
}

Type* Checker::checkIfExpressionRefinesParameter(Node* func, Node* expr, Node* param, Type* initType)
{
    FlowNode* antecedent = expr->flowNode                               ? expr->flowNode
                           : expr->parent->is(Kind::ReturnStatement) ? expr->parent->flowNode
                                                                        : static_cast<FlowNode*>(nullptr);
    if (!antecedent)
        antecedent = createFlowNode(FlowFlags::Start, nullptr, nullptr);
    FlowNode* trueCondition = createFlowNode(FlowFlags::TrueCondition, expr, antecedent);
    Type* refinedType = getFlowTypeOfReference(param->name, initType, initType, func, trueCondition);
    if (refinedType == initType)
        return nullptr;
    // "x is T" says too that x is no T when the function returns false: nothing of T may be left in that case.
    FlowNode* falseCondition = createFlowNode(FlowFlags::FalseCondition, expr, antecedent);
    Type* falseSubtype =
        getReducedType(getFlowTypeOfReference(param->name, initType, refinedType, func, falseCondition));
    return falseSubtype->flags & TypeFlags::Never ? refinedType : nullptr;
}

FlowNode* Checker::createFlowNode(std::uint32_t flags, Node* node, FlowNode* antecedent)
{
    FlowNode* flow = arena.make<FlowNode>();
    flow->flags = flags;
    flow->id = program.flowCount + ++syntheticFlowNodeCount;
    flow->node = node;
    flow->antecedent = antecedent;
    return flow;
}

// ------------------------------------------------- decorators ---

Type* Checker::checkDecorator(Node* node)
{
    checkGrammarDecorator(node);
    Type* returnType = getReturnTypeOfSignature(getResolvedSignature(node));
    if (returnType->flags & TypeFlags::Any)
        return returnType;
    const Signature* decoratorSignature = getDecoratorCallSignature(node);
    if (!decoratorSignature || !decoratorSignature->resolvedReturnType)
        return returnType;
    const Kind parent = node->parent->kind;
    const bool mustReturnNothing =
        parent == Kind::Parameter || (parent == Kind::PropertyDeclaration && legacyDecorators);
    checkTypeAssignableTo(
        returnType, decoratorSignature->resolvedReturnType, node->expression,
        mustReturnNothing ? &Diagnostics::Decorator_function_return_type_is_0_but_is_expected_to_be_void_or_any
                          : &Diagnostics::Decorator_function_return_type_0_is_not_assignable_to_type_1);
    return returnType;
}

// A decorator is a name with members, perhaps called at the end, or anything in parentheses.
bool Checker::checkGrammarDecorator(Node* decorator)
{
    if (hasParseDiagnostics(getSourceFileOfNode(decorator)))
        return false;
    const Node* node = decorator->expression;
    if (node->is(Kind::ParenthesizedExpression))
        return false;
    bool canHaveCallExpression = true;
    const Node* errorNode = nullptr;
    for (;; node = node->expression) {
        // "x!" and "x<T>" are allowed as they are TypeScript's own.
        if (node->is(Kind::ExpressionWithTypeArguments) || node->is(Kind::NonNullExpression))
            continue;
        const bool isCall = node->is(Kind::CallExpression);
        if (!isCall && !node->is(Kind::PropertyAccessExpression))
            break;
        if (isCall && !canHaveCallExpression)
            errorNode = node;
        if (node->token)
            errorNode = node->token;
        canHaveCallExpression = false;
    }
    if (!node->is(Kind::Identifier))
        errorNode = node;
    if (!errorNode)
        return false;
    addRelatedInfo(error(decorator->expression,
                         Diagnostics::Expression_must_be_enclosed_in_parentheses_to_be_used_as_a_decorator),
                   createDiagnosticForNode(errorNode, Diagnostics::Invalid_syntax_in_decorator));
    return true;
}

int Checker::getDecoratorArgumentCount(Node* node, Signature* signature)
{
    // A decorator of the standard is called with the value and a context; one that takes less is fine.
    if (!legacyDecorators)
        return std::min(std::max(getParameterCount(signature), 1), 2);
    switch (node->parent->kind) {
        case Kind::ClassDeclaration:
        case Kind::ClassExpression: return 1;
        case Kind::PropertyDeclaration: return hasAccessorModifier(node->parent) ? 3 : 2;
        case Kind::MethodDeclaration:
        case Kind::GetAccessor:
        case Kind::SetAccessor: return getParameterCount(signature) <= 2 ? 2 : 3;
        default: return 3;
    }
}

PoolVector<Node*> Checker::getEffectiveDecoratorArguments(Node* node)
{
    PoolVector<Node*> args;
    if (const Signature* signature = getDecoratorCallSignature(node))
        for (Symbol* param : signature->parameters)
            args.push_back(createSyntheticExpression(node->expression, getTypeOfSymbol(param)));
    return args;
}

// The signature the runtime calls a decorator with; null when nothing can be decorated here.
Signature* Checker::getDecoratorCallSignature(Node* decorator)
{
    Node* parent = decorator->parent;
    const auto added = decoratorSignatures.emplace(parent, anySignature);
    if (added.second) {
        Signature* result = anySignature;
        if (legacyDecorators)
            resolveLegacyDecoratorCallSignature(parent, result);
        else
            resolveESDecoratorCallSignature(parent, result);
        decoratorSignatures[parent] = result;
    }
    Signature* signature = decoratorSignatures[parent];
    return signature == anySignature ? nullptr : signature;
}

void Checker::resolveLegacyDecoratorCallSignature(Node* node, Signature*& result)
{
    switch (node->kind) {
        case Kind::ClassDeclaration:
        case Kind::ClassExpression: {
            // ClassDecorator: (target) => target | void
            Type* targetType = getTypeOfSymbol(getSymbolOfDeclaration(node));
            result = createCallSignature(nullptr, {createParameter(intern("target"), targetType)},
                                         getUnionType({targetType, voidType}));
            return;
        }
        case Kind::Parameter: {
            // ParameterDecorator: (target, propertyKey, parameterIndex) => void
            Node* func = node->parent;
            const bool isConstructor = func->is(Kind::Constructor);
            if (!isConstructor && !func->is(Kind::MethodDeclaration) &&
                !(func->is(Kind::SetAccessor) && isClassLike(func->parent)))
                return;
            const Node* thisParameter = getThisParameter(func);
            if (thisParameter == node)
                return;
            int index = 0;
            while (func->list[index] != node)
                ++index;
            Type* targetType = isConstructor ? getTypeOfSymbol(getSymbolOfDeclaration(func->parent))
                                             : calls::getParentTypeOfClassElement(*this, func);
            Type* keyType = isConstructor ? undefinedType : calls::getClassElementPropertyKeyType(*this, func);
            result = createCallSignature(
                nullptr,
                {createParameter(intern("target"), targetType), createParameter(intern("propertyKey"), keyType),
                 createParameter(intern("parameterIndex"), getNumberLiteralType(thisParameter ? index - 1 : index))},
                voidType);
            return;
        }
        case Kind::MethodDeclaration:
        case Kind::GetAccessor:
        case Kind::SetAccessor:
        case Kind::PropertyDeclaration: {
            // PropertyDecorator: (target, propertyKey) => void
            // MethodDecorator: (target, propertyKey, descriptor) => descriptor | void
            if (!isClassLike(node->parent))
                return;
            SymbolVec parameters{
                createParameter(intern("target"), calls::getParentTypeOfClassElement(*this, node)),
                createParameter(intern("propertyKey"), calls::getClassElementPropertyKeyType(*this, node))};
            const bool isProperty = node->is(Kind::PropertyDeclaration);
            Type* returnType = voidType;
            if (!isProperty || hasAccessorModifier(node)) {
                Type* descriptorType = createTypeFromGenericGlobalType(getGlobalTypedPropertyDescriptorType(),
                                                                       {getTypeOfSymbol(getSymbolOfDeclaration(node))});
                parameters.push_back(createParameter(intern("descriptor"), descriptorType));
                if (!isProperty)
                    returnType = getUnionType({descriptorType, voidType});
            }
            result = createCallSignature(nullptr, std::move(parameters), returnType);
            return;
        }
        default: return;
    }
}

void Checker::resolveESDecoratorCallSignature(Node* node, Signature*& result)
{
    const auto create = [&](Type* targetType, Type* contextType, Type* nonOptionalReturnType) {
        result = createCallSignature(nullptr,
                                     {createParameter(intern("target"), targetType),
                                      createParameter(intern("context"), contextType)},
                                     getUnionType({nonOptionalReturnType, voidType}));
    };
    if (isClassLike(node)) {
        // The type argument of the context is the class as it is after all decorators.
        Type* targetType = getTypeOfSymbol(getSymbolOfDeclaration(node));
        create(targetType,
               createTypeFromGenericGlobalType(getGlobalClassDecoratorContextType(/*reportErrors*/ true), {targetType}),
               targetType);
        return;
    }
    const bool isProperty = node->is(Kind::PropertyDeclaration);
    if ((!isProperty && !isMethodOrAccessor(node)) || !isClassLike(node->parent))
        return;
    Symbol* classSymbol = getSymbolOfDeclaration(node->parent);
    Type* valueType = node->is(Kind::MethodDeclaration)
                          ? getOrCreateTypeFromSignature(getSignatureFromDeclaration(node))
                          : getTypeOfSymbol(getSymbolOfDeclaration(node));
    Type* thisType =
        hasStaticModifier(node) ? getTypeOfSymbol(classSymbol) : getDeclaredTypeOfClassOrInterface(classSymbol);
    Type* contextType = createClassMemberDecoratorContextTypeForNode(node, thisType, valueType);
    if (isProperty && hasAccessorModifier(node)) {
        // An auto-accessor is given as { get, set }, and may be replaced by { get, set, init }.
        create(createTypeFromGenericGlobalType(getGlobalClassAccessorDecoratorTargetType(/*reportErrors*/ true),
                                               {thisType, valueType}),
               contextType,
               createTypeFromGenericGlobalType(getGlobalClassAccessorDecoratorResultType(/*reportErrors*/ true),
                                               {thisType, valueType}));
    } else if (isProperty) {
        // A field does not exist yet. The decorator may return a function that changes its first value.
        create(undefinedType, contextType,
               createFunctionType(createParameter(intern("this"), thisType), {createParameter(intern("value"), valueType)},
                                  valueType));
    } else {
        // A getter is given as "() => value", a setter as "(value) => void".
        Type* targetType =
            node->is(Kind::GetAccessor)   ? createFunctionType(nullptr, {}, valueType)
            : node->is(Kind::SetAccessor) ? createFunctionType(nullptr, {createParameter(intern("value"), valueType)}, voidType)
                                          : valueType;
        create(targetType, contextType, targetType);
    }
}

Type* Checker::createClassMemberDecoratorContextTypeForNode(Node* node, Type* thisType, Type* valueType)
{
    const bool isStaticMember = hasStaticModifier(node);
    const bool isPrivate = isPrivateIdentifier(node->name);
    Type* nameType =
        isPrivate ? getStringLiteralType(node->name->text) : getLiteralTypeFromNameNode(node->name);
    Type* globalType = node->is(Kind::MethodDeclaration) ? getGlobalClassMethodDecoratorContextType(/*reportErrors*/ true)
                       : node->is(Kind::GetAccessor)     ? getGlobalClassGetterDecoratorContextType(/*reportErrors*/ true)
                       : node->is(Kind::SetAccessor)     ? getGlobalClassSetterDecoratorContextType(/*reportErrors*/ true)
                       : hasAccessorModifier(node)       ? getGlobalClassAccessorDecoratorContextType(/*reportErrors*/ true)
                                                         : getGlobalClassFieldDecoratorContextType(/*reportErrors*/ true);
    Type* contextType = createTypeFromGenericGlobalType(globalType, {thisType, valueType});
    // What is known of this very member: { name: "x", private: false, static: false }
    Type*& overrideType = decoratorContextOverrideTypeCache[std::string(isPrivate ? "p" : "P") +
                                                            (isStaticMember ? "s" : "S") + std::to_string(nameType->id)];
    if (!overrideType) {
        const SymbolVec properties{createProperty(intern("name"), nameType),
                                   createProperty(intern("private"), isPrivate ? trueType : falseType),
                                   createProperty(intern("static"), isStaticMember ? trueType : falseType)};
        overrideType = createAnonymousType(nullptr, createSymbolTable(&properties), {}, {}, {});
    }
    return getIntersectionType({contextType, overrideType});
}

Signature* Checker::createCallSignature(Symbol* thisParameter, SymbolVec parameters, Type* returnType)
{
    // A signature without a declaration would count as one of a constructor.
    if (!syntheticFunctionTypeNode) {
        syntheticFunctionTypeNode = arena.make<Node>();
        syntheticFunctionTypeNode->kind = Kind::FunctionType;
    }
    const int minArgumentCount = int(parameters.size());
    return createSignature(syntheticFunctionTypeNode, nullptr, thisParameter, std::move(parameters), returnType, nullptr,
                           minArgumentCount, SignatureFlags::None);
}

Type* Checker::createFunctionType(Symbol* thisParameter, SymbolVec parameters, Type* returnType)
{
    return createAnonymousType(nullptr, emptySymbols, {createCallSignature(thisParameter, std::move(parameters), returnType)},
                               {}, {});
}

}  // namespace tsc
}  // namespace internal
}  // namespace script
