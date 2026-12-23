// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Relations between types, second part: simple types and enums, comparisons of signatures and properties, variances, what a
// type is compared as (getNormalizedType), questions about object types, the member of a union that is closest to a type,
// and the search for the part of an expression that an error is about (elaborateError).
#include "script/internal/tsc/checker.hpp"

#include <algorithm>

namespace script {
namespace internal {
namespace tsc {

namespace {

namespace D = Diagnostics;

using ErrorReporter = FunctionRef<void(const Message&, const MessageArgs&)>;
using PairComparer = FunctionRef<Ternary(Type*, Type*)>;

std::uint32_t objectFlagsOf(const Type* type)
{
    return (type->flags & TypeFlags::Object) ? type->objectFlags : 0;
}

const TypeVec& memberTypes(const Type* type)
{
    return static_cast<const UnionOrIntersectionType*>(type)->types;
}

template <class Test>
bool someMember(const Type* type, Test test)
{
    const TypeVec& types = memberTypes(type);
    return std::any_of(types.begin(), types.end(), test);
}

template <class Test>
bool everyMember(const Type* type, Test test)
{
    const TypeVec& types = memberTypes(type);
    return std::all_of(types.begin(), types.end(), test);
}

Node* firstDeclaration(const Symbol* symbol)
{
    return symbol && !symbol->declarations.empty() ? symbol->declarations.front() : nullptr;
}

bool typeHasCallOrConstructSignatures(Checker& c, Type* type)
{
    return !c.getSignaturesOfType(type, SignatureKind::Call).empty() ||
           !c.getSignaturesOfType(type, SignatureKind::Construct).empty();
}

/// The literal values of two literal types of one kind.
bool sameLiteralValue(const Type* a, const Type* b)
{
    const auto* s = static_cast<const LiteralType*>(a);
    const auto* t = static_cast<const LiteralType*>(b);
    if ((a->flags & b->flags & TypeFlags::StringLiteral) ||
        (a->flags & b->flags & TypeFlags::BigIntLiteral))
        return s->stringValue == t->stringValue;
    if (a->flags & b->flags & TypeFlags::NumberLiteral)
        return s->numberValue == t->numberValue;
    if (a->flags & b->flags & TypeFlags::BooleanLiteral)
        return s->booleanValue == t->booleanValue;
    return false;
}

/// undefined | null | {}: every value there is.
bool isUnknownLikeUnionType(Checker& c, Type* type)
{
    if (!c.strictNullChecks || !(type->flags & TypeFlags::Union))
        return false;
    if (!(type->objectFlags & ObjectFlags::IsUnknownLikeUnionComputed)) {
        const TypeVec& types = memberTypes(type);
        type->objectFlags |= ObjectFlags::IsUnknownLikeUnionComputed;
        if (types.size() >= 3 && (types[0]->flags & TypeFlags::Undefined) &&
            (types[1]->flags & TypeFlags::Null) &&
            std::any_of(types.begin(), types.end(),
                        [&](Type* t) { return c.isEmptyAnonymousObjectType(t); }))
            type->objectFlags |= ObjectFlags::IsUnknownLikeUnion;
    }
    return (type->objectFlags & ObjectFlags::IsUnknownLikeUnion) != 0;
}

/// "class A { static #x }" makes a property that nothing outside of the class can name.
bool isStaticPrivateIdentifierProperty(const Symbol* s)
{
    return s->valueDeclaration && isPrivateIdentifierClassElementDeclaration(s->valueDeclaration) &&
           isStatic(s->valueDeclaration);
}

bool isArrayLikeType(Checker& c, Type* type)
{
    // any[] | readonly any[] | [...]: an empty object literal is none, null and undefined fit without strictNullChecks.
    return c.isArrayType(type) || (!(type->flags & TypeFlags::Nullable) &&
                                   c.isTypeAssignableTo(type, c.anyReadonlyArrayType));
}

bool isTupleLikeType(Checker& c, Type* type)
{
    if (c.isTupleType(type) || c.getPropertyOfTypeNamed(type, "0"))
        return true;
    if (!isArrayLikeType(c, type))
        return false;
    Type* lengthType = c.getTypeOfPropertyOfType(type, intern("length"));
    return lengthType && c.everyType(lengthType, [](Type* t) {
        return (t->flags & TypeFlags::NumberLiteral) != 0;
    });
}

bool isTypeUsableAsPropertyName(const Type* type)
{
    return (type->flags & TypeFlags::StringOrNumberLiteralOrUnique) != 0;
}

bool isExactOptionalPropertyMismatch(Checker& c, Type* source, Type* target)
{
    return source && target && c.maybeTypeOfKind(source, TypeFlags::Undefined) &&
           c.containsMissingType(target);
}

bool isFunctionObjectType(Checker& c, Type* type)
{
    // The type of a reverse mapped type is not worked out for this question: that would only find a circle.
    if (objectFlagsOf(type) & ObjectFlags::ReverseMapped)
        return false;
    const ResolvedMembers* resolved = c.resolveStructuredTypeMembers(type);
    static const Atom bind = intern("bind");
    return !resolved->callSignatures.empty() || !resolved->constructSignatures.empty() ||
           (resolved->members && resolved->members->get(bind) &&
            c.isTypeSubtypeOf(type, c.globalFunctionType));
}

Type* getTargetType(Checker& c, Type* type)
{
    return (objectFlagsOf(type) & ObjectFlags::Reference) ? c.getTargetOfReference(type) : type;
}

Symbol* getTargetSymbol(Checker& c, Symbol* s)
{
    // An instantiated property leads back to the declared one.
    return (s->checkFlags & CheckFlags::Instantiated) ? c.getSymbolLinks(s).target : s;
}

}  // namespace

// ------------------------------------------------------------------ simple types ---

bool Checker::isSimpleTypeRelatedTo(Type* source, Type* target, Relation& relation,
                                    ErrorReporter errorReporter)
{
    const std::uint32_t s = source->flags;
    const std::uint32_t t = target->flags;
    if ((t & TypeFlags::Any) || (s & TypeFlags::Never) || source == wildcardType)
        return true;
    if ((t & TypeFlags::Unknown) && !(&relation == &strictSubtypeRelation && (s & TypeFlags::Any)))
        return true;
    if (t & TypeFlags::Never)
        return false;
    if ((s & TypeFlags::StringLike) && (t & TypeFlags::String))
        return true;
    if ((s & TypeFlags::StringLiteral) && (s & TypeFlags::EnumLiteral) &&
        (t & TypeFlags::StringLiteral) && !(t & TypeFlags::EnumLiteral) &&
        sameLiteralValue(source, target))
        return true;
    if ((s & TypeFlags::NumberLike) && (t & TypeFlags::Number))
        return true;
    if ((s & TypeFlags::NumberLiteral) && (s & TypeFlags::EnumLiteral) &&
        (t & TypeFlags::NumberLiteral) && !(t & TypeFlags::EnumLiteral) &&
        sameLiteralValue(source, target))
        return true;
    if ((s & TypeFlags::BigIntLike) && (t & TypeFlags::BigInt))
        return true;
    if ((s & TypeFlags::BooleanLike) && (t & TypeFlags::Boolean))
        return true;
    if ((s & TypeFlags::ESSymbolLike) && (t & TypeFlags::ESSymbol))
        return true;
    if ((s & TypeFlags::Enum) && (t & TypeFlags::Enum) &&
        source->symbol->escapedName == target->symbol->escapedName &&
        isEnumTypeRelatedTo(source->symbol, target->symbol, errorReporter))
        return true;
    if ((s & TypeFlags::EnumLiteral) && (t & TypeFlags::EnumLiteral)) {
        if ((s & TypeFlags::Union) && (t & TypeFlags::Union) &&
            isEnumTypeRelatedTo(source->symbol, target->symbol, errorReporter))
            return true;
        if ((s & TypeFlags::Literal) && (t & TypeFlags::Literal) &&
            sameLiteralValue(source, target) &&
            isEnumTypeRelatedTo(source->symbol, target->symbol, errorReporter))
            return true;
    }
    // Without strictNullChecks, undefined and null fit everything but never. Unions take care of their members.
    if ((s & TypeFlags::Undefined) &&
        ((!strictNullChecks && !(t & TypeFlags::UnionOrIntersection)) ||
         (t & (TypeFlags::Undefined | TypeFlags::Void))))
        return true;
    if ((s & TypeFlags::Null) &&
        ((!strictNullChecks && !(t & TypeFlags::UnionOrIntersection)) || (t & TypeFlags::Null)))
        return true;
    if ((s & TypeFlags::Object) && (t & TypeFlags::NonPrimitive) &&
        !(&relation == &strictSubtypeRelation && isEmptyAnonymousObjectType(source) &&
          !(source->objectFlags & ObjectFlags::FreshLiteral)))
        return true;
    if (&relation == &assignableRelation || &relation == &comparableRelation) {
        if (s & TypeFlags::Any)
            return true;
        // A number fits an enum whose members are computed, and any enum member that is a number.
        const bool isNumericEnumMember =
            (t & TypeFlags::NumberLiteral) && (t & TypeFlags::EnumLiteral);
        if ((s & TypeFlags::Number) && ((t & TypeFlags::Enum) || isNumericEnumMember))
            return true;
        // A literal has to be the value of the member.
        if ((s & TypeFlags::NumberLiteral) && !(s & TypeFlags::EnumLiteral) &&
            ((t & TypeFlags::Enum) || (isNumericEnumMember && sameLiteralValue(source, target))))
            return true;
        if (isUnknownLikeUnionType(*this, target))
            return true;
    }
    return false;
}

/// Two enums of one name, from two versions of a package for example: they fit when the target has all the members of the
/// source, with values that are not known to differ.
bool Checker::isEnumTypeRelatedTo(Symbol* source, Symbol* target, ErrorReporter errorReporter)
{
    Symbol* sourceSymbol =
        (source->flags & SymbolFlags::EnumMember) ? getParentOfSymbol(source) : source;
    Symbol* targetSymbol =
        (target->flags & SymbolFlags::EnumMember) ? getParentOfSymbol(target) : target;
    if (sourceSymbol == targetSymbol)
        return true;
    if (sourceSymbol->escapedName != targetSymbol->escapedName ||
        !(sourceSymbol->flags & SymbolFlags::RegularEnum) ||
        !(targetSymbol->flags & SymbolFlags::RegularEnum))
        return false;
    const IdKey id{char32_t(sourceSymbol->id), char32_t(targetSymbol->id)};
    if (const auto found = enumRelation.results.find(id);
        found != enumRelation.results.end() &&
        !((found->second & Relation::Failed) && errorReporter))
        return (found->second & Relation::Succeeded) != 0;
    const auto fail = [&](const Message& message, const MessageArgs& args) {
        if (errorReporter)
            errorReporter(message, args);
        enumRelation.results[id] = Relation::Failed;
        return false;
    };
    Type* targetEnumType = getTypeOfSymbol(targetSymbol);
    for (Symbol* sourceProperty : getPropertiesOfType(getTypeOfSymbol(sourceSymbol))) {
        if (!(sourceProperty->flags & SymbolFlags::EnumMember))
            continue;
        Symbol* targetProperty = getPropertyOfType(targetEnumType, sourceProperty->escapedName);
        if (!targetProperty || !(targetProperty->flags & SymbolFlags::EnumMember))
            return fail(D::Property_0_is_missing_in_type_1,
                        {symbolName(sourceProperty),
                         typeToString(getDeclaredTypeOfSymbol(targetSymbol), nullptr,
                                      TypeFormatFlags::UseFullyQualifiedType)});
        const EvaluatorResult sourceValue =
            getEnumMemberValue(getDeclarationOfKind(sourceProperty, Kind::EnumMember));
        const EvaluatorResult targetValue =
            getEnumMemberValue(getDeclarationOfKind(targetProperty, Kind::EnumMember));
        using ValueKind = EvaluatorResult::Kind;
        const auto written = [](const EvaluatorResult& value) {
            return value.kind == ValueKind::String
                       ? "\"" + escapeString(str(value.string), '"') + "\""
                       : numberToString(value.number);
        };
        const bool same =
            sourceValue.kind == targetValue.kind &&
            (sourceValue.kind == ValueKind::None ||
             (sourceValue.kind == ValueKind::String ? sourceValue.string == targetValue.string
                                                    : sourceValue.number == targetValue.number));
        if (same)
            continue;
        if (sourceValue.kind != ValueKind::None && targetValue.kind != ValueKind::None)
            return fail(
                D::Each_declaration_of_0_1_differs_in_its_value_where_2_was_expected_but_3_was_given,
                {symbolName(targetSymbol), symbolName(targetProperty), written(targetValue),
                 written(sourceValue)});
        // One value is not known. That is a number then: a string is always known.
        if (sourceValue.kind == ValueKind::String || targetValue.kind == ValueKind::String)
            return fail(
                D::One_value_of_0_1_is_the_string_2_and_the_other_is_assumed_to_be_an_unknown_numeric_value,
                {symbolName(targetSymbol), symbolName(targetProperty),
                 written(sourceValue.kind == ValueKind::String ? sourceValue : targetValue)});
    }
    enumRelation.results[id] = Relation::Succeeded;
    return true;
}

/// Whether "source" comes from "target" by extends clauses. For subtype reduction and instanceof: two classes with the same
/// members are not to be mixed up there.
bool Checker::isTypeDerivedFrom(Type* source, Type* target)
{
    if (source->flags & TypeFlags::Union)
        return everyMember(source, [&](Type* t) { return isTypeDerivedFrom(t, target); });
    if (target->flags & TypeFlags::Union)
        return someMember(target, [&](Type* t) { return isTypeDerivedFrom(source, t); });
    if (source->flags & TypeFlags::Intersection)
        return someMember(source, [&](Type* t) { return isTypeDerivedFrom(t, target); });
    if (source->flags & TypeFlags::InstantiableNonPrimitive) {
        Type* constraint = getBaseConstraintOfType(source);
        return isTypeDerivedFrom(constraint ? constraint : unknownType, target);
    }
    const bool isObject = (source->flags & (TypeFlags::Object | TypeFlags::NonPrimitive)) != 0;
    if (isEmptyAnonymousObjectType(target))
        return isObject;
    if (target == globalObjectType)
        return isObject && !isEmptyAnonymousObjectType(source);
    if (target == globalFunctionType)
        return (source->flags & TypeFlags::Object) && isFunctionObjectType(*this, source);
    return hasBaseType(source, getTargetType(*this, target)) ||
           (isArrayType(target) && !isReadonlyArrayType(target) &&
            isTypeDerivedFrom(source, globalReadonlyArrayType));
}

// ------------------------------------------------------------------ signatures ---

bool Checker::isSignatureAssignableTo(Signature* source, Signature* target, bool ignoreReturnTypes)
{
    const std::uint32_t mode =
        ignoreReturnTypes ? SignatureCheckMode::IgnoreReturnTypes : SignatureCheckMode::None;
    return compareSignaturesRelated(
               source, target, mode, false, nullptr, nullptr,
               [this](Type* s, Type* t, bool) { return compareTypesAssignable(s, t); },
               nullptr) != Ternary::False;
}

/// (...args: any) => unknown, (...args: never[]) => any...: every function fits it.
bool Checker::isTopSignature(Signature* s)
{
    if (s->typeParameters ||
        (s->thisParameter && !isTypeAny(getTypeOfParameter(s->thisParameter))) ||
        s->parameters.size() != 1 || !(s->flags & SignatureFlags::HasRestParameter))
        return false;
    Type* paramType = getTypeOfParameter(s->parameters[0]);
    Type* restType = isArrayType(paramType) ? getTypeArguments(paramType)[0] : paramType;
    return (restType->flags & (TypeFlags::Any | TypeFlags::Never)) &&
           (getReturnTypeOfSignature(s)->flags & TypeFlags::AnyOrUnknown);
}

namespace {

/// True for a parameter "(x: T) => void" of an instantiated signature whose own type is a type parameter: two callbacks that
/// only came in as type arguments are compared as types, not as callbacks.
bool isInstantiatedGenericParameter(Checker& c, Signature* signature, int pos)
{
    if (!signature->target)
        return false;
    Type* type = c.tryGetTypeAtPosition(signature->target, pos);
    return type && c.isGenericType(type);
}

Type* getRestOrAnyTypeAtPosition(Checker& c, Signature* source, int pos)
{
    Type* restType = c.getRestTypeAtPosition(source, pos);
    Type* elementType = restType ? c.getElementTypeOfArrayType(restType) : nullptr;
    return elementType && c.isTypeAny(elementType) ? c.anyType : restType;
}

Ternary compareTypePredicateRelatedTo(Checker& c, TypePredicate* source, TypePredicate* target,
                                      bool reportErrors, ErrorReporter errorReporter,
                                      const TypeComparer& compareTypes)
{
    const auto fail = [&]() {
        if (reportErrors)
            errorReporter(D::Type_predicate_0_is_not_assignable_to_1,
                          {c.typePredicateToString(source), c.typePredicateToString(target)});
        return Ternary::False;
    };
    if (source->kind != target->kind) {
        if (reportErrors)
            errorReporter(
                D::A_this_based_type_guard_is_not_compatible_with_a_parameter_based_type_guard, {});
        return fail();
    }
    if ((source->kind == TypePredicateKind::Identifier ||
         source->kind == TypePredicateKind::AssertsIdentifier) &&
        source->parameterIndex != target->parameterIndex) {
        if (reportErrors)
            errorReporter(D::Parameter_0_is_not_in_the_same_position_as_parameter_1,
                          {source->parameterName, target->parameterName});
        return fail();
    }
    const Ternary related = source->type == target->type ? Ternary::True
                            : source->type && target->type
                                ? compareTypes(source->type, target->type, reportErrors)
                                : Ternary::False;
    return related == Ternary::False ? fail() : related;
}

}  // namespace

Ternary Checker::compareSignaturesRelated(Signature* source, Signature* target,
                                          std::uint32_t checkMode, bool reportErrors,
                                          ErrorReporter errorReporter,
                                          FunctionRef<void(Type*, Type*)> incompatibleErrorReporter,
                                          const TypeComparer& compareTypes,
                                          TypeMapper* reportUnreliableTypes)
{
    using namespace SignatureCheckMode;
    if (source == target)
        return Ternary::True;
    if (!((checkMode & StrictTopSignature) && isTopSignature(source)) && isTopSignature(target))
        return Ternary::True;
    if ((checkMode & StrictTopSignature) && isTopSignature(source) && !isTopSignature(target))
        return Ternary::False;
    const int targetCount = getParameterCount(target);
    const bool sourceHasMoreParameters =
        !hasEffectiveRestParameter(target) &&
        ((checkMode & StrictArity)
             ? hasEffectiveRestParameter(source) || getParameterCount(source) > targetCount
             : getMinArgumentCount(source) > targetCount);
    if (sourceHasMoreParameters) {
        // In a strict subtype check this is no mismatch, only the wrong order: nothing to report.
        if (reportErrors && !(checkMode & StrictArity))
            errorReporter(
                D::Target_signature_provides_too_few_arguments_Expected_0_or_more_but_got_1,
                {getMinArgumentCount(source), targetCount});
        return Ternary::False;
    }
    if (source->typeParameters && source->typeParameters != target->typeParameters) {
        target = getCanonicalSignature(target);
        source = instantiateSignatureInContextOf(source, target, nullptr, compareTypes);
    }
    const int sourceCount = getParameterCount(source);
    Type* sourceRestType = getNonArrayRestType(source);
    Type* targetRestType = getNonArrayRestType(target);
    if ((sourceRestType || targetRestType) && reportUnreliableTypes)
        instantiateType(sourceRestType ? sourceRestType : targetRestType, reportUnreliableTypes);
    const Kind kind = target->declaration ? target->declaration->kind : Kind::Unknown;
    // Parameters are compared both ways where the target is written as a method.
    const bool strictVariance = !(checkMode & Callback) && strictFunctionTypes &&
                                kind != Kind::MethodDeclaration && kind != Kind::MethodSignature &&
                                kind != Kind::Constructor;
    Ternary result = Ternary::True;
    Type* sourceThisType = getThisTypeOfSignature(source);
    if (sourceThisType && sourceThisType != voidType) {
        if (Type* targetThisType = getThisTypeOfSignature(target)) {
            Ternary related = strictVariance ? Ternary::False
                                             : compareTypes(sourceThisType, targetThisType, false);
            if (related == Ternary::False)
                related = compareTypes(targetThisType, sourceThisType, reportErrors);
            if (related == Ternary::False) {
                if (reportErrors)
                    errorReporter(D::The_this_types_of_each_signature_are_incompatible, {});
                return Ternary::False;
            }
            result &= related;
        }
    }
    const bool hasRestType = sourceRestType || targetRestType;
    const int paramCount =
        hasRestType ? std::min(sourceCount, targetCount) : std::max(sourceCount, targetCount);
    const int restIndex = hasRestType ? paramCount - 1 : -1;
    for (int i = 0; i < paramCount; ++i) {
        Type* sourceType = i == restIndex ? getRestOrAnyTypeAtPosition(*this, source, i)
                                          : tryGetTypeAtPosition(source, i);
        Type* targetType = i == restIndex ? getRestOrAnyTypeAtPosition(*this, target, i)
                                          : tryGetTypeAtPosition(target, i);
        if (!sourceType || !targetType || (sourceType == targetType && !(checkMode & StrictArity)))
            continue;
        // A parameter that is itself a function is compared as a callback, with its own parameters covariant: a Promise<Dog>
        // fits a Promise<Animal> although "then" takes a callback.
        Signature* sourceSig =
            (checkMode & Callback) || isInstantiatedGenericParameter(*this, source, i)
                ? nullptr
                : getSingleCallSignature(getNonNullableType(sourceType));
        Signature* targetSig =
            (checkMode & Callback) || isInstantiatedGenericParameter(*this, target, i)
                ? nullptr
                : getSingleCallSignature(getNonNullableType(targetType));
        const bool callbacks = sourceSig && targetSig && !getTypePredicateOfSignature(sourceSig) &&
                               !getTypePredicateOfSignature(targetSig) &&
                               getTypeFacts(sourceType, TypeFacts::IsUndefinedOrNull) ==
                                   getTypeFacts(targetType, TypeFacts::IsUndefinedOrNull);
        Ternary related;
        if (callbacks) {
            related = compareSignaturesRelated(
                targetSig, sourceSig,
                (checkMode & StrictArity) | (strictVariance ? StrictCallback : BivariantCallback),
                reportErrors, errorReporter, incompatibleErrorReporter, compareTypes,
                reportUnreliableTypes);
        } else {
            related = !(checkMode & Callback) && !strictVariance
                          ? compareTypes(sourceType, targetType, false)
                          : Ternary::False;
            if (related == Ternary::False)
                related = compareTypes(targetType, sourceType, reportErrors);
        }
        // (x?: T) is no strict subtype of (x: T): of two such types the one that must be called with more is kept.
        if (related != Ternary::False && (checkMode & StrictArity) &&
            i >= getMinArgumentCount(source) && i < getMinArgumentCount(target) &&
            compareTypes(sourceType, targetType, false) != Ternary::False)
            related = Ternary::False;
        if (related == Ternary::False) {
            if (reportErrors)
                errorReporter(
                    D::Types_of_parameters_0_and_1_are_incompatible,
                    {getParameterNameAtPosition(source, i), getParameterNameAtPosition(target, i)});
            return Ternary::False;
        }
        result &= related;
    }
    if (checkMode & IgnoreReturnTypes)
        return result;
    // A return type that is being inferred right now is taken as "any": the circle is reported where it is found.
    Type* targetReturnType =
        isResolvingReturnTypeOfSignature(target) ? anyType : getReturnTypeOfSignature(target);
    if (targetReturnType == voidType || targetReturnType == anyType)
        return result;
    Type* sourceReturnType =
        isResolvingReturnTypeOfSignature(source) ? anyType : getReturnTypeOfSignature(source);
    if (TypePredicate* targetTypePredicate = getTypePredicateOfSignature(target)) {
        if (TypePredicate* sourceTypePredicate = getTypePredicateOfSignature(source)) {
            result &= compareTypePredicateRelatedTo(*this, sourceTypePredicate, targetTypePredicate,
                                                    reportErrors, errorReporter, compareTypes);
        } else if (targetTypePredicate->kind == TypePredicateKind::Identifier ||
                   targetTypePredicate->kind == TypePredicateKind::This) {
            // A function that returns a boolean is no type guard.
            if (reportErrors)
                errorReporter(D::Signature_0_must_be_a_type_predicate, {signatureToString(source)});
            return Ternary::False;
        }
    } else {
        // The return types of callbacks are compared both ways as their parameters are, where these are.
        Ternary related = (checkMode & BivariantCallback)
                              ? compareTypes(targetReturnType, sourceReturnType, false)
                              : Ternary::False;
        if (related == Ternary::False)
            related = compareTypes(sourceReturnType, targetReturnType, reportErrors);
        if (related == Ternary::False && reportErrors && incompatibleErrorReporter)
            incompatibleErrorReporter(sourceReturnType, targetReturnType);
        result &= related;
    }
    return result;
}

bool Checker::isImplementationCompatibleWithOverload(Signature* implementation, Signature* overload)
{
    Signature* erasedSource = getErasedSignature(implementation);
    Signature* erasedTarget = getErasedSignature(overload);
    // The return types may fit in either direction.
    Type* sourceReturnType = getReturnTypeOfSignature(erasedSource);
    Type* targetReturnType = getReturnTypeOfSignature(erasedTarget);
    return (targetReturnType == voidType ||
            isTypeAssignableTo(targetReturnType, sourceReturnType) ||
            isTypeAssignableTo(sourceReturnType, targetReturnType)) &&
           isSignatureAssignableTo(erasedSource, erasedTarget, true);
}

/// "partialMatch" lets the target have more required parameters: for the signatures that the members of a union share.
Ternary Checker::compareSignaturesIdentical(Signature* source, Signature* target, bool partialMatch,
                                            bool ignoreThisTypes, bool ignoreReturnTypes,
                                            PairComparer compareTypes)
{
    if (source == target)
        return Ternary::True;
    const int targetLen = getParameterCount(target);
    const int sourceMin = getMinArgumentCount(source), targetMin = getMinArgumentCount(target);
    const bool isMatching = getParameterCount(source) == targetLen && sourceMin == targetMin &&
                            hasEffectiveRestParameter(source) == hasEffectiveRestParameter(target);
    if (!isMatching && !(partialMatch && sourceMin <= targetMin))
        return Ternary::False;
    const auto countOf = [](const TypeVec* types) { return types ? types->size() : 0; };
    if (countOf(source->typeParameters) != countOf(target->typeParameters))
        return Ternary::False;
    if (target->typeParameters) {
        TypeMapper* mapper = createTypeMapper(*source->typeParameters, target->typeParameters);
        for (std::size_t i = 0; i < target->typeParameters->size(); ++i) {
            Type* s = (*source->typeParameters)[i];
            Type* t = (*target->typeParameters)[i];
            if (s == t)
                continue;
            const auto sameInBoth = [&](Type* sourcePart, Type* targetPart) {
                sourcePart = sourcePart ? instantiateType(sourcePart, mapper) : unknownType;
                return compareTypes(sourcePart, targetPart ? targetPart : unknownType) !=
                       Ternary::False;
            };
            if (!sameInBoth(getConstraintFromTypeParameter(static_cast<TypeParameter*>(s)),
                            getConstraintFromTypeParameter(static_cast<TypeParameter*>(t))) ||
                !sameInBoth(getDefaultFromTypeParameter(s), getDefaultFromTypeParameter(t)))
                return Ternary::False;
        }
        source = instantiateSignature(source, mapper, true);
    }
    Ternary result = Ternary::True;
    if (!ignoreThisTypes) {
        Type* sourceThisType = getThisTypeOfSignature(source);
        Type* targetThisType = sourceThisType ? getThisTypeOfSignature(target) : nullptr;
        if (targetThisType) {
            const Ternary related = compareTypes(sourceThisType, targetThisType);
            if (related == Ternary::False)
                return Ternary::False;
            result &= related;
        }
    }
    for (int i = 0; i < targetLen; ++i) {
        const Ternary related =
            compareTypes(getTypeAtPosition(target, i), getTypeAtPosition(source, i));
        if (related == Ternary::False)
            return Ternary::False;
        result &= related;
    }
    if (!ignoreReturnTypes) {
        TypePredicate* sourceTypePredicate = getTypePredicateOfSignature(source);
        TypePredicate* targetTypePredicate = getTypePredicateOfSignature(target);
        result &=
            sourceTypePredicate || targetTypePredicate
                ? compareTypePredicatesIdentical(sourceTypePredicate, targetTypePredicate,
                                                 compareTypes)
                : compareTypes(getReturnTypeOfSignature(source), getReturnTypeOfSignature(target));
    }
    return result;
}

Ternary Checker::compareTypePredicatesIdentical(TypePredicate* source, TypePredicate* target,
                                                PairComparer compareTypes)
{
    if (!source || !target || source->kind != target->kind ||
        source->parameterIndex != target->parameterIndex)
        return Ternary::False;
    if (source->type == target->type)
        return Ternary::True;
    return source->type && target->type ? compareTypes(source->type, target->type) : Ternary::False;
}

Signature* Checker::findMatchingSignature(const SignatureVec& signatureList, Signature* signature,
                                          bool partialMatch, bool ignoreThisTypes,
                                          bool ignoreReturnTypes)
{
    const auto compare = [&](Type* s, Type* t) {
        return partialMatch ? compareTypesSubtypeOf(s, t) : compareTypesIdentical(s, t);
    };
    for (Signature* s : signatureList)
        if (compareSignaturesIdentical(s, signature, partialMatch, ignoreThisTypes,
                                       ignoreReturnTypes, compare) != Ternary::False)
            return s;
    return nullptr;
}

// ------------------------------------------------------------------ properties ---

/// For identity: the same access, the same "?" and "readonly", and types that "compareTypes" finds equal.
Ternary Checker::compareProperties(Symbol* sourceProp, Symbol* targetProp,
                                   PairComparer compareTypes)
{
    if (sourceProp == targetProp)
        return Ternary::True;
    const std::uint32_t sourcePropAccessibility =
        getDeclarationModifierFlagsFromSymbol(sourceProp) &
        ModifierFlags::NonPublicAccessibilityModifier;
    const std::uint32_t targetPropAccessibility =
        getDeclarationModifierFlagsFromSymbol(targetProp) &
        ModifierFlags::NonPublicAccessibilityModifier;
    if (sourcePropAccessibility != targetPropAccessibility)
        return Ternary::False;
    if (sourcePropAccessibility) {
        // Private and protected properties are the same only when one declaration made both.
        if (getTargetSymbol(*this, sourceProp) != getTargetSymbol(*this, targetProp))
            return Ternary::False;
    } else if ((sourceProp->flags & SymbolFlags::Optional) !=
               (targetProp->flags & SymbolFlags::Optional)) {
        return Ternary::False;
    }
    if (isReadonlySymbol(sourceProp) != isReadonlySymbol(targetProp))
        return Ternary::False;
    return compareTypes(getNonMissingTypeOfSymbol(sourceProp), getNonMissingTypeOfSymbol(targetProp));
}

bool Checker::isPropertyIdenticalTo(Symbol* sourceProp, Symbol* targetProp)
{
    return compareProperties(sourceProp, targetProp, [&](Type* s, Type* t) {
               return compareTypesIdentical(s, t);
           }) != Ternary::False;
}

/// Whether "source" must have a property of the target and does not. With "matchDiscriminantProperties", also when it has
/// another literal type.
bool Checker::isUnmatchedProperty(Type* source, Symbol* targetProp, bool requireOptionalProperties,
                                  bool matchDiscriminantProperties)
{
    if (isStaticPrivateIdentifierProperty(targetProp) ||
        (!requireOptionalProperties && ((targetProp->flags & SymbolFlags::Optional) ||
                                        (targetProp->checkFlags & CheckFlags::Partial))))
        return false;
    Symbol* sourceProp = getPropertyOfType(source, targetProp->escapedName);
    if (!sourceProp || !matchDiscriminantProperties)
        return !sourceProp;
    Type* targetType = getTypeOfSymbol(targetProp);
    if (!(targetType->flags & TypeFlags::Unit))
        return false;
    Type* sourceType = getTypeOfSymbol(sourceProp);
    return !(sourceType->flags & TypeFlags::Any) &&
           getRegularTypeOfLiteralType(sourceType) != getRegularTypeOfLiteralType(targetType);
}

PoolVector<Symbol*> Checker::getUnmatchedProperties(Type* source, Type* target,
                                                     bool requireOptionalProperties,
                                                     bool matchDiscriminantProperties, bool firstOnly)
{
    PoolVector<Symbol*> unmatched;
    for (Symbol* targetProp : getPropertiesOfType(target)) {
        if (firstOnly && !unmatched.empty())
            break;
        if (isUnmatchedProperty(source, targetProp, requireOptionalProperties, matchDiscriminantProperties))
            unmatched.push_back(targetProp);
    }
    return unmatched;
}

Symbol* Checker::getUnmatchedProperty(Type* source, Type* target, bool requireOptionalProperties,
                                      bool matchDiscriminantProperties)
{
    const SymbolVec unmatched = getUnmatchedProperties(source, target, requireOptionalProperties,
                                                       matchDiscriminantProperties, /*firstOnly*/ true);
    return unmatched.empty() ? nullptr : unmatched.front();
}

/// Whether there is one. Of a union or an intersection it makes no more properties than it needs to say so.
bool Checker::hasUnmatchedProperty(Type* source, Type* target, bool matchDiscriminantProperties)
{
    target = getReducedApparentType(target);
    if (!(target->flags & TypeFlags::UnionOrIntersection) || static_cast<UnionOrIntersectionType*>(target)->resolvedProperties)
        return getUnmatchedProperty(source, target, /*requireOptionalProperties*/ false, matchDiscriminantProperties) != nullptr;
    auto* const type = static_cast<UnionOrIntersectionType*>(target);
    Type* const smallest = getTypeWithFewestProperties(type);  // all properties of a union are in it
    for (Type* current : type->types) {
        if (smallest && current != smallest)
            continue;
        for (Symbol* prop : getPropertiesOfType(current)) {
            // The property of a union of many types takes long to make, and is seldom needed: the source has one of that name,
            // and the type of the property is no single value when it is none in one of the types.
            if (source->flags & TypeFlags::Object && type->flags & TypeFlags::Union && getPropertyOfType(source, prop->escapedName) &&
                (!matchDiscriminantProperties || getTypeOfSymbol(prop)->flags & (TypeFlags::Object | TypeFlags::String | TypeFlags::Number)))
                continue;
            Symbol* const combined = getPropertyOfUnionOrIntersectionType(type, prop->escapedName,
                                                                          (type->flags & TypeFlags::Intersection) != 0);
            if (combined && isUnmatchedProperty(source, combined, false, matchDiscriminantProperties))
                return true;
        }
    }
    return false;
}

// ------------------------------------------------------------------ variances ---

/// The functions of the two mappers that note a marker type: what it goes through says nothing sure about a variance.
Type* Checker::reportUnmeasurableMarkers(Type* t)
{
    if (t == markerSuperType || t == markerSubType || t == markerOtherType)
        reliabilityFlags |= Relation::ReportsUnmeasurable;
    return t;
}

Type* Checker::reportUnreliableMarkers(Type* t)
{
    if (t == markerSuperType || t == markerSubType || t == markerOtherType)
        reliabilityFlags |= Relation::ReportsUnreliable;
    return t;
}

const PoolVector<std::uint32_t>& Checker::getVariances(InterfaceType* type)
{
    // Arrays and tuples are known to be covariant. So is "this", the only argument of a type without type parameters.
    if (type == globalArrayType || type == globalReadonlyArrayType ||
        (type->objectFlags & ObjectFlags::Tuple))
        return arrayVariances;
    return getVariancesWorker(type->symbol, type->typeParameters, type->variances);
}

const PoolVector<std::uint32_t>& Checker::getAliasVariances(Symbol* symbol)
{
    return getVariancesWorker(symbol, getSymbolLinks(symbol).extra().typeParameters,
                              getSymbolLinks(symbol).writeExtra().aliasVariances);
}

/// Finds the variance of each type parameter: the type is compared with itself, instantiated with marker types of which one
/// is a subtype of the other. An empty list means that this is in work, further out.
const PoolVector<std::uint32_t>& Checker::getVariancesWorker(Symbol* symbol,
                                                              const TypeVec* typeParameters,
                                                              PoolVector<std::uint32_t>*& slot)
{
    if (slot)
        return *slot;
    if (!typeParameters || typeParameters->empty())
        return arrayVariances;
    const auto indexOf = [this](const Symbol* s) {
        std::size_t i = 0;
        while (i < varianceStack.size() && varianceStack[i].symbol != s)
            ++i;
        return i;
    };
    if (const std::size_t stackIndex = indexOf(symbol); stackIndex < varianceStack.size()) {
        // A circle. The variances may depend on where the circle is entered: start again at its type with the "smallest" symbol,
        // so that they are the same each time.
        std::size_t minIndex = stackIndex;
        for (std::size_t i = stackIndex + 1; i < varianceStack.size(); ++i)
            if (compareSymbols(varianceStack[i].symbol, varianceStack[minIndex].symbol) < 0)
                minIndex = i;
        if (minIndex > stackIndex) {
            PoolVector<VarianceStackEntry> saveVarianceStack;
            saveVarianceStack.swap(varianceStack);
            const VarianceStackEntry& entry = saveVarianceStack[minIndex];
            getVariancesWorker(entry.symbol, entry.typeParameters, *entry.slot);
            varianceStack.swap(saveVarianceStack);
        }
        // An empty list says that the variances cannot be worked out here: the parameters count as covariant.
        if (!slot)
            slot = arena.make<PoolVector<std::uint32_t>>();
        return *slot;
    }
    // The comparison may ask for types that are being resolved further out: that is no circle of its own.
    const int saveResolutionStart = resolutionStart;
    if (varianceStack.empty())
        resolutionStart = int(resolutionTargets.size());
    varianceStack.push_back({symbol, typeParameters, &slot});
    PoolVector<std::uint32_t> variances;
    for (Type* tp : *typeParameters) {
        const std::uint32_t modifiers = getTypeParameterModifiers(static_cast<TypeParameter*>(tp));
        std::uint32_t variance;
        if (modifiers & ModifierFlags::Out) {
            variance = (modifiers & ModifierFlags::In) ? VarianceFlags::Invariant
                                                       : VarianceFlags::Covariant;
        } else if (modifiers & ModifierFlags::In) {
            variance = VarianceFlags::Contravariant;
        } else {
            const std::uint32_t saveReliabilityFlags = reliabilityFlags;
            reliabilityFlags = 0;
            Type* typeWithSuper = createMarkerType(symbol, tp, markerSuperType);
            Type* typeWithSub = createMarkerType(symbol, tp, markerSubType);
            variance = (isTypeAssignableTo(typeWithSub, typeWithSuper)
                            ? std::uint32_t(VarianceFlags::Covariant)
                            : 0u) |
                       (isTypeAssignableTo(typeWithSuper, typeWithSub)
                            ? std::uint32_t(VarianceFlags::Contravariant)
                            : 0u);
            // Both ways may mean that the parameter is not used at all: then a marker that has nothing in common fits too.
            if (variance == VarianceFlags::Bivariant &&
                isTypeAssignableTo(createMarkerType(symbol, tp, markerOtherType), typeWithSuper))
                variance = VarianceFlags::Independent;
            if (reliabilityFlags & Relation::ReportsUnmeasurable)
                variance |= VarianceFlags::Unmeasurable;
            if (reliabilityFlags & Relation::ReportsUnreliable)
                variance |= VarianceFlags::Unreliable;
            reliabilityFlags = saveReliabilityFlags;
        }
        // A start again in a circle may have worked them out.
        if (slot && !slot->empty())
            break;
        variances.push_back(variance);
    }
    if (!slot)
        slot = arena.make<PoolVector<std::uint32_t>>();
    if (slot->empty())
        *slot = std::move(variances);
    varianceStack.pop_back();
    if (varianceStack.empty())
        resolutionStart = saveResolutionStart;
    return *slot;
}

Type* Checker::createMarkerType(Symbol* symbol, Type* source, Type* target)
{
    TypeMapper* mapper = makeUnaryTypeMapper(source, target);
    Type* type = getDeclaredTypeOfSymbol(symbol);
    if (type == errorType)
        return type;
    Type* result;
    if (symbol->flags & SymbolFlags::TypeAlias) {
        const TypeVec typeArguments =
            instantiateTypes(*getSymbolLinks(symbol).extra().typeParameters, mapper);
        result = getTypeAliasInstantiation(symbol, &typeArguments);
    } else {
        auto* declared = static_cast<InterfaceType*>(type);
        const TypeVec typeArguments = instantiateTypes(*declared->typeParameters, mapper);
        result = createTypeReference(declared, &typeArguments);
    }
    markerTypes.insert(result->id);
    return result;
}

std::uint32_t Checker::getTypeParameterModifiers(TypeParameter* tp)
{
    std::uint32_t modifiers = 0;
    if (tp->symbol)
        for (Node* declaration : tp->symbol->declarations)
            modifiers |= getEffectiveModifierFlags(declaration);
    return modifiers & (ModifierFlags::In | ModifierFlags::Out | ModifierFlags::Const);
}

// ------------------------------------------------------------------ recursion ---

namespace {

/// The type at the end of a chain of homomorphic mapped types: Partial<Readonly<T>> grows as T does.
/// T of T[K1][K2], and of a homomorphic mapped type over T when T has a symbol: Mapped<{ x: Mapped<{ x: string }> }> with
/// written object types does not contain itself.
Type* getRecursionIdentityTarget(Checker& c, Type* type)
{
    for (;;) {
        if (type->flags & TypeFlags::IndexedAccess) {
            type = static_cast<IndexedAccessType*>(type)->objectType;
            continue;
        }
        if ((objectFlagsOf(type) & ObjectFlags::InstantiatedMapped) != ObjectFlags::InstantiatedMapped)
            return type;
        Type* const target = c.getModifiersTypeFromMappedType(static_cast<MappedType*>(type));
        if (!target->symbol && !((target->flags & TypeFlags::Intersection) &&
                                 someMember(target, [](const Type* t) { return t->symbol != nullptr; })))
            return type;
        type = target;
    }
}

bool hasMatchingRecursionIdentity(Checker& c, Type* type, const void* identity)
{
    type = getRecursionIdentityTarget(c, type);
    if (type->flags & TypeFlags::Intersection)
        return someMember(type,
                          [&](Type* t) { return hasMatchingRecursionIdentity(c, t, identity); });
    return c.getRecursionIdentity(type) == identity;
}

}  // namespace

/// Guesses whether a type grows without end: "maxDepth" types of one origin are in the stack, each one made after the one
/// before. The type may be any instantiation of the same class, interface, type literal, type parameter or conditional type.
bool Checker::isDeeplyNestedType(Type* type, const TypeVec& stack, int depth, int maxDepth)
{
    if (depth < maxDepth)
        return false;
    type = getRecursionIdentityTarget(*this, type);
    if (type->flags & TypeFlags::Intersection)
        return someMember(type,
                          [&](Type* t) { return isDeeplyNestedType(t, stack, depth, maxDepth); });
    const void* identity = getRecursionIdentity(type);
    int count = 0;
    std::uint32_t lastTypeId = 0;
    for (int i = 0; i < depth; ++i) {
        Type* t = stack[std::size_t(i)];
        if (!hasMatchingRecursionIdentity(*this, t, identity))
            continue;
        // Later types have higher numbers. Going down into a type that was there, A<A<A<T>>>, does not count. The same type
        // over and over does (TypeScript 7.1): the other side may grow while this one stays.
        if (t->id >= lastTypeId && ++count >= maxDepth)
            return true;
        lastTypeId = t->id;
    }
    return false;
}

/// What all instantiations of one type have in common, or the type itself.
const void* Checker::getRecursionIdentity(Type* type)
{
    type = getRecursionIdentityTarget(*this, type);
    // Object and array literals never contain themselves.
    if ((type->flags & TypeFlags::Object) &&
        !(type->objectFlags & (ObjectFlags::ObjectLiteral | ObjectFlags::ArrayLiteral))) {
        if ((type->objectFlags & ObjectFlags::Reference) && static_cast<ObjectType*>(type)->node)
            return static_cast<ObjectType*>(type)->node;
        // A reference that the program wrote down is no sign of growth: TypeScript 7.1 counts what instantiation made.
        if ((type->objectFlags & ObjectFlags::Reference) && writtenReferences.count(type->id))
            return type;
        // The static side of a class has the symbol of the class too: it is no instance of it.
        if (type->symbol && !((type->objectFlags & ObjectFlags::Anonymous) &&
                              (type->symbol->flags & SymbolFlags::Class)))
            return type->symbol;
        if (isTupleType(type))
            return getTargetOfReference(type);
    }
    if ((type->flags & TypeFlags::TypeParameter) && type->symbol)
        return type->symbol;
    if (type->flags & TypeFlags::Conditional)
        return static_cast<ConditionalType*>(type)->root;
    return type;
}

// ------------------------------------------------------------------ normalization ---

namespace {

/// An intersection of something generic with something that may take null and undefined away is worth another look.
bool shouldNormalizeIntersection(Checker& c, Type* type)
{
    bool hasInstantiable = false;
    bool hasNullableOrEmpty = false;
    for (Type* t : memberTypes(type)) {
        hasInstantiable = hasInstantiable || (t->flags & TypeFlags::Instantiable);
        hasNullableOrEmpty = hasNullableOrEmpty || (t->flags & TypeFlags::Nullable) ||
                             c.isEmptyAnonymousObjectType(t);
        if (hasInstantiable && hasNullableOrEmpty)
            return true;
    }
    return false;
}

Type* getNormalizedUnionOrIntersectionType(Checker& c, Type* type, bool writing)
{
    Type* reduced = c.getReducedType(type);
    if (reduced != type)
        return reduced;
    if ((type->flags & TypeFlags::Intersection) && shouldNormalizeIntersection(c, type)) {
        TypeVec normalizedTypes;
        for (Type* t : memberTypes(type))
            normalizedTypes.push_back(c.getNormalizedType(t, writing));
        if (normalizedTypes != memberTypes(type))
            return c.getIntersectionType(normalizedTypes);
    }
    return type;
}

Type* getNormalizedTupleType(Checker& c, Type* type, bool writing)
{
    TypeVec elements = c.getTypeArguments(type);
    elements.resize(std::min(elements.size(), std::size_t(c.getTypeReferenceArity(type))));
    TypeVec normalizedElements;
    for (Type* t : elements)
        normalizedElements.push_back(
            (t->flags & TypeFlags::Simplifiable) ? c.getSimplifiedType(t, writing) : t);
    return normalizedElements != elements
               ? c.createNormalizedTupleType(static_cast<TupleType*>(c.getTargetOfReference(type)),
                                             normalizedElements)
               : type;
}

}  // namespace

/// The form in which a type is compared.
Type* Checker::getNormalizedType(Type* type, bool writing)
{
    while (true) {
        Type* t = type;
        if (isFreshLiteralType(type)) {
            t = static_cast<LiteralType*>(type)->regularType;
        } else if (isGenericTupleType(type)) {
            t = getNormalizedTupleType(*this, type, writing);
        } else if (objectFlagsOf(type) & ObjectFlags::Reference) {
            if (static_cast<ObjectType*>(type)->node)
                t = createTypeReference(getTargetOfReference(type), &getTypeArguments(type));
            else if (Type* base = getSingleBaseForNonAugmentingSubtype(type))
                t = base;
        } else if (type->flags & TypeFlags::UnionOrIntersection) {
            t = getNormalizedUnionOrIntersectionType(*this, type, writing);
        } else if (type->flags & TypeFlags::Substitution) {
            t = writing ? static_cast<SubstitutionType*>(type)->baseType
                        : getSubstitutionIntersection(static_cast<SubstitutionType*>(type));
        } else if (type->flags & TypeFlags::Simplifiable) {
            t = getSimplifiedType(type, writing);
        }
        if (t == type)
            return t;
        type = t;
    }
}

/// "interface A extends B {}" is compared as B. Null for any other type.
Type* Checker::getSingleBaseForNonAugmentingSubtype(Type* type)
{
    if (!(objectFlagsOf(type) & ObjectFlags::Reference))
        return nullptr;
    InterfaceType* target = getTargetOfReference(type);
    if (!(target->objectFlags & ObjectFlags::ClassOrInterface))
        return nullptr;
    auto* reference = static_cast<ObjectType*>(type);
    if (type->objectFlags & ObjectFlags::IdenticalBaseTypeCalculated)
        return (type->objectFlags & ObjectFlags::IdenticalBaseTypeExists)
                   ? reference->extra.read().cachedEquivalentBaseType
                   : nullptr;
    type->objectFlags |= ObjectFlags::IdenticalBaseTypeCalculated;
    if (target->objectFlags & ObjectFlags::Class) {
        // "class A extends f(A)": only a name is sure not to lead back here.
        Node* baseTypeNode = getBaseTypeNodeOfClass(target);
        if (baseTypeNode && !baseTypeNode->expression->is(Kind::Identifier) &&
            !baseTypeNode->expression->is(Kind::PropertyAccessExpression))
            return nullptr;
    }
    const TypeVec& bases = getBaseTypes(target);
    if (bases.size() != 1)
        return nullptr;
    // Members of its own may be subtypes of the ones in the base.
    const SymbolTable* members = getMembersOfSymbol(type->symbol);
    if (members && !members->empty())
        return nullptr;
    const TypeVec& typeArguments = getTypeArguments(type);
    const std::size_t parameterCount = target->typeParameters ? target->typeParameters->size() : 0;
    Type* instantiatedBase = bases[0];
    if (parameterCount) {
        const TypeVec own(
            typeArguments.begin(),
            typeArguments.begin() + std::ptrdiff_t(std::min(parameterCount, typeArguments.size())));
        instantiatedBase =
            instantiateType(bases[0], createTypeMapper(*target->typeParameters, &own));
    }
    if (typeArguments.size() > parameterCount)
        instantiatedBase = getTypeWithThisArgument(instantiatedBase, typeArguments.back());
    type->objectFlags |= ObjectFlags::IdenticalBaseTypeExists;
    reference->extra.write().cachedEquivalentBaseType = instantiatedBase;
    return instantiatedBase;
}

// ------------------------------------------------------------------ object types ---

bool Checker::isEmptyResolvedType(const ResolvedMembers* t)
{
    // The type that stands for "some function" has no signatures of its own.
    return t != static_cast<ObjectType*>(anyFunctionType)->resolved && getPropertiesOfMembers(t).empty() &&
           t->callSignatures.empty() && t->constructSignatures.empty() && t->indexInfos.empty();
}

bool Checker::isEmptyObjectType(Type* type)
{
    if (type->flags & TypeFlags::Object)
        return !isGenericMappedType(type) &&
               isEmptyResolvedType(resolveStructuredTypeMembers(type));
    if (type->flags & TypeFlags::NonPrimitive)
        return true;
    if (type->flags & TypeFlags::Union)
        return someMember(type, [&](Type* t) { return isEmptyObjectType(t); });
    if (type->flags & TypeFlags::Intersection)
        return everyMember(type, [&](Type* t) { return isEmptyObjectType(t); });
    return false;
}

bool Checker::isEmptyAnonymousObjectType(Type* type)
{
    if (!(objectFlagsOf(type) & ObjectFlags::Anonymous))
        return false;
    // Without resolving the members, which would find circles that are not there.
    const ResolvedMembers* resolved = static_cast<ObjectType*>(type)->resolved;
    if (resolved && isEmptyResolvedType(resolved))
        return true;
    if (!type->symbol || !(type->symbol->flags & SymbolFlags::TypeLiteral))
        return false;
    const SymbolTable* members = getMembersOfSymbol(type->symbol);
    return !members || members->empty();
}

/// A type with only optional properties: everything would fit it, so that something must be asked for in common.
bool Checker::isWeakType(Type* type)
{
    if (type->flags & TypeFlags::Object) {
        const ResolvedMembers* resolved = resolveStructuredTypeMembers(type);
        return resolved->callSignatures.empty() && resolved->constructSignatures.empty() &&
               resolved->indexInfos.empty() && !getPropertiesOfMembers(resolved).empty() &&
               std::all_of(getPropertiesOfMembers(resolved).begin(), getPropertiesOfMembers(resolved).end(),
                           [](Symbol* p) { return (p->flags & SymbolFlags::Optional) != 0; });
    }
    if (type->flags & TypeFlags::Substitution)
        return isWeakType(static_cast<SubstitutionType*>(type)->baseType);
    if (type->flags & TypeFlags::Intersection)
        return everyMember(type, [&](Type* t) { return isWeakType(t); });
    return false;
}

bool Checker::hasCommonProperties(Type* source, Type* target, bool isComparingJsxAttributes)
{
    for (Symbol* prop : getPropertiesOfType(source))
        if (isKnownProperty(target, prop->escapedName, isComparingJsxAttributes))
            return true;
    return false;
}

/// Whether an object literal for "targetType" may have the property.
bool Checker::isKnownProperty(Type* targetType, Atom name, bool isComparingJsxAttributes)
{
    if (targetType->flags & TypeFlags::Object) {
        // A name that is a symbol passes with a string index signature too: TypeScript was made so, and stays so.
        if (getPropertyOfObjectType(targetType, name) ||
            getApplicableIndexInfoForName(targetType, name) ||
            (isKnownSymbolName(name) && getIndexInfoOfType(targetType, stringType)) ||
            (isComparingJsxAttributes && str(name).find('-') != std::string_view::npos))
            return true;
    }
    if (targetType->flags & TypeFlags::Substitution)
        return isKnownProperty(static_cast<SubstitutionType*>(targetType)->baseType, name,
                               isComparingJsxAttributes);
    if ((targetType->flags & TypeFlags::UnionOrIntersection) &&
        isExcessPropertyCheckTarget(targetType))
        return someMember(targetType, [&](Type* t) {
            return isKnownProperty(t, name, isComparingJsxAttributes);
        });
    return false;
}

bool Checker::isExcessPropertyCheckTarget(Type* type)
{
    if (type->flags & TypeFlags::Object)
        return !(type->objectFlags & ObjectFlags::ObjectLiteralPatternWithComputedProperties);
    if (type->flags & TypeFlags::NonPrimitive)
        return true;
    if (type->flags & TypeFlags::Substitution)
        return isExcessPropertyCheckTarget(static_cast<SubstitutionType*>(type)->baseType);
    if (type->flags & TypeFlags::Union)
        return someMember(type, [&](Type* t) { return isExcessPropertyCheckTarget(t); });
    if (type->flags & TypeFlags::Intersection)
        return everyMember(type, [&](Type* t) { return isExcessPropertyCheckTarget(t); });
    return false;
}

/// An object literal, a type literal, an enum or a module: all its properties are known, so that it has an index signature
/// when they all fit it. An interface may get more of them elsewhere.
bool Checker::isObjectTypeWithInferableIndex(Type* type)
{
    if (type->flags & TypeFlags::Intersection)
        return everyMember(type, [&](Type* t) { return isObjectTypeWithInferableIndex(t); });
    constexpr std::uint32_t closed = SymbolFlags::ObjectLiteral | SymbolFlags::TypeLiteral |
                                     SymbolFlags::Enum | SymbolFlags::ValueModule;
    if (type->symbol && (type->symbol->flags & closed) &&
        !(type->symbol->flags & SymbolFlags::Class) &&
        !typeHasCallOrConstructSignatures(*this, type))
        return true;
    const std::uint32_t objectFlags = objectFlagsOf(type);
    return (objectFlags & ObjectFlags::ObjectRestType) ||
           ((objectFlags & ObjectFlags::ReverseMapped) &&
            isObjectTypeWithInferableIndex(static_cast<ReverseMappedType*>(type)->source));
}

// ------------------------------------------------------------------ literal and unit types ---

bool Checker::isLiteralType(Type* type)
{
    if (type->flags & TypeFlags::Boolean)
        return true;
    if (type->flags & TypeFlags::Union)
        return (type->flags & TypeFlags::EnumLiteral) ||
               everyMember(type, [&](Type* t) { return isUnitType(t); });
    return isUnitType(type);
}

/// "a" & { tag: 1 } counts as a unit type here: it has one value.
bool Checker::isUnitLikeType(Type* type)
{
    Type* t = getBaseConstraintOrType(type);
    return (t->flags & TypeFlags::Intersection)
               ? someMember(t, [&](Type* m) { return isUnitType(m); })
               : isUnitType(t);
}

Type* Checker::extractUnitType(Type* type)
{
    if (type->flags & TypeFlags::Intersection)
        for (Type* t : memberTypes(type))
            if (isUnitType(t))
                return t;
    return type;
}

/// Whether an error about the type should show a literal as it is. "boolean" is a union of literals and yet says no.
bool Checker::typeCouldHaveTopLevelSingletonTypes(Type* type)
{
    if (type->flags & TypeFlags::Boolean)
        return false;
    if (type->flags & TypeFlags::UnionOrIntersection)
        return someMember(type, [&](Type* t) { return typeCouldHaveTopLevelSingletonTypes(t); });
    if (type->flags & TypeFlags::Instantiable) {
        Type* constraint = getConstraintOfType(type);
        if (constraint && constraint != type)
            return typeCouldHaveTopLevelSingletonTypes(constraint);
    }
    return isUnitType(type) ||
           (type->flags & (TypeFlags::TemplateLiteral | TypeFlags::StringMapping));
}

// ------------------------------------------------------------------ the closest member of a union ---

/// A property that has different types in the members of a union, at least one of them a literal.
bool Checker::isDiscriminantProperty(Type* type, Atom name)
{
    if (!type || !(type->flags & TypeFlags::Union))
        return false;
    Symbol* prop = getUnionOrIntersectionProperty(static_cast<UnionType*>(type), name);
    if (!prop || !(prop->checkFlags & CheckFlags::SyntheticProperty))
        return false;
    if (!(prop->checkFlags & CheckFlags::IsDiscriminantComputed)) {
        const bool is = (prop->checkFlags & CheckFlags::NonUniformAndLiteral) ==
                            CheckFlags::NonUniformAndLiteral &&
                        !isGenericType(getTypeOfSymbol(prop));
        prop->checkFlags |= CheckFlags::IsDiscriminantComputed |
                            (is ? std::uint32_t(CheckFlags::IsDiscriminant) : 0u);
    }
    return (prop->checkFlags & CheckFlags::IsDiscriminant) != 0;
}

SymbolVec Checker::findDiscriminantProperties(const SymbolVec& sourceProperties, Type* target)
{
    SymbolVec result;
    for (Symbol* sourceProperty : sourceProperties)
        if (isDiscriminantProperty(target, sourceProperty->escapedName))
            result.push_back(sourceProperty);
    return result;
}

/// Leaves out the members of a union that a discriminant rules out, one discriminant after the other. One that rules out all
/// the members that are left is taken for a mistake, and does not count.
Type* Checker::discriminateTypeByDiscriminableItems(
    UnionType* target, const std::vector<std::pair<PoolFunction<Type*()>, Atom>>& discriminators,
    PairComparer related)
{
    const TypeVec types = target->types;
    std::vector<Ternary> include;
    for (Type* t : types)
        include.push_back((t->flags & TypeFlags::Primitive) || (getReducedType(t)->flags & TypeFlags::Never) ? Ternary::False : Ternary::True);
    for (const auto& [getDiscriminatingType, propertyName] : discriminators) {
        bool matched = false;
        for (std::size_t i = 0; i < types.size(); ++i) {
            if (include[i] == Ternary::False)
                continue;
            Type* targetType = getTypeOfPropertyOrIndexSignatureOfType(types[i], propertyName);
            if (!targetType)
                continue;
            if (someType(getDiscriminatingType(),
                         [&](Type* t) { return related(t, targetType) != Ternary::False; }))
                matched = true;
            else
                include[i] = Ternary::Maybe;
        }
        for (Ternary& state : include)
            if (state == Ternary::Maybe)
                state = matched ? Ternary::False : Ternary::True;
    }
    TypeVec left;
    for (std::size_t i = 0; i < types.size(); ++i)
        if (include[i] != Ternary::False)
            left.push_back(types[i]);
    if (left.empty() || left.size() == types.size())
        return target;
    return getUnionType(left, UnionReduction::None);
}

Type* Checker::findMatchingDiscriminantProperty(Type* source, UnionType* target,
                                                PairComparer isRelatedTo)
{
    if (!(target->flags & TypeFlags::Union) ||
        !(source->flags & (TypeFlags::Intersection | TypeFlags::Object)))
        return nullptr;
    if (Type* match = getMatchingUnionConstituentForType(target, source))
        return match;
    const SymbolVec sourcePropertiesFiltered =
        findDiscriminantProperties(getPropertiesOfType(source), target);
    if (sourcePropertiesFiltered.empty())
        return nullptr;
    std::vector<std::pair<PoolFunction<Type*()>, Atom>> discriminators;
    for (Symbol* p : sourcePropertiesFiltered)
        discriminators.emplace_back([this, p]() { return getTypeOfSymbol(p); }, p->escapedName);
    Type* discriminated = discriminateTypeByDiscriminableItems(target, discriminators, isRelatedTo);
    return discriminated != target ? discriminated : nullptr;
}

Type* Checker::findMatchingTypeReferenceOrTypeAliasReference(Type* source, UnionType* unionTarget)
{
    constexpr std::uint32_t kinds = ObjectFlags::Reference | ObjectFlags::Anonymous;
    const std::uint32_t sourceObjectFlags = objectFlagsOf(source) & kinds;
    if (!sourceObjectFlags || !(unionTarget->flags & TypeFlags::Union))
        return nullptr;
    for (Type* target : unionTarget->types) {
        const std::uint32_t overlap = sourceObjectFlags & objectFlagsOf(target);
        if (overlap & ObjectFlags::Reference) {
            if (getTargetOfReference(source) == getTargetOfReference(target))
                return target;
        } else if ((overlap & ObjectFlags::Anonymous) && source->aliasSymbol &&
                   source->aliasSymbol == target->aliasSymbol) {
            return target;
        }
    }
    return nullptr;
}

Type* Checker::findBestTypeForObjectLiteral(Type* source, UnionType* unionTarget)
{
    const auto isArrayLike = [&](Type* t) { return isArrayLikeType(*this, t); };
    if (!(objectFlagsOf(source) & ObjectFlags::ObjectLiteral) ||
        !someType(unionTarget, isArrayLike))
        return nullptr;
    for (Type* t : unionTarget->types)
        if (!isArrayLike(t))
            return t;
    return nullptr;
}

Type* Checker::findBestTypeForInvokable(Type* source, UnionType* unionTarget)
{
    SignatureKind signatureKind = SignatureKind::Call;
    if (getSignaturesOfType(source, signatureKind).empty()) {
        signatureKind = SignatureKind::Construct;
        if (getSignaturesOfType(source, signatureKind).empty())
            return nullptr;
    }
    for (Type* t : unionTarget->types)
        if (!getSignaturesOfType(t, signatureKind).empty())
            return t;
    return nullptr;
}

/// The member with the most property names in common.
Type* Checker::findMostOverlappyType(Type* source, UnionType* unionTarget)
{
    constexpr std::uint32_t withoutKeys = TypeFlags::Primitive | TypeFlags::InstantiablePrimitive;
    if (source->flags & withoutKeys)
        return nullptr;
    Type* bestMatch = nullptr;
    std::size_t matchingCount = 0;
    for (Type* target : unionTarget->types) {
        if (target->flags & withoutKeys)
            continue;
        Type* overlap = getIntersectionType({getIndexType(source), getIndexType(target)});
        if (overlap->flags & TypeFlags::Index)
            return target;  // the keys are the same, whatever they are
        if (!isUnitType(overlap) && !(overlap->flags & TypeFlags::Union))
            continue;
        std::size_t count = 1;
        if (overlap->flags & TypeFlags::Union) {
            const TypeVec& keys = memberTypes(overlap);
            count = std::size_t(
                std::count_if(keys.begin(), keys.end(), [&](Type* t) { return isUnitType(t); }));
        }
        if (count >= matchingCount) {
            bestMatch = target;
            matchingCount = count;
        }
    }
    return bestMatch;
}

/// The member of a union that an error about the union should talk about, or null.
Type* Checker::getBestMatchingType(Type* source, UnionType* target,
                                   FunctionRef<bool(Type*, Type*)> isRelatedTo)
{
    const auto compare = [&](Type* s, Type* t) {
        return isRelatedTo ? (isRelatedTo(s, t) ? Ternary::True : Ternary::False)
                           : compareTypesAssignable(s, t);
    };
    if (Type* best = findMatchingDiscriminantProperty(source, target, compare))
        return best;
    if (Type* best = findMatchingTypeReferenceOrTypeAliasReference(source, target))
        return best;
    if (Type* best = findBestTypeForObjectLiteral(source, target))
        return best;
    if (Type* best = findBestTypeForInvokable(source, target))
        return best;
    return findMostOverlappyType(source, target);
}

// ------------------------------------------------------------------ subtype reduction ---

TypeVec* Checker::removeSubtypes(TypeVec types, bool hasObjectTypes)
{
    if (types.size() < 2)
        return arena.make<TypeVec>(std::move(types));
    const IdKey id = getTypeListId(&types);
    if (const auto found = subtypeReductionCache.find(id); found != subtypeReductionCache.end())
        return found->second;
    // Every object type is a subtype of {}: only with that one there, primitive types are worth a comparison too.
    const bool hasEmptyObject =
        hasObjectTypes && std::any_of(types.begin(), types.end(), [&](Type* t) {
            return (t->flags & TypeFlags::Object) && !isGenericMappedType(t) &&
                   isEmptyResolvedType(resolveStructuredTypeMembers(t));
        });
    const std::size_t len = types.size();
    std::size_t count = 0;
    constexpr std::uint32_t withProperties =
        TypeFlags::Object | TypeFlags::Intersection | TypeFlags::InstantiableNonPrimitive;
    for (std::size_t i = len; i-- > 0;) {
        Type* source = types[i];
        if (!hasEmptyObject && !(source->flags & TypeFlags::StructuredOrInstantiable))
            continue;
        // T extends A | B is a subtype of A | B, and of neither A nor B: compare it with all the others at once.
        if ((source->flags & TypeFlags::TypeParameter) &&
            (getBaseConstraintOrType(source)->flags & TypeFlags::Union)) {
            TypeVec others = types;
            others[i] = neverType;
            if (isTypeRelatedTo(source, getUnionType(others), strictSubtypeRelation))
                types.erase(types.begin() + std::ptrdiff_t(i));
            continue;
        }
        // Two types with different literal types in one property are no subtypes of each other: this finds the members of a
        // large discriminated union quickly.
        Symbol* keyProperty = nullptr;
        Type* keyPropertyType = nullptr;
        if (source->flags & withProperties)
            for (Symbol* p : getPropertiesOfType(source)) {
                Type* type = getTypeOfSymbol(p);
                if (isUnitType(type)) {
                    keyProperty = p;
                    keyPropertyType = getRegularTypeOfLiteralType(type);
                    break;
                }
            }
        for (Type* target : types) {
            if (source == target)
                continue;
            if (count == 100000) {
                // Estimate the work that is left from the work so far, and give up on more than a million comparisons.
                const double estimatedCount = double(count) / double(len - i) * double(len);
                if (estimatedCount > 1000000) {
                    error(currentNode,
                          D::Expression_produces_a_union_type_that_is_too_complex_to_represent);
                    return nullptr;
                }
            }
            ++count;
            if (keyProperty && (target->flags & withProperties)) {
                Type* t = getTypeOfPropertyOfType(target, keyProperty->escapedName);
                if (t && isUnitType(t) && getRegularTypeOfLiteralType(t) != keyPropertyType)
                    continue;
            }
            if ((source == emptyObjectType || source == unknownEmptyObjectType) && target->symbol && isEmptyAnonymousObjectType(target))
                continue;
            // Two classes with the same members are different for instanceof: both stay.
            if (isTypeRelatedTo(source, target, strictSubtypeRelation) &&
                (!(objectFlagsOf(getTargetType(*this, source)) & ObjectFlags::Class) ||
                 !(objectFlagsOf(getTargetType(*this, target)) & ObjectFlags::Class) ||
                 isTypeDerivedFrom(source, target))) {
                types.erase(types.begin() + std::ptrdiff_t(i));
                break;
            }
        }
    }
    TypeVec* result = arena.make<TypeVec>(std::move(types));
    subtypeReductionCache.emplace(id, result);
    return result;
}

// ------------------------------------------------------------------ elaboration ---

namespace {

bool isOrHasGenericConditional(const Type* type)
{
    return (type->flags & TypeFlags::Conditional) ||
           ((type->flags & TypeFlags::Intersection) && someMember(type, isOrHasGenericConditional));
}

/// The errors of a check, not logged yet, so that the last one can get a hint.
struct HeldErrors : ErrorOutputContainer
{
    HeldErrors() { skipLogging = true; }
};

}  // namespace

void Checker::reportDiagnostic(Diagnostic diagnostic, ErrorOutputContainer* errorOutput)
{
    if (errorOutput)
        errorOutput->errors.push_back(diagnostic);
    if (!errorOutput || !errorOutput->skipLogging)
        addDiagnostic(std::move(diagnostic));
}

/// Looks inside an expression whose type is wrong for the part that makes it so, and reports there. False when nothing was
/// reported: then the error is the caller's, about the whole expression.
bool Checker::elaborateError(Node* node, Type* source, Type* target, Relation& relation,
                             const Message* headMessage,
                             FunctionRef<DiagnosticMessageChain*()> containingMessageChain,
                             ErrorOutputContainer* errorOutput)
{
    if (!node || isOrHasGenericConditional(target))
        return false;
    if (!checkTypeRelatedTo(source, target, relation, nullptr) &&
        elaborateDidYouMeanToCallOrConstruct(node, source, target, relation, headMessage,
                                             containingMessageChain, errorOutput))
        return true;
    switch (node->kind) {
        case Kind::AsExpression:
            if (!isConstAssertion(node))
                return false;
            return elaborateError(node->expression, source, target, relation, headMessage,
                                  containingMessageChain, errorOutput);
        case Kind::JsxExpression:
        case Kind::ParenthesizedExpression:
            return elaborateError(node->expression, source, target, relation, headMessage,
                                  containingMessageChain, errorOutput);
        case Kind::BinaryExpression:
            if (node->token->is(Kind::EqualsToken) || node->token->is(Kind::CommaToken))
                return elaborateError(node->initializer, source, target, relation, headMessage,
                                      containingMessageChain, errorOutput);
            return false;
        case Kind::ObjectLiteralExpression:
            return elaborateObjectLiteral(node, source, target, relation, containingMessageChain,
                                          errorOutput);
        case Kind::ArrayLiteralExpression:
            return elaborateArrayLiteral(node, source, target, relation, containingMessageChain,
                                         errorOutput);
        case Kind::JsxAttributes:
            return elaborateJsxComponents(node, source, target, relation, containingMessageChain,
                                          errorOutput);
        case Kind::ArrowFunction:
            return elaborateArrowFunction(node, source, target, relation, containingMessageChain,
                                          errorOutput);
        default: return false;
    }
}

bool Checker::elaborateDidYouMeanToCallOrConstruct(
    Node* node, Type* source, Type* target, Relation& relation, const Message* headMessage,
    FunctionRef<DiagnosticMessageChain*()> containingMessageChain,
    ErrorOutputContainer* errorOutput)
{
    for (const SignatureKind kind : {SignatureKind::Construct, SignatureKind::Call}) {
        const SignatureVec& signatures = getSignaturesOfType(source, kind);
        const bool resultFits =
            std::any_of(signatures.begin(), signatures.end(), [&](Signature* s) {
                Type* returnType = getReturnTypeOfSignature(s);
                return !(returnType->flags & (TypeFlags::Any | TypeFlags::Never)) &&
                       checkTypeRelatedTo(returnType, target, relation, nullptr);
            });
        if (!resultFits)
            continue;
        HeldErrors held;
        checkTypeAssignableTo(source, target, node, headMessage, containingMessageChain, &held);
        if (!held.errors.empty())
            addRelatedInfo(
                &held.errors.back(),
                createDiagnosticForNode(node, kind == SignatureKind::Construct
                                                  ? D::Did_you_mean_to_use_new_with_this_expression
                                                  : D::Did_you_mean_to_call_this_expression));
        for (Diagnostic& diagnostic : held.errors)
            reportDiagnostic(std::move(diagnostic), errorOutput);
        return true;
    }
    return false;
}

/// x => expression: the error is about the expression.
bool Checker::elaborateArrowFunction(Node* node, Type* source, Type* target, Relation& relation,
                                     FunctionRef<DiagnosticMessageChain*()> containingMessageChain,
                                     ErrorOutputContainer* errorOutput)
{
    // Not with statements in the body, and not where the parameters may be what is wrong.
    if (node->body->is(Kind::Block) || std::any_of(node->list.begin(), node->list.end(),
                                                   [](Node* p) { return p->type != nullptr; }))
        return false;
    Signature* sourceSig = getSingleCallSignature(source);
    if (!sourceSig)
        return false;
    const SignatureVec& targetSignatures = getSignaturesOfType(target, SignatureKind::Call);
    if (targetSignatures.empty())
        return false;
    Node* returnExpression = node->body;
    Type* sourceReturn = getReturnTypeOfSignature(sourceSig);
    TypeVec targetReturns;
    for (Signature* s : targetSignatures)
        targetReturns.push_back(getReturnTypeOfSignature(s));
    Type* targetReturn = getUnionType(targetReturns);
    if (checkTypeRelatedTo(sourceReturn, targetReturn, relation, nullptr))
        return false;
    if (elaborateError(returnExpression, sourceReturn, targetReturn, relation, nullptr,
                       containingMessageChain, errorOutput))
        return true;
    HeldErrors held;
    checkTypeRelatedTo(sourceReturn, targetReturn, relation, returnExpression, nullptr,
                       containingMessageChain, &held);
    if (held.errors.empty())
        return false;
    Diagnostic* last = &held.errors.back();
    if (Node* declaration = firstDeclaration(target->symbol))
        addRelatedInfo(
            last,
            createDiagnosticForNode(
                declaration, D::The_expected_type_comes_from_the_return_type_of_this_signature));
    // Would "async" help? Not where the result is a kind of promise already.
    if (!(getFunctionFlags(node) & FunctionFlags::Async) &&
        !getTypeOfPropertyOfType(sourceReturn, intern("then")) &&
        checkTypeRelatedTo(createPromiseType(sourceReturn), targetReturn, relation, nullptr))
        addRelatedInfo(
            last, createDiagnosticForNode(node, D::Did_you_mean_to_mark_this_function_as_async));
    for (Diagnostic& diagnostic : held.errors)
        reportDiagnostic(std::move(diagnostic), errorOutput);
    return true;
}

Type* Checker::getBestMatchIndexedAccessTypeOrUndefined(Type* source, Type* target, Type* nameType)
{
    if (Type* index = getIndexedAccessTypeOrUndefined(target, nameType))
        return index;
    if (target->flags & TypeFlags::Union)
        if (Type* best = getBestMatchingType(source, static_cast<UnionType*>(target)))
            return getIndexedAccessTypeOrUndefined(best, nameType);
    return nullptr;
}

Type* Checker::checkExpressionForMutableDeclarationWithContextualType(Node* next,
                                                                      Type* sourcePropType)
{
    pushContextualType(next, sourcePropType, false);
    Type* result = checkExpressionForMutableDeclaration(next, CheckMode::Contextual);
    popContextualType();
    return result;
}

bool Checker::elaborateElement(Type* source, Type* target, Relation& relation, Node* prop,
                               Node* next, Type* nameType, const Message* errorMessage,
                               FunctionRef<DiagnosticMessageChain*()> containingMessageChain,
                               ErrorOutputContainer* errorOutput)
{
    Type* targetPropType = getBestMatchIndexedAccessTypeOrUndefined(source, target, nameType);
    // T[K] of a type variable is no place to look into.
    if (!targetPropType || (targetPropType->flags & TypeFlags::IndexedAccess))
        return false;
    Type* sourcePropType = getIndexedAccessTypeOrUndefined(source, nameType);
    if (!sourcePropType || checkTypeRelatedTo(sourcePropType, targetPropType, relation, nullptr))
        return false;
    if (next && elaborateError(next, sourcePropType, targetPropType, relation, nullptr,
                               containingMessageChain, errorOutput))
        return true;
    // Nothing more exact was found: the error is about the property.
    HeldErrors held;
    Type* specificSource =
        next ? checkExpressionForMutableDeclarationWithContextualType(next, sourcePropType)
             : sourcePropType;
    const Atom propName =
        isTypeUsableAsPropertyName(nameType) ? getPropertyNameFromType(nameType) : nullptr;
    if (exactOptionalPropertyTypes &&
        isExactOptionalPropertyMismatch(*this, specificSource, targetPropType)) {
        held.errors.push_back(createDiagnosticForNode(
            prop,
            D::Type_0_is_not_assignable_to_type_1_with_exactOptionalPropertyTypes_Colon_true_Consider_adding_undefined_to_the_type_of_the_target,
            {typeToString(specificSource), typeToString(targetPropType)}));
    } else {
        const auto isOptional = [&](Type* type) {
            Symbol* symbol = propName ? getPropertyOfType(type, propName) : nullptr;
            return symbol && (symbol->flags & SymbolFlags::Optional);
        };
        const bool targetIsOptional = isOptional(target);
        const bool sourceIsOptional = isOptional(source);
        targetPropType = removeMissingType(targetPropType, targetIsOptional);
        sourcePropType = removeMissingType(sourcePropType, targetIsOptional && sourceIsOptional);
        const bool result = checkTypeRelatedTo(specificSource, targetPropType, relation, prop,
                                               errorMessage, containingMessageChain, &held);
        // The type of the expression alone may fit where the one it got in its place does not.
        if (result && specificSource != sourcePropType)
            checkTypeRelatedTo(sourcePropType, targetPropType, relation, prop, errorMessage,
                               containingMessageChain, &held);
    }
    if (!held.errors.empty()) {
        Diagnostic* last = &held.errors.back();
        Symbol* targetProp = propName ? getPropertyOfType(target, propName) : nullptr;
        const auto isInLibrary = [&](const Node* node) {
            return program.isSourceFileDefaultLibrary(getSourceFileOfNode(node));
        };
        IndexInfo* indexInfo = targetProp ? nullptr : getApplicableIndexInfo(target, nameType);
        if (indexInfo && indexInfo->declaration && !isInLibrary(indexInfo->declaration)) {
            addRelatedInfo(last, createDiagnosticForNode(
                                     indexInfo->declaration,
                                     D::The_expected_type_comes_from_this_index_signature));
        } else {
            Node* targetNode = firstDeclaration(targetProp);
            if (!targetNode)
                targetNode = firstDeclaration(target->symbol);
            if (targetNode && !isInLibrary(targetNode))
                addRelatedInfo(
                    last,
                    createDiagnosticForNode(
                        targetNode,
                        D::The_expected_type_comes_from_property_0_which_is_declared_here_on_type_1,
                        {propName && !(nameType->flags & TypeFlags::UniqueESSymbol)
                             ? std::string(str(propName))
                             : typeToString(nameType),
                         typeToString(target)}));
        }
    }
    for (Diagnostic& diagnostic : held.errors)
        reportDiagnostic(std::move(diagnostic), errorOutput);
    return true;
}

bool Checker::elaborateObjectLiteral(Node* node, Type* source, Type* target, Relation& relation,
                                     FunctionRef<DiagnosticMessageChain*()> containingMessageChain,
                                     ErrorOutputContainer* errorOutput)
{
    if (target->flags & (TypeFlags::Primitive | TypeFlags::Never))
        return false;
    bool reportedError = false;
    for (Node* prop : node->list) {
        if (prop->is(Kind::SpreadAssignment))
            continue;
        Symbol* symbol = getSymbolOfDeclaration(prop);
        Type* type =
            symbol ? getLiteralTypeFromProperty(symbol, TypeFlags::StringOrNumberLiteralOrUnique)
                   : nullptr;
        if (!type || (type->flags & TypeFlags::Never))
            continue;
        const bool isAssignment = prop->is(Kind::PropertyAssignment);
        const Message* message =
            isAssignment && isComputedNonLiteralName(prop->name)
                ? &D::Type_of_computed_property_s_value_is_0_which_is_not_assignable_to_type_1
                : nullptr;
        if (elaborateElement(source, target, relation, prop->name,
                             isAssignment ? prop->initializer : static_cast<Node*>(nullptr), type, message,
                             containingMessageChain, errorOutput))
            reportedError = true;
    }
    return reportedError;
}

bool Checker::elaborateLimitedTupleElements(
    Node* node, Type* source, Type* target, Relation& relation,
    FunctionRef<DiagnosticMessageChain*()> containingMessageChain,
    ErrorOutputContainer* errorOutput)
{
    bool reportedError = false;
    for (std::size_t i = 0; i < node->list.size(); ++i) {
        // Of an element that the target tuple does not have, the error is the length of the whole.
        if (isTupleLikeType(*this, target) && !getPropertyOfTypeNamed(target, std::to_string(i)))
            continue;
        Node* element = node->list[i];
        if (element->is(Kind::OmittedExpression))
            continue;
        Node* checkNode = getEffectiveCheckNode(element);
        if (elaborateElement(source, target, relation, checkNode, checkNode,
                             getNumberLiteralType(double(i)), nullptr, containingMessageChain,
                             errorOutput))
            reportedError = true;
    }
    return reportedError;
}

bool Checker::elaborateArrayLiteral(Node* node, Type* source, Type* target, Relation& relation,
                                    FunctionRef<DiagnosticMessageChain*()> containingMessageChain,
                                    ErrorOutputContainer* errorOutput)
{
    if (target->flags & (TypeFlags::Primitive | TypeFlags::Never))
        return false;
    if (isTupleLikeType(*this, source))
        return elaborateLimitedTupleElements(node, source, target, relation, containingMessageChain,
                                             errorOutput);
    // Make a tuple of the elements, to know the type of each one.
    pushContextualType(node, target, false);
    Type* tupleizedType = checkArrayLiteral(node, CheckMode::Contextual, true);
    popContextualType();
    return isTupleLikeType(*this, tupleizedType) &&
           elaborateLimitedTupleElements(node, tupleizedType, target, relation,
                                         containingMessageChain, errorOutput);
}

}  // namespace tsc
}  // namespace internal
}  // namespace script
