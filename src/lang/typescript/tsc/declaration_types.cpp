// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The types a declaration file would have to write out, walked over as TypeScript's node builder writes them. Nothing is
// written: the names go to the DeclarationTracker. With "isolatedDeclarations" a type must also follow from the form of the
// expression alone (TypeScript's pseudochecker), and what does not is reported.
#include <algorithm>
#include <unordered_set>

#include "declarations.hpp"
#include "script/internal/tsc/scanner.hpp"

namespace script {
namespace internal {
namespace tsc {

namespace {

constexpr std::size_t kMaximumLength = 1000000;

/// Puts a field back when the scope ends.
template <class T>
struct Restore
{
    T& place;
    T saved;
    explicit Restore(T& field) : place(field), saved(field) {}
    ~Restore() { place = saved; }
    Restore(const Restore&) = delete;
    Restore& operator=(const Restore&) = delete;
};

/// What the form of an expression or of a declaration says about its type.
struct PseudoType
{
    enum Form {
        Direct,     ///< node: a type node
        Inferred,   ///< node: an expression that only a checker can tell the type of; "errorNodes" says why, if not all of it
        NoResult,   ///< node: a declaration that says nothing
        Keyword,    ///< node: a literal, or null for undefined
        Signature,  ///< node: a function expression
        Tuple,      ///< node: an array literal in a const context
        Object      ///< node: an object literal
    } form;
    Node* node = nullptr;
    PoolVector<Node*> errorNodes;
};

bool isErrorType(const Checker& c, const Type* type)
{
    return type == c.errorType || ((type->flags & TypeFlags::Any) && type->aliasSymbol);
}

/// True when " | undefined" can follow a type node without a look at what its names stand for.
bool canAddUndefined(const Node* node)
{
    switch (node->kind) {
        case Kind::LiteralType:
        case Kind::FunctionType:
        case Kind::ConstructorType:
        case Kind::ArrayType:
        case Kind::TupleType:
        case Kind::TypeLiteral:
        case Kind::TemplateLiteralType:
        case Kind::ThisType: return true;
        case Kind::ParenthesizedType: return canAddUndefined(node->type);
        case Kind::UnionType: return std::all_of(node->list.begin(), node->list.end(), canAddUndefined);
        case Kind::IntersectionType: return std::any_of(node->list.begin(), node->list.end(), canAddUndefined);
        default: return isKeyword(node->kind);
    }
}

/// True inside the argument of a call or in JSX: the type of a function there may come from outside.
bool isContextuallyTyped(const Node* node)
{
    return findAncestor(node->parent, [](const Node* n) {
               return n->kind == Kind::CallExpression || n->kind == Kind::SatisfiesExpression ||
                      n->kind == Kind::JsxElement || n->kind == Kind::JsxExpression;
           }) != nullptr;
}

/// The type alias a type literal is written in: "type A = { ... }".
Symbol* getTypeAliasForTypeLiteral(Checker& c, const Type* type)
{
    if (type->symbol && (type->symbol->flags & SymbolFlags::TypeLiteral) && !type->symbol->declarations.empty()) {
        const Node* const node = walkUpParenthesizedTypes(type->symbol->declarations[0]->parent);
        if (node && node->kind == Kind::TypeAliasDeclaration)
            return c.getSymbolOfDeclaration(node);
    }
    return nullptr;
}

/// The one expression a function returns, at the end of its body.
Node* getSingleReturnExpression(const Node* function)
{
    if (!function->body || (getFunctionFlags(function) & (FunctionFlags::Async | FunctionFlags::Generator)))
        return nullptr;
    if (function->body->kind != Kind::Block)
        return function->body;
    Node* expression = nullptr;
    const bool isOther = forEachReturnStatement(function->body, [&](Node* statement) {
        if (expression || !statement->expression || statement->parent != function->body)
            return true;
        expression = statement->expression;
        return false;
    });
    return isOther ? nullptr : expression;
}

/// "[1]" for "([1] as const)".
Node* skipToLiteral(Node* node)
{
    while (node->kind == Kind::ParenthesizedExpression || node->kind == Kind::SatisfiesExpression || isConstAssertion(node))
        node = node->expression;
    return node;
}

struct TypeSerializer
{
    DeclarationTracker& tracker;
    Checker& c;
    const Node* enclosingDeclaration;
    bool inObjectTypeLiteral = false;
    bool allowUniqueESSymbolType = false;
    /// What is inside was reported as a whole already.
    bool suppressInferenceFallback = false;
    /// In a value that a pattern takes apart: "const { a } = { a: [1] }" has no error for the array.
    bool inDestructuredValue = false;
    std::size_t approximateLength = 0;
    bool truncating = false;
    std::unordered_set<std::uint32_t> visitedTypes;
    std::unordered_map<std::uint64_t, int> symbolDepth;
    const TypeVec* inferTypeParameters = nullptr;
    TypeMapper* mapper = nullptr;
    /// What the type is written for: it cannot be "typeof" itself.
    const Symbol* declaredSymbol = nullptr;
    /// The parameters of the signatures around.
    std::vector<const SymbolVec*> scopes;

    TypeSerializer(DeclarationTracker& t, const Node* enclosing) : tracker(t), c(t.c), enclosingDeclaration(enclosing) {}

    // types
    bool checkTruncationLength();
    void typeToTypeNode(Type* type);
    void typesToTypeNodes(const TypeVec* types);
    void conditionalTypeToTypeNode(ConditionalType* type);
    void typeToTypeNodeOrCircularityElision(Type* type);
    void createMappedTypeNodeFromType(MappedType* type);
    void createAnonymousTypeNode(Type* type);
    bool isTypeOfFunctionWritten(Type* type, Symbol*& symbol);
    template <class Transform>
    void visitAndTransformType(Type* type, Transform transform);
    void createTypeNodeFromObjectType(Type* type);
    void typeReferenceToTypeNode(Type* type);
    void createTypeNodesFromResolvedType(const ResolvedMembers* resolved);
    bool indexInfoToComputedNames(const IndexInfo* info);
    void addPropertyToElementList(Symbol* propertySymbol);
    void symbolToTypeNode(Symbol* symbol, std::uint32_t meaning);
    void trackComputedName(Node* accessExpression, const Node* enclosing);
    void trackComputedNamesIn(Node* node);
    void signatureToSignatureDeclaration(Signature* signature);
    void typeParameterToDeclaration(Type* type);
    void symbolToParameterDeclaration(Symbol* parameterSymbol);
    void serializeTypeForDeclaration(Node* declaration, Type* type, Symbol* symbol);
    void serializeReturnTypeForSignature(Signature* signature);
    // type nodes of the source
    Type* getTypeOfReusableNode(Node* node);
    void visitExistingNode(Node* node);
    bool trackExistingEntityName(Node* name, std::uint32_t meaning);
    // types as the syntax shows them
    PseudoType fromExpression(Node* node);
    PseudoType fromDeclaration(Node* node);
    PseudoType fromReturn(Node* function);
    bool requiresAddingImplicitUndefined(Node* parameter);
    bool pseudoTypeEquivalentToType(const PseudoType& pseudo, Type* type, bool reportErrors);
    bool signatureEquivalentToType(Node* function, Type* type, bool reportErrors);
    void pseudoTypeToNode(const PseudoType& pseudo, Type* type);
    void pseudoSignatureToNode(Node* function, Type* type);
    void reportInferenceFallback(Node* node)
    {
        if (!suppressInferenceFallback)
            tracker.reportInferenceFallback(node);
    }
    void reportPseudoType(const PseudoType& pseudo)
    {
        if (pseudo.errorNodes.empty() && pseudo.node)
            tracker.reportInferenceFallback(pseudo.node);
        for (Node* node : pseudo.errorNodes)
            tracker.reportInferenceFallback(node);
    }
};

// ------------------------------------------------------------------ types ---

bool TypeSerializer::checkTruncationLength()
{
    if (!truncating && approximateLength > kMaximumLength) {
        truncating = true;
        tracker.reportTruncationError();
    }
    return truncating;
}

void TypeSerializer::typesToTypeNodes(const TypeVec* types)
{
    if (!types || checkTruncationLength())
        return;
    for (Type* const type : TypeVec(*types)) {
        approximateLength += 2;
        typeToTypeNode(type);
    }
}

void TypeSerializer::typeToTypeNode(Type* type)
{
    const Restore<bool> restoreUnique(allowUniqueESSymbolType);
    const Restore<bool> restoreLiteral(inObjectTypeLiteral);
    if (!type)
        return;
    type = c.getReducedType(type);
    approximateLength += 6;
    if (type->flags & TypeFlags::Any)
        return typesToTypeNodes(type->aliasTypeArguments);
    if ((type->flags & TypeFlags::EnumLike) && !(type->flags & TypeFlags::Boolean))
        return symbolToTypeNode(type->symbol->flags & SymbolFlags::EnumMember ? c.getParentOfSymbol(type->symbol) : type->symbol,
                                SymbolFlags::Type);
    if (type->flags & TypeFlags::StringLiteral) {
        approximateLength += str(static_cast<LiteralType*>(type)->stringValue).size();
        return;
    }
    if (type->flags & TypeFlags::UniqueESSymbol) {
        if (allowUniqueESSymbolType)
            return;
        if (c.isValueSymbolAccessible(type->symbol, enclosingDeclaration))
            return symbolToTypeNode(type->symbol, SymbolFlags::Value);
        return tracker.reportInaccessible("unique symbol");
    }
    if ((type->flags & (TypeFlags::Unknown | TypeFlags::String | TypeFlags::Number | TypeFlags::BigInt | TypeFlags::Literal |
                        TypeFlags::Void | TypeFlags::Undefined | TypeFlags::Null | TypeFlags::Never | TypeFlags::ESSymbol |
                        TypeFlags::NonPrimitive)) ||
        ((type->flags & TypeFlags::Boolean) && !type->aliasSymbol))
        return;
    if (c.isThisTypeParameter(type)) {
        if (inObjectTypeLiteral)
            tracker.reportInaccessible("this");
        return;
    }
    if (type->aliasSymbol && c.isTypeSymbolAccessible(type->aliasSymbol, enclosingDeclaration)) {
        typesToTypeNodes(type->aliasTypeArguments);
        if (!isReservedMemberName(type->aliasSymbol->escapedName) || (type->aliasSymbol->flags & SymbolFlags::Class))
            symbolToTypeNode(type->aliasSymbol, SymbolFlags::Type);
        return;
    }
    if ((type->flags & TypeFlags::Object) && (type->objectFlags & ObjectFlags::Reference)) {
        if (static_cast<TypeReference*>(type)->node)
            return visitAndTransformType(type, [this](Type* t) { typeReferenceToTypeNode(t); });
        return typeReferenceToTypeNode(type);
    }
    if ((type->flags & TypeFlags::TypeParameter) ||
        ((type->flags & TypeFlags::Object) && (type->objectFlags & ObjectFlags::ClassOrInterface))) {
        if ((type->flags & TypeFlags::TypeParameter) && inferTypeParameters && c.containsType(*inferTypeParameters, type)) {
            Type* const constraint = c.getConstraintOfTypeParameter(type);
            Type* const inferred = constraint ? c.getInferredTypeParameterConstraint(static_cast<TypeParameter*>(type),
                                                                                      /*omitTypeReferences*/ true)
                                              : nullptr;
            if (constraint && (!inferred || !c.isTypeIdenticalTo(constraint, inferred)))
                typeToTypeNode(constraint);
            return;
        }
        if (type->symbol)
            symbolToTypeNode(type->symbol, SymbolFlags::Type);
        return;
    }
    if ((type->flags & TypeFlags::Union) && static_cast<UnionType*>(type)->origin)
        type = static_cast<UnionType*>(type)->origin;
    if (type->flags & TypeFlags::UnionOrIntersection)
        return typesToTypeNodes(&static_cast<UnionOrIntersectionType*>(type)->types);
    if ((type->flags & TypeFlags::Object) && (type->objectFlags & (ObjectFlags::Anonymous | ObjectFlags::Mapped)))
        return createAnonymousTypeNode(type);
    if (type->flags & TypeFlags::Index)
        return typeToTypeNode(static_cast<IndexType*>(type)->type);
    if (type->flags & TypeFlags::TemplateLiteral)
        return typesToTypeNodes(&static_cast<TemplateLiteralType*>(type)->types);
    if (type->flags & TypeFlags::StringMapping)
        return typeToTypeNode(static_cast<StringMappingType*>(type)->type);
    if (type->flags & TypeFlags::IndexedAccess) {
        typeToTypeNode(static_cast<IndexedAccessType*>(type)->objectType);
        return typeToTypeNode(static_cast<IndexedAccessType*>(type)->indexType);
    }
    if (type->flags & TypeFlags::Conditional)
        return visitAndTransformType(type, [this](Type* t) { conditionalTypeToTypeNode(static_cast<ConditionalType*>(t)); });
    if (type->flags & TypeFlags::Substitution)
        typeToTypeNode(static_cast<SubstitutionType*>(type)->baseType);
}

void TypeSerializer::conditionalTypeToTypeNode(ConditionalType* type)
{
    typeToTypeNode(type->checkType);
    {
        const Restore<const TypeVec*> restoreInfer(inferTypeParameters);
        inferTypeParameters = type->root->inferTypeParameters;
        typeToTypeNode(type->extendsType);
    }
    typeToTypeNodeOrCircularityElision(c.getTrueTypeFromConditionalType(type));
    typeToTypeNodeOrCircularityElision(c.getFalseTypeFromConditionalType(type));
}

void TypeSerializer::typeToTypeNodeOrCircularityElision(Type* type)
{
    if (!(type->flags & TypeFlags::Union))
        return typeToTypeNode(type);
    if (visitedTypes.count(type->id))
        return tracker.reportCyclicStructureError();
    visitAndTransformType(type, [this](Type* t) { typeToTypeNode(t); });
}

void TypeSerializer::createMappedTypeNodeFromType(MappedType* type)
{
    if (c.isMappedTypeWithKeyofConstraintDeclaration(type))
        typeToTypeNode(c.getModifiersTypeFromMappedType(type));
    else
        typeToTypeNode(c.getConstraintTypeFromMappedType(type));
    if (type->declaration->expression)
        typeToTypeNode(c.getNameTypeFromMappedType(type));
    const bool includesOptional = (c.getMappedTypeModifiers(type) & MappedTypeModifiers::IncludeOptional) != 0;
    typeToTypeNode(c.removeMissingType(c.getTemplateTypeFromMappedType(type), includesOptional));
}

/// A static method or a function that is not local is written as "typeof f". "symbol" becomes the one to name: the variable
/// for the function in "const f = () => 1".
bool TypeSerializer::isTypeOfFunctionWritten(Type* type, Symbol*& symbol)
{
    symbol = type->symbol;
    const auto isTopLevel = [](const Node* d) {
        return d->parent && (d->parent->kind == Kind::SourceFile || d->parent->kind == Kind::ModuleBlock);
    };
    const bool isStaticMethodSymbol =
        (symbol->flags & SymbolFlags::Method) && std::any_of(symbol->declarations.begin(), symbol->declarations.end(), isStatic);
    const bool isNonLocalFunctionSymbol =
        (symbol->flags & SymbolFlags::Function) &&
        (symbol->parent || std::any_of(symbol->declarations.begin(), symbol->declarations.end(), isTopLevel));
    if (!isStaticMethodSymbol && !isNonLocalFunctionSymbol) {
        const Node* const variable =
            (symbol->flags & SymbolFlags::Function) && symbol->valueDeclaration ? symbol->valueDeclaration->parent : nullptr;
        if (!variable || variable->kind != Kind::VariableDeclaration || variable->name->kind != Kind::Identifier ||
            variable->parent->kind != Kind::VariableDeclarationList || !isTopLevel(variable->parent->parent) ||
            variable->parent->parent->kind != Kind::VariableStatement || !symbol->valueDeclaration->parent)
            return false;
        symbol = c.getSymbolOfDeclaration(variable);
    }
    return c.isValueSymbolAccessible(symbol, enclosingDeclaration);
}

void TypeSerializer::createAnonymousTypeNode(Type* type)
{
    Symbol* const symbol = type->symbol;
    const auto fromObjectType = [this](Type* t) { createTypeNodeFromObjectType(t); };
    if (!symbol) {
        if (!(type->objectFlags & ObjectFlags::ReverseMapped))
            createTypeNodeFromObjectType(type);
        else if (!visitedTypes.count(type->id))
            visitAndTransformType(type, fromObjectType);
        return;
    }
    if ((type->objectFlags & ObjectFlags::InstantiationExpressionType) && !(type->objectFlags & ObjectFlags::Mapped)) {
        Node* const existing = static_cast<ObjectType*>(type)->node;
        if (existing && existing->kind == Kind::TypeQuery && getTypeOfReusableNode(existing) == type)
            return visitExistingNode(existing);
        if (!visitedTypes.count(type->id))
            visitAndTransformType(type, fromObjectType);
        return;
    }
    const bool isInstance = (symbol->flags & SymbolFlags::Class) &&
                            (type == c.getDeclaredTypeOfClassOrInterface(symbol) ||
                             ((type->flags & TypeFlags::Object) && (type->objectFlags & ObjectFlags::IsClassInstanceClone)));
    const std::uint32_t meaning = isInstance ? SymbolFlags::Type : SymbolFlags::Value;
    const Node* const declaration = symbol->valueDeclaration;
    const auto isClassToExpand = [&]() {
        return declaration && isClassLike(declaration) &&
               (declaration->kind != Kind::ClassDeclaration ||
                c.isSymbolAccessible(symbol, enclosingDeclaration, meaning, false).accessibility !=
                    Checker::SymbolAccessibility::Accessible);
    };
    if (((symbol->flags & SymbolFlags::Class) && !c.getBaseTypeVariableOfClass(symbol) && !isClassToExpand()) ||
        (symbol->flags & (SymbolFlags::Enum | SymbolFlags::ValueModule)))
        return symbolToTypeNode(symbol, meaning);
    Symbol* function = nullptr;
    if (isTypeOfFunctionWritten(type, function) && function != declaredSymbol)
        return symbolToTypeNode(function, SymbolFlags::Value);
    if (visitedTypes.count(type->id)) {
        // The type is inside itself: only an alias can say so.
        if (Symbol* const typeAlias = getTypeAliasForTypeLiteral(c, type))
            symbolToTypeNode(typeAlias, SymbolFlags::Type);
        return;
    }
    visitAndTransformType(type, fromObjectType);
}

/// Runs "transform" while the type counts as visited, and stops where one symbol is too deep inside itself.
template <class Transform>
void TypeSerializer::visitAndTransformType(Type* type, Transform transform)
{
    if (checkTruncationLength())
        return;
    const bool isObject = (type->flags & TypeFlags::Object) != 0;
    // Types that were inferred in reverse can grow at each step, so that none is inside itself.
    int notCounted = 0;
    int& reverseMappedDepth =
        isObject && (type->objectFlags & ObjectFlags::ReverseMapped)
            ? symbolDepth[(std::uint64_t(1) << 40) |
                          static_cast<MappedType*>(static_cast<ReverseMappedType*>(type)->mappedType)->declaration->id]
            : notCounted;
    if (reverseMappedDepth >= 100) {
        truncating = true;
        return tracker.reportTruncationError();
    }
    const Restore<int> restoreDepth(reverseMappedDepth);
    ++reverseMappedDepth;
    const bool isConstructorObject = isObject && (type->objectFlags & ObjectFlags::Anonymous) && type->symbol &&
                                     (type->symbol->flags & SymbolFlags::Class);
    std::uint64_t id = 0;
    if (isObject && (type->objectFlags & ObjectFlags::Reference) && static_cast<TypeReference*>(type)->node)
        id = (std::uint64_t(1) << 40) | static_cast<TypeReference*>(type)->node->id;
    else if (type->flags & TypeFlags::Conditional)
        id = (std::uint64_t(1) << 40) | static_cast<ConditionalType*>(type)->root->node->id;
    else if (type->symbol)
        id = (std::uint64_t(isConstructorObject ? 3 : 2) << 40) | type->symbol->id;
    int depth = 0;
    if (id) {
        depth = symbolDepth[id];
        if (depth > 10)
            return;
        symbolDepth[id] = depth + 1;
    }
    visitedTypes.insert(type->id);
    transform(type);
    visitedTypes.erase(type->id);
    if (id)
        symbolDepth[id] = depth;
}

void TypeSerializer::createTypeNodeFromObjectType(Type* type)
{
    if (c.isGenericMappedType(type) ||
        ((type->objectFlags & ObjectFlags::Mapped) && static_cast<MappedType*>(type)->containsError))
        return createMappedTypeNodeFromType(static_cast<MappedType*>(type));
    const ResolvedMembers* const resolved = c.resolveStructuredTypeMembers(type);
    const SignatureVec callSignatures = resolved->callSignatures, constructSignatures = resolved->constructSignatures;
    if (c.getPropertiesOfMembers(resolved).empty() && resolved->indexInfos.empty() &&
        callSignatures.size() + constructSignatures.size() <= 1) {
        for (Signature* signature : callSignatures)
            signatureToSignatureDeclaration(signature);
        for (Signature* signature : constructSignatures)
            signatureToSignatureDeclaration(signature);
        return;
    }
    inObjectTypeLiteral = true;
    createTypeNodesFromResolvedType(resolved);
}

void TypeSerializer::typeReferenceToTypeNode(Type* type)
{
    InterfaceType* const target = c.getTargetOfReference(type);
    const TypeVec typeArguments = c.getTypeArguments(type);
    if (target == c.globalArrayType || target == c.globalReadonlyArrayType)
        return typeToTypeNode(typeArguments[0]);
    if (target->objectFlags & ObjectFlags::Tuple) {
        const auto* const tuple = static_cast<TupleType*>(target);
        const std::size_t count = std::min(typeArguments.size(), std::size_t(c.getTypeReferenceArity(type)));
        for (std::size_t i = 0; i < count && !checkTruncationLength(); ++i)
            typeToTypeNode(c.removeMissingType(typeArguments[i], (tuple->elementFlags[i] & ElementFlags::Optional) != 0));
        return;
    }
    const Node* const declaration = type->symbol->valueDeclaration;
    if (declaration && isClassLike(declaration) && !c.isValueSymbolAccessible(type->symbol, enclosingDeclaration))
        return createAnonymousTypeNode(type);

    std::size_t i = 0;
    if (const TypeVec* const outerTypeParameters = target->outerTypeParameters) {
        const std::size_t length = outerTypeParameters->size();
        while (i < length) {
            // The arguments for the type parameters of one container; nothing where they are the parameters themselves.
            const std::size_t start = i;
            const auto parentAt = [&](std::size_t index) {
                return c.getParentSymbolOfTypeParameter(static_cast<TypeParameter*>((*outerTypeParameters)[index]));
            };
            Symbol* const parent = parentAt(i);
            do {
                ++i;
            } while (i < length && parentAt(i) == parent);
            if (!std::equal(outerTypeParameters->begin() + std::ptrdiff_t(start), outerTypeParameters->begin() + std::ptrdiff_t(i),
                            typeArguments.begin() + std::ptrdiff_t(start))) {
                const TypeVec slice(typeArguments.begin() + std::ptrdiff_t(start), typeArguments.begin() + std::ptrdiff_t(i));
                typesToTypeNodes(&slice);
                symbolToTypeNode(parent, SymbolFlags::Type);
            }
        }
    }
    if (!typeArguments.empty()) {
        const std::size_t count =
            target->typeParameters ? std::min(target->typeParameters->size(), typeArguments.size()) : 0;
        if (count > i) {
            const TypeVec slice(typeArguments.begin() + std::ptrdiff_t(i), typeArguments.begin() + std::ptrdiff_t(count));
            typesToTypeNodes(&slice);
        }
    }
    symbolToTypeNode(type->symbol, SymbolFlags::Type);
}

void TypeSerializer::createTypeNodesFromResolvedType(const ResolvedMembers* resolved)
{
    if (checkTruncationLength())
        return;
    const SignatureVec callSignatures = resolved->callSignatures, constructSignatures = resolved->constructSignatures;
    for (Signature* signature : callSignatures)
        signatureToSignatureDeclaration(signature);
    for (Signature* signature : constructSignatures)
        signatureToSignatureDeclaration(signature);
    const IndexInfoVec indexInfos = resolved->indexInfos;
    for (IndexInfo* info : indexInfos) {
        if (indexInfoToComputedNames(info))
            continue;
        typeToTypeNode(info->keyType);
        typeToTypeNode(info->type);
    }
    const SymbolVec properties = c.getPropertiesOfMembers(resolved);
    for (Symbol* property : properties) {
        if (property->flags & SymbolFlags::Prototype)
            continue;
        if (c.getDeclarationModifierFlagsFromSymbol(property) & (ModifierFlags::Private | ModifierFlags::Protected))
            tracker.reportPrivateInBaseOfClassExpression(symbolName(property));
        else if (isPrivateIdentifierClassElementDeclaration(property->valueDeclaration))
            tracker.reportPrivateInBaseOfClassExpression(symbolName(property));
        if (checkTruncationLength())
            return;
        addPropertyToElementList(property);
    }
}

/// The names of "[a.b]": the first of them must be known where the type is written.
void TypeSerializer::trackComputedName(Node* accessExpression, const Node* enclosing)
{
    Node* const firstIdentifier = getFirstIdentifier(accessExpression);
    if (!firstIdentifier || firstIdentifier->kind != Kind::Identifier)
        return;
    constexpr std::uint32_t meaning = SymbolFlags::Value | SymbolFlags::ExportValue;
    Symbol* name = enclosing ? c.resolveName(enclosing, firstIdentifier->text, meaning, nullptr, /*isUse*/ true) : nullptr;
    if (!name)
        name = c.resolveName(firstIdentifier, firstIdentifier->text, meaning, nullptr, /*isUse*/ true);
    if (name)
        tracker.trackSymbol(name, enclosing, SymbolFlags::Value);
}

/// An index signature that comes from names such as "[a.b]" is written as these names, when all of them can be written.
bool TypeSerializer::indexInfoToComputedNames(const IndexInfo* info)
{
    const auto isSerializable = [&](const Node* component) {
        if (!component->name || component->name->kind != Kind::ComputedPropertyName ||
            !isEntityNameExpression(component->name->expression))
            return false;
        // (Only a question: "trackComputedName" makes the name visible.)
        const Symbol* const symbol = c.resolveName(enclosingDeclaration, getFirstIdentifier(component->name->expression)->text,
                                                   SymbolFlags::Value | SymbolFlags::ExportValue, nullptr, /*isUse*/ false);
        return symbol && c.hasVisibleDeclarations(symbol, nullptr);
    };
    if (info->components.empty() || !enclosingDeclaration ||
        !std::all_of(info->components.begin(), info->components.end(), isSerializable))
        return false;
    for (Node* component : info->components) {
        if (c.hasLateBindableName(component))
            continue;
        trackComputedName(component->name->expression, enclosingDeclaration);
        typeToTypeNode(c.getTypeOfSymbol(component->symbol));
    }
    return true;
}

void TypeSerializer::addPropertyToElementList(Symbol* propertySymbol)
{
    Type* const propertyType = c.getNonMissingTypeOfSymbol(propertySymbol);
    bool isLateBoundName = false;
    if (isKnownSymbolName(propertySymbol->escapedName)) {
        if (propertySymbol->declarations.empty()) {
            tracker.reportNonSerializableProperty(c.symbolToString(propertySymbol));
        } else if (Node* const declaration = propertySymbol->declarations[0]; c.hasLateBindableName(declaration)) {
            isLateBoundName = true;
            trackComputedName(getNameOfDeclaration(declaration)->expression, enclosingDeclaration);
        }
    }
    {
        // The name is as it is seen from where the property is declared.
        Type* const nameType = c.getSymbolLinks(propertySymbol).property.read().nameType;
        const Restore<const Node*> restoreEnclosing(enclosingDeclaration);
        if (nameType && (nameType->flags & TypeFlags::EnumLiteral)) {
            // (It is written as a number or a string where the enum has no name.)
            if (c.isValueSymbolAccessible(nameType->symbol, enclosingDeclaration))
                symbolToTypeNode(nameType->symbol, SymbolFlags::Value);
        } else if (nameType && (nameType->flags & TypeFlags::UniqueESSymbol) && !isLateBoundName) {
            if (propertySymbol->valueDeclaration)
                enclosingDeclaration = propertySymbol->valueDeclaration;
            else if (!propertySymbol->declarations.empty())
                enclosingDeclaration = propertySymbol->declarations[0];
            symbolToTypeNode(nameType->symbol, SymbolFlags::Value);
        }
    }
    approximateLength += symbolName(propertySymbol).size() + 1;

    if (propertySymbol->flags & SymbolFlags::Accessor) {
        Type* const writeType = c.getWriteTypeOfSymbol(propertySymbol);
        if (!isErrorType(c, propertyType) && !isErrorType(c, writeType)) {
            const Node* const propDeclaration = getDeclarationOfKind(propertySymbol, Kind::PropertyDeclaration);
            const bool isInClass = propertySymbol->parent && (propertySymbol->parent->flags & SymbolFlags::Class);
            if (propertyType != writeType || (isInClass && !propDeclaration)) {
                if (Node* const getter = getDeclarationOfKind(propertySymbol, Kind::GetAccessor))
                    signatureToSignatureDeclaration(c.getSignatureFromDeclaration(getter));
                if (Node* const setter = getDeclarationOfKind(propertySymbol, Kind::SetAccessor))
                    signatureToSignatureDeclaration(c.getSignatureFromDeclaration(setter));
                return;
            }
        }
    }
    if ((propertySymbol->flags & (SymbolFlags::Function | SymbolFlags::Method)) &&
        !((propertyType->flags & TypeFlags::Object) && !c.getPropertiesOfObjectType(propertyType).empty()) &&
        !c.isReadonlySymbol(propertySymbol)) {
        const SignatureVec signatures = c.getSignaturesOfType(
            c.filterType(propertyType, [](Type* t) { return !(t->flags & TypeFlags::Undefined); }), SignatureKind::Call);
        for (Signature* signature : signatures)
            signatureToSignatureDeclaration(signature);
        if (!signatures.empty() || !(propertySymbol->flags & SymbolFlags::Optional))
            return;
    }
    Node* const declaration = propertySymbol->valueDeclaration        ? propertySymbol->valueDeclaration
                              : !propertySymbol->declarations.empty() ? propertySymbol->declarations[0]
                                                                      : nullptr;
    serializeTypeForDeclaration(declaration, propertyType, propertySymbol);
}

void TypeSerializer::symbolToTypeNode(Symbol* symbol, std::uint32_t meaning)
{
    if (!(symbol->flags & SymbolFlags::TypeParameter))
        if (!tracker.trackSymbol(symbol, enclosingDeclaration, meaning))
            tracker.checkModuleSpecifier(symbol, enclosingDeclaration, meaning);
    approximateLength += symbolName(symbol).size() + 1;
}

// ------------------------------------------------------------------ signatures ---

void TypeSerializer::signatureToSignatureDeclaration(Signature* signature)
{
    std::vector<SymbolVec> expanded = c.getExpandedParameters(signature, /*skipUnionExpanding*/ true);
    const SymbolVec expandedParams = expanded.empty() ? signature->parameters : std::move(expanded[0]);
    const Restore<TypeMapper*> restoreMapper(mapper);
    if (signature->mapper)
        mapper = signature->mapper;
    scopes.push_back(&expandedParams);
    if (signature->typeParameters)
        for (Type* parameter : *signature->typeParameters)
            typeParameterToDeclaration(parameter);
    if (signature->thisParameter)
        symbolToParameterDeclaration(signature->thisParameter);
    for (Symbol* parameter : expandedParams)
        symbolToParameterDeclaration(parameter);
    if (!signature->declaration || signature->declaration->kind != Kind::SetAccessor)
        serializeReturnTypeForSignature(signature);
    scopes.pop_back();
}

void TypeSerializer::typeParameterToDeclaration(Type* type)
{
    if (Type* const constraint = c.getConstraintOfTypeParameter(type)) {
        Node* const written = c.getConstraintDeclaration(type);
        if (written && getTypeOfReusableNode(written) == constraint)
            visitExistingNode(written);
        else
            typeToTypeNode(constraint);
    }
    if (Type* const defaultType = c.getDefaultFromTypeParameter(type))
        typeToTypeNode(defaultType);
}

/// The names in brackets anywhere in the name of a parameter, also in default values, which are not written.
void TypeSerializer::trackComputedNamesIn(Node* node)
{
    if (node->kind == Kind::ComputedPropertyName && c.isLateBindableName(node))
        trackComputedName(node->expression, enclosingDeclaration);
    forEachChild(node, [this](Node* child) { return trackComputedNamesIn(child), false; });
}

void TypeSerializer::symbolToParameterDeclaration(Symbol* parameterSymbol)
{
    Node* const declaration = getDeclarationOfKind(parameterSymbol, Kind::Parameter);
    Type* type = c.getTypeOfSymbol(parameterSymbol);
    if (declaration && c.requiresAddingImplicitUndefined(declaration, enclosingDeclaration))
        type = c.getOptionalType(type);
    serializeTypeForDeclaration(declaration, type, parameterSymbol);
    if (declaration && declaration->name)
        trackComputedNamesIn(declaration->name);
}

void TypeSerializer::serializeTypeForDeclaration(Node* declaration, Type* type, Symbol* symbol)
{
    const Restore<bool> restoreUnique(allowUniqueESSymbolType);
    if ((type->flags & TypeFlags::UniqueESSymbol) && type->symbol == symbol &&
        (!enclosingDeclaration ||
         std::any_of(symbol->declarations.begin(), symbol->declarations.end(), [&](const Node* d) {
             return getSourceFileOfNode(d) == getSourceFileOfNode(enclosingDeclaration);
         })))
        allowUniqueESSymbolType = true;
    if (!declaration || !enclosingDeclaration)
        return typeToTypeNode(type);
    PseudoType pseudo = fromDeclaration(declaration);
    const Restore<bool> restoreSuppress(suppressInferenceFallback), restoreDestructured(inDestructuredValue);
    if (declaration->kind == Kind::VariableDeclaration && isBindingPattern(declaration->name))
        inDestructuredValue = true;
    // (Of "f.x = 1" more is said only for f["x"].)
    if (declaration->kind == Kind::BinaryExpression && !pseudo.node)
        suppressInferenceFallback = true;
    if (inDestructuredValue && declaration->kind == Kind::PropertyAssignment) {
        const Node* const value = skipToLiteral(declaration->initializer);
        if (value->kind == Kind::ArrayLiteralExpression || value->kind == Kind::ObjectLiteralExpression)
            return typeToTypeNode(type);
        if (pseudo.form == PseudoType::NoResult && declaration->initializer->kind == Kind::ParenthesizedExpression)
            pseudo.node = declaration->initializer;
    }
    if (pseudo.form == PseudoType::Inferred || pseudo.form == PseudoType::NoResult) {
        if (!suppressInferenceFallback)
            reportPseudoType(pseudo);
        if (pseudo.form == PseudoType::Inferred)
            suppressInferenceFallback = true;
        return typeToTypeNode(type);
    }
    // (The type node of a parameter is no reason for an error here.)
    if (pseudoTypeEquivalentToType(pseudo, type, !suppressInferenceFallback && pseudo.form != PseudoType::Direct))
        return pseudoTypeToNode(pseudo, type);
    typeToTypeNode(type);
}

void TypeSerializer::serializeReturnTypeForSignature(Signature* signature)
{
    Type* const returnType = c.getReturnTypeOfSignature(signature);
    TypePredicate* const predicate = c.getTypePredicateOfSignature(signature);
    Node* const declaration = signature->declaration;
    const Restore<bool> restoreSuppress(suppressInferenceFallback), restoreDestructured(inDestructuredValue);
    inDestructuredValue = false;
    if (enclosingDeclaration && isFunctionLike(declaration)) {
        Node* const written = getEffectiveReturnTypeNode(declaration);
        if (written && !isErrorType(c, returnType) && getTypeOfReusableNode(written) == returnType &&
            (written->kind == Kind::TypePredicate) == (predicate != nullptr) &&
            (!predicate || !written->type || getTypeOfReusableNode(written->type) == predicate->type))
            return visitExistingNode(written);
        if (!written && predicate) {
            reportInferenceFallback(declaration);
        } else if (!written) {
            const PseudoType pseudo = isAccessor(declaration) ? fromDeclaration(declaration) : fromReturn(declaration);
            if (pseudo.form == PseudoType::Inferred || pseudo.form == PseudoType::NoResult) {
                if (!suppressInferenceFallback)
                    reportPseudoType(pseudo);
            } else if (pseudoTypeEquivalentToType(pseudo, returnType, !suppressInferenceFallback)) {
                return pseudoTypeToNode(pseudo, returnType);
            }
        }
    }
    suppressInferenceFallback = true;
    typeToTypeNode(predicate ? predicate->type : returnType);
}

// ------------------------------------------------------------------ type nodes of the source ---

/// The type of a node, or null when it is another one here, because of a type argument of the signature around it.
Type* TypeSerializer::getTypeOfReusableNode(Node* node)
{
    Type* const type = c.getTypeFromTypeNode(node);
    return mapper && c.instantiateType(type, mapper) != type ? nullptr : type;
}

/// True when the first name of an entity name means here what it means where it is written, and can be reached from here.
bool TypeSerializer::trackExistingEntityName(Node* name, std::uint32_t meaning)
{
    Node* const leftmost = getFirstIdentifier(name);
    if (!leftmost || leftmost->kind != Kind::Identifier || isThisIdentifier(leftmost))
        return true;
    Symbol* symbol = c.resolveEntityName(leftmost, meaning, /*ignoreErrors*/ true, /*dontResolveAlias*/ true);
    if (symbol && (symbol->flags & SymbolFlags::TypeParameter))
        return true;
    if (symbol)
        symbol = c.getExportSymbolOfValueSymbolIfExported(symbol);
    if (meaning & SymbolFlags::Value)
        for (auto scope = scopes.rbegin(); scope != scopes.rend(); ++scope)
            for (const Symbol* parameter : **scope)
                if (parameter->escapedName == leftmost->text)
                    return symbol && symbol->valueDeclaration == parameter->valueDeclaration;
    Symbol* const here = c.resolveEntityName(leftmost, meaning, true, true, enclosingDeclaration);
    if (here == c.unknownSymbol || (!here && symbol) ||
        (here && symbol && !c.getSymbolIfSameReference(c.getExportSymbolOfValueSymbolIfExported(here), symbol)))
        return false;
    symbol = here;
    if (!symbol || ((symbol->flags & SymbolFlags::FunctionScopedVariable) && symbol->valueDeclaration &&
                    isPartOfParameterDeclaration(symbol->valueDeclaration)))
        return true;
    if (c.isSymbolAccessible(symbol, enclosingDeclaration, meaning, false).accessibility !=
        Checker::SymbolAccessibility::Accessible) {
        reportInferenceFallback(name);
        return false;
    }
    tracker.trackSymbol(symbol, enclosingDeclaration, meaning);
    return true;
}

void TypeSerializer::visitExistingNode(Node* node)
{
    const auto fromType = [&] {
        Type* const type = c.getTypeFromTypeNode(node);
        typeToTypeNode(mapper ? c.instantiateType(type, mapper) : type);
    };
    switch (node->kind) {
        case Kind::TypeReference:
        case Kind::TypeQuery: {
            if (node->name->kind == Kind::ImportType)
                break;
            if (node->kind == Kind::TypeReference) {
                if (isConstTypeReference(node))
                    return;
                Symbol* const symbol = c.resolveEntityName(node->name, SymbolFlags::Type, /*ignoreErrors*/ true);
                if (symbol && (symbol->flags & SymbolFlags::TypeParameter) && mapper &&
                    c.getMappedType(c.getDeclaredTypeOfSymbol(symbol), mapper) != c.getDeclaredTypeOfSymbol(symbol))
                    return fromType();
            }
            const std::uint32_t meaning =
                node->kind == Kind::TypeQuery ? SymbolFlags::Value | SymbolFlags::ExportValue
                                              : std::uint32_t(node->name->kind == Kind::QualifiedName ? SymbolFlags::Namespace
                                                                                                      : SymbolFlags::Type);
            if (!trackExistingEntityName(node->name, meaning))
                return fromType();
            for (Node* argument : node->typeArguments())
                visitExistingNode(argument);
            return;
        }
        case Kind::TypeLiteral:
            // With a name that means something else here, "[a.b]", the whole literal is written from its type.
            for (const Node* member : node->list)
                if (member->name && member->name->kind == Kind::ComputedPropertyName && c.hasLateBindableName(member) &&
                    isEntityNameExpression(member->name->expression) &&
                    !trackExistingEntityName(member->name->expression, SymbolFlags::Value | SymbolFlags::ExportValue))
                    return fromType();
            break;
        case Kind::ThisType:
            if (!getTypeOfReusableNode(node))
                fromType();
            return;
        case Kind::TypeOperator:
            if (node->op == Kind::UniqueKeyword) {
                if (!isNodeDescendantOf(node, enclosingDeclaration))
                    fromType();
                return;
            }
            break;
        case Kind::ComputedPropertyName: return;  // (see the type literal)
        case Kind::FunctionType:
        case Kind::ConstructorType:
        case Kind::CallSignature:
        case Kind::ConstructSignature:
        case Kind::MethodSignature: {
            const Signature* const signature = c.getSignatureFromDeclaration(node);
            scopes.push_back(&signature->parameters);
            forEachChild(node, [this](Node* child) { return visitExistingNode(child), false; });
            scopes.pop_back();
            return;
        }
        default: break;
    }
    forEachChild(node, [this](Node* child) { return visitExistingNode(child), false; });
}

// ------------------------------------------------------------------ types as the syntax shows them ---

PseudoType TypeSerializer::fromExpression(Node* node)
{
    switch (node->kind) {
        case Kind::ParenthesizedExpression: return fromExpression(node->expression);
        case Kind::OmittedExpression: return {PseudoType::Keyword, nullptr, {}};
        case Kind::Identifier:
            if (str(node->text) == "undefined")
                return {PseudoType::Keyword, nullptr, {}};
            break;
        case Kind::ArrowFunction:
        case Kind::FunctionExpression: return {PseudoType::Signature, node, {}};
        case Kind::TypeAssertionExpression:
        case Kind::AsExpression:
            return isConstAssertion(node) ? fromExpression(node->expression) : PseudoType{PseudoType::Direct, node->type, {}};
        case Kind::NullKeyword: return {PseudoType::Keyword, node, {}};
        case Kind::TemplateExpression:
            if (c.isConstContext(node))
                break;
            return {PseudoType::Keyword, node, {}};
        case Kind::ArrayLiteralExpression:
            if (!c.isConstContext(node))
                return {PseudoType::Inferred, node, {node}};
            for (Node* element : node->list)
                if (element->kind == Kind::SpreadElement)
                    return {PseudoType::Inferred, node, {element}};
            return {PseudoType::Tuple, node, {}};
        case Kind::ObjectLiteralExpression: {
            PoolVector<Node*> errorNodes;
            for (Node* member : node->list) {
                if (member->kind == Kind::ShorthandPropertyAssignment || member->kind == Kind::SpreadAssignment)
                    errorNodes.push_back(member);
                else if (member->name && member->name->kind == Kind::ComputedPropertyName &&
                         !isPrimitiveLiteralValue(member->name->expression, /*includeBigInt*/ false))
                    errorNodes.push_back(member->name);
            }
            if (errorNodes.empty())
                return {PseudoType::Object, node, {}};
            return {PseudoType::Inferred, node, std::move(errorNodes)};
        }
        case Kind::ClassExpression: return {PseudoType::Inferred, node, {node}};
        default:
            if (isPrimitiveLiteralValue(node))
                return {PseudoType::Keyword, node, {}};
            break;
    }
    return {PseudoType::Inferred, node, {}};
}

PseudoType TypeSerializer::fromDeclaration(Node* node)
{
    switch (node->kind) {
        case Kind::BinaryExpression: {
            const Node* const target = node->expression;
            const Node* const name = target->kind == Kind::ElementAccessExpression ? skipParentheses(target->initializer) : nullptr;
            const bool isWritten = name && isStringLiteralLike(name) && isIdentifierText(str(name->text)) &&
                                   stringToKeyword(str(name->text)) == Kind::Identifier;
            return {PseudoType::NoResult, isWritten ? node : nullptr, {}};
        }
        // (A method that is written as a property has a function type, which is walked.)
        case Kind::MethodDeclaration:
        case Kind::MethodSignature: return {PseudoType::NoResult, nullptr, {}};
        case Kind::GetAccessor:
        case Kind::SetAccessor: {
            Node* const getter = getDeclarationOfKind(node->symbol, Kind::GetAccessor);
            Node* const setter = getDeclarationOfKind(node->symbol, Kind::SetAccessor);
            for (Node* const accessor : {getter, setter})
                if (Node* const annotated = accessor ? c.getAnnotatedAccessorTypeNode(accessor) : nullptr)
                    return {PseudoType::Direct, annotated, {}};
            if (!getter)
                return {PseudoType::NoResult, node, {}};
            PseudoType pseudo = fromReturn(getter);
            if (pseudo.form == PseudoType::Inferred && pseudo.errorNodes.empty()) {
                pseudo.errorNodes.push_back(getter);
                if (setter)
                    pseudo.errorNodes.push_back(setter);
            }
            return pseudo;
        }
        case Kind::BindingElement: {
            const Node* const root = walkUpBindingElementsAndPatterns(node);
            return {PseudoType::NoResult, root->kind == Kind::VariableDeclaration ? node : nullptr, {}};
        }
        case Kind::PropertyAssignment:
        case Kind::VariableDeclaration:
        case Kind::PropertyDeclaration:
        case Kind::PropertySignature:
        case Kind::Parameter: {
            if (Node* const type = getEffectiveTypeAnnotationNode(node))
                return {PseudoType::Direct, type, {}};
            if (node->parent->kind == Kind::SetAccessor)
                return fromDeclaration(node->parent);
            if (!node->initializer)
                break;
            if (isBindingPattern(node->name) && node->kind == Kind::VariableDeclaration) {
                const Kind value = skipToLiteral(node->initializer)->kind;
                const bool isLiteral = value == Kind::ObjectLiteralExpression || value == Kind::ArrayLiteralExpression;
                return {PseudoType::NoResult, isLiteral ? nullptr : node, {}};
            }
            if (isBindingPattern(node->name))
                return {PseudoType::Inferred, node->initializer, {node}};
            PseudoType pseudo = fromExpression(node->initializer);
            // (A constant may have the type of the template, which only the checker knows.)
            if (pseudo.form == PseudoType::Keyword && pseudo.node && pseudo.node->kind == Kind::TemplateExpression &&
                ((node->kind == Kind::VariableDeclaration && isVarConst(node)) ||
                 (node->kind == Kind::PropertyDeclaration && hasSyntacticModifier(node, ModifierFlags::Readonly))))
                break;
            // (What stands in a parameter is reported there and not inside again.)
            if (pseudo.form == PseudoType::Inferred && pseudo.errorNodes.empty()) {
                if (node->kind != Kind::Parameter)
                    break;
                pseudo.errorNodes.push_back(node);
            }
            return pseudo;
        }
        default: break;
    }
    return {PseudoType::NoResult, node, {}};
}

PseudoType TypeSerializer::fromReturn(Node* function)
{
    if (Node* const type = getEffectiveReturnTypeNode(function))
        return {PseudoType::Direct, type, {}};
    Node* const expression = getSingleReturnExpression(function);
    if (!expression)
        return {PseudoType::NoResult, function, {}};
    if (!isContextuallyTyped(expression))
        return fromExpression(expression);
    if (isAssertionExpression(expression) && !isConstTypeReference(expression->type))
        return {PseudoType::Direct, expression->type, {}};
    return {PseudoType::NoResult, function, {}};
}

/// A parameter with a default value and required ones after it can be given undefined, which its type must say.
bool TypeSerializer::requiresAddingImplicitUndefined(Node* parameter)
{
    return c.requiresAddingImplicitUndefined(parameter, parameter->parent);
}

bool TypeSerializer::signatureEquivalentToType(Node* function, Type* type, bool reportErrors)
{
    const SignatureVec signatures = c.getSignaturesOfType(type, SignatureKind::Call);
    if (signatures.size() != 1 || signatures[0]->declaration != function)
        return false;
    const bool isMethod = function->kind == Kind::MethodDeclaration;
    for (Node* parameter : function->list) {
        const PseudoType pseudo = fromDeclaration(parameter);
        bool isEqual = true;
        if (requiresAddingImplicitUndefined(parameter))
            isEqual = pseudo.form == PseudoType::Keyword ||
                      (pseudo.form == PseudoType::Direct &&
                       (canAddUndefined(pseudo.node) ||
                        c.maybeTypeOfKind(c.getTypeFromTypeNode(pseudo.node), TypeFlags::Undefined)));
        else if (pseudo.form != PseudoType::Direct)
            isEqual = pseudoTypeEquivalentToType(pseudo, c.getTypeOfSymbol(parameter->symbol), false);
        if (!isEqual) {
            if (reportErrors)
                tracker.reportInferenceFallback(parameter);
            return false;
        }
    }
    // (An error in what a method returns is said at the method.)
    const bool isEqual =
        (getEffectiveReturnTypeNode(function) || !c.getTypePredicateOfSignature(signatures[0])) &&
        pseudoTypeEquivalentToType(fromReturn(function), c.getReturnTypeOfSignature(signatures[0]), reportErrors && !isMethod);
    if (!isEqual && reportErrors && isMethod)
        tracker.reportInferenceFallback(function);
    return isEqual;
}

/// Compares what the syntax says with the type there is. The first difference is reported.
bool TypeSerializer::pseudoTypeEquivalentToType(const PseudoType& pseudo, Type* type, bool reportErrors)
{
    if (isErrorType(c, type))
        return true;
    Node* const node = pseudo.node;
    switch (pseudo.form) {
        case PseudoType::NoResult: return true;
        case PseudoType::Direct: {
            Type* const written = getTypeOfReusableNode(node);
            return written && (written == type || c.getTypeWithFacts(type, TypeFacts::NEUndefined) == written);
        }
        case PseudoType::Inferred: {
            Type* const expressionType = c.getRegularTypeOfLiteralType(c.getTypeOfExpression(node));
            type = c.getRegularTypeOfLiteralType(type);
            if (expressionType == type || c.getWidenedType(expressionType) == type)
                return true;
            if (reportErrors)
                reportPseudoType(pseudo);
            return false;
        }
        case PseudoType::Keyword: {
            const auto isKind = [&](Type* t) {
                if (!node)
                    return (t->flags & (TypeFlags::Undefined | TypeFlags::Any)) != 0;
                if (node->kind == Kind::NullKeyword)
                    return (t->flags & (TypeFlags::Null | TypeFlags::Any)) != 0;
                if (c.isConstContext(node))
                    return (t->flags & TypeFlags::Literal) != 0;
                const Node* const literal = node->kind == Kind::PrefixUnaryExpression ? node->expression : node;
                switch (literal->kind) {
                    case Kind::NumericLiteral: return (t->flags & TypeFlags::Number) != 0;
                    case Kind::BigIntLiteral: return (t->flags & TypeFlags::BigInt) != 0;
                    case Kind::TrueKeyword:
                    case Kind::FalseKeyword: return (t->flags & TypeFlags::Boolean) != 0;
                    default: return (t->flags & TypeFlags::String) != 0;
                }
            };
            return isKind(type) || isKind(c.getTypeWithFacts(type, TypeFacts::NEUndefined));
        }
        case PseudoType::Signature: return signatureEquivalentToType(node, type, reportErrors);
        case PseudoType::Tuple: {
            if (!c.isTupleType(type))
                return false;
            const TypeVec elementTypes = c.getTypeArguments(type);
            if (elementTypes.size() != node->list.size())
                return false;
            for (std::size_t i = 0; i < node->list.size(); ++i)
                if (!pseudoTypeEquivalentToType(fromExpression(node->list[i]), elementTypes[i], reportErrors))
                    return false;
            return true;
        }
        case PseudoType::Object: break;
    }
    if (!(type->flags & TypeFlags::Object) || type->symbol != node->symbol ||
        c.getPropertiesOfType(type).size() != node->list.size())
        return false;
    for (Node* member : node->list) {
        Symbol* const property = c.getPropertyOfType(type, c.getSymbolOfDeclaration(member)->escapedName);
        if (!property)
            return false;
        Type* const propertyType = member->kind == Kind::SetAccessor ? c.getWriteTypeOfSymbol(property) : c.getTypeOfSymbol(property);
        if (member->kind == Kind::MethodDeclaration) {
            if (!signatureEquivalentToType(member, propertyType, reportErrors))
                return false;
            continue;
        }
        PseudoType value = isAccessor(member) ? fromDeclaration(member) : fromExpression(member->initializer);
        if (value.form == PseudoType::Inferred && value.errorNodes.empty())
            value.errorNodes.push_back(member);
        if (!pseudoTypeEquivalentToType(value, propertyType, reportErrors))
            return false;
    }
    return true;
}

void TypeSerializer::pseudoSignatureToNode(Node* function, Type* type)
{
    const Restore<bool> restoreDestructured(inDestructuredValue);
    inDestructuredValue = false;
    Signature* const signature = c.getSignatureFromDeclaration(function);
    scopes.push_back(&signature->parameters);
    for (Node* typeParameter : function->typeParameters)
        visitExistingNode(typeParameter);
    for (Node* parameter : function->list) {
        trackComputedNamesIn(parameter->name);
        pseudoTypeToNode(fromDeclaration(parameter), c.getTypeOfSymbol(parameter->symbol));
    }
    const PseudoType pseudo = isAccessor(function) ? fromDeclaration(function) : fromReturn(function);
    Type* const returnType = type ? type : c.getReturnTypeOfSignature(signature);
    // The name in "() => a" is no reason for a type annotation of its own.
    if (pseudo.form == PseudoType::Inferred && pseudo.errorNodes.empty() && pseudo.node == function->body &&
        isEntityNameExpression(pseudo.node)) {
        tracker.reportInferenceFallback(function);
        typeToTypeNode(returnType);
    } else if (!isAccessor(function) && (pseudo.form == PseudoType::Inferred || pseudo.form == PseudoType::NoResult)) {
        const Restore<bool> restoreSuppress(suppressInferenceFallback);
        reportPseudoType(pseudo);
        suppressInferenceFallback = true;
        typeToTypeNode(returnType);
    } else {
        pseudoTypeToNode(pseudo, returnType);
    }
    scopes.pop_back();
}

void TypeSerializer::pseudoTypeToNode(const PseudoType& pseudo, Type* type)
{
    Node* const node = pseudo.node;
    switch (pseudo.form) {
        case PseudoType::Direct: return visitExistingNode(node);
        case PseudoType::Keyword: return;
        case PseudoType::Inferred:
        case PseudoType::NoResult:
            if (node || !pseudo.errorNodes.empty())
                reportPseudoType(pseudo);
            return typeToTypeNode(type);
        case PseudoType::Signature: return pseudoSignatureToNode(node, nullptr);
        case PseudoType::Tuple: {
            const TypeVec elementTypes = c.getTypeArguments(type);
            for (std::size_t i = 0; i < node->list.size() && i < elementTypes.size(); ++i)
                pseudoTypeToNode(fromExpression(node->list[i]), elementTypes[i]);
            return;
        }
        case PseudoType::Object: break;
    }
    const Restore<bool> restoreLiteral(inObjectTypeLiteral);
    inObjectTypeLiteral = true;
    for (Node* member : node->list) {
        Symbol* const property = c.getPropertyOfType(type, c.getSymbolOfDeclaration(member)->escapedName);
        if (!property)
            continue;
        if (member->kind == Kind::MethodDeclaration)
            pseudoSignatureToNode(member, nullptr);
        else if (member->kind == Kind::GetAccessor || !getDeclarationOfKind(member->symbol, Kind::GetAccessor) ||
                 !isAccessor(member))
            pseudoTypeToNode(fromDeclaration(member), c.getTypeOfSymbol(property));
        else if (c.getTypeOfSymbol(property) != c.getWriteTypeOfSymbol(property))
            pseudoTypeToNode(fromDeclaration(member->list.empty() ? member : member->list[0]), c.getWriteTypeOfSymbol(property));
    }
}

}  // namespace

// ------------------------------------------------------------------ for the declarations ---

bool isPrimitiveLiteralValue(const Node* node, bool includeBigInt)
{
    switch (node->kind) {
        case Kind::TrueKeyword:
        case Kind::FalseKeyword:
        case Kind::NumericLiteral:
        case Kind::StringLiteral:
        case Kind::NoSubstitutionTemplateLiteral: return true;
        case Kind::BigIntLiteral: return includeBigInt;
        case Kind::PrefixUnaryExpression:
            if (node->op == Kind::MinusToken)
                return node->expression->kind == Kind::NumericLiteral ||
                       (includeBigInt && node->expression->kind == Kind::BigIntLiteral);
            return node->op == Kind::PlusToken && node->expression->kind == Kind::NumericLiteral;
        default: return false;
    }
}

void serializeTypeOfDeclaration(DeclarationTracker& tracker, Node* declaration, const Node* enclosingDeclaration)
{
    Checker& c = tracker.c;
    if (declaration->kind == Kind::VariableDeclaration && isBindingPattern(declaration->name))
        return TypeSerializer(tracker, enclosingDeclaration)
            .serializeTypeForDeclaration(declaration, c.getWidenedTypeForVariableLikeDeclaration(declaration), nullptr);
    Symbol* const symbol = c.getSymbolOfDeclaration(declaration);
    if (!symbol)
        return;
    Type* type = declaration->kind == Kind::SetAccessor ? c.getWriteTypeOfSymbol(symbol)
                                                        : c.getWidenedLiteralType(c.getTypeOfSymbol(symbol));
    TypeSerializer serializer(tracker, enclosingDeclaration);
    serializer.declaredSymbol = symbol;
    if (declaration->kind == Kind::Parameter && c.requiresAddingImplicitUndefined(declaration, enclosingDeclaration))
        type = c.getOptionalType(type);
    serializer.serializeTypeForDeclaration(declaration, type, symbol);
}

void serializeReturnTypeOfSignature(DeclarationTracker& tracker, Node* declaration, const Node* enclosingDeclaration)
{
    TypeSerializer serializer(tracker, enclosingDeclaration);
    Signature* const signature = tracker.c.getSignatureFromDeclaration(declaration);
    serializer.scopes.push_back(&signature->parameters);
    serializer.serializeReturnTypeForSignature(signature);
}

void serializeTypeOfExpression(DeclarationTracker& tracker, Node* expression, const Node* enclosingDeclaration)
{
    Checker& c = tracker.c;
    TypeSerializer serializer(tracker, enclosingDeclaration);
    Type* const type = c.getWidenedType(c.getRegularTypeOfExpression(expression));
    const PseudoType pseudo = serializer.fromExpression(expression);
    if (pseudo.form == PseudoType::Inferred) {
        serializer.reportPseudoType(pseudo);
        serializer.suppressInferenceFallback = true;
    } else if (pseudo.form != PseudoType::Signature && serializer.pseudoTypeEquivalentToType(pseudo, type, /*reportErrors*/ true)) {
        return serializer.pseudoTypeToNode(pseudo, type);
    }
    serializer.typeToTypeNode(type);
}

void serializeTypeOfExtended(DeclarationTracker& tracker, Node* expression, const Node* enclosingDeclaration)
{
    TypeSerializer serializer(tracker, enclosingDeclaration);
    tracker.reportInferenceFallback(expression);
    serializer.suppressInferenceFallback = true;
    serializer.typeToTypeNode(tracker.c.getWidenedType(tracker.c.getRegularTypeOfExpression(expression)));
}

void serializeLiteralConstValue(DeclarationTracker& tracker, Node* declaration, const Node* enclosingDeclaration)
{
    Type* const type = tracker.c.getTypeOfSymbol(tracker.c.getSymbolOfDeclaration(declaration));
    if (type->flags & TypeFlags::EnumLike)
        TypeSerializer(tracker, enclosingDeclaration).symbolToTypeNode(type->symbol, SymbolFlags::Value);
}

void serializeLateBoundIndexSignatures(DeclarationTracker& tracker, Node* cls, const Node* enclosingDeclaration)
{
    Checker& c = tracker.c;
    TypeSerializer serializer(tracker, enclosingDeclaration);
    Symbol* const symbol = c.getSymbolOfDeclaration(cls);
    for (Type* const type : {c.getTypeOfSymbol(symbol), c.getDeclaredTypeOfSymbol(symbol)}) {
        const IndexInfoVec infos = c.getIndexInfosOfType(type);
        for (const IndexInfo* info : infos) {
            if (info->declaration || info->components.empty())
                continue;
            for (const Node* component : info->components)
                if (component->parent == cls && component->name->kind == Kind::ComputedPropertyName &&
                    isEntityNameExpression(component->name->expression))
                    serializer.trackComputedName(component->name->expression, enclosingDeclaration);
            serializer.typeToTypeNode(info->type);
        }
    }
}

}  // namespace tsc
}  // namespace internal
}  // namespace script
