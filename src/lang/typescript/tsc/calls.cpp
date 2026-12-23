// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Calls: which signature a call, "new", a tagged template, a decorator or "instanceof" resolves to, the inference of its type
// arguments, and everything that can be wrong with its arguments. Also import() and expressions like "f<string>".
#include <algorithm>
#include <climits>

#include "calls.hpp"

namespace script {
namespace internal {
namespace tsc {

namespace calls {
namespace {

bool hasRest(const Signature* signature)
{
    return (signature->flags & SignatureFlags::HasRestParameter) != 0;
}

/// Makes the error a detail of "message".
void chainMessage(Diagnostic& diagnostic, const Message& message)
{
    DiagnosticMessageChain details;
    details.messageText = std::move(diagnostic.messageText);
    details.code = diagnostic.code;
    details.category = diagnostic.category;
    details.next = std::move(diagnostic.next);
    diagnostic.messageText = message.text;
    diagnostic.code = message.code;
    diagnostic.category = message.category;
    diagnostic.next.clear();
    diagnostic.next.push_back(std::move(details));
}

Diagnostic createDiagnosticFromChain(SourceFile* file, std::uint32_t start, std::uint32_t length,
                                     const DiagnosticMessageChain* chain)
{
    Diagnostic diagnostic;
    diagnostic.file = file;
    diagnostic.start = start;
    diagnostic.length = length;
    diagnostic.code = chain->code;
    diagnostic.category = chain->category;
    diagnostic.messageText = chain->messageText;
    diagnostic.next = chain->next;
    return diagnostic;
}

/// What an error about a call underlines: the name of the function, without the object it is a member of.
void getDiagnosticSpanForCallNode(const Node* node, std::uint32_t& start, std::uint32_t& length)
{
    const Node* callee = node->expression;
    getErrorSpanForNode(getSourceFileOfNode(node), callee->is(Kind::PropertyAccessExpression) ? callee->name : callee,
                        start, length);
}

bool callLikeExpressionMayHaveTypeArguments(const Node* node)
{
    return isCallOrNewExpression(node) || node->is(Kind::TaggedTemplateExpression) || isJsxOpeningLikeElement(node);
}

/// True when only blanks and comments, and a line break among them, are between "pos" and the next token.
bool hasLineBreakBeforeNextToken(std::string_view text, std::size_t pos)
{
    while (pos < text.size()) {
        const char ch = text[pos];
        if (ch == '\n' || ch == '\r' || text.compare(pos, 3, "\xE2\x80\xA8") == 0 || text.compare(pos, 3, "\xE2\x80\xA9") == 0)
            return true;
        if (ch == '/' && pos + 1 < text.size() && text[pos + 1] == '/') {
            pos = text.find_first_of("\r\n", pos);
        } else if (ch == '/' && pos + 1 < text.size() && text[pos + 1] == '*') {
            const std::size_t end = text.find("*/", pos + 2);
            pos = end == std::string_view::npos ? end : end + 2;
        } else if (skipTrivia(text, std::uint32_t(pos)) == pos) {
            return false;
        } else {
            ++pos;
            while (pos < text.size() && (static_cast<unsigned char>(text[pos]) & 0xC0) == 0x80)
                ++pos;
        }
    }
    return false;
}

/// The marks of the intersection's members that are mixin constructors (findMixins).
PoolVector<char> findMixins(Checker& c, const TypeVec& types)
{
    std::size_t constructorTypeCount = 0, mixinCount = 0;
    PoolVector<char> mixinFlags;
    for (Type* t : types) {
        constructorTypeCount += !c.getSignaturesOfType(t, SignatureKind::Construct).empty();
        mixinFlags.push_back(c.isMixinConstructorType(t));
        mixinCount += mixinFlags.back() != 0;
    }
    if (constructorTypeCount > 0 && constructorTypeCount == mixinCount)
        *std::find(mixinFlags.begin(), mixinFlags.end(), char(1)) = 0;
    return mixinFlags;
}

/// The key of a member "[Symbol.xxx]" (getPropertyNameForKnownSymbolName).
Atom getPropertyNameForKnownSymbolName(Checker& c, std::string_view symbolName)
{
    if (Symbol* constructor = c.getGlobalESSymbolConstructorSymbol(/*reportErrors*/ false)) {
        Type* uniqueType = c.getTypeOfPropertyOfType(c.getTypeOfSymbol(constructor), intern(symbolName));
        if (uniqueType && isTypeUsableAsPropertyName(uniqueType))
            return c.getPropertyNameFromType(uniqueType);
    }
    return intern("__@" + std::string(symbolName));
}

Type* getSymbolHasInstanceMethodOfObjectType(Checker& c, Type* type)
{
    if (!c.allTypesAssignableToKind(type, TypeFlags::NonPrimitive))
        return nullptr;
    Symbol* property = c.getPropertyOfType(type, getPropertyNameForKnownSymbolName(c, "hasInstance"));
    if (!property)
        return nullptr;
    Type* propertyType = c.getTypeOfSymbol(property);
    return propertyType && !c.getSignaturesOfType(propertyType, SignatureKind::Call).empty() ? propertyType : nullptr;
}

const Message& getDiagnosticHeadMessageForDecoratorResolution(const Node* node)
{
    switch (node->parent->kind) {
        case Kind::ClassDeclaration:
        case Kind::ClassExpression:
            return Diagnostics::Unable_to_resolve_signature_of_class_decorator_when_called_as_an_expression;
        case Kind::Parameter:
            return Diagnostics::Unable_to_resolve_signature_of_parameter_decorator_when_called_as_an_expression;
        case Kind::PropertyDeclaration:
            return Diagnostics::Unable_to_resolve_signature_of_property_decorator_when_called_as_an_expression;
        default: return Diagnostics::Unable_to_resolve_signature_of_method_decorator_when_called_as_an_expression;
    }
}

bool isSpreadArgument(Checker& c, const Node* arg)
{
    return arg->is(Kind::SpreadElement) || (arg->is(Kind::SyntheticExpression) && c.getNodeLinks(arg).extra().isSpread);
}

int getSpreadArgumentIndex(Checker& c, const PoolVector<Node*>& args)
{
    for (std::size_t i = 0; i < args.size(); ++i)
        if (isSpreadArgument(c, args[i]))
            return int(i);
    return -1;
}

bool acceptsVoid(const Type* t)
{
    return (t->flags & TypeFlags::Void) != 0;
}

}  // namespace
}  // namespace calls

using namespace calls;

// ------------------------------------------------- calls as expressions ---

Type* Checker::checkCallExpression(Node* node, std::uint32_t checkMode)
{
    checkGrammarTypeArguments(node, node->typeArguments());
    Signature* signature = getResolvedSignature(node, nullptr, checkMode);
    // CheckMode::SkipGenericFunctions is on and this is a call of a generic function that returns a function: it is checked
    // later, and until then it is assignable to everything.
    if (signature == resolvingSignature)
        return silentNeverType;
    if (node->expression->is(Kind::SuperKeyword))
        return voidType;
    if (node->is(Kind::NewExpression)) {
        const Node* declaration = signature->declaration;
        if (declaration && !declaration->is(Kind::Constructor) && !declaration->is(Kind::ConstructSignature) &&
            !declaration->is(Kind::ConstructorType)) {
            // "new" with a call signature gives "any".
            if (noImplicitAny)
                error(node, Diagnostics::new_expression_whose_target_lacks_a_construct_signature_implicitly_has_an_any_type);
            return anyType;
        }
    }
    // In JavaScript files a call of "require" is an import.
    if (isInJSFile(node) && isCommonJSRequire(node)) {
        Node* name = node->list[0];
        if (Symbol* moduleSymbol = resolveExternalModuleName(name, name)) {
            if (Symbol* resolvedModuleSymbol = resolveExternalModuleSymbol(moduleSymbol))
                return getTypeOfSymbol(resolvedModuleSymbol);
        }
        return anyType;
    }
    if (isTrue(options.rewriteRelativeImportExtensions) && !isTrue(options.disableDynamicImportExtensionRewriting) &&
        isInJSFile(node) &&
        isRequireCall(node, /*requireStringLiteralLikeArgument*/ false) && !isStringLiteralLike(node->list[0]))
        checkExternalEmitHelpers(node, EmitHelpers::RewriteRelativeImportExtension);
    Type* returnType = getReturnTypeOfSignature(signature);
    // A call of the global "Symbol" in a constant variable or a readonly property gives a new unique symbol type.
    if ((returnType->flags & TypeFlags::ESSymbolLike) && isSymbolOrSymbolForCall(node))
        return getESSymbolLikeTypeForNode(walkUpParenthesizedExpressions(node->parent));
    if (node->is(Kind::CallExpression) && !node->token && node->parent->is(Kind::ExpressionStatement) &&
        (returnType->flags & TypeFlags::Void) && getTypePredicateOfSignature(signature)) {
        if (!isDottedName(node->expression)) {
            error(node->expression, Diagnostics::Assertions_require_the_call_target_to_be_an_identifier_or_qualified_name);
        } else if (!getEffectsSignature(node)) {
            Diagnostic* diagnostic = error(
                node->expression,
                Diagnostics::Assertions_require_every_name_in_the_call_target_to_be_declared_with_an_explicit_type_annotation);
            getTypeOfDottedName(node->expression, diagnostic);
        }
    }
    return returnType;
}

bool Checker::isSymbolOrSymbolForCall(Node* node)
{
    if (!node->is(Kind::CallExpression))
        return false;
    Node* left = node->expression;
    if (left->is(Kind::PropertyAccessExpression) && str(left->name->text) == "for")
        left = left->expression;
    if (!left->is(Kind::Identifier) || str(left->text) != "Symbol")
        return false;
    // It must be the global one.
    Symbol* globalESSymbol = getGlobalESSymbolConstructorSymbol(/*reportErrors*/ false);
    return globalESSymbol &&
           globalESSymbol == resolveName(left, left->text, SymbolFlags::Value, nullptr, /*isUse*/ false);
}

bool Checker::isCommonJSRequire(Node* node)
{
    if (!isRequireCall(node, /*requireStringLiteralLikeArgument*/ true))
        return false;
    Symbol* resolvedRequire =
        resolveName(node->expression, node->expression->text, SymbolFlags::Value, nullptr, /*isUse*/ true);
    if (!resolvedRequire)
        return false;
    if (resolvedRequire == requireSymbol)
        return true;
    // A "require" of the program itself counts when it is only declared.
    if (resolvedRequire->flags & SymbolFlags::Alias)
        return false;
    const Kind targetDeclarationKind = resolvedRequire->flags & SymbolFlags::Function   ? Kind::FunctionDeclaration
                                       : resolvedRequire->flags & SymbolFlags::Variable ? Kind::VariableDeclaration
                                                                                        : Kind::Unknown;
    if (targetDeclarationKind == Kind::Unknown)
        return false;
    const Node* declaration = getDeclarationOfKind(resolvedRequire, targetDeclarationKind);
    return declaration && (declaration->flags & NodeFlags::Ambient);
}

Type* Checker::checkTaggedTemplateExpression(Node* node)
{
    if (!checkGrammarTaggedTemplateChain(node))
        checkGrammarTypeArguments(node, node->typeArguments());
    return getReturnTypeOfSignature(getResolvedSignature(node));
}

Type* Checker::checkImportCallExpression(Node* node)
{
    checkGrammarImportCallExpression(node);
    if (node->list.empty())
        return createPromiseReturnType(node, anyType);
    Node* specifier = node->list[0];
    Type* specifierType = checkExpressionCached(specifier);
    if (isTrue(options.rewriteRelativeImportExtensions) && !isTrue(options.disableDynamicImportExtensionRewriting) &&
        !isStringLiteralLike(specifier))
        checkExternalEmitHelpers(node, EmitHelpers::RewriteRelativeImportExtension);
    Type* optionsType = node->list.size() > 1 ? checkExpressionCached(node->list[1]) : nullptr;
    // More arguments are an error of the grammar. Their types are checked all the same.
    for (std::size_t i = 2; i < node->list.size(); ++i)
        checkExpressionCached(node->list[i]);
    if ((specifierType->flags & TypeFlags::Nullable) || !isTypeAssignableTo(specifierType, stringType))
        error(specifier, Diagnostics::Dynamic_import_s_specifier_must_be_of_type_string_but_here_has_type_0,
              {typeToString(specifierType)});
    if (optionsType) {
        if (node->list[1]->is(Kind::ObjectLiteralExpression))
            for (Node* property : node->list[1]->list)
                if (property->is(Kind::PropertyAssignment) && property->name->is(Kind::Identifier) && str(property->name->text) == "assert")
                    grammarErrorOnNode(property->name, Diagnostics::Import_assertions_have_been_replaced_by_import_attributes_Use_with_instead_of_assert);
        Type* importCallOptionsType = getGlobalImportCallOptionsType(/*reportErrors*/ true);
        if (importCallOptionsType != emptyObjectType)
            checkTypeAssignableTo(optionsType, getNullableType(importCallOptionsType, TypeFlags::Undefined), node->list[1]);
    }
    if (node->expression->is(Kind::MetaProperty) && str(node->expression->name->text) == "source")
        return createPromiseReturnType(node, getGlobalAbstractModuleSourceType(/*reportErrors*/ true));
    // There is no module when the specifier is no string literal.
    if (Symbol* moduleSymbol = resolveExternalModuleName(node, specifier)) {
        if (Symbol* esModuleSymbol = resolveESModuleSymbol(moduleSymbol, node, specifier, /*dontRecursivelyResolve*/ true)) {
            Type* moduleType = getTypeOfSymbol(esModuleSymbol);
            Type* type = getTypeWithSyntheticDefaultOnly(moduleType, esModuleSymbol, moduleSymbol, specifier);
            if (!type)
                type = getTypeWithSyntheticDefaultImportType(moduleType, esModuleSymbol, moduleSymbol, specifier);
            return createPromiseReturnType(node, type);
        }
    }
    return createPromiseReturnType(node, anyType);
}

// ------------------------------------------------- the signature of a call ---

Signature* Checker::getResolvedSignature(Node* node, SignatureVec* candidatesOutArray, std::uint32_t checkMode)
{
    NodeLinks& links = getNodeLinks(node);
    Signature* cached = links.resolvedSignature;
    if (cached && cached != resolvingSignature && !candidatesOutArray)
        return cached;
    const int saveResolutionStart = resolutionStart;
    // The types that are being worked out now do not count as cycles in a call that is new: the type of an argument may be
    // asked for through the contextual type of a function in it.
    if (!cached)
        resolutionStart = int(resolutionTargets.size());
    links.resolvedSignature = resolvingSignature;
    Signature* result = resolveSignature(node, candidatesOutArray, checkMode);
    resolutionStart = saveResolutionStart;
    // The result "resolvingSignature" says that the call is put off (CheckMode::SkipGenericFunctions).
    if (result != resolvingSignature) {
        // The call may have been resolved in the meantime, from inside itself: that result was used already.
        if (links.resolvedSignature != resolvingSignature)
            result = links.resolvedSignature;
        // While the types of a loop are worked out the result may depend on types that are not final: it is not kept.
        links.resolvedSignature = flowLoopStart == flowLoopCount ? result : cached;
    }
    return result;
}

Signature* Checker::resolveSignature(Node* node, SignatureVec* candidatesOutArray, std::uint32_t checkMode)
{
    switch (node->kind) {
        case Kind::CallExpression: return resolveCallExpression(node, candidatesOutArray, checkMode);
        case Kind::NewExpression: return resolveNewExpression(node, candidatesOutArray, checkMode);
        case Kind::TaggedTemplateExpression: return resolveTaggedTemplateExpression(node, candidatesOutArray, checkMode);
        case Kind::JsxOpeningFragment:
        case Kind::JsxOpeningElement:
        case Kind::JsxSelfClosingElement: return resolveJsxOpeningLikeElement(node, candidatesOutArray, checkMode);
        case Kind::Decorator: return resolveDecorator(node, candidatesOutArray, checkMode);
        default: return resolveInstanceofExpression(node, candidatesOutArray, checkMode);
    }
}

Signature* Checker::resolveUntypedCall(Node* node)
{
    // The type arguments are an error here, but what they name is used, and errors in them count.
    if (callLikeExpressionMayHaveTypeArguments(node))
        for (Node* argument : node->typeArguments())
            checkSourceElement(argument);
    if (node->is(Kind::TaggedTemplateExpression) || isJsxOpeningLikeElement(node)) {
        checkExpression(node->body);
    } else if (node->is(Kind::BinaryExpression)) {
        checkExpression(node->expression);
    } else if (isCallOrNewExpression(node)) {
        for (Node* argument : node->list)
            checkExpression(argument);
    }
    return anySignature;
}

Signature* Checker::resolveErrorCall(Node* node)
{
    resolveUntypedCall(node);
    return unknownSignature;
}

// An untyped call has no type arguments, takes any arguments, and gives "any".
bool Checker::isUntypedFunctionCall(Type* funcType, Type* apparentFuncType, std::size_t numCallSignatures,
                                    std::size_t numConstructSignatures)
{
    // Unions are left out: their functions may have no signature in common.
    return isTypeAny(funcType) || (isTypeAny(apparentFuncType) && (funcType->flags & TypeFlags::TypeParameter)) ||
           (!numCallSignatures && !numConstructSignatures && !(apparentFuncType->flags & TypeFlags::Union) &&
            !(getReducedType(apparentFuncType)->flags & TypeFlags::Never) &&
            isTypeAssignableTo(funcType, globalFunctionType));
}

bool Checker::isGenericFunctionReturningFunction(Signature* signature)
{
    return signature->typeParameters && getSingleCallSignature(getReturnTypeOfSignature(signature));
}

void Checker::skippedGenericFunction(Node* node, std::uint32_t checkMode)
{
    if (checkMode & CheckMode::Inferential)
        getInferenceContext(node)->flags |= InferenceFlags::SkippedGenericFunction;
}

/// checkNonNullTypeWithReporter, with the errors of calls.
Type* Checker::checkNonNullTypeForCall(Type* type, Node* node)
{
    if (strictNullChecks && (type->flags & TypeFlags::Unknown)) {
        if (isEntityNameExpression(node)) {
            const std::string nodeText = entityNameToString(node);
            if (nodeText.size() < 100) {
                error(node, Diagnostics::_0_is_of_type_unknown, {nodeText});
                return errorType;
            }
        }
        error(node, Diagnostics::Object_is_of_type_unknown);
        return errorType;
    }
    const std::uint32_t facts = getTypeFacts(type, TypeFacts::IsUndefinedOrNull);
    if (!(facts & TypeFacts::IsUndefinedOrNull))
        return type;
    error(node, !(facts & TypeFacts::IsUndefined) ? Diagnostics::Cannot_invoke_an_object_which_is_possibly_null
                : facts & TypeFacts::IsNull ? Diagnostics::Cannot_invoke_an_object_which_is_possibly_null_or_undefined
                                            : Diagnostics::Cannot_invoke_an_object_which_is_possibly_undefined);
    Type* t = getNonNullableType(type);
    return t->flags & (TypeFlags::Nullable | TypeFlags::Never) ? errorType : t;
}

Signature* Checker::resolveCallExpression(Node* node, SignatureVec* candidatesOutArray, std::uint32_t checkMode)
{
    if (node->expression->is(Kind::SuperKeyword)) {
        Type* superType = checkSuperExpression(node->expression);
        if (isTypeAny(superType)) {
            for (Node* arg : node->list)
                checkExpression(arg);
            return anySignature;
        }
        if (!calls::isErrorType(*this, superType)) {
            // The candidates are the constructors of the base class, with the type arguments of the "extends" clause.
            if (Node* baseTypeNode = getClassExtendsHeritageElement(getContainingClass(node))) {
                TypeVec typeArguments;
                for (Node* argument : baseTypeNode->typeArguments())
                    typeArguments.push_back(getTypeFromTypeNode(argument));
                const SignatureVec baseConstructors = getInstantiatedConstructorsForTypeArguments(
                    superType, baseTypeNode->typeArguments().present() ? &typeArguments : nullptr, baseTypeNode);
                return resolveCall(node, baseConstructors, candidatesOutArray, checkMode, SignatureFlags::None);
            }
        }
        return resolveUntypedCall(node);
    }

    std::uint32_t callChainFlags = SignatureFlags::None;
    Type* funcType = checkExpression(node->expression);
    if (isCallChain(node)) {
        Type* nonOptionalType = getOptionalExpressionType(funcType, node->expression);
        callChainFlags = nonOptionalType == funcType      ? SignatureFlags::None
                         : isOutermostOptionalChain(node) ? SignatureFlags::IsOuterCallChain
                                                          : SignatureFlags::IsInnerCallChain;
        funcType = nonOptionalType;
    }
    funcType = checkNonNullTypeForCall(funcType, node->expression);
    if (funcType == silentNeverType)
        return silentNeverSignature;
    Type* apparentType = getApparentType(funcType);
    if (calls::isErrorType(*this, apparentType))
        return resolveErrorCall(node);  // An error was reported already.

    // The signatures are candidates for the types of a call. A function without any can be called when its type is that of
    // the global Function: without type arguments, and the result is "any".
    const SignatureVec callSignatures = getSignaturesOfType(apparentType, SignatureKind::Call);
    const std::size_t numConstructSignatures = getSignaturesOfType(apparentType, SignatureKind::Construct).size();
    if (isUntypedFunctionCall(funcType, apparentType, callSignatures.size(), numConstructSignatures)) {
        if (!calls::isErrorType(*this, funcType) && node->typeArguments().present())
            error(node, Diagnostics::Untyped_function_calls_may_not_accept_type_arguments);
        return resolveUntypedCall(node);
    }
    if (callSignatures.empty()) {
        if (numConstructSignatures) {
            error(node, Diagnostics::Value_of_type_0_is_not_callable_Did_you_mean_to_include_new, {typeToString(funcType)});
        } else {
            Diagnostic relatedInformation;
            bool hasRelatedInformation = false;
            if (node->list.size() == 1 &&
                hasLineBreakBeforeNextToken(getSourceFileOfNode(node)->text, node->expression->end)) {
                relatedInformation = createDiagnosticForNode(node->expression, Diagnostics::Are_you_missing_a_semicolon);
                hasRelatedInformation = true;
            }
            invocationError(node->expression, apparentType, SignatureKind::Call,
                            hasRelatedInformation ? &relatedInformation : nullptr);
        }
        return resolveErrorCall(node);
    }
    // When a call of a generic function is an argument of another one whose type arguments are being inferred, there is a
    // choice. If the inner call needs what is inferred for its contextual type, it should wait. If the outer call needs the
    // type the inner one returns, it should come first. The rule: a call without type arguments of a generic function that
    // returns a function waits, so that inferences flow through functions that compose others; every other call does not.
    if ((checkMode & CheckMode::SkipGenericFunctions) && !node->typeArguments().present() &&
        std::any_of(callSignatures.begin(), callSignatures.end(),
                    [this](Signature* s) { return isGenericFunctionReturningFunction(s); })) {
        skippedGenericFunction(node, checkMode);
        return resolvingSignature;
    }
    return resolveCall(node, callSignatures, candidatesOutArray, checkMode, callChainFlags);
}

Signature* Checker::resolveNewExpression(Node* node, SignatureVec* candidatesOutArray, std::uint32_t checkMode)
{
    Type* expressionType = checkNonNullExpression(node->expression);
    if (expressionType == silentNeverType)
        return silentNeverSignature;
    expressionType = getApparentType(expressionType);
    if (calls::isErrorType(*this, expressionType))
        return resolveErrorCall(node);
    if (isTypeAny(expressionType)) {
        if (node->typeArguments().present())
            error(node, Diagnostics::Untyped_function_calls_may_not_accept_type_arguments);
        return resolveUntypedCall(node);
    }

    // With construct signatures, "new" is a call with those as candidates.
    const SignatureVec constructSignatures = getSignaturesOfType(expressionType, SignatureKind::Construct);
    if (!constructSignatures.empty()) {
        if (Signature* const inaccessible = getInaccessibleConstructor(
                node, constructSignatures, ModifierFlags::NonPublicAccessibilityModifier)) {
            const bool isPrivate = (getEffectiveModifierFlags(inaccessible->declaration) & ModifierFlags::Private) != 0;
            error(node,
                  isPrivate
                      ? Diagnostics::Constructor_of_class_0_is_private_and_only_accessible_within_the_class_declaration
                      : Diagnostics::Constructor_of_class_0_is_protected_and_only_accessible_within_the_class_declaration,
                  {typeToString(getDeclaredTypeOfSymbol(getSymbolOfDeclaration(inaccessible->declaration->parent)))});
            return resolveErrorCall(node);
        }
        const auto isAbstract = [](const Signature* s) { return (s->flags & SignatureFlags::Abstract) != 0; };
        const bool hasAbstractSignature =
            std::any_of(constructSignatures.begin(), constructSignatures.end(), [&](const Signature* s) {
                return s->compositeSignatures
                           ? std::any_of(s->compositeSignatures->begin(), s->compositeSignatures->end(), isAbstract)
                           : isAbstract(s);
            });
        // Of a class that is merged with a namespace or an interface, only the declaration of the class is abstract.
        const Node* valueDecl =
            expressionType->symbol ? getClassLikeDeclarationOfSymbol(expressionType->symbol) : nullptr;
        if (hasAbstractSignature || (valueDecl && hasSyntacticModifier(valueDecl, ModifierFlags::Abstract))) {
            error(node, Diagnostics::Cannot_create_an_instance_of_an_abstract_class);
            return resolveErrorCall(node);
        }
        return resolveCall(node, constructSignatures, candidatesOutArray, checkMode, SignatureFlags::None);
    }

    // With call signatures only, "new" is a call of the function, which must return nothing. The result is "any".
    const SignatureVec callSignatures = getSignaturesOfType(expressionType, SignatureKind::Call);
    if (!callSignatures.empty()) {
        Signature* signature = resolveCall(node, callSignatures, candidatesOutArray, checkMode, SignatureFlags::None);
        if (!noImplicitAny) {
            if (signature->declaration && getReturnTypeOfSignature(signature) != voidType)
                error(node, Diagnostics::Only_a_void_function_can_be_called_with_the_new_keyword);
            if (getThisTypeOfSignature(signature) == voidType)
                error(node,
                      Diagnostics::A_function_that_is_called_with_the_new_keyword_cannot_have_a_this_type_that_is_void);
        }
        return signature;
    }
    invocationError(node->expression, expressionType, SignatureKind::Construct);
    return resolveErrorCall(node);
}

bool Checker::typeHasProtectedAccessibleBase(Symbol* target, Type* type)
{
    if (!(type->flags & TypeFlags::Object))
        return false;
    if (type->objectFlags & ObjectFlags::Reference)
        type = getTargetOfReference(type);
    if (!(type->objectFlags & ObjectFlags::ClassOrInterface))
        return false;
    const TypeVec baseTypes = getBaseTypes(static_cast<InterfaceType*>(type));
    if (baseTypes.empty())
        return false;
    Type* firstBase = baseTypes[0];
    if (firstBase->flags & TypeFlags::Intersection) {
        const TypeVec types = static_cast<IntersectionType*>(firstBase)->types;
        const PoolVector<char> mixinFlags = calls::findMixins(*this, types);
        for (std::size_t i = 0; i < types.size(); ++i) {
            // The constructors of mixins do not count.
            if (!mixinFlags[i] && (types[i]->flags & TypeFlags::Object) &&
                (types[i]->objectFlags & ObjectFlags::ClassOrInterface) &&
                (types[i]->symbol == target || typeHasProtectedAccessibleBase(target, types[i])))
                return true;
        }
        return false;
    }
    return firstBase->symbol == target || typeHasProtectedAccessibleBase(target, firstBase);
}

static bool isNodeWithinClass(const Node* node, const Node* classDeclaration)
{
    for (const Node* cls = getContainingClass(node); cls; cls = getContainingClass(cls))
        if (cls == classDeclaration)
            return true;
    return false;
}

/// The first signature of a constructor with one of the modifiers that "node" can not use; null when there is none.
Signature* Checker::getInaccessibleConstructor(Node* node, const SignatureVec& signatures, std::uint32_t modifiersMask)
{
    for (Signature* signature : signatures) {
        Node* const declaration = signature->declaration;
        if (!declaration || !declaration->is(Kind::Constructor))
            continue;
        const std::uint32_t modifiers = getEffectiveModifierFlags(declaration) & modifiersMask;
        if (!modifiers)
            continue;
        // A private or protected constructor can be called inside its class, a protected one inside a derived class too.
        // (As in TypeScript, the symbol is not the merged one: a class with an interface beside it has no derived class here.)
        Symbol* const declaringSymbol = declaration->parent->symbol;
        if (isNodeWithinClass(node, getClassLikeDeclarationOfSymbol(declaringSymbol)))
            continue;
        Node* const containingClass = getContainingClass(node);
        if (containingClass && (modifiers & ModifierFlags::Protected) &&
            typeHasProtectedAccessibleBase(declaringSymbol,
                                           getDeclaredTypeOfSymbol(getSymbolOfDeclaration(containingClass))))
            continue;
        return signature;
    }
    return nullptr;
}

Signature* Checker::resolveTaggedTemplateExpression(Node* node, SignatureVec* candidatesOutArray, std::uint32_t checkMode)
{
    Type* tagType = checkExpression(node->expression);
    Type* apparentType = getApparentType(tagType);
    if (calls::isErrorType(*this, apparentType))
        return resolveErrorCall(node);
    const SignatureVec callSignatures = getSignaturesOfType(apparentType, SignatureKind::Call);
    const std::size_t numConstructSignatures = getSignaturesOfType(apparentType, SignatureKind::Construct).size();
    if (isUntypedFunctionCall(tagType, apparentType, callSignatures.size(), numConstructSignatures))
        return resolveUntypedCall(node);
    if (callSignatures.empty()) {
        if (node->parent->is(Kind::ArrayLiteralExpression)) {
            error(
                node->expression,
                Diagnostics::It_is_likely_that_you_are_missing_a_comma_to_separate_these_two_template_expressions_They_form_a_tagged_template_expression_which_cannot_be_invoked);
        } else {
            invocationError(node->expression, apparentType, SignatureKind::Call);
        }
        return resolveErrorCall(node);
    }
    return resolveCall(node, callSignatures, candidatesOutArray, checkMode, SignatureFlags::None);
}

Signature* Checker::resolveDecorator(Node* node, SignatureVec* candidatesOutArray, std::uint32_t checkMode)
{
    Type* funcType = checkExpression(node->expression);
    Type* apparentType = getApparentType(funcType);
    if (calls::isErrorType(*this, apparentType))
        return resolveErrorCall(node);
    const SignatureVec callSignatures = getSignaturesOfType(apparentType, SignatureKind::Call);
    const std::size_t numConstructSignatures = getSignaturesOfType(apparentType, SignatureKind::Construct).size();
    if (isUntypedFunctionCall(funcType, apparentType, callSignatures.size(), numConstructSignatures))
        return resolveUntypedCall(node);
    // A function that takes too few arguments for a decorator may be one that returns the decorator.
    const bool isPotentiallyUncalledDecorator =
        !callSignatures.empty() && std::all_of(callSignatures.begin(), callSignatures.end(), [&](Signature* s) {
            return s->minArgumentCount == 0 && !hasRest(s) &&
                   int(s->parameters.size()) < getDecoratorArgumentCount(node, s);
        });
    if (isPotentiallyUncalledDecorator && !node->expression->is(Kind::ParenthesizedExpression)) {
        error(
            node,
            Diagnostics::_0_accepts_too_few_arguments_to_be_used_as_a_decorator_here_Did_you_mean_to_call_it_first_and_write_0,
            {getTextOfNode(node->expression)});
        return resolveErrorCall(node);
    }
    const Message& headMessage = getDiagnosticHeadMessageForDecoratorResolution(node);
    if (callSignatures.empty()) {
        bool maybeMissingAwait = false;
        const DiagnosticMessageChain* details =
            invocationErrorDetails(node->expression, apparentType, SignatureKind::Call, maybeMissingAwait);
        Diagnostic* diagnostic = addDiagnostic(
            createDiagnosticForNodeFromMessageChain(node->expression, chainDiagnosticMessages(details, headMessage)));
        if (maybeMissingAwait)
            addRelatedInfo(diagnostic, createDiagnosticForNode(node->expression, Diagnostics::Did_you_forget_to_use_await));
        invocationErrorRecovery(apparentType, SignatureKind::Call, diagnostic);
        return resolveErrorCall(node);
    }
    return resolveCall(node, callSignatures, candidatesOutArray, checkMode, SignatureFlags::None, &headMessage);
}

Signature* Checker::resolveInstanceofExpression(Node* node, SignatureVec* candidatesOutArray, std::uint32_t checkMode)
{
    // If the right side has a method "[Symbol.hasInstance]", the expression is a call of it.
    Type* rightType = checkExpression(node->initializer);
    if (!isTypeAny(rightType)) {
        if (Type* hasInstanceMethodType = calls::getSymbolHasInstanceMethodOfObjectType(*this, rightType)) {
            Type* apparentType = getApparentType(hasInstanceMethodType);
            if (calls::isErrorType(*this, apparentType))
                return resolveErrorCall(node);
            const SignatureVec callSignatures = getSignaturesOfType(apparentType, SignatureKind::Call);
            const std::size_t numConstructSignatures = getSignaturesOfType(apparentType, SignatureKind::Construct).size();
            if (isUntypedFunctionCall(hasInstanceMethodType, apparentType, callSignatures.size(), numConstructSignatures))
                return resolveUntypedCall(node);
            if (!callSignatures.empty())
                return resolveCall(node, callSignatures, candidatesOutArray, checkMode, SignatureFlags::None);
        } else if (getSignaturesOfType(rightType, SignatureKind::Call).empty() &&
                   getSignaturesOfType(rightType, SignatureKind::Construct).empty() &&
                   !isTypeSubtypeOf(rightType, globalFunctionType)) {
            error(
                node->initializer,
                Diagnostics::The_right_hand_side_of_an_instanceof_expression_must_be_either_of_type_any_a_class_function_or_other_type_assignable_to_the_Function_interface_type_or_an_object_type_with_a_Symbol_hasInstance_method);
            return resolveErrorCall(node);
        }
    }
    return anySignature;
}

// ------------------------------------------------- errors about what is called ---

DiagnosticMessageChain* Checker::invocationErrorDetails(Node* errorTarget, Type* apparentType, SignatureKind kind,
                                                        bool& maybeMissingAwait)
{
    const bool isCall = kind == SignatureKind::Call;
    Type* awaitedType = getAwaitedType(apparentType);
    maybeMissingAwait = awaitedType && !getSignaturesOfType(awaitedType, kind).empty();
    const Message& lacksSignatures =
        isCall ? Diagnostics::Type_0_has_no_call_signatures : Diagnostics::Type_0_has_no_construct_signatures;
    DiagnosticMessageChain* errorInfo = nullptr;
    if (apparentType->flags & TypeFlags::Union) {
        bool hasSignatures = false;
        const TypeVec types = static_cast<UnionType*>(apparentType)->types;
        for (Type* constituent : types) {
            if (!getSignaturesOfType(constituent, kind).empty()) {
                hasSignatures = true;
                if (errorInfo)
                    break;
            } else {
                // Only the first member that cannot be called is named.
                if (!errorInfo) {
                    errorInfo = chainDiagnosticMessages(nullptr, lacksSignatures, {typeToString(constituent)});
                    errorInfo = chainDiagnosticMessages(errorInfo,
                                                        isCall ? Diagnostics::Not_all_constituents_of_type_0_are_callable
                                                               : Diagnostics::Not_all_constituents_of_type_0_are_constructable,
                                                        {typeToString(apparentType)});
                }
                if (hasSignatures)
                    break;
            }
        }
        if (!hasSignatures) {
            errorInfo = chainDiagnosticMessages(nullptr,
                                                isCall ? Diagnostics::No_constituent_of_type_0_is_callable
                                                       : Diagnostics::No_constituent_of_type_0_is_constructable,
                                                {typeToString(apparentType)});
        }
        if (!errorInfo) {
            errorInfo = chainDiagnosticMessages(
                nullptr,
                isCall
                    ? Diagnostics::Each_member_of_the_union_type_0_has_signatures_but_none_of_those_signatures_are_compatible_with_each_other
                    : Diagnostics::Each_member_of_the_union_type_0_has_construct_signatures_but_none_of_those_signatures_are_compatible_with_each_other,
                {typeToString(apparentType)});
        }
    } else {
        errorInfo = chainDiagnosticMessages(nullptr, lacksSignatures, {typeToString(apparentType)});
    }

    const Message* headMessage =
        isCall ? &Diagnostics::This_expression_is_not_callable : &Diagnostics::This_expression_is_not_constructable;
    // "x.name()" where "name" is a getter: the parentheses are what is wrong.
    if (errorTarget->parent->is(Kind::CallExpression) && errorTarget->parent->list.empty()) {
        const Symbol* resolvedSymbol = getNodeLinks(errorTarget).resolvedSymbol;
        if (resolvedSymbol && (resolvedSymbol->flags & SymbolFlags::GetAccessor))
            headMessage =
                &Diagnostics::This_expression_is_not_callable_because_it_is_a_get_accessor_Did_you_mean_to_use_it_without;
    }
    return chainDiagnosticMessages(errorInfo, *headMessage);
}

void Checker::invocationError(Node* errorTarget, Type* apparentType, SignatureKind kind, Diagnostic* relatedInformation)
{
    bool maybeMissingAwait = false;
    const DiagnosticMessageChain* messageChain =
        invocationErrorDetails(errorTarget, apparentType, kind, maybeMissingAwait);
    Diagnostic created = createDiagnosticForNodeFromMessageChain(errorTarget, messageChain);
    if (maybeMissingAwait)
        addRelatedInfo(&created, createDiagnosticForNode(errorTarget, Diagnostics::Did_you_forget_to_use_await));
    if (errorTarget->parent->is(Kind::CallExpression))
        getDiagnosticSpanForCallNode(errorTarget->parent, created.start, created.length);
    Diagnostic* diagnostic = addDiagnostic(std::move(created));
    if (relatedInformation)
        addRelatedInfo(diagnostic, *relatedInformation);
    invocationErrorRecovery(apparentType, kind, diagnostic);
}

void Checker::invocationErrorRecovery(Type* apparentType, SignatureKind kind, Diagnostic* diagnostic)
{
    if (!apparentType->symbol)
        return;
    // "import * as x" of a module that exports a function: "x" cannot be called, but a default import could.
    Node* importNode = getOriginatingImport(apparentType->symbol);
    if (!importNode || isImportCall(importNode))
        return;
    Symbol* target = getSymbolLinks(apparentType->symbol).target;
    if (!target || getSignaturesOfType(getTypeOfSymbol(target), kind).empty())
        return;
    addRelatedInfo(
        diagnostic,
        createDiagnosticForNode(
            importNode,
            Diagnostics::Type_originates_at_this_import_A_namespace_style_import_cannot_be_called_or_constructed_and_will_cause_a_failure_at_runtime_Consider_using_a_default_import_or_import_require_here_instead));
}

// ------------------------------------------------- arguments ---

PoolVector<Node*> Checker::getEffectiveCallArguments(Node* node)
{
    switch (node->kind) {
        case Kind::JsxOpeningFragment: return {createSyntheticExpression(node, emptyFreshJsxObjectType)};
        case Kind::TaggedTemplateExpression: {
            Node* templateNode = node->body;
            PoolVector<Node*> args{createSyntheticExpression(templateNode, getGlobalTemplateStringsArrayType())};
            if (templateNode->is(Kind::TemplateExpression))
                for (Node* span : templateNode->list)
                    args.push_back(span->expression);
            return args;
        }
        case Kind::Decorator: return getEffectiveDecoratorArguments(node);
        case Kind::BinaryExpression: return {node->expression};  // of "instanceof"
        case Kind::JsxOpeningElement:
        case Kind::JsxSelfClosingElement:
            if (!node->body->list.empty() || (node->is(Kind::JsxOpeningElement) && !node->parent->list.empty()))
                return {node->body};
            return {};
        default: break;
    }
    PoolVector<Node*> args(node->list.begin(), node->list.end());
    const int spreadIndex = calls::getSpreadArgumentIndex(*this, args);
    if (spreadIndex < 0)
        return args;
    // A spread of a tuple becomes one argument for each element.
    PoolVector<Node*> effectiveArgs(args.begin(), args.begin() + spreadIndex);
    for (std::size_t i = std::size_t(spreadIndex); i < args.size(); ++i) {
        Node* arg = args[i];
        // What is spread has no contextual type, so its type can be cached.
        Type* spreadType = !arg->is(Kind::SpreadElement) ? nullptr
                           : flowLoopCount               ? checkExpression(arg->expression)
                                                         : checkExpressionCached(arg->expression);
        if (!spreadType || !isTupleType(spreadType)) {
            effectiveArgs.push_back(arg);
            continue;
        }
        const TupleType* target = static_cast<TupleType*>(getTargetOfReference(spreadType));
        const TypeVec elementTypes = getTypeArguments(spreadType);
        for (std::size_t k = 0; k < target->elementFlags.size(); ++k) {
            const std::uint32_t flags = target->elementFlags[k];
            effectiveArgs.push_back(createSyntheticExpression(
                arg, flags & ElementFlags::Rest ? createArrayType(elementTypes[k]) : elementTypes[k],
                (flags & ElementFlags::Variable) != 0,
                k < target->labeledElementDeclarations.size() ? target->labeledElementDeclarations[k] : nullptr));
        }
    }
    return effectiveArgs;
}

bool Checker::hasCorrectArity(Node* node, const PoolVector<Node*>& args, Signature* signature,
                              bool signatureHelpTrailingComma)
{
    if (node->is(Kind::JsxOpeningFragment))
        return true;
    int argCount = 0;
    bool callIsIncomplete = false;  // Then too few arguments are no error of the types.
    int effectiveParameterCount = getParameterCount(signature);
    int effectiveMinimumArguments = getMinArgumentCount(signature);
    if (node->is(Kind::TaggedTemplateExpression)) {
        argCount = int(args.size());
        // A template that does not end in a backtick is incomplete.
        constexpr std::uint32_t unterminated = 1u << 2;  // TokenFlags.Unterminated
        const Node* last = node->body->is(Kind::TemplateExpression) ? node->body->list.back()->name : node->body;
        callIsIncomplete = nodeIsMissing(last) || (last->ext && (last->ext->tokenFlags & unterminated));
    } else if (node->is(Kind::Decorator)) {
        argCount = getDecoratorArgumentCount(node, signature);
    } else if (node->is(Kind::BinaryExpression)) {
        argCount = 1;
    } else if (isJsxOpeningLikeElement(node)) {
        if (node->body->end == node->end)
            return true;
        argCount = effectiveMinimumArguments == 0 ? int(args.size()) : 1;
        // A class may have a constructor without parameters. It is resolved all the same, and its props compared.
        effectiveParameterCount = args.empty() ? effectiveParameterCount : 1;
        // A function may take the context as second argument: the framework passes it.
        effectiveMinimumArguments = std::min(effectiveMinimumArguments, 1);
    } else if (!node->list.present()) {
        return getMinArgumentCount(signature) == 0;  // "new C"
    } else {
        argCount = int(args.size()) + (signatureHelpTrailingComma ? 1 : 0);
        // Without the closing parenthesis the call is incomplete.
        callIsIncomplete = node->list.endPos() == node->end;
        // A spread argument must be for a rest parameter, or at least in the range of the parameters.
        const int spreadArgIndex = calls::getSpreadArgumentIndex(*this, args);
        if (spreadArgIndex >= 0)
            return spreadArgIndex >= getMinArgumentCount(signature) &&
                   (hasEffectiveRestParameter(signature) || spreadArgIndex < getParameterCount(signature));
    }
    if (!hasEffectiveRestParameter(signature) && argCount > effectiveParameterCount)
        return false;
    if (callIsIncomplete || argCount >= effectiveMinimumArguments)
        return true;
    // Arguments may be left out where the parameter takes "void".
    for (int i = argCount; i < effectiveMinimumArguments; ++i) {
        Type* type = getTypeAtPosition(signature, i);
        Type* accepted = filterType(type, [](Type* t) { return acceptsVoid(t); });
        if (accepted->flags & TypeFlags::Never)
            return false;
    }
    return true;
}

Node* Checker::getThisArgumentOfCall(Node* node)
{
    if (node->is(Kind::BinaryExpression))
        return node->initializer;
    if (!node->is(Kind::CallExpression) && !node->is(Kind::TaggedTemplateExpression) &&
        !(node->is(Kind::Decorator) && !legacyDecorators))
        return nullptr;
    const Node* callee = skipOuterExpressions(node->expression);
    return isAccessExpression(callee) ? callee->expression : static_cast<Node*>(nullptr);
}

Type* Checker::getThisArgumentType(Node* thisArgumentNode)
{
    if (!thisArgumentNode)
        return voidType;
    Type* thisArgumentType = checkExpression(thisArgumentNode);
    const Node* parent = thisArgumentNode->parent;
    if (parent->is(Kind::BinaryExpression) && parent->token->is(Kind::InstanceOfKeyword) &&
        parent->initializer == thisArgumentNode)
        return thisArgumentType;
    return isOptionalChainRoot(parent) ? getNonNullableType(thisArgumentType)
           : isOptionalChain(parent)   ? removeOptionalTypeMarker(thisArgumentType)
                                       : thisArgumentType;
}

Type* Checker::getMutableArrayOrTupleType(Type* type)
{
    if (type->flags & TypeFlags::Union)
        return mapType(type, [this](Type* t) { return getMutableArrayOrTupleType(t); });
    if (type->flags & TypeFlags::Any)
        return type;
    Type* constraint = getBaseConstraintOfType(type);
    if (isMutableArrayOrTuple(constraint ? constraint : type))
        return type;
    if (isTupleType(type)) {
        const TupleType* target = static_cast<TupleType*>(getTargetOfReference(type));
        return createTupleType(getTupleElementTypes(type), &target->elementFlags, /*readonly*/ false,
                               target->labeledElementDeclarations);
    }
    const PoolVector<std::uint32_t> variadic{ElementFlags::Variadic};
    return createTupleType({type}, &variadic);
}

// The type of the arguments from "index" on, as one array or tuple for a rest parameter of the type "restType".
Type* Checker::getSpreadArgumentType(const PoolVector<Node*>& args, int index, int argCount, Type* restType,
                                     InferenceContext* context, std::uint32_t checkMode)
{
    const bool inConstContext = isConstTypeVariable(restType);
    const auto spreadExpression = [](Node* arg) { return arg->is(Kind::SpreadElement) ? arg->expression : arg; };
    if (index >= argCount - 1 && argCount > 0) {
        Node* arg = args[argCount - 1];
        if (calls::isSpreadArgument(*this, arg)) {
            // One spread argument for the rest parameter: both have the form "...x".
            Type* spreadType = arg->is(Kind::SyntheticExpression)
                                   ? getNodeLinks(arg).extra().type
                                   : checkExpressionWithContextualType(arg->expression, restType, context, checkMode);
            if (calls::isArrayLikeType(*this, spreadType))
                return getMutableArrayOrTupleType(spreadType);
            return createArrayType(
                checkIteratedTypeOrElementType(IterationUse::Spread, spreadType, undefinedType, spreadExpression(arg)),
                inConstContext);
        }
    }
    TypeVec types;
    PoolVector<std::uint32_t> flags;
    PoolVector<Node*> names;
    bool hasNames = false;
    for (int i = index; i < argCount; ++i) {
        Node* arg = args[i];
        if (calls::isSpreadArgument(*this, arg)) {
            Type* spreadType =
                arg->is(Kind::SyntheticExpression) ? getNodeLinks(arg).extra().type : checkExpression(arg->expression);
            if (calls::isArrayLikeType(*this, spreadType)) {
                types.push_back(spreadType);
                flags.push_back(ElementFlags::Variadic);
            } else {
                types.push_back(checkIteratedTypeOrElementType(IterationUse::Spread, spreadType, undefinedType,
                                                               spreadExpression(arg)));
                flags.push_back(ElementFlags::Rest);
            }
        } else {
            Type* contextualType = isTupleType(restType)
                                       ? getContextualTypeForElementExpression(restType, i - index, argCount - index)
                                       : getIndexedAccessType(restType, getNumberLiteralType(i - index),
                                                              AccessFlags::Contextual);
            if (!contextualType)
                contextualType = unknownType;
            Type* argType = checkExpressionWithContextualType(arg, contextualType, context, checkMode);
            const bool hasPrimitiveContextualType =
                inConstContext || maybeTypeOfKind(contextualType, TypeFlags::Primitive | TypeFlags::Index |
                                                                      TypeFlags::TemplateLiteral | TypeFlags::StringMapping);
            types.push_back(hasPrimitiveContextualType ? getRegularTypeOfLiteralType(argType)
                                                       : getWidenedLiteralType(argType));
            flags.push_back(ElementFlags::Required);
        }
        names.push_back(arg->is(Kind::SyntheticExpression) ? getNodeLinks(arg).extra().tupleNameSource : nullptr);
        hasNames = hasNames || names.back();
    }
    if (!hasNames)
        names.clear();
    const bool readonly =
        inConstContext && !someType(restType, [this](Type* t) { return calls::isMutableArrayLikeType(*this, t); });
    return createTupleType(types, &flags, readonly, names);
}

// ------------------------------------------------- type arguments ---

TypeVec* Checker::checkTypeArguments(Signature* signature, NodeList typeArgumentNodes, bool reportErrors,
                                     const Message* headMessage)
{
    const bool isJavascript = isInJSFile(signature->declaration);
    const TypeVec& typeParameters = *signature->typeParameters;
    TypeVec given;
    for (Node* node : typeArgumentNodes)
        given.push_back(getTypeFromTypeNode(node));
    TypeVec* typeArgumentTypes =
        fillMissingTypeArguments(&given, &typeParameters, getMinTypeArgumentCount(&typeParameters), isJavascript);
    TypeMapper* mapper = nullptr;
    const auto errorInfo = [this]() {
        return chainDiagnosticMessages(nullptr, Diagnostics::Type_0_does_not_satisfy_the_constraint_1);
    };
    for (std::size_t i = 0; i < typeArgumentNodes.size(); ++i) {
        Type* constraint = getConstraintOfTypeParameter(typeParameters[i]);
        if (!constraint)
            continue;
        if (!mapper)
            mapper = createTypeMapper(typeParameters, typeArgumentTypes);
        Type* typeArgument = (*typeArgumentTypes)[i];
        FunctionRef<DiagnosticMessageChain*()> containingMessageChain;
        if (reportErrors && headMessage)
            containingMessageChain = FunctionRef<DiagnosticMessageChain*()>(errorInfo);
        if (!checkTypeAssignableTo(typeArgument,
                                   getTypeWithThisArgument(instantiateType(constraint, mapper), typeArgument),
                                   reportErrors ? typeArgumentNodes[i] : nullptr,
                                   headMessage ? headMessage : &Diagnostics::Type_0_does_not_satisfy_the_constraint_1,
                                   containingMessageChain))
            return nullptr;
    }
    // (When there are no type arguments at all, the list of the caller goes away with this call.)
    return typeArgumentTypes == &given ? arena.make<TypeVec>(given) : typeArgumentTypes;
}

TypeVec Checker::inferTypeArguments(Node* node, Signature* signature, const PoolVector<Node*>& args,
                                    std::uint32_t checkMode, InferenceContext* context)
{
    if (isJsxOpeningLikeElement(node))
        return inferJsxTypeArguments(node, signature, checkMode, context);

    // First come inferences from the contextual type of the call to the return type of the signature. They have a lower
    // priority than all others, but they are what the contextual types of the arguments are made with.
    if (!node->is(Kind::Decorator) && !node->is(Kind::BinaryExpression)) {
        const bool skipBindingPatterns =
            std::all_of(signature->typeParameters->begin(), signature->typeParameters->end(),
                        [this](Type* p) { return getDefaultFromTypeParameter(p) != nullptr; });
        Type* contextualType =
            getContextualType(node, skipBindingPatterns ? ContextFlags::SkipBindingPatterns : ContextFlags::None);
        if (contextualType) {
            Type* inferenceTargetType = getReturnTypeOfSignature(signature);
            if (couldContainTypeVariables(inferenceTargetType)) {
                InferenceContext* outerContext = getInferenceContext(node);
                const bool isFromBindingPattern =
                    !skipBindingPatterns && getContextualType(node, ContextFlags::SkipBindingPatterns) != contextualType;
                // What is inferred from a binding pattern may help with the contextual types of the arguments, but it
                // cannot stand alone as the type of the result. So it goes only into "returnMapper".
                if (!isFromBindingPattern) {
                    // The inferences of the call around this one are used as they are now, and are not fixed by this.
                    TypeMapper* outerMapper =
                        outerContext ? cloneInferenceContext(outerContext, InferenceFlags::NoDefault)->mapper : nullptr;
                    Type* instantiatedType = outerMapper ? instantiateType(contextualType, outerMapper) : contextualType;
                    // Of a generic function type with one signature, the type parameters are taken for types: they may
                    // become part of what is inferred, and so of a generic result.
                    Signature* contextualSignature = getSingleCallSignature(instantiatedType);
                    Type* inferenceSourceType =
                        contextualSignature && contextualSignature->typeParameters
                            ? getOrCreateTypeFromSignature(getSignatureInstantiationWithoutFillingInTypeArguments(
                                  contextualSignature, contextualSignature->typeParameters))
                            : instantiatedType;
                    inferTypes(context->inferences, inferenceSourceType, inferenceTargetType, InferencePriority::ReturnType);
                }
                // The mapper for the contextual types needs a pass of its own, because (a) the source type is made with
                // the outer context's return mapper, without what comes from the outer arguments, and (b) nothing of it
                // may go into this context.
                InferenceContext* returnContext =
                    createInferenceContext(*signature->typeParameters, signature, context->flags);
                Type* returnSourceType = contextualType;
                if (outerContext) {
                    if (!outerContext->outerReturnMapper)
                        outerContext->outerReturnMapper =
                            mergeTypeMappers(outerContext->returnMapper, cloneInferenceContext(outerContext)->mapper);
                    returnSourceType = instantiateType(contextualType, outerContext->outerReturnMapper);
                }
                inferTypes(returnContext->inferences, returnSourceType, inferenceTargetType, InferencePriority::ReturnType);
                InferenceContext* inferredPart =
                    std::any_of(returnContext->inferences.begin(), returnContext->inferences.end(),
                                [this](const InferenceInfo* info) { return hasInferenceCandidates(info); })
                        ? cloneInferredPartOfContext(returnContext)
                        : nullptr;
                context->returnMapper = inferredPart ? inferredPart->mapper : nullptr;
            }
        }
    }

    const int argsSize = int(args.size());
    Type* restType = getNonArrayRestType(signature);
    const int argCount = restType ? std::min(getParameterCount(signature) - 1, argsSize) : argsSize;
    if (restType && (restType->flags & TypeFlags::TypeParameter)) {
        for (InferenceInfo* info : context->inferences) {
            if (info->typeParameter == restType) {
                bool hasSpread = false;
                for (int i = argCount; i < argsSize; ++i)
                    hasSpread = hasSpread || calls::isSpreadArgument(*this, args[i]);
                info->impliedArity = hasSpread ? -1 : argsSize - argCount;
                break;
            }
        }
    }
    Type* thisType = getThisTypeOfSignature(signature);
    if (thisType && couldContainTypeVariables(thisType))
        inferTypes(context->inferences, getThisArgumentType(getThisArgumentOfCall(node)), thisType);
    for (int i = 0; i < argCount; ++i) {
        Node* arg = args[i];
        if (arg->is(Kind::OmittedExpression))
            continue;
        Type* paramType = getTypeAtPosition(signature, i);
        if (couldContainTypeVariables(paramType)) {
            Type* argType = checkExpressionWithContextualType(arg, paramType, context, checkMode);
            inferTypes(context->inferences, argType, paramType);
        }
    }
    if (restType && couldContainTypeVariables(restType)) {
        Type* spreadType = getSpreadArgumentType(args, argCount, argsSize, restType, context, checkMode);
        inferTypes(context->inferences, spreadType, restType);
    }
    return getInferredTypes(context);
}

// ------------------------------------------------- do the arguments fit ---

bool Checker::getSignatureApplicabilityError(Node* node, const PoolVector<Node*>& args, Signature* signature,
                                             Relation& relation, std::uint32_t checkMode, bool reportErrors,
                                             InferenceContext* inferenceContext, ErrorOutputContainer& errorOutput)
{
    errorOutput.skipLogging = true;
    if (isJsxCallLike(node))
        return !checkApplicableSignatureForJsxCallLikeElement(node, signature, relation, checkMode, reportErrors, nullptr,
                                                              &errorOutput);
    const auto maybeAddMissingAwaitInfo = [&](Node* errorNode, Type* source, Type* target) {
        if (!errorNode || !reportErrors || errorOutput.errors.empty())
            return;
        // If the target is a promise itself, something else is wrong.
        if (calls::getAwaitedTypeOfPromise(*this, target))
            return;
        Type* awaitedTypeOfSource = calls::getAwaitedTypeOfPromise(*this, source);
        if (awaitedTypeOfSource && isTypeRelatedTo(awaitedTypeOfSource, target, relation))
            addRelatedInfo(&errorOutput.errors[0],
                           createDiagnosticForNode(errorNode, Diagnostics::Did_you_forget_to_use_await));
    };

    Type* thisType = getThisTypeOfSignature(signature);
    if (thisType && thisType != voidType &&
        !(node->is(Kind::NewExpression) || (node->is(Kind::CallExpression) && isSuperProperty(node->expression)))) {
        // Without an object ("f()", not "x.f()") "this" is void. If the signature wants void, everything will do.
        Node* thisArgumentNode = getThisArgumentOfCall(node);
        Type* thisArgumentType = getThisArgumentType(thisArgumentNode);
        Node* errorNode = !reportErrors ? nullptr : thisArgumentNode ? thisArgumentNode : node;
        if (!checkTypeRelatedTo(thisArgumentType, thisType, relation, errorNode,
                                &Diagnostics::The_this_context_of_type_0_is_not_assignable_to_method_s_this_of_type_1, nullptr,
                                &errorOutput))
            return true;
    }

    const Message& headMessage = Diagnostics::Argument_of_type_0_is_not_assignable_to_parameter_of_type_1;
    const int argsSize = int(args.size());
    Type* restType = getNonArrayRestType(signature);
    const int argCount = restType ? std::min(getParameterCount(signature) - 1, argsSize) : argsSize;
    for (int i = 0; i < argCount; ++i) {
        Node* arg = args[i];
        if (arg->is(Kind::OmittedExpression))
            continue;
        Type* paramType = getTypeAtPosition(signature, i);
        Type* argType = checkExpressionWithContextualType(arg, paramType, nullptr, checkMode);
        // While functions that depend on their context are left out, the parameter's type may not be complete. A check for
        // properties that are too many could then fail without a reason: object literals count as regular types.
        Type* regularArgType =
            checkMode & CheckMode::SkipContextSensitive ? getRegularTypeOfObjectLiteral(argType) : argType;
        // Type parameters of the inference that are in the type of the argument become what is inferred for them.
        Type* checkArgType =
            inferenceContext ? instantiateType(regularArgType, inferenceContext->nonFixingMapper) : regularArgType;
        Node* effectiveCheckArgumentNode = getEffectiveCheckNode(arg);
        if (!checkTypeRelatedToAndOptionallyElaborate(checkArgType, paramType, relation,
                                                      reportErrors ? effectiveCheckArgumentNode : nullptr,
                                                      effectiveCheckArgumentNode, &headMessage, nullptr, &errorOutput)) {
            maybeAddMissingAwaitInfo(effectiveCheckArgumentNode, checkArgType, paramType);
            return true;
        }
    }
    if (restType) {
        Type* spreadType = getSpreadArgumentType(args, argCount, argsSize, restType, nullptr, checkMode);
        const int restArgCount = argsSize - argCount;
        Node* errorNode = nullptr;
        if (reportErrors) {
            if (restArgCount == 0) {
                errorNode = node;
            } else if (restArgCount == 1) {
                errorNode = getEffectiveCheckNode(args[argCount]);
            } else {
                errorNode = createSyntheticExpression(node, spreadType);
                errorNode->pos = args[argCount]->pos;
                errorNode->end = args[argsSize - 1]->end;
            }
        }
        if (!checkTypeRelatedTo(spreadType, restType, relation, errorNode, &headMessage, nullptr, &errorOutput)) {
            maybeAddMissingAwaitInfo(errorNode, spreadType, restType);
            return true;
        }
    }
    return false;
}

// ------------------------------------------------- overloads ---

// Signatures of an interface that was declared several times: those of a later declaration come first, and signatures with
// literal types before all others.
SignatureVec Checker::reorderCandidates(const SignatureVec& signatures, std::uint32_t callChainFlags)
{
    SignatureVec result;
    const Node* lastParent = nullptr;
    const Symbol* lastSymbol = nullptr;
    int cutoffIndex = 0, index = 0, specializedIndex = -1;
    for (Signature* signature : signatures) {
        const Node* declaration = signature->declaration;
        const Symbol* symbol =
            declaration && declaration->symbol ? getSymbolOfDeclaration(declaration) : nullptr;
        const Node* parent = declaration ? declaration->parent : nullptr;
        if (!lastSymbol || symbol == lastSymbol) {
            if (lastParent && parent == lastParent) {
                ++index;
            } else {
                lastParent = parent;
                index = cutoffIndex;
            }
        } else {
            // This declaration is of another symbol: what is in the result so far stays in front.
            index = cutoffIndex = int(result.size());
            lastParent = parent;
        }
        lastSymbol = symbol;
        int spliceIndex = index;
        if (signature->flags & SignatureFlags::HasLiteralTypes) {
            spliceIndex = ++specializedIndex;
            // Signatures without literal types must not come before this one.
            ++cutoffIndex;
        }
        result.insert(result.begin() + std::min(spliceIndex, int(result.size())),
                      callChainFlags ? getOptionalCallSignature(signature, callChainFlags) : signature);
    }
    return result;
}

Signature* Checker::resolveCall(Node* node, const SignatureVec& signatures, SignatureVec* candidatesOutArray,
                                std::uint32_t checkMode, std::uint32_t callChainFlags, const Message* headMessage)
{
    const bool isTaggedTemplate = node->is(Kind::TaggedTemplateExpression);
    const bool isDecorator = node->is(Kind::Decorator);
    const bool isJsxOpeningOrSelfClosingElement = isJsxOpeningLikeElement(node) && !node->is(Kind::JsxOpeningFragment);
    const bool isInstanceof = node->is(Kind::BinaryExpression);
    CallState s;
    s.node = node;
    if (!isDecorator && !isInstanceof && !isSuperCall(node) && !node->is(Kind::JsxOpeningFragment)) {
        s.typeArguments = node->typeArguments();
        // The type arguments of a base class are checked where the class is declared.
        if (isTaggedTemplate || isJsxOpeningOrSelfClosingElement || !node->expression->is(Kind::SuperKeyword))
            for (Node* argument : s.typeArguments)
                checkSourceElement(argument);
    }
    s.candidates = reorderCandidates(signatures, callChainFlags);
    if (candidatesOutArray)
        *candidatesOutArray = s.candidates;
    if (s.candidates.empty())
        return resolveErrorCall(node);
    s.args = getEffectiveCallArguments(node);

    // Arguments that are functions without annotations get their types from the parameter they are for. While there is
    // more than one candidate, or type arguments to infer, they are left out in a first pass, as if they were not there:
    // what the other arguments say chooses the signature and gives the first inferences. When a candidate passes, they are
    // checked against it, from left to right, and their parameters get their types for good.
    s.isSingleNonGenericCandidate = s.candidates.size() == 1 && !s.candidates[0]->typeParameters;
    if (!isDecorator && !s.isSingleNonGenericCandidate &&
        std::any_of(s.args.begin(), s.args.end(), [this](Node* arg) { return isContextSensitive(arg); }))
        s.argCheckMode = CheckMode::SkipContextSensitive;

    // The arguments must be subtypes of the parameters first, and only then assignable: the first pass finds the signature
    // that fits best, and "any" does not make an early one win.
    Signature* result = nullptr;
    s.recursiveResolution = std::find(callResolutionStack.begin(), callResolutionStack.end(), node) != callResolutionStack.end();
    callResolutionStack.push_back(node);
    if (s.candidates.size() > 1)
        result = chooseOverload(s, subtypeRelation);
    if (!result)
        result = chooseOverload(s, assignableRelation);
    callResolutionStack.pop_back();
    if (result)
        return result;

    // No signature fits. What is returned is only good for further checks. It is kept before the errors are written: that
    // may come back to this call, which must then see the same signature.
    result = getCandidateForOverloadFailure(node, s.candidates, s.args, candidatesOutArray != nullptr, checkMode);
    getNodeLinks(node).resolvedSignature = result;
    if (!candidatesOutArray) {
        if (!headMessage && isInstanceof)
            headMessage = &Diagnostics::
                The_left_hand_side_of_an_instanceof_expression_must_be_assignable_to_the_first_argument_of_the_right_hand_side_s_Symbol_hasInstance_method;
        reportCallResolutionErrors(s, signatures, headMessage);
    }
    return result;
}

Signature* Checker::chooseOverload(CallState& s, Relation& relation)
{
    s.candidatesForArgumentError.clear();
    s.candidateForArgumentArityError = nullptr;
    s.candidateForTypeArgumentError = nullptr;
    Node* node = s.node;
    const auto isApplicable = [&](Signature* signature, std::uint32_t checkMode) {
        ErrorOutputContainer errorOutput;
        return !getSignatureApplicabilityError(node, s.args, signature, relation, checkMode, /*reportErrors*/ false,
                                               nullptr, errorOutput);
    };

    if (s.isSingleNonGenericCandidate) {
        Signature* candidate = s.candidates[0];
        if (!s.typeArguments.empty() || !hasCorrectArity(node, s.args, candidate))
            return nullptr;
        if (!isApplicable(candidate, CheckMode::Normal)) {
            s.candidatesForArgumentError = {candidate};
            return nullptr;
        }
        return candidate;
    }

    for (std::size_t candidateIndex = 0; candidateIndex < s.candidates.size(); ++candidateIndex) {
        Signature* candidate = s.candidates[candidateIndex];
        if (!hasCorrectTypeArgumentArity(candidate, s.typeArguments) || !hasCorrectArity(node, s.args, candidate))
            continue;
        Signature* checkCandidate = candidate;
        InferenceContext* inferenceContext = nullptr;
        if (candidate->typeParameters) {
            const TypeVec* typeArgumentTypes = nullptr;
            if (!s.typeArguments.empty()) {
                typeArgumentTypes = checkTypeArguments(candidate, s.typeArguments, /*reportErrors*/ false);
                if (!typeArgumentTypes) {
                    s.candidateForTypeArgumentError = candidate;
                    continue;
                }
            } else {
                // A call that is resolved inside itself does not look at the constraints: that would be a cycle.
                inferenceContext = createInferenceContext(
                    *candidate->typeParameters, candidate,
                    (s.recursiveResolution && s.candidates.size() == 1 ? InferenceFlags::NoConstraintChecks : 0u) |
                        (isInJSFile(node) ? InferenceFlags::AnyDefault : 0u));
                typeArgumentTypes = arena.make<TypeVec>(inferTypeArguments(
                    node, candidate, s.args, s.argCheckMode | CheckMode::SkipGenericFunctions, inferenceContext));
                if (inferenceContext->flags & InferenceFlags::SkippedGenericFunction)
                    s.argCheckMode |= CheckMode::SkipGenericFunctions;
            }
            checkCandidate =
                getSignatureInstantiation(candidate, typeArgumentTypes, isInJSFile(candidate->declaration),
                                          inferenceContext ? inferenceContext->inferredTypeParameters : nullptr);
            // A generic rest parameter may have become a tuple of another length.
            if (getNonArrayRestType(candidate) && !hasCorrectArity(node, s.args, checkCandidate)) {
                s.candidateForArgumentArityError = checkCandidate;
                continue;
            }
        }
        if (!isApplicable(checkCandidate, s.argCheckMode)) {
            s.candidatesForArgumentError.push_back(checkCandidate);
            continue;
        }
        if (s.argCheckMode) {
            // Something was left out in the first pass. Now everything is checked, and the parameters of functions get
            // their types.
            s.argCheckMode = CheckMode::Normal;
            if (inferenceContext) {
                const TypeVec* typeArgumentTypes =
                    arena.make<TypeVec>(inferTypeArguments(node, candidate, s.args, s.argCheckMode, inferenceContext));
                checkCandidate =
                    getSignatureInstantiation(candidate, typeArgumentTypes, isInJSFile(candidate->declaration),
                                              inferenceContext->inferredTypeParameters);
                if (getNonArrayRestType(candidate) && !hasCorrectArity(node, s.args, checkCandidate)) {
                    s.candidateForArgumentArityError = checkCandidate;
                    continue;
                }
            }
            if (!isApplicable(checkCandidate, s.argCheckMode)) {
                s.candidatesForArgumentError.push_back(checkCandidate);
                continue;
            }
        }
        s.candidates[candidateIndex] = checkCandidate;
        return checkCandidate;
    }
    return nullptr;
}

void Checker::reportCallResolutionErrors(CallState& s, const SignatureVec& signatures, const Message* headMessage)
{
    if (!s.candidatesForArgumentError.empty()) {
        // Of several overloads that take this number of arguments, only the last one is explained.
        Signature* last = s.candidatesForArgumentError.back();
        const bool hasSeveral = s.candidatesForArgumentError.size() > 1;
        ErrorOutputContainer errorOutput;
        getSignatureApplicabilityError(s.node, s.args, last, assignableRelation, CheckMode::Normal, /*reportErrors*/ true,
                                       nullptr, errorOutput);
        for (Diagnostic& diagnostic : errorOutput.errors) {
            if (hasSeveral) {
                chainMessage(diagnostic, Diagnostics::The_last_overload_gave_the_following_error);
                chainMessage(diagnostic, Diagnostics::No_overload_matches_this_call);
            }
            if (headMessage)
                chainMessage(diagnostic, *headMessage);
            if (hasSeveral && last->declaration)
                addRelatedInfo(&diagnostic, createDiagnosticForNode(last->declaration,
                                                                    Diagnostics::The_last_overload_is_declared_here));
            addImplementationSuccessElaboration(s, last, diagnostic);
            addDiagnostic(std::move(diagnostic));
        }
    } else if (s.candidateForArgumentArityError) {
        addDiagnostic(getArgumentArityError(s.node, {s.candidateForArgumentArityError}, s.args, headMessage));
    } else if (s.candidateForTypeArgumentError) {
        checkTypeArguments(s.candidateForTypeArgumentError, s.typeArguments, /*reportErrors*/ true, headMessage);
    } else {
        SignatureVec signaturesWithCorrectTypeArgumentArity;
        for (Signature* signature : signatures)
            if (hasCorrectTypeArgumentArity(signature, s.typeArguments))
                signaturesWithCorrectTypeArgumentArity.push_back(signature);
        if (signaturesWithCorrectTypeArgumentArity.empty())
            addDiagnostic(getTypeArgumentArityError(s.node, signatures, s.typeArguments, headMessage));
        else
            addDiagnostic(getArgumentArityError(s.node, signaturesWithCorrectTypeArgumentArity, s.args, headMessage));
    }
}

// Says so when the call would fit the implementation of an overloaded function, which cannot be called itself.
void Checker::addImplementationSuccessElaboration(CallState& s, Signature* failed, Diagnostic& diagnostic)
{
    const Symbol* symbol = failed->declaration ? failed->declaration->symbol : static_cast<Symbol*>(nullptr);
    if (!symbol || symbol->declarations.size() < 2)
        return;
    for (Node* declaration : symbol->declarations) {
        if (!isFunctionLikeDeclaration(declaration) || !nodeIsPresent(declaration->body))
            continue;
        Signature* candidate = getSignatureFromDeclaration(declaration);
        CallState attempt = s;
        attempt.candidates = {candidate};
        attempt.isSingleNonGenericCandidate = !candidate->typeParameters;
        if (chooseOverload(attempt, assignableRelation))
            addRelatedInfo(
                &diagnostic,
                createDiagnosticForNode(
                    declaration,
                    Diagnostics::The_call_would_have_succeeded_against_this_implementation_but_implementation_signatures_of_overloads_are_not_externally_visible));
        return;
    }
}

// ------------------------------------------------- a wrong number of arguments ---

Diagnostic Checker::getDiagnosticForCallNode(Node* node, const DiagnosticMessageChain* chain)
{
    std::uint32_t start = 0, length = 0;
    SourceFile* file = getSourceFileOfNode(node);
    if (node->is(Kind::CallExpression))
        getDiagnosticSpanForCallNode(node, start, length);
    else
        getErrorSpanForNode(file, node, start, length);
    return createDiagnosticFromChain(file, start, length, chain);
}

// "Expected 1 arguments, but got 0" for the "resolve" of a "new Promise(...)": the type argument should have been "void".
bool Checker::isPromiseResolveArityError(Node* node)
{
    if (!node->is(Kind::CallExpression) || !node->expression->is(Kind::Identifier))
        return false;
    const Symbol* symbol =
        resolveName(node->expression, node->expression->text, SymbolFlags::Value, nullptr, /*isUse*/ false);
    const Node* decl = symbol ? symbol->valueDeclaration : nullptr;
    if (!decl || !decl->is(Kind::Parameter) || !isFunctionExpressionOrArrowFunction(decl->parent))
        return false;
    const Node* newExpression = decl->parent->parent;
    if (!newExpression->is(Kind::NewExpression) || !newExpression->expression->is(Kind::Identifier))
        return false;
    const Symbol* globalPromiseSymbol = getGlobalPromiseConstructorSymbol(/*reportErrors*/ false);
    return globalPromiseSymbol &&
           resolveEntityName(newExpression->expression, SymbolFlags::Value, /*ignoreErrors*/ true) == globalPromiseSymbol;
}

Diagnostic Checker::getArgumentArityError(Node* node, const SignatureVec& signatures, const PoolVector<Node*>& args,
                                          const Message* headMessage)
{
    const int spreadIndex = calls::getSpreadArgumentIndex(*this, args);
    if (spreadIndex >= 0)
        return createDiagnosticForNode(
            args[spreadIndex],
            Diagnostics::A_spread_argument_must_either_have_a_tuple_type_or_be_passed_to_a_rest_parameter);
    const int argCount = int(args.size());
    int min = INT_MAX;       // the fewest parameters
    int max = INT_MIN;       // the most parameters
    int maxBelow = INT_MIN;  // the most parameters that are fewer than the arguments
    int minAbove = INT_MAX;  // the fewest parameters that are more than the arguments
    const Signature* closestSignature = nullptr;
    bool hasRestParameter = false;
    for (Signature* signature : signatures) {
        const int minParameter = getMinArgumentCount(signature);
        const int maxParameter = getParameterCount(signature);
        if (minParameter < min) {
            min = minParameter;
            closestSignature = signature;
        }
        max = std::max(max, maxParameter);
        if (minParameter < argCount && minParameter > maxBelow)
            maxBelow = minParameter;
        if (argCount < maxParameter && maxParameter < minAbove)
            minAbove = maxParameter;
        hasRestParameter = hasRestParameter || hasEffectiveRestParameter(signature);
    }
    const bool isRange = !hasRestParameter && min < max;
    const std::string parameterRange = std::to_string(min) + (isRange ? "-" + std::to_string(max) : "");
    const bool isVoidPromiseError =
        !hasRestParameter && !isRange && min == 1 && argCount == 0 && isPromiseResolveArityError(node);
    if (isVoidPromiseError && isInJSFile(node))
        return getDiagnosticForCallNode(
            node,
            chainDiagnosticMessages(
                nullptr,
                Diagnostics::Expected_1_argument_but_got_0_new_Promise_needs_a_JSDoc_hint_to_produce_a_resolve_that_can_be_called_without_arguments));
    const Message& message =
        node->is(Kind::Decorator)
            ? hasRestParameter
                  ? Diagnostics::The_runtime_will_invoke_the_decorator_with_1_arguments_but_the_decorator_expects_at_least_0
                  : Diagnostics::The_runtime_will_invoke_the_decorator_with_1_arguments_but_the_decorator_expects_0
        : hasRestParameter ? Diagnostics::Expected_at_least_0_arguments_but_got_1
        : isVoidPromiseError
            ? Diagnostics::Expected_0_arguments_but_got_1_Did_you_forget_to_include_void_in_your_type_argument_to_Promise
            : Diagnostics::Expected_0_arguments_but_got_1;
    const auto withHead = [&](const DiagnosticMessageChain* chain) {
        return headMessage ? chainDiagnosticMessages(chain, *headMessage) : chain;
    };

    if (min < argCount && argCount < max) {
        // In the range, but there is no overload with this number.
        return getDiagnosticForCallNode(
            node,
            withHead(chainDiagnosticMessages(
                nullptr,
                Diagnostics::No_overload_expects_0_arguments_but_overloads_do_exist_that_expect_either_1_or_2_arguments,
                {argCount, maxBelow, minAbove})));
    }
    const DiagnosticMessageChain* chain = withHead(chainDiagnosticMessages(nullptr, message, {parameterRange, argCount}));
    if (argCount < min) {
        // Too few: the error is about the call, and a hint names the parameter.
        Diagnostic diagnostic = getDiagnosticForCallNode(node, chain);
        const Node* declaration = closestSignature ? closestSignature->declaration : nullptr;
        const std::size_t index = std::size_t(closestSignature && closestSignature->thisParameter ? argCount + 1 : argCount);
        if (declaration && index < declaration->list.size()) {
            const Node* parameter = declaration->list[index];
            if (isBindingPattern(parameter->name)) {
                addRelatedInfo(&diagnostic,
                               createDiagnosticForNode(
                                   parameter, Diagnostics::An_argument_matching_this_binding_pattern_was_not_provided));
            } else {
                const MessageArg name =
                    parameter->name ? MessageArg(getFirstIdentifier(parameter->name)->text) : MessageArg(argCount);
                addRelatedInfo(&diagnostic,
                               createDiagnosticForNode(parameter,
                                                       isRestParameter(parameter)
                                                           ? Diagnostics::Arguments_for_the_rest_parameter_0_were_not_provided
                                                           : Diagnostics::An_argument_for_0_was_not_provided,
                                                       {name}));
            }
        }
        return diagnostic;
    }
    // Too many: the error is about the arguments that are left over.
    const std::uint32_t start = args[max]->pos;
    std::uint32_t end = args.back()->end;
    if (end == start)
        ++end;
    return createDiagnosticFromChain(getSourceFileOfNode(node), start, end - start, chain);
}

Diagnostic Checker::getTypeArgumentArityError(Node* node, const SignatureVec& signatures, NodeList typeArguments,
                                              const Message* headMessage)
{
    const int argCount = int(typeArguments.size());
    const auto parameterCount = [](const Signature* s) { return s->typeParameters ? int(s->typeParameters->size()) : 0; };
    const DiagnosticMessageChain* chain = nullptr;
    if (signatures.size() == 1) {
        const int min = getMinTypeArgumentCount(signatures[0]->typeParameters);
        const int max = parameterCount(signatures[0]);
        chain = chainDiagnosticMessages(
            nullptr, Diagnostics::Expected_0_type_arguments_but_got_1,
            {std::to_string(min < max ? min : max) + (min < max ? "-" + std::to_string(max) : ""), argCount});
    } else {
        int belowArgCount = INT_MIN;
        int aboveArgCount = INT_MAX;
        for (const Signature* signature : signatures) {
            const int min = getMinTypeArgumentCount(signature->typeParameters);
            const int max = parameterCount(signature);
            if (min > argCount)
                aboveArgCount = std::min(aboveArgCount, min);
            else if (max < argCount)
                belowArgCount = std::max(belowArgCount, max);
        }
        if (belowArgCount != INT_MIN && aboveArgCount != INT_MAX) {
            chain = chainDiagnosticMessages(
                nullptr,
                Diagnostics::
                    No_overload_expects_0_type_arguments_but_overloads_do_exist_that_expect_either_1_or_2_type_arguments,
                {argCount, belowArgCount, aboveArgCount});
        } else {
            chain = chainDiagnosticMessages(nullptr, Diagnostics::Expected_0_type_arguments_but_got_1,
                                            {belowArgCount == INT_MIN ? aboveArgCount : belowArgCount, argCount});
        }
    }
    if (headMessage)
        chain = chainDiagnosticMessages(chain, *headMessage);
    const std::uint32_t start = typeArguments[0]->pos;
    return createDiagnosticFromChain(getSourceFileOfNode(node), start, typeArguments.endPos() - start, chain);
}

// ------------------------------------------------- what a wrong call returns ---

Signature* Checker::getCandidateForOverloadFailure(Node* node, SignatureVec& candidates, const PoolVector<Node*>& args,
                                                   bool hasCandidatesOutArray, std::uint32_t checkMode)
{
    checkNodeDeferred(node);
    // Normally the overloads are combined. With type parameters that is hard, and one who asks for the candidates wants one
    // of them.
    return hasCandidatesOutArray || candidates.size() == 1 ||
                   std::any_of(candidates.begin(), candidates.end(),
                               [](const Signature* c) { return c->typeParameters != nullptr; })
               ? pickLongestCandidateSignature(node, candidates, args, checkMode)
               : createUnionOfSignaturesForOverloadFailure(candidates);
}

Signature* Checker::createUnionOfSignaturesForOverloadFailure(const SignatureVec& candidates)
{
    // Such a symbol is only used after an error, so the first of its sources will do for all.
    const auto createCombinedSymbol = [&](const SymbolVec& sources, const TypeVec& types) {
        return createSymbolWithType(sources[0], getUnionType(types, UnionReduction::Subtype));
    };
    SymbolVec thisParameters;
    TypeVec thisTypes;
    for (const Signature* c : candidates) {
        if (c->thisParameter) {
            thisParameters.push_back(c->thisParameter);
            thisTypes.push_back(getTypeOfSymbol(c->thisParameter));
        }
    }
    Symbol* thisParameter = thisParameters.empty() ? nullptr : createCombinedSymbol(thisParameters, thisTypes);

    int minArgumentCount = INT_MAX, maxNonRestParam = 0;
    for (const Signature* c : candidates) {
        const int count = int(c->parameters.size()) - (hasRest(c) ? 1 : 0);
        minArgumentCount = std::min(minArgumentCount, count);
        maxNonRestParam = std::max(maxNonRestParam, count);
    }
    SymbolVec parameters;
    for (int i = 0; i < maxNonRestParam; ++i) {
        SymbolVec symbols;
        TypeVec types;
        for (Signature* c : candidates) {
            const int size = int(c->parameters.size());
            if (hasRest(c))
                symbols.push_back(i < size - 1 ? c->parameters[i] : c->parameters.back());
            else if (i < size)
                symbols.push_back(c->parameters[i]);
            if (Type* type = tryGetTypeAtPosition(c, i))
                types.push_back(type);
        }
        parameters.push_back(createCombinedSymbol(symbols, types));
    }
    Symbol* firstRestParameter = nullptr;
    TypeVec restTypes;
    std::uint32_t flags = SignatureFlags::IsSignatureCandidateForOverloadFailure;
    TypeVec returnTypes;
    for (Signature* c : candidates) {
        if (hasRest(c) && !firstRestParameter)
            firstRestParameter = c->parameters.back();
        if (Type* restType = tryGetRestTypeOfSignature(c))
            restTypes.push_back(restType);
        flags |= c->flags & SignatureFlags::HasLiteralTypes;
        returnTypes.push_back(getReturnTypeOfSignature(c));
    }
    if (firstRestParameter) {
        Type* type = createArrayType(getUnionType(restTypes, UnionReduction::Subtype));
        parameters.push_back(createSymbolWithType(firstRestParameter, type));
        flags |= SignatureFlags::HasRestParameter;
    }
    return createSignature(candidates[0]->declaration, nullptr, thisParameter, std::move(parameters),
                           getIntersectionType(returnTypes), nullptr, minArgumentCount, flags);
}

// The first signature that takes all the arguments, or the longest one. With the type arguments that are given, or that can
// be inferred, it is good for the contextual types of the arguments.
Signature* Checker::pickLongestCandidateSignature(Node* node, SignatureVec& candidates, const PoolVector<Node*>& args,
                                                  std::uint32_t checkMode)
{
    std::size_t bestIndex = 0;
    int maxParams = -1;
    for (std::size_t i = 0; i < candidates.size(); ++i) {
        const int paramCount = getParameterCount(candidates[i]);
        if (hasEffectiveRestParameter(candidates[i]) || paramCount >= int(args.size())) {
            bestIndex = i;
            break;
        }
        if (paramCount > maxParams) {
            maxParams = paramCount;
            bestIndex = i;
        }
    }
    Signature* candidate = candidates[bestIndex];
    if (!candidate->typeParameters)
        return candidate;
    const TypeVec& typeParameters = *candidate->typeParameters;
    TypeVec* typeArguments = arena.make<TypeVec>();
    if (callLikeExpressionMayHaveTypeArguments(node) && node->typeArguments().present()) {
        for (Node* argument : node->typeArguments())
            if (typeArguments->size() < typeParameters.size())
                typeArguments->push_back(getTypeFromTypeNode(argument));
        while (typeArguments->size() < typeParameters.size()) {
            Type* typeParameter = typeParameters[typeArguments->size()];
            Type* type = getDefaultFromTypeParameter(typeParameter);
            if (!type)
                type = getConstraintOfTypeParameter(typeParameter);
            typeArguments->push_back(type ? type : isInJSFile(node) ? anyType : unknownType);
        }
    } else {
        InferenceContext* inferenceContext = createInferenceContext(
            typeParameters, candidate, isInJSFile(node) ? InferenceFlags::AnyDefault : InferenceFlags::None);
        *typeArguments = inferTypeArguments(
            node, candidate, args, checkMode | CheckMode::SkipContextSensitive | CheckMode::SkipGenericFunctions,
            inferenceContext);
    }
    return candidates[bestIndex] = createSignatureInstantiation(candidate, typeArguments);
}

// ------------------------------------------------- types with one signature ---

Signature* Checker::getSingleSignature(Type* type, SignatureKind kind, bool allowMembers)
{
    if (!(type->flags & TypeFlags::Object))
        return nullptr;
    const ResolvedMembers* resolved = resolveStructuredTypeMembers(type);
    if (!allowMembers && (!getPropertiesOfMembers(resolved).empty() || !resolved->indexInfos.empty()))
        return nullptr;
    const SignatureVec& wanted = kind == SignatureKind::Call ? resolved->callSignatures : resolved->constructSignatures;
    const SignatureVec& others = kind == SignatureKind::Call ? resolved->constructSignatures : resolved->callSignatures;
    return wanted.size() == 1 && others.empty() ? wanted[0] : nullptr;
}

Signature* Checker::getSingleCallSignature(Type* type)
{
    return getSingleSignature(type, SignatureKind::Call, /*allowMembers*/ false);
}

Signature* Checker::getSingleCallOrConstructSignature(Type* type)
{
    Signature* signature = getSingleSignature(type, SignatureKind::Call, /*allowMembers*/ false);
    return signature ? signature : getSingleSignature(type, SignatureKind::Construct, /*allowMembers*/ false);
}

// A generic signature with the type arguments that a signature it is compared with implies.
Signature* Checker::instantiateSignatureInContextOf(Signature* signature, Signature* contextualSignature,
                                                    InferenceContext* inferenceContext, const TypeComparer& compareTypes)
{
    TypeVec typeParameters = *signature->typeParameters;
    for (Type*& tp : typeParameters)
        if (static_cast<TypeParameter*>(tp)->mapper)
            tp = instantiateType(tp, static_cast<TypeParameter*>(tp)->mapper);
    InferenceContext* context = createInferenceContext(typeParameters, signature, InferenceFlags::None, compareTypes);
    // The inferences of the context are used, but not fixed when the contextual signature has a generic rest parameter: for
    // "<T>(x: T) => T[]" in the place of "(...args: A) => B", T is inferred from the constraint of A, and A may still
    // become "[any]" afterwards.
    Type* restType = getEffectiveRestType(contextualSignature);
    Signature* sourceSignature = contextualSignature;
    if (inferenceContext)
        sourceSignature =
            instantiateSignature(contextualSignature, restType && (restType->flags & TypeFlags::TypeParameter)
                                                          ? inferenceContext->nonFixingMapper
                                                          : inferenceContext->mapper);
    applyToParameterTypes(sourceSignature, signature,
                          [&](Type* source, Type* target) { inferTypes(context->inferences, source, target); });
    if (!inferenceContext) {
        applyToReturnTypes(contextualSignature, signature, [&](Type* source, Type* target) {
            inferTypes(context->inferences, source, target, InferencePriority::ReturnType);
        });
    }
    const TypeVec* typeArguments = arena.make<TypeVec>(getInferredTypes(context));
    return getSignatureInstantiation(signature, typeArguments, isInJSFile(contextualSignature->declaration));
}

// The type parameters, with new names for those that have the name of one the context has already.
TypeVec Checker::getUniqueTypeParameters(InferenceContext* context, const TypeVec& typeParameters)
{
    TypeVec result, oldTypeParameters, newTypeParameters;
    const auto isTaken = [&](Atom name) {
        const auto has = [name](const TypeVec& list) {
            return std::any_of(list.begin(), list.end(), [name](const Type* t) { return t->symbol->escapedName == name; });
        };
        return (context->inferredTypeParameters && has(*context->inferredTypeParameters)) || has(result);
    };
    for (Type* tp : typeParameters) {
        if (!isTaken(tp->symbol->escapedName)) {
            result.push_back(tp);
            continue;
        }
        std::string_view baseName = str(tp->symbol->escapedName);
        while (baseName.size() > 1 && baseName.back() >= '0' && baseName.back() <= '9')
            baseName.remove_suffix(1);
        Atom newName = nullptr;
        for (int index = 1; !newName || isTaken(newName); ++index)
            newName = intern(std::string(baseName) + std::to_string(index));
        TypeParameter* newTypeParameter = createTypeParameter(createSymbol(SymbolFlags::TypeParameter, newName));
        newTypeParameter->target = static_cast<TypeParameter*>(tp);
        oldTypeParameters.push_back(tp);
        newTypeParameters.push_back(newTypeParameter);
        result.push_back(newTypeParameter);
    }
    if (!newTypeParameters.empty()) {
        TypeMapper* mapper = createTypeMapper(oldTypeParameters, &newTypeParameters);
        for (Type* tp : newTypeParameters)
            static_cast<TypeParameter*>(tp)->mapper = mapper;
    }
    return result;
}

Type* Checker::instantiateTypeWithSingleGenericCallSignature(Node* node, Type* type, std::uint32_t checkMode)
{
    if (!(checkMode & (CheckMode::Inferential | CheckMode::SkipGenericFunctions)))
        return type;
    Signature* callSignature = getSingleSignature(type, SignatureKind::Call, /*allowMembers*/ true);
    Signature* constructSignature = getSingleSignature(type, SignatureKind::Construct, /*allowMembers*/ true);
    Signature* signature = callSignature ? callSignature : constructSignature;
    if (!signature || !signature->typeParameters)
        return type;
    Type* contextualType = getApparentTypeOfContextualType(node, ContextFlags::NoConstraints);
    if (!contextualType)
        return type;
    Signature* contextualSignature =
        getSingleSignature(getNonNullableType(contextualType),
                           callSignature ? SignatureKind::Call : SignatureKind::Construct, /*allowMembers*/ false);
    if (!contextualSignature || contextualSignature->typeParameters)
        return type;
    if (checkMode & CheckMode::SkipGenericFunctions) {
        skippedGenericFunction(node, checkMode);
        return anyFunctionType;
    }
    // The expression is an argument in a call of a generic function whose type arguments are being inferred. Its type is a
    // function with one generic signature, and the parameter it is for has one that is not generic. If the called function
    // returns a function that is not generic, and nothing is inferred yet for some of its type parameters, the type
    // parameters of the argument may go into the result: compose(id, box) is generic then.
    InferenceContext* context = getInferenceContext(node);
    Type* returnType = context->signature ? getReturnTypeOfSignature(context->signature) : nullptr;
    const Signature* returnSignature = returnType ? getSingleCallOrConstructSignature(returnType) : nullptr;
    if (returnSignature && !returnSignature->typeParameters &&
        !std::all_of(context->inferences.begin(), context->inferences.end(),
                     [this](const InferenceInfo* info) { return hasInferenceCandidates(info); })) {
        // The signature with its own type parameters as type arguments, under new names where that is necessary.
        const TypeVec* uniqueTypeParameters =
            arena.make<TypeVec>(getUniqueTypeParameters(context, *signature->typeParameters));
        Signature* instantiatedSignature =
            getSignatureInstantiationWithoutFillingInTypeArguments(signature, uniqueTypeParameters);
        // Inferences from its parameters to those of the contextual signature, in lists of their own.
        PoolVector<InferenceInfo*> inferences;
        for (const InferenceInfo* info : context->inferences)
            inferences.push_back(createInferenceInfo(info->typeParameter));
        applyToParameterTypes(instantiatedSignature, contextualSignature, [&](Type* source, Type* target) {
            inferTypes(inferences, source, target, /*priority*/ 0, /*contravariant*/ true);
        });
        if (std::any_of(inferences.begin(), inferences.end(),
                        [this](const InferenceInfo* info) { return hasInferenceCandidates(info); })) {
            // The parameters of the contextual signature name type parameters of the call: now the return types too.
            applyToReturnTypes(instantiatedSignature, contextualSignature,
                               [&](Type* source, Type* target) { inferTypes(inferences, source, target); });
            // If nothing was inferred before for the type parameters that got something, it is taken over, and the type
            // parameters of the expression become type parameters of the function the call returns.
            bool hasOverlappingInferences = false;
            for (std::size_t i = 0; i < inferences.size(); ++i)
                hasOverlappingInferences =
                    hasOverlappingInferences ||
                    (hasInferenceCandidates(context->inferences[i]) && hasInferenceCandidates(inferences[i]));
            if (!hasOverlappingInferences) {
                for (std::size_t i = 0; i < inferences.size(); ++i)
                    if (!hasInferenceCandidates(context->inferences[i]) && hasInferenceCandidates(inferences[i]))
                        context->inferences[i] = inferences[i];
                TypeVec* inferredTypeParameters =
                    arena.make<TypeVec>(context->inferredTypeParameters ? *context->inferredTypeParameters : TypeVec());
                inferredTypeParameters->insert(inferredTypeParameters->end(), uniqueTypeParameters->begin(),
                                               uniqueTypeParameters->end());
                context->inferredTypeParameters = inferredTypeParameters;
                return getOrCreateTypeFromSignature(instantiatedSignature);
            }
        }
    }
    // The signature may name type parameters of every inference that is in work.
    TypeVec* outerTypeParameters = arena.make<TypeVec>();
    for (const auto& entry : inferenceContextInfos)
        if (entry.second)
            for (const InferenceInfo* info : entry.second->inferences)
                outerTypeParameters->push_back(info->typeParameter);
    return getOrCreateTypeFromSignature(instantiateSignatureInContextOf(signature, contextualSignature, context),
                                        outerTypeParameters);
}

// ------------------------------------------------- instantiation expressions ---

Type* Checker::checkExpressionWithTypeArguments(Node* node)
{
    checkGrammarExpressionWithTypeArguments(node);
    for (Node* argument : node->typeArguments())
        checkSourceElement(argument);
    Type* exprType = nullptr;
    if (node->is(Kind::ExpressionWithTypeArguments)) {
        const Node* parent = walkUpParenthesizedExpressions(node->parent);
        if (parent->is(Kind::BinaryExpression) && parent->token->is(Kind::InstanceOfKeyword) &&
            isNodeDescendantOf(node, parent->initializer))
            error(node,
                  Diagnostics::The_right_hand_side_of_an_instanceof_expression_must_not_be_an_instantiation_expression);
        exprType = checkExpression(node->expression);
    } else {
        // "typeof x<A>"
        exprType = isThisIdentifier(node->name) ? checkThisExpression(node->name) : checkExpression(node->name);
    }
    return getInstantiationExpressionType(exprType, node);
}

struct Checker::InstantiationState
{
    Node* node = nullptr;
    bool hasSomeApplicableSignature = false;
    Type* nonApplicableType = nullptr;
};

Type* Checker::getInstantiatedTypePart(Type* type, Node* node)
{
    return getInstantiationExpressionType(type, node);
}

Type* Checker::getInstantiationExpressionType(Type* exprType, Node* node)
{
    const NodeList typeArguments = node->typeArguments();
    if (exprType == silentNeverType || calls::isErrorType(*this, exprType) || typeArguments.empty())
        return exprType;
    {
        const auto& cachedTypes = instantiationExpressionTypes[node];
        const auto cached = cachedTypes.find(exprType->id);
        if (cached != cachedTypes.end())
            return cached->second;
    }
    InstantiationState state;
    state.node = node;
    Type* result = getInstantiatedType(state, exprType);
    instantiationExpressionTypes[node][exprType->id] = result;
    Type* wrongType = state.hasSomeApplicableSignature ? state.nonApplicableType : exprType;
    if (wrongType) {
        const std::uint32_t start = typeArguments[0]->pos;
        errorAt(getSourceFileOfNode(node), start, typeArguments.endPos() - start,
                Diagnostics::Type_0_has_no_signatures_for_which_the_type_argument_list_is_applicable,
                {typeToString(wrongType)});
    }
    return result;
}

Type* Checker::getInstantiatedType(InstantiationState& state, Type* type)
{
    bool hasSignatures = false;
    bool hasApplicableSignature = false;
    Type* result = getInstantiatedTypePart(state, type, hasSignatures, hasApplicableSignature);
    state.hasSomeApplicableSignature = state.hasSomeApplicableSignature || hasApplicableSignature;
    if (hasSignatures && !hasApplicableSignature && !state.nonApplicableType)
        state.nonApplicableType = type;
    return result;
}

Type* Checker::getInstantiatedTypePart(InstantiationState& state, Type* type, bool& hasSignatures,
                                       bool& hasApplicableSignature)
{
    if (type->flags & TypeFlags::Object) {
        const ResolvedMembers* resolved = resolveStructuredTypeMembers(type);
        bool changed = false;
        SignatureVec callSignatures = getInstantiatedSignatures(state, resolved->callSignatures, changed);
        SignatureVec constructSignatures = getInstantiatedSignatures(state, resolved->constructSignatures, changed);
        hasSignatures = hasSignatures || !resolved->callSignatures.empty() || !resolved->constructSignatures.empty();
        hasApplicableSignature = hasApplicableSignature || !callSignatures.empty() || !constructSignatures.empty();
        if (changed) {
            Symbol* symbol = createSymbol(SymbolFlags::None, InternalSymbolName::InstantiationExpression);
            ObjectType* result = createAnonymousType(symbol, resolved->members, std::move(callSignatures),
                                                     std::move(constructSignatures), resolved->indexInfos);
            result->objectFlags |= ObjectFlags::InstantiationExpressionType;
            result->node = state.node;
            return result;
        }
    } else if (type->flags & TypeFlags::InstantiableNonPrimitive) {
        if (Type* constraint = getBaseConstraintOfType(type)) {
            Type* instantiated = getInstantiatedTypePart(state, constraint, hasSignatures, hasApplicableSignature);
            if (instantiated != constraint)
                return instantiated;
        }
    } else if (type->flags & TypeFlags::Union) {
        return mapType(type, [&](Type* t) { return getInstantiatedType(state, t); });
    } else if (type->flags & TypeFlags::Intersection) {
        TypeVec types = static_cast<IntersectionType*>(type)->types;
        for (Type*& t : types)
            t = getInstantiatedTypePart(state, t, hasSignatures, hasApplicableSignature);
        return getIntersectionType(types);
    }
    return type;
}

SignatureVec Checker::getInstantiatedSignatures(InstantiationState& state, const SignatureVec& signatures, bool& changed)
{
    const NodeList typeArguments = state.node->typeArguments();
    SignatureVec result;
    for (Signature* signature : SignatureVec(signatures)) {
        if (!signature->typeParameters || !hasCorrectTypeArgumentArity(signature, typeArguments)) {
            changed = true;
            continue;
        }
        const TypeVec* typeArgumentTypes = checkTypeArguments(signature, typeArguments, /*reportErrors*/ true);
        result.push_back(typeArgumentTypes ? getSignatureInstantiation(signature, typeArgumentTypes,
                                                                       isInJSFile(signature->declaration))
                                           : signature);
        changed = changed || result.back() != signature;
    }
    return result;
}

}  // namespace tsc
}  // namespace internal
}  // namespace script
