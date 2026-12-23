// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0
// Members of Checker that only inference.cpp uses, but for the first group.

// ---- for the other parts too ----
/// The type a parameter has for who calls: with undefined when it may be left out.
Type* getTypeOfParameter(Symbol* symbol);
/// The name of an element of a rest parameter: that of its label "declaration" when it has one, else one that is made of
/// the parameter's name and "index".
Atom getTupleElementLabel(Node* declaration, int index, std::uint32_t elementFlags, Symbol* restSymbol);

// ---- inference ----
/// Reverse mapped types by the ids of the source, the mapped type and its constraint.
struct ReverseMappedKey
{
    std::uint32_t source = 0, target = 0, constraint = 0;
    bool operator==(const ReverseMappedKey& o) const noexcept
    {
        return source == o.source && target == o.target && constraint == o.constraint;
    }
};
struct ReverseMappedKeyHash
{
    std::size_t operator()(const ReverseMappedKey& k) const noexcept
    {
        return ((std::size_t(k.source) * 0x9E3779B97F4A7C15ull) ^ k.target) * 0x9E3779B97F4A7C15ull ^ k.constraint;
    }
};
std::unordered_map<ReverseMappedKey, Type*, ReverseMappedKeyHash> reverseHomomorphicMappedCache, reverseMappedCache;
TypeVec reverseMappedSourceStack, reverseMappedTargetStack;
unsigned reverseExpandingFlags = 0;  ///< 1: the source grows without end, 2: the target does
bool isPartiallyInferableType(Type* type);
Type* createReverseMappedType(Type* source, MappedType* target, IndexType* constraint);
Type* inferReverseMappedType(Type* source, MappedType* target, IndexType* constraint);
Type* inferReverseMappedTypeWorker(Type* source, MappedType* target, IndexType* constraint);
Type* getLimitedConstraint(ReverseMappedType* type);
Type* getTypeFromInference(InferenceInfo* inference);
bool hasPrimitiveConstraint(Type* typeParameter);
Type* getCovariantInference(InferenceInfo* inference, Signature* signature);
Type* getContravariantInference(InferenceInfo* inference);
TypeMapper* makeFixingMapperForContext(InferenceContext* context);
TypeMapper* makeNonFixingMapperForContext(InferenceContext* context);
TypeVec* inferFromLiteralPartsToTemplateLiteral(const PoolVector<Atom>& sourceTexts, const TypeVec& sourceTypes, TemplateLiteralType* target);

// ---- widening ----
std::unordered_map<std::uint32_t, Type*> baseTypesOfLiteralUnions;  ///< getBaseTypeOfLiteralType, by the id of the union
std::unordered_map<Atom, Symbol*> undefinedProperties;
Symbol* deferredGlobalNonNullableTypeAlias = nullptr;
Symbol* createSymbolWithType(Symbol* source, Type* type);
Type* getWidenedTypeOfObjectLiteral(Type* type, WideningContext* context);
Symbol* getWidenedProperty(Symbol* prop, WideningContext* context);
Symbol* getUndefinedProperty(Symbol* prop);
const TypeVec& getSiblingsOfContext(WideningContext* context);
const SymbolVec& getPropertiesOfContext(WideningContext* context);
bool literalTypesWithSameBaseType(const TypeVec& types);
Type* getSingleCommonSupertype(const TypeVec& types);
