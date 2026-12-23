// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0
// Members of Checker that only relations.cpp and relations2.cpp use, but for the first group.

// ---- for the other parts too ----
/// The marker types that were met since this was last 0: Relation::ReportsUnmeasurable, Relation::ReportsUnreliable.
std::uint32_t reliabilityFlags = 0;
/// The functions of reportUnmeasurableMapper and reportUnreliableMapper: they note a marker type in "reliabilityFlags" and
/// give back what they get.
Type* reportUnmeasurableMarkers(Type* t);
Type* reportUnreliableMarkers(Type* t);
/// The numbers of the type references that a type node of the program made ("A<string>" in "let a: A<string>").
/// WANTED from typenodes.cpp: getTypeFromClassOrInterfaceReference and getTypeFromArrayOrTupleTypeNode call
/// noteWrittenReference(type, lastTypeId) for what createTypeReference and createNormalizedTypeReference gave them, with
/// "typeCount" from before that call: only a new type counts. Without it, isDeeplyNestedType gives up one level earlier
/// than TypeScript 7.1 does.
std::unordered_set<std::uint32_t> writtenReferences;
void noteWrittenReference(Type* type, std::uint32_t lastTypeId)
{
    if (type->id > lastTypeId)
        writtenReferences.insert(type->id);
}
/// One step of TypeScript's elaborateElementwise: reports at "prop", or inside the expression "next" (may be null), that the
/// property "nameType" of "source" does not fit the one of "target". True when it does not fit. elaborateJsxComponents calls it.
bool elaborateElement(Type* source, Type* target, Relation& relation, Node* prop, Node* next, Type* nameType, const Message* errorMessage, FunctionRef<DiagnosticMessageChain*()> containingMessageChain, ErrorOutputContainer* errorOutput);
Type* getBestMatchIndexedAccessTypeOrUndefined(Type* source, Type* target, Type* nameType);
Type* checkExpressionForMutableDeclarationWithContextualType(Node* next, Type* sourcePropType);
/// True for a type that createMarkerType made.
bool isMarkerType(Type* type) { return type && markerTypes.count(type->id) != 0; }

// ---- relations.cpp ----
std::unordered_set<std::uint32_t> markerTypes;
struct VarianceStackEntry
{
    Symbol* symbol;
    const TypeVec* typeParameters;
    PoolVector<std::uint32_t>** slot;
};
PoolVector<VarianceStackEntry> varianceStack;  ///< the generic types whose variances are being worked out
const PoolVector<std::uint32_t> arrayVariances{VarianceFlags::Covariant};
IdMap<TypeVec*> subtypeReductionCache;
const PoolVector<std::uint32_t>& getVariancesWorker(Symbol* symbol, const TypeVec* typeParameters, PoolVector<std::uint32_t>*& slot);
bool elaborateDidYouMeanToCallOrConstruct(Node* node, Type* source, Type* target, Relation& relation, const Message* headMessage, FunctionRef<DiagnosticMessageChain*()> containingMessageChain, ErrorOutputContainer* errorOutput);
bool elaborateObjectLiteral(Node* node, Type* source, Type* target, Relation& relation, FunctionRef<DiagnosticMessageChain*()> containingMessageChain, ErrorOutputContainer* errorOutput);
bool elaborateArrayLiteral(Node* node, Type* source, Type* target, Relation& relation, FunctionRef<DiagnosticMessageChain*()> containingMessageChain, ErrorOutputContainer* errorOutput);
bool elaborateLimitedTupleElements(Node* node, Type* source, Type* target, Relation& relation, FunctionRef<DiagnosticMessageChain*()> containingMessageChain, ErrorOutputContainer* errorOutput);
bool elaborateArrowFunction(Node* node, Type* source, Type* target, Relation& relation, FunctionRef<DiagnosticMessageChain*()> containingMessageChain, ErrorOutputContainer* errorOutput);
/// Adds an error to "errorOutput", when there is one, and to the errors of the file, unless "errorOutput" keeps them.
void reportDiagnostic(Diagnostic diagnostic, ErrorOutputContainer* errorOutput);
Type* getSingleBaseForNonAugmentingSubtype(Type* type);
