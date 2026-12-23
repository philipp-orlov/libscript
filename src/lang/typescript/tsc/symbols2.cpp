// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// What an import or an export stands for, the file a module name leads to, and the types of the library.
#include <algorithm>
#include <unordered_set>

#include "script/internal/tsc/checker.hpp"
#include "script/internal/tsc/loader.hpp"

namespace script {
namespace internal {
namespace tsc {

namespace {

/// For pushTypeResolution, beside the properties of TypeSystemPropertyName: the target of an alias.
constexpr TypeSystemPropertyName kAliasTarget = TypeSystemPropertyName(200);
constexpr std::uint32_t kAnyMeaning = SymbolFlags::Value | SymbolFlags::Type | SymbolFlags::Namespace;

template <class Test>
Node* findDeclaration(const Symbol* symbol, Test&& test)
{
    if (symbol)
        for (Node* declaration : symbol->declarations)
            if (test(declaration))
                return declaration;
    return nullptr;
}

/// The file a module symbol is of, or null for "declare module 'x'".
SourceFile* fileOfModule(const Symbol* moduleSymbol)
{
    const Node* node = findDeclaration(moduleSymbol, [](const Node* d) { return d->is(Kind::SourceFile); });
    return node ? getSourceFileOfNode(node) : nullptr;
}

bool isNonLocalAlias(const Symbol* symbol)
{
    return symbol && (symbol->flags & (SymbolFlags::Alias | kAnyMeaning)) == SymbolFlags::Alias;
}

bool isTypeOnly(const Node* node)
{
    return node->op == Kind::TypeKeyword;
}

/// The name of an import or export specifier as the key of an export: "default" may be written as a string too.
Atom moduleExportName(const Node* name)
{
    return str(name->text) == "default" ? InternalSymbolName::Default : name->text;
}

/// The name an import or export specifier has in the other module.
Node* propertyNameOrName(const Node* specifier)
{
    return (specifier->is(Kind::ImportSpecifier) || specifier->is(Kind::ExportSpecifier) || specifier->is(Kind::BindingElement)) &&
                   specifier->expression
               ? specifier->expression
               : specifier->name;
}

/// The "require('x').y" that a variable is initialized with.
Node* getCommonJSPropertyAccess(const Node* node)
{
    return node->is(Kind::VariableDeclaration) && node->initializer && node->initializer->is(Kind::PropertyAccessExpression) ? node->initializer
                                                                                                                               : static_cast<Node*>(nullptr);
}

/// The "x" of "const a = require('x')" or "const a = require('x').y".
Node* getExternalModuleRequireArgument(const Node* node)
{
    if (!node->is(Kind::VariableDeclaration) || !node->initializer)
        return nullptr;
    const Node* call = getLeftmostAccessExpression(node->initializer);
    return isRequireCall(call, true) ? call->list[0] : nullptr;
}

/// The module specifier of the declaration that an import or export name is in; null when it has none.
Node* getModuleSpecifierForImportOrExport(const Node* node)
{
    switch (node->kind) {
    case Kind::ImportClause:
    case Kind::NamespaceExport:
        return node->parent->expression;
    case Kind::ImportEqualsDeclaration:
        return node->type->is(Kind::ExternalModuleReference) ? node->type->expression : static_cast<Node*>(nullptr);
    case Kind::NamespaceImport:
    case Kind::ExportSpecifier:
        return node->parent->parent->expression;
    case Kind::ImportSpecifier:
        return node->parent->parent->parent->expression;
    default:
        return nullptr;
    }
}

/// A default export that is written as one.
bool isSyntacticDefault(const Node* node)
{
    return (node->is(Kind::ExportAssignment) && !node->token) || hasSyntacticModifier(node, ModifierFlags::Default) ||
           node->is(Kind::ExportSpecifier) || node->is(Kind::NamespaceExport);
}

bool isNodeModuleKind(ModuleKind kind)
{
    return kind >= ModuleKind::Node16 && kind <= ModuleKind::NodeNext;
}

/// From node20 on, "require" of an ES module gives its export named "module.exports".
bool supportsModuleExportsExport(ModuleKind kind)
{
    return kind >= ModuleKind::Node20 && kind <= ModuleKind::NodeNext;
}

bool isSideEffectImport(const Node* node)
{
    const Node* declaration = findAncestorKind(node, Kind::ImportDeclaration);
    return declaration && !declaration->body;
}

/// The value of "resolution-mode" in the attributes of an import, an export or an import type.
bool hasResolutionModeOverride(const Node* node)
{
    const Node* attributes = node ? node->initializer : static_cast<Node*>(nullptr);
    if (!attributes)
        return false;
    for (const Node* attribute : attributes->list)
        if (str(attribute->name->text) == "resolution-mode" && isStringLiteralLike(attribute->initializer)) {
            const std::string_view value = str(attribute->initializer->text);
            return value == "import" || value == "require";
        }
    return false;
}

// ---- file names ----

/// The TypeScript extension of a module name, or nothing.
std::string_view tryExtractTSExtension(std::string_view name)
{
    for (const std::string_view extension : {".d.ts", ".d.cts", ".d.mts", ".cts", ".mts", ".ts", ".tsx"})
        if (name.size() > extension.size() && endsWith(name, extension))
            return extension;
    return {};
}

bool resolutionExtensionIsTSOrJson(std::string_view extension)
{
    return extension == ".ts" || extension == ".tsx" || extension == ".mts" || extension == ".cts" || extension == ".json" ||
           (extension.substr(0, 3) == ".d." && endsWith(extension, "ts"));
}

/// The modules of Node.js, with and without "node:".
bool isNodeCoreModule(std::string_view name)
{
    static const std::unordered_set<std::string_view> unprefixed = {
        "assert", "assert/strict", "async_hooks", "buffer", "child_process", "cluster", "console", "constants", "crypto", "dgram",
        "diagnostics_channel", "dns", "dns/promises", "domain", "events", "fs", "fs/promises", "http", "http2", "https", "inspector",
        "inspector/promises", "module", "net", "os", "path", "path/posix", "path/win32", "perf_hooks", "process", "punycode",
        "querystring", "readline", "readline/promises", "repl", "stream", "stream/consumers", "stream/promises", "stream/web",
        "string_decoder", "sys", "timers", "timers/promises", "tls", "trace_events", "tty", "url", "util", "util/types", "v8", "vm",
        "wasi", "worker_threads", "zlib"};
    static const std::unordered_set<std::string_view> prefixedOnly = {"quic", "sea", "sqlite", "test", "test/reporters"};
    if (name.substr(0, 5) != "node:")
        return unprefixed.count(name) != 0;
    return unprefixed.count(name.substr(5)) || prefixedOnly.count(name.substr(5));
}

/// The string that names the module at "location": it says how the module is imported.
Node* getContextSpecifier(const Node* location)
{
    if (isStringLiteralLike(location))
        return const_cast<Node*>(location);
    if (location->is(Kind::ModuleDeclaration))
        return location->name;
    if (location->parent && location->parent->is(Kind::ModuleDeclaration) && location->parent->name == location)
        return const_cast<Node*>(location);
    if (location->is(Kind::ImportType) && location->expression && location->expression->is(Kind::LiteralType))
        return location->expression->expression;
    if (location->is(Kind::VariableDeclaration) && isRequireCall(location->initializer, true))
        return location->initializer->list[0];
    if (const Node* call = findAncestor(location, [](Node* n) { return isImportCall(n); }))
        if (!call->list.empty())
            return call->list[0];
    if (const Node* declaration = findAncestor(location, [](Node* n) { return n->is(Kind::ImportDeclaration) || n->is(Kind::ExportDeclaration); }))
        if (declaration->expression)
            return declaration->expression;
    const Node* importEquals = findAncestor(location, [](Node* n) { return isExternalModuleImportEqualsDeclaration(n); });
    return importEquals ? importEquals->type->expression : static_cast<Node*>(nullptr);
}

}  // namespace

// ------------------------------------------------------------------ aliases ---

Symbol* Checker::resolveSymbol(Symbol* symbol, bool dontResolveAlias)
{
    return !dontResolveAlias && isNonLocalAlias(symbol) ? resolveAlias(symbol) : symbol;
}

/// The first symbol in the chain of an alias that is something else too; unknownSymbol after an error. Notes at the alias the
/// "import type" or "export type" that the chain goes through. As in TypeScript 7, every alias of a circle is reported.
Symbol* Checker::resolveAlias(Symbol* symbol)
{
    if (SymbolLinks& links = getSymbolLinks(symbol); links.extra().aliasTarget)
        return links.extra().aliasTarget;
    if (!pushTypeResolution(symbol, kAliasTarget))
        return unknownSymbol;
    Node* node = getDeclarationOfAliasSymbol(symbol);
    Symbol* target = node ? getTargetOfAliasDeclaration(node) : nullptr;
    if (isNonLocalAlias(target))
        target = resolveIndirectionAlias(symbol, target);
    if (!popTypeResolution()) {
        error(node, Diagnostics::Circular_definition_of_import_alias_0, {symbolToString(symbol)});
        target = nullptr;
    }
    return getSymbolLinks(symbol).writeExtra().aliasTarget = target ? target : unknownSymbol;
}

/// What "target" stands for, an alias that "source" leads to.
Symbol* Checker::resolveIndirectionAlias(Symbol* source, Symbol* target)
{
    Symbol* const result = getMergedSymbol(resolveAlias(target));
    if (Node* const typeOnlyDeclaration = getSymbolLinks(target).extra().typeOnlyDeclaration)
        if (!getSymbolLinks(source).extra().typeOnlyDeclaration)
            getSymbolLinks(source).writeExtra().typeOnlyDeclaration = typeOnlyDeclaration;
    return result;
}

/// Null while the alias is being resolved.
Symbol* Checker::tryResolveAlias(Symbol* symbol)
{
    if (!getSymbolLinks(symbol).extra().aliasTarget && findResolutionCycleStartIndex(symbol, kAliasTarget) >= 0)
        return nullptr;
    return resolveAlias(symbol);
}

Symbol* Checker::getImmediateAliasedSymbol(Symbol* symbol)
{
    SymbolLinks& links = getSymbolLinks(symbol);
    if (!links.extra().immediateTarget)
        if (Node* node = getDeclarationOfAliasSymbol(symbol))
            links.writeExtra().immediateTarget = getTargetOfAliasDeclaration(node, true);
    return links.extra().immediateTarget;
}

Node* Checker::getDeclarationOfAliasSymbol(Symbol* symbol)
{
    for (auto it = symbol->declarations.rbegin(); it != symbol->declarations.rend(); ++it)
        if (isAliasSymbolDeclaration(*it))
            return *it;
    return nullptr;
}

/// The flags of a symbol with those of everything an alias goes through; "All" when it leads nowhere. With
/// "excludeTypeOnlyMeanings" the walk stops at an "import type" or "export type".
std::uint32_t Checker::getSymbolFlags(Symbol* symbol, bool excludeTypeOnlyMeanings, bool excludeLocalMeanings)
{
    std::uint32_t flags = excludeLocalMeanings ? std::uint32_t(SymbolFlags::None) : symbol->flags;
    if (!(symbol->flags & SymbolFlags::Alias))
        return flags;
    SymbolVec seen;
    while (symbol->flags & SymbolFlags::Alias) {
        if (excludeTypeOnlyMeanings && getTypeOnlyAliasDeclaration(symbol))
            break;
        Symbol* target = getExportSymbolOfValueSymbolIfExported(resolveAlias(symbol));
        if (target == unknownSymbol)
            return SymbolFlags::All;
        if (target == symbol || std::find(seen.begin(), seen.end(), target) != seen.end())
            break;
        if (target->flags & SymbolFlags::Alias) {
            if (seen.empty())
                seen.push_back(symbol);
            seen.push_back(target);
        }
        flags |= target->flags;
        symbol = target;
    }
    return flags;
}

/// Notes at the symbol of an import or export that it says "type" itself, or that what it names comes through an "export type *"
/// only. (resolveAlias notes what the names behind it say.)
void Checker::markSymbolOfAliasDeclarationIfTypeOnly(Node* aliasDeclaration, Node* exportStarDeclaration)
{
    if (!aliasDeclaration || aliasDeclaration->is(Kind::PropertyAccessExpression))
        return;
    const Symbol* sourceSymbol = getSymbolOfDeclaration(aliasDeclaration);
    if (!sourceSymbol || getSymbolLinks(sourceSymbol).extra().typeOnlyDeclaration)
        return;
    Node* const typeOnlyDeclaration =
        isTypeOnlyImportOrExportDeclaration(aliasDeclaration) ? aliasDeclaration : exportStarDeclaration;
    if (typeOnlyDeclaration)
        getSymbolLinks(sourceSymbol).writeExtra().typeOnlyDeclaration = typeOnlyDeclaration;
}

/// The "import type" or "export type" that an alias goes through, or null. "meaning": the first one before a symbol that has one
/// of these flags; without it only up to the first symbol that is something else too.
Node* Checker::getTypeOnlyAliasDeclaration(Symbol* symbol, std::uint32_t meaning)
{
    while ((symbol->flags & SymbolFlags::Alias) && !(symbol->flags & meaning)) {
        Symbol* const resolved = resolveAlias(symbol);
        Node* const typeOnlyDeclaration = getSymbolLinks(symbol).extra().typeOnlyDeclaration;
        if (typeOnlyDeclaration || !meaning)
            return typeOnlyDeclaration;
        symbol = resolved;
    }
    return nullptr;
}

Symbol* Checker::getTargetOfAliasDeclaration(Node* node, bool dontRecursivelyResolve)
{
    switch (node->kind) {
    case Kind::ImportEqualsDeclaration:
    case Kind::VariableDeclaration:
        return getTargetOfImportEqualsDeclaration(node);
    case Kind::ImportClause:
        return getTargetOfImportClause(node);
    case Kind::NamespaceImport:
    case Kind::NamespaceExport:
        return getTargetOfNamespaceImportOrExport(node, getModuleSpecifierForImportOrExport(node), dontRecursivelyResolve);
    case Kind::ImportSpecifier:
    case Kind::BindingElement:
        return getTargetOfImportSpecifier(node);
    case Kind::ExportSpecifier:
        return getTargetOfExportSpecifier(node, kAnyMeaning);
    case Kind::ExportAssignment:
    case Kind::BinaryExpression: {
        Symbol* resolved = getTargetOfAliasLikeExpression(node->is(Kind::ExportAssignment) ? node->expression : node->initializer);
        markSymbolOfAliasDeclarationIfTypeOnly(node);
        return resolved;
    }
    case Kind::NamespaceExportDeclaration: {
        if (!node->parent->symbol)
            return nullptr;
        Symbol* resolved = resolveExternalModuleSymbol(getMergedSymbol(node->parent->symbol), true);
        markSymbolOfAliasDeclarationIfTypeOnly(node);
        return resolved;
    }
    case Kind::ShorthandPropertyAssignment:
        return resolveEntityName(node->name, kAnyMeaning, true, true);
    case Kind::PropertyAssignment:
        return getTargetOfAliasLikeExpression(node->initializer);
    case Kind::ElementAccessExpression:
    case Kind::PropertyAccessExpression: {
        // "exports.x = y"
        const Node* parent = node->parent;
        if (!parent->is(Kind::BinaryExpression) || parent->expression != node || !parent->token->is(Kind::EqualsToken))
            return nullptr;
        return getTargetOfAliasLikeExpression(parent->initializer);
    }
    default:
        return nullptr;
    }
}

Symbol* Checker::getTargetOfAliasLikeExpression(Node* expression)
{
    if (expression->is(Kind::ClassExpression))
        return checkExpressionCached(expression)->symbol;
    if (!isEntityName(expression) && !isEntityNameExpression(expression))
        return nullptr;
    if (Symbol* aliasLike = resolveEntityName(expression, kAnyMeaning, true, true))
        return aliasLike;
    checkExpressionCached(expression);
    return getNodeLinks(expression).resolvedSymbol;
}

Symbol* Checker::getTargetOfImportEqualsDeclaration(Node* node)
{
    // "const x = require('y').z"
    if (const Node* commonJSPropertyAccess = getCommonJSPropertyAccess(node)) {
        Node* name = getExternalModuleRequireArgument(node);
        Symbol* moduleSymbol = name ? resolveExternalModuleSymbol(resolveExternalModuleName(name, name)) : nullptr;
        if (!moduleSymbol || !commonJSPropertyAccess->name->is(Kind::Identifier))
            return nullptr;
        return resolveSymbol(getPropertyOfType(getTypeOfSymbol(moduleSymbol), commonJSPropertyAccess->name->text));
    }
    if (node->is(Kind::VariableDeclaration) || node->type->is(Kind::ExternalModuleReference)) {
        Node* specifier = node->is(Kind::VariableDeclaration) ? getExternalModuleRequireArgument(node) : getExternalModuleImportEqualsDeclarationExpression(node);
        Symbol* immediate = resolveExternalModuleName(node, specifier);
        Symbol* resolved = resolveExternalModuleSymbol(immediate, true);
        if (resolved && supportsModuleExportsExport(moduleKind))
            if (Symbol* moduleExports = getExportOfModuleByName(resolved, intern("module.exports"), node, true))
                return moduleExports;
        markSymbolOfAliasDeclarationIfTypeOnly(node);
        return resolved;
    }
    Symbol* resolved = getSymbolOfPartOfRightHandSideOfImportEquals(node->type);
    checkAndReportErrorForResolvingImportAliasToTypeOnlySymbol(node);
    return resolved;
}

/// "import a = b.c.d": an error when one of the names is there as a type only.
void Checker::checkAndReportErrorForResolvingImportAliasToTypeOnlySymbol(Node* node)
{
    for (Node* name = node->type; name; name = name->is(Kind::QualifiedName) ? name->expression : static_cast<Node*>(nullptr)) {
        Symbol* const symbol = resolveEntityName(name, kAnyMeaning, true, true);
        const Node* const typeOnlyDeclaration = symbol ? getTypeOnlyAliasDeclaration(symbol) : nullptr;
        if (!typeOnlyDeclaration)
            continue;
        const bool isExportDeclaration = typeOnlyDeclaration->is(Kind::ExportDeclaration);
        const bool isExport = isExportDeclaration || typeOnlyDeclaration->is(Kind::ExportSpecifier);
        Diagnostic* diagnostic =
            error(node->type, isExport ? Diagnostics::An_import_alias_cannot_reference_a_declaration_that_was_exported_using_export_type
                                       : Diagnostics::An_import_alias_cannot_reference_a_declaration_that_was_imported_using_import_type);
        const std::string_view text = isExportDeclaration         ? "*"
                                      : typeOnlyDeclaration->name ? str(typeOnlyDeclaration->name->text)
                                                                  : std::string_view();
        addRelatedInfo(diagnostic, createDiagnosticForNode(typeOnlyDeclaration,
                                                           isExport ? Diagnostics::_0_was_exported_here : Diagnostics::_0_was_imported_here, {text}));
        return;
    }
}

/// The part of "import a = b.c.d" that ends with "entityName": a namespace, but for the whole of it.
Symbol* Checker::getSymbolOfPartOfRightHandSideOfImportEquals(Node* entityName)
{
    if (entityName->is(Kind::Identifier) && isRightSideOfQualifiedNameOrPropertyAccess(entityName))
        entityName = entityName->parent;
    const bool isNamespace = entityName->is(Kind::Identifier) || entityName->parent->is(Kind::QualifiedName);
    return resolveEntityName(entityName, isNamespace ? std::uint32_t(SymbolFlags::Namespace) : kAnyMeaning, false, true);
}

/// The export "name" of a module, or the property of that name of its "export =".
Symbol* Checker::resolveExportByName(Symbol* moduleSymbol, Atom name, Node* sourceNode, bool dontResolveAlias)
{
    if (!moduleSymbol->exports)
        return nullptr;
    Symbol* exportValue = moduleSymbol->exports->get(InternalSymbolName::ExportEquals);
    Symbol* exportSymbol = exportValue ? getPropertyOfType(getTypeOfSymbol(exportValue), name, true) : moduleSymbol->exports->get(name);
    Symbol* resolved = resolveSymbol(exportSymbol, dontResolveAlias);
    markSymbolOfAliasDeclarationIfTypeOnly(sourceNode);
    return resolved;
}

/// A JSON module that an ES module imports in Node.js has a default export and nothing else.
bool Checker::isOnlyImportableAsDefault(Node* usage, Symbol* resolvedModule)
{
    if (!isNodeModuleKind(moduleKind) || !isStringLiteralLike(usage) ||
        program.getEmitSyntaxForUsageLocation(getSourceFileOfNode(usage), usage) != ModuleFormat::ESM)
        return false;
    if (!resolvedModule)
        resolvedModule = resolveExternalModuleName(usage, usage, true);
    const SourceFile* targetFile = fileOfModule(resolvedModule);
    return targetFile && (isJsonSourceFile(targetFile) || endsWith(targetFile->fileName, ".d.json.ts"));
}

/// True when "import x from" a module without a default export gives the module itself.
bool Checker::canHaveSyntheticDefault(SourceFile* file, Symbol* moduleSymbol, bool dontResolveAlias, Node* usage)
{
    const ModuleFormat usageMode =
        file && isStringLiteralLike(usage) ? program.getEmitSyntaxForUsageLocation(getSourceFileOfNode(usage), usage) : ModuleFormat::None;
    if (usageMode == ModuleFormat::ESM) {
        const ModuleFormat targetMode = program.getImpliedNodeFormatForEmit(file);
        if (targetMode == ModuleFormat::CommonJS && isNodeModuleKind(moduleKind))
            return true;  // Node.js makes one for every CommonJS module
        if (targetMode == ModuleFormat::ESM)
            return false;
    }
    if (!allowSyntheticDefaultImports)
        return false;
    static const Atom kEsModule = intern("__esModule");
    // Of a declaration file nobody knows whether "__esModule" is set at run time. It is not one of the modules that do when it has
    // no default export, or when that is a mere property.
    if (!file || file->isDeclarationFile) {
        const Symbol* defaultExport = resolveExportByName(moduleSymbol, InternalSymbolName::Default, nullptr, true);
        if (findDeclaration(defaultExport, [](const Node* d) { return isSyntacticDefault(d); }))
            return false;
        return !resolveExportByName(moduleSymbol, kEsModule, nullptr, dontResolveAlias);
    }
    // TypeScript files are written with "__esModule", unless they have "export ="
    if (!isSourceFileJS(file))
        return hasExportAssignmentSymbol(moduleSymbol);
    // JavaScript files with import or export have none
    const bool hasModuleSyntax = file->externalModuleIndicator && file->externalModuleIndicator != file->node;
    return !hasModuleSyntax && !resolveExportByName(moduleSymbol, kEsModule, nullptr, dontResolveAlias);
}

Symbol* Checker::getTargetOfImportClause(Node* node)
{
    // "import source x from": the module is not looked at, x is a value of a type of the library. (The parser sets Identifier.)
    if (node->op == Kind::Identifier) {
        Symbol* source = createSymbol(SymbolFlags::Property, node->name->text);
        getSymbolLinks(source).type = getGlobalAbstractModuleSourceType(/*reportErrors*/ true);
        return source;
    }
    Symbol* moduleSymbol = resolveExternalModuleName(node, node->parent->expression);
    return moduleSymbol ? getTargetOfModuleDefault(moduleSymbol, node, true) : nullptr;
}

/// The default export of a module, for "import x from", "import { default as x } from" and "export { default } from".
Symbol* Checker::getTargetOfModuleDefault(Symbol* moduleSymbol, Node* node, bool dontResolveAlias)
{
    SourceFile* file = fileOfModule(moduleSymbol);
    Node* specifier = getModuleSpecifierForImportOrExport(node);
    Symbol* exportDefaultSymbol = nullptr;
    if (isShorthandAmbientModuleSymbol(moduleSymbol)) {
        exportDefaultSymbol = moduleSymbol;
    } else {
        if (file && isStringLiteralLike(specifier) && supportsModuleExportsExport(moduleKind) &&
            program.getEmitSyntaxForUsageLocation(getSourceFileOfNode(specifier), specifier) == ModuleFormat::CommonJS &&
            program.getImpliedNodeFormatForEmit(file) == ModuleFormat::ESM) {
            // The import becomes a "require" of an ES module, which gives the export "module.exports".
            if (Symbol* moduleExports = resolveExportByName(moduleSymbol, intern("module.exports"), node, dontResolveAlias)) {
                markSymbolOfAliasDeclarationIfTypeOnly(node);
                return moduleExports;
            }
        }
        exportDefaultSymbol = resolveExportByName(moduleSymbol, InternalSymbolName::Default, node, dontResolveAlias);
    }
    if (!specifier)
        return exportDefaultSymbol;

    const bool hasDefaultOnly = isOnlyImportableAsDefault(specifier, moduleSymbol);
    const bool hasSyntheticDefault = canHaveSyntheticDefault(file, moduleSymbol, dontResolveAlias, specifier);
    if (hasSyntheticDefault || hasDefaultOnly) {
        // it wins over a member "default", as in what is written
        Symbol* resolved = resolveExternalModuleSymbol(moduleSymbol, dontResolveAlias);
        if (!resolved)
            resolved = resolveSymbol(moduleSymbol, dontResolveAlias);
        markSymbolOfAliasDeclarationIfTypeOnly(node);
        return resolved;
    }
    if (!exportDefaultSymbol) {
        if (node->is(Kind::ImportClause))
            reportNonDefaultExport(moduleSymbol, node);
        else
            errorNoModuleMemberSymbol(moduleSymbol, moduleSymbol, node, propertyNameOrName(node));
    }
    markSymbolOfAliasDeclarationIfTypeOnly(node);
    return exportDefaultSymbol;
}

void Checker::reportNonDefaultExport(Symbol* moduleSymbol, Node* node)
{
    const SymbolTable* exports = moduleSymbol->exports;
    if (exports && node->symbol && exports->has(node->symbol->escapedName)) {
        error(node, Diagnostics::Module_0_has_no_default_export_Did_you_mean_to_use_import_1_from_0_instead,
              {symbolToString(moduleSymbol), symbolToString(node->symbol)});
        return;
    }
    Diagnostic* diagnostic = error(node->name, Diagnostics::Module_0_has_no_default_export, {symbolToString(moduleSymbol)});
    const Node* defaultExport = findDeclaration(exports ? exports->get(InternalSymbolName::ExportStar) : nullptr, [this](Node* d) {
        if (!d->is(Kind::ExportDeclaration) || !d->expression)
            return false;
        const Symbol* other = resolveExternalModuleName(d, d->expression);
        return other && other->exports && other->exports->has(InternalSymbolName::Default);
    });
    if (defaultExport)
        addRelatedInfo(diagnostic, createDiagnosticForNode(defaultExport, Diagnostics::export_Asterisk_does_not_re_export_a_default));
}

Symbol* Checker::getTargetOfNamespaceImportOrExport(Node* node, Node* moduleSpecifier, bool dontRecursivelyResolve)
{
    if (!moduleSpecifier)
        return nullptr;
    Symbol* immediate = resolveExternalModuleName(node, moduleSpecifier);
    Symbol* resolved = resolveESModuleSymbol(immediate, node, moduleSpecifier, dontRecursivelyResolve);
    markSymbolOfAliasDeclarationIfTypeOnly(node);
    return resolved;
}

/// One symbol for a value and for a type that a module exports under the same name: one by "export =", the other by a namespace.
Symbol* Checker::combineValueAndTypeSymbols(Symbol* valueSymbol, Symbol* typeSymbol)
{
    if (valueSymbol == unknownSymbol && typeSymbol == unknownSymbol)
        return unknownSymbol;
    if (typeSymbol->flags & SymbolFlags::Value)
        return typeSymbol;
    if (valueSymbol->flags & (SymbolFlags::Type | SymbolFlags::Namespace))
        return valueSymbol;
    Symbol* result = createSymbol(valueSymbol->flags | typeSymbol->flags, valueSymbol->escapedName);
    result->declarations = valueSymbol->declarations;
    for (Node* declaration : typeSymbol->declarations)
        if (std::find(result->declarations.begin(), result->declarations.end(), declaration) == result->declarations.end())
            result->declarations.push_back(declaration);
    result->parent = valueSymbol->parent ? valueSymbol->parent : typeSymbol->parent;
    result->valueDeclaration = valueSymbol->valueDeclaration;
    if (typeSymbol->members)
        result->members = arena.make<SymbolTable>(*typeSymbol->members);
    if (valueSymbol->exports)
        result->exports = arena.make<SymbolTable>(*valueSymbol->exports);
    return result;
}

Symbol* Checker::getExportOfModuleByName(Symbol* symbol, Atom name, Node* specifier, bool dontResolveAlias)
{
    if (!(symbol->flags & SymbolFlags::Module))
        return nullptr;
    Symbol* exportSymbol = getExportsOfSymbol(symbol)->get(name);
    Symbol* resolved = resolveSymbol(exportSymbol, dontResolveAlias);
    Node* exportStarDeclaration = nullptr;
    if (const auto* map = getSymbolLinks(symbol).extra().typeOnlyExportStarMap) {
        const auto it = map->find(name);
        exportStarDeclaration = it == map->end() ? nullptr : it->second;
    }
    markSymbolOfAliasDeclarationIfTypeOnly(specifier, exportStarDeclaration);
    return resolved;
}

Symbol* Checker::getPropertyOfVariable(Symbol* symbol, Atom name)
{
    if (!(symbol->flags & SymbolFlags::Variable) || !symbol->valueDeclaration || !symbol->valueDeclaration->type)
        return nullptr;
    return resolveSymbol(getPropertyOfType(getTypeFromTypeNode(symbol->valueDeclaration->type), name));
}

/// What "specifier" (of "import { x }", "export { x } from" or "const { x } = require()") names in the module that the
/// declaration "node" is about.
Symbol* Checker::getExternalModuleMember(Node* node, Node* specifier, bool dontResolveAlias)
{
    Node* moduleSpecifier = node->is(Kind::VariableDeclaration) ? getExternalModuleRequireArgument(node) : node->expression;
    if (!moduleSpecifier)
        return nullptr;
    Symbol* moduleSymbol = resolveExternalModuleName(node, moduleSpecifier);
    Node* name = propertyNameOrName(specifier);
    if (!name->is(Kind::Identifier) && !name->is(Kind::StringLiteral))
        return nullptr;
    const Atom nameText = moduleExportName(name);
    Symbol* targetSymbol = resolveESModuleSymbol(moduleSymbol, specifier, moduleSpecifier, false);
    if (!targetSymbol || (str(nameText).empty() && !name->is(Kind::StringLiteral)))
        return nullptr;
    if (isShorthandAmbientModuleSymbol(moduleSymbol))
        return moduleSymbol;

    // with "export =" it is a member of the type of what is exported, or an export of a namespace merged with it
    const bool hasExportEquals = moduleSymbol->exports && moduleSymbol->exports->has(InternalSymbolName::ExportEquals);
    Symbol* symbolFromVariable = hasExportEquals ? getPropertyOfType(getTypeOfSymbol(targetSymbol), nameText, true)
                                                 : getPropertyOfVariable(targetSymbol, nameText);
    symbolFromVariable = resolveSymbol(symbolFromVariable, dontResolveAlias);
    // (The types that are exported beside "export =" are at the module.)
    Symbol* symbolFromModule =
        getExportOfModuleByName(hasExportEquals ? moduleSymbol : targetSymbol, nameText, specifier, dontResolveAlias);
    const bool isDefault = nameText == InternalSymbolName::Default;
    if (!symbolFromModule && isDefault &&
        (isOnlyImportableAsDefault(moduleSpecifier, moduleSymbol) ||
         canHaveSyntheticDefault(fileOfModule(moduleSymbol), moduleSymbol, dontResolveAlias, moduleSpecifier))) {
        symbolFromModule = resolveExternalModuleSymbol(moduleSymbol, dontResolveAlias);
        if (!symbolFromModule)
            symbolFromModule = resolveSymbol(moduleSymbol, dontResolveAlias);
    }
    Symbol* symbol = !symbolFromModule    ? symbolFromVariable
                     : symbolFromVariable ? combineValueAndTypeSymbols(symbolFromVariable, symbolFromModule)
                                          : symbolFromModule;
    if (isImportOrExportSpecifier(specifier) && !isDefault && isOnlyImportableAsDefault(moduleSpecifier, moduleSymbol))
        error(name, Diagnostics::Named_imports_from_a_JSON_file_into_an_ECMAScript_module_are_not_allowed_when_module_is_set_to_0,
              {moduleKindName(moduleKind)});
    else if (!symbol)
        errorNoModuleMemberSymbol(moduleSymbol, targetSymbol, node, name);
    return symbol;
}

void Checker::errorNoModuleMemberSymbol(Symbol* moduleSymbol, Symbol* targetSymbol, Node* node, Node* name)
{
    const std::string moduleName = getFullyQualifiedName(moduleSymbol, node);
    const std::string declarationName = declarationNameToString(name);
    if (Symbol* suggestion = name->is(Kind::Identifier) ? getSuggestedSymbolForNonexistentModule(name, targetSymbol) : nullptr) {
        const std::string suggestionName = symbolToString(suggestion);
        Diagnostic* diagnostic =
            error(name, Diagnostics::_0_has_no_exported_member_named_1_Did_you_mean_2, {moduleName, declarationName, suggestionName});
        if (suggestion->valueDeclaration)
            addRelatedInfo(diagnostic, createDiagnosticForNode(suggestion->valueDeclaration, Diagnostics::_0_is_declared_here, {suggestionName}));
    } else if (moduleSymbol->exports && moduleSymbol->exports->has(InternalSymbolName::Default)) {
        error(name, Diagnostics::Module_0_has_no_exported_member_1_Did_you_mean_to_use_import_1_from_0_instead, {moduleName, declarationName});
    } else {
        reportNonExportedMember(node, name, declarationName, moduleSymbol, moduleName);
    }
}

void Checker::reportNonExportedMember(Node* node, Node* name, const std::string& declarationName, Symbol* moduleSymbol, const std::string& moduleName)
{
    const Node* container = moduleSymbol->valueDeclaration;
    Symbol* localSymbol = container && container->locals ? container->locals->get(moduleExportName(name)) : nullptr;
    const SymbolTable* exports = moduleSymbol->exports;
    if (!localSymbol) {
        error(name, Diagnostics::Module_0_has_no_exported_member_1, {moduleName, declarationName});
        return;
    }
    if (Symbol* exportedEquals = exports ? exports->get(InternalSymbolName::ExportEquals) : nullptr) {
        if (!getSymbolIfSameReference(exportedEquals, localSymbol))
            error(name, Diagnostics::Module_0_has_no_exported_member_1, {moduleName, declarationName});
        else if (moduleKind >= ModuleKind::ES2015)
            error(name, Diagnostics::_0_can_only_be_imported_by_using_a_default_import, {declarationName});
        else if (isInJSFile(node))
            error(name, Diagnostics::_0_can_only_be_imported_by_using_a_require_call_or_by_using_a_default_import, {declarationName});
        else
            error(name, Diagnostics::_0_can_only_be_imported_by_using_import_1_require_2_or_a_default_import,
                  {declarationName, declarationName, moduleName});
        return;
    }
    Symbol* exportedSymbol = nullptr;
    if (exports)
        for (const auto& entry : *exports)
            if (getSymbolIfSameReference(entry.second, localSymbol)) {
                exportedSymbol = entry.second;
                break;
            }
    Diagnostic* diagnostic =
        exportedSymbol ? error(name, Diagnostics::Module_0_declares_1_locally_but_it_is_exported_as_2,
                               {moduleName, declarationName, symbolToString(exportedSymbol)})
                       : error(name, Diagnostics::Module_0_declares_1_locally_but_it_is_not_exported, {moduleName, declarationName});
    for (const Node* declaration : localSymbol->declarations)
        addRelatedInfo(diagnostic,
                       createDiagnosticForNode(declaration, declaration == localSymbol->declarations.front() ? Diagnostics::_0_is_declared_here
                                                                                                            : Diagnostics::and_here, {declarationName}));
}

Symbol* Checker::getSymbolIfSameReference(Symbol* s1, Symbol* s2)
{
    return getMergedSymbol(resolveSymbol(getMergedSymbol(s1))) == getMergedSymbol(resolveSymbol(getMergedSymbol(s2))) ? s1 : nullptr;
}

Symbol* Checker::getTargetOfImportSpecifier(Node* node)
{
    const Node* name = propertyNameOrName(node);
    if (node->is(Kind::ImportSpecifier) && moduleExportName(name) == InternalSymbolName::Default) {
        Node* specifier = getModuleSpecifierForImportOrExport(node);
        if (Symbol* moduleSymbol = specifier ? resolveExternalModuleName(node, specifier) : nullptr)
            return getTargetOfModuleDefault(moduleSymbol, node, true);
    }
    Node* root = node->is(Kind::BindingElement) ? getRootDeclaration(node) : node->parent->parent->parent;
    Node* commonJSPropertyAccess = getCommonJSPropertyAccess(root);
    Symbol* resolved = getExternalModuleMember(root, commonJSPropertyAccess ? commonJSPropertyAccess : node, true);
    if (commonJSPropertyAccess && resolved && name->is(Kind::Identifier))
        return resolveSymbol(getPropertyOfType(getTypeOfSymbol(resolved), name->text), true);
    markSymbolOfAliasDeclarationIfTypeOnly(node);
    return resolved;
}

Symbol* Checker::getTargetOfExportSpecifier(Node* node, std::uint32_t meaning)
{
    Node* name = propertyNameOrName(node);
    Node* specifier = getModuleSpecifierForImportOrExport(node);
    if (specifier && moduleExportName(name) == InternalSymbolName::Default)
        if (Symbol* moduleSymbol = resolveExternalModuleName(node, specifier))
            return getTargetOfModuleDefault(moduleSymbol, node, true);
    Symbol* resolved = specifier ? getExternalModuleMember(node->parent->parent, node, true)
                       : name->is(Kind::StringLiteral) ? nullptr  // "export { 'x' }" is an error of the grammar
                                                       : resolveEntityName(name, meaning, false, true);
    markSymbolOfAliasDeclarationIfTypeOnly(node);
    return resolved;
}

// ------------------------------------------------------------------ module names ---

Symbol* Checker::tryFindAmbientModule(std::string_view moduleName, bool withAugmentations)
{
    if (isExternalModuleNameRelative(moduleName))
        return nullptr;
    const Atom key = intern("\"" + std::string(moduleName) + "\"");
    if (withAugmentations)
        return getMergedSymbol(getSymbol(globals, key, SymbolFlags::ValueModule));
    return getSymbol(globals, key, SymbolFlags::ValueModule);
}

Symbol* Checker::resolveExternalModuleName(const Node* location, Node* moduleReference, bool ignoreErrors)
{
    if (!isStringLiteralLike(moduleReference))
        return nullptr;
    const Message* message = nullptr;
    if (!ignoreErrors) {
        message = &Diagnostics::Cannot_find_module_0_or_its_corresponding_type_declarations;
        if (isSideEffectImport(moduleReference))
            message = &Diagnostics::Cannot_find_module_or_type_declarations_for_side_effect_import_of_0;
        else if (isNodeCoreModule(str(moduleReference->text)))
            message = std::find(options.types.begin(), options.types.end(), "*") != options.types.end()
                          ? &Diagnostics::Cannot_find_name_0_Do_you_need_to_install_type_definitions_for_node_Try_npm_i_save_dev_types_Slashnode
                          : &Diagnostics::Cannot_find_name_0_Do_you_need_to_install_type_definitions_for_node_Try_npm_i_save_dev_types_Slashnode_and_then_add_node_to_the_types_field_in_your_tsconfig;
    }
    return resolveExternalModule(location, str(moduleReference->text), message, ignoreErrors ? nullptr : moduleReference);
}

/// The type of the attributes of the import that "specifier" is in: of its "with" clause, or of "with" in the second argument
/// of "import()".
Type* Checker::getImportAttributesTypeOfSpecifier(const Node* specifier)
{
    const Node* parent = specifier ? specifier->parent : nullptr;
    if (!parent)
        return emptyTypeLiteralType;
    if (parent->is(Kind::LiteralType) && parent->parent->is(Kind::ImportType))
        parent = parent->parent;
    if (parent->is(Kind::ImportDeclaration) || parent->is(Kind::ExportDeclaration) || parent->is(Kind::ImportType))
        return parent->initializer ? getTypeFromImportAttributes(parent->initializer) : emptyTypeLiteralType;
    Type* const type = isImportCall(parent) && parent->list.size() > 1
                           ? getTypeOfPropertyOfType(checkExpressionCached(parent->list[1]), intern("with"))
                           : nullptr;
    return type ? type : emptyTypeLiteralType;
}

/// The best "declare module "*.x"" for a module name. With "attributesType": of those that have attributes, and that the
/// import has all of; the one with the most of them comes first. Without: of those that have none. After that the longest
/// text before the "*" counts, and the first in the program.
const Checker::PatternAmbientModule* Checker::findPatternAmbientModule(std::string_view moduleReference, Type* attributesType)
{
    const PatternAmbientModule* best = nullptr;
    std::size_t bestCount = 0;
    for (const PatternAmbientModule& module : patternAmbientModules_) {
        if ((module.attributes != nullptr) != (attributesType != nullptr) || moduleReference.size() < module.prefix.size() + module.suffix.size() ||
            moduleReference.substr(0, module.prefix.size()) != module.prefix || !endsWith(moduleReference, module.suffix))
            continue;
        if (module.attributes && !isTypeAssignableTo(attributesType, getTypeFromTypeNode(module.attributes)))
            continue;
        const std::size_t count = module.attributes ? module.attributes->list.size() : 0;
        if (!best || count > bestCount || (count == bestCount && module.prefix.size() > best->prefix.size())) {
            best = &module;
            bestCount = count;
        }
    }
    return best;
}

/// The symbol of the module that "moduleReference" names at "location". "errorNode" null: no errors at all;
/// "moduleNotFoundError" null: none about a module that is not there.
Symbol* Checker::resolveExternalModule(const Node* location, std::string_view moduleReference, const Message* moduleNotFoundError, Node* errorNode,
                                       bool isForAugmentation)
{
    if (errorNode && moduleReference.substr(0, 7) == "@types/")
        error(errorNode, Diagnostics::Cannot_import_type_declaration_files_Consider_importing_0_instead_of_1,
              {moduleReference.substr(7), moduleReference});

    const Node* contextSpecifier = getContextSpecifier(location);
    // A pattern with the attributes of the import comes before everything else, a file too. (An augmentation has none.)
    const PatternAmbientModule* patternWithAttributes = nullptr;
    if (!isForAugmentation && std::any_of(patternAmbientModules_.begin(), patternAmbientModules_.end(),
                                          [](const PatternAmbientModule& module) { return module.attributes != nullptr; }))
        patternWithAttributes = findPatternAmbientModule(moduleReference, getImportAttributesTypeOfSpecifier(contextSpecifier));

    if (!patternWithAttributes)
        if (Symbol* ambientModule = tryFindAmbientModule(moduleReference, true))
            return ambientModule;

    SourceFile* currentSourceFile = getSourceFileOfNode(location);
    const ModuleFormat mode = isStringLiteralLike(contextSpecifier) ? program.getModeForUsageLocation(currentSourceFile, contextSpecifier)
                              : importSyntaxAffectsModuleResolution(options) ? program.getImpliedNodeFormatForEmit(currentSourceFile)
                                                                             : ModuleFormat::None;
    const ResolvedModule* resolution = program.getResolvedModule(currentSourceFile, moduleReference, mode);
    const ResolvedModule* resolvedModule = resolution && !resolution->resolvedFileName.empty() ? resolution : nullptr;
    const Message* resolutionDiagnostic = errorNode && resolvedModule ? resolvedModule->resolutionDiagnostic : nullptr;
    const SourceFile* sourceFile = resolvedModule && (!resolutionDiagnostic ||
                                                      resolutionDiagnostic->code == Diagnostics::Module_0_was_resolved_to_1_but_jsx_is_not_set.code)
                                       ? resolvedModule->file
                                       : nullptr;
    const auto isImportCallAround = [location] { return findAncestor(location, [](Node* n) { return isImportCall(n); }) != nullptr; };

    if (sourceFile) {
        if (resolutionDiagnostic)
            error(errorNode, *resolutionDiagnostic, {moduleReference, resolvedModule->resolvedFileName});

        const std::string_view tsExtension = tryExtractTSExtension(moduleReference);
        const bool allowsTsExtensions = isTrue(options.allowImportingTsExtensions) || isTrue(options.rewriteRelativeImportExtensions);
        const auto importOrExport = [location]() -> const Node* {
            const Node* importDeclaration = findAncestorKind(location, Kind::ImportDeclaration);
            if (importDeclaration && importDeclaration->body)
                return importDeclaration->body;
            return findAncestor(location, [](Node* n) { return n->is(Kind::ImportEqualsDeclaration) || n->is(Kind::ExportDeclaration); });
        };
        if (resolvedModule->resolvedUsingTsExtension && isDeclarationFileName(moduleReference)) {
            const Node* declaration = importOrExport();
            if (errorNode && ((declaration && !isTypeOnly(declaration)) || isImportCallAround())) {
                // the file to import instead: with an extension where ES modules need one
                std::string source(moduleReference.substr(0, moduleReference.size() - tsExtension.size()));
                const bool isNonNodeESM = moduleKind >= ModuleKind::ES2015 && moduleKind <= ModuleKind::ESNext;
                if (isNonNodeESM || mode == ModuleFormat::ESM) {
                    source += tsExtension == ".mts" || tsExtension == ".d.mts"   ? allowsTsExtensions ? ".mts" : ".mjs"
                              : tsExtension == ".cts" || tsExtension == ".d.cts" ? allowsTsExtensions ? ".cts" : ".cjs"
                              : allowsTsExtensions                               ? ".ts"
                                                                                 : ".js";
                }
                error(errorNode, Diagnostics::A_declaration_file_cannot_be_imported_without_import_type_Did_you_mean_to_import_an_implementation_file_0_instead,
                      {source});
            }
        } else if (resolvedModule->resolvedUsingTsExtension && !allowsTsExtensions && !isDeclarationFileName(currentSourceFile->fileName)) {
            const Node* declaration = importOrExport();
            if (errorNode && !isSideEffectImport(errorNode) && !(declaration && isTypeOnly(declaration)) &&
                !findAncestorKind(location, Kind::ImportType)) {
                // In "#/a.ts.x" for "#/*.x" it is not at the end.
                std::string_view inside = tsExtension;
                for (const std::string_view extension : {".cts", ".mts", ".tsx", ".ts"})
                    if (inside.empty() && moduleReference.find(extension) != std::string_view::npos)
                        inside = extension;
                if (!inside.empty())
                    error(errorNode, Diagnostics::An_import_path_can_only_end_with_a_0_extension_when_allowImportingTsExtensions_is_enabled, {inside});
            }
        } else if (errorNode && isTrue(options.rewriteRelativeImportExtensions) && !(location->flags & NodeFlags::Ambient) &&
                   !isDeclarationFileName(moduleReference) && !location->is(Kind::ImportType) && !isPartOfTypeOnlyImportOrExportDeclaration(location)) {
            const bool shouldRewrite = pathIsRelative(moduleReference) && !tsExtension.empty();
            if (!resolvedModule->resolvedUsingTsExtension && shouldRewrite) {
                const std::string path = getRelativePathFromDirectory(getDirectoryPath(currentSourceFile->fileName), resolvedModule->resolvedFileName,
                                                                      program.useCaseSensitiveFileNames);
                error(errorNode, Diagnostics::This_relative_import_path_is_unsafe_to_rewrite_because_it_looks_like_a_file_name_but_actually_resolves_to_0,
                      {pathIsRelative(path) ? path : "./" + path});
            } else if (resolvedModule->resolvedUsingTsExtension && !shouldRewrite && !sourceFile->isDeclarationFile &&
                     !program.isSourceFileFromExternalLibrary(sourceFile))
                error(errorNode,
                      Diagnostics::This_import_uses_a_0_extension_to_resolve_to_an_input_TypeScript_file_but_will_not_be_rewritten_during_emit_because_it_is_not_a_relative_path,
                      {moduleReference.substr(std::min(moduleReference.rfind('.'), moduleReference.size()))});
        }

        if (patternWithAttributes)
            return getMergedSymbol(patternWithAttributes->symbol);
        Symbol* fileSymbol = sourceFile->node->symbol;
        if (!fileSymbol) {
            if (errorNode && moduleNotFoundError && !isSideEffectImport(errorNode))
                error(errorNode, Diagnostics::File_0_is_not_a_module, {resolvedModule->resolvedFileName});
            return nullptr;
        }
        if (errorNode && (moduleKind == ModuleKind::Node16 || moduleKind == ModuleKind::Node18) &&
            sourceFile->impliedNodeFormat == ModuleFormat::ESM) {
            const bool isImportEquals = findAncestorKind(location, Kind::ImportEqualsDeclaration) != nullptr;
            const bool isSyncImport = (currentSourceFile->impliedNodeFormat == ModuleFormat::CommonJS && !isImportCallAround()) || isImportEquals;
            const Node* overrideHost = findAncestor(location, [](Node* n) {
                return n->is(Kind::ImportType) || n->is(Kind::ExportDeclaration) || n->is(Kind::ImportDeclaration);
            });
            // "resolution-mode" lets types through
            if (isSyncImport && !hasResolutionModeOverride(overrideHost)) {
                if (isImportEquals) {
                    error(errorNode,
                          Diagnostics::Module_0_cannot_be_imported_using_this_construct_The_specifier_only_resolves_to_an_ES_module_which_cannot_be_imported_with_require_Use_an_ECMAScript_import_instead,
                          {moduleReference});
                } else {
                    const Message& message =
                        overrideHost && overrideHost->is(Kind::ImportDeclaration) && overrideHost->body && isTypeOnly(overrideHost->body)
                            ? Diagnostics::Type_only_import_of_an_ECMAScript_module_from_a_CommonJS_module_must_have_a_resolution_mode_attribute
                        : overrideHost && overrideHost->is(Kind::ImportType)
                            ? Diagnostics::Type_import_of_an_ECMAScript_module_from_a_CommonJS_module_must_have_a_resolution_mode_attribute
                            : Diagnostics::The_current_file_is_a_CommonJS_module_whose_imports_will_produce_require_calls_however_the_referenced_file_is_an_ECMAScript_module_and_cannot_be_imported_with_require_Consider_writing_a_dynamic_import_0_call_instead;
                    addDiagnostic(createDiagnosticForNodeFromMessageChain(
                        errorNode, chainDiagnosticMessages(createModeMismatchDetails(currentSourceFile), message, {moduleReference})));
                }
            }
        }
        return getMergedSymbol(fileSymbol);  // with all its augmentations
    }

    if (patternWithAttributes)
        return getMergedSymbol(patternWithAttributes->symbol);
    if (const PatternAmbientModule* pattern = findPatternAmbientModule(moduleReference, nullptr)) {
        // An augmentation of this very name is kept apart, because the pattern itself must not have its exports.
        const auto augmentation = patternAmbientModuleAugmentations_.find(std::string(moduleReference));
        return getMergedSymbol(augmentation == patternAmbientModuleAugmentations_.end() ? pattern->symbol : augmentation->second);
    }
    if (!errorNode)
        return nullptr;

    if (moduleNotFoundError && resolvedModule && !resolvedModule->unbuiltOutput.empty()) {
        error(errorNode, Diagnostics::Output_file_0_has_not_been_built_from_source_file_1,
              {resolvedModule->unbuiltOutput, resolvedModule->resolvedFileName});
        return nullptr;
    }
    // a module without types
    const bool isUntyped = resolutionDiagnostic
                               ? resolutionDiagnostic->code == Diagnostics::Could_not_find_a_declaration_file_for_module_0_1_implicitly_has_an_any_type.code
                               : resolvedModule && !resolutionExtensionIsTSOrJson(resolvedModule->extension);
    if (isUntyped) {
        if (isForAugmentation)
            error(errorNode, Diagnostics::Invalid_module_name_in_augmentation_Module_0_resolves_to_an_untyped_module_at_1_which_cannot_be_augmented,
                  {moduleReference, resolvedModule->resolvedFileName});
        else
            errorOnImplicitAnyModule(noImplicitAny && moduleNotFoundError, errorNode, *resolvedModule, moduleReference);
        return nullptr;
    }
    if (!moduleNotFoundError)
        return nullptr;

    if (resolutionDiagnostic) {
        error(errorNode, *resolutionDiagnostic, {moduleReference, resolvedModule->resolvedFileName});
        return nullptr;
    }
    const ModuleResolutionKind resolutionKind = getEmitModuleResolutionKind(options);
    const bool isNode16OrNext = resolutionKind == ModuleResolutionKind::Node16 || resolutionKind == ModuleResolutionKind::NodeNext;
    if (!getResolveJsonModule(options) && endsWith(moduleReference, ".json") && resolutionKind != ModuleResolutionKind::Classic &&
        moduleKind != ModuleKind::None && moduleKind != ModuleKind::System && moduleKind != ModuleKind::UMD) {
        error(errorNode, Diagnostics::Cannot_find_module_0_Consider_using_resolveJsonModule_to_import_module_with_json_extension, {moduleReference});
    } else if (mode == ModuleFormat::ESM && isNode16OrNext && pathIsRelative(moduleReference) &&
               getBaseFileName(moduleReference).find('.') == std::string_view::npos) {
        // "./x" in an ES module: is there a file that was meant?
        const std::pair<const char*, const char*> suggestedExtensions[] = {
            {".mts", ".mjs"}, {".ts", ".js"}, {".cts", ".cjs"}, {".mjs", ".mjs"}, {".js", ".js"}, {".cjs", ".cjs"},
            {".tsx", options.jsx == JsxEmit::Preserve ? ".jsx" : ".js"}, {".jsx", ".jsx"}, {".json", ".json"}};
        const std::string absolute = normalizePath(combinePaths(getDirectoryPath(currentSourceFile->path), moduleReference));
        const auto* found = std::find_if(std::begin(suggestedExtensions), std::end(suggestedExtensions),
                                         [&](const auto& extension) { return program.fileExists(absolute + extension.first); });
        if (found != std::end(suggestedExtensions))
            error(errorNode,
                  Diagnostics::Relative_import_paths_need_explicit_file_extensions_in_ECMAScript_imports_when_moduleResolution_is_node16_or_nodenext_Did_you_mean_0,
                  {std::string(moduleReference) + found->second});
        else
            error(errorNode,
                  Diagnostics::Relative_import_paths_need_explicit_file_extensions_in_ECMAScript_imports_when_moduleResolution_is_node16_or_nodenext_Consider_adding_an_extension_to_the_import_path);
    } else if (resolution && !resolution->alternateResult.empty()) {
        const DiagnosticMessageChain* details = createModuleNotFoundChain(*resolution, moduleReference, std::string(moduleReference));
        addDiagnostic(createDiagnosticForNodeFromMessageChain(errorNode, chainDiagnosticMessages(details, *moduleNotFoundError, {moduleReference})));
    } else {
        error(errorNode, *moduleNotFoundError, {moduleReference});
    }
    return nullptr;
}

void Checker::errorOnImplicitAnyModule(bool isError, Node* errorNode, const ResolvedModule& resolvedModule, std::string_view moduleReference)
{
    if (!isError || isSideEffectImport(errorNode))
        return;
    const DiagnosticMessageChain* details = nullptr;
    if (!isExternalModuleNameRelative(moduleReference) && !resolvedModule.packageName.empty())
        details = createModuleNotFoundChain(resolvedModule, moduleReference, resolvedModule.packageName);
    addDiagnostic(createDiagnosticForNodeFromMessageChain(
        errorNode, chainDiagnosticMessages(details, Diagnostics::Could_not_find_a_declaration_file_for_module_0_1_implicitly_has_an_any_type,
                                           {moduleReference, resolvedModule.resolvedFileName})));
}

/// What can be done about a package without types.
DiagnosticMessageChain* Checker::createModuleNotFoundChain(const ResolvedModule& resolvedModule, std::string_view moduleReference,
                                                           const std::string& packageName)
{
    const std::string typesName = mangleScopedPackageName(packageName);
    if (!resolvedModule.alternateResult.empty()) {
        const bool isTypesPackage = resolvedModule.alternateResult.find("/node_modules/@types/") != std::string::npos;
        return chainDiagnosticMessages(
            nullptr,
            Diagnostics::There_are_types_at_0_but_this_result_could_not_be_resolved_when_respecting_package_json_exports_The_1_library_may_need_to_update_its_package_json_or_typings,
            {resolvedModule.alternateResult, isTypesPackage ? "@types/" + typesName : packageName});
    }
    if (program.typesPackageExists(packageName))
        return chainDiagnosticMessages(
            nullptr,
            Diagnostics::If_the_0_package_actually_exposes_this_module_consider_sending_a_pull_request_to_amend_https_Colon_Slash_Slashgithub_com_SlashDefinitelyTyped_SlashDefinitelyTyped_Slashtree_Slashmaster_Slashtypes_Slash_1,
            {packageName, typesName});
    if (program.packageBundlesTypes(packageName))
        return chainDiagnosticMessages(
            nullptr, Diagnostics::If_the_0_package_actually_exposes_this_module_try_adding_a_new_declaration_d_ts_file_containing_declare_module_1,
            {packageName, moduleReference});
    return chainDiagnosticMessages(
        nullptr, Diagnostics::Try_npm_i_save_dev_types_Slash_1_if_it_exists_or_add_a_new_declaration_d_ts_file_containing_declare_module_0,
        {moduleReference, typesName});
}

/// How a CommonJS file becomes an ES module. Null for a file whose extension decides.
DiagnosticMessageChain* Checker::createModeMismatchDetails(const SourceFile* file)
{
    const std::string_view name = file->fileName;
    const char* targetExtension = nullptr;
    if (file->isDeclarationFile || endsWith(name, ".mts") || endsWith(name, ".cts") || endsWith(name, ".mjs") || endsWith(name, ".cjs"))
        return nullptr;
    if (endsWith(name, ".ts"))
        targetExtension = ".mts";
    else if (endsWith(name, ".js"))
        targetExtension = ".mjs";
    else if (!endsWith(name, ".tsx") && !endsWith(name, ".jsx"))
        return nullptr;
    if (!file->packageJsonScope.empty() && file->packageJsonType.empty()) {
        if (targetExtension)
            return chainDiagnosticMessages(
                nullptr, Diagnostics::To_convert_this_file_to_an_ECMAScript_module_change_its_file_extension_to_0_or_add_the_field_type_Colon_module_to_1,
                {targetExtension, file->packageJsonScope});
        return chainDiagnosticMessages(nullptr, Diagnostics::To_convert_this_file_to_an_ECMAScript_module_add_the_field_type_Colon_module_to_0,
                                       {file->packageJsonScope});
    }
    if (targetExtension)
        return chainDiagnosticMessages(
            nullptr,
            Diagnostics::To_convert_this_file_to_an_ECMAScript_module_change_its_file_extension_to_0_or_create_a_local_package_json_file_with_type_Colon_module,
            {targetExtension});
    return chainDiagnosticMessages(nullptr,
                                   Diagnostics::To_convert_this_file_to_an_ECMAScript_module_create_a_local_package_json_file_with_type_Colon_module);
}

// ------------------------------------------------------------------ what a module exports ---

bool Checker::hasExportAssignmentSymbol(Symbol* moduleSymbol)
{
    return moduleSymbol->exports && moduleSymbol->exports->has(InternalSymbolName::ExportEquals);
}

/// What "export =" of a module stands for, or the module itself.
Symbol* Checker::resolveExternalModuleSymbol(Symbol* moduleSymbol, bool dontResolveAlias)
{
    if (!moduleSymbol || !moduleSymbol->exports)
        return moduleSymbol;
    Symbol* exportEquals = resolveSymbol(moduleSymbol->exports->get(InternalSymbolName::ExportEquals), dontResolveAlias);
    return exportEquals ? getMergedSymbol(exportEquals) : moduleSymbol;
}

/// What "import * as x" and "import()" give: the module, but with a "default" when "export =" gives something else than a
/// module, and never something that can be called.
Symbol* Checker::resolveESModuleSymbol(Symbol* moduleSymbol, Node* node, Node* moduleSpecifier, bool dontRecursivelyResolve)
{
    Symbol* symbol = resolveExternalModuleSymbol(moduleSymbol, true);
    if (dontRecursivelyResolve || !symbol)
        return symbol;
    if (isNonLocalAlias(symbol)) {
        Symbol* const source = getSymbolOfDeclaration(node);
        symbol = source ? resolveIndirectionAlias(source, symbol) : resolveAlias(symbol);
    }
    Node* referenceParent = moduleSpecifier->parent;
    Node* namespaceImport = referenceParent->is(Kind::ImportDeclaration) ? getNamespaceDeclarationNode(referenceParent) : nullptr;
    if (!namespaceImport && !isImportCall(referenceParent))
        return symbol;
    Node* reference = namespaceImport ? referenceParent->expression : referenceParent->list[0];
    Type* type = getTypeOfSymbol(symbol);
    if (Type* defaultOnlyType = getTypeWithSyntheticDefaultOnly(type, symbol, moduleSymbol, reference))
        return cloneTypeAsModuleType(symbol, defaultOnlyType, referenceParent);

    SourceFile* targetFile = fileOfModule(moduleSymbol);
    const ModuleFormat usageMode =
        isStringLiteralLike(reference) ? program.getEmitSyntaxForUsageLocation(getSourceFileOfNode(reference), reference) : ModuleFormat::None;
    const ModuleFormat targetMode = targetFile ? program.getImpliedNodeFormatForEmit(targetFile) : ModuleFormat::None;
    if (namespaceImport && supportsModuleExportsExport(moduleKind) && usageMode == ModuleFormat::CommonJS && targetMode == ModuleFormat::ESM) {
        if (Symbol* moduleExports = getExportOfModuleByName(symbol, intern("module.exports"), namespaceImport, true))
            return hasSignatures(type) ? cloneTypeAsModuleType(moduleExports, type, referenceParent) : moduleExports;
    }
    const bool isEsmCjsRef = usageMode == ModuleFormat::ESM && targetMode == ModuleFormat::CommonJS;
    if (hasSignatures(type) || getPropertyOfType(type, InternalSymbolName::Default, true) || isEsmCjsRef) {
        Type* moduleType = type->flags & TypeFlags::StructuredType ? getTypeWithSyntheticDefaultImportType(type, symbol, moduleSymbol, reference)
                                                                   : createDefaultPropertyWrapperForModule(symbol, symbol->parent);
        return cloneTypeAsModuleType(symbol, moduleType, referenceParent);
    }
    return symbol;
}

bool Checker::hasSignatures(Type* type)
{
    return !getSignaturesOfStructuredType(type, SignatureKind::Call).empty() || !getSignaturesOfStructuredType(type, SignatureKind::Construct).empty();
}

/// A copy of "symbol" with the members of "moduleType", but without its signatures.
Symbol* Checker::cloneTypeAsModuleType(Symbol* symbol, Type* moduleType, Node* referenceParent)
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
    getSymbolLinks(result).target = symbol;
    originatingImports_[result] = referenceParent;
    const ResolvedMembers* resolved = resolveStructuredTypeMembers(moduleType);
    getSymbolLinks(result).type = createAnonymousType(result, resolved->members, {}, {}, resolved->indexInfos);
    return result;
}

Node* Checker::getOriginatingImport(Symbol* symbol) const
{
    const auto it = originatingImports_.find(symbol);
    return it == originatingImports_.end() ? nullptr : it->second;
}

Type* Checker::createDefaultPropertyWrapperForModule(Symbol* symbol, Symbol* originalSymbol, Symbol* anonymousSymbol)
{
    Symbol* defaultSymbol = createSymbol(SymbolFlags::Alias, InternalSymbolName::Default);
    defaultSymbol->parent = originalSymbol;
    SymbolLinks& links = getSymbolLinks(defaultSymbol);
    links.setNameType(getStringLiteralType("default"));
    links.writeExtra().aliasTarget = resolveSymbol(symbol);
    SymbolTable* members = createSymbolTable();
    members->set(InternalSymbolName::Default, defaultSymbol);
    return createAnonymousType(anonymousSymbol, members, {}, {}, {});
}

/// "{ default: <the module> }" for a JSON module that an ES module imports in Node.js; null for all others.
Type* Checker::getTypeWithSyntheticDefaultOnly(Type* type, Symbol* symbol, Symbol* originalSymbol, Node* moduleSpecifier)
{
    if (!type || type == errorType || !isOnlyImportableAsDefault(moduleSpecifier, nullptr))
        return nullptr;
    Type*& defaultOnlyType = defaultOnlyTypes_[type];
    if (!defaultOnlyType)
        defaultOnlyType = createDefaultPropertyWrapperForModule(symbol, originalSymbol);
    return defaultOnlyType;
}

/// The type of a module with "default" added when it can have one that is not written.
Type* Checker::getTypeWithSyntheticDefaultImportType(Type* type, Symbol* symbol, Symbol* originalSymbol, Node* moduleSpecifier)
{
    if (!allowSyntheticDefaultImports || !type || type == errorType)
        return type;
    const auto known = syntheticDefaultTypes_.find(type);
    if (known != syntheticDefaultTypes_.end())
        return known->second;
    Type* result = type;
    if (canHaveSyntheticDefault(fileOfModule(originalSymbol), originalSymbol, false, moduleSpecifier)) {
        Symbol* anonymousSymbol = createSymbol(SymbolFlags::TypeLiteral, InternalSymbolName::Type);
        Type* defaultContainingObject = createDefaultPropertyWrapperForModule(symbol, originalSymbol, anonymousSymbol);
        getSymbolLinks(anonymousSymbol).type = defaultContainingObject;
        result = isValidSpreadType(type) ? getSpreadType(type, defaultContainingObject, anonymousSymbol, 0, false) : defaultContainingObject;
    }
    return syntheticDefaultTypes_[type] = result;
}

/// For an import type: notes the symbol it names, without aliases, in "links". The answer is the symbol to take the type of:
/// for "typeof import('x').y" the alias itself, because its type is kept there.
Symbol* Checker::resolveImportSymbolType(Node* node, NodeLinks& links, Symbol* symbol, std::uint32_t meaning)
{
    (void)node;
    links.resolvedSymbol = resolveSymbol(symbol);
    return meaning == SymbolFlags::Value ? symbol : links.resolvedSymbol;
}

SymbolTable* Checker::getExportsOfSymbol(Symbol* symbol)
{
    if (symbol->flags & SymbolFlags::LateBindingContainer)
        return getResolvedMembersOrExportsOfSymbol(symbol, true);
    if (symbol->flags & SymbolFlags::Module)
        return getExportsOfModule(symbol);
    return symbol->exports ? symbol->exports : emptySymbols;
}

SymbolTable* Checker::getExportsOfModule(Symbol* moduleSymbol)
{
    if (SymbolTable* exports = getSymbolLinks(moduleSymbol).extra().resolvedExports)
        return exports;
    SymbolTable* exports = getExportsOfModuleWorker(moduleSymbol);
    return getSymbolLinks(moduleSymbol).writeExtra().resolvedExports = exports;
}

/// The state of one getExportsOfModuleWorker.
struct Checker::ExportsOfModule
{
    SymbolVec visited;
    std::unordered_map<Atom, Node*>* typeOnlyExportStarMap = nullptr;
    std::unordered_set<Atom> nonTypeOnlyNames;
};

/// The exports with those of "export *". Notes in the links which of them come through "export type *" only.
SymbolTable* Checker::getExportsOfModuleWorker(Symbol* moduleSymbol)
{
    ExportsOfModule state;
    SymbolTable* exports = visitExportsOfModule(state, resolveExternalModuleSymbol(moduleSymbol), nullptr, false);
    if (hasExportAssignmentSymbol(moduleSymbol) && moduleSymbol->exports->size() > 1) {
        // The types that are exported beside "export =".
        if (!exports)
            exports = createSymbolTable();
        for (const auto& entry : *moduleSymbol->exports) {
            if (entry.first == InternalSymbolName::ExportEquals || entry.first == InternalSymbolName::ExportStar || exports->has(entry.first))
                continue;
            const std::uint32_t flags = getSymbolFlags(entry.second);
            if ((flags & (SymbolFlags::Type | SymbolFlags::Namespace)) && !(flags & SymbolFlags::Value))
                exports->set(entry.first, entry.second);
        }
    }
    if (state.typeOnlyExportStarMap)
        for (const Atom name : state.nonTypeOnlyNames)
            state.typeOnlyExportStarMap->erase(name);
    getSymbolLinks(moduleSymbol).writeExtra().typeOnlyExportStarMap = state.typeOnlyExportStarMap;
    return exports ? exports : emptySymbols;
}

/// Modules may export each other with "export *"; each is visited once. Null: nothing new.
SymbolTable* Checker::visitExportsOfModule(ExportsOfModule& state, Symbol* symbol, Node* exportStar, bool isTypeOnlyVisit)
{
    // before the question whether the module was visited: that may have been through an "export type *"
    if (!isTypeOnlyVisit && symbol && symbol->exports)
        for (const auto& entry : *symbol->exports)
            state.nonTypeOnlyNames.insert(entry.first);
    if (!symbol || !symbol->exports || std::find(state.visited.begin(), state.visited.end(), symbol) != state.visited.end())
        return nullptr;
    state.visited.push_back(symbol);
    SymbolTable* symbols = arena.make<SymbolTable>(*symbol->exports);

    if (const Symbol* exportStars = symbol->exports->get(InternalSymbolName::ExportStar)) {
        struct Collision
        {
            Atom name;
            std::string specifierText;
            PoolVector<Node*> exportsWithDuplicate;
        };
        std::vector<Collision> collisions;  // in the order the names came
        std::unordered_map<Atom, std::size_t> collisionOfName;
        SymbolTable* nestedSymbols = createSymbolTable();
        for (Node* node : exportStars->declarations) {
            Symbol* resolvedModule = node->expression ? resolveExternalModuleName(node, node->expression) : nullptr;
            const SymbolTable* exported = visitExportsOfModule(state, resolvedModule, node, isTypeOnlyVisit || isTypeOnly(node));
            if (!exported)
                continue;
            for (const auto& entry : *exported) {
                if (entry.first == InternalSymbolName::Default)
                    continue;
                Symbol* targetSymbol = nestedSymbols->get(entry.first);
                if (!targetSymbol) {
                    nestedSymbols->set(entry.first, entry.second);
                    collisionOfName.emplace(entry.first, collisions.size());
                    collisions.push_back({entry.first, std::string(getTextOfNode(node->expression)), {}});
                } else if (resolveSymbol(targetSymbol) != resolveSymbol(entry.second)) {
                    collisions[collisionOfName[entry.first]].exportsWithDuplicate.push_back(node);
                }
            }
        }
        for (const Collision& collision : collisions) {
            // an export of the module itself wins, and then there is no question
            if (collision.name == InternalSymbolName::ExportEquals || symbols->has(collision.name))
                continue;
            for (const Node* node : collision.exportsWithDuplicate)
                error(node, Diagnostics::Module_0_has_already_exported_a_member_named_1_Consider_explicitly_re_exporting_to_resolve_the_ambiguity,
                      {collision.specifierText, collision.name});
        }
        for (const auto& entry : *nestedSymbols)
            if (!symbols->has(entry.first))
                symbols->set(entry.first, entry.second);
    }
    if (exportStar && isTypeOnly(exportStar)) {
        if (!state.typeOnlyExportStarMap)
            state.typeOnlyExportStarMap = arena.make<std::unordered_map<Atom, Node*>>();
        for (const auto& entry : *symbols)
            (*state.typeOnlyExportStarMap)[entry.first] = exportStar;
    }
    return symbols;
}

SymbolVec Checker::getExportsOfModuleAsArray(Symbol* moduleSymbol)
{
    SymbolVec result;
    for (const auto& entry : *getExportsOfModule(moduleSymbol))
        if (!isReservedMemberName(entry.first))
            result.push_back(entry.second);
    return result;
}

// ------------------------------------------------------------------ global types ---

namespace {

/// The places of deferredGlobalTypes_ and of deferredGlobalSymbols_.
enum TypeSlot
{
    kPromise, kPromiseLike, kPromiseConstructorLike, kAsyncIterable, kAsyncIterator, kAsyncIterableIterator, kAsyncIteratorObject,
    kAsyncGenerator, kIterable, kIterator, kIterableIterator, kIteratorObject, kGenerator, kIteratorYieldResult, kIteratorReturnResult,
    kDisposable, kAsyncDisposable, kTypedPropertyDescriptor, kTemplateStringsArray, kImportMeta, kImportMetaExpression, kImportCallOptions,
    kImportAttributes, kClassDecoratorContext, kClassMethodDecoratorContext, kClassGetterDecoratorContext, kClassSetterDecoratorContext,
    kClassAccessorDecoratorContext, kClassAccessorDecoratorTarget, kClassAccessorDecoratorResult, kClassFieldDecoratorContext, kESSymbol, kBigInt,
    kAbstractModuleSource, kTypeSlots
};
enum SymbolSlot
{
    kPromiseConstructorSymbol, kESSymbolConstructorSymbol, kESSymbolConstructorTypeSymbol, kNaNSymbol, kAwaitedSymbol, kNoInferSymbol, kOmitSymbol,
    kExtractSymbol, kRecordSymbol, kSymbolSlots
};

Node* getTypeDeclaration(const Symbol* symbol)
{
    return findDeclaration(symbol, [](const Node* d) {
        return d->is(Kind::ClassDeclaration) || d->is(Kind::InterfaceDeclaration) || d->is(Kind::TypeAliasDeclaration) || d->is(Kind::EnumDeclaration);
    });
}

}  // namespace

Symbol* Checker::getGlobalSymbol(Atom name, std::uint32_t meaning, const Message* diagnostic)
{
    return resolveName(nullptr, name, meaning, diagnostic, false);
}

Symbol* Checker::getGlobalValueSymbol(const char* name, bool reportErrors)
{
    return getGlobalSymbol(intern(name), SymbolFlags::Value, reportErrors ? &Diagnostics::Cannot_find_global_value_0 : nullptr);
}

Symbol* Checker::getGlobalTypeSymbol(const char* name, bool reportErrors)
{
    return getGlobalSymbol(intern(name), SymbolFlags::Type, reportErrors ? &Diagnostics::Cannot_find_global_type_0 : nullptr);
}

/// Null only when the type is not there and nobody wants an error. After an error (and when it has other type parameters than
/// "arity") it is emptyGenericType or emptyObjectType.
Type* Checker::getGlobalType(Atom name, int arity, bool reportErrors)
{
    Symbol* symbol = getGlobalSymbol(name, SymbolFlags::Type, reportErrors ? &Diagnostics::Cannot_find_global_type_0 : nullptr);
    if (!symbol && !reportErrors)
        return nullptr;
    if (symbol) {
        if (symbol->flags & (SymbolFlags::Class | SymbolFlags::Interface)) {
            InterfaceType* type = getDeclaredTypeOfClassOrInterface(symbol);
            if ((type->typeParameters ? int(type->typeParameters->size()) : 0) == arity)
                return type;
            if (reportErrors)
                error(getTypeDeclaration(symbol), Diagnostics::Global_type_0_must_have_1_type_parameter_s, {symbolName(symbol), arity});
        } else if (reportErrors) {
            error(getTypeDeclaration(symbol), Diagnostics::Global_type_0_must_be_a_class_or_interface_type, {symbolName(symbol)});
        }
    }
    return arity ? emptyGenericType : emptyObjectType;
}

Type* Checker::getGlobalTypeOrUndefined(std::string_view name, int arity)
{
    return getGlobalType(intern(name), arity, false);
}

Symbol* Checker::getGlobalTypeAliasSymbol(Atom name, int arity, bool reportErrors)
{
    Symbol* symbol = getGlobalSymbol(name, SymbolFlags::Type, reportErrors ? &Diagnostics::Cannot_find_global_type_0 : nullptr);
    if (!symbol)
        return nullptr;
    getDeclaredTypeOfSymbol(symbol);  // works out the type parameters
    const TypeVec* typeParameters = getSymbolLinks(symbol).extra().typeParameters;
    if ((typeParameters ? int(typeParameters->size()) : 0) == arity)
        return symbol;
    error(findDeclaration(symbol, [](const Node* d) { return d->is(Kind::TypeAliasDeclaration); }),
          Diagnostics::Global_type_0_must_have_1_type_parameter_s, {symbolName(symbol), arity});
    return nullptr;
}

/// A type that is not there is asked for again: the next one to ask may want the error.
Type* Checker::getDeferredGlobalType(int slot, const char* name, int arity, bool reportErrors)
{
    static_assert(kTypeSlots <= sizeof(deferredGlobalTypes_) / sizeof(deferredGlobalTypes_[0]), "too few places");
    Type*& type = deferredGlobalTypes_[slot];
    if (!type)
        type = getGlobalType(intern(name), arity, reportErrors);
    return type ? type : arity ? emptyGenericType : emptyObjectType;
}

Symbol* Checker::getDeferredGlobalTypeAliasSymbol(int slot, const char* name, int arity, bool reportErrors)
{
    static_assert(kSymbolSlots <= sizeof(deferredGlobalSymbols_) / sizeof(deferredGlobalSymbols_[0]), "too few places");
    Symbol*& symbol = deferredGlobalSymbols_[slot];
    if (!symbol) {
        symbol = getGlobalTypeAliasSymbol(intern(name), arity, reportErrors);
        if (!symbol)
            symbol = unknownSymbol;
    }
    return symbol == unknownSymbol ? nullptr : symbol;
}

Type* Checker::getGlobalPromiseType(bool reportErrors) { return getDeferredGlobalType(kPromise, "Promise", 1, reportErrors); }
Type* Checker::getGlobalPromiseLikeType(bool reportErrors) { return getDeferredGlobalType(kPromiseLike, "PromiseLike", 1, reportErrors); }
Type* Checker::getGlobalAsyncIterableType(bool reportErrors) { return getDeferredGlobalType(kAsyncIterable, "AsyncIterable", 3, reportErrors); }
Type* Checker::getGlobalAsyncIteratorType(bool reportErrors) { return getDeferredGlobalType(kAsyncIterator, "AsyncIterator", 3, reportErrors); }
Type* Checker::getGlobalAsyncIterableIteratorType(bool reportErrors)
{
    return getDeferredGlobalType(kAsyncIterableIterator, "AsyncIterableIterator", 3, reportErrors);
}
Type* Checker::getGlobalAsyncIteratorObjectType(bool reportErrors)
{
    return getDeferredGlobalType(kAsyncIteratorObject, "AsyncIteratorObject", 3, reportErrors);
}
Type* Checker::getGlobalAsyncGeneratorType(bool reportErrors) { return getDeferredGlobalType(kAsyncGenerator, "AsyncGenerator", 3, reportErrors); }
Type* Checker::getGlobalIterableType(bool reportErrors) { return getDeferredGlobalType(kIterable, "Iterable", 3, reportErrors); }
Type* Checker::getGlobalIteratorType(bool reportErrors) { return getDeferredGlobalType(kIterator, "Iterator", 3, reportErrors); }
Type* Checker::getGlobalIterableIteratorType(bool reportErrors)
{
    return getDeferredGlobalType(kIterableIterator, "IterableIterator", 3, reportErrors);
}
Type* Checker::getGlobalIteratorObjectType(bool reportErrors) { return getDeferredGlobalType(kIteratorObject, "IteratorObject", 3, reportErrors); }
Type* Checker::getGlobalGeneratorType(bool reportErrors) { return getDeferredGlobalType(kGenerator, "Generator", 3, reportErrors); }
Type* Checker::getGlobalIteratorYieldResultType(bool reportErrors)
{
    return getDeferredGlobalType(kIteratorYieldResult, "IteratorYieldResult", 1, reportErrors);
}
Type* Checker::getGlobalIteratorReturnResultType(bool reportErrors)
{
    return getDeferredGlobalType(kIteratorReturnResult, "IteratorReturnResult", 1, reportErrors);
}

const TypeVec& Checker::getGlobalBuiltinIteratorTypes()
{
    if (deferredGlobalBuiltinIteratorTypes_.empty())
        for (const char* name : {"ArrayIterator", "MapIterator", "SetIterator", "StringIterator"}) {
            Type* type = getGlobalTypeOrUndefined(name, 1);
            deferredGlobalBuiltinIteratorTypes_.push_back(type ? type : emptyGenericType);
        }
    return deferredGlobalBuiltinIteratorTypes_;
}

const TypeVec& Checker::getGlobalBuiltinAsyncIteratorTypes()
{
    if (deferredGlobalBuiltinAsyncIteratorTypes_.empty()) {
        Type* type = getGlobalTypeOrUndefined("ReadableStreamAsyncIterator", 1);
        deferredGlobalBuiltinAsyncIteratorTypes_.push_back(type ? type : emptyGenericType);
    }
    return deferredGlobalBuiltinAsyncIteratorTypes_;
}

Type* Checker::getGlobalDisposableType(bool reportErrors) { return getDeferredGlobalType(kDisposable, "Disposable", 0, reportErrors); }
Type* Checker::getGlobalAsyncDisposableType(bool reportErrors) { return getDeferredGlobalType(kAsyncDisposable, "AsyncDisposable", 0, reportErrors); }
Type* Checker::getGlobalTypedPropertyDescriptorType() { return getDeferredGlobalType(kTypedPropertyDescriptor, "TypedPropertyDescriptor", 1, true); }
Type* Checker::getGlobalTemplateStringsArrayType() { return getDeferredGlobalType(kTemplateStringsArray, "TemplateStringsArray", 0, true); }
Type* Checker::getGlobalImportMetaType() { return getDeferredGlobalType(kImportMeta, "ImportMeta", 0, true); }

Type* Checker::getGlobalAbstractModuleSourceType(bool reportErrors)
{
    return getDeferredGlobalType(kAbstractModuleSource, "AbstractModuleSource", 0, reportErrors);
}
Type* Checker::getGlobalImportCallOptionsType(bool reportErrors)
{
    return getDeferredGlobalType(kImportCallOptions, "ImportCallOptions", 0, reportErrors);
}
Type* Checker::getGlobalImportAttributesType(bool reportErrors)
{
    return getDeferredGlobalType(kImportAttributes, "ImportAttributes", 0, reportErrors);
}
Type* Checker::getGlobalClassDecoratorContextType(bool reportErrors)
{
    return getDeferredGlobalType(kClassDecoratorContext, "ClassDecoratorContext", 1, reportErrors);
}
Type* Checker::getGlobalClassMethodDecoratorContextType(bool reportErrors)
{
    return getDeferredGlobalType(kClassMethodDecoratorContext, "ClassMethodDecoratorContext", 2, reportErrors);
}
Type* Checker::getGlobalClassGetterDecoratorContextType(bool reportErrors)
{
    return getDeferredGlobalType(kClassGetterDecoratorContext, "ClassGetterDecoratorContext", 2, reportErrors);
}
Type* Checker::getGlobalClassSetterDecoratorContextType(bool reportErrors)
{
    return getDeferredGlobalType(kClassSetterDecoratorContext, "ClassSetterDecoratorContext", 2, reportErrors);
}
Type* Checker::getGlobalClassAccessorDecoratorContextType(bool reportErrors)
{
    return getDeferredGlobalType(kClassAccessorDecoratorContext, "ClassAccessorDecoratorContext", 2, reportErrors);
}
Type* Checker::getGlobalClassAccessorDecoratorTargetType(bool reportErrors)
{
    return getDeferredGlobalType(kClassAccessorDecoratorTarget, "ClassAccessorDecoratorTarget", 2, reportErrors);
}
Type* Checker::getGlobalClassAccessorDecoratorResultType(bool reportErrors)
{
    return getDeferredGlobalType(kClassAccessorDecoratorResult, "ClassAccessorDecoratorResult", 2, reportErrors);
}
Type* Checker::getGlobalClassFieldDecoratorContextType(bool reportErrors)
{
    return getDeferredGlobalType(kClassFieldDecoratorContext, "ClassFieldDecoratorContext", 2, reportErrors);
}
Type* Checker::getGlobalESSymbolType() { return getDeferredGlobalType(kESSymbol, "Symbol", 0, false); }
Type* Checker::getGlobalBigIntType() { return getDeferredGlobalType(kBigInt, "BigInt", 0, false); }

Symbol* Checker::getGlobalPromiseConstructorSymbol(bool reportErrors)
{
    Symbol*& symbol = deferredGlobalSymbols_[kPromiseConstructorSymbol];
    return symbol ? symbol : symbol = getGlobalValueSymbol("Promise", reportErrors);
}
Symbol* Checker::getGlobalESSymbolConstructorSymbol(bool reportErrors)
{
    Symbol*& symbol = deferredGlobalSymbols_[kESSymbolConstructorSymbol];
    return symbol ? symbol : symbol = getGlobalValueSymbol("Symbol", reportErrors);
}
Symbol* Checker::getGlobalESSymbolConstructorTypeSymbol(bool reportErrors)
{
    Symbol*& symbol = deferredGlobalSymbols_[kESSymbolConstructorTypeSymbol];
    return symbol ? symbol : symbol = getGlobalTypeSymbol("SymbolConstructor", reportErrors);
}
Symbol* Checker::getGlobalNaNSymbol()
{
    Symbol*& symbol = deferredGlobalSymbols_[kNaNSymbol];
    return symbol ? symbol : symbol = getGlobalValueSymbol("NaN", false);
}
Symbol* Checker::getGlobalAwaitedSymbol(bool reportErrors)
{
    // not found without an error: the next one to ask may want it
    Symbol*& symbol = deferredGlobalSymbols_[kAwaitedSymbol];
    if (!symbol) {
        symbol = getGlobalTypeAliasSymbol(intern("Awaited"), 1, reportErrors);
        if (!symbol && reportErrors)
            symbol = unknownSymbol;
    }
    return symbol == unknownSymbol ? nullptr : symbol;
}
Symbol* Checker::getGlobalNoInferSymbol() { return getDeferredGlobalTypeAliasSymbol(kNoInferSymbol, "NoInfer", 1, false); }
Symbol* Checker::getGlobalOmitSymbol() { return getDeferredGlobalTypeAliasSymbol(kOmitSymbol, "Omit", 2, true); }
Symbol* Checker::getGlobalExtractSymbol() { return getDeferredGlobalTypeAliasSymbol(kExtractSymbol, "Extract", 2, true); }
Symbol* Checker::getGlobalRecordSymbol() { return getDeferredGlobalTypeAliasSymbol(kRecordSymbol, "Record", 2, true); }

/// "Promise<T>" for what an async function returns; unknownType when there is no Promise.
Type* Checker::createPromiseType(Type* promisedType)
{
    Type* globalPromiseType = getGlobalPromiseType(true);
    if (globalPromiseType == emptyGenericType)
        return unknownType;
    // of a promise in it, what that one gives
    Type* awaited = getAwaitedTypeNoAlias(unwrapAwaitedType(promisedType));
    const TypeVec typeArguments{awaited ? awaited : unknownType};
    return createTypeReference(static_cast<InterfaceType*>(globalPromiseType), &typeArguments);
}

Type* Checker::createPromiseReturnType(Node* func, Type* promisedType)
{
    Type* promiseType = createPromiseType(promisedType);
    if (promiseType == unknownType) {
        error(func, isImportCall(func)
                        ? Diagnostics::A_dynamic_import_call_returns_a_Promise_Make_sure_you_have_a_declaration_for_Promise_or_include_ES2015_in_your_lib_option
                        : Diagnostics::An_async_function_or_method_must_return_a_Promise_Make_sure_you_have_a_declaration_for_Promise_or_include_ES2015_in_your_lib_option);
        return errorType;
    }
    if (!getGlobalPromiseConstructorSymbol(true))
        error(func, isImportCall(func)
                        ? Diagnostics::A_dynamic_import_call_in_ES5_requires_the_Promise_constructor_Make_sure_you_have_a_declaration_for_the_Promise_constructor_or_include_ES2015_in_your_lib_option
                        : Diagnostics::An_async_function_or_method_in_ES5_requires_the_Promise_constructor_Make_sure_you_have_a_declaration_for_the_Promise_constructor_or_include_ES2015_in_your_lib_option);
    return promiseType;
}

}  // namespace tsc
}  // namespace internal
}  // namespace script
