// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Types, signatures and symbols as text, for messages: TypeScript's node builder and its printer in one. What a name must
// look like depends on what can be reached from a place, so symbol accessibility is here too.
#include <algorithm>
#include <optional>

#include "script/internal/tsc/checker.hpp"

namespace script {
namespace internal {
namespace tsc {

namespace {

constexpr std::size_t kDefaultMaximumTruncationLength = 160;
constexpr std::size_t kNoTruncationMaximumTruncationLength = 1000000;

// Flags of the node builder that no caller sets.
constexpr std::uint32_t kInInitialEntityName = 1u << 24;
constexpr std::uint32_t kForbidIndexedAccessSymbolReferences = 1u << 25;
constexpr std::uint32_t kUseOnlyExternalAliasing = 1u << 26;

using Accessibility = Checker::SymbolAccessibility;
using AccessibilityResult = Checker::SymbolAccessibilityResult;

template <class T, class Test>
bool some(const PoolVector<T>& list, Test test)
{
    return std::any_of(list.begin(), list.end(), test);
}

bool startsWith(std::string_view text, std::string_view start)
{
    return text.substr(0, start.size()) == start;
}

// ------------------------------------------------------------------ which symbols can be reached ---

bool hasExternalModuleSymbol(const Node* declaration)
{
    return isAmbientModule(declaration) ||
           (declaration->kind == Kind::SourceFile && isExternalOrCommonJsModule(getSourceFileOfNode(declaration)));
}

bool hasNonGlobalAugmentationExternalModuleSymbol(const Node* declaration)
{
    return isModuleWithStringLiteralName(declaration) ||
           (declaration->kind == Kind::SourceFile && isExternalOrCommonJsModule(getSourceFileOfNode(declaration)));
}

bool isExternalModuleSymbol(const Symbol* symbol)
{
    return some(symbol->declarations, hasNonGlobalAugmentationExternalModuleSymbol);
}

bool isPropertyOrMethodDeclarationSymbol(const Symbol* symbol)
{
    return !symbol->declarations.empty() &&
           std::all_of(symbol->declarations.begin(), symbol->declarations.end(), [](const Node* d) {
               return d->kind == Kind::PropertyDeclaration || d->kind == Kind::MethodDeclaration ||
                      isAccessor(d);
           });
}

std::uint32_t getQualifiedLeftMeaning(std::uint32_t rightMeaning)
{
    // "a.b" as a value: "a" is a value too. Else it is a namespace.
    return rightMeaning == SymbolFlags::Value ? SymbolFlags::Value : SymbolFlags::Namespace;
}

/// Calls "callback(table, isLocalNameLookup, location)" on each table a name is looked up in, from the inside out, until it
/// says true. "location" is null for the globals.
template <class Callback>
bool forEachSymbolTableInScope(Checker& c, const Node* enclosingDeclaration, Callback callback)
{
    for (const Node* location = enclosingDeclaration; location; location = location->parent) {
        // The locals of a script are globals.
        if (location->locals && !isGlobalSourceFile(location) && callback(location->locals, true, location))
            return true;
        switch (location->kind) {
            case Kind::SourceFile:
                if (!isExternalOrCommonJsModule(getSourceFileOfNode(location)))
                    break;
                [[fallthrough]];
            case Kind::ModuleDeclaration: {
                const Symbol* const symbol = c.getSymbolOfDeclaration(location);
                if (callback(symbol && symbol->exports ? symbol->exports : c.emptySymbols, true, location))
                    return true;
                break;
            }
            case Kind::ClassDeclaration:
            case Kind::ClassExpression:
            case Kind::InterfaceDeclaration: {
                // Type parameters are among the members, so that they can merge.
                SymbolTable table;
                if (const Symbol* const symbol = c.getSymbolOfDeclaration(location))
                    if (symbol->members)
                        for (const auto& member : *symbol->members)
                            if (member.second->flags & (SymbolFlags::Type & ~SymbolFlags::Assignment))
                                table.set(member.first, member.second);
                if (!table.empty() && callback(&table, false, location))
                    return true;
                break;
            }
            default: break;
        }
    }
    return callback(c.globals, true, nullptr);
}

/// True when the name of "symbol" means another symbol at the place.
bool needsQualification(Checker& c, Symbol* symbol, const Node* enclosingDeclaration, std::uint32_t meaning)
{
    bool qualify = false;
    forEachSymbolTableInScope(c, enclosingDeclaration, [&](const SymbolTable* symbolTable, bool, const Node*) {
        Symbol* found = c.getMergedSymbol(symbolTable->get(symbol->escapedName));
        if (!found)
            return false;
        if (found == symbol)
            return true;
        const bool shouldResolveAlias = (found->flags & SymbolFlags::Alias) &&
                                        !getDeclarationOfKind(found, Kind::ExportSpecifier);
        if (shouldResolveAlias)
            found = c.resolveAlias(found);
        if ((shouldResolveAlias ? c.getSymbolFlags(found) : found->flags) & meaning) {
            qualify = true;
            return true;
        }
        return false;
    });
    return qualify;
}

/// One search for the names that lead from a place to a symbol.
struct ChainSearch
{
    Checker& c;
    const Node* enclosingDeclaration;
    bool useOnlyExternalAliasing;
    std::unordered_map<const Symbol*, std::vector<const SymbolTable*>> visitedSymbolTables;

    SymbolVec getAccessibleSymbolChain(Symbol* symbol, std::uint32_t meaning);
    SymbolVec fromSymbolTable(Symbol* symbol, std::uint32_t meaning, const SymbolTable* symbols,
                              bool ignoreQualification, bool isLocalNameLookup);
    SymbolVec trySymbolTable(Symbol* symbol, std::uint32_t meaning, const SymbolTable* symbols,
                             bool ignoreQualification, bool isLocalNameLookup);
    bool canQualifySymbol(Symbol* symbolFromSymbolTable, std::uint32_t meaning);
    bool isAccessible(Symbol* symbol, std::uint32_t meaning, Symbol* symbolFromSymbolTable,
                      Symbol* resolvedAliasSymbol, bool ignoreQualification);
    SymbolVec getCandidateListForSymbol(Symbol* symbol, std::uint32_t meaning,
                                        Symbol* symbolFromSymbolTable,
                                        Symbol* resolvedImportedSymbol, bool ignoreQualification);
};

SymbolVec ChainSearch::getAccessibleSymbolChain(Symbol* symbol, std::uint32_t meaning)
{
    if (!symbol || isPropertyOrMethodDeclarationSymbol(symbol))
        return {};
    // The key is the first scope there is, so that all places in it share the answer.
    const Node* scope = nullptr;
    forEachSymbolTableInScope(c, enclosingDeclaration, [&](const SymbolTable*, bool, const Node* location) {
        scope = location;
        return true;
    });
    for (const Checker::AccessibleChain& known : c.accessibleChainCache[symbol])
        if (known.scope == scope && known.meaning == meaning &&
            known.useOnlyExternalAliasing == useOnlyExternalAliasing)
            return known.chain;
    SymbolVec chain;
    forEachSymbolTableInScope(c, enclosingDeclaration,
                              [&](const SymbolTable* symbols, bool isLocalNameLookup, const Node*) {
                                  chain = fromSymbolTable(symbol, meaning, symbols,
                                                          /*ignoreQualification*/ false,
                                                          isLocalNameLookup);
                                  return !chain.empty();
                              });
    c.accessibleChainCache[symbol].push_back({scope, meaning, useOnlyExternalAliasing, chain});
    return chain;
}

SymbolVec ChainSearch::fromSymbolTable(Symbol* symbol, std::uint32_t meaning,
                                       const SymbolTable* symbols, bool ignoreQualification,
                                       bool isLocalNameLookup)
{
    std::vector<const SymbolTable*>& visited = visitedSymbolTables[symbol];
    if (std::find(visited.begin(), visited.end(), symbols) != visited.end())
        return {};
    visited.push_back(symbols);
    SymbolVec result = trySymbolTable(symbol, meaning, symbols, ignoreQualification, isLocalNameLookup);
    visitedSymbolTables[symbol].pop_back();
    return result;
}

bool ChainSearch::canQualifySymbol(Symbol* symbolFromSymbolTable, std::uint32_t meaning)
{
    // Its own name is enough, or its parent can be named.
    return !needsQualification(c, symbolFromSymbolTable, enclosingDeclaration, meaning) ||
           !getAccessibleSymbolChain(symbolFromSymbolTable->parent, getQualifiedLeftMeaning(meaning)).empty();
}

bool ChainSearch::isAccessible(Symbol* symbol, std::uint32_t meaning, Symbol* symbolFromSymbolTable,
                               Symbol* resolvedAliasSymbol, bool ignoreQualification)
{
    if (!symbolFromSymbolTable)
        return false;
    symbol = c.getMergedSymbol(symbol);
    bool isSame = symbol == c.getMergedSymbol(symbolFromSymbolTable) ||
                  (resolvedAliasSymbol && symbol == c.getMergedSymbol(resolvedAliasSymbol));
    // (An alias with other meanings leads further.)
    SymbolVec seenAliases;
    while (!isSame && resolvedAliasSymbol && (resolvedAliasSymbol->flags & SymbolFlags::Alias) &&
           std::find(seenAliases.begin(), seenAliases.end(), resolvedAliasSymbol) == seenAliases.end()) {
        seenAliases.push_back(resolvedAliasSymbol);
        resolvedAliasSymbol = c.getMergedSymbol(c.resolveAlias(resolvedAliasSymbol));
        isSame = symbol == resolvedAliasSymbol;
    }
    return isSame &&
           // An ambient module is among the globals, but its name is no identifier.
           !isExternalModuleSymbol(symbolFromSymbolTable) &&
           (ignoreQualification || canQualifySymbol(c.getMergedSymbol(symbolFromSymbolTable), meaning));
}

SymbolVec ChainSearch::trySymbolTable(Symbol* symbol, std::uint32_t meaning,
                                      const SymbolTable* symbols, bool ignoreQualification,
                                      bool isLocalNameLookup)
{
    // By its own name.
    if (isAccessible(symbol, meaning, symbols->get(symbol->escapedName), nullptr, ignoreQualification))
        return {symbol};
    // By an alias, or through one: the shortest chain, the first one of these.
    SymbolVec shortest;
    for (const auto& entry : *symbols) {
        Symbol* const candidate = entry.second;
        const PoolVector<Node*>& declarations = candidate->declarations;
        if ((candidate->flags & SymbolFlags::Alias) &&
            candidate->escapedName != InternalSymbolName::ExportEquals &&
            candidate->escapedName != InternalSymbolName::Default &&
            // The name of "export as namespace" is for scripts.
            !(!declarations.empty() && declarations[0]->kind == Kind::NamespaceExportDeclaration &&
              enclosingDeclaration &&
              isExternalModule(getSourceFileOfNode(enclosingDeclaration))) &&
            (!useOnlyExternalAliasing ||
             some(declarations, isExternalModuleImportEqualsDeclaration)) &&
            // "export * as ns from" makes no local name.
            !(isLocalNameLookup &&
              some(declarations, [](const Node* d) { return d->kind == Kind::NamespaceExport; })) &&
            // Nor does "export { x }".
            (ignoreQualification || !getDeclarationOfKind(candidate, Kind::ExportSpecifier)) &&
            // A value can be reached as ns["a b"], a type cannot.
            (!ignoreQualification || (meaning & SymbolFlags::Value) == SymbolFlags::Value ||
             isIdentifierText(str(candidate->escapedName)))) {
            Symbol* const resolvedImportedSymbol = c.resolveAlias(candidate);
            SymbolVec chain = getCandidateListForSymbol(
                symbol, meaning, candidate, resolvedImportedSymbol, ignoreQualification);
            if (chain.size() == 1)
                return chain;
            if (!chain.empty() && (shortest.empty() || chain.size() < shortest.size()))
                shortest = std::move(chain);
        }
        if (candidate->escapedName == symbol->escapedName && candidate->exportSymbol &&
            isAccessible(symbol, meaning, c.getMergedSymbol(candidate->exportSymbol), nullptr, ignoreQualification))
            return {symbol};
    }
    if (!shortest.empty())
        return shortest;
    // "globalThis" is as an alias of all globals.
    return symbols == c.globals ? getCandidateListForSymbol(symbol, meaning, c.globalThisSymbol,
                                                            c.globalThisSymbol, ignoreQualification)
                                : SymbolVec();
}

SymbolVec ChainSearch::getCandidateListForSymbol(Symbol* symbol, std::uint32_t meaning,
                                                 Symbol* symbolFromSymbolTable,
                                                 Symbol* resolvedImportedSymbol,
                                                 bool ignoreQualification)
{
    if (isAccessible(symbol, meaning, symbolFromSymbolTable, resolvedImportedSymbol, ignoreQualification))
        return {symbolFromSymbolTable};
    // Through what it exports, when the symbol itself can be named.
    const SymbolTable* const candidateTable = c.getExportsOfSymbol(resolvedImportedSymbol);
    if (!candidateTable)
        return {};
    SymbolVec fromExports = fromSymbolTable(
        symbol, meaning, candidateTable, /*ignoreQualification*/ true, /*isLocalNameLookup*/ false);
    if (fromExports.empty() || !canQualifySymbol(symbolFromSymbolTable, getQualifiedLeftMeaning(meaning)))
        return {};
    fromExports.insert(fromExports.begin(), symbolFromSymbolTable);
    return fromExports;
}

/// The names from the place to the symbol; empty when it cannot be reached.
SymbolVec getAccessibleSymbolChain(Checker& c, Symbol* symbol, const Node* enclosingDeclaration,
                                   std::uint32_t meaning, bool useOnlyExternalAliasing)
{
    ChainSearch search{c, enclosingDeclaration, useOnlyExternalAliasing, {}};
    return search.getAccessibleSymbolChain(symbol, meaning);
}

Symbol* getExternalModuleContainer(Checker& c, const Node* declaration)
{
    const Node* const node = findAncestor(declaration, hasExternalModuleSymbol);
    return node ? c.getSymbolOfDeclaration(node) : nullptr;
}

/// The module of "declaration" when it is "export = container".
Symbol* getFileSymbolIfFileSymbolExportEqualsContainer(Checker& c, const Node* declaration, Symbol* container)
{
    Symbol* const fileSymbol = getExternalModuleContainer(c, declaration);
    Symbol* const exported = fileSymbol && fileSymbol->exports
                                 ? fileSymbol->exports->get(InternalSymbolName::ExportEquals)
                                 : nullptr;
    return exported && c.getSymbolIfSameReference(exported, container) ? fileSymbol : nullptr;
}

/// The symbol under which "container" has "symbol", or null.
Symbol* getAliasForSymbolInContainer(Checker& c, Symbol* container, Symbol* symbol)
{
    if (container == c.getParentOfSymbol(symbol))
        return symbol;
    // "export = symbol": the container itself.
    Symbol* const exportEquals =
        container->exports ? container->exports->get(InternalSymbolName::ExportEquals) : nullptr;
    if (exportEquals && c.getSymbolIfSameReference(exportEquals, symbol))
        return container;
    const SymbolTable* const exports = c.getExportsOfSymbol(container);
    if (!exports)
        return nullptr;
    // (A type cannot be reached by a name such as "a b".)
    Symbol* const quick = exports->get(symbol->escapedName);
    if (quick && isIdentifierText(str(quick->escapedName)) && c.getSymbolIfSameReference(quick, symbol))
        return quick;
    for (const auto& exported : *exports)
        if (isIdentifierText(str(exported.first)) && c.getSymbolIfSameReference(exported.second, symbol))
            return exported.second;
    return nullptr;
}

/// The modules that export the symbol again: those the file imports, else all of them.
SymbolVec getAlternativeContainingModules(Checker& c, Symbol* symbol, const Node* enclosingDeclaration)
{
    const SourceFile* const containingFile = getSourceFileOfNode(enclosingDeclaration);
    const std::uint64_t key = (std::uint64_t(symbol->id) << 32) | containingFile->index;
    const auto known = c.extendedContainersByFile.find(key);
    if (known != c.extendedContainersByFile.end())
        return known->second;
    SymbolVec results;
    for (Node* importRef : containingFile->imports) {
        Symbol* const resolvedModule =
            c.resolveExternalModuleName(enclosingDeclaration, importRef, /*ignoreErrors*/ true);
        if (resolvedModule && getAliasForSymbolInContainer(c, resolvedModule, symbol))
            results.push_back(resolvedModule);
    }
    if (!results.empty()) {
        c.extendedContainersByFile[key] = results;
        return results;
    }
    if (const SymbolVec* const all = c.getSymbolLinks(symbol).extra().extendedContainers)
        return *all;
    for (const auto& file : c.program.files) {
        if (!isExternalModule(file.get()))
            continue;
        Symbol* const fileSymbol = c.getSymbolOfDeclaration(file->node);
        if (getAliasForSymbolInContainer(c, fileSymbol, symbol))
            results.push_back(fileSymbol);
    }
    c.getSymbolLinks(symbol).writeExtra().extendedContainers = c.arena.make<SymbolVec>(results);
    return results;
}

/// For the object of "const a = { x: 1 }" or "const a: { x: 1 }": the variable, which has a name.
Symbol* getVariableDeclarationOfObjectLiteral(Checker& c, Symbol* symbol, std::uint32_t meaning)
{
    if (!(meaning & SymbolFlags::Value) || symbol->declarations.empty())
        return nullptr;
    const Node* const first = symbol->declarations[0];
    const Node* const parent = first->parent;
    if (!parent || parent->kind != Kind::VariableDeclaration)
        return nullptr;
    if ((first->kind == Kind::ObjectLiteralExpression && first == parent->initializer) ||
        (first->kind == Kind::TypeLiteral && first == parent->type))
        return c.getSymbolOfDeclaration(parent);
    return nullptr;
}

/// What the symbol may be named through, the best one first.
SymbolVec getContainersOfSymbol(Checker& c, Symbol* symbol, const Node* enclosingDeclaration, std::uint32_t meaning)
{
    const auto getWithAlternativeContainers = [&](Symbol* container) {
        SymbolVec additionalContainers;
        for (const Node* d : container->declarations)
            if (Symbol* const fileSymbol = getFileSymbolIfFileSymbolExportEqualsContainer(c, d, container))
                additionalContainers.push_back(fileSymbol);
        const SymbolVec reexportContainers =
            enclosingDeclaration ? getAlternativeContainingModules(c, symbol, enclosingDeclaration)
                                 : SymbolVec();
        Symbol* const objectLiteralContainer = getVariableDeclarationOfObjectLiteral(c, container, meaning);
        const std::uint32_t leftMeaning = getQualifiedLeftMeaning(meaning);
        SymbolVec result;
        if (enclosingDeclaration && (container->flags & leftMeaning) &&
            !getAccessibleSymbolChain(c, container, enclosingDeclaration, SymbolFlags::Namespace,
                                      /*useOnlyExternalAliasing*/ false)
                 .empty()) {
            // The real container is in scope.
            result.push_back(container);
            result.insert(result.end(), additionalContainers.begin(), additionalContainers.end());
            result.insert(result.end(), reexportContainers.begin(), reexportContainers.end());
            if (objectLiteralContainer)
                result.push_back(objectLiteralContainer);
            return result;
        }
        // A member of an instance: a variable of that type may act as its namespace, as "Symbol" does for Symbol.iterator.
        if (!(container->flags & leftMeaning) && (container->flags & SymbolFlags::Type) &&
            (c.getDeclaredTypeOfSymbol(container)->flags & TypeFlags::Object) && meaning == SymbolFlags::Value) {
            Type* const declaredType = c.getDeclaredTypeOfSymbol(container);
            forEachSymbolTableInScope(c, enclosingDeclaration, [&](const SymbolTable* symbols, bool, const Node*) {
                for (const auto& entry : *symbols)
                    if ((entry.second->flags & leftMeaning) && c.getTypeOfSymbol(entry.second) == declaredType) {
                        result.push_back(entry.second);
                        return true;
                    }
                return false;
            });
        }
        result.insert(result.end(), additionalContainers.begin(), additionalContainers.end());
        result.push_back(container);
        if (objectLiteralContainer)
            result.push_back(objectLiteralContainer);
        result.insert(result.end(), reexportContainers.begin(), reexportContainers.end());
        return result;
    };

    Symbol* const container = c.getParentOfSymbol(symbol);
    // (Type parameters are among the members of a class, but cannot be reached through it.)
    if (container && !(symbol->flags & SymbolFlags::TypeParameter))
        return getWithAlternativeContainers(container);
    SymbolVec bestContainers, alternativeContainers;
    for (const Node* d : symbol->declarations) {
        if (isAmbientModule(d) || !d->parent)
            continue;
        Symbol* candidate = nullptr;
        const Node* const parent = d->parent;
        if (hasNonGlobalAugmentationExternalModuleSymbol(parent)) {
            candidate = c.getSymbolOfDeclaration(parent);
        } else if (parent->kind == Kind::ModuleBlock && parent->parent) {
            // "export =" of an ambient module
            Symbol* const moduleSymbol = c.getSymbolOfDeclaration(parent->parent);
            if (c.resolveExternalModuleSymbol(moduleSymbol) == symbol)
                candidate = moduleSymbol;
        }
        if (!candidate || !getAliasForSymbolInContainer(c, candidate, symbol))
            continue;
        const SymbolVec all = getWithAlternativeContainers(candidate);
        bestContainers.push_back(all[0]);
        alternativeContainers.insert(alternativeContainers.end(), all.begin() + 1, all.end());
    }
    bestContainers.insert(bestContainers.end(), alternativeContainers.begin(), alternativeContainers.end());
    return bestContainers;
}

const Node* getAnyImportSyntax(const Node* node)
{
    switch (node->kind) {
        case Kind::ImportEqualsDeclaration: return node;
        case Kind::ImportClause: return node->parent;
        case Kind::NamespaceImport: return node->parent->parent;
        case Kind::ImportSpecifier: return node->parent->parent->parent;
        default: return nullptr;
    }
}

/// True when all declarations are visible, or could be made so by a declaration file. With "aliasesToMakeVisible" they are
/// made so, and the statements they are in are added to it.
bool hasVisibleDeclarations(Checker& c, const Symbol* symbol, PoolVector<Node*>* aliasesToMakeVisible = nullptr)
{
    const auto addVisibleAlias = [&](const Node* declaration, const Node* aliasingStatement) {
        if (aliasesToMakeVisible) {
            c.declaredVisibility[declaration] = 1;
            Node* const statement = const_cast<Node*>(aliasingStatement);
            if (std::find(aliasesToMakeVisible->begin(), aliasesToMakeVisible->end(), statement) == aliasesToMakeVisible->end())
                aliasesToMakeVisible->push_back(statement);
        }
        return true;
    };
    const auto isVisible = [&](const Node* declaration) {
        if (declaration->kind == Kind::Identifier || c.isDeclarationVisible(declaration))
            return true;
        const Node* const importSyntax = getAnyImportSyntax(declaration);
        if (importSyntax && !hasSyntacticModifier(importSyntax, ModifierFlags::Export) &&
            c.isDeclarationVisible(importSyntax->parent))
            return addVisibleAlias(declaration, importSyntax);
        if (declaration->kind == Kind::VariableDeclaration &&
            declaration->parent->parent->kind == Kind::VariableStatement &&
            !hasSyntacticModifier(declaration->parent->parent, ModifierFlags::Export) &&
            c.isDeclarationVisible(declaration->parent->parent->parent))
            return addVisibleAlias(declaration, declaration->parent->parent);
        if (isLateVisibilityPaintedStatement(declaration) &&
            !hasSyntacticModifier(declaration, ModifierFlags::Export) &&
            c.isDeclarationVisible(declaration->parent))
            return addVisibleAlias(declaration, declaration);
        if (declaration->kind == Kind::BindingElement && (symbol->flags & SymbolFlags::Alias) && isInJSFile(declaration) &&
            declaration->parent->parent->kind == Kind::VariableDeclaration) {
            // "const { x } = require('y')"
            const Node* const variableStatement = declaration->parent->parent->parent->parent;
            if (variableStatement->kind == Kind::VariableStatement &&
                !hasSyntacticModifier(variableStatement, ModifierFlags::Export) &&
                c.isDeclarationVisible(variableStatement->parent))
                return addVisibleAlias(declaration, variableStatement);
        }
        if (declaration->kind == Kind::BindingElement && (symbol->flags & SymbolFlags::BlockScopedVariable)) {
            const Node* const root = walkUpBindingElementsAndPatterns(const_cast<Node*>(declaration));
            if (root->kind == Kind::Parameter)
                return false;
            const Node* const variableStatement = root->parent->parent;
            return variableStatement->kind == Kind::VariableStatement &&
                   (hasSyntacticModifier(variableStatement, ModifierFlags::Export) ||
                    (c.isDeclarationVisible(variableStatement->parent) && addVisibleAlias(declaration, variableStatement)));
        }
        return false;
    };
    return std::all_of(symbol->declarations.begin(), symbol->declarations.end(), isVisible);
}

/// Whether the first name of "a.b.c" could be written in a declaration at that place.
bool isEntityNameVisible(Checker& c, Node* entityName, const Node* enclosingDeclaration)
{
    const Symbol* const symbol =
        c.resolveEntityName(getFirstIdentifier(entityName), SymbolFlags::Value | SymbolFlags::ExportValue,
                            /*ignoreErrors*/ true, /*dontResolveAlias*/ true, enclosingDeclaration);
    return symbol && symbol != c.unknownSymbol && hasVisibleDeclarations(c, symbol);
}

std::optional<AccessibilityResult> isAnySymbolAccessible(Checker& c, const SymbolVec& symbols,
                                                         const Node* enclosingDeclaration,
                                                         Symbol* initialSymbol,
                                                         std::uint32_t meaning,
                                                         bool shouldComputeAliasesToMakeVisible)
{
    Symbol* hadAccessibleChain = nullptr;
    bool earlyModuleBail = false;
    for (Symbol* symbol : symbols) {
        const SymbolVec chain = getAccessibleSymbolChain(c, symbol, enclosingDeclaration, meaning,
                                                         /*useOnlyExternalAliasing*/ false);
        if (!chain.empty()) {
            hadAccessibleChain = symbol;
            AccessibilityResult accessible;
            if (hasVisibleDeclarations(c, chain[0], shouldComputeAliasesToMakeVisible ? &accessible.aliasesToMakeVisible : nullptr))
                return accessible;
        }
        if (isExternalModuleSymbol(symbol)) {
            if (shouldComputeAliasesToMakeVisible) {
                earlyModuleBail = true;
                // An alias would be better, so look on.
                continue;
            }
            // A module can always be named, by an import type.
            return AccessibilityResult{};
        }
        // It may be reached through what it is in.
        const SymbolVec containers = getContainersOfSymbol(c, symbol, enclosingDeclaration, meaning);
        if (auto parentResult = isAnySymbolAccessible(
                c, containers, enclosingDeclaration, initialSymbol,
                initialSymbol == symbol ? getQualifiedLeftMeaning(meaning) : meaning,
                shouldComputeAliasesToMakeVisible))
            return parentResult;
    }
    if (earlyModuleBail)
        return AccessibilityResult{};
    if (!hadAccessibleChain)
        return std::nullopt;
    AccessibilityResult result;
    result.accessibility = Accessibility::NotAccessible;
    result.errorSymbolName = c.symbolToString(initialSymbol, enclosingDeclaration, meaning);
    if (hadAccessibleChain != initialSymbol)
        result.errorModuleName = c.symbolToString(hadAccessibleChain, enclosingDeclaration, SymbolFlags::Namespace);
    return result;
}

// ------------------------------------------------------------------ the text of nodes ---

/// A type node that is printed already, with what its parents ask of it.
struct Printed
{
    std::string text;
    Kind kind = Kind::Unknown;   ///< of the type node, where parentheses depend on it
    Kind op = Kind::Unknown;     ///< of a TypeOperator
    std::size_t arguments = 0;   ///< TypeReference, ImportType: how much of the end of "text" is the type arguments
};
using PrintedList = std::vector<Printed>;

bool isFunctionOrConditional(const Printed& p)
{
    return p.kind == Kind::FunctionType || p.kind == Kind::ConstructorType || p.kind == Kind::ConditionalType;
}

bool isUnionOrIntersection(const Printed& p)
{
    return p.kind == Kind::UnionType || p.kind == Kind::IntersectionType;
}

std::string parenthesizeIf(bool condition, const Printed& p)
{
    return condition ? "(" + p.text + ")" : p.text;
}

/// A member of a union or an intersection, or what "keyof" stands before.
std::string parenthesizeConstituent(const Printed& p)
{
    return parenthesizeIf(isFunctionOrConditional(p) || isUnionOrIntersection(p), p);
}

/// What "readonly" stands before.
std::string parenthesizeOperandOfReadonly(const Printed& p)
{
    return parenthesizeIf(p.kind == Kind::TypeOperator || isFunctionOrConditional(p) || isUnionOrIntersection(p), p);
}

/// What "[]", "[K]" or "?" stands behind.
std::string parenthesizeNonArrayTypeOfPostfixType(const Printed& p)
{
    return parenthesizeIf(p.kind == Kind::InferType || p.kind == Kind::TypeOperator ||
                              p.kind == Kind::TypeQuery || isFunctionOrConditional(p) ||
                              isUnionOrIntersection(p),
                          p);
}

std::string parenthesizeCheckType(const Printed& p)
{
    return parenthesizeIf(isFunctionOrConditional(p), p);
}

std::string parenthesizeExtendsType(const Printed& p)
{
    return parenthesizeIf(p.kind == Kind::ConditionalType, p);
}

std::string join(const PrintedList& list, std::string_view separator)
{
    std::string text;
    for (const Printed& p : list) {
        if (&p != &list[0])
            text += separator;
        text += p.text;
    }
    return text;
}

Printed withArguments(std::string name, Kind kind, const PrintedList* typeArguments)
{
    Printed result{std::move(name), kind};
    if (typeArguments && !typeArguments->empty()) {
        const std::string arguments = "<" + join(*typeArguments, ", ") + ">";
        result.arguments = arguments.size();
        result.text += arguments;
    }
    return result;
}

Printed arrayOf(const Printed& element)
{
    return {parenthesizeNonArrayTypeOfPostfixType(element) + "[]", Kind::ArrayType};
}

Printed readonlyOf(const Printed& type)
{
    return {"readonly " + parenthesizeOperandOfReadonly(type), Kind::TypeOperator, Kind::ReadonlyKeyword};
}

/// "root.ref": what "ref" is a member of has no type arguments in the text.
Printed appendReferenceToType(const Printed& root, const Printed& ref)
{
    Printed result{root.text.substr(0, root.text.size() - root.arguments) + "." + ref.text, root.kind};
    result.arguments = ref.arguments;
    return result;
}

std::string quoted(std::string_view text, char quote = '"', bool asciiOnly = false)
{
    return quote + escapeString(text, quote, asciiOnly) + quote;
}

/// A part of a template literal type, where "${" would start a placeholder.
std::string escapeTemplateText(std::string_view text)
{
    std::string out = escapeString(text, '`');
    for (std::size_t at = 0; (at = out.find("${", at)) != std::string::npos; at += 3)
        out.insert(at, 1, '\\');
    return out;
}

/// The name of a module symbol without the quotes around it.
std::string getSpecifierForModuleSymbol(const Symbol* symbol)
{
    const std::string_view name = str(symbol->escapedName);
    return std::string(name.size() >= 2 && name.front() == '"' && name.back() == '"'
                           ? name.substr(1, name.size() - 2)
                           : name);
}

bool isErrorType(const Checker& c, const Type* type)
{
    return type == c.errorType || ((type->flags & TypeFlags::Any) && type->aliasSymbol);
}

/// The names of a binding pattern, without default values.
std::string bindingNameToString(const Node* name)
{
    if (!isBindingPattern(name))
        return std::string(name->kind == Kind::Identifier ? str(name->text) : getTextOfNode(name));
    std::string text;
    bool first = true;
    for (const Node* element : name->list) {
        if (!first)
            text += ", ";
        first = false;
        if (element->kind == Kind::OmittedExpression)
            continue;
        if (element->token)
            text += "...";
        if (element->expression)
            text += std::string(getTextOfNode(element->expression)) + ": ";
        text += bindingNameToString(element->name);
    }
    if (name->kind == Kind::ArrayBindingPattern)
        return "[" + text + "]";
    return text.empty() ? "{}" : "{ " + text + " }";
}

std::string typeParameterModifiers(std::uint32_t flags)
{
    std::string text;
    if (flags & ModifierFlags::Const)
        text += "const ";
    if (flags & ModifierFlags::In)
        text += "in ";
    if (flags & ModifierFlags::Out)
        text += "out ";
    return text;
}

/// Where a node starts with the blanks and comments before it.
std::uint32_t getFullStart(const Node* node)
{
    const std::string_view text = getSourceFileOfNode(node)->text;
    std::uint32_t pos = node->pos;
    while (pos > 0) {
        const char ch = text[pos - 1];
        if (ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r') {
            --pos;
        } else if (pos >= 4 && ch == '/' && text[pos - 2] == '*') {
            const std::size_t start = text.rfind("/*", pos - 4);
            if (start == std::string_view::npos)
                break;
            pos = std::uint32_t(start);
        } else {
            break;
        }
    }
    return pos;
}

std::size_t countPathComponents(std::string_view path)
{
    return std::size_t(std::count(path.begin() + (startsWith(path, "./") ? 2 : 0), path.end(), '/'));
}

/// What a property is keyed by when that is no name but a unique symbol: the length its key has in TypeScript.
std::size_t lengthOfSymbolName(const Symbol* symbol)
{
    if (!isKnownSymbolName(symbol->escapedName))
        return symbolName(symbol).size();
    const std::string_view name = str(symbol->escapedName);
    const std::size_t end = name.rfind('@');
    return (end > 2 && end != std::string_view::npos ? end - 2 : name.size()) + 18;
}

// ------------------------------------------------------------------ the node builder ---

struct NodeBuilder
{
    Checker& c;
    const Node* enclosingDeclaration;
    std::uint32_t flags;
    std::size_t approximateLength = 0;
    bool truncating = false;
    std::unordered_set<std::uint32_t> visitedTypes;
    std::unordered_map<std::uint64_t, int> symbolDepth;
    const TypeVec* inferTypeParameters = nullptr;
    SymbolVec reverseMappedStack;
    TypeMapper* mapper = nullptr;
    /// The parameters of the signatures around: as they are printed, and as they were declared.
    struct Scope
    {
        const SymbolVec* parameters;
        const SymbolVec* declared;
    };
    std::vector<Scope> scopes;
    /// Names the modules to choose from; null: by their files.
    const std::function<std::string(const Symbol*)>* specifierOf = nullptr;

    NodeBuilder(Checker& checker, const Node* enclosing, std::uint32_t formatFlags)
        : c(checker), enclosingDeclaration(enclosing), flags(formatFlags)
    {}

    // types
    bool checkTruncationLength();
    Printed createElidedInformationPlaceholder();
    Printed typeToTypeNode(Type* type);
    Printed typeToTypeNodeWorker(Type* type);
    Printed enumLikeTypeToTypeNode(Type* type);
    Printed conditionalTypeToTypeNode(ConditionalType* type);
    Printed typeToTypeNodeOrCircularityElision(Type* type);
    Printed createMappedTypeNodeFromType(MappedType* type);
    Printed createAnonymousTypeNode(Type* type);
    Symbol* getSymbolForTypeOfFunction(Type* type);
    template <class Transform>
    Printed visitAndTransformType(Type* type, Transform transform);
    Printed createTypeNodeFromObjectType(Type* type);
    Printed typeReferenceToTypeNode(Type* type);
    Printed tupleToTypeNode(Type* type, const TypeVec& typeArguments);
    std::string createTypeNodesFromResolvedType(const ResolvedMembers* resolved, bool isReverseMapped);
    bool shouldUsePlaceholderForProperty(Symbol* propertySymbol);
    void addPropertyToElementList(Symbol* propertySymbol, std::vector<std::string>& typeElements);
    PrintedList mapToTypeNodes(const TypeVec* types, bool isBareList = false);
    std::string indexInfoToIndexSignature(IndexInfo* indexInfo, const Printed* placeholder);
    TypeVec formatUnionTypes(const TypeVec& types);
    // signatures
    std::string signatureToSignatureDeclaration(Signature* signature, Kind kind,
                                                const std::string& name = std::string());
    std::string typeParameterToDeclaration(Type* type);
    std::string typeParameterToDeclarationWithConstraint(Type* type, const Printed* constraint);
    std::string symbolToParameterDeclaration(Symbol* parameterSymbol);
    std::string typePredicateToTypePredicateNode(TypePredicate* predicate);
    Printed serializeTypeForDeclaration(Type* type, Symbol* symbol, const Node* parameter);
    std::string serializeReturnTypeForSignature(Signature* signature);
    // types as the syntax shows them
    template <class Print>
    auto attempt(Print print);
    std::string addUndefinedForParameter(const Node* parameter, Type* type, const Printed& printed);
    std::optional<std::string> syntacticParameter(Node* parameter);
    std::optional<std::string> syntacticSignature(Node* function, Signature* signature, std::string_view returnMark);
    std::optional<std::string> syntacticReturnType(Signature* signature);
    std::optional<Printed> syntacticTypeOfExpression(Node* expression, Type* type, bool isConst);
    std::optional<Printed> syntacticObjectLiteral(Node* expression, Type* type, bool isConst);
    // names
    SymbolVec lookupSymbolChain(Symbol* symbol, std::uint32_t meaning, bool yieldModuleSymbol = false);
    SymbolVec getSymbolChain(Symbol* symbol, std::uint32_t meaning, bool endOfChain, bool yieldModuleSymbol);
    std::string getNameOfSymbolAsWritten(Symbol* symbol);
    std::optional<std::string> getNameOfSymbolFromNameType(Symbol* symbol);
    std::string nameInChain(const SymbolVec& chain, std::size_t index, bool& isDefined);
    Printed createAccessFromSymbolChain(const SymbolVec& chain, std::size_t index,
                                        std::size_t stopper, const PrintedList* typeArguments);
    Printed symbolToTypeNode(Symbol* symbol, std::uint32_t meaning, const PrintedList* typeArguments = nullptr);
    std::string importAttributesOfModule(const Symbol* moduleSymbol);
    std::string symbolToExpression(Symbol* symbol, std::uint32_t meaning);
    std::string createExpressionFromSymbolChain(const SymbolVec& chain, std::size_t index);
    std::string symbolToEntityName(Symbol* symbol, std::uint32_t meaning);
    std::string getPropertyNameNodeForSymbol(Symbol* symbol, const Node* outerDeclaration);
    // type nodes of the source that are printed again
    Type* getTypeOfReusableNode(Node* node);
    Printed reuseTypeNode(Node* node);
    Printed visitExistingNode(Node* node);
    std::optional<Printed> visitExistingNodeWorker(Node* node);
    std::string visitExistingMember(Node* member);
    std::string visitExistingSignature(Node* node, std::string_view returnMark);
    std::string visitExistingTypeParameter(Node* node);
    std::string visitExistingName(Node* name);
    bool trackExistingEntityName(Node* name, std::uint32_t meaning);
    std::optional<Printed> visitExistingReference(Node* node, bool isTypeOf);
    std::optional<Printed> visitExistingList(NodeList list);
};

/// Puts a field back when the scope ends.
template <class T>
struct Restore
{
    T& place;
    T saved;
    explicit Restore(T& field) : place(field), saved(field) {}
    ~Restore() { place = saved; }
    Restore(const Restore&) = delete;
    Restore& operator=(const Restore&) = delete;
};

bool NodeBuilder::checkTruncationLength()
{
    if (!truncating)
        truncating = approximateLength > (flags & TypeFormatFlags::NoTruncation
                                              ? kNoTruncationMaximumTruncationLength
                                              : kDefaultMaximumTruncationLength);
    return truncating;
}

Printed NodeBuilder::createElidedInformationPlaceholder()
{
    approximateLength += 3;
    return {flags & TypeFormatFlags::NoTruncation ? "any" : "..."};
}

Printed NodeBuilder::typeToTypeNode(Type* type)
{
    const Restore<std::uint32_t> restoreFlags(flags);
    return typeToTypeNodeWorker(type);
}

Printed NodeBuilder::typeToTypeNodeWorker(Type* type)
{
    const auto keyword = [this](const char* text, std::size_t cost) {
        approximateLength += cost;
        return Printed{text};
    };
    const bool inTypeAlias = (flags & TypeFormatFlags::InTypeAlias) != 0;
    flags &= ~std::uint32_t(TypeFormatFlags::InTypeAlias);
    if (!type)
        return keyword("any", 3);
    if (!(flags & TypeFormatFlags::NoTypeReduction))
        type = c.getReducedType(type);

    if (type->flags & TypeFlags::Any) {
        if (type->aliasSymbol) {
            // A name that means nothing: as it was written.
            std::string name(str(type->aliasSymbol->escapedName));
            for (const Symbol* parent = type->aliasSymbol->parent; parent; parent = parent->parent)
                name = std::string(str(parent->escapedName)) + "." + name;
            const PrintedList typeArguments = mapToTypeNodes(type->aliasTypeArguments);
            return withArguments(std::move(name), Kind::TypeReference, &typeArguments);
        }
        if (type == c.unresolvedType)
            return {"/*unresolved*/ any"};
        return keyword(type == c.intrinsicMarkerType ? "intrinsic" : "any", 3);
    }
    if (type->flags & TypeFlags::Unknown)
        return keyword("unknown", 0);
    if (type->flags & TypeFlags::String)
        return keyword("string", 6);
    if (type->flags & TypeFlags::Number)
        return keyword("number", 6);
    if (type->flags & TypeFlags::BigInt)
        return keyword("bigint", 6);
    if ((type->flags & TypeFlags::Boolean) && !type->aliasSymbol)
        return keyword("boolean", 7);
    if (type->flags & TypeFlags::EnumLike)
        return enumLikeTypeToTypeNode(type);
    if (type->flags & TypeFlags::StringLiteral) {
        const std::string_view value = str(static_cast<LiteralType*>(type)->stringValue);
        approximateLength += value.size() + 2;
        return {quoted(value)};
    }
    if (type->flags & TypeFlags::NumberLiteral) {
        std::string value = numberToString(static_cast<LiteralType*>(type)->numberValue);
        approximateLength += value.size();
        return {std::move(value)};
    }
    if (type->flags & TypeFlags::BigIntLiteral) {
        std::string value = std::string(str(static_cast<LiteralType*>(type)->stringValue)) + "n";
        approximateLength += value.size();
        return {std::move(value)};
    }
    if (type->flags & TypeFlags::BooleanLiteral)
        return static_cast<LiteralType*>(type)->booleanValue ? keyword("true", 4) : keyword("false", 5);
    if (type->flags & TypeFlags::UniqueESSymbol) {
        if (!(flags & TypeFormatFlags::AllowUniqueESSymbolType) &&
            c.isValueSymbolAccessible(type->symbol, enclosingDeclaration)) {
            approximateLength += 6;
            return symbolToTypeNode(type->symbol, SymbolFlags::Value);
        }
        approximateLength += 13;
        return {"unique symbol", Kind::TypeOperator, Kind::UniqueKeyword};
    }
    if (type->flags & TypeFlags::Void)
        return keyword("void", 4);
    if (type->flags & TypeFlags::Undefined)
        return keyword("undefined", 9);
    if (type->flags & TypeFlags::Null)
        return keyword("null", 4);
    if (type->flags & TypeFlags::Never)
        return keyword("never", 5);
    if (type->flags & TypeFlags::ESSymbol)
        return keyword("symbol", 6);
    if (type->flags & TypeFlags::NonPrimitive)
        return keyword("object", 6);
    if (c.isThisTypeParameter(type))
        return keyword("this", 4);

    if (!inTypeAlias && type->aliasSymbol &&
        ((flags & TypeFormatFlags::UseAliasDefinedOutsideCurrentScope) ||
         c.isTypeSymbolAccessible(type->aliasSymbol, enclosingDeclaration))) {
        const PrintedList typeArguments = mapToTypeNodes(type->aliasTypeArguments);
        if (isReservedMemberName(type->aliasSymbol->escapedName) && !(type->aliasSymbol->flags & SymbolFlags::Class))
            return withArguments(std::string(), Kind::TypeReference, &typeArguments);
        if (typeArguments.size() == 1 && type->aliasSymbol == c.globalArrayType->symbol)
            return arrayOf(typeArguments[0]);
        return symbolToTypeNode(type->aliasSymbol, SymbolFlags::Type, &typeArguments);
    }

    if (type->objectFlags & ObjectFlags::Reference && type->flags & TypeFlags::Object)
        return static_cast<TypeReference*>(type)->node
                   ? visitAndTransformType(type,
                                           [this](Type* t) { return typeReferenceToTypeNode(t); })
                   : typeReferenceToTypeNode(type);
    if ((type->flags & TypeFlags::TypeParameter) ||
        (type->flags & TypeFlags::Object && type->objectFlags & ObjectFlags::ClassOrInterface)) {
        if ((type->flags & TypeFlags::TypeParameter) && inferTypeParameters &&
            c.containsType(*inferTypeParameters, type)) {
            approximateLength += symbolName(type->symbol).size() + 6;
            Printed constraintNode;
            Type* const constraint = c.getConstraintOfTypeParameter(type);
            bool isWritten = false;
            if (constraint) {
                // A constraint that follows from where the "infer" stands is not written.
                Type* const inferredConstraint = c.getInferredTypeParameterConstraint(
                    static_cast<TypeParameter*>(type), /*omitTypeReferences*/ true);
                if (!inferredConstraint || !c.isTypeIdenticalTo(constraint, inferredConstraint)) {
                    approximateLength += 9;
                    constraintNode = typeToTypeNode(constraint);
                    isWritten = true;
                }
            }
            return {"infer " + typeParameterToDeclarationWithConstraint(
                                   type, isWritten ? &constraintNode : nullptr),
                    Kind::InferType};
        }
        if (type->symbol)
            return symbolToTypeNode(type->symbol, SymbolFlags::Type);
        // The two sides of a variance check (TS2636).
        if (c.varianceTypeParameter && (type == c.markerSubTypeForCheck || type == c.markerSuperTypeForCheck))
            return {(type == c.markerSubTypeForCheck ? "sub-" : "super-") + symbolName(c.varianceTypeParameter->symbol), Kind::TypeReference};
        return {"?", Kind::TypeReference};
    }
    if ((type->flags & TypeFlags::Union) && static_cast<UnionType*>(type)->origin)
        type = static_cast<UnionType*>(type)->origin;
    if (type->flags & TypeFlags::UnionOrIntersection) {
        const bool isUnion = (type->flags & TypeFlags::Union) != 0;
        const TypeVec& members = static_cast<UnionOrIntersectionType*>(type)->types;
        const TypeVec types = isUnion ? formatUnionTypes(members) : members;
        if (types.size() == 1)
            return typeToTypeNode(types[0]);
        PrintedList typeNodes = mapToTypeNodes(&types, /*isBareList*/ true);
        for (Printed& p : typeNodes)
            p.text = parenthesizeConstituent(p);
        return {join(typeNodes, isUnion ? " | " : " & "), isUnion ? Kind::UnionType : Kind::IntersectionType};
    }
    if ((type->flags & TypeFlags::Object) && (type->objectFlags & (ObjectFlags::Anonymous | ObjectFlags::Mapped)))
        return createAnonymousTypeNode(type);
    if (type->flags & TypeFlags::Index) {
        approximateLength += 6;
        const Printed indexed = typeToTypeNode(static_cast<IndexType*>(type)->type);
        return {"keyof " + parenthesizeConstituent(indexed), Kind::TypeOperator, Kind::KeyOfKeyword};
    }
    if (type->flags & TypeFlags::TemplateLiteral) {
        const auto* const literal = static_cast<TemplateLiteralType*>(type);
        std::string text = "`" + escapeTemplateText(str(literal->texts[0]));
        for (std::size_t i = 0; i < literal->types.size(); ++i)
            text += "${" + typeToTypeNode(literal->types[i]).text + "}" +
                    escapeTemplateText(str(literal->texts[i + 1]));
        approximateLength += 2;
        return {text + "`"};
    }
    if (type->flags & TypeFlags::StringMapping) {
        const PrintedList typeArguments{typeToTypeNode(static_cast<StringMappingType*>(type)->type)};
        return symbolToTypeNode(type->symbol, SymbolFlags::Type, &typeArguments);
    }
    if (type->flags & TypeFlags::IndexedAccess) {
        const Printed objectType = typeToTypeNode(static_cast<IndexedAccessType*>(type)->objectType);
        const Printed indexType = typeToTypeNode(static_cast<IndexedAccessType*>(type)->indexType);
        approximateLength += 2;
        return {parenthesizeNonArrayTypeOfPostfixType(objectType) + "[" + indexType.text + "]",
                Kind::IndexedAccessType};
    }
    if (type->flags & TypeFlags::Conditional)
        return visitAndTransformType(type, [this](Type* t) {
            return conditionalTypeToTypeNode(static_cast<ConditionalType*>(t));
        });
    if (type->flags & TypeFlags::Substitution) {
        const Printed base = typeToTypeNode(static_cast<SubstitutionType*>(type)->baseType);
        Symbol* const noInferSymbol = c.isNoInferType(type)
                                          ? c.getGlobalTypeSymbol("NoInfer", /*reportErrors*/ false)
                                          : nullptr;
        if (!noInferSymbol)
            return base;
        const PrintedList typeArguments{base};
        return symbolToTypeNode(noInferSymbol, SymbolFlags::Type, &typeArguments);
    }
    return {"any"};
}

Printed NodeBuilder::enumLikeTypeToTypeNode(Type* type)
{
    if (!(type->symbol->flags & SymbolFlags::EnumMember))
        return symbolToTypeNode(type->symbol, SymbolFlags::Type);
    Symbol* const parentSymbol = c.getParentOfSymbol(type->symbol);
    Printed parentName = symbolToTypeNode(parentSymbol, SymbolFlags::Type);
    if (c.getDeclaredTypeOfSymbol(parentSymbol) == type)
        return parentName;
    const std::string memberName = symbolName(type->symbol);
    if (isIdentifierText(memberName))
        return appendReferenceToType(parentName, {memberName, Kind::TypeReference});
    // The member has no name a type could have: "(typeof E)["x y"]".
    const std::string object = parentName.kind == Kind::ImportType
                                   ? "typeof " + parentName.text
                                   : "(typeof " + parentName.text + ")";
    return {object + "[" + quoted(memberName) + "]", Kind::IndexedAccessType};
}

Printed NodeBuilder::conditionalTypeToTypeNode(ConditionalType* type)
{
    const Printed checkType = typeToTypeNode(type->checkType);
    approximateLength += 15;
    const TypeVec* const saveInferTypeParameters = inferTypeParameters;
    inferTypeParameters = type->root->inferTypeParameters;
    const Printed extendsType = typeToTypeNode(type->extendsType);
    inferTypeParameters = saveInferTypeParameters;
    const Printed trueType = typeToTypeNodeOrCircularityElision(c.getTrueTypeFromConditionalType(type));
    const Printed falseType = typeToTypeNodeOrCircularityElision(c.getFalseTypeFromConditionalType(type));
    return {parenthesizeCheckType(checkType) + " extends " + parenthesizeExtendsType(extendsType) +
                " ? " + trueType.text + " : " + falseType.text,
            Kind::ConditionalType};
}

Printed NodeBuilder::typeToTypeNodeOrCircularityElision(Type* type)
{
    if (!(type->flags & TypeFlags::Union))
        return typeToTypeNode(type);
    if (visitedTypes.count(type->id))
        return createElidedInformationPlaceholder();
    return visitAndTransformType(type, [this](Type* t) { return typeToTypeNode(t); });
}

Printed NodeBuilder::createMappedTypeNodeFromType(MappedType* type)
{
    const Node* const declaration = type->declaration;
    const auto modifier = [](const Node* token, const char* text) {
        if (!token)
            return std::string();
        return (token->kind == Kind::PlusToken ? "+" : token->kind == Kind::MinusToken ? "-" : "") + std::string(text);
    };
    Type* const templateType = c.getTemplateTypeFromMappedType(type);
    Type* const typeParameter = c.getTypeParameterFromMappedType(type);
    Printed constraint;
    if (c.isMappedTypeWithKeyofConstraintDeclaration(type)) {
        // The "keyof" stays, also where the constraint is worked out to a union of names.
        const Printed modifiersType = typeToTypeNode(c.getModifiersTypeFromMappedType(type));
        constraint = {"keyof " + parenthesizeConstituent(modifiersType), Kind::TypeOperator, Kind::KeyOfKeyword};
    } else {
        constraint = typeToTypeNode(c.getConstraintTypeFromMappedType(type));
    }
    std::string text = "{ " + modifier(declaration->token, "readonly ") + "[" +
                       getNameOfSymbolAsWritten(typeParameter->symbol) + " in " + constraint.text;
    if (declaration->expression)
        text += " as " + typeToTypeNode(c.getNameTypeFromMappedType(type)).text;
    const bool includesOptional = (c.getMappedTypeModifiers(type) & MappedTypeModifiers::IncludeOptional) != 0;
    text += "]" + modifier(declaration->body, "?") + ": " +
            typeToTypeNode(c.removeMissingType(templateType, includesOptional)).text + "; }";
    approximateLength += 10;
    return {std::move(text)};
}

/// The type alias a type literal is written in: "type A = { ... }".
Symbol* getTypeAliasForTypeLiteral(Checker& c, const Type* type)
{
    if (type->symbol && (type->symbol->flags & SymbolFlags::TypeLiteral) && !type->symbol->declarations.empty()) {
        const Node* const node = walkUpParenthesizedTypes(type->symbol->declarations[0]->parent);
        if (node && node->kind == Kind::TypeAliasDeclaration)
            return c.getSymbolOfDeclaration(node);
    }
    return nullptr;
}

bool isClassInstanceSide(Checker& c, Type* type)
{
    return type->symbol && (type->symbol->flags & SymbolFlags::Class) &&
           (type == c.getDeclaredTypeOfClassOrInterface(type->symbol) ||
            ((type->flags & TypeFlags::Object) && (type->objectFlags & ObjectFlags::IsClassInstanceClone)));
}

/// A static method or a function that is not local can be named with "typeof". It is done where the type is inside itself.
/// Gives the symbol to name: the variable for the function in "const f = () => f".
Symbol* NodeBuilder::getSymbolForTypeOfFunction(Type* type)
{
    if (!visitedTypes.count(type->id))
        return nullptr;
    Symbol* symbol = type->symbol;
    const bool isStaticMethodSymbol =
        (symbol->flags & SymbolFlags::Method) &&
        some(symbol->declarations, [](const Node* d) { return isStatic(d); });
    const bool isNonLocalFunctionSymbol =
        (symbol->flags & SymbolFlags::Function) &&
        (symbol->parent || some(symbol->declarations, [](const Node* d) {
             return d->parent && (d->parent->kind == Kind::SourceFile || d->parent->kind == Kind::ModuleBlock);
         }));
    if (!isStaticMethodSymbol && !isNonLocalFunctionSymbol) {
        const Node* const variable =
            (symbol->flags & SymbolFlags::Function) && symbol->valueDeclaration ? symbol->valueDeclaration->parent : nullptr;
        if (!variable || variable->kind != Kind::VariableDeclaration || variable->name->kind != Kind::Identifier ||
            variable->parent->kind != Kind::VariableDeclarationList || variable->parent->parent->kind != Kind::VariableStatement)
            return nullptr;
        const Kind container = variable->parent->parent->parent->kind;
        if (container != Kind::SourceFile && container != Kind::ModuleBlock)
            return nullptr;
        symbol = c.getSymbolOfDeclaration(variable);
    }
    return !(flags & TypeFormatFlags::UseStructuralFallback) || c.isValueSymbolAccessible(symbol, enclosingDeclaration) ? symbol : nullptr;
}

Printed NodeBuilder::createAnonymousTypeNode(Type* type)
{
    Symbol* const symbol = type->symbol;
    if (!symbol)
        return createTypeNodeFromObjectType(type);
    const auto fromObjectType = [this](Type* t) { return createTypeNodeFromObjectType(t); };
    if (type->objectFlags & ObjectFlags::InstantiationExpressionType && !(type->objectFlags & ObjectFlags::Mapped)) {
        // "typeof f<string>": as it is written, when it was a type.
        Node* const existing = static_cast<ObjectType*>(type)->node;
        if (visitedTypes.count(type->id))
            return createElidedInformationPlaceholder();
        if (existing && existing->kind == Kind::TypeQuery && getTypeOfReusableNode(existing) == type) {
            // (A name that can not be reached from here comes back to this type.)
            visitedTypes.insert(type->id);
            const Printed result = reuseTypeNode(existing);
            visitedTypes.erase(type->id);
            return result;
        }
        return visitAndTransformType(type, fromObjectType);
    }
    const std::uint32_t isInstanceType = isClassInstanceSide(c, type) ? SymbolFlags::Type : SymbolFlags::Value;
    const Node* const declaration = symbol->valueDeclaration;
    const auto isClassToExpand = [&]() {
        return declaration && isClassLike(declaration) &&
               (flags & TypeFormatFlags::WriteClassExpressionAsTypeLiteral) &&
               (declaration->kind != Kind::ClassDeclaration ||
                c.isSymbolAccessible(symbol, enclosingDeclaration, isInstanceType, false)
                        .accessibility != Accessibility::Accessible);
    };
    // Classes, enums and namespaces have a name: "typeof C".
    if (((symbol->flags & SymbolFlags::Class) && !c.getBaseTypeVariableOfClass(symbol) && !isClassToExpand()) ||
        (symbol->flags & (SymbolFlags::Enum | SymbolFlags::ValueModule)))
        return symbolToTypeNode(symbol, isInstanceType);
    if (Symbol* const function = getSymbolForTypeOfFunction(type))
        return symbolToTypeNode(function, SymbolFlags::Value);
    if (visitedTypes.count(type->id)) {
        // The type is inside itself: only an alias can say so.
        if (Symbol* const typeAlias = getTypeAliasForTypeLiteral(c, type))
            return symbolToTypeNode(typeAlias, SymbolFlags::Type);
        return createElidedInformationPlaceholder();
    }
    return visitAndTransformType(type, fromObjectType);
}

/// Runs "transform" while the type counts as visited, and stops where one symbol is too deep inside itself.
template <class Transform>
Printed NodeBuilder::visitAndTransformType(Type* type, Transform transform)
{
    if (checkTruncationLength())
        return createElidedInformationPlaceholder();
    const bool isObject = (type->flags & TypeFlags::Object) != 0;
    // Types that were inferred in reverse can grow at each step, so that none is inside itself.
    int notCounted = 0;
    int& reverseMappedDepth =
        isObject && (type->objectFlags & ObjectFlags::ReverseMapped)
            ? symbolDepth[(std::uint64_t(1) << 40) |
                          static_cast<MappedType*>(static_cast<ReverseMappedType*>(type)->mappedType)->declaration->id]
            : notCounted;
    if (reverseMappedDepth >= 100) {
        truncating = true;
        return createElidedInformationPlaceholder();
    }
    const Restore<int> restoreDepth(reverseMappedDepth);
    ++reverseMappedDepth;
    const bool isConstructorObject = isObject && (type->objectFlags & ObjectFlags::Anonymous) &&
                                     type->symbol && (type->symbol->flags & SymbolFlags::Class);
    std::uint64_t id = 0;
    if (isObject && (type->objectFlags & ObjectFlags::Reference) && static_cast<TypeReference*>(type)->node)
        id = (std::uint64_t(1) << 40) | static_cast<TypeReference*>(type)->node->id;
    else if (type->flags & TypeFlags::Conditional)
        id = (std::uint64_t(1) << 40) | static_cast<ConditionalType*>(type)->root->node->id;
    else if (type->symbol)
        id = (std::uint64_t(isConstructorObject ? 3 : 2) << 40) | type->symbol->id;
    int depth = 0;
    if (id) {
        depth = symbolDepth[id];
        if (depth > 10)
            return createElidedInformationPlaceholder();
        symbolDepth[id] = depth + 1;
    }
    visitedTypes.insert(type->id);
    Printed result = transform(type);
    visitedTypes.erase(type->id);
    if (id)
        symbolDepth[id] = depth;
    return result;
}

Printed NodeBuilder::createTypeNodeFromObjectType(Type* type)
{
    if (c.isGenericMappedType(type) || ((type->objectFlags & ObjectFlags::Mapped) &&
                                        static_cast<MappedType*>(type)->containsError))
        return createMappedTypeNodeFromType(static_cast<MappedType*>(type));
    const ResolvedMembers* const resolved = c.resolveStructuredTypeMembers(type);
    const SignatureVec& callSignatures = resolved->callSignatures;
    const SignatureVec& constructSignatures = resolved->constructSignatures;
    if (c.getPropertiesOfMembers(resolved).empty() && resolved->indexInfos.empty()) {
        if (callSignatures.empty() && constructSignatures.empty()) {
            approximateLength += 2;
            return {"{}"};
        }
        if (callSignatures.size() == 1 && constructSignatures.empty())
            return {signatureToSignatureDeclaration(callSignatures[0], Kind::FunctionType), Kind::FunctionType};
        if (constructSignatures.size() == 1 && callSignatures.empty())
            return {signatureToSignatureDeclaration(constructSignatures[0], Kind::ConstructorType),
                    Kind::ConstructorType};
    }
    // A type literal cannot have an abstract construct signature: an intersection with constructor types says it.
    TypeVec types;
    SignatureVec concrete;
    for (Signature* s : constructSignatures) {
        if (s->flags & SignatureFlags::Abstract)
            types.push_back(c.getOrCreateTypeFromSignature(s));
        else
            concrete.push_back(s);
    }
    if (!types.empty()) {
        const std::size_t propertyCount =
            flags & TypeFormatFlags::WriteClassExpressionAsTypeLiteral
                ? std::size_t(std::count_if(
                      c.getPropertiesOfMembers(resolved).begin(), c.getPropertiesOfMembers(resolved).end(),
                      [](const Symbol* p) { return !(p->flags & SymbolFlags::Prototype); }))
                : c.getPropertiesOfMembers(resolved).size();
        if (callSignatures.size() + concrete.size() + resolved->indexInfos.size() + propertyCount) {
            Type*& rest = c.objectTypesWithoutAbstractConstructSignatures[resolved];
            if (!rest)
                rest = c.createAnonymousType(type->symbol, resolved->members, callSignatures,
                                             concrete, resolved->indexInfos);
            types.push_back(rest);
        }
        return typeToTypeNode(c.getIntersectionType(types));
    }
    const Restore<std::uint32_t> restoreFlags(flags);
    std::string members = createTypeNodesFromResolvedType(
        resolved, (type->objectFlags & ObjectFlags::ReverseMapped) != 0);
    approximateLength += 2;
    return {members.empty() ? "{}" : "{ " + members + " }"};
}

Printed NodeBuilder::tupleToTypeNode(Type* type, const TypeVec& typeArguments)
{
    if (checkTruncationLength())
        return createElidedInformationPlaceholder();
    const auto* const target = static_cast<TupleType*>(c.getTargetOfReference(type));
    TypeVec elementTypes(typeArguments.begin(),
                         typeArguments.begin() +
                             std::ptrdiff_t(std::min(typeArguments.size(),
                                                     std::size_t(c.getTypeReferenceArity(type)))));
    for (std::size_t i = 0; i < elementTypes.size(); ++i)
        elementTypes[i] = c.removeMissingType(elementTypes[i], (target->elementFlags[i] & ElementFlags::Optional) != 0);
    PrintedList elements = mapToTypeNodes(&elementTypes);
    for (std::size_t i = 0; i < elements.size() && i < target->elementFlags.size(); ++i) {
        Printed& element = elements[i];
        const std::uint32_t elementFlags = target->elementFlags[i];
        Node* const label = i < target->labeledElementDeclarations.size()
                                ? target->labeledElementDeclarations[i]
                                : nullptr;
        if (label) {
            element.text =
                (elementFlags & ElementFlags::Variable ? "..." : "") +
                std::string(str(c.getTupleElementLabel(label, int(i), elementFlags, nullptr))) +
                (elementFlags & ElementFlags::Optional ? "?: " : ": ") +
                (elementFlags & ElementFlags::Rest ? arrayOf(element) : element).text;
        } else if (elementFlags & ElementFlags::Variable) {
            element.text = "..." + (elementFlags & ElementFlags::Rest ? arrayOf(element) : element).text;
        } else if (elementFlags & ElementFlags::Optional) {
            element.text = parenthesizeNonArrayTypeOfPostfixType(element) + "?";
        }
    }
    const Printed tuple{"[" + join(elements, ", ") + "]", Kind::TupleType};
    return target->readonly ? readonlyOf(tuple) : tuple;
}

Printed NodeBuilder::typeReferenceToTypeNode(Type* type)
{
    InterfaceType* const target = c.getTargetOfReference(type);
    const TypeVec typeArguments = c.getTypeArguments(type);
    if (target == c.globalArrayType || target == c.globalReadonlyArrayType) {
        if (flags & TypeFormatFlags::WriteArrayAsGenericType) {
            const PrintedList arguments{typeToTypeNode(typeArguments[0])};
            return withArguments(target == c.globalArrayType ? "Array" : "ReadonlyArray",
                                 Kind::TypeReference, &arguments);
        }
        if (checkTruncationLength())
            return createElidedInformationPlaceholder();
        const Printed array = arrayOf(typeToTypeNode(typeArguments[0]));
        return target == c.globalArrayType ? array : readonlyOf(array);
    }
    if (target->objectFlags & ObjectFlags::Tuple)
        return tupleToTypeNode(type, typeArguments);
    const Node* const declaration = type->symbol->valueDeclaration;
    if ((flags & TypeFormatFlags::WriteClassExpressionAsTypeLiteral) && declaration && isClassLike(declaration) &&
        !c.isValueSymbolAccessible(type->symbol, enclosingDeclaration))
        return createAnonymousTypeNode(type);

    std::size_t i = 0;
    std::optional<Printed> resultType;
    if (const TypeVec* const outerTypeParameters = target->outerTypeParameters) {
        const std::size_t length = outerTypeParameters->size();
        while (i < length) {
            // The arguments for the type parameters of one container. Where they are the parameters themselves, they are not shown.
            const std::size_t start = i;
            Symbol* const parent = c.getParentSymbolOfTypeParameter(
                static_cast<TypeParameter*>((*outerTypeParameters)[i]));
            do {
                ++i;
            } while (i < length && c.getParentSymbolOfTypeParameter(static_cast<TypeParameter*>(
                                       (*outerTypeParameters)[i])) == parent);
            if (!std::equal(outerTypeParameters->begin() + std::ptrdiff_t(start),
                            outerTypeParameters->begin() + std::ptrdiff_t(i),
                            typeArguments.begin() + std::ptrdiff_t(start))) {
                const TypeVec slice(typeArguments.begin() + std::ptrdiff_t(start),
                                    typeArguments.begin() + std::ptrdiff_t(i));
                const PrintedList arguments = mapToTypeNodes(&slice);
                const Restore<std::uint32_t> restoreFlags(flags);
                flags |= kForbidIndexedAccessSymbolReferences;
                const Printed ref = symbolToTypeNode(parent, SymbolFlags::Type, &arguments);
                resultType = resultType ? appendReferenceToType(*resultType, ref) : ref;
            }
        }
    }
    PrintedList arguments;
    if (!typeArguments.empty()) {
        std::size_t typeParameterCount = 0;
        if (target->typeParameters) {
            typeParameterCount = std::min(target->typeParameters->size(), typeArguments.size());
            // Of these types the arguments that are the defaults are not shown.
            if (target == c.getGlobalIterableType(false) ||
                target == c.getGlobalIterableIteratorType(false) ||
                target == c.getGlobalAsyncIterableType(false) ||
                target == c.getGlobalAsyncIterableIteratorType(false)) {
                const Node* const node = static_cast<TypeReference*>(type)->node;
                if (!node || node->kind != Kind::TypeReference || node->typeArguments().size() < typeParameterCount) {
                    for (; typeParameterCount > 0; --typeParameterCount) {
                        Type* const defaultType = c.getDefaultFromTypeParameter(
                            (*target->typeParameters)[typeParameterCount - 1]);
                        if (!defaultType || !c.isTypeIdenticalTo(typeArguments[typeParameterCount - 1], defaultType))
                            break;
                    }
                }
            }
        }
        if (typeParameterCount > i) {
            const TypeVec slice(typeArguments.begin() + std::ptrdiff_t(i),
                                typeArguments.begin() + std::ptrdiff_t(typeParameterCount));
            arguments = mapToTypeNodes(&slice);
        }
    }
    const Restore<std::uint32_t> restoreFlags(flags);
    flags |= kForbidIndexedAccessSymbolReferences;
    const Printed finalRef = symbolToTypeNode(type->symbol, SymbolFlags::Type, &arguments);
    return resultType ? appendReferenceToType(*resultType, finalRef) : finalRef;
}

std::string NodeBuilder::createTypeNodesFromResolvedType(const ResolvedMembers* resolved, bool isReverseMapped)
{
    if (checkTruncationLength())
        return "...;";
    std::vector<std::string> typeElements;
    for (Signature* signature : resolved->callSignatures)
        typeElements.push_back(signatureToSignatureDeclaration(signature, Kind::CallSignature) + ";");
    for (Signature* signature : resolved->constructSignatures)
        typeElements.push_back(signatureToSignatureDeclaration(signature, Kind::ConstructSignature) + ";");
    for (IndexInfo* info : resolved->indexInfos) {
        std::optional<Printed> placeholder;
        if (isReverseMapped)
            placeholder = createElidedInformationPlaceholder();
        // An index signature that comes from computed names is written with these names, when all can be named here.
        const auto canBeNamed = [this](const Node* component) {
            Node* const name = component->name;
            return name && name->kind == Kind::ComputedPropertyName &&
                   isEntityNameExpression(name->expression) && enclosingDeclaration &&
                   isEntityNameVisible(c, name->expression, enclosingDeclaration);
        };
        if (!info->components.empty() && std::all_of(info->components.begin(), info->components.end(), canBeNamed)) {
            for (Node* component : info->components) {
                if (c.hasLateBindableName(component))
                    continue;  // it is a property of its own
                const bool isOptional = component->token && component->token->kind == Kind::QuestionToken;
                const Printed type = placeholder ? *placeholder : typeToTypeNode(c.getTypeOfSymbol(component->symbol));
                typeElements.push_back((info->isReadonly ? "readonly " : "") + std::string("[") +
                                       entityNameToString(component->name->expression) + "]" +
                                       (isOptional ? "?: " : ": ") + type.text + ";");
            }
            continue;
        }
        typeElements.push_back(indexInfoToIndexSignature(info, placeholder ? &*placeholder : nullptr) + ";");
    }
    const SymbolVec properties = c.getPropertiesOfMembers(resolved);
    const std::size_t count = properties.size();
    for (std::size_t i = 1; i <= count; ++i) {
        Symbol* const property = properties[i - 1];
        if ((flags & TypeFormatFlags::WriteClassExpressionAsTypeLiteral) && (property->flags & SymbolFlags::Prototype))
            continue;
        if (checkTruncationLength() && i + 3 < count) {
            typeElements.push_back("... " + std::to_string(count - i) + " more ...;");
            addPropertyToElementList(properties[count - 1], typeElements);
            break;
        }
        addPropertyToElementList(property, typeElements);
    }
    std::string text;
    for (const std::string& element : typeElements) {
        if (!text.empty())
            text += ' ';
        text += element;
    }
    return text;
}

/// Reverse mapped types may go on without end: a placeholder stands for a property that is inside itself, or too deep.
bool NodeBuilder::shouldUsePlaceholderForProperty(Symbol* propertySymbol)
{
    if (!(propertySymbol->checkFlags & CheckFlags::ReverseMapped))
        return false;
    if (std::find(reverseMappedStack.begin(), reverseMappedStack.end(), propertySymbol) != reverseMappedStack.end())
        return true;
    if (!reverseMappedStack.empty()) {
        const Type* const last = c.getSymbolLinks(reverseMappedStack.back()).extra().propertyType;
        if (!last || !(last->flags & TypeFlags::Object) || !(last->objectFlags & ObjectFlags::Anonymous))
            return true;
    }
    constexpr std::size_t depth = 3;
    if (reverseMappedStack.size() < depth)
        return false;
    const Symbol* const mappedSymbol = c.getSymbolLinks(propertySymbol).property.read().mappedType->symbol;
    return std::all_of(reverseMappedStack.end() - std::ptrdiff_t(depth), reverseMappedStack.end(),
                       [&](const Symbol* prop) { return c.getSymbolLinks(prop).property.read().mappedType->symbol == mappedSymbol; });
}

void NodeBuilder::addPropertyToElementList(Symbol* propertySymbol, std::vector<std::string>& typeElements)
{
    const bool propertyIsReverseMapped = (propertySymbol->checkFlags & CheckFlags::ReverseMapped) != 0;
    const bool usePlaceholder = shouldUsePlaceholderForProperty(propertySymbol);
    Type* const propertyType = usePlaceholder ? c.anyType : c.getNonMissingTypeOfSymbol(propertySymbol);
    const Node* const saveEnclosingDeclaration = enclosingDeclaration;
    // The name is as it is seen from where the property is declared.
    if (propertySymbol->valueDeclaration)
        enclosingDeclaration = propertySymbol->valueDeclaration;
    else if (!propertySymbol->declarations.empty())
        enclosingDeclaration = propertySymbol->declarations[0];
    const std::string propertyName = getPropertyNameNodeForSymbol(propertySymbol, saveEnclosingDeclaration);
    enclosingDeclaration = saveEnclosingDeclaration;
    approximateLength += lengthOfSymbolName(propertySymbol) + 1;

    if (propertySymbol->flags & SymbolFlags::Accessor) {
        Type* const writeType = c.getWriteTypeOfSymbol(propertySymbol);
        if (!isErrorType(c, propertyType) && !isErrorType(c, writeType)) {
            const Node* const propDeclaration = getDeclarationOfKind(propertySymbol, Kind::PropertyDeclaration);
            const bool isInClass = propertySymbol->parent && (propertySymbol->parent->flags & SymbolFlags::Class);
            if (propertyType != writeType || (isInClass && !propDeclaration)) {
                if (Node* const getter = getDeclarationOfKind(propertySymbol, Kind::GetAccessor))
                    typeElements.push_back(
                        signatureToSignatureDeclaration(c.getSignatureFromDeclaration(getter),
                                                        Kind::GetAccessor, propertyName) +
                        ";");
                if (Node* const setter = getDeclarationOfKind(propertySymbol, Kind::SetAccessor))
                    typeElements.push_back(
                        signatureToSignatureDeclaration(c.getSignatureFromDeclaration(setter),
                                                        Kind::SetAccessor, propertyName) +
                        ";");
                return;
            }
            if (isInClass && propDeclaration && hasAccessorModifier(propDeclaration)) {
                Signature* const getter =
                    c.createSignature(nullptr, nullptr, nullptr, {}, propertyType, nullptr, 0, SignatureFlags::None);
                typeElements.push_back(signatureToSignatureDeclaration(getter, Kind::GetAccessor, propertyName) + ";");
                Symbol* const parameter = c.createSymbol(SymbolFlags::FunctionScopedVariable, intern("arg"));
                c.getSymbolLinks(parameter).type = writeType;
                Signature* const setter =
                    c.createSignature(nullptr, nullptr, nullptr, {parameter}, c.voidType, nullptr,
                                      0, SignatureFlags::None);
                typeElements.push_back(signatureToSignatureDeclaration(setter, Kind::SetAccessor, propertyName) + ";");
                return;
            }
        }
    }

    const bool isOptional = (propertySymbol->flags & SymbolFlags::Optional) != 0;
    const std::string optionalName = isOptional ? propertyName + "?" : propertyName;
    const bool isReadonly = c.isReadonlySymbol(propertySymbol);
    const bool hasProperties = (propertyType->flags & TypeFlags::Object) &&
                               !c.getPropertiesOfObjectType(propertyType).empty();
    if ((propertySymbol->flags & (SymbolFlags::Function | SymbolFlags::Method)) && !hasProperties && !isReadonly) {
        const SignatureVec signatures = c.getSignaturesOfType(
            c.filterType(propertyType, [](Type* t) { return !(t->flags & TypeFlags::Undefined); }),
            SignatureKind::Call);
        for (Signature* signature : signatures)
            typeElements.push_back(
                signatureToSignatureDeclaration(signature, Kind::MethodSignature, optionalName) +
                ";");
        if (!signatures.empty() || !isOptional)
            return;
    }
    Printed typeNode;
    if (usePlaceholder) {
        typeNode = createElidedInformationPlaceholder();
    } else {
        if (propertyIsReverseMapped)
            reverseMappedStack.push_back(propertySymbol);
        typeNode = serializeTypeForDeclaration(propertyType, propertySymbol, nullptr);
        if (propertyIsReverseMapped)
            reverseMappedStack.pop_back();
    }
    if (isReadonly)
        approximateLength += 9;
    typeElements.push_back((isReadonly ? "readonly " : "") + optionalName + ": " + typeNode.text + ";");
}

PrintedList NodeBuilder::mapToTypeNodes(const TypeVec* types, bool isBareList)
{
    PrintedList result;
    if (!types || types->empty())
        return result;
    const std::size_t count = types->size();
    if (checkTruncationLength()) {
        if (!isBareList) {
            result.push_back({"..."});
            return result;
        }
        if (count > 2) {
            result.push_back(typeToTypeNode((*types)[0]));
            result.push_back({"... " + std::to_string(count - 2) + " more ..."});
            result.push_back(typeToTypeNode((*types)[count - 1]));
            return result;
        }
    }
    std::vector<std::string> names;  // of the ones that are one name, with type arguments or without
    for (std::size_t i = 1; i <= count; ++i) {
        if (checkTruncationLength() && i + 3 < count) {
            result.push_back({"... " + std::to_string(count - i) + " more ..."});
            result.push_back(typeToTypeNode((*types)[count - 1]));
            break;
        }
        approximateLength += 2;
        result.push_back(typeToTypeNode((*types)[i - 1]));
        const Printed& printed = result.back();
        const std::string name = printed.text.substr(0, printed.text.size() - printed.arguments);
        names.push_back(printed.kind == Kind::TypeReference && isIdentifierText(name) ? name : std::string());
    }
    if (flags & TypeFormatFlags::UseFullyQualifiedType)
        return result;
    // [Foo, Foo] says nothing when the two are of different namespaces: such types are printed again with all of their names.
    const Restore<std::uint32_t> restoreFlags(flags);
    flags |= TypeFormatFlags::UseFullyQualifiedType;
    const auto isSameReference = [](const Type* a, const Type* b) {
        return a == b || (a->symbol && a->symbol == b->symbol) ||
               (a->aliasSymbol && a->aliasSymbol == b->aliasSymbol && a->aliasTypeArguments == b->aliasTypeArguments);
    };
    for (std::size_t first = 0; first < names.size(); ++first) {
        if (names[first].empty())
            continue;
        std::vector<std::size_t> same;
        bool isOneType = true;
        for (std::size_t i = first; i < names.size(); ++i)
            if (names[i] == names[first]) {
                same.push_back(i);
                isOneType = isOneType && isSameReference((*types)[first], (*types)[i]);
            }
        for (const std::size_t i : same) {
            names[i].clear();
            if (!isOneType)
                result[i] = typeToTypeNode((*types)[i]);
        }
    }
    return result;
}

std::string NodeBuilder::indexInfoToIndexSignature(IndexInfo* indexInfo, const Printed* placeholder)
{
    const Node* const declaration = indexInfo->declaration;
    const std::string name = declaration && !declaration->list.empty()
                                 ? declarationNameToString(declaration->list[0]->name)
                                 : "x";
    const Printed indexerType = typeToTypeNode(indexInfo->keyType);
    const Printed type = placeholder ? *placeholder : typeToTypeNode(indexInfo->type);
    approximateLength += name.size() + 4 + (indexInfo->isReadonly ? 9 : 0);
    return (indexInfo->isReadonly ? "readonly [" : "[") + name + ": " + indexerType.text + "]: " + type.text;
}

/// All members of an enum in a row become the enum, true and false become boolean; null and undefined go to the end.
TypeVec NodeBuilder::formatUnionTypes(const TypeVec& types)
{
    TypeVec result;
    std::uint32_t seen = 0;
    for (std::size_t i = 0; i < types.size(); ++i) {
        Type* const t = types[i];
        seen |= t->flags;
        if (t->flags & TypeFlags::Nullable)
            continue;
        if (t->flags & (TypeFlags::BooleanLiteral | TypeFlags::EnumLike)) {
            Type* const baseType = t->flags & TypeFlags::BooleanLiteral
                                       ? c.booleanType
                                       : c.getBaseTypeOfEnumLikeType(t);
            if (baseType->flags & TypeFlags::Union) {
                const TypeVec& members = static_cast<UnionType*>(baseType)->types;
                const std::size_t count = members.size();
                if (i + count <= types.size() &&
                    c.getRegularTypeOfLiteralType(types[i + count - 1]) ==
                        c.getRegularTypeOfLiteralType(members[count - 1])) {
                    result.push_back(baseType);
                    i += count - 1;
                    continue;
                }
            }
        }
        result.push_back(t);
    }
    if (seen & TypeFlags::Null)
        result.push_back(c.nullType);
    if (seen & TypeFlags::Undefined)
        result.push_back(c.undefinedType);
    return result;
}

// ------------------------------------------------------------------ signatures ---

/// The signature without a ";" behind it. "name" is that of a method or an accessor, with its "?".
std::string NodeBuilder::signatureToSignatureDeclaration(Signature* signature, Kind kind, const std::string& name)
{
    std::vector<SymbolVec> expanded = c.getExpandedParameters(signature, /*skipUnionExpanding*/ true);
    const SymbolVec expandedParams = expanded.empty() ? signature->parameters : std::move(expanded[0]);
    const Restore<TypeMapper*> restoreMapper(mapper);
    if (signature->mapper)
        mapper = signature->mapper;
    scopes.push_back({&expandedParams, &signature->parameters});
    approximateLength += 3;

    std::string text;
    switch (kind) {
        case Kind::ConstructSignature: text = "new "; break;
        case Kind::ConstructorType:
            text = signature->flags & SignatureFlags::Abstract ? "abstract new " : "new ";
            break;
        case Kind::GetAccessor: text = "get " + name; break;
        case Kind::SetAccessor: text = "set " + name; break;
        case Kind::MethodSignature: text = name; break;
        default: break;
    }
    PrintedList typeParameters;
    if ((flags & TypeFormatFlags::WriteTypeArgumentsOfSignature) && signature->target &&
        signature->mapper && signature->target->typeParameters) {
        for (Type* parameter : *signature->target->typeParameters)
            typeParameters.push_back(typeToTypeNode(c.instantiateType(parameter, signature->mapper)));
    } else if (signature->typeParameters) {
        for (Type* parameter : *signature->typeParameters)
            typeParameters.push_back({typeParameterToDeclaration(parameter)});
    }
    if (!typeParameters.empty())
        text += "<" + join(typeParameters, ", ") + ">";
    PrintedList parameters;
    {
        const Restore<std::uint32_t> restoreFlags(flags);
        flags &= ~std::uint32_t(TypeFormatFlags::SuppressAnyReturnType);
        // With a rest parameter that is not the last one the list cannot be expanded.
        const bool isMiddleRest = some(expandedParams, [&](const Symbol* p) {
            return p != expandedParams.back() && (p->checkFlags & CheckFlags::RestParameter);
        });
        for (Symbol* parameter : isMiddleRest ? signature->parameters : expandedParams)
            parameters.push_back({symbolToParameterDeclaration(parameter)});
        if (signature->thisParameter && !(flags & TypeFormatFlags::OmitThisParameter))
            parameters.insert(parameters.begin(), Printed{symbolToParameterDeclaration(signature->thisParameter)});
    }
    text += "(" + join(parameters, ", ") + ")";
    if (kind == Kind::SetAccessor) {
        // The type nobody sees counts as well: "void", or "any" where there is no body.
        approximateLength += c.isTypeAny(c.getReturnTypeOfSignature(signature)) ? 3 : 4;
    } else {
        const std::string returnType = serializeReturnTypeForSignature(signature);
        if (!returnType.empty())
            text += (kind == Kind::FunctionType || kind == Kind::ConstructorType ? " => " : ": ") + returnType;
    }
    scopes.pop_back();
    return text;
}

std::string NodeBuilder::typeParameterToDeclaration(Type* type)
{
    Type* const constraint = c.getConstraintOfTypeParameter(type);
    if (!constraint)
        return typeParameterToDeclarationWithConstraint(type, nullptr);
    // The constraint is as it is written, when that still means the same.
    Node* const written = c.getConstraintDeclaration(type);
    const Printed constraintNode = written && getTypeOfReusableNode(written) == constraint
                                       ? reuseTypeNode(written)
                                       : typeToTypeNode(constraint);
    return typeParameterToDeclarationWithConstraint(type, &constraintNode);
}

std::string NodeBuilder::typeParameterToDeclarationWithConstraint(Type* type, const Printed* constraint)
{
    std::uint32_t modifiers = 0;
    if (type->symbol)
        for (const Node* d : type->symbol->declarations)
            modifiers |= getEffectiveModifierFlags(d);
    std::string text = typeParameterModifiers(modifiers) +
                       (type->symbol ? getNameOfSymbolAsWritten(type->symbol) : "?");
    if (constraint)
        text += " extends " + constraint->text;
    if (Type* const defaultType = c.getDefaultFromTypeParameter(type))
        text += " = " + typeToTypeNode(defaultType).text;
    return text;
}

std::string NodeBuilder::symbolToParameterDeclaration(Symbol* parameterSymbol)
{
    Node* const declaration = getDeclarationOfKind(parameterSymbol, Kind::Parameter);
    Type* const parameterType = c.getTypeOfSymbol(parameterSymbol);
    const Printed type = serializeTypeForDeclaration(parameterType, parameterSymbol, declaration);
    const bool isRest = (declaration && declaration->token) ||
                        (parameterSymbol->checkFlags & CheckFlags::RestParameter);
    const bool isOptional = (declaration && c.isOptionalParameter(declaration)) ||
                            (parameterSymbol->checkFlags & CheckFlags::OptionalParameter);
    const std::string name = declaration && declaration->name
                                 ? bindingNameToString(declaration->name)
                                 : symbolName(parameterSymbol);
    approximateLength += symbolName(parameterSymbol).size() + 3;
    return (isRest ? "..." : "") + name + (isOptional ? "?: " : ": ") +
           addUndefinedForParameter(declaration, parameterType, type);
}

std::string NodeBuilder::typePredicateToTypePredicateNode(TypePredicate* predicate)
{
    const bool isAsserts = predicate->kind == TypePredicateKind::AssertsThis ||
                           predicate->kind == TypePredicateKind::AssertsIdentifier;
    const bool isIdentifier = predicate->kind == TypePredicateKind::Identifier ||
                              predicate->kind == TypePredicateKind::AssertsIdentifier;
    std::string text = isAsserts ? "asserts " : "";
    text += isIdentifier ? str(predicate->parameterName) : std::string_view("this");
    if (predicate->type)
        text += " is " + typeToTypeNode(predicate->type).text;
    return text;
}

/// The one expression a function returns, at the end of its body.
Node* getSingleReturnExpression(const Node* function)
{
    if (!function->body || (getFunctionFlags(function) & (FunctionFlags::Async | FunctionFlags::Generator)))
        return nullptr;
    if (function->body->kind != Kind::Block)
        return function->body;
    Node* expression = nullptr;
    const bool isOther = forEachReturnStatement(function->body, [&](Node* statement) {
        if (expression || !statement->expression || statement->parent != function->body)
            return true;
        expression = statement->expression;
        return false;
    });
    return isOther ? nullptr : expression;
}

/// True when something around an expression may have a say in its type. For an object that is a declaration with a type only,
/// and what is given to a call is on its own.
bool isContextuallyTyped(const Node* expression, bool isObject)
{
    for (const Node* n = expression->parent; n; n = n->parent)
        switch (n->kind) {
            case Kind::CallExpression:
            case Kind::JsxElement:
            case Kind::JsxExpression: return !isObject;
            case Kind::SatisfiesExpression:
                if (!isObject)
                    return true;
                break;
            case Kind::VariableDeclaration:
            case Kind::Parameter:
            case Kind::PropertyDeclaration:
                if (getEffectiveTypeAnnotationNode(n))
                    return true;
                break;
            default: break;
        }
    return false;
}

/// True when " | undefined" can follow a type node without a look at what its names stand for.
bool canAddUndefined(const Node* node)
{
    switch (node->kind) {
        case Kind::LiteralType:
        case Kind::FunctionType:
        case Kind::ConstructorType:
        case Kind::ArrayType:
        case Kind::TupleType:
        case Kind::TypeLiteral:
        case Kind::TemplateLiteralType:
        case Kind::ThisType: return true;
        case Kind::ParenthesizedType: return canAddUndefined(node->type);
        case Kind::UnionType: return std::all_of(node->list.begin(), node->list.end(), canAddUndefined);
        case Kind::IntersectionType: return std::any_of(node->list.begin(), node->list.end(), canAddUndefined);
        default: return isKeyword(node->kind);
    }
}

// ------------------------------------------------------------------ types as the syntax shows them ---
//
// Where a type is that of an expression whose form says it, TypeScript prints it from the expression. The text is nearly the
// same, but it counts less toward the length at which a text is cut. A function here gives nothing when the form does not
// say the type, or says another one.

template <class Print>
auto NodeBuilder::attempt(Print print)
{
    const std::size_t savedLength = approximateLength;
    const bool savedTruncating = truncating;
    auto result = print();
    if (!result) {
        approximateLength = savedLength;
        truncating = savedTruncating;
    }
    return result;
}

Printed orUndefined(const Printed& printed)
{
    return {(printed.kind == Kind::UnionType ? printed.text : parenthesizeConstituent(printed)) +
                " | undefined",
            Kind::UnionType};
}

/// A parameter with a default value and required ones after it can be given undefined.
std::string NodeBuilder::addUndefinedForParameter(const Node* parameter, Type* type, const Printed& printed)
{
    if (!c.strictNullChecks || !parameter || !parameter->initializer ||
        c.isOptionalParameter(const_cast<Node*>(parameter)) ||
        c.maybeTypeOfKind(type, TypeFlags::AnyOrUnknown | TypeFlags::Undefined))
        return printed.text;
    return orUndefined(printed).text;
}

std::optional<std::string> NodeBuilder::syntacticParameter(Node* parameter)
{
    Type* const declaredType = c.getTypeOfSymbol(parameter->symbol);
    Type* const type = mapper ? c.instantiateType(declaredType, mapper) : declaredType;
    const bool isOptional = c.isOptionalParameter(parameter);
    std::optional<Printed> printed;
    if (parameter->type) {
        Type* const written = getTypeOfReusableNode(parameter->type);
        if (!written || (c.strictNullChecks && parameter->initializer && !isOptional &&
                         !canAddUndefined(parameter->type)))
            return std::nullopt;
        printed = reuseTypeNode(parameter->type);
    } else if (parameter->initializer && parameter->name->kind == Kind::Identifier) {
        printed = syntacticTypeOfExpression(parameter->initializer, type, /*isConst*/ false);
    }
    if (!printed)
        return std::nullopt;
    return (parameter->token ? "..." : "") + bindingNameToString(parameter->name) + (isOptional ? "?: " : ": ") +
           addUndefinedForParameter(parameter, type, *printed);
}

std::optional<std::string> NodeBuilder::syntacticSignature(Node* function, Signature* signature,
                                                           std::string_view returnMark)
{
    if (signature->declaration != function)
        return std::nullopt;
    const Restore<TypeMapper*> restoreMapper(mapper);
    if (signature->mapper)
        mapper = signature->mapper;
    std::string text;
    for (Node* typeParameter : function->typeParameters) {
        text += (text.empty() ? "<" : ", ") + visitExistingTypeParameter(typeParameter);
        approximateLength += typeParameter->end - getFullStart(typeParameter);
    }
    text += text.empty() ? "(" : ">(";
    scopes.push_back({&signature->parameters, &signature->parameters});
    bool first = true;
    bool isSaid = true;
    for (Node* parameter : function->list) {
        const std::optional<std::string> printed = syntacticParameter(parameter);
        isSaid = printed.has_value();
        if (!isSaid)
            break;
        text += (first ? "" : ", ") + *printed;
        first = false;
    }
    const std::optional<std::string> returnType = isSaid ? syntacticReturnType(signature) : std::nullopt;
    scopes.pop_back();
    if (!returnType)
        return std::nullopt;
    return text.append(")").append(returnMark) + *returnType;
}

std::optional<std::string> NodeBuilder::syntacticReturnType(Signature* signature)
{
    Node* const function = signature->declaration;
    Type* const returnType = c.getReturnTypeOfSignature(signature);
    TypePredicate* const predicate = c.getTypePredicateOfSignature(signature);
    if (Node* const written = getEffectiveReturnTypeNode(function)) {
        const bool isWrittenPredicate = written->kind == Kind::TypePredicate;
        if (isErrorType(c, returnType) || isWrittenPredicate != (predicate != nullptr) ||
            getTypeOfReusableNode(written) != returnType ||
            (isWrittenPredicate && written->type &&
             getTypeOfReusableNode(written->type) != predicate->type))
            return std::nullopt;
        return reuseTypeNode(written).text;
    }
    if (predicate)
        return typePredicateToTypePredicateNode(predicate);
    Node* const expression = getSingleReturnExpression(function);
    if (expression && (!isContextuallyTyped(expression, /*isObject*/ false) ||
                       (isAssertionExpression(skipParentheses(expression)) &&
                        !isConstAssertion(skipParentheses(expression))))) {
        const std::optional<Printed> printed = syntacticTypeOfExpression(expression, returnType, /*isConst*/ false);
        return printed ? std::optional<std::string>(printed->text) : std::nullopt;
    }
    return typeToTypeNode(returnType).text;
}

std::optional<Printed> NodeBuilder::syntacticTypeOfExpression(Node* expression, Type* type, bool isConst)
{
    expression = skipParentheses(expression);
    // A keyword counts for nothing. The property of a class may be optional.
    const auto keyword = [&](Type* expected) -> std::optional<Printed> {
        const auto isExpected = [&](Type* t) {
            return t == expected ||
                   ((t->flags & expected->flags) & (TypeFlags::Nullable | TypeFlags::Any));
        };
        if (!isExpected(type) && !((type->flags & TypeFlags::Union) &&
                                   isExpected(c.getTypeWithFacts(type, TypeFacts::NEUndefined))))
            return std::nullopt;
        const Restore<std::size_t> restoreLength(approximateLength);
        return typeToTypeNode(type);
    };
    const auto literal = [&](Node* node, Type* expected) -> std::optional<Printed> {
        if (!isConst)
            return keyword(expected);
        if (!(type->flags & TypeFlags::Literal))
            return std::nullopt;
        approximateLength += node->end - getFullStart(node);
        return Printed{std::string(getTextOfNode(node))};
    };
    switch (expression->kind) {
        case Kind::StringLiteral:
        case Kind::NoSubstitutionTemplateLiteral: return literal(expression, c.stringType);
        case Kind::NumericLiteral: return literal(expression, c.numberType);
        case Kind::BigIntLiteral: return literal(expression, c.bigintType);
        case Kind::PrefixUnaryExpression: {
            const Node* const operand = expression->expression;
            if ((expression->op == Kind::MinusToken || expression->op == Kind::PlusToken) &&
                (operand->kind == Kind::NumericLiteral || operand->kind == Kind::BigIntLiteral))
                return literal(expression->op == Kind::PlusToken ? expression->expression : expression,
                               operand->kind == Kind::NumericLiteral ? c.numberType : c.bigintType);
            break;
        }
        case Kind::TemplateExpression:
            if (!isConst)
                return keyword(c.stringType);
            break;
        case Kind::TrueKeyword:
        case Kind::FalseKeyword:
            if (isConst && (type->flags & TypeFlags::BooleanLiteral))
                return Printed{expression->kind == Kind::TrueKeyword ? "true" : "false"};
            return keyword(c.booleanType);
        case Kind::NullKeyword: return c.strictNullChecks ? keyword(c.nullType) : std::nullopt;
        case Kind::Identifier:
            if (str(expression->text) == "undefined" && c.getResolvedSymbol(expression) == c.undefinedSymbol)
                return c.strictNullChecks ? keyword(c.undefinedType) : std::nullopt;
            break;
        case Kind::ArrowFunction:
        case Kind::FunctionExpression: {
            const SignatureVec signatures = c.getSignaturesOfType(type, SignatureKind::Call);
            if (signatures.size() != 1)
                return std::nullopt;
            const std::optional<std::string> text = syntacticSignature(expression, signatures[0], " => ");
            return text ? std::optional<Printed>(Printed{*text, Kind::FunctionType}) : std::nullopt;
        }
        case Kind::TypeAssertionExpression:
        case Kind::AsExpression:
            if (isConstAssertion(expression))
                return syntacticTypeOfExpression(expression->expression, type, /*isConst*/ true);
            return getTypeOfReusableNode(expression->type) == type
                       ? std::optional<Printed>(reuseTypeNode(expression->type))
                       : std::nullopt;
        case Kind::ObjectLiteralExpression:
            if (!isContextuallyTyped(expression, /*isObject*/ true))
                return syntacticObjectLiteral(expression, type, isConst);
            break;
        case Kind::ArrayLiteralExpression:
            if (isConst && !isContextuallyTyped(expression, /*isObject*/ false) &&
                c.isTupleType(type) &&
                std::none_of(expression->list.begin(), expression->list.end(), [](const Node* e) {
                    return e->kind == Kind::SpreadElement || e->kind == Kind::OmittedExpression;
                })) {
                const TypeVec elementTypes = c.getTypeArguments(type);
                PrintedList elements;
                for (std::size_t i = 0; i < expression->list.size(); ++i) {
                    const std::optional<Printed> element =
                        i < elementTypes.size()
                            ? syntacticTypeOfExpression(expression->list[i], elementTypes[i],
                                                        /*isConst*/ true)
                            : std::nullopt;
                    if (!element)
                        return std::nullopt;
                    elements.push_back(*element);
                }
                return readonlyOf(Printed{"[" + join(elements, ", ") + "]", Kind::TupleType});
            }
            break;
        default: break;
    }
    // The literal type of the expression was widened. (To check the expression can report an error that has this text in it:
    // "const f = () => 42 satisfies typeof f".)
    if (c.expressionInPrint == expression)
        return std::nullopt;
    Node* const saveExpressionInPrint = std::exchange(c.expressionInPrint, expression);
    Type* const expressionType = c.getRegularTypeOfLiteralType(c.getTypeOfExpression(expression));
    c.expressionInPrint = saveExpressionInPrint;
    if ((expressionType->flags & TypeFlags::Literal) && expressionType != type)
        return std::nullopt;
    return typeToTypeNode(type);
}

std::optional<Printed> NodeBuilder::syntacticObjectLiteral(Node* expression, Type* type, bool isConst)
{
    if (!(type->flags & TypeFlags::Object) || type->symbol != expression->symbol)
        return std::nullopt;
    std::string text;
    const auto add = [&](const std::string& member) { text += (text.empty() ? "" : " ") + member + ";"; };
    const auto isRepeated = [&](const Node* one, const Node* other) {
        return one != other && one->name && other->name && (one->kind == other->kind || !isAccessor(one) || !isAccessor(other)) &&
               c.getSymbolOfDeclaration(one)->escapedName == c.getSymbolOfDeclaration(other)->escapedName;
    };
    for (Node* member : expression->list) {
        // Of members with the same name (an error, TS1117) the last one counts, in the place of the first one.
        bool isLater = false;
        Node* last = member;
        for (Node* other : expression->list) {
            if (!isRepeated(member, other))
                continue;
            isLater = isLater || other->pos < member->pos;
            if (other->pos > last->pos)
                last = other;
        }
        if (last->kind == Kind::MethodDeclaration ? last != member : isLater)
            continue;
        member = last;
        if (member->kind != Kind::PropertyAssignment && member->kind != Kind::MethodDeclaration && !isAccessor(member))
            return std::nullopt;
        const Node* const written = member->name;
        if (written->kind == Kind::ComputedPropertyName && !isStringOrNumericLiteralLike(written->expression) &&
            !isSignedNumericLiteral(written->expression))
            return std::nullopt;
        Symbol* const symbol = c.getSymbolOfDeclaration(member);
        Symbol* const property = c.getPropertyOfType(type, symbol->escapedName);
        if (!property)
            return std::nullopt;
        const std::string name = getPropertyNameNodeForSymbol(property, enclosingDeclaration);
        approximateLength += written->end - written->pos + 1;
        if (member->kind == Kind::PropertyAssignment) {
            // Not the "any" that null and undefined become without strictNullChecks: "[]" is undefined[] here.
            Type* const expressionType = c.strictNullChecks ? nullptr : c.checkExpressionCached(member->initializer);
            Type* element = expressionType;
            while (element && c.isArrayType(element))
                element = c.getTypeArguments(element)[0];
            const Kind kind = skipParentheses(member->initializer)->kind;
            const bool isWidened = !c.strictNullChecks && (element == c.undefinedWideningType || element == c.nullWideningType) &&
                                   kind != Kind::NullKeyword && kind != Kind::Identifier;
            const std::optional<Printed> printed =
                isWidened ? std::optional<Printed>(typeToTypeNode(expressionType))
                          : syntacticTypeOfExpression(member->initializer, c.getTypeOfSymbol(property), isConst);
            if (!printed)
                return std::nullopt;
            add((isConst ? "readonly " : "") + name + ": " + printed->text);
            continue;
        }
        if (member->kind == Kind::MethodDeclaration) {
            const std::optional<std::string> printed =
                isConst || (symbol->flags & SymbolFlags::Optional)
                    ? std::nullopt
                    : syntacticSignature(member, c.getSignatureFromDeclaration(member), ": ");
            if (!printed)
                return std::nullopt;
            add(name + *printed);
            continue;
        }
        Node* const getter = getDeclarationOfKind(symbol, Kind::GetAccessor);
        Node* const setter = getDeclarationOfKind(symbol, Kind::SetAccessor);
        if (member->kind == Kind::SetAccessor) {
            Node* const parameter = member->list.empty() ? nullptr : member->list[0];
            if (!parameter || !parameter->type || !getTypeOfReusableNode(parameter->type))
                return std::nullopt;
            const std::string writeType = reuseTypeNode(parameter->type).text;
            if (!getter)
                add(name + ": " + writeType);
            else if (c.getTypeOfSymbol(property) != c.getWriteTypeOfSymbol(property))
                add("set " + name + "(" + bindingNameToString(parameter->name) + ": " + writeType + ")");
            continue;
        }
        const std::optional<std::string> readType = syntacticReturnType(c.getSignatureFromDeclaration(getter));
        if (!readType)
            return std::nullopt;
        if (setter && c.getTypeOfSymbol(property) != c.getWriteTypeOfSymbol(property))
            add("get " + name + "(): " + *readType);
        else
            add((setter ? "" : "readonly ") + name + ": " + *readType);
    }
    return Printed{text.empty() ? "{}" : "{ " + text + " }"};
}

/// The type of a property or a parameter: as its declaration writes it, when the place is known and it means the same there.
Printed NodeBuilder::serializeTypeForDeclaration(Type* type, Symbol* symbol, const Node* parameter)
{
    if (enclosingDeclaration) {
        const Node* declaration = parameter && parameter->type ? parameter : nullptr;
        Node* existing = declaration ? declaration->type : static_cast<Node*>(nullptr);
        if (!existing && !symbol->declarations.empty()) {
            declaration = symbol->valueDeclaration ? symbol->valueDeclaration : symbol->declarations[0];
            existing = isAccessor(declaration)             ? c.getAnnotatedAccessorTypeNode(declaration)
                       : isFunctionLike(declaration)       ? nullptr
                                                           : getEffectiveTypeAnnotationNode(declaration);
        }
        if (existing && existing->kind != Kind::TypePredicate) {
            Type* const written = getTypeOfReusableNode(existing);
            const bool isOptionalProperty = (declaration->kind == Kind::PropertySignature ||
                                             declaration->kind == Kind::PropertyDeclaration) &&
                                            declaration->token &&
                                            declaration->token->kind == Kind::QuestionToken;
            const bool isOptionalParameter = declaration->kind == Kind::Parameter &&
                                             declaration->body &&
                                             !(symbol->flags & SymbolFlags::Property);
            if (written && (written == type ||
                            ((isOptionalProperty || isOptionalParameter) &&
                             c.getTypeWithFacts(type, TypeFacts::NEUndefined) == written))) {
                return reuseTypeNode(existing);
            }
            // The property of a parameter "readonly x?: T".
            if (written && declaration->kind == Kind::Parameter && declaration->body &&
                c.getTypeWithFacts(type, TypeFacts::NEUndefined) == written)
                return orUndefined(reuseTypeNode(existing));
        } else if (!existing && !symbol->declarations.empty() &&
                   !((type->flags & TypeFlags::UniqueESSymbol) && type->symbol == symbol)) {
            const std::optional<Printed> printed = attempt([&]() -> std::optional<Printed> {
                Node* const valueDeclaration =
                    symbol->valueDeclaration ? symbol->valueDeclaration : symbol->declarations[0];
                if (Node* const getter = getDeclarationOfKind(symbol, Kind::GetAccessor)) {
                    Signature* const signature = c.getSignatureFromDeclaration(getter);
                    if (c.getReturnTypeOfSignature(signature) != type)
                        return std::nullopt;
                    const std::optional<std::string> returnType = syntacticReturnType(signature);
                    return returnType ? std::optional<Printed>(Printed{*returnType}) : std::nullopt;
                }
                if (!valueDeclaration->initializer ||
                    !(valueDeclaration->kind == Kind::PropertyAssignment ||
                      valueDeclaration->kind == Kind::PropertyDeclaration ||
                      (valueDeclaration->kind == Kind::Parameter &&
                       valueDeclaration->name->kind == Kind::Identifier)))
                    return std::nullopt;
                return syntacticTypeOfExpression(valueDeclaration->initializer, type,
                                                 c.isConstContext(valueDeclaration->initializer));
            });
            if (printed)
                return *printed;
        }
    }
    const Restore<std::uint32_t> restoreFlags(flags);
    if ((type->flags & TypeFlags::UniqueESSymbol) && type->symbol == symbol &&
        (!enclosingDeclaration || some(symbol->declarations, [&](const Node* d) {
            return getSourceFileOfNode(d) == getSourceFileOfNode(enclosingDeclaration);
        })))
        flags |= TypeFormatFlags::AllowUniqueESSymbolType;
    return typeToTypeNode(type);
}

std::string NodeBuilder::serializeReturnTypeForSignature(Signature* signature)
{
    Type* const returnType = c.getReturnTypeOfSignature(signature);
    if ((flags & TypeFormatFlags::SuppressAnyReturnType) && c.isTypeAny(returnType))
        return std::string();
    const Restore<std::uint32_t> restoreFlags(flags);
    flags &= ~std::uint32_t(TypeFormatFlags::SuppressAnyReturnType);
    if (enclosingDeclaration && isFunctionLike(signature->declaration))
        if (const std::optional<std::string> printed = attempt([&] { return syntacticReturnType(signature); }))
            return *printed;
    TypePredicate* const predicate = c.getTypePredicateOfSignature(signature);
    return predicate ? typePredicateToTypePredicateNode(predicate) : typeToTypeNode(returnType).text;
}

// ------------------------------------------------------------------ names ---

SymbolVec NodeBuilder::lookupSymbolChain(Symbol* symbol, std::uint32_t meaning, bool yieldModuleSymbol)
{
    if (!(symbol->flags & SymbolFlags::TypeParameter) &&
        (enclosingDeclaration || (flags & TypeFormatFlags::UseFullyQualifiedType)))
        return getSymbolChain(symbol, meaning, /*endOfChain*/ true, yieldModuleSymbol);
    return {symbol};
}

/// The symbols whose names, with dots between them, name "symbol". Empty only when it is no end of a chain.
SymbolVec NodeBuilder::getSymbolChain(Symbol* symbol, std::uint32_t meaning, bool endOfChain, bool yieldModuleSymbol)
{
    SymbolVec accessible = getAccessibleSymbolChain(c, symbol, enclosingDeclaration, meaning,
                                                    (flags & kUseOnlyExternalAliasing) != 0);
    if (accessible.empty() ||
        needsQualification(c, accessible[0], enclosingDeclaration,
                           accessible.size() == 1 ? meaning : getQualifiedLeftMeaning(meaning))) {
        SymbolVec parents = getContainersOfSymbol(c, accessible.empty() ? symbol : accessible[0],
                                                  enclosingDeclaration, meaning);
        // Of modules, the one with the shortest name first. (An insertion sort: the others stay where they are.)
        const auto isBetter = [this](const Symbol* a, const Symbol* b) {
            if (!isExternalModuleSymbol(a) || !isExternalModuleSymbol(b))
                return false;
            const std::string nameA = specifierOf ? (*specifierOf)(a) : getSpecifierForModuleSymbol(a),
                              nameB = specifierOf ? (*specifierOf)(b) : getSpecifierForModuleSymbol(b);
            const bool isRelativeA = isExternalModuleNameRelative(nameA) && nameA[0] == '.',
                       isRelativeB = isExternalModuleNameRelative(nameB) && nameB[0] == '.';
            return isRelativeA == isRelativeB ? countPathComponents(nameA) < countPathComponents(nameB) : isRelativeB;
        };
        for (std::size_t i = 1; i < parents.size(); ++i)
            for (std::size_t j = i; j > 0 && isBetter(parents[j], parents[j - 1]); --j)
                std::swap(parents[j], parents[j - 1]);
        for (Symbol* parent : parents) {
            SymbolVec parentChain = getSymbolChain(parent, getQualifiedLeftMeaning(meaning),
                                                   /*endOfChain*/ false, yieldModuleSymbol);
            if (parentChain.empty())
                continue;
            Symbol* const exportEquals =
                parent->exports ? parent->exports->get(InternalSymbolName::ExportEquals) : nullptr;
            if (exportEquals && c.getSymbolIfSameReference(exportEquals, symbol)) {
                // The module is the symbol: "export = symbol".
                accessible = std::move(parentChain);
                break;
            }
            if (accessible.empty()) {
                Symbol* const alias = getAliasForSymbolInContainer(c, parent, symbol);
                accessible.push_back(alias ? alias : symbol);
            }
            accessible.insert(accessible.begin(), parentChain.begin(), parentChain.end());
            break;
        }
    }
    if (!accessible.empty())
        return accessible;
    // An anonymous type is no name, and of a module only its own symbol is one: "x", not ""foo/bar".x".
    if (!endOfChain && ((symbol->flags & (SymbolFlags::TypeLiteral | SymbolFlags::ObjectLiteral)) ||
                        (!yieldModuleSymbol && isExternalModuleSymbol(symbol))))
        return {};
    return {symbol};
}

/// The name of a property whose key was worked out: a literal or a unique symbol.
std::optional<std::string> NodeBuilder::getNameOfSymbolFromNameType(Symbol* symbol)
{
    Type* const nameType = c.getSymbolLinks(symbol).property.read().nameType;
    if (!nameType)
        return std::nullopt;
    if (nameType->flags & TypeFlags::StringOrNumberLiteral) {
        const auto* const literal = static_cast<LiteralType*>(nameType);
        std::string name = nameType->flags & TypeFlags::StringLiteral
                               ? std::string(str(literal->stringValue))
                               : numberToString(literal->numberValue);
        if (!isIdentifierText(name) && ((nameType->flags & TypeFlags::StringLiteral) || !isNumericLiteralName(name)))
            return quoted(name);
        if (isNumericLiteralName(name) && name[0] == '-')
            return "[" + name + "]";
        return name;
    }
    if (nameType->flags & TypeFlags::UniqueESSymbol)
        return "[" + getNameOfSymbolAsWritten(nameType->symbol) + "]";
    return std::nullopt;
}

std::string NodeBuilder::getNameOfSymbolAsWritten(Symbol* symbol)
{
    if (symbol->escapedName == InternalSymbolName::Default &&
        !(flags & TypeFormatFlags::UseAliasDefinedOutsideCurrentScope)) {
        const auto bindingContext = [](const Node* node) {
            return findAncestor(node, [](const Node* n) { return n->kind == Kind::SourceFile || isAmbientModule(n); });
        };
        // "default" is a name only from outside.
        if (!(flags & kInInitialEntityName) || symbol->declarations.empty() ||
            (enclosingDeclaration && bindingContext(symbol->declarations[0]) != bindingContext(enclosingDeclaration)))
            return "default";
    }
    if (!symbol->declarations.empty()) {
        for (const Node* declaration : symbol->declarations) {
            const Node* const name = getNameOfDeclaration(declaration);
            if (!name)
                continue;
            if (name->kind == Kind::ComputedPropertyName && !(symbol->checkFlags & CheckFlags::Late)) {
                Type* const nameType = c.getSymbolLinks(symbol).property.read().nameType;
                if (nameType && (nameType->flags & TypeFlags::StringOrNumberLiteral))
                    if (auto result = getNameOfSymbolFromNameType(symbol))
                        return *result;
            }
            return declarationNameToString(name);
        }
        const Node* const declaration = symbol->declarations[0];
        if (declaration->parent && declaration->parent->kind == Kind::VariableDeclaration)
            return declarationNameToString(declaration->parent->name);
        if (declaration->kind == Kind::ClassExpression)
            return "(Anonymous class)";
        if (declaration->kind == Kind::FunctionExpression || declaration->kind == Kind::ArrowFunction)
            return "(Anonymous function)";
    }
    if (auto name = getNameOfSymbolFromNameType(symbol))
        return *name;
    return symbolName(symbol);
}

/// The name of one symbol of a chain, as its parent exports it. "isDefined" is false for a computed name of a member, which
/// no dotted name can hold.
std::string NodeBuilder::nameInChain(const SymbolVec& chain, std::size_t index, bool& isDefined)
{
    Symbol* const symbol = chain[index];
    isDefined = true;
    if (index == 0) {
        const Restore<std::uint32_t> restoreFlags(flags);
        flags |= kInInitialEntityName;
        std::string name = getNameOfSymbolAsWritten(symbol);
        approximateLength += name.size() + 1;
        return name;
    }
    if (const SymbolTable* const exports = c.getExportsOfSymbol(chain[index - 1]))
        for (const auto& entry : *exports)
            if (c.getSymbolIfSameReference(entry.second, symbol) &&
                !isKnownSymbolName(entry.first) &&
                entry.first != InternalSymbolName::ExportEquals) {
                // (A default export has a name of its own, most of the time.)
                if (entry.first == InternalSymbolName::Default)
                    break;
                return std::string(str(entry.first));
            }
    for (const Node* declaration : symbol->declarations)
        if (const Node* const name = getNameOfDeclaration(declaration)) {
            isDefined = !(name->kind == Kind::ComputedPropertyName && isEntityNameExpression(name->expression));
            break;
        }
    return getNameOfSymbolAsWritten(symbol);
}

/// The names of chain[stopper] to chain[index]: a TypeReference, or an IndexedAccessType where a member is no export.
Printed NodeBuilder::createAccessFromSymbolChain(const SymbolVec& chain, std::size_t index,
                                                 std::size_t stopper,
                                                 const PrintedList* typeArguments)
{
    Symbol* const symbol = chain[index];
    bool isDefined = true;
    const std::string name = nameInChain(chain, index, isDefined);
    Symbol* const parent = index > 0 ? chain[index - 1] : nullptr;
    if (!isDefined && index > stopper) {
        const Printed left = createAccessFromSymbolChain(chain, index - 1, stopper, nullptr);
        for (const Node* declaration : symbol->declarations)
            if (const Node* const computed = getNameOfDeclaration(declaration))
                return left.kind == Kind::IndexedAccessType
                           ? left
                           : Printed{"(typeof " + left.text + ")[typeof " +
                                         entityNameToString(computed->expression) + "]",
                                     Kind::IndexedAccessType};
    }
    approximateLength += name.size() + 1;
    if (!(flags & kForbidIndexedAccessSymbolReferences) && parent && index > stopper) {
        const SymbolTable* const members = c.getMembersOfSymbol(parent);
        Symbol* const member = members ? members->get(symbol->escapedName) : nullptr;
        if (member && c.getSymbolIfSameReference(member, symbol)) {
            // A member of a class or an interface: C["name"].
            const Printed left = createAccessFromSymbolChain(chain, index - 1, stopper, nullptr);
            const Printed object =
                left.kind == Kind::IndexedAccessType
                    ? left
                    : withArguments(left.text, Kind::TypeReference, typeArguments);
            return {object.text + "[" + quoted(name) + "]", Kind::IndexedAccessType};
        }
    }
    if (index > stopper) {
        const Printed left = createAccessFromSymbolChain(chain, index - 1, stopper, nullptr);
        return withArguments(left.text + "." + name, Kind::TypeReference, typeArguments);
    }
    return withArguments(name, Kind::TypeReference, typeArguments);
}

/// ", { with: { type: "css" } }" for the module of 'declare module "*.css" with { type: "css" }'.
std::string NodeBuilder::importAttributesOfModule(const Symbol* moduleSymbol)
{
    const Node* const declaration = moduleSymbol->declarations[0];
    if (declaration->kind != Kind::ModuleDeclaration || !declaration->type)
        return {};
    std::vector<std::pair<std::string_view, std::string_view>> attributes;
    for (Symbol* const property : c.getPropertiesOfType(c.getTypeFromTypeNode(declaration->type))) {
        Type* const type = c.getTypeOfSymbol(property);
        if (type->flags & TypeFlags::StringLiteral)
            attributes.emplace_back(str(property->escapedName), str(static_cast<LiteralType*>(type)->stringValue));
    }
    if (attributes.empty())
        return {};
    std::sort(attributes.begin(), attributes.end());
    std::string text;
    for (const auto& attribute : attributes)
        text += (text.empty() ? "" : ", ") + (isIdentifierText(attribute.first) ? std::string(attribute.first) : quoted(attribute.first)) +
                ": " + quoted(attribute.second);
    return ", { with: { " + text + " } }";
}

/// The name of a symbol as a type: "a.B<C>", "typeof x" for a value, or "import("file").B".
Printed NodeBuilder::symbolToTypeNode(Symbol* symbol, std::uint32_t meaning, const PrintedList* typeArguments)
{
    const SymbolVec chain = lookupSymbolChain(
        symbol, meaning, !(flags & TypeFormatFlags::UseAliasDefinedOutsideCurrentScope));
    const std::string typeOf = meaning == SymbolFlags::Value ? "typeof " : "";
    if (isExternalModuleSymbol(chain[0])) {
        const Printed members = chain.size() > 1 ? createAccessFromSymbolChain(
                                                       chain, chain.size() - 1, 1, typeArguments)
                                                 : Printed{};
        const std::string specifier = getSpecifierForModuleSymbol(chain[0]);
        approximateLength += specifier.size() + 10;
        const std::string root = typeOf + "import(" + quoted(specifier) + importAttributesOfModule(chain[0]) + ")";
        if (chain.size() == 1)
            return withArguments(root, Kind::ImportType, typeArguments);
        Printed result{root + "." + members.text, members.kind == Kind::IndexedAccessType
                                                      ? Kind::IndexedAccessType
                                                      : Kind::ImportType};
        result.arguments = members.arguments;
        return result;
    }
    Printed name = createAccessFromSymbolChain(chain, chain.size() - 1, 0, typeArguments);
    if (typeOf.empty() || name.kind == Kind::IndexedAccessType)
        return name;
    return {typeOf + name.text, Kind::TypeQuery};
}

std::string NodeBuilder::symbolToExpression(Symbol* symbol, std::uint32_t meaning)
{
    const SymbolVec chain = lookupSymbolChain(symbol, meaning);
    return createExpressionFromSymbolChain(chain, chain.size() - 1);
}

std::string NodeBuilder::createExpressionFromSymbolChain(const SymbolVec& chain, std::size_t index)
{
    Symbol* const symbol = chain[index];
    std::string name;
    {
        const Restore<std::uint32_t> restoreFlags(flags);
        if (index == 0)
            flags |= kInInitialEntityName;
        name = getNameOfSymbolAsWritten(symbol);
    }
    if (isSingleOrDoubleQuote(name.empty() ? 0 : name[0]) && isExternalModuleSymbol(symbol)) {
        const std::string specifier = getSpecifierForModuleSymbol(symbol);
        approximateLength += specifier.size() + 2;
        return quoted(specifier);
    }
    approximateLength += name.size() + 1;
    if (index == 0)
        return name;
    const std::string left = createExpressionFromSymbolChain(chain, index - 1);
    // Only the first character decides whether a "." can stand before the name.
    std::string_view first = std::string_view(name).substr(0, 1);
    while (first.size() < name.size() && (static_cast<unsigned char>(name[first.size()]) & 0xC0) == 0x80)
        first = std::string_view(name).substr(0, first.size() + 1);
    if (first == "#" || isIdentifierText(first))
        return left + "." + name;
    if (first == "[" && name.size() >= 2)
        name = name.substr(1, name.size() - 2);
    if (isSingleOrDoubleQuote(name.empty() ? 0 : name[0]) && !(symbol->flags & SymbolFlags::EnumMember)) {
        std::string value;
        for (std::size_t i = 1; i + 1 < name.size(); ++i) {
            if (name[i] == '\\' && i + 2 < name.size())
                ++i;
            value += name[i];
        }
        return left + "[" + quoted(value, name[0]) + "]";
    }
    return left + "[" + name + "]";
}

std::string NodeBuilder::symbolToEntityName(Symbol* symbol, std::uint32_t meaning)
{
    std::string text;
    const SymbolVec chain = lookupSymbolChain(symbol, meaning);
    for (std::size_t i = 0; i < chain.size(); ++i) {
        const Restore<std::uint32_t> restoreFlags(flags);
        if (i == 0)
            flags |= kInInitialEntityName;
        else
            text += '.';
        text += getNameOfSymbolAsWritten(chain[i]);
    }
    return text;
}

/// The name of a property as a member of a type literal. "outerDeclaration" is the place the type is printed for.
std::string NodeBuilder::getPropertyNameNodeForSymbol(Symbol* symbol, const Node* outerDeclaration)
{
    const PoolVector<Node*>& declarations = symbol->declarations;
    if (isPrivateIdentifierClassElementDeclaration(symbol->valueDeclaration))
        return std::string(str(symbol->valueDeclaration->name->text));
    const bool stringNamed =
        !declarations.empty() &&
        std::all_of(declarations.begin(), declarations.end(), [this](const Node* d) {
            const Node* const name = getNameOfDeclaration(d);
            if (name && name->kind == Kind::ComputedPropertyName)
                return (c.checkExpression(name->expression)->flags & TypeFlags::StringLike) != 0;
            return name && name->kind == Kind::StringLiteral;
        });
    const bool singleQuote =
        !declarations.empty() &&
        std::all_of(declarations.begin(), declarations.end(), [](const Node* d) {
            const Node* const name = getNameOfDeclaration(d);
            return name && name->kind == Kind::StringLiteral &&
                   (name->flags & NodeFlags::SingleQuote);
        });
    const char quote = singleQuote ? '\'' : '"';
    const bool isMethod = (symbol->flags & SymbolFlags::Method) != 0;
    const auto forIdentifierOrLiteral = [&](const std::string& name) {
        const bool isMethodNamedNew = isMethod && name == "new";
        if (!isMethodNamedNew && isIdentifierText(name))
            return name;
        if (!stringNamed && !isMethodNamedNew && isNumericLiteralName(name) && stringToNumber(name) >= 0)
            return numberToString(stringToNumber(name));
        return quoted(name, quote, true);
    };
    if (Type* const nameType = c.getSymbolLinks(symbol).property.read().nameType) {
        // (An enum that only an import type could name has no name here.)
        const auto canName = [&](Symbol* container, std::uint32_t meaning) {
            for (; container && !isExternalModuleSymbol(container); container = container->parent, meaning = SymbolFlags::Namespace) {
                const SymbolVec chain = getAccessibleSymbolChain(c, container, outerDeclaration, meaning, false);
                if (!chain.empty() && hasVisibleDeclarations(c, chain[0]))
                    return true;
            }
            return false;
        };
        if ((nameType->flags & TypeFlags::EnumLiteral) && outerDeclaration && canName(nameType->symbol->parent, SymbolFlags::Value)) {
            const Restore<const Node*> restoreEnclosing(enclosingDeclaration);
            enclosingDeclaration = outerDeclaration;
            return "[" + symbolToExpression(nameType->symbol, SymbolFlags::Value) + "]";
        }
        if (nameType->flags & TypeFlags::StringOrNumberLiteral) {
            const auto* const literal = static_cast<LiteralType*>(nameType);
            const std::string name = nameType->flags & TypeFlags::StringLiteral
                                         ? std::string(str(literal->stringValue))
                                         : numberToString(literal->numberValue);
            if (!isIdentifierText(name) && (stringNamed || !isNumericLiteralName(name)))
                return quoted(name, quote, true);
            if (isNumericLiteralName(name) && name[0] == '-')
                return "[" + name + "]";
            return forIdentifierOrLiteral(name);
        }
        if (nameType->flags & TypeFlags::UniqueESSymbol)
            return "[" + symbolToExpression(nameType->symbol, SymbolFlags::Value) + "]";
    }
    return forIdentifierOrLiteral(symbolName(symbol));
}

// ------------------------------------------------------------------ type nodes that are printed again ---

/// The type of a node, or null when it is another one here, because of a type argument of the signature around it.
Type* NodeBuilder::getTypeOfReusableNode(Node* node)
{
    Type* const type = c.getTypeFromTypeNode(node);
    return mapper && c.instantiateType(type, mapper) != type ? nullptr : type;
}

Printed NodeBuilder::reuseTypeNode(Node* node)
{
    const std::size_t savedLength = approximateLength;
    Printed result = visitExistingNode(node);
    // Only what is written counts, also when a part of it is printed by another name.
    approximateLength = savedLength + (node->end - getFullStart(node));
    return result;
}

/// The node as it is written, without comments and line breaks. A part that means something else here is printed from its type.
Printed NodeBuilder::visitExistingNode(Node* node)
{
    if (auto result = visitExistingNodeWorker(node))
        return *result;
    Type* const type = c.getTypeFromTypeNode(node);
    return typeToTypeNode(mapper ? c.instantiateType(type, mapper) : type);
}

/// True when the first name of an entity name means here what it means where it is written, and can be reached from here.
bool NodeBuilder::trackExistingEntityName(Node* name, std::uint32_t meaning)
{
    Node* const leftmost = getFirstIdentifier(name);
    if (!leftmost || leftmost->kind != Kind::Identifier || isThisIdentifier(leftmost))
        return true;
    Symbol* symbol = c.resolveEntityName(leftmost, meaning, /*ignoreErrors*/ true, /*dontResolveAlias*/ true);
    if (symbol && (symbol->flags & SymbolFlags::TypeParameter))
        return true;
    if (enclosingDeclaration) {
        if (symbol)
            symbol = c.getExportSymbolOfValueSymbolIfExported(symbol);
        if (meaning & SymbolFlags::Value)
            for (auto scope = scopes.rbegin(); scope != scopes.rend(); ++scope) {
                const auto isNamed = [&](const Symbol* p) { return p->escapedName == leftmost->text; };
                const auto parameter = std::find_if(scope->parameters->begin(), scope->parameters->end(), isNamed);
                if (parameter != scope->parameters->end())
                    return symbol && symbol->valueDeclaration == (*parameter)->valueDeclaration;
                // A rest parameter that is printed as its elements.
                if (some(*scope->declared, isNamed))
                    return false;
            }
        Symbol* const here = c.resolveEntityName(leftmost, meaning, true, true, enclosingDeclaration);
        if (here == c.unknownSymbol || (!here && symbol) ||
            (here && symbol && !c.getSymbolIfSameReference(c.getExportSymbolOfValueSymbolIfExported(here), symbol)))
            return false;
        symbol = here;
    }
    if (!symbol)
        return true;
    if ((symbol->flags & SymbolFlags::FunctionScopedVariable) && symbol->valueDeclaration &&
        isPartOfParameterDeclaration(symbol->valueDeclaration))
        return true;
    return c.isSymbolAccessible(symbol, enclosingDeclaration, meaning, false).accessibility ==
           Accessibility::Accessible;
}

std::optional<Printed> NodeBuilder::visitExistingList(NodeList list)
{
    PrintedList nodes;
    for (Node* node : list)
        nodes.push_back(visitExistingNode(node));
    if (nodes.empty())
        return std::nullopt;
    return Printed{"<" + join(nodes, ", ") + ">"};
}

/// "A.B<C>" and "typeof a.b<C>".
std::optional<Printed> NodeBuilder::visitExistingReference(Node* node, bool isTypeOf)
{
    Node* const name = node->name;
    const std::uint32_t leftMeaning =
        isTypeOf ? SymbolFlags::Value | SymbolFlags::ExportValue
                 : std::uint32_t(name->kind == Kind::QualifiedName ? SymbolFlags::Namespace
                                                                   : SymbolFlags::Type);
    if (!isTypeOf) {
        if (isConstTypeReference(node))
            return std::nullopt;
        // A type parameter that stands for something else here.
        Symbol* const symbol = c.resolveEntityName(name, SymbolFlags::Type, /*ignoreErrors*/ true);
        if (symbol && (symbol->flags & SymbolFlags::TypeParameter)) {
            Type* const declaredType = c.getDeclaredTypeOfSymbol(symbol);
            if (mapper && c.getMappedType(declaredType, mapper) != declaredType)
                return std::nullopt;
        }
        // A name that means something else in JSDoc, or one without its type arguments there.
        if (isInJSFile(node)) {
            Type* const type = c.getTypeFromTypeNode(node);
            const Type* const target = type->objectFlags & ObjectFlags::Reference ? static_cast<TypeReference*>(type)->target : nullptr;
            if (c.getIntendedTypeFromJSDocTypeReference(node) ||
                (target && symbol && c.getDeclaredTypeOfSymbol(symbol) == target &&
                 int(node->typeArguments().size()) <
                     c.getMinTypeArgumentCount(static_cast<const InterfaceType*>(target)->typeParameters)))
                return std::nullopt;
        }
    }
    const bool isKept = trackExistingEntityName(name, leftMeaning);
    const std::optional<Printed> typeArguments = visitExistingList(node->typeArguments());
    if (isKept) {
        Printed result{(isTypeOf ? "typeof " : "") + entityNameToString(name),
                       isTypeOf ? Kind::TypeQuery : Kind::TypeReference};
        if (typeArguments) {
            result.text += typeArguments->text;
            result.arguments = typeArguments->text.size();
        }
        return result;
    }
    // By another name.
    const std::uint32_t meaning = isTypeOf ? SymbolFlags::Value : SymbolFlags::Type;
    Symbol* const symbol = c.resolveEntityName(name, meaning, /*ignoreErrors*/ true);
    if (!symbol || symbol == c.unknownSymbol ||
        c.isSymbolAccessible(symbol, enclosingDeclaration, meaning, false).accessibility != Accessibility::Accessible)
        return std::nullopt;
    Printed result = symbolToTypeNode(symbol->flags & SymbolFlags::Alias ? c.resolveAlias(symbol) : symbol, meaning);
    if (typeArguments && result.kind != Kind::IndexedAccessType) {
        result.text += typeArguments->text;
        result.arguments = typeArguments->text.size();
    }
    return result;
}

std::string NodeBuilder::visitExistingTypeParameter(Node* node)
{
    std::string text = typeParameterModifiers(getSyntacticModifierFlags(node)) + std::string(str(node->name->text));
    if (node->type)
        text += " extends " + visitExistingNode(node->type).text;
    if (node->initializer)
        text += " = " + visitExistingNode(node->initializer).text;
    return text;
}

/// A signature from its type parameters on. "returnMark" is ": " or " => ".
std::string NodeBuilder::visitExistingSignature(Node* node, std::string_view returnMark)
{
    const Signature* const signature = c.getSignatureFromDeclaration(node);
    scopes.push_back({&signature->parameters, &signature->parameters});
    std::string text;
    if (!node->typeParameters.empty()) {
        text = "<";
        for (Node* typeParameter : node->typeParameters)
            text += (text.size() > 1 ? ", " : "") + visitExistingTypeParameter(typeParameter);
        text += ">";
    }
    text += "(";
    bool first = true;
    for (Node* parameter : node->list) {
        text += (first ? "" : ", ") + std::string(parameter->token ? "..." : "") +
                bindingNameToString(parameter->name) + (parameter->body ? "?: " : ": ") +
                (parameter->type ? visitExistingNode(parameter->type).text : "any");
        first = false;
    }
    text += ")";
    if (node->kind != Kind::SetAccessor)
        text.append(returnMark) += node->type ? visitExistingNode(node->type).text : "any";
    scopes.pop_back();
    return text;
}

std::string NodeBuilder::visitExistingName(Node* name)
{
    if (name->kind != Kind::ComputedPropertyName)
        return std::string(getTextOfNode(name));
    if (isEntityNameExpression(name->expression) &&
        !trackExistingEntityName(name->expression, SymbolFlags::Value | SymbolFlags::ExportValue)) {
        // The name cannot be reached from here: what it is worth can be written.
        Type* const type = c.checkExpression(name->expression);
        if (type->flags & TypeFlags::StringOrNumberLiteral)
            return "[" + typeToTypeNode(type).text + "]";
    }
    return "[" + std::string(getTextOfNode(name->expression)) + "]";
}

/// A member of a type literal with its ";"; nothing for a computed name that gives no property.
std::string NodeBuilder::visitExistingMember(Node* member)
{
    if (member->name && member->name->kind == Kind::ComputedPropertyName &&
        hasDynamicName(member) && !c.hasLateBindableName(member))
        return std::string();
    const std::string readonly = hasSyntacticModifier(member, ModifierFlags::Readonly) ? "readonly " : "";
    const std::string question = member->token && member->token->kind == Kind::QuestionToken ? "?" : "";
    switch (member->kind) {
        case Kind::PropertySignature:
            return readonly + visitExistingName(member->name) + question + ": " +
                   (member->type ? visitExistingNode(member->type).text : "any") + ";";
        case Kind::MethodSignature:
            return visitExistingName(member->name) + question +
                   visitExistingSignature(member, ": ") + ";";
        case Kind::GetAccessor:
            return "get " + visitExistingName(member->name) + visitExistingSignature(member, ": ") +
                   ";";
        case Kind::SetAccessor:
            return "set " + visitExistingName(member->name) + visitExistingSignature(member, ": ") +
                   ";";
        case Kind::CallSignature: return visitExistingSignature(member, ": ") + ";";
        case Kind::ConstructSignature: return "new " + visitExistingSignature(member, ": ") + ";";
        case Kind::IndexSignature: {
            std::string text = readonly + "[";
            for (Node* parameter : member->list)
                text += std::string(getTextOfNode(parameter->name)) + ": " +
                        (parameter->type ? visitExistingNode(parameter->type).text : "any");
            return text + "]: " + (member->type ? visitExistingNode(member->type).text : "any") + ";";
        }
        default: return std::string();
    }
}

std::optional<Printed> NodeBuilder::visitExistingNodeWorker(Node* node)
{
    switch (node->kind) {
        case Kind::TypeReference: return visitExistingReference(node, /*isTypeOf*/ false);
        case Kind::TypeQuery:
            if (node->name->kind == Kind::ImportType)
                return Printed{"typeof " + visitExistingNode(node->name).text, Kind::TypeQuery};
            return visitExistingReference(node, /*isTypeOf*/ true);
        case Kind::ThisType:
            if (!getTypeOfReusableNode(node))
                return std::nullopt;
            return Printed{"this"};
        case Kind::LiteralType: return Printed{std::string(getTextOfNode(node))};
        case Kind::ParenthesizedType:
            return Printed{"(" + visitExistingNode(node->type).text + ")", Kind::ParenthesizedType};
        case Kind::ArrayType: return arrayOf(visitExistingNode(node->type));
        case Kind::OptionalType:
            return Printed{
                parenthesizeNonArrayTypeOfPostfixType(visitExistingNode(node->type)) + "?",
                Kind::OptionalType};
        case Kind::RestType: return Printed{"..." + visitExistingNode(node->type).text, Kind::RestType};
        case Kind::NamedTupleMember:
            return Printed{(node->token ? "..." : "") + std::string(str(node->name->text)) +
                               (node->body ? "?: " : ": ") + visitExistingNode(node->type).text,
                           Kind::NamedTupleMember};
        case Kind::TupleType: {
            PrintedList elements;
            for (Node* element : node->list) {
                // (An element that is no type of its own is never printed from its type.)
                auto printed = visitExistingNodeWorker(element);
                elements.push_back(printed ? *printed : visitExistingNode(element));
            }
            return Printed{"[" + join(elements, ", ") + "]", Kind::TupleType};
        }
        case Kind::UnionType:
        case Kind::IntersectionType: {
            PrintedList members;
            for (Node* member : node->list) {
                Printed printed = visitExistingNode(member);
                printed.text = parenthesizeConstituent(printed);
                members.push_back(std::move(printed));
            }
            return Printed{join(members, node->kind == Kind::UnionType ? " | " : " & "), node->kind};
        }
        case Kind::TypeOperator: {
            if (node->op == Kind::UniqueKeyword) {
                // "unique symbol" is the type of one declaration only.
                if (!enclosingDeclaration || !isNodeDescendantOf(node, enclosingDeclaration))
                    return std::nullopt;
                return Printed{"unique symbol", Kind::TypeOperator, node->op};
            }
            const Printed operand = visitExistingNode(node->type);
            if (node->op == Kind::ReadonlyKeyword)
                return readonlyOf(operand);
            return Printed{"keyof " + parenthesizeConstituent(operand), Kind::TypeOperator, node->op};
        }
        case Kind::IndexedAccessType:
            return Printed{parenthesizeNonArrayTypeOfPostfixType(visitExistingNode(node->type)) +
                               "[" + visitExistingNode(node->initializer).text + "]",
                           Kind::IndexedAccessType};
        case Kind::ConditionalType: {
            const std::string checkType = parenthesizeCheckType(visitExistingNode(node->expression));
            const std::string extendsType = parenthesizeExtendsType(visitExistingNode(node->type));
            const std::string trueType = visitExistingNode(node->initializer).text;
            return Printed{checkType + " extends " + extendsType + " ? " + trueType + " : " +
                               visitExistingNode(node->body).text,
                           Kind::ConditionalType};
        }
        case Kind::InferType: return Printed{"infer " + visitExistingTypeParameter(node->name), Kind::InferType};
        case Kind::MappedType: {
            const auto modifier = [](const Node* token, const char* text) {
                return !token ? std::string()
                              : (token->kind == Kind::PlusToken    ? "+"
                                 : token->kind == Kind::MinusToken ? "-"
                                                                   : "") +
                                    std::string(text);
            };
            std::string text =
                "{ " + modifier(node->token, "readonly ") + "[" +
                std::string(str(node->name->name->text)) + " in " +
                (node->name->type ? visitExistingNode(node->name->type).text : "any");
            if (node->expression)
                text += " as " + visitExistingNode(node->expression).text;
            return Printed{text + "]" + modifier(node->body, "?") + ": " +
                           (node->type ? visitExistingNode(node->type).text : "any") + "; }"};
        }
        case Kind::TemplateLiteralType: {
            std::string text(getTextOfNode(node->expression));
            for (Node* span : node->list)
                text += visitExistingNode(span->type).text + std::string(getTextOfNode(span->name));
            return Printed{std::move(text)};
        }
        case Kind::ImportType: {
            Node* const literal = node->expression ? node->expression->expression : static_cast<Node*>(nullptr);
            if (!literal || !isStringLiteralLike(literal))
                return std::nullopt;
            std::string specifier(getTextOfNode(literal));
            // In another file the module has another name.
            if (!enclosingDeclaration || getSourceFileOfNode(enclosingDeclaration) != getSourceFileOfNode(node))
                if (const Symbol* const moduleSymbol =
                        c.resolveExternalModuleName(node, literal, /*ignoreErrors*/ true))
                    specifier = quoted(getSpecifierForModuleSymbol(moduleSymbol));
            std::string text = (node->op == Kind::TypeOfKeyword ? "typeof import(" : "import(") + specifier;
            if (node->initializer)
                text += ", { " + std::string(getTextOfNode(node->initializer)) + " }";
            text += ")";
            if (node->name)
                text += "." + entityNameToString(node->name);
            if (const auto typeArguments = visitExistingList(node->typeArguments()))
                text += typeArguments->text;
            return Printed{std::move(text), Kind::ImportType};
        }
        case Kind::FunctionType: return Printed{visitExistingSignature(node, " => "), Kind::FunctionType};
        case Kind::ConstructorType:
            return Printed{
                (hasSyntacticModifier(node, ModifierFlags::Abstract) ? "abstract new " : "new ") +
                    visitExistingSignature(node, " => "),
                Kind::ConstructorType};
        case Kind::TypeLiteral: {
            std::string text;
            for (Node* member : node->list) {
                const std::string printed = visitExistingMember(member);
                if (!printed.empty())
                    text += printed + " ";
            }
            return Printed{text.empty() ? "{}" : "{ " + text + "}"};
        }
        case Kind::TypePredicate: {
            std::string text = node->token ? "asserts " : "";
            text += node->name->kind == Kind::Identifier ? str(node->name->text) : std::string_view("this");
            if (enclosingDeclaration && node->name->kind == Kind::Identifier)
                c.resolveName(node->name, node->name->text, SymbolFlags::Value, nullptr, /*isUse*/ true);  // as for any name here
            if (node->type)
                text += " is " + visitExistingNode(node->type).text;
            return Printed{std::move(text)};
        }
        default:
            // A keyword is itself. The types of JSDoc comments have no form in TypeScript.
            if (isKeyword(node->kind))
                return Printed{std::string(getTextOfNode(node))};
            return std::nullopt;
    }
}

bool symbolValueDeclarationIsContextSensitive(Checker& c, const Symbol* symbol)
{
    return symbol && symbol->valueDeclaration && isExpression(symbol->valueDeclaration) &&
           !c.isContextSensitive(symbol->valueDeclaration);
}

/// The text of the import by which a file knows a module, or else a path from the one to the other.
std::string getModuleSpecifierFrom(Checker& c, Symbol* moduleSymbol, const Node* location)
{
    const std::string name = getSpecifierForModuleSymbol(moduleSymbol);
    const SourceFile* const file = getSourceFileOfNode(location);
    if (!getDeclarationOfKind(moduleSymbol, Kind::SourceFile))
        return name;  // an ambient module
    for (Node* specifier : file->imports)
        if (c.resolveExternalModuleName(specifier, specifier, /*ignoreErrors*/ true) == moduleSymbol)
            return std::string(str(specifier->text));
    const std::string_view from = std::string_view(file->fileName).substr(0, file->fileName.rfind('/') + 1);
    std::size_t common = 0;
    for (std::size_t i = 0; i < std::min(from.size(), name.size()) && from[i] == name[i]; ++i)
        if (from[i] == '/')
            common = i + 1;
    if (common == 0)
        return name;
    std::string path;
    for (std::size_t i = 0; i < std::size_t(std::count(from.begin() + std::ptrdiff_t(common), from.end(), '/')); ++i)
        path += "../";
    path = (path.empty() ? "./" : path) + name.substr(common);
    if (path.size() > 6 && path.compare(path.size() - 6, 6, "/index") == 0)
        path.erase(path.size() - 6);
    return path;
}

}  // namespace

// ------------------------------------------------------------------ the checker's functions ---

/// Whether the text of a type has parts that may be not known yet: the types of members, parameters and results.
static bool mayAskForTypes(Type* type)
{
    const auto anyOf = [](const TypeVec& types) { return std::any_of(types.begin(), types.end(), mayAskForTypes); };
    if (type->aliasSymbol)
        return type->aliasTypeArguments && anyOf(*type->aliasTypeArguments);
    if (type->flags & TypeFlags::UnionOrIntersection)
        return anyOf(static_cast<UnionOrIntersectionType*>(type)->types);
    if (!(type->flags & TypeFlags::Object))
        return false;
    if (type->objectFlags & ObjectFlags::Reference) {
        const TypeVec* arguments = static_cast<TypeReference*>(type)->resolvedTypeArguments;
        return !arguments ? static_cast<TypeReference*>(type)->node != nullptr : arguments != nullptr && anyOf(*arguments);
    }
    return !(type->objectFlags & ObjectFlags::ClassOrInterface) &&
           !(type->symbol && (type->symbol->flags & (SymbolFlags::Class | SymbolFlags::Enum | SymbolFlags::ValueModule)));
}

void Checker::completePendingTypeTexts(std::string& text)
{
    for (std::size_t at = 0; (at = text.find('\1', at)) != std::string::npos;) {
        const std::size_t end = text.find('\2', at);
        if (end == std::string::npos)
            return;
        const PendingTypeText pending = pendingTypeTexts[std::size_t(std::stoul(text.substr(at + 1, end - at - 1)))];
        const std::string typeText = typeToString(pending.type, pending.enclosingDeclaration, pending.flags);
        text.replace(at, end - at + 1, typeText);
        at += typeText.size();
    }
}

void Checker::completePendingTypeTexts(DiagnosticMessageChain& chain)
{
    completePendingTypeTexts(chain.messageText);
    for (DiagnosticMessageChain& next : chain.next)
        completePendingTypeTexts(next);
}

void Checker::completePendingTypeTexts(Diagnostic& diagnostic)
{
    completePendingTypeTexts(diagnostic.messageText);
    for (DiagnosticMessageChain& next : diagnostic.next)
        completePendingTypeTexts(next);
    for (Diagnostic& related : diagnostic.relatedInformation)
        completePendingTypeTexts(related);
}

std::string Checker::typeToStringLater(Type* type)
{
    const Node* const enclosingDeclaration = nullptr;
    const std::uint32_t flags = TypeFormatFlags::AllowUniqueESSymbolType | TypeFormatFlags::UseAliasDefinedOutsideCurrentScope;
    if (!resolutionTargets.empty() && mayAskForTypes(type)) {
        std::size_t index = 0;
        while (index < pendingTypeTexts.size() &&
               (pendingTypeTexts[index].type != type || pendingTypeTexts[index].enclosingDeclaration != enclosingDeclaration ||
                pendingTypeTexts[index].flags != flags))
            ++index;
        if (index == pendingTypeTexts.size())
            pendingTypeTexts.push_back({type, enclosingDeclaration, flags});
        return "\1" + std::to_string(index) + "\2";
    }
    return typeToString(type, enclosingDeclaration, flags);
}

std::string Checker::typeToString(Type* type, const Node* enclosingDeclaration, std::uint32_t flags)
{
    if (isTrue(options.noErrorTruncation))
        flags |= TypeFormatFlags::NoTruncation;
    std::string result = NodeBuilder(*this, enclosingDeclaration, flags).typeToTypeNode(type).text;
    const std::size_t maxLength =
        2 * (flags & TypeFormatFlags::NoTruncation ? kNoTruncationMaximumTruncationLength
                                                   : kDefaultMaximumTruncationLength);
    if (result.size() < maxLength)
        return result;
    // The cut is after a number of bytes. TypeScript prints a mark for each byte of a character that is cut in two.
    std::size_t end = maxLength - 3;
    std::size_t start = end;
    while (start > 0 && (static_cast<unsigned char>(result[start]) & 0xC0) == 0x80)
        --start;
    const std::size_t broken = end - start;
    result.resize(start);
    for (std::size_t i = 0; i < broken; ++i)
        result += "\xEF\xBF\xBD";
    return result + "...";
}

std::string Checker::symbolToString(Symbol* symbol, const Node* enclosingDeclaration,
                                    std::uint32_t meaning, std::uint32_t flags)
{
    std::uint32_t builderFlags = 0;
    if (flags & SymbolFormatFlags::UseOnlyExternalAliasing)
        builderFlags |= kUseOnlyExternalAliasing;
    if (flags & SymbolFormatFlags::UseAliasDefinedOutsideCurrentScope)
        builderFlags |= TypeFormatFlags::UseAliasDefinedOutsideCurrentScope;
    NodeBuilder builder(*this, enclosingDeclaration, builderFlags);
    return flags & SymbolFormatFlags::AllowAnyNodeKind
               ? builder.symbolToExpression(symbol, meaning)
               : builder.symbolToEntityName(symbol, meaning);
}

std::string Checker::signatureToString(Signature* signature, const Node* enclosingDeclaration,
                                       std::uint32_t flags, int kind)
{
    const bool isConstruct = kind == int(SignatureKind::Construct);
    const Kind form = flags & TypeFormatFlags::WriteArrowStyleSignature
                          ? (isConstruct ? Kind::ConstructorType : Kind::FunctionType)
                          : (isConstruct ? Kind::ConstructSignature : Kind::CallSignature);
    return NodeBuilder(*this, enclosingDeclaration, flags).signatureToSignatureDeclaration(signature, form);
}

std::string Checker::typePredicateToString(TypePredicate* predicate, const Node* enclosingDeclaration)
{
    return NodeBuilder(*this, enclosingDeclaration,
                       TypeFormatFlags::UseAliasDefinedOutsideCurrentScope)
        .typePredicateToTypePredicateNode(predicate);
}

std::pair<std::string, std::string> Checker::getTypeNamesForErrorDisplay(Type* left, Type* right)
{
    std::string leftText = symbolValueDeclarationIsContextSensitive(*this, left->symbol)
                               ? typeToString(left, left->symbol->valueDeclaration)
                               : typeToString(left);
    std::string rightText = symbolValueDeclarationIsContextSensitive(*this, right->symbol)
                                ? typeToString(right, right->symbol->valueDeclaration)
                                : typeToString(right);
    if (leftText == rightText) {
        leftText = getTypeNameForErrorDisplay(left);
        rightText = getTypeNameForErrorDisplay(right);
    }
    return {std::move(leftText), std::move(rightText)};
}

std::string Checker::getTypeNameForErrorDisplay(Type* type)
{
    return typeToString(type, nullptr, TypeFormatFlags::UseFullyQualifiedType);
}

std::string Checker::getNameOfSymbolAsWritten(Symbol* symbol)
{
    return NodeBuilder(*this, nullptr, TypeFormatFlags::UseAliasDefinedOutsideCurrentScope)
        .getNameOfSymbolAsWritten(symbol);
}

SymbolVec Checker::getSymbolChainWithModule(Symbol* symbol, const Node* enclosingDeclaration, std::uint32_t meaning,
                                            const std::function<std::string(const Symbol*)>& specifierOf)
{
    NodeBuilder builder(*this, enclosingDeclaration, 0);
    builder.specifierOf = &specifierOf;
    return builder.lookupSymbolChain(symbol, meaning, /*yieldModuleSymbol*/ true);
}

std::string Checker::getFullyQualifiedName(Symbol* symbol, const Node* containingLocation)
{
    if (symbol->parent)
        return getFullyQualifiedName(symbol->parent, containingLocation) + "." + symbolToString(symbol);
    if (containingLocation && isExternalModuleSymbol(symbol))
        return quoted(getModuleSpecifierFrom(*this, symbol, containingLocation));
    return symbolToString(symbol);
}

Checker::SymbolAccessibilityResult Checker::isSymbolAccessible(
    Symbol* symbol, const Node* enclosingDeclaration, std::uint32_t meaning,
    bool shouldComputeAliasesToMakeVisible)
{
    if (!symbol || !enclosingDeclaration)
        return {};
    if (auto result = isAnySymbolAccessible(*this, {symbol}, enclosingDeclaration, symbol, meaning,
                                            shouldComputeAliasesToMakeVisible))
        return *result;
    // The symbol is local to where it is declared, or it is in a module that does not export it.
    SymbolAccessibilityResult result;
    result.accessibility = SymbolAccessibility::NotAccessible;
    result.errorSymbolName = symbolToString(symbol, enclosingDeclaration, meaning);
    Symbol* symbolExternalModule = nullptr;
    for (std::size_t i = 0; i < symbol->declarations.size() && !symbolExternalModule; ++i)
        symbolExternalModule = getExternalModuleContainer(*this, symbol->declarations[i]);
    if (symbolExternalModule && symbolExternalModule != getExternalModuleContainer(*this, enclosingDeclaration)) {
        result.accessibility = SymbolAccessibility::CannotBeNamed;
        result.errorModuleName = symbolToString(symbolExternalModule);
        result.errorNode = isInJSFile(enclosingDeclaration) && enclosingDeclaration->kind != Kind::SourceFile
                               ? const_cast<Node*>(enclosingDeclaration)
                               : nullptr;
    }
    return result;
}

bool Checker::isTypeSymbolAccessible(Symbol* typeSymbol, const Node* enclosingDeclaration)
{
    return isSymbolAccessible(typeSymbol, enclosingDeclaration, SymbolFlags::Type, false)
               .accessibility == SymbolAccessibility::Accessible;
}

bool Checker::isValueSymbolAccessible(Symbol* symbol, const Node* enclosingDeclaration)
{
    return isSymbolAccessible(symbol, enclosingDeclaration, SymbolFlags::Value, false)
               .accessibility == SymbolAccessibility::Accessible;
}

/// What a declaration is in, for its visibility: past the lists of a variable statement or an import.
static const Node* getDeclarationContainer(const Node* node)
{
    const Node* const outer = findAncestor(getRootDeclaration(const_cast<Node*>(node)), [](const Node* n) {
        switch (n->kind) {
            case Kind::VariableDeclaration:
            case Kind::VariableDeclarationList:
            case Kind::ImportSpecifier:
            case Kind::NamedImports:
            case Kind::NamespaceImport:
            case Kind::ImportClause: return false;
            default: return true;
        }
    });
    return outer->parent;
}

bool Checker::isDeclarationVisible(const Node* node)
{
    if (!node)
        return false;
    const auto determineIfDeclarationIsVisible = [&]() {
        switch (node->kind) {
            case Kind::BindingElement: return isDeclarationVisible(node->parent->parent);
            case Kind::VariableDeclaration:
                if (isBindingPattern(node->name) && node->name->list.empty())
                    return false;  // it declares nothing
                [[fallthrough]];
            case Kind::ModuleDeclaration:
            case Kind::ClassDeclaration:
            case Kind::InterfaceDeclaration:
            case Kind::TypeAliasDeclaration:
            case Kind::FunctionDeclaration:
            case Kind::EnumDeclaration:
            case Kind::ImportEqualsDeclaration: {
                if (isExternalModuleAugmentation(node) || isImplicitlyExportedJSDocDeclaration(node))
                    return true;
                const Node* const parent = getDeclarationContainer(node);
                // Neither exported nor in an ambient module, where all is.
                if (!(getCombinedModifierFlags(node) & ModifierFlags::Export) &&
                    !(node->kind != Kind::ImportEqualsDeclaration &&
                      parent->kind != Kind::SourceFile && (parent->flags & NodeFlags::Ambient)))
                    return isGlobalSourceFile(parent);
                return isDeclarationVisible(parent);
            }
            case Kind::PropertyDeclaration:
            case Kind::PropertySignature:
            case Kind::GetAccessor:
            case Kind::SetAccessor:
            case Kind::MethodDeclaration:
            case Kind::MethodSignature:
                if (hasEffectiveModifier(node, ModifierFlags::Private | ModifierFlags::Protected))
                    return false;
                [[fallthrough]];
            case Kind::Constructor:
            case Kind::ConstructSignature:
            case Kind::CallSignature:
            case Kind::IndexSignature:
            case Kind::Parameter:
            case Kind::ModuleBlock:
            case Kind::FunctionType:
            case Kind::ConstructorType:
            case Kind::TypeLiteral:
            case Kind::TypeReference:
            case Kind::ArrayType:
            case Kind::TupleType:
            case Kind::UnionType:
            case Kind::IntersectionType:
            case Kind::ParenthesizedType:
            case Kind::NamedTupleMember: return isDeclarationVisible(node->parent);
            case Kind::TypeParameter:
            case Kind::SourceFile:
            case Kind::NamespaceExportDeclaration: return true;
            case Kind::ExportSpecifier: {
                // "export { x }" makes the name visible, "export { x } from" does not.
                const Node* const declaration = node->parent->parent;
                return !declaration->expression && isDeclarationVisible(declaration->parent);
            }
            default: return false;
        }
    };
    if (usesDeclaredVisibility) {
        const auto known = declaredVisibility.find(node);
        if (known != declaredVisibility.end())
            return known->second != 0;
        const bool isVisible = determineIfDeclarationIsVisible();
        declaredVisibility[node] = isVisible;
        return isVisible;
    }
    int visible = getNodeLinks(node).isVisible;
    if (visible < 0) {
        visible = determineIfDeclarationIsVisible();
        getNodeLinks(node).isVisible = std::int8_t(visible);
    }
    return visible != 0;
}

bool Checker::hasVisibleDeclarations(const Symbol* symbol, PoolVector<Node*>* aliasesToMakeVisible)
{
    return tsc::hasVisibleDeclarations(*this, symbol, aliasesToMakeVisible);
}

}  // namespace tsc
}  // namespace internal
}  // namespace script
