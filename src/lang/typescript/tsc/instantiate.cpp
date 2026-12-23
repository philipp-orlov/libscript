// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Working on types: mappers and instantiation, mapped and conditional types, keyof, T[K], template literal types, string
// mappings, spreads, and the functions over the members of a union. Making types from nodes is in typenodes.cpp.

#include <algorithm>

#include "base/utf16.hpp"
#include "script/internal/ecmascript/unicode.hpp"
#include "script/internal/tsc/checker.hpp"
#include "script/internal/tsc/scanner.hpp"

namespace script {
namespace internal {
namespace tsc {

namespace {

constexpr char32_t kConstraintMark = 0xFFFFFF10, kSingleSignatureMark = 0xFFFFFF11, kTextMark = 0xFFFFFF12;

template <class T>
bool contains(const PoolVector<T>& list, const T& value)
{
    return std::find(list.begin(), list.end(), value) != list.end();
}

/// The object flags of a type that has them.
std::uint32_t objectFlagsOf(const Type* type)
{
    return type->flags & TypeFlags::ObjectFlagsType ? type->objectFlags : 0;
}

const TypeVec& typesOf(const Type* type)
{
    return static_cast<const UnionOrIntersectionType*>(type)->types;
}

// ------------------------------------------------------------------ case of letters ---

/// Whether the capital sigma at "at" ends a word (SpecialCasing.txt, Final_Sigma): a cased letter before it and none after
/// it, past any case-ignorable ones either way.
bool isFinalSigma(std::u16string_view text, std::size_t at)
{
    using ecmascript::unicode::Ranges;
    static const std::pair<Ranges, Ranges> tables = [] {
        std::pair<Ranges, Ranges> t;
        ecmascript::unicode::lookupProperty("Cased", "", t.first);
        ecmascript::unicode::lookupProperty("Case_Ignorable", "", t.second);
        return t;
    }();
    auto in = [](const Ranges& ranges, char32_t c) {
        const auto it =
            std::upper_bound(ranges.begin(), ranges.end(), c,
                             [](char32_t v, const std::pair<char32_t, char32_t>& r) { return v < r.first; });
        return it != ranges.begin() && c <= (it - 1)->second;
    };
    bool before = false;
    for (std::size_t k = at; k > 0;) {
        char32_t c = text[--k];
        if (base::isLowSurrogate(c) && k > 0 && base::isHighSurrogate(text[k - 1]))
            c = base::joinSurrogates(text[--k], c);
        if (in(tables.second, c))
            continue;
        before = in(tables.first, c);
        break;
    }
    if (!before)
        return false;
    for (std::size_t k = at + 1; k < text.size(); ++k) {
        char32_t c = text[k];
        if (base::isHighSurrogate(c) && k + 1 < text.size() && base::isLowSurrogate(text[k + 1]))
            c = base::joinSurrogates(c, text[++k]);
        if (in(tables.second, c))
            continue;
        return !in(tables.first, c);
    }
    return true;
}

/// JavaScript's toUpperCase and toLowerCase; "firstOnly" changes the first character and keeps the rest.
Atom changeCase(Atom atom, bool upper, bool firstOnly)
{
    std::u16string text;
    base::appendUtf16FromUtf8(str(atom), text);
    std::u16string out;
    for (std::size_t i = 0; i < text.size(); ++i) {
        char32_t c = text[i];
        if (base::isHighSurrogate(c) && i + 1 < text.size() && base::isLowSurrogate(text[i + 1]))
            c = base::joinSurrogates(c, text[++i]);
        char32_t mapped[3];
        int count = 1;
        if (upper) {
            count = ecmascript::unicode::fullUpper(c, mapped);
        } else if (c == 0x130) {
            mapped[0] = U'i';
            mapped[1] = 0x307;
            count = 2;
        } else if (c == 0x3A3) {
            mapped[0] = isFinalSigma(text, i) ? 0x3C2 : 0x3C3;
        } else {
            mapped[0] = ecmascript::unicode::simpleLower(c);
        }
        for (int k = 0; k < count; ++k)
            base::appendCodePointUtf16(out, mapped[k]);
        if (firstOnly) {
            out.append(text, i + 1, std::u16string::npos);
            break;
        }
    }
    std::string utf8;
    base::appendUtf8FromUtf16(out, utf8);
    return intern(utf8);
}

Atom applyStringMapping(const Symbol* symbol, Atom text)
{
    const std::string_view name = str(symbol->escapedName);
    if (name == "Uppercase" || name == "Capitalize")
        return changeCase(text, /*upper*/ true, /*firstOnly*/ name == "Capitalize");
    if (name == "Lowercase" || name == "Uncapitalize")
        return changeCase(text, /*upper*/ false, /*firstOnly*/ name == "Uncapitalize");
    return text;
}

// ------------------------------------------------------------------ nodes ---

/// A tuple type node with elements that are all required.
bool isSimpleTupleType(const Node* node)
{
    return node->is(Kind::TupleType) && !node->list.empty() &&
           std::none_of(node->list.begin(), node->list.end(), [](const Node* e) {
               return e->is(Kind::OptionalType) || e->is(Kind::RestType) ||
                      (e->is(Kind::NamedTupleMember) && (e->body || e->token));
           });
}

Node* getIndexNodeForAccessExpression(Node* accessNode)
{
    switch (accessNode->kind) {
        case Kind::ElementAccessExpression:
        case Kind::IndexedAccessType: return accessNode->initializer;
        case Kind::ComputedPropertyName: return accessNode->expression;
        default: return accessNode;
    }
}

/// "a.b" of a.b, for a message; false when the expression is no such chain.
bool tryGetPropertyAccessOrIdentifierToString(const Node* expr, std::string& out)
{
    if (expr->is(Kind::PropertyAccessExpression)) {
        if (!tryGetPropertyAccessOrIdentifierToString(expr->expression, out))
            return false;
        out += "." + entityNameToString(expr->name);
        return true;
    }
    if (expr->is(Kind::ElementAccessExpression)) {
        if (!tryGetPropertyAccessOrIdentifierToString(expr->expression, out) || !isPropertyName(expr->initializer))
            return false;
        out += "." + std::string(str(getPropertyNameForPropertyNameNode(expr->initializer)));
        return true;
    }
    if (isIdentifier(expr)) {
        out = str(expr->text);
        return true;
    }
    if (expr->is(Kind::JsxNamespacedName)) {
        out = std::string(str(expr->expression->text)) + ":" + std::string(str(expr->name->text));
        return true;
    }
    return false;
}

bool isLateSymbol(const Symbol* symbol)
{
    return (symbol->checkFlags & CheckFlags::Late) != 0;
}

/// Own properties, approximately: all but the methods and accessors of a class.
bool isSpreadableProperty(const Symbol* prop)
{
    const auto& declarations = prop->declarations;
    if (std::any_of(declarations.begin(), declarations.end(),
                    [](const Node* d) { return isPrivateIdentifierClassElementDeclaration(d); }))
        return false;
    return !(prop->flags & (SymbolFlags::Method | SymbolFlags::GetAccessor | SymbolFlags::SetAccessor)) ||
           std::none_of(declarations.begin(), declarations.end(), [](const Node* d) { return isClassLike(d->parent); });
}

bool isSetonlyAccessor(const Symbol* prop)
{
    return (prop->flags & SymbolFlags::SetAccessor) && !(prop->flags & SymbolFlags::GetAccessor);
}

}  // namespace

// ================================================================== mappers ===

TypeMapper* Checker::createTypeMapper(const TypeVec& sources, const TypeVec* targets)
{
    if (sources.size() == 1)
        return makeUnaryTypeMapper(sources[0], targets && !targets->empty() ? (*targets)[0] : anyType);
    auto* mapper = arena.make<TypeMapper>();
    mapper->kind = TypeMapper::Kind::Array;
    mapper->lists = arena.make<TypeMapper::Lists>();
    mapper->lists->sources = sources;
    if (targets)
        mapper->lists->targets = *targets;
    return mapper;
}

TypeMapper* Checker::makeUnaryTypeMapper(Type* source, Type* target)
{
    auto* mapper = arena.make<TypeMapper>();
    mapper->kind = TypeMapper::Kind::Simple;
    mapper->source = source;
    mapper->targetType = target;
    return mapper;
}

TypeMapper* Checker::makeFunctionTypeMapper(PoolFunction<Type*(Type*)> func)
{
    auto* mapper = arena.make<TypeMapper>();
    mapper->kind = TypeMapper::Kind::Function;
    mapper->func = arena.make<PoolFunction<Type*(Type*)>>(std::move(func));
    return mapper;
}

TypeMapper* Checker::makeDeferredTypeMapper(const TypeVec& sources, PoolVector<PoolFunction<Type*()>> targets)
{
    auto* mapper = arena.make<TypeMapper>();
    mapper->kind = TypeMapper::Kind::Deferred;
    mapper->lists = arena.make<TypeMapper::Lists>();
    mapper->lists->sources = sources;
    mapper->lists->deferredTargets = std::move(targets);
    return mapper;
}

/// Applies mapper1, and then mapper2 to all of what came out.
TypeMapper* Checker::combineTypeMappers(TypeMapper* mapper1, TypeMapper* mapper2)
{
    if (!mapper1 || !mapper2)
        return mapper1 ? mapper1 : mapper2;
    auto* mapper = arena.make<TypeMapper>();
    mapper->kind = TypeMapper::Kind::Composite;
    mapper->mapper1 = mapper1;
    mapper->mapper2 = mapper2;
    return mapper;
}

/// Applies mapper1, and mapper2 only where that is a type parameter of its own again.
TypeMapper* Checker::mergeTypeMappers(TypeMapper* mapper1, TypeMapper* mapper2)
{
    if (!mapper1 || !mapper2)
        return mapper1 ? mapper1 : mapper2;
    auto* mapper = arena.make<TypeMapper>();
    mapper->kind = TypeMapper::Kind::Merged;
    mapper->mapper1 = mapper1;
    mapper->mapper2 = mapper2;
    return mapper;
}

TypeMapper* Checker::prependTypeMapping(Type* source, Type* target, TypeMapper* mapper)
{
    return mergeTypeMappers(makeUnaryTypeMapper(getNonDistributedTypeParameter(source), target), mapper);
}

TypeMapper* Checker::appendTypeMapping(TypeMapper* mapper, Type* source, Type* target)
{
    return mergeTypeMappers(mapper, makeUnaryTypeMapper(getNonDistributedTypeParameter(source), target));
}

TypeMapper* Checker::createTypeEraser(const TypeVec& sources)
{
    return createTypeMapper(sources, nullptr);
}

/// Maps the type parameters from "index" on to unknown: a default may not use the ones after it.
TypeMapper* Checker::createBackreferenceMapper(InferenceContext* context, std::size_t index)
{
    TypeVec sources, targets;
    for (std::size_t i = index; i < context->inferences.size(); ++i) {
        sources.push_back(context->inferences[i]->typeParameter);
        targets.push_back(unknownType);
    }
    return createTypeMapper(sources, &targets);
}

/// Mappers know the type parameters outside only: a distributed one becomes what they have for it, or the one outside.
Type* Checker::getMappedType(Type* type, TypeMapper* mapper)
{
    return getMappedTypeWorker(getNonDistributedTypeParameter(type), mapper);
}

Type* Checker::getMappedTypeWorker(Type* type, TypeMapper* mapper)
{
    switch (mapper->kind) {
        case TypeMapper::Kind::Simple: return type == mapper->source ? mapper->targetType : type;
        case TypeMapper::Kind::Array:
            for (std::size_t i = 0; i < mapper->lists->sources.size(); ++i)
                if (type == mapper->lists->sources[i])
                    return i < mapper->lists->targets.size() ? mapper->lists->targets[i] : anyType;
            return type;
        case TypeMapper::Kind::Deferred:
            for (std::size_t i = 0; i < mapper->lists->sources.size(); ++i)
                if (type == mapper->lists->sources[i])
                    return mapper->lists->deferredTargets[i]();
            return type;
        case TypeMapper::Kind::Function: return (*mapper->func)(type);
        case TypeMapper::Kind::Composite:
        case TypeMapper::Kind::Merged: {
            Type* t1 = getMappedTypeWorker(type, mapper->mapper1);
            return t1 != type && mapper->kind == TypeMapper::Kind::Composite ? instantiateType(t1, mapper->mapper2)
                                                                             : getMappedTypeWorker(t1, mapper->mapper2);
        }
    }
    return type;
}

Type* Checker::getRestrictiveTypeParameter(Type* type)
{
    auto* tp = static_cast<TypeParameter*>(getNonDistributedTypeParameter(type));
    if ((!tp->constraint && !getConstraintDeclaration(tp)) || tp->constraint == noConstraintType)
        return tp;
    if (!tp->caches.read().restrictiveInstantiation) {
        TypeParameter* restrictive = createTypeParameter(tp->symbol);
        restrictive->constraint = noConstraintType;
        tp->caches.write().restrictiveInstantiation = restrictive;
    }
    return tp->caches.read().restrictiveInstantiation;
}

TypeParameter* Checker::cloneTypeParameter(Type* typeParameter)
{
    TypeParameter* result = createTypeParameter(typeParameter->symbol);
    result->target = static_cast<TypeParameter*>(typeParameter);
    return result;
}

// ================================================================== instantiation ===

/// The error for a type that never ends. When the same types of type aliases are inside each other over and over, their
/// names are in the message (TypeScript 7.1: three times is over and over).
void Checker::reportExcessiveInstantiation()
{
    std::unordered_map<std::uint32_t, int> counts;
    SymbolVec aliases;
    for (const Type* t : activeInstantiations_)
        if (++counts[t->id] == 3) {
            Symbol* symbol = t->aliasSymbol ? t->aliasSymbol : t->symbol;
            if (symbol && !str(symbol->escapedName).empty() && !isReservedMemberName(symbol->escapedName) && !contains(aliases, symbol))
                aliases.push_back(symbol);
        }
    if (aliases.empty()) {
        error(currentNode, Diagnostics::Type_instantiation_is_excessively_deep_and_possibly_infinite);
    } else if (aliases.size() == 1) {
        error(currentNode, Diagnostics::Instantiations_of_type_0_appear_infinitely_circular,
              {symbolToString(aliases[0])});
    } else {
        std::string names;
        for (Symbol* alias : aliases)
            names += (names.empty() ? "'" : ", '") + symbolToString(alias) + "'";
        error(currentNode, Diagnostics::Instantiations_of_the_following_types_appear_infinitely_circular_Colon_0,
              {names});
    }
}

Type* Checker::instantiateType(Type* type, TypeMapper* mapper)
{
    return type && mapper ? instantiateTypeWithAlias(type, mapper, nullptr, nullptr) : type;
}

Type* Checker::instantiateTypeWithAlias(Type* type, TypeMapper* mapper, Symbol* aliasSymbol,
                                        const TypeVec* aliasTypeArguments)
{
    if (!couldContainTypeVariables(type)) {
        // The name can have type variables that the type itself has lost: "Omit<{}, K>".
        const TypeVec* names = type->aliasTypeArguments;
        if (!names || std::none_of(names->begin(), names->end(), [this](Type* t) { return couldContainTypeVariables(t); }))
            return type;
    }
    if (instantiationDepth == 100 || instantiationCount >= 5000000) {
        // A recursive type that makes new types without end, or too much work for one expression.
        reportExcessiveInstantiation();
        return errorType;
    }
    // A mapper that is at work already may have met this type before.
    std::size_t index = activeMappersCount_;
    while (index > 0 && activeMappers_[index - 1].mapper != mapper)
        --index;
    const bool isActive = index > 0;
    IdKey key;
    if (isActive) {
        --index;
        const ActiveMapper& active = activeMappers_[index];
        if (!aliasSymbol) {
            if (const auto known = active.results.find(type->id); known != active.results.end())
                return known->second;
        } else {
            key.push_back(char32_t(type->id));
            key += getAliasId(aliasSymbol, aliasTypeArguments);
            if (const auto known = active.aliasedResults.find(key); known != active.aliasedResults.end())
                return known->second;
        }
    } else {
        if (activeMappersCount_ == activeMappers_.size())
            activeMappers_.emplace_back();
        activeMappers_[activeMappersCount_++].mapper = mapper;
    }
    ++totalInstantiationCount;
    ++instantiationCount;
    ++instantiationDepth;
    activeInstantiations_.push_back(type);
    Type* result = instantiateTypeWorker(type, mapper, aliasSymbol, aliasTypeArguments);
    activeInstantiations_.pop_back();
    --instantiationDepth;
    if (!isActive) {
        ActiveMapper& active = activeMappers_[--activeMappersCount_];
        active.mapper = nullptr;
        // Not the memory of a large one: each clear() goes through all of it.
        if (active.results.bucket_count() > 256)
            active.results = {};
        else
            active.results.clear();
        active.aliasedResults.clear();
    } else if (!aliasSymbol) {
        activeMappers_[index].results[type->id] = result;
    } else {
        activeMappers_[index].aliasedResults[std::move(key)] = result;
    }
    return result;
}

/// What the active mappers made is no longer right once a type parameter of an inference has got its type.
void Checker::clearActiveMapperCaches()
{
    for (std::size_t i = 0; i < activeMappersCount_; ++i) {
        activeMappers_[i].results.clear();
        activeMappers_[i].aliasedResults.clear();
    }
}

Type* Checker::instantiateTypeWorker(Type* type, TypeMapper* mapper, Symbol* aliasSymbol,
                                     const TypeVec* aliasTypeArguments)
{
    const std::uint32_t flags = type->flags;
    if (flags & TypeFlags::TypeParameter)
        return getMappedType(type, mapper);
    if (flags & TypeFlags::Object) {
        const std::uint32_t objectFlags = type->objectFlags;
        if (!(objectFlags & (ObjectFlags::Reference | ObjectFlags::Anonymous | ObjectFlags::Mapped)))
            return type;
        if ((objectFlags & ObjectFlags::Reference) && !static_cast<TypeReference*>(type)->node) {
            const TypeVec* resolvedTypeArguments = static_cast<TypeReference*>(type)->resolvedTypeArguments;
            if (!resolvedTypeArguments)
                return type;
            const TypeVec newTypeArguments = instantiateTypes(*resolvedTypeArguments, mapper);
            return newTypeArguments != *resolvedTypeArguments
                       ? createNormalizedTypeReference(getTargetOfReference(type), &newTypeArguments)
                       : type;
        }
        if (objectFlags & ObjectFlags::ReverseMapped)
            return instantiateReverseMappedType(static_cast<ReverseMappedType*>(type), mapper);
        return getObjectTypeInstantiation(type, mapper, aliasSymbol, aliasTypeArguments);
    }
    if (flags & TypeFlags::UnionOrIntersection) {
        Type* origin = flags & TypeFlags::Union ? static_cast<UnionType*>(type)->origin : nullptr;
        const TypeVec& types =
            origin && (origin->flags & TypeFlags::UnionOrIntersection) ? typesOf(origin) : typesOf(type);
        const TypeVec newTypes = instantiateTypes(types, mapper);
        if (newTypes == types && aliasSymbol == type->aliasSymbol)
            return type;
        Symbol* newAliasSymbol = aliasSymbol ? aliasSymbol : type->aliasSymbol;
        const TypeVec* newAliasTypeArguments =
            aliasSymbol ? aliasTypeArguments : instantiateTypesOrNull(type->aliasTypeArguments, mapper);
        return (flags & TypeFlags::Intersection) || (origin && (origin->flags & TypeFlags::Intersection))
                   ? getIntersectionType(newTypes, IntersectionFlags::None, newAliasSymbol, newAliasTypeArguments)
                   : getUnionType(newTypes, UnionReduction::Literal, newAliasSymbol, newAliasTypeArguments);
    }
    if (flags & TypeFlags::Index)
        return getIndexType(instantiateType(static_cast<IndexType*>(type)->type, mapper));
    if (flags & TypeFlags::TemplateLiteral)
        return getTemplateLiteralType(static_cast<TemplateLiteralType*>(type)->texts,
                                      instantiateTypes(static_cast<TemplateLiteralType*>(type)->types, mapper));
    if (flags & TypeFlags::StringMapping)
        return getStringMappingType(type->symbol, instantiateType(static_cast<StringMappingType*>(type)->type, mapper));
    if (flags & TypeFlags::IndexedAccess) {
        auto* access = static_cast<IndexedAccessType*>(type);
        Symbol* newAliasSymbol = aliasSymbol ? aliasSymbol : type->aliasSymbol;
        const TypeVec* newAliasTypeArguments =
            aliasSymbol ? aliasTypeArguments : instantiateTypesOrNull(type->aliasTypeArguments, mapper);
        Type* objectType = instantiateType(access->objectType, mapper);
        Type* indexType = instantiateType(access->indexType, mapper);
        return getIndexedAccessType(objectType, indexType, access->accessFlags, /*accessNode*/ nullptr, newAliasSymbol,
                                    newAliasTypeArguments);
    }
    if (flags & TypeFlags::Conditional) {
        auto* conditional = static_cast<ConditionalType*>(type);
        return getConditionalTypeInstantiation(conditional, combineTypeMappers(conditional->mapper, mapper),
                                               /*forConstraint*/ false, aliasSymbol, aliasTypeArguments);
    }
    if (flags & TypeFlags::Substitution) {
        auto* substitution = static_cast<SubstitutionType*>(type);
        Type* newBaseType = instantiateType(substitution->baseType, mapper);
        if (isNoInferType(type))
            return getNoInferType(newBaseType);
        Type* newConstraint = instantiateType(substitution->constraint, mapper);
        // A substitution type comes from the true branch of a conditional type. Where that branch is taken, the base type
        // is known to be one of the constraint.
        if ((newBaseType->flags & TypeFlags::TypeVariable) && isGenericType(newConstraint))
            return getSubstitutionType(newBaseType, newConstraint);
        if ((newConstraint->flags & TypeFlags::AnyOrUnknown) ||
            isTypeAssignableTo(getRestrictiveInstantiation(newBaseType), getRestrictiveInstantiation(newConstraint)))
            return newBaseType;
        return newBaseType->flags & TypeFlags::TypeVariable ? getSubstitutionType(newBaseType, newConstraint)
                                                            : getIntersectionType({newConstraint, newBaseType});
    }
    return type;
}

TypeVec Checker::instantiateTypes(const TypeVec& types, TypeMapper* mapper)
{
    TypeVec result;
    result.reserve(types.size());
    for (Type* t : types)
        result.push_back(instantiateType(t, mapper));
    return result;
}

/// The list itself when nothing in it changes.
TypeVec* Checker::instantiateTypesOrNull(const TypeVec* types, TypeMapper* mapper)
{
    if (!types || !mapper)
        return const_cast<TypeVec*>(types);
    TypeVec result = instantiateTypes(*types, mapper);
    return result == *types ? const_cast<TypeVec*>(types) : arena.make<TypeVec>(std::move(result));
}

Signature* Checker::instantiateSignature(Signature* signature, TypeMapper* mapper, bool eraseTypeParameters)
{
    TypeVec* freshTypeParameters = nullptr;
    if (signature->typeParameters && !eraseTypeParameters) {
        // The new signature has type parameters of its own. Their constraints are instantiated through the mapper, so it
        // must map the old ones to the new ones too.
        freshTypeParameters = arena.make<TypeVec>();
        for (Type* tp : *signature->typeParameters)
            freshTypeParameters->push_back(cloneTypeParameter(tp));
        mapper = combineTypeMappers(createTypeMapper(*signature->typeParameters, freshTypeParameters), mapper);
        for (Type* tp : *freshTypeParameters)
            static_cast<TypeParameter*>(tp)->mapper = mapper;
    }
    SymbolVec parameters;
    parameters.reserve(signature->parameters.size());
    for (Symbol* p : signature->parameters)
        parameters.push_back(instantiateSymbol(p, mapper));
    // The return type and the type predicate are not worked out here: the mapper of an inference would fix its inferences.
    Signature* result = createSignature(
        signature->declaration, freshTypeParameters,
        signature->thisParameter ? instantiateSymbol(signature->thisParameter, mapper) : nullptr, std::move(parameters),
        /*resolvedReturnType*/ nullptr, /*resolvedTypePredicate*/ nullptr, signature->minArgumentCount,
        signature->flags & SignatureFlags::PropagatingFlags);
    result->target = signature;
    result->mapper = mapper;
    return result;
}

SignatureVec Checker::instantiateSignatures(const SignatureVec& signatures, TypeMapper* mapper)
{
    SignatureVec result;
    result.reserve(signatures.size());
    for (Signature* s : signatures)
        result.push_back(instantiateSignature(s, mapper));
    return result;
}

Symbol* Checker::instantiateSymbol(Symbol* symbol, TypeMapper* mapper)
{
    const SymbolLinks& links = getSymbolLinks(symbol);
    // A type that is known and has no type variables stays the same, and so does the symbol.
    if (links.type && !couldContainTypeVariables(links.type)) {
        if (!(symbol->flags & SymbolFlags::SetAccessor))
            return symbol;
        if (links.property.read().writeType && !couldContainTypeVariables(links.property.read().writeType))
            return symbol;
    }
    if (symbol->checkFlags & CheckFlags::Instantiated) {
        symbol = links.target;
        mapper = combineTypeMappers(links.mapper, mapper);
    }
    Symbol* result = createSymbol(
        symbol->flags, symbol->escapedName,
        CheckFlags::Instantiated | (symbol->checkFlags & (CheckFlags::Readonly | CheckFlags::Late |
                                                          CheckFlags::OptionalParameter | CheckFlags::RestParameter)));
    result->declarations = symbol->declarations;
    result->parent = symbol->parent;
    result->valueDeclaration = symbol->valueDeclaration;
    SymbolLinks& resultLinks = getSymbolLinks(result);
    resultLinks.target = symbol;
    resultLinks.mapper = mapper;
    resultLinks.setNameType(links.property.read().nameType);
    return result;
}

IndexInfo* Checker::instantiateIndexInfo(IndexInfo* info, TypeMapper* mapper)
{
    return createIndexInfo(info->keyType, instantiateType(info->type, mapper), info->isReadonly, info->declaration,
                           info->components);
}

TypePredicate* Checker::instantiateTypePredicate(TypePredicate* predicate, TypeMapper* mapper)
{
    return createTypePredicate(predicate->kind, predicate->parameterName, predicate->parameterIndex,
                               instantiateType(predicate->type, mapper));
}

Type* Checker::getObjectTypeInstantiation(Type* type, TypeMapper* mapper, Symbol* aliasSymbol,
                                          const TypeVec* aliasTypeArguments)
{
    auto* source = static_cast<ObjectType*>(type);
    const std::uint32_t objectFlags = source->objectFlags;
    Node* declaration = objectFlags & (ObjectFlags::Reference | ObjectFlags::InstantiationExpressionType) ? source->node
                        : objectFlags & ObjectFlags::Mapped ? static_cast<MappedType*>(source)->declaration
                                                            : source->symbol->declarations[0];
    NodeLinks& links = getNodeLinks(declaration);
    ObjectType* target = objectFlags & ObjectFlags::Reference      ? static_cast<ObjectType*>(links.resolvedType)
                         : objectFlags & ObjectFlags::Instantiated ? source->target
                                                                   : source;
    const bool isSingleSignature = objectFlags & ObjectFlags::SingleSignatureType;
    const TypeVec* typeParameters = isSingleSignature ? source->outerTypeParameters : links.extra().outerTypeParameters;
    if (!typeParameters) {
        // The first time, find the type parameters the type can refer to: all that are in scope, and for a type literal
        // that is no type alias only the ones that are written in it.
        const TypeVec* outerTypeParameters = getOuterTypeParameters(declaration, /*includeThisTypes*/ true);
        auto* found = arena.make<TypeVec>(outerTypeParameters ? *outerTypeParameters : TypeVec());
        const bool isNodeType =
            target->objectFlags & (ObjectFlags::Reference | ObjectFlags::InstantiationExpressionType);
        if ((isNodeType || (target->symbol->flags & (SymbolFlags::Method | SymbolFlags::TypeLiteral))) &&
            !target->aliasTypeArguments) {
            const PoolVector<Node*> own{declaration};
            const PoolVector<Node*>& allDeclarations =
                objectFlags & (ObjectFlags::Reference | ObjectFlags::InstantiationExpressionType)
                    ? own
                    : source->symbol->declarations;
            found->erase(
                std::remove_if(found->begin(), found->end(),
                               [&](Type* tp) {
                                   return std::none_of(allDeclarations.begin(), allDeclarations.end(), [&](Node* d) {
                                       return isTypeParameterPossiblyReferenced(static_cast<TypeParameter*>(tp), d);
                                   });
                               }),
                found->end());
        }
        links.writeExtra().outerTypeParameters = found;
        typeParameters = found;
    }
    if (typeParameters->empty())
        return type;
    // What the type parameters become is the key: the same type arguments give the same type.
    TypeMapper* combinedMapper = combineTypeMappers(source->mapper, mapper);
    TypeVec typeArguments;
    typeArguments.reserve(typeParameters->size());
    for (Type* tp : *typeParameters)
        typeArguments.push_back(getMappedType(tp, combinedMapper));
    Symbol* newAliasSymbol = aliasSymbol ? aliasSymbol : type->aliasSymbol;
    const TypeVec* newAliasTypeArguments =
        aliasSymbol ? aliasTypeArguments : instantiateTypesOrNull(type->aliasTypeArguments, mapper);
    IdKey key;
    if (isSingleSignature)
        key.push_back(kSingleSignatureMark);
    key += getTypeListId(&typeArguments) + getAliasId(newAliasSymbol, newAliasTypeArguments);
    if (!target->instantiations) {
        target->instantiations = arena.make<IdMap<Type*>>();
        // (Where a type parameter is distributed, an instantiation puts the one outside in its place: another type.)
        if (!isInDistributiveContext(declaration, nullptr))
            target->instantiations->emplace(
                getTypeListId(typeParameters) + getAliasId(target->aliasSymbol, target->aliasTypeArguments), target);
    }
    const auto known = target->instantiations->find(key);
    if (known != target->instantiations->end())
        return known->second;
    if (isSingleSignature) {
        Type* result = instantiateAnonymousType(source, mapper);
        target->instantiations->emplace(std::move(key), result);
        return result;
    }
    TypeMapper* newMapper = createTypeMapper(*typeParameters, &typeArguments);
    Type* result =
        target->objectFlags & ObjectFlags::Reference
            ? createDeferredTypeReference(getTargetOfReference(type), source->node, newMapper, newAliasSymbol,
                                          newAliasTypeArguments)
        : target->objectFlags & ObjectFlags::Mapped
            ? instantiateMappedType(static_cast<MappedType*>(target), *typeParameters, newMapper, newAliasSymbol,
                                    newAliasTypeArguments)
            : instantiateAnonymousType(target, newMapper, newAliasSymbol, newAliasTypeArguments);
    // Before the next step, which may come back here for the same type.
    (*target->instantiations)[std::move(key)] = result;
    if ((result->flags & TypeFlags::ObjectFlagsType) &&
        !(result->objectFlags & ObjectFlags::CouldContainTypeVariablesComputed)) {
        const bool couldContain = std::any_of(typeArguments.begin(), typeArguments.end(),
                                              [this](Type* t) { return couldContainTypeVariables(t); });
        if (!(result->objectFlags & ObjectFlags::CouldContainTypeVariablesComputed)) {
            if ((result->flags & TypeFlags::Object) &&
                (result->objectFlags & (ObjectFlags::Mapped | ObjectFlags::Anonymous | ObjectFlags::Reference)))
                result->objectFlags |= ObjectFlags::CouldContainTypeVariablesComputed |
                                       (couldContain ? std::uint32_t(ObjectFlags::CouldContainTypeVariables) : 0);
            else if (!couldContain)
                // Type arguments without type variables leave none in the result.
                result->objectFlags |= ObjectFlags::CouldContainTypeVariablesComputed;
        }
    }
    return result;
}

/// False only when it is certain that the type a node stands for does not depend on the type parameter.
bool Checker::isTypeParameterPossiblyReferenced(TypeParameter* tp, Node* node)
{
    // A type parameter with one declaration, no function body between it and the node, and no mention of it.
    if (!tp->symbol || tp->symbol->declarations.size() != 1)
        return true;
    Node* tpDeclaration = tp->symbol->declarations[0];
    const std::function<bool(Node*)> containsReference = [&](Node* n) -> bool {
        switch (n->kind) {
            case Kind::ThisType: return tp->isThisType;
            case Kind::Identifier: {
                if (tp->isThisType || n->text != tp->symbol->escapedName)
                    return false;
                // Only a whole type reference without type arguments can be a type parameter.
                const Node* parent = n->parent;
                if (!((parent->is(Kind::TypeReference) && parent->name == n) ||
                      parent->is(Kind::ExpressionWithTypeArguments)) ||
                    parent->typeArguments().present() || !isPartOfTypeNode(n))
                    return false;
                return getTypeFromTypeNodeWorker(n) == getNonDistributedTypeParameter(tp);
            }
            case Kind::TypeQuery: {
                // The type of a variable inside the scope of the type parameter may be made of it.
                if (n->name->is(Kind::ImportType))
                    break;
                Node* firstIdentifier = getFirstIdentifier(n->name);
                if (isThisIdentifier(firstIdentifier))
                    return true;
                const Symbol* symbol = getResolvedSymbol(firstIdentifier);
                const Node* scope = tpDeclaration->is(Kind::TypeParameter) ? tpDeclaration->parent
                                    : tp->isThisType                       ? tpDeclaration
                                                                           : nullptr;
                if (symbol->declarations.empty() || !scope)
                    return true;
                const NodeList typeArguments = n->typeArguments();
                return std::any_of(symbol->declarations.begin(), symbol->declarations.end(),
                                   [&](Node* d) { return isNodeDescendantOf(d, scope); }) ||
                       std::any_of(typeArguments.begin(), typeArguments.end(), containsReference);
            }
            case Kind::MethodDeclaration:
            case Kind::MethodSignature:
                return (!n->type && n->body) ||
                       std::any_of(n->typeParameters.begin(), n->typeParameters.end(), containsReference) ||
                       std::any_of(n->list.begin(), n->list.end(), containsReference) ||
                       (n->type && containsReference(n->type));
            default: break;
        }
        return forEachChild(n, containsReference);
    };
    const Node* container = tpDeclaration->parent;
    for (const Node* n = node; n != container; n = n->parent)
        if (!n || n->is(Kind::Block) || (n->is(Kind::ConditionalType) && forEachChild(n->type, containsReference)))
            return true;
    return containsReference(node);
}

/// A type alias without type parameters, at the top level of a file: nothing in it is generic.
static bool isNonGenericTopLevelType(const Type* type)
{
    if (!type->aliasSymbol || type->aliasTypeArguments)
        return false;
    const Node* declaration = getDeclarationOfKind(type->aliasSymbol, Kind::TypeAliasDeclaration);
    if (!declaration)
        return false;
    for (const Node* n = declaration->parent; n; n = n->parent) {
        if (n->is(Kind::SourceFile))
            return true;
        if (!n->is(Kind::ModuleDeclaration) && !n->is(Kind::ModuleBlock))
            return false;
    }
    return false;
}

bool Checker::couldContainTypeVariables(Type* type)
{
    const std::uint32_t flags = type->flags;
    if (flags & TypeFlags::Instantiable)
        return true;
    if (!(flags & TypeFlags::ObjectFlagsType))
        return false;
    if (type->objectFlags & ObjectFlags::CouldContainTypeVariablesComputed)
        return (type->objectFlags & ObjectFlags::CouldContainTypeVariables) != 0;
    bool result = false;
    if (flags & TypeFlags::Object) {
        const std::uint32_t objectFlags = type->objectFlags;
        if (isNonGenericTopLevelType(type)) {
            // no
        } else if ((objectFlags & ObjectFlags::Reference) && static_cast<ObjectType*>(type)->node) {
            result = true;
        } else {
            if (objectFlags & ObjectFlags::Reference) {
                const TypeVec& typeArguments = getTypeArguments(type);
                result = std::any_of(typeArguments.begin(), typeArguments.end(),
                                     [this](Type* t) { return couldContainTypeVariables(t); });
            }
            result = result ||
                     ((objectFlags & ObjectFlags::Anonymous) && type->symbol &&
                      (type->symbol->flags & (SymbolFlags::Function | SymbolFlags::Method | SymbolFlags::Class |
                                              SymbolFlags::TypeLiteral | SymbolFlags::ObjectLiteral)) &&
                      !type->symbol->declarations.empty()) ||
                     (objectFlags & (ObjectFlags::Mapped | ObjectFlags::ReverseMapped | ObjectFlags::ObjectRestType |
                                     ObjectFlags::InstantiationExpressionType));
        }
    } else if ((flags & TypeFlags::UnionOrIntersection) && !(flags & TypeFlags::EnumLiteral) &&
               !isNonGenericTopLevelType(type)) {
        const TypeVec& types = typesOf(type);
        result = std::any_of(types.begin(), types.end(), [this](Type* t) { return couldContainTypeVariables(t); });
    }
    type->objectFlags |= ObjectFlags::CouldContainTypeVariablesComputed |
                         (result ? std::uint32_t(ObjectFlags::CouldContainTypeVariables) : 0);
    return result;
}

ObjectType* Checker::instantiateAnonymousType(ObjectType* type, TypeMapper* mapper, Symbol* aliasSymbol,
                                              const TypeVec* aliasTypeArguments)
{
    ObjectType* result = createObjectType(
        (type->objectFlags & ~(ObjectFlags::CouldContainTypeVariablesComputed | ObjectFlags::CouldContainTypeVariables |
                               ObjectFlags::MembersResolved)) |
            ObjectFlags::Instantiated,
        type->symbol);
    if (type->objectFlags & ObjectFlags::Mapped) {
        auto* mappedType = static_cast<MappedType*>(type);
        auto* mappedResult = static_cast<MappedType*>(result);
        mappedResult->declaration = mappedType->declaration;
        // A type parameter of its own, as in instantiateSignature.
        Type* origTypeParameter = getTypeParameterFromMappedType(mappedType);
        TypeParameter* freshTypeParameter = cloneTypeParameter(origTypeParameter);
        mappedResult->typeParameter = freshTypeParameter;
        mapper = combineTypeMappers(makeUnaryTypeMapper(origTypeParameter, freshTypeParameter), mapper);
        freshTypeParameter->mapper = mapper;
    }
    if (type->objectFlags & ObjectFlags::InstantiationExpressionType)
        result->node = type->node;
    if (type->objectFlags & ObjectFlags::SingleSignatureType)
        result->outerTypeParameters = type->outerTypeParameters;
    result->target = type;
    result->mapper = mapper;
    result->aliasSymbol = aliasSymbol ? aliasSymbol : type->aliasSymbol;
    result->aliasTypeArguments =
        aliasSymbol ? aliasTypeArguments : instantiateTypesOrNull(type->aliasTypeArguments, mapper);
    result->objectFlags |= getPropagatingFlagsOfTypes(result->aliasTypeArguments);
    return result;
}

Type* Checker::instantiateReverseMappedType(ReverseMappedType* type, TypeMapper* mapper)
{
    Type* innerMappedType = instantiateType(type->mappedType, mapper);
    if (!(objectFlagsOf(innerMappedType) & ObjectFlags::Mapped) || !(innerMappedType->flags & TypeFlags::Object))
        return type;
    Type* innerIndexType = instantiateType(type->constraintType, mapper);
    if (!(innerIndexType->flags & TypeFlags::Index))
        return type;
    Type* instantiated = inferTypeForHomomorphicMappedType(instantiateType(type->source, mapper),
                                                           static_cast<MappedType*>(innerMappedType),
                                                           static_cast<IndexType*>(innerIndexType));
    return instantiated ? instantiated : type;
}

Type* Checker::getPermissiveInstantiation(Type* type)
{
    if (type->flags & (TypeFlags::Primitive | TypeFlags::AnyOrUnknown | TypeFlags::Never))
        return type;
    if (!type->caches.read().permissiveInstantiation)
        type->caches.write().permissiveInstantiation = instantiateType(type, permissiveMapper);
    return type->caches.read().permissiveInstantiation;
}

Type* Checker::getRestrictiveInstantiation(Type* type)
{
    if (type->flags & (TypeFlags::Primitive | TypeFlags::AnyOrUnknown | TypeFlags::Never))
        return type;
    if (!type->caches.read().restrictiveInstantiation) {
        type->caches.write().restrictiveInstantiation = instantiateType(type, restrictiveMapper);
        // Once is enough: its type parameters have no constraints any more.
        type->caches.read().restrictiveInstantiation->caches.write().restrictiveInstantiation = type->caches.read().restrictiveInstantiation;
    }
    return type->caches.read().restrictiveInstantiation;
}

Type* Checker::getUniqueLiteralFilledInstantiation(Type* type)
{
    if (type->flags & (TypeFlags::Primitive | TypeFlags::AnyOrUnknown | TypeFlags::Never))
        return type;
    if (!type->caches.read().uniqueLiteralFilledInstantiation)
        type->caches.write().uniqueLiteralFilledInstantiation = instantiateType(type, uniqueLiteralMapper);
    return type->caches.read().uniqueLiteralFilledInstantiation;
}

// ================================================================== mapped types ===

Type* Checker::instantiateMappedType(MappedType* type, const TypeVec& typeParameters, TypeMapper* mapper,
                                     Symbol* aliasSymbol, const TypeVec* aliasTypeArguments)
{
    // { [P in keyof T]: X } over a union is a union of such types, over an array or a tuple it is an array or a tuple of
    // the elements mapped, and over a primitive type it is that type.
    if (Type* typeVariable = getHomomorphicTypeVariable(type)) {
        Type* mappedTypeVariable = instantiateType(typeVariable, mapper);
        if (typeVariable != mappedTypeVariable)
            return mapTypeWithAlias(
                getReducedType(mappedTypeVariable),
                [&](Type* t) {
                    return instantiateMappedTypeConstituent(type, typeParameters, typeVariable, t, mapper);
                },
                aliasSymbol, aliasTypeArguments);
    }
    return instantiateType(getConstraintTypeFromMappedType(type), mapper) == wildcardType
               ? wildcardType
               : instantiateAnonymousType(type, mapper, aliasSymbol, aliasTypeArguments);
}

Type* Checker::instantiateMappedTypeConstituent(MappedType* type, const TypeVec& typeParameters, Type* typeVariable,
                                                Type* t, TypeMapper* mapper)
{
    if (!(t->flags & (TypeFlags::AnyOrUnknown | TypeFlags::InstantiableNonPrimitive | TypeFlags::Object |
                      TypeFlags::Intersection | TypeFlags::IndexedAccess)) ||
        t == wildcardType || isErrorTypeOrUnresolved(t))
        return t;
    if (!type->declaration->expression) {
        bool isArray = isArrayType(t);
        if (!isArray && (t->flags & TypeFlags::Any) &&
            findResolutionCycleStartIndex(typeVariable, TypeSystemPropertyName::ResolvedBaseConstraint) < 0) {
            // "any" for a T that is known to be an array or a tuple.
            Type* constraint = getConstraintOfTypeParameter(typeVariable);
            isArray = constraint && everyType(constraint, [this](Type* c) { return isArrayOrTupleType(c); });
        }
        if (isArray)
            return instantiateMappedArrayType(t, type, prependTypeMapping(typeVariable, t, mapper));
        if (isTupleType(t))
            return instantiateMappedTupleType(t, type, typeVariable, mapper);
        if (isArrayOrTupleOrIntersection(t)) {
            TypeVec types;
            for (Type* part : typesOf(t))
                types.push_back(instantiateMappedTypeConstituent(type, typeParameters, typeVariable, part, mapper));
            return getIntersectionType(types);
        }
    }
    TypeMapper* const constituentMapper = prependTypeMapping(typeVariable, t, mapper);
    if (getMappedType(typeVariable, constituentMapper) != t)
        // (A type parameter that the mapper replaces too: the result is not the one for its key.)
        return instantiateAnonymousType(type, constituentMapper);
    // The same member in another union gives the same type.
    TypeVec typeArguments;
    typeArguments.reserve(typeParameters.size());
    for (Type* tp : typeParameters)
        typeArguments.push_back(getMappedType(tp, constituentMapper));
    const TypeVec* const aliasTypeArguments = instantiateTypesOrNull(type->aliasTypeArguments, constituentMapper);
    IdKey key = getTypeListId(&typeArguments) + getAliasId(type->aliasSymbol, aliasTypeArguments);
    const auto known = type->instantiations->find(key);
    if (known != type->instantiations->end())
        return known->second;
    Type* const result = instantiateAnonymousType(type, constituentMapper, type->aliasSymbol, aliasTypeArguments);
    (*type->instantiations)[std::move(key)] = result;
    return result;
}

/// An intersection of arrays and tuples only.
bool Checker::isArrayOrTupleOrIntersection(Type* type)
{
    return (type->flags & TypeFlags::Intersection) &&
           everyContainedType(type, [this](Type* t) { return isArrayOrTupleType(t); });
}

static bool getModifiedReadonlyState(bool state, std::uint32_t modifiers)
{
    return modifiers & MappedTypeModifiers::IncludeReadonly   ? true
           : modifiers & MappedTypeModifiers::ExcludeReadonly ? false
                                                              : state;
}

Type* Checker::instantiateMappedTupleType(Type* tupleType, MappedType* mappedType, Type* typeVariable,
                                          TypeMapper* mapper)
{
    // The elements with a fixed place are the properties "0", "1"...; a variadic element is mapped as a type of its own,
    // and any other as an array of it.
    auto* target = static_cast<TupleType*>(getTargetOfReference(tupleType));
    const std::size_t fixedLength = target->fixedLength;
    TypeMapper* fixedMapper = fixedLength ? prependTypeMapping(typeVariable, tupleType, mapper) : mapper;
    const TypeVec elementTypes = getTupleElementTypes(tupleType);
    const std::uint32_t modifiers = getMappedTypeModifiers(mappedType);
    TypeVec newElementTypes;
    PoolVector<std::uint32_t> newElementFlags;
    for (std::size_t i = 0; i < elementTypes.size(); ++i) {
        Type* type = elementTypes[i];
        const std::uint32_t flags = target->elementFlags[i];
        Type* mapped;
        if (i < fixedLength) {
            mapped = instantiateMappedTypeTemplate(mappedType, getStringLiteralType(std::to_string(i)),
                                                   (flags & ElementFlags::Optional) != 0, fixedMapper);
        } else if (flags & ElementFlags::Variadic) {
            mapped = instantiateType(mappedType, prependTypeMapping(typeVariable, type, mapper));
        } else {
            mapped = getElementTypeOfArrayType(
                instantiateType(mappedType, prependTypeMapping(typeVariable, createArrayType(type), mapper)));
            if (!mapped)
                mapped = unknownType;
        }
        newElementTypes.push_back(mapped);
        newElementFlags.push_back((modifiers & MappedTypeModifiers::IncludeOptional) && (flags & ElementFlags::Required)
                                      ? std::uint32_t(ElementFlags::Optional)
                                  : (modifiers & MappedTypeModifiers::ExcludeOptional) &&
                                          (flags & ElementFlags::Optional)
                                      ? std::uint32_t(ElementFlags::Required)
                                      : flags);
    }
    if (contains(newElementTypes, errorType))
        return errorType;
    return createTupleType(newElementTypes, &newElementFlags, getModifiedReadonlyState(target->readonly, modifiers),
                           target->labeledElementDeclarations);
}

Type* Checker::instantiateMappedArrayType(Type* arrayType, MappedType* mappedType, TypeMapper* mapper)
{
    Type* elementType = instantiateMappedTypeTemplate(mappedType, numberType, /*isOptional*/ true, mapper);
    return isErrorTypeOrUnresolved(elementType)
               ? errorType
               : createArrayType(elementType, getModifiedReadonlyState(isReadonlyArrayType(arrayType),
                                                                       getMappedTypeModifiers(mappedType)));
}

Type* Checker::instantiateMappedTypeTemplate(MappedType* type, Type* key, bool isOptional, TypeMapper* mapper)
{
    TypeMapper* templateMapper = appendTypeMapping(mapper, getTypeParameterFromMappedType(type), key);
    auto* target = static_cast<MappedType*>(type->target ? type->target : type);
    Type* propType = instantiateType(getTemplateTypeFromMappedType(target), templateMapper);
    const std::uint32_t modifiers = getMappedTypeModifiers(type);
    if (strictNullChecks && (modifiers & MappedTypeModifiers::IncludeOptional) &&
        !maybeTypeOfKind(propType, TypeFlags::Undefined | TypeFlags::Void))
        return getOptionalType(propType, /*isProperty*/ true);
    if (strictNullChecks && (modifiers & MappedTypeModifiers::ExcludeOptional) && isOptional)
        return removeMissingOrUndefinedType(propType);
    return propType;
}

/// E of { [P in K]: E }[X], with X for P.
Type* Checker::substituteIndexedMappedType(MappedType* objectType, Type* index)
{
    TypeMapper* mapper = makeUnaryTypeMapper(getTypeParameterFromMappedType(objectType), index);
    TypeMapper* templateMapper = combineTypeMappers(objectType->mapper, mapper);
    auto* target = static_cast<MappedType*>(objectType->target ? objectType->target : objectType);
    Type* instantiatedTemplateType = instantiateType(getTemplateTypeFromMappedType(target), templateMapper);
    const bool isOptional =
        getMappedTypeOptionality(objectType) > 0 ||
        (isGenericType(objectType) ? getCombinedMappedTypeOptionality(getModifiersTypeFromMappedType(objectType)) > 0
                                   : couldAccessOptionalProperty(objectType, index));
    return addOptionality(instantiatedTemplateType, /*isProperty*/ true, isOptional);
}

bool Checker::couldAccessOptionalProperty(Type* objectType, Type* indexType)
{
    Type* indexConstraint = getBaseConstraintOfType(indexType);
    if (!indexConstraint)
        return false;
    const SymbolVec properties = getPropertiesOfType(objectType);
    return std::any_of(properties.begin(), properties.end(), [&](Symbol* p) {
        return (p->flags & SymbolFlags::Optional) &&
               isTypeAssignableTo(getLiteralTypeFromProperty(p, TypeFlags::StringOrNumberLiteralOrUnique),
                                  indexConstraint);
    });
}

// ================================================================== conditional types ===

Type* Checker::getConditionalType(ConditionalRoot* root, TypeMapper* mapper, bool forConstraint, Symbol* aliasSymbol,
                                  const TypeVec* aliasTypeArguments)
{
    Type* result = nullptr;
    TypeVec extraTypes;
    int tailCount = 0;
    auto isDeferred = [this](Type* type, bool checkTuples) {
        if (isGenericType(type))
            return true;
        if (!checkTuples || !isTupleType(type))
            return false;
        const TypeVec elements = getTupleElementTypes(type);
        return std::any_of(elements.begin(), elements.end(), [this](Type* t) { return isGenericType(t); });
    };
    // Where the result is another conditional type, go around once more in place of a recursive call.
    auto canTailRecurse = [&](Type* newType, TypeMapper* newMapper) {
        if (!(newType->flags & TypeFlags::Conditional) || !newMapper)
            return false;
        ConditionalRoot* newRoot = static_cast<ConditionalType*>(newType)->root;
        if (!newRoot->outerTypeParameters)
            return false;
        TypeMapper* typeParamMapper = combineTypeMappers(static_cast<ConditionalType*>(newType)->mapper, newMapper);
        TypeVec typeArguments;
        for (Type* t : *newRoot->outerTypeParameters)
            typeArguments.push_back(getMappedType(t, typeParamMapper));
        TypeMapper* newRootMapper = createTypeMapper(*newRoot->outerTypeParameters, &typeArguments);
        Type* newCheckType = newRoot->isDistributive ? getMappedType(newRoot->checkType, newRootMapper) : nullptr;
        if (newCheckType && newCheckType != newRoot->checkType &&
            (newCheckType->flags & (TypeFlags::Union | TypeFlags::Never)))
            return false;
        root = newRoot;
        mapper = newRootMapper;
        aliasSymbol = nullptr;
        if (newRoot->aliasSymbol)
            ++tailCount;
        return true;
    };
    while (true) {
        if (tailCount == 1000) {
            error(currentNode, Diagnostics::Type_instantiation_is_excessively_deep_and_possibly_infinite);
            return errorType;
        }
        Type* checkType = instantiateType(getActualTypeVariable(root->checkType), mapper);
        Type* extendsType = instantiateType(root->extendsType, mapper);
        if (checkType == errorType || extendsType == errorType)
            return errorType;
        if (checkType == wildcardType || extendsType == wildcardType)
            return wildcardType;
        const Node* checkTypeNode = skipTypeParentheses(root->node->expression);
        const Node* extendsTypeNode = skipTypeParentheses(root->node->type);
        // "[T] extends [U]" waits for T and U as "T extends U" does.
        const bool checkTuples = isSimpleTupleType(checkTypeNode) && isSimpleTupleType(extendsTypeNode) &&
                                 checkTypeNode->list.size() == extendsTypeNode->list.size();
        const bool checkTypeDeferred = isDeferred(checkType, checkTuples);
        TypeMapper* combinedMapper = nullptr;
        if (root->inferTypeParameters) {
            InferenceContext* context =
                createInferenceContext(*root->inferTypeParameters, /*signature*/ nullptr, InferenceFlags::None);
            // The constraint of an "infer T extends X" may use type parameters that only the mapper knows.
            if (mapper)
                context->nonFixingMapper = combineTypeMappers(context->nonFixingMapper, mapper);
            if (!checkTypeDeferred)
                // No inferences from constraints: they could resolve a type that must wait.
                inferTypes(context->inferences, checkType, extendsType,
                           InferencePriority::NoConstraints | InferencePriority::AlwaysStrict);
            // The mapper of the inferences is first: an infer type parameter can have a constraint that is not instantiated.
            combinedMapper = mapper ? combineTypeMappers(context->mapper, mapper) : context->mapper;
        }
        Type* inferredExtendsType = combinedMapper ? instantiateType(root->extendsType, combinedMapper) : extendsType;
        if (!checkTypeDeferred && !isDeferred(inferredExtendsType, checkTuples)) {
            // The false branch when the check fails even with "any" for every type parameter.
            if (!(inferredExtendsType->flags & TypeFlags::AnyOrUnknown) &&
                ((checkType->flags & TypeFlags::Any) ||
                 !isTypeAssignableTo(getPermissiveInstantiation(checkType),
                                     getPermissiveInstantiation(inferredExtendsType)))) {
                // "any" takes both branches. So does the constraint of a type variable when a part of it could take the
                // true one.
                if ((checkType->flags & TypeFlags::Any) ||
                    (forConstraint && !(inferredExtendsType->flags & TypeFlags::Never) &&
                     someType(getPermissiveInstantiation(inferredExtendsType),
                              [&](Type* t) { return isTypeAssignableTo(t, getPermissiveInstantiation(checkType)); })))
                    extraTypes.push_back(instantiateType(getTypeFromTypeNode(root->node->initializer),
                                                         combinedMapper ? combinedMapper : mapper));
                Type* whenFalse = getTypeFromTypeNode(root->node->body);
                if (whenFalse->flags & TypeFlags::Conditional) {
                    // A chain "A extends B ? X : C extends D ? Y : Z" is one type.
                    ConditionalRoot* newRoot = static_cast<ConditionalType*>(whenFalse)->root;
                    if (newRoot->node->parent == root->node &&
                        (!newRoot->isDistributive || newRoot->checkType == root->checkType)) {
                        root = newRoot;
                        continue;
                    }
                    if (canTailRecurse(whenFalse, mapper))
                        continue;
                }
                result = instantiateType(whenFalse, mapper);
                break;
            }
            // The true branch when the check succeeds for type parameters without their constraints: else
            // "T extends { x: string } ? 1 : 2" would be decided by the constraint of T alone.
            if ((inferredExtendsType->flags & TypeFlags::AnyOrUnknown) ||
                isTypeAssignableTo(getRestrictiveInstantiation(checkType),
                                   getRestrictiveInstantiation(inferredExtendsType))) {
                Type* whenTrue = getTypeFromTypeNode(root->node->initializer);
                TypeMapper* trueMapper = combinedMapper ? combinedMapper : mapper;
                if (canTailRecurse(whenTrue, trueMapper))
                    continue;
                result = instantiateType(whenTrue, trueMapper);
                break;
            }
        }
        // It cannot be decided yet.
        auto* deferred = arena.make<ConditionalType>();
        createTypeWithId(deferred, TypeFlags::Conditional);
        deferred->root = root;
        deferred->checkType = instantiateType(root->checkType, mapper);
        deferred->extendsType = instantiateType(root->extendsType, mapper);
        deferred->mapper = mapper;
        deferred->combinedMapper = combinedMapper;
        deferred->aliasSymbol = aliasSymbol ? aliasSymbol : root->aliasSymbol;
        deferred->aliasTypeArguments =
            aliasSymbol ? aliasTypeArguments : instantiateTypesOrNull(root->aliasTypeArguments, mapper);
        result = deferred;
        break;
    }
    if (extraTypes.empty())
        return result;
    extraTypes.push_back(result);
    return getUnionType(extraTypes);
}

Type* Checker::getConditionalTypeInstantiation(ConditionalType* type, TypeMapper* mapper, bool forConstraint,
                                               Symbol* aliasSymbol, const TypeVec* aliasTypeArguments)
{
    ConditionalRoot* root = type->root;
    if (!root->outerTypeParameters || root->outerTypeParameters->empty())
        return type;
    TypeVec typeArguments;
    typeArguments.reserve(root->outerTypeParameters->size());
    for (Type* t : *root->outerTypeParameters)
        typeArguments.push_back(getMappedType(t, mapper));
    IdKey key;
    if (forConstraint)
        key.push_back(kConstraintMark);
    key += getTypeListId(&typeArguments) + getAliasId(aliasSymbol, aliasTypeArguments);
    if (!root->instantiations)
        root->instantiations = arena.make<IdMap<Type*>>();
    const auto known = root->instantiations->find(key);
    if (known != root->instantiations->end())
        return known->second;
    TypeMapper* newMapper = createTypeMapper(*root->outerTypeParameters, &typeArguments);
    Type* checkType = root->checkType;
    // "T extends U ? X : Y" with a union for T is the union of the results for each member.
    Type* distributionType = root->isDistributive ? getReducedType(getMappedType(checkType, newMapper)) : nullptr;
    Type* result =
        distributionType && checkType != distributionType &&
                (distributionType->flags & (TypeFlags::Union | TypeFlags::Never))
            ? mapTypeWithAlias(
                  distributionType,
                  [&](Type* t) {
                      return getConditionalType(root, prependTypeMapping(checkType, t, newMapper), forConstraint);
                  },
                  aliasSymbol, aliasTypeArguments)
            : getConditionalType(root, newMapper, forConstraint, aliasSymbol, aliasTypeArguments);
    (*root->instantiations)[std::move(key)] = result;
    return result;
}

Type* Checker::getTrueTypeFromConditionalType(ConditionalType* type)
{
    if (!type->resolvedTrueType)
        type->resolvedTrueType = instantiateType(getTypeFromTypeNode(type->root->node->initializer), type->mapper);
    return type->resolvedTrueType;
}

Type* Checker::getFalseTypeFromConditionalType(ConditionalType* type)
{
    if (!type->resolvedFalseType)
        type->resolvedFalseType = instantiateType(getTypeFromTypeNode(type->root->node->body), type->mapper);
    return type->resolvedFalseType;
}

Type* Checker::getInferTrueTypeFromConditionalType(ConditionalType* type)
{
    if (!type->resolvedInferTrueType)
        type->resolvedInferTrueType =
            type->combinedMapper
                ? instantiateType(getTypeFromTypeNode(type->root->node->initializer), type->combinedMapper)
                : getTrueTypeFromConditionalType(type);
    return type->resolvedInferTrueType;
}

// ================================================================== substitution types ===

Type* Checker::getSubstitutionType(Type* baseType, Type* constraint)
{
    return (constraint->flags & TypeFlags::AnyOrUnknown) || constraint == baseType || (baseType->flags & TypeFlags::Any)
               ? baseType
               : getOrCreateSubstitutionType(baseType, constraint);
}

Type* Checker::getOrCreateSubstitutionType(Type* baseType, Type* constraint)
{
    Type*& slot = substitutionTypes_[std::uint64_t(baseType->id) << 32 | constraint->id];
    if (!slot) {
        auto* type = arena.make<SubstitutionType>();
        createTypeWithId(type, TypeFlags::Substitution);
        type->baseType = baseType;
        type->constraint = constraint;
        slot = type;
    }
    return slot;
}

Type* Checker::getSubstitutionIntersection(SubstitutionType* type)
{
    return isNoInferType(type) ? type->baseType : getIntersectionType({type->constraint, type->baseType});
}

/// NoInfer<T> is a substitution type with the constraint unknown.
bool Checker::isNoInferType(Type* type)
{
    return (type->flags & TypeFlags::Substitution) &&
           (static_cast<SubstitutionType*>(type)->constraint->flags & TypeFlags::Unknown);
}

Type* Checker::getNoInferType(Type* type)
{
    return isNoInferTargetType(type) ? getOrCreateSubstitutionType(type, unknownType) : type;
}

/// A type that could have type variables in it, without a look at the members of objects.
bool Checker::isNoInferTargetType(Type* type)
{
    if (type->flags & TypeFlags::UnionOrIntersection) {
        const TypeVec& types = typesOf(type);
        return std::any_of(types.begin(), types.end(), [this](Type* t) { return isNoInferTargetType(t); });
    }
    if (type->flags & TypeFlags::Substitution)
        return !isNoInferType(type) && isNoInferTargetType(static_cast<SubstitutionType*>(type)->baseType);
    if (type->flags & TypeFlags::Object)
        return !isEmptyAnonymousObjectType(type);
    return (type->flags & (TypeFlags::Instantiable & ~TypeFlags::Substitution)) && !isPatternLiteralType(type);
}

// ================================================================== generic types ===

std::uint32_t Checker::getGenericObjectFlags(Type* type)
{
    if (type->flags & (TypeFlags::UnionOrIntersection | TypeFlags::Substitution)) {
        if (!(type->objectFlags & ObjectFlags::IsGenericTypeComputed)) {
            std::uint32_t flags = 0;
            if (type->flags & TypeFlags::Substitution) {
                flags = getGenericObjectFlags(static_cast<SubstitutionType*>(type)->baseType) |
                        getGenericObjectFlags(static_cast<SubstitutionType*>(type)->constraint);
            } else {
                for (Type* t : typesOf(type))
                    flags |= getGenericObjectFlags(t);
            }
            type->objectFlags |= ObjectFlags::IsGenericTypeComputed | flags;
        }
        return type->objectFlags & ObjectFlags::IsGenericType;
    }
    return ((type->flags & TypeFlags::InstantiableNonPrimitive) || isGenericMappedType(type) || isGenericTupleType(type)
                ? std::uint32_t(ObjectFlags::IsGenericObjectType)
                : 0) |
           ((type->flags & (TypeFlags::InstantiableNonPrimitive | TypeFlags::Index)) || isGenericStringLikeType(type)
                ? std::uint32_t(ObjectFlags::IsGenericIndexType)
                : 0);
}

bool Checker::isGenericObjectType(Type* type)
{
    return (getGenericObjectFlags(type) & ObjectFlags::IsGenericObjectType) != 0;
}

bool Checker::isGenericIndexType(Type* type)
{
    return (getGenericObjectFlags(type) & ObjectFlags::IsGenericIndexType) != 0;
}

bool Checker::isGenericStringLikeType(Type* type)
{
    return (type->flags & (TypeFlags::TemplateLiteral | TypeFlags::StringMapping)) && !isPatternLiteralType(type);
}

// ================================================================== template literal types ===

bool Checker::isPatternLiteralPlaceholderType(Type* type)
{
    if (type->flags & TypeFlags::Intersection) {
        // Placeholders with tags: "string & { brand: 1 }".
        bool seenPlaceholder = false;
        for (Type* t : typesOf(type)) {
            if ((t->flags & (TypeFlags::Literal | TypeFlags::Nullable)) || isPatternLiteralPlaceholderType(t))
                seenPlaceholder = true;
            else if (!(t->flags & TypeFlags::Object))
                return false;
        }
        return seenPlaceholder;
    }
    return (type->flags & (TypeFlags::Any | TypeFlags::String | TypeFlags::Number | TypeFlags::BigInt)) ||
           isPatternLiteralType(type);
}

/// A template literal type or a string mapping without type parameters: a pattern.
bool Checker::isPatternLiteralType(Type* type)
{
    if (type->flags & TypeFlags::TemplateLiteral) {
        const TypeVec& types = static_cast<TemplateLiteralType*>(type)->types;
        return std::all_of(types.begin(), types.end(), [this](Type* t) { return isPatternLiteralPlaceholderType(t); });
    }
    return (type->flags & TypeFlags::StringMapping) &&
           isPatternLiteralPlaceholderType(static_cast<StringMappingType*>(type)->type);
}

static std::string getTemplateStringForType(const Type* type)
{
    if (type->flags & (TypeFlags::StringLiteral | TypeFlags::BigIntLiteral))
        return std::string(str(static_cast<const LiteralType*>(type)->stringValue));
    if (type->flags & TypeFlags::NumberLiteral)
        return numberToString(static_cast<const LiteralType*>(type)->numberValue);
    if (type->flags & TypeFlags::BooleanLiteral)
        return static_cast<const LiteralType*>(type)->booleanValue ? "true" : "false";
    return type->flags & TypeFlags::Null ? "null" : type->flags & TypeFlags::Undefined ? "undefined" : "";
}

Type* Checker::getTemplateLiteralType(const PoolVector<Atom>& texts, const TypeVec& types)
{
    const auto unionAt = std::find_if(types.begin(), types.end(), [](const Type* t) {
        return (t->flags & (TypeFlags::Never | TypeFlags::Union)) != 0;
    });
    if (unionAt != types.end()) {
        if (!checkCrossProductUnionOfTypes(types))
            return errorType;
        const std::size_t unionIndex = std::size_t(unionAt - types.begin());
        return mapType(types[unionIndex], [&](Type* t) {
            TypeVec replaced = types;
            replaced[unionIndex] = t;
            return getTemplateLiteralType(texts, replaced);
        });
    }
    if (contains(types, wildcardType))
        return wildcardType;
    TypeVec newTypes;
    std::vector<std::string> newTexts;
    std::string text(str(texts[0]));
    // A recursive type can double its text at each step.
    constexpr std::size_t kMaxLength = 50000000, kMaxSpans = 100000;
    std::size_t textLength = 0;  // of all in newTexts
    bool tooLarge = false;
    // Literals become text, and a template inside is taken apart; false when a part can be no string.
    std::function<bool(const PoolVector<Atom>&, const TypeVec&)> addSpans = [&](const PoolVector<Atom>& spanTexts,
                                                                                 const TypeVec& spanTypes) {
        for (std::size_t i = 0; i < spanTypes.size(); ++i) {
            Type* t = spanTypes[i];
            if (t->flags & (TypeFlags::Literal | TypeFlags::Null | TypeFlags::Undefined)) {
                text += getTemplateStringForType(t);
                text += str(spanTexts[i + 1]);
            } else if (t->flags & TypeFlags::TemplateLiteral) {
                auto* inner = static_cast<TemplateLiteralType*>(t);
                text += str(inner->texts[0]);
                if (!addSpans(inner->texts, inner->types))
                    return false;
                text += str(spanTexts[i + 1]);
            } else if (isGenericIndexType(t) || isPatternLiteralPlaceholderType(t)) {
                newTypes.push_back(t);
                textLength += text.size();
                newTexts.push_back(combineSurrogatePairs(std::move(text)));
                text = str(spanTexts[i + 1]);
            } else {
                return false;
            }
            if (textLength + text.size() > kMaxLength || newTypes.size() > kMaxSpans) {
                tooLarge = true;
                return false;
            }
        }
        return true;
    };
    if (!addSpans(texts, types)) {
        if (!tooLarge)
            return stringType;
        error(currentNode, Diagnostics::Type_instantiation_is_excessively_deep_and_possibly_infinite);
        return errorType;
    }
    text = combineSurrogatePairs(std::move(text));
    if (newTypes.empty())
        return getStringLiteralType(text);
    newTexts.push_back(text);
    if (std::all_of(newTexts.begin(), newTexts.end(), [](const std::string& t) { return t.empty(); })) {
        if (std::all_of(newTypes.begin(), newTypes.end(),
                        [](const Type* t) { return (t->flags & TypeFlags::String) != 0; }))
            return stringType;
        // The template around a single pattern adds nothing.
        if (newTypes.size() == 1 && isPatternLiteralType(newTypes[0]))
            return newTypes[0];
    }
    PoolVector<Atom> newAtoms;
    IdKey key = getTypeListId(&newTypes);
    for (const std::string& t : newTexts) {
        newAtoms.push_back(intern(t));
        const auto address = std::uint64_t(reinterpret_cast<std::uintptr_t>(newAtoms.back()));
        key += {kTextMark, char32_t(address), char32_t(address >> 32)};
    }
    Type*& slot = templateLiteralTypes_[key];
    if (!slot) {
        auto* type = arena.make<TemplateLiteralType>();
        createTypeWithId(type, TypeFlags::TemplateLiteral);
        type->texts = std::move(newAtoms);
        type->types = std::move(newTypes);
        slot = type;
    }
    return slot;
}

Type* Checker::getStringMappingType(Symbol* symbol, Type* type)
{
    if (type->flags & (TypeFlags::Union | TypeFlags::Never))
        return mapType(type, [&](Type* t) { return getStringMappingType(symbol, t); });
    if (type->flags & TypeFlags::StringLiteral)
        return getStringLiteralType(applyStringMapping(symbol, static_cast<LiteralType*>(type)->stringValue));
    if (type->flags & TypeFlags::TemplateLiteral) {
        PoolVector<Atom> texts = static_cast<TemplateLiteralType*>(type)->texts;
        TypeVec types = static_cast<TemplateLiteralType*>(type)->types;
        const std::string_view name = str(symbol->escapedName);
        if (name == "Uppercase" || name == "Lowercase") {
            for (Atom& t : texts)
                t = applyStringMapping(symbol, t);
            for (Type*& t : types)
                t = getStringMappingType(symbol, t);
        } else if (str(texts[0]).empty()) {
            types[0] = getStringMappingType(symbol, types[0]);
        } else {
            texts[0] = applyStringMapping(symbol, texts[0]);
        }
        return getTemplateLiteralType(texts, types);
    }
    // Uppercase<Uppercase<T>> is Uppercase<T>.
    if ((type->flags & TypeFlags::StringMapping) && symbol == type->symbol)
        return type;
    if ((type->flags & (TypeFlags::Any | TypeFlags::String | TypeFlags::StringMapping)) || isGenericIndexType(type))
        return getStringMappingTypeForGenericType(symbol, type);
    // Of number or bigint: of the text of one.
    if (isPatternLiteralPlaceholderType(type))
        return getStringMappingTypeForGenericType(symbol, getTemplateLiteralType({intern(""), intern("")}, {type}));
    return type;
}

Type* Checker::getStringMappingTypeForGenericType(Symbol* symbol, Type* type)
{
    Type*& slot = stringMappingTypes_[std::uint64_t(symbol->id) << 32 | type->id];
    if (!slot) {
        auto* mapping = arena.make<StringMappingType>();
        createTypeWithId(mapping, TypeFlags::StringMapping);
        mapping->symbol = symbol;
        mapping->type = type;
        slot = mapping;
    }
    return slot;
}

// ================================================================== keyof ===

Type* Checker::createIndexType(Type* type, std::uint32_t indexFlags)
{
    auto* result = arena.make<IndexType>();
    createTypeWithId(result, TypeFlags::Index);
    result->type = type;
    result->indexFlags = indexFlags;
    return result;
}

Type* Checker::getIndexTypeForGenericType(Type* type, std::uint32_t indexFlags)
{
    Type*& slot = indexFlags & IndexFlags::StringsOnly ? type->caches.write().resolvedStringIndexType : type->caches.write().resolvedIndexType;
    if (!slot)
        slot = createIndexType(type, indexFlags & IndexFlags::StringsOnly);
    return slot;
}

/// Whether a member of a union can drop out when its type parameters are known. With a literal of its own for each type
/// parameter, a member that has conflicting literal properties is reduced to never.
bool Checker::isGenericReducibleType(Type* type)
{
    if (type->flags & TypeFlags::Union)
        return (type->objectFlags & ObjectFlags::ContainsIntersections) &&
               std::any_of(typesOf(type).begin(), typesOf(type).end(), [this](Type* t) { return isGenericReducibleType(t); });
    if (!(type->flags & TypeFlags::Intersection))
        return false;
    Type* uniqueFilled = getUniqueLiteralFilledInstantiation(type);
    return getReducedType(uniqueFilled) != uniqueFilled;
}

bool Checker::shouldDeferIndexType(Type* type, std::uint32_t indexFlags)
{
    if ((type->flags & TypeFlags::InstantiableNonPrimitive) || isGenericTupleType(type))
        return true;
    if (isGenericMappedType(type) && getNameTypeFromMappedType(static_cast<MappedType*>(type)))
        return true;
    if ((type->flags & TypeFlags::Union) && !(indexFlags & IndexFlags::NoReducibleCheck) &&
        isGenericReducibleType(type))
        return true;
    return (type->flags & TypeFlags::Intersection) && maybeTypeOfKind(type, TypeFlags::Instantiable) &&
           std::any_of(typesOf(type).begin(), typesOf(type).end(),
                       [this](Type* t) { return isEmptyAnonymousObjectType(t); });
}

Type* Checker::getIndexType(Type* type, std::uint32_t indexFlags)
{
    type = getReducedType(type);
    if (isNoInferType(type))
        return getNoInferType(getIndexType(static_cast<SubstitutionType*>(type)->baseType, indexFlags));
    if (shouldDeferIndexType(type, indexFlags))
        return getIndexTypeForGenericType(type, indexFlags);
    if (type->flags & TypeFlags::UnionOrIntersection) {
        TypeVec types;
        for (Type* t : typesOf(type))
            types.push_back(getIndexType(t, indexFlags));
        return type->flags & TypeFlags::Union ? getIntersectionType(types) : getUnionType(types);
    }
    if (objectFlagsOf(type) & ObjectFlags::Mapped)
        return getIndexTypeForMappedType(static_cast<MappedType*>(type), indexFlags);
    if (type == wildcardType)
        return wildcardType;
    if (type->flags & TypeFlags::Unknown)
        return neverType;
    if (type->flags & (TypeFlags::Any | TypeFlags::Never))
        return stringNumberSymbolType;
    const std::uint32_t include =
        (indexFlags & IndexFlags::NoIndexSignatures ? std::uint32_t(TypeFlags::StringLiteral)
                                                    : std::uint32_t(TypeFlags::StringLike)) |
        (indexFlags & IndexFlags::StringsOnly ? 0 : std::uint32_t(TypeFlags::NumberLike | TypeFlags::ESSymbolLike));
    return getLiteralTypeFromProperties(type, include, /*includeOrigin*/ indexFlags == IndexFlags::None);
}

/// "keyof" of { [P in K]: X } is K, or what the "as" clause makes of it.
Type* Checker::getIndexTypeForMappedType(MappedType* type, std::uint32_t indexFlags)
{
    Type* typeParameter = getTypeParameterFromMappedType(type);
    Type* constraintType = getConstraintTypeFromMappedType(type);
    Type* nameType = getNameTypeFromMappedType(static_cast<MappedType*>(type->target ? type->target : type));
    if (!nameType && !(indexFlags & IndexFlags::NoIndexSignatures))
        return constraintType;
    TypeVec keyTypes;
    auto addMemberForKeyType = [&](Type* keyType) {
        Type* propNameType =
            nameType ? instantiateType(nameType, appendTypeMapping(type->mapper, typeParameter, keyType)) : keyType;
        // As "keyof" gives for an index signature with string keys.
        keyTypes.push_back(propNameType == stringType ? stringOrNumberType : propNameType);
    };
    if (isGenericIndexType(constraintType)) {
        // The members of T in "keyof T" are not known yet, and asking for them here could go in a circle.
        if (isMappedTypeWithKeyofConstraintDeclaration(type))
            return getIndexTypeForGenericType(type, indexFlags);
        forEachType(constraintType, addMemberForKeyType);
    } else if (isMappedTypeWithKeyofConstraintDeclaration(type)) {
        // The keys of T one by one: "string" of an index signature does not take the names in.
        Type* const modifiersType = getApparentType(getModifiersTypeFromMappedType(type));
        const SymbolVec properties = getPropertiesOfType(modifiersType);
        for (Symbol* property : properties)
            addMemberForKeyType(getLiteralTypeFromProperty(property, TypeFlags::StringOrNumberLiteralOrUnique));
        if (modifiersType->flags & TypeFlags::Any)
            addMemberForKeyType(stringType);
        const IndexInfoVec infos = getIndexInfosOfType(modifiersType);
        for (const IndexInfo* info : infos)
            if (!(indexFlags & IndexFlags::StringsOnly) || (info->keyType->flags & (TypeFlags::String | TypeFlags::TemplateLiteral)))
                addMemberForKeyType(info->keyType);
    } else {
        forEachType(getLowerBoundOfKeyType(constraintType), addMemberForKeyType);
    }
    Type* result = getUnionType(keyTypes);
    if (indexFlags & IndexFlags::NoIndexSignatures)
        result = filterType(result, [](Type* t) { return !(t->flags & (TypeFlags::Any | TypeFlags::String)); });
    // With the origin the constraint type has.
    if ((result->flags & TypeFlags::Union) && (constraintType->flags & TypeFlags::Union) &&
        typesOf(result) == typesOf(constraintType))
        return constraintType;
    return result;
}

Type* Checker::getLiteralTypeFromNameNode(Node* name)
{
    if (isPrivateIdentifier(name))
        return neverType;
    if (name->is(Kind::NumericLiteral))
        return getRegularTypeOfLiteralType(checkExpression(name));
    if (name->is(Kind::ComputedPropertyName))
        return getRegularTypeOfLiteralType(checkComputedPropertyName(name));
    if (Atom text = getPropertyNameForPropertyNameNode(name))
        return getStringLiteralType(text);
    if (isExpression(name))
        return getRegularTypeOfLiteralType(checkExpression(name));
    return neverType;
}

Type* Checker::getLiteralTypeFromProperty(Symbol* prop, std::uint32_t include, bool includeNonPublic)
{
    if (includeNonPublic ||
        !(getDeclarationModifierFlagsFromSymbol(prop) & ModifierFlags::NonPublicAccessibilityModifier)) {
        Type* type = getSymbolLinks(getLateBoundSymbol(prop)).property.read().nameType;
        if (!type) {
            if (prop->escapedName == InternalSymbolName::Default)
                type = getStringLiteralType("default");
            else if (Node* name = getNameOfDeclaration(prop->valueDeclaration))
                type = getLiteralTypeFromNameNode(name);
            else if (!isKnownSymbolName(prop->escapedName))
                type = getStringLiteralType(symbolName(prop));
        }
        if (type && (type->flags & include))
            return type;
    }
    return neverType;
}

static bool isKeyTypeIncluded(const Type* keyType, std::uint32_t include)
{
    return (keyType->flags & include) || ((keyType->flags & TypeFlags::Intersection) &&
                                          std::any_of(typesOf(keyType).begin(), typesOf(keyType).end(),
                                                      [&](const Type* t) { return isKeyTypeIncluded(t, include); }));
}

Type* Checker::getLiteralTypeFromProperties(Type* type, std::uint32_t include, bool includeOrigin)
{
    // The origin prints "keyof Foo" in place of the names.
    Type* origin = includeOrigin && ((objectFlagsOf(type) & (ObjectFlags::ClassOrInterface | ObjectFlags::Reference)) ||
                                     type->aliasSymbol)
                       ? createIndexType(type, IndexFlags::None)
                       : nullptr;
    TypeVec types;
    for (Symbol* prop : getPropertiesOfType(type))
        types.push_back(getLiteralTypeFromProperty(prop, include));
    for (const IndexInfo* info : getIndexInfosOfType(type))
        types.push_back(
            info != enumNumberIndexInfo && isKeyTypeIncluded(info->keyType, include)
                ? (info->keyType == stringType && (include & TypeFlags::Number) ? stringOrNumberType : info->keyType)
                : neverType);
    return getUnionType(types, UnionReduction::Literal, nullptr, nullptr, origin);
}

/// Extract<T, string>.
Type* Checker::getExtractStringType(Type* type)
{
    Symbol* extractTypeAlias = getGlobalExtractSymbol();
    if (!extractTypeAlias)
        return stringType;
    const TypeVec typeArguments{type, stringType};
    return getTypeAliasInstantiation(extractTypeAlias, &typeArguments);
}

// ================================================================== indexed access ===

bool Checker::isStringIndexSignatureOnlyType(Type* type)
{
    if (!(type->flags & (TypeFlags::Object | TypeFlags::UnionOrIntersection)))
        return false;
    const auto known = stringIndexSignatureOnlyTypes_.find(type->id);
    if (known != stringIndexSignatureOnlyTypes_.end())
        return known->second;
    bool result;
    if (type->flags & TypeFlags::Object)
        // (Not of a class or an interface: its members may be about to be resolved.)
        result = !(type->objectFlags & (ObjectFlags::ClassOrInterface | ObjectFlags::Reference)) &&
                 !isGenericMappedType(type) && getIndexInfosOfType(type).size() == 1 &&
                 getIndexInfoOfType(type, stringType) && getPropertiesOfType(type).empty();
    else
        result = std::all_of(typesOf(type).begin(), typesOf(type).end(),
                             [this](Type* t) { return isStringIndexSignatureOnlyType(t); });
    stringIndexSignatureOnlyTypes_[type->id] = result;
    return result;
}

/// True when every member of the index type is a number below the limit.
bool Checker::indexTypeLessThan(Type* indexType, int limit)
{
    return everyType(indexType, [&](Type* t) {
        if (!(t->flags & TypeFlags::StringOrNumberLiteral))
            return false;
        const std::string_view name = str(getPropertyNameFromType(t));
        if (!isNumericLiteralName(name))
            return false;
        const double index = stringToNumber(name);
        return index >= 0 && index < limit;
    });
}

Type* Checker::getIndexedAccessType(Type* objectType, Type* indexType, std::uint32_t accessFlags, Node* accessNode,
                                    Symbol* aliasSymbol, const TypeVec* aliasTypeArguments)
{
    Type* type = getIndexedAccessTypeOrUndefined(objectType, indexType, accessFlags, accessNode, aliasSymbol,
                                                 aliasTypeArguments);
    return type ? type : accessNode ? errorType : unknownType;
}

Type* Checker::getIndexedAccessTypeOrUndefined(Type* objectType, Type* indexType, std::uint32_t accessFlags,
                                               Node* accessNode, Symbol* aliasSymbol, const TypeVec* aliasTypeArguments)
{
    if (objectType == wildcardType || indexType == wildcardType)
        return wildcardType;
    objectType = getReducedType(objectType);
    // With a string index signature and nothing else, the result is the type of that signature for any string or number.
    if (isStringIndexSignatureOnlyType(objectType) && !(indexType->flags & TypeFlags::Nullable) &&
        isTypeAssignableToKind(indexType, TypeFlags::String | TypeFlags::Number))
        indexType = stringType;
    // noUncheckedIndexedAccess is about what an expression reads.
    if (noUncheckedIndexedAccess && (accessFlags & AccessFlags::ExpressionPosition))
        accessFlags |= AccessFlags::IncludeUndefined;
    // A generic index type cannot be looked up yet, nor can a generic object type in a type. In an expression the
    // constraint of the object type is good enough, but for the elements of a generic tuple after its fixed ones.
    auto isBeyondFixedElements = [&] {
        return !indexTypeLessThan(indexType,
                                  getTotalFixedElementCount(static_cast<TupleType*>(getTargetOfReference(objectType))));
    };
    const bool isDeferred =
        isGenericIndexType(indexType) ||
        (accessNode && !accessNode->is(Kind::IndexedAccessType)
             ? isGenericTupleType(objectType) && isBeyondFixedElements()
             : (isGenericObjectType(objectType) && !(isTupleType(objectType) && !isBeyondFixedElements())) ||
                   isGenericReducibleType(objectType));
    if (isDeferred) {
        if (objectType->flags & TypeFlags::AnyOrUnknown)
            return objectType;
        const std::uint32_t persistentAccessFlags = accessFlags & AccessFlags::Persistent;
        IdKey key{char32_t(objectType->id), char32_t(indexType->id), char32_t(persistentAccessFlags)};
        key += getAliasId(aliasSymbol, aliasTypeArguments);
        Type*& slot = indexedAccessTypes_[key];
        if (!slot) {
            auto* type = arena.make<IndexedAccessType>();
            createTypeWithId(type, TypeFlags::IndexedAccess);
            type->objectType = objectType;
            type->indexType = indexType;
            type->accessFlags = persistentAccessFlags;
            type->aliasSymbol = aliasSymbol;
            type->aliasTypeArguments = aliasTypeArguments;
            slot = type;
        }
        return slot;
    }
    Type* apparentObjectType = getReducedApparentType(objectType);
    if (!(indexType->flags & TypeFlags::Union) || (indexType->flags & TypeFlags::Boolean))
        return getPropertyTypeForIndexType(objectType, apparentObjectType, indexType, indexType, accessNode,
                                           accessFlags | AccessFlags::CacheSymbol | AccessFlags::ReportDeprecated);
    TypeVec propTypes;
    bool wasMissingProp = false;
    for (Type* t : typesOf(indexType)) {
        Type* propType = getPropertyTypeForIndexType(
            objectType, apparentObjectType, t, indexType, accessNode,
            accessFlags | (wasMissingProp ? std::uint32_t(AccessFlags::SuppressNoImplicitAnyError) : 0));
        if (propType)
            propTypes.push_back(propType);
        else if (!accessNode)
            return nullptr;
        else
            // Go on: the other members of the union may be errors too.
            wasMissingProp = true;
    }
    if (wasMissingProp)
        return nullptr;
    return accessFlags & AccessFlags::Writing
               ? getIntersectionType(propTypes, IntersectionFlags::None, aliasSymbol, aliasTypeArguments)
               : getUnionType(propTypes, UnionReduction::Literal, aliasSymbol, aliasTypeArguments);
}

Type* Checker::getTupleElementTypeOutOfStartCount(Type* type, double index, Type* absentType)
{
    return mapType(type, [&](Type* t) -> Type* {
        Type* restType = getRestTypeOfTupleType(t);
        if (!restType)
            return undefinedType;
        if (absentType && index >= getTotalFixedElementCount(static_cast<TupleType*>(getTargetOfReference(t))))
            return getUnionType({restType, absentType});
        return restType;
    });
}

/// An object literal in a JavaScript file without noImplicitAny: any property may be asked for.
bool Checker::isJSLiteralType(Type* type)
{
    if (noImplicitAny)
        return false;
    if ((type->flags & TypeFlags::Object) && (type->objectFlags & ObjectFlags::JSLiteral))
        return true;
    auto isLiteral = [this](Type* t) { return isJSLiteralType(t); };
    if (type->flags & TypeFlags::Union)
        return std::all_of(typesOf(type).begin(), typesOf(type).end(), isLiteral);
    if (type->flags & TypeFlags::Intersection)
        return std::any_of(typesOf(type).begin(), typesOf(type).end(), isLiteral);
    if (type->flags & TypeFlags::Instantiable) {
        Type* constraint = getResolvedBaseConstraint(type);
        return constraint != type && isJSLiteralType(constraint);
    }
    return false;
}

/// A property that a constructor declares by assigning to it, read inside that constructor: its type comes from the flow.
bool Checker::isAutoPropertyAccessInConstructor(Node* node, Symbol* prop)
{
    const Node* declaration = prop->valueDeclaration;
    const bool isAutoTyped = declaration && declaration->is(Kind::PropertyDeclaration) &&
                             !getEffectiveTypeAnnotationNode(declaration) && !declaration->initializer &&
                             noImplicitAny;
    if (!isConstructorDeclaredProperty(prop) && !(node->expression->is(Kind::ThisKeyword) && isAutoTyped))
        return false;
    const Node* constructor = nullptr;
    for (const Node* d : prop->declarations) {
        const Node* container =
            getThisContainer(d, /*includeArrowFunctions*/ false, /*includeClassComputedPropertyName*/ false);
        if (container && container->is(Kind::Constructor)) {
            constructor = container;
            break;
        }
    }
    return getThisContainer(node, /*includeArrowFunctions*/ true, /*includeClassComputedPropertyName*/ false) ==
           constructor;
}

/// "Did you mean to call 'x.get'?", for an object with a method that takes such a key.
std::string Checker::getSuggestionForNonexistentIndexSignature(Type* objectType, Node* expr, Type* keyedType)
{
    const char* suggestedMethod = isAssignmentTarget(expr) ? "set" : "get";
    Symbol* prop =
        objectType->flags & TypeFlags::Object ? getPropertyOfObjectType(objectType, intern(suggestedMethod)) : nullptr;
    Signature* signature = prop ? getSingleCallSignature(getTypeOfSymbol(prop)) : nullptr;
    if (!signature || getMinArgumentCount(signature) < 1 ||
        !isTypeAssignableTo(keyedType, getTypeAtPosition(signature, 0)))
        return std::string();
    std::string suggestion;
    return tryGetPropertyAccessOrIdentifierToString(expr->expression, suggestion) ? suggestion + "." + suggestedMethod
                                                                                  : suggestedMethod;
}

/// The errors of "object[index]" in an expression when there is no such property and no index signature.
Type* Checker::reportMissingIndexedProperty(Type* objectType, Type* indexType, Type* fullIndexType,
                                            Node* accessExpression, Atom propName, std::uint32_t accessFlags)
{
    const auto literalText = [&] { return getTemplateStringForType(indexType); };
    if ((objectType->flags & TypeFlags::Object) && (objectType->objectFlags & ObjectFlags::ObjectLiteral)) {
        if (noImplicitAny && (indexType->flags & (TypeFlags::StringLiteral | TypeFlags::NumberLiteral))) {
            error(accessExpression, Diagnostics::Property_0_does_not_exist_on_type_1,
                  {literalText(), typeToString(objectType)});
            return undefinedType;
        }
        if (indexType->flags & (TypeFlags::Number | TypeFlags::String)) {
            TypeVec types;
            for (Symbol* property : getPropertiesOfObjectType(objectType))
                types.push_back(getTypeOfSymbol(property));
            types.push_back(undefinedType);
            return getUnionType(types);
        }
    }
    const Symbol* globalProperty =
        objectType->symbol == globalThisSymbol && propName ? globals->get(propName) : nullptr;
    if (globalProperty && (globalProperty->flags & SymbolFlags::BlockScoped)) {
        error(accessExpression, Diagnostics::Property_0_does_not_exist_on_type_1, {propName, typeToString(objectType)});
        return nullptr;
    }
    if (!noImplicitAny || (accessFlags & AccessFlags::SuppressNoImplicitAnyError))
        return nullptr;
    if (propName && objectType->symbol) {
        const Symbol* staticProperty = getPropertyOfType(getTypeOfSymbol(objectType->symbol), propName);
        if (staticProperty && staticProperty->valueDeclaration && isStatic(staticProperty->valueDeclaration)) {
            const std::string typeName = typeToString(objectType);
            error(
                accessExpression,
                Diagnostics::Property_0_does_not_exist_on_type_1_Did_you_mean_to_access_the_static_member_2_instead,
                {propName, typeName, typeName + "[" + std::string(getTextOfNode(accessExpression->initializer)) + "]"});
            return nullptr;
        }
    }
    if (getIndexTypeOfType(objectType, numberType)) {
        error(accessExpression->initializer,
              Diagnostics::Element_implicitly_has_an_any_type_because_index_expression_is_not_of_type_number);
        return nullptr;
    }
    if (const Symbol* suggestion =
            propName ? getSuggestedSymbolForNonexistentPropertyName(str(propName), objectType) : nullptr) {
        error(accessExpression->initializer, Diagnostics::Property_0_does_not_exist_on_type_1_Did_you_mean_2,
              {propName, typeToString(objectType), symbolName(suggestion)});
        return nullptr;
    }
    const std::string method = getSuggestionForNonexistentIndexSignature(objectType, accessExpression, indexType);
    if (!method.empty()) {
        error(accessExpression,
              Diagnostics::
                  Element_implicitly_has_an_any_type_because_type_0_has_no_index_signature_Did_you_mean_to_call_1,
              {typeToString(objectType), method});
        return nullptr;
    }
    const DiagnosticMessageChain* errorInfo = nullptr;
    if (indexType->flags & TypeFlags::EnumLiteral)
        errorInfo = chainDiagnosticMessages(nullptr, Diagnostics::Property_0_does_not_exist_on_type_1,
                                            {"[" + typeToString(indexType) + "]", typeToString(objectType)});
    else if (indexType->flags & TypeFlags::UniqueESSymbol)
        errorInfo = chainDiagnosticMessages(
            nullptr, Diagnostics::Property_0_does_not_exist_on_type_1,
            {"[" + getFullyQualifiedName(indexType->symbol, accessExpression) + "]", typeToString(objectType)});
    else if (indexType->flags & (TypeFlags::StringLiteral | TypeFlags::NumberLiteral))
        errorInfo = chainDiagnosticMessages(nullptr, Diagnostics::Property_0_does_not_exist_on_type_1,
                                            {literalText(), typeToString(objectType)});
    else if (indexType->flags & (TypeFlags::Number | TypeFlags::String))
        errorInfo = chainDiagnosticMessages(
            nullptr, Diagnostics::No_index_signature_with_a_parameter_of_type_0_was_found_on_type_1,
            {typeToString(indexType), typeToString(objectType)});
    errorInfo = chainDiagnosticMessages(
        errorInfo,
        Diagnostics::Element_implicitly_has_an_any_type_because_expression_of_type_0_can_t_be_used_to_index_type_1,
        {typeToString(fullIndexType), typeToString(objectType)});
    addDiagnostic(createDiagnosticForNodeFromMessageChain(accessExpression, errorInfo));
    return nullptr;
}

Type* Checker::getPropertyTypeForIndexType(Type* originalObjectType, Type* objectType, Type* indexType,
                                           Type* fullIndexType, Node* accessNode, std::uint32_t accessFlags)
{
    Node* accessExpression = accessNode && accessNode->is(Kind::ElementAccessExpression) ? accessNode : nullptr;
    Atom propName = nullptr;
    if (!accessNode || !isPrivateIdentifier(accessNode))
        propName = indexType->flags & TypeFlags::StringOrNumberLiteralOrUnique ? getPropertyNameFromType(indexType)
                   : accessNode && isPropertyName(accessNode) ? getPropertyNameForPropertyNameNode(accessNode)
                                                              : nullptr;
    auto errorIfWritingToReadonlyIndex = [&](const IndexInfo* indexInfo) {
        if (indexInfo && indexInfo->isReadonly && accessExpression &&
            (isAssignmentTarget(accessExpression) || isDeleteTarget(accessExpression)))
            error(accessExpression, Diagnostics::Index_signature_in_type_0_only_permits_reading,
                  {typeToString(objectType)});
    };
    if (propName) {
        if (accessFlags & AccessFlags::Contextual) {
            Type* type = getTypeOfPropertyOfContextualType(objectType, propName);
            return type ? type : anyType;
        }
        if (Symbol* prop = getPropertyOfType(objectType, propName)) {
            if (accessExpression) {
                markPropertyAsReferenced(prop, accessExpression,
                                         isSelfTypeAccess(accessExpression->expression, objectType->symbol));
                if (isAssignmentToReadonlyEntity(accessExpression, prop, getAssignmentTargetKind(accessExpression))) {
                    error(accessExpression->initializer,
                          Diagnostics::Cannot_assign_to_0_because_it_is_a_read_only_property, {symbolToString(prop)});
                    return nullptr;
                }
                if (accessFlags & AccessFlags::CacheSymbol)
                    getNodeLinks(accessNode).resolvedSymbol = prop;
                if (isAutoPropertyAccessInConstructor(accessExpression, prop))
                    return autoType;
            }
            Type* propType = accessFlags & AccessFlags::Writing ? getWriteTypeOfSymbol(prop) : getTypeOfSymbol(prop);
            if (accessExpression && getAssignmentTargetKind(accessExpression) != AssignmentKind::Definite)
                return getFlowTypeOfReference(accessExpression, propType);
            if (accessNode && accessNode->is(Kind::IndexedAccessType) && containsMissingType(propType))
                return getUnionType({propType, undefinedType});
            return propType;
        }
        if (everyType(objectType, [this](Type* t) { return isTupleType(t); }) && isNumericLiteralName(str(propName))) {
            const double index = stringToNumber(str(propName));
            if (accessNode && !(accessFlags & AccessFlags::AllowMissing) && everyType(objectType, [this](Type* t) {
                    return !(static_cast<TupleType*>(getTargetOfReference(t))->combinedFlags & ElementFlags::Variable);
                })) {
                Node* indexNode = getIndexNodeForAccessExpression(accessNode);
                if (isTupleType(objectType)) {
                    if (index < 0) {
                        error(indexNode, Diagnostics::A_tuple_type_cannot_be_indexed_with_a_negative_value);
                        return undefinedType;
                    }
                    error(indexNode, Diagnostics::Tuple_type_0_of_length_1_has_no_element_at_index_2,
                          {typeToString(objectType), getTypeReferenceArity(objectType), propName});
                } else {
                    error(indexNode, Diagnostics::Property_0_does_not_exist_on_type_1,
                          {propName, typeToString(objectType)});
                }
            }
            if (index >= 0) {
                errorIfWritingToReadonlyIndex(getIndexInfoOfType(objectType, numberType));
                return getTupleElementTypeOutOfStartCount(
                    objectType, index, accessFlags & AccessFlags::IncludeUndefined ? missingType : nullptr);
            }
        }
    }
    if (!(indexType->flags & TypeFlags::Nullable) &&
        isTypeAssignableToKind(indexType, TypeFlags::StringLike | TypeFlags::NumberLike | TypeFlags::ESSymbolLike)) {
        if (objectType->flags & (TypeFlags::Any | TypeFlags::Never))
            return objectType;
        // Where no index signature takes the key, the one for strings does: even for a symbol.
        IndexInfo* indexInfo = getApplicableIndexInfo(objectType, indexType);
        if (!indexInfo)
            indexInfo = getIndexInfoOfType(objectType, stringType);
        if (indexInfo) {
            if ((accessFlags & AccessFlags::NoIndexSignatures) && indexInfo->keyType != numberType) {
                if (accessExpression) {
                    if (accessFlags & AccessFlags::Writing)
                        error(accessExpression, Diagnostics::Type_0_is_generic_and_can_only_be_indexed_for_reading,
                              {typeToString(originalObjectType)});
                    else
                        error(accessExpression, Diagnostics::Type_0_cannot_be_used_to_index_type_1,
                              {typeToString(indexType), typeToString(originalObjectType)});
                }
                return nullptr;
            }
            if (accessNode && indexInfo->keyType == stringType &&
                !isTypeAssignableToKind(indexType, TypeFlags::String | TypeFlags::Number)) {
                error(getIndexNodeForAccessExpression(accessNode), Diagnostics::Type_0_cannot_be_used_as_an_index_type,
                      {typeToString(indexType)});
                return accessFlags & AccessFlags::IncludeUndefined ? getUnionType({indexInfo->type, missingType})
                                                                   : indexInfo->type;
            }
            errorIfWritingToReadonlyIndex(indexInfo);
            // E[E.A] of an enum is never undefined.
            const bool isEnumByItsOwnMember =
                objectType->symbol &&
                (objectType->symbol->flags & (SymbolFlags::RegularEnum | SymbolFlags::ConstEnum)) &&
                indexType->symbol && (indexType->flags & TypeFlags::EnumLiteral) &&
                getParentOfSymbol(indexType->symbol) == objectType->symbol;
            return (accessFlags & AccessFlags::IncludeUndefined) && !isEnumByItsOwnMember
                       ? getUnionType({indexInfo->type, missingType})
                       : indexInfo->type;
        }
        if (indexType->flags & TypeFlags::Never)
            return neverType;
        if (isJSLiteralType(objectType))
            return anyType;
        const bool isConstEnumObject = (objectFlagsOf(objectType) & ObjectFlags::Anonymous) && objectType->symbol &&
                                       (objectType->symbol->flags & SymbolFlags::ConstEnum);
        if (accessExpression && !isConstEnumObject)
            return reportMissingIndexedProperty(objectType, indexType, fullIndexType, accessExpression, propName,
                                                accessFlags);
    }
    if ((accessFlags & AccessFlags::AllowMissing) && (objectFlagsOf(objectType) & ObjectFlags::ObjectLiteral))
        return undefinedType;
    if (isJSLiteralType(objectType))
        return anyType;
    if (accessNode) {
        Node* indexNode = getIndexNodeForAccessExpression(accessNode);
        if (!indexNode->is(Kind::BigIntLiteral) &&
            (indexType->flags & (TypeFlags::StringLiteral | TypeFlags::NumberLiteral)))
            error(indexNode, Diagnostics::Property_0_does_not_exist_on_type_1,
                  {getTemplateStringForType(indexType), typeToString(objectType)});
        else if (indexType->flags & (TypeFlags::String | TypeFlags::Number))
            error(indexNode, Diagnostics::Type_0_has_no_matching_index_signature_for_type_1,
                  {typeToString(objectType), typeToString(indexType)});
        else
            error(indexNode, Diagnostics::Type_0_cannot_be_used_as_an_index_type,
                  {indexNode->is(Kind::BigIntLiteral) ? std::string("bigint") : typeToString(indexType)});
    }
    return indexType->flags & TypeFlags::Any ? indexType : nullptr;
}

// ================================================================== simplification ===

/// The type variable without what a conditional type around it says about it.
Type* Checker::getActualTypeVariable(Type* type)
{
    if (type->flags & TypeFlags::Substitution)
        return getActualTypeVariable(static_cast<SubstitutionType*>(type)->baseType);
    if (type->flags & TypeFlags::IndexedAccess) {
        auto* access = static_cast<IndexedAccessType*>(type);
        Type* objectType = getActualTypeVariable(access->objectType);
        Type* indexType = getActualTypeVariable(access->indexType);
        if (objectType != access->objectType || indexType != access->indexType)
            return getIndexedAccessType(objectType, indexType);
    }
    return getNonDistributedTypeParameter(type);
}

Type* Checker::getSimplifiedType(Type* type, bool writing)
{
    if (type->flags & TypeFlags::IndexedAccess)
        return getSimplifiedIndexedAccessType(static_cast<IndexedAccessType*>(type), writing);
    if (type->flags & TypeFlags::Conditional)
        return getSimplifiedConditionalType(static_cast<ConditionalType*>(type), writing);
    if (type->flags & TypeFlags::Index)
        return getSimplifiedIndexType(static_cast<IndexType*>(type));
    return type;
}

Type* Checker::getSimplifiedTypeOrConstraint(Type* type)
{
    Type* simplified = getSimplifiedType(type, /*writing*/ false);
    return simplified != type ? simplified : getConstraintOfType(type);
}

Type* Checker::getSimplifiedIndexType(IndexType* type)
{
    if (isGenericMappedType(type->type)) {
        auto* mappedType = static_cast<MappedType*>(type->type);
        if (getNameTypeFromMappedType(mappedType) && !isMappedTypeWithKeyofConstraintDeclaration(mappedType))
            return getIndexTypeForMappedType(mappedType, IndexFlags::None);
    }
    return type;
}

Type* Checker::getSimplifiedIndexedAccessType(IndexedAccessType* type, bool writing)
{
    Type*& cache = writing ? type->simplifiedForWriting : type->simplifiedForReading;
    if (!cache) {
        cache = type;
        Type* const result = getSimplifiedIndexedAccessTypeWorker(type, writing);
        // (The result can be a union with the type itself in it.)
        if (result != type)
            cache = removeType(result, type);
    }
    return cache;
}

Type* Checker::getSimplifiedIndexedAccessTypeWorker(IndexedAccessType* type, bool writing)
{
    // The object type first: in { [P in T]: { [Q in U]: number } }[T][U] it is an indexed access itself.
    Type* objectType = getSimplifiedType(type->objectType, writing);
    Type* indexType = getSimplifiedType(type->indexType, writing);
    // T[A | B] is T[A] | T[B], and T[A] & T[B] to write to.
    if (indexType->flags & TypeFlags::Union) {
        TypeVec types;
        for (Type* t : typesOf(indexType))
            types.push_back(getSimplifiedType(getIndexedAccessType(objectType, t), writing));
        return writing ? getIntersectionType(types) : getUnionType(types);
    }
    // Not while the index type can still become a union.
    if (!(indexType->flags & TypeFlags::Instantiable) &&
        ((objectType->flags & TypeFlags::Union) ||
         ((objectType->flags & TypeFlags::Intersection) && !shouldDeferIndexType(objectType)))) {
        // (T | U)[K] is T[K] | U[K], and T[K] & U[K] to write to; (T & U)[K] is T[K] & U[K].
        TypeVec types;
        for (Type* t : typesOf(objectType))
            types.push_back(getSimplifiedType(getIndexedAccessType(t, indexType), writing));
        return (objectType->flags & TypeFlags::Intersection) || writing ? getIntersectionType(types)
                                                                                : getUnionType(types);
    }
    // A number that is no fixed element of a generic tuple: any of the elements after those, or of all for "number".
    if (isGenericTupleType(objectType) && (indexType->flags & TypeFlags::NumberLike)) {
        Type* elementType = getElementTypeOfSliceOfTupleType(
            objectType,
            indexType->flags & TypeFlags::Number
                ? 0
                : int(static_cast<TupleType*>(getTargetOfReference(objectType))->fixedLength),
            /*endSkipCount*/ 0, writing);
        if (elementType)
            return elementType;
    }
    // { [P in K]: E }[X] is E with X for P.
    if (isGenericMappedType(objectType) &&
        getMappedTypeNameTypeKind(static_cast<MappedType*>(objectType)) != MappedTypeNameTypeKind::Remapping)
        return mapType(substituteIndexedMappedType(static_cast<MappedType*>(objectType), type->indexType),
                               [&](Type* t) { return getSimplifiedType(t, writing); });
    return type;
}

bool Checker::isIntersectionEmpty(Type* type1, Type* type2)
{
    return (getUnionType({getIntersectionType({type1, type2}), neverType})->flags & TypeFlags::Never) != 0;
}

/// "T extends U ? T : never" and "T extends U ? never : T", where the check is decided for every T.
Type* Checker::getSimplifiedConditionalType(ConditionalType* type, bool writing)
{
    Type* checkType = type->checkType;
    Type* extendsType = type->extendsType;
    Type* whenTrue = getTrueTypeFromConditionalType(type);
    Type* whenFalse = getFalseTypeFromConditionalType(type);
    auto isAlwaysTrue = [&] {
        return isTypeAssignableTo(getRestrictiveInstantiation(checkType), getRestrictiveInstantiation(extendsType));
    };
    if ((whenFalse->flags & TypeFlags::Never) && getActualTypeVariable(whenTrue) == getActualTypeVariable(checkType)) {
        if ((checkType->flags & TypeFlags::Any) || isAlwaysTrue())
            return getSimplifiedType(whenTrue, writing);
        if (isIntersectionEmpty(checkType, extendsType))
            return neverType;
    } else if ((whenTrue->flags & TypeFlags::Never) &&
               getActualTypeVariable(whenFalse) == getActualTypeVariable(checkType)) {
        if (!(checkType->flags & TypeFlags::Any) && isAlwaysTrue())
            return neverType;
        if ((checkType->flags & TypeFlags::Any) || isIntersectionEmpty(checkType, extendsType))
            return getSimplifiedType(whenFalse, writing);
    }
    return type;
}

// ================================================================== spreads ===

bool Checker::isValidSpreadType(Type* type)
{
    Type* t = removeDefinitelyFalsyTypes(mapType(type, [this](Type* u) { return getBaseConstraintOrType(u); }));
    return (t->flags &
            (TypeFlags::Any | TypeFlags::NonPrimitive | TypeFlags::Object | TypeFlags::InstantiableNonPrimitive)) ||
           ((t->flags & TypeFlags::UnionOrIntersection) &&
            std::all_of(typesOf(t).begin(), typesOf(t).end(), [this](Type* u) { return isValidSpreadType(u); }));
}

bool Checker::spreadsIntoEmptyObject(Type* type)
{
    return isEmptyObjectType(type) ||
           (type->flags & (TypeFlags::Null | TypeFlags::Undefined | TypeFlags::BooleanLike | TypeFlags::NumberLike |
                           TypeFlags::BigIntLike | TypeFlags::StringLike | TypeFlags::EnumLike |
                           TypeFlags::NonPrimitive | TypeFlags::Index));
}

/// Of { a: number } | {} | undefined makes { a?: number }: what "...(x && { a: 1 })" spreads.
Type* Checker::mergeUnionOfObjectAndEmptyObject(Type* type, bool readonly)
{
    if (!(type->flags & TypeFlags::Union))
        return type;
    Type* firstType = nullptr;
    for (Type* t : typesOf(type))
        if (!spreadsIntoEmptyObject(t)) {
            if (firstType)
                return type;
            firstType = t;
        }
    if (!firstType) {
        for (Type* t : typesOf(type))
            if (isEmptyObjectType(t))
                return t;
        return emptyObjectType;
    }
    SymbolTable* members = createSymbolTable();
    for (Symbol* prop : getPropertiesOfType(firstType)) {
        if ((getDeclarationModifierFlagsFromSymbol(prop) & (ModifierFlags::Private | ModifierFlags::Protected)) ||
            !isSpreadableProperty(prop))
            continue;
        Symbol* result = createSymbol(SymbolFlags::Property | SymbolFlags::Optional, prop->escapedName,
                                      (isLateSymbol(prop) ? std::uint32_t(CheckFlags::Late) : 0) |
                                          (readonly ? std::uint32_t(CheckFlags::Readonly) : 0));
        Type* propType =
            isSetonlyAccessor(prop) ? undefinedType : addOptionality(getTypeOfSymbol(prop), /*isProperty*/ true);
        SymbolLinks& links = getSymbolLinks(result);
        links.type = propType;
        result->declarations = prop->declarations;
        links.setNameType(getSymbolLinks(prop).property.read().nameType);
        links.property.write().syntheticOrigin = prop;
        members->set(prop->escapedName, result);
    }
    ObjectType* spread = createAnonymousType(firstType->symbol, members, {}, {}, getIndexInfosOfType(firstType));
    spread->objectFlags |= ObjectFlags::ObjectLiteral | ObjectFlags::ContainsObjectOrArrayLiteral;
    return spread;
}

Symbol* Checker::getSpreadSymbol(Symbol* prop, bool readonly)
{
    if (!isSetonlyAccessor(prop) && readonly == isReadonlySymbol(prop))
        return prop;
    Symbol* result = createSymbol(SymbolFlags::Property | (prop->flags & SymbolFlags::Optional), prop->escapedName,
                                  (isLateSymbol(prop) ? std::uint32_t(CheckFlags::Late) : 0) |
                                      (readonly ? std::uint32_t(CheckFlags::Readonly) : 0));
    Type* type = isSetonlyAccessor(prop) ? undefinedType : getTypeOfSymbol(prop);
    SymbolLinks& links = getSymbolLinks(result);
    links.type = type;
    result->declarations = prop->declarations;
    links.setNameType(getSymbolLinks(prop).property.read().nameType);
    links.property.write().syntheticOrigin = prop;
    return result;
}

/// The index signatures that both types have.
IndexInfoVec Checker::getUnionSpreadIndexInfos(Type* left, Type* right)
{
    IndexInfoVec result;
    for (const IndexInfo* info : IndexInfoVec(getIndexInfosOfType(left)))
        if (const IndexInfo* other = getIndexInfoOfType(right, info->keyType))
            result.push_back(createIndexInfo(info->keyType, getUnionType({info->type, other->type}),
                                             info->isReadonly || other->isReadonly));
    return result;
}

Type* Checker::getSpreadType(Type* left, Type* right, Symbol* symbol, std::uint32_t objectFlags, bool readonly)
{
    if ((left->flags | right->flags) & TypeFlags::Any)
        return anyType;
    if ((left->flags | right->flags) & TypeFlags::Unknown)
        return unknownType;
    if (left->flags & TypeFlags::Never)
        return right;
    if (right->flags & TypeFlags::Never)
        return left;
    left = mergeUnionOfObjectAndEmptyObject(left, readonly);
    if (left->flags & TypeFlags::Union)
        return checkCrossProductUnionOfTypes({left, right})
                   ? mapType(left, [&](Type* t) { return getSpreadType(t, right, symbol, objectFlags, readonly); })
                   : errorType;
    right = mergeUnionOfObjectAndEmptyObject(right, readonly);
    if (right->flags & TypeFlags::Union)
        return checkCrossProductUnionOfTypes({left, right})
                   ? mapType(right, [&](Type* t) { return getSpreadType(left, t, symbol, objectFlags, readonly); })
                   : errorType;
    if (right->flags & (TypeFlags::BooleanLike | TypeFlags::NumberLike | TypeFlags::BigIntLike | TypeFlags::StringLike |
                        TypeFlags::EnumLike | TypeFlags::NonPrimitive | TypeFlags::Index))
        return left;
    if (isGenericObjectType(left) || isGenericObjectType(right)) {
        if (isEmptyObjectType(left))
            return right;
        // T & { a: string } with { b: string } spread after it is T & { a: string, b: string }.
        if (left->flags & TypeFlags::Intersection) {
            auto isNonGenericObjectType = [this](Type* t) {
                return (t->flags & TypeFlags::Object) && !isGenericMappedType(t);
            };
            TypeVec types = typesOf(left);
            if (isNonGenericObjectType(types.back()) && isNonGenericObjectType(right)) {
                types.back() = getSpreadType(types.back(), right, symbol, objectFlags, readonly);
                return getIntersectionType(types);
            }
        }
        return getIntersectionType({left, right});
    }
    SymbolTable* members = createSymbolTable();
    std::unordered_set<Atom> skippedPrivateMembers;
    IndexInfoVec indexInfos =
        left == emptyObjectType ? getIndexInfosOfType(right) : getUnionSpreadIndexInfos(left, right);
    for (Symbol* rightProp : getPropertiesOfType(right)) {
        if (getDeclarationModifierFlagsFromSymbol(rightProp) & (ModifierFlags::Private | ModifierFlags::Protected))
            skippedPrivateMembers.insert(rightProp->escapedName);
        else if (isSpreadableProperty(rightProp))
            members->set(rightProp->escapedName, getSpreadSymbol(rightProp, readonly));
    }
    for (Symbol* leftProp : getPropertiesOfType(left)) {
        if (skippedPrivateMembers.count(leftProp->escapedName) || !isSpreadableProperty(leftProp))
            continue;
        Symbol* rightProp = members->get(leftProp->escapedName);
        if (!rightProp) {
            members->set(leftProp->escapedName, getSpreadSymbol(leftProp, readonly));
            continue;
        }
        Type* rightType = getTypeOfSymbol(rightProp);
        if (!(rightProp->flags & SymbolFlags::Optional))
            continue;
        // The one on the right may be missing: then the one on the left stays.
        Symbol* result =
            createSymbol(SymbolFlags::Property | (leftProp->flags & SymbolFlags::Optional), leftProp->escapedName);
        Type* leftType = getTypeOfSymbol(leftProp);
        Type* rightTypeWithoutUndefined = removeMissingOrUndefinedType(rightType);
        // Equal types are common, and a union of large unions costs a lot.
        Type* type = removeMissingOrUndefinedType(leftType) == rightTypeWithoutUndefined
                         ? leftType
                         : getUnionType({leftType, rightTypeWithoutUndefined}, UnionReduction::Subtype);
        SymbolLinks& links = getSymbolLinks(result);
        links.type = type;
        links.writeExtra().leftSpread = leftProp;
        links.writeExtra().rightSpread = rightProp;
        links.setNameType(getSymbolLinks(leftProp).property.read().nameType);
        result->declarations = leftProp->declarations;
        result->declarations.insert(result->declarations.end(), rightProp->declarations.begin(),
                                    rightProp->declarations.end());
        members->set(leftProp->escapedName, result);
    }
    for (IndexInfo*& info : indexInfos)
        if (info->isReadonly != readonly)
            info = createIndexInfo(info->keyType, info->type, readonly, info->declaration, info->components);
    ObjectType* spread = createAnonymousType(symbol, members, {}, {}, std::move(indexInfos));
    spread->objectFlags |= ObjectFlags::ObjectLiteral | ObjectFlags::ContainsObjectOrArrayLiteral |
                           ObjectFlags::ContainsSpread | objectFlags;
    return spread;
}

// ================================================================== over the members of a union ===

/// The union of what "mapper" gives for each member. Null for a member leaves it out; null when all are left out.
Type* Checker::mapType(Type* type, FunctionRef<Type*(Type*)> mapper, bool noReductions)
{
    if (type->flags & TypeFlags::Never)
        return type;
    if (!(type->flags & TypeFlags::Union))
        return mapper(type);
    const Type* origin = static_cast<UnionType*>(type)->origin;
    const TypeVec& types = origin && (origin->flags & TypeFlags::Union) ? typesOf(origin) : typesOf(type);
    TypeVec mappedTypes;
    bool changed = false;
    for (Type* t : types) {
        Type* mapped = t->flags & TypeFlags::Union ? mapType(t, mapper, noReductions) : mapper(t);
        changed = changed || t != mapped;
        if (mapped)
            mappedTypes.push_back(mapped);
    }
    if (!changed)
        return type;
    return mappedTypes.empty()
               ? nullptr
               : getUnionType(mappedTypes, noReductions ? UnionReduction::None : UnionReduction::Literal);
}

Type* Checker::mapTypeWithAlias(Type* type, FunctionRef<Type*(Type*)> mapper, Symbol* aliasSymbol,
                                const TypeVec* aliasTypeArguments)
{
    if (!(type->flags & TypeFlags::Union) || !aliasSymbol)
        return mapType(type, mapper);
    TypeVec types;
    for (Type* t : typesOf(type))
        types.push_back(mapper(t));
    return getUnionType(types, UnionReduction::Literal, aliasSymbol, aliasTypeArguments);
}

Type* Checker::filterType(Type* type, FunctionRef<bool(Type*)> test)
{
    if (!(type->flags & TypeFlags::Union))
        return (type->flags & TypeFlags::Never) || test(type) ? type : neverType;
    const TypeVec& types = typesOf(type);
    TypeVec filtered;
    for (Type* t : types)
        if (test(t))
            filtered.push_back(t);
    if (filtered.size() == types.size())
        return type;
    const Type* origin = static_cast<UnionType*>(type)->origin;
    Type* newOrigin = nullptr;
    if (origin && (origin->flags & TypeFlags::Union)) {
        // The names in the union stay when the types that went were not in the named unions.
        const TypeVec& originTypes = typesOf(origin);
        TypeVec originFiltered;
        for (Type* t : originTypes)
            if ((t->flags & TypeFlags::Union) || test(t))
                originFiltered.push_back(t);
        if (originTypes.size() - originFiltered.size() == types.size() - filtered.size()) {
            if (originFiltered.size() == 1)
                return originFiltered[0];
            newOrigin = createOriginUnionOrIntersectionType(TypeFlags::Union, std::move(originFiltered));
        }
    }
    return getUnionTypeFromSortedList(
        std::move(filtered), type->objectFlags & (ObjectFlags::PrimitiveUnion | ObjectFlags::ContainsIntersections),
        nullptr, nullptr, newOrigin);
}

Type* Checker::removeType(Type* type, Type* targetType)
{
    return filterType(type, [&](Type* t) { return t != targetType; });
}

bool Checker::someType(Type* type, FunctionRef<bool(Type*)> test)
{
    if (!(type->flags & TypeFlags::Union))
        return test(type);
    for (Type* t : typesOf(type))
        if (test(t))
            return true;
    return false;
}

bool Checker::everyType(Type* type, FunctionRef<bool(Type*)> test)
{
    if (!(type->flags & TypeFlags::Union))
        return test(type);
    for (Type* t : typesOf(type))
        if (!test(t))
            return false;
    return true;
}

bool Checker::everyContainedType(Type* type, FunctionRef<bool(Type*)> test)
{
    if (!(type->flags & TypeFlags::UnionOrIntersection))
        return test(type);
    for (Type* t : typesOf(type))
        if (!test(t))
            return false;
    return true;
}

void Checker::forEachType(Type* type, FunctionRef<void(Type*)> action)
{
    if (!(type->flags & TypeFlags::Union)) {
        action(type);
        return;
    }
    for (Type* t : typesOf(type))
        action(t);
}

int Checker::countTypes(Type* type)
{
    return type->flags & TypeFlags::Union ? int(typesOf(type).size()) : 1;
}

Type* Checker::extractTypesOfKind(Type* type, std::uint32_t kind)
{
    return filterType(type, [&](Type* t) { return (t->flags & kind) != 0; });
}

bool Checker::maybeTypeOfKind(Type* type, std::uint32_t kind)
{
    if (type->flags & kind)
        return true;
    if (type->flags & TypeFlags::UnionOrIntersection)
        for (Type* t : typesOf(type))
            if (maybeTypeOfKind(t, kind))
                return true;
    return false;
}

bool Checker::isTypeAssignableToKind(Type* source, std::uint32_t kind, bool strict)
{
    if (source->flags & kind)
        return true;
    if (strict &&
        (source->flags & (TypeFlags::AnyOrUnknown | TypeFlags::Void | TypeFlags::Undefined | TypeFlags::Null)))
        return false;
    return ((kind & TypeFlags::NumberLike) && isTypeAssignableTo(source, numberType)) ||
           ((kind & TypeFlags::BigIntLike) && isTypeAssignableTo(source, bigintType)) ||
           ((kind & TypeFlags::StringLike) && isTypeAssignableTo(source, stringType)) ||
           ((kind & TypeFlags::BooleanLike) && isTypeAssignableTo(source, booleanType)) ||
           ((kind & TypeFlags::Void) && isTypeAssignableTo(source, voidType)) ||
           ((kind & TypeFlags::Never) && isTypeAssignableTo(source, neverType)) ||
           ((kind & TypeFlags::Null) && isTypeAssignableTo(source, nullType)) ||
           ((kind & TypeFlags::Undefined) && isTypeAssignableTo(source, undefinedType)) ||
           ((kind & TypeFlags::ESSymbol) && isTypeAssignableTo(source, esSymbolType)) ||
           ((kind & TypeFlags::NonPrimitive) && isTypeAssignableTo(source, nonPrimitiveType));
}

bool Checker::allTypesAssignableToKind(Type* source, std::uint32_t kind, bool strict)
{
    return everyType(source, [&](Type* t) { return isTypeAssignableToKind(t, kind, strict); });
}

}  // namespace tsc
}  // namespace internal
}  // namespace script
