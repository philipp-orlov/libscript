// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// What the parts of the declaration errors share: declarations.cpp walks over the declarations of a file as TypeScript's
// declaration emitter does, and declaration_types.cpp over the types that such a file would have to write out.
#pragma once

#include "module_specifiers.hpp"
#include "script/internal/tsc/checker.hpp"

namespace script {
namespace internal {
namespace tsc {

/// Hears of each name a declaration file would use, and makes errors of those it cannot (TypeScript's symbol tracker).
class DeclarationTracker
{
public:
    DeclarationTracker(Checker& checker, SourceFile* sourceFile);

    Checker& c;
    SourceFile* const file;
    const bool isolatedDeclarations;
    std::vector<Diagnostic> diagnostics;

    /// What a name is for, which decides the message when it cannot be used.
    struct Context
    {
        enum Form { None, OfNode, OfNodeName, DefaultExport, ExtendsClause } form = None;
        Node* node = nullptr;
    };
    Context context;
    Node* errorNameNode = nullptr;
    Node* errorFallbackNode = nullptr;
    /// Statements that are not exported, but that an exported one uses.
    PoolVector<Node*> lateMarkedStatements;
    /// The class of "exports.C = class C {}", which can be named inside itself.
    const Symbol* watchedClassSymbol = nullptr;

    bool trackSymbol(Symbol* symbol, const Node* enclosingDeclaration, std::uint32_t meaning);
    bool handleSymbolAccessibilityError(const Checker::SymbolAccessibilityResult& result);
    void checkEntityNameVisibility(Node* entityName, const Node* enclosingDeclaration);
    void reportInaccessible(std::string_view what);
    void reportPrivateInBaseOfClassExpression(const std::string& propertyName);
    void reportCyclicStructureError();
    void reportTruncationError();
    void reportNonSerializableProperty(const std::string& propertyName);
    void reportLikelyUnsafeImportRequiredError(const std::string& specifier, const std::string& name);
    /// An error when only import("...") can name the symbol, with a path into the "node_modules" of another package.
    void checkModuleSpecifier(Symbol* symbol, const Node* enclosingDeclaration, std::uint32_t meaning);
    /// The type of this node cannot be told from the file alone.
    void reportInferenceFallback(Node* node);

private:
    ModuleSpecifiers specifiers_;
    std::string errorDeclarationNameWithFallback() const;
    Node* errorNode() const { return errorNameNode ? errorNameNode : errorFallbackNode; }
    void add(const Node* node, const Message& message, const std::vector<std::string>& args = {});
};

/// The type of a declaration without a type annotation, as the declaration file would write it.
void serializeTypeOfDeclaration(DeclarationTracker& tracker, Node* declaration, const Node* enclosingDeclaration);
void serializeReturnTypeOfSignature(DeclarationTracker& tracker, Node* declaration, const Node* enclosingDeclaration);
void serializeTypeOfExpression(DeclarationTracker& tracker, Node* expression, const Node* enclosingDeclaration);
void serializeTypeOfExtended(DeclarationTracker& tracker, Node* expression, const Node* enclosingDeclaration);  ///< in "class extends f()"
/// The initializer of "const x = E.A", which is written instead of a type.
void serializeLiteralConstValue(DeclarationTracker& tracker, Node* declaration, const Node* enclosingDeclaration);
/// The index signatures that computed names of a class make.
void serializeLateBoundIndexSignatures(DeclarationTracker& tracker, Node* cls, const Node* enclosingDeclaration);
/// 1, -1, "a", true...
bool isPrimitiveLiteralValue(const Node* node, bool includeBigInt = true);

}  // namespace tsc
}  // namespace internal
}  // namespace script
