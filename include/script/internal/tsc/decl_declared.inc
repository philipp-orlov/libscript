// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0
// Members of Checker that only declared.cpp and declared2.cpp use, but for the first one.

/// The binding patterns whose implied type is being worked out. checkIdentifier reads it: a name that is declared in one of
/// them and used inside the same pattern has the type nonInferrableAnyType.
PoolVector<Node*> contextualBindingPatterns;

/// getApparentTypeOfIntersectionType by the numbers of the type and of its "this" argument.
std::unordered_map<std::uint64_t, Type*> apparentIntersectionTypes;
/// Signatures of a union of members of differently typed arrays (getSignaturesOfType).
std::unordered_map<const Type*, const SignatureVec*> unionArrayFallbackSignatures;
const SymbolVec noSymbols;
const SignatureVec noSignatures;
const IndexInfoVec noIndexInfos;
const TypeVec noTypes;

// declared.cpp
Type* getTypeOfVariableOrParameterOrPropertyWorker(Symbol* symbol);
Type* getTypeAfterCircularityError(Symbol* symbol);
Type* getWidenedTypeForAssignmentDeclaration(Symbol* symbol);
Node* getDeclaringConstructor(Symbol* symbol);
Type* getTypeOfPropertyInBaseClass(Symbol* property);
Type* getTypeFromObjectBindingPattern(Node* pattern, bool includePatternInType, bool reportErrors);
Type* getTypeFromArrayBindingPattern(Node* pattern, bool includePatternInType, bool reportErrors);
Type* getBaseTypeVariableOfClass(Symbol* symbol);
Type* getTypeOfSymbolWithDeferredType(Symbol* symbol);
Type* getWriteTypeOfSymbolWithDeferredType(Symbol* symbol);
Type* getTypeOfMappedSymbol(Symbol* symbol);
Type* getWriteTypeOfInstantiatedSymbol(Symbol* symbol);
Type* getWriteTypeOfAccessors(Symbol* symbol);
Type* createComputedEnumType(Symbol* symbol);
void resolveBaseTypesOfClass(InterfaceType* type);
void resolveBaseTypesOfInterface(InterfaceType* type);
bool areAllOuterTypeParametersApplied(Type* type);
bool isValidBaseType(Type* type);
void reportCircularBaseType(Node* node, Type* type);
bool isThislessInterface(Symbol* symbol);

// declared2.cpp
SymbolVec getNamedMembers(const SymbolTable* members, bool sorted = true);
/// A class, an interface or a reference to one whose members are being resolved.
struct ResolvingObjectType
{
    const Type* type;
    InterfaceType* source;
    TypeMapper* mapper;
    TypeVec baseTypes;
    SymbolVec resolvedMembers;  ///< the ones that were asked for meanwhile
};
PoolVector<ResolvingObjectType> resolvingObjectTypes;
Symbol* getDeclaredPropertyOfResolvingType(const Type* type, Atom name);
InterfaceType* resolveDeclaredMembers(InterfaceType* type);
void resolveClassOrInterfaceMembers(InterfaceType* type);
void resolveTypeReferenceMembers(TypeReference* type);
void resolveObjectTypeMembers(ObjectType* type, InterfaceType* source, const TypeVec& typeParameters, const TypeVec& typeArguments);
void resolveAnonymousTypeMembers(ObjectType* type);
void resolveMappedTypeMembers(MappedType* type);
void resolveUnionTypeMembers(UnionType* type);
void resolveIntersectionTypeMembers(IntersectionType* type);
SymbolTable* createInstantiatedSymbolTable(const SymbolVec& symbols, TypeMapper* mapper, bool mappingThisOnly);
IndexInfoVec instantiateIndexInfos(const IndexInfoVec& indexInfos, TypeMapper* mapper);
Symbol* lateBindMember(Symbol* parent, const SymbolTable* earlySymbols, SymbolTable* lateSymbols, Node* decl);
void lateBindIndexSignature(const SymbolTable* earlySymbols, SymbolTable* lateSymbols, Node* decl);
SignatureVec getDefaultConstructSignatures(InterfaceType* classType);
SignatureVec findMatchingSignatures(const std::vector<SignatureVec>& signatureLists, Signature* signature, std::size_t listIndex);
bool compareTypeParametersIdentical(const TypeVec* sourceParams, const TypeVec* targetParams);
Symbol* combineUnionThisParam(Symbol* left, Symbol* right, TypeMapper* mapper);
SymbolVec combineUnionParameters(Signature* left, Signature* right, TypeMapper* mapper);
Signature* combineSignaturesOfUnionMembers(Signature* left, Signature* right);
IndexInfoVec getUnionIndexInfos(const TypeVec& types);
Symbol* createUnionOrIntersectionProperty(UnionOrIntersectionType* containingType, Atom name, bool skipObjectFunctionPropertyAugment);
struct BaseConstraintFrame {
    const void* identity;
    std::uint32_t id;
};
std::uint32_t conditionalConstraintDepth = 0;
Type* getResolvedBaseConstraint(Type* type, PoolVector<BaseConstraintFrame>& stack);
Type* getBaseConstraint(Type* type, PoolVector<BaseConstraintFrame>& stack);
Type* computeBaseConstraint(Type* type, PoolVector<BaseConstraintFrame>& stack);
Type* getConstraintFromIndexedAccess(IndexedAccessType* type);
Type* getResolvedTypeParameterDefault(TypeParameter* typeParameter);
Type* getApparentTypeOfIntersectionType(IntersectionType* type, Type* thisArgument);
TypeVec* getTypeParametersFromDeclaration(Node* declaration);
Signature* getSignatureOfTypeTag(Node* node);
TypePredicate* createTypePredicateFromTypePredicateNode(Node* node, Signature* signature);
Signature* createSignatureInstantiation(Signature* signature, const TypeVec* typeArguments);
SymbolVec expandSignatureParametersWithTupleMembers(Signature* signature, Type* restType, std::size_t restIndex, Symbol* restSymbol);
IndexInfo* findApplicableIndexInfo(const IndexInfoVec& indexInfos, Type* keyType);
bool isDiscriminantWithNeverType(Symbol* prop);
bool isConflictingPrivateProperty(Symbol* prop);
