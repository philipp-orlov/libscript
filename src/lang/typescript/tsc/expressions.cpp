// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The types of expressions, and the errors in them: names, "this" and "super", literals, operators, destructuring
// assignments, assertions, conditions that are always true, and constants. Property access is in access.cpp, JSX in jsx.cpp.
#include "expressions.hpp"

#include <algorithm>
#include <cmath>

namespace script {
namespace internal {
namespace tsc {

namespace exprs {

bool isErrorType(const Checker& c, const Type* type)
{
    return type == c.errorType || ((type->flags & TypeFlags::Any) && type->aliasSymbol);
}

bool isTypeUsableAsPropertyName(const Type* type)
{
    return (type->flags & TypeFlags::StringOrNumberLiteralOrUnique) != 0;
}

bool isArrayLikeType(Checker& c, Type* type)
{
    // A reference to the global Array or ReadonlyArray type, or what is assignable to ReadonlyArray<any> and is not
    // undefined or null.
    return c.isArrayType(type) ||
           (!(type->flags & TypeFlags::Nullable) && c.isTypeAssignableTo(type, c.anyReadonlyArrayType));
}

bool isTupleLikeType(Checker& c, Type* type)
{
    if (c.isTupleType(type) || c.getPropertyOfTypeNamed(type, "0"))
        return true;
    if (!isArrayLikeType(c, type))
        return false;
    Type* lengthType = c.getTypeOfPropertyOfType(type, intern("length"));
    return lengthType && c.everyType(lengthType, [](Type* t) { return (t->flags & TypeFlags::NumberLiteral) != 0; });
}

Node* getControlFlowContainer(const Node* node)
{
    return findAncestor(node->parent, [](Node* n) {
        return (isFunctionLike(n) && !getImmediatelyInvokedFunctionExpression(n)) || n->kind == Kind::ModuleBlock ||
               n->kind == Kind::SourceFile || n->kind == Kind::PropertyDeclaration;
    });
}

bool isInPropertyInitializerOrClassStaticBlock(const Node* node, bool ignoreArrowFunctions)
{
    for (const Node* n = node; n; n = n->parent) {
        switch (n->kind) {
            case Kind::PropertyDeclaration:
            case Kind::ClassStaticBlockDeclaration: return true;
            case Kind::TypeQuery:
            case Kind::JsxClosingElement:  // already reported in the opening element
                return false;
            case Kind::ArrowFunction:
                if (!ignoreArrowFunctions)
                    return false;
                break;
            case Kind::Block:
                if (isFunctionLikeDeclaration(n->parent) && n->parent->kind != Kind::ArrowFunction)
                    return false;
                break;
            default: break;
        }
    }
    return false;
}

Node* makeNode(Checker& c, Kind kind, const Node* range, Node* parent)
{
    Node* n = c.arena.make<Node>();
    n->kind = kind;
    n->pos = range->pos;
    n->end = range->end;
    n->parent = parent;
    return n;
}

}  // namespace exprs

using namespace exprs;

namespace {

bool isMutableArrayLikeType(Checker& c, Type* type)
{
    return c.isMutableArrayOrTuple(type) ||
           (!(type->flags & (TypeFlags::Any | TypeFlags::Nullable | TypeFlags::Never)) && c.isTypeAssignableTo(type, c.anyArrayType));
}

bool maybeTypeOfKindConsideringBaseConstraint(Checker& c, Type* type, std::uint32_t kind)
{
    if (c.maybeTypeOfKind(type, kind))
        return true;
    Type* baseConstraint = c.getBaseConstraintOrType(type);
    return baseConstraint && c.maybeTypeOfKind(baseConstraint, kind);
}

Type* getAwaitedTypeOfPromise(Checker& c, Type* type)
{
    Type* promisedType = c.getPromisedTypeOfPromise(type);
    return promisedType ? c.getAwaitedType(promisedType) : nullptr;
}

bool isLogicalOrCoalescingBinaryExpression(const Node* n)
{
    return n && n->kind == Kind::BinaryExpression && isLogicalOrCoalescingBinaryOperator(n->token->kind);
}

bool isBinaryWith(const Node* n, Kind op)
{
    return n && n->kind == Kind::BinaryExpression && n->token->kind == op;
}

bool isConstantVariable(const Symbol* symbol)
{
    return (symbol->flags & SymbolFlags::Variable) && symbol->valueDeclaration &&
           (getCombinedNodeFlags(symbol->valueDeclaration) & NodeFlags::Constant);
}

bool hasDefaultValue(const Node* node)
{
    return (node->kind == Kind::BindingElement && node->initializer) ||
           (node->kind == Kind::PropertyAssignment && hasDefaultValue(node->initializer)) ||
           (node->kind == Kind::ShorthandPropertyAssignment && node->initializer) ||
           isBinaryWith(node, Kind::EqualsToken);
}

bool isInRightSideOfImportOrExportAssignment(const Node* node)
{
    while (node->parent->kind == Kind::QualifiedName)
        node = node->parent;
    return (node->parent->kind == Kind::ImportEqualsDeclaration && node->parent->type == node) ||
           (node->parent->kind == Kind::ExportAssignment && node->parent->expression == node);
}

// ---- where an expression stands ----

bool isInAmbientOrTypeNode(const Node* node)
{
    return (node->flags & NodeFlags::Ambient) || findAncestor(node, [](Node* n) {
               return n->kind == Kind::InterfaceDeclaration || n->kind == Kind::TypeAliasDeclaration ||
                      n->kind == Kind::TypeLiteral;
           });
}

bool isInParameterInitializerBeforeContainingFunction(const Node* node)
{
    bool inBindingInitializer = false;
    while (node->parent && !isFunctionLike(node->parent)) {
        const Node* parent = node->parent;
        if (parent->kind == Kind::Parameter && (inBindingInitializer || parent->initializer == node))
            return true;
        if (parent->kind == Kind::BindingElement && parent->initializer == node)
            inBindingInitializer = true;
        node = parent;
    }
    return false;
}

bool isMutableLocalVariableDeclaration(const Node* declaration)
{
    // A "let" that is neither exported nor global.
    return (declaration->parent->flags & NodeFlags::Let) &&
           !((getCombinedModifierFlags(declaration) & ModifierFlags::Export) ||
             (declaration->parent->parent->kind == Kind::VariableStatement &&
              isGlobalSourceFile(declaration->parent->parent->parent)));
}

bool isSameScopedBindingElement(const Node* node, Node* declaration)
{
    if (declaration->kind != Kind::BindingElement)
        return false;
    Node* bindingElement = findAncestorKind(node, Kind::BindingElement);
    return bindingElement && getRootDeclaration(bindingElement) == getRootDeclaration(declaration);
}

bool isDestructuringAssignmentTarget(const Node* literal)
{
    const Node* parent = literal->parent;
    return (parent->kind == Kind::BinaryExpression && parent->expression == literal) ||
           (parent->kind == Kind::ForOfStatement && parent->initializer == literal);
}

bool expressionResultIsUnused(const Node* node)
{
    for (;;) {
        const Node* parent = node->parent;
        if (parent->kind == Kind::ParenthesizedExpression) {
            node = parent;
            continue;
        }
        if (parent->kind == Kind::ExpressionStatement || parent->kind == Kind::VoidExpression ||
            (parent->kind == Kind::ForStatement && (parent->initializer == node || parent->type == node)))
            return true;
        if (isBinaryWith(parent, Kind::CommaToken)) {
            // The left side of a comma is never used; the right side is when the whole is.
            if (node == parent->expression)
                return true;
            node = parent;
            continue;
        }
        return false;
    }
}

bool containsUndefinedType(const Type* type)
{
    const Type* first = type->flags & TypeFlags::Union ? static_cast<const UnionType*>(type)->types[0] : type;
    return (first->flags & TypeFlags::Undefined) != 0;
}

/// A copy with an identity of its own, so that it can have flags of its own.
Type* cloneTypeReference(Checker& c, TypeReference* source)
{
    TypeReference* type = c.arena.make<TypeReference>();
    c.createTypeWithId(type, source->flags);
    type->symbol = source->symbol;
    type->objectFlags = source->objectFlags & ~std::uint32_t(ObjectFlags::MembersResolved);
    type->target = source->target;
    type->mapper = source->mapper;
    type->node = source->node;
    type->resolvedTypeArguments = source->resolvedTypeArguments;
    return type;
}

std::int32_t toInt32(double value)
{
    if (!std::isfinite(value))
        return 0;
    double m = std::fmod(std::trunc(value), 4294967296.0);
    if (m < 0)
        m += 4294967296.0;
    return static_cast<std::int32_t>(static_cast<std::uint32_t>(m));
}

double power(double base, double exponent)
{
    // Unlike C's pow: 1 ** Infinity and 1 ** NaN are NaN.
    if (std::isnan(exponent) || (std::isinf(exponent) && std::fabs(base) == 1))
        return std::nan("");
    return std::pow(base, exponent);
}

/// "PredicateSemantics" of TypeScript.
enum : unsigned
{
    SemanticsAlways = 1,
    SemanticsNever = 2,
    SemanticsSometimes = 3
};

Type* getLiteralTypeFromPropertyName(Checker& c, Node* name)
{
    if (isPrivateIdentifier(name))
        return c.neverType;
    if (name->kind == Kind::NumericLiteral)
        return c.getRegularTypeOfLiteralType(c.checkExpression(name));
    if (name->kind == Kind::ComputedPropertyName)
        return c.getRegularTypeOfLiteralType(c.checkComputedPropertyName(name));
    if (Atom propertyName = getPropertyNameForPropertyNameNode(name))
        return c.getStringLiteralType(propertyName);
    if (isExpression(name))
        return c.getRegularTypeOfLiteralType(c.checkExpression(name));
    return c.neverType;
}

}  // namespace

// ------------------------------------------------------------------ the entrances ---

Type* Checker::checkExpression(Node* node, std::uint32_t checkMode, bool forceTuple)
{
    Node* saveCurrentNode = currentNode;
    currentNode = node;
    instantiationCount = 0;
    Type* uninstantiatedType = checkExpressionWorker(node, checkMode, forceTuple);
    Type* type = instantiateTypeWithSingleGenericCallSignature(node, uninstantiatedType, checkMode);
    if ((type->objectFlags & ObjectFlags::Anonymous) && type->symbol && (type->symbol->flags & SymbolFlags::ConstEnum))
        checkConstEnumAccess(node, type);
    currentNode = saveCurrentNode;
    return type;
}

void Checker::checkConstEnumAccess(Node* node, Type* type)
{
    // A const enum is only there for "E.x", "E['x']", the right hand side of an import or export assignment, a type query
    // and an export specifier.
    const Node* parent = node->parent;
    const bool ok = (isAccessExpression(parent) && parent->expression == node) ||
                    (((node->kind == Kind::Identifier || node->kind == Kind::QualifiedName) &&
                      isInRightSideOfImportOrExportAssignment(node)) ||
                     (parent->kind == Kind::TypeQuery && parent->name == node)) ||
                    parent->kind == Kind::ExportSpecifier;
    if (!ok)
        error(
            node,
            Diagnostics::
                const_enums_can_only_be_used_in_property_or_index_access_expressions_or_the_right_hand_side_of_an_import_declaration_or_export_assignment_or_type_query);
    // With verbatimModuleSyntax the use is only checked here when it is no import: those are checked where the name is resolved.
    const bool verbatim = isTrue(options.verbatimModuleSyntax);
    if (isTrue(options.isolatedModules) ||
        (verbatim && ok &&
         !resolveName(node, getFirstIdentifier(node)->text, SymbolFlags::Alias, nullptr, false, true))) {
        const Node* constEnumDeclaration = type->symbol->valueDeclaration;
        if (constEnumDeclaration && (constEnumDeclaration->flags & NodeFlags::Ambient) &&
            !isValidTypeOnlyAliasUseSite(node))
            error(node, Diagnostics::Cannot_access_ambient_const_enums_when_0_is_enabled,
                  {getIsolatedModulesLikeFlagName()});
    }
}

Type* Checker::checkExpressionWorker(Node* node, std::uint32_t checkMode, bool forceTuple)
{
    switch (node->kind) {
        case Kind::Identifier: return checkIdentifier(node, checkMode);
        case Kind::PrivateIdentifier: return checkPrivateIdentifierExpression(node);
        case Kind::ThisKeyword: return checkThisExpression(node);
        case Kind::SuperKeyword: return checkSuperExpression(node);
        case Kind::NullKeyword: return nullWideningType;
        case Kind::NoSubstitutionTemplateLiteral:
        case Kind::StringLiteral: return getFreshTypeOfLiteralType(getStringLiteralType(node->text));
        case Kind::NumericLiteral:
            checkGrammarNumericLiteral(node);
            return getFreshTypeOfLiteralType(getNumberLiteralType(stringToNumber(str(node->text))));
        case Kind::BigIntLiteral: {
            checkGrammarBigIntLiteral(node);
            std::string_view digits = str(node->text);
            if (!digits.empty() && digits.back() == 'n')
                digits.remove_suffix(1);
            return getFreshTypeOfLiteralType(getBigIntLiteralType(intern(digits)));
        }
        case Kind::TrueKeyword: return trueType;
        case Kind::FalseKeyword: return falseType;
        case Kind::TemplateExpression: return checkTemplateExpression(node);
        case Kind::RegularExpressionLiteral: {
            NodeLinks& links = getNodeLinks(node);
            if (!(links.flags & NodeCheckFlags::TypeChecked)) {
                links.flags |= NodeCheckFlags::TypeChecked;
                addLazyDiagnostic([this, node] { checkGrammarRegularExpressionLiteral(node); });
            }
            return globalRegExpType;
        }
        case Kind::ArrayLiteralExpression: return checkArrayLiteral(node, checkMode, forceTuple);
        case Kind::ObjectLiteralExpression: return checkObjectLiteral(node, checkMode);
        case Kind::PropertyAccessExpression: return checkPropertyAccessExpression(node, checkMode);
        case Kind::QualifiedName: {
            Node* left = node->expression;
            Type* leftType = isPartOfTypeQuery(node) && isThisIdentifier(left)
                                 ? checkNonNullType(checkThisExpression(left), left)
                                 : checkNonNullExpression(left);
            return checkPropertyAccessExpressionOrQualifiedName(node, left, leftType, node->name, checkMode);
        }
        case Kind::ElementAccessExpression: return checkIndexedAccess(node, checkMode);
        case Kind::CallExpression:
            if (isImportCall(node))
                return checkImportCallExpression(node);
            return checkCallExpression(node, checkMode);
        case Kind::NewExpression: return checkCallExpression(node, checkMode);
        case Kind::TaggedTemplateExpression: return checkTaggedTemplateExpression(node);
        case Kind::ParenthesizedExpression: return checkExpression(node->expression, checkMode);
        case Kind::ClassExpression: return checkClassExpression(node);
        case Kind::FunctionExpression:
        case Kind::ArrowFunction: return checkFunctionExpressionOrObjectLiteralMethod(node, checkMode);
        case Kind::TypeOfExpression:
            checkExpression(node->expression);
            if (!typeofResultType) {
                TypeVec types;
                for (const char* name :
                     {"string", "number", "bigint", "boolean", "symbol", "undefined", "object", "function"})
                    types.push_back(getStringLiteralType(name));
                typeofResultType = getUnionType(types);
            }
            return typeofResultType;
        case Kind::TypeAssertionExpression:
        case Kind::AsExpression: return checkAssertion(node, checkMode);
        case Kind::NonNullExpression: {
            Type* leftType = checkExpression(node->expression);
            if (!(node->flags & NodeFlags::OptionalChain))
                return getNonNullableType(leftType);
            Type* nonOptionalType = getOptionalExpressionType(leftType, node->expression);
            return propagateOptionalTypeMarker(getNonNullableType(nonOptionalType), node, nonOptionalType != leftType);
        }
        case Kind::ExpressionWithTypeArguments: return checkExpressionWithTypeArguments(node);
        case Kind::SatisfiesExpression:
            checkSourceElement(node->type);
            return checkSatisfiesExpressionWorker(node->expression, node->type, 0);
        case Kind::MetaProperty: return checkMetaProperty(node);
        case Kind::DeleteExpression: return checkDeleteExpression(node);
        case Kind::VoidExpression: checkNodeDeferred(node); return undefinedWideningType;
        case Kind::AwaitExpression: return checkAwaitExpression(node);
        case Kind::PrefixUnaryExpression: return checkPrefixUnaryExpression(node);
        case Kind::PostfixUnaryExpression: return checkPostfixUnaryExpression(node);
        case Kind::BinaryExpression: return checkBinaryExpression(node, checkMode);
        case Kind::ConditionalExpression: return checkConditionalExpression(node, checkMode);
        case Kind::SpreadElement:
            return checkIteratedTypeOrElementType(IterationUse::Spread, checkExpression(node->expression, checkMode),
                                                  undefinedType, node->expression);
        case Kind::OmittedExpression: return undefinedWideningType;
        case Kind::YieldExpression: return checkYieldExpression(node);
        case Kind::SyntheticExpression: {
            const NodeLinksExtra& links = getNodeLinks(node).extra();
            return links.isSpread ? getIndexedAccessType(links.type, numberType) : links.type;
        }
        case Kind::JsxExpression: return checkJsxExpression(node, checkMode);
        case Kind::JsxElement: return checkJsxElement(node, checkMode);
        case Kind::JsxSelfClosingElement: return checkJsxSelfClosingElement(node, checkMode);
        case Kind::JsxFragment: return checkJsxFragment(node);
        case Kind::JsxAttributes: return checkJsxAttributes(node, checkMode);
        default: return errorType;
    }
}

Type* Checker::checkExpressionCached(Node* node, std::uint32_t checkMode)
{
    if (checkMode)
        return checkExpression(node, checkMode);
    if (Type* cached = getNodeLinks(node).resolvedType)
        return cached;
    // While a flow is analyzed a variable may have a type that is only true for the moment. A type that is kept must not
    // come from that, so the loops in work are hidden.
    const int saveFlowLoopStart = flowLoopStart;
    auto saveFlowTypeCache = flowTypeCache;
    flowLoopStart = flowLoopCount;
    flowTypeCache = nullptr;
    Type* type = checkExpression(node, checkMode);
    flowTypeCache = saveFlowTypeCache;
    flowLoopStart = saveFlowLoopStart;
    return getNodeLinks(node).resolvedType = type;
}

Type* Checker::checkExpressionWithContextualType(Node* node, Type* contextualType, InferenceContext* inferenceContext,
                                                 std::uint32_t checkMode)
{
    // The attributes of an element with children: the element, as the children are a part of the attributes.
    Node* contextNode = node->kind == Kind::JsxAttributes && node->parent->kind != Kind::JsxSelfClosingElement
                            ? node->parent->parent
                            : node;
    pushContextualType(contextNode, contextualType, false);
    pushInferenceContext(contextNode, inferenceContext);
    Type* type =
        checkExpression(node, checkMode | CheckMode::Contextual | (inferenceContext ? CheckMode::Inferential : 0u));
    // The sites inside this expression are of no use to any other.
    if (inferenceContext)
        inferenceContext->intraExpressionInferenceSites.clear();
    // With a contextual type that asks for a literal, "foo" stays "foo" and does not widen to string.
    Type* regularType = maybeTypeOfKind(type, TypeFlags::Literal) &&
                                isLiteralOfContextualType(type, instantiateContextualType(contextualType, node, 0))
                            ? getRegularTypeOfLiteralType(type)
                            : type;
    popInferenceContext();
    popContextualType();
    return regularType;
}

Type* Checker::checkExpressionForMutableDeclaration(Node* arg, std::uint32_t checkMode, bool forceTuple)
{
    Type* type = checkExpression(arg, checkMode, forceTuple);
    if (isConstContext(arg))
        return getRegularTypeOfLiteralType(type);
    if (isAssertionExpression(skipParentheses(arg)))
        return type;
    return getWidenedLiteralLikeTypeForContextualType(type, instantiateContextualType(getContextualType(arg), arg, 0));
}

Type* Checker::checkDeclarationInitializer(Node* declaration, std::uint32_t checkMode, Type* contextualType)
{
    Node* initializer = getEffectiveInitializer(declaration);
    Type* type = getQuickTypeOfExpression(initializer);
    if (!type)
        type = contextualType ? checkExpressionWithContextualType(initializer, contextualType, nullptr, checkMode)
                              : checkExpressionCached(initializer, checkMode);
    const Node* root =
        declaration->kind == Kind::BindingElement ? walkUpBindingElementsAndPatterns(declaration) : declaration;
    if (root && root->kind == Kind::Parameter && declaration->name) {
        if (declaration->name->kind == Kind::ObjectBindingPattern && (type->objectFlags & ObjectFlags::ObjectLiteral))
            return padObjectLiteralType(type, declaration->name);
        if (declaration->name->kind == Kind::ArrayBindingPattern && isTupleType(type))
            return padTupleType(type, declaration->name);
    }
    return type;
}

Type* Checker::padObjectLiteralType(Type* type, Node* pattern)
{
    std::vector<std::pair<Node*, Atom>> missingElements;
    for (Node* e : pattern->list) {
        if (!e->initializer)
            continue;
        Type* nameType = getLiteralTypeFromPropertyName(*this, e->expression ? e->expression : e->name);
        if (!isTypeUsableAsPropertyName(nameType))
            continue;
        Atom name = getPropertyNameFromType(nameType);
        if (!getPropertyOfType(type, name))
            missingElements.emplace_back(e, name);
    }
    if (missingElements.empty())
        return type;
    SymbolTable* members = createSymbolTable();
    for (Symbol* prop : getPropertiesOfObjectType(type))
        members->set(prop->escapedName, prop);
    for (const auto& missing : missingElements) {
        Symbol* symbol = createSymbol(SymbolFlags::Property | SymbolFlags::Optional, missing.second);
        getSymbolLinks(symbol).type = getTypeFromBindingElement(missing.first, false, false);
        members->set(symbol->escapedName, symbol);
    }
    Type* result = createAnonymousType(type->symbol, members, {}, {}, getIndexInfosOfType(type));
    result->objectFlags = (type->objectFlags & ~std::uint32_t(ObjectFlags::MembersResolved)) |
                          (result->objectFlags & ObjectFlags::MembersResolved);
    return result;
}

Type* Checker::padTupleType(Type* type, Node* pattern)
{
    const TupleType* target = static_cast<TupleType*>(getTargetOfReference(type));
    const std::size_t arity = std::size_t(getTypeReferenceArity(type));
    if ((target->combinedFlags & ElementFlags::Variable) || arity >= pattern->list.size())
        return type;
    TypeVec elementTypes(getTypeArguments(type).begin(), getTypeArguments(type).begin() + std::ptrdiff_t(arity));
    PoolVector<std::uint32_t> elementFlags = target->elementFlags;
    for (std::size_t i = arity; i < pattern->list.size(); ++i) {
        Node* e = pattern->list[i];
        if (i + 1 == pattern->list.size() && e->kind == Kind::BindingElement && e->token)
            continue;
        const bool omitted = e->kind == Kind::OmittedExpression;
        elementTypes.push_back(!omitted && hasDefaultValue(e) ? getTypeFromBindingElement(e, false, false) : anyType);
        elementFlags.push_back(ElementFlags::Optional);
        if (!omitted && !hasDefaultValue(e))
            reportImplicitAny(e, anyType);
    }
    return createTupleType(elementTypes, &elementFlags, target->readonly);
}

Type* Checker::getWidenedLiteralTypeForInitializer(Node* declaration, Type* type)
{
    const bool isReadonly = (getCombinedModifierFlags(declaration) & ModifierFlags::Readonly) &&
                            !isParameterPropertyDeclaration(declaration, declaration->parent);
    return (getCombinedNodeFlags(declaration) & NodeFlags::Constant) || isReadonly ? type : getWidenedLiteralType(type);
}

Type* Checker::widenTypeInferredFromInitializer(Node* declaration, Type* type)
{
    Type* widened = getWidenedLiteralTypeForInitializer(declaration, type);
    // "[]" in a JavaScript file may hold anything, and so may what comes out of one.
    if (isInJSFile(declaration)) {
        const Type* const emptyType = strictNullChecks ? implicitNeverType : undefinedWideningType;
        if (widened == emptyType) {
            reportImplicitAny(declaration, anyType);
            return anyType;
        }
        if (getElementTypeOfArrayType(widened) == emptyType) {
            reportImplicitAny(declaration, anyArrayType);
            return anyArrayType;
        }
    }
    return widened;
}

Type* Checker::getTypeOfExpression(Node* node)
{
    // Types that need no analysis of the flow and are quick to find are not worth keeping.
    if (Type* quickType = getQuickTypeOfExpression(node))
        return quickType;
    if (flowTypeCache) {
        const auto cached = flowTypeCache->find(node);
        if (cached != flowTypeCache->end())
            return cached->second;
    }
    const int startInvocationCount = flowInvocationCount;
    Type* type = checkExpression(node, CheckMode::TypeOnly);
    if (flowInvocationCount != startInvocationCount) {
        if (!flowTypeCache)
            flowTypeCache = std::allocate_shared<PoolHashMap<const Node*, Type*>>(PoolAllocator<PoolHashMap<const Node*, Type*>>());
        (*flowTypeCache)[node] = type;
    }
    return type;
}

Type* Checker::getQuickTypeOfExpression(Node* node)
{
    Node* expr = skipParentheses(node);
    if (expr->kind == Kind::AwaitExpression) {
        Type* type = getQuickTypeOfExpression(expr->expression);
        return type ? getAwaitedType(type) : nullptr;
    }
    // "Symbol()" and "Symbol.for()" have types that depend on where they stand.
    const auto isSymbolOrSymbolForCall = [this](const Node* call) {
        const Node* left = call->expression;
        if (left->kind == Kind::PropertyAccessExpression && str(left->name->text) == "for")
            left = left->expression;
        if (!isIdentifier(left) || str(left->text) != "Symbol")
            return false;
        Symbol* globalESSymbol = getGlobalESSymbolConstructorSymbol(false);
        return globalESSymbol && globalESSymbol == resolveName(left, left->text, SymbolFlags::Value, nullptr, false);
    };
    // The common case of a call of a function with one signature that is not generic: its return type, and the arguments
    // need not be looked at.
    if (expr->kind == Kind::CallExpression && expr->expression->kind != Kind::SuperKeyword &&
        !isRequireCall(expr, true) && !isSymbolOrSymbolForCall(expr) && !isImportCall(expr)) {
        if (isCallChain(expr))
            return checkQuickTypeOfCallChain(expr);
        return getReturnTypeOfSingleNonGenericSignature(checkNonNullExpression(expr->expression), SignatureKind::Call);
    }
    if (expr->kind == Kind::NewExpression)
        return getReturnTypeOfSingleNonGenericSignature(checkNonNullExpression(expr->expression), SignatureKind::Construct);
    if (isAssertionExpression(expr) && !isConstTypeReference(expr->type))
        return getTypeFromTypeNode(expr->type);
    if (isLiteralExpression(node) || node->kind == Kind::TrueKeyword || node->kind == Kind::FalseKeyword)
        return checkExpression(node);
    return nullptr;
}

Type* Checker::getReturnTypeOfSingleNonGenericSignature(Type* funcType, SignatureKind kind)
{
    Signature* signature = getSingleSignature(funcType, kind, /*allowMembers*/ true);
    return signature && !signature->typeParameters ? getReturnTypeOfSignature(signature) : nullptr;
}

Type* Checker::checkQuickTypeOfCallChain(Node* expr)
{
    Type* funcType = checkExpression(expr->expression);
    Type* nonOptionalType = getOptionalExpressionType(funcType, expr->expression);
    Type* returnType = getReturnTypeOfSingleNonGenericSignature(funcType, SignatureKind::Call);
    return returnType ? propagateOptionalTypeMarker(returnType, expr, nonOptionalType != funcType) : nullptr;
}

Type* Checker::getContextFreeTypeOfExpression(Node* node)
{
    if (Type* type = getNodeLinks(node).extra().contextFreeType)
        return type;
    pushContextualType(node, anyType, false);
    Type* type = getNodeLinks(node).writeExtra().contextFreeType = checkExpression(node, CheckMode::SkipContextSensitive);
    popContextualType();
    return type;
}

Type* Checker::getRegularTypeOfExpression(Node* expr)
{
    return getRegularTypeOfLiteralType(getTypeOfExpression(expr));
}

// ------------------------------------------------------------------ names ---

/// "import a = N.b": where a is used as a value, or exported, N is used as one too.
void Checker::markAliasSymbolAsReferenced(Symbol* symbol)
{
    Node* const node = getDeclarationOfAliasSymbol(symbol);
    if (node && isInternalModuleImportEqualsDeclaration(node) && (getSymbolFlags(resolveSymbol(symbol)) & SymbolFlags::Value))
        checkExpressionCached(getFirstIdentifier(node->type));
}

Type* Checker::checkIdentifier(Node* node, std::uint32_t checkMode)
{
    if (isThisInTypeQuery(node))
        return checkThisExpression(node);
    Symbol* symbol = getResolvedSymbol(node);
    if (symbol == unknownSymbol)
        return errorType;

    if (symbol == argumentsSymbol) {
        if (isInPropertyInitializerOrClassStaticBlock(node, true)) {
            error(node,
                  Diagnostics::
                      arguments_cannot_be_referenced_in_property_initializers_or_class_static_initialization_blocks);
            return errorType;
        }
        return getTypeOfSymbol(symbol);
    }
    if ((symbol->flags & SymbolFlags::Alias) && !(symbol->flags & SymbolFlags::Value) && !isInTypeQuery(node) &&
        !isInAmbientContext(node))
        markAliasSymbolAsReferenced(symbol);

    Symbol* localOrExportSymbol = getExportSymbolOfValueSymbolIfExported(symbol);
    Node* declaration = localOrExportSymbol->valueDeclaration;
    Node* const immediateDeclaration = declaration;
    // The implied type of the pattern around the declaration is being worked out, and this name is inside that pattern, as in
    // "const [a, b = a + 1] = [2]": it must not have a say in it.
    if (declaration && declaration->kind == Kind::BindingElement &&
        std::find(contextualBindingPatterns.begin(), contextualBindingPatterns.end(), declaration->parent) !=
            contextualBindingPatterns.end() &&
        isNodeDescendantOf(node, declaration->parent))
        return nonInferrableAnyType;

    Type* type = getNarrowedTypeOfSymbol(localOrExportSymbol, node);
    const AssignmentKind assignmentKind = getAssignmentTargetKind(node);
    if (assignmentKind != AssignmentKind::None) {
        const std::uint32_t flags = localOrExportSymbol->flags;
        if (!(flags & SymbolFlags::Variable) && !(isInJSFile(node) && (flags & SymbolFlags::ValueModule))) {
            const Message& assignmentError =
                flags & SymbolFlags::Enum       ? Diagnostics::Cannot_assign_to_0_because_it_is_an_enum
                : flags & SymbolFlags::Class    ? Diagnostics::Cannot_assign_to_0_because_it_is_a_class
                : flags & SymbolFlags::Module   ? Diagnostics::Cannot_assign_to_0_because_it_is_a_namespace
                : flags & SymbolFlags::Function ? Diagnostics::Cannot_assign_to_0_because_it_is_a_function
                : flags & SymbolFlags::Alias    ? Diagnostics::Cannot_assign_to_0_because_it_is_an_import
                                                : Diagnostics::Cannot_assign_to_0_because_it_is_not_a_variable;
            error(node, assignmentError, {symbolToString(symbol)});
            return errorType;
        }
        if (isReadonlySymbol(localOrExportSymbol)) {
            error(node,
                  flags & SymbolFlags::Variable ? Diagnostics::Cannot_assign_to_0_because_it_is_a_constant
                                                : Diagnostics::Cannot_assign_to_0_because_it_is_a_read_only_property,
                  {symbolToString(symbol)});
            return errorType;
        }
    }

    const bool isAlias = (localOrExportSymbol->flags & SymbolFlags::Alias) != 0;
    // Only variables and parameters that are read are narrowed. Everything else has its declared type.
    if (localOrExportSymbol->flags & SymbolFlags::Variable) {
        if (assignmentKind == AssignmentKind::Definite)
            return isInCompoundLikeAssignment(node) ? getBaseTypeOfLiteralType(type) : type;
    } else if (isAlias) {
        declaration = getDeclarationOfAliasSymbol(symbol);
    } else {
        // "exports" of a CommonJS file is a variable that may be assigned to, but no declaration says so.
        const bool isExports = (localOrExportSymbol->flags & SymbolFlags::ValueModule) && isInJSFile(node) &&
                               localOrExportSymbol == getSourceFileOfNode(node)->node->symbol;
        return isExports && assignmentKind != AssignmentKind::Definite ? getFlowTypeOfReference(node, type) : type;
    }
    if (!declaration)
        return type;

    type = getNarrowableTypeForReference(type, node, checkMode);

    const bool isParameter = getRootDeclaration(declaration)->kind == Kind::Parameter;
    // The innermost function (or module) around the declaration, and around the use.
    Node* declarationContainer = getControlFlowContainer(declaration);
    Node* flowContainer = getControlFlowContainer(node);
    const bool isOuterVariable = flowContainer != declarationContainer;
    const bool isSpreadDestructuringAssignmentTarget = node->parent && node->parent->parent &&
                                                       node->parent->kind == Kind::SpreadAssignment &&
                                                       isDestructuringAssignmentTarget(node->parent->parent);
    const bool isModuleExports = (symbol->flags & SymbolFlags::ModuleExports) != 0;
    const bool typeIsAutomatic = type == autoType || type == autoArrayType;
    const bool isAutomaticTypeInNonNull = typeIsAutomatic && node->parent->kind == Kind::NonNullExpression;
    // A constant, or a variable that is not assigned any more, keeps what is known of it inside a function expression.
    while (
        flowContainer != declarationContainer &&
        (flowContainer->kind == Kind::FunctionExpression || flowContainer->kind == Kind::ArrowFunction ||
         isObjectLiteralOrClassExpressionMethodOrAccessor(flowContainer)) &&
        ((isConstantVariable(localOrExportSymbol) && type != autoArrayType) ||
         (isParameterOrMutableLocalVariable(localOrExportSymbol) && isPastLastAssignment(localOrExportSymbol, node))))
        flowContainer = getControlFlowContainer(flowContainer);

    // Whether the variable has a value is only asked where the whole flow since its declaration is known.
    const bool isNeverInitialized = immediateDeclaration && immediateDeclaration->kind == Kind::VariableDeclaration &&
                                    immediateDeclaration->parent->parent->kind != Kind::ForInStatement &&
                                    immediateDeclaration->parent->parent->kind != Kind::ForOfStatement &&
                                    !immediateDeclaration->initializer && !immediateDeclaration->token &&
                                    isMutableLocalVariableDeclaration(immediateDeclaration) &&
                                    !isSymbolAssignedDefinitely(symbol);
    const bool assumeInitialized =
        isParameter || isAlias || (isOuterVariable && !isNeverInitialized) || isSpreadDestructuringAssignmentTarget ||
        isModuleExports || isSameScopedBindingElement(node, declaration) ||
        (!typeIsAutomatic &&
         (!strictNullChecks || (type->flags & (TypeFlags::AnyOrUnknown | TypeFlags::Void)) || isInTypeQuery(node) ||
          isInAmbientOrTypeNode(node) || node->parent->kind == Kind::ExportSpecifier)) ||
        node->parent->kind == Kind::NonNullExpression ||
        (declaration->kind == Kind::VariableDeclaration && declaration->token) ||
        (declaration->flags & NodeFlags::Ambient);
    Type* initialType = isAutomaticTypeInNonNull ? undefinedType
                        : assumeInitialized
                            ? (isParameter ? removeOptionalityFromDeclaredType(type, declaration) : type)
                        : typeIsAutomatic ? undefinedType
                                          : getOptionalType(type);
    Type* flowType = getFlowTypeOfReference(node, type, initialType, flowContainer);
    if (isAutomaticTypeInNonNull)
        flowType = getNonNullableType(flowType);
    if (!isEvolvingArrayOperationTarget(node) && typeIsAutomatic) {
        // A variable without a type whose type cannot be found from the assignments either.
        if (flowType == autoType || flowType == autoArrayType) {
            if (noImplicitAny) {
                error(
                    getNameOfDeclaration(declaration),
                    Diagnostics::Variable_0_implicitly_has_type_1_in_some_locations_where_its_type_cannot_be_determined,
                    {symbolToString(symbol), typeToString(flowType)});
                error(node, Diagnostics::Variable_0_implicitly_has_an_1_type,
                      {symbolToString(symbol), typeToString(flowType)});
            }
            return flowType == autoType ? anyType : anyArrayType;
        }
    } else if (!assumeInitialized && !containsUndefinedType(type) && containsUndefinedType(flowType)) {
        error(node, Diagnostics::Variable_0_is_used_before_being_assigned, {symbolToString(symbol)});
        // The declared type, so that this error does not cause others.
        return type;
    }
    return assignmentKind != AssignmentKind::None ? getBaseTypeOfLiteralType(flowType) : flowType;
}

bool Checker::isSomeSymbolAssigned(Node* rootDeclaration)
{
    return isSomeSymbolAssignedWorker(rootDeclaration->name);
}

bool Checker::isSomeSymbolAssignedWorker(Node* name)
{
    if (name->kind == Kind::Identifier)
        return isSymbolAssigned(getSymbolOfDeclaration(name->parent));
    for (Node* e : name->list)
        if (e->kind != Kind::OmittedExpression && isSomeSymbolAssignedWorker(e->name))
            return true;
    return false;
}

Type* Checker::getNarrowedTypeOfSymbol(Symbol* symbol, Node* location)
{
    Type* type = getTypeOfSymbol(symbol);
    Node* declaration = symbol->valueDeclaration;
    if (!declaration)
        return type;
    // Constants (or parameters that are not assigned) from one pattern whose source is a union: what is known of one of them
    // tells which member the others came from. The pattern itself is the reference that is narrowed. For instance:
    //   function f({ kind, payload }: Action) { if (kind === "A") payload.toFixed(); }
    if (declaration->kind == Kind::BindingElement && !declaration->initializer && !declaration->token &&
        declaration->parent->list.size() >= 2) {
        Node* pattern = declaration->parent;
        Node* parent = pattern->parent;
        Node* rootDeclaration = getRootDeclaration(parent);
        // In the initializer of the pattern itself its type is not known yet: "const [a, b = a] = [1, a]".
        if (rootDeclaration->initializer && isNodeDescendantOf(location, rootDeclaration->initializer) &&
            getControlFlowContainer(declaration) == getControlFlowContainer(location))
            return type;
        if ((rootDeclaration->kind == Kind::VariableDeclaration &&
             (getCombinedNodeFlags(rootDeclaration) & NodeFlags::Constant)) ||
            rootDeclaration->kind == Kind::Parameter) {
            NodeLinks& links = getNodeLinks(parent);
            if (!(links.flags & NodeCheckFlags::InCheckIdentifier)) {
                links.flags |= NodeCheckFlags::InCheckIdentifier;
                Type* parentType = getTypeForBindingElementParent(parent, CheckMode::Normal);
                Type* parentTypeConstraint =
                    parentType ? mapType(parentType, [this](Type* t) { return getBaseConstraintOrType(t); }) : nullptr;
                links.flags &= ~std::uint32_t(NodeCheckFlags::InCheckIdentifier);
                if (parentTypeConstraint && (parentTypeConstraint->flags & TypeFlags::Union) &&
                    !(rootDeclaration->kind == Kind::Parameter && isSomeSymbolAssigned(rootDeclaration))) {
                    Type* narrowedType = getFlowTypeOfReference(pattern, parentTypeConstraint, parentTypeConstraint,
                                                                nullptr, location->flowNode);
                    if (narrowedType->flags & TypeFlags::Never)
                        return neverType;
                    // The pattern is checked against its source elsewhere; a narrowed tuple may be shorter than the pattern.
                    return getBindingElementTypeFromParentType(declaration, narrowedType, true);
                }
            }
        }
    }
    // The same for the parameters of a function whose context is one rest parameter with a union of tuples:
    //   const f: (...args: ["A", number] | ["B", string]) => void = (kind, payload) => { ... }
    if (declaration->kind == Kind::Parameter && !declaration->type && !declaration->initializer &&
        !declaration->token) {
        Node* func = declaration->parent;
        if (func->list.size() >= 2 && isContextSensitiveFunctionOrObjectLiteralMethod(func)) {
            Signature* contextualSignature = getContextualSignature(func);
            if (contextualSignature && contextualSignature->parameters.size() == 1 &&
                (contextualSignature->flags & SignatureFlags::HasRestParameter)) {
                InferenceContext* inferenceContext = getInferenceContext(func);
                Type* restType = getReducedApparentType(
                    instantiateType(getTypeOfSymbol(contextualSignature->parameters[0]),
                                    inferenceContext ? inferenceContext->nonFixingMapper : nullptr));
                if ((restType->flags & TypeFlags::Union) &&
                    everyType(restType, [this](Type* t) { return isTupleType(t); }) &&
                    std::none_of(func->list.begin(), func->list.end(),
                                 [this](Node* p) { return isSomeSymbolAssigned(p); })) {
                    Type* narrowedType = getFlowTypeOfReference(func, restType, restType, nullptr, location->flowNode);
                    const std::ptrdiff_t index = std::find(func->list.begin(), func->list.end(), declaration) -
                                                 func->list.begin() - (getThisParameter(func) ? 1 : 0);
                    return getIndexedAccessType(narrowedType, getNumberLiteralType(double(index)));
                }
            }
        }
    }
    return type;
}

bool Checker::parameterInitializerContainsUndefined(Node* declaration)
{
    NodeLinks& links = getNodeLinks(declaration);
    if (!(links.flags & NodeCheckFlags::InitializerIsUndefinedComputed)) {
        if (!pushTypeResolution(declaration, TypeSystemPropertyName::ParameterInitializerContainsUndefined)) {
            reportCircularityError(declaration->symbol);
            return true;
        }
        const bool containsUndefined =
            hasTypeFacts(checkDeclarationInitializer(declaration, CheckMode::Normal), TypeFacts::IsUndefined);
        if (!popTypeResolution()) {
            reportCircularityError(declaration->symbol);
            return true;
        }
        if (!(links.flags & NodeCheckFlags::InitializerIsUndefinedComputed))
            links.flags |= NodeCheckFlags::InitializerIsUndefinedComputed |
                           (containsUndefined ? NodeCheckFlags::InitializerIsUndefined : 0u);
    }
    return (links.flags & NodeCheckFlags::InitializerIsUndefined) != 0;
}

/// Inside the function a parameter with a default value is not undefined, whatever its type says.
Type* Checker::removeOptionalityFromDeclaredType(Type* declaredType, Node* declaration)
{
    const bool removeUndefined = strictNullChecks && declaration->kind == Kind::Parameter && declaration->initializer &&
                                 hasTypeFacts(declaredType, TypeFacts::IsUndefined) &&
                                 !parameterInitializerContainsUndefined(declaration);
    return removeUndefined ? getTypeWithFacts(declaredType, TypeFacts::NEUndefined) : declaredType;
}

// ------------------------------------------------------------------ this and super ---

bool Checker::classExtendsNull(Node* classDecl)
{
    InterfaceType* classInstanceType = getDeclaredTypeOfClassOrInterface(getSymbolOfDeclaration(classDecl));
    return getBaseConstructorTypeOfClass(classInstanceType) == nullWideningType;
}

void Checker::checkThisBeforeSuper(Node* node, Node* container, const Message& diagnosticMessage)
{
    // Nothing to call for a class that extends nothing, or null.
    Node* containingClassDecl = container->parent;
    if (getClassExtendsHeritageElement(containingClassDecl) && !classExtendsNull(containingClassDecl) &&
        node->flowNode && !isPostSuperFlowNode(node->flowNode, false))
        error(node, diagnosticMessage);
}

Type* Checker::checkThisExpression(Node* node)
{
    // The first arrow function is stopped at, to see whether it captures "this".
    Node* container = getThisContainer(node, true, true);
    bool capturedByArrowFunction = false;
    bool thisInComputedPropertyName = false;

    if (container->kind == Kind::Constructor)
        checkThisBeforeSuper(
            node, container,
            Diagnostics::super_must_be_called_before_accessing_this_in_the_constructor_of_a_derived_class);

    for (;;) {
        // Past arrow functions to what "this" really belongs to.
        if (container->kind == Kind::ArrowFunction) {
            container = getThisContainer(container, false, !thisInComputedPropertyName);
            capturedByArrowFunction = true;
        }
        if (container->kind == Kind::ComputedPropertyName) {
            container = getThisContainer(container, !capturedByArrowFunction, false);
            thisInComputedPropertyName = true;
            continue;
        }
        break;
    }

    if (legacyDecorators && container->kind == Kind::PropertyDeclaration && hasStaticModifier(container) &&
        container->initializer && container->initializer->pos <= node->pos &&
        node->pos <= container->initializer->end && hasDecorators(container->parent))
        error(node, Diagnostics::Cannot_use_this_in_a_static_property_initializer_of_a_decorated_class);
    if (thisInComputedPropertyName)
        error(node, Diagnostics::this_cannot_be_referenced_in_a_computed_property_name);
    else if (container->kind == Kind::ModuleDeclaration)
        error(node, Diagnostics::this_cannot_be_referenced_in_a_module_or_namespace_body);
    else if (container->kind == Kind::EnumDeclaration)
        error(node, Diagnostics::this_cannot_be_referenced_in_current_location);

    Type* type = tryGetThisTypeAt(node, true, container);
    if (noImplicitThis) {
        Type* globalThis = getTypeOfSymbol(globalThisSymbol);
        if (type == globalThis && capturedByArrowFunction) {
            error(node, Diagnostics::The_containing_arrow_function_captures_the_global_value_of_this);
        } else if (!type) {
            Diagnostic* diag =
                error(node, Diagnostics::this_implicitly_has_type_any_because_it_does_not_have_a_type_annotation);
            if (container->kind != Kind::SourceFile) {
                Type* outsideThis = tryGetThisTypeAt(container);
                if (outsideThis && outsideThis != globalThis)
                    addRelatedInfo(diag,
                                   createDiagnosticForNode(
                                       container, Diagnostics::An_outer_value_of_this_is_shadowed_by_this_container));
            }
        }
    }
    return type ? type : anyType;
}

Type* Checker::tryGetThisTypeAt(Node* node, bool includeGlobalThis, Node* container)
{
    if (!container)
        container = getThisContainer(node, false, false);
    // In the initializer of a parameter "this" is the one of the class around, unless the function says what its own is.
    if (isFunctionLike(container) &&
        (!isInParameterInitializerBeforeContainingFunction(node) || getThisParameter(container))) {
        Type* thisType = getThisTypeOfSignature(getSignatureFromDeclaration(container));
        if (!thisType)
            if (Signature* fullSignature = getSignatureOfTypeTag(container))
                thisType = getThisTypeOfSignature(fullSignature);
        if (!thisType)
            thisType = getContextualThisParameterType(container);
        if (thisType)
            return getFlowTypeOfReference(node, thisType);
    }
    if (isClassLike(container->parent)) {
        Symbol* symbol = getSymbolOfDeclaration(container->parent);
        Type* type =
            isStatic(container) ? getTypeOfSymbol(symbol) : getDeclaredTypeOfClassOrInterface(symbol)->thisType;
        return getFlowTypeOfReference(node, type);
    }
    if (container->kind == Kind::SourceFile) {
        const SourceFile* file = getSourceFileOfNode(container);
        // (Since TypeScript 7 "this" of a CommonJS file is not its "exports".)
        if (file->externalModuleIndicator)
            return undefinedType;
        if (includeGlobalThis)
            return getTypeOfSymbol(globalThisSymbol);
    }
    return nullptr;
}

Type* Checker::checkSuperExpression(Node* node)
{
    const bool isCallExpression = node->parent->kind == Kind::CallExpression && node->parent->expression == node;
    Node* immediateContainer = getSuperContainer(node, true);
    Node* container = immediateContainer;
    // "super.x" may stand in arrow functions inside a method; "super()" may not.
    if (!isCallExpression)
        while (container && container->kind == Kind::ArrowFunction)
            container = getSuperContainer(container, true);

    const auto isLegalUsageOfSuperExpression = [isCallExpression](const Node* where) {
        if (isCallExpression)
            return where->kind == Kind::Constructor;
        if (!isClassLike(where->parent) && !(where->parent && where->parent->kind == Kind::ObjectLiteralExpression))
            return false;
        switch (where->kind) {
            case Kind::MethodDeclaration:
            case Kind::MethodSignature:
            case Kind::GetAccessor:
            case Kind::SetAccessor:
            case Kind::PropertyDeclaration: return true;
            case Kind::ClassStaticBlockDeclaration: return isStatic(where);
            case Kind::PropertySignature:
            case Kind::Constructor: return !isStatic(where);
            default: return false;
        }
    };
    if (!container || !isLegalUsageOfSuperExpression(container)) {
        // class B { [super.foo()]() {} }
        const Node* current = node;
        while (current && current != container && current->kind != Kind::ComputedPropertyName)
            current = current->parent;
        if (current && current != container)
            error(node, Diagnostics::super_cannot_be_referenced_in_a_computed_property_name);
        else if (isCallExpression)
            error(node,
                  Diagnostics::
                      Super_calls_are_not_permitted_outside_constructors_or_in_nested_functions_inside_constructors);
        else if (!container || !container->parent ||
                 !(isClassLike(container->parent) || container->parent->kind == Kind::ObjectLiteralExpression))
            error(
                node,
                Diagnostics::super_can_only_be_referenced_in_members_of_derived_classes_or_object_literal_expressions);
        else
            error(
                node,
                Diagnostics::
                    super_property_access_is_permitted_only_in_a_constructor_member_function_or_member_accessor_of_a_derived_class);
        return errorType;
    }

    if (!isCallExpression && immediateContainer->kind == Kind::Constructor)
        checkThisBeforeSuper(
            node, container,
            Diagnostics::
                super_must_be_called_before_accessing_a_property_of_super_in_the_constructor_of_a_derived_class);

    const bool superIsStatic = isStatic(container) || isCallExpression;
    getNodeLinks(node).flags |= superIsStatic ? NodeCheckFlags::SuperStatic : NodeCheckFlags::SuperInstance;

    // The prototype of an object literal is not known.
    if (container->parent->kind == Kind::ObjectLiteralExpression)
        return anyType;

    Node* classLikeDeclaration = container->parent;
    if (!getClassExtendsHeritageElement(classLikeDeclaration)) {
        error(node, Diagnostics::super_can_only_be_referenced_in_a_derived_class);
        return errorType;
    }
    if (classExtendsNull(classLikeDeclaration))
        return isCallExpression ? errorType : nullWideningType;

    InterfaceType* classType = getDeclaredTypeOfClassOrInterface(getSymbolOfDeclaration(classLikeDeclaration));
    const TypeVec& baseTypes = getBaseTypes(classType);
    if (baseTypes.empty())
        return errorType;
    Type* baseClassType = baseTypes[0];

    if (container->kind == Kind::Constructor)
        for (const Node* n = node; n && !isFunctionLikeDeclaration(n); n = n->parent)
            if (n->kind == Kind::Parameter && n->parent == container) {
                error(node, Diagnostics::super_cannot_be_referenced_in_constructor_arguments);
                return errorType;
            }
    return superIsStatic ? getBaseConstructorTypeOfClass(classType)
                         : getTypeWithThisArgument(baseClassType, classType->thisType);
}

// ------------------------------------------------------------------ literals ---

Type* Checker::checkTemplateExpression(Node* node)
{
    PoolVector<Atom> texts{node->expression->text};
    TypeVec types;
    for (Node* span : node->list) {
        Type* type = checkExpression(span->expression);
        if (maybeTypeOfKindConsideringBaseConstraint(*this, type, TypeFlags::ESSymbolLike))
            error(
                span->expression,
                Diagnostics::
                    Implicit_conversion_of_a_symbol_to_a_string_will_fail_at_runtime_Consider_wrapping_this_expression_in_String);
        texts.push_back(span->name->text);
        types.push_back(isTypeAssignableTo(type, templateConstraintType) ? type : stringType);
    }
    if (node->parent->kind != Kind::TaggedTemplateExpression) {
        const EvaluatorResult evaluated = evaluate(node);
        if (evaluated.kind == EvaluatorResult::Kind::String)
            return getFreshTypeOfLiteralType(getStringLiteralType(evaluated.string));
    }
    const Node* outer = node;
    while (outer->parent->kind == Kind::ParenthesizedExpression)
        outer = outer->parent;
    const bool isTemplateLiteralContext =
        outer->parent->kind == Kind::ElementAccessExpression && outer->parent->initializer == outer;
    if (isConstContext(node) || isTemplateLiteralContext)
        return getTemplateLiteralType(texts, types);
    Type* contextualType = getContextualType(node);
    if (someType(contextualType ? contextualType : unknownType,
                 [this](Type* t) { return isTemplateLiteralContextualType(t); }))
        return getTemplateLiteralType(texts, types);
    return stringType;
}

bool Checker::isTemplateLiteralContextualType(Type* type)
{
    if (type->flags & (TypeFlags::StringLiteral | TypeFlags::TemplateLiteral))
        return true;
    if (!(type->flags & TypeFlags::InstantiableNonPrimitive))
        return false;
    Type* constraint = getBaseConstraintOfType(type);
    return maybeTypeOfKind(constraint ? constraint : unknownType, TypeFlags::StringLike);
}

bool Checker::isLiteralOfContextualType(Type* candidateType, Type* contextualType)
{
    if (!contextualType)
        return false;
    if (contextualType->flags & TypeFlags::UnionOrIntersection) {
        const TypeVec& types = static_cast<UnionOrIntersectionType*>(contextualType)->types;
        return std::any_of(types.begin(), types.end(),
                           [&](Type* t) { return isLiteralOfContextualType(candidateType, t); });
    }
    if (contextualType->flags & TypeFlags::InstantiableNonPrimitive) {
        // A type variable limited to a primitive type asks for the literals of that type.
        Type* constraint = getBaseConstraintOfType(contextualType);
        if (!constraint)
            constraint = unknownType;
        return (maybeTypeOfKind(constraint, TypeFlags::String) &&
                maybeTypeOfKind(candidateType, TypeFlags::StringLiteral)) ||
               (maybeTypeOfKind(constraint, TypeFlags::Number) &&
                maybeTypeOfKind(candidateType, TypeFlags::NumberLiteral)) ||
               (maybeTypeOfKind(constraint, TypeFlags::BigInt) &&
                maybeTypeOfKind(candidateType, TypeFlags::BigIntLiteral)) ||
               (maybeTypeOfKind(constraint, TypeFlags::ESSymbol) &&
                maybeTypeOfKind(candidateType, TypeFlags::UniqueESSymbol)) ||
               isLiteralOfContextualType(candidateType, constraint);
    }
    // A literal type asks for all literals of its primitive type.
    const auto both = [&](std::uint32_t contextual, std::uint32_t candidate) {
        return (contextualType->flags & contextual) && maybeTypeOfKind(candidateType, candidate);
    };
    return both(TypeFlags::StringLiteral | TypeFlags::Index | TypeFlags::TemplateLiteral | TypeFlags::StringMapping,
                TypeFlags::StringLiteral) ||
           both(TypeFlags::NumberLiteral, TypeFlags::NumberLiteral) ||
           both(TypeFlags::BigIntLiteral, TypeFlags::BigIntLiteral) ||
           both(TypeFlags::BooleanLiteral, TypeFlags::BooleanLiteral) ||
           both(TypeFlags::UniqueESSymbol, TypeFlags::UniqueESSymbol);
}

Type* Checker::createArrayLiteralType(Type* type)
{
    if (!(type->objectFlags & ObjectFlags::Reference))
        return type;
    Type*& literalType = arrayLiteralTypes[type->id];
    if (!literalType) {
        literalType = cloneTypeReference(*this, static_cast<TypeReference*>(type));
        literalType->objectFlags |= ObjectFlags::ArrayLiteral | ObjectFlags::ContainsObjectOrArrayLiteral;
    }
    return literalType;
}

Type* Checker::checkArrayLiteral(Node* node, std::uint32_t checkMode, bool forceTuple)
{
    TypeVec elementTypes;
    PoolVector<std::uint32_t> elementFlags;
    pushCachedContextualType(node);
    const bool inDestructuringPattern = isAssignmentTarget(node);
    const bool inConstContext = isConstContext(node);
    Type* contextualType = getApparentTypeOfContextualType(node);
    const Node* spread = walkUpParenthesizedExpressions(node->parent);
    const bool isSpreadIntoCallOrNew = spread->is(Kind::SpreadElement) && isCallOrNewExpression(spread->parent);
    const bool inTupleContext =
        isSpreadIntoCallOrNew ||
        (contextualType && someType(contextualType, [this](Type* t) {
             if (isTupleLikeType(*this, t))
                 return true;
             if (!isGenericMappedType(t))
                 return false;
             MappedType* mapped = static_cast<MappedType*>(t);
             return !getNameTypeFromMappedType(mapped) &&
                    getHomomorphicTypeVariable(mapped->target ? static_cast<MappedType*>(mapped->target) : mapped);
         }));

    bool hasOmittedExpression = false;
    for (Node* e : node->list) {
        if (e->kind == Kind::SpreadElement) {
            Type* spreadType = checkExpression(e->expression, checkMode, forceTuple);
            if (isArrayLikeType(*this, spreadType)) {
                elementTypes.push_back(spreadType);
                elementFlags.push_back(ElementFlags::Variadic);
            } else if (inDestructuringPattern) {
                // "[...c] = ["", 0]": here c is assigned to, and need not be iterable; its element type is what matters.
                Type* restElementType = getIndexTypeOfType(spreadType, numberType);
                if (!restElementType)
                    restElementType = getIteratedTypeOrElementType(IterationUse::Destructuring, spreadType,
                                                                   undefinedType, nullptr, false);
                elementTypes.push_back(restElementType ? restElementType : unknownType);
                elementFlags.push_back(ElementFlags::Rest);
            } else {
                elementTypes.push_back(
                    checkIteratedTypeOrElementType(IterationUse::Spread, spreadType, undefinedType, e->expression));
                elementFlags.push_back(ElementFlags::Rest);
            }
        } else if (exactOptionalPropertyTypes && e->kind == Kind::OmittedExpression) {
            hasOmittedExpression = true;
            elementTypes.push_back(undefinedOrMissingType);
            elementFlags.push_back(ElementFlags::Optional);
        } else {
            Type* type = checkExpressionForMutableDeclaration(e, checkMode, forceTuple);
            elementTypes.push_back(addOptionality(type, true, hasOmittedExpression));
            elementFlags.push_back(hasOmittedExpression ? ElementFlags::Optional : ElementFlags::Required);
            if (inTupleContext && (checkMode & CheckMode::Inferential) &&
                !(checkMode & CheckMode::SkipContextSensitive) && isContextSensitive(e))
                addIntraExpressionInferenceSite(getInferenceContext(node), e, type);
        }
    }
    popContextualType();

    if (inDestructuringPattern)
        return createTupleType(elementTypes, &elementFlags);
    if (forceTuple || inConstContext || inTupleContext) {
        const bool readonly =
            inConstContext &&
            !(contextualType && someType(contextualType, [this](Type* t) { return isMutableArrayLikeType(*this, t); }));
        return createArrayLiteralType(createTupleType(elementTypes, &elementFlags, readonly));
    }
    if (elementTypes.empty())
        return createArrayLiteralType(
            createArrayType(strictNullChecks ? implicitNeverType : undefinedWideningType, inConstContext));
    for (std::size_t i = 0; i < elementTypes.size(); ++i)
        if (elementFlags[i] & ElementFlags::Variadic) {
            Type* element = getIndexedAccessTypeOrUndefined(elementTypes[i], numberType);
            elementTypes[i] = element ? element : anyType;
        }
    return createArrayLiteralType(createArrayType(getUnionType(elementTypes, UnionReduction::Subtype), inConstContext));
}

Type* Checker::checkComputedPropertyName(Node* node)
{
    NodeLinks& links = getNodeLinks(node);
    if (!links.resolvedType) {
        links.resolvedType = circularConstraintType;
        const Node* owner = node->parent->parent;
        if ((owner->kind == Kind::TypeLiteral || isClassLike(owner) || owner->kind == Kind::InterfaceDeclaration) &&
            isBinaryWith(node->expression, Kind::InKeyword) && !isAccessor(node->parent))
            return links.resolvedType = errorType;
        links.resolvedType = getRegularTypeOfLiteralType(checkExpression(node->expression));
        if ((links.resolvedType->flags & TypeFlags::Nullable) ||
            (!isTypeAssignableToKind(links.resolvedType,
                                     TypeFlags::StringLike | TypeFlags::NumberLike | TypeFlags::ESSymbolLike) &&
             !isTypeAssignableTo(links.resolvedType, stringNumberSymbolType)))
            error(node, Diagnostics::A_computed_property_name_must_be_of_type_string_number_symbol_or_any);
    }
    return links.resolvedType;
}

Type* Checker::checkPropertyAssignment(Node* node, std::uint32_t checkMode)
{
    // Every computed name is checked, those of the well known symbols too.
    if (node->name->kind == Kind::ComputedPropertyName)
        checkComputedPropertyName(node->name);
    return checkExpressionForMutableDeclaration(node->initializer, checkMode);
}

Type* Checker::checkObjectLiteralMethod(Node* node, std::uint32_t checkMode)
{
    checkGrammarMethod(node);
    if (node->name->kind == Kind::ComputedPropertyName)
        checkComputedPropertyName(node->name);
    return instantiateTypeWithSingleGenericCallSignature(
        node, checkFunctionExpressionOrObjectLiteralMethod(node, checkMode), checkMode);
}

void Checker::checkSpreadPropOverrides(Type* type, const SymbolTable& props, Node* spread)
{
    for (Symbol* right : getPropertiesOfType(type)) {
        if (right->flags & SymbolFlags::Optional)
            continue;
        if (Symbol* left = props.get(right->escapedName)) {
            Diagnostic* diagnostic = error(
                left->valueDeclaration, Diagnostics::_0_is_specified_more_than_once_so_this_usage_will_be_overwritten,
                {symbolName(left)});
            addRelatedInfo(diagnostic,
                           createDiagnosticForNode(spread, Diagnostics::This_spread_always_overwrites_this_property));
        }
    }
}

namespace {

Node* firstNamedDeclaration(const Symbol* symbol)
{
    Node* first = symbol->declarations.empty() ? nullptr : symbol->declarations[0];
    return first && isNamedDeclaration(first) ? first : nullptr;
}

bool isSymbolWithSymbolName(Checker& c, const Symbol* symbol)
{
    if (isKnownSymbolName(symbol->escapedName))
        return true;
    const Node* first = firstNamedDeclaration(symbol);
    return first && first->name->kind == Kind::ComputedPropertyName &&
           c.isTypeAssignableToKind(c.checkComputedPropertyName(first->name), TypeFlags::ESSymbol);
}

bool isSymbolWithNumericName(Checker& c, const Symbol* symbol)
{
    if (isNumericLiteralName(str(symbol->escapedName)))
        return true;
    const Node* first = firstNamedDeclaration(symbol);
    if (!first)
        return false;
    switch (first->name->kind) {
        case Kind::ComputedPropertyName:
            return c.isTypeAssignableToKind(c.checkComputedPropertyName(first->name), TypeFlags::NumberLike);
        case Kind::Identifier:
        case Kind::NumericLiteral:
        case Kind::StringLiteral: return isNumericLiteralName(str(first->name->text));
        default: return false;
    }
}

/// The index signature that computed names of one kind make.
IndexInfo* getObjectLiteralIndexInfo(Checker& c, bool isReadonly, const SymbolVec& properties, Type* keyType)
{
    TypeVec propTypes;
    PoolVector<Node*> components;
    for (Symbol* prop : properties) {
        if (!((keyType == c.stringType && !isSymbolWithSymbolName(c, prop)) ||
              (keyType == c.numberType && isSymbolWithNumericName(c, prop)) ||
              (keyType == c.esSymbolType && isSymbolWithSymbolName(c, prop))))
            continue;
        propTypes.push_back(c.getTypeOfSymbol(prop));
        Node* first = firstNamedDeclaration(prop);
        if (first && first->name->kind == Kind::ComputedPropertyName)
            components.push_back(first);
    }
    Type* unionType = propTypes.empty() ? c.undefinedType : c.getUnionType(propTypes, UnionReduction::Subtype);
    return c.createIndexInfo(keyType, unionType, isReadonly, nullptr, std::move(components));
}

bool isEmptyObjectTypeOrSpreadsIntoEmptyObject(Checker& c, Type* type)
{
    return c.isEmptyObjectType(type) ||
           (type->flags & (TypeFlags::Null | TypeFlags::Undefined | TypeFlags::BooleanLike | TypeFlags::NumberLike |
                           TypeFlags::BigIntLike | TypeFlags::StringLike | TypeFlags::EnumLike |
                           TypeFlags::NonPrimitive | TypeFlags::Index));
}

bool isSpreadableProperty(const Symbol* prop)
{
    for (const Node* d : prop->declarations) {
        if (isPrivateIdentifierClassElementDeclaration(d))
            return false;
        if ((prop->flags & (SymbolFlags::Method | SymbolFlags::GetAccessor | SymbolFlags::SetAccessor)) &&
            isClassLike(d->parent))
            return false;
    }
    return true;
}

/// "cond ? { a: 1 } : {}" spreads as "{ a?: number }", which is one type instead of a union.
Type* tryMergeUnionOfObjectTypeAndEmptyObject(Checker& c, Type* type, bool readonly)
{
    if (!(type->flags & TypeFlags::Union))
        return type;
    Type* firstType = nullptr;
    for (Type* t : static_cast<UnionType*>(type)->types) {
        if (isEmptyObjectTypeOrSpreadsIntoEmptyObject(c, t))
            continue;
        if (firstType)
            return type;
        firstType = t;
    }
    if (!firstType) {
        for (Type* t : static_cast<UnionType*>(type)->types)
            if (c.isEmptyObjectType(t))
                return t;
        return c.emptyObjectType;
    }
    SymbolTable* members = c.createSymbolTable();
    for (Symbol* prop : c.getPropertiesOfType(firstType)) {
        if ((c.getDeclarationModifierFlagsFromSymbol(prop) & (ModifierFlags::Private | ModifierFlags::Protected)) ||
            !isSpreadableProperty(prop))
            continue;
        const bool isSetonlyAccessor =
            (prop->flags & SymbolFlags::SetAccessor) && !(prop->flags & SymbolFlags::GetAccessor);
        Symbol* result = c.createSymbol(SymbolFlags::Property | SymbolFlags::Optional, prop->escapedName,
                                        (prop->checkFlags & CheckFlags::Late) | (readonly ? CheckFlags::Readonly : 0u));
        SymbolLinks& links = c.getSymbolLinks(result);
        links.type = isSetonlyAccessor ? c.undefinedType : c.addOptionality(c.getTypeOfSymbol(prop), true);
        result->declarations = prop->declarations;
        links.setNameType(c.getSymbolLinks(prop).property.read().nameType);
        links.property.write().syntheticOrigin = prop;
        members->set(prop->escapedName, result);
    }
    Type* spread = c.createAnonymousType(firstType->symbol, members, {}, {}, c.getIndexInfosOfType(firstType));
    spread->objectFlags |= ObjectFlags::ObjectLiteral | ObjectFlags::ContainsObjectOrArrayLiteral;
    return spread;
}

}  // namespace

Type* Checker::checkObjectLiteral(Node* node, std::uint32_t checkMode)
{
    const bool inDestructuringPattern = isAssignmentTarget(node);
    checkGrammarObjectLiteralExpression(node, inDestructuringPattern);

    SymbolTable allPropertiesTable;
    SymbolTable* propertiesTable = createSymbolTable();
    SymbolVec propertiesArray;
    Type* spread = emptyObjectType;

    pushCachedContextualType(node);
    Type* contextualType = getApparentTypeOfContextualType(node);
    const Node* contextualPattern = contextualType && (contextualType->flags & TypeFlags::Object)
                                        ? static_cast<ObjectType*>(contextualType)->extra.read().pattern
                                        : nullptr;
    const bool contextualTypeHasPattern =
        contextualPattern && (contextualPattern->kind == Kind::ObjectBindingPattern ||
                              contextualPattern->kind == Kind::ObjectLiteralExpression);
    const bool inConstContext = isConstContext(node);
    const std::uint32_t checkFlags = inConstContext ? CheckFlags::Readonly : 0u;
    const bool isJSObjectLiteral = !contextualType && isInJSFile(node) && !isInJsonFile(node);
    std::uint32_t objectFlags = ObjectFlags::FreshLiteral;
    bool patternWithComputedProperties = false;
    bool hasComputedStringProperty = false, hasComputedNumberProperty = false, hasComputedSymbolProperty = false;

    // A spread may end the work early. The computed names are checked before, as nothing else would check them then.
    for (Node* elem : node->list)
        if (elem->name && elem->name->kind == Kind::ComputedPropertyName)
            checkComputedPropertyName(elem->name);

    const auto createObjectLiteralType = [&]() -> Type* {
        IndexInfoVec indexInfos;
        if (hasComputedStringProperty)
            indexInfos.push_back(getObjectLiteralIndexInfo(*this, inConstContext, propertiesArray, stringType));
        if (hasComputedNumberProperty)
            indexInfos.push_back(getObjectLiteralIndexInfo(*this, inConstContext, propertiesArray, numberType));
        if (hasComputedSymbolProperty)
            indexInfos.push_back(getObjectLiteralIndexInfo(*this, inConstContext, propertiesArray, esSymbolType));
        ObjectType* result = createAnonymousType(node->symbol, propertiesTable, {}, {}, std::move(indexInfos));
        result->objectFlags |= objectFlags | ObjectFlags::ObjectLiteral | ObjectFlags::ContainsObjectOrArrayLiteral;
        if (isJSObjectLiteral)
            result->objectFlags |= ObjectFlags::JSLiteral;
        if (patternWithComputedProperties)
            result->objectFlags |= ObjectFlags::ObjectLiteralPatternWithComputedProperties;
        if (inDestructuringPattern)
            result->extra.write().pattern = node;
        return result;
    };

    for (Node* memberDecl : node->list) {
        if (memberDecl->kind == Kind::SpreadAssignment) {
            if (!propertiesArray.empty()) {
                spread = getSpreadType(spread, createObjectLiteralType(), node->symbol, objectFlags, inConstContext);
                propertiesArray.clear();
                propertiesTable = createSymbolTable();
                hasComputedStringProperty = hasComputedNumberProperty = hasComputedSymbolProperty = false;
            }
            Type* type = getReducedType(checkExpression(memberDecl->expression, checkMode & CheckMode::Inferential));
            if (isValidSpreadType(type)) {
                Type* mergedType = tryMergeUnionOfObjectTypeAndEmptyObject(*this, type, inConstContext);
                if (strictNullChecks)
                    checkSpreadPropOverrides(mergedType, allPropertiesTable, memberDecl);
                if (isErrorType(*this, spread))
                    continue;
                spread = getSpreadType(spread, mergedType, node->symbol, objectFlags, inConstContext);
            } else {
                error(memberDecl, Diagnostics::Spread_types_may_only_be_created_from_object_types);
                spread = errorType;
            }
            continue;
        }

        Symbol* member = getSymbolOfDeclaration(memberDecl);
        Type* computedNameType = memberDecl->name && memberDecl->name->kind == Kind::ComputedPropertyName
                                     ? checkComputedPropertyName(memberDecl->name)
                                     : nullptr;
        if (memberDecl->kind == Kind::PropertyAssignment || memberDecl->kind == Kind::ShorthandPropertyAssignment ||
            isObjectLiteralMethod(memberDecl)) {
            // "{ a = 100 }" outside of a pattern is an error of its own; that there may be no "a" is not worth another.
            Type* type = memberDecl->kind == Kind::PropertyAssignment ? checkPropertyAssignment(memberDecl, checkMode)
                         : memberDecl->kind == Kind::ShorthandPropertyAssignment
                             ? checkExpressionForMutableDeclaration(!inDestructuringPattern && memberDecl->initializer
                                                                        ? memberDecl->initializer
                                                                        : memberDecl->name,
                                                                    checkMode)
                             : checkObjectLiteralMethod(memberDecl, checkMode);
            if (memberDecl->type && memberDecl->kind != Kind::MethodDeclaration && !inDestructuringPattern) {
                // "@type" of a comment
                Type* declaredType = getTypeFromTypeNode(memberDecl->type);
                checkTypeAssignableToAndOptionallyElaborate(
                    type, declaredType, memberDecl,
                    memberDecl->kind == Kind::PropertyAssignment ? memberDecl->initializer : static_cast<Node*>(nullptr));
                type = declaredType;
            }
            objectFlags |= type->objectFlags & ObjectFlags::PropagatingFlags;
            Type* nameType =
                computedNameType && isTypeUsableAsPropertyName(computedNameType) ? computedNameType : nullptr;
            Symbol* prop = nameType
                               ? createSymbol(SymbolFlags::Property | member->flags, getPropertyNameFromType(nameType),
                                              checkFlags | CheckFlags::Late)
                               : createSymbol(SymbolFlags::Property | member->flags, member->escapedName, checkFlags);
            SymbolLinks& propLinks = getSymbolLinks(prop);
            propLinks.setNameType(nameType);

            if (inDestructuringPattern && hasDefaultValue(memberDecl)) {
                // With a default value the source need not have the property.
                prop->flags |= SymbolFlags::Optional;
            } else if (contextualTypeHasPattern &&
                       !(contextualType->objectFlags & ObjectFlags::ObjectLiteralPatternWithComputedProperties)) {
                // The same when the context is the implied type of a pattern.
                if (Symbol* impliedProp = getPropertyOfType(contextualType, member->escapedName))
                    prop->flags |= impliedProp->flags & SymbolFlags::Optional;
                else if (!getIndexInfoOfType(contextualType, stringType))
                    error(memberDecl->name,
                          Diagnostics::Object_literal_may_only_specify_known_properties_and_0_does_not_exist_in_type_1,
                          {symbolToString(member), typeToString(contextualType)});
            }

            prop->declarations = member->declarations;
            prop->parent = member->parent;
            if (member->valueDeclaration)
                prop->valueDeclaration = member->valueDeclaration;
            propLinks.type = type;
            propLinks.target = member;
            member = prop;
            if (strictNullChecks)
                allPropertiesTable.set(prop->escapedName, prop);

            if (contextualType && (checkMode & CheckMode::Inferential) &&
                !(checkMode & CheckMode::SkipContextSensitive) &&
                (memberDecl->kind == Kind::PropertyAssignment || memberDecl->kind == Kind::MethodDeclaration) &&
                isContextSensitive(memberDecl))
                addIntraExpressionInferenceSite(
                    getInferenceContext(node),
                    memberDecl->kind == Kind::PropertyAssignment ? memberDecl->initializer : memberDecl, type);
        } else {
            // A getter or a setter is checked as a function, later.
            checkNodeDeferred(memberDecl);
        }

        if (computedNameType && !isTypeUsableAsPropertyName(computedNameType)) {
            if (isTypeAssignableTo(computedNameType, stringNumberSymbolType)) {
                if (isTypeAssignableTo(computedNameType, numberType))
                    hasComputedNumberProperty = true;
                else if (isTypeAssignableTo(computedNameType, esSymbolType))
                    hasComputedSymbolProperty = true;
                else
                    hasComputedStringProperty = true;
                if (inDestructuringPattern)
                    patternWithComputedProperties = true;
            }
        } else {
            propertiesTable->set(member->escapedName, member);
        }
        propertiesArray.push_back(member);
    }
    popContextualType();

    if (isErrorType(*this, spread))
        return errorType;
    if (spread != emptyObjectType) {
        if (!propertiesArray.empty()) {
            spread = getSpreadType(spread, createObjectLiteralType(), node->symbol, objectFlags, inConstContext);
            propertiesArray.clear();
            propertiesTable = createSymbolTable();
            hasComputedStringProperty = hasComputedNumberProperty = hasComputedSymbolProperty = false;
        }
        // The shared empty type that the spread started from becomes one of this literal's own.
        return mapType(spread, [&](Type* t) { return t == emptyObjectType ? createObjectLiteralType() : t; });
    }
    // What a JavaScript file adds to "const x = {}" by assignments: the binder put it on the symbol of the literal. The types
    // of these may depend on "x", so the type must not need widening, which would ask for them.
    if (isJSObjectLiteral && node->symbol->exports && !node->symbol->exports->empty()) {
        for (const auto& entry : *node->symbol->exports)
            if (entry.first != InternalSymbolName::Assignment)
                propertiesTable->set(entry.first, entry.second);
        ObjectType* result = createAnonymousType(node->symbol, propertiesTable, {}, {}, {});
        result->objectFlags |= ObjectFlags::JSLiteral;
        return result;
    }
    return createObjectLiteralType();
}

// ------------------------------------------------------------------ operators with one operand ---

bool Checker::checkArithmeticOperandType(Node* operand, Type* type, const Message& diagnostic, bool isAwaitValid)
{
    if (isTypeAssignableTo(type, numberOrBigIntType))
        return true;
    Type* awaitedType = isAwaitValid ? getAwaitedTypeOfPromise(*this, type) : nullptr;
    errorAndMaybeSuggestAwait(operand, awaitedType && isTypeAssignableTo(awaitedType, numberOrBigIntType), diagnostic);
    return false;
}

bool Checker::checkReferenceExpression(Node* expr, const Message& invalidReferenceMessage,
                                       const Message& invalidOptionalChainMessage)
{
    const Node* node = skipOuterExpressions(expr, OuterExpressionKinds::Assertions | OuterExpressionKinds::Parentheses);
    if (node->kind != Kind::Identifier && !isAccessExpression(node)) {
        error(expr, invalidReferenceMessage);
        return false;
    }
    if (node->flags & NodeFlags::OptionalChain) {
        error(expr, invalidOptionalChainMessage);
        return false;
    }
    return true;
}

namespace {

Type* getUnaryResultType(Checker& c, Type* operandType)
{
    if (c.maybeTypeOfKind(operandType, TypeFlags::BigIntLike))
        return c.isTypeAssignableToKind(operandType, TypeFlags::AnyOrUnknown) ||
                       c.maybeTypeOfKind(operandType, TypeFlags::NumberLike)
                   ? c.numberOrBigIntType
                   : c.bigintType;
    return c.numberType;
}

}  // namespace

Type* Checker::checkPrefixUnaryExpression(Node* node)
{
    Node* operand = node->expression;
    Type* operandType = checkExpression(operand);
    if (operandType == silentNeverType)
        return silentNeverType;
    if (operand->kind == Kind::NumericLiteral && (node->op == Kind::MinusToken || node->op == Kind::PlusToken)) {
        const double value = stringToNumber(str(operand->text));
        return getFreshTypeOfLiteralType(getNumberLiteralType(node->op == Kind::MinusToken ? -value : value));
    }
    if (operand->kind == Kind::BigIntLiteral && node->op == Kind::MinusToken) {
        std::string digits(str(operand->text));
        if (!digits.empty() && digits.back() == 'n')
            digits.pop_back();
        return getFreshTypeOfLiteralType(getBigIntLiteralType(intern(digits == "0" ? digits : "-" + digits)));
    }
    switch (node->op) {
        case Kind::PlusToken:
        case Kind::MinusToken:
        case Kind::TildeToken:
            checkNonNullType(operandType, operand);
            if (maybeTypeOfKindConsideringBaseConstraint(*this, operandType, TypeFlags::ESSymbolLike))
                error(operand, Diagnostics::The_0_operator_cannot_be_applied_to_type_symbol, {tokenToString(node->op)});
            if (node->op == Kind::PlusToken) {
                if (maybeTypeOfKindConsideringBaseConstraint(*this, operandType, TypeFlags::BigIntLike))
                    error(operand, Diagnostics::Operator_0_cannot_be_applied_to_type_1,
                          {tokenToString(node->op), typeToString(getBaseTypeOfLiteralType(operandType))});
                return numberType;
            }
            return getUnaryResultType(*this, operandType);
        case Kind::ExclamationToken: {
            checkTruthinessOfType(operandType, operand);
            const std::uint32_t facts = getTypeFacts(operandType, TypeFacts::Truthy | TypeFacts::Falsy);
            return facts == TypeFacts::Truthy ? falseType : facts == TypeFacts::Falsy ? trueType : booleanType;
        }
        case Kind::PlusPlusToken:
        case Kind::MinusMinusToken: return checkPostfixUnaryExpression(node);
        default: return errorType;
    }
}

/// "x++" and "++x" are checked in the same way.
Type* Checker::checkPostfixUnaryExpression(Node* node)
{
    Node* operand = node->expression;
    Type* operandType = checkExpression(operand);
    if (operandType == silentNeverType)
        return silentNeverType;
    // Whether it can be assigned to is only asked when the rest is right.
    if (checkArithmeticOperandType(
            operand, checkNonNullType(operandType, operand),
            Diagnostics::An_arithmetic_operand_must_be_of_type_any_number_bigint_or_an_enum_type))
        checkReferenceExpression(
            operand,
            Diagnostics::The_operand_of_an_increment_or_decrement_operator_must_be_a_variable_or_a_property_access,
            Diagnostics::The_operand_of_an_increment_or_decrement_operator_may_not_be_an_optional_property_access);
    return getUnaryResultType(*this, operandType);
}

Type* Checker::checkDeleteExpression(Node* node)
{
    checkExpression(node->expression);
    Node* expr = skipParentheses(node->expression);
    if (!isAccessExpression(expr)) {
        error(expr, Diagnostics::The_operand_of_a_delete_operator_must_be_a_property_reference);
        return booleanType;
    }
    if (expr->kind == Kind::PropertyAccessExpression && isPrivateIdentifier(expr->name))
        error(expr, Diagnostics::The_operand_of_a_delete_operator_cannot_be_a_private_identifier);
    Symbol* resolved = getNodeLinks(expr).resolvedSymbol;
    Symbol* symbol = resolved ? getExportSymbolOfValueSymbolIfExported(resolved) : nullptr;
    if (symbol) {
        if (isReadonlySymbol(symbol)) {
            error(expr, Diagnostics::The_operand_of_a_delete_operator_cannot_be_a_read_only_property);
        } else if (strictNullChecks) {
            Type* type = getTypeOfSymbol(symbol);
            const bool isOptional = exactOptionalPropertyTypes ? (symbol->flags & SymbolFlags::Optional) != 0
                                                               : hasTypeFacts(type, TypeFacts::IsUndefined);
            if (!(type->flags & (TypeFlags::AnyOrUnknown | TypeFlags::Never)) && !isOptional)
                error(expr, Diagnostics::The_operand_of_a_delete_operator_must_be_optional);
        }
    }
    return booleanType;
}

Type* Checker::checkAwaitExpression(Node* node)
{
    addLazyDiagnostic([this, node] { checkAwaitGrammar(node); });
    Type* operandType = checkExpression(node->expression);
    return checkAwaitedType(
        operandType, true, node,
        Diagnostics::Type_of_await_operand_must_either_be_a_valid_promise_or_must_not_contain_a_callable_then_member);
}

Type* Checker::checkYieldExpression(Node* node)
{
    addLazyDiagnostic([this, node] {
        if (!(node->flags & NodeFlags::YieldContext))
            grammarErrorOnFirstToken(node, Diagnostics::A_yield_expression_is_only_allowed_in_a_generator_body);
        if (isInParameterInitializerBeforeContainingFunction(node))
            error(node, Diagnostics::yield_expressions_cannot_be_used_in_a_parameter_initializer);
    });
    Node* func = getContainingFunction(node);
    const unsigned functionFlags = func ? getFunctionFlags(func) : 0u;
    if (!(functionFlags & FunctionFlags::Generator)) {
        if (node->expression)
            checkExpression(node->expression);
        return anyType;
    }
    const bool isAsync = (functionFlags & FunctionFlags::Async) != 0;
    const bool delegates = node->token != nullptr;
    if (delegates && isAsync && languageVersion < ScriptTarget::ES2018)
        checkExternalEmitHelpers(node, EmitHelpers::AsyncDelegator | EmitHelpers::AsyncValues);

    // Without a declared return type there is nothing to compare with: the type comes from these very expressions.
    Type* returnType = getReturnTypeFromAnnotation(func);
    if (returnType && (returnType->flags & TypeFlags::Union))
        returnType = filterType(returnType, [&](Type* t) {
            return checkGeneratorInstantiationAssignabilityToReturnType(t, functionFlags, nullptr);
        });
    const IterationTypes* iterationTypes =
        returnType ? getIterationTypesOfGeneratorFunctionReturnType(returnType, isAsync) : nullptr;
    Type* signatureYieldType = iterationTypes && iterationTypes->yieldType ? iterationTypes->yieldType : anyType;
    Type* signatureNextType = iterationTypes && iterationTypes->nextType ? iterationTypes->nextType : anyType;

    Type* yieldExpressionType = node->expression ? checkExpression(node->expression) : undefinedWideningType;
    Node* errorNode = node->expression ? node->expression : node;
    Type* yieldedType = getYieldedTypeOfYieldExpression(node, yieldExpressionType, signatureNextType, isAsync);
    if (returnType && yieldedType)
        checkTypeAssignableToAndOptionallyElaborate(yieldedType, signatureYieldType, errorNode, node->expression);

    if (delegates) {
        Type* type = getIterationTypeOfIterable(
            isAsync ? std::uint32_t(IterationUse::AsyncYieldStar) : std::uint32_t(IterationUse::YieldStar),
            IterationTypeKind::Return, yieldExpressionType, node->expression);
        return type ? type : anyType;
    }
    if (returnType) {
        Type* type = getIterationTypeOfGeneratorFunctionReturnType(IterationTypeKind::Next, returnType, isAsync);
        return type ? type : anyType;
    }
    if (Type* type = getContextualIterationType(IterationTypeKind::Next, func))
        return type;
    addLazyDiagnostic([this, node] {
        if (!noImplicitAny || expressionResultIsUnused(node))
            return;
        Type* contextualType = getContextualType(node);
        if (!contextualType || isTypeAny(contextualType))
            error(
                node,
                Diagnostics::
                    yield_expression_implicitly_results_in_an_any_type_because_its_containing_generator_lacks_a_return_type_annotation);
    });
    return anyType;
}

// ------------------------------------------------------------------ assertions ---

namespace {

bool isValidConstAssertionArgument(Checker& c, const Node* node)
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
            const Kind arg = node->expression->kind;
            return (node->op == Kind::MinusToken && (arg == Kind::NumericLiteral || arg == Kind::BigIntLiteral)) ||
                   (node->op == Kind::PlusToken && arg == Kind::NumericLiteral);
        }
        case Kind::PropertyAccessExpression:
        case Kind::ElementAccessExpression: {
            Node* expr = skipParentheses(node->expression);
            const Symbol* symbol =
                isEntityNameExpression(expr) ? c.resolveEntityName(expr, SymbolFlags::Value, true) : nullptr;
            return symbol && (symbol->flags & SymbolFlags::Enum);
        }
        default: return false;
    }
}

}  // namespace

Type* Checker::checkAssertion(Node* node, std::uint32_t checkMode)
{
    Node* type = node->type;
    if (node->kind == Kind::TypeAssertionExpression) {
        SourceFile* file = getSourceFileOfNode(node);
        const std::string_view name = file->fileName;
        const std::string_view extension = name.size() > 4 ? name.substr(name.size() - 4) : std::string_view();
        if (extension == ".cts" || extension == ".mts")
            grammarErrorOnNode(
                node, Diagnostics::
                          This_syntax_is_reserved_in_files_with_the_mts_or_cts_extension_Use_an_as_expression_instead);
        if (isTrue(options.erasableSyntaxOnly)) {
            // "<T>" without the expression.
            const std::uint32_t close = skipTrivia(file->text, type->end);
            errorAt(file, node->pos, close + 1 - node->pos,
                    Diagnostics::This_syntax_is_not_allowed_when_erasableSyntaxOnly_is_enabled);
        }
    }
    Type* exprType = checkExpression(node->expression, checkMode);
    if (isConstTypeReference(type)) {
        if (!isValidConstAssertionArgument(*this, node->expression))
            error(
                node->expression,
                Diagnostics::
                    A_const_assertion_can_only_be_applied_to_references_to_enum_members_or_string_number_boolean_array_or_object_literals);
        return getRegularTypeOfLiteralType(exprType);
    }
    getNodeLinks(node).writeExtra().assertionExpressionType = exprType;
    checkSourceElement(type);
    checkNodeDeferred(node);
    return getTypeFromTypeNode(type);
}

void Checker::checkAssertionDeferred(Node* node)
{
    // A cast in a JSDoc comment is reported at its type.
    Node* errNode = node->type->flags & NodeFlags::Reparsed ? node->type : node;
    Type* exprType =
        getRegularTypeOfObjectLiteral(getBaseTypeOfLiteralType(getNodeLinks(node).extra().assertionExpressionType));
    Type* targetType = getTypeFromTypeNode(node->type);
    if (isErrorType(*this, targetType))
        return;
    addLazyDiagnostic([this, errNode, exprType, targetType] {
        Type* widenedType = getWidenedType(exprType);
        if (!isTypeComparableTo(targetType, widenedType))
            checkTypeComparableTo(
                exprType, targetType, errNode,
                &Diagnostics::
                    Conversion_of_type_0_to_type_1_may_be_a_mistake_because_neither_type_sufficiently_overlaps_with_the_other_If_this_was_intentional_convert_the_expression_to_unknown_first);
    });
}

Type* Checker::checkSatisfiesExpressionWorker(Node* expression, Node* target, std::uint32_t checkMode)
{
    Type* exprType = checkExpression(expression, checkMode);
    Type* targetType = getTypeFromTypeNode(target);
    if (isErrorType(*this, targetType))
        return targetType;
    Node* errorNode = findAncestor(target->parent, [](Node* n) {
        return n->kind == Kind::SatisfiesExpression || n->kind == Kind::JSDocSatisfiesTag;
    });
    if (errorNode && errorNode->name)
        errorNode = errorNode->name;  // "@satisfies" of a comment
    checkTypeAssignableToAndOptionallyElaborate(exprType, targetType, errorNode, expression,
                                                &Diagnostics::Type_0_does_not_satisfy_the_expected_type_1);
    return exprType;
}

// ------------------------------------------------------------------ meta properties and classes ---

Type* Checker::checkMetaProperty(Node* node)
{
    checkGrammarMetaProperty(node);
    if (node->op == Kind::NewKeyword)
        return checkNewTargetMetaProperty(node);
    if (node->op == Kind::ImportKeyword && str(node->name->text) != "defer")
        return checkImportMetaProperty(node);
    return errorType;
}

Type* Checker::checkNewTargetMetaProperty(Node* node)
{
    Node* container = getNewTargetContainer(node);
    if (!container) {
        error(
            node,
            Diagnostics::
                Meta_property_0_is_only_allowed_in_the_body_of_a_function_declaration_function_expression_or_constructor,
            {"new.target"});
        return errorType;
    }
    return getTypeOfSymbol(
        getSymbolOfDeclaration(container->kind == Kind::Constructor ? container->parent : container));
}

Type* Checker::checkImportMetaProperty(Node* node)
{
    if (moduleKind >= ModuleKind::Node16 && moduleKind <= ModuleKind::NodeNext) {
        if (getSourceFileOfNode(node)->impliedNodeFormat != ModuleFormat::ESM)
            error(node,
                  Diagnostics::
                      The_import_meta_meta_property_is_not_allowed_in_files_which_will_build_into_CommonJS_output);
    } else if (moduleKind < ModuleKind::ES2020 && moduleKind != ModuleKind::System) {
        error(
            node,
            Diagnostics::
                The_import_meta_meta_property_is_only_allowed_when_the_module_option_is_es2020_es2022_esnext_system_node16_node18_node20_or_nodenext);
    }
    return str(node->name->text) == "meta" ? getGlobalImportMetaType() : errorType;
}

Type* Checker::checkClassExpression(Node* node)
{
    checkClassLikeDeclaration(node);
    checkNodeDeferred(node);
    checkClassExpressionExternalHelpers(node);
    return getTypeOfSymbol(getSymbolOfDeclaration(node));
}

void Checker::checkClassExpressionDeferred(Node* node)
{
    for (Node* member : node->list)
        checkSourceElement(member);
    registerForUnusedIdentifiersCheck(node);
}

// ------------------------------------------------------------------ conditions ---

Type* Checker::checkConditionalExpression(Node* node, std::uint32_t checkMode)
{
    Type* type = checkTruthinessExpression(node->expression, checkMode);
    checkTestingKnownTruthyCallableOrAwaitableOrEnumMemberType(node->expression, type, node->initializer);
    Type* type1 = checkExpression(node->initializer, checkMode);
    Type* type2 = checkExpression(node->body, checkMode);
    return getUnionType({type1, type2}, UnionReduction::Subtype);
}

Type* Checker::checkTruthinessExpression(Node* node, std::uint32_t checkMode)
{
    return checkTruthinessOfType(checkExpression(node, checkMode), node);
}

Type* Checker::checkTruthinessOfType(Type* type, Node* node)
{
    if (type->flags & TypeFlags::Void) {
        error(node, Diagnostics::An_expression_of_type_void_cannot_be_tested_for_truthiness);
    } else {
        const unsigned semantics = getSyntacticTruthySemantics(node);
        if (semantics != SemanticsSometimes)
            error(node, semantics == SemanticsAlways ? Diagnostics::This_kind_of_expression_is_always_truthy
                                                     : Diagnostics::This_kind_of_expression_is_always_falsy);
    }
    return type;
}

unsigned Checker::getSyntacticTruthySemantics(Node* node)
{
    node = skipOuterExpressions(node);
    switch (node->kind) {
        case Kind::NumericLiteral:
            // "while (1)" and "if (0)" are written on purpose.
            return str(node->text) == "0" || str(node->text) == "1" ? SemanticsSometimes : SemanticsAlways;
        case Kind::ArrayLiteralExpression:
        case Kind::ArrowFunction:
        case Kind::BigIntLiteral:
        case Kind::ClassExpression:
        case Kind::FunctionExpression:
        case Kind::JsxElement:
        case Kind::JsxSelfClosingElement:
        case Kind::ObjectLiteralExpression:
        case Kind::RegularExpressionLiteral: return SemanticsAlways;
        case Kind::VoidExpression:
        case Kind::NullKeyword: return SemanticsNever;
        case Kind::NoSubstitutionTemplateLiteral:
        case Kind::StringLiteral: return str(node->text).empty() ? SemanticsNever : SemanticsAlways;
        case Kind::ConditionalExpression:
            return getSyntacticTruthySemantics(node->initializer) | getSyntacticTruthySemantics(node->body);
        case Kind::Identifier: return getResolvedSymbol(node) == undefinedSymbol ? SemanticsNever : SemanticsSometimes;
        default: return SemanticsSometimes;
    }
}

/// "Always" is always null or undefined.
unsigned Checker::getSyntacticNullishnessSemantics(Node* node)
{
    node = skipOuterExpressions(node);
    switch (node->kind) {
        case Kind::AwaitExpression:
        case Kind::CallExpression:
        case Kind::TaggedTemplateExpression:
        case Kind::ElementAccessExpression:
        case Kind::MetaProperty:
        case Kind::NewExpression:
        case Kind::PropertyAccessExpression:
        case Kind::YieldExpression:
        case Kind::ThisKeyword: return SemanticsSometimes;
        case Kind::BinaryExpression:
            switch (node->token->kind) {
                case Kind::BarBarToken:
                case Kind::BarBarEqualsToken:
                case Kind::AmpersandAmpersandToken:
                case Kind::AmpersandAmpersandEqualsToken: return SemanticsSometimes;
                case Kind::CommaToken:
                case Kind::EqualsToken: return getSyntacticNullishnessSemantics(node->initializer);
                case Kind::QuestionQuestionToken:
                case Kind::QuestionQuestionEqualsToken: {
                    // The right side counts where the left side can be nullish.
                    const unsigned left = getSyntacticNullishnessSemantics(node->expression);
                    return (left & SemanticsNever) |
                           (left & SemanticsAlways ? getSyntacticNullishnessSemantics(node->initializer) : 0u);
                }
                default: return SemanticsNever;
            }
        case Kind::ConditionalExpression:
            return getSyntacticNullishnessSemantics(node->initializer) | getSyntacticNullishnessSemantics(node->body);
        case Kind::NullKeyword: return SemanticsAlways;
        case Kind::Identifier: return getResolvedSymbol(node) == undefinedSymbol ? SemanticsAlways : SemanticsSometimes;
        default: return SemanticsNever;
    }
}

void Checker::checkNullishCoalesceOperands(Node* node)
{
    Node* left = node->expression;
    Node* right = node->initializer;
    const Message& mixed = Diagnostics::_0_and_1_operations_cannot_be_mixed_without_parentheses;
    if (node->parent->kind == Kind::BinaryExpression) {
        Node* parentLeft = node->parent->expression;
        const Kind op = node->parent->token->kind;
        if (parentLeft->kind == Kind::BinaryExpression && op == Kind::BarBarToken)
            grammarErrorOnNode(parentLeft, mixed, {tokenToString(Kind::QuestionQuestionToken), tokenToString(op)});
    } else if (left->kind == Kind::BinaryExpression) {
        const Kind op = left->token->kind;
        if (op == Kind::BarBarToken || op == Kind::AmpersandAmpersandToken)
            grammarErrorOnNode(left, mixed, {tokenToString(op), tokenToString(Kind::QuestionQuestionToken)});
    } else if (right->kind == Kind::BinaryExpression) {
        const Kind op = right->token->kind;
        if (op == Kind::AmpersandAmpersandToken)
            grammarErrorOnNode(right, mixed, {tokenToString(Kind::QuestionQuestionToken), tokenToString(op)});
    }
    Node* leftTarget = skipOuterExpressions(left);
    const unsigned semantics = getSyntacticNullishnessSemantics(leftTarget);
    if (semantics == SemanticsAlways)
        error(leftTarget, Diagnostics::This_expression_is_always_nullish);
    else if (semantics == SemanticsNever)
        error(leftTarget, Diagnostics::Right_operand_of_is_unreachable_because_the_left_operand_is_never_nullish);
}

/// getSymbolAtLocation, for the names in a condition and in what depends on it.
Symbol* Checker::getSymbolOfTestedName(Node* node)
{
    if (node->kind == Kind::ThisKeyword) {
        Node* container = getThisContainer(node, false, false);
        if (isFunctionLike(container))
            if (Symbol* thisParameter = getSignatureFromDeclaration(container)->thisParameter)
                return thisParameter;
        return isInExpressionContext(node) ? checkExpression(node)->symbol : nullptr;
    }
    Node* parent = node->parent;
    if (isDeclarationNameOrImportPropertyName(node)) {
        Symbol* parentSymbol = getSymbolOfDeclaration(parent);
        return isImportOrExportSpecifier(parent) && parent->expression == node ? getImmediateAliasedSymbol(parentSymbol)
                                                                               : parentSymbol;
    }
    if (parent->kind == Kind::PropertyAccessExpression && parent->name == node) {
        if (!getNodeLinks(parent).resolvedSymbol)
            checkPropertyAccessExpression(parent, CheckMode::Normal);
        return getNodeLinks(parent).resolvedSymbol;
    }
    if (isIdentifier(node) && isExpressionNode(node))
        return resolveEntityName(node, SymbolFlags::Value, true, true);
    return nullptr;
}

bool Checker::isSymbolUsedInBinaryExpressionChain(Node* node, Symbol* testedSymbol)
{
    const std::function<bool(Node*)> visit = [&](Node* child) {
        return (isIdentifier(child) && getSymbolOfTestedName(child) == testedSymbol) || forEachChild(child, visit);
    };
    for (; isBinaryWith(node, Kind::AmpersandAmpersandToken); node = node->parent)
        if (forEachChild(node->initializer, visit))
            return true;
    return false;
}

bool Checker::isSymbolUsedInConditionBody(Node* expr, Node* body, Node* testedNode, Symbol* testedSymbol)
{
    const std::function<bool(Node*)> check = [&](Node* childNode) {
        if (isIdentifier(childNode) && getSymbolOfTestedName(childNode) == testedSymbol) {
            // For a plain name that is enough.
            if (isIdentifier(expr) || (isIdentifier(testedNode) && testedNode->parent->kind == Kind::BinaryExpression))
                return true;
            // For "a.b.c" the rest in front of the name must be the same too.
            Node* testedExpression = testedNode->parent;
            Node* childExpression = childNode->parent;
            while (testedExpression && childExpression) {
                if ((isIdentifier(testedExpression) && isIdentifier(childExpression)) ||
                    (testedExpression->kind == Kind::ThisKeyword && childExpression->kind == Kind::ThisKeyword))
                    return getSymbolOfTestedName(testedExpression) == getSymbolOfTestedName(childExpression);
                if (testedExpression->kind == Kind::PropertyAccessExpression &&
                    childExpression->kind == Kind::PropertyAccessExpression) {
                    if (getSymbolOfTestedName(testedExpression->name) != getSymbolOfTestedName(childExpression->name))
                        return false;
                } else if (testedExpression->kind != Kind::CallExpression ||
                           childExpression->kind != Kind::CallExpression) {
                    return false;
                }
                childExpression = childExpression->expression;
                testedExpression = testedExpression->expression;
            }
        }
        return forEachChild(childNode, check);
    };
    return forEachChild(body, check);
}

void Checker::checkTestingKnownTruthyCallableOrAwaitableOrEnumMemberType(Node* condExpr, Type* condType, Node* body)
{
    if (!strictNullChecks)
        return;
    const std::function<void(Node*)> check = [&](Node* condition) {
        const auto helper = [&](Node* expr) {
            Node* location = isLogicalOrCoalescingBinaryExpression(expr) ? skipParentheses(expr->initializer) : expr;
            if (location->kind == Kind::PropertyAccessExpression && isInJSFile(location) &&
                isIdentifier(location->expression) && str(location->expression->text) == "module" &&
                str(location->name->text) == "exports")
                return;
            if (isLogicalOrCoalescingBinaryExpression(location)) {
                check(location);
                return;
            }
            Type* type = location == expr ? condType : checkExpression(location);
            if ((type->flags & TypeFlags::EnumLiteral) && location->kind == Kind::PropertyAccessExpression) {
                const Symbol* enumSymbol = getNodeLinks(location->expression).resolvedSymbol;
                if (enumSymbol && (enumSymbol->flags & SymbolFlags::Enum)) {
                    // The value of a member is known here: such a condition is most likely a mistake.
                    const LiteralType* literal = static_cast<LiteralType*>(type);
                    const bool truthy = type->flags & TypeFlags::StringLiteral ? !str(literal->stringValue).empty()
                                        : type->flags & TypeFlags::NumberLiteral
                                            ? literal->numberValue != 0 && !std::isnan(literal->numberValue)
                                            : false;
                    error(location, Diagnostics::This_condition_will_always_return_0, {truthy ? "true" : "false"});
                    return;
                }
            }
            const bool isPropertyExpressionInCondition = location->kind == Kind::PropertyAccessExpression &&
                                                         isAssertionExpression(skipParentheses(location->expression));
            if (!hasTypeFacts(type, TypeFacts::Truthy) || isPropertyExpressionInCondition)
                return;
            // Any value that is always true would be a mistake here. Only functions and promises that the body does not use
            // are reported: with those it is nearly always one.
            const bool isPromise = getAwaitedTypeOfPromise(*this, type) != nullptr;
            if (getSignaturesOfType(type, SignatureKind::Call).empty() && !isPromise)
                return;
            Node* testedNode = isIdentifier(location)                             ? location
                               : location->kind == Kind::PropertyAccessExpression ? location->name
                                                                                  : static_cast<Node*>(nullptr);
            Symbol* testedSymbol = testedNode ? getSymbolOfTestedName(testedNode) : nullptr;
            if (!testedSymbol && !isPromise)
                return;
            const bool isUsed =
                testedSymbol && ((expr->parent->kind == Kind::BinaryExpression &&
                                  isSymbolUsedInBinaryExpressionChain(expr->parent, testedSymbol)) ||
                                 (body && isSymbolUsedInConditionBody(expr, body, testedNode, testedSymbol)));
            if (isUsed)
                return;
            if (isPromise)
                errorAndMaybeSuggestAwait(
                    location, true, Diagnostics::This_condition_will_always_return_true_since_this_0_is_always_defined,
                    {getTypeNameForErrorDisplay(type)});
            else
                error(
                    location,
                    Diagnostics::
                        This_condition_will_always_return_true_since_this_function_is_always_defined_Did_you_mean_to_call_it_instead);
        };
        condition = skipParentheses(condition);
        helper(condition);
        while (isBinaryWith(condition, Kind::BarBarToken) || isBinaryWith(condition, Kind::QuestionQuestionToken)) {
            condition = skipParentheses(condition->expression);
            helper(condition);
        }
    };
    check(condExpr);
}

// ------------------------------------------------------------------ destructuring assignments ---

/// An element access that stands for one element of a pattern that is assigned to ("({ a: x } = y)": y["a"]), so that what
/// is known of the source holds for the element too. Null when the source is no reference.
Node* Checker::getSyntheticAccessOfPattern(Node* node)
{
    const auto getParentElementAccess = [&]() -> Node* {
        Node* ancestor = node->parent->parent;
        switch (ancestor->kind) {
            case Kind::PropertyAssignment: return getSyntheticAccessOfPattern(ancestor);
            case Kind::ArrayLiteralExpression: return getSyntheticAccessOfPattern(node->parent);
            case Kind::BinaryExpression: return ancestor->initializer;
            default: return nullptr;
        }
    };
    Node* parentAccess = getParentElementAccess();
    if (!parentAccess || !parentAccess->flowNode)
        return nullptr;
    Atom propName = nullptr;
    if (node->kind == Kind::PropertyAssignment || node->kind == Kind::ShorthandPropertyAssignment) {
        Type* type = getLiteralTypeFromPropertyName(*this, node->name);
        if (type->flags & TypeFlags::StringLiteral)
            propName = static_cast<LiteralType*>(type)->stringValue;
        else if (type->flags & TypeFlags::NumberLiteral)
            propName = intern(numberToString(static_cast<LiteralType*>(type)->numberValue));
    } else {
        const NodeList elements = node->parent->list;
        propName = intern(std::to_string(std::find(elements.begin(), elements.end(), node) - elements.begin()));
    }
    if (!propName || str(propName).empty())
        return nullptr;
    Node* result = makeNode(*this, Kind::ElementAccessExpression, node, node);
    Node* literal = makeNode(*this, Kind::StringLiteral, node, result);
    literal->text = propName;
    Node* object = parentAccess;
    if (!isLeftHandSideExpression(parentAccess)) {
        object = makeNode(*this, Kind::ParenthesizedExpression, parentAccess, result);
        object->expression = parentAccess;
    }
    result->expression = object;
    result->initializer = literal;
    result->flowNode = parentAccess->flowNode;
    return result;
}

/// getFlowTypeOfDestructuring
Type* Checker::getFlowTypeOfAssignmentPattern(Node* node, Type* declaredType)
{
    Node* reference = getSyntheticAccessOfPattern(node);
    return reference ? getFlowTypeOfReference(reference, declaredType) : declaredType;
}

Type* Checker::checkObjectLiteralAssignment(Node* node, Type* sourceType, bool rightIsThis)
{
    const NodeList properties = node->list;
    if (strictNullChecks && properties.empty())
        return checkNonNullType(sourceType, node);
    for (std::size_t i = 0; i < properties.size(); ++i) {
        // checkObjectLiteralDestructuringPropertyAssignment
        Node* property = properties[i];
        if (property->kind == Kind::PropertyAssignment || property->kind == Kind::ShorthandPropertyAssignment) {
            if (isPrivateIdentifier(property->name))
                grammarErrorOnNode(property->name, Diagnostics::Private_identifiers_cannot_be_used_in_destructuring_patterns);
            Type* exprType = getLiteralTypeFromPropertyName(*this, property->name);
            if (isTypeUsableAsPropertyName(exprType)) {
                if (Symbol* prop = getPropertyOfType(sourceType, getPropertyNameFromType(exprType))) {
                    markPropertyAsReferenced(prop, property, rightIsThis);
                    checkPropertyAccessibility(property, false, true, sourceType, prop);
                }
            }
            Type* elementType = getIndexedAccessType(
                sourceType, exprType,
                AccessFlags::ExpressionPosition | (hasDefaultValue(property) ? AccessFlags::AllowMissing : 0u),
                property->name);
            Type* type = getFlowTypeOfAssignmentPattern(property, elementType);
            checkDestructuringAssignment(
                property->kind == Kind::ShorthandPropertyAssignment ? property : property->initializer, type,
                CheckMode::Normal);
        } else if (property->kind == Kind::SpreadAssignment) {
            if (i + 1 < properties.size()) {
                error(property, Diagnostics::A_rest_element_must_be_last_in_a_destructuring_pattern);
                continue;
            }
            if (languageVersion < ScriptTarget::ES2018)
                checkExternalEmitHelpers(property, EmitHelpers::Rest);
            PoolVector<Node*> nonRestNames;
            for (Node* other : properties)
                if (other->kind != Kind::SpreadAssignment)
                    nonRestNames.push_back(other->name);
            Type* type = getRestType(sourceType, nonRestNames, sourceType->symbol);
            checkGrammarForDisallowedTrailingComma(
                properties, Diagnostics::A_rest_parameter_or_binding_pattern_may_not_have_a_trailing_comma);
            checkDestructuringAssignment(property->expression, type, CheckMode::Normal);
        } else {
            error(property, Diagnostics::Property_assignment_expected);
        }
    }
    return sourceType;
}

Type* Checker::checkArrayLiteralAssignment(Node* node, Type* sourceType, std::uint32_t checkMode)
{
    const NodeList elements = node->list;
    // The type of an element the source does not have one by one. This also reports a source that cannot be iterated.
    Type* possiblyOutOfBoundsType = checkIteratedTypeOrElementType(
        IterationUse::Destructuring | IterationUse::PossiblyOutOfBounds, sourceType, undefinedType, node);
    if (!possiblyOutOfBoundsType)
        possiblyOutOfBoundsType = errorType;
    Type* inBoundsType = isTrue(options.noUncheckedIndexedAccess) ? nullptr : possiblyOutOfBoundsType;
    for (std::size_t i = 0; i < elements.size(); ++i) {
        // checkArrayLiteralDestructuringElementAssignment
        Node* element = elements[i];
        if (element->kind == Kind::OmittedExpression)
            continue;
        if (element->kind != Kind::SpreadElement) {
            if (!isArrayLikeType(*this, sourceType)) {
                checkDestructuringAssignment(element, possiblyOutOfBoundsType, checkMode);
                continue;
            }
            // The index is an expression of its own: an element that is an element access must not be taken for this one.
            Type* indexType = getNumberLiteralType(double(i));
            Type* elementType = getIndexedAccessTypeOrUndefined(
                sourceType, indexType,
                AccessFlags::ExpressionPosition | (hasDefaultValue(element) ? AccessFlags::AllowMissing : 0u),
                createSyntheticExpression(element, indexType));
            if (!elementType)
                elementType = errorType;
            Type* assignedType =
                hasDefaultValue(element) ? getTypeWithFacts(elementType, TypeFacts::NEUndefined) : elementType;
            checkDestructuringAssignment(element, getFlowTypeOfAssignmentPattern(element, assignedType), checkMode);
            continue;
        }
        if (!inBoundsType) {
            inBoundsType = checkIteratedTypeOrElementType(IterationUse::Destructuring, sourceType, undefinedType, node);
            if (!inBoundsType)
                inBoundsType = errorType;
        }
        Node* restExpression = element->expression;
        if (i + 1 < elements.size()) {
            error(element, Diagnostics::A_rest_element_must_be_last_in_a_destructuring_pattern);
        } else if (isBinaryWith(restExpression, Kind::EqualsToken)) {
            error(restExpression->token, Diagnostics::A_rest_element_cannot_have_an_initializer);
        } else {
            checkGrammarForDisallowedTrailingComma(
                elements, Diagnostics::A_rest_parameter_or_binding_pattern_may_not_have_a_trailing_comma);
            Type* type = everyType(sourceType, [this](Type* t) { return isTupleType(t); })
                             ? mapType(sourceType, [&](Type* t) { return sliceTupleType(t, int(i)); })
                             : createArrayType(inBoundsType);
            checkDestructuringAssignment(restExpression, type, checkMode);
        }
    }
    return sourceType;
}

Type* Checker::checkDestructuringAssignment(Node* exprOrAssignment, Type* sourceType, std::uint32_t checkMode,
                                            bool rightIsThis)
{
    Node* target = exprOrAssignment;
    if (exprOrAssignment->kind == Kind::ShorthandPropertyAssignment) {
        if (Node* defaultValue = exprOrAssignment->initializer) {
            // A default value that is not undefined itself takes undefined away.
            if (strictNullChecks && !hasTypeFacts(checkExpression(defaultValue), TypeFacts::IsUndefined))
                sourceType = getTypeWithFacts(sourceType, TypeFacts::NEUndefined);
            Node* equalsToken = makeNode(*this, Kind::EqualsToken, exprOrAssignment, exprOrAssignment);
            checkBinaryLikeExpression(exprOrAssignment->name, equalsToken, defaultValue, checkMode, nullptr);
        }
        target = exprOrAssignment->name;
    }
    if (isBinaryWith(target, Kind::EqualsToken)) {
        checkBinaryExpression(target, checkMode);
        target = target->expression;
        if (strictNullChecks)
            sourceType = getTypeWithFacts(sourceType, TypeFacts::NEUndefined);
    }
    if (target->kind == Kind::ObjectLiteralExpression)
        return checkObjectLiteralAssignment(target, sourceType, rightIsThis);
    if (target->kind == Kind::ArrayLiteralExpression)
        return checkArrayLiteralAssignment(target, sourceType, checkMode);
    return checkReferenceAssignment(target, sourceType, checkMode);
}

Type* Checker::checkReferenceAssignment(Node* target, Type* sourceType, std::uint32_t checkMode)
{
    Type* targetType = checkExpression(target, checkMode);
    const bool isRest = target->parent->kind == Kind::SpreadAssignment;
    if (checkReferenceExpression(
            target,
            isRest
                ? Diagnostics::The_target_of_an_object_rest_assignment_must_be_a_variable_or_a_property_access
                : Diagnostics::The_left_hand_side_of_an_assignment_expression_must_be_a_variable_or_a_property_access,
            isRest
                ? Diagnostics::The_target_of_an_object_rest_assignment_may_not_be_an_optional_property_access
                : Diagnostics::The_left_hand_side_of_an_assignment_expression_may_not_be_an_optional_property_access))
        checkTypeAssignableToAndOptionallyElaborate(sourceType, targetType, target, target);
    return sourceType;
}

// ------------------------------------------------------------------ operators with two operands ---

Type* Checker::checkInstanceOfExpression(Node* left, Node* right, Type* leftType, Type* rightType,
                                         std::uint32_t checkMode)
{
    if (leftType == silentNeverType || rightType == silentNeverType)
        return silentNeverType;
    if (!isTypeAny(leftType) && allTypesAssignableToKind(leftType, TypeFlags::Primitive))
        error(
            left,
            Diagnostics::
                The_left_hand_side_of_an_instanceof_expression_must_be_of_type_any_an_object_type_or_a_type_parameter);
    // Resolved as a call of "right[Symbol.hasInstance](left)".
    Signature* signature = getResolvedSignature(left->parent, nullptr, checkMode);
    if (signature == resolvingSignature)
        return silentNeverType;
    checkTypeAssignableTo(
        getReturnTypeOfSignature(signature), booleanType, right,
        &Diagnostics::
            An_object_s_Symbol_hasInstance_method_must_return_a_boolean_value_for_it_to_be_used_on_the_right_hand_side_of_an_instanceof_expression);
    return booleanType;
}

Type* Checker::checkInExpression(Node* left, Node* right, Type* leftType, Type* rightType)
{
    if (leftType == silentNeverType || rightType == silentNeverType)
        return silentNeverType;
    if (isPrivateIdentifier(left)) {
        if (transformsPrivateNames())
            checkExternalEmitHelpers(left, EmitHelpers::ClassPrivateFieldIn);
        // Here the type of the right side is known, for a better text than checkPrivateIdentifierExpression could give.
        if (!getNodeLinks(left).resolvedSymbol && getContainingClass(left))
            reportNonexistentProperty(left, rightType, false);
    } else {
        checkTypeAssignableTo(checkNonNullType(leftType, left), stringNumberSymbolType, left);
    }
    if (checkTypeAssignableTo(checkNonNullType(rightType, right), nonPrimitiveType, right)) {
        // "{}" is assignable to "object", and yet it may be a primitive: when it came from "unknown", or in an intersection.
        const bool hasEmptyObjectIntersection = someType(rightType, [this](Type* t) {
            return t == unknownEmptyObjectType ||
                   ((t->flags & TypeFlags::Intersection) && isEmptyAnonymousObjectType(getBaseConstraintOrType(t)));
        });
        if (hasEmptyObjectIntersection)
            error(
                right,
                Diagnostics::
                    Type_0_may_represent_a_primitive_value_which_is_not_permitted_as_the_right_operand_of_the_in_operator,
                {typeToString(rightType)});
    }
    return booleanType;
}

void Checker::checkNaNEquality(Node* errorNode, Kind op, Node* left, Node* right)
{
    const auto isGlobalNaN = [this](Node* expr) {
        if (!isIdentifier(expr) || str(expr->text) != "NaN")
            return false;
        Symbol* globalNaN = getGlobalNaNSymbol();
        return globalNaN && globalNaN == getResolvedSymbol(expr);
    };
    const bool isLeftNaN = isGlobalNaN(skipParentheses(left));
    const bool isRightNaN = isGlobalNaN(skipParentheses(right));
    if (!isLeftNaN && !isRightNaN)
        return;
    const bool negated = op == Kind::ExclamationEqualsEqualsToken || op == Kind::ExclamationEqualsToken;
    Diagnostic* err = error(errorNode, Diagnostics::This_condition_will_always_return_0, {negated ? "true" : "false"});
    if (isLeftNaN && isRightNaN)
        return;
    Node* location = isLeftNaN ? right : left;
    const Node* expression = skipParentheses(location);
    addRelatedInfo(err, createDiagnosticForNode(
                            location, Diagnostics::Did_you_mean_0,
                            {std::string(negated ? "!" : "") + "Number.isNaN(" +
                             (isEntityNameExpression(expression) ? entityNameToString(expression) : "...") + ")"}));
}

namespace {

bool isSideEffectFree(const Node* node)
{
    node = skipParentheses(node);
    switch (node->kind) {
        case Kind::Identifier:
        case Kind::StringLiteral:
        case Kind::RegularExpressionLiteral:
        case Kind::TaggedTemplateExpression:
        case Kind::TemplateExpression:
        case Kind::NoSubstitutionTemplateLiteral:
        case Kind::NumericLiteral:
        case Kind::BigIntLiteral:
        case Kind::TrueKeyword:
        case Kind::FalseKeyword:
        case Kind::NullKeyword:
        case Kind::UndefinedKeyword:
        case Kind::FunctionExpression:
        case Kind::ClassExpression:
        case Kind::ArrowFunction:
        case Kind::ArrayLiteralExpression:
        case Kind::ObjectLiteralExpression:
        case Kind::TypeOfExpression:
        case Kind::NonNullExpression:
        case Kind::JsxSelfClosingElement:
        case Kind::JsxElement: return true;
        case Kind::ConditionalExpression: return isSideEffectFree(node->initializer) && isSideEffectFree(node->body);
        case Kind::BinaryExpression:
            return !isAssignmentOperator(node->token->kind) && isSideEffectFree(node->expression) &&
                   isSideEffectFree(node->initializer);
        case Kind::PrefixUnaryExpression:
        case Kind::PostfixUnaryExpression:
            return node->op == Kind::ExclamationToken || node->op == Kind::PlusToken || node->op == Kind::MinusToken ||
                   node->op == Kind::TildeToken;
        default:
            // "void x" says that the value is not wanted, and an assertion may be there for its check.
            return false;
    }
}

/// "(0, a.b)()" calls without a "this", and "(0, eval)()" is not a direct call: there the comma does something.
bool isIndirectCall(const Node* node)
{
    const Node* parent = node->parent;
    if (parent->kind != Kind::ParenthesizedExpression || node->expression->kind != Kind::NumericLiteral ||
        str(node->expression->text) != "0")
        return false;
    const Node* outer = parent->parent;
    return ((outer->kind == Kind::CallExpression && outer->expression == parent) ||
            outer->kind == Kind::TaggedTemplateExpression) &&
           (isAccessExpression(node->initializer) ||
            (isIdentifier(node->initializer) && str(node->initializer->text) == "eval"));
}

bool isLiteralExpressionOfObject(const Node* node)
{
    switch (node->kind) {
        case Kind::ObjectLiteralExpression:
        case Kind::ArrayLiteralExpression:
        case Kind::RegularExpressionLiteral:
        case Kind::FunctionExpression:
        case Kind::ClassExpression: return true;
        default: return false;
    }
}

}  // namespace

Type* Checker::checkBinaryExpression(Node* node, std::uint32_t checkMode)
{
    if (node->token->kind == Kind::QuestionQuestionToken)
        checkNullishCoalesceOperands(node);
    return checkBinaryLikeExpression(node->expression, node->token, node->initializer, checkMode, node);
}

Type* Checker::checkBinaryLikeExpression(Node* left, Node* operatorToken, Node* right, std::uint32_t checkMode,
                                         Node* errorNode)
{
    const Kind op = operatorToken->kind;
    if (op == Kind::EqualsToken && isAssignmentPattern(left))
        return checkDestructuringAssignment(left, checkExpression(right, checkMode), checkMode,
                                            right->kind == Kind::ThisKeyword);

    Type* leftType = checkExpression(left, checkMode);
    if (isLogicalOrCoalescingBinaryOperator(op)) {
        const Node* parent = left->parent->parent;
        while (parent->kind == Kind::ParenthesizedExpression || isLogicalOrCoalescingBinaryExpression(parent))
            parent = parent->parent;
        const bool inIfStatement = parent->kind == Kind::IfStatement;
        if (op == Kind::AmpersandAmpersandToken || inIfStatement)
            checkTestingKnownTruthyCallableOrAwaitableOrEnumMemberType(left, leftType,
                                                                       inIfStatement ? parent->body : static_cast<Node*>(nullptr));
        if (op != Kind::QuestionQuestionToken)
            checkTruthinessOfType(leftType, left);
    }
    Type* rightType = checkExpression(right, checkMode);

    using IsRelated = std::function<bool(Type*, Type*)>;
    Node* const reportNode = errorNode ? errorNode : operatorToken;

    const auto reportOperatorError = [&](const IsRelated& isRelated) {
        bool wouldWorkWithAwait = false;
        Type* effectiveLeft = leftType;
        Type* effectiveRight = rightType;
        if (isRelated) {
            Type* awaitedLeftType = getAwaitedTypeNoAlias(leftType);
            Type* awaitedRightType = getAwaitedTypeNoAlias(rightType);
            wouldWorkWithAwait = !(awaitedLeftType == leftType && awaitedRightType == rightType) && awaitedLeftType &&
                                 awaitedRightType && isRelated(awaitedLeftType, awaitedRightType);
            if (!wouldWorkWithAwait) {
                // The wider types, unless it is only the literals that do not fit.
                Type* leftBase = getBaseTypeOfLiteralType(leftType);
                Type* rightBase = getBaseTypeOfLiteralType(rightType);
                if (!isRelated(leftBase, rightBase)) {
                    effectiveLeft = leftBase;
                    effectiveRight = rightBase;
                }
            }
        }
        const std::pair<std::string, std::string> names = getTypeNamesForErrorDisplay(effectiveLeft, effectiveRight);
        if (isEqualityOperatorKind(op))
            errorAndMaybeSuggestAwait(
                reportNode, wouldWorkWithAwait,
                Diagnostics::This_comparison_appears_to_be_unintentional_because_the_types_0_and_1_have_no_overlap,
                {names.first, names.second});
        else
            errorAndMaybeSuggestAwait(reportNode, wouldWorkWithAwait,
                                      Diagnostics::Operator_0_cannot_be_applied_to_types_1_and_2,
                                      {tokenToString(op), names.first, names.second});
    };
    const auto checkForDisallowedESSymbolOperand = [&] {
        Node* offendingSymbolOperand =
            maybeTypeOfKindConsideringBaseConstraint(*this, leftType, TypeFlags::ESSymbolLike)    ? left
            : maybeTypeOfKindConsideringBaseConstraint(*this, rightType, TypeFlags::ESSymbolLike) ? right
                                                                                                  : nullptr;
        if (offendingSymbolOperand)
            error(offendingSymbolOperand, Diagnostics::The_0_operator_cannot_be_applied_to_type_symbol,
                  {tokenToString(op)});
        return !offendingSymbolOperand;
    };
    const auto checkAssignmentOperator = [&](Type* valueType) {
        if (!isAssignmentOperator(op))
            return;
        addLazyDiagnostic([this, left, right, op, leftType, valueType] {
            Type* assigneeType = leftType;
            // "x.y += 1" reads one type and writes another when the accessors differ.
            if (isCompoundAssignment(op) && left->kind == Kind::PropertyAccessExpression)
                assigneeType = checkPropertyAccessExpression(left, CheckMode::Normal, true);
            // The types are only compared where there is something that can be assigned to.
            if (!checkReferenceExpression(
                    left,
                    Diagnostics::The_left_hand_side_of_an_assignment_expression_must_be_a_variable_or_a_property_access,
                    Diagnostics::The_left_hand_side_of_an_assignment_expression_may_not_be_an_optional_property_access))
                return;
            const Message* headMessage = nullptr;
            if (exactOptionalPropertyTypes && left->kind == Kind::PropertyAccessExpression &&
                maybeTypeOfKind(valueType, TypeFlags::Undefined)) {
                Type* target = getTypeOfPropertyOfType(getTypeOfExpression(left->expression), left->name->text);
                if (target && containsMissingType(target))
                    headMessage =
                        &Diagnostics::
                            Type_0_is_not_assignable_to_type_1_with_exactOptionalPropertyTypes_Colon_true_Consider_adding_undefined_to_the_type_of_the_target;
            }
            checkTypeAssignableToAndOptionallyElaborate(valueType, assigneeType, left, right, headMessage);
        });
    };
    const auto eitherIsSilentNever = [&] { return leftType == silentNeverType || rightType == silentNeverType; };
    const auto bothAreBigIntLike = [this](Type* a, Type* b) {
        return isTypeAssignableToKind(a, TypeFlags::BigIntLike) && isTypeAssignableToKind(b, TypeFlags::BigIntLike);
    };

    switch (op) {
        case Kind::AsteriskToken:
        case Kind::AsteriskAsteriskToken:
        case Kind::AsteriskEqualsToken:
        case Kind::AsteriskAsteriskEqualsToken:
        case Kind::SlashToken:
        case Kind::SlashEqualsToken:
        case Kind::PercentToken:
        case Kind::PercentEqualsToken:
        case Kind::MinusToken:
        case Kind::MinusEqualsToken:
        case Kind::LessThanLessThanToken:
        case Kind::LessThanLessThanEqualsToken:
        case Kind::GreaterThanGreaterThanToken:
        case Kind::GreaterThanGreaterThanEqualsToken:
        case Kind::GreaterThanGreaterThanGreaterThanToken:
        case Kind::GreaterThanGreaterThanGreaterThanEqualsToken:
        case Kind::BarToken:
        case Kind::BarEqualsToken:
        case Kind::CaretToken:
        case Kind::CaretEqualsToken:
        case Kind::AmpersandToken:
        case Kind::AmpersandEqualsToken: {
            if (eitherIsSilentNever())
                return silentNeverType;
            leftType = checkNonNullType(leftType, left);
            rightType = checkNonNullType(rightType, right);
            // "a | b" with two booleans: "||" was meant.
            if ((leftType->flags & TypeFlags::BooleanLike) && (rightType->flags & TypeFlags::BooleanLike)) {
                const Kind suggestedOperator =
                    op == Kind::BarToken || op == Kind::BarEqualsToken       ? Kind::BarBarToken
                    : op == Kind::CaretToken || op == Kind::CaretEqualsToken ? Kind::ExclamationEqualsEqualsToken
                    : op == Kind::AmpersandToken || op == Kind::AmpersandEqualsToken ? Kind::AmpersandAmpersandToken
                                                                                     : Kind::Unknown;
                if (suggestedOperator != Kind::Unknown) {
                    error(operatorToken,
                          Diagnostics::The_0_operator_is_not_allowed_for_boolean_types_Consider_using_1_instead,
                          {tokenToString(op), tokenToString(suggestedOperator)});
                    return numberType;
                }
            }
            const bool leftOk = checkArithmeticOperandType(
                left, leftType,
                Diagnostics::
                    The_left_hand_side_of_an_arithmetic_operation_must_be_of_type_any_number_bigint_or_an_enum_type,
                true);
            const bool rightOk = checkArithmeticOperandType(
                right, rightType,
                Diagnostics::
                    The_right_hand_side_of_an_arithmetic_operation_must_be_of_type_any_number_bigint_or_an_enum_type,
                true);
            Type* resultType;
            if ((isTypeAssignableToKind(leftType, TypeFlags::AnyOrUnknown) &&
                 isTypeAssignableToKind(rightType, TypeFlags::AnyOrUnknown)) ||
                !(maybeTypeOfKind(leftType, TypeFlags::BigIntLike) ||
                  maybeTypeOfKind(rightType, TypeFlags::BigIntLike))) {
                // Both any, which is taken for a number, or no bigint in sight.
                resultType = numberType;
            } else if (bothAreBigIntLike(leftType, rightType)) {
                if (op == Kind::GreaterThanGreaterThanGreaterThanToken ||
                    op == Kind::GreaterThanGreaterThanGreaterThanEqualsToken)
                    reportOperatorError(nullptr);
                else if ((op == Kind::AsteriskAsteriskToken || op == Kind::AsteriskAsteriskEqualsToken) &&
                         languageVersion < ScriptTarget::ES2016)
                    error(
                        reportNode,
                        Diagnostics::
                            Exponentiation_cannot_be_performed_on_bigint_values_unless_the_target_option_is_set_to_es2016_or_later);
                resultType = bigintType;
            } else {
                reportOperatorError(bothAreBigIntLike);
                resultType = errorType;
            }
            if (leftOk && rightOk) {
                checkAssignmentOperator(resultType);
                if (op == Kind::LessThanLessThanToken || op == Kind::LessThanLessThanEqualsToken ||
                    op == Kind::GreaterThanGreaterThanToken || op == Kind::GreaterThanGreaterThanEqualsToken ||
                    op == Kind::GreaterThanGreaterThanGreaterThanToken ||
                    op == Kind::GreaterThanGreaterThanGreaterThanEqualsToken) {
                    const EvaluatorResult rhsEval = evaluate(right);
                    if (rhsEval.kind == EvaluatorResult::Kind::Number && std::fabs(rhsEval.number) >= 32)
                        // Only a suggestion, but in the initializer of an enum member.
                        errorOrSuggestion(
                            walkUpParenthesizedExpressions(right->parent->parent)->kind == Kind::EnumMember, reportNode,
                            Diagnostics::This_operation_can_be_simplified_This_shift_is_identical_to_0_1_2,
                            {getTextOfNode(left), tokenToString(op), numberToString(std::fmod(rhsEval.number, 32))});
                }
            }
            return resultType;
        }
        case Kind::PlusToken:
        case Kind::PlusEqualsToken: {
            if (eitherIsSilentNever())
                return silentNeverType;
            if (!isTypeAssignableToKind(leftType, TypeFlags::StringLike) &&
                !isTypeAssignableToKind(rightType, TypeFlags::StringLike)) {
                leftType = checkNonNullType(leftType, left);
                rightType = checkNonNullType(rightType, right);
            }
            Type* resultType = nullptr;
            if (isTypeAssignableToKind(leftType, TypeFlags::NumberLike, true) &&
                isTypeAssignableToKind(rightType, TypeFlags::NumberLike, true))
                resultType = numberType;
            else if (isTypeAssignableToKind(leftType, TypeFlags::BigIntLike, true) &&
                     isTypeAssignableToKind(rightType, TypeFlags::BigIntLike, true))
                resultType = bigintType;
            else if (isTypeAssignableToKind(leftType, TypeFlags::StringLike, true) ||
                     isTypeAssignableToKind(rightType, TypeFlags::StringLike, true))
                resultType = stringType;
            else if (isTypeAny(leftType) || isTypeAny(rightType))
                resultType = isErrorType(*this, leftType) || isErrorType(*this, rightType) ? errorType : anyType;
            // A symbol can be added to nothing.
            if (resultType && !checkForDisallowedESSymbolOperand())
                return resultType;
            if (!resultType) {
                // With "await" in front it might be right: that is said when both sides would be of a kind that can be added.
                const std::uint32_t closeEnoughKind =
                    TypeFlags::NumberLike | TypeFlags::BigIntLike | TypeFlags::StringLike | TypeFlags::AnyOrUnknown;
                reportOperatorError([&](Type* a, Type* b) {
                    return isTypeAssignableToKind(a, closeEnoughKind) && isTypeAssignableToKind(b, closeEnoughKind);
                });
                return anyType;
            }
            if (op == Kind::PlusEqualsToken)
                checkAssignmentOperator(resultType);
            return resultType;
        }
        case Kind::LessThanToken:
        case Kind::GreaterThanToken:
        case Kind::LessThanEqualsToken:
        case Kind::GreaterThanEqualsToken:
            if (checkForDisallowedESSymbolOperand()) {
                leftType = getBaseTypeOfLiteralTypeForComparison(checkNonNullType(leftType, left));
                rightType = getBaseTypeOfLiteralTypeForComparison(checkNonNullType(rightType, right));
                const auto areOrdered = [this](Type* a, Type* b) {
                    if (isTypeAny(a) || isTypeAny(b))
                        return true;
                    const bool leftAssignableToNumber = isTypeAssignableTo(a, numberOrBigIntType);
                    const bool rightAssignableToNumber = isTypeAssignableTo(b, numberOrBigIntType);
                    return (leftAssignableToNumber && rightAssignableToNumber) ||
                           (!leftAssignableToNumber && !rightAssignableToNumber && areTypesComparable(a, b));
                };
                if (!areOrdered(leftType, rightType))
                    reportOperatorError(areOrdered);
            }
            return booleanType;
        case Kind::EqualsEqualsToken:
        case Kind::ExclamationEqualsToken:
        case Kind::EqualsEqualsEqualsToken:
        case Kind::ExclamationEqualsEqualsToken:
            // Not for getTypeOfExpression: while a flow is analyzed an operand may have too narrow a type for the moment.
            if (!(checkMode & CheckMode::TypeOnly)) {
                const bool isStrict = op == Kind::EqualsEqualsEqualsToken || op == Kind::ExclamationEqualsEqualsToken;
                if ((isLiteralExpressionOfObject(left) || isLiteralExpressionOfObject(right)) &&
                    (!isInJSFile(left) || isStrict)) {
                    const bool isEquality = op == Kind::EqualsEqualsToken || op == Kind::EqualsEqualsEqualsToken;
                    error(
                        reportNode,
                        Diagnostics::
                            This_condition_will_always_return_0_since_JavaScript_compares_objects_by_reference_not_value,
                        {isEquality ? "false" : "true"});
                }
                checkNaNEquality(reportNode, op, left, right);
                const auto areEqualityComparable = [this](Type* a, Type* b) {
                    return (b->flags & TypeFlags::Nullable) || isTypeComparableTo(a, b) ||
                           (a->flags & TypeFlags::Nullable) || isTypeComparableTo(b, a);
                };
                if (!areEqualityComparable(leftType, rightType))
                    reportOperatorError(areEqualityComparable);
            }
            return booleanType;
        case Kind::InstanceOfKeyword: return checkInstanceOfExpression(left, right, leftType, rightType, checkMode);
        case Kind::InKeyword: return checkInExpression(left, right, leftType, rightType);
        case Kind::AmpersandAmpersandToken:
        case Kind::AmpersandAmpersandEqualsToken: {
            Type* resultType = leftType;
            if (hasTypeFacts(leftType, TypeFacts::Truthy)) {
                Type* falsyPart = mapType(strictNullChecks ? leftType : getBaseTypeOfLiteralType(rightType),
                                          [this](Type* t) { return getDefinitelyFalsyPartOfType(t); });
                resultType = getUnionType({falsyPart, rightType});
            }
            if (op == Kind::AmpersandAmpersandEqualsToken)
                checkAssignmentOperator(rightType);
            return resultType;
        }
        case Kind::BarBarToken:
        case Kind::BarBarEqualsToken: {
            Type* resultType =
                hasTypeFacts(leftType, TypeFacts::Falsy)
                    ? getUnionType({getNonNullableType(removeDefinitelyFalsyTypes(leftType)), rightType},
                                   UnionReduction::Subtype)
                    : leftType;
            if (op == Kind::BarBarEqualsToken)
                checkAssignmentOperator(rightType);
            return resultType;
        }
        case Kind::QuestionQuestionToken:
        case Kind::QuestionQuestionEqualsToken: {
            Type* resultType = hasTypeFacts(leftType, TypeFacts::EQUndefinedOrNull)
                                   ? getUnionType({getNonNullableType(leftType), rightType}, UnionReduction::Subtype)
                                   : leftType;
            if (op == Kind::QuestionQuestionEqualsToken)
                checkAssignmentOperator(rightType);
            return resultType;
        }
        case Kind::EqualsToken:
            // "module.exports = x" declares the exports: there is no older type that x would have to fit.
            if (left->parent->kind == Kind::BinaryExpression && left->parent->symbol && !left->parent->type && isInJSFile(left) &&
                getAssignmentDeclarationKind(left->parent) == AssignmentDeclarationKind::ModuleExports)
                return leftType;
            // The type of "exports.x" leaves out the "undefined" that it has at first.
            if ((rightType->flags & TypeFlags::Undefined) && left->parent->symbol &&
                getAssignmentDeclarationKind(left->parent) == AssignmentDeclarationKind::ExportsProperty &&
                left->parent->symbol->declarations.size() > 1 && left->parent->symbol->declarations[0] == left->parent)
                return rightType;
            checkAssignmentOperator(rightType);
            return rightType;
        case Kind::CommaToken:
            if (!isTrue(options.allowUnreachableCode) && isSideEffectFree(left) && !isIndirectCall(left->parent)) {
                // Two JSX elements side by side are parsed as a comma expression; that error is there already.
                const std::vector<Diagnostic>& parseDiagnostics = getSourceFileOfNode(left)->parseDiagnostics;
                const bool isInDiag2657 =
                    std::any_of(parseDiagnostics.begin(), parseDiagnostics.end(), [left](const Diagnostic& d) {
                        return d.code == Diagnostics::JSX_expressions_must_have_one_parent_element.code &&
                               d.start <= left->pos && left->pos < d.start + d.length;
                    });
                if (!isInDiag2657)
                    error(left, Diagnostics::Left_side_of_comma_operator_is_unused_and_has_no_side_effects);
            }
            return rightType;
        default: return errorType;
    }
}

// ------------------------------------------------------------------ names whose types are declared ---

/// The type of "a.b.c" as far as it is declared, for assertion functions and functions that never return: nothing may be
/// inferred here, as this is asked while the flow is analyzed.
Type* Checker::getTypeOfDottedName(Node* node, Diagnostic* diagnostic)
{
    if (node->flags & NodeFlags::InWithStatement)
        return nullptr;
    switch (node->kind) {
        case Kind::Identifier:
            return getExplicitTypeOfSymbol(getExportSymbolOfValueSymbolIfExported(getResolvedSymbol(node)), diagnostic);
        case Kind::ThisKeyword: {
            // getExplicitThisType
            Node* container = getThisContainer(node, false, false);
            if (isFunctionLike(container))
                if (Symbol* thisParameter = getSignatureFromDeclaration(container)->thisParameter)
                    return getExplicitTypeOfSymbol(thisParameter);
            if (isClassLike(container->parent)) {
                Symbol* symbol = getSymbolOfDeclaration(container->parent);
                return isStatic(container) ? getTypeOfSymbol(symbol)
                                           : getDeclaredTypeOfClassOrInterface(symbol)->thisType;
            }
            return nullptr;
        }
        case Kind::SuperKeyword: return checkSuperExpression(node);
        case Kind::PropertyAccessExpression: {
            Type* type = getTypeOfDottedName(node->expression, diagnostic);
            if (!type)
                return nullptr;
            Atom name = node->name->text;
            if (isPrivateIdentifier(node->name)) {
                if (!type->symbol || !type->symbol->valueDeclaration)
                    return nullptr;  // no class
                name = getSymbolNameForPrivateIdentifier(type->symbol, name);
            }
            Symbol* prop = getPropertyOfType(type, name);
            return prop ? getExplicitTypeOfSymbol(prop, diagnostic) : nullptr;
        }
        case Kind::ParenthesizedExpression: return getTypeOfDottedName(node->expression, diagnostic);
        default: return nullptr;
    }
}

// ------------------------------------------------------------------ constants ---

namespace {

EvaluatorResult evaluatedNumber(double value)
{
    EvaluatorResult result;
    result.kind = EvaluatorResult::Kind::Number;
    result.number = value;
    return result;
}

EvaluatorResult evaluatedString(std::string_view value)
{
    EvaluatorResult result;
    result.kind = EvaluatorResult::Kind::String;
    result.string = intern(value);
    return result;
}

std::string evaluatedText(const EvaluatorResult& value)
{
    return value.kind == EvaluatorResult::Kind::Number ? numberToString(value.number) : std::string(str(value.string));
}

bool evaluateNumbers(Kind op, double left, double right, double& result)
{
    const std::uint32_t shift = static_cast<std::uint32_t>(toInt32(right)) & 31;
    switch (op) {
        case Kind::BarToken: result = toInt32(left) | toInt32(right); return true;
        case Kind::AmpersandToken: result = toInt32(left) & toInt32(right); return true;
        case Kind::CaretToken: result = toInt32(left) ^ toInt32(right); return true;
        case Kind::GreaterThanGreaterThanToken: result = toInt32(left) >> shift; return true;
        case Kind::GreaterThanGreaterThanGreaterThanToken:
            result = static_cast<std::uint32_t>(toInt32(left)) >> shift;
            return true;
        case Kind::LessThanLessThanToken:
            result = static_cast<std::int32_t>(static_cast<std::uint32_t>(toInt32(left)) << shift);
            return true;
        case Kind::AsteriskToken: result = left * right; return true;
        case Kind::SlashToken: result = left / right; return true;
        case Kind::PlusToken: result = left + right; return true;
        case Kind::MinusToken: result = left - right; return true;
        case Kind::PercentToken: result = std::fmod(left, right); return true;
        case Kind::AsteriskAsteriskToken: result = power(left, right); return true;
        default: return false;
    }
}

}  // namespace

/// "location" is the enum member or the variable whose initializer this is: with it a member that is used too early is
/// reported. Assertions, "satisfies" and "!" are not looked through: "one as any" is no constant.
EvaluatorResult Checker::evaluate(Node* expr, Node* location)
{
    EvaluatorResult none;
    expr = skipParentheses(expr);
    switch (expr->kind) {
        case Kind::PrefixUnaryExpression: {
            EvaluatorResult result = evaluate(expr->expression, location);
            none.resolvedOtherFiles = result.resolvedOtherFiles;
            none.hasExternalReferences = result.hasExternalReferences;
            if (result.kind != EvaluatorResult::Kind::Number)
                return none;
            result.isSyntacticallyString = false;
            switch (expr->op) {
                case Kind::PlusToken: return result;
                case Kind::MinusToken: result.number = -result.number; return result;
                case Kind::TildeToken: result.number = ~toInt32(result.number); return result;
                default: return none;
            }
        }
        case Kind::BinaryExpression: {
            const EvaluatorResult left = evaluate(expr->expression, location);
            const EvaluatorResult right = evaluate(expr->initializer, location);
            const Kind op = expr->token->kind;
            EvaluatorResult result;
            double number = 0;
            if (left.kind == EvaluatorResult::Kind::Number && right.kind == EvaluatorResult::Kind::Number) {
                if (evaluateNumbers(op, left.number, right.number, number))
                    result = evaluatedNumber(number);
            } else if (left.kind != EvaluatorResult::Kind::None && right.kind != EvaluatorResult::Kind::None &&
                       op == Kind::PlusToken) {
                result = evaluatedString(evaluatedText(left) + evaluatedText(right));
            }
            result.isSyntacticallyString =
                (left.isSyntacticallyString || right.isSyntacticallyString) && op == Kind::PlusToken;
            result.resolvedOtherFiles = left.resolvedOtherFiles || right.resolvedOtherFiles;
            result.hasExternalReferences = left.hasExternalReferences || right.hasExternalReferences;
            return result;
        }
        case Kind::StringLiteral:
        case Kind::NoSubstitutionTemplateLiteral: {
            EvaluatorResult result = evaluatedString(str(expr->text));
            result.isSyntacticallyString = true;
            return result;
        }
        case Kind::TemplateExpression: {
            std::string text(str(expr->expression->text));
            bool resolvedOtherFiles = false, hasExternalReferences = false;
            for (Node* span : expr->list) {
                const EvaluatorResult spanResult = evaluate(span->expression, location);
                if (spanResult.kind == EvaluatorResult::Kind::None) {
                    none.isSyntacticallyString = true;
                    return none;
                }
                text += evaluatedText(spanResult);
                text += str(span->name->text);
                resolvedOtherFiles = resolvedOtherFiles || spanResult.resolvedOtherFiles;
                hasExternalReferences = hasExternalReferences || spanResult.hasExternalReferences;
            }
            EvaluatorResult result = evaluatedString(text);
            result.isSyntacticallyString = true;
            result.resolvedOtherFiles = resolvedOtherFiles;
            result.hasExternalReferences = hasExternalReferences;
            return result;
        }
        case Kind::NumericLiteral: return evaluatedNumber(stringToNumber(str(expr->text)));
        case Kind::Identifier: return evaluateEntityNameExpression(expr, location);
        case Kind::PropertyAccessExpression:
            return isEntityNameExpression(expr) ? evaluateEntityNameExpression(expr, location) : none;
        case Kind::ElementAccessExpression: return evaluateElementAccessExpression(expr, location);
        default: return none;
    }
}

EvaluatorResult Checker::evaluateEntityNameExpression(Node* expr, Node* location)
{
    Symbol* symbol = resolveEntityName(expr, SymbolFlags::Value, true);
    if (!symbol)
        return {};
    if (expr->kind == Kind::Identifier) {
        const std::string_view name = str(expr->text);
        if ((name == "Infinity" || name == "NaN") && symbol == getGlobalSymbol(expr->text, SymbolFlags::Value, nullptr))
            return evaluatedNumber(name == "NaN" ? std::nan("") : HUGE_VAL);
    }
    if (symbol->flags & SymbolFlags::EnumMember)
        return location ? evaluateEnumMember(expr, symbol, location) : getEnumMemberValue(symbol->valueDeclaration);
    if (isConstantVariable(symbol)) {
        Node* declaration = symbol->valueDeclaration;
        if (declaration->kind == Kind::VariableDeclaration && !declaration->type && declaration->initializer &&
            (!location || (declaration != location && isBlockScopedNameDeclaredBeforeUse(declaration, location)))) {
            EvaluatorResult result = evaluate(declaration->initializer, declaration);
            if (location && getSourceFileOfNode(location) != getSourceFileOfNode(declaration)) {
                result.isSyntacticallyString = false;
                result.resolvedOtherFiles = true;
            }
            result.hasExternalReferences = true;
            return result;
        }
    }
    return {};
}

EvaluatorResult Checker::evaluateElementAccessExpression(Node* expr, Node* location)
{
    Node* root = expr->expression;
    if (!isEntityNameExpression(root) || !isStringLiteralLike(expr->initializer))
        return {};
    const Symbol* rootSymbol = resolveEntityName(root, SymbolFlags::Value, true);
    if (!rootSymbol || !(rootSymbol->flags & SymbolFlags::Enum) || !rootSymbol->exports)
        return {};
    Symbol* member = rootSymbol->exports->get(expr->initializer->text);
    if (!member || !(member->flags & SymbolFlags::EnumMember))
        return {};
    return location ? evaluateEnumMember(expr, member, location) : getEnumMemberValue(member->valueDeclaration);
}

EvaluatorResult Checker::evaluateEnumMember(Node* expr, Symbol* symbol, Node* location)
{
    Node* declaration = symbol->valueDeclaration;
    if (!declaration || declaration == location) {
        error(expr, Diagnostics::Property_0_is_used_before_being_assigned, {symbolToString(symbol)});
        return {};
    }
    if (!isBlockScopedNameDeclaredBeforeUse(declaration, location)) {
        error(
            expr,
            Diagnostics::
                A_member_initializer_in_a_enum_declaration_cannot_reference_members_declared_after_it_including_members_defined_in_other_enums);
        return evaluatedNumber(0);
    }
    EvaluatorResult value = getEnumMemberValue(declaration);
    if (location->parent != declaration->parent)
        value.hasExternalReferences = true;
    return value;
}

}  // namespace tsc
}  // namespace internal
}  // namespace script
