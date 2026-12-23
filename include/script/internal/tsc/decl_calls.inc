// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0
// Members of Checker that only calls.cpp, functions.cpp and contextual.cpp use, but for the first group.

// ---- for the other parts too ----
/// The type a parameter without an annotation gets from the context of its function; null when there is none.
Type* getContextuallyTypedParameterType(Node* parameter);
/// What "yield x" gives to the caller, for an "x" of type "expressionType" (functions.cpp).
Type* getYieldedTypeOfYieldExpression(Node* node, Type* expressionType, Type* sentType, bool isAsync);
/// The type of "x<A, B>" for an "x" of type "exprType"; "node" has the type arguments. Reports when none of the signatures fits.
Type* getInstantiationExpressionType(Type* exprType, Node* node);
/// Says that a second pass of inference is needed, because a generic function was skipped in the first one.
void skippedGenericFunction(Node* node, std::uint32_t checkMode);
/// Reports when a generator's own type is not assignable to the return type of its annotation.
bool checkGeneratorInstantiationAssignabilityToReturnType(Type* returnType, unsigned functionFlags, Node* errorNode);

// ---- resolving calls (calls.cpp) ----
/// The state of one resolveCall: what is known of the arguments, and the candidates that failed last.
struct CallState
{
    Node* node = nullptr;
    NodeList typeArguments;
    SignatureVec candidates;
    PoolVector<Node*> args;
    std::uint32_t argCheckMode = 0;
    bool isSingleNonGenericCandidate = false;
    bool recursiveResolution = false;  ///< the call is being resolved already
    SignatureVec candidatesForArgumentError;
    Signature* candidateForArgumentArityError = nullptr;
    Signature* candidateForTypeArgumentError = nullptr;
};
PoolVector<Node*> callResolutionStack;  ///< the calls that are being resolved
Signature* resolveSignature(Node* node, SignatureVec* candidatesOutArray, std::uint32_t checkMode);
Signature* resolveCallExpression(Node* node, SignatureVec* candidatesOutArray, std::uint32_t checkMode);
Signature* resolveNewExpression(Node* node, SignatureVec* candidatesOutArray, std::uint32_t checkMode);
Signature* resolveTaggedTemplateExpression(Node* node, SignatureVec* candidatesOutArray, std::uint32_t checkMode);
Signature* resolveDecorator(Node* node, SignatureVec* candidatesOutArray, std::uint32_t checkMode);
Signature* resolveInstanceofExpression(Node* node, SignatureVec* candidatesOutArray, std::uint32_t checkMode);
SignatureVec reorderCandidates(const SignatureVec& signatures, std::uint32_t callChainFlags);
Signature* chooseOverload(CallState& s, Relation& relation);
void reportCallResolutionErrors(CallState& s, const SignatureVec& signatures, const Message* headMessage);
void addImplementationSuccessElaboration(CallState& s, Signature* failed, Diagnostic& diagnostic);
/// True when the arguments do not fit; with "reportErrors" the errors are in "errorOutput".
bool getSignatureApplicabilityError(Node* node, const PoolVector<Node*>& args, Signature* signature, Relation& relation, std::uint32_t checkMode, bool reportErrors, InferenceContext* inferenceContext, ErrorOutputContainer& errorOutput);
Diagnostic getArgumentArityError(Node* node, const SignatureVec& signatures, const PoolVector<Node*>& args, const Message* headMessage);
Diagnostic getTypeArgumentArityError(Node* node, const SignatureVec& signatures, NodeList typeArguments, const Message* headMessage);
Diagnostic getDiagnosticForCallNode(Node* node, const DiagnosticMessageChain* chain);
Signature* getCandidateForOverloadFailure(Node* node, SignatureVec& candidates, const PoolVector<Node*>& args, bool hasCandidatesOutArray, std::uint32_t checkMode);
Signature* createUnionOfSignaturesForOverloadFailure(const SignatureVec& candidates);
Signature* pickLongestCandidateSignature(Node* node, SignatureVec& candidates, const PoolVector<Node*>& args, std::uint32_t checkMode);
TypeVec inferTypeArguments(Node* node, Signature* signature, const PoolVector<Node*>& args, std::uint32_t checkMode, InferenceContext* context);
Type* getSpreadArgumentType(const PoolVector<Node*>& args, int index, int argCount, Type* restType, InferenceContext* context, std::uint32_t checkMode);
Type* getMutableArrayOrTupleType(Type* type);
Type* getThisArgumentType(Node* thisArgumentNode);
Node* getThisArgumentOfCall(Node* node);
Type* checkNonNullTypeForCall(Type* type, Node* node);
Signature* getInaccessibleConstructor(Node* node, const SignatureVec& signatures, std::uint32_t modifiersMask);
bool typeHasProtectedAccessibleBase(Symbol* target, Type* type);
/// The chain of an error about a call of "apparentType"; "maybeMissingAwait" says that "await" would help.
DiagnosticMessageChain* invocationErrorDetails(Node* errorTarget, Type* apparentType, SignatureKind kind, bool& maybeMissingAwait);
void invocationErrorRecovery(Type* apparentType, SignatureKind kind, Diagnostic* diagnostic);
bool isGenericFunctionReturningFunction(Signature* signature);
bool isSymbolOrSymbolForCall(Node* node);
bool isCommonJSRequire(Node* node);
TypeVec getUniqueTypeParameters(InferenceContext* context, const TypeVec& typeParameters);

// ---- instantiation expressions ----
std::unordered_map<const Node*, std::unordered_map<std::uint32_t, Type*>> instantiationExpressionTypes;  ///< by the id of the type
struct InstantiationState;
Type* getInstantiatedType(InstantiationState& state, Type* type);
Type* getInstantiatedTypePart(InstantiationState& state, Type* type, bool& hasSignatures, bool& hasApplicableSignature);
SignatureVec getInstantiatedSignatures(InstantiationState& state, const SignatureVec& signatures, bool& changed);

// ---- decorators (functions.cpp) ----
std::unordered_map<const Node*, Signature*> decoratorSignatures;  ///< by what is decorated; anySignature: no such decorator
std::unordered_map<std::string, Type*> decoratorContextOverrideTypeCache;
Node* syntheticFunctionTypeNode = nullptr;                        ///< the declaration of signatures that no source has
Signature* getDecoratorCallSignature(Node* decorator);
void resolveLegacyDecoratorCallSignature(Node* parent, Signature*& result);
void resolveESDecoratorCallSignature(Node* parent, Signature*& result);
PoolVector<Node*> getEffectiveDecoratorArguments(Node* node);
int getDecoratorArgumentCount(Node* node, Signature* signature);
Signature* createCallSignature(Symbol* thisParameter, SymbolVec parameters, Type* returnType);
Type* createFunctionType(Symbol* thisParameter, SymbolVec parameters, Type* returnType);
Type* createClassMemberDecoratorContextTypeForNode(Node* node, Type* thisType, Type* valueType);
bool checkGrammarDecorator(Node* decorator);

// ---- functions (functions.cpp) ----
void contextuallyCheckFunctionExpressionOrObjectLiteralMethod(Node* node, std::uint32_t checkMode);
void assignBindingElementTypes(Node* pattern, Type* parentType);
bool computeExhaustiveSwitchStatement(Node* node);
std::uint32_t syntheticFlowNodeCount = 0;
FlowNode* createFlowNode(std::uint32_t flags, Node* node, FlowNode* antecedent);
TypePredicate* checkIfExpressionRefinesAnyParameter(Node* func, Node* expr);
Type* checkIfExpressionRefinesParameter(Node* func, Node* expr, Node* param, Type* initType);

// ---- contextual types (contextual.cpp) ----
struct ContextualInfo
{
    Node* node = nullptr;
    Type* type = nullptr;
    bool isCache = false;
};
std::vector<ContextualInfo> contextualInfos;
std::vector<std::pair<Node*, InferenceContext*>> inferenceContextInfos;
std::unordered_map<std::uint64_t, Type*> discriminatedContextualTypes;   ///< by the ids of the literal and of the union
std::unordered_map<const Node*, bool> functionsThatContainThis;
std::unordered_map<const Node*, std::pair<int, int>> spreadIndicesOfArrayLiterals;
bool containsThis(Node* func);
bool hasContextSensitiveReturnExpression(Node* node);
bool hasContextSensitiveYieldExpression(Node* node);
int findContextualNode(const Node* node, bool includeCaches);
Type* getContextualTypeForVariableLikeDeclaration(Node* declaration, std::uint32_t contextFlags);
Type* getContextualTypeForBindingElement(Node* declaration, std::uint32_t contextFlags);
Type* getContextualTypeForStaticPropertyDeclaration(Node* declaration, std::uint32_t contextFlags);
Type* getContextualTypeForReturnExpression(Node* node, std::uint32_t contextFlags);
Type* getContextualTypeForAwaitOperand(Node* node, std::uint32_t contextFlags);
Type* getContextualTypeForYieldOperand(Node* node, std::uint32_t contextFlags);
Type* getContextualTypeForDecorator(Node* decorator);
Type* getContextualTypeForSubstitutionExpression(Node* templateExpression, Node* substitutionExpression);
Type* getContextualTypeForBinaryOperand(Node* node, std::uint32_t contextFlags);
Type* getContextualTypeForAssignmentExpression(Node* binary);
Type* getContextualTypeForObjectLiteralMethod(Node* node, std::uint32_t contextFlags);
Type* getContextualTypeForObjectLiteralElement(Node* element, std::uint32_t contextFlags);
Type* getContextualImportAttributeType(Node* node);
Type* getTypeOfPropertyOfContextualTypeMember(Type* type, Atom name, Type* nameType);
Type* getIndexedMappedTypeSubstitutedTypeOfContextualType(MappedType* type, Atom name, Type* nameType);
Type* getTypeOfConcretePropertyOfContextualType(Type* type, Atom name);
Type* getTypeFromIndexInfosOfContextualType(Type* type, Atom name, Type* nameType);
bool isExcludedMappedPropertyName(Type* constraint, Type* propertyNameType);
Type* discriminateContextualTypeByObjectMembers(Node* node, UnionType* contextualType);
Type* discriminateContextualTypeByJSXAttributes(Node* node, UnionType* contextualType);
Type* instantiateInstantiableTypes(Type* type, TypeMapper* mapper);
Symbol* combineIntersectionThisParam(Symbol* left, Symbol* right, TypeMapper* mapper);
SymbolVec combineIntersectionParameters(Signature* left, Signature* right, TypeMapper* mapper);
Signature* combineSignaturesOfIntersectionMembers(Signature* left, Signature* right);
Type* getThisTypeOfObjectLiteralFromContextualType(Node* containingLiteral, Type* contextualType);
