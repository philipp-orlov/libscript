// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0
// Members of Checker that only printing.cpp uses.

/// getAccessibleSymbolChain by symbol, scope, meaning and "only external aliases"; an empty chain: there is none.
struct AccessibleChain
{
    const Node* scope = nullptr;
    std::uint32_t meaning = 0;
    bool useOnlyExternalAliasing = false;
    SymbolVec chain;
};
std::unordered_map<const Symbol*, std::vector<AccessibleChain>> accessibleChainCache;
/// getAlternativeContainingModules, by the ids of the symbol and of the file that asks.
std::unordered_map<std::uint64_t, SymbolVec> extendedContainersByFile;
/// The texts of types that an error needs while the type of something is still being worked out. To print the type then would
/// ask for that very thing and find a cycle that is none. So the error gets a mark, "\1" + index + "\2", and the text later.
struct PendingTypeText
{
    Type* type;
    const Node* enclosingDeclaration;
    std::uint32_t flags;
};
PoolVector<PendingTypeText> pendingTypeTexts;
void completePendingTypeTexts(std::string& text);
void completePendingTypeTexts(DiagnosticMessageChain& chain);
/// Puts the texts in the places of the marks in an error.
void completePendingTypeTexts(Diagnostic& diagnostic);
/// A class's static side without its abstract construct signatures, by the resolved members it was made from.
std::unordered_map<const ResolvedMembers*, Type*> objectTypesWithoutAbstractConstructSignatures;
