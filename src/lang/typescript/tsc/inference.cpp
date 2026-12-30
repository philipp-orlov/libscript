// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Inference: what the type parameters of a call stand for. TypeScript's inferTypes with its inner functions, the contexts
// that hold the candidates, reverse mapped types, template literal types, the parameters of signatures by position; and what
// is close to it: widening with its implicit any errors, best common types, and null and undefined.
#include <algorithm>
#include <cmath>
#include <iterator>
#include <limits>

#include "script/internal/tsc/checker.hpp"

namespace script {
namespace internal {
namespace tsc {

namespace {

TupleType* tupleTargetOf(Checker& c, Type* reference)
{
    return static_cast<TupleType*>(c.getTargetOfReference(reference));
}

const TypeVec& typesOf(Type* type)
{
    return static_cast<UnionOrIntersectionType*>(type)->types;
}

bool contains(const TypeVec& types, Type* type)
{
    return std::find(types.begin(), types.end(), type) != types.end();
}

bool signatureHasRestParameter(const Signature* s)
{
    return (s->flags & SignatureFlags::HasRestParameter) != 0;
}

bool isObjectLiteralType(Type* type)
{
    return (type->objectFlags & ObjectFlags::ObjectLiteral) != 0;
}

bool isObjectOrArrayLiteralType(Type* type)
{
    return (type->objectFlags & (ObjectFlags::ObjectLiteral | ObjectFlags::ArrayLiteral)) != 0;
}

bool typePredicateKindsMatch(const TypePredicate* a, const TypePredicate* b)
{
    return a->kind == b->kind && a->parameterIndex == b->parameterIndex;
}

/// The arguments of a tuple without the "this" argument behind them.
TypeVec getElementTypes(Checker& c, Type* type)
{
    const TypeVec& typeArguments = c.getTypeArguments(type);
    const std::size_t arity = std::min(typeArguments.size(), std::size_t(c.getTypeReferenceArity(type)));
    return TypeVec(typeArguments.begin(), typeArguments.begin() + std::ptrdiff_t(arity));
}

bool isTupleTypeStructureMatching(Checker& c, Type* t1, Type* t2)
{
    if (c.getTypeReferenceArity(t1) != c.getTypeReferenceArity(t2))
        return false;
    const auto& a = tupleTargetOf(c, t1)->elementFlags;
    const auto& b = tupleTargetOf(c, t2)->elementFlags;
    for (std::size_t i = 0; i < a.size(); ++i)
        if ((a[i] & ElementFlags::Variable) != (b[i] & ElementFlags::Variable))
            return false;
    return true;
}

/// An array or a tuple that can be written to, or what is assignable to any[].
bool isMutableArrayLikeType(Checker& c, Type* type)
{
    return c.isMutableArrayOrTuple(type) ||
           (!(type->flags & (TypeFlags::Any | TypeFlags::Nullable | TypeFlags::Never)) && c.isTypeAssignableTo(type, c.anyArrayType));
}

/// (T | U)[K] is T[K] | U[K], and (T & U)[K] is T[K] & U[K]. Null when there is nothing to distribute.
Type* distributeIndexOverObjectType(Checker& c, Type* objectType, Type* indexType)
{
    if (!(objectType->flags & TypeFlags::Union) &&
        !((objectType->flags & TypeFlags::Intersection) && !c.shouldDeferIndexType(objectType)))
        return nullptr;
    TypeVec types;
    const TypeVec members = typesOf(objectType);
    for (Type* t : members)
        types.push_back(c.getSimplifiedType(c.getIndexedAccessType(t, indexType), /*writing*/ false));
    return objectType->flags & TypeFlags::Intersection ? c.getIntersectionType(types) : c.getUnionType(types);
}

/// The object a key of which the string is: { a: any } for "a".
Type* createEmptyObjectTypeFromStringLiteral(Checker& c, Type* type)
{
    SymbolTable* members = c.createSymbolTable();
    c.forEachType(type, [&](Type* t) {
        if (!(t->flags & TypeFlags::StringLiteral))
            return;
        const Atom name = static_cast<LiteralType*>(t)->stringValue;
        Symbol* literalProp = c.createSymbol(SymbolFlags::Property, name);
        c.getSymbolLinks(literalProp).type = c.anyType;
        if (t->symbol) {
            literalProp->declarations = t->symbol->declarations;
            literalProp->valueDeclaration = t->symbol->valueDeclaration;
        }
        members->set(name, literalProp);
    });
    IndexInfoVec indexInfos;
    if (type->flags & TypeFlags::String)
        indexInfos.push_back(c.createIndexInfo(c.stringType, c.emptyObjectType, /*isReadonly*/ false));
    return c.createAnonymousType(nullptr, members, {}, {}, std::move(indexInfos));
}

/// One run of inferTypes.
struct Inferrer
{
    enum ExpandingFlags : unsigned { ExpandingNone = 0, ExpandingSource = 1, ExpandingTarget = 2, ExpandingBoth = 3 };

    Checker& c;
    const PoolVector<InferenceInfo*>& inferences;
    Type* originalTarget;
    std::int32_t priority;
    bool contravariant;
    bool bivariant = false;
    Type* propagationType = nullptr;
    std::int32_t inferencePriority = InferencePriority::MaxValue;
    struct VisitedHash {
        std::size_t operator()(const std::pair<std::uint64_t, std::uint64_t>& k) const noexcept
        {
            return std::hash<std::uint64_t>()(k.first ^ (k.second * base::kGoldenRatio64));
        }
    };
    std::unordered_map<std::pair<std::uint64_t, std::uint64_t>, std::int32_t, VisitedHash> visited;
    TypeVec sourceStack, targetStack;
    unsigned expandingFlags = ExpandingNone;

    Inferrer(Checker& checker, const PoolVector<InferenceInfo*>& infos, Type* target,
             std::int32_t firstPriority, bool contra)
        : c(checker),
          inferences(infos),
          originalTarget(target),
          priority(firstPriority),
          contravariant(contra)
    {}

    using Action = void (Inferrer::*)(Type*, Type*);

    void inferFromTypes(Type* source, Type* target);
    void inferWithPriority(Type* source, Type* target, std::int32_t newPriority);
    void invokeOnce(Type* source, Type* target, Action action);
    template <class Matches>
    std::pair<TypeVec, TypeVec> inferFromMatchingTypes(const TypeVec& sources, const TypeVec& targets, Matches matches,
                                                       bool deepestFirst = false);
    int typeDepth(Type* type, int maxDepth);
    void inferFromAliasTypeArguments(Type* source, Type* target);
    void inferFromReferenceTypeArguments(Type* source, Type* target);
    void inferFromTypeArguments(const TypeVec& sourceTypes, const TypeVec& targetTypes,
                                const PoolVector<std::uint32_t>& variances);
    void inferFromContravariantTypes(Type* source, Type* target);
    void inferFromContravariantTypesIfStrictFunctionTypes(Type* source, Type* target);
    InferenceInfo* getInferenceInfoForType(Type* type) const;
    Type* getSingleTypeVariableFromIntersectionTypes(const TypeVec& types) const;
    void inferToMultipleTypes(Type* source, const TypeVec& targets, std::uint32_t targetFlags);
    bool inferToMappedType(Type* source, MappedType* target, Type* constraintType);
    void inferToConditionalType(Type* source, Type* target);
    void inferToTemplateLiteralType(Type* source, TemplateLiteralType* target);
    void inferFromGenericMappedTypes(Type* source, Type* target);
    void inferFromObjectTypes(Type* source, Type* target);
    void inferToTupleType(Type* source, Type* target);
    void inferFromProperties(Type* source, Type* target);
    void inferFromSignatures(Type* source, Type* target, SignatureKind kind);
    void inferFromSignature(Signature* source, Signature* target);
    void inferFromIndexTypes(Type* source, Type* target);
};

void Inferrer::inferFromTypes(Type* source, Type* target)
{
    if (!c.couldContainTypeVariables(target))
        return;
    if (source == c.wildcardType || source == c.blockedStringType) {
        // The source stands for every type: each type parameter in the target gets it. So infer from the target to itself, and
        // replace each candidate by the source.
        Type* const savePropagationType = propagationType;
        propagationType = source;
        inferFromTypes(target, target);
        propagationType = savePropagationType;
        return;
    }
    if (source->aliasSymbol && source->aliasSymbol == target->aliasSymbol) {
        if (source->aliasTypeArguments)
            invokeOnce(source, target, &Inferrer::inferFromAliasTypeArguments);
        // Without arguments the two are the same type.
        return;
    }
    if (source == target && (source->flags & TypeFlags::UnionOrIntersection)) {
        const TypeVec types = typesOf(source);
        for (Type* t : types)
            inferFromTypes(t, t);
        return;
    }
    if (target->flags & TypeFlags::Union) {
        // First infer between identical members of source and target, and take them out.
        const TypeVec sourceTypes = source->flags & TypeFlags::Union ? typesOf(source) : TypeVec{source};
        const auto identical = inferFromMatchingTypes(sourceTypes, typesOf(target), [this](Type* s, Type* t) {
            return t == c.missingType ? s == t
                                      : c.isTypeIdenticalTo(s, t) ||
                                            ((t->flags & TypeFlags::String) && (s->flags & TypeFlags::StringLiteral)) ||
                                            ((t->flags & TypeFlags::Number) && (s->flags & TypeFlags::NumberLiteral));
        });
        // Then between those that are instantiations of the same type or of the same alias, and take them out too.
        const auto close =
            inferFromMatchingTypes(identical.first, identical.second, [](Type* s, Type* t) {
                return ((s->flags & TypeFlags::Object) && (t->flags & TypeFlags::Object) &&
                        s->symbol && s->symbol == t->symbol) ||
                       (s->aliasSymbol && s->aliasTypeArguments &&
                        s->aliasSymbol == t->aliasSymbol);
            }, /*deepestFirst*/ true);
        if (close.second.empty())
            return;
        target = c.getUnionType(close.second);
        if (close.first.empty()) {
            // Every member of the source has a match. To make no inference at all could leave a type parameter with its
            // constraint: from string to "string | T" infer string for T, at a lower priority.
            inferWithPriority(source, target, InferencePriority::NakedTypeVariable);
            return;
        }
        source = c.getUnionType(close.first);
    } else if (target->flags & TypeFlags::Intersection) {
        const TypeVec& targetTypes = typesOf(target);
        const bool nonGenericOnly = std::all_of(targetTypes.begin(), targetTypes.end(), [this](Type* t) {
            return (t->flags & TypeFlags::Object) && !c.isGenericMappedType(t);
        });
        if (!nonGenericOnly && !(source->flags & TypeFlags::Union)) {
            // Infer between identical members of source and target, and take them out.
            const TypeVec sourceTypes = source->flags & TypeFlags::Intersection ? typesOf(source) : TypeVec{source};
            const auto rest =
                inferFromMatchingTypes(sourceTypes, targetTypes, [this](Type* s, Type* t) {
                    // Not from a literal to its base: "a" to "T & string" says that T is "a".
                    return c.isTypeIdenticalTo(s, t);
                });
            if (rest.first.empty() || rest.second.empty())
                return;
            source = c.getIntersectionType(rest.first);
            target = c.getIntersectionType(rest.second);
        }
    }
    if (target->flags & (TypeFlags::IndexedAccess | TypeFlags::Substitution)) {
        if (c.isNoInferType(target))
            return;
        target = c.getActualTypeVariable(target);
    }
    if (target->flags & TypeFlags::TypeVariable) {
        if (InferenceInfo* inference = getInferenceInfoForType(target)) {
            // A type with the mark NonInferrableType came from an expression that is not checked yet: a function whose
            // parameters get their types from what is inferred here. It says nothing.
            if ((source->objectFlags & ObjectFlags::NonInferrableType) || source == c.nonInferrableAnyType)
                return;
            if (!inference->isFixed) {
                Type* const candidate = propagationType ? propagationType : source;
                if (candidate == c.blockedStringType)
                    return;
                if (!inference->hasPriority || priority < inference->priority) {
                    inference->candidates = nullptr;
                    inference->contraCandidates = nullptr;
                    inference->topLevel = true;
                    inference->priority = priority;
                    inference->hasPriority = true;
                }
                if (priority == inference->priority) {
                    // Contravariant inferences count only where no bivariant position is around them.
                    TypeVec*& list = contravariant && !bivariant ? inference->contraCandidates : inference->candidates;
                    if (!list)
                        list = c.arena.make<TypeVec>();
                    if (!contains(*list, candidate)) {
                        list->push_back(candidate);
                        c.clearCachedInferences(inferences);
                    }
                }
                if (!(priority & InferencePriority::ReturnType) &&
                    (target->flags & TypeFlags::TypeParameter) && inference->topLevel &&
                    !c.isTypeParameterAtTopLevel(originalTarget, target)) {
                    inference->topLevel = false;
                    c.clearCachedInferences(inferences);
                }
            }
            inferencePriority = std::min(inferencePriority, priority);
            return;
        }
        // The simplified form of an indexed access may show more type parameters.
        Type* const simplified = c.getSimplifiedType(target, /*writing*/ false);
        if (simplified != target) {
            inferFromTypes(source, simplified);
        } else if (target->flags & TypeFlags::IndexedAccess) {
            auto* const access = static_cast<IndexedAccessType*>(target);
            Type* const indexType = c.getSimplifiedType(access->indexType, /*writing*/ false);
            if (indexType->flags & TypeFlags::Instantiable) {
                Type* const distributed = distributeIndexOverObjectType(
                    c, c.getSimplifiedType(access->objectType, /*writing*/ false), indexType);
                if (distributed && distributed != target)
                    inferFromTypes(source, distributed);
            }
        }
    }
    if ((source->objectFlags & ObjectFlags::Reference) &&
        (target->objectFlags & ObjectFlags::Reference) &&
        (c.getTargetOfReference(source) == c.getTargetOfReference(target) ||
         (c.isArrayType(source) && c.isArrayType(target))) &&
        !(static_cast<TypeReference*>(source)->node && static_cast<TypeReference*>(target)->node)) {
        // Two references to one generic type: infer from argument to argument.
        invokeOnce(source, target, &Inferrer::inferFromReferenceTypeArguments);
    } else if ((source->flags & TypeFlags::Index) && (target->flags & TypeFlags::Index)) {
        inferFromContravariantTypes(static_cast<IndexType*>(source)->type, static_cast<IndexType*>(target)->type);
    } else if ((c.isLiteralType(source) || (source->flags & TypeFlags::String)) &&
               (target->flags & TypeFlags::Index)) {
        Type* const empty = createEmptyObjectTypeFromStringLiteral(c, source);
        contravariant = !contravariant;
        inferWithPriority(empty, static_cast<IndexType*>(target)->type, InferencePriority::LiteralKeyof);
        contravariant = !contravariant;
    } else if ((source->flags & TypeFlags::IndexedAccess) &&
               (target->flags & TypeFlags::IndexedAccess)) {
        inferFromTypes(static_cast<IndexedAccessType*>(source)->objectType,
                       static_cast<IndexedAccessType*>(target)->objectType);
        inferFromTypes(static_cast<IndexedAccessType*>(source)->indexType,
                       static_cast<IndexedAccessType*>(target)->indexType);
    } else if ((source->flags & TypeFlags::StringMapping) &&
               (target->flags & TypeFlags::StringMapping)) {
        if (source->symbol == target->symbol)
            inferFromTypes(static_cast<StringMappingType*>(source)->type,
                           static_cast<StringMappingType*>(target)->type);
    } else if (source->flags & TypeFlags::Substitution) {
        inferFromTypes(static_cast<SubstitutionType*>(source)->baseType, target);
        inferWithPriority(c.getSubstitutionIntersection(static_cast<SubstitutionType*>(source)),
                          target, InferencePriority::SubstituteSource);
    } else if (target->flags & TypeFlags::Conditional) {
        invokeOnce(source, target, &Inferrer::inferToConditionalType);
    } else if (target->flags & TypeFlags::UnionOrIntersection) {
        const TypeVec targetTypes = typesOf(target);
        inferToMultipleTypes(source, targetTypes, target->flags);
    } else if (source->flags & TypeFlags::Union) {
        const TypeVec sourceTypes = typesOf(source);
        for (Type* sourceType : sourceTypes)
            inferFromTypes(sourceType, target);
    } else if (target->flags & TypeFlags::TemplateLiteral) {
        inferToTemplateLiteralType(source, static_cast<TemplateLiteralType*>(target));
    } else {
        source = c.getReducedType(source);
        if (c.isGenericMappedType(source) && c.isGenericMappedType(target))
            invokeOnce(source, target, &Inferrer::inferFromGenericMappedTypes);
        if (!((priority & InferencePriority::NoConstraints) &&
              (source->flags & (TypeFlags::Intersection | TypeFlags::Instantiable)))) {
            Type* const apparentSource = c.getApparentType(source);
            // An indexed access or a conditional type may become any type at all. When it is no object, start again with it.
            if (apparentSource != source && !(apparentSource->flags & (TypeFlags::Object | TypeFlags::Intersection))) {
                inferFromTypes(apparentSource, target);
                return;
            }
            source = apparentSource;
        }
        if (!(source->flags & (TypeFlags::Object | TypeFlags::Intersection)))
            return;
        invokeOnce(source, target, &Inferrer::inferFromObjectTypes);
    }
}

void Inferrer::inferWithPriority(Type* source, Type* target, std::int32_t newPriority)
{
    const std::int32_t savePriority = priority;
    priority |= newPriority;
    inferFromTypes(source, target);
    priority = savePriority;
}

/// Runs "action" once for a pair of types, and not again while it runs for it.
void Inferrer::invokeOnce(Type* source, Type* target, Action action)
{
    // (What is found depends on the priority and the direction too.)
    const std::pair key((std::uint64_t(source->id) << 32) | target->id,
                        (std::uint64_t(std::uint32_t(priority)) << 2) | (contravariant ? 2u : 0u) | (bivariant ? 1u : 0u));
    const auto known = visited.find(key);
    if (known != visited.end()) {
        inferencePriority = std::min(inferencePriority, known->second);
        return;
    }
    visited[key] = InferencePriority::Circularity;
    const std::int32_t saveInferencePriority = inferencePriority;
    inferencePriority = InferencePriority::MaxValue;
    // When both sides grow without end there is nothing more to find out.
    const unsigned saveExpandingFlags = expandingFlags;
    sourceStack.push_back(source);
    targetStack.push_back(target);
    if (c.isDeeplyNestedType(source, sourceStack, int(sourceStack.size()), 2))
        expandingFlags |= ExpandingSource;
    if (c.isDeeplyNestedType(target, targetStack, int(targetStack.size()), 2))
        expandingFlags |= ExpandingTarget;
    if (expandingFlags != ExpandingBoth)
        (this->*action)(source, target);
    else
        inferencePriority = InferencePriority::Circularity;
    targetStack.pop_back();
    sourceStack.pop_back();
    expandingFlags = saveExpandingFlags;
    visited[key] = inferencePriority;
    inferencePriority = std::min(inferencePriority, saveInferencePriority);
}

/// How deep type arguments go in a type, up to "maxDepth".
int Inferrer::typeDepth(Type* type, int maxDepth)
{
    if (maxDepth == 0)
        return 0;
    const auto deepest = [&](const TypeVec& types, int most) {
        int depth = 0;
        for (Type* t : types)
            depth = std::max(depth, typeDepth(t, most));
        return depth;
    };
    if (type->aliasSymbol && type->aliasTypeArguments && !type->aliasTypeArguments->empty())
        return deepest(*type->aliasTypeArguments, maxDepth - 1) + 1;
    if (type->objectFlags & ObjectFlags::Reference) {
        const TypeVec typeArguments = c.getTypeArguments(type);
        if (!typeArguments.empty())
            return deepest(typeArguments, maxDepth - 1) + 1;
    }
    return type->flags & TypeFlags::UnionOrIntersection ? deepest(typesOf(type), maxDepth) : 0;
}

/// Infers between the pairs that match. The answer is what is left of both sides. "deepestFirst": the ones with the deepest
/// type arguments first.
template <class Matches>
std::pair<TypeVec, TypeVec> Inferrer::inferFromMatchingTypes(const TypeVec& sources,
                                                             const TypeVec& targets,
                                                             Matches matches, bool deepestFirst)
{
    TypeVec matchedSources, matchedTargets;
    for (Type* t : targets)
        for (Type* s : sources)
            if (matches(s, t)) {
                if (!deepestFirst)
                    inferFromTypes(s, t);
                if (!contains(matchedSources, s))
                    matchedSources.push_back(s);
                if (!contains(matchedTargets, t))
                    matchedTargets.push_back(t);
            }
    if (deepestFirst) {
        // The deeper type arguments go, the more an inference from them says: from "string[] | string[][]" to "T[] | T[][]" the
        // "string" that T[][] gives is better than the "string[]" that T[] gives.
        std::stable_sort(matchedTargets.begin(), matchedTargets.end(), [this](Type* a, Type* b) {
            const int da = typeDepth(a, 3), db = typeDepth(b, 3);
            return da != db ? da > db : c.compareTypes(a, b) < 0;
        });
        for (Type* t : matchedTargets)
            for (Type* s : matchedSources)
                if (matches(s, t))
                    inferFromTypes(s, t);
    }
    std::pair<TypeVec, TypeVec> rest;
    for (Type* s : sources)
        if (!contains(matchedSources, s))
            rest.first.push_back(s);
    for (Type* t : targets)
        if (!contains(matchedTargets, t))
            rest.second.push_back(t);
    return rest;
}

/// Two instantiations of one type alias: infer from argument to argument.
void Inferrer::inferFromAliasTypeArguments(Type* source, Type* target)
{
    Symbol* const alias = source->aliasSymbol;
    const TypeVec* params = c.getSymbolLinks(alias).extra().typeParameters;
    const int minParams = c.getMinTypeArgumentCount(params);
    const bool js = isInJSFile(alias->valueDeclaration);
    const TypeVec* sourceTypes = c.fillMissingTypeArguments(source->aliasTypeArguments, params, minParams, js);
    const TypeVec* targetTypes = c.fillMissingTypeArguments(target->aliasTypeArguments, params, minParams, js);
    if (sourceTypes && targetTypes)
        inferFromTypeArguments(*sourceTypes, *targetTypes, c.getAliasVariances(alias));
}

void Inferrer::inferFromReferenceTypeArguments(Type* source, Type* target)
{
    inferFromTypeArguments(c.getTypeArguments(source), c.getTypeArguments(target),
                           c.getVariances(c.getTargetOfReference(source)));
}

void Inferrer::inferFromTypeArguments(const TypeVec& sourceTypes, const TypeVec& targetTypes,
                                      const PoolVector<std::uint32_t>& variances)
{
    // (Copies: to infer may resolve the arguments of these very types.)
    const TypeVec sources = sourceTypes, targets = targetTypes;
    const PoolVector<std::uint32_t> modes = variances;
    const std::size_t count = std::min(sources.size(), targets.size());
    for (std::size_t i = 0; i < count; ++i) {
        if (i < modes.size() && (modes[i] & VarianceFlags::VarianceMask) == VarianceFlags::Contravariant)
            inferFromContravariantTypes(sources[i], targets[i]);
        else
            inferFromTypes(sources[i], targets[i]);
    }
}

void Inferrer::inferFromContravariantTypes(Type* source, Type* target)
{
    contravariant = !contravariant;
    inferFromTypes(source, target);
    contravariant = !contravariant;
}

void Inferrer::inferFromContravariantTypesIfStrictFunctionTypes(Type* source, Type* target)
{
    if (c.strictFunctionTypes || (priority & InferencePriority::AlwaysStrict))
        inferFromContravariantTypes(source, target);
    else
        inferFromTypes(source, target);
}

InferenceInfo* Inferrer::getInferenceInfoForType(Type* type) const
{
    type = Checker::getNonDistributedTypeParameter(type);
    if (type->flags & TypeFlags::TypeVariable)
        for (InferenceInfo* inference : inferences)
            if (type == inference->typeParameter)
                return inference;
    return nullptr;
}

/// The one type variable that is a member of each of the types, all of which are intersections.
Type* Inferrer::getSingleTypeVariableFromIntersectionTypes(const TypeVec& types) const
{
    Type* typeVariable = nullptr;
    for (Type* type : types) {
        Type* t = nullptr;
        if (type->flags & TypeFlags::Intersection)
            for (Type* member : typesOf(type))
                if (getInferenceInfoForType(member)) {
                    t = member;
                    break;
                }
        if (!t || (typeVariable && t != typeVariable))
            return nullptr;
        typeVariable = t;
    }
    return typeVariable;
}

void Inferrer::inferToMultipleTypes(Type* source, const TypeVec& targets, std::uint32_t targetFlags)
{
    int typeVariableCount = 0;
    if (targetFlags & TypeFlags::Union) {
        Type* nakedTypeVariable = nullptr;
        const TypeVec sources = source->flags & TypeFlags::Union ? typesOf(source) : TypeVec{source};
        PoolVector<char> matched(sources.size(), 0);
        bool inferenceCircularity = false;
        // First infer to the types that are no naked type variables, and note which sources led to an inference that is as good
        // as one to a naked type variable.
        for (Type* t : targets) {
            if (getInferenceInfoForType(t)) {
                nakedTypeVariable = t;
                ++typeVariableCount;
                continue;
            }
            for (std::size_t i = 0; i < sources.size(); ++i) {
                const std::int32_t saveInferencePriority = inferencePriority;
                inferencePriority = InferencePriority::MaxValue;
                inferFromTypes(sources[i], t);
                if (inferencePriority == priority)
                    matched[i] = 1;
                inferenceCircularity = inferenceCircularity || inferencePriority == InferencePriority::Circularity;
                inferencePriority = std::min(inferencePriority, saveInferencePriority);
            }
        }
        if (typeVariableCount == 0) {
            // All targets are intersections with the same type variable in them: infer to that one, at a lower priority.
            if (Type* const intersectionTypeVariable = getSingleTypeVariableFromIntersectionTypes(targets))
                inferWithPriority(source, intersectionTypeVariable, InferencePriority::NakedTypeVariable);
            return;
        }
        // One naked type variable: it gets the union of the sources that led to nothing yet.
        if (typeVariableCount == 1 && !inferenceCircularity) {
            TypeVec unmatched;
            for (std::size_t i = 0; i < sources.size(); ++i)
                if (!matched[i])
                    unmatched.push_back(sources[i]);
            if (!unmatched.empty()) {
                inferFromTypes(c.getUnionType(unmatched), nakedTypeVariable);
                return;
            }
        }
    } else {
        for (Type* t : targets) {
            if (getInferenceInfoForType(t))
                ++typeVariableCount;
            else
                inferFromTypes(source, t);
        }
    }
    // An inference to a naked type variable among other types says less, so it has a lower priority. In an intersection it is
    // only made when there is one such variable.
    if (targetFlags & TypeFlags::Intersection ? typeVariableCount == 1 : typeVariableCount > 0)
        for (Type* t : targets)
            if (getInferenceInfoForType(t))
                inferWithPriority(source, t, InferencePriority::NakedTypeVariable);
}

bool Inferrer::inferToMappedType(Type* source, MappedType* target, Type* constraintType)
{
    if (constraintType->flags & TypeFlags::UnionOrIntersection) {
        bool result = false;
        const TypeVec types = typesOf(constraintType);
        for (Type* type : types)
            result = inferToMappedType(source, target, type) || result;
        return result;
    }
    if (constraintType->flags & TypeFlags::Index) {
        // From some type S to { [P in keyof T]: X }: make the type that, mapped, gives S, and infer it for T.
        auto* const index = static_cast<IndexType*>(constraintType);
        InferenceInfo* const inference = getInferenceInfoForType(index->type);
        if (inference && !inference->isFixed) {
            if (Type* const inferredType = c.inferTypeForHomomorphicMappedType(source, target, index)) {
                // With types in the source that are not known yet, some properties may be missing: a lower priority.
                inferWithPriority(inferredType, inference->typeParameter,
                                  source->objectFlags & ObjectFlags::NonInferrableType
                                      ? InferencePriority::PartialHomomorphicMappedType
                                      : InferencePriority::HomomorphicMappedType);
            }
        }
        return true;
    }
    if (constraintType->flags & TypeFlags::TypeParameter) {
        // From some type S to { [P in K]: X }: first from "keyof S" to K.
        const bool fromPattern = (source->flags & TypeFlags::Object) && static_cast<ObjectType*>(source)->extra.read().pattern;
        inferWithPriority(
            c.getIndexType(source, fromPattern ? IndexFlags::NoIndexSignatures : IndexFlags::None),
            constraintType, InferencePriority::MappedTypeConstraint);
        // When K has a constraint, infer to it too: K extends keyof T, as in Pick<T, K>, then gives inferences for T.
        Type* const extendedConstraint = c.getConstraintOfType(constraintType);
        if (extendedConstraint && inferToMappedType(source, target, extendedConstraint))
            return true;
        // Else infer from the union of the property types in S to X.
        TypeVec types;
        const SymbolVec properties = c.getPropertiesOfType(source);
        for (Symbol* prop : properties)
            types.push_back(c.getTypeOfSymbol(prop));
        const IndexInfoVec indexInfos = c.getIndexInfosOfType(source);
        for (IndexInfo* info : indexInfos)
            types.push_back(info != c.enumNumberIndexInfo ? info->type : c.neverType);
        inferFromTypes(c.getUnionType(types), c.getTemplateTypeFromMappedType(target));
        return true;
    }
    return false;
}

void Inferrer::inferToConditionalType(Type* source, Type* target)
{
    auto* const targetType = static_cast<ConditionalType*>(target);
    if (source->flags & TypeFlags::Conditional) {
        auto* const sourceType = c.getNonDistributedConditionalType(static_cast<ConditionalType*>(source));
        inferFromTypes(sourceType->checkType, targetType->checkType);
        inferFromTypes(sourceType->extendsType, targetType->extendsType);
        inferFromTypes(c.getTrueTypeFromConditionalType(sourceType), c.getTrueTypeFromConditionalType(targetType));
        inferFromTypes(c.getFalseTypeFromConditionalType(sourceType), c.getFalseTypeFromConditionalType(targetType));
        return;
    }
    const TypeVec targetTypes{c.getTrueTypeFromConditionalType(targetType),
                              c.getFalseTypeFromConditionalType(targetType)};
    const std::int32_t savePriority = priority;
    priority |= contravariant ? InferencePriority::ContravariantConditional : InferencePriority::None;
    inferToMultipleTypes(source, targetTypes, target->flags);
    priority = savePriority;
}

void Inferrer::inferToTemplateLiteralType(Type* source, TemplateLiteralType* target)
{
    const TypeVec* const matches = c.inferTypesFromTemplateLiteralType(source, target);
    // Where the source has no such form, never is inferred for each placeholder, so that the text is what the error is about:
    // but only when the target has nothing else than placeholders.
    if (!matches && !std::all_of(target->texts.begin(), target->texts.end(),
                                 [](Atom text) { return str(text).empty(); }))
        return;
    for (std::size_t i = 0; i < target->types.size(); ++i) {
        Type* const from = matches ? (*matches)[i] : c.neverType;
        Type* const to = target->types[i];
        // From a string to a type variable with a constraint like "number | boolean": infer the value the string is the text of.
        if ((from->flags & TypeFlags::StringLiteral) && (to->flags & TypeFlags::TypeVariable)) {
            InferenceInfo* const inference = getInferenceInfoForType(to);
            Type* const constraint = inference ? c.getBaseConstraintOfType(inference->typeParameter) : nullptr;
            if (constraint && !c.isTypeAny(constraint)) {
                const TypeVec constraintTypes = constraint->flags & TypeFlags::Union
                                                    ? typesOf(constraint)
                                                    : TypeVec{constraint};
                std::uint32_t allTypeFlags = 0;
                for (Type* t : constraintTypes)
                    allTypeFlags |= t->flags;
                // With "string" in the constraint the string itself is the best there is.
                if (!(allTypeFlags & TypeFlags::String)) {
                    const Atom value = static_cast<LiteralType*>(from)->stringValue;
                    const std::string_view text = str(value);
                    if ((allTypeFlags & TypeFlags::NumberLike) && !c.isValidNumberString(text, /*roundTripOnly*/ true))
                        allTypeFlags &= ~TypeFlags::NumberLike;
                    if ((allTypeFlags & TypeFlags::BigIntLike) && !c.isValidBigIntString(text, /*roundTripOnly*/ true))
                        allTypeFlags &= ~TypeFlags::BigIntLike;
                    const auto isIntrinsicNamed = [&](Type* t) {
                        return static_cast<IntrinsicType*>(t)->intrinsicName == text;
                    };
                    // The best member, in this order.
                    Type* left = c.neverType;
                    for (Type* right : constraintTypes) {
                        if (!(right->flags & allTypeFlags))
                            continue;
                        if (left->flags & TypeFlags::TemplateLiteral)
                            continue;
                        if ((right->flags & TypeFlags::TemplateLiteral) &&
                            c.isTypeMatchedByTemplateLiteralType(from, static_cast<TemplateLiteralType*>(right))) {
                            left = from;
                            continue;
                        }
                        if (left->flags & TypeFlags::StringMapping)
                            continue;
                        if ((right->flags & TypeFlags::StringMapping) &&
                            c.getStringMappingType(right->symbol, from) == from) {
                            left = from;
                            continue;
                        }
                        if (left->flags & TypeFlags::StringLiteral)
                            continue;
                        if ((right->flags & TypeFlags::StringLiteral) &&
                            static_cast<LiteralType*>(right)->stringValue == value) {
                            left = right;
                            continue;
                        }
                        if (left->flags & TypeFlags::Number)
                            continue;
                        if (right->flags & TypeFlags::Number) {
                            left = c.getNumberLiteralType(stringToNumber(text));
                            continue;
                        }
                        if (left->flags & TypeFlags::Enum)
                            continue;
                        if (right->flags & TypeFlags::Enum) {
                            left = c.getNumberLiteralType(stringToNumber(text));
                            continue;
                        }
                        if (left->flags & TypeFlags::NumberLiteral)
                            continue;
                        if ((right->flags & TypeFlags::NumberLiteral) &&
                            static_cast<LiteralType*>(right)->numberValue == stringToNumber(text)) {
                            left = right;
                            continue;
                        }
                        if (left->flags & TypeFlags::BigInt)
                            continue;
                        if (right->flags & TypeFlags::BigInt) {
                            left = c.getBigIntLiteralType(value);
                            continue;
                        }
                        if (left->flags & TypeFlags::BigIntLiteral)
                            continue;
                        if ((right->flags & TypeFlags::BigIntLiteral) &&
                            static_cast<LiteralType*>(right)->stringValue == value) {
                            left = right;
                            continue;
                        }
                        if (left->flags & TypeFlags::Boolean)
                            continue;
                        if (right->flags & TypeFlags::Boolean) {
                            left = text == "true" ? c.trueType : text == "false" ? c.falseType : c.booleanType;
                            continue;
                        }
                        if (left->flags & TypeFlags::BooleanLiteral)
                            continue;
                        if ((right->flags & TypeFlags::BooleanLiteral) &&
                            text == (static_cast<LiteralType*>(right)->booleanValue ? "true"
                                                                                    : "false")) {
                            left = right;
                            continue;
                        }
                        if (left->flags & TypeFlags::Undefined)
                            continue;
                        if ((right->flags & TypeFlags::Undefined) && isIntrinsicNamed(right)) {
                            left = right;
                            continue;
                        }
                        if (left->flags & TypeFlags::Null)
                            continue;
                        if ((right->flags & TypeFlags::Null) && isIntrinsicNamed(right))
                            left = right;
                    }
                    if (!(left->flags & TypeFlags::Never)) {
                        inferFromTypes(left, to);
                        continue;
                    }
                }
            }
        }
        inferFromTypes(from, to);
    }
}

void Inferrer::inferFromGenericMappedTypes(Type* source, Type* target)
{
    // From { [P in S]: X } to { [P in T]: Y }: from S to T and from X to Y.
    auto* const from = static_cast<MappedType*>(source);
    auto* const to = static_cast<MappedType*>(target);
    inferFromTypes(c.getConstraintTypeFromMappedType(from), c.getConstraintTypeFromMappedType(to));
    inferFromTypes(c.getTemplateTypeFromMappedType(from), c.getTemplateTypeFromMappedType(to));
    Type* const sourceNameType = c.getNameTypeFromMappedType(from);
    Type* const targetNameType = c.getNameTypeFromMappedType(to);
    if (sourceNameType && targetNameType)
        inferFromTypes(sourceNameType, targetNameType);
}

void Inferrer::inferFromObjectTypes(Type* source, Type* target)
{
    if ((source->objectFlags & ObjectFlags::Reference) &&
        (target->objectFlags & ObjectFlags::Reference) &&
        (c.getTargetOfReference(source) == c.getTargetOfReference(target) ||
         (c.isArrayType(source) && c.isArrayType(target)))) {
        inferFromReferenceTypeArguments(source, target);
        return;
    }
    if (c.isGenericMappedType(source) && c.isGenericMappedType(target))
        inferFromGenericMappedTypes(source, target);
    if (target->objectFlags & ObjectFlags::Mapped) {
        auto* const mapped = static_cast<MappedType*>(target);
        if (!mapped->declaration->expression &&
            inferToMappedType(source, mapped, c.getConstraintTypeFromMappedType(mapped)))
            return;
    }
    // Between types that have nothing to do with each other there is nothing to infer.
    if (c.typesDefinitelyUnrelated(source, target))
        return;
    if (c.isArrayOrTupleType(source)) {
        if (c.isTupleType(target)) {
            inferToTupleType(source, target);
            return;
        }
        if (c.isArrayType(target)) {
            inferFromIndexTypes(source, target);
            return;
        }
    }
    inferFromProperties(source, target);
    inferFromSignatures(source, target, SignatureKind::Call);
    inferFromSignatures(source, target, SignatureKind::Construct);
    inferFromIndexTypes(source, target);
}

void Inferrer::inferToTupleType(Type* source, Type* target)
{
    const int sourceArity = c.getTypeReferenceArity(source);
    const int targetArity = c.getTypeReferenceArity(target);
    const TypeVec sourceTypes = c.getTypeArguments(source);
    const TypeVec elementTypes = c.getTypeArguments(target);
    TupleType* const targetTuple = tupleTargetOf(c, target);
    const PoolVector<std::uint32_t>& elementFlags = targetTuple->elementFlags;
    const bool isTuple = c.isTupleType(source);
    // The same structure on both sides: element to element.
    if (isTuple && isTupleTypeStructureMatching(c, source, target)) {
        for (int i = 0; i < targetArity; ++i)
            inferFromTypes(sourceTypes[std::size_t(i)], elementTypes[std::size_t(i)]);
        return;
    }
    TupleType* const sourceTuple = isTuple ? tupleTargetOf(c, source) : nullptr;
    const int startLength = isTuple ? int(std::min(sourceTuple->fixedLength, targetTuple->fixedLength)) : 0;
    const int endLength =
        std::min(isTuple ? c.getEndElementCount(sourceTuple, ElementFlags::Fixed) : 0,
                 targetTuple->combinedFlags & ElementFlags::Variable
                     ? c.getEndElementCount(targetTuple, ElementFlags::Fixed)
                     : 0);
    // The fixed elements at the start.
    for (int i = 0; i < startLength; ++i)
        inferFromTypes(sourceTypes[std::size_t(i)], elementTypes[std::size_t(i)]);
    const std::size_t start = std::size_t(startLength);
    if (!isTuple || (sourceArity - startLength - endLength == 1 &&
                     (sourceTuple->elementFlags[start] & ElementFlags::Rest))) {
        // One rest element is left in the source: from it to each element that is left in the target.
        Type* const restType = sourceTypes[start];
        for (std::size_t i = start; i < std::size_t(targetArity - endLength); ++i)
            inferFromTypes(
                elementFlags[i] & ElementFlags::Variadic ? c.createArrayType(restType) : restType,
                elementTypes[i]);
    } else {
        const int middleLength = targetArity - startLength - endLength;
        // The length of T in [...T, ...rest] when the constraint of T is a tuple of a fixed length; -1 when it is not known.
        const auto arityOfConstraint = [&](Type* elementType) {
            InferenceInfo* const info = getInferenceInfoForType(elementType);
            Type* const constraint = info ? c.getBaseConstraintOfType(info->typeParameter) : nullptr;
            if (!constraint || !c.isTupleType(constraint) ||
                (tupleTargetOf(c, constraint)->combinedFlags & ElementFlags::Variable))
                return -1;
            return int(tupleTargetOf(c, constraint)->fixedLength);
        };
        if (middleLength == 2) {
            if (elementFlags[start] & elementFlags[start + 1] & ElementFlags::Variadic) {
                // The middle of the target is [...T, ...U]: where T ends follows from the arity that is implied for it.
                InferenceInfo* const targetInfo = getInferenceInfoForType(elementTypes[start]);
                if (targetInfo && targetInfo->impliedArity >= 0) {
                    inferFromTypes(
                        c.sliceTupleType(source, startLength,
                                         endLength + sourceArity - targetInfo->impliedArity),
                        elementTypes[start]);
                    inferFromTypes(
                        c.sliceTupleType(source, startLength + targetInfo->impliedArity, endLength),
                        elementTypes[start + 1]);
                }
            } else if ((elementFlags[start] & ElementFlags::Variadic) &&
                       (elementFlags[start + 1] & ElementFlags::Rest)) {
                // [...T, ...rest]
                const int impliedArity = arityOfConstraint(elementTypes[start]);
                if (impliedArity >= 0) {
                    inferFromTypes(c.sliceTupleType(source, startLength,
                                                    sourceArity - (startLength + impliedArity)),
                                   elementTypes[start]);
                    if (Type* const rest = c.getElementTypeOfSliceOfTupleType(
                            source, startLength + impliedArity, endLength))
                        inferFromTypes(rest, elementTypes[start + 1]);
                }
            } else if ((elementFlags[start] & ElementFlags::Rest) &&
                       (elementFlags[start + 1] & ElementFlags::Variadic)) {
                // [...rest, ...T]
                const int impliedArity = arityOfConstraint(elementTypes[start + 1]);
                if (impliedArity >= 0) {
                    const int endIndex = sourceArity - c.getEndElementCount(targetTuple, ElementFlags::Fixed);
                    const int startIndex = endIndex - impliedArity;
                    const auto slice = [&](const auto& list) {
                        using List = std::decay_t<decltype(list)>;
                        const std::size_t to = std::min(list.size(), std::size_t(std::max(endIndex, 0)));
                        const std::size_t from = std::min(to, std::size_t(std::max(startIndex, 0)));
                        return List(list.begin() + std::ptrdiff_t(from), list.begin() + std::ptrdiff_t(to));
                    };
                    const PoolVector<std::uint32_t> trailingFlags = slice(sourceTuple->elementFlags);
                    Type* const trailingSlice =
                        c.createTupleType(slice(sourceTypes), &trailingFlags, /*readonly*/ false,
                                          slice(sourceTuple->labeledElementDeclarations));
                    if (Type* const rest = c.getElementTypeOfSliceOfTupleType(
                            source, startLength, endLength + impliedArity))
                        inferFromTypes(rest, elementTypes[start]);
                    inferFromTypes(trailingSlice, elementTypes[start + 1]);
                }
            }
        } else if (middleLength == 1 && (elementFlags[start] & ElementFlags::Variadic)) {
            // One variadic element: it gets all that is left. When the target ends in optional elements, they could have had some
            // of it, so the inference has a lower priority.
            const bool endsInOptional = (elementFlags[std::size_t(targetArity) - 1] & ElementFlags::Optional) != 0;
            inferWithPriority(c.sliceTupleType(source, startLength, endLength), elementTypes[start],
                              endsInOptional ? InferencePriority::SpeculativeTuple : InferencePriority::None);
        } else if (middleLength == 1 && (elementFlags[start] & ElementFlags::Rest)) {
            // One rest element: it gets the union of what is left.
            if (Type* const restType = c.getElementTypeOfSliceOfTupleType(source, startLength, endLength))
                inferFromTypes(restType, elementTypes[start]);
        }
    }
    // The fixed elements at the end.
    for (int i = 0; i < endLength; ++i)
        inferFromTypes(sourceTypes[std::size_t(sourceArity - i - 1)], elementTypes[std::size_t(targetArity - i - 1)]);
}

void Inferrer::inferFromProperties(Type* source, Type* target)
{
    const SymbolVec properties = c.getPropertiesOfObjectType(target);
    for (Symbol* targetProp : properties)
        if (Symbol* const sourceProp = c.getPropertyOfType(source, targetProp->escapedName))
            inferFromTypes(c.removeMissingType(c.getTypeOfSymbol(sourceProp),
                                               (sourceProp->flags & SymbolFlags::Optional) != 0),
                           c.removeMissingType(c.getTypeOfSymbol(targetProp),
                                               (targetProp->flags & SymbolFlags::Optional) != 0));
}

void Inferrer::inferFromSignatures(Type* source, Type* target, SignatureKind kind)
{
    const SignatureVec sourceSignatures = c.getSignaturesOfType(source, kind);
    if (sourceSignatures.empty())
        return;
    // The signatures are matched from the last one up. When the source has fewer, its first one is matched with all that are
    // left in the target.
    const SignatureVec targetSignatures = c.getSignaturesOfType(target, kind);
    for (std::size_t i = 0; i < targetSignatures.size(); ++i) {
        const std::size_t sum = sourceSignatures.size() + i;
        const std::size_t sourceIndex = sum > targetSignatures.size() ? sum - targetSignatures.size() : 0;
        inferFromSignature(c.getBaseSignature(sourceSignatures[sourceIndex]),
                           c.getErasedSignature(targetSignatures[i]));
    }
}

void Inferrer::inferFromSignature(Signature* source, Signature* target)
{
    if (!(source->flags & SignatureFlags::IsNonInferrable)) {
        const bool saveBivariant = bivariant;
        const Kind kind = target->declaration ? target->declaration->kind : Kind::Unknown;
        // What is inside a bivariant signature stays bivariant.
        bivariant = bivariant || kind == Kind::MethodDeclaration || kind == Kind::MethodSignature ||
                    kind == Kind::Constructor;
        c.applyToParameterTypes(source, target, [this](Type* s, Type* t) {
            inferFromContravariantTypesIfStrictFunctionTypes(s, t);
        });
        bivariant = saveBivariant;
    }
    c.applyToReturnTypes(source, target, [this](Type* s, Type* t) { inferFromTypes(s, t); });
}

void Inferrer::inferFromIndexTypes(Type* source, Type* target)
{
    // Between the index signatures of two mapped types the inference is like one to a homomorphic mapped type.
    const std::int32_t newPriority = source->objectFlags & target->objectFlags & ObjectFlags::Mapped
                                         ? InferencePriority::HomomorphicMappedType
                                         : InferencePriority::None;
    const IndexInfoVec indexInfos = c.getIndexInfosOfType(target);
    if (c.isObjectTypeWithInferableIndex(source)) {
        for (IndexInfo* targetInfo : indexInfos) {
            TypeVec propTypes;
            const SymbolVec properties = c.getPropertiesOfType(source);
            for (Symbol* prop : properties) {
                if (!c.isApplicableIndexType(c.getLiteralTypeFromProperty(
                                                 prop, TypeFlags::StringOrNumberLiteralOrUnique),
                                             targetInfo->keyType))
                    continue;
                Type* const propType = c.getTypeOfSymbol(prop);
                propTypes.push_back(prop->flags & SymbolFlags::Optional
                                        ? c.removeMissingOrUndefinedType(propType)
                                        : propType);
            }
            const IndexInfoVec sourceInfos = c.getIndexInfosOfType(source);
            for (IndexInfo* info : sourceInfos)
                if (c.isApplicableIndexType(info->keyType, targetInfo->keyType))
                    propTypes.push_back(info->type);
            if (!propTypes.empty())
                inferWithPriority(c.getUnionType(propTypes), targetInfo->type, newPriority);
        }
    }
    for (IndexInfo* targetInfo : indexInfos)
        if (IndexInfo* const sourceInfo = c.getApplicableIndexInfo(source, targetInfo->keyType))
            inferWithPriority(sourceInfo->type, targetInfo->type, newPriority);
}

}  // namespace

// ------------------------------------------------------------------ contexts ---

InferenceContext* Checker::createInferenceContext(const TypeVec& typeParameters,
                                                  Signature* signature, std::uint32_t flags,
                                                  TypeComparer compareTypes)
{
    PoolVector<InferenceInfo*> inferences;
    inferences.reserve(typeParameters.size());
    for (Type* typeParameter : typeParameters)
        inferences.push_back(createInferenceInfo(typeParameter));
    return createInferenceContextWorker(std::move(inferences), signature, flags, std::move(compareTypes));
}

InferenceContext* Checker::createInferenceContextWorker(PoolVector<InferenceInfo*> inferences,
                                                        Signature* signature, std::uint32_t flags,
                                                        TypeComparer compareTypes)
{
    auto* const context = arena.make<InferenceContext>();
    context->inferences = std::move(inferences);
    context->signature = signature;
    context->flags = flags;
    if (compareTypes)
        context->compareTypes = std::move(compareTypes);
    else
        context->compareTypes = [this](Type* a, Type* b, bool) { return compareTypesAssignable(a, b); };
    context->mapper = makeFixingMapperForContext(context);
    context->nonFixingMapper = makeNonFixingMapperForContext(context);
    return context;
}

InferenceContext* Checker::cloneInferenceContext(InferenceContext* context, std::uint32_t extraFlags)
{
    if (!context)
        return nullptr;
    PoolVector<InferenceInfo*> inferences;
    for (InferenceInfo* inference : context->inferences)
        inferences.push_back(cloneInferenceInfo(inference));
    return createInferenceContextWorker(std::move(inferences), context->signature,
                                        context->flags | extraFlags, context->compareTypes);
}

InferenceContext* Checker::cloneInferredPartOfContext(InferenceContext* context)
{
    PoolVector<InferenceInfo*> inferences;
    for (InferenceInfo* inference : context->inferences)
        if (hasInferenceCandidates(inference))
            inferences.push_back(cloneInferenceInfo(inference));
    return inferences.empty()
               ? nullptr
               : createInferenceContextWorker(std::move(inferences), context->signature,
                                              context->flags, context->compareTypes);
}

/// Gives the inferred type of a type parameter, and from then on it stays.
TypeMapper* Checker::makeFixingMapperForContext(InferenceContext* context)
{
    TypeVec sources;
    PoolVector<PoolFunction<Type*()>> targets;
    for (std::size_t i = 0; i < context->inferences.size(); ++i) {
        sources.push_back(context->inferences[i]->typeParameter);
        targets.push_back([this, context, i]() {
            // (Taken now: a generic function as an argument may have put another one in its place.)
            InferenceInfo* const inference = context->inferences[i];
            if (!inference->isFixed) {
                // Before the type is fixed, infer from the places inside the argument that were noted.
                inferFromIntraExpressionSites(context);
                clearCachedInferences(context->inferences);
                inference->isFixed = true;
            }
            return getInferredType(context, i);
        });
    }
    return makeDeferredTypeMapper(sources, std::move(targets));
}

TypeMapper* Checker::makeNonFixingMapperForContext(InferenceContext* context)
{
    TypeVec sources;
    PoolVector<PoolFunction<Type*()>> targets;
    for (std::size_t i = 0; i < context->inferences.size(); ++i) {
        sources.push_back(context->inferences[i]->typeParameter);
        targets.push_back([this, context, i]() { return getInferredType(context, i); });
    }
    return makeDeferredTypeMapper(sources, std::move(targets));
}

InferenceInfo* Checker::createInferenceInfo(Type* typeParameter)
{
    auto* const info = arena.make<InferenceInfo>();
    info->typeParameter = typeParameter;
    return info;
}

InferenceInfo* Checker::cloneInferenceInfo(InferenceInfo* inference)
{
    auto* const info = arena.make<InferenceInfo>(*inference);
    if (inference->candidates)
        info->candidates = arena.make<TypeVec>(*inference->candidates);
    if (inference->contraCandidates)
        info->contraCandidates = arena.make<TypeVec>(*inference->contraCandidates);
    return info;
}

bool Checker::hasInferenceCandidates(const InferenceInfo* info)
{
    return info->candidates || info->contraCandidates;
}

bool Checker::hasInferenceCandidatesOrDefault(const InferenceInfo* info)
{
    return info->candidates || info->contraCandidates || hasTypeParameterDefault(info->typeParameter);
}

void Checker::clearCachedInferences(const PoolVector<InferenceInfo*>& inferences)
{
    for (InferenceInfo* inference : inferences)
        if (!inference->isFixed)
            inference->inferredType = nullptr;
}

void Checker::addIntraExpressionInferenceSite(InferenceContext* context, Node* node, Type* type)
{
    context->intraExpressionInferenceSites.push_back({node, type});
}

/// Infers from the members of an object or array literal whose types are known already, before a function further on in the
/// same literal needs what they say:
///     callIt({ produce: (n) => n, consume: x => x.toFixed() });
void Checker::inferFromIntraExpressionSites(InferenceContext* context)
{
    if (context->intraExpressionInferenceSites.empty())
        return;
    const PoolVector<IntraExpressionInferenceSite> sites = context->intraExpressionInferenceSites;
    for (const IntraExpressionInferenceSite& site : sites) {
        Type* const contextualType =
            site.node->kind == Kind::MethodDeclaration
                ? getContextualTypeForObjectLiteralMethod(site.node, ContextFlags::NoConstraints)
                : getContextualType(site.node, ContextFlags::NoConstraints);
        if (contextualType)
            inferTypes(context->inferences, site.type, contextualType);
    }
    context->intraExpressionInferenceSites.clear();
}

// ------------------------------------------------------------------ infer ---

void Checker::inferTypes(const PoolVector<InferenceInfo*>& inferences, Type* originalSource,
                         Type* originalTarget, std::int32_t priority, bool contravariant)
{
    Inferrer(*this, inferences, originalTarget, priority, contravariant).inferFromTypes(originalSource, originalTarget);
}

void Checker::applyToParameterTypes(Signature* source, Signature* target, FunctionRef<void(Type*, Type*)> callback)
{
    const int sourceCount = getParameterCount(source);
    const int targetCount = getParameterCount(target);
    Type* const sourceRestType = getEffectiveRestType(source);
    Type* const targetRestType = getEffectiveRestType(target);
    const int targetNonRestCount = targetRestType ? targetCount - 1 : targetCount;
    const int paramCount = sourceRestType ? targetNonRestCount : std::min(sourceCount, targetNonRestCount);
    if (Type* const sourceThisType = getThisTypeOfSignature(source))
        if (Type* const targetThisType = getThisTypeOfSignature(target))
            callback(sourceThisType, targetThisType);
    for (int i = 0; i < paramCount; ++i)
        callback(getTypeAtPosition(source, i), getTypeAtPosition(target, i));
    if (targetRestType) {
        const bool readonly = isConstTypeVariable(targetRestType) &&
                              !someType(targetRestType, [this](Type* t) { return isMutableArrayLikeType(*this, t); });
        callback(getRestTypeAtPosition(source, paramCount, readonly), targetRestType);
    }
}

void Checker::applyToReturnTypes(Signature* source, Signature* target, FunctionRef<void(Type*, Type*)> callback)
{
    if (TypePredicate* const targetTypePredicate = getTypePredicateOfSignature(target)) {
        TypePredicate* const sourceTypePredicate = getTypePredicateOfSignature(source);
        if (sourceTypePredicate &&
            typePredicateKindsMatch(sourceTypePredicate, targetTypePredicate) &&
            sourceTypePredicate->type && targetTypePredicate->type) {
            callback(sourceTypePredicate->type, targetTypePredicate->type);
            return;
        }
    }
    Type* const targetReturnType = getReturnTypeOfSignature(target);
    if (couldContainTypeVariables(targetReturnType))
        callback(getReturnTypeOfSignature(source), targetReturnType);
}

bool Checker::typesDefinitelyUnrelated(Type* source, Type* target)
{
    if (isTupleType(source) && isTupleType(target)) {
        const TupleType* const s = tupleTargetOf(*this, source);
        const TupleType* const t = tupleTargetOf(*this, target);
        return (!(t->combinedFlags & ElementFlags::Variadic) && t->minLength > s->minLength) ||
               (!(t->combinedFlags & ElementFlags::Variable) &&
                ((s->combinedFlags & ElementFlags::Variable) || t->fixedLength < s->fixedLength));
    }
    return hasUnmatchedProperty(source, target, /*matchDiscriminantProperties*/ true) &&
           hasUnmatchedProperty(target, source, /*matchDiscriminantProperties*/ false);
}

bool Checker::isTypeParameterAtTopLevel(Type* type, Type* tp, int depth)
{
    if (type == tp)
        return true;
    if (type->flags & TypeFlags::UnionOrIntersection) {
        for (Type* t : typesOf(type))
            if (isTypeParameterAtTopLevel(t, tp, depth))
                return true;
        return false;
    }
    if (depth < 3 && (type->flags & TypeFlags::Conditional)) {
        auto* const conditional = static_cast<ConditionalType*>(type);
        return isTypeParameterAtTopLevel(getTrueTypeFromConditionalType(conditional), tp, depth + 1) ||
               isTypeParameterAtTopLevel(getFalseTypeFromConditionalType(conditional), tp, depth + 1);
    }
    return false;
}

bool Checker::isTypeParameterAtTopLevelInReturnType(Signature* signature, Type* typeParameter)
{
    if (TypePredicate* const typePredicate = getTypePredicateOfSignature(signature))
        return typePredicate->type && isTypeParameterAtTopLevel(typePredicate->type, typeParameter);
    return isTypeParameterAtTopLevel(getReturnTypeOfSignature(signature), typeParameter);
}

// ------------------------------------------------------------------ the result ---

Type* Checker::getTypeFromInference(InferenceInfo* inference)
{
    return inference->candidates         ? getUnionType(*inference->candidates, UnionReduction::Subtype)
           : inference->contraCandidates ? getIntersectionType(*inference->contraCandidates)
                                         : nullptr;
}

bool Checker::hasPrimitiveConstraint(Type* typeParameter)
{
    Type* const constraint = getConstraintOfTypeParameter(typeParameter);
    if (!constraint)
        return false;
    Type* const t =
        constraint->flags & TypeFlags::Conditional
            ? getDefaultConstraintOfConditionalType(static_cast<ConditionalType*>(constraint))
            : constraint;
    return maybeTypeOfKind(t, TypeFlags::Primitive | TypeFlags::Index | TypeFlags::TemplateLiteral |
                                  TypeFlags::StringMapping);
}

Type* Checker::getContravariantInference(InferenceInfo* inference)
{
    return inference->priority & InferencePriority::PriorityImpliesCombination
               ? getIntersectionType(*inference->contraCandidates)
               : getCommonSubtype(*inference->contraCandidates);
}

Type* Checker::getCovariantInference(InferenceInfo* inference, Signature* signature)
{
    // The object and array literals among the candidates become one union, in which each has the properties of all.
    TypeVec candidates = *inference->candidates;
    if (candidates.size() > 1) {
        TypeVec literals, others;
        for (Type* t : candidates)
            (isObjectOrArrayLiteralType(t) ? literals : others).push_back(t);
        if (!literals.empty()) {
            others.push_back(getUnionType(literals, UnionReduction::Subtype));
            candidates = std::move(others);
        }
    }
    // Literal types are widened when the type parameter has no constraint with primitive types in it, all its candidates come
    // from its top level, and it is fixed already or is not at the top level of the return type.
    const bool primitiveConstraint = hasPrimitiveConstraint(inference->typeParameter) ||
                                     isConstTypeVariable(inference->typeParameter);
    const bool widenLiteralTypes = !primitiveConstraint && inference->topLevel &&
                                   (inference->isFixed || !isTypeParameterAtTopLevelInReturnType(
                                                              signature, inference->typeParameter));
    if (primitiveConstraint || widenLiteralTypes)
        for (Type*& t : candidates)
            t = primitiveConstraint ? getRegularTypeOfLiteralType(t) : getWidenedLiteralType(t);
    // Some positions imply that the candidates belong together.
    Type* const unwidenedType = inference->priority & InferencePriority::PriorityImpliesCombination
                                    ? getUnionType(candidates, UnionReduction::Subtype)
                                    : getCommonSupertype(candidates);
    return getWidenedType(unwidenedType);
}

Type* Checker::getInferredType(InferenceContext* context, std::size_t index)
{
    InferenceInfo* const inference = context->inferences[index];
    if (inference->inferredType)
        return inference->inferredType;
    Type* inferredType = nullptr;
    Type* fallbackType = nullptr;
    if (context->signature) {
        Type* const covariantType =
            inference->candidates ? getCovariantInference(inference, context->signature) : nullptr;
        Type* const contravariantType = inference->contraCandidates ? getContravariantInference(inference) : nullptr;
        if (covariantType || contravariantType) {
            // With both, the covariant one is better when it is not never or any, fits one of the contravariant candidates, and
            // no other type parameter that has this one as its constraint has candidates that do not fit it.
            const auto preferCovariantType = [&]() {
                if (!covariantType)
                    return false;
                if (!contravariantType)
                    return true;
                if (covariantType->flags & (TypeFlags::Never | TypeFlags::Any))
                    return false;
                const TypeVec contraCandidates = *inference->contraCandidates;
                if (std::none_of(contraCandidates.begin(), contraCandidates.end(),
                                 [&](Type* t) { return isTypeAssignableTo(covariantType, t); }))
                    return false;
                for (InferenceInfo* other : context->inferences) {
                    if (other != inference && getConstraintOfTypeParameter(other->typeParameter) !=
                                                  inference->typeParameter)
                        continue;
                    if (!other->candidates)
                        continue;
                    const TypeVec otherCandidates = *other->candidates;
                    for (Type* t : otherCandidates)
                        if (!isTypeAssignableTo(t, covariantType))
                            return false;
                }
                return true;
            }();
            inferredType = preferCovariantType ? covariantType : contravariantType;
            fallbackType = preferCovariantType ? contravariantType : covariantType;
        } else if (context->flags & InferenceFlags::NoDefault) {
            // The mark for "nothing was inferred".
            inferredType = silentNeverType;
        } else if (Type* const defaultType = getDefaultFromTypeParameter(inference->typeParameter)) {
            // In a default, a type parameter that comes later stands for unknown.
            inferredType = instantiateType(
                defaultType, mergeTypeMappers(createBackreferenceMapper(context, index),
                                              context->nonFixingMapper));
        }
    } else {
        inferredType = getTypeFromInference(inference);
    }
    inference->inferredType = inferredType                                  ? inferredType
                              : context->flags & InferenceFlags::AnyDefault ? anyType
                                                                            : unknownType;
    if (Type* const constraint = getConstraintOfTypeParameter(inference->typeParameter)) {
        Type* const instantiatedConstraint = instantiateType(constraint, context->nonFixingMapper);
        const auto fits = [&](Type* t) {
            return context->compareTypes(t, getTypeWithThisArgument(instantiatedConstraint, t),
                                         false) != Ternary::False;
        };
        const bool onlyFromReturnType = inference->hasPriority && inference->priority == InferencePriority::ReturnType;
        if (!inferredType || ((!(context->flags & InferenceFlags::NoConstraintChecks) || onlyFromReturnType) && !fits(inferredType))) {
            // An inference from the return type alone is only a guess: drop the members that do not fit the constraint.
            Type* const filteredByConstraint = inferredType && onlyFromReturnType ? filterType(inferredType, fits) : neverType;
            inference->inferredType = !(filteredByConstraint->flags & TypeFlags::Never) ? filteredByConstraint
                                      : fallbackType && fits(fallbackType)              ? fallbackType
                                                                                        : instantiatedConstraint;
        }
    }
    clearActiveMapperCaches();
    return inference->inferredType;
}

TypeVec Checker::getInferredTypes(InferenceContext* context)
{
    TypeVec result;
    result.reserve(context->inferences.size());
    for (std::size_t i = 0; i < context->inferences.size(); ++i)
        result.push_back(getInferredType(context, i));
    return result;
}

// ------------------------------------------------------------------ reverse mapped types ---

Type* Checker::inferTypeForHomomorphicMappedType(Type* source, MappedType* target, IndexType* constraint)
{
    const ReverseMappedKey key{source->id, target->id, constraint->id};
    const auto known = reverseHomomorphicMappedCache.find(key);
    if (known != reverseHomomorphicMappedCache.end())
        return known->second;
    Type* const type = createReverseMappedType(source, target, constraint);
    reverseHomomorphicMappedCache[key] = type;
    return type;
}

/// True for a type that has at least one part that is known: { a: 123, b: x => true } has "a".
bool Checker::isPartiallyInferableType(Type* type)
{
    if (!(type->objectFlags & ObjectFlags::NonInferrableType))
        return true;
    if (isObjectLiteralType(type)) {
        const SymbolVec properties = getPropertiesOfType(type);
        for (Symbol* prop : properties)
            if (isPartiallyInferableType(getTypeOfSymbol(prop)))
                return true;
    }
    if (isTupleType(type))
        for (Type* t : getElementTypes(*this, type))
            if (isPartiallyInferableType(t))
                return true;
    return false;
}

/// The type T for which { [P in keyof T]: X } is "source".
Type* Checker::createReverseMappedType(Type* source, MappedType* target, IndexType* constraint)
{
    // It needs a string index signature, or properties of which one at least is known.
    if (!getIndexInfoOfType(source, stringType) &&
        (getPropertiesOfType(source).empty() || !isPartiallyInferableType(source)))
        return nullptr;
    // For arrays and tuples each element is mapped back.
    if (isArrayType(source)) {
        Type* const elementType = inferReverseMappedType(getTypeArguments(source)[0], target, constraint);
        return elementType ? createArrayType(elementType, isReadonlyArrayType(source)) : nullptr;
    }
    if (isTupleType(source)) {
        TypeVec elementTypes;
        for (Type* t : getElementTypes(*this, source)) {
            Type* const elementType = inferReverseMappedType(t, target, constraint);
            if (!elementType)
                return nullptr;
            elementTypes.push_back(elementType);
        }
        const TupleType* const tuple = tupleTargetOf(*this, source);
        PoolVector<std::uint32_t> elementFlags = tuple->elementFlags;
        if (getMappedTypeModifiers(target) & MappedTypeModifiers::IncludeOptional)
            for (std::uint32_t& f : elementFlags)
                if (f & ElementFlags::Optional)
                    f = ElementFlags::Required;
        return createTupleType(elementTypes, &elementFlags, tuple->readonly, tuple->labeledElementDeclarations);
    }
    // For other objects the properties are mapped back when they are asked for.
    auto* const reversed = arena.make<ReverseMappedType>();
    createTypeWithId(reversed, TypeFlags::Object);
    reversed->objectFlags = ObjectFlags::ReverseMapped | ObjectFlags::Anonymous;
    reversed->source = source;
    reversed->mappedType = target;
    reversed->constraintType = constraint;
    return reversed;
}

Type* Checker::inferReverseMappedTypeWorker(Type* source, MappedType* target, IndexType* constraint)
{
    Type* const typeParameter = getIndexedAccessType(constraint->type, getTypeParameterFromMappedType(target));
    Type* const templateType = getTemplateTypeFromMappedType(target);
    InferenceInfo* const inference = createInferenceInfo(typeParameter);
    inferTypes({inference}, source, templateType);
    Type* const type = getTypeFromInference(inference);
    return getWidenedType(type ? type : unknownType);
}

Type* Checker::inferReverseMappedType(Type* source, MappedType* target, IndexType* constraint)
{
    const ReverseMappedKey key{source->id, target->id, constraint->id};
    const auto known = reverseMappedCache.find(key);
    if (known != reverseMappedCache.end())
        return known->second ? known->second : unknownType;
    reverseMappedSourceStack.push_back(source);
    reverseMappedTargetStack.push_back(target);
    const unsigned saveExpandingFlags = reverseExpandingFlags;
    if (isDeeplyNestedType(source, reverseMappedSourceStack, int(reverseMappedSourceStack.size()), 2))
        reverseExpandingFlags |= Inferrer::ExpandingSource;
    if (isDeeplyNestedType(target, reverseMappedTargetStack, int(reverseMappedTargetStack.size()), 2))
        reverseExpandingFlags |= Inferrer::ExpandingTarget;
    Type* const type = reverseExpandingFlags != Inferrer::ExpandingBoth
                           ? inferReverseMappedTypeWorker(source, target, constraint)
                           : nullptr;
    reverseMappedSourceStack.pop_back();
    reverseMappedTargetStack.pop_back();
    reverseExpandingFlags = saveExpandingFlags;
    reverseMappedCache[key] = type;
    return type;
}

Type* Checker::getTypeOfReverseMappedSymbol(Symbol* symbol)
{
    SymbolLinks& links = getSymbolLinks(symbol);
    if (!links.type) {
        Type* const type =
            inferReverseMappedType(links.extra().propertyType, static_cast<MappedType*>(links.property.read().mappedType),
                                   static_cast<IndexType*>(links.extra().constraintType));
        links.type = type ? type : unknownType;
    }
    return links.type;
}

/// The part of a constraint "keyof T & Keys" that limits the names, or null.
Type* Checker::getLimitedConstraint(ReverseMappedType* type)
{
    Type* const constraint = getConstraintTypeFromMappedType(static_cast<MappedType*>(type->mappedType));
    if (!(constraint->flags & TypeFlags::UnionOrIntersection))
        return nullptr;
    Type* const origin = constraint->flags & TypeFlags::Union
                             ? static_cast<UnionType*>(constraint)->origin
                             : constraint;
    if (!origin || !(origin->flags & TypeFlags::Intersection))
        return nullptr;
    TypeVec types;
    for (Type* t : typesOf(origin))
        if (t != type->constraintType)
            types.push_back(t);
    Type* const limitedConstraint = getIntersectionType(types);
    return limitedConstraint != neverType ? limitedConstraint : nullptr;
}

ResolvedMembers* Checker::resolveReverseMappedTypeMembers(ReverseMappedType* type)
{
    auto* const mappedType = static_cast<MappedType*>(type->mappedType);
    auto* const constraintType = static_cast<IndexType*>(type->constraintType);
    IndexInfo* const indexInfo = getIndexInfoOfType(type->source, stringType);
    const std::uint32_t modifiers = getMappedTypeModifiers(mappedType);
    const bool keepReadonly = !(modifiers & MappedTypeModifiers::IncludeReadonly);
    const std::uint32_t optionalMask =
        modifiers & MappedTypeModifiers::IncludeOptional ? 0 : std::uint32_t(SymbolFlags::Optional);
    IndexInfoVec indexInfos;
    if (indexInfo) {
        Type* const valueType = inferReverseMappedType(indexInfo->type, mappedType, constraintType);
        indexInfos.push_back(createIndexInfo(stringType, valueType ? valueType : unknownType,
                                             keepReadonly && indexInfo->isReadonly));
    }
    // The reverse of { [K in keyof T[K_1]]: T[K_1] } is that of { [K in keyof T]: T }: to say it so gives fewer different types.
    Type* propertyMappedType = mappedType;
    Type* propertyConstraintType = constraintType;
    if (constraintType->type->flags & TypeFlags::IndexedAccess) {
        auto* const access = static_cast<IndexedAccessType*>(constraintType->type);
        if ((access->objectType->flags & TypeFlags::TypeParameter) &&
            (access->indexType->flags & TypeFlags::TypeParameter)) {
            // T[P] becomes [T][0], which is T.
            const TypeVec targets{getNumberLiteralType(0), createTupleType({access->objectType})};
            propertyMappedType = instantiateType(
                mappedType, createTypeMapper({access->indexType, access->objectType}, &targets));
            propertyConstraintType = getIndexType(access->objectType);
        }
    }
    SymbolTable* const members = createSymbolTable();
    Type* const limitedConstraint = getLimitedConstraint(type);
    const SymbolVec properties = getPropertiesOfType(type->source);
    for (Symbol* prop : properties) {
        // "keyof" gives no private or protected property.
        if (getDeclarationModifierFlagsFromSymbol(prop) & (ModifierFlags::Private | ModifierFlags::Protected))
            continue;
        // A property the constraint does not let through would not come out of the mapped type either.
        if (limitedConstraint &&
            !isTypeAssignableTo(
                getLiteralTypeFromProperty(prop, TypeFlags::StringOrNumberLiteralOrUnique),
                limitedConstraint))
            continue;
        const std::uint32_t checkFlags =
            CheckFlags::ReverseMapped |
            (keepReadonly && isReadonlySymbol(prop) ? std::uint32_t(CheckFlags::Readonly) : 0u);
        Symbol* const inferredProp = createSymbol(
            SymbolFlags::Property | (prop->flags & optionalMask), prop->escapedName, checkFlags);
        inferredProp->declarations = prop->declarations;
        Type* const nameType = getSymbolLinks(prop).property.read().nameType;
        Type* const propertyType = getTypeOfSymbol(prop);
        SymbolLinks& links = getSymbolLinks(inferredProp);
        links.setNameType(nameType);
        links.writeExtra().propertyType = propertyType;
        links.property.write().mappedType = propertyMappedType;
        links.writeExtra().constraintType = propertyConstraintType;
        members->set(prop->escapedName, inferredProp);
    }
    setStructuredTypeMembers(type, members, {}, {}, std::move(indexInfos));
    return type->resolved;
}

// ------------------------------------------------------------------ template literal types ---

/// For `${A}-${B}` and "x-y": "x" and "y". Null when the source does not have the form.
TypeVec* Checker::inferTypesFromTemplateLiteralType(Type* source, TemplateLiteralType* target, const TypeComparer& compare)
{
    if (source->flags & TypeFlags::StringLiteral)
        return inferFromLiteralPartsToTemplateLiteral({static_cast<LiteralType*>(source)->stringValue}, {}, target);
    if (!(source->flags & TypeFlags::TemplateLiteral))
        return nullptr;
    auto* const literal = static_cast<TemplateLiteralType*>(source);
    if (literal->texts != target->texts)
        return inferFromLiteralPartsToTemplateLiteral(literal->texts, literal->types, target);
    auto* const result = arena.make<TypeVec>();
    for (std::size_t i = 0; i < literal->types.size(); ++i) {
        Type* const s = literal->types[i];
        Type* const from = getBaseConstraintOrType(s);
        Type* const to = getBaseConstraintOrType(target->types[i]);
        const bool fits = compare ? compare(from, to, false) != Ternary::False : isTypeAssignableTo(from, to);
        const bool isText = (s->flags & (TypeFlags::Any | TypeFlags::StringLike)) != 0;
        result->push_back(fits || isText ? s : getTemplateLiteralType({intern(""), intern("")}, {s}));
    }
    return result;
}

/// Finds the texts of the target in the source, from the left, each at the first place where it is. What is between them is
/// what the placeholders stand for. The source is texts with types between them.
TypeVec* Checker::inferFromLiteralPartsToTemplateLiteral(const PoolVector<Atom>& sourceTexts,
                                                         const TypeVec& sourceTypes,
                                                         TemplateLiteralType* target)
{
    const std::size_t lastSourceIndex = sourceTexts.size() - 1;
    const std::string_view sourceStartText = str(sourceTexts[0]);
    const std::string_view sourceEndText = str(sourceTexts[lastSourceIndex]);
    const PoolVector<Atom>& targetTexts = target->texts;
    const std::size_t lastTargetIndex = targetTexts.size() - 1;
    const std::string_view targetStartText = str(targetTexts[0]);
    const std::string_view targetEndText = str(targetTexts[lastTargetIndex]);
    const auto endsWith = [](std::string_view text, std::string_view end) {
        return text.size() >= end.size() && text.substr(text.size() - end.size()) == end;
    };
    if ((lastSourceIndex == 0 && sourceStartText.size() < targetStartText.size() + targetEndText.size()) ||
        sourceStartText.substr(0, targetStartText.size()) != targetStartText || !endsWith(sourceEndText, targetEndText))
        return nullptr;
    const std::string_view remainingEndText = sourceEndText.substr(0, sourceEndText.size() - targetEndText.size());
    const auto getSourceText = [&](std::size_t index) {
        return index < lastSourceIndex ? str(sourceTexts[index]) : remainingEndText;
    };
    auto* const matches = arena.make<TypeVec>();
    std::size_t seg = 0;
    std::size_t pos = targetStartText.size();
    const auto addMatch = [&](std::size_t s, std::size_t p) {
        if (s == seg) {
            matches->push_back(getStringLiteralType(getSourceText(s).substr(pos, p - pos)));
        } else {
            PoolVector<Atom> texts{intern(str(sourceTexts[seg]).substr(pos))};
            texts.insert(texts.end(), sourceTexts.begin() + std::ptrdiff_t(seg + 1),
                         sourceTexts.begin() + std::ptrdiff_t(s));
            texts.push_back(intern(getSourceText(s).substr(0, p)));
            matches->push_back(
                getTemplateLiteralType(texts, TypeVec(sourceTypes.begin() + std::ptrdiff_t(seg),
                                                      sourceTypes.begin() + std::ptrdiff_t(s))));
        }
        seg = s;
        pos = p;
    };
    for (std::size_t i = 1; i < lastTargetIndex; ++i) {
        const std::string_view delim = str(targetTexts[i]);
        if (!delim.empty()) {
            std::size_t s = seg;
            std::size_t p = pos;
            while (true) {
                p = getSourceText(s).find(delim, p);
                if (p != std::string_view::npos)
                    break;
                if (++s == sourceTexts.size())
                    return nullptr;
                p = 0;
            }
            addMatch(s, p);
            pos += delim.size();
        } else if (pos < getSourceText(seg).size()) {
            // Two placeholders with nothing between them: the first one gets one character.
            const std::string_view text = getSourceText(seg);
            std::size_t next = pos + 1;
            while (next < text.size() && (static_cast<unsigned char>(text[next]) & 0xC0) == 0x80)
                ++next;
            addMatch(seg, next);
        } else if (seg < lastSourceIndex) {
            addMatch(seg + 1, 0);
        } else {
            return nullptr;
        }
    }
    addMatch(lastSourceIndex, getSourceText(lastSourceIndex).size());
    return matches;
}

bool Checker::isTypeMatchedByTemplateLiteralType(Type* source, TemplateLiteralType* target, const TypeComparer& compare)
{
    if (source->flags & TypeFlags::StringLiteral) {
        // Most texts differ at the start or the end already: that needs no lists. (The DOM has unions of hundreds of both.)
        const std::string_view text = str(static_cast<LiteralType*>(source)->stringValue);
        const std::string_view start = str(target->texts.front()), end = str(target->texts.back());
        if (text.size() < start.size() + end.size() || text.substr(0, start.size()) != start || text.substr(text.size() - end.size()) != end)
            return false;
    }
    const TypeVec* const inferences = inferTypesFromTemplateLiteralType(source, target, compare);
    if (!inferences)
        return false;
    for (std::size_t i = 0; i < inferences->size(); ++i)
        if (!isValidTypeForTemplateLiteralPlaceholder((*inferences)[i], target->types[i], compare))
            return false;
    return true;
}

bool Checker::isValidTypeForTemplateLiteralPlaceholder(Type* source, Type* target, const TypeComparer& compare)
{
    if (target->flags & TypeFlags::Intersection) {
        for (Type* t : typesOf(target))
            if (t != emptyTypeLiteralType && !isValidTypeForTemplateLiteralPlaceholder(source, t, compare))
                return false;
        return true;
    }
    if ((target->flags & TypeFlags::String) || (compare ? compare(source, target, false) != Ternary::False : isTypeAssignableTo(source, target)))
        return true;
    if (source->flags & TypeFlags::StringLiteral) {
        const std::string_view value = str(static_cast<LiteralType*>(source)->stringValue);
        if (target->flags & TypeFlags::BooleanLiteral)
            return value == (static_cast<LiteralType*>(target)->booleanValue ? "true" : "false");
        return ((target->flags & TypeFlags::Number) &&
                isValidNumberString(value, /*roundTripOnly*/ false)) ||
               ((target->flags & TypeFlags::BigInt) &&
                isValidBigIntString(value, /*roundTripOnly*/ false)) ||
               ((target->flags & TypeFlags::Undefined) && value == "undefined") ||
               ((target->flags & TypeFlags::Null) && value == "null") ||
               ((target->flags & TypeFlags::StringMapping) &&
                isMemberOfStringMapping(source, target)) ||
               ((target->flags & TypeFlags::TemplateLiteral) &&
                isTypeMatchedByTemplateLiteralType(source, static_cast<TemplateLiteralType*>(target), compare));
    }
    if (source->flags & TypeFlags::TemplateLiteral) {
        auto* const from = static_cast<TemplateLiteralType*>(source);
        return from->texts.size() == 2 && str(from->texts[0]).empty() &&
               str(from->texts[1]).empty() && isTypeAssignableTo(from->types[0], target);
    }
    return false;
}

bool Checker::isValidNumberString(std::string_view s, bool roundTripOnly)
{
    if (s.empty())
        return false;
    const double n = stringToNumber(s);
    return std::isfinite(n) && (!roundTripOnly || numberToString(n) == s);
}

/// True for the digits of a bigint literal without its "n", with an optional "-" in front of them.
bool Checker::isValidBigIntString(std::string_view s, bool roundTripOnly)
{
    if (s.empty())
        return false;
    const bool negative = s[0] == '-';
    const std::string_view digits = s.substr(negative ? 1 : 0);
    if (digits.empty())
        return false;
    int base = 10;
    std::size_t first = 0;
    if (digits.size() > 1 && digits[0] == '0') {
        switch (digits[1]) {
            case 'x':
            case 'X': base = 16; break;
            case 'b':
            case 'B': base = 2; break;
            case 'o':
            case 'O': base = 8; break;
            default: return false;  // no zeros in front
        }
        first = 2;
    }
    if (first == digits.size())
        return false;
    for (std::size_t i = first; i < digits.size(); ++i) {
        const char ch = digits[i];
        const int value = ch >= '0' && ch <= '9'   ? ch - '0'
                          : ch >= 'a' && ch <= 'f' ? ch - 'a' + 10
                          : ch >= 'A' && ch <= 'F' ? ch - 'A' + 10
                                                   : 99;
        if (value >= base)
            return false;
    }
    // "-0" is written "0".
    return !roundTripOnly || (base == 10 && s.size() == digits.size() + (negative ? 1 : 0) &&
                              !(negative && digits == "0"));
}

bool Checker::isMemberOfStringMapping(Type* source, Type* target)
{
    if (target->flags & TypeFlags::Any)
        return true;
    if (target->flags & (TypeFlags::String | TypeFlags::TemplateLiteral))
        return isTypeAssignableTo(source, target);
    if (!(target->flags & TypeFlags::StringMapping))
        return false;
    // The source is a member when the mappings do not change it, and it fits the type inside them.
    SymbolVec mappingStack;
    while (target->flags & TypeFlags::StringMapping) {
        mappingStack.push_back(target->symbol);
        target = static_cast<StringMappingType*>(target)->type;
    }
    Type* mappedSource = source;
    for (auto it = mappingStack.rbegin(); it != mappingStack.rend(); ++it)
        mappedSource = getStringMappingType(*it, mappedSource);
    return mappedSource == source && isMemberOfStringMapping(source, target);
}

// ------------------------------------------------------------------ the parameters of signatures ---

Type* Checker::getTypeOfParameter(Symbol* symbol)
{
    const Node* const declaration = symbol->valueDeclaration;
    return addOptionality(getTypeOfSymbol(symbol), /*isProperty*/ false,
                          /*isOptional*/ declaration &&
                              (hasInitializer(declaration) || isOptionalDeclaration(declaration)));
}

int Checker::getParameterCount(Signature* signature)
{
    const int length = int(signature->parameters.size());
    if (signatureHasRestParameter(signature)) {
        Type* const restType = getTypeOfSymbol(signature->parameters.back());
        if (isTupleType(restType)) {
            const TupleType* const tuple = tupleTargetOf(*this, restType);
            return length + int(tuple->fixedLength) - (tuple->combinedFlags & ElementFlags::Variable ? 0 : 1);
        }
    }
    return length;
}

int Checker::getMinArgumentCount(Signature* signature, unsigned flags)
{
    const bool strongArityForUntypedJS = (flags & 1) != 0;
    const bool voidIsNonOptional = (flags & 2) != 0;
    if (!voidIsNonOptional && signature->resolvedMinArgumentCount >= 0)
        return signature->resolvedMinArgumentCount;
    int minArgumentCount = -1;
    if (signatureHasRestParameter(signature)) {
        Type* const restType = getTypeOfSymbol(signature->parameters.back());
        if (isTupleType(restType)) {
            const TupleType* const tuple = tupleTargetOf(*this, restType);
            const auto firstOptional = std::find_if(tuple->elementFlags.begin(), tuple->elementFlags.end(),
                                                    [](std::uint32_t f) { return !(f & ElementFlags::Required); });
            const int requiredCount = firstOptional == tuple->elementFlags.end()
                                          ? int(tuple->fixedLength)
                                          : int(firstOptional - tuple->elementFlags.begin());
            if (requiredCount > 0)
                minArgumentCount = int(signature->parameters.size()) - 1 + requiredCount;
        }
    }
    if (minArgumentCount < 0) {
        // The arguments of a JavaScript function without types may be left out, but not of one whose context has a type for it.
        if (!strongArityForUntypedJS && (signature->flags & SignatureFlags::IsUntypedSignatureInJSFile) &&
            !(isFunctionExpressionOrArrowFunction(signature->declaration) && getContextualType(signature->declaration, ContextFlags::None)))
            return 0;
        minArgumentCount = signature->minArgumentCount;
    }
    if (voidIsNonOptional)
        return minArgumentCount;
    // An argument of the type void may be left out.
    for (int i = minArgumentCount - 1; i >= 0; --i) {
        if (!someType(getTypeAtPosition(signature, i), [](Type* t) { return (t->flags & TypeFlags::Void) != 0; }))
            break;
        minArgumentCount = i;
    }
    return signature->resolvedMinArgumentCount = minArgumentCount;
}

bool Checker::hasEffectiveRestParameter(Signature* signature)
{
    if (!signatureHasRestParameter(signature))
        return false;
    Type* const restType = getTypeOfSymbol(signature->parameters.back());
    return !isTupleType(restType) || (tupleTargetOf(*this, restType)->combinedFlags & ElementFlags::Variable);
}

Type* Checker::getEffectiveRestType(Signature* signature)
{
    if (!signatureHasRestParameter(signature))
        return nullptr;
    Type* const restType = getTypeOfSymbol(signature->parameters.back());
    if (!isTupleType(restType))
        return isTypeAny(restType) ? anyArrayType : restType;
    const TupleType* const tuple = tupleTargetOf(*this, restType);
    return tuple->combinedFlags & ElementFlags::Variable ? sliceTupleType(restType, int(tuple->fixedLength)) : nullptr;
}

Type* Checker::getNonArrayRestType(Signature* signature)
{
    Type* const restType = getEffectiveRestType(signature);
    return restType && !isArrayType(restType) && !isTypeAny(restType) ? restType : nullptr;
}

Type* Checker::getTypeAtPosition(Signature* signature, int pos)
{
    Type* const type = tryGetTypeAtPosition(signature, pos);
    return type ? type : anyType;
}

Type* Checker::tryGetTypeAtPosition(Signature* signature, int pos)
{
    const int paramCount = int(signature->parameters.size()) - (signatureHasRestParameter(signature) ? 1 : 0);
    if (pos < paramCount)
        return getTypeOfParameter(signature->parameters[std::size_t(pos)]);
    if (signatureHasRestParameter(signature)) {
        // (An indexed access past the end of a tuple would be undefined.)
        Type* const restType = getTypeOfSymbol(signature->parameters[std::size_t(paramCount)]);
        const int index = pos - paramCount;
        if (!isTupleType(restType) || (tupleTargetOf(*this, restType)->combinedFlags & ElementFlags::Variable) ||
            index < int(tupleTargetOf(*this, restType)->fixedLength))
            return getIndexedAccessType(restType, getNumberLiteralType(index));
    }
    return nullptr;
}

Type* Checker::getRestTypeAtPosition(Signature* source, int pos, bool readonly)
{
    const int parameterCount = getParameterCount(source);
    const int minArgumentCount = getMinArgumentCount(source);
    Type* const restType = getEffectiveRestType(source);
    if (restType && pos >= parameterCount - 1)
        return pos == parameterCount - 1 ? restType : createArrayType(getIndexedAccessType(restType, numberType));
    TypeVec types;
    PoolVector<std::uint32_t> flags;
    PoolVector<Node*> names;
    for (int i = pos; i < parameterCount; ++i) {
        if (!restType || i < parameterCount - 1) {
            types.push_back(getTypeAtPosition(source, i));
            flags.push_back(i < minArgumentCount ? ElementFlags::Required : ElementFlags::Optional);
        } else {
            types.push_back(restType);
            flags.push_back(ElementFlags::Variadic);
        }
        names.push_back(getNameableDeclarationAtPosition(source, i));
    }
    return createTupleType(types, &flags, readonly, names);
}

/// The label of an element that a rest parameter with the binding pattern "node" stands for.
static Atom getTupleElementLabelFromBindingElement(const Node* node, int index, std::uint32_t elementFlags)
{
    const Node* const name = node->name;
    const auto numbered = [](std::string_view text, int n) {
        return intern(std::string(text) + "_" + std::to_string(n));
    };
    if (name && name->kind == Kind::Identifier) {
        if (node->token)  // "...name": name_0, name_1, and "name" for the rest
            return elementFlags & ElementFlags::Variable ? name->text : numbered(str(name->text), index);
        return elementFlags & ElementFlags::Variable ? intern(std::string(str(name->text)) + "_n") : name->text;
    }
    if (name && name->kind == Kind::ArrayBindingPattern && node->token) {
        const NodeList elements = name->list;
        const Node* const lastElement =
            !elements.empty() && elements.back()->kind == Kind::BindingElement ? elements.back()
                                                                               : nullptr;
        const bool lastIsRest = lastElement && lastElement->token;
        const int elementCount = int(elements.size()) - (lastIsRest ? 1 : 0);
        if (index < elementCount) {
            const Node* const element = elements[std::size_t(index)];
            if (element->kind == Kind::BindingElement)
                return getTupleElementLabelFromBindingElement(element, index, elementFlags);
        } else if (lastIsRest) {
            return getTupleElementLabelFromBindingElement(lastElement, index - elementCount, elementFlags);
        }
    }
    return numbered("arg", index);
}

Atom Checker::getTupleElementLabel(Node* declaration, int index, std::uint32_t elementFlags, Symbol* restSymbol)
{
    if (declaration)
        return declaration->name->text;
    const Node* const restParameter = restSymbol ? restSymbol->valueDeclaration : nullptr;
    if (restParameter && restParameter->kind == Kind::Parameter)
        return getTupleElementLabelFromBindingElement(restParameter, index, elementFlags);
    return intern((restSymbol ? std::string(str(restSymbol->escapedName)) : std::string("arg")) +
                  "_" + std::to_string(index));
}

Atom Checker::getParameterNameAtPosition(Signature* signature, int pos, Type* overrideRestType)
{
    const int paramCount = int(signature->parameters.size()) - (signatureHasRestParameter(signature) ? 1 : 0);
    if (pos < paramCount)
        return signature->parameters[std::size_t(pos)]->escapedName;
    Symbol* const restParameter = std::size_t(paramCount) < signature->parameters.size()
                                      ? signature->parameters[std::size_t(paramCount)]
                                      : unknownSymbol;
    Type* const restType = overrideRestType ? overrideRestType : getTypeOfSymbol(restParameter);
    if (!isTupleType(restType))
        return restParameter->escapedName;
    const TupleType* const tuple = tupleTargetOf(*this, restType);
    const std::size_t index = std::size_t(pos - paramCount);
    Node* const associatedName = index < tuple->labeledElementDeclarations.size()
                                     ? tuple->labeledElementDeclarations[index]
                                     : nullptr;
    const std::uint32_t elementFlags = index < tuple->elementFlags.size()
                                           ? tuple->elementFlags[index]
                                           : std::uint32_t(ElementFlags::None);
    return getTupleElementLabel(associatedName, int(index), elementFlags, restParameter);
}

Node* Checker::getNameableDeclarationAtPosition(Signature* signature, int pos)
{
    const auto ifValidForTupleLabel = [](Node* d) {
        return d && (d->kind == Kind::NamedTupleMember ||
                     (d->kind == Kind::Parameter && d->name && d->name->kind == Kind::Identifier))
                   ? d
                   : nullptr;
    };
    const int paramCount = int(signature->parameters.size()) - (signatureHasRestParameter(signature) ? 1 : 0);
    if (pos < paramCount)
        return ifValidForTupleLabel(signature->parameters[std::size_t(pos)]->valueDeclaration);
    Symbol* const restParameter = std::size_t(paramCount) < signature->parameters.size()
                                      ? signature->parameters[std::size_t(paramCount)]
                                      : unknownSymbol;
    Type* const restType = getTypeOfSymbol(restParameter);
    if (isTupleType(restType)) {
        const PoolVector<Node*>& associatedNames = tupleTargetOf(*this, restType)->labeledElementDeclarations;
        const std::size_t index = std::size_t(pos - paramCount);
        return index < associatedNames.size() ? associatedNames[index] : nullptr;
    }
    return ifValidForTupleLabel(restParameter->valueDeclaration);
}

/// True when "signature" gives fewer arguments than the parameters "target" needs.
bool Checker::isAritySmaller(Signature* signature, Node* target)
{
    int targetParameterCount = 0;
    for (Node* param : target->list) {
        if (param->initializer || param->body || param->token || isJSDocOptionalParameter(param))
            break;
        ++targetParameterCount;
    }
    if (!target->list.empty() && parameterIsThisKeyword(target->list[0]))
        --targetParameterCount;
    return !hasEffectiveRestParameter(signature) && getParameterCount(signature) < targetParameterCount;
}

// ------------------------------------------------------------------ literal types ---

Type* Checker::getBaseTypeOfEnumLikeType(Type* type)
{
    return (type->flags & TypeFlags::EnumLike) && (type->symbol->flags & SymbolFlags::EnumMember)
               ? getDeclaredTypeOfSymbol(getParentOfSymbol(type->symbol))
               : type;
}

Type* Checker::getBaseTypeOfLiteralType(Type* type)
{
    if (type->flags & TypeFlags::EnumLike)
        return getBaseTypeOfEnumLikeType(type);
    if (type->flags & (TypeFlags::StringLiteral | TypeFlags::TemplateLiteral | TypeFlags::StringMapping))
        return stringType;
    if (type->flags & TypeFlags::NumberLiteral)
        return numberType;
    if (type->flags & TypeFlags::BigIntLiteral)
        return bigintType;
    if (type->flags & TypeFlags::BooleanLiteral)
        return booleanType;
    if (!(type->flags & TypeFlags::Union))
        return type;
    const auto known = baseTypesOfLiteralUnions.find(type->id);
    if (known != baseTypesOfLiteralUnions.end())
        return known->second;
    Type* const result = mapType(type, [this](Type* t) { return getBaseTypeOfLiteralType(t); });
    baseTypesOfLiteralUnions[type->id] = result;
    return result;
}

/// As getBaseTypeOfLiteralType, but an enum's members count as the strings and numbers they are.
Type* Checker::getBaseTypeOfLiteralTypeForComparison(Type* type)
{
    if (type->flags & (TypeFlags::StringLiteral | TypeFlags::TemplateLiteral | TypeFlags::StringMapping))
        return stringType;
    if (type->flags & (TypeFlags::NumberLiteral | TypeFlags::Enum))
        return numberType;
    if (type->flags & TypeFlags::BigIntLiteral)
        return bigintType;
    if (type->flags & TypeFlags::BooleanLiteral)
        return booleanType;
    if (type->flags & TypeFlags::Union)
        return mapType(type, [this](Type* t) { return getBaseTypeOfLiteralTypeForComparison(t); });
    return type;
}

Type* Checker::getWidenedLiteralType(Type* type)
{
    if (type->flags & TypeFlags::Union)
        return mapType(type, [this](Type* t) { return getWidenedLiteralType(t); });
    if (!(type->flags & (TypeFlags::EnumLike | TypeFlags::Literal)) || !isFreshLiteralType(type))
        return type;
    if (type->flags & TypeFlags::EnumLike)
        return getBaseTypeOfEnumLikeType(type);
    return type->flags & TypeFlags::StringLiteral   ? stringType
           : type->flags & TypeFlags::NumberLiteral ? numberType
           : type->flags & TypeFlags::BigIntLiteral ? bigintType
                                                    : booleanType;
}

Type* Checker::getWidenedUniqueESSymbolType(Type* type)
{
    if (type->flags & TypeFlags::UniqueESSymbol)
        return esSymbolType;
    if (type->flags & TypeFlags::Union)
        return mapType(type, [this](Type* t) { return getWidenedUniqueESSymbolType(t); });
    return type;
}

Type* Checker::getWidenedLiteralLikeTypeForContextualType(Type* type, Type* contextualType)
{
    if (!isLiteralOfContextualType(type, contextualType))
        type = getWidenedUniqueESSymbolType(getWidenedLiteralType(type));
    return getRegularTypeOfLiteralType(type);
}

Type* Checker::getWidenedLiteralLikeTypeForContextualReturnTypeIfNeeded(
    Type* type, Type* contextualSignatureReturnType, bool isAsync)
{
    if (!type || !isUnitType(type))
        return type;
    Type* const contextualType = !contextualSignatureReturnType ? nullptr
                                 : isAsync ? getPromisedTypeOfPromise(contextualSignatureReturnType)
                                           : contextualSignatureReturnType;
    return getWidenedLiteralLikeTypeForContextualType(type, contextualType);
}

Type* Checker::getWidenedLiteralLikeTypeForContextualIterationTypeIfNeeded(
    Type* type, Type* contextualSignatureReturnType, IterationTypeKind kind, bool isAsyncGenerator)
{
    if (!type || !isUnitType(type))
        return type;
    Type* const contextualType = contextualSignatureReturnType
                                     ? getIterationTypeOfGeneratorFunctionReturnType(
                                           kind, contextualSignatureReturnType, isAsyncGenerator)
                                     : nullptr;
    return getWidenedLiteralLikeTypeForContextualType(type, contextualType);
}

// ------------------------------------------------------------------ common types ---

/// True when all are literal types with the same base type: 1 and 2, but not 1 and "a", nor 1 and number.
bool Checker::literalTypesWithSameBaseType(const TypeVec& types)
{
    Type* commonBaseType = nullptr;
    for (Type* t : types) {
        if (t->flags & TypeFlags::Never)
            continue;
        Type* const baseType = getBaseTypeOfLiteralType(t);
        if (!commonBaseType)
            commonBaseType = baseType;
        if (baseType == t || baseType != commonBaseType)
            return false;
    }
    return true;
}

Type* Checker::getSingleCommonSupertype(const TypeVec& types)
{
    // The leftmost type of which none to its right is a strict supertype, when it is a strict supertype of all others.
    Type* candidate = types[0];
    for (std::size_t i = 1; i < types.size(); ++i)
        if (isTypeStrictSubtypeOf(candidate, types[i]))
            candidate = types[i];
    if (std::all_of(types.begin(), types.end(),
                    [&](Type* t) { return t == candidate || isTypeStrictSubtypeOf(t, candidate); }))
        return candidate;
    // Else the leftmost type of which none to its right is a supertype.
    candidate = types[0];
    for (std::size_t i = 1; i < types.size(); ++i)
        if (isTypeSubtypeOf(candidate, types[i]))
            candidate = types[i];
    return candidate;
}

Type* Checker::getCommonSupertype(const TypeVec& types)
{
    if (types.size() == 1)
        return types[0];
    // Without null and undefined first, and with them again at the end.
    TypeVec primaryTypes = types;
    if (strictNullChecks)
        for (Type*& u : primaryTypes)
            u = filterType(u, [](Type* t) { return !(t->flags & TypeFlags::Nullable); });
    Type* const superTypeOrUnion = literalTypesWithSameBaseType(primaryTypes)
                                       ? getUnionType(primaryTypes)
                                       : getSingleCommonSupertype(primaryTypes);
    if (primaryTypes == types)
        return superTypeOrUnion;
    std::uint32_t flags = 0;
    for (Type* t : types) {
        flags |= t->flags;
        if (t->flags & TypeFlags::Union)
            for (Type* member : typesOf(t))
                flags |= member->flags;
    }
    return getNullableType(superTypeOrUnion, flags & TypeFlags::Nullable);
}

Type* Checker::getCommonSubtype(const TypeVec& types)
{
    Type* candidate = types[0];
    for (std::size_t i = 1; i < types.size(); ++i)
        if (isTypeSubtypeOf(types[i], candidate))
            candidate = types[i];
    return candidate;
}

// ------------------------------------------------------------------ widening ---

/// A property like "source" with another type.
Symbol* Checker::createSymbolWithType(Symbol* source, Type* type)
{
    Symbol* const symbol = createSymbol(source->flags, source->escapedName, source->checkFlags & CheckFlags::Readonly);
    symbol->declarations = source->declarations;
    symbol->parent = source->parent;
    symbol->valueDeclaration = source->valueDeclaration;
    Type* const nameType = getSymbolLinks(source).property.read().nameType;
    SymbolLinks& links = getSymbolLinks(symbol);
    links.type = type;
    links.target = source;
    links.setNameType(nameType);
    return symbol;
}

Type* Checker::getRegularTypeOfObjectLiteral(Type* type)
{
    if (!isObjectLiteralType(type) || !(type->objectFlags & ObjectFlags::FreshLiteral))
        return type;
    auto* const fresh = static_cast<ObjectType*>(type);
    if (fresh->extra.read().regularType)
        return fresh->extra.read().regularType;
    const ResolvedMembers* const resolved = resolveStructuredTypeMembers(type);
    SymbolTable* const members = createSymbolTable();
    const SymbolVec properties = getPropertiesOfMembers(resolved);
    for (Symbol* property : properties) {
        Type* const original = getTypeOfSymbol(property);
        Type* const updated = getRegularTypeOfObjectLiteral(original);
        members->set(property->escapedName, updated == original ? property : createSymbolWithType(property, updated));
    }
    ObjectType* const regular =
        createAnonymousType(type->symbol, members, resolved->callSignatures,
                            resolved->constructSignatures, resolved->indexInfos);
    regular->flags = type->flags;
    regular->objectFlags |= type->objectFlags & ~std::uint32_t(ObjectFlags::FreshLiteral);
    fresh->extra.write().regularType = regular;
    return regular;
}

/// The other types at the place of the one that is widened: [{ a: 1 }, { b: 2 }] gives { b?: undefined } to the first.
const TypeVec& Checker::getSiblingsOfContext(WideningContext* context)
{
    if (!context->siblings) {
        auto* const siblings = arena.make<TypeVec>();
        const TypeVec parents = getSiblingsOfContext(context->parent);
        for (Type* type : parents)
            if (isObjectLiteralType(type))
                if (Symbol* const prop = getPropertyOfObjectType(type, context->propertyName))
                    forEachType(getTypeOfSymbol(prop), [&](Type* t) { siblings->push_back(t); });
        context->siblings = siblings;
        context->siblingsComputed = true;
    }
    return *context->siblings;
}

const SymbolVec& Checker::getPropertiesOfContext(WideningContext* context)
{
    if (!context->resolvedProperties) {
        SymbolTable names;
        const TypeVec siblings = getSiblingsOfContext(context);
        for (Type* t : siblings)
            if (isObjectLiteralType(t) && !(t->objectFlags & ObjectFlags::ContainsSpread)) {
                const SymbolVec properties = getPropertiesOfType(t);
                for (Symbol* prop : properties)
                    names.set(prop->escapedName, prop);
            }
        auto* const properties = arena.make<SymbolVec>();
        for (const auto& entry : names)
            properties->push_back(entry.second);
        context->resolvedProperties = properties;
    }
    return *context->resolvedProperties;
}

Symbol* Checker::getWidenedProperty(Symbol* prop, WideningContext* context)
{
    if (!(prop->flags & SymbolFlags::Property))
        return prop;  // the type of a getter is widened already
    Type* const original = getTypeOfSymbol(prop);
    WideningContext propContext;
    propContext.parent = context;
    propContext.propertyName = prop->escapedName;
    Type* const widened = getWidenedTypeWithContext(original, context ? &propContext : nullptr);
    return widened == original ? prop : createSymbolWithType(prop, widened);
}

Symbol* Checker::getUndefinedProperty(Symbol* prop)
{
    Symbol*& cached = undefinedProperties[prop->escapedName];
    if (!cached) {
        cached = createSymbolWithType(prop, undefinedOrMissingType);
        cached->flags |= SymbolFlags::Optional;
    }
    return cached;
}

Type* Checker::getWidenedTypeOfObjectLiteral(Type* type, WideningContext* context)
{
    SymbolTable* const members = createSymbolTable();
    const SymbolVec properties = getPropertiesOfObjectType(type);
    for (Symbol* prop : properties)
        members->set(prop->escapedName, getWidenedProperty(prop, context));
    if (context) {
        const SymbolVec others = getPropertiesOfContext(context);
        for (Symbol* prop : others)
            if (!members->has(prop->escapedName))
                members->set(prop->escapedName, getUndefinedProperty(prop));
    }
    IndexInfoVec indexInfos = getIndexInfosOfType(type);
    for (IndexInfo*& info : indexInfos)
        info = createIndexInfo(info->keyType, getWidenedType(info->type), info->isReadonly,
                               info->declaration, info->components);
    ObjectType* const result = createAnonymousType(type->symbol, members, {}, {}, std::move(indexInfos));
    result->objectFlags |= type->objectFlags & (ObjectFlags::JSLiteral | ObjectFlags::NonInferrableType);
    return result;
}

Type* Checker::getWidenedType(Type* type)
{
    return getWidenedTypeWithContext(type, nullptr);
}

Type* Checker::getWidenedTypeWithContext(Type* type, WideningContext* context)
{
    if (!(type->objectFlags & ObjectFlags::RequiresWidening))
        return type;
    if (!context && type->caches.read().widened)
        return type->caches.read().widened;
    Type* result = nullptr;
    if (type->flags & (TypeFlags::Any | TypeFlags::Nullable)) {
        result = anyType;
    } else if (isObjectLiteralType(type)) {
        result = getWidenedTypeOfObjectLiteral(type, context);
    } else if (type->flags & TypeFlags::Union) {
        TypeVec types = typesOf(type);
        TypeVec siblings = types;
        WideningContext newContext;
        newContext.siblings = &siblings;
        newContext.siblingsComputed = true;
        WideningContext* const unionContext = context ? context : &newContext;
        for (Type*& t : types)
            if (!(t->flags & TypeFlags::Nullable))
                t = getWidenedTypeWithContext(t, unionContext);
        // Widening turns a fresh {}, which almost nothing fits, into one that almost everything fits. So drop what fits it:
        // {} | string becomes {}.
        const bool hasEmptyObject = std::any_of(types.begin(), types.end(),
                                                [this](Type* t) { return isEmptyObjectType(t); });
        result = getUnionType(types, hasEmptyObject ? UnionReduction::Subtype : UnionReduction::Literal);
    } else if (type->flags & TypeFlags::Intersection) {
        TypeVec types = typesOf(type);
        for (Type*& t : types)
            t = getWidenedType(t);
        result = getIntersectionType(types);
    } else if (isArrayOrTupleType(type)) {
        TypeVec types = getTypeArguments(type);
        for (Type*& t : types)
            t = getWidenedType(t);
        result = createTypeReference(getTargetOfReference(type), arena.make<TypeVec>(std::move(types)));
    }
    if (result && !context)
        type->caches.write().widened = result;
    return result ? result : type;
}

// ------------------------------------------------------------------ implicit any ---

/// Reports the innermost places where widening made any of null or undefined, and says whether there are any.
bool Checker::reportWideningErrorsInType(Type* type)
{
    if (!(type->objectFlags & ObjectFlags::ContainsWideningType))
        return false;
    bool errorReported = false;
    if (type->flags & TypeFlags::Union) {
        const TypeVec types = typesOf(type);
        if (std::any_of(types.begin(), types.end(), [this](Type* t) { return isEmptyObjectType(t); }))
            return true;
        for (Type* t : types)
            errorReported = errorReported || reportWideningErrorsInType(t);
    } else if (isArrayOrTupleType(type)) {
        const TypeVec types = getTypeArguments(type);
        for (Type* t : types)
            errorReported = errorReported || reportWideningErrorsInType(t);
    } else if (isObjectLiteralType(type)) {
        const SymbolVec properties = getPropertiesOfObjectType(type);
        for (Symbol* p : properties) {
            Type* const t = getTypeOfSymbol(p);
            if (!(t->objectFlags & ObjectFlags::ContainsWideningType))
                continue;
            errorReported = reportWideningErrorsInType(t);
            if (errorReported)
                continue;
            // (In a union each literal has the properties of all: only its own declaration counts.)
            const Node* const literal = type->symbol ? type->symbol->valueDeclaration : nullptr;
            for (Node* d : p->declarations) {
                const Node* const declared = d->symbol ? d->symbol->valueDeclaration : nullptr;
                if ((declared ? declared->parent : nullptr) != literal)
                    continue;
                error(d, Diagnostics::Object_literal_s_property_0_implicitly_has_an_1_type,
                      {symbolToString(p), typeToString(getWidenedType(t))});
                errorReported = true;
                break;
            }
        }
    }
    return errorReported;
}

/// True for a name that is also the name of a type: "(string) => void" was meant to be "(arg0: string) => void".
static bool isNameOfKeywordType(std::string_view name)
{
    for (const char* keyword : {"any", "unknown", "number", "bigint", "object", "boolean", "string",
                                "symbol", "void", "undefined", "never", "intrinsic"})
        if (name == keyword)
            return true;
    return false;
}

void Checker::reportImplicitAny(Node* declaration, Type* type, WideningKind wideningKind)
{
    if (!noImplicitAny)
        return;  // only a suggestion
    if (isInJSFile(declaration)) {
        const int directive = getSourceFileOfNode(declaration)->checkJsDirective;
        if (directive ? directive < 0 : !isTrue(options.checkJs))
            return;
    }
    const std::string typeAsString = typeToString(getWidenedType(type));
    const Message* diagnostic = nullptr;
    switch (declaration->kind) {
        case Kind::BinaryExpression:
        case Kind::PropertyDeclaration:
        case Kind::PropertySignature: diagnostic = &Diagnostics::Member_0_implicitly_has_an_1_type; break;
        case Kind::Parameter: {
            const Node* const name = declaration->name;
            const Node* const parent = declaration->parent;
            if (name->kind == Kind::Identifier &&
                (parent->kind == Kind::CallSignature || parent->kind == Kind::MethodSignature ||
                 parent->kind == Kind::FunctionType)) {
                const auto at = std::find(parent->list.begin(), parent->list.end(), declaration);
                if (at != parent->list.end() &&
                    (resolveName(declaration, name->text, SymbolFlags::Type, nullptr,
                                 /*isUse*/ true) ||
                     isNameOfKeywordType(str(name->text)))) {
                    error(declaration,
                          Diagnostics::Parameter_has_a_name_but_no_type_Did_you_mean_0_Colon_1,
                          {"arg" + std::to_string(at - parent->list.begin()),
                           declarationNameToString(name) + (declaration->token ? "[]" : "")});
                    return;
                }
            }
            diagnostic = declaration->token ? &Diagnostics::Rest_parameter_0_implicitly_has_an_any_type
                                            : &Diagnostics::Parameter_0_implicitly_has_an_1_type;
            break;
        }
        case Kind::BindingElement: diagnostic = &Diagnostics::Binding_element_0_implicitly_has_an_1_type; break;
        case Kind::FunctionDeclaration:
        case Kind::MethodDeclaration:
        case Kind::MethodSignature:
        case Kind::GetAccessor:
        case Kind::SetAccessor:
        case Kind::FunctionExpression:
        case Kind::ArrowFunction:
            if (!declaration->name) {
                error(
                    declaration,
                    wideningKind == WideningKind::GeneratorYield
                        ? Diagnostics::
                              Generator_implicitly_has_yield_type_0_Consider_supplying_a_return_type_annotation
                        : Diagnostics::
                              Function_expression_which_lacks_return_type_annotation_implicitly_has_an_0_return_type,
                    {typeAsString});
                return;
            }
            diagnostic = wideningKind == WideningKind::GeneratorYield
                             ? &Diagnostics::_0_which_lacks_return_type_annotation_implicitly_has_an_1_yield_type
                             : &Diagnostics::_0_which_lacks_return_type_annotation_implicitly_has_an_1_return_type;
            break;
        case Kind::MappedType:
            error(declaration, Diagnostics::Mapped_object_type_implicitly_has_an_any_template_type);
            return;
        default: diagnostic = &Diagnostics::Variable_0_implicitly_has_an_1_type; break;
    }
    error(declaration, *diagnostic, {declarationNameToString(getNameOfDeclaration(declaration)), typeAsString});
}

/// A function whose context says what it returns needs no annotation, unless that is generic.
static bool shouldReportErrorsFromWideningWithContextualSignature(
    Checker& c, Node* declaration, Checker::WideningKind wideningKind)
{
    Signature* const signature = c.getContextualSignatureForFunctionLikeDeclaration(declaration);
    if (!signature)
        return true;
    Type* returnType = c.getReturnTypeOfSignature(signature);
    const unsigned flags = getFunctionFlags(declaration);
    const bool isAsync = (flags & FunctionFlags::Async) != 0;
    switch (wideningKind) {
        case Checker::WideningKind::FunctionReturn: {
            Type* inner = nullptr;
            if (flags & FunctionFlags::Generator)
                inner = c.getIterationTypeOfGeneratorFunctionReturnType(IterationTypeKind::Return, returnType, isAsync);
            else if (isAsync)
                inner = c.getAwaitedTypeNoAlias(returnType);
            return c.isGenericType(inner ? inner : returnType);
        }
        case Checker::WideningKind::GeneratorYield:
        case Checker::WideningKind::GeneratorNext: {
            const IterationTypeKind kind = wideningKind == Checker::WideningKind::GeneratorYield
                                               ? IterationTypeKind::Yield
                                               : IterationTypeKind::Next;
            Type* const inner = c.getIterationTypeOfGeneratorFunctionReturnType(kind, returnType, isAsync);
            return inner && c.isGenericType(inner);
        }
        case Checker::WideningKind::Normal: break;
    }
    return false;
}

void Checker::reportErrorsFromWidening(Node* declaration, Type* type, WideningKind wideningKind)
{
    if (!noImplicitAny || !(type->objectFlags & ObjectFlags::ContainsWideningType))
        return;
    addLazyDiagnostic([this, declaration, type, wideningKind]() {
        if (wideningKind != WideningKind::Normal &&
            !(isFunctionLikeDeclaration(declaration) &&
              shouldReportErrorsFromWideningWithContextualSignature(*this, declaration,
                                                                    wideningKind)))
            return;
        // Inside the type when there is a place for it, else at the declaration.
        if (!reportWideningErrorsInType(type))
            reportImplicitAny(declaration, type, wideningKind);
    });
}

// ------------------------------------------------------------------ null and undefined ---

Type* Checker::getNullableType(Type* type, std::uint32_t flags)
{
    const std::uint32_t missing = flags & ~type->flags & TypeFlags::Nullable;
    if (missing == 0)
        return type;
    if (missing == TypeFlags::Undefined)
        return getUnionType({type, undefinedType});
    if (missing == TypeFlags::Null)
        return getUnionType({type, nullType});
    return getUnionType({type, undefinedType, nullType});
}

Type* Checker::getOptionalType(Type* type, bool isProperty)
{
    Type* const missingOrUndefined = isProperty ? undefinedOrMissingType : undefinedType;
    if (type == missingOrUndefined || ((type->flags & TypeFlags::Union) && typesOf(type)[0] == missingOrUndefined))
        return type;
    return getUnionType({type, missingOrUndefined});
}

Type* Checker::getGlobalNonNullableTypeInstantiation(Type* type)
{
    if (!deferredGlobalNonNullableTypeAlias) {
        Symbol* const symbol = getGlobalSymbol(intern("NonNullable"), SymbolFlags::TypeAlias, nullptr);
        deferredGlobalNonNullableTypeAlias = symbol ? symbol : unknownSymbol;
    }
    if (deferredGlobalNonNullableTypeAlias != unknownSymbol)
        return getTypeAliasInstantiation(deferredGlobalNonNullableTypeAlias, arena.make<TypeVec>(TypeVec{type}));
    return getIntersectionType({type, emptyObjectType});
}

Type* Checker::getNonNullableType(Type* type)
{
    return strictNullChecks ? getAdjustedTypeWithFacts(type, TypeFacts::NEUndefinedOrNull) : type;
}

Type* Checker::getNonUndefinedType(Type* type)
{
    const auto isGenericTypeWithUndefinedConstraint = [this](Type* t) {
        if (!(t->flags & TypeFlags::Instantiable))
            return false;
        Type* const constraint = getBaseConstraintOfType(t);
        return maybeTypeOfKind(constraint ? constraint : unknownType, TypeFlags::Undefined);
    };
    Type* const typeToCheck = someType(type, isGenericTypeWithUndefinedConstraint)
                                  ? mapType(type,
                                            [this](Type* t) {
                                                return t->flags & TypeFlags::Instantiable
                                                           ? getBaseConstraintOrType(t)
                                                           : t;
                                            })
                                  : type;
    return getTypeWithFacts(typeToCheck, TypeFacts::NEUndefined);
}

Type* Checker::removeMissingType(Type* type, bool isOptional)
{
    return exactOptionalPropertyTypes && isOptional ? removeType(type, missingType) : type;
}

Type* Checker::removeMissingOrUndefinedType(Type* type)
{
    return exactOptionalPropertyTypes ? removeType(type, missingType) : getTypeWithFacts(type, TypeFacts::NEUndefined);
}

bool Checker::containsMissingType(Type* type)
{
    return type == missingType || ((type->flags & TypeFlags::Union) && typesOf(type)[0] == missingType);
}

Type* Checker::addOptionalTypeMarker(Type* type)
{
    return strictNullChecks ? getUnionType({type, optionalType}) : type;
}

Type* Checker::removeOptionalTypeMarker(Type* type)
{
    return strictNullChecks ? removeType(type, optionalType) : type;
}

Type* Checker::propagateOptionalTypeMarker(Type* type, Node* node, bool wasOptional)
{
    if (!wasOptional)
        return type;
    return isOutermostOptionalChain(node) ? getOptionalType(type) : addOptionalTypeMarker(type);
}

Type* Checker::getOptionalExpressionType(Type* exprType, Node* expression)
{
    return isExpressionOfOptionalChainRoot(expression) ? getNonNullableType(exprType)
           : isOptionalChain(expression)               ? removeOptionalTypeMarker(exprType)
                                                       : exprType;
}

bool Checker::isZeroBigInt(Type* type)
{
    const std::string_view digits = str(static_cast<LiteralType*>(type)->stringValue);
    return digits == "0" || digits == "-0";
}

/// What of one type (no union) is false for sure: "" of string, 0 of number.
Type* Checker::getDefinitelyFalsyPartOfType(Type* type)
{
    if (type->flags & TypeFlags::String)
        return getStringLiteralType(std::string_view());
    if (type->flags & TypeFlags::Number)
        return getNumberLiteralType(0);
    if (type->flags & TypeFlags::BigInt)
        return getBigIntLiteralType(intern("0"));
    if (type == regularFalseType || type == falseType ||
        (type->flags & (TypeFlags::VoidLike | TypeFlags::Null | TypeFlags::AnyOrUnknown)))
        return type;
    auto* const literal = static_cast<LiteralType*>(type);
    if (((type->flags & TypeFlags::StringLiteral) && str(literal->stringValue).empty()) ||
        ((type->flags & TypeFlags::NumberLiteral) && literal->numberValue == 0) ||
        ((type->flags & TypeFlags::BigIntLiteral) && isZeroBigInt(type)))
        return type;
    return neverType;
}

Type* Checker::removeDefinitelyFalsyTypes(Type* type)
{
    return filterType(type, [this](Type* t) { return hasTypeFacts(t, TypeFacts::Truthy); });
}

}  // namespace tsc
}  // namespace internal
}  // namespace script
