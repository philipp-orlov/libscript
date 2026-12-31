// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// How a checker starts, its errors, and how it finds the symbol of a name. Aliases, modules and the global types are in
// symbols2.cpp.
#include <algorithm>
#include <array>
#include <unordered_set>

#include "script/internal/tsc/checker.hpp"

namespace script {
namespace internal {
namespace tsc {

namespace {

/// What the test of findAncestorOrQuit says: go on, this one, or none.
enum class Step { Up, Found, Quit };

template <class F>
Node* findAncestorOrQuit(const Node* node, F&& test)
{
    for (; node; node = node->parent) {
        const Step step = test(node);
        if (step == Step::Found)
            return const_cast<Node*>(node);
        if (step == Step::Quit)
            return nullptr;
    }
    return nullptr;
}

std::vector<std::string> texts(const MessageArgs& args)
{
    std::vector<std::string> list;
    list.reserve(args.size());
    for (const MessageArg& arg : args)
        list.push_back(arg.text);
    return list;
}

Node* firstDeclaration(const Symbol* symbol)
{
    return symbol->declarations.empty() ? nullptr : symbol->declarations.front();
}

/// A JavaScript file nobody asked to check.
bool isPlainJsFile(const SourceFile* file, Tri checkJs)
{
    return file && isSourceFileJS(file) && file->checkJsDirective == 0 && checkJs == Tri::Unset;
}

/// The class or interface of a heritage clause: the parser keeps the clauses in a node of their own.
Node* ownerOfHeritageClause(const Node* clause)
{
    Node* owner = clause->parent;
    return owner && owner->is(Kind::HeritageClause) ? owner->parent : owner;
}

/// The name in "export = a.b", or a part of it.
bool isExportAssignmentExpressionName(const Node* node)
{
    while (node && node->parent && (node->parent->is(Kind::PropertyAccessExpression) || node->parent->is(Kind::QualifiedName)))
        node = node->parent;
    return node && node->parent && node->parent->is(Kind::ExportAssignment) && node->parent->expression == node;
}

bool isPrimitiveTypeName(std::string_view name)
{
    return name == "any" || name == "string" || name == "number" || name == "boolean" || name == "never" || name == "unknown";
}

bool isES2015OrLaterConstructorName(std::string_view name)
{
    return name == "Promise" || name == "Symbol" || name == "Map" || name == "WeakMap" || name == "Set" || name == "WeakSet";
}

bool isTypeReferenceIdentifier(const Node* node)
{
    while (node->parent && node->parent->is(Kind::QualifiedName))
        node = node->parent;
    return node->parent && node->parent->is(Kind::TypeReference);
}

/// The same place, code and text: "compareDiagnosticsSkipRelatedInformation(a, b) === EqualTo".
bool isSameDiagnostic(const Diagnostic& a, const Diagnostic& b)
{
    return a.file == b.file && a.start == b.start && a.length == b.length && a.code == b.code && a.messageText == b.messageText;
}

/// The symbol inside the module of "export default class x {}" and the like.
Symbol* getLocalSymbolForExportDefault(const Symbol* symbol)
{
    if (symbol->declarations.empty() || !hasSyntacticModifier(symbol->declarations.front(), ModifierFlags::Default))
        return nullptr;
    for (const Node* declaration : symbol->declarations)
        if (declaration->ext && declaration->ext->localSymbol)
            return declaration->ext->localSymbol;
    return nullptr;
}

bool isTypeParameterSymbolDeclaredInContainer(const Symbol* symbol, const Node* container)
{
    for (const Node* declaration : symbol->declarations)
        if (declaration->is(Kind::TypeParameter) && declaration->parent == container)
            return true;
    return false;
}

/// True for a place that runs later than the text around it.
bool getIsDeferredContext(const Node* location, const Node* lastLocation)
{
    if (!location->is(Kind::ArrowFunction) && !location->is(Kind::FunctionExpression)) {
        // the initializer of an instance property runs in the constructor; a name is evaluated in the scope around it
        return location->is(Kind::TypeQuery) ||
               ((isFunctionLikeDeclaration(location) || (location->is(Kind::PropertyDeclaration) && !isStatic(location))) &&
                (!lastLocation || lastLocation != location->name));
    }
    if (lastLocation && lastLocation == location->name)
        return false;
    // generators and async functions are not part of the flow around them, even when they are called at once
    if (location->expression || hasSyntacticModifier(location, ModifierFlags::Async))
        return true;
    return !getImmediatelyInvokedFunctionExpression(location);
}

bool isSelfReferenceLocation(const Node* node, const Node* lastLocation)
{
    switch (node->kind) {
    case Kind::Parameter:
        return lastLocation && lastLocation == node->name;
    case Kind::FunctionDeclaration:
    case Kind::ClassDeclaration:
    case Kind::InterfaceDeclaration:
    case Kind::EnumDeclaration:
    case Kind::TypeAliasDeclaration:
    case Kind::ModuleDeclaration:
        return true;
    default:
        return false;
    }
}

/// The names getCannotFindNameDiagnosticForName has a hint for.
enum class NameHint { None, Dom, JQuery, TestRunner, Node, Bun, Library, Await };

NameHint hintForName(Atom name)
{
    static const std::unordered_map<std::string_view, NameHint> hints = [] {
        std::unordered_map<std::string_view, NameHint> map;
        const auto add = [&map](NameHint hint, std::initializer_list<const char*> names) {
            for (const char* text : names)
                map.emplace(text, hint);
        };
        add(NameHint::Dom, {"document", "console"});
        add(NameHint::JQuery, {"$"});
        add(NameHint::TestRunner, {"beforeEach", "describe", "suite", "it", "test"});
        add(NameHint::Node, {"process", "require", "Buffer", "module", "NodeJS"});
        add(NameHint::Bun, {"Bun"});
        add(NameHint::Library,
            {"Map", "Set", "Promise", "Symbol", "WeakMap", "WeakSet", "Iterator", "AsyncIterator", "SharedArrayBuffer", "Atomics",
             "AsyncIterable", "AsyncIterableIterator", "AsyncGenerator", "AsyncGeneratorFunction", "BigInt", "Reflect",
             "BigInt64Array", "BigUint64Array"});
        add(NameHint::Await, {"await"});
        return map;
    }();
    const auto it = hints.find(str(name));
    return it == hints.end() ? NameHint::None : it->second;
}

}  // namespace

// ------------------------------------------------------------------ start ---

Checker::Checker(const Program& p) : program(p), options(p.options)
{
    languageVersion = getEmitScriptTarget(options);
    moduleKind = getEmitModuleKind(options);
    legacyDecorators = isTrue(options.experimentalDecorators);
    emitStandardClassFields = getEmitStandardClassFields(options);
    allowSyntheticDefaultImports = getAllowSyntheticDefaultImports(options);
    strictNullChecks = getStrictOptionValue(options, &CompilerOptions::strictNullChecks);
    strictFunctionTypes = getStrictOptionValue(options, &CompilerOptions::strictFunctionTypes);
    strictBindCallApply = getStrictOptionValue(options, &CompilerOptions::strictBindCallApply);
    strictPropertyInitialization = getStrictOptionValue(options, &CompilerOptions::strictPropertyInitialization);
    strictBuiltinIteratorReturn = getStrictOptionValue(options, &CompilerOptions::strictBuiltinIteratorReturn);
    noImplicitAny = getStrictOptionValue(options, &CompilerOptions::noImplicitAny);
    noImplicitThis = getStrictOptionValue(options, &CompilerOptions::noImplicitThis);
    useUnknownInCatchVariables = getStrictOptionValue(options, &CompilerOptions::useUnknownInCatchVariables);
    exactOptionalPropertyTypes = isTrue(options.exactOptionalPropertyTypes);
    noUncheckedSideEffectImports = options.noUncheckedSideEffectImports != Tri::False;  // on when it is not given
    noUncheckedIndexedAccess = isTrue(options.noUncheckedIndexedAccess);
    isolatedModulesLikeFlagName = getIsolatedModules(options);

    // the checker's own symbols and nodes come after those of the files; 0 is no number for a node
    symbolCount = std::max<std::uint32_t>(program.symbolCount, 1);
    nextSyntheticId_ = std::max<std::uint32_t>(program.nodeCount, 1);

    // null says that it is too early for them
    globalObjectType = globalFunctionType = globalCallableFunctionType = globalNewableFunctionType = globalArrayType = globalReadonlyArrayType =
        globalStringType = globalNumberType = globalBooleanType = globalRegExpType = globalThisType = anyArrayType = autoArrayType =
            anyReadonlyArrayType = nullptr;

    initializeTypes();
    initializeTypeChecker();
}

Checker::~Checker() = default;

const char* Checker::getIsolatedModulesLikeFlagName() const
{
    return isTrue(options.verbatimModuleSyntax) ? "verbatimModuleSyntax" : "isolatedModules";
}

/// The types, signatures and symbols that need no library.
void Checker::initializeTypes()
{
    emptySymbols = createSymbolTable();
    globals = createSymbolTable();
    undefinedSymbol = createSymbol(SymbolFlags::Property, intern("undefined"));
    globalThisSymbol = createSymbol(SymbolFlags::Module, intern("globalThis"), CheckFlags::Readonly);
    globalThisSymbol->exports = globals;
    globals->set(globalThisSymbol->escapedName, globalThisSymbol);
    argumentsSymbol = createSymbol(SymbolFlags::Property, intern("arguments"));
    requireSymbol = createSymbol(SymbolFlags::Property, intern("require"));
    unknownSymbol = createSymbol(SymbolFlags::Property, intern("unknown"));
    resolvingSymbol = createSymbol(SymbolFlags::None, intern("__resolving__"));
    unresolvedSymbols = createSymbol(SymbolFlags::None, intern("__unresolved__"));
    unresolvedSymbols->exports = createSymbolTable();

    anyType = createIntrinsicType(TypeFlags::Any, "any");
    autoType = createIntrinsicType(TypeFlags::Any, "any", ObjectFlags::NonInferrableType, "auto");
    wildcardType = createIntrinsicType(TypeFlags::Any, "any", 0, "wildcard");
    blockedStringType = createIntrinsicType(TypeFlags::Any, "any", 0, "blocked string");
    errorType = createIntrinsicType(TypeFlags::Any, "error");
    unresolvedType = createIntrinsicType(TypeFlags::Any, "unresolved");
    nonInferrableAnyType = createIntrinsicType(TypeFlags::Any, "any", ObjectFlags::ContainsWideningType, "non-inferrable");
    intrinsicMarkerType = createIntrinsicType(TypeFlags::Any, "intrinsic");
    unknownType = createIntrinsicType(TypeFlags::Unknown, "unknown");
    undefinedType = createIntrinsicType(TypeFlags::Undefined, "undefined");
    undefinedWideningType =
        strictNullChecks ? undefinedType : createIntrinsicType(TypeFlags::Undefined, "undefined", ObjectFlags::ContainsWideningType, "widening");
    missingType = createIntrinsicType(TypeFlags::Undefined, "undefined", 0, "missing");
    undefinedOrMissingType = exactOptionalPropertyTypes ? missingType : undefinedType;
    optionalType = createIntrinsicType(TypeFlags::Undefined, "undefined", 0, "optional");
    nullType = createIntrinsicType(TypeFlags::Null, "null");
    nullWideningType = strictNullChecks ? nullType : createIntrinsicType(TypeFlags::Null, "null", ObjectFlags::ContainsWideningType, "widening");
    stringType = createIntrinsicType(TypeFlags::String, "string");
    numberType = createIntrinsicType(TypeFlags::Number, "number");
    bigintType = createIntrinsicType(TypeFlags::BigInt, "bigint");

    // "true" and "false" are literal types: a fresh one, which widens to boolean, and a regular one
    const auto makeBoolean = [this](bool value) {
        LiteralType* type = arena.make<LiteralType>();
        createTypeWithId(type, TypeFlags::BooleanLiteral);
        type->booleanValue = value;
        return type;
    };
    const auto pair = [](LiteralType* fresh, LiteralType* regular) {
        fresh->regularType = regular->regularType = regular;
        fresh->freshType = regular->freshType = fresh;
    };
    LiteralType* freshFalse = makeBoolean(false);
    LiteralType* regularFalse = makeBoolean(false);
    LiteralType* freshTrue = makeBoolean(true);
    LiteralType* regularTrue = makeBoolean(true);
    pair(freshFalse, regularFalse);
    pair(freshTrue, regularTrue);
    falseType = freshFalse;
    regularFalseType = regularFalse;
    trueType = freshTrue;
    regularTrueType = regularTrue;
    booleanType = getUnionType({regularFalseType, regularTrueType});

    esSymbolType = createIntrinsicType(TypeFlags::ESSymbol, "symbol");
    voidType = createIntrinsicType(TypeFlags::Void, "void");
    neverType = createIntrinsicType(TypeFlags::Never, "never");
    silentNeverType = createIntrinsicType(TypeFlags::Never, "never", ObjectFlags::NonInferrableType, "silent");
    implicitNeverType = createIntrinsicType(TypeFlags::Never, "never", 0, "implicit");
    unreachableNeverType = createIntrinsicType(TypeFlags::Never, "never", 0, "unreachable");
    nonPrimitiveType = createIntrinsicType(TypeFlags::NonPrimitive, "object");
    stringOrNumberType = getUnionType({stringType, numberType});
    stringNumberSymbolType = getUnionType({stringType, numberType, esSymbolType});
    numberOrBigIntType = getUnionType({numberType, bigintType});
    templateConstraintType = getUnionType({stringType, numberType, booleanType, bigintType, nullType, undefinedType});
    numericStringType = getTemplateLiteralType({intern(""), intern("")}, {numberType});
    uniqueLiteralType = createIntrinsicType(TypeFlags::Never, "never", 0, "unique literal");

    const auto newEmptyObject = [this](std::uint32_t objectFlags = 0) {
        Type* type = createAnonymousType(nullptr, emptySymbols, {}, {}, {});
        type->objectFlags |= objectFlags;
        return type;
    };
    emptyObjectType = newEmptyObject();
    emptyJsxObjectType = newEmptyObject(ObjectFlags::JsxAttributes);
    emptyFreshJsxObjectType = newEmptyObject(ObjectFlags::JsxAttributes | ObjectFlags::FreshLiteral | ObjectFlags::ObjectLiteral |
                                             ObjectFlags::ContainsObjectOrArrayLiteral);
    emptyTypeLiteralSymbol = createSymbol(SymbolFlags::TypeLiteral, InternalSymbolName::Type);
    emptyTypeLiteralSymbol->members = createSymbolTable();
    emptyTypeLiteralType = createAnonymousType(emptyTypeLiteralSymbol, emptySymbols, {}, {}, {});
    unboundTypeParameter = createSymbol(SymbolFlags::TypeParameter, InternalSymbolName::Type);
    unknownEmptyObjectType = newEmptyObject();
    unknownUnionType = strictNullChecks ? getUnionType({undefinedType, nullType, unknownEmptyObjectType}) : unknownType;
    emptyGenericType = newEmptyObject();
    static_cast<ObjectType*>(emptyGenericType)->instantiations = arena.make<IdMap<Type*>>();
    // The type of a function that nothing is known about yet: nothing is inferred from it.
    anyFunctionType = newEmptyObject(ObjectFlags::NonInferrableType);
    noConstraintType = newEmptyObject();
    circularConstraintType = newEmptyObject();
    resolvingDefaultType = newEmptyObject();

    TypeParameter* markerSuper = createTypeParameter();
    TypeParameter* markerSub = createTypeParameter();
    markerSub->constraint = markerSuper;
    TypeParameter* markerSuperForCheck = createTypeParameter();
    TypeParameter* markerSubForCheck = createTypeParameter();
    markerSubForCheck->constraint = markerSuperForCheck;
    markerSuperType = markerSuper;
    markerSubType = markerSub;
    markerOtherType = createTypeParameter();
    markerSuperTypeForCheck = markerSuperForCheck;
    markerSubTypeForCheck = markerSubForCheck;

    noTypePredicate = createTypePredicate(TypePredicateKind::Identifier, intern("<<unresolved>>"), 0, anyType);
    anySignature = createSignature(nullptr, nullptr, nullptr, {}, anyType, nullptr, 0, SignatureFlags::None);
    unknownSignature = createSignature(nullptr, nullptr, nullptr, {}, errorType, nullptr, 0, SignatureFlags::None);
    resolvingSignature = createSignature(nullptr, nullptr, nullptr, {}, anyType, nullptr, 0, SignatureFlags::None);
    silentNeverSignature = createSignature(nullptr, nullptr, nullptr, {}, silentNeverType, nullptr, 0, SignatureFlags::None);
    enumNumberIndexInfo = createIndexInfo(numberType, stringType, true);
    anyBaseTypeIndexInfo = createIndexInfo(stringType, anyType, false);

    restrictiveMapper = makeFunctionTypeMapper([this](Type* t) -> Type* {
        if (!(t->flags & TypeFlags::TypeParameter))
            return t;
        return getRestrictiveTypeParameter(t);
    });
    permissiveMapper = makeFunctionTypeMapper([this](Type* t) { return t->flags & TypeFlags::TypeParameter ? wildcardType : t; });
    uniqueLiteralMapper = makeFunctionTypeMapper([this](Type* t) { return t->flags & TypeFlags::TypeParameter ? uniqueLiteralType : t; });
    // while variances are computed: a marker type that passes here makes the result unreliable or unmeasurable
    reportUnreliableMapper = makeFunctionTypeMapper([this](Type* t) { return reportUnreliableMarkers(t); });
    reportUnmeasurableMapper = makeFunctionTypeMapper([this](Type* t) { return reportUnmeasurableMarkers(t); });
}

/// Puts the declarations of all files together, then finds the types every program needs.
void Checker::initializeTypeChecker()
{
    PoolVector<Node*> augmentations;
    SymbolVec ambientModules;
    std::size_t names = 16;
    for (const std::unique_ptr<SourceFile>& file : program.files)
        if (file->node->locals && !isExternalOrCommonJsModule(file.get()))
            names += file->node->locals->size();
    globals->reserve(names);
    const auto mergeGlobalSymbol = [this](Symbol* symbol) {
        Symbol* const target = globals->get(symbol->escapedName);
        globals->set(symbol->escapedName, target ? mergeSymbol(target, symbol) : getMergedSymbol(symbol));
    };
    for (const std::unique_ptr<SourceFile>& file : program.files) {
        const Node* node = file->node;
        if (!isExternalOrCommonJsModule(file.get()) && node->locals) {
            if (const Symbol* fileGlobalThis = node->locals->get(globalThisSymbol->escapedName))
                for (const Node* declaration : fileGlobalThis->declarations)
                    addDiagnostic(createDiagnosticForNode(declaration, Diagnostics::Declaration_name_conflicts_with_built_in_global_identifier_0, {"globalThis"}));
            // To merge "declare module 'x'" can need the type of a module, and so the global types.
            for (const auto& entry : *node->locals)
                if ((entry.second->flags & SymbolFlags::Module) && str(entry.first).substr(0, 1) == "\"")
                    ambientModules.push_back(entry.second);
                else
                    mergeGlobalSymbol(entry.second);
        }
        for (Symbol* symbol : file->patternAmbientModules) {
            const Node* declaration = firstDeclaration(symbol);
            const std::string_view name = str(declaration->name->text);
            const std::size_t star = name.find('*');
            if (star == std::string_view::npos || name.find('*', star + 1) != std::string_view::npos)
                continue;  // the binder has reported it
            PatternAmbientModule module;
            module.prefix = name.substr(0, star);
            module.suffix = name.substr(star + 1);
            module.symbol = symbol;
            if (declaration->type && !declaration->type->list.empty())
                module.attributes = declaration->type;
            patternAmbientModules_.push_back(std::move(module));
        }
        augmentations.insert(augmentations.end(), file->moduleAugmentations.begin(), file->moduleAugmentations.end());
        if (node->symbol && node->symbol->globalExports)
            for (const auto& entry : *node->symbol->globalExports)
                if (!globals->has(entry.first))  // the first "export as namespace" of a name wins
                    globals->set(entry.first, entry.second);
    }

    // Global augmentations come before the global types, which they change; those of modules after them, because they may
    // need the type of a module.
    for (Node* augmentation : augmentations)
        if (isGlobalScopeAugmentation(augmentation->parent))
            mergeModuleAugmentation(augmentation);

    addUndefinedToGlobalsOrErrorOnRedeclaration();

    getSymbolLinks(undefinedSymbol).type = undefinedWideningType;
    getSymbolLinks(argumentsSymbol).type = getGlobalType(intern("IArguments"), 0, true);
    getSymbolLinks(unknownSymbol).type = errorType;
    getSymbolLinks(globalThisSymbol).type = createObjectType(ObjectFlags::Anonymous, globalThisSymbol);

    globalArrayType = getGlobalType(intern("Array"), 1, true);
    globalObjectType = getGlobalType(intern("Object"), 0, true);
    globalFunctionType = getGlobalType(intern("Function"), 0, true);
    globalCallableFunctionType = strictBindCallApply ? getGlobalType(intern("CallableFunction"), 0, true) : globalFunctionType;
    globalNewableFunctionType = strictBindCallApply ? getGlobalType(intern("NewableFunction"), 0, true) : globalFunctionType;
    globalStringType = getGlobalType(intern("String"), 0, true);
    globalNumberType = getGlobalType(intern("Number"), 0, true);
    globalBooleanType = getGlobalType(intern("Boolean"), 0, true);
    globalRegExpType = getGlobalType(intern("RegExp"), 0, true);
    anyArrayType = createArrayType(anyType);
    autoArrayType = createArrayType(autoType);
    if (autoArrayType == emptyObjectType)  // a marker: a type of its own, even when there is no Array
        autoArrayType = createAnonymousType(nullptr, emptySymbols, {}, {}, {});
    globalReadonlyArrayType = getGlobalTypeOrUndefined("ReadonlyArray", 1);
    if (!globalReadonlyArrayType)
        globalReadonlyArrayType = globalArrayType;
    anyReadonlyArrayType = createTypeFromGenericGlobalType(globalReadonlyArrayType, {anyType});
    globalThisType = getGlobalTypeOrUndefined("ThisType", 1);
    for (Symbol* symbol : ambientModules)
        mergeGlobalSymbol(symbol);
    mergePatternAmbientModules();

    for (Node* augmentation : augmentations)
        if (!isGlobalScopeAugmentation(augmentation->parent))
            mergeModuleAugmentation(augmentation);
}

/// Those with the same name and the same attributes are one module. (Without attributes, their names have done that.)
void Checker::mergePatternAmbientModules()
{
    std::vector<PatternAmbientModule> modules;
    for (PatternAmbientModule& module : patternAmbientModules_) {
        const auto same = std::find_if(modules.begin(), modules.end(), [&](const PatternAmbientModule& other) {
            return module.attributes && other.attributes && module.prefix == other.prefix && module.suffix == other.suffix &&
                   isTypeIdenticalTo(getTypeFromTypeNode(module.attributes), getTypeFromTypeNode(other.attributes));
        });
        if (same == modules.end())
            modules.push_back(std::move(module));
        else
            same->symbol = mergeSymbol(same->symbol, module.symbol);
    }
    patternAmbientModules_ = std::move(modules);
}

void Checker::mergeModuleAugmentation(Node* moduleName)
{
    Node* moduleAugmentation = moduleName->parent;
    Symbol* symbol = moduleAugmentation->symbol;
    // one symbol for all augmentations of that module in the file: the first declaration does the work
    if (!symbol || firstDeclaration(symbol) != moduleAugmentation)
        return;

    if (isGlobalScopeAugmentation(moduleAugmentation)) {
        if (symbol->exports)
            mergeSymbolTable(globals, symbol->exports);
        return;
    }
    // the names in an ambient context are not validated
    const Message* moduleNotFoundError = moduleAugmentation->parent->flags & NodeFlags::Ambient
                                             ? nullptr
                                             : &Diagnostics::Invalid_module_name_in_augmentation_module_0_cannot_be_found;
    Symbol* mainModule = resolveExternalModule(moduleName, str(moduleName->text), moduleNotFoundError, moduleName, true);
    if (!mainModule)
        return;
    mainModule = resolveExternalModuleSymbol(mainModule);
    if (!(mainModule->flags & SymbolFlags::Namespace)) {
        error(moduleName, Diagnostics::Cannot_augment_module_0_because_it_resolves_to_a_non_module_entity, {moduleName->text});
        return;
    }
    // "a.foo" that augments the pattern "*.foo": the merged symbol is for "a.foo" only, "*.foo" stays as it is
    if (std::any_of(patternAmbientModules_.begin(), patternAmbientModules_.end(),
                    [&](const PatternAmbientModule& module) { return getMergedSymbol(module.symbol) == mainModule; })) {
        patternAmbientModuleAugmentations_[std::string(str(moduleName->text))] = mergeSymbol(symbol, mainModule, true);
        return;
    }
    if (mainModule->exports && mainModule->exports->has(InternalSymbolName::ExportStar) && symbol->exports && !symbol->exports->empty()) {
        // what the module exports with "export *" is merged where it was declared
        const SymbolTable* resolvedExports = getExportsOfModule(mainModule);
        for (const auto& entry : *symbol->exports) {
            Symbol* resolvedExport = resolvedExports->get(entry.first);
            if (resolvedExport && !mainModule->exports->has(entry.first))
                mergeSymbol(resolvedExport, entry.second);
        }
    }
    mergeSymbol(mainModule, symbol);
}

void Checker::addUndefinedToGlobalsOrErrorOnRedeclaration()
{
    const Symbol* target = globals->get(undefinedSymbol->escapedName);
    if (!target) {
        globals->set(undefinedSymbol->escapedName, undefinedSymbol);
        return;
    }
    for (const Node* declaration : target->declarations) {
        // checkTypeNameIsReserved has a better error for the declaration of a type
        const bool isTypeDeclaration = declaration->is(Kind::TypeParameter) || declaration->is(Kind::ClassDeclaration) ||
                                       declaration->is(Kind::InterfaceDeclaration) || declaration->is(Kind::TypeAliasDeclaration) ||
                                       declaration->is(Kind::EnumDeclaration);
        if (!isTypeDeclaration)
            addDiagnostic(createDiagnosticForNode(declaration, Diagnostics::Declaration_name_conflicts_with_built_in_global_identifier_0, {"undefined"}));
    }
}

void Checker::checkFile(SourceFile* file)
{
    ensurePendingDiagnosticWorkComplete();
    if (program.skipTypeChecking(file))
        return;
    const bool saveEager = eagerDiagnostics_;
    eagerDiagnostics_ = true;
    checkedFile_ = file;
    checkSourceFile(file);
    checkedFile_ = nullptr;
    eagerDiagnostics_ = saveEager;
}

std::vector<Diagnostic> Checker::getDiagnosticsWithoutCheck(SourceFile* file)
{
    std::vector<Diagnostic> result;
    const auto it = diagnosticsOfFile_.find(file);
    if (it == diagnosticsOfFile_.end())
        return result;
    const std::vector<Diagnostic*>& found = it->second;
    for (std::size_t i = 0; i < found.size(); ++i) {  // (To print a type may find more errors.)
        completePendingTypeTexts(*found[i]);
        result.push_back(*found[i]);
    }
    sortAndDeduplicateDiagnostics(result);
    return result;
}

std::vector<Diagnostic> Checker::getGlobalDiagnostics()
{
    ensurePendingDiagnosticWorkComplete();
    std::vector<Diagnostic> result;
    const std::vector<Diagnostic*>& found = diagnosticsOfFile_[nullptr];
    for (std::size_t i = 0; i < found.size(); ++i) {
        completePendingTypeTexts(*found[i]);
        result.push_back(*found[i]);
    }
    sortAndDeduplicateDiagnostics(result);
    return result;
}

// ------------------------------------------------------------------ links ---

std::uint32_t Checker::syntheticId(const Node* node)
{
    const auto added = syntheticIds_.emplace(node, nextSyntheticId_);
    if (added.second)
        ++nextSyntheticId_;
    return added.first->second;
}

Node* Checker::createSyntheticExpression(Node* parent, Type* type, bool isSpread, Node* tupleNameSource)
{
    Node* node = arena.make<Node>();
    node->kind = Kind::SyntheticExpression;
    node->flags = parent->flags & NodeFlags::ContextFlags;
    node->pos = parent->pos;
    node->end = parent->end;
    node->id = nextSyntheticId_++;
    node->parent = parent;
    NodeLinksExtra& links = getNodeLinks(node).writeExtra();
    links.type = type;
    links.isSpread = isSpread;
    links.tupleNameSource = tupleNameSource;
    return node;
}

// ------------------------------------------------------------------ errors ---

Diagnostic Checker::createError(const Node* location, const Message& message, const MessageArgs& args)
{
    if (location)
        return tsc::createDiagnosticForNode(location, message, texts(args));
    Diagnostic diagnostic;
    diagnostic.code = message.code;
    diagnostic.category = message.category;
    diagnostic.messageText = formatMessage(message, texts(args));
    return diagnostic;
}

Diagnostic Checker::createDiagnosticForNode(const Node* node, const Message& message, const MessageArgs& args)
{
    return createError(node, message, args);
}

Diagnostic* Checker::error(const Node* location, const Message& message, const MessageArgs& args)
{
    return addDiagnostic(createError(location, message, args));
}

Diagnostic* Checker::errorAt(SourceFile* file, std::uint32_t start, std::uint32_t length, const Message& message, const MessageArgs& args)
{
    return addDiagnostic(createFileDiagnostic(file, start, length, message, texts(args)));
}

Diagnostic* Checker::errorOrSuggestion(bool isError, const Node* location, const Message& message, const MessageArgs& args)
{
    if (isError)
        return error(location, message, args);
    suggestion_ = Diagnostic();
    return &suggestion_;
}

Diagnostic* Checker::errorAndMaybeSuggestAwait(const Node* location, bool maybeMissingAwait, const Message& message, const MessageArgs& args)
{
    Diagnostic* diagnostic = error(location, message, args);
    if (maybeMissingAwait)
        addRelatedInfo(diagnostic, createDiagnosticForNode(location, Diagnostics::Did_you_forget_to_use_await));
    return diagnostic;
}

Diagnostic* Checker::addDiagnostic(Diagnostic diagnostic)
{
    Diagnostic* added = arena.make<Diagnostic>(std::move(diagnostic));
    if (checkedFile_ && added->file != checkedFile_)
        foundSharedDiagnostics = true;
    diagnosticsOfFile_[added->file].push_back(added);
    return added;
}

void Checker::addRelatedInfo(Diagnostic* diagnostic, Diagnostic related)
{
    diagnostic->relatedInformation.push_back(std::move(related));
}

DiagnosticMessageChain* Checker::chainDiagnosticMessages(const DiagnosticMessageChain* details, const Message& message, const MessageArgs& args)
{
    DiagnosticMessageChain* chain = arena.make<DiagnosticMessageChain>();
    chain->messageText = formatMessage(message, texts(args));
    chain->code = message.code;
    chain->category = message.category;
    if (details)
        chain->next.push_back(*details);
    return chain;
}

Diagnostic Checker::createDiagnosticForNodeFromMessageChain(const Node* node, const DiagnosticMessageChain* chain, std::vector<Diagnostic> related)
{
    Diagnostic diagnostic;
    if (node) {
        diagnostic.file = getSourceFileOfNode(node);
        getErrorSpanForNode(diagnostic.file, node, diagnostic.start, diagnostic.length);
    }
    diagnostic.code = chain->code;
    diagnostic.category = chain->category;
    diagnostic.messageText = chain->messageText;
    diagnostic.next = chain->next;
    diagnostic.relatedInformation = std::move(related);
    return diagnostic;
}

Diagnostic* Checker::lookupOrIssueError(const Node* location, const Message& message, const MessageArgs& args)
{
    Diagnostic diagnostic = createError(location, message, args);
    const auto it = diagnosticsOfFile_.find(diagnostic.file);
    if (it != diagnosticsOfFile_.end())
        for (Diagnostic* existing : it->second)
            if (isSameDiagnostic(*existing, diagnostic))
                return existing;
    return addDiagnostic(std::move(diagnostic));
}

void Checker::addLazyDiagnostic(std::function<void()> check)
{
    if (eagerDiagnostics_)
        check();
    else
        deferredDiagnosticsCallbacks_.push_back(std::move(check));
}

void Checker::ensurePendingDiagnosticWorkComplete()
{
    while (!deferredDiagnosticsCallbacks_.empty()) {
        const std::vector<std::function<void()>> checks = std::move(deferredDiagnosticsCallbacks_);
        deferredDiagnosticsCallbacks_.clear();
        for (const std::function<void()>& check : checks)
            check();
    }
}

// ------------------------------------------------------------------ circularities ---

bool Checker::pushTypeResolution(const void* target, TypeSystemPropertyName property)
{
    const int start = findResolutionCycleStartIndex(target, property);
    if (start >= 0) {
        for (std::size_t i = std::size_t(start); i < resolutionResults_.size(); ++i)
            resolutionResults_[i] = false;
        return false;
    }
    resolutionTargets.push_back(target);
    resolutionResults_.push_back(true);
    resolutionPropertyNames_.push_back(property);
    return true;
}

int Checker::findResolutionCycleStartIndex(const void* target, TypeSystemPropertyName property)
{
    for (int i = int(resolutionTargets.size()) - 1; i >= resolutionStart; --i) {
        if (resolutionTargetHasProperty(resolutionTargets[std::size_t(i)], resolutionPropertyNames_[std::size_t(i)]))
            return -1;
        if (resolutionTargets[std::size_t(i)] == target && resolutionPropertyNames_[std::size_t(i)] == property)
            return i;
    }
    return -1;
}

bool Checker::resolutionTargetHasProperty(const void* target, TypeSystemPropertyName property)
{
    const auto type = [target] { return static_cast<const Type*>(target); };
    const auto links = [this, target]() -> const SymbolLinks& { return getSymbolLinks(static_cast<const Symbol*>(target)); };
    switch (property) {
    case TypeSystemPropertyName::Type:
        return links().type != nullptr;
    case TypeSystemPropertyName::DeclaredType:
        return links().extra().declaredType != nullptr;
    case TypeSystemPropertyName::WriteType:
        return links().property.read().writeType != nullptr;
    case TypeSystemPropertyName::ResolvedBaseConstructorType:
        return static_cast<const InterfaceType*>(type())->resolvedBaseConstructorType != nullptr;
    case TypeSystemPropertyName::ResolvedBaseTypes:
        return static_cast<const InterfaceType*>(type())->baseTypesResolved;
    case TypeSystemPropertyName::ResolvedTypeArguments:
        return static_cast<const TypeReference*>(type())->resolvedTypeArguments != nullptr;
    case TypeSystemPropertyName::ResolvedBaseConstraint:
        return type()->resolvedBaseConstraint != nullptr;
    case TypeSystemPropertyName::ResolvedReturnType:
        return static_cast<const Signature*>(target)->resolvedReturnType != nullptr;
    case TypeSystemPropertyName::ParameterInitializerContainsUndefined:
        return (getNodeLinks(static_cast<const Node*>(target)).flags & NodeCheckFlags::InitializerIsUndefinedComputed) != 0;
    default:  // the target of an alias (resolveAlias) is not there before its resolution ends
        return false;
    }
}

bool Checker::popTypeResolution()
{
    const bool result = resolutionResults_.back() != 0;
    resolutionTargets.pop_back();
    resolutionPropertyNames_.pop_back();
    resolutionResults_.pop_back();
    return result;
}

// ------------------------------------------------------------------ making and merging symbols ---

Symbol* Checker::createSymbol(std::uint32_t flags, Atom name, std::uint32_t checkFlags)
{
    Symbol* symbol = arena.make<Symbol>();
    symbol->flags = flags | SymbolFlags::Transient;
    symbol->checkFlags = checkFlags;
    symbol->id = symbolCount++;
    symbol->escapedName = name;
    return symbol;
}

Symbol* Checker::createParameter(Atom name, Type* type)
{
    Symbol* symbol = createSymbol(SymbolFlags::FunctionScopedVariable, name);
    getSymbolLinks(symbol).type = type;
    return symbol;
}

Symbol* Checker::createProperty(Atom name, Type* type)
{
    Symbol* symbol = createSymbol(SymbolFlags::Property, name);
    getSymbolLinks(symbol).type = type;
    return symbol;
}

void Checker::recordMergedSymbol(Symbol* target, Symbol* source)
{
    mergedSymbols_.slot(source->id) = target;
}

Symbol* Checker::getMergedSymbol(Symbol* symbol)
{
    Symbol* const merged = symbol ? mergedSymbols_.get(symbol->id) : nullptr;
    return merged ? merged : symbol;
}

Symbol* Checker::cloneSymbol(Symbol* symbol)
{
    Symbol* result = createSymbol(symbol->flags, symbol->escapedName);
    result->declarations = symbol->declarations;
    result->parent = symbol->parent;
    result->valueDeclaration = symbol->valueDeclaration;
    result->constEnumOnlyModule = symbol->constEnumOnlyModule;
    if (symbol->members)
        result->members = arena.make<SymbolTable>(*symbol->members);
    if (symbol->exports)
        result->exports = arena.make<SymbolTable>(*symbol->exports);
    recordMergedSymbol(result, symbol);
    return result;
}

/// Gives the merged symbol, or "target" (after an error) when the two may not be merged. A symbol of a file is never written:
/// its clone is.
Symbol* Checker::mergeSymbol(Symbol* target, Symbol* source, bool unidirectional)
{
    const auto mayMerge = [source](const Symbol* into) {
        return !(into->flags & getExcludedSymbolFlags(source->flags)) || ((source->flags | into->flags) & SymbolFlags::Assignment);
    };
    if (mayMerge(target)) {
        if (source == target)  // a namespace of "export =" that also exports at the top level
            return target;
        if (!(target->flags & SymbolFlags::Transient)) {
            Symbol* resolvedTarget = resolveSymbol(target);
            if (resolvedTarget == unknownSymbol)
                return source;
            if (!mayMerge(resolvedTarget)) {
                reportMergeSymbolError(target, source);
                return source;
            }
            target = cloneSymbol(resolvedTarget);
        }
        if ((source->flags & SymbolFlags::ValueModule) && (target->flags & SymbolFlags::ValueModule)) {
            // a namespace that has more than const enums makes the other one such a namespace too
            const auto constEnumOnly = [](const Symbol* s) { return s->constEnumOnlyModule || (s->flags & SymbolFlags::ConstEnumOnlyModule); };
            if (constEnumOnly(target) && !constEnumOnly(source)) {
                target->constEnumOnlyModule = false;
                target->flags &= ~std::uint32_t(SymbolFlags::ConstEnumOnlyModule);
            }
        }
        target->flags |= source->flags & ~std::uint32_t(SymbolFlags::ConstEnumOnlyModule);
        if (source->valueDeclaration)
            setValueDeclaration(target, source->valueDeclaration);
        target->declarations.insert(target->declarations.end(), source->declarations.begin(), source->declarations.end());
        if (source->members) {
            if (!target->members)
                target->members = createSymbolTable();
            mergeSymbolTable(target->members, source->members, unidirectional);
        }
        if (source->exports) {
            if (!target->exports)
                target->exports = createSymbolTable();
            mergeSymbolTable(target->exports, source->exports, unidirectional, target);
        }
        if (!unidirectional)
            recordMergedSymbol(target, source);
    } else if (target->flags & SymbolFlags::NamespaceModule) {
        // "var globalThis" has its own error already
        if (target != globalThisSymbol)
            error(firstDeclaration(source) ? getNameOfDeclaration(firstDeclaration(source)) : nullptr,
                  Diagnostics::Cannot_augment_module_0_with_value_exports_because_it_resolves_to_a_non_module_entity, {symbolToString(target)});
    } else {
        reportMergeSymbolError(target, source);
    }
    return target;
}

void Checker::reportMergeSymbolError(Symbol* target, Symbol* source)
{
    const std::uint32_t either = target->flags | source->flags;
    const Message& message = either & SymbolFlags::Enum ? Diagnostics::Enum_declarations_can_only_merge_with_namespace_or_other_enum_declarations
                             : either & SymbolFlags::BlockScopedVariable ? Diagnostics::Cannot_redeclare_block_scoped_variable_0
                                                                         : Diagnostics::Duplicate_identifier_0;
    const auto isPlainJs = [this](const Symbol* symbol) {
        const Node* declaration = firstDeclaration(symbol);
        return declaration && isPlainJsFile(getSourceFileOfNode(declaration), options.checkJs);
    };
    const std::string name = symbolToString(source);
    if (!isPlainJs(source))
        addDuplicateDeclarationErrorsForSymbols(source, message, name, target);
    if (!isPlainJs(target))
        addDuplicateDeclarationErrorsForSymbols(target, message, name, source);
}

void Checker::addDuplicateDeclarationErrorsForSymbols(Symbol* target, const Message& message, const std::string& symbolName, Symbol* source)
{
    for (Node* node : target->declarations)
        addDuplicateDeclarationError(node, message, symbolName, source->declarations);
}

void Checker::addDuplicateDeclarationError(Node* node, const Message& message, const std::string& symbolName, const PoolVector<Node*>& relatedNodes)
{
    const auto errorNodeOf = [](Node* declaration) {
        Node* name = getNameOfDeclaration(declaration);
        return name ? name : declaration;
    };
    const Node* errorNode = errorNodeOf(node);
    Diagnostic* diagnostic = lookupOrIssueError(errorNode, message, {symbolName});
    for (Node* relatedNode : relatedNodes) {
        const Node* adjustedNode = errorNodeOf(relatedNode);
        if (adjustedNode == errorNode)
            continue;
        if (diagnostic->relatedInformation.size() >= 5)
            break;
        Diagnostic leading = createDiagnosticForNode(adjustedNode, Diagnostics::_0_was_also_declared_here, {symbolName});
        Diagnostic followOn = createDiagnosticForNode(adjustedNode, Diagnostics::and_here);
        if (std::any_of(diagnostic->relatedInformation.begin(), diagnostic->relatedInformation.end(),
                        [&](const Diagnostic& r) { return isSameDiagnostic(r, followOn) || isSameDiagnostic(r, leading); }))
            continue;
        addRelatedInfo(diagnostic, diagnostic->relatedInformation.empty() ? std::move(leading) : std::move(followOn));
    }
}

void Checker::mergeSymbolTable(SymbolTable* target, const SymbolTable* source, bool unidirectional, Symbol* mergedParent)
{
    for (const auto& entry : *source) {
        Symbol* targetSymbol = target->get(entry.first);
        Symbol* merged = targetSymbol ? mergeSymbol(targetSymbol, entry.second, unidirectional) : getMergedSymbol(entry.second);
        // what came from the source alone keeps its parent
        if (mergedParent && targetSymbol && (merged->flags & SymbolFlags::Transient))
            merged->parent = mergedParent;
        target->set(entry.first, merged);
    }
}

Symbol* Checker::getSymbolOfDeclaration(const Node* declaration)
{
    return declaration && declaration->symbol ? getMergedSymbol(getLateBoundSymbol(declaration->symbol)) : nullptr;
}

Symbol* Checker::getSymbolOfNode(const Node* node)
{
    return getSymbolOfDeclaration(node);
}

Symbol* Checker::getParentOfSymbol(Symbol* symbol)
{
    return symbol->parent ? getMergedSymbol(getLateBoundSymbol(symbol->parent)) : nullptr;
}

Symbol* Checker::getSymbol(const SymbolTable* symbols, Atom name, std::uint32_t meaning)
{
    if (!meaning || !symbols)
        return nullptr;
    Symbol* symbol = getMergedSymbol(symbols->get(name));
    if (!symbol)
        return nullptr;
    if (symbol->flags & meaning)
        return symbol;
    // the flags are "All" when the alias leads nowhere: one error is enough
    if ((symbol->flags & SymbolFlags::Alias) && (getSymbolFlags(symbol) & meaning))
        return symbol;
    return nullptr;
}

Symbol* Checker::getExportSymbolOfValueSymbolIfExported(Symbol* symbol)
{
    return getMergedSymbol(symbol && (symbol->flags & SymbolFlags::ExportValue) && symbol->exportSymbol ? symbol->exportSymbol : symbol);
}

bool Checker::symbolIsValue(Symbol* symbol, bool includeTypeOnlyMembers)
{
    return (symbol->flags & SymbolFlags::Value) ||
           ((symbol->flags & SymbolFlags::Alias) && (getSymbolFlags(symbol, !includeTypeOnlyMembers) & SymbolFlags::Value));
}

Atom Checker::getSymbolNameForPrivateIdentifier(Symbol* containingClassSymbol, Atom description)
{
    // the name that the binder gives it: the file and the place of the class
    const Node* declaration = containingClassSymbol->valueDeclaration;
    std::string name("\xFE#");
    name.append(getSourceFileOfNode(declaration)->path).append(":").append(std::to_string(declaration->pos));
    return intern(name.append("@").append(str(description)));
}

// ------------------------------------------------------------------ looking names up ---

const Message& Checker::getCannotFindNameDiagnosticForName(const Node* node)
{
    // "types": ["*"] takes in every package of types there is, so there is nothing to add to the option
    const bool usesWildcardTypes = std::find(options.types.begin(), options.types.end(), "*") != options.types.end();
    switch (hintForName(node->text)) {
    case NameHint::Dom:
        return Diagnostics::Cannot_find_name_0_Do_you_need_to_change_your_target_library_Try_changing_the_lib_compiler_option_to_include_dom;
    case NameHint::JQuery:
        return usesWildcardTypes
                   ? Diagnostics::Cannot_find_name_0_Do_you_need_to_install_type_definitions_for_jQuery_Try_npm_i_save_dev_types_Slashjquery
                   : Diagnostics::Cannot_find_name_0_Do_you_need_to_install_type_definitions_for_jQuery_Try_npm_i_save_dev_types_Slashjquery_and_then_add_jquery_to_the_types_field_in_your_tsconfig;
    case NameHint::TestRunner:
        return usesWildcardTypes
                   ? Diagnostics::Cannot_find_name_0_Do_you_need_to_install_type_definitions_for_a_test_runner_Try_npm_i_save_dev_types_Slashjest_or_npm_i_save_dev_types_Slashmocha
                   : Diagnostics::Cannot_find_name_0_Do_you_need_to_install_type_definitions_for_a_test_runner_Try_npm_i_save_dev_types_Slashjest_or_npm_i_save_dev_types_Slashmocha_and_then_add_jest_or_mocha_to_the_types_field_in_your_tsconfig;
    case NameHint::Node:
        return usesWildcardTypes
                   ? Diagnostics::Cannot_find_name_0_Do_you_need_to_install_type_definitions_for_node_Try_npm_i_save_dev_types_Slashnode
                   : Diagnostics::Cannot_find_name_0_Do_you_need_to_install_type_definitions_for_node_Try_npm_i_save_dev_types_Slashnode_and_then_add_node_to_the_types_field_in_your_tsconfig;
    case NameHint::Bun:
        return usesWildcardTypes
                   ? Diagnostics::Cannot_find_name_0_Do_you_need_to_install_type_definitions_for_Bun_Try_npm_i_save_dev_types_Slashbun
                   : Diagnostics::Cannot_find_name_0_Do_you_need_to_install_type_definitions_for_Bun_Try_npm_i_save_dev_types_Slashbun_and_then_add_bun_to_the_types_field_in_your_tsconfig;
    case NameHint::Library:
        return Diagnostics::Cannot_find_name_0_Do_you_need_to_change_your_target_library_Try_changing_the_lib_compiler_option_to_1_or_later;
    case NameHint::Await:
        if (node->parent && node->parent->is(Kind::CallExpression))
            return Diagnostics::Cannot_find_name_0_Did_you_mean_to_write_this_in_an_async_function;
        break;
    case NameHint::None:
        break;
    }
    if (node->parent && node->parent->is(Kind::ShorthandPropertyAssignment))
        return Diagnostics::No_value_exists_in_scope_for_the_shorthand_property_0_Either_declare_one_or_provide_an_initializer;
    return Diagnostics::Cannot_find_name_0;
}

Symbol* Checker::getResolvedSymbol(Node* identifier)
{
    NodeLinks& links = getNodeLinks(identifier);
    if (!links.resolvedSymbol) {
        Symbol* symbol = nullptr;
        if (!nodeIsMissing(identifier))
            symbol = resolveName(identifier, identifier->text, SymbolFlags::Value | SymbolFlags::ExportValue,
                                 &getCannotFindNameDiagnosticForName(identifier), !isWriteOnlyAccess(identifier));
        links.resolvedSymbol = symbol ? symbol : unknownSymbol;
    }
    return links.resolvedSymbol;
}

Symbol* Checker::resolveName(const Node* location, Atom name, std::uint32_t meaning, const Message* nameNotFoundMessage, bool isUse, bool excludeGlobals)
{
    return resolveNameHelper(location, name, meaning, nameNotFoundMessage, isUse, excludeGlobals,
                             [this](const SymbolTable* symbols, Atom n, std::uint32_t m) { return getSymbol(symbols, n, m); });
}

/// As resolveName, but takes a name that is spelled much like the one that is asked for.
Symbol* Checker::resolveNameForSymbolSuggestion(const Node* location, Atom name, std::uint32_t meaning)
{
    return resolveNameHelper(location, name, meaning, nullptr, false, false, [this](const SymbolTable* symbols, Atom n, std::uint32_t m) {
        return getSuggestionForSymbolNameLookup(symbols, n, m);
    });
}

Symbol* Checker::getSuggestedSymbolForNonexistentSymbol(const Node* location, Atom name, std::uint32_t meaning)
{
    return resolveNameForSymbolSuggestion(location, name, meaning);
}

Symbol* Checker::getSuggestionForSymbolNameLookup(const SymbolTable* symbols, Atom name, std::uint32_t meaning)
{
    if (!symbols)
        return nullptr;
    // The name itself can be in a table although it was not in scope there: "typeof x" in the return type of the function
    // that declares x. The walk goes on, so the answer will be right in the end.
    if (Symbol* symbol = getSymbol(symbols, name, meaning))
        return symbol;
    SymbolVec candidates;
    candidates.reserve(symbols->size() + 6);
    if (symbols == globals) {
        static constexpr std::pair<const char*, const char*> kPrimitives[] = {{"string", "String"}, {"number", "Number"}, {"boolean", "Boolean"},
                                                                              {"object", "Object"}, {"bigint", "BigInt"}, {"symbol", "Symbol"}};
        for (const auto& primitive : kPrimitives)
            if (symbols->has(intern(primitive.second)))
                candidates.push_back(createSymbol(SymbolFlags::TypeAlias, intern(primitive.first)));
    }
    for (const auto& entry : *symbols)
        candidates.push_back(entry.second);
    return getSpellingSuggestionForName(str(name), candidates, meaning);
}

Symbol* Checker::getSpellingSuggestionForName(std::string_view name, const SymbolVec& symbols, std::uint32_t meaning)
{
    const int index = getSpellingSuggestion(name, symbols.size(), [&](std::size_t i) -> std::string_view {
        Symbol* candidate = symbols[i];
        const Node* declaration = isPrivateIdentifierSymbol(candidate) ? candidate->valueDeclaration : nullptr;
        const std::string_view candidateName = str(declaration && declaration->name ? declaration->name->text : candidate->escapedName);
        if (candidateName.empty() || candidateName.front() == '"' || candidateName.front() == '\xFE')
            return {};
        if (candidate->flags & meaning)
            return candidateName;
        if (candidate->flags & SymbolFlags::Alias) {
            const Symbol* alias = tryResolveAlias(candidate);
            if (alias && (alias->flags & meaning))
                return candidateName;
        }
        return {};
    });
    return index < 0 ? nullptr : symbols[std::size_t(index)];
}

void Checker::markSymbolReferenced(Symbol* symbol, std::uint32_t meaning)
{
    getSymbolLinks(symbol).referencedFlags |= meaning;
}

bool Checker::symbolReferenced(Symbol* symbol, std::uint32_t meaning)
{
    return (getSymbolLinks(symbol).referencedFlags & meaning) != 0;
}

/// Goes from "startLocation" up to the file, and then to the globals. "lookup" says what is found in one table.
Symbol* Checker::resolveNameHelper(const Node* startLocation, Atom name, std::uint32_t meaning, const Message* nameNotFoundMessage, bool isUse,
                                   bool excludeGlobals, SymbolLookup lookup)
{
    const Atom kConst = KnownName::Const, kArguments = KnownName::Arguments;

    Node* location = const_cast<Node*>(startLocation);
    Node* lastLocation = nullptr;
    const Node* lastSelfReferenceLocation = nullptr;
    Node* propertyWithInvalidInitializer = nullptr;
    Node* associatedDeclarationForContainingInitializerOrBindingName = nullptr;
    bool withinDeferredContext = false;
    Symbol* result = nullptr;
    bool found = false;

    while (location && !found) {
        if (name == kConst && isConstAssertion(location))
            return nullptr;  // "as const" names no type, and that is no error
        if ((location->is(Kind::ModuleDeclaration) || location->is(Kind::EnumDeclaration)) && lastLocation && location->name == lastLocation) {
            // the name of a namespace or enum is not looked up inside it
            lastLocation = location;
            location = location->parent;
        }

        // the attributes of a "declare module" are outside of it
        const bool isModuleAttributes = location->is(Kind::ModuleDeclaration) && location->type && lastLocation == location->type;
        // the locals of a script are among the globals
        if (location->locals && !isModuleAttributes && !isGlobalSourceFile(location)) {
            result = lookup(location->locals, name, meaning);
            if (result) {
                bool useResult = true;
                if (isFunctionLike(location) && lastLocation && lastLocation != location->body) {
                    // Type parameters are in scope in the whole declaration, local types in the body only.
                    if (meaning & result->flags & SymbolFlags::Type)
                        useResult = (result->flags & SymbolFlags::TypeParameter) &&
                                    ((lastLocation->flags & NodeFlags::Synthesized) || lastLocation == location->type ||
                                     lastLocation->is(Kind::Parameter) || lastLocation->is(Kind::JSDocParameterTag) ||
                                     lastLocation->is(Kind::JSDocReturnTag) || lastLocation->is(Kind::TypeParameter));
                    if (meaning & result->flags & (SymbolFlags::Variable | SymbolFlags::Function)) {
                        if (useOuterVariableScopeInParameter(result, location, lastLocation)) {
                            useResult = false;
                        } else if (result->flags & SymbolFlags::FunctionScopedVariable) {
                            // Parameters are visible in the body, the parameter list and the return type. A variable of the body
                            // that a parameter names is found here too: the checks of parameter initializers report it.
                            useResult = lastLocation->is(Kind::Parameter) || (lastLocation->flags & NodeFlags::Synthesized) ||
                                        (lastLocation == location->type && findAncestorKind(result->valueDeclaration, Kind::Parameter));
                        }
                    }
                } else if (location->is(Kind::ConditionalType)) {
                    // "infer T" is visible in the true branch only
                    useResult = lastLocation == location->initializer;
                }
                if (useResult)
                    break;
                result = nullptr;
            }
        }

        withinDeferredContext = withinDeferredContext || getIsDeferredContext(location, lastLocation);
        switch (location->kind) {
        case Kind::SourceFile:
            if (!isExternalOrCommonJsModule(getSourceFileOfNode(location)))
                break;
            [[fallthrough]];
        case Kind::ModuleDeclaration: {
            if (isModuleAttributes)
                break;
            const Symbol* moduleSymbol = getSymbolOfDeclaration(location);
            const SymbolTable* moduleExports = moduleSymbol && moduleSymbol->exports ? moduleSymbol->exports : emptySymbols;
            if (location->is(Kind::SourceFile) || ((location->flags & NodeFlags::Ambient) && !isGlobalScopeAugmentation(location))) {
                // the local name of "export default" is no export, and yet in scope
                if (Symbol* defaultExport = moduleExports->get(InternalSymbolName::Default)) {
                    const Symbol* localSymbol = getLocalSymbolForExportDefault(defaultExport);
                    if (localSymbol && (defaultExport->flags & meaning) && localSymbol->escapedName == name) {
                        result = defaultExport;
                        found = true;
                        break;
                    }
                }
                // "export { a } from 'x'" and "export * as a from 'x'" do not bring "a" into scope
                const Symbol* moduleExport = moduleExports->get(name);
                if (moduleExport && (moduleExport->flags & ~std::uint32_t(SymbolFlags::Transient)) == SymbolFlags::Alias &&
                    (getDeclarationOfKind(moduleExport, Kind::ExportSpecifier) || getDeclarationOfKind(moduleExport, Kind::NamespaceExport)))
                    break;
            }
            // other exports are visible, but not those of CommonJS, except for types
            if (name != InternalSymbolName::Default && (result = lookup(moduleExports, name, meaning & SymbolFlags::ModuleMember))) {
                if (location->is(Kind::SourceFile) && getSourceFileOfNode(location)->commonJsModuleIndicator &&
                    !(result->flags & SymbolFlags::Type))
                    result = nullptr;
                else
                    found = true;
            }
            break;
        }
        case Kind::EnumDeclaration: {
            Symbol* enumSymbol = getSymbolOfDeclaration(location);
            result = lookup(enumSymbol && enumSymbol->exports ? enumSymbol->exports : emptySymbols, name, meaning & SymbolFlags::EnumMember);
            if (result) {
                if (nameNotFoundMessage && getIsolatedModules(options) && !(location->flags & NodeFlags::Ambient) &&
                    getSourceFileOfNode(location) != getSourceFileOfNode(result->valueDeclaration))
                    error(startLocation, Diagnostics::Cannot_access_0_from_another_file_without_qualification_when_1_is_enabled_Use_2_instead,
                          {name, getIsolatedModulesLikeFlagName(), std::string(str(enumSymbol->escapedName)) + "." + std::string(str(name))});
                found = true;
            }
            break;
        }
        case Kind::PropertyDeclaration:
            // The initializer runs in the constructor when fields are written there, so it must not name what the constructor
            // declares.
            if (!isStatic(location)) {
                const Node* constructor = nullptr;
                for (const Node* member : location->parent->list)
                    if (member->is(Kind::Constructor) && nodeIsPresent(member->body)) {
                        constructor = member;
                        break;
                    }
                if (constructor && constructor->locals && lookup(constructor->locals, name, meaning & SymbolFlags::Value))
                    propertyWithInvalidInitializer = location;
            }
            break;
        case Kind::ClassDeclaration:
        case Kind::ClassExpression:
        case Kind::InterfaceDeclaration: {
            // Type parameters are never late bound, so the members as they are will do. (Late binding may be what is going on.)
            const Symbol* symbol = getSymbolOfDeclaration(location);
            result = lookup(symbol && symbol->members ? symbol->members : emptySymbols, name, meaning & SymbolFlags::Type);
            if (result) {
                if (!isTypeParameterSymbolDeclaredInContainer(result, location)) {
                    result = nullptr;
                    break;
                }
                if (lastLocation && isStatic(lastLocation)) {
                    if (nameNotFoundMessage)
                        error(startLocation, Diagnostics::Static_members_cannot_reference_class_type_parameters);
                    return nullptr;
                }
                found = true;
                break;
            }
            if (location->is(Kind::ClassExpression) && (meaning & SymbolFlags::Class) && location->name && location->name->text == name) {
                result = location->symbol;
                found = true;
            }
            break;
        }
        case Kind::ExpressionWithTypeArguments:
            // the base class expression is outside of the class's type parameters
            if (lastLocation == location->expression && location->parent->is(Kind::HeritageClause) && location->parent->op == Kind::ExtendsKeyword) {
                const Node* container = ownerOfHeritageClause(location->parent);
                const Symbol* symbol = isClassLike(container) ? getSymbolOfDeclaration(container) : nullptr;
                if (symbol && lookup(symbol->members, name, meaning & SymbolFlags::Type)) {
                    if (nameNotFoundMessage)
                        error(startLocation, Diagnostics::Base_class_expressions_cannot_reference_class_type_parameters);
                    return nullptr;
                }
            }
            break;
        case Kind::ComputedPropertyName: {
            const Node* grandparent = location->parent->parent;
            if (isClassLike(grandparent) || (grandparent && grandparent->is(Kind::InterfaceDeclaration))) {
                const Symbol* symbol = getSymbolOfDeclaration(grandparent);
                if (symbol && lookup(symbol->members, name, meaning & SymbolFlags::Type)) {
                    if (nameNotFoundMessage)
                        error(startLocation, Diagnostics::A_computed_property_name_cannot_reference_a_type_parameter_from_its_containing_type);
                    return nullptr;
                }
            }
            break;
        }
        case Kind::ArrowFunction:
            if (languageVersion >= ScriptTarget::ES2015)
                break;  // no "arguments" of its own
            [[fallthrough]];
        case Kind::MethodDeclaration:
        case Kind::Constructor:
        case Kind::GetAccessor:
        case Kind::SetAccessor:
        case Kind::FunctionDeclaration:
            if ((meaning & SymbolFlags::Variable) && name == kArguments) {
                result = argumentsSymbol;
                found = true;
            }
            break;
        case Kind::FunctionExpression:
            if ((meaning & SymbolFlags::Variable) && name == kArguments) {
                result = argumentsSymbol;
                found = true;
            } else if ((meaning & SymbolFlags::Function) && location->name && location->name->text == name) {
                result = location->symbol;
                found = true;
            }
            break;
        case Kind::Decorator:
            // A decorator is resolved at the class, not inside the method or the parameter it is written on.
            if (location->parent && location->parent->is(Kind::Parameter))
                location = location->parent;
            if (location->parent && (isClassElement(location->parent) || location->parent->is(Kind::ClassDeclaration)))
                location = location->parent;
            break;
        case Kind::Parameter:
        case Kind::BindingElement:
            if (lastLocation && (lastLocation == location->initializer || (lastLocation == location->name && isBindingPattern(lastLocation))) &&
                !associatedDeclarationForContainingInitializerOrBindingName &&
                (location->is(Kind::Parameter) || isPartOfParameterDeclaration(location)))
                associatedDeclarationForContainingInitializerOrBindingName = location;
            break;
        case Kind::InferType:
            if ((meaning & SymbolFlags::TypeParameter) && location->name && location->name->name && location->name->name->text == name) {
                result = location->name->symbol;
                found = true;
            }
            break;
        case Kind::ExportSpecifier: {
            // "export { a as b } from 'x'": "a" is no name of this file
            Node* exportDeclaration = location->parent->parent;
            if (lastLocation && lastLocation == location->expression && exportDeclaration->expression)
                location = exportDeclaration->parent;
            break;
        }
        default:
            break;
        }
        if (found)
            break;
        if (isSelfReferenceLocation(location, lastLocation))
            lastSelfReferenceLocation = location;
        lastLocation = location;
        location = location->parent;
    }

    // a declaration that is named only inside itself is not used
    if (isUse && result && (!lastSelfReferenceLocation || result != lastSelfReferenceLocation->symbol))
        markSymbolReferenced(result, meaning);

    if (!result) {
        if (!excludeGlobals)
            result = lookup(globals, name, meaning);
    }
    if (!result && startLocation && isInJSFile(startLocation) && startLocation->parent && isRequireCall(startLocation->parent, false))
        return requireSymbol;

    if (nameNotFoundMessage) {
        if (propertyWithInvalidInitializer && checkAndReportErrorForInvalidInitializer(startLocation, name, propertyWithInvalidInitializer, result))
            return nullptr;
        if (!result)
            onFailedToResolveSymbol(startLocation, name, meaning, *nameNotFoundMessage);
        else
            onSuccessfullyResolvedSymbol(startLocation, result, meaning, lastLocation, associatedDeclarationForContainingInitializerOrBindingName,
                                         withinDeferredContext);
    }
    return result;
}

/// True when a parameter's initializer names a variable of the body: from ES2015 on it sees the scope around the function,
/// unless the emitter has to move the initializer into the body.
bool Checker::useOuterVariableScopeInParameter(Symbol* result, Node* location, Node* lastLocation)
{
    const Node* body = location->body;
    const Node* declaration = result->valueDeclaration;
    if (!lastLocation->is(Kind::Parameter) || !body || !declaration || declaration->pos < body->pos || declaration->end > body->end ||
        languageVersion < ScriptTarget::ES2015)
        return false;
    NodeLinks& links = getNodeLinks(location);
    if (!links.extra().declarationRequiresScopeChange) {
        const bool requires_ = std::any_of(location->list.begin(), location->list.end(), [this](const Node* parameter) {
            return requiresScopeChange(parameter->name, languageVersion) || requiresScopeChange(parameter->initializer, languageVersion);
        });
        links.writeExtra().declarationRequiresScopeChange = requires_ ? trueType : falseType;
    }
    return links.extra().declarationRequiresScopeChange == falseType;
}

bool Checker::requiresScopeChange(const Node* node, ScriptTarget target)
{
    if (!node)
        return false;
    switch (node->kind) {
    case Kind::ArrowFunction:
    case Kind::FunctionExpression:
    case Kind::FunctionDeclaration:
    case Kind::Constructor:
        return false;
    case Kind::MethodDeclaration:
    case Kind::GetAccessor:
    case Kind::SetAccessor:
    case Kind::PropertyAssignment:
        return requiresScopeChange(node->name, target);
    case Kind::PropertyDeclaration:
        if (hasStaticModifier(node))
            return !emitStandardClassFields;
        return requiresScopeChange(node->name, target);
    default:
        if (isNullishCoalesce(node) || isOptionalChain(node))
            return target < ScriptTarget::ES2020;
        if (node->is(Kind::BindingElement) && node->token && node->parent->is(Kind::ObjectBindingPattern))
            return target < ScriptTarget::ES2017;
        if (isTypeNode(node))
            return false;
        return forEachChild(node, [this, target](Node* child) { return requiresScopeChange(child, target); });
    }
}

void Checker::onFailedToResolveSymbol(const Node* errorLocation, Atom name, std::uint32_t meaning, const Message& nameNotFoundMessage)
{
    addLazyDiagnostic([this, errorLocation, name, meaning, message = &nameNotFoundMessage] {
        if (errorLocation &&
            (checkAndReportErrorForMissingPrefix(errorLocation, name) || checkAndReportErrorForExtendingInterface(errorLocation) ||
             checkAndReportErrorForUsingTypeAsNamespace(errorLocation, name, meaning) ||
             checkAndReportErrorForExportingPrimitiveType(errorLocation, name) ||
             checkAndReportErrorForUsingNamespaceAsTypeOrValue(errorLocation, name, meaning) ||
             checkAndReportErrorForUsingTypeAsValue(errorLocation, name, meaning) ||
             checkAndReportErrorForUsingValueAsType(errorLocation, name, meaning)))
            return;
        // first a library that has it, then a name that looks like it
        const std::string suggestedLib = getSuggestedLibForNonExistentName(str(name));
        if (!suggestedLib.empty()) {
            error(errorLocation, *message, {name, suggestedLib});
            return;
        }
        Symbol* suggestion = getSuggestedSymbolForNonexistentSymbol(errorLocation, name, meaning);
        if (suggestion && suggestion->valueDeclaration && isAmbientModule(suggestion->valueDeclaration) &&
            isGlobalScopeAugmentation(suggestion->valueDeclaration))
            suggestion = nullptr;
        if (!suggestion) {
            error(errorLocation, *message, {name});
            return;
        }
        const std::string suggestionName = symbolToString(suggestion);
        const Message& didYouMean =
            meaning == SymbolFlags::Namespace ? Diagnostics::Cannot_find_namespace_0_Did_you_mean_1 : Diagnostics::Cannot_find_name_0_Did_you_mean_1;
        Diagnostic* diagnostic = error(errorLocation, didYouMean, {name, suggestionName});
        if (suggestion->valueDeclaration)
            addRelatedInfo(diagnostic, createDiagnosticForNode(suggestion->valueDeclaration, Diagnostics::_0_is_declared_here, {suggestionName}));
    });
}

void Checker::onSuccessfullyResolvedSymbol(const Node* errorLocation, Symbol* result, std::uint32_t meaning, Node* lastLocation,
                                           Node* associatedDeclaration, bool withinDeferredContext)
{
    const bool asValue = (meaning & SymbolFlags::Value) == SymbolFlags::Value;
    const SourceFile* lastFile = lastLocation && lastLocation->is(Kind::SourceFile) ? getSourceFileOfNode(lastLocation) : nullptr;
    const bool isInExternalModule = lastFile && isExternalOrCommonJsModule(lastFile);

    const auto check = [=] {
        const Atom name = result->escapedName;
        if (errorLocation &&
            ((meaning & SymbolFlags::BlockScopedVariable) || ((meaning & (SymbolFlags::Class | SymbolFlags::Enum)) && asValue))) {
            Symbol* exportOrLocalSymbol = getExportSymbolOfValueSymbolIfExported(result);
            if (exportOrLocalSymbol->flags & (SymbolFlags::BlockScopedVariable | SymbolFlags::Class | SymbolFlags::Enum))
                checkResolvedBlockScopedVariable(exportOrLocalSymbol, errorLocation);
        }

        // "export as namespace X" makes no value for modules
        if (isInExternalModule && asValue && errorLocation) {
            const Symbol* merged = getMergedSymbol(result);
            const bool isUmdGlobal =
                !merged->declarations.empty() && std::all_of(merged->declarations.begin(), merged->declarations.end(), [](const Node* d) {
                    return d->is(Kind::NamespaceExportDeclaration) || (d->is(Kind::SourceFile) && d->symbol && d->symbol->globalExports);
                });
            if (isUmdGlobal)
                errorOrSuggestion(!isTrue(options.allowUmdGlobalAccess), errorLocation,
                                  Diagnostics::_0_refers_to_a_UMD_global_but_the_current_file_is_a_module_Consider_adding_an_import_instead, {name});
        }

        // the initializer of a parameter must not read that parameter or one to the right of it
        if (associatedDeclaration && !withinDeferredContext && asValue) {
            Symbol* candidate = getMergedSymbol(getLateBoundSymbol(result));
            const Node* root = getRootDeclaration(associatedDeclaration);
            if (candidate == getSymbolOfDeclaration(associatedDeclaration)) {
                error(errorLocation, Diagnostics::Parameter_0_cannot_reference_itself, {declarationNameToString(associatedDeclaration->name)});
            } else if (candidate->valueDeclaration && candidate->valueDeclaration->pos > associatedDeclaration->pos && root->parent->locals &&
                       getSymbol(root->parent->locals, candidate->escapedName, meaning) == candidate) {
                error(errorLocation, Diagnostics::Parameter_0_cannot_reference_identifier_1_declared_after_it,
                      {declarationNameToString(associatedDeclaration->name), declarationNameToString(errorLocation)});
            }
        }

        if (errorLocation && (meaning & SymbolFlags::Value) && (result->flags & SymbolFlags::Alias) && !(result->flags & SymbolFlags::Value) &&
            !isValidTypeOnlyAliasUseSite(errorLocation)) {
            if (const Node* typeOnlyDeclaration = getTypeOnlyAliasDeclaration(result, SymbolFlags::Value)) {
                const bool isExport = typeOnlyDeclaration->is(Kind::ExportSpecifier) || typeOnlyDeclaration->is(Kind::ExportDeclaration) ||
                                      typeOnlyDeclaration->is(Kind::NamespaceExport);
                Diagnostic* diagnostic =
                    error(errorLocation, isExport ? Diagnostics::_0_cannot_be_used_as_a_value_because_it_was_exported_using_export_type
                                                  : Diagnostics::_0_cannot_be_used_as_a_value_because_it_was_imported_using_import_type, {name});
                addRelatedInfo(diagnostic, createDiagnosticForNode(typeOnlyDeclaration,
                                                                   isExport ? Diagnostics::_0_was_exported_here : Diagnostics::_0_was_imported_here, {name}));
            }
        }

        // "isolatedModules" itself, not getIsolatedModules: with "verbatimModuleSyntax" the import has an error already
        if (isTrue(options.isolatedModules) && isInExternalModule && asValue && getSymbol(globals, name, meaning) == result) {
            const Symbol* nonValueSymbol = getSymbol(lastLocation->locals, name, ~std::uint32_t(SymbolFlags::Value));
            if (nonValueSymbol)
                for (const Node* declaration : nonValueSymbol->declarations)
                    if (declaration->is(Kind::ImportSpecifier) || declaration->is(Kind::ImportClause) || declaration->is(Kind::NamespaceImport) ||
                        declaration->is(Kind::ImportEqualsDeclaration)) {
                        if (!isTypeOnlyImportDeclaration(declaration))
                            error(declaration,
                                  Diagnostics::Import_0_conflicts_with_global_value_used_in_this_file_so_must_be_declared_with_a_type_only_import_when_isolatedModules_is_enabled,
                                  {name});
                        break;
                    }
        }
    };
    if (eagerDiagnostics_)  // as addLazyDiagnostic, but it saves the memory for the lambda at each name of a program
        check();
    else
        addLazyDiagnostic(check);
}

bool Checker::checkAndReportErrorForInvalidInitializer(const Node* errorLocation, Atom name, Node* propertyWithInvalidInitializer, Symbol* result)
{
    if (emitStandardClassFields)  // fields are initialized outside of the constructor's scope
        return false;
    if (errorLocation && !result && checkAndReportErrorForMissingPrefix(errorLocation, name))
        return true;
    const Node* type = propertyWithInvalidInitializer->type;
    const bool isInType = errorLocation && type && errorLocation->pos >= type->pos && errorLocation->pos <= type->end;
    error(errorLocation,
          isInType ? Diagnostics::Type_of_instance_member_variable_0_cannot_reference_identifier_1_declared_in_the_constructor
                   : Diagnostics::Initializer_of_instance_member_variable_0_cannot_reference_identifier_1_declared_in_the_constructor,
          {declarationNameToString(propertyWithInvalidInitializer->name), name});
    return true;
}

bool Checker::checkAndReportErrorForMissingPrefix(const Node* errorLocation, Atom name)
{
    if (!isIdentifier(errorLocation) || errorLocation->text != name || isTypeReferenceIdentifier(errorLocation) || isInTypeQuery(errorLocation))
        return false;
    const Node* container = getThisContainer(errorLocation, false, false);
    for (const Node* location = container; location && location->parent; location = location->parent) {
        if (!isClassLike(location->parent))
            continue;
        Symbol* classSymbol = getSymbolOfDeclaration(location->parent);
        if (!classSymbol)
            break;
        if (getPropertyOfType(getTypeOfSymbol(classSymbol), name)) {
            error(errorLocation, Diagnostics::Cannot_find_name_0_Did_you_mean_the_static_member_1_0, {name, symbolToString(classSymbol)});
            return true;
        }
        if (location == container && !isStatic(location)) {
            Type* instanceType = static_cast<InterfaceType*>(getDeclaredTypeOfSymbol(classSymbol))->thisType;
            if (instanceType && getPropertyOfType(instanceType, name)) {
                error(errorLocation, Diagnostics::Cannot_find_name_0_Did_you_mean_the_instance_member_this_0, {name});
                return true;
            }
        }
    }
    return false;
}

bool Checker::checkAndReportErrorForExtendingInterface(const Node* errorLocation)
{
    // up to the "extends" or "implements" expression that the name is in
    const Node* node = errorLocation;
    while (node && (node->is(Kind::Identifier) || node->is(Kind::PropertyAccessExpression)))
        node = node->parent;
    if (!node || !node->is(Kind::ExpressionWithTypeArguments) || !isEntityNameExpression(node->expression) ||
        !resolveEntityName(node->expression, SymbolFlags::Interface, true))
        return false;
    error(errorLocation, Diagnostics::Cannot_extend_an_interface_0_Did_you_mean_implements, {getTextOfNode(node->expression)});
    return true;
}

bool Checker::checkAndReportErrorForUsingTypeAsNamespace(const Node* errorLocation, Atom name, std::uint32_t meaning)
{
    if (meaning != SymbolFlags::Namespace)
        return false;
    Symbol* symbol = resolveSymbol(resolveName(errorLocation, name, SymbolFlags::Type & ~SymbolFlags::Namespace, nullptr, false));
    if (!symbol)
        return false;
    const Node* parent = errorLocation->parent;
    if (parent && parent->is(Kind::QualifiedName)) {
        const Atom propName = parent->name->text;
        if (getPropertyOfType(getDeclaredTypeOfSymbol(symbol), propName)) {
            error(parent,
                  Diagnostics::Cannot_access_0_1_because_0_is_a_type_but_not_a_namespace_Did_you_mean_to_retrieve_the_type_of_the_property_1_in_0_with_0_1,
                  {name, propName});
            return true;
        }
    }
    error(errorLocation, Diagnostics::_0_only_refers_to_a_type_but_is_being_used_as_a_namespace_here, {name});
    return true;
}

bool Checker::checkAndReportErrorForUsingValueAsType(const Node* errorLocation, Atom name, std::uint32_t meaning)
{
    if (!(meaning & (SymbolFlags::Type & ~SymbolFlags::Namespace)))
        return false;
    const Symbol* symbol = resolveSymbol(resolveName(errorLocation, name, ~SymbolFlags::Type & SymbolFlags::Value, nullptr, false));
    if (!symbol || (symbol->flags & SymbolFlags::Namespace))
        return false;
    error(errorLocation, Diagnostics::_0_refers_to_a_value_but_is_being_used_as_a_type_here_Did_you_mean_typeof_0, {name});
    return true;
}

bool Checker::checkAndReportErrorForExportingPrimitiveType(const Node* errorLocation, Atom name)
{
    if (!isPrimitiveTypeName(str(name)) || !errorLocation->parent || !errorLocation->parent->is(Kind::ExportSpecifier))
        return false;
    error(errorLocation, Diagnostics::Cannot_export_0_Only_local_declarations_can_be_exported_from_a_module, {name});
    return true;
}

bool Checker::checkAndReportErrorForUsingTypeAsValue(const Node* errorLocation, Atom name, std::uint32_t meaning)
{
    if (!(meaning & SymbolFlags::Value))
        return false;
    if (isPrimitiveTypeName(str(name))) {
        const Node* clause = errorLocation->parent ? errorLocation->parent->parent : nullptr;
        if (clause && clause->is(Kind::HeritageClause)) {
            const Node* owner = ownerOfHeritageClause(clause);
            if (owner->is(Kind::InterfaceDeclaration) && clause->op == Kind::ExtendsKeyword)
                error(errorLocation, Diagnostics::An_interface_cannot_extend_a_primitive_type_like_0_It_can_only_extend_other_named_object_types, {name});
            else if (isClassLike(owner) && clause->op == Kind::ExtendsKeyword)
                error(errorLocation, Diagnostics::A_class_cannot_extend_a_primitive_type_like_0_Classes_can_only_extend_constructable_values, {name});
            else if (isClassLike(owner) && clause->op == Kind::ImplementsKeyword)
                error(errorLocation, Diagnostics::A_class_cannot_implement_a_primitive_type_like_0_It_can_only_implement_other_named_object_types, {name});
        } else {
            error(errorLocation, Diagnostics::_0_only_refers_to_a_type_but_is_being_used_as_a_value_here, {name});
        }
        return true;
    }
    Symbol* symbol = resolveSymbol(resolveName(errorLocation, name, SymbolFlags::Type & ~SymbolFlags::Value, nullptr, false));
    if (!symbol || (getSymbolFlags(symbol) & SymbolFlags::Value))
        return false;
    if (isExportAssignmentExpressionName(errorLocation))
        return true;
    if (isES2015OrLaterConstructorName(str(name)))
        error(errorLocation,
              Diagnostics::_0_only_refers_to_a_type_but_is_being_used_as_a_value_here_Do_you_need_to_change_your_target_library_Try_changing_the_lib_compiler_option_to_es2015_or_later,
              {name});
    else if (maybeMappedType(errorLocation, symbol))
        error(errorLocation, Diagnostics::_0_only_refers_to_a_type_but_is_being_used_as_a_value_here_Did_you_mean_to_use_1_in_0,
              {name, str(name) == "K" ? "P" : "K"});
    else
        error(errorLocation, Diagnostics::_0_only_refers_to_a_type_but_is_being_used_as_a_value_here, {name});
    return true;
}

/// "{ [Keys]: x }", where "{ [K in Keys]: x }" is meant.
bool Checker::maybeMappedType(const Node* node, Symbol* symbol)
{
    const Node* container = findAncestorOrQuit(node->parent, [](const Node* n) {
        return n->is(Kind::ComputedPropertyName) || n->is(Kind::PropertySignature) ? Step::Up : n->is(Kind::TypeLiteral) ? Step::Found : Step::Quit;
    });
    if (!container || container->list.size() != 1)
        return false;
    Type* type = getDeclaredTypeOfSymbol(symbol);
    return (type->flags & TypeFlags::Union) && allTypesAssignableToKind(type, TypeFlags::StringOrNumberLiteral, true);
}

bool Checker::checkAndReportErrorForUsingNamespaceAsTypeOrValue(const Node* errorLocation, Atom name, std::uint32_t meaning)
{
    if (meaning & (SymbolFlags::Value & ~SymbolFlags::Type)) {
        if (resolveSymbol(resolveName(errorLocation, name, SymbolFlags::NamespaceModule, nullptr, false))) {
            // ("export = ns" may name a namespace: checkExportAssignment knows.)
            if (!isExportAssignmentExpressionName(errorLocation))
                error(errorLocation, Diagnostics::Cannot_use_namespace_0_as_a_value, {name});
            return true;
        }
    } else if (meaning & (SymbolFlags::Type & ~SymbolFlags::Value)) {
        if (resolveSymbol(resolveName(errorLocation, name, SymbolFlags::Module, nullptr, false))) {
            error(errorLocation, Diagnostics::Cannot_use_namespace_0_as_a_type, {name});
            return true;
        }
    }
    return false;
}

bool Checker::isValidTypeOnlyAliasUseSite(const Node* useSite)
{
    if ((useSite->flags & NodeFlags::Ambient) || isPartOfTypeQuery(useSite))
        return true;
    if (useSite->is(Kind::Identifier)) {
        // "implements x", or the "extends" of an interface
        const Node* clause = findAncestorOrQuit(useSite->parent, [](const Node* n) {
            return n->is(Kind::HeritageClause) ? Step::Found
                   : n->is(Kind::PropertyAccessExpression) || n->is(Kind::ExpressionWithTypeArguments) ? Step::Up : Step::Quit;
        });
        if (clause && (clause->op == Kind::ImplementsKeyword || ownerOfHeritageClause(clause)->is(Kind::InterfaceDeclaration)))
            return true;
    }
    // "[x.y]" as the name of an abstract member, or in an interface or a type literal
    const Node* node = useSite;
    while (node && (node->is(Kind::Identifier) || node->is(Kind::PropertyAccessExpression)))
        node = node->parent;
    if (node && node->is(Kind::ComputedPropertyName)) {
        const Node* container = node->parent->parent;
        if (hasSyntacticModifier(node->parent, ModifierFlags::Abstract) || container->is(Kind::InterfaceDeclaration) || container->is(Kind::TypeLiteral))
            return true;
    }
    const bool isShorthandPropertyName =
        useSite->is(Kind::Identifier) && useSite->parent && useSite->parent->is(Kind::ShorthandPropertyAssignment) && useSite->parent->name == useSite;
    return !(isExpressionNode(useSite) || isShorthandPropertyName);
}

// ------------------------------------------------------------------ dotted names ---

Symbol* Checker::resolveEntityName(Node* name, std::uint32_t meaning, bool ignoreErrors, bool dontResolveAlias, const Node* location)
{
    if (!name || nodeIsMissing(name))
        return nullptr;
    Symbol* symbol = nullptr;
    if (name->is(Kind::Identifier)) {
        const Message* message = ignoreErrors ? nullptr
                                 : meaning == SymbolFlags::Namespace || nodeIsSynthesized(name) ? &Diagnostics::Cannot_find_namespace_0
                                                                                                : &getCannotFindNameDiagnosticForName(name);
        symbol = getMergedSymbol(resolveName(location ? location : name, name->text, meaning, message, true));
    } else if (name->is(Kind::QualifiedName) || name->is(Kind::PropertyAccessExpression)) {
        symbol = resolveQualifiedName(name, name->expression, name->name, meaning, ignoreErrors, location);
    }
    if (!symbol || symbol == unknownSymbol)
        return symbol;
    if (!nodeIsSynthesized(name) && isEntityName(name) && ((symbol->flags & SymbolFlags::Alias) || name->parent->is(Kind::ExportAssignment)))
        markSymbolOfAliasDeclarationIfTypeOnly(getAliasDeclarationFromName(name));
    // Something with that meaning is in the chain of the alias.
    while (!(symbol->flags & meaning) && !dontResolveAlias && (symbol->flags & SymbolFlags::Alias))
        symbol = resolveAlias(symbol);
    return symbol;
}

Symbol* Checker::resolveQualifiedName(Node* name, Node* left, Node* right, std::uint32_t meaning, bool ignoreErrors, const Node* location)
{
    Symbol* container = resolveEntityName(left, SymbolFlags::Namespace, ignoreErrors, false, location);
    if (!container || nodeIsMissing(right))
        return nullptr;
    if (container == unknownSymbol)
        return container;
    const Node* declaration = container->valueDeclaration;
    if (declaration && isInJSFile(declaration) && getEmitModuleResolutionKind(options) != ModuleResolutionKind::Bundler &&
        declaration->is(Kind::VariableDeclaration) && declaration->initializer && isRequireCall(declaration->initializer, true)) {
        // "const x = require('y')": the names are those of the module
        Node* moduleName = declaration->initializer->list[0];
        if (Symbol* moduleSymbol = resolveExternalModuleName(moduleName, moduleName))
            if (Symbol* resolvedModuleSymbol = resolveExternalModuleSymbol(moduleSymbol))
                container = resolvedModuleSymbol;
    }
    Symbol* symbol = getMergedSymbol(getSymbol(getExportsOfSymbol(container), right->text, meaning));
    if (!symbol && (container->flags & SymbolFlags::Alias))  // merged with something that is exported again
        symbol = getMergedSymbol(getSymbol(getExportsOfSymbol(resolveAlias(container)), right->text, meaning));
    if (symbol || ignoreErrors)
        return symbol;

    const std::string namespaceName = getFullyQualifiedName(container);
    const std::string declarationName = declarationNameToString(right);
    if (Symbol* suggestion = getSuggestedSymbolForNonexistentModule(right, container)) {
        error(right, Diagnostics::_0_has_no_exported_member_named_1_Did_you_mean_2, {namespaceName, declarationName, symbolToString(suggestion)});
        return nullptr;
    }
    if (name->is(Kind::QualifiedName)) {
        Node* containingQualifiedName = name;
        while (containingQualifiedName->parent && containingQualifiedName->parent->is(Kind::QualifiedName))
            containingQualifiedName = containingQualifiedName->parent;
        // the types of values need the global types, which are not there while global augmentations are merged
        if (globalObjectType && (meaning & SymbolFlags::Type) && !containingQualifiedName->parent->is(Kind::TypeOfExpression) &&
            tryGetQualifiedNameAsValue(containingQualifiedName)) {
            error(containingQualifiedName, Diagnostics::_0_refers_to_a_value_but_is_being_used_as_a_type_here_Did_you_mean_typeof_0,
                  {entityNameToString(containingQualifiedName)});
            return nullptr;
        }
    }
    if ((meaning & SymbolFlags::Namespace) && name->parent && name->parent->is(Kind::QualifiedName)) {
        if (Symbol* exportedType = getMergedSymbol(getSymbol(getExportsOfSymbol(container), right->text, SymbolFlags::Type))) {
            error(name->parent->name,
                  Diagnostics::Cannot_access_0_1_because_0_is_a_type_but_not_a_namespace_Did_you_mean_to_retrieve_the_type_of_the_property_1_in_0_with_0_1,
                  {symbolToString(exportedType), name->parent->name->text});
            return nullptr;
        }
    }
    error(right, Diagnostics::Namespace_0_has_no_exported_member_1, {namespaceName, declarationName});
    return nullptr;
}

/// "a.b.c" as a value: "typeof a.b.c" may have been meant.
Symbol* Checker::tryGetQualifiedNameAsValue(Node* node)
{
    Node* left = getFirstIdentifier(node);
    Symbol* symbol = resolveName(left, left->text, SymbolFlags::Value, nullptr, true);
    while (symbol && left->parent->is(Kind::QualifiedName)) {
        symbol = getPropertyOfType(getTypeOfSymbol(symbol), left->parent->name->text);
        left = left->parent;
    }
    return symbol;
}

Symbol* Checker::getSuggestedSymbolForNonexistentModule(Node* name, Symbol* targetModule)
{
    return targetModule->exports ? getSpellingSuggestionForName(str(name->text), getExportsOfModuleAsArray(targetModule), SymbolFlags::ModuleMember)
                                 : nullptr;
}

// ------------------------------------------------------------------ use before the declaration ---

void Checker::checkResolvedBlockScopedVariable(Symbol* result, const Node* errorLocation)
{
    // the functions of JavaScript that are classes have no block scope
    if ((result->flags & (SymbolFlags::Function | SymbolFlags::FunctionScopedVariable | SymbolFlags::Assignment)) && (result->flags & SymbolFlags::Class))
        return;
    const auto found = std::find_if(result->declarations.begin(), result->declarations.end(), [](const Node* d) {
        return isBlockOrCatchScoped(d) || isClassLike(d) || d->is(Kind::EnumDeclaration);
    });
    if (found == result->declarations.end())
        return;
    Node* declaration = *found;
    if ((declaration->flags & NodeFlags::Ambient) || isBlockScopedNameDeclaredBeforeUse(declaration, errorLocation))
        return;
    const Message* message = nullptr;
    if (result->flags & SymbolFlags::BlockScopedVariable)
        message = &Diagnostics::Block_scoped_variable_0_used_before_its_declaration;
    else if (result->flags & SymbolFlags::Class)
        message = &Diagnostics::Class_0_used_before_its_declaration;
    else if ((result->flags & SymbolFlags::RegularEnum) || getIsolatedModules(options))  // else a const enum: it is inlined
        message = &Diagnostics::Enum_0_used_before_its_declaration;
    if (!message)
        return;
    const std::string declarationName = declarationNameToString(getNameOfDeclaration(declaration));
    addRelatedInfo(error(errorLocation, *message, {declarationName}),
                   createDiagnosticForNode(declaration, Diagnostics::_0_is_declared_here, {declarationName}));
}

namespace {

/// True when "initial" is inside "parent" and runs with it: no function that is called later is between them.
bool isSameScopeDescendentOf(const Node* initial, const Node* parent, const Node* stopAt)
{
    return parent && findAncestorOrQuit(initial, [parent, stopAt](const Node* n) {
               if (n == parent)
                   return Step::Found;
               const bool runsLater = isFunctionLike(n) && (!getImmediatelyInvokedFunctionExpression(n) || (getFunctionFlags(n) & FunctionFlags::AsyncGenerator));
               return n == stopAt || runsLater ? Step::Quit : Step::Up;
           });
}

bool isImmediatelyUsedInInitializerOfBlockScopedVariable(const Node* declaration, const Node* usage, const Node* declContainer)
{
    const Node* statement = declaration->parent->parent;
    if ((statement->is(Kind::VariableStatement) || statement->is(Kind::ForStatement) || statement->is(Kind::ForOfStatement)) &&
        isSameScopeDescendentOf(usage, declaration, declContainer))
        return true;
    // "for (const x of x)"
    return isForInOrOfStatement(statement) && isSameScopeDescendentOf(usage, statement->expression, declContainer);
}

/// "x = this.x", but not "x = () => this.x". With "stopAtAnyPropertyDeclaration" also "a = this.b; b = 1".
bool isPropertyImmediatelyReferencedWithinDeclaration(const Node* declaration, const Node* usage, bool stopAtAnyPropertyDeclaration)
{
    if (usage->end > declaration->end)
        return false;
    return !findAncestorOrQuit(usage, [=](const Node* node) {
        if (node == declaration)
            return Step::Quit;
        switch (node->kind) {
        case Kind::ArrowFunction:
            return Step::Found;
        case Kind::PropertyDeclaration: {
            const bool ofTheSameClass = (declaration->is(Kind::PropertyDeclaration) && node->parent == declaration->parent) ||
                                        (isParameterPropertyDeclaration(declaration, declaration->parent) && node->parent == declaration->parent->parent);
            return stopAtAnyPropertyDeclaration && ofTheSameClass ? Step::Quit : Step::Found;
        }
        case Kind::Block:
            return node->parent->is(Kind::GetAccessor) || node->parent->is(Kind::SetAccessor) || node->parent->is(Kind::MethodDeclaration) ? Step::Found
                                                                                                                                         : Step::Up;
        default:
            return Step::Up;
        }
    });
}

}  // namespace

bool Checker::isBlockScopedNameDeclaredBeforeUse(Node* declaration, const Node* usage)
{
    const SourceFile* declarationFile = getSourceFileOfNode(declaration);
    const SourceFile* useFile = getSourceFileOfNode(usage);
    const Node* declContainer = getEnclosingBlockScopeContainer(declaration);
    // The order of files is only known when they are written to one file, which TypeScript 7 does no more.
    if (declarationFile != useFile)
        return true;
    const bool isInAmbientOrTypeNode = (usage->flags & NodeFlags::Ambient) || findAncestor(usage, [](Node* n) {
                                           return n->is(Kind::InterfaceDeclaration) || n->is(Kind::TypeAliasDeclaration) || n->is(Kind::TypeLiteral);
                                       });
    if (isInTypeQuery(usage) || isInAmbientOrTypeNode)
        return true;

    const Node* parent = usage->parent;
    const bool isThisProperty = isAccessExpression(parent) && parent->expression->is(Kind::ThisKeyword);
    const bool isUninitializedPropertyOfThis = declaration->is(Kind::PropertyDeclaration) && isThisProperty && !declaration->initializer &&
                                               !(declaration->token && declaration->token->is(Kind::ExclamationToken));
    if (declaration->pos <= usage->pos && !isUninitializedPropertyOfThis) {
        // the declaration starts before the use, and yet the use may be inside it
        if (declaration->is(Kind::BindingElement)) {
            // "const [a = b, b] = c"
            if (const Node* errorBindingElement = findAncestorKind(usage, Kind::BindingElement))
                return errorBindingElement != declaration || declaration->pos < errorBindingElement->pos;
            // "const [a] = a"
            return isBlockScopedNameDeclaredBeforeUse(findAncestorKind(declaration, Kind::VariableDeclaration), usage);
        }
        if (declaration->is(Kind::VariableDeclaration))
            return !isImmediatelyUsedInInitializerOfBlockScopedVariable(declaration, usage, declContainer);
        if (isClassLike(declaration)) {
            // "class A { static p = 'a'; [A.p]() {} }", or a decorator inside the class that names it
            const Node* container = findAncestorOrQuit(usage, [this, declaration](const Node* n) {
                if (n == declaration)
                    return Step::Quit;
                if (n->is(Kind::ComputedPropertyName))
                    return n->parent->parent == declaration ? Step::Found : Step::Up;
                if (legacyDecorators || !n->is(Kind::Decorator))
                    return Step::Up;
                const Node* decorated = n->parent;
                const bool isMember = decorated->is(Kind::MethodDeclaration) || isAccessor(decorated) || decorated->is(Kind::PropertyDeclaration);
                return decorated == declaration || (isMember && decorated->parent == declaration) ||
                               (decorated->is(Kind::Parameter) && decorated->parent->parent == declaration)
                           ? Step::Found
                           : Step::Up;
            });
            if (!container)
                return true;
            if (!legacyDecorators && container->is(Kind::Decorator))
                return findAncestorOrQuit(usage, [container](const Node* n) {
                           return n == container ? Step::Quit : isFunctionLike(n) && !getImmediatelyInvokedFunctionExpression(n) ? Step::Found : Step::Up;
                       }) != nullptr;
            return false;
        }
        if (declaration->is(Kind::PropertyDeclaration))
            return !isPropertyImmediatelyReferencedWithinDeclaration(declaration, usage, false);
        if (isParameterPropertyDeclaration(declaration, declaration->parent))
            // "foo = this.bar", where "bar" is a parameter property: standard fields are set before it is
            return !(emitStandardClassFields && getContainingClass(declaration) == getContainingClass(usage) &&
                     isUsedInFunctionOrInstanceProperty(usage, declaration, declContainer));
        return true;
    }

    // The use comes first. That is right for "export { x }" and "export = x", and when it runs later.
    const auto isExportEquals = [](const Node* n) { return n && n->is(Kind::ExportAssignment) && n->token; };
    if ((parent && parent->is(Kind::ExportSpecifier)) || isExportEquals(parent) || isExportEquals(usage))
        return true;
    if (!isUsedInFunctionOrInstanceProperty(usage, declaration, declContainer))
        return false;
    if (emitStandardClassFields && getContainingClass(declaration) &&
        (declaration->is(Kind::PropertyDeclaration) || isParameterPropertyDeclaration(declaration, declaration->parent)))
        return !isPropertyImmediatelyReferencedWithinDeclaration(declaration, usage, true);
    return true;
}

bool Checker::isUsedInFunctionOrInstanceProperty(const Node* usage, Node* declaration, const Node* declContainer)
{
    return findAncestorOrQuit(usage, [&](const Node* current) {
        if (current == declContainer)
            return Step::Quit;
        if (isFunctionLike(current))
            return getImmediatelyInvokedFunctionExpression(current) ? Step::Up : Step::Found;
        if (current->is(Kind::ClassStaticBlockDeclaration))
            return declaration->pos < usage->pos ? Step::Found : Step::Up;
        const Node* parent = current->parent;
        if (parent && parent->is(Kind::PropertyDeclaration) && parent->initializer == current) {
            if (isStatic(parent)) {
                if (declaration->is(Kind::MethodDeclaration))
                    return Step::Found;
                if (declaration->is(Kind::PropertyDeclaration) && getContainingClass(usage) == getContainingClass(declaration) &&
                    isMemberName(declaration->name)) {
                    // a static block between the two may have set it
                    Type* type = getTypeOfSymbol(getSymbolOfDeclaration(declaration));
                    if (isPropertyInitializedInStaticBlocks(declaration->name, type, declaration->parent, declaration->parent->pos, current->pos))
                        return Step::Found;
                }
            } else if (!declaration->is(Kind::PropertyDeclaration) || isStatic(declaration) ||
                       getContainingClass(usage) != getContainingClass(declaration)) {
                return Step::Found;
            }
        }
        if (parent && parent->is(Kind::Decorator) && parent->expression == current) {
            // the decorator of a parameter runs with those of the method
            if (parent->parent->is(Kind::Parameter))
                return isUsedInFunctionOrInstanceProperty(parent->parent->parent->parent, declaration, declContainer) ? Step::Found : Step::Quit;
            if (parent->parent->is(Kind::MethodDeclaration))
                return isUsedInFunctionOrInstanceProperty(parent->parent->parent, declaration, declContainer) ? Step::Found : Step::Quit;
        }
        return Step::Up;
    }) != nullptr;
}

/// True when a static block of the class between the two places gives "this.<propName>" a value.
bool Checker::isPropertyInitializedInStaticBlocks(Node* propName, Type* propType, Node* classNode, std::uint32_t startPos, std::uint32_t endPos)
{
    for (Node* staticBlock : classNode->list) {
        if (!staticBlock->is(Kind::ClassStaticBlockDeclaration) || staticBlock->pos < startPos || staticBlock->pos > endPos)
            continue;
        Node* thisNode = arena.make<Node>();
        thisNode->kind = Kind::ThisKeyword;
        thisNode->flags = NodeFlags::Synthesized;
        Node* reference = arena.make<Node>();
        reference->kind = Kind::PropertyAccessExpression;
        reference->flags = NodeFlags::Synthesized;
        reference->expression = thisNode;
        reference->name = propName;
        reference->parent = staticBlock;
        reference->flowNode = staticBlock->ext ? staticBlock->ext->returnFlowNode : nullptr;
        thisNode->parent = reference;
        const Type* flowType = getFlowTypeOfReference(reference, propType, getOptionalType(propType));
        if (flowType->flags & TypeFlags::Union)
            flowType = static_cast<const UnionType*>(flowType)->types.front();
        if (!(flowType->flags & TypeFlags::Undefined))
            return true;
    }
    return false;
}

}  // namespace tsc
}  // namespace internal
}  // namespace script
