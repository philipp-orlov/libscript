// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0
// Members of Checker that only symbols.cpp and symbols2.cpp use, but for the first group.

// ---- for the other parts too ----
/// pushTypeResolution looks for a cycle from here on. getResolvedSignature sets it to "int(resolutionTargets.size())" while
/// it works on a call that has no signature yet, and puts the old value back.
int resolutionStart = 0;
PoolVector<const void*> resolutionTargets;
/// The import a symbol of resolveESModuleSymbol was made for ("links.originatingImport"), or null: for the hint
/// "Type originates at this import" (TS7038).
Node* getOriginatingImport(Symbol* symbol) const;
/// The message for a name that is not there: "Cannot find name", with a hint for the names of Node.js, Bun, jQuery, test
/// runners and newer libraries.
const Message& getCannotFindNameDiagnosticForName(const Node* node);
/// The type of "import x from", "import * as x from" and "import()" of a module without a default export of its own.
Type* getTypeWithSyntheticDefaultOnly(Type* type, Symbol* symbol, Symbol* originalSymbol, Node* moduleSpecifier);
Type* getTypeWithSyntheticDefaultImportType(Type* type, Symbol* symbol, Symbol* originalSymbol, Node* moduleSpecifier);
/// The exports of a module with those of "export *", worked out anew: getResolvedMembersOrExportsOfSymbol adds the late bound
/// ones to them. All others call getExportsOfModule.
SymbolTable* getExportsOfModuleWorker(Symbol* moduleSymbol);
/// True where a type-only import may be named: a type, a type query, "implements" and the like.
static bool isValidTypeOnlyAliasUseSite(const Node* useSite);
/// "verbatimModuleSyntax" or "isolatedModules": the option that a message names.
const char* getIsolatedModulesLikeFlagName() const;

// ---- setup ----
void initializeTypes();
void initializeTypeChecker();
void mergeModuleAugmentation(Node* moduleName);
void addUndefinedToGlobalsOrErrorOnRedeclaration();

// ---- errors ----
/// They live in the arena: addDiagnostic gives their addresses away. The key null is for errors about no file.
std::unordered_map<const SourceFile*, std::vector<Diagnostic*>> diagnosticsOfFile_;
const SourceFile* checkedFile_ = nullptr;
Diagnostic suggestion_;                ///< where errorOrSuggestion lets the caller write what nobody reads
std::vector<std::function<void()>> deferredDiagnosticsCallbacks_;
bool eagerDiagnostics_ = false;        ///< while a file is checked, addLazyDiagnostic runs its check at once
void ensurePendingDiagnosticWorkComplete();
Diagnostic* lookupOrIssueError(const Node* location, const Message& message, const MessageArgs& args);

// ---- circularities ----
std::vector<TypeSystemPropertyName> resolutionPropertyNames_;
PoolVector<char> resolutionResults_;
int findResolutionCycleStartIndex(const void* target, TypeSystemPropertyName property);
bool resolutionTargetHasProperty(const void* target, TypeSystemPropertyName property);

// ---- merging ----
PointerPages<Symbol> mergedSymbols_;   ///< by Symbol::id
void recordMergedSymbol(Symbol* target, Symbol* source);
void reportMergeSymbolError(Symbol* target, Symbol* source);
void addDuplicateDeclarationErrorsForSymbols(Symbol* target, const Message& message, const std::string& symbolName, Symbol* source);
void addDuplicateDeclarationError(Node* node, const Message& message, const std::string& symbolName, const PoolVector<Node*>& relatedNodes);
std::unordered_map<const Node*, std::uint32_t> syntheticIds_;
std::uint32_t nextSyntheticId_ = 0;

// ---- names ----
using SymbolLookup = FunctionRef<Symbol*(const SymbolTable*, Atom, std::uint32_t)>;
Symbol* resolveNameHelper(const Node* location, Atom name, std::uint32_t meaning, const Message* nameNotFoundMessage, bool isUse, bool excludeGlobals, SymbolLookup lookup);
bool useOuterVariableScopeInParameter(Symbol* result, Node* location, Node* lastLocation);
bool requiresScopeChange(const Node* node, ScriptTarget target);
Symbol* getSuggestionForSymbolNameLookup(const SymbolTable* symbols, Atom name, std::uint32_t meaning);
void onFailedToResolveSymbol(const Node* errorLocation, Atom name, std::uint32_t meaning, const Message& nameNotFoundMessage);
void onSuccessfullyResolvedSymbol(const Node* errorLocation, Symbol* result, std::uint32_t meaning, Node* lastLocation, Node* associatedDeclaration, bool withinDeferredContext);
bool checkAndReportErrorForInvalidInitializer(const Node* errorLocation, Atom name, Node* propertyWithInvalidInitializer, Symbol* result);
bool checkAndReportErrorForMissingPrefix(const Node* errorLocation, Atom name);
bool checkAndReportErrorForExtendingInterface(const Node* errorLocation);
bool checkAndReportErrorForUsingTypeAsNamespace(const Node* errorLocation, Atom name, std::uint32_t meaning);
bool checkAndReportErrorForUsingValueAsType(const Node* errorLocation, Atom name, std::uint32_t meaning);
bool checkAndReportErrorForExportingPrimitiveType(const Node* errorLocation, Atom name);
bool checkAndReportErrorForUsingTypeAsValue(const Node* errorLocation, Atom name, std::uint32_t meaning);
bool checkAndReportErrorForUsingNamespaceAsTypeOrValue(const Node* errorLocation, Atom name, std::uint32_t meaning);
bool maybeMappedType(const Node* node, Symbol* symbol);
Symbol* resolveQualifiedName(Node* name, Node* left, Node* right, std::uint32_t meaning, bool ignoreErrors, const Node* location);
Symbol* tryGetQualifiedNameAsValue(Node* node);
Symbol* getSuggestedSymbolForNonexistentModule(Node* name, Symbol* targetModule);
bool isPropertyInitializedInStaticBlocks(Node* propName, Type* propType, Node* classNode, std::uint32_t startPos, std::uint32_t endPos);
bool isUsedInFunctionOrInstanceProperty(const Node* usage, Node* declaration, const Node* declContainer);

// ---- aliases ----
Symbol* resolveExportByName(Symbol* moduleSymbol, Atom name, Node* sourceNode, bool dontResolveAlias);
bool isOnlyImportableAsDefault(Node* usage, Symbol* resolvedModule);
bool canHaveSyntheticDefault(SourceFile* file, Symbol* moduleSymbol, bool dontResolveAlias, Node* usage);
Symbol* getTargetOfImportEqualsDeclaration(Node* node);
void checkAndReportErrorForResolvingImportAliasToTypeOnlySymbol(Node* node);
Symbol* getTargetOfImportClause(Node* node);
Symbol* getTargetOfModuleDefault(Symbol* moduleSymbol, Node* node, bool dontResolveAlias);
void reportNonDefaultExport(Symbol* moduleSymbol, Node* node);
Symbol* getTargetOfNamespaceImportOrExport(Node* node, Node* moduleSpecifier, bool dontRecursivelyResolve);
Symbol* combineValueAndTypeSymbols(Symbol* valueSymbol, Symbol* typeSymbol);
Symbol* getExportOfModuleByName(Symbol* symbol, Atom name, Node* specifier, bool dontResolveAlias);
void errorNoModuleMemberSymbol(Symbol* moduleSymbol, Symbol* targetSymbol, Node* node, Node* name);
void reportNonExportedMember(Node* node, Node* name, const std::string& declarationName, Symbol* moduleSymbol, const std::string& moduleName);
Symbol* getTargetOfImportSpecifier(Node* node);
Symbol* getTargetOfExportSpecifier(Node* node, std::uint32_t meaning);
Symbol* getTargetOfAliasLikeExpression(Node* expression);
Symbol* getSymbolIfSameReference(Symbol* s1, Symbol* s2);
Symbol* resolveIndirectionAlias(Symbol* source, Symbol* target);

// ---- modules ----
/// "declare module "*.css"", with the attributes an import must have (TypeScript 7.1).
struct PatternAmbientModule
{
    std::string prefix, suffix;
    Node* attributes = nullptr;  ///< the type literal of "with { type: 'css' }", or null
    Symbol* symbol = nullptr;
};
std::vector<PatternAmbientModule> patternAmbientModules_;
std::unordered_map<std::string, Symbol*> patternAmbientModuleAugmentations_;
void mergePatternAmbientModules();
Type* getImportAttributesTypeOfSpecifier(const Node* specifier);
const PatternAmbientModule* findPatternAmbientModule(std::string_view moduleReference, Type* attributesType);
std::unordered_map<const Symbol*, Node*> originatingImports_;
/// "defaultOnlyType" and "syntheticType" of TypeScript's SyntheticDefaultModuleType, by the type of the module.
std::unordered_map<const Type*, Type*> defaultOnlyTypes_, syntheticDefaultTypes_;
void errorOnImplicitAnyModule(bool isError, Node* errorNode, const ResolvedModule& resolvedModule, std::string_view moduleReference);
DiagnosticMessageChain* createModuleNotFoundChain(const ResolvedModule& resolvedModule, std::string_view moduleReference, const std::string& packageName);
DiagnosticMessageChain* createModeMismatchDetails(const SourceFile* file);
bool hasSignatures(Type* type);
Symbol* cloneTypeAsModuleType(Symbol* symbol, Type* moduleType, Node* referenceParent);
Type* createDefaultPropertyWrapperForModule(Symbol* symbol, Symbol* originalSymbol, Symbol* anonymousSymbol = nullptr);
struct ExportsOfModule;
SymbolTable* visitExportsOfModule(ExportsOfModule& state, Symbol* symbol, Node* exportStar, bool isTypeOnlyVisit);

// ---- global types ----
/// The ones that are looked up when they are first needed, by the place of their getter in symbols2.cpp.
Type* deferredGlobalTypes_[48] = {};
Symbol* deferredGlobalSymbols_[16] = {};
TypeVec deferredGlobalBuiltinIteratorTypes_, deferredGlobalBuiltinAsyncIteratorTypes_;
Type* getDeferredGlobalType(int slot, const char* name, int arity, bool reportErrors);
Symbol* getDeferredGlobalTypeAliasSymbol(int slot, const char* name, int arity, bool reportErrors);
Symbol* getGlobalValueSymbol(const char* name, bool reportErrors);
Symbol* getGlobalTypeSymbol(const char* name, bool reportErrors);
