// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The checker: TypeScript's checker.ts, function by function under the same names, in the files the comments name.
//
// One checker works on one thread. It reads the program's trees and symbols, and keeps what it finds out in its own links.
// Conventions, where C++ needs one:
//  - "undefined" is a null pointer. A "const TypeVec*" parameter may be null where TypeScript's may be undefined.
//  - A "getX(node)" that reports as it goes reports once: results are cached in the links, as in TypeScript.
//  - The private helpers and state of one file are declared in its own "decl_<file>.inc", which this class includes.
#pragma once

#include "script/internal/tsc/types.hpp"
#include "script/internal/tsc/utilities.hpp"

namespace script {
namespace internal {
namespace tsc {

/// Pointers by a dense number. Only the parts of the numbers that have one take memory.
template <class T>
class PointerPages
{
public:
    PointerPages() = default;
    PointerPages(const PointerPages&) = delete;
    PointerPages& operator=(const PointerPages&) = delete;
    ~PointerPages()
    {
        for (T** page : pages_)
            if (page)
                PoolMemory::give(page, kPage);
    }
    T*& slot(std::uint32_t id)
    {
        const std::size_t page = id >> kBits;
        if (page >= pages_.size())
            pages_.resize(page + 1);
        if (!pages_[page])
            pages_[page] = static_cast<T**>(std::memset(PoolMemory::take(kPage), 0, kPage));
        return pages_[page][id & ((1u << kBits) - 1)];
    }
    T* get(std::uint32_t id) const
    {
        const std::size_t page = id >> kBits;
        return page < pages_.size() && pages_[page] ? pages_[page][id & ((1u << kBits) - 1)] : nullptr;
    }

private:
    static constexpr unsigned kBits = 7;
    static constexpr std::size_t kPage = sizeof(T*) << kBits;
    std::vector<T**> pages_;
};
/// Objects by a dense number, made when they are first asked for.
template <class T>
class Pages
{
public:
    T& at(std::uint32_t id)
    {
        T*& slot = slots_.slot(id);
        if (!slot)
            slot = arena_.make<T>();
        return *slot;
    }
    const T* find(std::uint32_t id) const { return slots_.get(id); }

private:
    PointerPages<T> slots_;
    Arena arena_;
};

/// An argument of a message: text, a name or a number.
struct MessageArg
{
    std::string text;
    MessageArg(std::string s) : text(std::move(s)) {}
    MessageArg(std::string_view s) : text(s) {}
    MessageArg(const char* s) : text(s) {}
    MessageArg(Atom a) : text(str(a)) {}
    template <NodeField F>
    MessageArg(const NodePart<Atom, F>& a) : text(str(a)) {}
    MessageArg(int n) : text(std::to_string(n)) {}
    MessageArg(std::size_t n) : text(std::to_string(n)) {}
    MessageArg(std::uint32_t n) : text(std::to_string(n)) {}
};
using MessageArgs = std::vector<MessageArg>;

/// What pushTypeResolution guards: a property whose value may depend on itself.
enum class TypeSystemPropertyName : std::uint8_t
{
    Type, ResolvedBaseConstructorType, DeclaredType, ResolvedReturnType, ResolvedBaseConstraint, ResolvedTypeArguments,
    ResolvedBaseTypes, WriteType, ParameterInitializerContainsUndefined, EnumTagType,
};

/// A relation between types, with the results so far.
struct Relation
{
    enum Result : std::uint8_t { None = 0, Succeeded = 1, Failed = 2, ReportsUnmeasurable = 8, ReportsUnreliable = 16,
                                 ReportsMask = ReportsUnmeasurable | ReportsUnreliable, ComplexityOverflow = 32, StackDepthOverflow = 64, Overflow = ComplexityOverflow | StackDepthOverflow };
    IdMap<std::uint8_t> results;
};

/// Places to report to while something is only tried: "containingMessageChain" and "errorOutputContainer" of TypeScript.
struct ErrorOutputContainer
{
    std::vector<Diagnostic> errors;
    bool skipLogging = false;
};

/// Flags of typeToString (TypeFormatFlags) and symbolToString (SymbolFormatFlags).
namespace TypeFormatFlags {
enum : std::uint32_t
{
    None = 0, NoTruncation = 1u << 0, WriteArrayAsGenericType = 1u << 1, UseFullyQualifiedType = 1u << 2,
    SuppressAnyReturnType = 1u << 3, WriteTypeArgumentsOfSignature = 1u << 4, MultilineObjectLiterals = 1u << 5,
    UseStructuralFallback = 1u << 6, OmitThisParameter = 1u << 7, InTypeAlias = 1u << 8, UseAliasDefinedOutsideCurrentScope = 1u << 9,
    AllowUniqueESSymbolType = 1u << 10, NoTypeReduction = 1u << 11, InElementType = 1u << 12, InFirstTypeArgument = 1u << 13,
    WriteArrowStyleSignature = 1u << 14, WriteClassExpressionAsTypeLiteral = 1u << 15,
};
}
namespace SymbolFormatFlags { enum : std::uint32_t { None = 0, WriteTypeParametersOrArguments = 1, UseOnlyExternalAliasing = 2, AllowAnyNodeKind = 4, UseAliasDefinedOutsideCurrentScope = 8 }; }

/// A set of flow types a loop is being worked out for, and the caches of one reference (flow.cpp).
struct FlowState;

class Checker
{
public:
    explicit Checker(const Program& program);
    ~Checker();
    /// Finds the errors of one file (getDiagnosticsWorker). It may find some in other files too.
    void checkFile(SourceFile* file);
    /// The errors found in a file so far: semantic ones only, with @ts-ignore not yet applied.
    std::vector<Diagnostic> getDiagnosticsWithoutCheck(SourceFile* file);
    /// The errors that a declaration file for "file" would have. Only for files without other errors.
    std::vector<Diagnostic> getDeclarationDiagnostics(SourceFile* file);
    /// Errors about no file: a global type that is missing, a conflict of global declarations.
    std::vector<Diagnostic> getGlobalDiagnostics();
    bool foundSharedDiagnostics = false;  ///< "checkFile" has found errors in another file, or about no file

    const Program& program;
    const CompilerOptions& options;
    Arena arena;

    // ---- the options, worked out (setup in symbols.cpp) ----
    ScriptTarget languageVersion;
    ModuleKind moduleKind;
    bool legacyDecorators, emitStandardClassFields, allowSyntheticDefaultImports, strictNullChecks, strictFunctionTypes,
        strictBindCallApply, strictPropertyInitialization, strictBuiltinIteratorReturn, noImplicitAny, noImplicitThis,
        useUnknownInCatchVariables, exactOptionalPropertyTypes, noUncheckedSideEffectImports, noUncheckedIndexedAccess,
        isolatedModulesLikeFlagName;

    // ---- the types there is one of ----
    Type *anyType, *autoType, *wildcardType, *blockedStringType, *errorType, *unresolvedType, *nonInferrableAnyType, *intrinsicMarkerType,
        *unknownType, *undefinedType, *undefinedWideningType, *missingType, *undefinedOrMissingType, *optionalType, *nullType,
        *nullWideningType, *stringType, *numberType, *bigintType, *falseType, *regularFalseType, *trueType, *regularTrueType, *booleanType,
        *esSymbolType, *voidType, *neverType, *silentNeverType, *implicitNeverType, *unreachableNeverType, *nonPrimitiveType,
        *stringOrNumberType, *stringNumberSymbolType, *numberOrBigIntType, *numericStringType, *templateConstraintType, *uniqueLiteralType;
    Type *emptyObjectType, *emptyJsxObjectType, *emptyFreshJsxObjectType, *emptyTypeLiteralType, *unknownEmptyObjectType, *unknownUnionType,
        *emptyGenericType, *anyFunctionType, *noConstraintType, *circularConstraintType, *resolvingDefaultType;
    Type *markerSuperType, *markerSubType, *markerOtherType, *markerSuperTypeForCheck, *markerSubTypeForCheck;
    TypeMapper *restrictiveMapper, *permissiveMapper, *uniqueLiteralMapper, *reportUnreliableMapper, *reportUnmeasurableMapper;
    TypePredicate* noTypePredicate;
    Signature *anySignature, *unknownSignature, *resolvingSignature, *silentNeverSignature;
    IndexInfo *enumNumberIndexInfo, *anyBaseTypeIndexInfo;
    SymbolTable* emptySymbols;
    Symbol *unknownSymbol, *resolvingSymbol, *undefinedSymbol, *globalThisSymbol, *argumentsSymbol, *requireSymbol, *emptyTypeLiteralSymbol, *unboundTypeParameter,
        *unresolvedSymbols;
    SymbolTable* globals;
    // the global types, looked up when the checker starts or (functions below) when they are first needed
    Type *globalObjectType, *globalFunctionType, *globalCallableFunctionType, *globalNewableFunctionType, *globalArrayType,
        *globalReadonlyArrayType, *globalStringType, *globalNumberType, *globalBooleanType, *globalRegExpType, *globalThisType,
        *anyArrayType, *autoArrayType, *anyReadonlyArrayType;
    Relation subtypeRelation, strictSubtypeRelation, assignableRelation, comparableRelation, identityRelation, enumRelation;

    // ---- counters and limits ----
    std::uint32_t typeCount = 0, symbolCount = 0, signatureCount = 0;
    std::uint64_t totalInstantiationCount = 0;
    std::uint32_t instantiationCount = 0, instantiationDepth = 0;
    int inlineLevel = 0;
    Node* currentNode = nullptr;
    Node* expressionInPrint = nullptr;  // whose type is found for the text of an error

#include "script/internal/tsc/decl_symbols.inc"
#include "script/internal/tsc/decl_declared.inc"
#include "script/internal/tsc/decl_typenodes.inc"
#include "script/internal/tsc/decl_relations.inc"
#include "script/internal/tsc/decl_inference.inc"
#include "script/internal/tsc/decl_printing.inc"
#include "script/internal/tsc/decl_calls.inc"
#include "script/internal/tsc/decl_expressions.inc"
#include "script/internal/tsc/decl_statements.inc"
#include "script/internal/tsc/decl_grammar.inc"
#include "script/internal/tsc/decl_flow.inc"

    // ======================================================== symbols.cpp ===
    // links
    NodeLinks& getNodeLinks(const Node* node) { return nodeLinks_.at(node->id ? node->id : syntheticId(node)); }
    SymbolLinks& getSymbolLinks(const Symbol* symbol) { return symbolLinks_.at(symbol->id); }
    std::uint32_t syntheticId(const Node* node);
    /// A node of the checker's own, for a place that needs an expression where the source has none.
    Node* createSyntheticExpression(Node* parent, Type* type, bool isSpread = false, Node* tupleNameSource = nullptr);
    // errors
    Diagnostic* error(const Node* location, const Message& message, const MessageArgs& args = {});
    Diagnostic createError(const Node* location, const Message& message, const MessageArgs& args = {});
    Diagnostic* errorAt(SourceFile* file, std::uint32_t start, std::uint32_t length, const Message& message, const MessageArgs& args = {});
    Diagnostic* errorOrSuggestion(bool isError, const Node* location, const Message& message, const MessageArgs& args = {});
    Diagnostic* errorAndMaybeSuggestAwait(const Node* location, bool maybeMissingAwait, const Message& message, const MessageArgs& args = {});
    /// Adds a finished error. The answer is where it now is, for addRelatedInfo; it stays valid.
    Diagnostic* addDiagnostic(Diagnostic diagnostic);
    static void addRelatedInfo(Diagnostic* diagnostic, Diagnostic related);
    DiagnosticMessageChain* chainDiagnosticMessages(const DiagnosticMessageChain* details, const Message& message, const MessageArgs& args = {});
    Diagnostic createDiagnosticForNodeFromMessageChain(const Node* node, const DiagnosticMessageChain* chain, std::vector<Diagnostic> related = {});
    Diagnostic createDiagnosticForNode(const Node* node, const Message& message, const MessageArgs& args = {});
    /// Runs "check" last, as TypeScript's addLazyDiagnostic does.
    void addLazyDiagnostic(std::function<void()> check);
    // circularities
    bool pushTypeResolution(const void* target, TypeSystemPropertyName property);
    bool popTypeResolution();
    // making and merging symbols
    Symbol* createSymbol(std::uint32_t flags, Atom name, std::uint32_t checkFlags = 0);  ///< transient
    Symbol* createParameter(Atom name, Type* type);
    Symbol* createProperty(Atom name, Type* type);
    Symbol* getMergedSymbol(Symbol* symbol);
    Symbol* cloneSymbol(Symbol* symbol);
    Symbol* mergeSymbol(Symbol* target, Symbol* source, bool unidirectional = false);
    void mergeSymbolTable(SymbolTable* target, const SymbolTable* source, bool unidirectional = false, Symbol* mergedParent = nullptr);
    Symbol* getSymbolOfDeclaration(const Node* declaration);
    Symbol* getSymbolOfNode(const Node* node);
    Symbol* getParentOfSymbol(Symbol* symbol);
    Symbol* getSymbol(const SymbolTable* symbols, Atom name, std::uint32_t meaning);
    Symbol* getExportSymbolOfValueSymbolIfExported(Symbol* symbol);
    bool symbolIsValue(Symbol* symbol, bool includeTypeOnlyMembers = false);
    Atom getSymbolNameForPrivateIdentifier(Symbol* containingClassSymbol, Atom description);
    // looking names up
    Symbol* resolveName(const Node* location, Atom name, std::uint32_t meaning, const Message* nameNotFoundMessage, bool isUse, bool excludeGlobals = false);
    Symbol* resolveNameForSymbolSuggestion(const Node* location, Atom name, std::uint32_t meaning);
    Symbol* getSuggestedSymbolForNonexistentSymbol(const Node* location, Atom name, std::uint32_t meaning);
    Symbol* getSpellingSuggestionForName(std::string_view name, const SymbolVec& symbols, std::uint32_t meaning);
    Symbol* resolveEntityName(Node* name, std::uint32_t meaning, bool ignoreErrors = false, bool dontResolveAlias = false, const Node* location = nullptr);
    Symbol* getResolvedSymbol(Node* identifier);
    void checkResolvedBlockScopedVariable(Symbol* result, const Node* errorLocation);
    bool isBlockScopedNameDeclaredBeforeUse(Node* declaration, const Node* usage);
    void markSymbolReferenced(Symbol* symbol, std::uint32_t meaning);
    bool symbolReferenced(Symbol* symbol, std::uint32_t meaning);
    // aliases and modules
    Symbol* resolveSymbol(Symbol* symbol, bool dontResolveAlias = false);
    Symbol* resolveAlias(Symbol* symbol);
    Symbol* tryResolveAlias(Symbol* symbol);
    Symbol* getTargetOfAliasDeclaration(Node* node, bool dontRecursivelyResolve = false);
    Symbol* getImmediateAliasedSymbol(Symbol* symbol);
    std::uint32_t getSymbolFlags(Symbol* symbol, bool excludeTypeOnlyMeanings = false, bool excludeLocalMeanings = false);
    Node* getDeclarationOfAliasSymbol(Symbol* symbol);
    Node* getTypeOnlyAliasDeclaration(Symbol* symbol, std::uint32_t meaning = 0);
    void markSymbolOfAliasDeclarationIfTypeOnly(Node* aliasDeclaration, Node* exportStarDeclaration = nullptr);
    Symbol* resolveExternalModuleName(const Node* location, Node* moduleReference, bool ignoreErrors = false);
    Symbol* resolveExternalModule(const Node* location, std::string_view moduleReference, const Message* moduleNotFoundError, Node* errorNode, bool isForAugmentation = false);
    Symbol* resolveExternalModuleSymbol(Symbol* moduleSymbol, bool dontResolveAlias = false);
    Symbol* resolveESModuleSymbol(Symbol* moduleSymbol, Node* node, Node* moduleSpecifier, bool dontRecursivelyResolve);
    Symbol* resolveImportSymbolType(Node* node, NodeLinks& links, Symbol* symbol, std::uint32_t meaning);
    Symbol* getExternalModuleMember(Node* node, Node* specifier, bool dontResolveAlias = false);
    bool hasExportAssignmentSymbol(Symbol* moduleSymbol);
    SymbolTable* getExportsOfSymbol(Symbol* symbol);
    SymbolTable* getExportsOfModule(Symbol* moduleSymbol);
    SymbolVec getExportsOfModuleAsArray(Symbol* moduleSymbol);
    Symbol* getPropertyOfVariable(Symbol* symbol, Atom name);
    Symbol* tryFindAmbientModule(std::string_view moduleName, bool withAugmentations);
    Symbol* getSymbolOfPartOfRightHandSideOfImportEquals(Node* entityName);
    // global types
    Symbol* getGlobalSymbol(Atom name, std::uint32_t meaning, const Message* diagnostic);
    Type* getGlobalType(Atom name, int arity, bool reportErrors);
    Symbol* getGlobalTypeAliasSymbol(Atom name, int arity, bool reportErrors);
    Type* getGlobalTypeOrUndefined(std::string_view name, int arity = 0);
    Type* getGlobalPromiseType(bool reportErrors);
    Type* getGlobalPromiseLikeType(bool reportErrors);
    Symbol* getGlobalPromiseConstructorSymbol(bool reportErrors);
    Type* getGlobalAsyncIterableType(bool reportErrors);
    Type* getGlobalAsyncIteratorType(bool reportErrors);
    Type* getGlobalAsyncIterableIteratorType(bool reportErrors);
    Type* getGlobalAsyncIteratorObjectType(bool reportErrors);
    Type* getGlobalAsyncGeneratorType(bool reportErrors);
    Type* getGlobalIterableType(bool reportErrors);
    Type* getGlobalIteratorType(bool reportErrors);
    Type* getGlobalIterableIteratorType(bool reportErrors);
    Type* getGlobalIteratorObjectType(bool reportErrors);
    Type* getGlobalGeneratorType(bool reportErrors);
    Type* getGlobalIteratorYieldResultType(bool reportErrors);
    Type* getGlobalIteratorReturnResultType(bool reportErrors);
    /// ArrayIterator, MapIterator, SetIterator, StringIterator; and their asynchronous counterparts.
    const TypeVec& getGlobalBuiltinIteratorTypes();
    const TypeVec& getGlobalBuiltinAsyncIteratorTypes();
    Type* getGlobalDisposableType(bool reportErrors);
    Type* getGlobalAsyncDisposableType(bool reportErrors);
    Type* getGlobalTypedPropertyDescriptorType();
    Type* getGlobalTemplateStringsArrayType();
    Type* getGlobalImportMetaType();
    Type* getGlobalImportCallOptionsType(bool reportErrors);
    Type* getGlobalAbstractModuleSourceType(bool reportErrors);
    Type* getGlobalImportAttributesType(bool reportErrors);
    Type* getGlobalClassDecoratorContextType(bool reportErrors);
    Type* getGlobalClassMethodDecoratorContextType(bool reportErrors);
    Type* getGlobalClassGetterDecoratorContextType(bool reportErrors);
    Type* getGlobalClassSetterDecoratorContextType(bool reportErrors);
    Type* getGlobalClassAccessorDecoratorContextType(bool reportErrors);
    Type* getGlobalClassAccessorDecoratorTargetType(bool reportErrors);
    Type* getGlobalClassAccessorDecoratorResultType(bool reportErrors);
    Type* getGlobalClassFieldDecoratorContextType(bool reportErrors);
    Symbol* getGlobalESSymbolConstructorSymbol(bool reportErrors);
    Symbol* getGlobalESSymbolConstructorTypeSymbol(bool reportErrors);
    Type* getGlobalESSymbolType();
    Type* getGlobalBigIntType();
    Symbol* getGlobalNaNSymbol();
    Symbol* getGlobalAwaitedSymbol(bool reportErrors);
    Symbol* getGlobalNoInferSymbol();
    Symbol* getGlobalOmitSymbol();
    Symbol* getGlobalExtractSymbol();
    Symbol* getGlobalRecordSymbol();
    Type* createPromiseType(Type* promisedType);
    Type* createPromiseReturnType(Node* func, Type* promisedType);

    // ======================================================== declared.cpp ===
    // the types of values
    Type* getTypeOfSymbol(Symbol* symbol);
    Type* getWriteTypeOfSymbol(Symbol* symbol);
    Type* getNonMissingTypeOfSymbol(Symbol* symbol);
    Type* getTypeOfVariableOrParameterOrProperty(Symbol* symbol);
    Type* getTypeOfAccessors(Symbol* symbol);
    Type* getTypeOfFuncClassEnumModule(Symbol* symbol);
    Type* getTypeOfEnumMember(Symbol* symbol);
    Type* getTypeOfAlias(Symbol* symbol);
    Type* getTypeOfInstantiatedSymbol(Symbol* symbol);
    Type* getTypeOfPrototypeProperty(Symbol* prototype);
    Type* getTypeOfPropertyOfType(Type* type, Atom name);
    Type* getTypeOfPropertyOrIndexSignatureOfType(Type* type, Atom name);
    Type* getTypeForVariableLikeDeclaration(Node* declaration, bool includeOptionality, std::uint32_t checkMode);
    Type* getWidenedTypeForVariableLikeDeclaration(Node* declaration, bool reportErrors = false);
    Type* widenTypeForVariableLikeDeclaration(Type* type, Node* declaration, bool reportErrors);
    Type* getTypeFromBindingPattern(Node* pattern, bool includePatternInType = false, bool reportErrors = false);
    Type* getTypeFromBindingElement(Node* element, bool includePatternInType, bool reportErrors);
    Type* getBindingElementTypeFromParentType(Node* declaration, Type* parentType, bool noTupleBoundsCheck = false);
    Type* getTypeForBindingElementParent(Node* node, std::uint32_t checkMode);
    Type* getTypeForBindingElement(Node* declaration);
    Type* getRestType(Type* source, const PoolVector<Node*>& properties, Symbol* symbol);
    Type* getTypeOfInitializer(Node* initializer);
    Type* getAnnotatedAccessorType(Node* accessor);
    Node* getAnnotatedAccessorTypeNode(const Node* accessor);
    Type* tryGetTypeFromEffectiveTypeNode(Node* node);
    Type* addOptionality(Type* type, bool isProperty = false, bool isOptional = true);
    bool declarationBelongsToPrivateAmbientMember(const Node* declaration);
    bool isConstructorDeclaredProperty(Symbol* symbol);
    void reportCircularityError(Symbol* symbol);
    // the types that are declared
    Type* getDeclaredTypeOfSymbol(Symbol* symbol);
    Type* tryGetDeclaredTypeOfSymbol(Symbol* symbol);
    InterfaceType* getDeclaredTypeOfClassOrInterface(Symbol* symbol);
    Type* getDeclaredTypeOfTypeAlias(Symbol* symbol);
    Type* getDeclaredTypeOfEnum(Symbol* symbol);
    Type* getDeclaredTypeOfEnumMember(Symbol* symbol);
    TypeParameter* getDeclaredTypeOfTypeParameter(Symbol* symbol);
    Type* getDeclaredTypeOfAlias(Symbol* symbol);
    TypeVec* getOuterTypeParameters(Node* node, bool includeThisTypes = false);
    TypeVec* getOuterTypeParametersOfClassOrInterface(Symbol* symbol);
    TypeVec* getLocalTypeParametersOfClassOrInterfaceOrTypeAlias(Symbol* symbol);
    TypeVec* appendTypeParameters(TypeVec* typeParameters, NodeList declarations);
    Type* getBaseConstructorTypeOfClass(InterfaceType* type);
    const TypeVec& getBaseTypes(InterfaceType* type);
    bool hasBaseType(Type* type, Type* checkBase);
    bool hasBaseType(Type* type, Type* checkBase, PoolVector<Type*>& visited);
    bool isMixinConstructorType(Type* type);
    bool isConstructorType(Type* type);
    Node* getBaseTypeNodeOfClass(InterfaceType* type);
    SignatureVec getConstructorsForTypeArguments(Type* type, const TypeVec* typeArguments);
    SignatureVec getInstantiatedConstructorsForTypeArguments(Type* type, const TypeVec* typeArguments, Node* location);
    // members
    ResolvedMembers* resolveStructuredTypeMembers(Type* type);
    SymbolTable* getMembersOfSymbol(Symbol* symbol);
    SymbolTable* getResolvedMembersOrExportsOfSymbol(Symbol* symbol, bool exports);
    Symbol* getLateBoundSymbol(Symbol* symbol);
    bool hasLateBindableName(const Node* node);
    bool hasBindableName(const Node* node);
    bool isLateBindableName(const Node* node);
    Atom getPropertyNameFromType(Type* stringLiteralNumberLiteralOrUnique);
    Type* getTypeWithThisArgument(Type* type, Type* thisArgument = nullptr, bool needApparentType = false);
    void setStructuredTypeMembers(StructuredType* type, SymbolTable* members, SignatureVec callSignatures, SignatureVec constructSignatures, IndexInfoVec indexInfos);
    ObjectType* createAnonymousType(Symbol* symbol, SymbolTable* members, SignatureVec callSignatures, SignatureVec constructSignatures, IndexInfoVec indexInfos);
    SignatureVec getUnionSignatures(const std::vector<SignatureVec>& signatureLists);
    SymbolTable* createSymbolTable(const SymbolVec* symbols = nullptr);
    void addInheritedMembers(SymbolTable* symbols, const SymbolVec& baseSymbols);
    /// The parts of a mapped type.
    Type* getTypeParameterFromMappedType(MappedType* type);
    Type* getConstraintTypeFromMappedType(MappedType* type);
    Type* getNameTypeFromMappedType(MappedType* type);
    Type* getTemplateTypeFromMappedType(MappedType* type);
    Type* getModifiersTypeFromMappedType(MappedType* type);
    std::uint32_t getMappedTypeModifiers(MappedType* type);
    int getMappedTypeOptionality(MappedType* type);
    int getCombinedMappedTypeOptionality(Type* type);
    Type* getHomomorphicTypeVariable(MappedType* type);
    Type* getApparentTypeOfMappedType(MappedType* type);
    Type* getResolvedApparentTypeOfMappedType(MappedType* type);
    Type* getLowerBoundOfKeyType(Type* type);
    bool isGenericMappedType(Type* type);
    bool isMappedTypeWithKeyofConstraintDeclaration(MappedType* type);
    enum class MappedTypeNameTypeKind { None, Filtering, Remapping };
    MappedTypeNameTypeKind getMappedTypeNameTypeKind(MappedType* type);
    void forEachMappedTypePropertyKeyTypeAndSignatureKeyType(Type* type, std::uint32_t include, bool stringsOnly, FunctionRef<void(Type*)> cb);
    // properties
    const SymbolVec& getPropertiesOfType(Type* type);
    const SymbolVec& getPropertiesOfMembers(const ResolvedMembers* resolved);
    const SymbolVec& getPropertiesOfObjectType(Type* type);
    std::size_t countMembers(Type* type);
    Type* getTypeWithFewestProperties(UnionOrIntersectionType* type);
    bool isMappingOfSameObjectType(const TypeVec& types);
    bool hasNeverReducedProperty(IntersectionType* type);
    const SymbolVec& getPropertiesOfUnionOrIntersectionType(UnionOrIntersectionType* type);
    Symbol* getPropertyOfObjectType(Type* type, Atom name);
    Symbol* getPropertyOfType(Type* type, Atom name, bool skipObjectFunctionPropertyAugment = false, bool includeTypeOnlyMembers = false);
    Symbol* getUnionOrIntersectionProperty(UnionOrIntersectionType* type, Atom name, bool skipObjectFunctionPropertyAugment = false);
    Symbol* getPropertyOfUnionOrIntersectionType(UnionOrIntersectionType* type, Atom name, bool skipObjectFunctionPropertyAugment = false);
    Symbol* getPropertyOfTypeNamed(Type* type, std::string_view name) { return getPropertyOfType(type, intern(name)); }
    std::uint32_t getDeclarationModifierFlagsFromSymbol(Symbol* s, bool isWrite = false);
    bool isReadonlySymbol(Symbol* symbol);
    bool isTypeAny(Type* type) { return type && (type->flags & TypeFlags::Any); }
    // signatures
    const SignatureVec& getSignaturesOfType(Type* type, SignatureKind kind);
    const SignatureVec& getSignaturesOfStructuredType(Type* type, SignatureKind kind);
    SignatureVec getSignaturesOfSymbol(Symbol* symbol);
    Signature* getSignatureFromDeclaration(Node* declaration);
    Signature* createSignature(Node* declaration, TypeVec* typeParameters, Symbol* thisParameter, SymbolVec parameters, Type* resolvedReturnType, TypePredicate* resolvedTypePredicate, int minArgumentCount, std::uint32_t flags);
    Signature* cloneSignature(Signature* signature);
    Signature* createUnionSignature(Signature* signature, SignatureVec unionSignatures);
    Signature* getOptionalCallSignature(Signature* signature, std::uint32_t callChainFlags);
    std::vector<SymbolVec> getExpandedParameters(Signature* signature, bool skipUnionExpanding = false);
    Type* getReturnTypeOfSignature(Signature* signature);
    Type* getReturnTypeFromAnnotation(Node* declaration);
    Type* getThisTypeOfSignature(Signature* signature);
    TypePredicate* getTypePredicateOfSignature(Signature* signature);
    TypePredicate* createTypePredicate(TypePredicateKind kind, Atom parameterName, int parameterIndex, Type* type);
    TypePredicate* getUnionOrIntersectionTypePredicate(const SignatureVec& signatures, std::uint32_t kind);
    bool isResolvingReturnTypeOfSignature(Signature* signature);
    Signature* getSignatureInstantiation(Signature* signature, const TypeVec* typeArguments, bool isJavascript, const TypeVec* inferredTypeParameters = nullptr);
    Signature* getSignatureInstantiationWithoutFillingInTypeArguments(Signature* signature, const TypeVec* typeArguments);
    Signature* getErasedSignature(Signature* signature);
    Signature* getCanonicalSignature(Signature* signature);
    Signature* getBaseSignature(Signature* signature);
    Type* getOrCreateTypeFromSignature(Signature* signature, const TypeVec* outerTypeParameters = nullptr);
    bool isGenericSignature(Signature* signature) { return signature->typeParameters != nullptr; }
    Type* tryGetRestTypeOfSignature(Signature* signature);
    bool isOptionalParameter(Node* node);
    bool isJSDocOptionalParameter(const Node* node);
    int getMinTypeArgumentCount(const TypeVec* typeParameters);
    TypeVec* fillMissingTypeArguments(const TypeVec* typeArguments, const TypeVec* typeParameters, int minTypeArgumentCount, bool isJavaScriptImplicitAny);
    bool hasCorrectTypeArgumentArity(Signature* signature, NodeList typeArguments);
    // index signatures
    const IndexInfoVec& getIndexInfosOfType(Type* type);
    const IndexInfoVec& getIndexInfosOfStructuredType(Type* type);
    IndexInfo* getIndexInfoOfType(Type* type, Type* keyType);
    Type* getIndexTypeOfType(Type* type, Type* keyType);
    IndexInfoVec getApplicableIndexInfos(Type* type, Type* keyType);
    IndexInfo* getApplicableIndexInfo(Type* type, Type* keyType);
    IndexInfo* getApplicableIndexInfoForName(Type* type, Atom name);
    bool isApplicableIndexType(Type* source, Type* target);
    IndexInfo* createIndexInfo(Type* keyType, Type* type, bool isReadonly, Node* declaration = nullptr, PoolVector<Node*> components = {});
    IndexInfoVec getIndexInfosOfSymbol(Symbol* symbol);
    IndexInfoVec getIndexInfosOfIndexSymbol(Symbol* indexSymbol, const SymbolVec& siblingSymbols);
    Symbol* getIndexSymbol(Symbol* symbol);
    // constraints, defaults, apparent types
    Type* getConstraintOfType(Type* type);
    Type* getConstraintOfTypeParameter(Type* typeParameter);
    Type* getConstraintFromTypeParameter(TypeParameter* typeParameter);
    Node* getConstraintDeclaration(Type* typeParameter);
    Type* getInferredTypeParameterConstraint(TypeParameter* typeParameter, bool omitTypeReferences = false);
    Type* getConstraintOfIndexedAccess(IndexedAccessType* type);
    Type* getConstraintOfConditionalType(ConditionalType* type);
    Type* getConstraintOfDistributiveConditionalType(ConditionalType* type);
    Type* getConstraintFromConditionalType(ConditionalType* type);
    Type* getDefaultConstraintOfConditionalType(ConditionalType* type);
    Type* getEffectiveConstraintOfIntersection(const TypeVec& types, bool targetIsUnion);
    Type* getBaseConstraintOfType(Type* type);
    Type* getBaseConstraintOrType(Type* type);
    Type* getResolvedBaseConstraint(Type* type);
    bool hasNonCircularBaseConstraint(Type* type);
    bool hasNonCircularConstraint(Type* typeParameter);
    Type* getDefaultFromTypeParameter(Type* typeParameter);
    bool hasNonCircularTypeParameterDefault(Type* typeParameter);
    bool hasTypeParameterDefault(Type* typeParameter);
    Type* getApparentType(Type* type);
    Type* getReducedType(Type* type);
    Type* getReducedApparentType(Type* type);
    Type* getReducedUnionType(UnionType* type);
    bool isNeverReducedProperty(Symbol* prop);
    DiagnosticMessageChain* elaborateNeverIntersection(DiagnosticMessageChain* errorInfo, Type* type);
    Symbol* getParentSymbolOfTypeParameter(TypeParameter* type);
    bool isThisTypeParameter(Type* type);

    // ======================================================= typenodes.cpp ===
    // making types
    Type* createTypeWithId(Type* type, std::uint32_t flags);  ///< numbers a new type
    ObjectType* createObjectType(std::uint32_t objectFlags, Symbol* symbol = nullptr);
    TypeParameter* createTypeParameter(Symbol* symbol = nullptr);
    Type* createIntrinsicType(std::uint32_t flags, const char* name, std::uint32_t objectFlags = 0, const char* debugName = nullptr);
    Type* getStringLiteralType(Atom value);
    Type* getStringLiteralType(std::string_view value) { return getStringLiteralType(intern(value)); }
    Type* getNumberLiteralType(double value);
    Type* getBigIntLiteralType(Atom digitsWithSign);
    Type* getEnumLiteralType(Atom stringValue, double numberValue, bool isString, std::uint32_t enumId, Symbol* symbol);
    Type* getESSymbolLikeTypeForNode(Node* node);
    Type* getFreshTypeOfLiteralType(Type* type);
    Type* getRegularTypeOfLiteralType(Type* type);
    bool isFreshLiteralType(Type* type);
    Type* getUnionType(const TypeVec& types, UnionReduction reduction = UnionReduction::Literal, Symbol* aliasSymbol = nullptr, const TypeVec* aliasTypeArguments = nullptr, Type* origin = nullptr);
    Type* getUnionTypeFromSortedList(TypeVec types, std::uint32_t objectFlags, Symbol* aliasSymbol = nullptr, const TypeVec* aliasTypeArguments = nullptr, Type* origin = nullptr);
    Type* getIntersectionType(const TypeVec& types, unsigned flags = IntersectionFlags::None, Symbol* aliasSymbol = nullptr, const TypeVec* aliasTypeArguments = nullptr);
    int compareTypes(Type* a, Type* b);              ///< the order of a union's members: TypeScript 7's CompareTypes
    int compareSymbols(Symbol* a, Symbol* b);
    bool containsType(const TypeVec& types, Type* type);
    IdKey getTypeListId(const TypeVec* types);
    IdKey getAliasId(Symbol* aliasSymbol, const TypeVec* aliasTypeArguments);
    std::uint32_t getPropagatingFlagsOfTypes(const TypeVec* types, std::uint32_t excludeKinds = 0);
    // references, arrays, tuples
    TypeReference* createTypeReference(InterfaceType* target, const TypeVec* typeArguments);
    TypeReference* createDeferredTypeReference(InterfaceType* target, Node* node, TypeMapper* mapper = nullptr, Symbol* aliasSymbol = nullptr, const TypeVec* aliasTypeArguments = nullptr);
    const TypeVec& getTypeArguments(Type* reference);
    /// The InterfaceType (or TupleType) a reference points to: "(type as TypeReference).target".
    InterfaceType* getTargetOfReference(Type* reference) { return static_cast<InterfaceType*>(static_cast<ObjectType*>(reference)->target); }
    int getTypeReferenceArity(Type* reference);
    Type* createTypeFromGenericGlobalType(Type* genericGlobalType, const TypeVec& typeArguments);
    Type* createArrayType(Type* elementType, bool readonly = false);
    Type* createTupleType(const TypeVec& elementTypes, const PoolVector<std::uint32_t>* elementFlags = nullptr, bool readonly = false, const PoolVector<Node*>& namedMemberDeclarations = {});
    TupleType* getTupleTargetType(const PoolVector<std::uint32_t>& elementFlags, bool readonly, const PoolVector<Node*>& namedMemberDeclarations);
    Type* createNormalizedTypeReference(InterfaceType* target, const TypeVec* typeArguments);
    Type* createNormalizedTupleType(TupleType* target, const TypeVec& elementTypes);
    Type* sliceTupleType(Type* type, int index, int endSkipCount = 0);
    Type* getRestTypeOfTupleType(Type* type);
    int getStartElementCount(TupleType* type, std::uint32_t flags);
    int getEndElementCount(TupleType* type, std::uint32_t flags);
    Type* getElementTypeOfSliceOfTupleType(Type* type, int index, int endSkipCount = 0, bool writing = false, bool noReductions = false);
    bool isArrayType(Type* type);
    bool isReadonlyArrayType(Type* type);
    bool isMutableArrayOrTuple(Type* type);
    bool isArrayOrTupleType(Type* type);
    bool isTupleType(Type* type);
    bool isGenericTupleType(Type* type);
    Type* getElementTypeOfArrayType(Type* type);
    // type nodes
    Type* getTypeFromTypeNode(Node* node);
    Type* getTypeFromTypeNodeWorker(Node* node);
    Type* getTypeFromTypeReference(Node* node);
    Type* getTypeReferenceType(Node* node, Symbol* symbol);
    Type* getTypeFromClassOrInterfaceReference(Node* node, Symbol* symbol);
    Type* getTypeFromTypeAliasReference(Node* node, Symbol* symbol);
    Type* getTypeAliasInstantiation(Symbol* symbol, const TypeVec* typeArguments, Symbol* aliasSymbol = nullptr, const TypeVec* aliasTypeArguments = nullptr);
    TypeVec* typeArgumentsFromTypeReferenceNode(Node* node);
    TypeVec getEffectiveTypeArguments(Node* node, const TypeVec& typeParameters);
    Symbol* resolveTypeReferenceName(Node* typeReference, std::uint32_t meaning, bool ignoreErrors = false);
    Symbol* getSymbolFromTypeReference(Node* node);
    Type* getTypeFromTypeQueryNode(Node* node);
    Type* getTypeFromThisTypeNode(Node* node);
    Type* getThisType(Node* node);
    Type* getTypeFromLiteralTypeNode(Node* node);
    Type* getConditionalFlowTypeOfType(Type* type, Node* node);
    Type* getImpliedConstraint(Type* type, Type* checkType, Type* extendsType);
    Symbol* getAliasSymbolForTypeNode(Node* node);
    TypeVec* getTypeArgumentsForAliasSymbol(Symbol* symbol);
    bool isUnwrappedReturnTypeUndefinedVoidOrAny(Node* func, Type* returnType);
    TypeVec* getInferTypeParameters(Node* conditionalTypeNode);
    // keyof, T[K], template literal types, string mappings
    Type* getIndexType(Type* type, std::uint32_t indexFlags = IndexFlags::None);
    Type* getExtractStringType(Type* type);
    Type* getLiteralTypeFromProperty(Symbol* prop, std::uint32_t include, bool includeNonPublic = false);
    Type* getLiteralTypeFromProperties(Type* type, std::uint32_t include, bool includeOrigin);
    Type* getIndexedAccessType(Type* objectType, Type* indexType, std::uint32_t accessFlags = 0, Node* accessNode = nullptr, Symbol* aliasSymbol = nullptr, const TypeVec* aliasTypeArguments = nullptr);
    Type* getIndexedAccessTypeOrUndefined(Type* objectType, Type* indexType, std::uint32_t accessFlags = 0, Node* accessNode = nullptr, Symbol* aliasSymbol = nullptr, const TypeVec* aliasTypeArguments = nullptr);
    Type* getPropertyTypeForIndexType(Type* originalObjectType, Type* objectType, Type* indexType, Type* fullIndexType, Node* accessNode, std::uint32_t accessFlags);
    Type* getActualTypeVariable(Type* type);
    Type* getSimplifiedType(Type* type, bool writing);
    Type* getSimplifiedTypeOrConstraint(Type* type);
    Type* getTemplateLiteralType(const PoolVector<Atom>& texts, const TypeVec& types);
    Type* getStringMappingType(Symbol* symbol, Type* type);
    bool isPatternLiteralType(Type* type);
    bool isValidIndexKeyType(Type* type);
    bool isPatternLiteralPlaceholderType(Type* type);
    bool isGenericObjectType(Type* type);
    bool isGenericIndexType(Type* type);
    std::uint32_t getGenericObjectFlags(Type* type);
    bool isGenericType(Type* type) { return getGenericObjectFlags(type) != 0; }
    bool shouldDeferIndexType(Type* type, std::uint32_t indexFlags = 0);
    // conditional and substitution types
    Type* getConditionalType(ConditionalRoot* root, TypeMapper* mapper, bool forConstraint, Symbol* aliasSymbol = nullptr, const TypeVec* aliasTypeArguments = nullptr);
    Type* getTrueTypeFromConditionalType(ConditionalType* type);
    Type* getFalseTypeFromConditionalType(ConditionalType* type);
    Type* getInferTrueTypeFromConditionalType(ConditionalType* type);
    Type* getSubstitutionType(Type* baseType, Type* constraint);
    Type* getSubstitutionIntersection(SubstitutionType* type);
    Type* getNoInferType(Type* type);
    bool isNoInferType(Type* type);
    // spreads
    Type* getSpreadType(Type* left, Type* right, Symbol* symbol, std::uint32_t objectFlags, bool readonly);
    bool isValidSpreadType(Type* type);
    Symbol* getSpreadSymbol(Symbol* prop, bool readonly);
    // mappers and instantiation
    TypeMapper* createTypeMapper(const TypeVec& sources, const TypeVec* targets);
    TypeMapper* makeUnaryTypeMapper(Type* source, Type* target);
    TypeMapper* makeFunctionTypeMapper(PoolFunction<Type*(Type*)> func);
    TypeMapper* makeDeferredTypeMapper(const TypeVec& sources, PoolVector<PoolFunction<Type*()>> targets);
    TypeMapper* combineTypeMappers(TypeMapper* mapper1, TypeMapper* mapper2);
    TypeMapper* mergeTypeMappers(TypeMapper* mapper1, TypeMapper* mapper2);
    TypeMapper* prependTypeMapping(Type* source, Type* target, TypeMapper* mapper);
    TypeMapper* appendTypeMapping(TypeMapper* mapper, Type* source, Type* target);
    TypeMapper* createTypeEraser(const TypeVec& sources);
    TypeMapper* createBackreferenceMapper(InferenceContext* context, std::size_t index);
    Type* getMappedType(Type* type, TypeMapper* mapper);
    Type* instantiateType(Type* type, TypeMapper* mapper);
    Type* instantiateTypeWithAlias(Type* type, TypeMapper* mapper, Symbol* aliasSymbol, const TypeVec* aliasTypeArguments);
    TypeVec instantiateTypes(const TypeVec& types, TypeMapper* mapper);
    TypeVec* instantiateTypesOrNull(const TypeVec* types, TypeMapper* mapper);
    Signature* instantiateSignature(Signature* signature, TypeMapper* mapper, bool eraseTypeParameters = false);
    SignatureVec instantiateSignatures(const SignatureVec& signatures, TypeMapper* mapper);
    Symbol* instantiateSymbol(Symbol* symbol, TypeMapper* mapper);
    IndexInfo* instantiateIndexInfo(IndexInfo* info, TypeMapper* mapper);
    TypePredicate* instantiateTypePredicate(TypePredicate* predicate, TypeMapper* mapper);
    Type* getObjectTypeInstantiation(Type* type, TypeMapper* mapper, Symbol* aliasSymbol = nullptr, const TypeVec* aliasTypeArguments = nullptr);
    Type* getPermissiveInstantiation(Type* type);
    Type* getRestrictiveInstantiation(Type* type);
    bool isTypeParameterPossiblyReferenced(TypeParameter* tp, Node* node);
    bool couldContainTypeVariables(Type* type);
    // over the members of a union
    Type* mapType(Type* type, FunctionRef<Type*(Type*)> mapper, bool noReductions = false);
    Type* mapTypeWithAlias(Type* type, FunctionRef<Type*(Type*)> mapper, Symbol* aliasSymbol, const TypeVec* aliasTypeArguments);
    Type* filterType(Type* type, FunctionRef<bool(Type*)> test);
    Type* removeType(Type* type, Type* targetType);
    bool someType(Type* type, FunctionRef<bool(Type*)> test);
    bool everyType(Type* type, FunctionRef<bool(Type*)> test);
    bool everyContainedType(Type* type, FunctionRef<bool(Type*)> test);
    void forEachType(Type* type, FunctionRef<void(Type*)> action);
    int countTypes(Type* type);
    Type* extractTypesOfKind(Type* type, std::uint32_t kind);
    bool maybeTypeOfKind(Type* type, std::uint32_t kind);
    bool allTypesAssignableToKind(Type* source, std::uint32_t kind, bool strict = false);
    bool isTypeAssignableToKind(Type* source, std::uint32_t kind, bool strict = false);

    // ======================================================= relations.cpp ===
    bool isTypeRelatedTo(Type* source, Type* target, Relation& relation);
    bool isTypeIdenticalTo(Type* a, Type* b) { return isTypeRelatedTo(a, b, identityRelation); }
    bool isTypeSubtypeOf(Type* a, Type* b) { return isTypeRelatedTo(a, b, subtypeRelation); }
    bool isTypeStrictSubtypeOf(Type* a, Type* b) { return isTypeRelatedTo(a, b, strictSubtypeRelation); }
    bool isTypeAssignableTo(Type* a, Type* b) { return isTypeRelatedTo(a, b, assignableRelation); }
    bool isTypeComparableTo(Type* a, Type* b) { return isTypeRelatedTo(a, b, comparableRelation); }
    bool areTypesComparable(Type* a, Type* b) { return isTypeComparableTo(a, b) || isTypeComparableTo(b, a); }
    bool isTypeDerivedFrom(Type* source, Type* target);
    bool isSimpleTypeRelatedTo(Type* s, Type* t, Relation& relation, FunctionRef<void(const Message&, const MessageArgs&)> errorReporter = nullptr);
    Ternary compareTypesIdentical(Type* a, Type* b);
    Ternary compareTypesAssignable(Type* a, Type* b);
    Ternary compareTypesSubtypeOf(Type* a, Type* b);
    bool checkTypeRelatedTo(Type* source, Type* target, Relation& relation, Node* errorNode, const Message* headMessage = nullptr, FunctionRef<DiagnosticMessageChain*()> containingMessageChain = nullptr, ErrorOutputContainer* errorOutput = nullptr);
    bool checkTypeAssignableTo(Type* source, Type* target, Node* errorNode, const Message* headMessage = nullptr, FunctionRef<DiagnosticMessageChain*()> containingMessageChain = nullptr, ErrorOutputContainer* errorOutput = nullptr);
    bool checkTypeAssignableToAndOptionallyElaborate(Type* source, Type* target, Node* errorNode, Node* expr, const Message* headMessage = nullptr, FunctionRef<DiagnosticMessageChain*()> containingMessageChain = nullptr);
    bool checkTypeRelatedToAndOptionallyElaborate(Type* source, Type* target, Relation& relation, Node* errorNode, Node* expr, const Message* headMessage, FunctionRef<DiagnosticMessageChain*()> containingMessageChain, ErrorOutputContainer* errorOutput);
    bool checkTypeComparableTo(Type* source, Type* target, Node* errorNode, const Message* headMessage = nullptr, FunctionRef<DiagnosticMessageChain*()> containingMessageChain = nullptr);
    bool elaborateError(Node* node, Type* source, Type* target, Relation& relation, const Message* headMessage, FunctionRef<DiagnosticMessageChain*()> containingMessageChain, ErrorOutputContainer* errorOutput);
    bool isSignatureAssignableTo(Signature* source, Signature* target, bool ignoreReturnTypes);
    Ternary compareSignaturesRelated(Signature* source, Signature* target, std::uint32_t checkMode, bool reportErrors, FunctionRef<void(const Message&, const MessageArgs&)> errorReporter, FunctionRef<void(Type*, Type*)> incompatibleErrorReporter, const TypeComparer& compareTypes, TypeMapper* reportUnreliableTypes);
    Ternary compareSignaturesIdentical(Signature* source, Signature* target, bool partialMatch, bool ignoreThisTypes, bool ignoreReturnTypes, FunctionRef<Ternary(Type*, Type*)> compareTypes);
    Ternary compareTypePredicatesIdentical(TypePredicate* source, TypePredicate* target, FunctionRef<Ternary(Type*, Type*)> compareTypes);
    Ternary compareProperties(Symbol* sourceProp, Symbol* targetProp, FunctionRef<Ternary(Type*, Type*)> compareTypes);
    bool isPropertyIdenticalTo(Symbol* sourceProp, Symbol* targetProp);
    bool isImplementationCompatibleWithOverload(Signature* implementation, Signature* overload);
    bool isTopSignature(Signature* s);
    bool isEnumTypeRelatedTo(Symbol* source, Symbol* target, FunctionRef<void(const Message&, const MessageArgs&)> errorReporter = nullptr);
    const PoolVector<std::uint32_t>& getVariances(InterfaceType* type);
    const PoolVector<std::uint32_t>& getAliasVariances(Symbol* symbol);
    std::uint32_t getTypeParameterModifiers(TypeParameter* tp);
    Type* createMarkerType(Symbol* symbol, Type* source, Type* target);
    Type* getNormalizedType(Type* type, bool writing);
    bool isEmptyObjectType(Type* type);
    bool isEmptyAnonymousObjectType(Type* type);
    bool isEmptyResolvedType(const ResolvedMembers* t);
    bool isWeakType(Type* type);
    bool hasCommonProperties(Type* source, Type* target, bool isComparingJsxAttributes);
    bool isKnownProperty(Type* targetType, Atom name, bool isComparingJsxAttributes);
    bool isExcessPropertyCheckTarget(Type* type);
    bool isObjectTypeWithInferableIndex(Type* type);
    bool isDeeplyNestedType(Type* type, const TypeVec& stack, int depth, int maxDepth = 3);
    const void* getRecursionIdentity(Type* type);
    PoolVector<Symbol*> getUnmatchedProperties(Type* source, Type* target, bool requireOptionalProperties, bool matchDiscriminantProperties, bool firstOnly = false);
    bool isUnmatchedProperty(Type* source, Symbol* targetProp, bool requireOptionalProperties, bool matchDiscriminantProperties);
    Symbol* getUnmatchedProperty(Type* source, Type* target, bool requireOptionalProperties, bool matchDiscriminantProperties);
    bool hasUnmatchedProperty(Type* source, Type* target, bool matchDiscriminantProperties);
    Type* findMatchingDiscriminantProperty(Type* source, UnionType* target, FunctionRef<Ternary(Type*, Type*)> isRelatedTo);
    Type* findMatchingTypeReferenceOrTypeAliasReference(Type* source, UnionType* unionTarget);
    Type* findBestTypeForObjectLiteral(Type* source, UnionType* unionTarget);
    Type* findBestTypeForInvokable(Type* source, UnionType* unionTarget);
    Type* findMostOverlappyType(Type* source, UnionType* unionTarget);
    Type* getBestMatchingType(Type* source, UnionType* target, FunctionRef<bool(Type*, Type*)> isRelatedTo = nullptr);
    Type* discriminateTypeByDiscriminableItems(UnionType* target, const std::vector<std::pair<PoolFunction<Type*()>, Atom>>& discriminators, FunctionRef<Ternary(Type*, Type*)> related);
    SymbolVec findDiscriminantProperties(const SymbolVec& sourceProperties, Type* target);
    bool isDiscriminantProperty(Type* type, Atom name);
    bool isUnitType(Type* type) { return (type->flags & TypeFlags::Unit) != 0; }
    bool isLiteralType(Type* type);
    bool isUnitLikeType(Type* type);
    Type* extractUnitType(Type* type);
    bool typeCouldHaveTopLevelSingletonTypes(Type* type);
    Signature* findMatchingSignature(const SignatureVec& signatureList, Signature* signature, bool partialMatch, bool ignoreThisTypes, bool ignoreReturnTypes);
    /// Drops the members that are subtypes of others; null when there are too many to compare (an error was reported).
    TypeVec* removeSubtypes(TypeVec types, bool hasObjectTypes);

    // ======================================================= inference.cpp ===
    InferenceContext* createInferenceContext(const TypeVec& typeParameters, Signature* signature, std::uint32_t flags, TypeComparer compareTypes = nullptr);
    InferenceContext* createInferenceContextWorker(PoolVector<InferenceInfo*> inferences, Signature* signature, std::uint32_t flags, TypeComparer compareTypes);
    InferenceContext* cloneInferenceContext(InferenceContext* context, std::uint32_t extraFlags = 0);
    InferenceContext* cloneInferredPartOfContext(InferenceContext* context);
    InferenceInfo* createInferenceInfo(Type* typeParameter);
    InferenceInfo* cloneInferenceInfo(InferenceInfo* inference);
    bool hasInferenceCandidates(const InferenceInfo* info);
    bool hasInferenceCandidatesOrDefault(const InferenceInfo* info);
    void clearCachedInferences(const PoolVector<InferenceInfo*>& inferences);
    void inferTypes(const PoolVector<InferenceInfo*>& inferences, Type* originalSource, Type* originalTarget, std::int32_t priority = 0, bool contravariant = false);
    void applyToParameterTypes(Signature* source, Signature* target, FunctionRef<void(Type*, Type*)> callback);
    void applyToReturnTypes(Signature* source, Signature* target, FunctionRef<void(Type*, Type*)> callback);
    Type* getInferredType(InferenceContext* context, std::size_t index);
    TypeVec getInferredTypes(InferenceContext* context);
    Type* inferTypeForHomomorphicMappedType(Type* source, MappedType* target, IndexType* constraint);
    ResolvedMembers* resolveReverseMappedTypeMembers(ReverseMappedType* type);
    Type* getTypeOfReverseMappedSymbol(Symbol* symbol);
    // (Without "compare" these use assignability.)
    PoolVector<Type*>* inferTypesFromTemplateLiteralType(Type* source, TemplateLiteralType* target, const TypeComparer& compare = nullptr);
    bool isTypeMatchedByTemplateLiteralType(Type* source, TemplateLiteralType* target, const TypeComparer& compare = nullptr);
    bool isValidTypeForTemplateLiteralPlaceholder(Type* source, Type* target, const TypeComparer& compare = nullptr);
    bool isValidNumberString(std::string_view s, bool roundTripOnly);
    bool isValidBigIntString(std::string_view s, bool roundTripOnly);
    bool isMemberOfStringMapping(Type* source, Type* target);
    bool isTypeParameterAtTopLevel(Type* type, Type* tp, int depth = 0);
    bool isTypeParameterAtTopLevelInReturnType(Signature* signature, Type* typeParameter);
    bool typesDefinitelyUnrelated(Type* source, Type* target);
    void addIntraExpressionInferenceSite(InferenceContext* context, Node* node, Type* type);
    void inferFromIntraExpressionSites(InferenceContext* context);
    // widening and best common types
    Type* getWidenedType(Type* type);
    Type* getWidenedTypeWithContext(Type* type, WideningContext* context);
    Type* getWidenedLiteralType(Type* type);
    Type* getWidenedUniqueESSymbolType(Type* type);
    Type* getWidenedLiteralLikeTypeForContextualType(Type* type, Type* contextualType);
    Type* getWidenedLiteralLikeTypeForContextualReturnTypeIfNeeded(Type* type, Type* contextualSignatureReturnType, bool isAsync);
    Type* getWidenedLiteralLikeTypeForContextualIterationTypeIfNeeded(Type* type, Type* contextualSignatureReturnType, IterationTypeKind kind, bool isAsyncGenerator);
    Type* getBaseTypeOfLiteralType(Type* type);
    Type* getBaseTypeOfLiteralTypeForComparison(Type* type);
    Type* getBaseTypeOfEnumLikeType(Type* type);
    Type* getRegularTypeOfObjectLiteral(Type* type);
    Type* getCommonSupertype(const TypeVec& types);
    Type* getCommonSubtype(const TypeVec& types);
    bool reportWideningErrorsInType(Type* type);
    enum class WideningKind { Normal, FunctionReturn, GeneratorNext, GeneratorYield };
    void reportErrorsFromWidening(Node* declaration, Type* type, WideningKind wideningKind = WideningKind::Normal);
    void reportImplicitAny(Node* declaration, Type* type, WideningKind wideningKind = WideningKind::Normal);
    // null and undefined
    Type* getOptionalType(Type* type, bool isProperty = false);
    Type* getNullableType(Type* type, std::uint32_t flags);
    Type* getGlobalNonNullableTypeInstantiation(Type* type);
    Type* getNonNullableType(Type* type);
    Type* getNonUndefinedType(Type* type);
    Type* removeMissingType(Type* type, bool isOptional);
    Type* removeMissingOrUndefinedType(Type* type);
    bool containsMissingType(Type* type);
    Type* addOptionalTypeMarker(Type* type);
    Type* removeOptionalTypeMarker(Type* type);
    Type* propagateOptionalTypeMarker(Type* type, Node* node, bool wasOptional);
    Type* getOptionalExpressionType(Type* exprType, Node* expression);
    Type* getDefinitelyFalsyPartOfType(Type* type);
    Type* removeDefinitelyFalsyTypes(Type* type);
    bool isZeroBigInt(Type* type);
    // comparing the parameters of signatures
    int getParameterCount(Signature* signature);
    int getMinArgumentCount(Signature* signature, unsigned flags = 0);  ///< 1: StrongArityForUntypedJS, 2: VoidIsNonOptional
    bool hasEffectiveRestParameter(Signature* signature);
    Type* getEffectiveRestType(Signature* signature);
    Type* getNonArrayRestType(Signature* signature);
    Type* getTypeAtPosition(Signature* signature, int pos);
    Type* tryGetTypeAtPosition(Signature* signature, int pos);
    Type* getRestTypeAtPosition(Signature* source, int pos, bool readonly = false);
    Atom getParameterNameAtPosition(Signature* signature, int pos, Type* overrideRestType = nullptr);
    Node* getNameableDeclarationAtPosition(Signature* signature, int pos);
    bool isAritySmaller(Signature* signature, Node* target);

    // ======================================================== printing.cpp ===
    std::string typeToString(Type* type, const Node* enclosingDeclaration = nullptr, std::uint32_t flags = TypeFormatFlags::AllowUniqueESSymbolType | TypeFormatFlags::UseAliasDefinedOutsideCurrentScope);
    /// For the few errors that TypeScript writes when all is checked: the text asks for the types of members and results, and
    /// that is a circle while one of them is being worked out.
    std::string typeToStringLater(Type* type);
    std::string symbolToString(Symbol* symbol, const Node* enclosingDeclaration = nullptr, std::uint32_t meaning = 0, std::uint32_t flags = SymbolFormatFlags::AllowAnyNodeKind);
    std::string signatureToString(Signature* signature, const Node* enclosingDeclaration = nullptr, std::uint32_t flags = 0, int kind = -1);
    std::string typePredicateToString(TypePredicate* predicate, const Node* enclosingDeclaration = nullptr);
    /// The two types of an error, with "import(...)" or a full name when the short ones are equal.
    std::pair<std::string, std::string> getTypeNamesForErrorDisplay(Type* left, Type* right);
    std::string getTypeNameForErrorDisplay(Type* type);
    std::string getNameOfSymbolAsWritten(Symbol* symbol);
    std::string getFullyQualifiedName(Symbol* symbol, const Node* containingLocation = nullptr);
    enum class SymbolAccessibility { Accessible, NotAccessible, CannotBeNamed, NotResolved };
    struct SymbolAccessibilityResult { SymbolAccessibility accessibility = SymbolAccessibility::Accessible; std::string errorSymbolName, errorModuleName; Node* errorNode = nullptr; PoolVector<Node*> aliasesToMakeVisible = {}; };
    SymbolAccessibilityResult isSymbolAccessible(Symbol* symbol, const Node* enclosingDeclaration, std::uint32_t meaning, bool shouldComputeAliasesToMakeVisible);
    bool isTypeSymbolAccessible(Symbol* typeSymbol, const Node* enclosingDeclaration);
    bool isValueSymbolAccessible(Symbol* symbol, const Node* enclosingDeclaration);
    bool isDeclarationVisible(const Node* node);
#include "script/internal/tsc/decl_declarations.inc"

    // =========================================================== calls.cpp ===
    Type* checkCallExpression(Node* node, std::uint32_t checkMode = 0);  ///< new X() too
    Type* checkTaggedTemplateExpression(Node* node);
    Type* checkImportCallExpression(Node* node);
    Type* checkDecorator(Node* node);                                    ///< checkDecorator reports; resolves its call
    Signature* getResolvedSignature(Node* node, SignatureVec* candidatesOutArray = nullptr, std::uint32_t checkMode = 0);
    Signature* resolveCall(Node* node, const SignatureVec& signatures, SignatureVec* candidatesOutArray, std::uint32_t checkMode, std::uint32_t callChainFlags, const Message* headMessage = nullptr);
    Signature* resolveUntypedCall(Node* node);
    Signature* resolveErrorCall(Node* node);
    PoolVector<Node*> getEffectiveCallArguments(Node* node);
    bool isUntypedFunctionCall(Type* funcType, Type* apparentFuncType, std::size_t numCallSignatures, std::size_t numConstructSignatures);
    bool hasCorrectArity(Node* node, const PoolVector<Node*>& args, Signature* signature, bool signatureHelpTrailingComma = false);
    Signature* getSingleCallSignature(Type* type);
    Signature* getSingleCallOrConstructSignature(Type* type);
    Signature* getSingleSignature(Type* type, SignatureKind kind, bool allowMembers);
    Type* getReturnTypeOfSingleNonGenericSignature(Type* funcType, SignatureKind kind);
    Signature* instantiateSignatureInContextOf(Signature* signature, Signature* contextualSignature, InferenceContext* inferenceContext = nullptr, const TypeComparer& compareTypes = nullptr);
    Type* instantiateTypeWithSingleGenericCallSignature(Node* node, Type* type, std::uint32_t checkMode);
    TypeVec* checkTypeArguments(Signature* signature, NodeList typeArgumentNodes, bool reportErrors, const Message* headMessage = nullptr);
    void invocationError(Node* errorTarget, Type* apparentType, SignatureKind kind, Diagnostic* relatedInformation = nullptr);
    bool isPromiseResolveArityError(Node* node);
    Type* checkExpressionWithTypeArguments(Node* node);
    Type* getInstantiatedTypePart(Type* type, Node* node);
    // functions
    Type* checkFunctionExpressionOrObjectLiteralMethod(Node* node, std::uint32_t checkMode = 0);
    void checkFunctionExpressionOrObjectLiteralMethodDeferred(Node* node);
    Type* getReturnTypeFromBody(Node* func, std::uint32_t checkMode = 0);
    TypeVec* checkAndAggregateReturnExpressionTypes(Node* func, std::uint32_t checkMode);
    void checkAndAggregateYieldOperandTypes(Node* func, std::uint32_t checkMode, TypeVec& yieldTypes, TypeVec& nextTypes);
    bool functionHasImplicitReturn(const Node* func);
    bool isExhaustiveSwitchStatement(Node* node);
    void checkAllCodePathsInNonVoidFunctionReturnOrThrow(Node* func, Type* returnType);
    Type* createGeneratorType(Type* yieldType, Type* returnType, Type* nextType, bool isAsyncGenerator);
    Type* unwrapReturnType(Type* returnType, unsigned functionFlags);
    TypePredicate* getTypePredicateFromBody(Node* func);
    void assignContextualParameterTypes(Signature* signature, Signature* context);
    void assignNonContextualParameterTypes(Signature* signature);
    void assignParameterType(Symbol* parameter, Type* contextualType = nullptr);
    void inferFromAnnotatedParametersAndReturn(Signature* signature, Signature* context, InferenceContext* inferenceContext);
    // contextual types
    Type* getContextualType(Node* node, std::uint32_t contextFlags = 0);
    Type* getApparentTypeOfContextualType(Node* node, std::uint32_t contextFlags = 0);
    Type* instantiateContextualType(Type* contextualType, Node* node, std::uint32_t contextFlags);
    Type* getContextualTypeForArgument(Node* callTarget, Node* arg);
    Type* getContextualTypeForArgumentAtIndex(Node* callTarget, int argIndex);
    Type* getContextualTypeForInitializerExpression(Node* node, std::uint32_t contextFlags);
    Type* getContextualReturnType(Node* functionDecl, std::uint32_t contextFlags = 0);
    Type* getContextualIterationType(IterationTypeKind kind, Node* functionDecl);
    Type* getContextualThisParameterType(Node* func);
    Type* getContextualTypeForElementExpression(Type* type, int index, int length = -1, int firstSpreadIndex = -1, int lastSpreadIndex = -1);
    Type* getTypeOfPropertyOfContextualType(Type* type, Atom name, Type* nameType = nullptr);
    Signature* getContextualSignature(Node* node);
    Signature* getContextualSignatureForFunctionLikeDeclaration(Node* node);
    Signature* getContextualCallSignature(Type* type, Node* node);
    Signature* getIntersectedSignatures(const SignatureVec& signatures);
    void pushContextualType(Node* node, Type* type, bool isCache);
    void pushCachedContextualType(Node* node);
    void popContextualType();
    void pushInferenceContext(Node* node, InferenceContext* inferenceContext);
    void popInferenceContext();
    InferenceContext* getInferenceContext(Node* node);
    bool isContextSensitive(Node* node);
    bool isContextSensitiveFunctionLikeDeclaration(Node* node);
    bool isContextSensitiveFunctionOrObjectLiteralMethod(Node* func);
    bool hasContextSensitiveParameters(const Node* node);
    bool isConstContext(Node* node);
    bool isConstTypeVariable(Type* type, int depth = 0);

    // ===================================================== expressions.cpp ===
    Type* checkExpression(Node* node, std::uint32_t checkMode = 0, bool forceTuple = false);
    Type* checkExpressionCached(Node* node, std::uint32_t checkMode = 0);
    Type* checkExpressionWithContextualType(Node* node, Type* contextualType, InferenceContext* inferenceContext, std::uint32_t checkMode);
    Type* checkExpressionForMutableDeclaration(Node* arg, std::uint32_t checkMode, bool forceTuple = false);
    Type* checkNonNullExpression(Node* node);
    Type* checkNonNullType(Type* type, Node* node);
    Type* checkNonNullNonVoidType(Type* type, Node* node);
    Type* checkDeclarationInitializer(Node* declaration, std::uint32_t checkMode, Type* contextualType = nullptr);
    Type* widenTypeInferredFromInitializer(Node* declaration, Type* type);
    Type* getWidenedLiteralTypeForInitializer(Node* declaration, Type* type);
    Type* getTypeOfExpression(Node* node);
    Type* getContextFreeTypeOfExpression(Node* node);
    Type* getRegularTypeOfExpression(Node* expr);
    Type* checkIdentifier(Node* node, std::uint32_t checkMode);
    void markAliasSymbolAsReferenced(Symbol* symbol);
    Type* checkThisExpression(Node* node);
    Type* tryGetThisTypeAt(Node* node, bool includeGlobalThis = true, Node* container = nullptr);
    Type* checkSuperExpression(Node* node);
    Type* checkArrayLiteral(Node* node, std::uint32_t checkMode, bool forceTuple = false);
    Type* createArrayLiteralType(Type* type);
    Type* checkObjectLiteral(Node* node, std::uint32_t checkMode = 0);
    Type* checkComputedPropertyName(Node* node);
    Type* checkPropertyAccessExpression(Node* node, std::uint32_t checkMode, bool writeOnly = false);
    Type* checkPropertyAccessExpressionOrQualifiedName(Node* node, Node* left, Type* leftType, Node* right, std::uint32_t checkMode, bool writeOnly = false);
    Type* checkElementAccessExpression(Node* node, Type* exprType, std::uint32_t checkMode);
    Type* checkIndexedAccess(Node* node, std::uint32_t checkMode);
    Type* checkIndexedAccessIndexType(Type* type, Node* accessNode);
    bool checkPropertyAccessibility(Node* node, bool isSuper, bool writing, Type* type, Symbol* prop, bool reportError = true);
    bool checkPropertyAccessibilityAtLocation(Node* location, bool isSuper, bool writing, Type* containingType, Symbol* prop, Node* errorNode = nullptr);
    bool isPropertyAccessible(Node* node, bool isSuper, bool isWrite, Type* containingType, Symbol* property);
    void markPropertyAsReferenced(Symbol* prop, Node* nodeForCheckWriteOnly, bool isSelfTypeAccess);
    bool isMethodAccessForCall(Node* node);
    bool isSelfTypeAccess(Node* name, Symbol* parent);
    void checkPropertyNotUsedBeforeDeclaration(Symbol* prop, Node* node, Node* right);
    void reportNonexistentProperty(Node* propNode, Type* containingType, bool isUncheckedJS);
    Symbol* getSuggestedSymbolForNonexistentProperty(Node* nameNode, Type* containingType);
    Symbol* getSuggestedSymbolForNonexistentPropertyName(std::string_view name, Type* containingType);
    std::string getSuggestedLibForNonExistentName(std::string_view name);
    std::string getSuggestedLibForNonExistentProperty(std::string_view missingProperty, Type* containingType);
    Symbol* lookupSymbolForPrivateIdentifierDeclaration(Atom propName, Node* location);
    Symbol* getPrivateIdentifierPropertyOfType(Type* leftType, Symbol* lexicallyScopedIdentifier);
    bool isAssignmentToReadonlyEntity(Node* expr, Symbol* symbol, AssignmentKind assignmentKind);
    bool checkReferenceExpression(Node* expr, const Message& invalidReferenceMessage, const Message& invalidOptionalChainMessage);
    Type* checkBinaryExpression(Node* node, std::uint32_t checkMode = 0);
    Type* checkBinaryLikeExpression(Node* left, Node* operatorToken, Node* right, std::uint32_t checkMode, Node* errorNode);
    Type* checkDestructuringAssignment(Node* node, Type* sourceType, std::uint32_t checkMode, bool rightIsThis = false);
    void checkNaNEquality(Node* errorNode, Kind op, Node* left, Node* right);
    Type* checkTruthinessExpression(Node* node, std::uint32_t checkMode = 0);
    Type* checkTruthinessOfType(Type* type, Node* node);
    Type* checkTemplateExpression(Node* node);
    Type* checkAwaitExpression(Node* node);
    Type* checkYieldExpression(Node* node);
    Type* checkAssertion(Node* node, std::uint32_t checkMode);
    void checkAssertionDeferred(Node* node);
    Type* checkSatisfiesExpressionWorker(Node* expression, Node* target, std::uint32_t checkMode);
    Type* checkMetaProperty(Node* node);
    Type* checkClassExpression(Node* node);
    void checkClassExpressionDeferred(Node* node);
    bool isLiteralOfContextualType(Type* candidateType, Type* contextualType);
    bool isTemplateLiteralContextualType(Type* type);
    void checkTestingKnownTruthyCallableOrAwaitableOrEnumMemberType(Node* condExpr, Type* condType, Node* body = nullptr);
    Type* getTypeOfDottedName(Node* node, Diagnostic* diagnostic);
    /// Constants: "evaluateEntityName" and "createEvaluator" of TypeScript, for enums and template literals.
    EvaluatorResult evaluate(Node* expr, Node* location = nullptr);
    // JSX (jsx.cpp)
    Type* checkJsxElement(Node* node, std::uint32_t checkMode);
    void checkJsxElementDeferred(Node* node);
    Type* checkJsxSelfClosingElement(Node* node, std::uint32_t checkMode);
    void checkJsxSelfClosingElementDeferred(Node* node);
    Type* checkJsxFragment(Node* node);
    Type* checkJsxAttributes(Node* node, std::uint32_t checkMode = 0);
    Type* checkJsxExpression(Node* node, std::uint32_t checkMode = 0);
    void checkJsxOpeningLikeElementOrOpeningFragment(Node* node);
    TypeVec* checkJsxChildren(Node* node, std::uint32_t checkMode = 0);
    Type* createJsxAttributesTypeFromAttributesProperty(Node* openingLikeElement, std::uint32_t checkMode);
    Type* getJsxType(Atom name, const Node* location);
    Atom getJsxNamespace(const Node* location);
    Symbol* getJsxNamespaceAt(const Node* location);
    Atom getJsxElementChildrenPropertyName(Symbol* jsxNamespace);
    SignatureVec getUninstantiatedJsxSignaturesOfType(Type* elementType, Node* caller);
    Type* getIntrinsicAttributesTypeFromJsxOpeningLikeElement(Node* node);
    Type* getIntrinsicAttributesTypeFromStringLiteralType(Type* type, Node* location);
    Symbol* getIntrinsicTagSymbol(Node* node);
    Type* getJsxPropsTypeFromCallSignature(Signature* sig, Node* context);
    Type* getEffectiveFirstArgForJsxSignature(Signature* signature, Node* node);
    Type* getJsxElementTypeTypeAt(Node* location);
    Type* getJsxStatelessElementTypeAt(const Node* location);
    Type* getJsxElementClassTypeAt(const Node* location);
    Type* getJsxElementTypeAt(const Node* location);
    Type* createSignatureTypeForJsxIntrinsic(Node* node, Type* result);
    Signature* createSignatureForJSXIntrinsic(Node* node, Type* result);
    Signature* resolveJsxOpeningLikeElement(Node* node, SignatureVec* candidatesOutArray, std::uint32_t checkMode);
    bool checkApplicableSignatureForJsxCallLikeElement(Node* node, Signature* signature, Relation& relation, std::uint32_t checkMode, bool reportErrors, FunctionRef<DiagnosticMessageChain*()> containingMessageChain, ErrorOutputContainer* errorOutput);
    bool checkTagNameDoesNotExpectTooManyArguments(Node* node, bool reportErrors, FunctionRef<DiagnosticMessageChain*()> containingMessageChain, ErrorOutputContainer* errorOutput);
    bool elaborateJsxComponents(Node* node, Type* source, Type* target, Relation& relation, FunctionRef<DiagnosticMessageChain*()> containingMessageChain, ErrorOutputContainer* errorOutput);
    TypeVec inferJsxTypeArguments(Node* node, Signature* signature, std::uint32_t checkMode, InferenceContext* context);
    Type* getContextualJsxElementAttributesType(Node* node, std::uint32_t contextFlags);
    Type* getContextualTypeForChildJsxExpression(Node* node, Node* child, std::uint32_t contextFlags);
    Type* getContextualTypeForJsxAttribute(Node* attribute, std::uint32_t contextFlags);
    Type* getContextualTypeForJsxExpression(Node* expr, std::uint32_t contextFlags);

    // ====================================================== statements.cpp ===
    void checkSourceFile(SourceFile* file);
    void checkSourceElement(Node* node);
    void checkNodeDeferred(Node* node);
    void checkDeferredNodes(SourceFile* file);
    void checkVariableLikeDeclaration(Node* node);
    void checkSignatureDeclaration(Node* node);
    void checkFunctionOrMethodDeclaration(Node* node);
    void checkClassLikeDeclaration(Node* node);
    void checkTypeParameters(NodeList typeParameterDeclarations);
    void checkDecorators(Node* node);
    void checkReturnExpression(Node* container, Type* returnType, Node* node, Node* expr, Type* exprType, bool inConditionalExpression = false);
    void checkUnusedIdentifiers(const PoolVector<Node*>& potentiallyUnusedIdentifiers);
    void computeEnumMemberValues(Node* node);
    EvaluatorResult getEnumMemberValue(Node* member);
    void registerForUnusedIdentifiersCheck(Node* node);
    bool checkTypeNameIsReserved(Node* name, const Message& message);
    void checkCollisionsForDeclarationName(Node* node, Node* name);
    void checkAliasSymbol(Node* node);
    bool isInAmbientContext(const Node* node) { return node && (node->flags & NodeFlags::Ambient); }
    // iteration
    Type* checkRightHandSideOfForOf(Node* statement);
    /// The mode bits: IterationUse.
    struct IterationUse { enum : std::uint32_t { AllowsSyncIterablesFlag = 1, AllowsAsyncIterablesFlag = 2, AllowsStringInputFlag = 4, ForOfFlag = 8, YieldStarFlag = 16, SpreadFlag = 32, DestructuringFlag = 64, PossiblyOutOfBounds = 128,
        Element = AllowsSyncIterablesFlag, Spread = AllowsSyncIterablesFlag | SpreadFlag, Destructuring = AllowsSyncIterablesFlag | DestructuringFlag, ForOf = AllowsSyncIterablesFlag | AllowsStringInputFlag | ForOfFlag,
        ForAwaitOf = AllowsSyncIterablesFlag | AllowsAsyncIterablesFlag | AllowsStringInputFlag | ForOfFlag, YieldStar = AllowsSyncIterablesFlag | YieldStarFlag,
        AsyncYieldStar = AllowsSyncIterablesFlag | AllowsAsyncIterablesFlag | YieldStarFlag, GeneratorReturnType = AllowsSyncIterablesFlag, AsyncGeneratorReturnType = AllowsAsyncIterablesFlag }; };
    Type* checkIteratedTypeOrElementType(std::uint32_t use, Type* inputType, Type* sentType, Node* errorNode);
    Type* getElementTypeOfArrayOrString(std::uint32_t use, Type* inputType, Node* errorNode);
    Type* getIteratedTypeOrElementType(std::uint32_t use, Type* inputType, Type* sentType, Node* errorNode, bool checkAssignability);
    IterationTypes* getIterationTypesOfIterable(Type* type, std::uint32_t use, Node* errorNode);
    IterationTypes* getIterationTypesOfIterator(Type* type, std::uint32_t use, Node* errorNode, ErrorOutputContainer* errorOutput = nullptr);
    Type* getIterationTypeOfIterable(std::uint32_t use, IterationTypeKind typeKind, Type* inputType, Node* errorNode);
    Type* getIterationTypeOfGeneratorFunctionReturnType(IterationTypeKind kind, Type* returnType, bool isAsyncGenerator);
    IterationTypes* getIterationTypesOfGeneratorFunctionReturnType(Type* type, bool isAsyncGenerator);
    // await
    Type* checkAwaitedType(Type* type, bool withAlias, Node* errorNode, const Message& message, const MessageArgs& args = {});
    Type* getAwaitedType(Type* type, Node* errorNode = nullptr, const Message* message = nullptr, const MessageArgs& args = {});
    Type* getAwaitedTypeNoAlias(Type* type, Node* errorNode = nullptr, const Message* message = nullptr, const MessageArgs& args = {});
    Type* getPromisedTypeOfPromise(Type* type, Node* errorNode = nullptr, Type** thisTypeForError = nullptr);
    Type* unwrapAwaitedType(Type* type);
    Type* createAwaitedTypeIfNeeded(Type* type);
    bool isAwaitedTypeInstantiation(Type* type);
    bool isAwaitedTypeNeeded(Type* type);
    bool isThenableType(Type* type);
    bool checkAwaitGrammar(Node* node);

    // ========================================================= grammar.cpp ===
    // Each reports and is true when the grammar is wrong, as in TypeScript.
    bool grammarErrorOnNode(const Node* node, const Message& message, const MessageArgs& args = {});
    bool grammarErrorOnFirstToken(const Node* node, const Message& message, const MessageArgs& args = {});
    bool grammarErrorAtPos(const Node* nodeForSourceFile, std::uint32_t start, std::uint32_t length, const Message& message, const MessageArgs& args = {});
    bool hasParseDiagnostics(SourceFile* file);
    bool checkGrammarModifiers(Node* node);
    bool checkGrammarForDisallowedTrailingComma(NodeList list, const Message& message = Diagnostics::Trailing_comma_not_allowed);
    bool checkGrammarTypeParameterList(NodeList typeParameters, SourceFile* file);
    bool checkGrammarParameterList(NodeList parameters);
    bool checkGrammarFunctionLikeDeclaration(Node* node);
    bool checkGrammarClassLikeDeclaration(Node* node);
    bool checkGrammarArrowFunction(Node* node, SourceFile* file);
    bool checkGrammarIndexSignature(Node* node);
    bool checkGrammarTypeArguments(Node* node, NodeList typeArguments);
    bool checkGrammarTaggedTemplateChain(Node* node);
    bool checkGrammarExpressionWithTypeArguments(Node* node);
    bool checkGrammarClassDeclarationHeritageClauses(Node* node);
    bool checkGrammarInterfaceDeclaration(Node* node);
    bool checkGrammarComputedPropertyName(Node* node);
    bool checkGrammarForGenerator(Node* node);
    bool checkGrammarForInvalidQuestionMark(Node* questionToken, const Message& message);
    bool checkGrammarForInvalidExclamationToken(Node* exclamationToken, const Message& message);
    bool checkGrammarObjectLiteralExpression(Node* node, bool inDestructuring);
    bool checkGrammarJsxElement(Node* node);
    bool checkGrammarJsxExpression(Node* node);
    bool checkGrammarForInOrForOfStatement(Node* forInOrOfStatement);
    bool checkGrammarAccessor(Node* accessor);
    bool checkGrammarTypeOperatorNode(Node* node);
    bool checkGrammarForInvalidDynamicName(Node* node, const Message& message);
    bool checkGrammarMethod(Node* node);
    bool checkGrammarBreakOrContinueStatement(Node* node);
    bool checkGrammarBindingElement(Node* node);
    bool checkGrammarVariableDeclaration(Node* node);
    bool checkGrammarVariableDeclarationList(Node* declarationList);
    bool checkGrammarForDisallowedBlockScopedVariableStatement(Node* node);
    bool checkGrammarMetaProperty(Node* node);
    bool checkGrammarConstructorTypeParameters(Node* node);
    bool checkGrammarConstructorTypeAnnotation(Node* node);
    bool checkGrammarProperty(Node* node);
    bool checkGrammarSourceFile(SourceFile* file);
    bool checkGrammarStatementInAmbientContext(Node* node);
    void checkGrammarNumericLiteral(Node* node);
    bool checkGrammarBigIntLiteral(Node* node);
    bool checkGrammarImportClause(Node* node);
    bool checkGrammarImportCallExpression(Node* node);
    bool checkGrammarRegularExpressionLiteral(Node* node);
    bool checkGrammarPrivateIdentifierExpression(Node* node);
    bool checkGrammarModuleElementContext(Node* node, const Message& message);
    bool checkGrammarNamedImportsOrExports(Node* namedBindings);

    // ============================================================ flow.cpp ===
    Type* getFlowTypeOfReference(Node* reference, Type* declaredType, Type* initialType = nullptr, Node* flowContainer = nullptr, FlowNode* flowNode = nullptr);
    bool isReachableFlowNode(FlowNode* flow);
    bool isPostSuperFlowNode(FlowNode* flow, bool noCacheCheck);
    bool isMatchingReference(Node* source, Node* target);
    bool containsMatchingReference(Node* source, Node* target);
    Atom getAccessedPropertyName(Node* access);
    bool isConstantReference(Node* node);
    bool isParameterOrMutableLocalVariable(Symbol* symbol);
    bool isSymbolAssigned(Symbol* symbol);
    bool isSymbolAssignedDefinitely(Symbol* symbol);
    bool isPastLastAssignment(Symbol* symbol, Node* location);
    Type* getAssignmentReducedType(UnionType* declaredType, Type* assignedType);
    Type* getInitialType(Node* node);
    Type* getInitialOrAssignedType(FlowNode* flow);
    std::uint32_t getTypeFacts(Type* type, std::uint32_t mask = TypeFacts::All);
    bool hasTypeFacts(Type* type, std::uint32_t mask) { return getTypeFacts(type, mask) != 0; }
    Type* getTypeWithFacts(Type* type, std::uint32_t include);
    Type* getAdjustedTypeWithFacts(Type* type, std::uint32_t facts);
    Type* getTypeWithDefault(Type* type, Node* defaultExpression);
    Type* getTypeOfDestructuredProperty(Type* type, Node* name);
    Type* getTypeOfDestructuredArrayElement(Type* type, int index);
    Type* includeUndefinedInIndexSignature(Type* type);
    Type* getTypeOfDestructuredSpreadExpression(Type* type);
    const TypeVec& getSwitchClauseTypes(Node* switchStatement);
    PoolVector<Atom>* getSwitchClauseTypeOfWitnesses(Node* switchStatement);
    Signature* getEffectsSignature(Node* callExpression);
    SymbolVec resolvingExplicitTypeOfSymbol;
    Type* getExplicitTypeOfSymbol(Symbol* symbol, Diagnostic* diagnostic = nullptr);
    Type* getExplicitTypeOfSymbolWorker(Symbol* symbol, Diagnostic* diagnostic);
    bool isEvolvingArrayOperationTarget(Node* node);
    Type* getEvolvingArrayType(Type* elementType);
    Type* getFinalArrayType(Type* evolvingArrayType);
    bool isFalseExpression(Node* expr);
    Type* getNarrowableTypeForReference(Type* type, Node* reference, std::uint32_t checkMode = 0);
    Type* getFlowTypeInConstructor(Symbol* symbol, Node* constructor);
    Type* getFlowTypeInStaticBlocks(Symbol* symbol, const PoolVector<Node*>& staticBlocks);
    Type* getFlowTypeOfProperty(Node* reference, Symbol* prop);
    Type* getFlowTypeOfAccessExpression(Node* node, Symbol* prop, Type* propType, Node* errorNode, std::uint32_t checkMode);
    Atom getKeyPropertyName(UnionType* unionType);
    Type* getConstituentTypeForKeyType(UnionType* unionType, Type* keyType);
    Type* getMatchingUnionConstituentForType(UnionType* unionType, Type* type);
    Type* getMatchingUnionConstituentForObjectLiteral(UnionType* unionType, Node* node);

private:
    Pages<NodeLinks> nodeLinks_;
    Pages<SymbolLinks> symbolLinks_;
};

}  // namespace tsc
}  // namespace internal
}  // namespace script
