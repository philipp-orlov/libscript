// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The parser, second part: statements, declarations, classes, modules, and the file as a whole (see parser.hpp).
#include <algorithm>
#include <cctype>

#include "script/internal/tsc/parser.hpp"
#include "script/internal/tsc/utilities.hpp"

namespace script {
namespace internal {
namespace tsc {

// ------------------------------------------------------------------ what starts what ---

bool Parser::isStartOfStatement()
{
    switch (token_) {
        // Some of these ("catch", "finally") start no statement, but a user may write them where one is expected.
        case Kind::AtToken: case Kind::SemicolonToken: case Kind::OpenBraceToken: case Kind::VarKeyword: case Kind::LetKeyword:
        case Kind::UsingKeyword: case Kind::FunctionKeyword: case Kind::ClassKeyword: case Kind::EnumKeyword: case Kind::IfKeyword:
        case Kind::DoKeyword: case Kind::WhileKeyword: case Kind::ForKeyword: case Kind::ContinueKeyword: case Kind::BreakKeyword:
        case Kind::ReturnKeyword: case Kind::WithKeyword: case Kind::SwitchKeyword: case Kind::ThrowKeyword: case Kind::TryKeyword:
        case Kind::DebuggerKeyword: case Kind::CatchKeyword: case Kind::FinallyKeyword:
            return true;
        case Kind::ImportKeyword:
            return isStartOfDeclaration() || lookAhead([&] {
                nextToken();
                return token_ == Kind::OpenParenToken || token_ == Kind::LessThanToken || token_ == Kind::DotToken;
            });
        case Kind::ConstKeyword: case Kind::ExportKeyword: return isStartOfDeclaration();
        case Kind::AsyncKeyword: case Kind::DeclareKeyword: case Kind::InterfaceKeyword: case Kind::ModuleKeyword:
        case Kind::NamespaceKeyword: case Kind::TypeKeyword: case Kind::GlobalKeyword: case Kind::DeferKeyword:
            return true;  // a declaration, or an expression that starts with a name
        case Kind::AccessorKeyword: case Kind::PublicKeyword: case Kind::PrivateKeyword: case Kind::ProtectedKeyword:
        case Kind::StaticKeyword: case Kind::ReadonlyKeyword:
            // With a name after them on the line they belong to a member, not to a statement.
            return isStartOfDeclaration() || !lookAhead([&] {
                nextToken();
                return tokenIsIdentifierOrKeyword(token_) && !hasPrecedingLineBreak();
            });
        default: return isStartOfExpression();
    }
}

bool Parser::isStartOfDeclaration()
{
    return lookAhead(&Parser::isDeclaration);
}

bool Parser::isDeclaration()
{
    for (;;) {
        switch (token_) {
            case Kind::VarKeyword: case Kind::LetKeyword: case Kind::ConstKeyword: case Kind::FunctionKeyword: case Kind::ClassKeyword:
            case Kind::EnumKeyword:
                return true;
            case Kind::UsingKeyword: return isUsingDeclaration();
            case Kind::AwaitKeyword: return isAwaitUsingDeclaration();
            // These are names too, so a line break after them ends the statement: "type" and "foo" on two lines are two
            // expressions, "type foo" is a declaration.
            case Kind::InterfaceKeyword: case Kind::TypeKeyword: case Kind::DeferKeyword:
                nextToken();
                return isIdentifier() && !hasPrecedingLineBreak();
            case Kind::ModuleKeyword: case Kind::NamespaceKeyword:
                nextToken();
                return (isIdentifier() || token_ == Kind::StringLiteral) && !hasPrecedingLineBreak();
            case Kind::AbstractKeyword: case Kind::AccessorKeyword: case Kind::AsyncKeyword: case Kind::DeclareKeyword:
            case Kind::PrivateKeyword: case Kind::ProtectedKeyword: case Kind::PublicKeyword: case Kind::ReadonlyKeyword: {
                const Kind previous = token_;
                nextToken();
                if (hasPrecedingLineBreak())
                    return false;
                if (previous == Kind::DeclareKeyword && token_ == Kind::TypeKeyword)
                    return true;  // "declare type" can only be an alias
                continue;
            }
            case Kind::GlobalKeyword:
                nextToken();
                return token_ == Kind::OpenBraceToken || token_ == Kind::Identifier || token_ == Kind::ExportKeyword;
            case Kind::ImportKeyword:
                nextToken();
                return token_ == Kind::StringLiteral || token_ == Kind::AsteriskToken || token_ == Kind::OpenBraceToken ||
                       tokenIsIdentifierOrKeyword(token_);
            case Kind::ExportKeyword: {
                const Kind current = nextToken();
                if (current == Kind::TypeKeyword) {
                    if (lookAhead([&] { return nextToken() == Kind::AsteriskToken || token_ == Kind::OpenBraceToken; }))
                        return true;
                    continue;
                }
                if (current == Kind::EqualsToken || current == Kind::AsteriskToken || current == Kind::OpenBraceToken ||
                    current == Kind::DefaultKeyword || current == Kind::AsKeyword || current == Kind::AtToken)
                    return true;
                continue;
            }
            case Kind::StaticKeyword: nextToken(); continue;
            default: return false;
        }
    }
}

bool Parser::isLetDeclaration()
{
    // "let" starts a declaration when a name, "{" or "[" follows, on any line.
    return lookAhead([&] {
        nextToken();
        return isBindingIdentifier() || token_ == Kind::OpenBraceToken || token_ == Kind::OpenBracketToken;
    });
}

bool Parser::nextTokenIsBindingIdentifierOrStartOfDestructuringOnSameLine(bool disallowOf)
{
    nextToken();
    // "for (using of of xs)" declares "of" only when something follows that a declaration has.
    if (disallowOf && token_ == Kind::OfKeyword)
        return lookAhead([&] {
            nextToken();
            return token_ == Kind::EqualsToken || token_ == Kind::SemicolonToken || token_ == Kind::ColonToken;
        });
    return (isBindingIdentifier() || token_ == Kind::OpenBraceToken) && !hasPrecedingLineBreak();
}

bool Parser::isUsingDeclaration()
{
    // "{" too, so that the checker can say that patterns are not allowed; not "[", which may be an element access.
    return lookAhead([&] { return nextTokenIsBindingIdentifierOrStartOfDestructuringOnSameLine(false); });
}

bool Parser::isAwaitUsingDeclaration()
{
    return lookAhead([&] {
        return nextToken() == Kind::UsingKeyword && nextTokenIsBindingIdentifierOrStartOfDestructuringOnSameLine(false);
    });
}

// ------------------------------------------------------------------ statements ---

Node* Parser::parseStatement()
{
    switch (token_) {
        case Kind::SemicolonToken: {
            const std::uint32_t pos = nodePos();
            const JSDocInfo jsDoc = jsDocInfo();
            nextToken();
            return finishNode(make(Kind::EmptyStatement), pos, jsDoc);
        }
        case Kind::OpenBraceToken: return parseBlock(false);
        case Kind::VarKeyword: return parseVariableStatement(nodePos(), jsDocInfo(), NodeList());
        case Kind::LetKeyword:
            if (isLetDeclaration())
                return parseVariableStatement(nodePos(), jsDocInfo(), NodeList());
            break;
        case Kind::AwaitKeyword:
            if (isAwaitUsingDeclaration())
                return parseVariableStatement(nodePos(), jsDocInfo(), NodeList());
            break;
        case Kind::UsingKeyword:
            if (isUsingDeclaration())
                return parseVariableStatement(nodePos(), jsDocInfo(), NodeList());
            break;
        case Kind::FunctionKeyword: return parseFunctionDeclaration(nodePos(), jsDocInfo(), NodeList());
        case Kind::ClassKeyword: return parseClassDeclarationOrExpression(nodePos(), jsDocInfo(), NodeList(), Kind::ClassDeclaration);
        case Kind::IfKeyword: return parseIfStatement();
        case Kind::DoKeyword: return parseDoStatement();
        case Kind::WhileKeyword: return parseWhileOrWithStatement(Kind::WhileKeyword, Kind::WhileStatement);
        case Kind::ForKeyword: return parseForOrForInOrForOfStatement();
        case Kind::ContinueKeyword: return parseBreakOrContinueStatement(Kind::ContinueStatement);
        case Kind::BreakKeyword: return parseBreakOrContinueStatement(Kind::BreakStatement);
        case Kind::ReturnKeyword: return parseReturnStatement();
        case Kind::WithKeyword: return parseWhileOrWithStatement(Kind::WithKeyword, Kind::WithStatement);
        case Kind::SwitchKeyword: return parseSwitchStatement();
        case Kind::ThrowKeyword: return parseThrowStatement();
        case Kind::TryKeyword: case Kind::CatchKeyword: case Kind::FinallyKeyword: return parseTryStatement();
        case Kind::DebuggerKeyword: {
            const std::uint32_t pos = nodePos();
            const JSDocInfo jsDoc = jsDocInfo();
            nextToken();
            parseSemicolon();
            return finishNode(make(Kind::DebuggerStatement), pos, jsDoc);
        }
        case Kind::AtToken: return parseDeclaration();
        case Kind::AsyncKeyword: case Kind::InterfaceKeyword: case Kind::TypeKeyword: case Kind::ModuleKeyword:
        case Kind::NamespaceKeyword: case Kind::DeclareKeyword: case Kind::ConstKeyword: case Kind::EnumKeyword:
        case Kind::ExportKeyword: case Kind::ImportKeyword: case Kind::PrivateKeyword: case Kind::ProtectedKeyword:
        case Kind::PublicKeyword: case Kind::AbstractKeyword: case Kind::AccessorKeyword: case Kind::StaticKeyword:
        case Kind::ReadonlyKeyword: case Kind::GlobalKeyword:
            if (isStartOfDeclaration())
                return parseDeclaration();
            break;
        default: break;
    }
    return parseExpressionOrLabeledStatement();
}

Node* Parser::parseBlock(bool ignoreMissingOpenBrace, Msg message)
{
    const std::uint32_t pos = nodePos();
    const JSDocInfo jsDoc = jsDocInfo();
    Node* n = make(Kind::Block);
    const bool openParsed = parseExpected(Kind::OpenBraceToken, message);
    if (!openParsed && !ignoreMissingOpenBrace) {
        n->list = createMissingList();
        return finishNode(n, pos, jsDoc);
    }
    if (hasPrecedingLineBreak())
        n->flags |= NodeFlags::MultiLine;
    n->list = parseList(ParsingContext::BlockStatements, [&] { return parseStatement(); });
    parseExpectedMatchingBrackets(Kind::OpenBraceToken, Kind::CloseBraceToken, openParsed, pos);
    finishNode(n, pos, jsDoc);
    if (token_ == Kind::EqualsToken) {
        parseErrorAtCurrentToken(Diagnostics::Declaration_or_statement_expected_This_follows_a_block_of_statements_so_if_you_intended_to_write_a_destructuring_assignment_you_might_need_to_wrap_the_whole_assignment_in_parentheses);
        nextToken();
    }
    return n;
}

Node* Parser::parseFunctionBlock(unsigned flags, Msg message)
{
    const std::uint32_t saved = contextFlags_;
    setContext(NodeFlags::YieldContext, (flags & SignatureContext::Yield) != 0);
    setContext(NodeFlags::AwaitContext, (flags & SignatureContext::Await) != 0);
    // The body of a function in a decorator's expression is not the decorator's.
    setContext(NodeFlags::DecoratorContext, false);
    Node* block = withAwaitAsName([&] { return parseBlock((flags & SignatureContext::IgnoreMissingOpenBrace) != 0, message); });
    contextFlags_ = saved;
    return block;
}

Node* Parser::parseFunctionBlockOrSemicolon(unsigned flags, Msg message)
{
    if (token_ != Kind::OpenBraceToken) {
        if (flags & SignatureContext::Type) {
            parseTypeMemberSemicolon();
            return nullptr;
        }
        if (canParseSemicolon()) {
            parseSemicolon();
            return nullptr;
        }
    }
    return parseFunctionBlock(flags, message);
}

/// "( expression )"
Node* Parser::parseParenthesizedCondition()
{
    const std::uint32_t open = scanner_.tokenStart();
    const bool openParsed = parseExpected(Kind::OpenParenToken);
    Node* expression = allowInAnd(&Parser::parseExpression);
    parseExpectedMatchingBrackets(Kind::OpenParenToken, Kind::CloseParenToken, openParsed, open);
    return expression;
}

Node* Parser::parseIfStatement()
{
    const std::uint32_t pos = nodePos();
    const JSDocInfo jsDoc = jsDocInfo();
    Node* n = make(Kind::IfStatement);
    parseExpected(Kind::IfKeyword);
    n->expression = parseParenthesizedCondition();
    n->body = parseStatement();
    if (parseOptional(Kind::ElseKeyword))
        n->initializer = parseStatement();
    return finishNode(n, pos, jsDoc);
}

Node* Parser::parseDoStatement()
{
    const std::uint32_t pos = nodePos();
    const JSDocInfo jsDoc = jsDocInfo();
    Node* n = make(Kind::DoStatement);
    parseExpected(Kind::DoKeyword);
    n->body = parseStatement();
    parseExpected(Kind::WhileKeyword);
    n->expression = parseParenthesizedCondition();
    // "do;while(0)x" is allowed: a semicolon is inserted whatever follows.
    parseOptional(Kind::SemicolonToken);
    return finishNode(n, pos, jsDoc);
}

Node* Parser::parseWhileOrWithStatement(Kind keyword, Kind kind)
{
    const std::uint32_t pos = nodePos();
    const JSDocInfo jsDoc = jsDocInfo();
    Node* n = make(kind);
    parseExpected(keyword);
    n->expression = parseParenthesizedCondition();
    n->body = kind == Kind::WithStatement ? inContext(NodeFlags::InWithStatement, 0, [&] { return parseStatement(); }) : parseStatement();
    return finishNode(n, pos, jsDoc);
}

Node* Parser::parseForOrForInOrForOfStatement()
{
    const std::uint32_t pos = nodePos();
    const JSDocInfo jsDoc = jsDocInfo();
    Node* n = make(Kind::ForStatement);
    parseExpected(Kind::ForKeyword);
    Node* awaitToken = parseOptionalToken(Kind::AwaitKeyword);
    parseExpected(Kind::OpenParenToken);
    if (token_ != Kind::SemicolonToken) {
        const bool isDeclarationList =
            token_ == Kind::VarKeyword || token_ == Kind::LetKeyword || token_ == Kind::ConstKeyword ||
            (token_ == Kind::UsingKeyword && lookAhead([&] { return nextTokenIsBindingIdentifierOrStartOfDestructuringOnSameLine(true); })) ||
            (token_ == Kind::AwaitKeyword && lookAhead([&] {
                 return nextToken() == Kind::UsingKeyword && nextTokenIsBindingIdentifierOrStartOfDestructuringOnSameLine(false);
             }));
        n->initializer = isDeclarationList ? parseVariableDeclarationList(true)
                                           : inContext(NodeFlags::DisallowInContext, 0, [&] { return parseExpression(); });
    }
    if (awaitToken ? parseExpected(Kind::OfKeyword) : parseOptional(Kind::OfKeyword)) {
        n->kind = Kind::ForOfStatement;
        n->token = awaitToken;
        n->expression = allowInAnd(&Parser::parseAssignment);
        parseExpected(Kind::CloseParenToken);
    } else if (parseOptional(Kind::InKeyword)) {
        n->kind = Kind::ForInStatement;
        n->expression = allowInAnd(&Parser::parseExpression);
        parseExpected(Kind::CloseParenToken);
    } else {
        parseExpected(Kind::SemicolonToken);
        if (token_ != Kind::SemicolonToken && token_ != Kind::CloseParenToken)
            n->expression = allowInAnd(&Parser::parseExpression);
        parseExpected(Kind::SemicolonToken);
        if (token_ != Kind::CloseParenToken)
            n->type = allowInAnd(&Parser::parseExpression);
        parseExpected(Kind::CloseParenToken);
    }
    n->body = parseStatement();
    return finishNode(n, pos, jsDoc);
}

Node* Parser::parseBreakOrContinueStatement(Kind kind)
{
    const std::uint32_t pos = nodePos();
    const JSDocInfo jsDoc = jsDocInfo();
    Node* n = make(kind);
    parseExpected(kind == Kind::BreakStatement ? Kind::BreakKeyword : Kind::ContinueKeyword);
    if (!canParseSemicolon())
        n->name = parseIdentifier();
    parseSemicolon();
    return finishNode(n, pos, jsDoc);
}

Node* Parser::parseReturnStatement()
{
    const std::uint32_t pos = nodePos();
    const JSDocInfo jsDoc = jsDocInfo();
    Node* n = make(Kind::ReturnStatement);
    parseExpected(Kind::ReturnKeyword);
    if (!canParseSemicolon())
        n->expression = allowInAnd(&Parser::parseExpression);
    parseSemicolon();
    return finishNode(n, pos, jsDoc);
}

Node* Parser::parseCaseOrDefaultClause()
{
    const std::uint32_t pos = nodePos();
    const JSDocInfo jsDoc = jsDocInfo();
    Node* n = make(token_ == Kind::CaseKeyword ? Kind::CaseClause : Kind::DefaultClause);
    if (n->kind == Kind::CaseClause) {
        parseExpected(Kind::CaseKeyword);
        n->expression = allowInAnd(&Parser::parseExpression);
    } else {
        parseExpected(Kind::DefaultKeyword);
    }
    parseExpected(Kind::ColonToken);
    n->list = parseList(ParsingContext::SwitchClauseStatements, [&] { return parseStatement(); });
    return n->kind == Kind::CaseClause ? finishNode(n, pos, jsDoc) : finishNode(n, pos);
}

Node* Parser::parseSwitchStatement()
{
    const std::uint32_t pos = nodePos();
    const JSDocInfo jsDoc = jsDocInfo();
    Node* n = make(Kind::SwitchStatement);
    parseExpected(Kind::SwitchKeyword);
    n->expression = parseParenthesizedCondition();
    const std::uint32_t blockPos = nodePos();
    Node* block = make(Kind::CaseBlock);
    parseExpected(Kind::OpenBraceToken);
    block->list = parseList(ParsingContext::SwitchClauses, [&] { return parseCaseOrDefaultClause(); });
    parseExpected(Kind::CloseBraceToken);
    n->body = finishNode(block, blockPos);
    return finishNode(n, pos, jsDoc);
}

Node* Parser::parseThrowStatement()
{
    const std::uint32_t pos = nodePos();
    const JSDocInfo jsDoc = jsDocInfo();
    Node* n = make(Kind::ThrowStatement);
    parseExpected(Kind::ThrowKeyword);
    // Without an expression on the line the checker reports it; the name stands for the one that is missing.
    n->expression = hasPrecedingLineBreak() ? makeIdentifier({}, scanner_.tokenFullStart(), scanner_.tokenFullStart())
                                            : allowInAnd(&Parser::parseExpression);
    if (!tryParseSemicolon())
        parseErrorForMissingSemicolonAfter(n->expression);
    return finishNode(n, pos, jsDoc);
}

Node* Parser::parseTryStatement()
{
    const std::uint32_t pos = nodePos();
    const JSDocInfo jsDoc = jsDocInfo();
    Node* n = make(Kind::TryStatement);
    parseExpected(Kind::TryKeyword);
    n->body = parseBlock(false);
    if (token_ == Kind::CatchKeyword)
        n->initializer = parseCatchClause();
    // Without "catch" there must be a "finally".
    if (!n->initializer || token_ == Kind::FinallyKeyword) {
        parseExpected(Kind::FinallyKeyword, &Diagnostics::catch_or_finally_expected);
        n->expression = parseBlock(false);
    }
    return finishNode(n, pos, jsDoc);
}

Node* Parser::parseCatchClause()
{
    const std::uint32_t pos = nodePos();
    Node* n = make(Kind::CatchClause);
    parseExpected(Kind::CatchKeyword);
    if (parseOptional(Kind::OpenParenToken)) {
        n->name = parseVariableDeclaration(false);
        parseExpected(Kind::CloseParenToken);
    }
    n->body = parseBlock(false);
    return finishNode(n, pos);
}

Node* Parser::parseExpressionOrLabeledStatement()
{
    // Whether it is a label or an expression shows only after it. An expression that is just a name is as good a label.
    const std::uint32_t pos = nodePos();
    const JSDocInfo jsDoc = jsDocInfo();
    const bool hasParen = token_ == Kind::OpenParenToken;
    // (The "in" stays forbidden in a function that stands in the head of a "for", as in TypeScript 7.)
    Node* expression = parseExpression();
    Node* n = make(Kind::ExpressionStatement);
    if (expression->kind == Kind::Identifier && parseOptional(Kind::ColonToken)) {
        n->kind = Kind::LabeledStatement;
        n->name = expression;
        n->body = parseStatement();
        return finishNode(n, pos, jsDoc);
    }
    if (!tryParseSemicolon())
        parseErrorForMissingSemicolonAfter(expression);
    n->expression = expression;
    // The comment before "(" belongs to the parenthesized expression, for casts.
    return hasParen ? finishNode(n, pos) : finishNode(n, pos, jsDoc);
}

// ------------------------------------------------------------------ declarations ---

Node* Parser::parseDeclaration()
{
    const std::uint32_t pos = nodePos();
    const JSDocInfo jsDoc = jsDocInfo();
    const NodeList modifiers = parseModifiers(true);
    bool isAmbient = false;
    for (const Node* m : modifiers)
        isAmbient = isAmbient || m->kind == Kind::DeclareKeyword;
    if (!isAmbient)
        return parseDeclarationWorker(pos, jsDoc, modifiers);
    for (Node* m : modifiers)
        m->flags |= NodeFlags::Ambient;
    return inContext(NodeFlags::Ambient, 0, [&] { return parseDeclarationWorker(pos, jsDoc, modifiers); });
}

Node* Parser::parseDeclarationWorker(std::uint32_t pos, const JSDocInfo& jsDoc, NodeList modifiers)
{
    switch (token_) {
        case Kind::AwaitKeyword:
            if (!isAwaitUsingDeclaration())
                break;
            return parseVariableStatement(pos, jsDoc, modifiers);
        case Kind::VarKeyword: case Kind::LetKeyword: case Kind::ConstKeyword: case Kind::UsingKeyword:
            return parseVariableStatement(pos, jsDoc, modifiers);
        case Kind::FunctionKeyword: return parseFunctionDeclaration(pos, jsDoc, modifiers);
        case Kind::ClassKeyword: return parseClassDeclarationOrExpression(pos, jsDoc, modifiers, Kind::ClassDeclaration);
        case Kind::InterfaceKeyword: return parseInterfaceDeclaration(pos, jsDoc, modifiers);
        case Kind::TypeKeyword: return parseTypeAliasDeclaration(pos, jsDoc, modifiers);
        case Kind::EnumKeyword: return parseEnumDeclaration(pos, jsDoc, modifiers);
        case Kind::GlobalKeyword: case Kind::ModuleKeyword: case Kind::NamespaceKeyword: return parseModuleDeclaration(pos, jsDoc, modifiers);
        case Kind::ImportKeyword: return parseImportDeclarationOrImportEqualsDeclaration(pos, jsDoc, modifiers);
        case Kind::ExportKeyword:
            nextToken();
            if (token_ == Kind::DefaultKeyword || token_ == Kind::EqualsToken)
                return parseExportAssignment(pos, jsDoc, modifiers);
            if (token_ == Kind::AsKeyword)
                return parseNamespaceExportDeclaration(pos, jsDoc, modifiers);
            return parseExportDeclaration(pos, jsDoc, modifiers);
        default: break;
    }
    // Decorators or modifiers, and no declaration after them.
    Node* missing = createMissingNode(Kind::MissingDeclaration, true, &Diagnostics::Declaration_expected);
    setModifiers(missing, modifiers);
    missing->pos = pos;
    adoptAll(missing);
    return missing;
}

Node* Parser::parseVariableDeclaration(bool allowExclamation)
{
    const std::uint32_t pos = nodePos();
    const JSDocInfo jsDoc = jsDocInfo();
    Node* n = make(Kind::VariableDeclaration);
    n->name = parseIdentifierOrPattern(&Diagnostics::Private_identifiers_are_not_allowed_in_variable_declarations);
    if (allowExclamation && n->name->kind == Kind::Identifier && token_ == Kind::ExclamationToken && !hasPrecedingLineBreak())
        n->token = parseTokenNode();
    n->type = parseTypeAnnotation();
    if (token_ != Kind::InKeyword && token_ != Kind::OfKeyword)
        n->initializer = parseInitializer();
    return finishNode(n, pos, jsDoc);
}

Node* Parser::parseVariableDeclarationList(bool inForStatementInitializer)
{
    const std::uint32_t pos = nodePos();
    Node* n = make(Kind::VariableDeclarationList);
    switch (token_) {
        case Kind::LetKeyword: n->flags |= NodeFlags::Let; break;
        case Kind::ConstKeyword: n->flags |= NodeFlags::Const; break;
        case Kind::UsingKeyword: n->flags |= NodeFlags::Using; break;
        case Kind::AwaitKeyword:
            n->flags |= NodeFlags::AwaitUsing;
            nextToken();
            break;
        default: break;
    }
    nextToken();
    // "for (let of x)": no declaration at all.
    if (token_ == Kind::OfKeyword && lookAhead([&] { nextToken(); return isIdentifier() && nextToken() == Kind::CloseParenToken; })) {
        n->list = createMissingList();
    } else {
        const std::uint32_t saved = contextFlags_;
        setContext(NodeFlags::DisallowInContext, inForStatementInitializer);
        n->list = parseDelimitedList(ParsingContext::VariableDeclarations, [&] { return parseVariableDeclaration(!inForStatementInitializer); });
        contextFlags_ = saved;
    }
    return finishNode(n, pos);
}

Node* Parser::parseVariableStatement(std::uint32_t pos, const JSDocInfo& jsDoc, NodeList modifiers)
{
    Node* n = make(Kind::VariableStatement);
    setModifiers(n, modifiers);
    n->body = parseVariableDeclarationList(false);
    parseSemicolon();
    return finishNode(n, pos, jsDoc);
}

Node* Parser::parseFunctionDeclaration(std::uint32_t pos, const JSDocInfo& jsDoc, NodeList modifiers)
{
    const std::uint32_t saved = contextFlags_;
    Node* n = make(Kind::FunctionDeclaration);
    setModifiers(n, modifiers);
    parseExpected(Kind::FunctionKeyword);
    n->expression = parseOptionalToken(Kind::AsteriskToken);
    // Whether "await" may be the name is for the checker to say. Only "export default function" may go without a name.
    if (!(n->modifierFlags & ModifierFlags::Default) || isBindingIdentifier())
        n->name = parseBindingIdentifier();
    const unsigned flags = (n->expression ? unsigned(SignatureContext::Yield) : 0u) |
                           (n->modifierFlags & ModifierFlags::Async ? unsigned(SignatureContext::Await) : 0u);
    n->typeParameters = parseTypeParameters();
    if (n->modifierFlags & ModifierFlags::Export)
        setContext(NodeFlags::AwaitContext, true);
    n->list = parseParameters(flags);
    n->type = parseReturnType(Kind::ColonToken, false);
    n->body = parseFunctionBlockOrSemicolon(flags, &Diagnostics::or_expected);
    contextFlags_ = saved;
    return finishNode(n, pos, jsDoc);
}

// ---- classes ----

bool Parser::isClassMemberStart()
{
    if (token_ == Kind::AtToken)
        return true;
    // Past the modifiers, but the last one may be the name.
    Kind idToken = Kind::Unknown;
    while (isModifierKind(token_)) {
        idToken = token_;
        // These start nothing but a member.
        if (idToken == Kind::PublicKeyword || idToken == Kind::PrivateKeyword || idToken == Kind::ProtectedKeyword ||
            idToken == Kind::ReadonlyKeyword || idToken == Kind::OverrideKeyword || idToken == Kind::StaticKeyword ||
            idToken == Kind::AccessorKeyword)
            return true;
        nextToken();
    }
    if (token_ == Kind::AsteriskToken)
        return true;
    if (isLiteralPropertyName()) {
        idToken = token_;
        nextToken();
    }
    if (token_ == Kind::OpenBracketToken)
        return true;
    if (idToken == Kind::Unknown)
        return false;
    // Any name that is no keyword, and "get" and "set".
    if (idToken < Kind::FirstKeyword || idToken == Kind::SetKeyword || idToken == Kind::GetKeyword)
        return true;
    // A keyword is a member's name only when what follows fits one.
    switch (token_) {
        case Kind::OpenParenToken: case Kind::LessThanToken: case Kind::ExclamationToken: case Kind::ColonToken: case Kind::EqualsToken:
        case Kind::QuestionToken:
            return true;
        default: return canParseSemicolon();
    }
}

Node* Parser::parseClassElement()
{
    const std::uint32_t pos = nodePos();
    const JSDocInfo jsDoc = jsDocInfo();
    if (token_ == Kind::SemicolonToken) {
        nextToken();
        return finishNode(make(Kind::SemicolonClassElement), pos, jsDoc);
    }
    const NodeList modifiers = parseModifiers(true, true, true);
    if (token_ == Kind::StaticKeyword && lookAhead([&] { return nextToken() == Kind::OpenBraceToken; })) {
        Node* n = make(Kind::ClassStaticBlockDeclaration);
        setModifiers(n, modifiers);
        parseExpected(Kind::StaticKeyword);
        // "await" is a keyword in the block, so that the checker can report it.
        n->body = inContext(NodeFlags::AwaitContext, NodeFlags::YieldContext, [&] { return parseBlock(false); });
        return finishNode(n, pos, jsDoc);
    }
    if (parseContextualModifier(Kind::GetKeyword))
        return parseAccessorDeclaration(pos, jsDoc, modifiers, Kind::GetAccessor, SignatureContext::None);
    if (parseContextualModifier(Kind::SetKeyword))
        return parseAccessorDeclaration(pos, jsDoc, modifiers, Kind::SetAccessor, SignatureContext::None);
    if (token_ == Kind::ConstructorKeyword || token_ == Kind::StringLiteral)
        if (Node* constructor = tryParseConstructorDeclaration(pos, jsDoc, modifiers))
            return constructor;
    if (isIndexSignature())
        return parseIndexSignatureDeclaration(pos, jsDoc, modifiers);
    // After index signatures, which start with "[" too.
    if (isLiteralPropertyName() || token_ == Kind::AsteriskToken || token_ == Kind::OpenBracketToken) {
        bool isAmbient = false;
        for (const Node* m : modifiers)
            isAmbient = isAmbient || m->kind == Kind::DeclareKeyword;
        if (!isAmbient)
            return parsePropertyOrMethodDeclaration(pos, jsDoc, modifiers);
        for (Node* m : modifiers)
            m->flags |= NodeFlags::Ambient;
        return inContext(NodeFlags::Ambient, 0, [&] { return parsePropertyOrMethodDeclaration(pos, jsDoc, modifiers); });
    }
    // Only modifiers: a property whose name is missing.
    Node* name = createMissingNode(Kind::Identifier, true, &Diagnostics::Declaration_expected);
    return parsePropertyDeclaration(pos, jsDoc, modifiers, name, nullptr);
}

Node* Parser::tryParseConstructorDeclaration(std::uint32_t pos, const JSDocInfo& jsDoc, NodeList modifiers)
{
    return tryParse([&]() -> Node* {
        // "constructor" or "'constructor'(".
        if (token_ == Kind::ConstructorKeyword) {
            nextToken();
        } else {
            if (scanner_.tokenValue() != "constructor" || !lookAhead([&] { return nextToken() == Kind::OpenParenToken; }))
                return nullptr;
            nextToken();
        }
        Node* n = make(Kind::Constructor);
        setModifiers(n, modifiers);
        n->typeParameters = parseTypeParameters();
        n->list = parseParameters(SignatureContext::None);
        n->type = parseReturnType(Kind::ColonToken, false);
        n->body = parseFunctionBlockOrSemicolon(SignatureContext::None, &Diagnostics::or_expected);
        return finishNode(n, pos, jsDoc);
    });
}

Node* Parser::parsePropertyOrMethodDeclaration(std::uint32_t pos, const JSDocInfo& jsDoc, NodeList modifiers)
{
    Node* asterisk = parseOptionalToken(Kind::AsteriskToken);
    Node* name = parsePropertyName();
    Node* question = parseOptionalToken(Kind::QuestionToken);
    if (asterisk || token_ == Kind::OpenParenToken || token_ == Kind::LessThanToken)
        return parseMethodDeclaration(pos, jsDoc, modifiers, asterisk, name, question, nullptr, &Diagnostics::or_expected);
    return parsePropertyDeclaration(pos, jsDoc, modifiers, name, question);
}

Node* Parser::parseMethodDeclaration(std::uint32_t pos, const JSDocInfo& jsDoc, NodeList modifiers, Node* asterisk, Node* name,
                                     Node* questionToken, Node* exclamationToken, Msg message)
{
    Node* n = make(Kind::MethodDeclaration);
    setModifiers(n, modifiers);
    n->expression = asterisk;
    n->name = name;
    n->token = questionToken ? questionToken : exclamationToken;
    const unsigned flags = (asterisk ? unsigned(SignatureContext::Yield) : 0u) |
                           (n->modifierFlags & ModifierFlags::Async ? unsigned(SignatureContext::Await) : 0u);
    n->typeParameters = parseTypeParameters();
    n->list = parseParameters(flags);
    n->type = parseReturnType(Kind::ColonToken, false);
    n->body = parseFunctionBlockOrSemicolon(flags, message);
    return finishNode(n, pos, jsDoc);
}

Node* Parser::parsePropertyDeclaration(std::uint32_t pos, const JSDocInfo& jsDoc, NodeList modifiers, Node* name, Node* questionToken)
{
    Node* n = make(Kind::PropertyDeclaration);
    setModifiers(n, modifiers);
    n->name = name;
    n->token = questionToken;
    if (!questionToken && !hasPrecedingLineBreak())
        n->token = parseOptionalToken(Kind::ExclamationToken);
    n->type = parseTypeAnnotation();
    n->initializer = inContext(0, NodeFlags::YieldContext | NodeFlags::AwaitContext | NodeFlags::DisallowInContext, [&] { return parseInitializer(); });
    parseSemicolonAfterPropertyName(name, n->type, n->initializer);
    return finishNode(n, pos, jsDoc);
}

bool Parser::isValidHeritageClauseObjectLiteral()
{
    if (nextToken() != Kind::CloseBraceToken)
        return true;
    // "extends {}" is what is extended only when a body or another clause follows; else "{}" is the body.
    nextToken();
    return token_ == Kind::CommaToken || token_ == Kind::OpenBraceToken || isHeritageClause();
}

bool Parser::isHeritageClauseExtendsOrImplementsKeyword()
{
    return isHeritageClause() && lookAhead([&] { nextToken(); return isStartOfExpression(); });
}

Node* Parser::parseExpressionWithTypeArguments()
{
    const std::uint32_t pos = nodePos();
    Node* expression = parseLeftHandSideExpressionOrHigher();
    if (expression->kind == Kind::ExpressionWithTypeArguments)
        return expression;
    Node* n = make(Kind::ExpressionWithTypeArguments);
    n->expression = expression;
    n->typeParameters = tryParseTypeArguments();
    return finishNode(n, pos);
}

/// The node "type" of a class or an interface, which holds the clauses. Null without any.
Node* Parser::parseHeritageClauses()
{
    if (!isHeritageClause())
        return nullptr;
    const std::uint32_t pos = nodePos();
    Node* n = make(Kind::HeritageClause);
    n->list = parseList(ParsingContext::HeritageClauses, [&] {
        const std::uint32_t clausePos = nodePos();
        Node* clause = make(Kind::HeritageClause);
        clause->op = token_;
        nextToken();
        clause->list = parseDelimitedList(ParsingContext::HeritageClauseElement, [&] { return parseExpressionWithTypeArguments(); });
        return finishNode(clause, clausePos);
    });
    return finishNode(n, pos);
}

namespace {

/// The clauses' parent is the class, as in TypeScript, not the node that holds them.
void adoptHeritageClauses(Node* n) noexcept
{
    for (Node* clause : heritageClauses(n))
        clause->parent = n;
}

}  // namespace

Node* Parser::parseClassDeclarationOrExpression(std::uint32_t pos, const JSDocInfo& jsDoc, NodeList modifiers, Kind kind)
{
    const std::uint32_t saved = contextFlags_;
    Node* n = make(kind);
    setModifiers(n, modifiers);
    parseExpected(Kind::ClassKeyword);
    // "class implements X" has no name. Whether "await" may be one is for the checker to say.
    const bool isImplementsClause =
        token_ == Kind::ImplementsKeyword && lookAhead([&] { nextToken(); return tokenIsIdentifierOrKeyword(token_); });
    if (isBindingIdentifier() && !isImplementsClause)
        n->name = withAwaitAsName([&] { return createIdentifier(true); });
    n->typeParameters = parseTypeParameters();
    if ((n->modifierFlags & ModifierFlags::Export) && listKind_ == ParsingContext::SourceElements)
        setContext(NodeFlags::AwaitContext, true);  // the file is a module, where "await" is a keyword
    n->type = parseHeritageClauses();
    if (parseExpected(Kind::OpenBraceToken)) {
        n->list = parseList(ParsingContext::ClassMembers, [&] { return parseClassElement(); });
        parseExpected(Kind::CloseBraceToken);
    } else {
        n->list = createMissingList();
    }
    contextFlags_ = saved;
    finishNode(n, pos, jsDoc);
    adoptHeritageClauses(n);
    return n;
}

Node* Parser::parseInterfaceDeclaration(std::uint32_t pos, const JSDocInfo& jsDoc, NodeList modifiers)
{
    Node* n = make(Kind::InterfaceDeclaration);
    setModifiers(n, modifiers);
    parseExpected(Kind::InterfaceKeyword);
    n->name = parseIdentifier();
    n->typeParameters = parseTypeParameters();
    n->type = parseHeritageClauses();
    n->list = parseObjectTypeMembers();
    finishNode(n, pos, jsDoc);
    adoptHeritageClauses(n);
    return n;
}

Node* Parser::parseTypeAliasDeclaration(std::uint32_t pos, const JSDocInfo& jsDoc, NodeList modifiers)
{
    Node* n = make(Kind::TypeAliasDeclaration);
    setModifiers(n, modifiers);
    parseExpected(Kind::TypeKeyword);
    if (hasPrecedingLineBreak())
        parseErrorAtCurrentToken(Diagnostics::Line_break_not_permitted_here);
    n->name = parseIdentifier();
    n->typeParameters = parseTypeParameters();
    parseExpected(Kind::EqualsToken);
    if (token_ == Kind::IntrinsicKeyword)
        n->type = tryParse([&] { return parseKeywordAndNoDot(); });
    if (!n->type)
        n->type = parseType();
    parseSemicolon();
    return finishNode(n, pos, jsDoc);
}

Node* Parser::parseEnumDeclaration(std::uint32_t pos, const JSDocInfo& jsDoc, NodeList modifiers)
{
    Node* n = make(Kind::EnumDeclaration);
    setModifiers(n, modifiers);
    parseExpected(Kind::EnumKeyword);
    n->name = withAwaitAsName([&] { return parseIdentifier(); });
    if (parseExpected(Kind::OpenBraceToken)) {
        n->list = inContext(0, NodeFlags::YieldContext | NodeFlags::AwaitContext, [&] {
            return parseDelimitedList(ParsingContext::EnumMembers, [&] {
                const std::uint32_t memberPos = nodePos();
                const JSDocInfo memberDoc = jsDocInfo();
                Node* member = make(Kind::EnumMember);
                member->name = parsePropertyName();
                member->initializer = allowInAnd([&] { return parseInitializer(); });
                return finishNode(member, memberPos, memberDoc);
            });
        });
        parseExpected(Kind::CloseBraceToken);
    } else {
        n->list = createMissingList();
    }
    return finishNode(n, pos, jsDoc);
}

// ---- namespaces and modules ----

Node* Parser::parseModuleBlock()
{
    const std::uint32_t pos = nodePos();
    Node* n = make(Kind::ModuleBlock);
    if (parseExpected(Kind::OpenBraceToken)) {
        n->list = parseList(ParsingContext::BlockStatements, [&] { return parseStatement(); });
        parseExpected(Kind::CloseBraceToken);
    } else {
        n->list = createMissingList();
    }
    return finishNode(n, pos);
}

Node* Parser::parseModuleOrNamespaceDeclaration(std::uint32_t pos, const JSDocInfo& jsDoc, NodeList modifiers, std::uint32_t flags)
{
    Node* n = make(Kind::ModuleDeclaration);
    setModifiers(n, modifiers);
    n->flags |= flags;
    n->name = flags & NodeFlags::NestedNamespace ? parseIdentifierName() : parseIdentifier();
    // "namespace a.b.c {}" is three declarations, one in the other.
    n->body = parseOptional(Kind::DotToken) ? parseModuleOrNamespaceDeclaration(nodePos(), JSDocInfo(), NodeList(), flags | NodeFlags::NestedNamespace)
                                            : parseModuleBlock();
    return finishNode(n, pos, jsDoc);
}

/// 'declare module "x" {}', with import attributes too ('declare module "*.css" with { type: "css" }'), and "global {}".
Node* Parser::parseAmbientExternalModuleDeclaration(std::uint32_t pos, const JSDocInfo& jsDoc, NodeList modifiers)
{
    Node* n = make(Kind::ModuleDeclaration);
    setModifiers(n, modifiers);
    if (token_ == Kind::GlobalKeyword) {
        n->name = parseIdentifier();
        n->flags |= NodeFlags::GlobalAugmentation;
    } else {
        n->name = parseLiteralNode();
        if (token_ == Kind::WithKeyword && !hasPrecedingLineBreak()) {
            nextToken();
            n->type = parseTypeLiteral();
        }
    }
    if (token_ == Kind::OpenBraceToken)
        n->body = parseModuleBlock();
    else
        parseSemicolon();
    return finishNode(n, pos, jsDoc);
}

Node* Parser::parseModuleDeclaration(std::uint32_t pos, const JSDocInfo& jsDoc, NodeList modifiers)
{
    if (token_ == Kind::GlobalKeyword)
        return parseAmbientExternalModuleDeclaration(pos, jsDoc, modifiers);
    std::uint32_t flags = 0;
    if (parseOptional(Kind::NamespaceKeyword)) {
        flags = NodeFlags::Namespace;
    } else {
        parseExpected(Kind::ModuleKeyword);
        if (token_ == Kind::StringLiteral)
            return parseAmbientExternalModuleDeclaration(pos, jsDoc, modifiers);
    }
    return parseModuleOrNamespaceDeclaration(pos, jsDoc, modifiers, flags);
}

Node* Parser::parseNamespaceExportDeclaration(std::uint32_t pos, const JSDocInfo& jsDoc, NodeList modifiers)
{
    Node* n = make(Kind::NamespaceExportDeclaration);
    parseExpected(Kind::AsKeyword);
    parseExpected(Kind::NamespaceKeyword);
    n->name = parseIdentifier();
    parseSemicolon();
    setModifiers(n, modifiers);  // (none is allowed: the checker reports them)
    return finishNode(n, pos, jsDoc);
}

// ---- import and export ----

Node* Parser::parseImportDeclarationOrImportEqualsDeclaration(std::uint32_t pos, const JSDocInfo& jsDoc, NodeList modifiers)
{
    parseExpected(Kind::ImportKeyword);
    const std::uint32_t clausePos = nodePos();
    const auto isWord = [](const Node* name, std::string_view word) { return name && str(name->text) == word; };
    const auto parseName = [&]() -> Node* { return isIdentifier() ? parseIdentifier() : nullptr; };
    Node* identifier = parseName();
    // "type", "defer" and "source" are the phase, or the name that is imported.
    Kind phase = Kind::Unknown;
    if (isWord(identifier, "type") &&
        (token_ != Kind::FromKeyword || (isIdentifier() && lookAhead([&] {
             nextToken();
             return token_ == Kind::FromKeyword || token_ == Kind::EqualsToken;
         }))) &&
        (isIdentifier() || token_ == Kind::AsteriskToken || token_ == Kind::OpenBraceToken)) {
        phase = Kind::TypeKeyword;
        identifier = parseName();
    } else if ((isWord(identifier, "defer") || isWord(identifier, "source")) &&
               (token_ == Kind::FromKeyword ? !lookAhead([&] { return nextToken() == Kind::StringLiteral; })
                                            : token_ != Kind::CommaToken && token_ != Kind::EqualsToken)) {
        // (There is no kind for "source": Identifier stands for it.)
        phase = isWord(identifier, "defer") ? Kind::DeferKeyword : Kind::Identifier;
        identifier = parseName();
    }
    if (identifier && token_ != Kind::CommaToken && token_ != Kind::FromKeyword && phase != Kind::DeferKeyword && phase != Kind::Identifier) {
        // import x = ...
        Node* n = make(Kind::ImportEqualsDeclaration);
        setModifiers(n, modifiers);
        n->op = phase;
        n->name = identifier;
        parseExpected(Kind::EqualsToken);
        n->type = parseModuleReference();
        parseSemicolon();
        return finishNode(n, pos, jsDoc);
    }
    Node* n = make(Kind::ImportDeclaration);
    setModifiers(n, modifiers);
    if (identifier || phase == Kind::DeferKeyword || phase == Kind::Identifier || token_ == Kind::AsteriskToken || token_ == Kind::OpenBraceToken) {
        if (identifier || token_ == Kind::AsteriskToken || token_ == Kind::OpenBraceToken) {
            n->body = parseImportClause(identifier, clausePos, phase);
            parseExpected(Kind::FromKeyword);
        } else {
            // Only the phase: the checker says what is missing.
            n->body = make(Kind::ImportClause);
            n->body->op = phase;
            finishNode(n->body, clausePos);
        }
    }
    n->expression = parseModuleSpecifier();
    n->initializer = tryParseImportAttributes();
    parseSemicolon();
    return finishNode(n, pos, jsDoc);
}

Node* Parser::parseImportClause(Node* identifier, std::uint32_t pos, Kind phase)
{
    Node* n = make(Kind::ImportClause);
    n->op = phase;
    n->name = identifier;
    // Without a default import, or after a comma, a namespace or names in braces follow.
    if (!identifier || parseOptional(Kind::CommaToken)) {
        if (token_ == Kind::AsteriskToken) {
            const std::uint32_t namespacePos = nodePos();
            Node* all = make(Kind::NamespaceImport);
            nextToken();
            parseExpected(Kind::AsKeyword);
            all->name = parseIdentifier();
            n->body = finishNode(all, namespacePos);
        } else {
            n->body = parseNamedImportsOrExports(Kind::NamedImports);
        }
    }
    return finishNode(n, pos);
}

Node* Parser::parseModuleReference()
{
    if (token_ != Kind::RequireKeyword || !lookAhead([&] { return nextToken() == Kind::OpenParenToken; }))
        return parseEntityName(false);
    const std::uint32_t pos = nodePos();
    Node* n = make(Kind::ExternalModuleReference);
    parseExpected(Kind::RequireKeyword);
    parseExpected(Kind::OpenParenToken);
    n->expression = parseModuleSpecifier();
    parseExpected(Kind::CloseParenToken);
    return finishNode(n, pos);
}

Node* Parser::parseModuleSpecifier()
{
    // Any expression is read; the checker wants a string.
    return token_ == Kind::StringLiteral ? parseLiteralNode() : parseExpression();
}

Node* Parser::parseNamedImportsOrExports(Kind kind)
{
    const std::uint32_t pos = nodePos();
    Node* n = make(kind);
    n->list = parseBracketedList(ParsingContext::ImportOrExportSpecifiers, [&] {
        return parseImportOrExportSpecifier(kind == Kind::NamedImports ? Kind::ImportSpecifier : Kind::ExportSpecifier);
    }, Kind::OpenBraceToken, Kind::CloseBraceToken);
    return finishNode(n, pos);
}

/// A name or a string. "keywordError" says whether the name is a reserved word, which an import cannot give a name to.
Node* Parser::parseModuleExportName(bool& keywordError, std::uint32_t& start, std::uint32_t& end)
{
    if (token_ == Kind::StringLiteral)
        return parseLiteralNode();
    keywordError = token_ >= Kind::FirstKeyword && token_ <= Kind::LastKeyword && !isIdentifier();
    start = scanner_.tokenStart();
    end = scanner_.tokenEnd();
    return parseIdentifierName();
}

Node* Parser::parseImportOrExportSpecifier(Kind kind)
{
    const std::uint32_t pos = nodePos();
    const JSDocInfo jsDoc = kind == Kind::ExportSpecifier ? jsDocInfo() : JSDocInfo();
    Node* n = make(kind);
    bool keywordError = token_ >= Kind::FirstKeyword && token_ <= Kind::LastKeyword && !isIdentifier();
    std::uint32_t errorStart = scanner_.tokenStart(), errorEnd = scanner_.tokenEnd();
    const auto canParseModuleExportName = [&] { return tokenIsIdentifierOrKeyword(token_) || token_ == Kind::StringLiteral; };
    const auto checkedName = [&] { return parseModuleExportName(keywordError, errorStart, errorEnd); };
    Node* propertyName = nullptr;
    bool canParseAsKeyword = true;
    Node* name = token_ == Kind::StringLiteral ? parseLiteralNode() : parseIdentifierName();
    if (name->kind == Kind::Identifier && str(name->text) == "type") {
        // "type" first can mean many things, the more so when "as" follows.
        if (token_ == Kind::AsKeyword) {
            Node* firstAs = parseIdentifierName();
            if (token_ == Kind::AsKeyword) {
                Node* secondAs = parseIdentifierName();
                canParseAsKeyword = false;
                if (canParseModuleExportName()) {  // { type as as x }
                    n->op = Kind::TypeKeyword;
                    propertyName = firstAs;
                    name = checkedName();
                } else {  // { type as as }
                    propertyName = name;
                    name = secondAs;
                }
            } else if (canParseModuleExportName()) {  // { type as x }
                propertyName = name;
                canParseAsKeyword = false;
                name = checkedName();
            } else {  // { type as }
                n->op = Kind::TypeKeyword;
                name = firstAs;
            }
        } else if (canParseModuleExportName()) {  // { type x ...
            n->op = Kind::TypeKeyword;
            name = checkedName();
        }
    }
    if (canParseAsKeyword && token_ == Kind::AsKeyword) {
        propertyName = name;
        parseExpected(Kind::AsKeyword);
        name = checkedName();
    }
    if (kind == Kind::ImportSpecifier) {
        if (name->kind != Kind::Identifier) {
            parseErrorAtNode(name, Diagnostics::Identifier_expected);
            name = makeIdentifier({}, name->pos, scanner_.tokenFullStart());
        }
        if (keywordError)
            parseErrorAt(errorStart, errorEnd, Diagnostics::Identifier_expected);
    }
    n->expression = propertyName;
    n->name = name;
    return finishNode(n, pos, jsDoc);
}

Node* Parser::tryParseImportAttributes()
{
    if (token_ != Kind::WithKeyword && (token_ != Kind::AssertKeyword || hasPrecedingLineBreak()))
        return nullptr;
    return parseImportAttributes(token_, false);
}

Node* Parser::parseImportAttributes(Kind keyword, bool skipKeyword)
{
    const std::uint32_t pos = nodePos();
    Node* n = make(Kind::ImportAttributes);
    n->op = keyword;
    if (!skipKeyword) {
        if (keyword == Kind::AssertKeyword)
            parseErrorAtCurrentToken(Diagnostics::Import_assertions_have_been_replaced_by_import_attributes_Use_with_instead_of_assert);
        parseExpected(keyword);
    }
    const std::uint32_t openBrace = scanner_.tokenStart();
    if (parseExpected(Kind::OpenBraceToken)) {
        n->list = parseDelimitedList(ParsingContext::ImportAttributes, [&] {
            const std::uint32_t attributePos = nodePos();
            Node* attribute = make(Kind::ImportAttribute);
            attribute->name = tokenIsIdentifierOrKeyword(token_) ? parseIdentifierName()
                              : token_ == Kind::StringLiteral    ? parseLiteralNode()
                                                                 : createMissingNode(Kind::StringLiteral, false, &Diagnostics::_0_expected, "string");
            parseExpected(Kind::ColonToken);
            attribute->initializer = parseAssignment();
            return finishNode(attribute, attributePos);
        }, true);
        if (token_ == Kind::CloseBraceToken)
            nextToken();
        else
            addMatchingBracketInfo(parseErrorAtCurrentToken(Diagnostics::_0_expected, "}"), Kind::OpenBraceToken, Kind::CloseBraceToken, openBrace);
    } else {
        n->list = createMissingList();
    }
    return finishNode(n, pos);
}

Node* Parser::parseExportDeclaration(std::uint32_t pos, const JSDocInfo& jsDoc, NodeList modifiers)
{
    const std::uint32_t saved = contextFlags_;
    setContext(NodeFlags::AwaitContext, true);
    Node* n = make(Kind::ExportDeclaration);
    setModifiers(n, modifiers);
    if (parseOptional(Kind::TypeKeyword))
        n->op = Kind::TypeKeyword;
    const std::uint32_t namespacePos = nodePos();
    if (parseOptional(Kind::AsteriskToken)) {
        if (parseOptional(Kind::AsKeyword)) {
            Node* all = make(Kind::NamespaceExport);
            all->name = token_ == Kind::StringLiteral ? parseLiteralNode() : parseIdentifierName();
            n->body = finishNode(all, namespacePos);
        }
        parseExpected(Kind::FromKeyword);
        n->expression = parseModuleSpecifier();
    } else {
        n->body = parseNamedImportsOrExports(Kind::NamedExports);
        // The "from" may be forgotten. But a string on the next line is another statement.
        if (token_ == Kind::FromKeyword || (token_ == Kind::StringLiteral && !hasPrecedingLineBreak())) {
            parseExpected(Kind::FromKeyword);
            n->expression = parseModuleSpecifier();
        }
    }
    if (n->expression)
        n->initializer = tryParseImportAttributes();
    parseSemicolon();
    contextFlags_ = saved;
    return finishNode(n, pos, jsDoc);
}

Node* Parser::parseExportAssignment(std::uint32_t pos, const JSDocInfo& jsDoc, NodeList modifiers)
{
    const std::uint32_t saved = contextFlags_;
    setContext(NodeFlags::AwaitContext, true);
    Node* n = make(Kind::ExportAssignment);
    setModifiers(n, modifiers);
    n->token = parseOptionalToken(Kind::EqualsToken);
    if (!n->token)
        parseExpected(Kind::DefaultKeyword);
    n->expression = parseAssignment();
    parseSemicolon();
    contextFlags_ = saved;
    return finishNode(n, pos, jsDoc);
}

// ------------------------------------------------------------------ the file ---

NodeList Parser::parseTopLevelStatements()
{
    return parseList(ParsingContext::SourceElements, [&] {
        statementHasAwaitIdentifier_ = false;
        topLevelStarts_.push_back(scanner_.tokenFullStart());
        Node* statement = parseStatement();
        // (In an import, an export, a namespace and an enumeration it can be nothing but a name.)
        if (statementHasAwaitIdentifier_ && !(statement->flags & NodeFlags::AwaitContext) &&
            statement->kind != Kind::ImportDeclaration && statement->kind != Kind::ImportEqualsDeclaration &&
            statement->kind != Kind::ExportDeclaration && statement->kind != Kind::ModuleDeclaration &&
            statement->kind != Kind::EnumDeclaration)
            awaitStatements_.push_back(topLevelStarts_.size() - 1);
        return statement;
    });
}

void Parser::moveTo(std::uint32_t pos)
{
    Scanner::State s;
    s.pos = pos;
    s.directives = std::uint32_t(scanner_.commentDirectives.size());
    scanner_.restore(s);
    nextToken();
}

NodeList Parser::parseInParts(const RunParts& run)
{
    constexpr std::size_t kPart = 128 * 1024;
    const std::uint32_t pos = scanner_.tokenFullStart();
    std::vector<std::uint32_t> ends;
    for (std::size_t from = pos; from < text_.size();) {
        const std::size_t end = text_.size() - from > kPart ? text_.find("\n}\n", from + kPart) : std::string_view::npos;
        from = end == std::string_view::npos ? text_.size() : end + 2;
        ends.push_back(std::uint32_t(from));
    }
    std::vector<NodeList> lists(ends.size());
    std::vector<std::function<void()>> work;
    for (std::size_t i = 0; i < ends.size(); ++i) {
        SourceFile& part = *file_.parts.emplace_back(std::make_unique<SourceFile>());
        part.text = text_.substr(0, ends[i]);
        part.languageVariant = file_.languageVariant;
        part.isDeclarationFile = file_.isDeclarationFile;
        work.push_back([&, i] {
            Parser parser(part, options_);
            parser.scanner_.setLanguageVariant(part.languageVariant);
            parser.contextFlags_ = contextFlags_;
            parser.moveTo(i ? ends[i - 1] : pos);
            lists[i] = parser.parseTopLevelStatements();
            part.commentDirectives = std::move(parser.scanner_.commentDirectives);
        });
    }
    run(work);
    moveTo(lists.back().endPos());
    scanner_.commentDirectives.clear();  // the parts have them
    const std::size_t base = stack_.size();
    const auto append = [](auto& to, auto& from) { to.insert(to.end(), std::make_move_iterator(from.begin()), std::make_move_iterator(from.end())); };
    for (std::size_t i = 0; i < ends.size(); ++i) {
        SourceFile& part = *file_.parts[i];
        stack_.insert(stack_.end(), lists[i].begin(), lists[i].end());
        for (auto* list : {&part.parseDiagnostics, &part.bindDiagnostics})
            for (Diagnostic& d : *list)
                d.file = &file_;
        append(file_.parseDiagnostics, part.parseDiagnostics);
        append(file_.bindDiagnostics, part.bindDiagnostics);
        append(scanner_.commentDirectives, part.commentDirectives);
    }
    return makeList(base, pos, scanner_.tokenFullStart());
}

/// "await" is a name in a script and a keyword in a module, and which of them a file is shows only at its end. So the
/// statements of a module where "await" was read as a name are read once more.
void Parser::reparseTopLevelAwait(Node* sourceFile)
{
    // The statements that came from JSDoc comments go with the one after them.
    PoolVector<Node*> all(sourceFile->list.begin(), sourceFile->list.end()), old;
    std::vector<std::size_t> ends{0};
    for (std::size_t i = 0; i < all.size(); ++i)
        if (!(all[i]->flags & NodeFlags::Reparsed)) {
            old.push_back(all[i]);
            ends.push_back(i + 1);
        }
    const std::vector<Diagnostic> savedDiagnostics = std::move(file_.parseDiagnostics);
    file_.parseDiagnostics.clear();
    const auto copyDiagnostics = [&](std::uint32_t from, std::uint32_t to) {
        for (const Diagnostic& d : savedDiagnostics)
            if (d.start >= from && d.start < to)
                file_.parseDiagnostics.push_back(d);
    };
    const Mark end = mark();
    const std::uint32_t textEnd = std::uint32_t(text_.size()) + 1;
    const std::size_t base = stack_.size();
    std::size_t next = 0;  // the first old statement that is not dealt with
    const auto keepUntil = [&](std::size_t until) {
        if (next < until) {
            copyDiagnostics(topLevelStarts_[next], until < old.size() ? topLevelStarts_[until] : textEnd);
            stack_.insert(stack_.end(), all.begin() + std::ptrdiff_t(ends[next]), all.begin() + std::ptrdiff_t(ends[until]));
        }
        next = until;
    };
    for (const std::size_t index : awaitStatements_) {
        if (index < next)
            continue;
        keepUntil(index);
        const std::uint32_t from = topLevelStarts_[index];
        const std::size_t jsDocDiagnostics = file_.bindDiagnostics.size();
        contextFlags_ |= NodeFlags::AwaitContext;
        scanner_.resetTokenState(from);
        nextTokenWithoutCheck();
        // The first old statement after a row of those that are read again.
        const auto endOfRow = [&](std::size_t i) {
            while (std::binary_search(awaitStatements_.begin(), awaitStatements_.end(), i))
                ++i;
            return i;
        };
        next = endOfRow(index);
        // Until a statement ends before that one. When it ends later, the next row (or the end of the file) is what counts. What
        // stands between the two, such as a stray "}", gives no error then.
        while (token_ != Kind::EndOfFileToken) {
            const std::uint32_t start = scanner_.tokenFullStart();
            Node* const statement = parseStatement();
            pushListElement(statement, ParsingContext::SourceElements);
            if (start == scanner_.tokenFullStart())
                nextToken();
            if (next < old.size()) {
                if (statement->end <= topLevelStarts_[next - 1])
                    continue;
                if (statement->end <= topLevelStarts_[next])
                    break;
                const auto row = std::lower_bound(awaitStatements_.begin(), awaitStatements_.end(), next);
                next = row == awaitStatements_.end() ? old.size() : endOfRow(*row);
            }
        }
        const std::uint32_t to = scanner_.tokenFullStart();
        if (token_ == Kind::EndOfFileToken)
            next = old.size();
        // What the first reading collected there is not in the tree any more.
        references_.erase(std::remove_if(references_.begin(), references_.end(),
                                         [&](const Node* n) { return n->pos >= from && n->pos < to && !(n->flags & NodeFlags::AwaitContext); }),
                          references_.end());
        std::vector<Diagnostic>& jsDoc = file_.bindDiagnostics;
        const auto firstReadingEnd = jsDoc.begin() + std::ptrdiff_t(jsDocDiagnostics);
        jsDoc.erase(std::remove_if(jsDoc.begin(), firstReadingEnd,
                                   [&](const Diagnostic& d) { return d.start >= from && d.start < to; }),
                    firstReadingEnd);
        contextFlags_ = end.contextFlags;
    }
    keepUntil(old.size());
    stack_.insert(stack_.end(), all.begin() + std::ptrdiff_t(ends.back()), all.end());  // from comments at the end of the file
    scanner_.restore(end.scanner);
    token_ = end.token;
    sourceFile->list = makeList(base, sourceFile->list.pos(), sourceFile->list.endPos());
}

void Parser::parseJsonText(Node* sourceFile)
{
    const std::size_t base = stack_.size();
    if (token_ != Kind::EndOfFileToken) {
        // One value; more than one is an error, and they are read as an array.
        const std::uint32_t pos = nodePos(), listPos = scanner_.tokenFullStart();
        while (token_ != Kind::EndOfFileToken) {
            Node* value;
            const auto nextIsNoColon = [&] { return lookAhead([&] { return nextToken() != Kind::ColonToken; }); };
            if (token_ == Kind::OpenBracketToken)
                value = parseArrayLiteralExpression();
            else if (token_ == Kind::TrueKeyword || token_ == Kind::FalseKeyword || token_ == Kind::NullKeyword)
                value = parseTokenNode();
            else if (token_ == Kind::MinusToken && lookAhead([&] { return nextToken() == Kind::NumericLiteral && nextToken() != Kind::ColonToken; }))
                value = parseSimpleUnaryExpression();
            else if ((token_ == Kind::NumericLiteral || token_ == Kind::StringLiteral) && nextIsNoColon())
                value = parseLiteralNode();
            else
                value = parseObjectLiteralExpression();
            stack_.push_back(value);
            if (stack_.size() == base + 1 && token_ != Kind::EndOfFileToken)
                parseErrorAtCurrentToken(Diagnostics::Unexpected_token);
        }
        Node* expression = stack_.back();
        if (stack_.size() > base + 1) {
            expression = make(Kind::ArrayLiteralExpression);
            expression->list = makeList(base, listPos, scanner_.tokenFullStart());
            finishNode(expression, pos);
        }
        stack_.resize(base);
        Node* statement = make(Kind::ExpressionStatement);
        statement->expression = expression;
        stack_.push_back(finishNode(statement, pos));
        sourceFile->list = makeList(base, listPos, scanner_.tokenFullStart());
        checkJsonValue(expression);
    } else {
        sourceFile->list = makeList(base, 0, 0);
    }
}

/// The parser takes any expression as a value and any name as a key. JSON does not.
void Parser::checkJsonValue(const Node* n)
{
    const auto report = [&](const Node* at, const Message& message) {
        Diagnostic d;
        d.file = &file_;
        d.start = at->pos;
        d.length = at->end - at->pos;
        d.code = message.code;
        d.category = message.category;
        d.messageText = formatMessage(message);
        file_.jsSyntacticDiagnostics.push_back(std::move(d));
    };
    const auto isDoubleQuoted = [&](const Node* s) { return s->kind == Kind::StringLiteral && text_[s->pos] == '"'; };
    switch (n->kind) {
        case Kind::TrueKeyword: case Kind::FalseKeyword: case Kind::NullKeyword: case Kind::NumericLiteral:
            return;
        case Kind::StringLiteral:
            if (!isDoubleQuoted(n))
                report(n, Diagnostics::String_literal_with_double_quotes_expected);
            return;
        case Kind::PrefixUnaryExpression:
            if (n->op == Kind::MinusToken && n->expression->kind == Kind::NumericLiteral)
                return;
            break;
        case Kind::ArrayLiteralExpression:
            for (const Node* element : n->list)
                checkJsonValue(element);
            return;
        case Kind::ObjectLiteralExpression:
            for (const Node* property : n->list) {
                if (property->kind != Kind::PropertyAssignment) {
                    report(property, Diagnostics::Property_assignment_expected);
                    continue;
                }
                if (!isDoubleQuoted(property->name))
                    report(property->name, Diagnostics::String_literal_with_double_quotes_expected);
                checkJsonValue(property->initializer);
            }
            return;
        default: break;
    }
    report(n, Diagnostics::Property_value_can_only_be_string_literal_numeric_literal_true_false_null_object_literal_or_array_literal);
}

namespace {

bool endsWith(std::string_view s, std::string_view end) noexcept
{
    return s.size() >= end.size() && s.substr(s.size() - end.size()) == end;
}

ScriptKind scriptKindOf(std::string_view name) noexcept
{
    const std::size_t dot = name.rfind('.');
    std::string extension(dot == std::string_view::npos ? std::string_view() : name.substr(dot));
    for (char& c : extension)
        c = char(std::tolower(static_cast<unsigned char>(c)));
    if (extension == ".js" || extension == ".cjs" || extension == ".mjs")
        return ScriptKind::JS;
    if (extension == ".jsx")
        return ScriptKind::JSX;
    if (extension == ".tsx")
        return ScriptKind::TSX;
    return extension == ".json" ? ScriptKind::JSON : ScriptKind::TS;
}

/// "x.d.ts", "x.d.mts", "x.d.cts", and "x.d.css.ts" for a file of another kind.
bool isDeclarationFileName(std::string_view name) noexcept
{
    const std::size_t slash = name.find_last_of("/\\");
    const std::string_view base = slash == std::string_view::npos ? name : name.substr(slash + 1);
    if (endsWith(base, ".d.ts") || endsWith(base, ".d.mts") || endsWith(base, ".d.cts"))
        return true;
    return endsWith(base, ".ts") && base.find(".d.") != std::string_view::npos;
}

PoolVector<std::uint32_t> computeLineStarts(std::string_view text)
{
    PoolVector<std::uint32_t> starts;
    starts.reserve(text.size() / 32 + 1);
    starts.push_back(0);
    for (std::size_t i = 0; i < text.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(text[i]);
        if (c > '\r' && c != 0xE2)
            continue;
        if (c == '\n')
            starts.push_back(std::uint32_t(i + 1));
        else if (c == '\r' && !(i + 1 < text.size() && text[i + 1] == '\n'))
            starts.push_back(std::uint32_t(i + 1));
        else if (c == 0xE2 && i + 2 < text.size() && static_cast<unsigned char>(text[i + 1]) == 0x80 &&
                 (static_cast<unsigned char>(text[i + 2]) | 1) == 0xA9)
            starts.push_back(std::uint32_t(i + 3));  // U+2028, U+2029
    }
    return starts;
}

}  // namespace

void Parser::parseSourceFile(const RunParts* parts)
{
    if (file_.scriptKind == ScriptKind::Unknown)
        file_.scriptKind = scriptKindOf(file_.fileName);
    const ScriptKind kind = file_.scriptKind;
    const bool isJS = kind == ScriptKind::JS || kind == ScriptKind::JSX, isJson = kind == ScriptKind::JSON;
    file_.languageVariant = isJS || isJson || kind == ScriptKind::TSX ? LanguageVariant::JSX : LanguageVariant::Standard;
    file_.isDeclarationFile = isDeclarationFileName(file_.fileName);
    file_.lineStarts = computeLineStarts(text_);
    scanner_.setLanguageVariant(file_.languageVariant);
    contextFlags_ = (isJS || isJson ? std::uint32_t(NodeFlags::JavaScriptFile) : 0) | (file_.isDeclarationFile ? std::uint32_t(NodeFlags::Ambient) : 0);

    auto* n = arena_.make<SourceFileNode>();
    n->kind = Kind::SourceFile;
    n->id = std::uint32_t(file_.nodes.size());
    file_.nodes.push_back(n);
    n->file = &file_;
    file_.node = n;
    nextToken();
    if (isJson) {
        parseJsonText(n);
        n->token = parseExpectedToken(Kind::EndOfFileToken, &Diagnostics::Unexpected_token);
    } else {
        processCommentPragmas();
        n->list = parts ? parseInParts(*parts) : parseTopLevelStatements();
        const std::uint32_t pos = nodePos();
        const JSDocInfo jsDoc = jsDocInfo();
        n->token = withJSDoc(finishNodeAt(make(Kind::EndOfFileToken), pos, pos), jsDoc);
        if (!jsDocStatements_.empty()) {  // types of comments at the end of the file
            const std::size_t base = stack_.size();
            stack_.insert(stack_.end(), n->list.begin(), n->list.end());
            pushListElement(nullptr, ParsingContext::SourceElements);
            n->list = makeList(base, n->list.pos(), n->list.endPos());
        }
        file_.commentDirectives = std::move(scanner_.commentDirectives);
        setExternalModuleIndicator();
        if (!file_.isDeclarationFile && file_.externalModuleIndicator && !awaitStatements_.empty()) {
            reparseTopLevelAwait(n);
            setExternalModuleIndicator();
        }
    }
    finishNodeAt(n, 0, std::uint32_t(text_.size()));
    if (isJson)
        return;
    collectExternalModuleReferences();
    if (isJS) {
        // (A file that is a module by its name or by an option can still be a CommonJS module.)
        if (!file_.externalModuleIndicator || file_.externalModuleIndicator == n)
            file_.commonJsModuleIndicator = commonJsIndicator_;
        for (Node* statement : n->list)
            collectJSSyntacticDiagnostics(statement);
        std::stable_sort(file_.jsSyntacticDiagnostics.begin(), file_.jsSyntacticDiagnostics.end(),
                         [](const Diagnostic& a, const Diagnostic& b) { return a.start < b.start; });
    }
}

void parseSourceFile(SourceFile& file, const CompilerOptions& options)
{
    Parser(file, options).parseSourceFile();
}

void parseLibraryFile(SourceFile& file, const CompilerOptions& options, const Parser::RunParts& run)
{
    Parser(file, options).parseSourceFile(&run);
}

// ---- comments at the top of the file ----

void Parser::processCommentPragmas()
{
    std::uint32_t p = 0;
    std::uint32_t size = 1;
    if (text_.substr(0, 2) == "#!")
        while (p < text_.size() && text_[p] != '\n')
            ++p;
    for (;;) {
        p = skipBlanksAndComments(text_, p, false, true);
        const std::string_view two = text_.substr(p, 2);
        if (two == "//") {
            const std::uint32_t start = p;
            while (p < text_.size() && !isLineBreak(decodeCharacter(text_, p, size)))
                p += size;
            extractPragma(start, p, false);
        } else if (two == "/*") {
            const std::size_t end = text_.find("*/", p + 2);
            const std::uint32_t stop = end == std::string_view::npos ? std::uint32_t(text_.size()) : std::uint32_t(end) + 2;
            extractPragma(p, stop, true);
            p = stop;
        } else {
            return;
        }
    }
}

/// "@ts-check" and "@ts-nocheck" of a line comment; "@jsx x" and its relatives of any comment.
void Parser::extractPragma(std::uint32_t pos, std::uint32_t end, bool multiLine)
{
    const std::string_view comment = text_.substr(pos, end - pos);
    const auto isBlank = [](char c) { return c == ' ' || c == '\t' || c == '\v' || c == '\f' || c == '\r'; };
    const auto lower = [](std::string_view s) {
        std::string out(s);
        for (char& c : out)
            c = char(std::tolower(static_cast<unsigned char>(c)));
        return out;
    };
    if (!multiLine) {
        std::size_t i = comment.substr(0, 3) == "///" ? 3 : 2;
        while (i < comment.size() && isBlank(comment[i]))
            ++i;
        if (i < comment.size() && comment[i] == '<' && comment.substr(0, 3) == "///") {
            extractReference(pos, end);
            return;
        }
        if (i >= comment.size() || comment[i] != '@')
            return;
        std::size_t e = ++i;
        while (e < comment.size() && !isBlank(comment[e]) && comment[e] != ':')
            ++e;
        const std::string name = lower(comment.substr(i, e - i));
        if (name == "ts-check" || name == "ts-nocheck")
            file_.checkJsDirective = name == "ts-check" ? 1 : -1;
        return;
    }
    // Each "@name value" of the lines of the comment.
    for (std::size_t at = comment.find('@'); at != std::string_view::npos; at = comment.find('@', at + 1)) {
        std::size_t e = at + 1;
        while (e < comment.size() && !isBlank(comment[e]) && comment[e] != '\n')
            ++e;
        const std::string name = lower(comment.substr(at + 1, e - at - 1));
        std::string* target = name == "jsx" ? &file_.jsxPragma
                              : name == "jsxfrag" ? &file_.jsxFragPragma
                              : name == "jsximportsource" ? &file_.jsxImportSourcePragma
                              : name == "jsxruntime" ? &file_.jsxRuntimePragma : nullptr;
        if (!target)
            continue;
        while (e < comment.size() && isBlank(comment[e]))
            ++e;
        std::size_t v = e;
        while (v < comment.size() && !isBlank(comment[v]) && comment[v] != '\n')
            ++v;
        std::string value(comment.substr(e, v - e));
        if (endsWith(value, "*/"))
            value.resize(value.size() - 2);
        // Of several factories the first counts, of the others the last.
        if (!value.empty() && (target->empty() || (target != &file_.jsxPragma && target != &file_.jsxFragPragma)))
            *target = value;
    }
}

/// /// <reference path="x" />, with types=, lib=, no-default-lib=, resolution-mode= and preserve=.
void Parser::extractReference(std::uint32_t pos, std::uint32_t end)
{
    const std::string_view comment = text_.substr(pos, end - pos);
    std::size_t i = comment.find('<') + 1;
    std::size_t e = i;
    while (e < comment.size() && !std::isspace(static_cast<unsigned char>(comment[e])))
        ++e;
    std::string name(comment.substr(i, e - i));
    for (char& c : name)
        c = char(std::tolower(static_cast<unsigned char>(c)));
    if (name != "reference" || e >= comment.size() || comment.find("/>", e) == std::string_view::npos)
        return;
    struct Argument
    {
        bool present = false;
        std::uint32_t pos = 0, end = 0;
        std::string_view value;
    };
    // name = "value" or 'value', the name in any case.
    const auto argument = [&](std::string_view wanted) {
        Argument a;
        for (std::size_t p = e; p + wanted.size() < comment.size(); ++p) {
            if (!std::isspace(static_cast<unsigned char>(comment[p])))
                continue;
            std::size_t q = p + 1;
            bool same = q + wanted.size() <= comment.size();
            for (std::size_t k = 0; same && k < wanted.size(); ++k)
                same = std::tolower(static_cast<unsigned char>(comment[q + k])) == wanted[k];
            if (!same)
                continue;
            q += wanted.size();
            const auto blanks = [&] {
                while (q < comment.size() && std::isspace(static_cast<unsigned char>(comment[q])))
                    ++q;
            };
            blanks();
            if (q >= comment.size() || comment[q] != '=')
                continue;
            ++q;
            blanks();
            if (q >= comment.size() || (comment[q] != '"' && comment[q] != '\''))
                continue;
            const std::size_t close = comment.find(comment[q], q + 1);
            if (close == std::string_view::npos)
                continue;
            a.present = true;
            a.pos = pos + std::uint32_t(q) + 1;
            a.end = pos + std::uint32_t(close);
            a.value = comment.substr(q + 1, close - q - 1);
            return a;
        }
        return a;
    };
    const Argument types = argument("types"), lib = argument("lib"), path = argument("path"), noDefaultLib = argument("no-default-lib"),
                   mode = argument("resolution-mode"), preserve = argument("preserve");
    const auto reference = [&](const Argument& a) {
        FileReference r;
        r.pos = a.pos;
        r.end = a.end;
        r.fileName = std::string(a.value);
        r.preserve = preserve.present && preserve.value == "true";
        return r;
    };
    if (noDefaultLib.present && noDefaultLib.value == "true") {
        file_.hasNoDefaultLib = true;
    } else if (types.present) {
        FileReference r = reference(types);
        if (mode.present) {
            if (mode.value == "import")
                r.resolutionMode = ModuleFormat::ESM;
            else if (mode.value == "require")
                r.resolutionMode = ModuleFormat::CommonJS;
            else
                parseErrorAt(mode.pos, mode.end, Diagnostics::resolution_mode_should_be_either_require_or_import);
        }
        file_.typeReferenceDirectives.push_back(std::move(r));
    } else if (lib.present) {
        file_.libReferenceDirectives.push_back(reference(lib));
    } else if (path.present) {
        file_.referencedFiles.push_back(reference(path));
    } else {
        parseErrorAt(pos, end, Diagnostics::Invalid_reference_directive_syntax);
    }
}

// ---- modules ----

void Parser::setExternalModuleIndicator()
{
    std::stable_sort(references_.begin(), references_.end(), [](const Node* a, const Node* b) { return a->pos < b->pos; });
    file_.externalModuleIndicator = nullptr;
    for (Node* n : file_.node->list) {
        if (n->kind == Kind::ImportDeclaration && (n->flags & NodeFlags::Reparsed))
            continue;  // (an "@import" makes no module)
        if ((n->modifierFlags & ModifierFlags::Export) || n->kind == Kind::ImportDeclaration || n->kind == Kind::ExportAssignment ||
            n->kind == Kind::ExportDeclaration ||
            (n->kind == Kind::ImportEqualsDeclaration && n->type->kind == Kind::ExternalModuleReference)) {
            file_.externalModuleIndicator = n;
            return;
        }
    }
    const auto first = [&](auto&& test) {
        for (Node* n : references_)
            if (test(n))
                return n;
        return static_cast<Node*>(nullptr);
    };
    file_.externalModuleIndicator = first([](const Node* n) { return n->kind == Kind::MetaProperty && str(n->name->text) == "meta"; });
    if (file_.externalModuleIndicator || file_.isDeclarationFile)
        return;
    const ModuleDetectionKind detection = getEmitModuleDetectionKind(options_);
    if (detection == ModuleDetectionKind::Legacy)
        return;
    bool force = detection == ModuleDetectionKind::Force;
    if (!force) {
        if (options_.jsx == JsxEmit::ReactJSX || options_.jsx == JsxEmit::ReactJSXDev)
            file_.externalModuleIndicator = first([](const Node* n) {
                return n->kind == Kind::JsxOpeningElement || n->kind == Kind::JsxSelfClosingElement || n->kind == Kind::JsxOpeningFragment;
            });
        if (file_.externalModuleIndicator)
            return;
        // isFileForcedToBeModuleByFormat
        const std::string& name = file_.fileName;
        const ModuleKind module = getEmitModuleKind(options_);
        const bool nodeModule = module >= ModuleKind::Node16 && module <= ModuleKind::NodeNext;
        force = endsWith(name, ".cjs") || endsWith(name, ".cts") || endsWith(name, ".mjs") || endsWith(name, ".mts") ||
                (file_.impliedNodeFormat == ModuleFormat::ESM && (nodeModule || file_.packageJsonType == "module"));
    }
    if (force)
        file_.externalModuleIndicator = file_.node;
}

namespace {

/// "module.exports", or "exports" alone.
bool isExportsOfModule(const Node* n, bool allowExports) noexcept
{
    if (n->kind == Kind::Identifier)
        return allowExports && str(n->text) == "exports";
    const Node* name = n->kind == Kind::PropertyAccessExpression  ? n->name
                       : n->kind == Kind::ElementAccessExpression ? n->initializer : static_cast<Node*>(nullptr);
    return name && str(name->text) == "exports" && n->expression->kind == Kind::Identifier && str(n->expression->text) == "module" &&
           (n->kind == Kind::PropertyAccessExpression || name->kind == Kind::StringLiteral || name->kind == Kind::NoSubstitutionTemplateLiteral);
}

bool isStringLiteralKind(const Node* n) noexcept
{
    return n && (n->kind == Kind::StringLiteral || n->kind == Kind::NoSubstitutionTemplateLiteral);
}

/// The specifier of an import or export declaration, of "import x = require('x')".
Node* moduleSpecifierOf(const Node* n) noexcept
{
    if (n->kind == Kind::ImportDeclaration || n->kind == Kind::ExportDeclaration)
        return n->expression;
    if (n->kind == Kind::ImportEqualsDeclaration && n->type->kind == Kind::ExternalModuleReference)
        return n->type->expression;
    return nullptr;
}

bool isRelativeModuleName(std::string_view name) noexcept
{
    return name == "." || name == ".." || name.substr(0, 2) == "./" || name.substr(0, 3) == "../" || name.substr(0, 1) == "/" ||
           name.substr(0, 2) == ".\\" || name.substr(0, 3) == "..\\" ||
           (name.size() > 2 && std::isalpha(static_cast<unsigned char>(name[0])) && name[1] == ':' && (name[2] == '/' || name[2] == '\\'));
}

}  // namespace

/// require("x"), module.exports = x, exports.x = y, Object.defineProperty(exports, "x", y)
bool Parser::isCommonJsIndicator(const Node* n) noexcept
{
    if (n->kind == Kind::CallExpression) {
        const Node* callee = n->expression;
        if (callee->kind == Kind::Identifier)
            return n->list.size() == 1 && str(callee->text) == "require" && isStringLiteralKind(n->list[0]);
        return n->list.size() == 3 && callee->kind == Kind::PropertyAccessExpression && str(callee->name->text) == "defineProperty" &&
               callee->expression->kind == Kind::Identifier && str(callee->expression->text) == "Object" &&
               isExportsOfModule(n->list[0], true) && (isStringLiteralKind(n->list[1]) || n->list[1]->kind == Kind::NumericLiteral);
    }
    const Node* left = n->expression;
    if (n->token->kind != Kind::EqualsToken)
        return false;
    if (isExportsOfModule(left, false))
        return true;
    if (left->kind == Kind::PropertyAccessExpression)
        return left->name->kind == Kind::Identifier && isExportsOfModule(left->expression, true);
    return left->kind == Kind::ElementAccessExpression && isExportsOfModule(left->expression, true) &&
           (isStringLiteralKind(left->initializer) || left->initializer->kind == Kind::NumericLiteral);
}

void Parser::collectModuleReferences(Node* n, bool inAmbientModule)
{
    if (n->kind == Kind::ImportDeclaration || n->kind == Kind::ExportDeclaration || n->kind == Kind::ImportEqualsDeclaration) {
        Node* specifier = moduleSpecifierOf(n);
        // In "declare module" a relative name means nothing.
        if (specifier && specifier->kind == Kind::StringLiteral && !str(specifier->text).empty() &&
            (!inAmbientModule || !isRelativeModuleName(str(specifier->text)))) {
            file_.imports.push_back(specifier);
            if (!file_.isDeclarationFile && str(specifier->text).substr(0, 5) == "node:")
                file_.usesUriStyleNodeCoreModules = true;
        }
        return;
    }
    if (n->kind != Kind::ModuleDeclaration)
        return;
    const bool isGlobal = (n->flags & NodeFlags::GlobalAugmentation) != 0;
    if ((n->name->kind != Kind::StringLiteral && !isGlobal) ||
        !(inAmbientModule || (n->modifierFlags & ModifierFlags::Ambient) || file_.isDeclarationFile))
        return;
    // In a module this adds to another one; in a script it declares one.
    if (file_.externalModuleIndicator || (inAmbientModule && !isRelativeModuleName(str(n->name->text)))) {
        file_.moduleAugmentations.push_back(n->name);
    } else if (!inAmbientModule) {
        file_.ambientModuleNames.push_back(n->name->text);
        if (n->body)
            for (Node* statement : n->body->list)
                collectModuleReferences(statement, true);
    }
}

void Parser::collectExternalModuleReferences()
{
    for (Node* n : file_.node->list)
        collectModuleReferences(n, false);
    for (Node* n : references_) {
        if (n->kind == Kind::ImportType) {
            if (n->expression->kind == Kind::LiteralType && n->expression->expression->kind == Kind::StringLiteral)
                file_.imports.push_back(n->expression->expression);
        } else if (n->kind == Kind::CallExpression) {
            const bool isRequire = n->expression->kind == Kind::Identifier;
            if (!n->list.empty() && isStringLiteralKind(n->list[0]) && (!isRequire || n->list.size() == 1))
                file_.imports.push_back(n->list[0]);
        }
    }
}

}  // namespace tsc
}  // namespace internal
}  // namespace script
