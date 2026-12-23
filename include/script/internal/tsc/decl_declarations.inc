// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0
// Members of Checker for the errors of declaration files (declarations.cpp).

/// Which declarations a declaration file shows. What messages have asked before that ("isVisible") is not used for it.
std::unordered_map<const Node*, int> declaredVisibility;
bool usesDeclaredVisibility = false;
void markLinkedAliases(Node* node);
bool isInheritedThisProperty(Symbol* symbol);
SymbolAccessibilityResult isEntityNameVisible(Node* entityName, const Node* enclosingDeclaration);
bool hasVisibleDeclarations(const Symbol* symbol, PoolVector<Node*>* aliasesToMakeVisible);  ///< printing.cpp
/// The symbols that name "symbol", from a module on when nothing nearer does. "specifierOf" names the modules to choose from.
SymbolVec getSymbolChainWithModule(Symbol* symbol, const Node* enclosingDeclaration, std::uint32_t meaning,
                                   const std::function<std::string(const Symbol*)>& specifierOf);  ///< printing.cpp
bool requiresAddingImplicitUndefined(Node* parameter, const Node* enclosingDeclaration);
bool isImplementationOfOverload(const Node* node);
bool isDefinitelyReferenceToGlobalSymbolObject(Node* node);
