// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The parser: TypeScript's parser.ts, under the same names. Only parser.cpp, parser_statements.cpp and jsdoc.cpp use this
// header; everybody else calls "parseSourceFile".
//
// Where TypeScript gives a node the position of the blanks before it, a node here starts at its first token. A node that
// took no token (a missing one) is empty and stands where the last token ended, as in TypeScript.
#pragma once

#include "script/internal/tsc/program.hpp"
#include "script/internal/tsc/scanner.hpp"

namespace script {
namespace internal {
namespace tsc {

enum class ParsingContext : std::uint8_t
{
    SourceElements, BlockStatements, SwitchClauses, SwitchClauseStatements, TypeMembers, ClassMembers, EnumMembers,
    HeritageClauseElement, VariableDeclarations, ObjectBindingElements, ArrayBindingElements, ArgumentExpressions,
    ObjectLiteralMembers, JsxAttributes, JsxChildren, ArrayLiteralMembers, Parameters, JSDocParameters, RestProperties,
    TypeParameters, TypeArguments, TupleElementTypes, HeritageClauses, ImportOrExportSpecifiers, ImportAttributes, Count,
};

namespace SignatureContext {
enum : unsigned { None = 0, Yield = 1, Await = 2, Type = 4, IgnoreMissingOpenBrace = 16 };
}

/// The node of kind SourceFile, which knows its file. The parser makes no other node of this kind.
struct SourceFileNode : Node
{
    SourceFile* file = nullptr;
};

class Parser
{
public:
    Parser(SourceFile& file, const CompilerOptions& options);
    ~Parser();
    using RunParts = std::function<void(std::vector<std::function<void()>>&)>;
    void parseSourceFile(const RunParts* parts = nullptr);

private:
    using Msg = const Message*;
    using ParseNode = Node* (Parser::*)();
    using ParseBool = bool (Parser::*)();

    /// The JSDoc comments before a token.
    struct JSDocInfo
    {
        std::uint32_t start = 0, end = 0;  ///< the last one
        std::uint32_t fullStart = 0;       ///< where the blanks and comments before the token start
        bool has = false, deprecated = false;
    };
    /// What a look ahead puts back.
    struct Mark
    {
        Scanner::State scanner;
        Kind token;
        std::uint32_t contextFlags;
        std::size_t nodes;
        std::size_t diagnostics, references, jsDocs, jsDocDiagnostics;
        Node* commonJsIndicator;
        bool hasParseError, hasAwaitIdentifier;
    };

    // ---- tokens and look ahead ----
    Mark mark() const;
    void rewind(const Mark& m);
    template <class F>
    auto lookAhead(F&& f)
    {
        const Mark m = mark();
        const auto r = f();
        rewind(m);
        return r;
    }
    bool lookAhead(ParseBool f) { return lookAhead([&] { return (this->*f)(); }); }
    template <class F>
    auto tryParse(F&& f)
    {
        const Mark m = mark();
        auto r = f();
        if (!r)
            rewind(m);
        return r;
    }
    Kind token() const noexcept { return token_; }
    Kind nextTokenWithoutCheck() { return token_ = scanner_.scan(); }
    Kind nextToken();
    std::uint32_t nodePos() const noexcept { return scanner_.tokenStart(); }
    bool hasPrecedingLineBreak() const noexcept { return scanner_.hasPrecedingLineBreak(); }
    JSDocInfo jsDocInfo() const noexcept;
    Kind reScanGreaterToken() { return token_ = scanner_.reScanGreaterToken(); }
    Kind reScanLessThanToken() { return token_ = scanner_.reScanLessThanToken(); }
    Kind scanJsxText() { return token_ = scanner_.scanJsxToken(); }
    bool isJavaScript() const noexcept { return (contextFlags_ & NodeFlags::JavaScriptFile) != 0; }

    // ---- context ----
    template <class F>
    auto inContext(std::uint32_t set, std::uint32_t clear, F&& f)
    {
        const std::uint32_t saved = contextFlags_;
        contextFlags_ = (contextFlags_ & ~clear) | set;
        const auto r = f();
        contextFlags_ = saved;
        return r;
    }
    template <class F>
    auto allowInAnd(F&& f) { return inContext(0, NodeFlags::DisallowInContext, f); }
    Node* allowInAnd(ParseNode f) { return allowInAnd([&] { return (this->*f)(); }); }
    template <class F>
    auto allowConditionalTypesAnd(F&& f) { return inContext(0, NodeFlags::DisallowConditionalTypesContext, f); }
    template <class F>
    auto disallowConditionalTypesAnd(F&& f) { return inContext(NodeFlags::DisallowConditionalTypesContext, 0, f); }
    void setContext(std::uint32_t flag, bool on) noexcept { contextFlags_ = on ? contextFlags_ | flag : contextFlags_ & ~flag; }
    bool isInContext(std::uint32_t flag) const noexcept { return (contextFlags_ & flag) != 0; }

    // ---- errors ----
    static void onScanError(void* parser, const Message& message, std::uint32_t pos, std::uint32_t length, std::string_view argument);
    Diagnostic* parseErrorAt(std::uint32_t start, std::uint32_t end, const Message& message, std::string_view argument = {});
    Diagnostic* parseErrorAtCurrentToken(const Message& message, std::string_view argument = {});
    Diagnostic* parseErrorAtNode(const Node* n, const Message& message, std::string_view argument = {}) { return parseErrorAt(n->pos, n->end, message, argument); }
    void addMatchingBracketInfo(Diagnostic* d, Kind open, Kind close, std::uint32_t openPosition);
    void parseErrorForMissingSemicolonAfter(const Node* node);
    void parseErrorForInvalidName(const Message& nameDiagnostic, const Message& blankDiagnostic, Kind tokenIfBlankName);
    void parseSemicolonAfterPropertyName(const Node* name, const Node* type, const Node* initializer);

    // ---- nodes ----
    Node* make(Kind kind);
    Node* finishNode(Node* n, std::uint32_t pos) { return finishNodeAt(n, pos, scanner_.tokenFullStart()); }
    Node* finishNodeAt(Node* n, std::uint32_t pos, std::uint32_t end);
    Node* finishNode(Node* n, std::uint32_t pos, const JSDocInfo& jsDoc) { return withJSDoc(finishNode(n, pos), jsDoc); }
    static void adopt(Node* parent, Node* child) noexcept;
    static void adoptAll(Node* parent) noexcept;
    NodeExt& ext(Node* n);
    void setModifiers(Node* n, NodeList modifiers) noexcept;
    NodeList makeList(std::size_t base, std::uint32_t pos, std::uint32_t end, bool hasTrailingComma = false);
    NodeList createMissingList();
    Atom atom(std::string_view text);
    Node* createIdentifier(bool isIdentifier, Msg message = nullptr, Msg privateIdentifierMessage = nullptr);
    Node* createMissingNode(Kind kind, bool reportAtCurrentPosition, Msg message = nullptr, std::string_view argument = {});
    Node* makeIdentifier(std::string_view text, std::uint32_t pos, std::uint32_t end);

    // ---- expecting tokens ----
    bool parseExpected(Kind kind, Msg message = nullptr, bool shouldAdvance = true);
    void parseExpectedMatchingBrackets(Kind open, Kind close, bool openParsed, std::uint32_t openPosition);
    bool parseOptional(Kind kind);
    Node* parseOptionalToken(Kind kind);
    Node* parseExpectedToken(Kind kind, Msg message = nullptr, std::string_view argument = {});
    Node* parseTokenNode();
    bool canParseSemicolon() const noexcept;
    bool tryParseSemicolon();
    void parseSemicolon();

    // ---- lists ----
    bool isListElement(ParsingContext kind, bool inErrorRecovery);
    bool isListTerminator(ParsingContext kind);
    bool isInSomeParsingContext();
    bool abortParsingListOrMoveToNextToken(ParsingContext kind);
    void parsingContextErrors(ParsingContext kind);
    template <class F>
    NodeList parseList(ParsingContext kind, F&& parseElement);
    /// Not present when an element was null.
    template <class F>
    NodeList parseDelimitedList(ParsingContext kind, F&& parseElement, bool considerSemicolonAsDelimiter = false);
    template <class F>
    NodeList parseBracketedList(ParsingContext kind, F&& parseElement, Kind open, Kind close);

    // ---- names and literals ----
    bool isIdentifier() const noexcept;
    bool isBindingIdentifier() const noexcept { return token_ == Kind::Identifier || token_ > Kind::LastReservedWord; }
    static bool tokenIsIdentifierOrKeyword(Kind k) noexcept { return k >= Kind::Identifier; }
    bool isLiteralPropertyName() const noexcept;
    bool isBindingIdentifierOrPrivateIdentifierOrPattern() const noexcept;
    bool isImportAttributeName() const noexcept { return tokenIsIdentifierOrKeyword(token_) || token_ == Kind::StringLiteral; }
    Node* parseIdentifier(Msg message = nullptr, Msg privateIdentifierMessage = nullptr) { return createIdentifier(isIdentifier(), message, privateIdentifierMessage); }
    Node* parseIdentifierName(Msg message = nullptr) { return createIdentifier(tokenIsIdentifierOrKeyword(token_), message); }
    /// Runs "f", where an "await" is a mere name and is no reason to read the statement again.
    template <class F>
    Node* withAwaitAsName(F&& f)
    {
        const bool saved = statementHasAwaitIdentifier_;
        Node* n = f();
        statementHasAwaitIdentifier_ = saved;
        return n;
    }
    Node* parseBindingIdentifier(Msg privateIdentifierMessage = nullptr)
    {
        return withAwaitAsName([&] { return createIdentifier(isBindingIdentifier(), nullptr, privateIdentifierMessage); });
    }
    Node* parseIdentifierNameErrorOnUnicodeEscapeSequence();
    Node* parsePrivateIdentifier();
    Node* parsePropertyName();
    Node* parseComputedPropertyName();
    Node* parseLiteralNode();
    Node* parseTemplateExpression(bool isTaggedTemplate);
    Node* parseTemplateSpan(bool isTaggedTemplate, bool isType);
    Node* parseEntityName(bool allowReservedWords, Msg message = nullptr, bool allowPrivateIdentifiers = false);
    Node* parseRightSideOfDot(bool allowIdentifierNames, bool allowPrivateIdentifiers, bool allowUnicodeEscapeSequenceInIdentifierName);
    Node* parseIdentifierOrPattern(Msg privateIdentifierMessage = nullptr);
    Node* parseArrayBindingElement();
    Node* parseObjectBindingElement();

    // ---- modifiers ----
    NodeList parseModifiers(bool allowDecorators, bool permitConstAsModifier = false, bool stopOnStartOfClassStaticBlock = false);
    Node* tryParseModifier(bool hasSeenStaticModifier, bool permitConstAsModifier, bool stopOnStartOfClassStaticBlock);
    Node* tryParseDecorator();
    Node* parseDecoratorExpression();
    NodeList parseOneModifier(Kind kind);
    bool parseContextualModifier(Kind kind);
    bool parseAnyContextualModifier();
    bool nextTokenCanFollowModifier();
    bool nextTokenIsOnSameLineAndCanFollowModifier();
    bool nextTokenCanFollowDefaultKeyword();
    bool nextTokenCanFollowExportModifier();
    bool canFollowExportModifier();
    bool canFollowModifier() const noexcept;

    // ---- types ----
    bool isStartOfType(bool inStartOfParameter = false);
    bool isStartOfParenthesizedOrFunctionType();
    bool isStartOfParameter(bool isJSDocParameter);
    bool isStartOfFunctionTypeOrConstructorType();
    bool isUnambiguouslyStartOfFunctionType();
    bool skipParameterStart();
    bool isStartOfMappedType();
    bool isStartOfTypeOfImportType();
    bool isTupleElementName();
    bool isNextTokenColonOrQuestionColon();
    bool isTypeMemberStart();
    bool isIndexSignature();
    bool isUnambiguouslyIndexSignature();
    Node* parseType();
    Node* parseTypeAnnotation() { return parseOptional(Kind::ColonToken) ? parseType() : nullptr; }
    Node* parseTypeOrTypePredicate();
    Node* parseReturnType(Kind returnToken, bool isType);
    Node* parseUnionOrIntersectionType(Kind kind);
    Node* parseFunctionOrConstructorTypeToError(bool isInUnionType);
    Node* parseTypeOperatorOrHigher();
    Node* parseInferType();
    Node* parsePostfixTypeOrHigher();
    Node* parseNonArrayType();
    Node* parseKeywordAndNoDot();
    Node* parseFunctionOrConstructorType();
    Node* parseTypeReference();
    Node* parseTypeQuery();
    Node* parseImportType();
    Node* parseMappedType();
    Node* parseTupleType();
    Node* parseTupleElementNameOrTupleElementType();
    Node* parseTupleElementType();
    Node* parseParenthesizedType();
    Node* parseLiteralTypeNode(bool negative);
    Node* parseTemplateType();
    Node* parseAssertsTypePredicate();
    Node* parseTypeMember();
    Node* parseTypeParameter();
    Node* parseTypeLiteral();
    NodeList parseObjectTypeMembers();
    NodeList parseTypeParameters();
    NodeList parseTypeArguments();
    NodeList tryParseTypeArguments() { return token_ == Kind::LessThanToken ? parseTypeArguments() : NodeList(); }
    NodeList parseTypeArgumentsOfTypeReference();
    NodeList parseParameters(unsigned flags);
    NodeList parseParametersWorker(unsigned flags, bool allowAmbiguity);
    Node* parseParameterWorker(bool inOuterAwaitContext, bool allowAmbiguity);
    Node* parseNameOfParameter(NodeList modifiers);
    void parseTypeMemberSemicolon();
    Node* parsePropertyOrMethodSignature(std::uint32_t pos, const JSDocInfo& jsDoc, NodeList modifiers);
    Node* parseIndexSignatureDeclaration(std::uint32_t pos, const JSDocInfo& jsDoc, NodeList modifiers);
    Node* parseAccessorDeclaration(std::uint32_t pos, const JSDocInfo& jsDoc, NodeList modifiers, Kind kind, unsigned flags);

    // ---- expressions ----
    bool isStartOfLeftHandSideExpression();
    bool isStartOfExpression();
    bool isStartOfExpressionStatement();
    bool isBinaryOperator() const noexcept;
    bool isYieldExpression();
    bool isAwaitExpression();
    bool isUpdateExpression() const noexcept;
    Node* parseExpression();
    Node* parseInitializer() { return parseOptional(Kind::EqualsToken) ? parseAssignmentExpressionOrHigher(true) : nullptr; }
    Node* parseAssignmentExpressionOrHigher(bool allowReturnTypeInArrowFunction);
    Node* parseAssignment() { return parseAssignmentExpressionOrHigher(true); }
    Node* parseYieldExpression();
    Node* tryParseParenthesizedArrowFunctionExpression(bool allowReturnTypeInArrowFunction);
    Tri isParenthesizedArrowFunctionExpression();
    Node* parseParenthesizedArrowFunctionExpression(bool allowAmbiguity, bool allowReturnTypeInArrowFunction);
    Node* tryParseAsyncSimpleArrowFunctionExpression(bool allowReturnTypeInArrowFunction);
    Node* parseSimpleArrowFunctionExpression(std::uint32_t pos, Node* identifier, bool allowReturnTypeInArrowFunction, const JSDocInfo& jsDoc, NodeList modifiers);
    Node* parseArrowFunctionExpressionBody(bool isAsync, bool allowReturnTypeInArrowFunction);
    Node* parseConditionalExpressionRest(Node* leftOperand, std::uint32_t pos, bool allowReturnTypeInArrowFunction);
    Node* parseBinaryExpressionOrHigher(int precedence);
    Node* parseBinaryExpressionRest(int precedence, Node* leftOperand, std::uint32_t pos);
    void checkLeftSideOfExponentiation(const Node* n);
    Node* makeBinaryExpression(Node* left, Node* operatorToken, Node* right, std::uint32_t pos);
    Node* parseUnaryExpressionOrHigher();
    Node* parseSimpleUnaryExpression();
    Node* parseUpdateExpression();
    Node* parseLeftHandSideExpressionOrHigher();
    Node* parseSuperExpression();
    Node* parseMemberExpressionRest(std::uint32_t pos, Node* expression, bool allowOptionalChain);
    Node* parseCallExpressionRest(std::uint32_t pos, Node* expression);
    Node* parsePropertyAccessExpressionRest(std::uint32_t pos, Node* expression, Node* questionDotToken);
    Node* parseElementAccessExpressionRest(std::uint32_t pos, Node* expression, Node* questionDotToken);
    Node* parseTaggedTemplateRest(std::uint32_t pos, Node* tag, Node* questionDotToken, NodeList typeArguments);
    bool isTemplateStartOfTaggedTemplate() const noexcept { return token_ == Kind::NoSubstitutionTemplateLiteral || token_ == Kind::TemplateHead; }
    bool isStartOfOptionalPropertyOrElementAccessChain();
    static bool tryReparseOptionalChain(Node* node);
    NodeList parseTypeArgumentsInExpression();
    bool canFollowTypeArgumentsInExpression();
    NodeList parseArgumentList();
    Node* parseArgumentOrArrayLiteralElement();
    Node* parsePrimaryExpression();
    Node* parseParenthesizedExpression();
    Node* parseArrayLiteralExpression();
    Node* parseObjectLiteralExpression();
    Node* parseObjectLiteralElement();
    Node* parseFunctionExpression();
    Node* parseNewExpressionOrNewDotTarget();
    Node* parseDecoratedExpression();

    // ---- JSX ----
    Node* parseJsxElementOrSelfClosingElementOrFragment(bool inExpressionContext, std::int64_t topInvalidNodePosition = -1, const Node* openingTag = nullptr, bool mustBeUnary = false);
    Node* parseJsxOpeningOrSelfClosingElementOrOpeningFragment(bool inExpressionContext);
    Node* parseJsxChild(const Node* openingTag, Kind token);
    NodeList parseJsxChildren(const Node* openingTag);
    Node* parseJsxElementName();
    Node* parseJsxTagName();
    Node* parseJsxName(bool& isThis);
    Node* parseJsxExpression(bool inExpressionContext);
    Node* parseJsxAttribute();
    Node* parseJsxAttributeValue();
    Node* parseJsxClosingElement(const Node* open, bool inExpressionContext);
    Node* parseJsxClosingFragment(bool inExpressionContext);

    // ---- statements (parser_statements.cpp) ----
    bool isStartOfStatement();
    bool isStartOfDeclaration();
    bool isDeclaration();
    bool isLetDeclaration();
    bool isUsingDeclaration();
    bool isAwaitUsingDeclaration();
    bool nextTokenIsBindingIdentifierOrStartOfDestructuringOnSameLine(bool disallowOf);
    Node* parseStatement();
    Node* parseBlock(bool ignoreMissingOpenBrace, Msg message = nullptr);
    Node* parseFunctionBlock(unsigned flags, Msg message = nullptr);
    Node* parseFunctionBlockOrSemicolon(unsigned flags, Msg message = nullptr);
    Node* parseIfStatement();
    Node* parseDoStatement();
    Node* parseWhileOrWithStatement(Kind keyword, Kind kind);
    Node* parseParenthesizedCondition();
    Node* parseForOrForInOrForOfStatement();
    Node* parseBreakOrContinueStatement(Kind kind);
    Node* parseReturnStatement();
    Node* parseSwitchStatement();
    Node* parseCaseOrDefaultClause();
    Node* parseThrowStatement();
    Node* parseTryStatement();
    Node* parseCatchClause();
    Node* parseExpressionOrLabeledStatement();
    Node* parseDeclaration();
    Node* parseDeclarationWorker(std::uint32_t pos, const JSDocInfo& jsDoc, NodeList modifiers);
    Node* parseVariableDeclaration(bool allowExclamation);
    Node* parseVariableDeclarationList(bool inForStatementInitializer);
    Node* parseVariableStatement(std::uint32_t pos, const JSDocInfo& jsDoc, NodeList modifiers);
    Node* parseFunctionDeclaration(std::uint32_t pos, const JSDocInfo& jsDoc, NodeList modifiers);
    Node* parseClassDeclarationOrExpression(std::uint32_t pos, const JSDocInfo& jsDoc, NodeList modifiers, Kind kind);
    bool isClassMemberStart();
    Node* parseClassElement();
    Node* tryParseConstructorDeclaration(std::uint32_t pos, const JSDocInfo& jsDoc, NodeList modifiers);
    Node* parsePropertyOrMethodDeclaration(std::uint32_t pos, const JSDocInfo& jsDoc, NodeList modifiers);
    Node* parsePropertyDeclaration(std::uint32_t pos, const JSDocInfo& jsDoc, NodeList modifiers, Node* name, Node* questionToken);
    Node* parseMethodDeclaration(std::uint32_t pos, const JSDocInfo& jsDoc, NodeList modifiers, Node* asterisk, Node* name, Node* questionToken, Node* exclamationToken, Msg message);
    bool isHeritageClause() const noexcept { return token_ == Kind::ExtendsKeyword || token_ == Kind::ImplementsKeyword; }
    bool isValidHeritageClauseObjectLiteral();
    bool isHeritageClauseExtendsOrImplementsKeyword();
    Node* parseHeritageClauses();
    Node* parseExpressionWithTypeArguments();
    Node* parseInterfaceDeclaration(std::uint32_t pos, const JSDocInfo& jsDoc, NodeList modifiers);
    Node* parseTypeAliasDeclaration(std::uint32_t pos, const JSDocInfo& jsDoc, NodeList modifiers);
    Node* parseEnumDeclaration(std::uint32_t pos, const JSDocInfo& jsDoc, NodeList modifiers);
    Node* parseModuleDeclaration(std::uint32_t pos, const JSDocInfo& jsDoc, NodeList modifiers);
    Node* parseModuleOrNamespaceDeclaration(std::uint32_t pos, const JSDocInfo& jsDoc, NodeList modifiers, std::uint32_t flags);
    Node* parseAmbientExternalModuleDeclaration(std::uint32_t pos, const JSDocInfo& jsDoc, NodeList modifiers);
    Node* parseModuleBlock();
    Node* parseImportDeclarationOrImportEqualsDeclaration(std::uint32_t pos, const JSDocInfo& jsDoc, NodeList modifiers);
    Node* parseImportClause(Node* identifier, std::uint32_t pos, Kind phase);
    Node* parseModuleReference();
    Node* parseModuleSpecifier();
    Node* parseNamedImportsOrExports(Kind kind);
    Node* parseImportOrExportSpecifier(Kind kind);
    Node* parseModuleExportName(bool& keywordError, std::uint32_t& start, std::uint32_t& end);
    Node* tryParseImportAttributes();
    Node* parseImportAttributes(Kind keyword, bool skipKeyword);
    Node* parseExportDeclaration(std::uint32_t pos, const JSDocInfo& jsDoc, NodeList modifiers);
    Node* parseExportAssignment(std::uint32_t pos, const JSDocInfo& jsDoc, NodeList modifiers);
    Node* parseNamespaceExportDeclaration(std::uint32_t pos, const JSDocInfo& jsDoc, NodeList modifiers);

    // ---- the file (parser_statements.cpp) ----
    NodeList parseTopLevelStatements();
    NodeList parseInParts(const RunParts& run);
    void moveTo(std::uint32_t pos);
    void parseJsonText(Node* sourceFile);
    void checkJsonValue(const Node* n);
    void reparseTopLevelAwait(Node* sourceFile);
    void processCommentPragmas();
    void extractPragma(std::uint32_t pos, std::uint32_t end, bool multiLine);
    void extractReference(std::uint32_t pos, std::uint32_t end);
    void setExternalModuleIndicator();
    void collectExternalModuleReferences();
    void collectModuleReferences(Node* node, bool inAmbientModule);

    // ---- JavaScript files (jsdoc.cpp) ----
    Node* withJSDoc(Node* n, const JSDocInfo& jsDoc);
    void parseJSDocOf(Node* n, const JSDocInfo& jsDoc);
    void reparseUnhosted(const Node* tag, const Node* host, const Node* doc);
    void reparseHosted(const Node* tag, Node* n, const Node* doc);
    NodeList templateParametersOf(const Node* doc, bool isTypedefOrCallback);
    Node* cloneNode(const Node* n);
    NodeList cloneList(NodeList list);
    void collectJSSyntacticDiagnostics(Node* n);
    void collectJSDiagnosticsInType(Node* n);
    void pushListElement(Node* element, ParsingContext kind, std::size_t firstMade = 0);
    static bool isCommonJsIndicator(const Node* n) noexcept;
    class JSDocParser;
    friend class JSDocParser;

    SourceFile& file_;
    const CompilerOptions& options_;
    Arena& arena_;
    std::string_view text_;
    Scanner scanner_;
    Kind token_ = Kind::Unknown;
    std::uint32_t contextFlags_ = 0;
    std::uint32_t parsingContext_ = 0;  ///< a bit for each list being parsed
    ParsingContext listKind_ = ParsingContext::SourceElements;  ///< of the innermost list being parsed
    Node* commonJsIndicator_ = nullptr;  ///< the first "require()" or assignment to "exports" of a JavaScript file
    bool hasParseError_ = false;        ///< an error since the last node was finished
    bool statementHasAwaitIdentifier_ = false;
    std::uint32_t fragmentFullStart_ = 0;  ///< of the innermost JSX fragment whose children are being parsed
    PoolVector<Node*> stack_;          ///< the elements of the lists being parsed
    PoolVector<std::uint32_t> jsDocMissingNames_;  ///< the places of the types without a name in the comments of a node
    bool inJSDoc_ = false;  ///< while a comment is read: a list ends at a token that it cannot have
    PoolVector<Node*> references_;     ///< import(), require(), import types, import.meta and JSX, as they were parsed
    PoolVector<Node*> jsDocStatements_;  ///< made from the comments before the statement being parsed (@typedef, @import)
    PoolVector<std::uint32_t> notParenthesizedArrow_;
    PoolVector<std::uint32_t> topLevelStarts_;  ///< of each top level statement: where the blanks before it start
    std::vector<std::size_t> awaitStatements_;   ///< the top level statements with an "await" that is a name

    struct CachedAtom
    {
        std::uint64_t hash = 0;
        Atom atom = nullptr;
    };
    std::vector<CachedAtom> atoms_;
    static thread_local std::vector<CachedAtom> spareAtoms_;
    std::size_t atomCount_ = 0;
};

template <class F>
NodeList Parser::parseList(ParsingContext kind, F&& parseElement)
{
    const std::uint32_t saved = parsingContext_;
    const ParsingContext savedKind = listKind_;
    parsingContext_ |= 1u << unsigned(kind);
    listKind_ = kind;
    const std::size_t base = stack_.size();
    const std::uint32_t pos = scanner_.tokenFullStart();
    const std::size_t firstMade = jsDocStatements_.size();
    while (!isListTerminator(kind)) {
        if (isListElement(kind, false)) {
            pushListElement(parseElement(), kind, firstMade);
            continue;
        }
        if (abortParsingListOrMoveToNextToken(kind))
            break;
    }
    parsingContext_ = saved;
    listKind_ = savedKind;
    return makeList(base, pos, scanner_.tokenFullStart());
}

template <class F>
NodeList Parser::parseDelimitedList(ParsingContext kind, F&& parseElement, bool considerSemicolonAsDelimiter)
{
    const std::uint32_t saved = parsingContext_;
    const ParsingContext savedKind = listKind_;
    parsingContext_ |= 1u << unsigned(kind);
    listKind_ = kind;
    const std::size_t base = stack_.size();
    const std::uint32_t pos = scanner_.tokenFullStart();
    bool trailingComma = false;
    for (;;) {
        if (isListElement(kind, false)) {
            const std::uint32_t start = scanner_.tokenFullStart();
            Node* element = parseElement();
            if (!element) {
                parsingContext_ = saved;
                listKind_ = savedKind;
                stack_.resize(base);
                return NodeList();
            }
            stack_.push_back(element);
            trailingComma = parseOptional(Kind::CommaToken);
            if (trailingComma)
                continue;  // the comma was there: go on with the next element
            if (isListTerminator(kind))
                break;
            // Neither a comma nor the end: ask for a comma, which gives a good message.
            parseExpected(Kind::CommaToken, kind == ParsingContext::EnumMembers
                                                ? &Diagnostics::An_enum_member_name_must_be_followed_by_a_or : nullptr);
            // A semicolon where the caller takes it for a comma is skipped.
            if (considerSemicolonAsDelimiter && token_ == Kind::SemicolonToken && !hasPrecedingLineBreak())
                nextToken();
            // Nothing was read at all: skip a token, or this never ends.
            if (start == scanner_.tokenFullStart())
                nextToken();
            continue;
        }
        if (isListTerminator(kind) || abortParsingListOrMoveToNextToken(kind))
            break;
    }
    parsingContext_ = saved;
    listKind_ = savedKind;
    return makeList(base, pos, scanner_.tokenFullStart(), trailingComma);
}

template <class F>
NodeList Parser::parseBracketedList(ParsingContext kind, F&& parseElement, Kind open, Kind close)
{
    if (!parseExpected(open))
        return createMissingList();
    const NodeList result = parseDelimitedList(kind, parseElement);
    parseExpected(close);
    return result;
}

}  // namespace tsc
}  // namespace internal
}  // namespace script
