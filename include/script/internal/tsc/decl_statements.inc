// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0
// Members of Checker that only statements.cpp and statements2.cpp use, but for the first group.

// ---- for the other parts too ----
/// The type parameter whose "in" or "out" is being checked: typeToString writes the marker types as "sub-T" and "super-T".
Type* varianceTypeParameter = nullptr;
/// Statements that are in unreachable code are not reported again, one by one.
bool withinUnreachableCode = false;
/// Flags of a declaration, with those that an ambient body gives it.
std::uint32_t getEffectiveDeclarationFlags(Node* n, std::uint32_t flagsToCheck);
bool isPropertyInitializedInConstructor(Node* propName, Type* propType, Node* constructor);
bool containsArgumentsReference(Node* node);
/// The key of "[Symbol.iterator]" for the name "iterator".
Atom getPropertyNameForKnownSymbolName(const char* symbolName);
Diagnostic* reportTypeNotIterableError(Node* errorNode, Type* type, bool allowAsyncIterables);
bool checkTypeArgumentConstraints(Node* node, const TypeVec& typeParameters);
void checkTypeReferenceNode(Node* node);
/// The format that { "resolution-mode": "import" } asks for, or None.
ModuleFormat getResolutionModeOverride(Node* attributes, bool reportErrors);

// ---- state ----
std::unordered_map<const SourceFile*, PoolVector<Node*>> deferredNodes, allPotentiallyUnusedIdentifiers;
std::unordered_set<const Node*> reportedUnreachableNodes, containsClassWithPrivateIdentifiers;
PoolVector<Node*> potentialWeakMapSetCollisions, potentialReflectCollisions, potentialUnusedRenamedBindingElementsInTypes;
std::vector<const Node*> metadataTypesReported;
std::unordered_set<const Symbol*> typeParametersChecked, exportsChecked;
PoolVector<std::uint32_t> awaitedTypeStack;
std::unordered_map<std::uint32_t, Type*> awaitedTypeOfType, promisedTypeOfPromise;  ///< by the number of the type
IterationTypes noIterationTypes;                       ///< only its address counts: "cannot be iterated over"
IterationTypes* anyIterationTypes = nullptr;
IterationTypes* silentNeverIterationTypes = nullptr;
std::unordered_map<std::uint64_t, IterationTypes*> iterationTypesOfIterable;        ///< by the number of the type and the use
std::unordered_map<std::uint32_t, IterationTypes*> iterationTypesOfIteratorResult;  ///< by the number of the type

/// What the emit of a file with "importHelpers" needs from "tslib": bits, each reported once for a file.
struct EmitHelpers
{
    enum : std::uint32_t
    {
        Rest = 1, Decorate = 2, Metadata = 4, Param = 8, Awaiter = 16, Await = 32, AsyncGenerator = 64, AsyncDelegator = 128,
        AsyncValues = 256, ExportStar = 512, ImportStar = 1024, ImportDefault = 2048, ClassPrivateFieldGet = 4096,
        ClassPrivateFieldSet = 8192, ClassPrivateFieldIn = 16384, SetFunctionName = 32768, PropKey = 65536,
        AddDisposableResourceAndDisposeResources = 131072, RewriteRelativeImportExtension = 262144,
        ESDecorateAndRunInitializers = 524288,
    };
    Symbol* module = nullptr;  ///< unknownSymbol when it is not there
    std::uint32_t requested = 0;
};
std::unordered_map<const SourceFile*, EmitHelpers> emitHelpersOfFile;
void checkExternalEmitHelpers(Node* location, std::uint32_t helpers);
void checkVariableDeclarationList(Node* node);
Node* getFirstTransformableStaticClassElement(Node* node);
void checkClassExpressionExternalHelpers(Node* node);
/// Private names and static blocks are rewritten for this target.
bool transformsPrivateNames() const { return languageVersion < ScriptTarget::ESNext || !emitStandardClassFields; }
/// The file is written with "require", so that a default or a namespace import needs a helper.
bool writesRequire(const Node* node) const { return program.getEmitModuleFormatOfFile(getSourceFileOfNode(node)) < ModuleKind::System; }

// ---- statements.cpp ----
void checkSourceElements(NodeList nodes);
void checkSourceElementWorker(Node* node);
void markNamesInJSDoc(const Node* node);
bool checkSourceElementUnreachable(Node* node);
bool isSourceElementUnreachable(Node* node);
void checkDeferredNode(Node* node);
void checkTypeParameter(Node* node);
void checkTypeParameterDeferred(Node* node);
void checkTypeParametersNotReferenced(Node* node, NodeList typeParameters, std::size_t index);
bool areTypeParametersIdentical(const std::vector<PoolVector<Node*>>& declarations, const TypeVec* targetParameters);
void checkTypeReferenceOrImport(Node* node);
void checkTypePredicate(Node* node);
bool checkIfTypePredicateVariableIsDeclaredInBindingPattern(Node* pattern, Node* predicateVariableNode, Atom predicateVariableName);
void checkTypeLiteral(Node* node);
void checkTupleType(Node* node);
void checkNamedTupleMember(Node* node);
void checkMappedType(Node* node);
void checkInferType(Node* node);
void checkJSDocTypeIsInJsFile(Node* node);
void checkParameter(Node* node);
void checkUnmatchedJSDocParameters(Node* node);
void checkJSDocAugmentsTags(Node* classLike, Type* baseType);
void checkAsyncFunctionReturnType(Node* node, Node* returnTypeNode);
void checkBindingPatternDeclaration(Node* node, bool isForInVariable);
void checkUsingInitializer(Node* node, Node* initializer, Type* initializerType);
static bool isVariableLike(const Node* node);
static bool areDeclarationFlagsIdentical(const Node* left, const Node* right);
static bool allowsBlockDeclarations(const Node* parent);
void errorNextVariableOrPropertyDeclarationMustHaveSameType(Node* firstDeclaration, Type* firstType, Node* nextDeclaration, Type* nextType);
void checkVarDeclaredNamesNotShadowed(Node* node);
unsigned getDeclarationSpaces(Node* d);
void checkExportsOnMergedDeclarations(Node* node);
void checkWeakMapSetCollision(Node* node);
void checkReflectCollision(Node* node);
void checkBlock(Node* node);
void checkIfStatement(Node* node);
void checkForStatement(Node* node);
void checkForOfStatement(Node* node);
void checkForInStatement(Node* node);
void checkReturnStatement(Node* node);
void checkWithStatement(Node* node);
void checkSwitchStatement(Node* node);
void checkLabeledStatement(Node* node);
void checkThrowStatement(Node* node);
void checkTryStatement(Node* node);
void checkTypeAliasDeclaration(Node* node);
EvaluatorResult computeEnumMemberValue(Node* member, const EvaluatorResult& autoValue, Node* previous);
EvaluatorResult computeConstantEnumMemberValue(Node* member);
void checkEnumDeclaration(Node* node);
void checkEnumDeclarationsAgree(Node* node, Symbol* enumSymbol);
void checkModuleDeclaration(Node* node);
void checkInstantiatedNamespace(Node* node, Symbol* symbol);
void checkModuleAugmentationElement(Node* node);
void addTypeOnlyDeclarationRelatedInfo(Diagnostic* diagnostic, Node* typeOnlyDeclaration, const std::string& name);
bool checkExternalImportOrExportDeclaration(Node* node);
void checkAliasSymbolIsolated(Node* node, Symbol* symbol, Symbol* target, std::uint32_t targetFlags, SourceFile* file);
void checkModuleExportName(Node* name, bool allowStringLiteral = true);
void checkImportBinding(Node* node);
void checkImportAttributes(Node* declaration);
bool checkImportAttributeValues(Node* attributes);
void checkImportAttributesType(Node* node);
void checkAmbientModuleAttributes(Node* node);
Type* getTypeFromImportAttributes(Node* node);
static bool hasTypeJsonImportAttribute(const Node* node);
void checkImportDeclaration(Node* node);
void checkImportEqualsDeclaration(Node* node);
void checkExportDeclaration(Node* node);
void checkExportSpecifier(Node* node);
void checkExportAssignment(Node* node);
void checkExportedIdentifier(Node* node, Node* id, Symbol* sym, bool isExportEquals, bool reachesOutput);
void checkExternalModuleExports(Node* node);
enum class UnusedKind { Local, Parameter };
void reportUnused(const Node* containing, const Node* location, UnusedKind kind, const Message& message, const MessageArgs& args);
void reportUnusedDeclaration(Node* declaration);
bool isUnreferencedLocal(Symbol* local);
bool isUnreferencedVariableDeclaration(Node* node);
void reportUnusedVariable(Node* node, UnusedKind kind);
void reportUnusedVariablesInPattern(Node* pattern, UnusedKind kind);
void checkUnusedVariableDeclarationList(Node* list);
void checkUnusedClassMembers(Node* node);
void checkUnusedTypeParameters(Node* node);
void checkUnusedLocalsAndParameters(Node* nodeWithLocals);
void checkUnusedImports(Node* importClause);
void checkUnusedRenamedBindingElements();

// ---- statements2.cpp ----
void checkFunctionOrConstructorSymbol(Symbol* symbol);
void setNodeLinksForPrivateIdentifierScope(Node* node);
void checkPropertyDeclaration(Node* node);
void checkPropertySignature(Node* node);
void checkMethodDeclaration(Node* node);
void checkConstructorDeclaration(Node* node);
void checkAccessorDeclaration(Node* node);
void checkClassDeclaration(Node* node);
void checkBaseClass(Node* node, InterfaceType* type, Type* typeWithThis, Type* staticType, Node* baseTypeNode, Type* baseType);
void issueMemberSpecificError(Node* node, Type* typeWithThis, Type* baseWithThis, const Message& broadDiag);
void checkClassForStaticPropertyNameConflicts(Node* node);
void checkObjectTypeForDuplicateDeclarations(Node* node, bool checkPrivateNames);
void checkTypeParameterListsIdentical(Symbol* symbol);
void checkKindsOfPropertyMemberOverrides(InterfaceType* type, Type* baseType);
void checkPropertyOverride(InterfaceType* type, Type* baseType, Symbol* base, Symbol* derived, std::uint32_t baseDeclarationFlags,
                           std::uint32_t derivedDeclarationFlags, Node* errorNode);
void reportMissingAbstractMembers(Node* classNode, Type* type, Type* baseType, const std::vector<std::string>& missedProperties);
void checkMembersForOverrideModifier(Node* node, InterfaceType* type, Type* typeWithThis, Type* staticType);
void checkMemberForOverrideModifier(Node* node, InterfaceType* type, Type* typeWithThis, Type* staticType, Type* baseWithThis,
                                    Type* baseStaticType, Node* member, bool memberIsParameterProperty);
void checkPropertyInitialization(Node* node);
void checkInterfaceDeclaration(Node* node);
bool checkInheritedPropertiesAreIdentical(InterfaceType* type, Node* typeNode);
void checkTypeForDuplicateIndexSignatures(Node* node);
void checkIndexConstraints(Type* type, Symbol* symbol, bool isStaticIndex = false);
Node* getLocalIndexDeclaration(Type* type, IndexInfo* info);
void checkIndexConstraintForProperty(Type* type, Symbol* prop, Type* propNameType, Type* propType);
void checkIndexConstraintForIndexSignature(Type* type, IndexInfo* checkInfo);
void checkDecoratorMetadataOfNode(Node* node);
void checkDecoratorMetadataTypeNode(Node* typeNode);
struct IterationTypesResolver;
static const IterationTypesResolver& iterationTypesResolver(bool isAsync);
Type* resolveIterationType(const IterationTypesResolver& resolver, Type* type, Node* errorNode);
IterationTypes* createIterationTypes(Type* yieldType, Type* returnType, Type* nextType);
IterationTypes* getAnyIterationTypes();
IterationTypes* combineIterationTypes(const std::vector<IterationTypes*>& array);
IterationTypes* getAsyncFromSyncIterationTypes(IterationTypes* types, Node* errorNode);
IterationTypes* getIterationTypesOfIterableWorker(Type* type, std::uint32_t use, Node* errorNode, ErrorOutputContainer* errorOutput);
IterationTypes* getIterationTypesOfIterableFast(Type* type, const IterationTypesResolver& resolver);
IterationTypes* getIterationTypesOfIterableSlow(Type* type, const IterationTypesResolver& resolver, Node* errorNode, ErrorOutputContainer* errorOutput);
bool isReferenceToBuiltinIterator(Type* type, const IterationTypesResolver& resolver);
IterationTypes* getIterationTypesOfIteratorWorker(Type* type, const IterationTypesResolver& resolver, Node* errorNode, ErrorOutputContainer* errorOutput);
IterationTypes* getIterationTypesOfIteratorResult(Type* type);
IterationTypes* getIterationTypesOfMethod(Type* type, const IterationTypesResolver& resolver, const char* methodName, Node* errorNode, ErrorOutputContainer* errorOutput);
