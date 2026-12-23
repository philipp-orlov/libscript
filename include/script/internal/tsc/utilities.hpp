// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Questions about nodes, without types: TypeScript's utilities.ts and utilitiesPublic.ts, under the same names. Every
// function takes null and says no.
#pragma once

#include "script/internal/tsc/program.hpp"

namespace script {
namespace internal {
namespace tsc {

/// Calls "each" on every child in the order of the source; a true answer stops the walk and is the result.
bool forEachChild(const Node* node, const std::function<bool(Node*)>& each);
/// Calls "each" on each return statement of a function's body, not of functions inside it.
bool forEachReturnStatement(Node* body, const std::function<bool(Node*)>& each);
void forEachYieldExpression(Node* body, const std::function<void(Node*)>& each);

// ---- kinds ----
bool isKeyword(Kind k);
bool isTokenKind(Kind k);
bool isAssignmentOperator(Kind k);
bool isCompoundAssignment(Kind k);
bool isLogicalOrCoalescingAssignmentOperator(Kind k);
bool isLogicalOrCoalescingBinaryOperator(Kind k);
bool isEqualityOperatorKind(Kind k);
bool isModifierKind(Kind k);
/// "+", "=>", "class"...: a token as it is written.
const char* tokenToString(Kind k);
bool isIdentifier(const Node* n);
bool isPrivateIdentifier(const Node* n);
bool isMemberName(const Node* n);            ///< Identifier or PrivateIdentifier
bool isStringLiteralLike(const Node* n);     ///< StringLiteral or NoSubstitutionTemplateLiteral
bool isStringOrNumericLiteralLike(const Node* n);
bool isSignedNumericLiteral(const Node* n);
bool isLiteralExpression(const Node* n);
bool isPropertyName(const Node* n);
bool isEntityName(const Node* n);
bool isFunctionLike(const Node* n);          ///< signatures and function types too
bool isFunctionLikeDeclaration(const Node* n);
bool isFunctionExpressionOrArrowFunction(const Node* n);
bool isFunctionOrModuleBlock(const Node* n);
bool isFunctionBlock(const Node* n);
bool isObjectLiteralMethod(const Node* n);
bool isObjectLiteralOrClassExpressionMethodOrAccessor(const Node* n);
bool isMethodOrAccessor(const Node* n);
bool isAccessor(const Node* n);              ///< get or set
bool isClassLike(const Node* n);
bool isClassElement(const Node* n);
bool isClassOrInterfaceLike(const Node* n);
bool isObjectTypeDeclaration(const Node* n); ///< class, interface or type literal
bool isTypeElement(const Node* n);
bool isObjectLiteralElementLike(const Node* n);
bool isTypeNode(const Node* n);
bool isBindingPattern(const Node* n);
bool isAssignmentPattern(const Node* n);     ///< an array or object literal
bool isArrayBindingElement(const Node* n);
bool isStatement(const Node* n);
bool isDeclaration(const Node* n);
bool isDeclarationStatement(const Node* n);
bool isExpression(const Node* n);
bool isLeftHandSideExpression(const Node* n);
bool isUnaryExpression(const Node* n);
bool isAssertionExpression(const Node* n);   ///< <T>x, x as T; not satisfies
bool isConstTypeReference(const Node* type);
bool isConstAssertion(const Node* n);
bool isIterationStatement(const Node* n, bool lookInLabeledStatements);
bool isBlockScope(const Node* n, const Node* parent);
bool isForInOrOfStatement(const Node* n);
bool isPropertyAccessOrQualifiedName(const Node* n);
bool isCallOrNewExpression(const Node* n);
bool isCallOrConstructSignatureDeclaration(const Node* n);
bool isAccessExpression(const Node* n);
bool isPropertyAccessChain(const Node* n);
bool isElementAccessChain(const Node* n);
bool isCallChain(const Node* n);
bool isOptionalChain(const Node* n);
bool isOptionalChainRoot(const Node* n);
bool isExpressionOfOptionalChainRoot(const Node* n);
bool isOutermostOptionalChain(const Node* n);
bool isNullishCoalesce(const Node* n);
bool isJsxElementLike(const Node* n);        ///< JsxElement, JsxSelfClosingElement, JsxFragment
bool isJsxOpeningLikeElement(const Node* n);
bool isJsxAttributeLike(const Node* n);
bool isJsxCallLike(const Node* n);
bool isIntrinsicJsxName(std::string_view name);
bool isJsxIntrinsicTagName(const Node* tagName);
bool isParameterPropertyDeclaration(const Node* n, const Node* parent);
bool isAutoAccessorPropertyDeclaration(const Node* n);
bool isPropertyDeclarationLike(const Node* n);
bool isPrivateIdentifierClassElementDeclaration(const Node* n);
bool isNamedDeclaration(const Node* n);
bool isImportOrExportSpecifier(const Node* n);
bool isTypeOnlyImportDeclaration(const Node* n);
bool isTypeOnlyExportDeclaration(const Node* n);
bool isTypeOnlyImportOrExportDeclaration(const Node* n);
bool isPartOfTypeNode(const Node* n);
bool isPartOfTypeQuery(const Node* n);
bool isPartOfTypeOnlyImportOrExportDeclaration(const Node* n);
bool isPartOfParameterDeclaration(const Node* n);
bool isInTypeQuery(const Node* n);
bool isExpressionNode(const Node* n);        ///< an expression that is evaluated
bool isInExpressionContext(const Node* n);
bool isDottedName(const Node* n);
bool isEntityNameExpression(const Node* n);
bool isPropertyAccessEntityNameExpression(const Node* n);
bool isPushOrUnshiftIdentifier(const Node* n);
bool isRightSideOfQualifiedNameOrPropertyAccess(const Node* n);
bool isExpressionWithTypeArgumentsInClassExtendsClause(const Node* n);
bool isInJSFile(const Node* n);
bool isInJsonFile(const Node* n);
bool isSourceFileJS(const SourceFile* f);
bool isJsonSourceFile(const SourceFile* f);
bool isExternalModule(const SourceFile* f);
bool isExternalOrCommonJsModule(const SourceFile* f);
/// Made of a "@typedef" at the top of a module: a type alias, or the namespaces of "A.B.T".
bool isImplicitlyExportedJSDocDeclaration(const Node* n);
bool isGlobalSourceFile(const Node* n);
bool isExternalModuleImportEqualsDeclaration(const Node* n);
bool isInternalModuleImportEqualsDeclaration(const Node* n);
bool isExternalModuleReference(const Node* n);
bool isRequireCall(const Node* n, bool requireStringLiteralLikeArgument);
bool isVariableDeclarationInitializedToRequire(const Node* n);
bool isImportCall(const Node* n);
bool isSuperCall(const Node* n);
bool isSuperProperty(const Node* n);
bool isAmbientModule(const Node* n);         ///< declare module "x" or declare global
bool isGlobalScopeAugmentation(const Node* n);
bool isModuleAugmentationExternal(const Node* n);
bool isExternalModuleAugmentation(const Node* n);
bool isModuleWithStringLiteralName(const Node* n);
bool isShorthandAmbientModuleSymbol(const Symbol* s);
bool isEffectiveExternalModule(const SourceFile* f, const CompilerOptions& o);
bool isConstantVariableDeclaration(const Node* n);
bool isEnumConst(const Node* n);
bool isEnumDeclaration(const Node* n);
bool isCatchClauseVariableDeclarationOrBindingElement(const Node* n);
bool isGeneratorFunction(const Node* n);
/// Bits of getFunctionFlags.
namespace FunctionFlags { enum : unsigned { Normal = 0, Generator = 1, Async = 2, Invalid = 4, AsyncGenerator = Async | Generator }; }
unsigned getFunctionFlags(const Node* n);

// ---- modifiers ----
bool hasModifier(const Node* n, std::uint32_t flags);
bool hasSyntacticModifier(const Node* n, std::uint32_t flags);
bool hasEffectiveModifier(const Node* n, std::uint32_t flags);  ///< JSDoc modifiers count in a JavaScript file
std::uint32_t getSyntacticModifierFlags(const Node* n);
std::uint32_t getEffectiveModifierFlags(const Node* n);
std::uint32_t modifierToFlag(Kind k);
bool hasStaticModifier(const Node* n);
bool hasOverrideModifier(const Node* n);
bool hasAbstractModifier(const Node* n);
bool hasAmbientModifier(const Node* n);
bool hasAccessorModifier(const Node* n);
bool hasReadonlyModifier(const Node* n);     ///< hasEffectiveReadonlyModifier
bool isStatic(const Node* n);
bool hasDecorators(const Node* n);
/// Flags of a declaration with those of what is around it (a variable's statement, a binding element's root).
std::uint32_t getCombinedNodeFlags(const Node* n);
std::uint32_t getCombinedModifierFlags(const Node* n);
bool isVarConst(const Node* n);              ///< const, using or await using
bool isVarConstLike(const Node* n);
bool isVarConstOnly(const Node* n);
bool isVarUsing(const Node* n);
bool isVarAwaitUsing(const Node* n);
bool isLet(const Node* n);
bool isBlockOrCatchScoped(const Node* n);

// ---- parts of declarations ----
Node* getNameOfDeclaration(const Node* n);
Node* getNonAssignedNameOfDeclaration(const Node* n);
bool hasDynamicName(const Node* declaration);
bool isDynamicName(const Node* name);
bool isLateVisibilityPaintedStatement(const Node* n);
/// The text of an identifier, a string or a number as a name; null for a computed name that is no literal.
Atom getPropertyNameForPropertyNameNode(const Node* name);
Atom getTextOfPropertyName(const Node* name);
/// "[x]" as written, for messages (declarationNameToString).
std::string declarationNameToString(const Node* name);
std::string entityNameToString(const Node* name);
Node* getEffectiveTypeAnnotationNode(const Node* n);
Node* getEffectiveReturnTypeNode(const Node* n);
NodeList getEffectiveTypeParameterDeclarations(const Node* n);
Node* getEffectiveConstraintOfTypeParameter(const Node* n);
Node* getEffectiveInitializer(const Node* n);
bool hasOnlyExpressionInitializer(const Node* n);
bool hasQuestionToken(const Node* n);
bool hasInitializer(const Node* n);
bool isRestParameter(const Node* n);
bool isOptionalDeclaration(const Node* n);
bool hasRestParameter(const Node* signature);
Node* getThisParameter(const Node* signature);
bool parameterIsThisKeyword(const Node* parameter);
bool isThisIdentifier(const Node* n);
bool isThisInTypeQuery(const Node* n);
Node* getRootDeclaration(Node* n);
bool isPartOfDeclarationWithName(const Node* n);
Node* getFirstConstructorWithBody(const Node* cls);
Node* getSetAccessorValueParameter(const Node* accessor);
Node* getClassExtendsHeritageElement(const Node* cls);      ///< getEffectiveBaseTypeNode
PoolVector<Node*> getEffectiveImplementsTypeNodes(const Node* cls);
PoolVector<Node*> getInterfaceBaseTypeNodes(const Node* n);
Node* getHeritageClause(NodeList clauses, Kind kind);
Node* getExternalModuleName(const Node* importOrExport);
Node* getExternalModuleImportEqualsDeclarationExpression(const Node* n);
Node* getNamespaceDeclarationNode(const Node* n);
bool isDefaultImport(const Node* n);
Node* getImmediatelyInvokedFunctionExpression(const Node* func);
Node* getDeclarationOfKind(const Symbol* s, Kind kind);
Node* getClassLikeDeclarationOfSymbol(const Symbol* s);
bool isBodylessFunctionLike(const Node* n);
bool nodeIsMissing(const Node* n);
bool nodeIsPresent(const Node* n);
bool nodeIsSynthesized(const Node* n);
bool isComputedNonLiteralName(const Node* name);
bool isDeclarationName(const Node* n);
bool isDeclarationNameOrImportPropertyName(const Node* n);
bool isIdentifierName(const Node* n);
bool isAliasSymbolDeclaration(const Node* n);
Node* getAliasDeclarationFromName(const Node* n);
bool isSingleOrDoubleQuote(int c);

// ---- around a node ----
Node* findAncestor(const Node* n, const std::function<bool(Node*)>& test);
Node* findAncestorKind(const Node* n, Kind kind);
bool isNodeDescendantOf(const Node* n, const Node* ancestor);
Node* getContainingFunction(const Node* n);
Node* getContainingFunctionDeclaration(const Node* n);
Node* getContainingFunctionOrClassStaticBlock(const Node* n);
Node* getContainingClass(const Node* n);
Node* getContainingClassExcludingClassDecorators(const Node* n);
Node* getThisContainer(const Node* n, bool includeArrowFunctions, bool includeClassComputedPropertyName);
Node* getSuperContainer(const Node* n, bool stopOnFunctions);
Node* getNewTargetContainer(const Node* n);
Node* getEnclosingBlockScopeContainer(const Node* n);
Node* getEnclosingContainer(const Node* n);
Node* walkUpParenthesizedTypes(Node* n);
Node* walkUpParenthesizedExpressions(Node* n);
Node* walkUpBindingElementsAndPatterns(Node* n);
Node* walkUpOuterExpressions(Node* n);
Node* skipParentheses(const Node* n);
Node* skipTypeParentheses(const Node* n);
/// Kinds of outer expressions, for "skipOuterExpressions".
namespace OuterExpressionKinds { enum : unsigned { Parentheses = 1, TypeAssertions = 2, NonNullAssertions = 4, Satisfies = 8, Assertions = TypeAssertions | NonNullAssertions | Satisfies, ExpressionsWithTypeArguments = 16, All = Parentheses | Assertions | ExpressionsWithTypeArguments }; }
Node* skipOuterExpressions(const Node* n, unsigned kinds = OuterExpressionKinds::All);
Node* getEffectiveCheckNode(const Node* n);
Node* getFirstIdentifier(const Node* entityName);
Node* getLeftmostAccessExpression(const Node* n);
Node* getLeftmostExpression(const Node* n, bool stopAtCallExpressions);
bool isInsideWithStatement(const Node* n);
bool isInTopLevelContext(const Node* n);

// ---- assignments ----
enum class AssignmentKind { None, Definite, Compound };
AssignmentKind getAssignmentTargetKind(const Node* n);
Node* getAssignmentTarget(const Node* n);
bool isAssignmentTarget(const Node* n);
bool isDestructuringAssignment(const Node* n);
bool isAssignmentExpression(const Node* n, bool excludeCompoundAssignment = false);
bool isInCompoundLikeAssignment(const Node* n);
bool isWriteAccess(const Node* n);
bool isWriteOnlyAccess(const Node* n);
bool isDeleteTarget(const Node* n);
/// Reads and writes, as "accessKind".
enum class AccessKind { Read, Write, ReadWrite };
AccessKind accessKind(const Node* n);
/// Special assignments of JavaScript files: exports.x = ..., module.exports = ..., this.x = ..., F.prototype.x = ..., F.x = ...
enum class AssignmentDeclarationKind { None, ExportsProperty, ModuleExports, PrototypeProperty, ThisProperty, Property, Prototype, ObjectDefinePropertyValue, ObjectDefinePropertyExports, ObjectDefinePrototypeProperty };
AssignmentDeclarationKind getAssignmentDeclarationKind(const Node* n);

// ---- modules ----
enum class ModuleInstanceState { NonInstantiated, Instantiated, ConstEnumOnly };
ModuleInstanceState getModuleInstanceState(const Node* moduleDeclaration);
bool isExternalModuleNameRelative(std::string_view name);

// ---- positions and text ----
/// The text of a node as written.
std::string_view getTextOfNode(const Node* n);
std::string_view getSourceTextOfNode(const SourceFile* f, const Node* n);
/// Past blanks and comments.
std::uint32_t skipTrivia(std::string_view text, std::uint32_t pos);
/// What an error about a node underlines: a function's name, a class's name, the expression of a return...
void getErrorSpanForNode(const SourceFile* f, const Node* n, std::uint32_t& start, std::uint32_t& length);
void getSpanOfTokenAtPosition(const SourceFile* f, std::uint32_t pos, std::uint32_t& start, std::uint32_t& length);
Diagnostic createDiagnosticForNode(const Node* n, const Message& message, const std::vector<std::string>& args = {});
Diagnostic createFileDiagnostic(SourceFile* f, std::uint32_t start, std::uint32_t length, const Message& message, const std::vector<std::string>& args = {});
/// By file, start, length, code and text, as TypeScript sorts them; "sortAndDeduplicateDiagnostics" also drops equals.
int compareDiagnostics(const Diagnostic& a, const Diagnostic& b);
void sortAndDeduplicateDiagnostics(std::vector<Diagnostic>& list);
std::string flattenDiagnosticMessageText(const Diagnostic& d);

// ---- strings and numbers ----
/// A number as JavaScript prints it (on ecmascript/numconv).
std::string numberToString(double value);
/// A string as JavaScript's Number() reads it.
double stringToNumber(std::string_view text);
bool isNumericLiteralName(std::string_view name);
std::string escapeString(std::string_view text, char quote, bool asciiOnly = false);
bool isIdentifierText(std::string_view name);
/// Of a list, the best guess for a misspelled name, or -1 (getSpellingSuggestion). "candidateName" gives "" for "not this one".
int getSpellingSuggestion(std::string_view name, std::size_t count, const std::function<std::string_view(std::size_t)>& candidateName);

// ---- symbols ----
std::string symbolName(const Symbol* s);     ///< the text for messages (symbolName: private names without their class's mark)
bool isPrivateIdentifierSymbol(const Symbol* s);
bool isKnownSymbolName(Atom name);
std::uint32_t getExcludedSymbolFlags(std::uint32_t flags);
void addDeclarationToSymbol(Symbol* s, Node* declaration, std::uint32_t flags);  ///< only for symbols one is making
void setValueDeclaration(Symbol* s, Node* n);

}  // namespace tsc
}  // namespace internal
}  // namespace script
