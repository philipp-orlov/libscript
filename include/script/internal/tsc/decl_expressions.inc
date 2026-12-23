// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0
// Members of Checker that only expressions.cpp, access.cpp and jsx.cpp use.

/// The array types that array literals have, by the number of the type they are a copy of (createArrayLiteralType).
std::unordered_map<std::uint32_t, Type*> arrayLiteralTypes;
/// "typeof x": the union of the strings it can be. Made when it is first needed.
Type* typeofResultType = nullptr;
/// The names and types that reportNonexistentProperty has reported already.
std::unordered_map<const Node*, std::unordered_set<std::uint32_t>> nonExistentPropCheckCache;
/// The module of the automatic JSX runtime of each file; null: there is none.
std::unordered_map<const SourceFile*, Symbol*> jsxImplicitImportContainers;
/// The JSX namespace at each JSX node; null: the global one.
std::unordered_map<const Node*, Symbol*> jsxNamespaces;
/// The type of the fragment factory of each file.
std::unordered_map<const SourceFile*, Type*> jsxFragmentTypes;
/// The entity name of the JSX factory of each file, as nodes of the checker's own.
std::unordered_map<const SourceFile*, Node*> jsxFactoryEntities;

// expressions.cpp
Type* checkExpressionWorker(Node* node, std::uint32_t checkMode, bool forceTuple);
void checkConstEnumAccess(Node* node, Type* type);
Type* getNarrowedTypeOfSymbol(Symbol* symbol, Node* location);
bool isSomeSymbolAssigned(Node* rootDeclaration);
bool isSomeSymbolAssignedWorker(Node* name);
bool parameterInitializerContainsUndefined(Node* declaration);
Type* removeOptionalityFromDeclaredType(Type* declaredType, Node* declaration);
void checkThisBeforeSuper(Node* node, Node* container, const Message& diagnosticMessage);
bool classExtendsNull(Node* classDecl);
Type* checkPropertyAssignment(Node* node, std::uint32_t checkMode);
Type* checkObjectLiteralMethod(Node* node, std::uint32_t checkMode);
Type* checkQuickTypeOfCallChain(Node* expr);
Type* getQuickTypeOfExpression(Node* node);
Type* padObjectLiteralType(Type* type, Node* pattern);
Type* padTupleType(Type* type, Node* pattern);
void checkSpreadPropOverrides(Type* type, const SymbolTable& props, Node* spread);
Type* checkPrefixUnaryExpression(Node* node);
Type* checkPostfixUnaryExpression(Node* node);
Type* checkDeleteExpression(Node* node);
Type* checkConditionalExpression(Node* node, std::uint32_t checkMode);
Type* checkInstanceOfExpression(Node* left, Node* right, Type* leftType, Type* rightType, std::uint32_t checkMode);
Type* checkInExpression(Node* left, Node* right, Type* leftType, Type* rightType);
Type* checkObjectLiteralAssignment(Node* node, Type* sourceType, bool rightIsThis);
Type* checkArrayLiteralAssignment(Node* node, Type* sourceType, std::uint32_t checkMode);
Type* checkReferenceAssignment(Node* target, Type* sourceType, std::uint32_t checkMode);
Type* getFlowTypeOfAssignmentPattern(Node* node, Type* declaredType);
Node* getSyntheticAccessOfPattern(Node* node);
bool checkArithmeticOperandType(Node* operand, Type* type, const Message& diagnostic, bool isAwaitValid = false);
void checkNullishCoalesceOperands(Node* node);
unsigned getSyntacticNullishnessSemantics(Node* node);
unsigned getSyntacticTruthySemantics(Node* node);
Symbol* getSymbolOfTestedName(Node* node);
bool isSymbolUsedInConditionBody(Node* expr, Node* body, Node* testedNode, Symbol* testedSymbol);
bool isSymbolUsedInBinaryExpressionChain(Node* node, Symbol* testedSymbol);
Type* checkImportMetaProperty(Node* node);
Type* checkNewTargetMetaProperty(Node* node);
EvaluatorResult evaluateEntityNameExpression(Node* expr, Node* location);
EvaluatorResult evaluateElementAccessExpression(Node* expr, Node* location);
EvaluatorResult evaluateEnumMember(Node* expr, Symbol* symbol, Node* location);

// access.cpp
Type* checkPrivateIdentifierExpression(Node* node);
bool checkPrivateIdentifierPropertyAccess(Type* leftType, Node* right, Symbol* lexicallyScopedIdentifier);
bool isPropertyDeclaredInAncestorClass(Symbol* prop);
bool isClassDerivedFromDeclaringClasses(Type* checkClass, Symbol* prop, bool writing);
Type* getEnclosingClassFromThisParameter(Node* node);
bool isForInVariableForNumericPropertyNames(Node* expr);

// jsx.cpp
void checkJsxPreconditions(Node* errorNode);
void markJsxAliasReferenced(Node* node);
Symbol* getJsxNamespaceContainerForImplicitImport(const Node* location);
Atom getNameFromJsxElementAttributesContainer(std::string_view container, Symbol* jsxNamespace);
Type* getJSXFragmentType(Node* node);
Node* getJsxFactoryEntity(const Node* location);
void checkJsxReturnAssignableToAppropriateBound(int refKind, Type* elemInstanceType, Node* openingLikeElement);
/// 0: a component class, 1: a function, 2: both or neither.
int getJsxReferenceKind(Node* node);
Type* instantiateAliasOrInterfaceWithDefaults(Symbol* managedSym, bool inJs, const TypeVec& typeArguments);
Type* getStaticTypeOfReferencedJsxConstructor(Node* context);
Type* getJsxManagedAttributesFromLocatedAttributes(Node* context, Symbol* ns, Type* attributesType);
Type* getJsxPropsTypeFromClassType(Signature* sig, Node* context);
Type* getJsxPropsTypeOfSignature(Signature* sig, Atom forcedLookupLocation);
