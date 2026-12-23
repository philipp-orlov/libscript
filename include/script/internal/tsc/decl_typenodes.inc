// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0
// Members of Checker for typenodes.cpp and instantiate.cpp. A member hides the function with the same name that another file
// has for itself: where there is one, the member has a name of its own, with the one from TypeScript next to it.

// typenodes.cpp: making types
LiteralType* createLiteralType(std::uint32_t flags, Symbol* symbol = nullptr, const LiteralType* like = nullptr);
bool insertType(TypeVec& types, Type* type, std::size_t* next = nullptr);
bool isErrorTypeOrUnresolved(Type* type);
std::uint32_t addTypeToUnion(TypeVec& typeSet, std::uint32_t includes, Type* type, std::size_t* next = nullptr);
std::uint32_t addTypesToUnion(TypeVec& typeSet, std::uint32_t includes, const TypeVec& types);
void removeRedundantLiteralTypes(TypeVec& types, std::uint32_t includes, bool reduceVoidUndefined);
void removeStringLiteralsMatchedByTemplateLiterals(TypeVec& types);
void removeConstrainedTypeVariables(TypeVec& types);
Type* createOriginUnionOrIntersectionType(std::uint32_t flags, TypeVec types);
Type* getUnionTypeWorker(const TypeVec& types, UnionReduction reduction, Symbol* aliasSymbol, const TypeVec* aliasTypeArguments, Type* origin);
std::uint32_t addTypeToIntersection(TypeVec& typeSet, std::uint32_t includes, Type* type);
std::uint32_t addTypesToIntersection(TypeVec& typeSet, std::uint32_t includes, const TypeVec& types);
void removeRedundantSupertypes(TypeVec& types, std::uint32_t includes);
bool extractRedundantTemplateLiterals(TypeVec& types);
bool eachUnionContains(const TypeVec& unionTypes, Type* type);
bool intersectUnionsOfPrimitiveTypes(TypeVec& types);
Type* createIntersectionType(TypeVec types, std::uint32_t objectFlags, Symbol* aliasSymbol, const TypeVec* aliasTypeArguments);
bool checkCrossProductUnionSize(std::size_t size);
bool checkCrossProductUnionOfTypes(const TypeVec& types);
TypeVec getCrossProductIntersections(const TypeVec& types, unsigned flags);

// typenodes.cpp: references, arrays, tuples
TypeVec* concatenateTypes(const TypeVec* a, const TypeVec* b);
TupleType* createTupleTargetType(const PoolVector<std::uint32_t>& elementFlags, bool readonly, const PoolVector<Node*>& namedMemberDeclarations);
bool isArrayOrArrayLikeType(Type* type);
TypeVec getTupleElementTypes(Type* tupleType);  ///< TypeScript: getElementTypes
int getTotalFixedElementCount(TupleType* type);

// typenodes.cpp: type nodes
TypeVec getTypesFromTypeNodes(NodeList nodes);
Symbol* getUnresolvedSymbolForEntityName(Node* name);
bool checkNoTypeArguments(Node* node, Symbol* symbol = nullptr);
Type* getIntendedTypeFromJSDocTypeReference(Node* node);
bool mayResolveTypeAlias(Node* node);
bool isDeferredTypeReferenceNode(Node* node, bool hasDefaultTypeArguments = false);
InterfaceType* getArrayOrTupleTargetType(Node* node);
Type* getTypeFromArrayOrTupleTypeNode(Node* node);
Type* getTypeFromRestTypeNode(Node* node);
Type* getTypeFromNamedTupleTypeNode(Node* node);
Type* getTypeFromUnionTypeNode(Node* node);
Type* getTypeFromIntersectionTypeNode(Node* node);
Type* getTypeFromTypeLiteralOrFunctionOrConstructorTypeNode(Node* node);
Type* getTypeFromTypeOperatorNode(Node* node);
Type* getTypeFromIndexedAccessTypeNode(Node* node);
Type* getTypeFromMappedTypeNode(Node* node);
Type* getTypeFromConditionalTypeNode(Node* node);
Type* getTypeFromInferTypeNode(Node* node);
Type* getTypeFromTemplateTypeNode(Node* node);
Type* getTypeFromImportTypeNode(Node* node);
Type* getImpliedConstraintOfNodes(Type* type, Node* checkType, Node* extendsType);
TypeParameter* getDistributedTypeParameter(TypeParameter* typeParameter);
static Type* getNonDistributedTypeParameter(Type* type)
{
    TypeParameter* outside = type->flags & TypeFlags::TypeParameter ? static_cast<TypeParameter*>(type)->nonDistributed : nullptr;
    return outside ? outside : type;
}
bool isInDistributiveContext(Node* node, const Symbol* typeParameter);
Type* getDistributedTypeFromTypeParameter(Type* type, Node* node);
ConditionalType* getNonDistributedConditionalType(ConditionalType* type);

// instantiate.cpp
Type* getRestrictiveTypeParameter(Type* type);
TypeParameter* cloneTypeParameter(Type* typeParameter);
Type* getMappedTypeWorker(Type* type, TypeMapper* mapper);
void reportExcessiveInstantiation();
Type* instantiateTypeWorker(Type* type, TypeMapper* mapper, Symbol* aliasSymbol, const TypeVec* aliasTypeArguments);
ObjectType* instantiateAnonymousType(ObjectType* type, TypeMapper* mapper, Symbol* aliasSymbol = nullptr, const TypeVec* aliasTypeArguments = nullptr);
Type* instantiateReverseMappedType(ReverseMappedType* type, TypeMapper* mapper);
Type* getUniqueLiteralFilledInstantiation(Type* type);
Type* instantiateMappedType(MappedType* type, const TypeVec& typeParameters, TypeMapper* mapper, Symbol* aliasSymbol,
                            const TypeVec* aliasTypeArguments);
Type* instantiateMappedTypeConstituent(MappedType* type, const TypeVec& typeParameters, Type* typeVariable, Type* t,
                                       TypeMapper* mapper);
bool isArrayOrTupleOrIntersection(Type* type);
Type* instantiateMappedTupleType(Type* tupleType, MappedType* mappedType, Type* typeVariable, TypeMapper* mapper);
Type* instantiateMappedArrayType(Type* arrayType, MappedType* mappedType, TypeMapper* mapper);
Type* instantiateMappedTypeTemplate(MappedType* type, Type* key, bool isOptional, TypeMapper* mapper);
Type* substituteIndexedMappedType(MappedType* objectType, Type* index);
bool couldAccessOptionalProperty(Type* objectType, Type* indexType);
Type* getConditionalTypeInstantiation(ConditionalType* type, TypeMapper* mapper, bool forConstraint, Symbol* aliasSymbol = nullptr, const TypeVec* aliasTypeArguments = nullptr);
Type* getOrCreateSubstitutionType(Type* baseType, Type* constraint);
bool isNoInferTargetType(Type* type);
bool isGenericStringLikeType(Type* type);
Type* getStringMappingTypeForGenericType(Symbol* symbol, Type* type);
Type* createIndexType(Type* type, std::uint32_t indexFlags);
Type* getIndexTypeForGenericType(Type* type, std::uint32_t indexFlags);
bool isGenericReducibleType(Type* type);
Type* getIndexTypeForMappedType(MappedType* type, std::uint32_t indexFlags);
Type* getLiteralTypeFromNameNode(Node* name);  ///< TypeScript: getLiteralTypeFromPropertyName
bool isStringIndexSignatureOnlyType(Type* type);
bool indexTypeLessThan(Type* indexType, int limit);
Type* getTupleElementTypeOutOfStartCount(Type* type, double index, Type* absentType);
bool isJSLiteralType(Type* type);
bool isAutoPropertyAccessInConstructor(Node* node, Symbol* prop);
std::string getSuggestionForNonexistentIndexSignature(Type* objectType, Node* expr, Type* keyedType);
Type* reportMissingIndexedProperty(Type* objectType, Type* indexType, Type* fullIndexType, Node* accessExpression, Atom propName, std::uint32_t accessFlags);
Type* getSimplifiedIndexType(IndexType* type);
Type* getSimplifiedIndexedAccessType(IndexedAccessType* type, bool writing);
Type* getSimplifiedIndexedAccessTypeWorker(IndexedAccessType* type, bool writing);
bool isIntersectionEmpty(Type* type1, Type* type2);
Type* getSimplifiedConditionalType(ConditionalType* type, bool writing);
bool spreadsIntoEmptyObject(Type* type);  ///< TypeScript: isEmptyObjectTypeOrSpreadsIntoEmptyObject
Type* mergeUnionOfObjectAndEmptyObject(Type* type, bool readonly);  ///< TypeScript: tryMergeUnionOfObjectTypeAndEmptyObject
IndexInfoVec getUnionSpreadIndexInfos(Type* left, Type* right);

// The types that are there already, by what they are made of.
std::unordered_map<Atom, LiteralType*> stringLiteralTypes_, bigIntLiteralTypes_;
std::unordered_map<std::uint64_t, LiteralType*> numberLiteralTypes_;  ///< by the bits of the number
std::unordered_map<std::string, LiteralType*> enumLiteralTypes_;
IdMap<Type*> unionTypes_, unionOfUnionTypes_, intersectionTypes_, indexedAccessTypes_, templateLiteralTypes_, errorTypes_;
std::unordered_map<std::uint64_t, Type*> stringMappingTypes_, substitutionTypes_;  ///< by two ids
std::unordered_map<std::string, TupleType*> tupleTypes_;
std::unordered_map<std::string, Symbol*> unresolvedSymbolsByPath_;  ///< "a.b" for a name that was not found
std::unordered_map<std::uint32_t, bool> stringIndexSignatureOnlyTypes_;
TypeVec activeInstantiations_;  ///< the types that are being instantiated, the outermost first
/// What an active mapper made of a type, by the type's id; with an alias by the id and the alias.
struct ActiveMapper
{
    TypeMapper* mapper = nullptr;
    std::unordered_map<std::uint32_t, Type*> results;
    IdMap<Type*> aliasedResults;
};
std::vector<ActiveMapper> activeMappers_;  ///< the first activeMappersCount_ are in use, the others keep their memory
std::size_t activeMappersCount_ = 0;
void clearActiveMapperCaches();
