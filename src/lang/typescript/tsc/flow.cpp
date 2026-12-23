// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Control flow analysis: the type a reference has at one place of the program, worked out by walking the flow nodes of the
// binder backward (TypeScript's getFlowTypeOfReference and what it needs), and the narrowing of types by conditions.

#include <algorithm>

#include "script/internal/tsc/checker.hpp"

namespace script {
namespace internal {
namespace tsc {

namespace {
// Helpers that other files have members or functions of the same name for. "local::" tells them apart.
namespace local {

// ---------------------------------------------------------------------------------------------------------- type facts ---

enum : std::uint32_t
{
    AllTypeofNE = TypeFacts::TypeofNEString | TypeFacts::TypeofNENumber | TypeFacts::TypeofNEBigInt | TypeFacts::TypeofNEBoolean |
                  TypeFacts::TypeofNESymbol | TypeFacts::TypeofNEObject | TypeFacts::TypeofNEFunction | TypeFacts::TypeofNEHostObject,
    NotNullish = TypeFacts::NEUndefined | TypeFacts::NENull | TypeFacts::NEUndefinedOrNull,
    // What is true of every type when null and undefined are not told apart from it: without strictNullChecks.
    MaybeNullish = TypeFacts::EQUndefined | TypeFacts::EQNull | TypeFacts::EQUndefinedOrNull | TypeFacts::Falsy,

    StringBase = TypeFacts::TypeofEQString | (AllTypeofNE & ~TypeFacts::TypeofNEString) | NotNullish,
    NumberBase = TypeFacts::TypeofEQNumber | (AllTypeofNE & ~TypeFacts::TypeofNENumber) | NotNullish,
    BigIntBase = TypeFacts::TypeofEQBigInt | (AllTypeofNE & ~TypeFacts::TypeofNEBigInt) | NotNullish,
    BooleanBase = TypeFacts::TypeofEQBoolean | (AllTypeofNE & ~TypeFacts::TypeofNEBoolean) | NotNullish,
    SymbolStrictFacts = TypeFacts::TypeofEQSymbol | (AllTypeofNE & ~TypeFacts::TypeofNESymbol) | NotNullish | TypeFacts::Truthy,
    ObjectStrictFacts = TypeFacts::TypeofEQObject | TypeFacts::TypeofEQHostObject |
                        (AllTypeofNE & ~(TypeFacts::TypeofNEObject | TypeFacts::TypeofNEHostObject)) | NotNullish | TypeFacts::Truthy,
    FunctionStrictFacts = TypeFacts::TypeofEQFunction | TypeFacts::TypeofEQHostObject |
                          (AllTypeofNE & ~(TypeFacts::TypeofNEFunction | TypeFacts::TypeofNEHostObject)) | NotNullish |
                          TypeFacts::Truthy,
    VoidFacts = AllTypeofNE | TypeFacts::EQUndefined | TypeFacts::EQUndefinedOrNull | TypeFacts::NENull | TypeFacts::Falsy,
    UndefinedFacts = VoidFacts | TypeFacts::IsUndefined,
    NullFacts = TypeFacts::TypeofEQObject | (AllTypeofNE & ~TypeFacts::TypeofNEObject) | TypeFacts::EQNull |
                TypeFacts::EQUndefinedOrNull | TypeFacts::NEUndefined | TypeFacts::Falsy | TypeFacts::IsNull,
    EmptyObjectStrictFacts = TypeFacts::All & ~(TypeFacts::EQUndefined | TypeFacts::EQNull | TypeFacts::EQUndefinedOrNull |
                                                TypeFacts::IsUndefinedOrNull),
    EmptyObjectFacts = TypeFacts::All & ~TypeFacts::IsUndefinedOrNull,
    UnknownFacts = TypeFacts::All & ~TypeFacts::IsUndefinedOrNull,
    // Of an intersection: these hold when they hold of one member, all others when they hold of every member.
    OrFactsMask = TypeFacts::TypeofEQFunction | TypeFacts::TypeofNEObject,
    AndFactsMask = TypeFacts::All & ~OrFactsMask,
};

std::uint32_t typeofNEFacts(std::string_view typeName)
{
    static const std::pair<std::string_view, std::uint32_t> kFacts[] = {
        {"string", TypeFacts::TypeofNEString},   {"number", TypeFacts::TypeofNENumber}, {"bigint", TypeFacts::TypeofNEBigInt},
        {"boolean", TypeFacts::TypeofNEBoolean}, {"symbol", TypeFacts::TypeofNESymbol}, {"undefined", TypeFacts::NEUndefined},
        {"object", TypeFacts::TypeofNEObject},   {"function", TypeFacts::TypeofNEFunction},
    };
    for (const auto& f : kFacts)
        if (f.first == typeName)
            return f.second;
    return TypeFacts::TypeofNEHostObject;
}

bool isFunctionObjectType(Checker& c, Type* type)
{
    if (type->objectFlags & ObjectFlags::EvolvingArray)
        return false;
    // Look before the more expensive question whether the type has a "bind" and is a function by structure.
    const ResolvedMembers* const resolved = c.resolveStructuredTypeMembers(type);
    static const Atom kBind = intern("bind");
    return !resolved->callSignatures.empty() || !resolved->constructSignatures.empty() ||
           (resolved->members && resolved->members->get(kBind) && c.isTypeSubtypeOf(type, c.globalFunctionType));
}

std::uint32_t getTypeFactsWorker(Checker& c, Type* type, std::uint32_t callerOnlyNeeds)
{
    if (type->flags & (TypeFlags::Intersection | TypeFlags::Instantiable)) {
        Type* const constraint = c.getBaseConstraintOfType(type);
        type = constraint ? constraint : c.unknownType;
    }
    const std::uint32_t flags = type->flags;
    const bool strict = c.strictNullChecks;
    // Facts of a primitive type that can be truthy, falsy or both.
    const auto facts = [&](std::uint32_t base, bool canBeTruthy, bool canBeFalsy) {
        return base | (canBeTruthy ? TypeFacts::Truthy : 0) | (strict ? canBeFalsy ? TypeFacts::Falsy : 0 : std::uint32_t(MaybeNullish));
    };
    const auto withNullish = [&](std::uint32_t strictFacts) { return strict ? strictFacts : strictFacts | MaybeNullish; };
    if (flags & (TypeFlags::String | TypeFlags::StringMapping))
        return facts(StringBase, true, true);
    if (flags & (TypeFlags::StringLiteral | TypeFlags::TemplateLiteral)) {
        const bool isEmpty = flags & TypeFlags::StringLiteral && str(static_cast<LiteralType*>(type)->stringValue).empty();
        return facts(StringBase, !isEmpty, isEmpty);
    }
    if (flags & (TypeFlags::Number | TypeFlags::Enum))
        return facts(NumberBase, true, true);
    if (flags & TypeFlags::NumberLiteral) {
        const bool isZero = static_cast<LiteralType*>(type)->numberValue == 0;
        return facts(NumberBase, !isZero, isZero);
    }
    if (flags & TypeFlags::BigInt)
        return facts(BigIntBase, true, true);
    if (flags & TypeFlags::BigIntLiteral) {
        const bool isZero = c.isZeroBigInt(type);
        return facts(BigIntBase, !isZero, isZero);
    }
    if (flags & TypeFlags::Boolean)
        return facts(BooleanBase, true, true);
    if (flags & TypeFlags::BooleanLike) {
        const bool isFalse = type == c.falseType || type == c.regularFalseType;
        return facts(BooleanBase, !isFalse, isFalse);
    }
    if (flags & TypeFlags::Object) {
        // Members are resolved only when the answer matters: that can lead to circles.
        const std::uint32_t possibleFacts = FunctionStrictFacts | ObjectStrictFacts | EmptyObjectStrictFacts;
        if (!(callerOnlyNeeds & (strict ? possibleFacts : possibleFacts | EmptyObjectFacts)))
            return 0;
        if (type->objectFlags & ObjectFlags::Anonymous && c.isEmptyObjectType(type))
            return strict ? EmptyObjectStrictFacts : EmptyObjectFacts;
        return withNullish(isFunctionObjectType(c, type) ? FunctionStrictFacts : ObjectStrictFacts);
    }
    if (flags & TypeFlags::Void)
        return VoidFacts;
    if (flags & TypeFlags::Undefined)
        return UndefinedFacts;
    if (flags & TypeFlags::Null)
        return NullFacts;
    if (flags & TypeFlags::ESSymbolLike)
        return withNullish(SymbolStrictFacts);
    if (flags & TypeFlags::NonPrimitive)
        return withNullish(ObjectStrictFacts);
    if (flags & TypeFlags::Never)
        return TypeFacts::None;
    if (flags & TypeFlags::Union) {
        std::uint32_t result = 0;
        for (Type* const t : static_cast<UnionType*>(type)->types)
            result |= getTypeFactsWorker(c, t, callerOnlyNeeds);
        return result;
    }
    if (flags & TypeFlags::Intersection) {
        // Object types beside a primitive type are most likely tags: they say nothing about the value.
        const bool ignoreObjects = c.maybeTypeOfKind(type, TypeFlags::Primitive);
        std::uint32_t oredFacts = TypeFacts::None, andedFacts = TypeFacts::All;
        for (Type* const t : static_cast<IntersectionType*>(type)->types)
            if (!(ignoreObjects && t->flags & TypeFlags::Object)) {
                const std::uint32_t f = getTypeFactsWorker(c, t, callerOnlyNeeds);
                oredFacts |= f;
                andedFacts &= f;
            }
        return (oredFacts & OrFactsMask) | (andedFacts & AndFactsMask);
    }
    return UnknownFacts;
}

/// "unknown" is narrowed as the union of undefined, null and {}. When nothing was taken away it is "unknown" again.
Type* recombineUnknownType(Checker& c, Type* type)
{
    return type == c.unknownUnionType ? c.unknownType : type;
}

Type* removeNullableByIntersection(Checker& c, Type* type, std::uint32_t targetFacts, std::uint32_t otherFacts, std::uint32_t otherIncludesFacts, Type* otherType)
{
    const std::uint32_t facts = c.getTypeFacts(type, TypeFacts::EQUndefined | TypeFacts::EQNull | TypeFacts::IsUndefined | TypeFacts::IsNull);
    if (!(facts & targetFacts))
        return type;
    // What can be equal to the target gets an intersection with {} and the other nullish type, unless the other nullish type
    // is in the union already or can not be meant: then with {} alone.
    Type* const emptyAndOtherUnion = c.getUnionType({c.emptyObjectType, otherType});
    return c.mapType(type, [&](Type* t) -> Type* {
        if (!c.hasTypeFacts(t, targetFacts))
            return t;
        const bool canBeOther = !(facts & otherIncludesFacts) && c.hasTypeFacts(t, otherFacts);
        return c.getIntersectionType({t, canBeOther ? emptyAndOtherUnion : c.emptyObjectType});
    });
}

// ------------------------------------------------------------------------------------------------------------ types ---

bool contains(const TypeVec& types, const Type* type)
{
    return std::find(types.begin(), types.end(), type) != types.end();
}

void pushIfUnique(TypeVec& types, Type* type)
{
    if (!contains(types, type))
        types.push_back(type);
}

bool isTypeSubsetOf(Checker& c, Type* source, Type* target)
{
    if (source == target || source->flags & TypeFlags::Never)
        return true;
    if (!(target->flags & TypeFlags::Union))
        return false;
    const TypeVec& types = static_cast<UnionType*>(target)->types;
    if (source->flags & TypeFlags::Union) {
        for (Type* const t : static_cast<UnionType*>(source)->types)
            if (!c.containsType(types, t))
                return false;
        return true;
    }
    if (source->flags & TypeFlags::EnumLike && c.getBaseTypeOfEnumLikeType(source) == target)
        return true;
    return c.containsType(types, source);
}

bool typeMaybeAssignableTo(Checker& c, Type* source, Type* target)
{
    if (!(source->flags & TypeFlags::Union))
        return c.isTypeAssignableTo(source, target);
    const TypeVec& types = static_cast<UnionType*>(source)->types;
    if (c.containsType(types, target))
        return true;
    // Unions of many string literals: only the same literal of an enum fits a string literal that is not in the list.
    const bool onlyEnums = (source->objectFlags & ObjectFlags::PrimitiveUnion) && (target->flags & TypeFlags::StringLiteral) &&
                           !(target->flags & TypeFlags::EnumLiteral);
    for (Type* const t : types)
        if (!(onlyEnums && (t->flags & TypeFlags::StringLiteral) && !(t->flags & TypeFlags::EnumLiteral) &&
              !c.isFreshLiteralType(t)) &&
            c.isTypeAssignableTo(t, target))
            return true;
    return false;
}

bool isNullableType(Checker& c, Type* type)
{
    return c.hasTypeFacts(type, TypeFacts::IsUndefinedOrNull);
}

bool containsUndefinedType(Type* type)
{
    // The members of a union are sorted, and undefined comes first.
    return ((type->flags & TypeFlags::Union ? static_cast<UnionType*>(type)->types[0] : type)->flags & TypeFlags::Undefined) != 0;
}

Type* convertAutoToAny(Checker& c, Type* type)
{
    return type == c.autoType ? c.anyType : type == c.autoArrayType ? c.anyArrayType : type;
}

bool isTypeUsableAsPropertyName(const Type* type)
{
    return (type->flags & TypeFlags::StringOrNumberLiteralOrUnique) != 0;
}

Atom tryGetNameFromType(Checker& c, Type* type)
{
    return isTypeUsableAsPropertyName(type) ? c.getPropertyNameFromType(type) : nullptr;
}

Type* getLiteralTypeFromPropertyName(Checker& c, Node* name)
{
    if (name->is(Kind::PrivateIdentifier))
        return c.neverType;
    if (name->is(Kind::NumericLiteral))
        return c.getRegularTypeOfLiteralType(c.checkExpression(name));
    if (name->is(Kind::ComputedPropertyName))
        return c.getRegularTypeOfLiteralType(c.checkComputedPropertyName(name));
    if (const Atom propertyName = getPropertyNameForPropertyNameNode(name))
        return c.getStringLiteralType(propertyName);
    return isExpression(name) ? c.getRegularTypeOfLiteralType(c.checkExpression(name)) : c.neverType;
}

bool isTupleLikeType(Checker& c, Type* type)
{
    static const Atom kZero = intern("0"), kLength = intern("length");
    if (c.isTupleType(type) || c.getPropertyOfType(type, kZero))
        return true;
    const bool isArrayLike = c.isArrayType(type) ||
                             (!(type->flags & TypeFlags::Nullable) && c.isTypeAssignableTo(type, c.anyReadonlyArrayType));
    Type* const lengthType = isArrayLike ? c.getTypeOfPropertyOfType(type, kLength) : nullptr;
    return lengthType && c.everyType(lengthType, [](Type* t) { return (t->flags & TypeFlags::NumberLiteral) != 0; });
}

/// The type of an element of a tuple; past its end it is that of the rest element, or undefined.
Type* getTupleElementType(Checker& c, Type* type, int index)
{
    if (Type* const propType = c.getTypeOfPropertyOfType(type, intern(std::to_string(index))))
        return propType;
    if (!c.everyType(type, [&](Type* t) { return c.isTupleType(t); }))
        return nullptr;
    return c.mapType(type, [&](Type* t) -> Type* {
        Type* const restType = c.getRestTypeOfTupleType(t);
        if (!restType)
            return c.undefinedType;
        TupleType* const target = static_cast<TupleType*>(c.getTargetOfReference(t));
        const int fixedElementCount = int(target->fixedLength) + c.getEndElementCount(target, ElementFlags::Fixed);
        return isTrue(c.options.noUncheckedIndexedAccess) && index >= fixedElementCount
                   ? c.getUnionType({restType, c.undefinedType})
                   : restType;
    });
}

bool isFunctionType(Checker& c, Type* type)
{
    return type->flags & TypeFlags::Object && !c.getSignaturesOfType(type, SignatureKind::Call).empty();
}

/// In "typeWithPrimitives", string, number and bigint become the literal types of "typeWithLiterals".
Type* replacePrimitivesWithLiterals(Checker& c, Type* typeWithPrimitives, Type* typeWithLiterals)
{
    if (!c.maybeTypeOfKind(typeWithPrimitives,
                           TypeFlags::String | TypeFlags::TemplateLiteral | TypeFlags::Number | TypeFlags::BigInt) ||
        !c.maybeTypeOfKind(typeWithLiterals, TypeFlags::StringLiteral | TypeFlags::TemplateLiteral | TypeFlags::StringMapping |
                                                 TypeFlags::NumberLiteral | TypeFlags::BigIntLiteral))
        return typeWithPrimitives;
    return c.mapType(typeWithPrimitives, [&](Type* t) -> Type* {
        if (t->flags & TypeFlags::String)
            return c.extractTypesOfKind(typeWithLiterals, TypeFlags::String | TypeFlags::StringLiteral |
                                                              TypeFlags::TemplateLiteral | TypeFlags::StringMapping);
        if (c.isPatternLiteralType(t) &&
            !c.maybeTypeOfKind(typeWithLiterals, TypeFlags::String | TypeFlags::TemplateLiteral | TypeFlags::StringMapping))
            return c.extractTypesOfKind(typeWithLiterals, TypeFlags::StringLiteral);
        if (t->flags & TypeFlags::Number)
            return c.extractTypesOfKind(typeWithLiterals, TypeFlags::Number | TypeFlags::NumberLiteral);
        if (t->flags & TypeFlags::BigInt)
            return c.extractTypesOfKind(typeWithLiterals, TypeFlags::BigInt | TypeFlags::BigIntLiteral);
        return t;
    });
}

Type* getInstanceType(Checker& c, Type* constructorType)
{
    static const Atom kPrototype = intern("prototype");
    Type* const prototypePropertyType = c.getTypeOfPropertyOfType(constructorType, kPrototype);
    if (prototypePropertyType && !c.isTypeAny(prototypePropertyType))
        return prototypePropertyType;
    const SignatureVec constructSignatures = c.getSignaturesOfType(constructorType, SignatureKind::Construct);
    // The empty object type says that it is not known what this constructor makes.
    if (constructSignatures.empty())
        return c.emptyObjectType;
    TypeVec types;
    for (Signature* const signature : constructSignatures)
        types.push_back(c.getReturnTypeOfSignature(c.getErasedSignature(signature)));
    return c.getUnionType(types);
}

Type* getSymbolHasInstanceMethodOfObjectType(Checker& c, Type* type)
{
    if (!c.allTypesAssignableToKind(type, TypeFlags::NonPrimitive))
        return nullptr;
    // getPropertyNameForKnownSymbolName
    static const Atom kHasInstance = intern("hasInstance"), kFallback = intern("__@hasInstance");
    Symbol* const constructorSymbol = c.getGlobalESSymbolConstructorSymbol(false);
    Type* const uniqueType = constructorSymbol ? c.getTypeOfPropertyOfType(c.getTypeOfSymbol(constructorSymbol), kHasInstance) : nullptr;
    const Atom name = uniqueType ? tryGetNameFromType(c, uniqueType) : nullptr;
    Symbol* const property = c.getPropertyOfType(type, name ? name : kFallback);
    Type* const propertyType = property ? c.getTypeOfSymbol(property) : nullptr;
    return propertyType && !c.getSignaturesOfType(propertyType, SignatureKind::Call).empty() ? propertyType : nullptr;
}

// ---- evolving arrays ----

Type* getElementTypeOfEvolvingArrayType(Checker& c, Type* type)
{
    return type->objectFlags & ObjectFlags::EvolvingArray ? static_cast<ObjectType*>(type)->extra.read().elementType : c.neverType;
}

Type* finalizeEvolvingArrayType(Checker& c, Type* type)
{
    return type->objectFlags & ObjectFlags::EvolvingArray ? c.getFinalArrayType(type) : type;
}

/// When adding evolving array element types we do not perform subtype reduction. Instead, we defer that to when the array
/// is finalized.
Type* addEvolvingArrayElementType(Checker& c, Type* evolvingArrayType, Node* node)
{
    Type* const elementType = c.getRegularTypeOfObjectLiteral(c.getBaseTypeOfLiteralType(c.getContextFreeTypeOfExpression(node)));
    Type* const before = static_cast<ObjectType*>(evolvingArrayType)->extra.read().elementType;
    return isTypeSubsetOf(c, elementType, before) ? evolvingArrayType : c.getEvolvingArrayType(c.getUnionType({before, elementType}));
}

bool isEvolvingArrayTypeList(const TypeVec& types)
{
    bool hasEvolvingArrayType = false;
    for (const Type* const t : types)
        if (!(t->flags & TypeFlags::Never)) {
            if (!(t->objectFlags & ObjectFlags::EvolvingArray))
                return false;
            hasEvolvingArrayType = true;
        }
    return hasEvolvingArrayType;
}

// ------------------------------------------------------------------------------------------------------------ nodes ---

bool isEqualsKind(const Node* node, Kind op)
{
    return node->is(Kind::BinaryExpression) && node->token->is(op);
}

int indexIn(NodeList list, const Node* node)
{
    for (std::size_t i = 0; i < list.size(); ++i)
        if (list[i] == node)
            return int(i);
    return -1;
}

/// const, using and await using; readonly properties are none.
bool isConstantVariable(const Symbol* symbol)
{
    return symbol->flags & SymbolFlags::Variable && symbol->valueDeclaration &&
           getCombinedNodeFlags(symbol->valueDeclaration) & NodeFlags::Constant;
}

Node* getReferenceCandidate(Node* node)
{
    for (;;) {
        if (node->is(Kind::ParenthesizedExpression)) {
            node = node->expression;
        } else if (node->is(Kind::BinaryExpression)) {
            switch (node->token->kind) {
                case Kind::EqualsToken:
                case Kind::BarBarEqualsToken:
                case Kind::AmpersandAmpersandEqualsToken:
                case Kind::QuestionQuestionEqualsToken: node = node->expression; break;
                case Kind::CommaToken: node = node->initializer; break;
                default: return node;
            }
        } else {
            return node;
        }
    }
}

Node* getReferenceRoot(Node* node)
{
    for (Node* parent = node->parent;
         parent && (parent->is(Kind::ParenthesizedExpression) ||
                    (isEqualsKind(parent, Kind::EqualsToken) && parent->expression == node) ||
                    (isEqualsKind(parent, Kind::CommaToken) && parent->initializer == node));
         parent = node->parent)
        node = parent;
    return node;
}

bool isFunctionOrSourceFile(const Node* node)
{
    return isFunctionLikeDeclaration(node) || node->is(Kind::SourceFile);
}

Node* findFunctionOrSourceFile(Node* node)
{
    while (node && !isFunctionOrSourceFile(node))
        node = node->parent;
    return node;
}

/// The function (not one that is called where it is written), module, file or property a node runs in.
Node* getControlFlowContainer(const Node* node)
{
    for (Node* n = node->parent; n; n = n->parent)
        if ((isFunctionLike(n) && !getImmediatelyInvokedFunctionExpression(n)) || n->is(Kind::ModuleBlock) ||
            n->is(Kind::SourceFile) || n->is(Kind::PropertyDeclaration))
            return n;
    return nullptr;
}

bool isMutableLocalVariableDeclaration(const Node* declaration)
{
    // a "let" that is neither exported nor global
    const Node* const statement = declaration->parent->parent;
    return declaration->parent->flags & NodeFlags::Let &&
           !(getCombinedModifierFlags(declaration) & ModifierFlags::Export ||
             (statement->is(Kind::VariableStatement) && isGlobalSourceFile(statement->parent)));
}

bool isPropertyWithoutInitializer(const Node* node)
{
    return node->is(Kind::PropertyDeclaration) && !hasAbstractModifier(node) && !node->initializer &&
           !(node->token && node->token->is(Kind::ExclamationToken));
}

bool isDestructuringAssignmentTarget(const Node* parent)
{
    const Node* const p = parent->parent;
    return (p->is(Kind::BinaryExpression) && p->expression == parent) || (p->is(Kind::ForOfStatement) && p->initializer == parent);
}

bool isEmptyArrayLiteral(const Node* node)
{
    return node->is(Kind::ArrayLiteralExpression) && node->list.empty();
}

bool isEmptyArrayAssignment(const Node* node)
{
    return (node->is(Kind::VariableDeclaration) && node->initializer && isEmptyArrayLiteral(node->initializer)) ||
           (!node->is(Kind::BindingElement) && node->parent->is(Kind::BinaryExpression) &&
            isEmptyArrayLiteral(node->parent->initializer));
}

bool isBooleanLiteral(const Node* node)
{
    return node->is(Kind::TrueKeyword) || node->is(Kind::FalseKeyword);
}

int defaultClauseIndex(NodeList clauses)
{
    for (std::size_t i = 0; i < clauses.size(); ++i)
        if (clauses[i]->is(Kind::DefaultClause))
            return int(i);
    return -1;
}

/// "x.kind" of a property access that also has the "const x" of "x[key]" in it (tryGetElementAccessExpressionName).
Atom tryGetNameFromEntityNameExpression(Checker& c, Node* node)
{
    Symbol* const symbol = c.resolveEntityName(node, SymbolFlags::Value, true);
    if (!symbol || !(isConstantVariable(symbol) || symbol->flags & SymbolFlags::EnumMember))
        return nullptr;
    Node* const declaration = symbol->valueDeclaration;
    if (!declaration)
        return nullptr;
    if (Type* const type = c.tryGetTypeFromEffectiveTypeNode(declaration))
        if (const Atom name = tryGetNameFromType(c, type))
            return name;
    if (!hasOnlyExpressionInitializer(declaration) || !c.isBlockScopedNameDeclaredBeforeUse(declaration, node))
        return nullptr;
    if (Node* const initializer = getEffectiveInitializer(declaration)) {
        Type* const initializerType =
            isBindingPattern(declaration->parent) ? c.getTypeForBindingElement(declaration) : c.getTypeOfExpression(initializer);
        return initializerType ? tryGetNameFromType(c, initializerType) : nullptr;
    }
    return declaration->is(Kind::EnumMember) ? getTextOfPropertyName(declaration->name) : nullptr;
}

/// A variable of an index "x[i]" that means the same thing at two places.
bool isStableIndexSymbol(Checker& c, Symbol* symbol)
{
    return isConstantVariable(symbol) || (c.isParameterOrMutableLocalVariable(symbol) && !c.isSymbolAssigned(symbol));
}

bool isOrContainsMatchingReference(Checker& c, Node* source, Node* target)
{
    return c.isMatchingReference(source, target) || c.containsMatchingReference(source, target);
}

bool optionalChainContainsReference(Checker& c, Node* source, Node* target)
{
    while (isOptionalChain(source)) {
        source = source->expression;
        if (c.isMatchingReference(source, target))
            return true;
    }
    return false;
}

bool hasMatchingArgument(Checker& c, Node* call, Node* reference)
{
    for (Node* const argument : call->list)
        if (isOrContainsMatchingReference(c, reference, argument) || optionalChainContainsReference(c, argument, reference))
            return true;
    return call->expression->is(Kind::PropertyAccessExpression) &&
           isOrContainsMatchingReference(c, reference, call->expression->expression);
}

/// The argument a type predicate is about: the one of the parameter, or the object a method is called on.
Node* getTypePredicateArgument(const TypePredicate* predicate, Node* callExpression)
{
    if (predicate->kind == TypePredicateKind::Identifier || predicate->kind == TypePredicateKind::AssertsIdentifier) {
        const int i = predicate->parameterIndex;
        return i >= 0 && std::size_t(i) < callExpression->list.size() ? callExpression->list[std::size_t(i)] : nullptr;
    }
    const Node* const invokedExpression = skipParentheses(callExpression->expression);
    return isAccessExpression(invokedExpression) ? skipParentheses(invokedExpression->expression) : nullptr;
}

bool hasTypePredicateOrNeverReturnType(Checker& c, Signature* signature)
{
    if (c.getTypePredicateOfSignature(signature))
        return true;
    Type* const returnType = signature->declaration ? c.getReturnTypeFromAnnotation(signature->declaration) : nullptr;
    return returnType && returnType->flags & TypeFlags::Never;
}

bool isDeclarationWithExplicitTypeAnnotation(const Node* node)
{
    // "f.x = function (): T {}"
    if (node->is(Kind::BinaryExpression))
        return isFunctionLike(node->initializer) && getEffectiveReturnTypeNode(node->initializer);
    if (!node->is(Kind::VariableDeclaration) && !node->is(Kind::PropertyDeclaration) && !node->is(Kind::PropertySignature) &&
        !node->is(Kind::Parameter))
        return false;
    return getEffectiveTypeAnnotationNode(node);
}

// ---------------------------------------------------------------------------------------------- the types of assignments ---

Type* orError(Checker& c, Type* type)
{
    return type ? type : c.errorType;
}

Type* getAssignedType(Checker& c, Node* node);

Type* getAssignedTypeOfBinaryExpression(Checker& c, Node* node)
{
    const Node* const parent = node->parent;
    const bool isDestructuringDefaultAssignment =
        (parent->is(Kind::ArrayLiteralExpression) && isDestructuringAssignmentTarget(parent)) ||
        (parent->is(Kind::PropertyAssignment) && isDestructuringAssignmentTarget(parent->parent));
    return isDestructuringDefaultAssignment ? c.getTypeWithDefault(getAssignedType(c, node), node->initializer)
                                            : c.getTypeOfExpression(node->initializer);
}

Type* getAssignedType(Checker& c, Node* node)
{
    Node* const parent = node->parent;
    switch (parent->kind) {
        case Kind::ForInStatement: return c.stringType;
        case Kind::ForOfStatement: return orError(c, c.checkRightHandSideOfForOf(parent));
        case Kind::BinaryExpression: return getAssignedTypeOfBinaryExpression(c, parent);
        case Kind::DeleteExpression: return c.undefinedType;
        case Kind::ArrayLiteralExpression:
            return c.getTypeOfDestructuredArrayElement(getAssignedType(c, parent), indexIn(parent->list, node));
        case Kind::SpreadElement: return c.getTypeOfDestructuredSpreadExpression(getAssignedType(c, parent->parent));
        case Kind::PropertyAssignment: return c.getTypeOfDestructuredProperty(getAssignedType(c, parent->parent), parent->name);
        case Kind::ShorthandPropertyAssignment:
            return c.getTypeWithDefault(c.getTypeOfDestructuredProperty(getAssignedType(c, parent->parent), parent->name),
                                        parent->initializer);
        default: return c.errorType;
    }
}

Type* getInitialTypeOfBindingElement(Checker& c, Node* node)
{
    Node* const pattern = node->parent;
    Type* const parentType = c.getInitialType(pattern->parent);
    Type* const type = pattern->is(Kind::ObjectBindingPattern)
                           ? c.getTypeOfDestructuredProperty(parentType, node->expression ? node->expression : node->name)
                       : !node->token ? c.getTypeOfDestructuredArrayElement(parentType, indexIn(pattern->list, node))
                                      : c.getTypeOfDestructuredSpreadExpression(parentType);
    return c.getTypeWithDefault(type, node->initializer);
}

Type* getInitialTypeOfVariableDeclaration(Checker& c, Node* node)
{
    if (node->initializer)
        return c.getTypeOfInitializer(node->initializer);
    Node* const statement = node->parent->parent;
    if (statement->is(Kind::ForInStatement))
        return c.stringType;
    return statement->is(Kind::ForOfStatement) ? orError(c, c.checkRightHandSideOfForOf(statement)) : c.errorType;
}

Type* getInitialOrAssignedType(Checker& c, Node* node, Node* reference)
{
    const bool isInitial = node->is(Kind::VariableDeclaration) || node->is(Kind::BindingElement);
    return c.getNarrowableTypeForReference(isInitial ? c.getInitialType(node) : getAssignedType(c, node), reference);
}

// ------------------------------------------------------------------------------------------------ where symbols are assigned ---

constexpr int kNeverPast = 0x7FFFFFFF;

/// The end of the outermost statement around an assignment that does not hold the declaration too: the assignment may run
/// again until there.
int extendAssignmentPosition(const Node* node, const Node* declaration)
{
    std::uint32_t pos = node->pos;
    for (; node && node->pos > declaration->pos; node = node->parent)
        switch (node->kind) {
            case Kind::VariableStatement:
            case Kind::ExpressionStatement:
            case Kind::IfStatement:
            case Kind::DoStatement:
            case Kind::WhileStatement:
            case Kind::ForStatement:
            case Kind::ForInStatement:
            case Kind::ForOfStatement:
            case Kind::WithStatement:
            case Kind::SwitchStatement:
            case Kind::TryStatement:
            case Kind::ClassDeclaration: pos = node->end; break;
            default: break;
        }
    return int(pos);
}

/// Notes the position of the last assignment of every parameter and mutable local variable that is assigned under "node".
/// Assignments in nested functions, and an export, count as "never past". A definite assignment makes the number negative.
void markNodeAssignments(Checker& c, Node* node)
{
    switch (node->kind) {
        case Kind::Identifier: {
            const AssignmentKind assignmentTarget = getAssignmentTargetKind(node);
            if (assignmentTarget == AssignmentKind::None)
                return;
            Symbol* const symbol = c.getResolvedSymbol(node);
            if (!c.isParameterOrMutableLocalVariable(symbol))
                return;
            int& last = c.getSymbolLinks(symbol).writeExtra().lastAssignmentPos;
            const bool hasDefiniteAssignment = assignmentTarget == AssignmentKind::Definite || last < 0;
            if (std::abs(last) != kNeverPast) {
                const bool isSameFunction = findFunctionOrSourceFile(node) == findFunctionOrSourceFile(symbol->valueDeclaration);
                last = isSameFunction ? extendAssignmentPosition(node, symbol->valueDeclaration) : kNeverPast;
            }
            if (hasDefiniteAssignment && last > 0)
                last = -last;
            return;
        }
        case Kind::ExportSpecifier: {
            const Node* const exportDeclaration = node->parent->parent;
            Node* const name = node->expression ? node->expression : node->name;
            if (node->op != Kind::TypeKeyword && exportDeclaration->op != Kind::TypeKeyword && !exportDeclaration->expression &&
                !name->is(Kind::StringLiteral)) {
                Symbol* const symbol = c.resolveEntityName(name, SymbolFlags::Value, true, true);
                if (symbol && c.isParameterOrMutableLocalVariable(symbol)) {
                    int& last = c.getSymbolLinks(symbol).writeExtra().lastAssignmentPos;
                    last = last < 0 ? -kNeverPast : kNeverPast;
                }
            }
            return;
        }
        case Kind::InterfaceDeclaration:
        case Kind::TypeAliasDeclaration:
        case Kind::EnumDeclaration: return;
        default: break;
    }
    if (isTypeNode(node) && !node->is(Kind::ExpressionWithTypeArguments))
        return;
    forEachChild(node, [&](Node* child) {
        markNodeAssignments(c, child);
        return false;
    });
}

// ------------------------------------------------------------------------------------------------------ constraints ---

bool isGenericTypeWithUnionConstraint(Checker& c, Type* type)
{
    if (type->flags & TypeFlags::Intersection) {
        const TypeVec& types = static_cast<IntersectionType*>(type)->types;
        return std::any_of(types.begin(), types.end(), [&](Type* t) { return isGenericTypeWithUnionConstraint(c, t); });
    }
    return type->flags & TypeFlags::Instantiable &&
           c.getBaseConstraintOrType(type)->flags & (TypeFlags::Nullable | TypeFlags::Union);
}

bool isGenericTypeWithoutNullableConstraint(Checker& c, Type* type)
{
    if (type->flags & TypeFlags::Intersection) {
        const TypeVec& types = static_cast<IntersectionType*>(type)->types;
        return std::any_of(types.begin(), types.end(), [&](Type* t) { return isGenericTypeWithoutNullableConstraint(c, t); });
    }
    return type->flags & TypeFlags::Instantiable && !c.maybeTypeOfKind(c.getBaseConstraintOrType(type), TypeFlags::Nullable);
}

/// True where the members of a reference's type are asked for, and so its constraint counts.
bool isConstraintPosition(Checker& c, Type* type, const Node* node)
{
    const Node* const parent = node->parent;
    if (parent->is(Kind::PropertyAccessExpression) || parent->is(Kind::QualifiedName))
        return true;
    if (parent->is(Kind::CallExpression) || parent->is(Kind::NewExpression))
        return parent->expression == node;
    // obj[key] with obj and key of generic types T and K has the type T[K]
    return parent->is(Kind::ElementAccessExpression) && parent->expression == node &&
           !(c.someType(type, [&](Type* t) { return isGenericTypeWithoutNullableConstraint(c, t); }) &&
             c.isGenericIndexType(c.getTypeOfExpression(parent->initializer)));
}

bool hasContextualTypeWithNoGenericTypes(Checker& c, Node* node, std::uint32_t checkMode)
{
    if (!node->is(Kind::Identifier) && !isAccessExpression(node))
        return false;
    // The contextual type of a JSX child needs the type of the tag name: that would be a circle.
    if ((node->parent->is(Kind::JsxOpeningElement) || node->parent->is(Kind::JsxSelfClosingElement)) && node->parent->name == node)
        return false;
    // The type of a rest element shall be generic where it can.
    Type* const contextualType =
        c.getContextualType(node, checkMode & CheckMode::RestBindingElement ? ContextFlags::SkipBindingPatterns : 0);
    return contextualType && !c.isGenericType(contextualType);
}

// ------------------------------------------------------------------------------------------------------ discriminants ---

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

/// The types of a union by the literal types of a property that all have; null when that would not help.
std::unordered_map<std::uint32_t, Type*>* mapTypesByKeyProperty(Checker& c, const TypeVec& types, Atom name)
{
    std::unordered_map<std::uint32_t, Type*> map;
    std::size_t count = 0;
    for (Type* const type : types) {
        if (!(type->flags & (TypeFlags::Object | TypeFlags::Intersection | TypeFlags::InstantiableNonPrimitive)))
            continue;
        Type* const discriminant = c.getTypeOfPropertyOfType(type, name);
        if (!discriminant || !c.isLiteralType(discriminant))
            return nullptr;
        bool duplicate = false;
        c.forEachType(discriminant, [&](Type* t) {
            Type*& existing = map[c.getRegularTypeOfLiteralType(t)->id];
            if (!existing) {
                existing = type;
            } else if (existing != c.unknownType) {
                existing = c.unknownType;
                duplicate = true;
            }
        });
        if (!duplicate)
            ++count;
    }
    if (count < 10 || count * 2 < types.size())
        return nullptr;
    return c.arena.make<std::unordered_map<std::uint32_t, Type*>>(std::move(map));
}

// ------------------------------------------------------------------------------------------------------- flow nodes ---

/// The antecedents of a label. "reduceLabels" are the ReduceLabel nodes that are passed: each gives its target a shorter list.
/// (TypeScript 5 writes that list into the target for a while. Here other threads read the same nodes.)
FlowList* getBranchLabelAntecedents(const FlowNode* flow, const PoolVector<FlowNode*>& reduceLabels)
{
    for (std::size_t i = reduceLabels.size(); i-- > 0;)
        if (reduceLabels[i]->target == flow)
            return reduceLabels[i]->antecedents;
    return flow->antecedents;
}

bool isReachableFlowNodeWorker(Checker& c, PoolVector<FlowNode*>& reduceLabels, FlowNode* flow, bool noCacheCheck)
{
    for (;;) {
        if (flow == c.lastFlowNode)
            return c.lastFlowNodeReachable;
        const std::uint32_t flags = flow->flags;
        if (flags & FlowFlags::Shared) {
            // (With other antecedents the answer is not the one of the cache.)
            if (!noCacheCheck && reduceLabels.empty()) {
                if (const signed char known = c.flowNodeState(c.flowNodeReachable, flow))
                    return known > 0;
                const bool reachable = isReachableFlowNodeWorker(c, reduceLabels, flow, true);
                c.flowNodeState(c.flowNodeReachable, flow) = reachable ? 1 : -1;
                return reachable;
            }
            noCacheCheck = false;
        }
        if (flags & (FlowFlags::Assignment | FlowFlags::Condition | FlowFlags::ArrayMutation)) {
            flow = flow->antecedent;
        } else if (flags & FlowFlags::Call) {
            if (Signature* const signature = c.getEffectsSignature(flow->node)) {
                const TypePredicate* const predicate = c.getTypePredicateOfSignature(signature);
                if (predicate && predicate->kind == TypePredicateKind::AssertsIdentifier && !predicate->type) {
                    Node* const predicateArgument = getTypePredicateArgument(predicate, flow->node);
                    if (predicateArgument && c.isFalseExpression(predicateArgument))
                        return false;
                }
                if (c.getReturnTypeOfSignature(signature)->flags & TypeFlags::Never)
                    return false;
            }
            flow = flow->antecedent;
        } else if (flags & FlowFlags::BranchLabel) {
            // A branching point is reachable when any branch is.
            for (FlowList* f = getBranchLabelAntecedents(flow, reduceLabels); f; f = f->next)
                if (isReachableFlowNodeWorker(c, reduceLabels, f->flow, false))
                    return true;
            return false;
        } else if (flags & FlowFlags::LoopLabel) {
            // A loop is reachable when the way to its top is.
            if (!flow->antecedents)
                return false;
            flow = flow->antecedents->flow;
        } else if (flags & FlowFlags::SwitchClause) {
            // The way of a value that no clause takes, in a switch that has a clause for every value.
            if (flow->clauseStart == flow->clauseEnd && c.isExhaustiveSwitchStatement(flow->node))
                return false;
            flow = flow->antecedent;
        } else if (flags & FlowFlags::ReduceLabel) {
            // With other antecedents the last answer means nothing.
            c.lastFlowNode = nullptr;
            reduceLabels.push_back(flow);
            const bool result = isReachableFlowNodeWorker(c, reduceLabels, flow->antecedent, false);
            reduceLabels.pop_back();
            return result;
        } else {
            return !(flags & FlowFlags::Unreachable);
        }
    }
}

bool isPostSuperFlowNodeWorker(Checker& c, PoolVector<FlowNode*>& reduceLabels, FlowNode* flow, bool noCacheCheck)
{
    for (;;) {
        const std::uint32_t flags = flow->flags;
        if (flags & FlowFlags::Shared) {
            if (!noCacheCheck) {
                if (const signed char known = c.flowNodeState(c.flowNodePostSuper, flow))
                    return known > 0;
                const bool postSuper = isPostSuperFlowNodeWorker(c, reduceLabels, flow, true);
                c.flowNodeState(c.flowNodePostSuper, flow) = postSuper ? 1 : -1;
                return postSuper;
            }
            noCacheCheck = false;
        }
        if (flags & (FlowFlags::Assignment | FlowFlags::Condition | FlowFlags::ArrayMutation | FlowFlags::SwitchClause)) {
            flow = flow->antecedent;
        } else if (flags & FlowFlags::Call) {
            if (flow->node->expression->is(Kind::SuperKeyword))
                return true;
            flow = flow->antecedent;
        } else if (flags & FlowFlags::BranchLabel) {
            // A branching point is post-super when every branch is.
            for (FlowList* f = getBranchLabelAntecedents(flow, reduceLabels); f; f = f->next)
                if (!isPostSuperFlowNodeWorker(c, reduceLabels, f->flow, false))
                    return false;
            return true;
        } else if (flags & FlowFlags::LoopLabel) {
            flow = flow->antecedents->flow;
        } else if (flags & FlowFlags::ReduceLabel) {
            reduceLabels.push_back(flow);
            const bool result = isPostSuperFlowNodeWorker(c, reduceLabels, flow->antecedent, false);
            reduceLabels.pop_back();
            return result;
        } else {
            // What is never reached needs no error about "super".
            return (flags & FlowFlags::Unreachable) != 0;
        }
    }
}

/// The key of a reference in the caches of loops; empty when it can not be narrowed.
std::string getFlowCacheKey(Checker& c, Node* node, Type* declaredType, Type* initialType, Node* flowContainer)
{
    const auto nodeId = [&](const Node* n) { return std::to_string(n->id ? n->id : c.syntheticId(n)); };
    const auto common = [&] {
        return (flowContainer ? nodeId(flowContainer) : std::string("-1")) + '|' + std::to_string(declaredType->id) + '|' +
               std::to_string(initialType->id);
    };
    switch (node->kind) {
        case Kind::Identifier:
            if (!isThisInTypeQuery(node)) {
                const Symbol* const symbol = c.getResolvedSymbol(node);
                return symbol != c.unknownSymbol ? common() + '|' + std::to_string(symbol->id) : std::string();
            }
            return "0|" + common();
        case Kind::ThisKeyword: return "0|" + common();
        case Kind::NonNullExpression:
        case Kind::ParenthesizedExpression: return getFlowCacheKey(c, node->expression, declaredType, initialType, flowContainer);
        case Kind::QualifiedName: {
            const std::string left = getFlowCacheKey(c, node->expression, declaredType, initialType, flowContainer);
            return left.empty() ? left : left + '.' + std::string(str(node->name->text));
        }
        case Kind::PropertyAccessExpression:
        case Kind::ElementAccessExpression: {
            std::string part;
            if (const Atom propName = c.getAccessedPropertyName(node)) {
                part = '.' + std::string(str(propName));
            } else if (node->is(Kind::ElementAccessExpression) && node->initializer->is(Kind::Identifier)) {
                Symbol* const symbol = c.getResolvedSymbol(node->initializer);
                if (isStableIndexSymbol(c, symbol))
                    part = ".@" + std::to_string(symbol->id);
            }
            if (part.empty())
                return part;
            const std::string key = getFlowCacheKey(c, node->expression, declaredType, initialType, flowContainer);
            return key.empty() ? key : key + part;
        }
        case Kind::ObjectBindingPattern:
        case Kind::ArrayBindingPattern:
        case Kind::FunctionDeclaration:
        case Kind::FunctionExpression:
        case Kind::ArrowFunction:
        case Kind::MethodDeclaration: return nodeId(node) + '#' + std::to_string(declaredType->id);
        default: return std::string();
    }
}

}  // namespace local
}  // namespace

// --------------------------------------------------------------------------------------------------- one reference ---

/// A type at a flow node, or none: the node says nothing about the reference. It is incomplete while a loop around it is
/// still being worked out.
struct FlowType
{
    Type* type = nullptr;
    bool incomplete = false;
    explicit operator bool() const { return type != nullptr; }
};

/// One call of getFlowTypeOfReference. Its inner functions in TypeScript are the methods.
struct FlowState
{
    Checker& c;
    Node* reference;
    Type* declaredType;
    Type* initialType;
    Node* flowContainer;
    std::string key;
    bool isKeySet = false;
    int flowDepth = 0;
    std::size_t sharedFlowStart;
    PoolVector<FlowNode*> reduceLabels;

    const std::string& getOrSetCacheKey()
    {
        if (!isKeySet) {
            isKeySet = true;
            key = local::getFlowCacheKey(c, reference, declaredType, initialType, flowContainer);
        }
        return key;
    }
    FlowType createFlowType(Type* type, bool incomplete) const
    {
        // The silent never type raises no errors: the loop may find more.
        return {incomplete && type->flags & TypeFlags::Never ? c.silentNeverType : type, incomplete};
    }

    FlowType getTypeAtFlowNode(FlowNode* flow);
    FlowType getTypeAtFlowAssignment(FlowNode* flow);
    FlowType getTypeAtFlowCall(FlowNode* flow);
    FlowType getTypeAtFlowArrayMutation(FlowNode* flow);
    FlowType getTypeAtFlowCondition(FlowNode* flow);
    FlowType getTypeAtSwitchClause(FlowNode* flow);
    FlowType getTypeAtFlowBranchLabel(FlowNode* flow);
    FlowType getTypeAtFlowLoopLabel(FlowNode* flow);
    Type* getUnionOrEvolvingArrayType(const TypeVec& types, UnionReduction subtypeReduction);

    Node* getCandidateDiscriminantPropertyAccess(Node* expr);
    Node* getDiscriminantPropertyAccess(Node* expr, Type* computedType);
    Type* narrowTypeByDiscriminant(Type* type, Node* access, FunctionRef<Type*(Type*)> narrow);
    Type* narrowTypeByDiscriminantProperty(Type* type, Node* access, Kind op, Node* value, bool assumeTrue);
    Type* narrowTypeBySwitchOnDiscriminantProperty(Type* type, Node* access, FlowNode* flow);
    Type* narrowTypeByTruthiness(Type* type, Node* expr, bool assumeTrue);
    bool isTypePresencePossible(Type* type, Atom propName, bool assumeTrue);
    Type* narrowTypeByInKeyword(Type* type, Type* nameType, bool assumeTrue);
    Type* narrowTypeByBooleanComparison(Type* type, Node* expr, Node* boolean, Kind op, bool assumeTrue);
    Type* narrowTypeByBinaryExpression(Type* type, Node* expr, bool assumeTrue);
    Type* narrowTypeByPrivateIdentifierInInExpression(Type* type, Node* expr, bool assumeTrue);
    Type* narrowTypeByOptionalChainContainment(Type* type, Kind op, Node* value, bool assumeTrue);
    Type* narrowTypeByEquality(Type* type, Kind op, Node* value, bool assumeTrue);
    Type* narrowTypeByTypeof(Type* type, Node* typeOfExpr, Kind op, Node* literal, bool assumeTrue);
    Type* narrowTypeByLiteralExpression(Type* type, std::string_view literal, bool assumeTrue);
    Type* narrowTypeBySwitchOptionalChainContainment(Type* type, FlowNode* flow, FunctionRef<bool(Type*)> clauseCheck);
    Type* narrowTypeBySwitchOnDiscriminant(Type* type, FlowNode* flow);
    Type* narrowTypeByTypeName(Type* type, std::string_view typeName);
    Type* narrowTypeByTypeFacts(Type* type, Type* impliedType, std::uint32_t facts);
    Type* narrowTypeBySwitchOnTypeOf(Type* type, FlowNode* flow);
    Type* narrowTypeBySwitchOnTrue(Type* type, FlowNode* flow);
    bool isMatchingConstructorReference(Node* expr);
    Type* narrowTypeByConstructor(Type* type, Kind op, Node* identifier, bool assumeTrue);
    Type* narrowTypeByInstanceof(Type* type, Node* expr, bool assumeTrue);
    Type* getNarrowedType(Type* type, Type* candidate, bool assumeTrue, bool checkDerived);
    Type* getNarrowedTypeWorker(Type* type, Type* candidate, bool assumeTrue, bool checkDerived);
    Type* narrowTypeByCallExpression(Type* type, Node* callExpression, bool assumeTrue);
    Type* narrowTypeByTypePredicate(Type* type, TypePredicate* predicate, Node* callExpression, bool assumeTrue);
    Type* narrowTypeByAssertion(Type* type, Node* expr);
    Type* narrowType(Type* type, Node* expr, bool assumeTrue);
    Type* narrowTypeByOptionality(Type* type, Node* expr, bool assumePresent);
};

FlowType FlowState::getTypeAtFlowNode(FlowNode* flow)
{
    if (flowDepth == 2000) {
        // Go no deeper, and analyze no more of this function: the stack would overflow.
        c.flowAnalysisDisabled = true;
        const Node* const block = findAncestor(reference, [](Node* n) { return isFunctionOrModuleBlock(n); });
        SourceFile* const sourceFile = getSourceFileOfNode(reference);
        std::uint32_t start = 0, length = 0;
        getSpanOfTokenAtPosition(sourceFile, block ? block->list.empty() ? block->pos : block->list[0]->pos : 0, start, length);
        c.errorAt(sourceFile, start, length, Diagnostics::The_containing_function_or_module_body_is_too_large_for_control_flow_analysis);
        return {c.errorType, false};
    }
    ++flowDepth;
    FlowNode* sharedFlow = nullptr;
    for (;;) {
        const std::uint32_t flags = flow->flags;
        if (flags & FlowFlags::Shared) {
            // A node that is the antecedent of several others is worked out once in each getFlowTypeOfReference.
            for (std::size_t i = sharedFlowStart; i < c.sharedFlows.size(); ++i)
                if (c.sharedFlows[i].flow == flow) {
                    --flowDepth;
                    return {c.sharedFlows[i].type, c.sharedFlows[i].incomplete};
                }
            sharedFlow = flow;
        }
        FlowType type;
        if (flags & FlowFlags::Assignment) {
            type = getTypeAtFlowAssignment(flow);
        } else if (flags & FlowFlags::Call) {
            type = getTypeAtFlowCall(flow);
        } else if (flags & FlowFlags::Condition) {
            type = getTypeAtFlowCondition(flow);
        } else if (flags & FlowFlags::SwitchClause) {
            type = getTypeAtSwitchClause(flow);
        } else if (flags & FlowFlags::Label) {
            const FlowList* const antecedents = local::getBranchLabelAntecedents(flow, reduceLabels);
            if (antecedents && !antecedents->next) {
                flow = antecedents->flow;
                continue;
            }
            type = flags & FlowFlags::BranchLabel ? getTypeAtFlowBranchLabel(flow) : getTypeAtFlowLoopLabel(flow);
        } else if (flags & FlowFlags::ArrayMutation) {
            type = getTypeAtFlowArrayMutation(flow);
        } else if (flags & FlowFlags::ReduceLabel) {
            reduceLabels.push_back(flow);
            type = getTypeAtFlowNode(flow->antecedent);
            reduceLabels.pop_back();
        } else if (flags & FlowFlags::Start) {
            // Go on in the function around this one, for a reference that has the same value there.
            Node* const container = flow->node;
            if (container && container != flowContainer && !isAccessExpression(reference) &&
                !(reference->is(Kind::ThisKeyword) && !container->is(Kind::ArrowFunction)) && container->flowNode) {
                flow = container->flowNode;
                continue;
            }
            type.type = initialType;
        } else {
            // Code that is never reached is reported elsewhere: raise no errors about types in it.
            type.type = local::convertAutoToAny(c, declaredType);
        }
        if (!type) {
            flow = flow->antecedent;
            continue;
        }
        if (sharedFlow)
            c.sharedFlows.push_back({sharedFlow, type.type, type.incomplete});
        --flowDepth;
        return type;
    }
}

FlowType FlowState::getTypeAtFlowAssignment(FlowNode* flow)
{
    Node* const node = flow->node;
    // An assignment narrows only a declared type that is a union, so only then the assigned type is needed.
    if (c.isMatchingReference(reference, node)) {
        if (!c.isReachableFlowNode(flow))
            return {c.unreachableNeverType, false};
        if (getAssignmentTargetKind(node) == AssignmentKind::Compound) {
            const FlowType flowType = getTypeAtFlowNode(flow->antecedent);
            return createFlowType(c.getBaseTypeOfLiteralType(flowType.type), flowType.incomplete);
        }
        if (declaredType == c.autoType || declaredType == c.autoArrayType) {
            if (local::isEmptyArrayAssignment(node))
                return {c.getEvolvingArrayType(c.neverType), false};
            Type* const assignedType = c.getWidenedLiteralType(local::getInitialOrAssignedType(c, node, reference));
            return {c.isTypeAssignableTo(assignedType, declaredType) ? assignedType : c.anyArrayType, false};
        }
        Type* const t = isInCompoundLikeAssignment(node) ? c.getBaseTypeOfLiteralType(declaredType) : declaredType;
        if (t->flags & TypeFlags::Union)
            return {c.getAssignmentReducedType(static_cast<UnionType*>(t), local::getInitialOrAssignedType(c, node, reference)), false};
        return {t, false};
    }
    // An assignment to "x" or "x.y" gives "x.y.z" its declared type again.
    if (c.containsMatchingReference(reference, node)) {
        if (!c.isReachableFlowNode(flow))
            return {c.unreachableNeverType, false};
        // The reference can be a property that was added to a function expression. That is not undone where the function is
        // declared.
        if (node->is(Kind::VariableDeclaration) && (isInJSFile(node) || isVarConstLike(node)) && node->initializer &&
            isFunctionExpressionOrArrowFunction(node->initializer))
            return getTypeAtFlowNode(flow->antecedent);
        return {declaredType, false};
    }
    // "for (const _ in ref)" has a body only for a "ref" that is something
    if (node->is(Kind::VariableDeclaration) && node->parent->parent->is(Kind::ForInStatement)) {
        Node* const object = node->parent->parent->expression;
        if (c.isMatchingReference(reference, object) || local::optionalChainContainsReference(c, object, reference)) {
            Type* const type = local::finalizeEvolvingArrayType(c, getTypeAtFlowNode(flow->antecedent).type);
            return {c.hasTypeFacts(type, TypeFacts::IsUndefinedOrNull) ? c.getNonNullableType(type) : type, false};
        }
    }
    return {};
}

Type* FlowState::narrowTypeByAssertion(Type* type, Node* expr)
{
    Node* const node = skipParentheses(expr);
    if (node->is(Kind::FalseKeyword))
        return c.unreachableNeverType;
    if (local::isEqualsKind(node, Kind::AmpersandAmpersandToken))
        return narrowTypeByAssertion(narrowTypeByAssertion(type, node->expression), node->initializer);
    if (local::isEqualsKind(node, Kind::BarBarToken))
        return c.getUnionType({narrowTypeByAssertion(type, node->expression), narrowTypeByAssertion(type, node->initializer)});
    return narrowType(type, node, true);
}

FlowType FlowState::getTypeAtFlowCall(FlowNode* flow)
{
    Signature* const signature = c.getEffectsSignature(flow->node);
    if (!signature)
        return {};
    TypePredicate* const predicate = c.getTypePredicateOfSignature(signature);
    if (predicate && (predicate->kind == TypePredicateKind::AssertsThis || predicate->kind == TypePredicateKind::AssertsIdentifier)) {
        const FlowType flowType = getTypeAtFlowNode(flow->antecedent);
        Type* const type = local::finalizeEvolvingArrayType(c, flowType.type);
        Type* narrowedType = type;
        if (predicate->type)
            narrowedType = narrowTypeByTypePredicate(type, predicate, flow->node, true);
        else if (predicate->kind == TypePredicateKind::AssertsIdentifier)
            if (Node* const argument = local::getTypePredicateArgument(predicate, flow->node))
                narrowedType = narrowTypeByAssertion(type, argument);
        return narrowedType == type ? flowType : createFlowType(narrowedType, flowType.incomplete);
    }
    if (c.getReturnTypeOfSignature(signature)->flags & TypeFlags::Never)
        return {c.unreachableNeverType, false};
    return {};
}

FlowType FlowState::getTypeAtFlowArrayMutation(FlowNode* flow)
{
    if (declaredType != c.autoType && declaredType != c.autoArrayType)
        return {};
    Node* const node = flow->node;
    const bool isCall = node->is(Kind::CallExpression);
    Node* const expr = isCall ? node->expression->expression : node->expression->expression;
    if (!c.isMatchingReference(reference, local::getReferenceCandidate(expr)))
        return {};
    const FlowType flowType = getTypeAtFlowNode(flow->antecedent);
    Type* const type = flowType.type;
    if (!(type->objectFlags & ObjectFlags::EvolvingArray))
        return flowType;
    Type* evolvedType = type;
    if (isCall) {
        for (Node* const argument : node->list)
            evolvedType = local::addEvolvingArrayElementType(c, evolvedType, argument);
    } else {
        // Without a context, and so without the caches: what is on the left would be checked again and again.
        Type* const indexType = c.getContextFreeTypeOfExpression(node->expression->initializer);
        if (c.isTypeAssignableToKind(indexType, TypeFlags::NumberLike))
            evolvedType = local::addEvolvingArrayElementType(c, evolvedType, node->initializer);
    }
    return evolvedType == type ? flowType : createFlowType(evolvedType, flowType.incomplete);
}

FlowType FlowState::getTypeAtFlowCondition(FlowNode* flow)
{
    const FlowType flowType = getTypeAtFlowNode(flow->antecedent);
    if (flowType.type->flags & TypeFlags::Never)
        return flowType;
    // When this gives never, and the type before is incomplete, the condition may still be reached: createFlowType makes it the
    // silent never type, which raises no errors.
    Type* const nonEvolvingType = local::finalizeEvolvingArrayType(c, flowType.type);
    Type* const narrowedType = narrowType(nonEvolvingType, flow->node, (flow->flags & FlowFlags::TrueCondition) != 0);
    return narrowedType == nonEvolvingType ? flowType : createFlowType(narrowedType, flowType.incomplete);
}

FlowType FlowState::getTypeAtSwitchClause(FlowNode* flow)
{
    Node* const expr = skipParentheses(flow->node->expression);
    const FlowType flowType = getTypeAtFlowNode(flow->antecedent);
    Type* type = flowType.type;
    if (c.isMatchingReference(reference, expr)) {
        type = narrowTypeBySwitchOnDiscriminant(type, flow);
    } else if (expr->is(Kind::TypeOfExpression) && c.isMatchingReference(reference, expr->expression)) {
        type = narrowTypeBySwitchOnTypeOf(type, flow);
    } else if (expr->is(Kind::TrueKeyword)) {
        type = narrowTypeBySwitchOnTrue(type, flow);
    } else {
        if (c.strictNullChecks) {
            if (local::optionalChainContainsReference(c, expr, reference))
                type = narrowTypeBySwitchOptionalChainContainment(
                    type, flow, [](Type* t) { return !(t->flags & (TypeFlags::Undefined | TypeFlags::Never)); });
            else if (expr->is(Kind::TypeOfExpression) && local::optionalChainContainsReference(c, expr->expression, reference))
                type = narrowTypeBySwitchOptionalChainContainment(type, flow, [](Type* t) {
                    return !(t->flags & TypeFlags::Never || (t->flags & TypeFlags::StringLiteral &&
                                                             str(static_cast<LiteralType*>(t)->stringValue) == "undefined"));
                });
        }
        if (Node* const access = getDiscriminantPropertyAccess(expr, type))
            type = narrowTypeBySwitchOnDiscriminantProperty(type, access, flow);
    }
    return createFlowType(type, flowType.incomplete);
}

FlowType FlowState::getTypeAtFlowBranchLabel(FlowNode* flow)
{
    TypeVec antecedentTypes;
    bool subtypeReduction = false, seenIncomplete = false;
    FlowNode* bypassFlow = nullptr;
    const auto add = [&](const FlowType& flowType) {
        local::pushIfUnique(antecedentTypes, flowType.type);
        // A type that is no part of the declared one, from "instanceof" or a type predicate, needs subtype reduction.
        if (!local::isTypeSubsetOf(c, flowType.type, initialType))
            subtypeReduction = true;
        if (flowType.incomplete)
            seenIncomplete = true;
    };
    for (const FlowList* a = local::getBranchLabelAntecedents(flow, reduceLabels); a; a = a->next) {
        FlowNode* const antecedent = a->flow;
        if (!bypassFlow && antecedent->flags & FlowFlags::SwitchClause && antecedent->clauseStart == antecedent->clauseEnd) {
            // the way past a switch statement that may have a clause for every value
            bypassFlow = antecedent;
            continue;
        }
        const FlowType flowType = getTypeAtFlowNode(antecedent);
        // The declared type of a reference that always has a value: the other antecedents can only add parts of it.
        if (flowType.type == declaredType && declaredType == initialType)
            return {flowType.type, false};
        add(flowType);
    }
    if (bypassFlow) {
        const FlowType flowType = getTypeAtFlowNode(bypassFlow);
        // Whether the switch has a clause for every value is asked only when it matters: it can lead to circles.
        if (!(flowType.type->flags & TypeFlags::Never) && !local::contains(antecedentTypes, flowType.type) &&
            !c.isExhaustiveSwitchStatement(bypassFlow->node)) {
            if (flowType.type == declaredType && declaredType == initialType)
                return {flowType.type, false};
            add(flowType);
        }
    }
    return createFlowType(getUnionOrEvolvingArrayType(antecedentTypes, subtypeReduction ? UnionReduction::Subtype : UnionReduction::Literal),
                          seenIncomplete);
}

FlowType FlowState::getTypeAtFlowLoopLabel(FlowNode* flow)
{
    const std::string& cacheKey = getOrSetCacheKey();
    if (cacheKey.empty())
        return {declaredType, false};
    // The maps do not move, so this one can be kept while others are made.
    std::unordered_map<std::string, Type*>& cache = c.flowLoopCaches[flow->id];
    const auto cachedType = [&]() -> Type* {
        const auto found = cache.find(cacheKey);
        return found == cache.end() ? nullptr : found->second;
    };
    if (Type* const cached = cachedType())
        return {cached, false};
    // This loop and this reference are in work already: give what is known of it. With no type yet (an outer reference depends
    // on itself in a loop), go on as if it were not there.
    for (int i = c.flowLoopStart; i < c.flowLoopCount; ++i) {
        const Checker::FlowLoop& loop = c.flowLoops[std::size_t(i)];
        if (loop.flow == flow && loop.key == cacheKey && !loop.types->empty())
            return createFlowType(getUnionOrEvolvingArrayType(TypeVec(*loop.types), UnionReduction::Literal), true);
    }
    TypeVec antecedentTypes;
    bool subtypeReduction = false, isFirst = true, isFirstIncomplete = false;
    for (const FlowList* a = flow->antecedents; a; a = a->next) {
        FlowType flowType;
        if (isFirst) {
            // The first antecedent is the way to the top of the loop from outside.
            flowType = getTypeAtFlowNode(a->flow);
            isFirstIncomplete = flowType.incomplete;
            isFirst = false;
        } else {
            // The others lead back to the loop.
            c.flowLoops.resize(std::size_t(c.flowLoopCount));
            c.flowLoops.push_back({flow, cacheKey, &antecedentTypes});
            ++c.flowLoopCount;
            const auto saveFlowTypeCache = c.flowTypeCache;
            c.flowTypeCache = nullptr;
            flowType = getTypeAtFlowNode(a->flow);
            c.flowTypeCache = saveFlowTypeCache;
            --c.flowLoopCount;
            // checkExpressionCached may have started and finished the same analysis meanwhile.
            if (Type* const cached = cachedType())
                return {cached, false};
        }
        local::pushIfUnique(antecedentTypes, flowType.type);
        if (!local::isTypeSubsetOf(c, flowType.type, initialType))
            subtypeReduction = true;
        // The other antecedents can only add parts of the declared type.
        if (flowType.type == declaredType)
            break;
    }
    // The result is incomplete when the way to the top is: an outer loop is in work.
    Type* const result =
        getUnionOrEvolvingArrayType(antecedentTypes, subtypeReduction ? UnionReduction::Subtype : UnionReduction::Literal);
    if (isFirstIncomplete)
        return createFlowType(result, true);
    cache[cacheKey] = result;
    return {result, false};
}

Type* FlowState::getUnionOrEvolvingArrayType(const TypeVec& types, UnionReduction subtypeReduction)
{
    TypeVec parts;
    if (local::isEvolvingArrayTypeList(types)) {
        for (Type* const t : types)
            parts.push_back(local::getElementTypeOfEvolvingArrayType(c, t));
        return c.getEvolvingArrayType(c.getUnionType(parts));
    }
    for (Type* const t : types)
        parts.push_back(local::finalizeEvolvingArrayType(c, t));
    Type* const result = local::recombineUnknownType(c, c.getUnionType(parts, subtypeReduction));
    if (result != declaredType && result->flags & declaredType->flags & TypeFlags::Union &&
        static_cast<UnionType*>(result)->types == static_cast<UnionType*>(declaredType)->types)
        return declaredType;
    return result;
}

// ------------------------------------------------------------------------------------------------------- narrowing ---

Node* FlowState::getCandidateDiscriminantPropertyAccess(Node* expr)
{
    if (isBindingPattern(reference) || isFunctionExpressionOrArrowFunction(reference) || isObjectLiteralMethod(reference)) {
        // getNarrowedTypeOfSymbol narrows the type a pattern or a list of parameters has as a whole. A variable of the same
        // pattern, or a parameter of the same list, can be the discriminant.
        if (expr->is(Kind::Identifier)) {
            Node* const declaration = c.getExportSymbolOfValueSymbolIfExported(c.getResolvedSymbol(expr))->valueDeclaration;
            if (declaration && (declaration->is(Kind::BindingElement) || declaration->is(Kind::Parameter)) &&
                reference == declaration->parent && !declaration->initializer && !declaration->token)
                return declaration;
        }
    } else if (isAccessExpression(expr)) {
        if (c.isMatchingReference(reference, expr->expression))
            return expr;
    } else if (expr->is(Kind::Identifier)) {
        const Symbol* const symbol = c.getResolvedSymbol(expr);
        if (local::isConstantVariable(symbol)) {
            Node* const declaration = symbol->valueDeclaration;
            const auto initializerOf = [](const Node* n) -> Node* {
                return n->is(Kind::VariableDeclaration) && !n->type && n->initializer ? skipParentheses(n->initializer) : nullptr;
            };
            // const x = obj.kind
            if (Node* const initializer = initializerOf(declaration);
                initializer && isAccessExpression(initializer) && c.isMatchingReference(reference, initializer->expression))
                return initializer;
            // const { kind: x } = obj
            if (declaration->is(Kind::BindingElement) && !declaration->initializer) {
                Node* const initializer = initializerOf(declaration->parent->parent);
                if (initializer && (initializer->is(Kind::Identifier) || isAccessExpression(initializer)) &&
                    c.isMatchingReference(reference, initializer))
                    return declaration;
            }
        }
    }
    return nullptr;
}

Node* FlowState::getDiscriminantPropertyAccess(Node* expr, Type* computedType)
{
    if (!(declaredType->flags & TypeFlags::Union) && !(computedType->flags & TypeFlags::Union))
        return nullptr;
    Node* const access = getCandidateDiscriminantPropertyAccess(expr);
    const Atom name = access ? c.getAccessedPropertyName(access) : nullptr;
    if (!name)
        return nullptr;
    // While the type is a part of the declared one, the declared one says what is a discriminant.
    Type* const type =
        declaredType->flags & TypeFlags::Union && local::isTypeSubsetOf(c, computedType, declaredType) ? declaredType : computedType;
    return c.isDiscriminantProperty(type, name) ? access : nullptr;
}

Type* FlowState::narrowTypeByDiscriminant(Type* type, Node* access, FunctionRef<Type*(Type*)> narrow)
{
    const Atom propName = c.getAccessedPropertyName(access);
    if (!propName)
        return type;
    const bool optionalChain = isOptionalChain(access);
    const bool isNonNullAccess = isAccessExpression(access) && access->expression->is(Kind::NonNullExpression);
    const bool removeNullable = c.strictNullChecks && (optionalChain || isNonNullAccess) && c.maybeTypeOfKind(type, TypeFlags::Nullable);
    Type* propType =
        c.getTypeOfPropertyOfType(removeNullable ? c.getTypeWithFacts(type, TypeFacts::NEUndefinedOrNull) : type, propName);
    if (!propType)
        return type;
    if (removeNullable && optionalChain)
        propType = c.getOptionalType(propType);
    Type* const narrowedPropType = narrow(propType);
    return c.filterType(type, [&](Type* t) {
        Type* discriminantType = c.getTypeOfPropertyOrIndexSignatureOfType(t, propName);
        if (!discriminantType)
            discriminantType = c.unknownType;
        return !(discriminantType->flags & TypeFlags::Never) && !(narrowedPropType->flags & TypeFlags::Never) &&
               c.areTypesComparable(narrowedPropType, discriminantType);
    });
}

Type* FlowState::narrowTypeByDiscriminantProperty(Type* type, Node* access, Kind op, Node* value, bool assumeTrue)
{
    if ((op == Kind::EqualsEqualsEqualsToken || op == Kind::ExclamationEqualsEqualsToken) && type->flags & TypeFlags::Union) {
        UnionType* const unionType = static_cast<UnionType*>(type);
        const Atom keyPropertyName = c.getKeyPropertyName(unionType);
        if (keyPropertyName && keyPropertyName == c.getAccessedPropertyName(access)) {
            if (Type* const candidate = c.getConstituentTypeForKeyType(unionType, c.getTypeOfExpression(value))) {
                if (op == (assumeTrue ? Kind::EqualsEqualsEqualsToken : Kind::ExclamationEqualsEqualsToken))
                    return candidate;
                Type* const keyType = c.getTypeOfPropertyOfType(candidate, keyPropertyName);
                return keyType && c.isUnitType(keyType) ? c.removeType(type, candidate) : type;
            }
        }
    }
    return narrowTypeByDiscriminant(type, access, [&](Type* t) { return narrowTypeByEquality(t, op, value, assumeTrue); });
}

Type* FlowState::narrowTypeBySwitchOnDiscriminantProperty(Type* type, Node* access, FlowNode* flow)
{
    if (flow->clauseStart < flow->clauseEnd && type->flags & TypeFlags::Union) {
        UnionType* const unionType = static_cast<UnionType*>(type);
        const Atom keyPropertyName = c.getKeyPropertyName(unionType);
        if (keyPropertyName && keyPropertyName == c.getAccessedPropertyName(access)) {
            const TypeVec& switchTypes = c.getSwitchClauseTypes(flow->node);
            TypeVec candidates;
            for (std::size_t i = flow->clauseStart; i < flow->clauseEnd && i < switchTypes.size(); ++i) {
                Type* const constituent = c.getConstituentTypeForKeyType(unionType, switchTypes[i]);
                candidates.push_back(constituent ? constituent : c.unknownType);
            }
            Type* const candidate = c.getUnionType(candidates);
            if (candidate != c.unknownType)
                return candidate;
        }
    }
    return narrowTypeByDiscriminant(type, access, [&](Type* t) { return narrowTypeBySwitchOnDiscriminant(t, flow); });
}

Type* FlowState::narrowTypeByTruthiness(Type* type, Node* expr, bool assumeTrue)
{
    const std::uint32_t facts = assumeTrue ? TypeFacts::Truthy : TypeFacts::Falsy;
    if (c.isMatchingReference(reference, expr))
        return c.getAdjustedTypeWithFacts(type, facts);
    if (c.strictNullChecks && assumeTrue && local::optionalChainContainsReference(c, expr, reference))
        type = c.getAdjustedTypeWithFacts(type, TypeFacts::NEUndefinedOrNull);
    if (Node* const access = getDiscriminantPropertyAccess(expr, type))
        return narrowTypeByDiscriminant(type, access, [&](Type* t) { return c.getTypeWithFacts(t, facts); });
    return type;
}

bool FlowState::isTypePresencePossible(Type* type, Atom propName, bool assumeTrue)
{
    const Symbol* const prop = c.getPropertyOfType(type, propName);
    return prop ? prop->flags & SymbolFlags::Optional || prop->checkFlags & CheckFlags::Partial || assumeTrue
                : c.getApplicableIndexInfoForName(type, propName) || !assumeTrue;
}

Type* FlowState::narrowTypeByInKeyword(Type* type, Type* nameType, bool assumeTrue)
{
    const Atom name = c.getPropertyNameFromType(nameType);
    // A property that some member of the type has takes away the members without it.
    if (c.someType(type, [&](Type* t) { return isTypePresencePossible(t, name, true); }))
        return c.filterType(type, [&](Type* t) { return isTypePresencePossible(t, name, assumeTrue); });
    // One that none has is added: the type and Record<"name", unknown>.
    Symbol* const recordSymbol = assumeTrue ? c.getGlobalRecordSymbol() : nullptr;
    if (!recordSymbol)
        return type;
    const TypeVec typeArguments{nameType, c.unknownType};
    return c.getIntersectionType({type, c.getTypeAliasInstantiation(recordSymbol, &typeArguments)});
}

Type* FlowState::narrowTypeByBooleanComparison(Type* type, Node* expr, Node* boolean, Kind op, bool assumeTrue)
{
    const bool isInequality = op != Kind::EqualsEqualsEqualsToken && op != Kind::EqualsEqualsToken;
    return narrowType(type, expr, (assumeTrue != boolean->is(Kind::TrueKeyword)) != !isInequality);
}

Type* FlowState::narrowTypeByBinaryExpression(Type* type, Node* expr, bool assumeTrue)
{
    const Kind op = expr->token->kind;
    switch (op) {
        case Kind::EqualsToken:
        case Kind::BarBarEqualsToken:
        case Kind::AmpersandAmpersandEqualsToken:
        case Kind::QuestionQuestionEqualsToken:
            return narrowTypeByTruthiness(narrowType(type, expr->initializer, assumeTrue), expr->expression, assumeTrue);
        case Kind::EqualsEqualsToken:
        case Kind::ExclamationEqualsToken:
        case Kind::EqualsEqualsEqualsToken:
        case Kind::ExclamationEqualsEqualsToken: {
            Node* const left = local::getReferenceCandidate(expr->expression);
            Node* const right = local::getReferenceCandidate(expr->initializer);
            if (left->is(Kind::TypeOfExpression) && isStringLiteralLike(right))
                return narrowTypeByTypeof(type, left, op, right, assumeTrue);
            if (right->is(Kind::TypeOfExpression) && isStringLiteralLike(left))
                return narrowTypeByTypeof(type, right, op, left, assumeTrue);
            if (c.isMatchingReference(reference, left))
                return narrowTypeByEquality(type, op, right, assumeTrue);
            if (c.isMatchingReference(reference, right))
                return narrowTypeByEquality(type, op, left, assumeTrue);
            if (c.strictNullChecks) {
                if (local::optionalChainContainsReference(c, left, reference))
                    type = narrowTypeByOptionalChainContainment(type, op, right, assumeTrue);
                else if (local::optionalChainContainsReference(c, right, reference))
                    type = narrowTypeByOptionalChainContainment(type, op, left, assumeTrue);
            }
            if (Node* const leftAccess = getDiscriminantPropertyAccess(left, type))
                return narrowTypeByDiscriminantProperty(type, leftAccess, op, right, assumeTrue);
            if (Node* const rightAccess = getDiscriminantPropertyAccess(right, type))
                return narrowTypeByDiscriminantProperty(type, rightAccess, op, left, assumeTrue);
            if (isMatchingConstructorReference(left))
                return narrowTypeByConstructor(type, op, right, assumeTrue);
            if (isMatchingConstructorReference(right))
                return narrowTypeByConstructor(type, op, left, assumeTrue);
            if (local::isBooleanLiteral(right) && !isAccessExpression(left))
                return narrowTypeByBooleanComparison(type, left, right, op, assumeTrue);
            if (local::isBooleanLiteral(left) && !isAccessExpression(right))
                return narrowTypeByBooleanComparison(type, right, left, op, assumeTrue);
            return type;
        }
        case Kind::InstanceOfKeyword: return narrowTypeByInstanceof(type, expr, assumeTrue);
        case Kind::InKeyword: {
            if (expr->expression->is(Kind::PrivateIdentifier))
                return narrowTypeByPrivateIdentifierInInExpression(type, expr, assumeTrue);
            Node* const target = local::getReferenceCandidate(expr->initializer);
            if (c.containsMissingType(type) && isAccessExpression(reference) &&
                c.isMatchingReference(reference->expression, target)) {
                Type* const leftType = c.getTypeOfExpression(expr->expression);
                if (local::isTypeUsableAsPropertyName(leftType) &&
                    c.getAccessedPropertyName(reference) == c.getPropertyNameFromType(leftType))
                    return c.getTypeWithFacts(type, assumeTrue ? TypeFacts::NEUndefined : TypeFacts::EQUndefined);
            }
            if (c.isMatchingReference(reference, target)) {
                Type* const leftType = c.getTypeOfExpression(expr->expression);
                if (local::isTypeUsableAsPropertyName(leftType))
                    return narrowTypeByInKeyword(type, leftType, assumeTrue);
            }
            return type;
        }
        case Kind::CommaToken: return narrowType(type, expr->initializer, assumeTrue);
        // The binder makes conditions of the parts of these. They come here whole from a condition that a constant stands for.
        case Kind::AmpersandAmpersandToken:
            return assumeTrue ? narrowType(narrowType(type, expr->expression, true), expr->initializer, true)
                              : c.getUnionType({narrowType(type, expr->expression, false), narrowType(type, expr->initializer, false)});
        case Kind::BarBarToken:
            return assumeTrue ? c.getUnionType({narrowType(type, expr->expression, true), narrowType(type, expr->initializer, true)})
                              : narrowType(narrowType(type, expr->expression, false), expr->initializer, false);
        default: return type;
    }
}

Type* FlowState::narrowTypeByPrivateIdentifierInInExpression(Type* type, Node* expr, bool assumeTrue)
{
    if (!c.isMatchingReference(reference, local::getReferenceCandidate(expr->initializer)))
        return type;
    Symbol* const symbol = c.lookupSymbolForPrivateIdentifierDeclaration(expr->expression->text, expr->expression);
    if (!symbol)
        return type;
    Symbol* const classSymbol = c.getParentOfSymbol(symbol);
    Type* const targetType =
        hasStaticModifier(symbol->valueDeclaration) ? c.getTypeOfSymbol(classSymbol) : c.getDeclaredTypeOfSymbol(classSymbol);
    return getNarrowedType(type, targetType, assumeTrue, true);
}

Type* FlowState::narrowTypeByOptionalChainContainment(Type* type, Kind op, Node* value, bool assumeTrue)
{
    // For "obj?.foo === value", "obj" is neither null nor undefined
    //  - in the true branch, when the type of the value has no undefined in it, and
    //  - in the false branch, when that type is undefined.
    // "!==" turns the branches around. With "==" and "!=", null counts as undefined.
    const bool equalsOperator = op == Kind::EqualsEqualsToken || op == Kind::EqualsEqualsEqualsToken;
    const std::uint32_t nullableFlags =
        op == Kind::EqualsEqualsToken || op == Kind::ExclamationEqualsToken ? TypeFlags::Nullable : TypeFlags::Undefined;
    Type* const valueType = c.getTypeOfExpression(value);
    const bool removeNullable =
        equalsOperator != assumeTrue
            ? c.everyType(valueType, [&](Type* t) { return (t->flags & nullableFlags) != 0; })
            : c.everyType(valueType, [&](Type* t) { return !(t->flags & (TypeFlags::AnyOrUnknown | nullableFlags)); });
    return removeNullable ? c.getAdjustedTypeWithFacts(type, TypeFacts::NEUndefinedOrNull) : type;
}

Type* FlowState::narrowTypeByEquality(Type* type, Kind op, Node* value, bool assumeTrue)
{
    if (type->flags & TypeFlags::Any)
        return type;
    if (op == Kind::ExclamationEqualsToken || op == Kind::ExclamationEqualsEqualsToken)
        assumeTrue = !assumeTrue;
    Type* const valueType = c.getTypeOfExpression(value);
    const bool doubleEquals = op == Kind::EqualsEqualsToken || op == Kind::ExclamationEqualsToken;
    if (valueType->flags & TypeFlags::Nullable) {
        if (!c.strictNullChecks)
            return type;
        const std::uint32_t facts = doubleEquals                        ? assumeTrue ? TypeFacts::EQUndefinedOrNull : TypeFacts::NEUndefinedOrNull
                                    : valueType->flags & TypeFlags::Null ? assumeTrue ? TypeFacts::EQNull : TypeFacts::NENull
                                    : assumeTrue                        ? TypeFacts::EQUndefined
                                                                        : TypeFacts::NEUndefined;
        return c.getAdjustedTypeWithFacts(type, facts);
    }
    if (assumeTrue) {
        if (!doubleEquals && (type->flags & TypeFlags::Unknown || c.someType(type, [&](Type* t) { return c.isEmptyAnonymousObjectType(t); }))) {
            if (valueType->flags & (TypeFlags::Primitive | TypeFlags::NonPrimitive) || c.isEmptyAnonymousObjectType(valueType))
                return valueType;
            if (valueType->flags & TypeFlags::Object)
                return c.nonPrimitiveType;
        }
        const auto isCoercibleUnderDoubleEquals = [&](const Type* source) {
            return source->flags & (TypeFlags::Number | TypeFlags::String | TypeFlags::BooleanLiteral) &&
                   valueType->flags & (TypeFlags::Number | TypeFlags::String | TypeFlags::Boolean);
        };
        Type* const filteredType = c.filterType(
            type, [&](Type* t) { return c.areTypesComparable(t, valueType) || (doubleEquals && isCoercibleUnderDoubleEquals(t)); });
        return local::replacePrimitivesWithLiterals(c, filteredType, valueType);
    }
    if (c.isUnitType(valueType))
        return c.filterType(type, [&](Type* t) { return !(c.isUnitLikeType(t) && c.areTypesComparable(t, valueType)); });
    return type;
}

Type* FlowState::narrowTypeByTypeof(Type* type, Node* typeOfExpr, Kind op, Node* literal, bool assumeTrue)
{
    if (op == Kind::ExclamationEqualsToken || op == Kind::ExclamationEqualsEqualsToken)
        assumeTrue = !assumeTrue;
    const std::string_view typeName = str(literal->text);
    Node* const target = local::getReferenceCandidate(typeOfExpr->expression);
    if (c.isMatchingReference(reference, target))
        return narrowTypeByLiteralExpression(type, typeName, assumeTrue);
    if (c.strictNullChecks && local::optionalChainContainsReference(c, target, reference) && assumeTrue == (typeName != "undefined"))
        type = c.getAdjustedTypeWithFacts(type, TypeFacts::NEUndefinedOrNull);
    if (Node* const propertyAccess = getDiscriminantPropertyAccess(target, type))
        return narrowTypeByDiscriminant(type, propertyAccess,
                                        [&](Type* t) { return narrowTypeByLiteralExpression(t, typeName, assumeTrue); });
    return type;
}

Type* FlowState::narrowTypeByLiteralExpression(Type* type, std::string_view literal, bool assumeTrue)
{
    return assumeTrue ? narrowTypeByTypeName(type, literal) : c.getAdjustedTypeWithFacts(type, local::typeofNEFacts(literal));
}

Type* FlowState::narrowTypeBySwitchOptionalChainContainment(Type* type, FlowNode* flow, FunctionRef<bool(Type*)> clauseCheck)
{
    if (flow->clauseStart == flow->clauseEnd)
        return type;
    const TypeVec& switchTypes = c.getSwitchClauseTypes(flow->node);
    for (std::size_t i = flow->clauseStart; i < flow->clauseEnd && i < switchTypes.size(); ++i)
        if (!clauseCheck(switchTypes[i]))
            return type;
    return c.getTypeWithFacts(type, TypeFacts::NEUndefinedOrNull);
}

Type* FlowState::narrowTypeBySwitchOnDiscriminant(Type* type, FlowNode* flow)
{
    const TypeVec& switchTypes = c.getSwitchClauseTypes(flow->node);
    if (switchTypes.empty())
        return type;
    TypeVec clauseTypes(switchTypes.begin() + flow->clauseStart, switchTypes.begin() + flow->clauseEnd);
    const bool hasDefaultClause = flow->clauseStart == flow->clauseEnd || local::contains(clauseTypes, c.neverType);
    if (type->flags & TypeFlags::Unknown && !hasDefaultClause) {
        // An unknown value that is equal to some object is an object: more is not known.
        for (Type*& t : clauseTypes) {
            if (t->flags & (TypeFlags::Primitive | TypeFlags::NonPrimitive))
                continue;
            if (!(t->flags & TypeFlags::Object))
                return type;
            t = c.nonPrimitiveType;
        }
        return c.getUnionType(clauseTypes);
    }
    Type* const discriminantType = c.getUnionType(clauseTypes);
    Type* const caseType =
        discriminantType->flags & TypeFlags::Never
            ? c.neverType
            : local::replacePrimitivesWithLiterals(
                  c, c.filterType(type, [&](Type* t) { return c.areTypesComparable(discriminantType, t); }), discriminantType);
    if (!hasDefaultClause)
        return caseType;
    Type* const defaultType = c.filterType(type, [&](Type* t) {
        if (!c.isUnitLikeType(t))
            return true;
        Type* const unit = t->flags & TypeFlags::Undefined ? c.undefinedType : c.getRegularTypeOfLiteralType(c.extractUnitType(t));
        return std::none_of(switchTypes.begin(), switchTypes.end(), [&](Type* switchType) {
            return switchType == unit || (c.isUnitType(switchType) && c.areTypesComparable(switchType, unit));
        });
    });
    return caseType->flags & TypeFlags::Never ? defaultType : c.getUnionType({caseType, defaultType});
}

Type* FlowState::narrowTypeByTypeName(Type* type, std::string_view typeName)
{
    if (typeName == "string")
        return narrowTypeByTypeFacts(type, c.stringType, TypeFacts::TypeofEQString);
    if (typeName == "number")
        return narrowTypeByTypeFacts(type, c.numberType, TypeFacts::TypeofEQNumber);
    if (typeName == "bigint")
        return narrowTypeByTypeFacts(type, c.bigintType, TypeFacts::TypeofEQBigInt);
    if (typeName == "boolean")
        return narrowTypeByTypeFacts(type, c.booleanType, TypeFacts::TypeofEQBoolean);
    if (typeName == "symbol")
        return narrowTypeByTypeFacts(type, c.esSymbolType, TypeFacts::TypeofEQSymbol);
    if (typeName == "object")
        return type->flags & TypeFlags::Any
                   ? type
                   : c.getUnionType({narrowTypeByTypeFacts(type, c.nonPrimitiveType, TypeFacts::TypeofEQObject),
                                     narrowTypeByTypeFacts(type, c.nullType, TypeFacts::EQNull)});
    if (typeName == "function")
        return type->flags & TypeFlags::Any ? type : narrowTypeByTypeFacts(type, c.globalFunctionType, TypeFacts::TypeofEQFunction);
    if (typeName == "undefined")
        return narrowTypeByTypeFacts(type, c.undefinedType, TypeFacts::EQUndefined);
    return narrowTypeByTypeFacts(type, c.nonPrimitiveType, TypeFacts::TypeofEQHostObject);
}

Type* FlowState::narrowTypeByTypeFacts(Type* type, Type* impliedType, std::uint32_t facts)
{
    return c.mapType(type, [&](Type* t) -> Type* {
        // A member that is a subtype of the implied type stays or goes by its facts: a function type is a subtype of "object",
        // and "typeof" does not say "object" for it. (In the strict subtype relation "object" is a subtype of {}, not the
        // other way round.)
        if (c.isTypeRelatedTo(t, impliedType, c.strictSubtypeRelation))
            return c.hasTypeFacts(t, facts) ? t : c.neverType;
        // Of a member that is a supertype the implied type is what is left.
        if (c.isTypeSubtypeOf(impliedType, t))
            return impliedType;
        // Other types may still have values in common, such as "string" and a type parameter.
        return c.hasTypeFacts(t, facts) ? c.getIntersectionType({t, impliedType}) : c.neverType;
    });
}

Type* FlowState::narrowTypeBySwitchOnTypeOf(Type* type, FlowNode* flow)
{
    const PoolVector<Atom>* const witnesses = c.getSwitchClauseTypeOfWitnesses(flow->node);
    if (!witnesses)
        return type;
    const std::size_t clauseStart = flow->clauseStart, clauseEnd = flow->clauseEnd;
    const int defaultIndex = local::defaultClauseIndex(flow->node->body->list);
    if (clauseStart == clauseEnd || (defaultIndex >= int(clauseStart) && defaultIndex < int(clauseEnd))) {
        // In the default clause the value is of none of the types of the other clauses.
        std::uint32_t notEqualFacts = 0;
        for (std::size_t i = 0; i < witnesses->size(); ++i)
            if ((i < clauseStart || i >= clauseEnd) && (*witnesses)[i])
                notEqualFacts |= local::typeofNEFacts(str((*witnesses)[i]));
        return c.filterType(type, [&](Type* t) { return c.getTypeFacts(t, notEqualFacts) == notEqualFacts; });
    }
    TypeVec types;
    for (std::size_t i = clauseStart; i < clauseEnd; ++i)
        types.push_back((*witnesses)[i] ? narrowTypeByTypeName(type, str((*witnesses)[i])) : c.neverType);
    return c.getUnionType(types);
}

Type* FlowState::narrowTypeBySwitchOnTrue(Type* type, FlowNode* flow)
{
    const NodeList clauses = flow->node->body->list;
    const std::size_t clauseStart = flow->clauseStart, clauseEnd = flow->clauseEnd;
    const int defaultIndex = local::defaultClauseIndex(clauses);
    const auto narrowAway = [&](std::size_t from, std::size_t to) {
        for (std::size_t i = from; i < to; ++i)
            if (clauses[i]->is(Kind::CaseClause))
                type = narrowType(type, clauses[i]->expression, false);
    };
    // None of the clauses before was taken; for the default clause, none of those after either.
    narrowAway(0, clauseStart);
    if (clauseStart == clauseEnd || (defaultIndex >= int(clauseStart) && defaultIndex < int(clauseEnd))) {
        narrowAway(clauseEnd, clauses.size());
        return type;
    }
    TypeVec types;
    for (std::size_t i = clauseStart; i < clauseEnd; ++i)
        types.push_back(clauses[i]->is(Kind::CaseClause) ? narrowType(type, clauses[i]->expression, true) : c.neverType);
    return c.getUnionType(types);
}

bool FlowState::isMatchingConstructorReference(Node* expr)
{
    const bool isConstructor = (expr->is(Kind::PropertyAccessExpression) && str(expr->name->text) == "constructor") ||
                               (expr->is(Kind::ElementAccessExpression) && isStringLiteralLike(expr->initializer) &&
                                str(expr->initializer->text) == "constructor");
    return isConstructor && c.isMatchingReference(reference, expr->expression);
}

Type* FlowState::narrowTypeByConstructor(Type* type, Kind op, Node* identifier, bool assumeTrue)
{
    // An object made by another constructor can still be of the type.
    if (assumeTrue ? op != Kind::EqualsEqualsToken && op != Kind::EqualsEqualsEqualsToken
                   : op != Kind::ExclamationEqualsToken && op != Kind::ExclamationEqualsEqualsToken)
        return type;
    Type* const identifierType = c.getTypeOfExpression(identifier);
    if (!local::isFunctionType(c, identifierType) && !c.isConstructorType(identifierType))
        return type;
    Symbol* const prototypeProperty = c.getPropertyOfTypeNamed(identifierType, "prototype");
    if (!prototypeProperty)
        return type;
    Type* const candidate = c.getTypeOfSymbol(prototypeProperty);
    if (c.isTypeAny(candidate) || candidate == c.globalObjectType || candidate == c.globalFunctionType)
        return type;
    if (c.isTypeAny(type))
        return candidate;
    return c.filterType(type, [&](Type* source) {
        // Two classes with the same members are the same type by structure, and yet their constructors differ.
        const auto isClass = [](const Type* t) { return t->flags & TypeFlags::Object && t->objectFlags & ObjectFlags::Class; };
        return isClass(source) || isClass(candidate) ? source->symbol == candidate->symbol : c.isTypeSubtypeOf(source, candidate);
    });
}

Type* FlowState::narrowTypeByInstanceof(Type* type, Node* expr, bool assumeTrue)
{
    Node* const left = local::getReferenceCandidate(expr->expression);
    if (!c.isMatchingReference(reference, left)) {
        if (assumeTrue && c.strictNullChecks && local::optionalChainContainsReference(c, left, reference))
            return c.getAdjustedTypeWithFacts(type, TypeFacts::NEUndefinedOrNull);
        return type;
    }
    Type* const rightType = c.getTypeOfExpression(expr->initializer);
    if (!c.isTypeDerivedFrom(rightType, c.globalObjectType))
        return type;
    // A [Symbol.hasInstance] method with a type predicate decides alone.
    Signature* const signature = c.getEffectsSignature(expr);
    const TypePredicate* const predicate = signature ? c.getTypePredicateOfSignature(signature) : nullptr;
    if (predicate && predicate->kind == TypePredicateKind::Identifier && predicate->parameterIndex == 0)
        return getNarrowedType(type, predicate->type, assumeTrue, true);
    if (!c.isTypeDerivedFrom(rightType, c.globalFunctionType))
        return type;
    Type* const instanceType = c.mapType(rightType, [&](Type* t) { return local::getInstanceType(c, t); });
    // "any" is not narrowed to exactly Object or Function; and the false branch says something only about an object type that
    // is not empty.
    if ((c.isTypeAny(type) && (instanceType == c.globalObjectType || instanceType == c.globalFunctionType)) ||
        (!assumeTrue && !(instanceType->flags & TypeFlags::Object && !c.isEmptyAnonymousObjectType(instanceType))))
        return type;
    return getNarrowedType(type, instanceType, assumeTrue, true);
}

Type* FlowState::getNarrowedType(Type* type, Type* candidate, bool assumeTrue, bool checkDerived)
{
    if (!(type->flags & TypeFlags::Union))
        return getNarrowedTypeWorker(type, candidate, assumeTrue, checkDerived);
    const std::uint64_t cacheKey = std::uint64_t(type->id) << 32 | candidate->id;
    auto& cache = c.narrowedTypes[(assumeTrue ? 1 : 0) | (checkDerived ? 2 : 0)];
    const auto cached = cache.find(cacheKey);
    if (cached != cache.end())
        return cached->second;
    Type* const result = getNarrowedTypeWorker(type, candidate, assumeTrue, checkDerived);
    cache[cacheKey] = result;
    return result;
}

Type* FlowState::getNarrowedTypeWorker(Type* type, Type* candidate, bool assumeTrue, bool checkDerived)
{
    if (!assumeTrue) {
        if (type == candidate)
            return c.neverType;
        if (checkDerived)
            return c.filterType(type, [&](Type* t) { return !c.isTypeDerivedFrom(t, candidate); });
        if (type->flags & TypeFlags::Unknown)
            type = c.unknownUnionType;
        Type* const trueType = getNarrowedType(type, candidate, true, false);
        return local::recombineUnknownType(c, c.filterType(type, [&](Type* t) { return !local::isTypeSubsetOf(c, t, trueType); }));
    }
    if (type->flags & TypeFlags::AnyOrUnknown || type == candidate)
        return candidate;
    // Keep the members of the type that have to do with the candidate, narrowed as far as it goes.
    const Atom keyPropertyName = type->flags & TypeFlags::Union ? c.getKeyPropertyName(static_cast<UnionType*>(type)) : nullptr;
    Type* const narrowedType = c.mapType(candidate, [&](Type* t) -> Type* {
        // With a discriminant there is one member to look at.
        Type* const discriminant = keyPropertyName ? c.getTypeOfPropertyOfType(t, keyPropertyName) : nullptr;
        Type* const matching = discriminant ? c.getConstituentTypeForKeyType(static_cast<UnionType*>(type), discriminant) : nullptr;
        // Of two related types the more specific one is taken. For "instanceof" that is a matter of names, for a type
        // predicate one of structure, where the strict relation goes first: it puts more types into an order.
        Type* const directlyRelated = c.mapType(matching ? matching : type, [&](Type* s) -> Type* {
            if (checkDerived)
                return c.isTypeDerivedFrom(s, t) ? s : c.isTypeDerivedFrom(t, s) ? t : c.neverType;
            return c.isTypeStrictSubtypeOf(s, t)   ? s
                   : c.isTypeStrictSubtypeOf(t, s) ? t
                   : c.isTypeSubtypeOf(s, t)       ? s
                   : c.isTypeSubtypeOf(t, s)       ? t
                                                   : c.neverType;
        });
        if (directlyRelated != c.neverType)
            return directlyRelated;
        // else intersections with the generic members that are related by their constraints
        return c.mapType(type, [&](Type* s) -> Type* {
            if (!c.maybeTypeOfKind(s, TypeFlags::Instantiable))
                return c.neverType;
            Type* constraint = c.getBaseConstraintOfType(s);
            if (!constraint)
                constraint = c.unknownType;
            const bool isRelated = checkDerived ? c.isTypeDerivedFrom(t, constraint) : c.isTypeSubtypeOf(t, constraint);
            return isRelated ? c.getIntersectionType({s, t}) : c.neverType;
        });
    });
    // When nothing is left, take the better one of the two types.
    return !(narrowedType->flags & TypeFlags::Never) ? narrowedType
           : c.isTypeSubtypeOf(candidate, type)      ? candidate
           : c.isTypeAssignableTo(type, candidate)   ? type
           : c.isTypeAssignableTo(candidate, type)   ? candidate
                                                     : c.getIntersectionType({type, candidate});
}

Type* FlowState::narrowTypeByCallExpression(Type* type, Node* callExpression, bool assumeTrue)
{
    if (local::hasMatchingArgument(c, callExpression, reference)) {
        Signature* const signature = assumeTrue || !isCallChain(callExpression) ? c.getEffectsSignature(callExpression) : nullptr;
        TypePredicate* const predicate = signature ? c.getTypePredicateOfSignature(signature) : nullptr;
        if (predicate && (predicate->kind == TypePredicateKind::This || predicate->kind == TypePredicateKind::Identifier))
            return narrowTypeByTypePredicate(type, predicate, callExpression, assumeTrue);
    }
    const Node* const callAccess = callExpression->expression;
    if (isAccessExpression(reference) && callAccess->is(Kind::PropertyAccessExpression) && c.containsMissingType(type) &&
        c.isMatchingReference(reference->expression, local::getReferenceCandidate(callAccess->expression)) &&
        callAccess->name->is(Kind::Identifier) && str(callAccess->name->text) == "hasOwnProperty" &&
        callExpression->list.size() == 1) {
        const Node* const argument = callExpression->list[0];
        if (isStringLiteralLike(argument) && c.getAccessedPropertyName(reference) == argument->text)
            return c.getTypeWithFacts(type, assumeTrue ? TypeFacts::NEUndefined : TypeFacts::EQUndefined);
    }
    return type;
}

Type* FlowState::narrowTypeByTypePredicate(Type* type, TypePredicate* predicate, Node* callExpression, bool assumeTrue)
{
    // "any" is not narrowed to exactly Object or Function.
    if (!predicate->type ||
        (c.isTypeAny(type) && (predicate->type == c.globalObjectType || predicate->type == c.globalFunctionType)))
        return type;
    Node* const predicateArgument = local::getTypePredicateArgument(predicate, callExpression);
    if (!predicateArgument)
        return type;
    if (c.isMatchingReference(reference, predicateArgument))
        return getNarrowedType(type, predicate->type, assumeTrue, false);
    if (c.strictNullChecks && local::optionalChainContainsReference(c, predicateArgument, reference) &&
        (assumeTrue ? !c.hasTypeFacts(predicate->type, TypeFacts::EQUndefined)
                    : c.everyType(predicate->type, [&](Type* t) { return local::isNullableType(c, t); })))
        type = c.getAdjustedTypeWithFacts(type, TypeFacts::NEUndefinedOrNull);
    if (Node* const access = getDiscriminantPropertyAccess(predicateArgument, type))
        return narrowTypeByDiscriminant(type, access,
                                        [&](Type* t) { return getNarrowedType(t, predicate->type, assumeTrue, false); });
    return type;
}

/// The type when "expr" is true, or false: the same type or a part of it.
Type* FlowState::narrowType(Type* type, Node* expr, bool assumeTrue)
{
    // "a?.b" and "a ?? b" ask whether "a" is there
    const Node* const parent = expr->parent;
    if (isExpressionOfOptionalChainRoot(expr) ||
        (parent && (local::isEqualsKind(parent, Kind::QuestionQuestionToken) || local::isEqualsKind(parent, Kind::QuestionQuestionEqualsToken)) &&
         parent->expression == expr))
        return narrowTypeByOptionality(type, expr, assumeTrue);
    switch (expr->kind) {
        case Kind::Identifier:
            // A constant that stands for a condition: look into the condition, at most five deep.
            if (!c.isMatchingReference(reference, expr) && c.inlineLevel < 5) {
                const Symbol* const symbol = c.getResolvedSymbol(expr);
                if (local::isConstantVariable(symbol)) {
                    const Node* const declaration = symbol->valueDeclaration;
                    if (declaration->is(Kind::VariableDeclaration) && !declaration->type && declaration->initializer &&
                        c.isConstantReference(reference)) {
                        ++c.inlineLevel;
                        Type* const result = narrowType(type, declaration->initializer, assumeTrue);
                        --c.inlineLevel;
                        return result;
                    }
                }
            }
            return narrowTypeByTruthiness(type, expr, assumeTrue);
        case Kind::ThisKeyword:
        case Kind::SuperKeyword:
        case Kind::PropertyAccessExpression:
        case Kind::ElementAccessExpression: return narrowTypeByTruthiness(type, expr, assumeTrue);
        case Kind::CallExpression: return narrowTypeByCallExpression(type, expr, assumeTrue);
        case Kind::ParenthesizedExpression:
        case Kind::NonNullExpression:
        case Kind::SatisfiesExpression: return narrowType(type, expr->expression, assumeTrue);
        case Kind::BinaryExpression: return narrowTypeByBinaryExpression(type, expr, assumeTrue);
        case Kind::PrefixUnaryExpression:
            return expr->op == Kind::ExclamationToken ? narrowType(type, expr->expression, !assumeTrue) : type;
        default: return type;
    }
}

Type* FlowState::narrowTypeByOptionality(Type* type, Node* expr, bool assumePresent)
{
    const std::uint32_t facts = assumePresent ? TypeFacts::NEUndefinedOrNull : TypeFacts::EQUndefinedOrNull;
    if (c.isMatchingReference(reference, expr))
        return c.getAdjustedTypeWithFacts(type, facts);
    if (Node* const access = getDiscriminantPropertyAccess(expr, type))
        return narrowTypeByDiscriminant(type, access, [&](Type* t) { return c.getTypeWithFacts(t, facts); });
    return type;
}

Type* Checker::getFlowTypeOfReference(Node* reference, Type* declaredType, Type* initialType, Node* flowContainer, FlowNode* flowNode)
{
    if (flowAnalysisDisabled)
        return errorType;
    if (!initialType)
        initialType = declaredType;
    if (!flowNode)
        flowNode = reference->flowNode;
    if (!flowNode)
        return declaredType;
    ++flowInvocationCount;
    const std::size_t sharedFlowStart = sharedFlows.size();
    FlowState state{*this, reference, declaredType, initialType, flowContainer, {}, false, 0, sharedFlowStart, {}};
    Type* const evolvedType = state.getTypeAtFlowNode(flowNode).type;
    sharedFlows.resize(sharedFlowStart);
    // "x" in "x.length", "x.push(value)", "x.unshift(value)" and "x[n] = value" has the type any[]: the array still grows, and
    // that is no use of an implicit any.
    Type* const resultType = evolvedType->objectFlags & ObjectFlags::EvolvingArray && isEvolvingArrayOperationTarget(reference)
                                 ? autoArrayType
                                 : local::finalizeEvolvingArrayType(*this, evolvedType);
    if (resultType == unreachableNeverType ||
        (reference->parent && reference->parent->is(Kind::NonNullExpression) && !(resultType->flags & TypeFlags::Never) &&
         getTypeWithFacts(resultType, TypeFacts::NEUndefinedOrNull)->flags & TypeFlags::Never))
        return declaredType;
    return resultType;
}

// ------------------------------------------------------------------------------------------------------- reachability ---

signed char& Checker::flowNodeState(PoolVector<signed char>& states, const FlowNode* flow)
{
    if (flow->id >= states.size())
        states.resize(std::max<std::size_t>(flow->id + 1, program.flowCount));
    return states[flow->id];
}

bool Checker::isReachableFlowNode(FlowNode* flow)
{
    PoolVector<FlowNode*> reduceLabels;
    const bool result = local::isReachableFlowNodeWorker(*this, reduceLabels, flow, false);
    lastFlowNode = flow;
    lastFlowNodeReachable = result;
    return result;
}

bool Checker::isPostSuperFlowNode(FlowNode* flow, bool noCacheCheck)
{
    PoolVector<FlowNode*> reduceLabels;
    return local::isPostSuperFlowNodeWorker(*this, reduceLabels, flow, noCacheCheck);
}

bool Checker::isFalseExpression(Node* expr)
{
    const Node* const node = skipParentheses(expr);
    if (local::isEqualsKind(node, Kind::AmpersandAmpersandToken))
        return isFalseExpression(node->expression) || isFalseExpression(node->initializer);
    if (local::isEqualsKind(node, Kind::BarBarToken))
        return isFalseExpression(node->expression) && isFalseExpression(node->initializer);
    return node->is(Kind::FalseKeyword);
}

Signature* Checker::getEffectsSignature(Node* node)
{
    if (Signature* const known = getNodeLinks(node).extra().effectsSignature)
        return known == unknownSignature ? nullptr : known;
    // A call that is a statement may be an assertion. To know that, a circle must not come up: it is looked at only when the
    // function has a type that is written down. Other calls may be type predicates. They stand in conditions, and the whole
    // type of the function can be asked for.
    Type* funcType = nullptr;
    if (node->is(Kind::BinaryExpression))
        funcType = local::getSymbolHasInstanceMethodOfObjectType(*this, checkNonNullExpression(node->initializer));
    else if (node->parent->is(Kind::ExpressionStatement))
        funcType = getTypeOfDottedName(node->expression, nullptr);
    else if (!node->expression->is(Kind::SuperKeyword))
        funcType = isOptionalChain(node) ? checkNonNullType(getOptionalExpressionType(checkExpression(node->expression), node->expression),
                                                            node->expression)
                                         : checkNonNullExpression(node->expression);
    Type* const apparentType = funcType ? getApparentType(funcType) : nullptr;
    const SignatureVec signatures = getSignaturesOfType(apparentType ? apparentType : unknownType, SignatureKind::Call);
    Signature* candidate = nullptr;
    if (signatures.size() == 1 && !signatures[0]->typeParameters)
        candidate = signatures[0];
    else if (std::any_of(signatures.begin(), signatures.end(),
                         [&](Signature* s) { return local::hasTypePredicateOrNeverReturnType(*this, s); }))
        candidate = getResolvedSignature(node);
    Signature* const signature =
        candidate && local::hasTypePredicateOrNeverReturnType(*this, candidate) ? candidate : unknownSignature;
    getNodeLinks(node).writeExtra().effectsSignature = signature;
    return signature == unknownSignature ? nullptr : signature;
}

Type* Checker::getExplicitTypeOfSymbol(Symbol* symbol, Diagnostic* diagnostic)
{
    symbol = resolveSymbol(symbol);
    // "for (const x of x.y)": the type of x would need itself.
    if (std::find(resolvingExplicitTypeOfSymbol.begin(), resolvingExplicitTypeOfSymbol.end(), symbol) !=
        resolvingExplicitTypeOfSymbol.end())
        return nullptr;
    resolvingExplicitTypeOfSymbol.push_back(symbol);
    Type* const type = getExplicitTypeOfSymbolWorker(symbol, diagnostic);
    resolvingExplicitTypeOfSymbol.pop_back();
    return type;
}

Type* Checker::getExplicitTypeOfSymbolWorker(Symbol* symbol, Diagnostic* diagnostic)
{
    if (symbol->flags & (SymbolFlags::Function | SymbolFlags::Method | SymbolFlags::Class | SymbolFlags::ValueModule))
        return getTypeOfSymbol(symbol);
    if (!(symbol->flags & (SymbolFlags::Variable | SymbolFlags::Property)))
        return nullptr;
    if (symbol->checkFlags & CheckFlags::Mapped) {
        Symbol* const origin = getSymbolLinks(symbol).property.read().syntheticOrigin;
        if (origin && getExplicitTypeOfSymbol(origin))
            return getTypeOfSymbol(symbol);
    }
    Node* const declaration = symbol->valueDeclaration;
    if (!declaration)
        return nullptr;
    if (local::isDeclarationWithExplicitTypeAnnotation(declaration))
        return getTypeOfSymbol(symbol);
    if (declaration->is(Kind::VariableDeclaration) && declaration->parent->parent->is(Kind::ForOfStatement)) {
        Node* const statement = declaration->parent->parent;
        if (Type* const expressionType = getTypeOfDottedName(statement->expression, nullptr))
            return checkIteratedTypeOrElementType(statement->token ? IterationUse::ForAwaitOf : IterationUse::ForOf, expressionType,
                                                  undefinedType, nullptr);
    }
    if (diagnostic)
        addRelatedInfo(diagnostic, createDiagnosticForNode(declaration, Diagnostics::_0_needs_an_explicit_type_annotation, {symbolToString(symbol)}));
    return nullptr;
}

// ------------------------------------------------------------------------------------------------------- references ---

Atom Checker::getAccessedPropertyName(Node* access)
{
    if (access->is(Kind::PropertyAccessExpression))
        return access->name->text;
    if (access->is(Kind::ElementAccessExpression)) {
        Node* const argument = access->initializer;
        if (isStringOrNumericLiteralLike(argument))
            return argument->text;
        return isEntityNameExpression(argument) ? local::tryGetNameFromEntityNameExpression(*this, argument) : nullptr;
    }
    if (access->is(Kind::BindingElement)) {
        if (!access->parent->is(Kind::ObjectBindingPattern))
            return intern(std::to_string(local::indexIn(access->parent->list, access)));
        Type* const type = local::getLiteralTypeFromPropertyName(*this, access->expression ? access->expression : access->name);
        return type->flags & TypeFlags::StringOrNumberLiteral ? getPropertyNameFromType(type) : nullptr;
    }
    if (access->is(Kind::Parameter))
        return intern(std::to_string(local::indexIn(access->parent->list, access)));
    return nullptr;
}

bool Checker::isMatchingReference(Node* source, Node* target)
{
    if (target->is(Kind::ParenthesizedExpression) || target->is(Kind::NonNullExpression))
        return isMatchingReference(source, target->expression);
    if (target->is(Kind::BinaryExpression))
        return (isAssignmentExpression(target) && isMatchingReference(source, target->expression)) ||
               (target->token->is(Kind::CommaToken) && isMatchingReference(source, target->initializer));
    switch (source->kind) {
        case Kind::MetaProperty:
            return target->is(Kind::MetaProperty) && source->op == target->op && source->name->text == target->name->text;
        case Kind::Identifier:
        case Kind::PrivateIdentifier:
            if (isThisInTypeQuery(source))
                return target->is(Kind::ThisKeyword);
            return (target->is(Kind::Identifier) && getResolvedSymbol(source) == getResolvedSymbol(target)) ||
                   ((target->is(Kind::VariableDeclaration) || target->is(Kind::BindingElement)) &&
                    getExportSymbolOfValueSymbolIfExported(getResolvedSymbol(source)) == getSymbolOfDeclaration(target));
        case Kind::ThisKeyword: return target->is(Kind::ThisKeyword);
        case Kind::SuperKeyword: return target->is(Kind::SuperKeyword);
        case Kind::NonNullExpression:
        case Kind::ParenthesizedExpression:
        case Kind::SatisfiesExpression: return isMatchingReference(source->expression, target);
        case Kind::PropertyAccessExpression:
        case Kind::ElementAccessExpression: {
            if (!isAccessExpression(target))
                return false;
            if (const Atom sourcePropertyName = getAccessedPropertyName(source))
                if (const Atom targetPropertyName = getAccessedPropertyName(target))
                    return targetPropertyName == sourcePropertyName && isMatchingReference(source->expression, target->expression);
            if (source->is(Kind::ElementAccessExpression) && target->is(Kind::ElementAccessExpression) &&
                source->initializer->is(Kind::Identifier) && target->initializer->is(Kind::Identifier)) {
                Symbol* const symbol = getResolvedSymbol(source->initializer);
                return symbol == getResolvedSymbol(target->initializer) && local::isStableIndexSymbol(*this, symbol) &&
                       isMatchingReference(source->expression, target->expression);
            }
            return false;
        }
        case Kind::QualifiedName:
            return isAccessExpression(target) && source->name->text == getAccessedPropertyName(target) &&
                   isMatchingReference(source->expression, target->expression);
        case Kind::BinaryExpression:
            return source->token->is(Kind::CommaToken) && isMatchingReference(source->initializer, target);
        default: return false;
    }
}

bool Checker::containsMatchingReference(Node* source, Node* target)
{
    while (isAccessExpression(source)) {
        source = source->expression;
        if (isMatchingReference(source, target))
            return true;
    }
    return false;
}

bool Checker::isConstantReference(Node* node)
{
    switch (node->kind) {
        case Kind::ThisKeyword: return true;
        case Kind::Identifier: {
            if (isThisInTypeQuery(node))
                return false;
            Symbol* const symbol = getResolvedSymbol(node);
            return local::isStableIndexSymbol(*this, symbol) ||
                   (symbol->valueDeclaration && symbol->valueDeclaration->is(Kind::FunctionExpression));
        }
        case Kind::PropertyAccessExpression:
        case Kind::ElementAccessExpression: {
            // checkPropertyAccess and checkIndexedAccess note the symbol before they come here.
            Symbol* const symbol = getNodeLinks(node).resolvedSymbol;
            return isConstantReference(node->expression) && isReadonlySymbol(symbol ? symbol : unknownSymbol);
        }
        case Kind::ObjectBindingPattern:
        case Kind::ArrayBindingPattern: {
            Node* const rootDeclaration = getRootDeclaration(node->parent);
            if (rootDeclaration->is(Kind::Parameter) || isCatchClauseVariableDeclarationOrBindingElement(rootDeclaration))
                return !isSomeSymbolAssigned(rootDeclaration);
            return rootDeclaration->is(Kind::VariableDeclaration) && isVarConstLike(rootDeclaration);
        }
        default: return false;
    }
}

bool Checker::isParameterOrMutableLocalVariable(Symbol* symbol)
{
    const Node* const declaration = symbol->valueDeclaration ? getRootDeclaration(symbol->valueDeclaration) : nullptr;
    return declaration && (declaration->is(Kind::Parameter) ||
                           (declaration->is(Kind::VariableDeclaration) && (declaration->parent->is(Kind::CatchClause) ||
                                                                           local::isMutableLocalVariableDeclaration(declaration))));
}

bool Checker::isSymbolAssigned(Symbol* symbol)
{
    return !isPastLastAssignment(symbol, nullptr);
}

bool Checker::isSymbolAssignedDefinitely(Symbol* symbol)
{
    if (!getSymbolLinks(symbol).extra().lastAssignmentPos && !isSymbolAssigned(symbol))
        return false;
    return getSymbolLinks(symbol).extra().lastAssignmentPos < 0;
}

bool Checker::isPastLastAssignment(Symbol* symbol, Node* location)
{
    Node* const parent = local::findFunctionOrSourceFile(symbol->valueDeclaration);
    if (!parent)
        return false;
    std::uint32_t& flags = getNodeLinks(parent).flags;
    if (!(flags & NodeCheckFlags::AssignmentsMarked)) {
        flags |= NodeCheckFlags::AssignmentsMarked;
        bool hasParentWithAssignmentsMarked = false;
        for (Node* n = local::findFunctionOrSourceFile(parent->parent); n && !hasParentWithAssignmentsMarked;
             n = local::findFunctionOrSourceFile(n->parent))
            hasParentWithAssignmentsMarked = (getNodeLinks(n).flags & NodeCheckFlags::AssignmentsMarked) != 0;
        if (!hasParentWithAssignmentsMarked)
            local::markNodeAssignments(*this, parent);
    }
    const int last = getSymbolLinks(symbol).extra().lastAssignmentPos;
    return !last || (location && std::uint32_t(std::abs(last)) < location->pos);
}

// ---------------------------------------------------------------------------------------------- types of assignments ---

Type* Checker::getAssignmentReducedType(UnionType* declaredType, Type* assignedType)
{
    if (declaredType == assignedType)
        return declaredType;
    if (assignedType->flags & TypeFlags::Never)
        return assignedType;
    const std::uint64_t key = std::uint64_t(declaredType->id) << 32 | assignedType->id;
    const auto cached = assignmentReducedTypes.find(key);
    if (cached != assignmentReducedTypes.end())
        return cached->second;
    Type* const filteredType = filterType(declaredType, [&](Type* t) { return local::typeMaybeAssignableTo(*this, assignedType, t); });
    // "x = true" gives a "boolean" the fresh type true, which widens to boolean again.
    Type* const reducedType = assignedType->flags & TypeFlags::BooleanLiteral && isFreshLiteralType(assignedType)
                                  ? mapType(filteredType, [&](Type* t) { return getFreshTypeOfLiteralType(t); })
                                  : filteredType;
    // The parts one by one can say less than the whole. Then nothing is narrowed.
    Type* const result = isTypeAssignableTo(assignedType, reducedType) ? reducedType : declaredType;
    assignmentReducedTypes[key] = result;
    return result;
}

Type* Checker::getInitialType(Node* node)
{
    return node->is(Kind::VariableDeclaration) ? local::getInitialTypeOfVariableDeclaration(*this, node)
                                               : local::getInitialTypeOfBindingElement(*this, node);
}

Type* Checker::getInitialOrAssignedType(FlowNode* flow)
{
    return local::getInitialOrAssignedType(*this, flow->node, flow->node);
}

Type* Checker::getTypeWithDefault(Type* type, Node* defaultExpression)
{
    return defaultExpression ? getUnionType({getNonUndefinedType(type), getTypeOfExpression(defaultExpression)}) : type;
}

Type* Checker::getTypeOfDestructuredProperty(Type* type, Node* name)
{
    Type* const nameType = local::getLiteralTypeFromPropertyName(*this, name);
    if (!local::isTypeUsableAsPropertyName(nameType))
        return errorType;
    const Atom text = getPropertyNameFromType(nameType);
    if (Type* const propType = getTypeOfPropertyOfType(type, text))
        return propType;
    const IndexInfo* const info = getApplicableIndexInfoForName(type, text);
    return local::orError(*this, includeUndefinedInIndexSignature(info ? info->type : nullptr));
}

Type* Checker::getTypeOfDestructuredArrayElement(Type* type, int index)
{
    if (everyType(type, [&](Type* t) { return local::isTupleLikeType(*this, t); }))
        if (Type* const elementType = local::getTupleElementType(*this, type, index))
            return elementType;
    return local::orError(*this, includeUndefinedInIndexSignature(checkIteratedTypeOrElementType(
                                     IterationUse::Destructuring, type, undefinedType, nullptr)));
}

Type* Checker::includeUndefinedInIndexSignature(Type* type)
{
    return type && isTrue(options.noUncheckedIndexedAccess) ? getUnionType({type, missingType}) : type;
}

Type* Checker::getTypeOfDestructuredSpreadExpression(Type* type)
{
    return createArrayType(
        local::orError(*this, checkIteratedTypeOrElementType(IterationUse::Destructuring, type, undefinedType, nullptr)));
}

const TypeVec& Checker::getSwitchClauseTypes(Node* switchStatement)
{
    if (!getNodeLinks(switchStatement).extra().switchTypes) {
        // Working out the types can lead here again: note them when all are there.
        TypeVec types;
        for (Node* const clause : switchStatement->body->list)
            types.push_back(clause->is(Kind::CaseClause) ? getRegularTypeOfLiteralType(getTypeOfExpression(clause->expression)) : neverType);
        NodeLinksExtra& links = getNodeLinks(switchStatement).writeExtra();
        if (!links.switchTypes)
            links.switchTypes = arena.make<TypeVec>(std::move(types));
    }
    return *getNodeLinks(switchStatement).extra().switchTypes;
}

PoolVector<Atom>* Checker::getSwitchClauseTypeOfWitnesses(Node* switchStatement)
{
    const auto known = switchClauseWitnesses.find(switchStatement);
    if (known != switchClauseWitnesses.end())
        return known->second;
    // The names of the "case" clauses of a switch on "typeof x"; null for the default clause and for a name that was there
    // before. No list at all when a clause has something else than a string.
    PoolVector<Atom> witnesses;
    for (const Node* const clause : switchStatement->body->list) {
        if (clause->is(Kind::CaseClause) && !isStringLiteralLike(clause->expression))
            return switchClauseWitnesses[switchStatement] = nullptr;
        const Atom text = clause->is(Kind::CaseClause) && !str(clause->expression->text).empty() ? clause->expression->text : static_cast<Atom>(nullptr);
        const bool isNew = std::find(witnesses.begin(), witnesses.end(), text) == witnesses.end();
        witnesses.push_back(isNew ? text : nullptr);
    }
    return switchClauseWitnesses[switchStatement] = arena.make<PoolVector<Atom>>(std::move(witnesses));
}

// ------------------------------------------------------------------------------------------------------- type facts ---

std::uint32_t Checker::getTypeFacts(Type* type, std::uint32_t mask)
{
    return local::getTypeFactsWorker(*this, type, mask) & mask;
}

Type* Checker::getTypeWithFacts(Type* type, std::uint32_t include)
{
    return filterType(type, [&](Type* t) { return hasTypeFacts(t, include); });
}

/// Like getTypeWithFacts, and it also takes null and undefined out of what may hold them without saying so: unknown, {} and
/// type parameters.
Type* Checker::getAdjustedTypeWithFacts(Type* type, std::uint32_t facts)
{
    Type* const reduced = local::recombineUnknownType(
        *this, getTypeWithFacts(strictNullChecks && type->flags & TypeFlags::Unknown ? unknownUnionType : type, facts));
    if (!strictNullChecks)
        return reduced;
    switch (facts) {
        case TypeFacts::NEUndefined:
            return local::removeNullableByIntersection(*this, reduced, TypeFacts::EQUndefined, TypeFacts::EQNull, TypeFacts::IsNull, nullType);
        case TypeFacts::NENull:
            return local::removeNullableByIntersection(*this, reduced, TypeFacts::EQNull, TypeFacts::EQUndefined, TypeFacts::IsUndefined,
                                                       undefinedType);
        case TypeFacts::NEUndefinedOrNull:
        case TypeFacts::Truthy:
            return mapType(reduced, [&](Type* t) {
                return hasTypeFacts(t, TypeFacts::EQUndefinedOrNull) ? getGlobalNonNullableTypeInstantiation(t) : t;
            });
        default: return reduced;
    }
}

// ------------------------------------------------------------------------------------------------------- evolving arrays ---

Type* Checker::getEvolvingArrayType(Type* elementType)
{
    Type*& type = evolvingArrayTypes[elementType->id];
    if (!type) {
        ObjectType* const result = createObjectType(ObjectFlags::EvolvingArray);
        result->extra.write().elementType = elementType;
        type = result;
    }
    return type;
}

Type* Checker::getFinalArrayType(Type* evolvingArrayType)
{
    ObjectType* const type = static_cast<ObjectType*>(evolvingArrayType);
    if (!type->extra.read().finalArrayType) {
        Type* const elementType = type->extra.read().elementType;
        type->extra.write().finalArrayType =
            elementType->flags & TypeFlags::Never
                ? autoArrayType
                : createArrayType(elementType->flags & TypeFlags::Union
                                      ? getUnionType(static_cast<UnionType*>(elementType)->types, UnionReduction::Subtype)
                                      : elementType);
    }
    return type->extra.read().finalArrayType;
}

bool Checker::isEvolvingArrayOperationTarget(Node* node)
{
    const Node* const root = local::getReferenceRoot(node);
    const Node* const parent = root->parent;
    if (!parent)
        return false;
    if (parent->is(Kind::PropertyAccessExpression) &&
        (str(parent->name->text) == "length" ||
         (parent->parent->is(Kind::CallExpression) && parent->name->is(Kind::Identifier) && isPushOrUnshiftIdentifier(parent->name))))
        return true;
    return parent->is(Kind::ElementAccessExpression) && parent->expression == root &&
           local::isEqualsKind(parent->parent, Kind::EqualsToken) && parent->parent->expression == parent &&
           !isAssignmentTarget(parent->parent) &&
           isTypeAssignableToKind(getTypeOfExpression(parent->initializer), TypeFlags::NumberLike);
}

// ------------------------------------------------------------------------------------------------- types of properties ---

Type* Checker::getNarrowableTypeForReference(Type* type, Node* reference, std::uint32_t checkMode)
{
    if (isNoInferType(type))
        type = static_cast<SubstitutionType*>(type)->baseType;
    // A type parameter "T extends string | undefined" gives way to its constraint, so that it can be narrowed, where the
    // constraint is what counts: when members of the value are used, or when the context wants a type without type parameters.
    const bool substituteConstraints =
        !(checkMode & CheckMode::Inferential) &&
        someType(type, [&](Type* t) { return local::isGenericTypeWithUnionConstraint(*this, t); }) &&
        (local::isConstraintPosition(*this, type, reference) ||
         local::hasContextualTypeWithNoGenericTypes(*this, reference, checkMode));
    return substituteConstraints ? mapType(type, [&](Type* t) { return getBaseConstraintOrType(t); }) : type;
}

/// "this.name" as it is at the end of a constructor or a static block: a node of the checker's own.
Node* Checker::createThisPropertyReference(Symbol* symbol, Node* container)
{
    const bool isPrivate = isPrivateIdentifierSymbol(symbol);
    Node* const reference = arena.make<Node>();
    Node* const object = arena.make<Node>();
    Node* const name = arena.make<Node>();
    reference->kind = Kind::PropertyAccessExpression;
    reference->expression = object;
    reference->name = name;
    reference->parent = container;
    reference->flowNode = container->ext ? container->ext->returnFlowNode : nullptr;
    object->kind = Kind::ThisKeyword;
    object->parent = reference;
    name->kind = isPrivate ? Kind::PrivateIdentifier : Kind::Identifier;
    name->text = isPrivate ? intern(symbolName(symbol)) : symbol->escapedName;
    name->parent = reference;
    for (Node* const n : {reference, object, name}) {
        n->pos = n->end = container->pos;
        n->flags = NodeFlags::Synthesized;
    }
    return reference;
}

Type* Checker::getFlowTypeInStaticBlocks(Symbol* symbol, const PoolVector<Node*>& staticBlocks)
{
    for (Node* const staticBlock : staticBlocks) {
        Type* const flowType = getFlowTypeOfProperty(createThisPropertyReference(symbol, staticBlock), symbol);
        if (noImplicitAny && (flowType == autoType || flowType == autoArrayType))
            error(symbol->valueDeclaration, Diagnostics::Member_0_implicitly_has_an_1_type, {symbolToString(symbol), typeToString(flowType)});
        // Null and undefined alone say nothing about the type.
        if (!everyType(flowType, [&](Type* t) { return local::isNullableType(*this, t); }))
            return local::convertAutoToAny(*this, flowType);
    }
    return nullptr;
}

Type* Checker::getFlowTypeInConstructor(Symbol* symbol, Node* constructor)
{
    Type* const flowType = getFlowTypeOfProperty(createThisPropertyReference(symbol, constructor), symbol);
    if (noImplicitAny && (flowType == autoType || flowType == autoArrayType))
        error(symbol->valueDeclaration, Diagnostics::Member_0_implicitly_has_an_1_type, {symbolToString(symbol), typeToString(flowType)});
    if (everyType(flowType, [&](Type* t) { return local::isNullableType(*this, t); }))
        return nullptr;
    return local::convertAutoToAny(*this, flowType);
}

Type* Checker::getFlowTypeOfProperty(Node* reference, Symbol* prop)
{
    Type* initialType = nullptr;
    if (const Node* const declaration = prop ? prop->valueDeclaration : nullptr) {
        // isAutoTypedProperty: a declaration without a type and without an initializer, where that is an implicit any
        const bool isAutoTyped = declaration->is(Kind::PropertyDeclaration) && !getEffectiveTypeAnnotationNode(declaration) &&
                                 !declaration->initializer && noImplicitAny;
        if (!isAutoTyped || getEffectiveModifierFlags(declaration) & ModifierFlags::Ambient)
            initialType = getTypeOfPropertyInBaseClass(prop);
    }
    return getFlowTypeOfReference(reference, autoType, initialType ? initialType : undefinedType);
}

Type* Checker::getFlowTypeOfAccessExpression(Node* node, Symbol* prop, Type* propType, Node* errorNode, std::uint32_t checkMode)
{
    // Only a reference that is not assigned to here has a flow type, and only when it is a variable, a property, an accessor or
    // a method that can be one of several.
    const AssignmentKind assignmentKind = getAssignmentTargetKind(node);
    if (assignmentKind == AssignmentKind::Definite)
        return removeMissingType(propType, prop && prop->flags & SymbolFlags::Optional);
    if (prop && !(prop->flags & (SymbolFlags::Variable | SymbolFlags::Property | SymbolFlags::Accessor)) &&
        !(prop->flags & SymbolFlags::Method && propType->flags & TypeFlags::Union)) {
        // isDuplicatedCommonJSExport: "exports.x" that a JavaScript file assigns several times
        const PoolVector<Node*>& declarations = prop->declarations;
        if (declarations.size() < 2 || !isInJSFile(declarations[0]) ||
            !std::any_of(declarations.begin(), declarations.end(),
                         [](const Node* d) { return d->is(Kind::BinaryExpression) || isAccessExpression(d); }))
            return propType;
    }
    if (propType == autoType)
        return getFlowTypeOfProperty(node, prop);
    propType = getNarrowableTypeForReference(propType, node, checkMode);
    // "this.x" in the constructor of the class that declares "x" without a value: it has none until it gets one.
    bool assumeUninitialized = false;
    const Node* const declaration = prop ? prop->valueDeclaration : nullptr;
    if (strictNullChecks && strictPropertyInitialization && isAccessExpression(node) && node->expression->is(Kind::ThisKeyword)) {
        if (declaration && local::isPropertyWithoutInitializer(declaration) && !isStatic(declaration)) {
            const Node* const flowContainer = local::getControlFlowContainer(node);
            assumeUninitialized = flowContainer->is(Kind::Constructor) && flowContainer->parent == declaration->parent &&
                                  !(declaration->flags & NodeFlags::Ambient);
        }
    } else if (strictNullChecks && declaration) {
        // "f.x" of a function "f" that gets its properties by assignments. The declaration is the assignment, or what is left
        // of the "=".
        const Node* const access = declaration->is(Kind::BinaryExpression) ? declaration->expression : declaration;
        assumeUninitialized = access->is(Kind::PropertyAccessExpression) && access->parent->is(Kind::BinaryExpression) &&
                              getAssignmentDeclarationKind(access->parent) != AssignmentDeclarationKind::None &&
                              local::getControlFlowContainer(node) == local::getControlFlowContainer(access);
    }
    Type* const flowType = getFlowTypeOfReference(node, propType, assumeUninitialized ? getOptionalType(propType) : propType);
    if (assumeUninitialized && !local::containsUndefinedType(propType) && local::containsUndefinedType(flowType)) {
        error(errorNode, Diagnostics::Property_0_is_used_before_being_assigned, {symbolToString(prop)});
        // The declared type raises no more errors after this one.
        return propType;
    }
    return assignmentKind != AssignmentKind::None ? getBaseTypeOfLiteralType(flowType) : flowType;
}

// ------------------------------------------------------------------------------------------------------- key properties ---

Atom Checker::getKeyPropertyName(UnionType* unionType)
{
    const TypeVec& types = unionType->types;
    const std::uint32_t objectLike = TypeFlags::Object | TypeFlags::InstantiableNonPrimitive;
    // A map is worth its cost only for unions of many object types.
    if (types.size() < 10 || unionType->objectFlags & ObjectFlags::PrimitiveUnion ||
        std::count_if(types.begin(), types.end(), [&](const Type* t) { return (t->flags & objectLike) != 0; }) < 10)
        return nullptr;
    if (!unionType->keyPropertyNameComputed) {
        // The first property that has a unit type in one of the members.
        Atom keyPropertyName = nullptr;
        for (std::size_t i = 0; i < types.size() && !keyPropertyName; ++i)
            if (types[i]->flags & objectLike)
                for (Symbol* const p : getPropertiesOfType(types[i]))
                    if (isUnitType(getTypeOfSymbol(p))) {
                        keyPropertyName = p->escapedName;
                        break;
                    }
        auto* const map = keyPropertyName ? local::mapTypesByKeyProperty(*this, types, keyPropertyName) : nullptr;
        unionType->keyPropertyName = map ? keyPropertyName : nullptr;
        unionType->constituentMap = map;
        unionType->keyPropertyNameComputed = true;
    }
    return unionType->keyPropertyName;
}

Type* Checker::getConstituentTypeForKeyType(UnionType* unionType, Type* keyType)
{
    if (!unionType->constituentMap)
        return nullptr;
    const auto found = unionType->constituentMap->find(getRegularTypeOfLiteralType(keyType)->id);
    // "unknown" stands for several members with one key.
    return found != unionType->constituentMap->end() && found->second != unknownType ? found->second : nullptr;
}

Type* Checker::getMatchingUnionConstituentForType(UnionType* unionType, Type* type)
{
    const Atom keyPropertyName = getKeyPropertyName(unionType);
    Type* const propType = keyPropertyName ? getTypeOfPropertyOfType(type, keyPropertyName) : nullptr;
    return propType ? getConstituentTypeForKeyType(unionType, propType) : nullptr;
}

Type* Checker::getMatchingUnionConstituentForObjectLiteral(UnionType* unionType, Node* node)
{
    const Atom keyPropertyName = getKeyPropertyName(unionType);
    if (!keyPropertyName)
        return nullptr;
    for (const Node* const p : node->list)
        if (p->symbol && p->is(Kind::PropertyAssignment) && p->symbol->escapedName == keyPropertyName &&
            local::isPossiblyDiscriminantValue(p->initializer))
            return getConstituentTypeForKeyType(unionType, getContextFreeTypeOfExpression(p->initializer));
    return nullptr;
}

}  // namespace tsc
}  // namespace internal
}  // namespace script
