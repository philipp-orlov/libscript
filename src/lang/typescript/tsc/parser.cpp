// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The parser, first part: tokens, lists, names, types, expressions and JSX. See parser.hpp; statements and what belongs to
// the file as a whole are in parser_statements.cpp.
#include "script/internal/tsc/parser.hpp"

#include <algorithm>

#include "script/internal/tsc/utilities.hpp"

namespace script {
namespace internal {
namespace tsc {

thread_local std::vector<Parser::CachedAtom> Parser::spareAtoms_;

Parser::Parser(SourceFile& file, const CompilerOptions& options)
    : file_(file), options_(options), arena_(file.arena), text_(file.text), scanner_(file.text, file.arena, onScanError, this)
{
    // Right-size the file's initial arena block from its text size (avoids 64 KiB floor on tiny lib.*.d.ts files).
    const std::size_t est = std::clamp<std::size_t>(file.text.size() * 12 + 1024, 4 * 1024, 64 * 1024);
    file.arena.setFirstBlock((est + 4095) & ~std::size_t(4095));
    if (spareAtoms_.empty()) {
        atoms_.assign(1024, CachedAtom{});
    } else {
        atoms_.swap(spareAtoms_);
        std::fill(atoms_.begin(), atoms_.end(), CachedAtom{});
    }
    stack_.reserve(1024);
    SourceFile::spareNodes.assign(1, nullptr);
    file_.nodes.swap(SourceFile::spareNodes);
    file_.nodes.reserve(file.text.size() / 8);
}

Parser::~Parser()
{
    if (atoms_.capacity() <= 16384)
        spareAtoms_.swap(atoms_);
}

// ------------------------------------------------------------------ tokens ---

Parser::Mark Parser::mark() const
{
    return Mark{scanner_.state(), token_, contextFlags_, file_.nodes.size(), file_.parseDiagnostics.size(), references_.size(),
                jsDocStatements_.size(), file_.bindDiagnostics.size(), commonJsIndicator_, hasParseError_,
                statementHasAwaitIdentifier_};
}

void Parser::rewind(const Mark& m)
{
    scanner_.restore(m.scanner);
    token_ = m.token;
    contextFlags_ = m.contextFlags;
    file_.nodes.resize(m.nodes);
    file_.parseDiagnostics.resize(m.diagnostics);
    references_.resize(m.references);
    jsDocStatements_.resize(m.jsDocs);
    file_.bindDiagnostics.resize(m.jsDocDiagnostics);
    commonJsIndicator_ = m.commonJsIndicator;
    hasParseError_ = m.hasParseError;
    statementHasAwaitIdentifier_ = m.hasAwaitIdentifier;
}

Kind Parser::nextToken()
{
    if (token_ >= Kind::FirstKeyword && token_ <= Kind::LastKeyword &&
        (scanner_.tokenFlags() & (TokenFlags::UnicodeEscape | TokenFlags::ExtendedUnicodeEscape)))
        parseErrorAt(scanner_.tokenStart(), scanner_.tokenEnd(), Diagnostics::Keywords_cannot_contain_escape_characters);
    return nextTokenWithoutCheck();
}

Parser::JSDocInfo Parser::jsDocInfo() const noexcept
{
    JSDocInfo info;
    const Scanner::State& s = scanner_.state();
    if (s.tokenFlags & TokenFlags::PrecedingJSDocComment) {
        info.has = true;
        info.start = s.jsDocStart;
        info.end = s.jsDocEnd;
        info.fullStart = s.fullStart;
        info.deprecated = (s.tokenFlags & TokenFlags::PrecedingJSDocWithDeprecated) != 0;
    }
    return info;
}

// ------------------------------------------------------------------ errors ---

void Parser::onScanError(void* parser, const Message& message, std::uint32_t pos, std::uint32_t length, std::string_view argument)
{
    static_cast<Parser*>(parser)->parseErrorAt(pos, pos + length, message, argument);
}

/// Null when there is an error at that place already: the first one is the one that says something.
Diagnostic* Parser::parseErrorAt(std::uint32_t start, std::uint32_t end, const Message& message, std::string_view argument)
{
    std::vector<Diagnostic>& list = file_.parseDiagnostics;
    hasParseError_ = true;
    if (!list.empty() && list.back().start == start)
        return nullptr;
    Diagnostic d;
    d.file = &file_;
    d.start = start;
    d.length = end > start ? end - start : 0;
    d.code = message.code;
    d.category = message.category;
    d.messageText = formatMessage(message, {std::string(argument)});
    list.push_back(std::move(d));
    return &list.back();
}

Diagnostic* Parser::parseErrorAtCurrentToken(const Message& message, std::string_view argument)
{
    return parseErrorAt(scanner_.tokenStart(), scanner_.tokenEnd(), message, argument);
}

/// "The parser expected to find a '}' to match the '{' token here."
void Parser::addMatchingBracketInfo(Diagnostic* d, Kind open, Kind close, std::uint32_t openPosition)
{
    if (!d)
        return;
    const Message& message = Diagnostics::The_parser_expected_to_find_a_1_to_match_the_0_token_here;
    Diagnostic related;
    related.file = &file_;
    related.start = openPosition;
    related.length = 1;
    related.code = message.code;
    related.category = message.category;
    related.messageText = formatMessage(message, {tokenToString(open), tokenToString(close)});
    d->relatedInformation.push_back(std::move(related));
}

namespace {

/// Every keyword of more than two letters, in the order of the alphabet.
const std::vector<std::string_view>& viableKeywordSuggestions()
{
    static const std::vector<std::string_view> list = [] {
        std::vector<std::string_view> all;
        for (auto k = std::size_t(Kind::FirstKeyword); k <= std::size_t(Kind::LastKeyword); ++k)
            if (std::strlen(keywordText(Kind(k))) > 2)
                all.push_back(keywordText(Kind(k)));
        std::sort(all.begin(), all.end());
        return all;
    }();
    return list;
}

/// "constx" as "const x".
std::string getSpaceSuggestion(std::string_view text)
{
    std::size_t longest = 0;  // ("assertstype" is "asserts type", not "assert stype")
    for (const std::string_view keyword : viableKeywordSuggestions())
        if (text.size() > keyword.size() + 2 && text.substr(0, keyword.size()) == keyword)
            longest = std::max(longest, keyword.size());
    return longest ? std::string(text.substr(0, longest)) + " " + std::string(text.substr(longest)) : std::string();
}

}  // namespace

void Parser::parseErrorForMissingSemicolonAfter(const Node* node)
{
    // A template where only a string is allowed: "module `M1` {".
    if (node->kind == Kind::TaggedTemplateExpression) {
        parseErrorAtNode(node->body, Diagnostics::Module_declaration_names_may_only_use_or_quoted_strings);
        return;
    }
    const std::string_view text = node->kind == Kind::Identifier ? str(node->text) : std::string_view();
    if (text.empty()) {
        parseErrorAtCurrentToken(Diagnostics::_0_expected, ";");
        return;
    }
    // Some words say what was meant.
    if (text == "const" || text == "let" || text == "var") {
        parseErrorAtNode(node, Diagnostics::Variable_declaration_not_allowed_at_this_location);
        return;
    }
    if (text == "declare")
        return;  // what follows has its own error
    if (text == "interface") {
        parseErrorForInvalidName(Diagnostics::Interface_name_cannot_be_0, Diagnostics::Interface_must_be_given_a_name, Kind::OpenBraceToken);
        return;
    }
    if (text == "is") {
        parseErrorAt(node->pos, scanner_.tokenStart(),
                     Diagnostics::A_type_predicate_is_only_allowed_in_return_type_position_for_functions_and_methods);
        return;
    }
    if (text == "module" || text == "namespace") {
        parseErrorForInvalidName(Diagnostics::Namespace_name_cannot_be_0, Diagnostics::Namespace_must_be_given_a_name, Kind::OpenBraceToken);
        return;
    }
    if (text == "type") {
        parseErrorForInvalidName(Diagnostics::Type_alias_name_cannot_be_0, Diagnostics::Type_alias_must_be_given_a_name, Kind::EqualsToken);
        return;
    }
    // A misspelled keyword, or one without a space after it.
    const std::vector<std::string_view>& keywords = viableKeywordSuggestions();
    const int best = getSpellingSuggestion(text, keywords.size(), [&](std::size_t i) { return keywords[i]; });
    const std::string suggestion = best >= 0 ? std::string(keywords[std::size_t(best)]) : getSpaceSuggestion(text);
    if (!suggestion.empty()) {
        parseErrorAtNode(node, Diagnostics::Unknown_keyword_or_identifier_Did_you_mean_0, suggestion);
        return;
    }
    if (token_ == Kind::Unknown)
        return;  // the scanner reported it
    parseErrorAtNode(node, Diagnostics::Unexpected_keyword_or_identifier);
}

void Parser::parseErrorForInvalidName(const Message& nameDiagnostic, const Message& blankDiagnostic, Kind tokenIfBlankName)
{
    if (token_ == tokenIfBlankName)
        parseErrorAtCurrentToken(blankDiagnostic);
    else
        parseErrorAtCurrentToken(nameDiagnostic, scanner_.tokenValue());
}

void Parser::parseSemicolonAfterPropertyName(const Node* name, const Node* type, const Node* initializer)
{
    if (token_ == Kind::AtToken && !hasPrecedingLineBreak()) {
        parseErrorAtCurrentToken(Diagnostics::Decorators_must_precede_the_name_and_all_keywords_of_property_declarations);
        return;
    }
    if (token_ == Kind::OpenParenToken) {
        parseErrorAtCurrentToken(Diagnostics::Cannot_start_a_function_call_in_a_type_annotation);
        nextToken();
        return;
    }
    if (type && !canParseSemicolon()) {
        if (initializer)
            parseErrorAtCurrentToken(Diagnostics::_0_expected, ";");
        else
            parseErrorAtCurrentToken(Diagnostics::Expected_for_property_initializer);
        return;
    }
    if (tryParseSemicolon())
        return;
    if (initializer) {
        parseErrorAtCurrentToken(Diagnostics::_0_expected, ";");
        return;
    }
    parseErrorForMissingSemicolonAfter(name);
}

// ------------------------------------------------------------------ nodes ---

Node* Parser::make(Kind kind)
{
    Node* n = Node::make(arena_, kind);
    n->id = std::uint32_t(file_.nodes.size());
    file_.nodes.push_back(n);
    return n;
}

void Parser::adopt(Node* parent, Node* child) noexcept
{
    if (child) {
        child->parent = parent;
        parent->flags |= child->flags & NodeFlags::ThisNodeOrAnySubNodesHasError;
    }
}

void Parser::adoptAll(Node* n) noexcept
{
    adopt(n, n->name);
    adopt(n, n->expression);
    adopt(n, n->type);
    adopt(n, n->initializer);
    adopt(n, n->body);
    adopt(n, n->token);
    for (Node* child : n->list)
        adopt(n, child);
    for (Node* child : n->typeParameters)
        adopt(n, child);
    for (Node* child : n->modifiers)
        adopt(n, child);
}

Node* Parser::finishNodeAt(Node* n, std::uint32_t pos, std::uint32_t end)
{
    n->pos = std::min(pos, end);  // (a node without a token is empty)
    n->end = end;
    n->flags |= contextFlags_;
    adoptAll(n);
    if (hasParseError_) {
        hasParseError_ = false;
        n->flags |= NodeFlags::ThisNodeHasError | NodeFlags::ThisNodeOrAnySubNodesHasError;
    }
    return n;
}

NodeExt& Parser::ext(Node* n)
{
    if (!n->ext)
        n->ext = arena_.make<NodeExt>();
    return *n->ext;
}

void Parser::setModifiers(Node* n, NodeList modifiers) noexcept
{
    n->modifiers = modifiers;
    for (const Node* m : modifiers)
        n->modifierFlags |= modifierToFlag(m->kind);
}

NodeList Parser::makeList(std::size_t base, std::uint32_t pos, std::uint32_t end, bool hasTrailingComma)
{
    NodeArray* a = arena_.make<NodeArray>();
    a->count = std::uint32_t(stack_.size() - base);
    if (a->count) {
        a->data = static_cast<Node**>(arena_.take(a->count * sizeof(Node*), alignof(Node*)));
        std::memcpy(a->data, stack_.data() + base, a->count * sizeof(Node*));
    }
    stack_.resize(base);
    a->pos = pos;
    a->endPos = end;
    a->hasTrailingComma = hasTrailingComma;
    return NodeList{a};
}

NodeList Parser::createMissingList()
{
    const NodeList list = makeList(stack_.size(), scanner_.tokenFullStart(), scanner_.tokenFullStart());
    list.p->isMissingList = true;
    return list;
}

/// "intern", asked once for each name of the file.
Atom Parser::atom(std::string_view text)
{
    std::uint64_t hash = text.size() * base::kGoldenRatio64;
    const char* p = text.data();
    std::size_t n = text.size();
    for (; n >= 8; p += 8, n -= 8) {
        std::uint64_t part;
        std::memcpy(&part, p, 8);
        hash = (hash ^ part) * 0xBF58476D1CE4E5B9ull;
        hash ^= hash >> 29;
    }
    std::uint64_t rest = 0;
    for (std::size_t i = 0; i < n; ++i)
        rest = rest << 8 | static_cast<unsigned char>(p[i]);
    hash = (hash ^ rest) * 0x94D049BB133111EBull;
    hash ^= hash >> 31;
    for (std::size_t i = hash & (atoms_.size() - 1);; i = (i + 1) & (atoms_.size() - 1)) {
        CachedAtom& slot = atoms_[i];
        if (!slot.atom) {
            slot.hash = hash;
            const Atom made = slot.atom = intern(text);
            if (++atomCount_ * 2 > atoms_.size()) {
                std::vector<CachedAtom> old(atoms_.size() * 2);
                old.swap(atoms_);
                for (const CachedAtom& a : old)
                    if (a.atom) {
                        std::size_t j = a.hash & (atoms_.size() - 1);
                        while (atoms_[j].atom)
                            j = (j + 1) & (atoms_.size() - 1);
                        atoms_[j] = a;
                    }
            }
            return made;
        }
        if (slot.hash == hash && slot.atom->text == text)
            return slot.atom;
    }
}

Node* Parser::makeIdentifier(std::string_view text, std::uint32_t pos, std::uint32_t end)
{
    Node* n = make(Kind::Identifier);
    n->text = atom(text);
    return finishNodeAt(n, pos, end);
}

Node* Parser::createIdentifier(bool isIdentifier, Msg message, Msg privateIdentifierMessage)
{
    if (isIdentifier) {
        const std::uint32_t pos = nodePos();
        Node* n = make(Kind::Identifier);
        n->text = atom(scanner_.tokenValue());
        if (scanner_.tokenFlags() & TokenFlags::ExtendedUnicodeEscape)
            n->flags |= NodeFlags::HasExtendedUnicodeEscape;
        if (token_ == Kind::AwaitKeyword)
            statementHasAwaitIdentifier_ = true;
        nextTokenWithoutCheck();
        return finishNode(n, pos);
    }
    if (token_ == Kind::PrivateIdentifier) {
        parseErrorAtCurrentToken(privateIdentifierMessage ? *privateIdentifierMessage
                                                          : Diagnostics::Private_identifiers_are_not_allowed_outside_class_bodies);
        return createIdentifier(true);
    }
    if (token_ == Kind::Unknown) {
        const Mark m = mark();
        if (scanner_.reScanInvalidIdentifier() == Kind::Identifier) {
            token_ = Kind::Identifier;
            return createIdentifier(true);
        }
        rewind(m);
    }
    // Only for the end of the file the error is where the last token ended.
    const bool reportAtCurrentPosition = token_ == Kind::EndOfFileToken;
    const bool isReservedWord = token_ >= Kind::FirstReservedWord && token_ <= Kind::LastReservedWord;
    const std::string_view text = scanner_.tokenText();
    if (!message)
        message = isReservedWord ? &Diagnostics::Identifier_expected_0_is_a_reserved_word_that_cannot_be_used_here
                                 : &Diagnostics::Identifier_expected;
    return createMissingNode(Kind::Identifier, reportAtCurrentPosition, message, text);
}

Node* Parser::createMissingNode(Kind kind, bool reportAtCurrentPosition, Msg message, std::string_view argument)
{
    if (reportAtCurrentPosition)
        parseErrorAt(scanner_.tokenFullStart(), scanner_.tokenFullStart(), *message, argument);
    else if (message)
        parseErrorAtCurrentToken(*message, argument);
    Node* n = make(kind);
    n->text = atom({});
    return finishNode(n, scanner_.tokenFullStart());
}

// ------------------------------------------------------------------ expecting tokens ---

bool Parser::parseExpected(Kind kind, Msg message, bool shouldAdvance)
{
    if (token_ == kind) {
        if (shouldAdvance)
            nextToken();
        return true;
    }
    if (message)
        parseErrorAtCurrentToken(*message);
    else
        parseErrorAtCurrentToken(Diagnostics::_0_expected, tokenToString(kind));
    return false;
}

void Parser::parseExpectedMatchingBrackets(Kind open, Kind close, bool openParsed, std::uint32_t openPosition)
{
    if (token_ == close) {
        nextToken();
        return;
    }
    Diagnostic* last = parseErrorAtCurrentToken(Diagnostics::_0_expected, tokenToString(close));
    if (openParsed)
        addMatchingBracketInfo(last, open, close, openPosition);
}

bool Parser::parseOptional(Kind kind)
{
    if (token_ != kind)
        return false;
    nextToken();
    return true;
}

Node* Parser::parseTokenNode()
{
    const std::uint32_t pos = nodePos();
    Node* n = make(token_);
    nextToken();
    return finishNode(n, pos);
}

Node* Parser::parseOptionalToken(Kind kind)
{
    return token_ == kind ? parseTokenNode() : nullptr;
}

Node* Parser::parseExpectedToken(Kind kind, Msg message, std::string_view argument)
{
    if (Node* n = parseOptionalToken(kind))
        return n;
    return createMissingNode(kind, false, message ? message : &Diagnostics::_0_expected,
                             argument.empty() ? std::string_view(tokenToString(kind)) : argument);
}

bool Parser::canParseSemicolon() const noexcept
{
    return token_ == Kind::SemicolonToken || token_ == Kind::CloseBraceToken || token_ == Kind::EndOfFileToken || hasPrecedingLineBreak();
}

bool Parser::tryParseSemicolon()
{
    if (!canParseSemicolon())
        return false;
    if (token_ == Kind::SemicolonToken)
        nextToken();
    return true;
}

void Parser::parseSemicolon()
{
    if (!tryParseSemicolon())
        parseExpected(Kind::SemicolonToken);
}

// ------------------------------------------------------------------ lists ---

bool Parser::isListElement(ParsingContext kind, bool inErrorRecovery)
{
    switch (kind) {
        case ParsingContext::SourceElements: case ParsingContext::BlockStatements: case ParsingContext::SwitchClauseStatements:
            // While recovering, a semicolon starts no statement: "class C { public foo; bar(" would else end the class.
            return !(token_ == Kind::SemicolonToken && inErrorRecovery) && isStartOfStatement();
        case ParsingContext::SwitchClauses: return token_ == Kind::CaseKeyword || token_ == Kind::DefaultKeyword;
        case ParsingContext::TypeMembers: return lookAhead(&Parser::isTypeMemberStart);
        case ParsingContext::ClassMembers:
            // A semicolon is a member too, but not while recovering: it may end the statement the list is in.
            return lookAhead(&Parser::isClassMemberStart) || (token_ == Kind::SemicolonToken && !inErrorRecovery);
        case ParsingContext::EnumMembers: return token_ == Kind::OpenBracketToken || isLiteralPropertyName();
        case ParsingContext::ObjectLiteralMembers:
            return token_ == Kind::OpenBracketToken || token_ == Kind::AsteriskToken || token_ == Kind::DotDotDotToken ||
                   token_ == Kind::DotToken || isLiteralPropertyName();  // ("." because "..." may be half written)
        case ParsingContext::RestProperties: return isLiteralPropertyName();
        case ParsingContext::ObjectBindingElements:
            return token_ == Kind::OpenBracketToken || token_ == Kind::DotDotDotToken || isLiteralPropertyName();
        case ParsingContext::ImportAttributes: return isImportAttributeName();
        case ParsingContext::HeritageClauseElement:
            // "{" is a type only when it does not look like the start of the body.
            if (token_ == Kind::OpenBraceToken)
                return lookAhead(&Parser::isValidHeritageClauseObjectLiteral);
            if (!inErrorRecovery)
                return isStartOfLeftHandSideExpression() && !isHeritageClauseExtendsOrImplementsKeyword();
            // While recovering only a name counts, so that the end of the list and the body are found again.
            return isIdentifier() && !isHeritageClauseExtendsOrImplementsKeyword();
        case ParsingContext::VariableDeclarations: return isBindingIdentifierOrPrivateIdentifierOrPattern();
        case ParsingContext::ArrayBindingElements:
            return token_ == Kind::CommaToken || token_ == Kind::DotDotDotToken || isBindingIdentifierOrPrivateIdentifierOrPattern();
        case ParsingContext::TypeParameters: return token_ == Kind::InKeyword || token_ == Kind::ConstKeyword || isIdentifier();
        case ParsingContext::ArrayLiteralMembers:
            if (token_ == Kind::CommaToken || token_ == Kind::DotToken)
                return true;
            return token_ == Kind::DotDotDotToken || isStartOfExpression();
        case ParsingContext::ArgumentExpressions: return token_ == Kind::DotDotDotToken || isStartOfExpression();
        case ParsingContext::Parameters: return isStartOfParameter(false);
        case ParsingContext::JSDocParameters: return isStartOfParameter(true);
        case ParsingContext::TypeArguments: case ParsingContext::TupleElementTypes:
            return token_ == Kind::CommaToken || isStartOfType();
        case ParsingContext::HeritageClauses: return isHeritageClause();
        case ParsingContext::ImportOrExportSpecifiers:
            // "import { } from 'x'" without the closing brace.
            if (token_ == Kind::FromKeyword && lookAhead([&] { return nextToken() == Kind::StringLiteral; }))
                return false;
            return token_ == Kind::StringLiteral || tokenIsIdentifierOrKeyword(token_);
        case ParsingContext::JsxAttributes: return tokenIsIdentifierOrKeyword(token_) || token_ == Kind::OpenBraceToken;
        case ParsingContext::JsxChildren: return true;
        case ParsingContext::Count: break;
    }
    return false;
}

bool Parser::isListTerminator(ParsingContext kind)
{
    if (token_ == Kind::EndOfFileToken)
        return true;  // the end of the file ends every list
    switch (kind) {
        case ParsingContext::BlockStatements: case ParsingContext::SwitchClauses: case ParsingContext::TypeMembers:
        case ParsingContext::ClassMembers: case ParsingContext::EnumMembers: case ParsingContext::ObjectLiteralMembers:
        case ParsingContext::ObjectBindingElements: case ParsingContext::ImportOrExportSpecifiers: case ParsingContext::ImportAttributes:
            return token_ == Kind::CloseBraceToken;
        case ParsingContext::SwitchClauseStatements:
            return token_ == Kind::CloseBraceToken || token_ == Kind::CaseKeyword || token_ == Kind::DefaultKeyword;
        case ParsingContext::HeritageClauseElement:
            return token_ == Kind::OpenBraceToken || token_ == Kind::ExtendsKeyword || token_ == Kind::ImplementsKeyword;
        case ParsingContext::VariableDeclarations:
            // Also at "in" and "of" (a for statement), and at "=>": "var v = f(x => ...".
            return canParseSemicolon() || token_ == Kind::InKeyword || token_ == Kind::OfKeyword || token_ == Kind::EqualsGreaterThanToken;
        case ParsingContext::TypeParameters:
            return token_ == Kind::GreaterThanToken || token_ == Kind::OpenParenToken || token_ == Kind::OpenBraceToken ||
                   token_ == Kind::ExtendsKeyword || token_ == Kind::ImplementsKeyword;
        case ParsingContext::ArgumentExpressions: return token_ == Kind::CloseParenToken || token_ == Kind::SemicolonToken;
        case ParsingContext::ArrayLiteralMembers: case ParsingContext::TupleElementTypes: case ParsingContext::ArrayBindingElements:
            return token_ == Kind::CloseBracketToken;
        case ParsingContext::JSDocParameters: case ParsingContext::Parameters: case ParsingContext::RestProperties:
            return token_ == Kind::CloseParenToken || token_ == Kind::CloseBracketToken;  // ("]" ends an index signature)
        case ParsingContext::TypeArguments: return token_ != Kind::CommaToken;
        case ParsingContext::HeritageClauses: return token_ == Kind::OpenBraceToken || token_ == Kind::CloseBraceToken;
        case ParsingContext::JsxAttributes: return token_ == Kind::GreaterThanToken || token_ == Kind::SlashToken;
        case ParsingContext::JsxChildren:
            return token_ == Kind::LessThanToken && lookAhead([&] { return nextToken() == Kind::SlashToken; });
        case ParsingContext::SourceElements: case ParsingContext::Count: break;
    }
    return false;
}

/// True when the token can go on with one of the lists that are being parsed.
bool Parser::isInSomeParsingContext()
{
    if (inJSDoc_)
        return true;
    for (unsigned kind = 0; kind < unsigned(ParsingContext::Count); ++kind)
        if ((parsingContext_ & (1u << kind)) && (isListElement(ParsingContext(kind), true) || isListTerminator(ParsingContext(kind))))
            return true;
    return false;
}

bool Parser::abortParsingListOrMoveToNextToken(ParsingContext kind)
{
    parsingContextErrors(kind);
    if (isInSomeParsingContext())
        return true;
    nextToken();
    return false;
}

void Parser::parsingContextErrors(ParsingContext kind)
{
    const bool keyword = token_ >= Kind::FirstKeyword && token_ <= Kind::LastKeyword;
    const auto report = [&](const Message& message) { parseErrorAtCurrentToken(message); };
    switch (kind) {
        case ParsingContext::SourceElements:
            if (token_ == Kind::DefaultKeyword)
                parseErrorAtCurrentToken(Diagnostics::_0_expected, "export");
            else
                report(Diagnostics::Declaration_or_statement_expected);
            return;
        case ParsingContext::BlockStatements: report(Diagnostics::Declaration_or_statement_expected); return;
        case ParsingContext::SwitchClauses: report(Diagnostics::case_or_default_expected); return;
        case ParsingContext::SwitchClauseStatements: report(Diagnostics::Statement_expected); return;
        case ParsingContext::RestProperties: case ParsingContext::TypeMembers: report(Diagnostics::Property_or_signature_expected); return;
        case ParsingContext::ClassMembers:
            report(Diagnostics::Unexpected_token_A_constructor_method_accessor_or_property_was_expected);
            return;
        case ParsingContext::EnumMembers: report(Diagnostics::Enum_member_expected); return;
        case ParsingContext::HeritageClauseElement: report(Diagnostics::Expression_expected); return;
        case ParsingContext::VariableDeclarations:
            if (keyword)
                parseErrorAtCurrentToken(Diagnostics::_0_is_not_allowed_as_a_variable_declaration_name, tokenToString(token_));
            else
                report(Diagnostics::Variable_declaration_expected);
            return;
        case ParsingContext::ObjectBindingElements: report(Diagnostics::Property_destructuring_pattern_expected); return;
        case ParsingContext::ArrayBindingElements: report(Diagnostics::Array_element_destructuring_pattern_expected); return;
        case ParsingContext::ArgumentExpressions: report(Diagnostics::Argument_expression_expected); return;
        case ParsingContext::ObjectLiteralMembers: report(Diagnostics::Property_assignment_expected); return;
        case ParsingContext::ArrayLiteralMembers: report(Diagnostics::Expression_or_comma_expected); return;
        case ParsingContext::Parameters:
            if (keyword)
                parseErrorAtCurrentToken(Diagnostics::_0_is_not_allowed_as_a_parameter_name, tokenToString(token_));
            else
                report(Diagnostics::Parameter_declaration_expected);
            return;
        case ParsingContext::JSDocParameters: report(Diagnostics::Parameter_declaration_expected); return;
        case ParsingContext::TypeParameters: report(Diagnostics::Type_parameter_declaration_expected); return;
        case ParsingContext::TypeArguments: report(Diagnostics::Type_argument_expected); return;
        case ParsingContext::TupleElementTypes: report(Diagnostics::Type_expected); return;
        case ParsingContext::HeritageClauses: report(Diagnostics::Unexpected_token_expected); return;
        case ParsingContext::ImportOrExportSpecifiers:
            if (token_ == Kind::FromKeyword)
                parseErrorAtCurrentToken(Diagnostics::_0_expected, "}");
            else
                report(Diagnostics::Identifier_expected);
            return;
        case ParsingContext::JsxAttributes: case ParsingContext::JsxChildren: report(Diagnostics::Identifier_expected); return;
        case ParsingContext::ImportAttributes: report(Diagnostics::Identifier_or_string_literal_expected); return;
        case ParsingContext::Count: return;
    }
}

// ------------------------------------------------------------------ names and literals ---

bool Parser::isIdentifier() const noexcept
{
    if (token_ == Kind::Identifier)
        return true;
    if (token_ == Kind::YieldKeyword && isInContext(NodeFlags::YieldContext))
        return false;  // a keyword in a generator
    if (token_ == Kind::AwaitKeyword && isInContext(NodeFlags::AwaitContext))
        return false;
    return token_ > Kind::LastReservedWord;
}

bool Parser::isLiteralPropertyName() const noexcept
{
    return tokenIsIdentifierOrKeyword(token_) || token_ == Kind::StringLiteral || token_ == Kind::NumericLiteral || token_ == Kind::BigIntLiteral;
}

bool Parser::isBindingIdentifierOrPrivateIdentifierOrPattern() const noexcept
{
    return token_ == Kind::OpenBraceToken || token_ == Kind::OpenBracketToken || token_ == Kind::PrivateIdentifier || isBindingIdentifier();
}

Node* Parser::parseIdentifierNameErrorOnUnicodeEscapeSequence()
{
    if (scanner_.tokenFlags() & (TokenFlags::UnicodeEscape | TokenFlags::ExtendedUnicodeEscape))
        parseErrorAtCurrentToken(Diagnostics::Unicode_escape_sequence_cannot_appear_here);
    return createIdentifier(tokenIsIdentifierOrKeyword(token_));
}

Node* Parser::parsePrivateIdentifier()
{
    const std::uint32_t pos = nodePos();
    Node* n = make(Kind::PrivateIdentifier);
    n->text = atom(scanner_.tokenValue());
    nextToken();
    return finishNode(n, pos);
}

Node* Parser::parsePropertyName()
{
    switch (token_) {
        case Kind::StringLiteral: case Kind::NumericLiteral: case Kind::BigIntLiteral: return parseLiteralNode();
        case Kind::OpenBracketToken: return withAwaitAsName([&] { return parseComputedPropertyName(); });
        case Kind::PrivateIdentifier: return parsePrivateIdentifier();
        default: return withAwaitAsName([&] { return parseIdentifierName(); });
    }
}

Node* Parser::parseComputedPropertyName()
{
    // The grammar has only an assignment expression here; a comma is an error of the checker.
    const std::uint32_t pos = nodePos();
    Node* n = make(Kind::ComputedPropertyName);
    parseExpected(Kind::OpenBracketToken);
    n->expression = allowInAnd(&Parser::parseExpression);
    parseExpected(Kind::CloseBracketToken);
    return finishNode(n, pos);
}

/// The token as a literal: a string, a number, a regular expression, a part of a template.
Node* Parser::parseLiteralNode()
{
    const std::uint32_t pos = nodePos();
    Node* n = make(token_);
    n->text = atom(scanner_.tokenValue());
    const std::uint32_t tokenFlags = scanner_.tokenFlags();
    if (tokenFlags & TokenFlags::SingleQuote)
        n->flags |= NodeFlags::SingleQuote;
    if (tokenFlags & TokenFlags::ExtendedUnicodeEscape)
        n->flags |= NodeFlags::HasExtendedUnicodeEscape;
    constexpr std::uint32_t kKept = TokenFlags::Unterminated | TokenFlags::ExtendedUnicodeEscape | TokenFlags::Scientific | TokenFlags::Octal |
                                    TokenFlags::WithSpecifier | TokenFlags::ContainsSeparator | TokenFlags::UnicodeEscape |
                                    TokenFlags::ContainsInvalidEscape | TokenFlags::HexEscape | TokenFlags::ContainsLeadingZero |
                                    TokenFlags::ContainsInvalidSeparator;
    if (tokenFlags & kKept)
        ext(n).tokenFlags = tokenFlags & kKept;
    if (token_ >= Kind::NoSubstitutionTemplateLiteral && token_ <= Kind::TemplateTail) {
        // The raw text is what is between the marks.
        std::string_view raw = scanner_.tokenText();
        raw.remove_prefix(raw.empty() ? 0 : 1);
        if (!(tokenFlags & TokenFlags::Unterminated))
            raw.remove_suffix(token_ == Kind::TemplateHead || token_ == Kind::TemplateMiddle ? 2 : 1);
        ext(n).rawText = raw;
    }
    nextToken();
    return finishNode(n, pos);
}

/// Of an expression, or (with "isType") of a type.
Node* Parser::parseTemplateSpan(bool isTaggedTemplate, bool isType)
{
    const std::uint32_t pos = nodePos();
    Node* n = make(isType ? Kind::TemplateLiteralTypeSpan : Kind::TemplateSpan);
    if (isType)
        n->type = parseType();
    else
        n->expression = allowInAnd(&Parser::parseExpression);
    if (token_ == Kind::CloseBraceToken) {
        token_ = scanner_.reScanTemplateToken(isTaggedTemplate);
        n->name = parseLiteralNode();
    } else {
        n->name = parseExpectedToken(Kind::TemplateTail, &Diagnostics::_0_expected, "}");
    }
    return finishNode(n, pos);
}

Node* Parser::parseTemplateExpression(bool isTaggedTemplate)
{
    const std::uint32_t pos = nodePos();
    Node* n = make(Kind::TemplateExpression);
    if (!isTaggedTemplate && (scanner_.tokenFlags() & TokenFlags::IsInvalid))
        token_ = scanner_.reScanTemplateToken(false);
    n->expression = parseLiteralNode();
    const std::size_t base = stack_.size();
    const std::uint32_t listPos = scanner_.tokenFullStart();
    Node* span;
    do {
        span = parseTemplateSpan(isTaggedTemplate, false);
        stack_.push_back(span);
    } while (span->name->kind == Kind::TemplateMiddle);
    n->list = makeList(base, listPos, scanner_.tokenFullStart());
    return finishNode(n, pos);
}

Node* Parser::parseEntityName(bool allowReservedWords, Msg message, bool allowPrivateIdentifiers)
{
    const std::uint32_t pos = nodePos();
    Node* entity = allowReservedWords ? parseIdentifierName(message) : parseIdentifier(message);
    while (parseOptional(Kind::DotToken)) {
        if (token_ == Kind::LessThanToken)
            break;  // "Array.<string>" of JSDoc: the checker reports it
        Node* n = make(Kind::QualifiedName);
        n->expression = entity;
        n->name = parseRightSideOfDot(allowReservedWords, allowPrivateIdentifiers, true);
        entity = finishNode(n, pos);
    }
    return entity;
}

Node* Parser::parseRightSideOfDot(bool allowIdentifierNames, bool allowPrivateIdentifiers, bool allowUnicodeEscapeSequenceInIdentifierName)
{
    // A keyword is a name here, but on the next line it more likely starts another statement, as in
    //      foo.
    //      while (x) ...
    // unless one more word follows it on that line.
    if (hasPrecedingLineBreak() && tokenIsIdentifierOrKeyword(token_)) {
        const bool matchesPattern = lookAhead([&] {
            nextToken();
            return tokenIsIdentifierOrKeyword(token_) && !hasPrecedingLineBreak();
        });
        // The error is right after the dot, not at the next token.
        if (matchesPattern)
            return createMissingNode(Kind::Identifier, true, &Diagnostics::Identifier_expected);
    }
    if (token_ == Kind::PrivateIdentifier) {
        Node* n = parsePrivateIdentifier();
        return allowPrivateIdentifiers ? n : createMissingNode(Kind::Identifier, true, &Diagnostics::Identifier_expected);
    }
    if (allowIdentifierNames)
        return allowUnicodeEscapeSequenceInIdentifierName ? parseIdentifierName() : parseIdentifierNameErrorOnUnicodeEscapeSequence();
    return parseIdentifier();
}

Node* Parser::parseIdentifierOrPattern(Msg privateIdentifierMessage)
{
    if (token_ != Kind::OpenBracketToken && token_ != Kind::OpenBraceToken)
        return parseBindingIdentifier(privateIdentifierMessage);
    const bool isArray = token_ == Kind::OpenBracketToken;
    const std::uint32_t pos = nodePos();
    Node* n = make(isArray ? Kind::ArrayBindingPattern : Kind::ObjectBindingPattern);
    nextToken();
    n->list = allowInAnd([&] {
        return isArray ? parseDelimitedList(ParsingContext::ArrayBindingElements, [&] { return parseArrayBindingElement(); })
                       : parseDelimitedList(ParsingContext::ObjectBindingElements, [&] { return parseObjectBindingElement(); });
    });
    parseExpected(isArray ? Kind::CloseBracketToken : Kind::CloseBraceToken);
    return finishNode(n, pos);
}

Node* Parser::parseArrayBindingElement()
{
    const std::uint32_t pos = nodePos();
    if (token_ == Kind::CommaToken)
        return finishNode(make(Kind::OmittedExpression), pos);
    Node* n = make(Kind::BindingElement);
    n->token = parseOptionalToken(Kind::DotDotDotToken);
    n->name = parseIdentifierOrPattern();
    n->initializer = parseInitializer();
    return finishNode(n, pos);
}

Node* Parser::parseObjectBindingElement()
{
    const std::uint32_t pos = nodePos();
    Node* n = make(Kind::BindingElement);
    n->token = parseOptionalToken(Kind::DotDotDotToken);
    const bool tokenIsIdentifier = isBindingIdentifier();
    Node* propertyName = parsePropertyName();
    if (tokenIsIdentifier && token_ != Kind::ColonToken) {
        n->name = propertyName;
    } else {
        parseExpected(Kind::ColonToken);
        n->expression = propertyName;
        n->name = parseIdentifierOrPattern();
    }
    n->initializer = parseInitializer();
    return finishNode(n, pos);
}

// ------------------------------------------------------------------ modifiers ---

bool Parser::canFollowModifier() const noexcept
{
    return token_ == Kind::OpenBracketToken || token_ == Kind::OpenBraceToken || token_ == Kind::AsteriskToken ||
           token_ == Kind::DotDotDotToken || isLiteralPropertyName();
}

bool Parser::canFollowExportModifier()
{
    return token_ == Kind::AtToken ||
           (token_ != Kind::AsteriskToken && token_ != Kind::AsKeyword && token_ != Kind::OpenBraceToken && canFollowModifier());
}

bool Parser::nextTokenCanFollowExportModifier()
{
    nextToken();
    return canFollowExportModifier();
}

bool Parser::nextTokenIsOnSameLineAndCanFollowModifier()
{
    nextToken();
    return !hasPrecedingLineBreak() && canFollowModifier();
}

bool Parser::nextTokenCanFollowDefaultKeyword()
{
    nextToken();
    const auto nextOnSameLine = [&](Kind kind) { return lookAhead([&] { return nextToken() == kind && !hasPrecedingLineBreak(); }); };
    return token_ == Kind::ClassKeyword || token_ == Kind::FunctionKeyword || token_ == Kind::InterfaceKeyword || token_ == Kind::AtToken ||
           (token_ == Kind::AbstractKeyword && nextOnSameLine(Kind::ClassKeyword)) ||
           (token_ == Kind::AsyncKeyword && nextOnSameLine(Kind::FunctionKeyword));
}

bool Parser::nextTokenCanFollowModifier()
{
    switch (token_) {
        case Kind::ConstKeyword: return nextToken() == Kind::EnumKeyword;  // a modifier only of an enum
        case Kind::ExportKeyword:
            nextToken();
            if (token_ == Kind::DefaultKeyword)
                return lookAhead(&Parser::nextTokenCanFollowDefaultKeyword);
            if (token_ == Kind::TypeKeyword)
                return lookAhead(&Parser::nextTokenCanFollowExportModifier);
            return canFollowExportModifier();
        case Kind::DefaultKeyword: return nextTokenCanFollowDefaultKeyword();
        case Kind::StaticKeyword: nextToken(); return canFollowModifier();
        case Kind::GetKeyword: case Kind::SetKeyword: nextToken(); return token_ == Kind::OpenBracketToken || isLiteralPropertyName();
        default: return nextTokenIsOnSameLineAndCanFollowModifier();
    }
}

bool Parser::parseAnyContextualModifier()
{
    return isModifierKind(token_) && tryParse([&] { return nextTokenCanFollowModifier(); });
}

bool Parser::parseContextualModifier(Kind kind)
{
    return token_ == kind && tryParse([&] { return nextTokenCanFollowModifier(); });
}

Node* Parser::parseDecoratorExpression()
{
    if (isInContext(NodeFlags::AwaitContext) && token_ == Kind::AwaitKeyword) {
        // "@await" is not allowed here. Read it as a missing name and go on, or the rest goes off the rails.
        const std::uint32_t pos = nodePos();
        Node* awaitExpression = createIdentifier(false, &Diagnostics::Expression_expected);
        nextToken();
        Node* member = parseMemberExpressionRest(pos, awaitExpression, true);
        return parseCallExpressionRest(pos, member);
    }
    return parseLeftHandSideExpressionOrHigher();
}

Node* Parser::tryParseDecorator()
{
    const std::uint32_t pos = nodePos();
    if (!parseOptional(Kind::AtToken))
        return nullptr;
    Node* n = make(Kind::Decorator);
    n->expression = inContext(NodeFlags::DecoratorContext, 0, [&] { return parseDecoratorExpression(); });
    return finishNode(n, pos);
}

Node* Parser::tryParseModifier(bool hasSeenStaticModifier, bool permitConstAsModifier, bool stopOnStartOfClassStaticBlock)
{
    const std::uint32_t pos = nodePos();
    const Kind kind = token_;
    if (!isModifierKind(kind))
        return nullptr;
    if (kind == Kind::ConstKeyword && permitConstAsModifier) {
        // The next modifier must be on the same line, so that "const" as a declaration of its own is no error.
        if (!tryParse([&] { return nextTokenIsOnSameLineAndCanFollowModifier(); }))
            return nullptr;
    } else if (stopOnStartOfClassStaticBlock && kind == Kind::StaticKeyword && lookAhead([&] { return nextToken() == Kind::OpenBraceToken; })) {
        return nullptr;
    } else if (hasSeenStaticModifier && kind == Kind::StaticKeyword) {
        return nullptr;
    } else if (!parseAnyContextualModifier()) {
        return nullptr;
    }
    return finishNode(make(kind), pos);
}

/// Decorators are together, but may come before or after "export": [...decorators, ...modifiers, ...decorators, ...modifiers].
NodeList Parser::parseModifiers(bool allowDecorators, bool permitConstAsModifier, bool stopOnStartOfClassStaticBlock)
{
    if (!isModifierKind(token_) && !(allowDecorators && token_ == Kind::AtToken))
        return NodeList();
    const std::size_t base = stack_.size();
    const std::uint32_t pos = scanner_.tokenFullStart();
    bool hasSeenStaticModifier = false, hasLeadingModifier = false, hasTrailingDecorator = false;
    const auto decorators = [&] {
        bool any = false;
        while (allowDecorators && token_ == Kind::AtToken) {
            Node* n = tryParseDecorator();
            stack_.push_back(n);
            any = true;
        }
        return any;
    };
    const auto modifiers = [&] {
        bool any = false;
        while (Node* n = tryParseModifier(hasSeenStaticModifier, permitConstAsModifier, stopOnStartOfClassStaticBlock)) {
            hasSeenStaticModifier = hasSeenStaticModifier || n->kind == Kind::StaticKeyword;
            stack_.push_back(n);
            any = true;
        }
        return any;
    };
    decorators();
    hasLeadingModifier = modifiers();
    if (hasLeadingModifier)
        hasTrailingDecorator = decorators();
    if (hasTrailingDecorator)
        modifiers();
    return stack_.size() == base ? NodeList() : makeList(base, pos, scanner_.tokenFullStart());
}

/// "async" before an arrow function, "abstract" before a constructor type.
NodeList Parser::parseOneModifier(Kind kind)
{
    if (token_ != kind)
        return NodeList();
    const std::size_t base = stack_.size();
    const std::uint32_t pos = scanner_.tokenFullStart();
    Node* n = parseTokenNode();
    stack_.push_back(n);
    return makeList(base, pos, scanner_.tokenFullStart());
}

// ------------------------------------------------------------------ types ---

bool Parser::isStartOfType(bool inStartOfParameter)
{
    switch (token_) {
        case Kind::AnyKeyword: case Kind::UnknownKeyword: case Kind::StringKeyword: case Kind::NumberKeyword: case Kind::BigIntKeyword:
        case Kind::BooleanKeyword: case Kind::ReadonlyKeyword: case Kind::SymbolKeyword: case Kind::UniqueKeyword: case Kind::VoidKeyword:
        case Kind::UndefinedKeyword: case Kind::NullKeyword: case Kind::ThisKeyword: case Kind::TypeOfKeyword: case Kind::NeverKeyword:
        case Kind::OpenBraceToken: case Kind::OpenBracketToken: case Kind::LessThanToken: case Kind::BarToken: case Kind::AmpersandToken:
        case Kind::NewKeyword: case Kind::StringLiteral: case Kind::NumericLiteral: case Kind::BigIntLiteral: case Kind::TrueKeyword:
        case Kind::FalseKeyword: case Kind::ObjectKeyword: case Kind::AsteriskToken: case Kind::QuestionToken: case Kind::ExclamationToken:
        case Kind::DotDotDotToken: case Kind::InferKeyword: case Kind::ImportKeyword: case Kind::AssertsKeyword:
        case Kind::NoSubstitutionTemplateLiteral: case Kind::TemplateHead:
            return true;
        case Kind::FunctionKeyword: return !inStartOfParameter;
        case Kind::MinusToken:
            return !inStartOfParameter && lookAhead([&] { return nextToken() == Kind::NumericLiteral || token_ == Kind::BigIntLiteral; });
        case Kind::OpenParenToken:
            // Only a type when what follows is ")", a parameter or a type: "(" also starts a parameter list.
            return !inStartOfParameter && lookAhead(&Parser::isStartOfParenthesizedOrFunctionType);
        default: return isIdentifier();
    }
}

bool Parser::isStartOfParenthesizedOrFunctionType()
{
    nextToken();
    return token_ == Kind::CloseParenToken || isStartOfParameter(false) || isStartOfType();
}

bool Parser::isStartOfParameter(bool isJSDocParameter)
{
    return token_ == Kind::DotDotDotToken || isBindingIdentifierOrPrivateIdentifierOrPattern() || isModifierKind(token_) ||
           token_ == Kind::AtToken || isStartOfType(!isJSDocParameter);
}

Node* Parser::parseType()
{
    if (contextFlags_ & NodeFlags::TypeExcludesFlags)
        return inContext(0, NodeFlags::TypeExcludesFlags, [&] { return parseType(); });
    if (isStartOfFunctionTypeOrConstructorType())
        return parseFunctionOrConstructorType();
    const std::uint32_t pos = nodePos();
    Node* type = parseUnionOrIntersectionType(Kind::UnionType);
    if (isInContext(NodeFlags::DisallowConditionalTypesContext) || hasPrecedingLineBreak() || token_ != Kind::ExtendsKeyword)
        return type;
    nextToken();
    Node* n = make(Kind::ConditionalType);
    n->expression = type;
    // The type after "extends" is no conditional type itself, unless it is in parentheses.
    n->type = disallowConditionalTypesAnd([&] { return parseType(); });
    parseExpected(Kind::QuestionToken);
    n->initializer = allowConditionalTypesAnd([&] { return parseType(); });
    parseExpected(Kind::ColonToken);
    n->body = allowConditionalTypesAnd([&] { return parseType(); });
    return finishNode(n, pos);
}

Node* Parser::parseTypeOrTypePredicate()
{
    const std::uint32_t pos = nodePos();
    Node* variable = !isIdentifier() ? nullptr : tryParse([&]() -> Node* {
        Node* id = parseIdentifier();
        if (token_ != Kind::IsKeyword || hasPrecedingLineBreak())
            return nullptr;
        nextToken();
        return id;
    });
    Node* type = parseType();
    if (!variable)
        return type;
    Node* n = make(Kind::TypePredicate);
    n->name = variable;
    n->type = type;
    return finishNode(n, pos);
}

Node* Parser::parseReturnType(Kind returnToken, bool isType)
{
    if (returnToken == Kind::EqualsGreaterThanToken) {
        parseExpected(returnToken);
    } else if (!parseOptional(Kind::ColonToken)) {
        if (!isType || token_ != Kind::EqualsGreaterThanToken)
            return nullptr;
        // "=>" for ":" is easy to write in a type: say so, and read the type.
        parseErrorAtCurrentToken(Diagnostics::_0_expected, ":");
        nextToken();
    }
    return allowConditionalTypesAnd([&] { return parseTypeOrTypePredicate(); });
}

bool Parser::isStartOfFunctionTypeOrConstructorType()
{
    return token_ == Kind::LessThanToken ||
           (token_ == Kind::OpenParenToken && lookAhead(&Parser::isUnambiguouslyStartOfFunctionType)) || token_ == Kind::NewKeyword ||
           (token_ == Kind::AbstractKeyword && lookAhead([&] { return nextToken() == Kind::NewKeyword; }));
}

bool Parser::skipParameterStart()
{
    if (isModifierKind(token_))
        parseModifiers(false);  // (skips them)
    if (isIdentifier() || token_ == Kind::ThisKeyword) {
        nextToken();
        return true;
    }
    if (token_ == Kind::OpenBracketToken || token_ == Kind::OpenBraceToken) {
        // Only a pattern without errors.
        const std::size_t errors = file_.parseDiagnostics.size();
        parseIdentifierOrPattern();
        return errors == file_.parseDiagnostics.size();
    }
    return false;
}

bool Parser::isUnambiguouslyStartOfFunctionType()
{
    nextToken();
    if (token_ == Kind::CloseParenToken || token_ == Kind::DotDotDotToken)
        return true;  // "( )" or "(..."
    if (!skipParameterStart())
        return false;
    // After "(a" or "([a, b]": is it a parameter?
    if (token_ == Kind::ColonToken || token_ == Kind::CommaToken || token_ == Kind::QuestionToken || token_ == Kind::EqualsToken)
        return true;
    return token_ == Kind::CloseParenToken && nextToken() == Kind::EqualsGreaterThanToken;
}

Node* Parser::parseUnionOrIntersectionType(Kind kind)
{
    const bool isUnion = kind == Kind::UnionType;
    const Kind separator = isUnion ? Kind::BarToken : Kind::AmpersandToken;
    const auto constituent = [&] {
        return isUnion ? parseUnionOrIntersectionType(Kind::IntersectionType) : parseTypeOperatorOrHigher();
    };
    const std::uint32_t pos = nodePos(), listPos = scanner_.tokenFullStart();
    const bool hasLeadingOperator = parseOptional(separator);
    Node* type = hasLeadingOperator ? parseFunctionOrConstructorTypeToError(isUnion) : nullptr;
    if (!type)
        type = constituent();
    if (token_ != separator && !hasLeadingOperator)
        return type;
    const std::size_t base = stack_.size();
    stack_.push_back(type);
    while (parseOptional(separator)) {
        Node* next = parseFunctionOrConstructorTypeToError(isUnion);
        if (!next)
            next = constituent();
        stack_.push_back(next);
    }
    Node* n = make(kind);
    n->list = makeList(base, listPos, scanner_.tokenFullStart());
    return finishNode(n, pos);
}

/// A function type in a union needs parentheses. It is read all the same.
Node* Parser::parseFunctionOrConstructorTypeToError(bool isInUnionType)
{
    if (!isStartOfFunctionTypeOrConstructorType())
        return nullptr;
    const std::uint32_t fullStart = scanner_.tokenFullStart();
    Node* type = parseFunctionOrConstructorType();
    const bool isFunction = type->kind == Kind::FunctionType;
    const Message& message =
        isFunction ? (isInUnionType ? Diagnostics::Function_type_notation_must_be_parenthesized_when_used_in_a_union_type
                                    : Diagnostics::Function_type_notation_must_be_parenthesized_when_used_in_an_intersection_type)
                   : (isInUnionType ? Diagnostics::Constructor_type_notation_must_be_parenthesized_when_used_in_a_union_type
                                    : Diagnostics::Constructor_type_notation_must_be_parenthesized_when_used_in_an_intersection_type);
    parseErrorAt(fullStart, type->end, message);
    return type;
}

Node* Parser::parseTypeOperatorOrHigher()
{
    const bool isOperator = token_ == Kind::KeyOfKeyword || token_ == Kind::UniqueKeyword || token_ == Kind::ReadonlyKeyword;
    // Before a dot these words are names: "keyof.x".
    if ((isOperator || token_ == Kind::InferKeyword) && lookAhead([&] { return nextToken() == Kind::DotToken; }))
        return allowConditionalTypesAnd([&] { return parsePostfixTypeOrHigher(); });
    if (isOperator) {
        const std::uint32_t pos = nodePos();
        Node* n = make(Kind::TypeOperator);
        n->op = token_;
        nextToken();
        n->type = parseTypeOperatorOrHigher();
        return finishNode(n, pos);
    }
    if (token_ == Kind::InferKeyword)
        return parseInferType();
    return allowConditionalTypesAnd([&] { return parsePostfixTypeOrHigher(); });
}

Node* Parser::parseInferType()
{
    const std::uint32_t pos = nodePos();
    Node* n = make(Kind::InferType);
    parseExpected(Kind::InferKeyword);
    const std::uint32_t parameterPos = nodePos();
    Node* parameter = make(Kind::TypeParameter);
    parameter->name = parseIdentifier();
    // "infer T extends U ?": the constraint of T only when no "?" follows, or when no conditional type can be here.
    parameter->type = tryParse([&]() -> Node* {
        if (!parseOptional(Kind::ExtendsKeyword))
            return nullptr;
        Node* constraint = disallowConditionalTypesAnd([&] { return parseType(); });
        return isInContext(NodeFlags::DisallowConditionalTypesContext) || token_ != Kind::QuestionToken ? constraint : nullptr;
    });
    n->name = finishNode(parameter, parameterPos);
    return finishNode(n, pos);
}

Node* Parser::parsePostfixTypeOrHigher()
{
    const std::uint32_t pos = nodePos();
    Node* type = parseNonArrayType();
    while (!hasPrecedingLineBreak()) {
        Node* n;
        if (token_ == Kind::ExclamationToken) {
            nextToken();
            n = make(Kind::JSDocNonNullableType);
            n->type = type;
        } else if (token_ == Kind::QuestionToken) {
            // When a type follows, this is a conditional type.
            if (lookAhead([&] { nextToken(); return isStartOfType(); }))
                return type;
            nextToken();
            n = make(Kind::JSDocNullableType);
            n->type = type;
        } else if (token_ == Kind::OpenBracketToken) {
            nextToken();
            if (isStartOfType()) {
                n = make(Kind::IndexedAccessType);
                n->type = type;
                n->initializer = parseType();
            } else {
                n = make(Kind::ArrayType);
                n->type = type;
            }
            parseExpected(Kind::CloseBracketToken);
        } else {
            return type;
        }
        type = finishNode(n, pos);
    }
    return type;
}

Node* Parser::parseKeywordAndNoDot()
{
    Node* n = parseTokenNode();
    return token_ == Kind::DotToken ? nullptr : n;
}

Node* Parser::parseNonArrayType()
{
    const std::uint32_t pos = nodePos();
    switch (token_) {
        case Kind::AnyKeyword: case Kind::UnknownKeyword: case Kind::StringKeyword: case Kind::NumberKeyword: case Kind::BigIntKeyword:
        case Kind::SymbolKeyword: case Kind::BooleanKeyword: case Kind::UndefinedKeyword: case Kind::NeverKeyword: case Kind::ObjectKeyword:
            // "string.x" is a name.
            if (Node* n = tryParse([&] { return parseKeywordAndNoDot(); }))
                return n;
            return parseTypeReference();
        case Kind::AsteriskEqualsToken:
            token_ = scanner_.reScanAsteriskEqualsToken();  // "*=" is "*" and "="
            [[fallthrough]];
        case Kind::AsteriskToken: nextToken(); return finishNode(make(Kind::JSDocAllType), pos);
        case Kind::QuestionQuestionToken:
            token_ = scanner_.reScanQuestionToken();
            [[fallthrough]];
        case Kind::QuestionToken: {
            Node* n = make(Kind::JSDocNullableType);
            nextToken();
            n->type = parseTypeOperatorOrHigher();
            return finishNode(n, pos);
        }
        case Kind::ExclamationToken: {
            Node* n = make(Kind::JSDocNonNullableType);
            nextToken();
            n->type = parseTypeOperatorOrHigher();
            return finishNode(n, pos);
        }
        case Kind::NoSubstitutionTemplateLiteral: case Kind::StringLiteral: case Kind::NumericLiteral: case Kind::BigIntLiteral:
        case Kind::TrueKeyword: case Kind::FalseKeyword: case Kind::NullKeyword:
            return parseLiteralTypeNode(false);
        case Kind::MinusToken:
            return lookAhead([&] { return nextToken() == Kind::NumericLiteral || token_ == Kind::BigIntLiteral; }) ? parseLiteralTypeNode(true)
                                                                                                                   : parseTypeReference();
        case Kind::VoidKeyword: return parseTokenNode();
        case Kind::ThisKeyword: {
            nextToken();
            Node* self = finishNode(make(Kind::ThisType), pos);
            if (token_ != Kind::IsKeyword || hasPrecedingLineBreak())
                return self;
            nextToken();
            Node* n = make(Kind::TypePredicate);
            n->name = self;
            n->type = parseType();
            return finishNode(n, pos);
        }
        case Kind::TypeOfKeyword: return lookAhead(&Parser::isStartOfTypeOfImportType) ? parseImportType() : parseTypeQuery();
        case Kind::OpenBraceToken: return lookAhead(&Parser::isStartOfMappedType) ? parseMappedType() : parseTypeLiteral();
        case Kind::OpenBracketToken: return parseTupleType();
        case Kind::OpenParenToken: return parseParenthesizedType();
        case Kind::ImportKeyword: return parseImportType();
        case Kind::AssertsKeyword:
            return lookAhead([&] { nextToken(); return tokenIsIdentifierOrKeyword(token_) && !hasPrecedingLineBreak(); })
                       ? parseAssertsTypePredicate() : parseTypeReference();
        case Kind::TemplateHead: return parseTemplateType();
        default: return parseTypeReference();
    }
}

Node* Parser::parseFunctionOrConstructorType()
{
    const std::uint32_t pos = nodePos();
    const JSDocInfo jsDoc = jsDocInfo();
    Node* n = make(Kind::FunctionType);
    setModifiers(n, parseOneModifier(Kind::AbstractKeyword));
    if (parseOptional(Kind::NewKeyword))
        n->kind = Kind::ConstructorType;
    n->typeParameters = parseTypeParameters();
    n->list = parseParameters(SignatureContext::Type);
    n->type = parseReturnType(Kind::EqualsGreaterThanToken, false);
    return finishNode(n, pos, jsDoc);
}

NodeList Parser::parseTypeArguments()
{
    return parseBracketedList(ParsingContext::TypeArguments, [&] { return parseType(); }, Kind::LessThanToken, Kind::GreaterThanToken);
}

NodeList Parser::parseTypeArgumentsOfTypeReference()
{
    return !hasPrecedingLineBreak() && reScanLessThanToken() == Kind::LessThanToken ? parseTypeArguments() : NodeList();
}

Node* Parser::parseTypeReference()
{
    const std::uint32_t pos = nodePos();
    Node* n = make(Kind::TypeReference);
    n->name = parseEntityName(true, &Diagnostics::Type_expected);
    n->typeParameters = parseTypeArgumentsOfTypeReference();
    return finishNode(n, pos);
}

Node* Parser::parseTypeQuery()
{
    const std::uint32_t pos = nodePos();
    Node* n = make(Kind::TypeQuery);
    parseExpected(Kind::TypeOfKeyword);
    n->name = parseEntityName(true, nullptr, /*allowPrivateIdentifiers*/ true);
    // The next line's "<" does not belong to this.
    if (!hasPrecedingLineBreak())
        n->typeParameters = tryParseTypeArguments();
    return finishNode(n, pos);
}

bool Parser::isStartOfTypeOfImportType()
{
    nextToken();
    return token_ == Kind::ImportKeyword;
}

Node* Parser::parseImportType()
{
    const std::uint32_t pos = nodePos();
    Node* n = make(Kind::ImportType);
    if (parseOptional(Kind::TypeOfKeyword))
        n->op = Kind::TypeOfKeyword;
    parseExpected(Kind::ImportKeyword);
    parseExpected(Kind::OpenParenToken);
    n->expression = parseType();
    if (parseOptional(Kind::CommaToken)) {
        const std::uint32_t openBrace = scanner_.tokenStart();
        parseExpected(Kind::OpenBraceToken);
        const Kind keyword = token_;
        if (keyword == Kind::AssertKeyword)
            parseErrorAtCurrentToken(Diagnostics::Import_assertions_have_been_replaced_by_import_attributes_Use_with_instead_of_assert);
        if (keyword == Kind::WithKeyword || keyword == Kind::AssertKeyword)
            nextToken();
        else
            parseErrorAtCurrentToken(Diagnostics::_0_expected, "with");
        parseExpected(Kind::ColonToken);
        n->initializer = parseImportAttributes(keyword, true);
        parseOptional(Kind::CommaToken);
        if (token_ == Kind::CloseBraceToken)
            nextToken();
        else
            addMatchingBracketInfo(parseErrorAtCurrentToken(Diagnostics::_0_expected, "}"), Kind::OpenBraceToken, Kind::CloseBraceToken, openBrace);
    }
    parseExpected(Kind::CloseParenToken);
    if (parseOptional(Kind::DotToken))
        n->name = parseEntityName(true, &Diagnostics::Type_expected);
    n->typeParameters = parseTypeArgumentsOfTypeReference();
    references_.push_back(n);
    return finishNode(n, pos);
}

bool Parser::isStartOfMappedType()
{
    nextToken();
    if (token_ == Kind::PlusToken || token_ == Kind::MinusToken)
        return nextToken() == Kind::ReadonlyKeyword;
    if (token_ == Kind::ReadonlyKeyword)
        nextToken();
    if (token_ != Kind::OpenBracketToken)
        return false;
    nextToken();
    return isIdentifier() && nextToken() == Kind::InKeyword;
}

Node* Parser::parseMappedType()
{
    const std::uint32_t pos = nodePos();
    Node* n = make(Kind::MappedType);
    parseExpected(Kind::OpenBraceToken);
    if (token_ == Kind::ReadonlyKeyword || token_ == Kind::PlusToken || token_ == Kind::MinusToken) {
        n->token = parseTokenNode();
        if (n->token->kind != Kind::ReadonlyKeyword)
            parseExpected(Kind::ReadonlyKeyword);
    }
    parseExpected(Kind::OpenBracketToken);
    const std::uint32_t parameterPos = nodePos();
    Node* parameter = make(Kind::TypeParameter);
    parameter->name = parseIdentifierName();
    parseExpected(Kind::InKeyword);
    parameter->type = parseType();
    n->name = finishNode(parameter, parameterPos);
    if (parseOptional(Kind::AsKeyword))
        n->expression = parseType();
    parseExpected(Kind::CloseBracketToken);
    if (token_ == Kind::QuestionToken || token_ == Kind::PlusToken || token_ == Kind::MinusToken) {
        n->body = parseTokenNode();
        if (n->body->kind != Kind::QuestionToken)
            parseExpected(Kind::QuestionToken);
    }
    n->type = parseTypeAnnotation();
    parseSemicolon();
    n->list = parseList(ParsingContext::TypeMembers, [&] { return parseTypeMember(); });
    parseExpected(Kind::CloseBraceToken);
    return finishNode(n, pos);
}

bool Parser::isNextTokenColonOrQuestionColon()
{
    return nextToken() == Kind::ColonToken || (token_ == Kind::QuestionToken && nextToken() == Kind::ColonToken);
}

bool Parser::isTupleElementName()
{
    if (token_ == Kind::DotDotDotToken)
        return tokenIsIdentifierOrKeyword(nextToken()) && isNextTokenColonOrQuestionColon();
    return tokenIsIdentifierOrKeyword(token_) && isNextTokenColonOrQuestionColon();
}

Node* Parser::parseTupleElementNameOrTupleElementType()
{
    if (!lookAhead(&Parser::isTupleElementName))
        return parseTupleElementType();
    const std::uint32_t pos = nodePos();
    const JSDocInfo jsDoc = jsDocInfo();
    Node* n = make(Kind::NamedTupleMember);
    n->token = parseOptionalToken(Kind::DotDotDotToken);
    n->name = parseIdentifierName();
    n->body = parseOptionalToken(Kind::QuestionToken);
    parseExpected(Kind::ColonToken);
    n->type = parseTupleElementType();
    return finishNode(n, pos, jsDoc);
}

Node* Parser::parseTupleElementType()
{
    const std::uint32_t pos = nodePos();
    if (parseOptional(Kind::DotDotDotToken)) {
        Node* n = make(Kind::RestType);
        n->type = parseType();
        return finishNode(n, pos);
    }
    Node* type = parseType();
    if (type->kind == Kind::JSDocNullableType && type->type && type->pos == type->type->pos)
        type->kind = Kind::OptionalType;  // "T?", not "?T"
    return type;
}

Node* Parser::parseTupleType()
{
    const std::uint32_t pos = nodePos();
    Node* n = make(Kind::TupleType);
    n->list = parseBracketedList(ParsingContext::TupleElementTypes, [&] { return parseTupleElementNameOrTupleElementType(); },
                                 Kind::OpenBracketToken, Kind::CloseBracketToken);
    return finishNode(n, pos);
}

Node* Parser::parseParenthesizedType()
{
    const std::uint32_t pos = nodePos();
    Node* n = make(Kind::ParenthesizedType);
    parseExpected(Kind::OpenParenToken);
    n->type = parseType();
    parseExpected(Kind::CloseParenToken);
    return finishNode(n, pos);
}

Node* Parser::parseLiteralTypeNode(bool negative)
{
    const std::uint32_t pos = nodePos();
    Node* n = make(Kind::LiteralType);
    if (negative)
        nextToken();
    Node* literal = token_ == Kind::TrueKeyword || token_ == Kind::FalseKeyword || token_ == Kind::NullKeyword ? parseTokenNode()
                                                                                                               : parseLiteralNode();
    if (negative) {
        Node* minus = make(Kind::PrefixUnaryExpression);
        minus->op = Kind::MinusToken;
        minus->expression = literal;
        literal = finishNode(minus, pos);
    }
    n->expression = literal;
    return finishNode(n, pos);
}

Node* Parser::parseTemplateType()
{
    const std::uint32_t pos = nodePos();
    Node* n = make(Kind::TemplateLiteralType);
    if (scanner_.tokenFlags() & TokenFlags::IsInvalid)
        token_ = scanner_.reScanTemplateToken(false);
    n->expression = parseLiteralNode();
    const std::size_t base = stack_.size();
    const std::uint32_t listPos = scanner_.tokenFullStart();
    Node* span;
    do {
        span = parseTemplateSpan(false, true);
        stack_.push_back(span);
    } while (span->name->kind == Kind::TemplateMiddle);
    n->list = makeList(base, listPos, scanner_.tokenFullStart());
    return finishNode(n, pos);
}

Node* Parser::parseAssertsTypePredicate()
{
    const std::uint32_t pos = nodePos();
    Node* n = make(Kind::TypePredicate);
    n->token = parseExpectedToken(Kind::AssertsKeyword);
    if (token_ == Kind::ThisKeyword) {
        const std::uint32_t thisPos = nodePos();
        nextToken();
        n->name = finishNode(make(Kind::ThisType), thisPos);
    } else {
        n->name = parseIdentifier();
    }
    if (parseOptional(Kind::IsKeyword))
        n->type = parseType();
    return finishNode(n, pos);
}

NodeList Parser::parseTypeParameters()
{
    if (token_ != Kind::LessThanToken)
        return NodeList();
    return parseBracketedList(ParsingContext::TypeParameters, [&] { return parseTypeParameter(); }, Kind::LessThanToken, Kind::GreaterThanToken);
}

Node* Parser::parseTypeParameter()
{
    const std::uint32_t pos = nodePos();
    Node* n = make(Kind::TypeParameter);
    setModifiers(n, parseModifiers(false, true));
    n->name = parseIdentifier();
    if (parseOptional(Kind::ExtendsKeyword)) {
        // An expression for a constraint, as in "<T extends "">": read it as what it is; the checker asks for a type.
        if (isStartOfType() || !isStartOfExpression())
            n->type = parseType();
        else
            n->expression = parseUnaryExpressionOrHigher();
    }
    if (parseOptional(Kind::EqualsToken))
        n->initializer = parseType();
    return finishNode(n, pos);
}

// ---- members of types ----

bool Parser::isTypeMemberStart()
{
    // "(" and "<" are call signatures; "get" and "set" accessors.
    if (token_ == Kind::OpenParenToken || token_ == Kind::LessThanToken || token_ == Kind::GetKeyword || token_ == Kind::SetKeyword)
        return true;
    bool idToken = false;
    while (isModifierKind(token_)) {  // which may also be the name
        idToken = true;
        nextToken();
    }
    if (token_ == Kind::OpenBracketToken)
        return true;
    if (isLiteralPropertyName()) {
        idToken = true;
        nextToken();
    }
    if (idToken)
        return token_ == Kind::OpenParenToken || token_ == Kind::LessThanToken || token_ == Kind::QuestionToken ||
               token_ == Kind::ColonToken || token_ == Kind::CommaToken || canParseSemicolon();
    return false;
}

bool Parser::isIndexSignature()
{
    return token_ == Kind::OpenBracketToken && lookAhead(&Parser::isUnambiguouslyIndexSignature);
}

/// What is an index signature and no computed name:
///     [x:   [x,   [x?:   [x?,   [x?]   [...   []   [public x
bool Parser::isUnambiguouslyIndexSignature()
{
    nextToken();
    if (token_ == Kind::DotDotDotToken || token_ == Kind::CloseBracketToken)
        return true;
    if (isModifierKind(token_)) {
        nextToken();
        if (isIdentifier())
            return true;
    } else if (!isIdentifier()) {
        return false;
    } else {
        nextToken();
    }
    if (token_ == Kind::ColonToken || token_ == Kind::CommaToken)
        return true;
    if (token_ != Kind::QuestionToken)
        return false;
    // "[x ? a : b]" is an expression.
    nextToken();
    return token_ == Kind::ColonToken || token_ == Kind::CommaToken || token_ == Kind::CloseBracketToken;
}

void Parser::parseTypeMemberSemicolon()
{
    // Members of a type are separated by commas or by semicolons, which the end of a line can stand for.
    if (!parseOptional(Kind::CommaToken))
        parseSemicolon();
}

Node* Parser::parseTypeMember()
{
    const std::uint32_t pos = nodePos();
    const JSDocInfo jsDoc = jsDocInfo();
    const bool isConstruct = token_ == Kind::NewKeyword && lookAhead([&] {
        return nextToken() == Kind::OpenParenToken || token_ == Kind::LessThanToken;
    });
    if (isConstruct || token_ == Kind::OpenParenToken || token_ == Kind::LessThanToken) {
        Node* n = make(isConstruct ? Kind::ConstructSignature : Kind::CallSignature);
        if (isConstruct)
            parseExpected(Kind::NewKeyword);
        n->typeParameters = parseTypeParameters();
        n->list = parseParameters(SignatureContext::Type);
        n->type = parseReturnType(Kind::ColonToken, true);
        parseTypeMemberSemicolon();
        return finishNode(n, pos, jsDoc);
    }
    const NodeList modifiers = parseModifiers(false);
    if (parseContextualModifier(Kind::GetKeyword))
        return parseAccessorDeclaration(pos, jsDoc, modifiers, Kind::GetAccessor, SignatureContext::Type);
    if (parseContextualModifier(Kind::SetKeyword))
        return parseAccessorDeclaration(pos, jsDoc, modifiers, Kind::SetAccessor, SignatureContext::Type);
    if (isIndexSignature())
        return parseIndexSignatureDeclaration(pos, jsDoc, modifiers);
    return parsePropertyOrMethodSignature(pos, jsDoc, modifiers);
}

Node* Parser::parsePropertyOrMethodSignature(std::uint32_t pos, const JSDocInfo& jsDoc, NodeList modifiers)
{
    Node* n = make(Kind::PropertySignature);
    setModifiers(n, modifiers);
    n->name = parsePropertyName();
    n->token = parseOptionalToken(Kind::QuestionToken);
    if (token_ == Kind::OpenParenToken || token_ == Kind::LessThanToken) {
        // "yield" and "await" are names in a type.
        n->kind = Kind::MethodSignature;
        n->typeParameters = parseTypeParameters();
        n->list = parseParameters(SignatureContext::Type);
        n->type = parseReturnType(Kind::ColonToken, true);
    } else {
        n->type = parseTypeAnnotation();
        // An initializer is wrong here, and the checker says so.
        if (token_ == Kind::EqualsToken)
            n->initializer = parseInitializer();
    }
    parseTypeMemberSemicolon();
    return finishNode(n, pos, jsDoc);
}

Node* Parser::parseIndexSignatureDeclaration(std::uint32_t pos, const JSDocInfo& jsDoc, NodeList modifiers)
{
    Node* n = make(Kind::IndexSignature);
    setModifiers(n, modifiers);
    n->list = parseBracketedList(ParsingContext::Parameters, [&] { return parseParameterWorker(false, true); }, Kind::OpenBracketToken,
                                 Kind::CloseBracketToken);
    n->type = parseTypeAnnotation();
    parseTypeMemberSemicolon();
    return finishNode(n, pos, jsDoc);
}

/// "flags" is Type for a member of a type.
Node* Parser::parseAccessorDeclaration(std::uint32_t pos, const JSDocInfo& jsDoc, NodeList modifiers, Kind kind, unsigned flags)
{
    Node* n = make(kind);
    setModifiers(n, modifiers);
    n->name = parsePropertyName();
    n->typeParameters = parseTypeParameters();  // (wrong, and the checker says so)
    n->list = parseParameters(SignatureContext::None);
    n->type = parseReturnType(Kind::ColonToken, false);
    n->body = parseFunctionBlockOrSemicolon(flags);
    return finishNode(n, pos, jsDoc);
}

NodeList Parser::parseObjectTypeMembers()
{
    if (!parseExpected(Kind::OpenBraceToken))
        return createMissingList();
    const NodeList members = parseList(ParsingContext::TypeMembers, [&] { return parseTypeMember(); });
    parseExpected(Kind::CloseBraceToken);
    return members;
}

Node* Parser::parseTypeLiteral()
{
    const std::uint32_t pos = nodePos();
    Node* n = make(Kind::TypeLiteral);
    n->list = parseObjectTypeMembers();
    return finishNode(n, pos);
}

// ---- parameters ----

/// "flags" says what "yield" and "await" are inside.
NodeList Parser::parseParametersWorker(unsigned flags, bool allowAmbiguity)
{
    const std::uint32_t saved = contextFlags_;
    const bool inOuterAwaitContext = isInContext(NodeFlags::AwaitContext);
    setContext(NodeFlags::YieldContext, (flags & SignatureContext::Yield) != 0);
    setContext(NodeFlags::AwaitContext, (flags & SignatureContext::Await) != 0);
    const NodeList parameters = parseDelimitedList(ParsingContext::Parameters, [&] { return parseParameterWorker(inOuterAwaitContext, allowAmbiguity); });
    contextFlags_ = saved;
    return parameters;
}

NodeList Parser::parseParameters(unsigned flags)
{
    if (!parseExpected(Kind::OpenParenToken))
        return createMissingList();
    const NodeList parameters = parseParametersWorker(flags, true);
    parseExpected(Kind::CloseParenToken);
    return parameters;
}

Node* Parser::parseNameOfParameter(NodeList modifiers)
{
    Node* name = parseIdentifierOrPattern(&Diagnostics::Private_identifiers_cannot_be_used_as_parameters);
    // "foo(static)": the word is a modifier, so it starts a parameter, and then is no name. Skip it, or this never ends.
    if (name->pos == name->end && modifiers.empty() && isModifierKind(token_))
        nextToken();
    return name;
}

/// Null, without "allowAmbiguity", when this is no parameter.
Node* Parser::parseParameterWorker(bool inOuterAwaitContext, bool allowAmbiguity)
{
    const std::uint32_t pos = nodePos(), fullStart = scanner_.tokenFullStart();
    const JSDocInfo jsDoc = jsDocInfo();
    Node* n = make(Kind::Parameter);
    // Decorators belong to what is around the function, as to "await".
    setModifiers(n, inOuterAwaitContext ? inContext(NodeFlags::AwaitContext, 0, [&] { return parseModifiers(true); })
                                        : inContext(0, NodeFlags::AwaitContext, [&] { return parseModifiers(true); }));
    if (token_ == Kind::ThisKeyword) {
        n->name = createIdentifier(true);
        n->type = parseTypeAnnotation();
        if (!n->modifiers.empty())
            parseErrorAt(fullStart, n->modifiers.back()->end, Diagnostics::Neither_decorators_nor_modifiers_may_be_applied_to_this_parameters);
        return finishNode(n, pos, jsDoc);
    }
    n->token = parseOptionalToken(Kind::DotDotDotToken);
    if (!allowAmbiguity && !isBindingIdentifier() && token_ != Kind::OpenBracketToken && token_ != Kind::OpenBraceToken)
        return nullptr;
    n->name = parseNameOfParameter(n->modifiers);
    n->body = parseOptionalToken(Kind::QuestionToken);
    n->type = parseTypeAnnotation();
    n->initializer = parseInitializer();
    return finishNode(n, pos, jsDoc);
}

// ------------------------------------------------------------------ expressions ---

namespace {

int getBinaryOperatorPrecedence(Kind k) noexcept
{
    switch (k) {
        case Kind::QuestionQuestionToken: case Kind::BarBarToken: return 5;
        case Kind::AmpersandAmpersandToken: return 6;
        case Kind::BarToken: return 7;
        case Kind::CaretToken: return 8;
        case Kind::AmpersandToken: return 9;
        case Kind::EqualsEqualsToken: case Kind::ExclamationEqualsToken: case Kind::EqualsEqualsEqualsToken:
        case Kind::ExclamationEqualsEqualsToken:
            return 10;
        case Kind::LessThanToken: case Kind::GreaterThanToken: case Kind::LessThanEqualsToken: case Kind::GreaterThanEqualsToken:
        case Kind::InstanceOfKeyword: case Kind::InKeyword: case Kind::AsKeyword: case Kind::SatisfiesKeyword:
            return 11;
        case Kind::LessThanLessThanToken: case Kind::GreaterThanGreaterThanToken: case Kind::GreaterThanGreaterThanGreaterThanToken: return 12;
        case Kind::PlusToken: case Kind::MinusToken: return 13;
        case Kind::AsteriskToken: case Kind::SlashToken: case Kind::PercentToken: return 14;
        case Kind::AsteriskAsteriskToken: return 15;
        default: return -1;
    }
}

/// True for the nodes the grammar calls a left hand side expression.
bool isLeftHandSideExpressionKind(Kind k) noexcept
{
    switch (k) {
        case Kind::PropertyAccessExpression: case Kind::ElementAccessExpression: case Kind::NewExpression: case Kind::CallExpression:
        case Kind::JsxElement: case Kind::JsxSelfClosingElement: case Kind::JsxFragment: case Kind::TaggedTemplateExpression:
        case Kind::ArrayLiteralExpression: case Kind::ParenthesizedExpression: case Kind::ObjectLiteralExpression:
        case Kind::ClassExpression: case Kind::FunctionExpression: case Kind::Identifier: case Kind::PrivateIdentifier:
        case Kind::RegularExpressionLiteral: case Kind::NumericLiteral: case Kind::BigIntLiteral: case Kind::StringLiteral:
        case Kind::NoSubstitutionTemplateLiteral: case Kind::TemplateExpression: case Kind::FalseKeyword: case Kind::NullKeyword:
        case Kind::ThisKeyword: case Kind::TrueKeyword: case Kind::SuperKeyword: case Kind::NonNullExpression:
        case Kind::ExpressionWithTypeArguments: case Kind::MetaProperty: case Kind::ImportKeyword: case Kind::MissingDeclaration:
            return true;
        default: return false;
    }
}

/// The type of an arrow function's result has an error that says it is no arrow function.
bool typeHasArrowFunctionBlockingParseError(const Node* type) noexcept
{
    if (!type)
        return false;
    switch (type->kind) {
        case Kind::TypeReference: return type->name->pos == type->name->end;
        case Kind::FunctionType: case Kind::ConstructorType:
            return (type->list.present() && NodeList(type->list).p->isMissingList) || typeHasArrowFunctionBlockingParseError(type->type);
        case Kind::ParenthesizedType: return typeHasArrowFunctionBlockingParseError(type->type);
        default: return false;
    }
}

}  // namespace

bool Parser::isStartOfLeftHandSideExpression()
{
    switch (token_) {
        case Kind::ThisKeyword: case Kind::SuperKeyword: case Kind::NullKeyword: case Kind::TrueKeyword: case Kind::FalseKeyword:
        case Kind::NumericLiteral: case Kind::BigIntLiteral: case Kind::StringLiteral: case Kind::NoSubstitutionTemplateLiteral:
        case Kind::TemplateHead: case Kind::OpenParenToken: case Kind::OpenBracketToken: case Kind::OpenBraceToken:
        case Kind::FunctionKeyword: case Kind::ClassKeyword: case Kind::NewKeyword: case Kind::SlashToken: case Kind::SlashEqualsToken:
        case Kind::Identifier:
            return true;
        case Kind::ImportKeyword:
            return lookAhead([&] {
                nextToken();
                return token_ == Kind::OpenParenToken || token_ == Kind::LessThanToken || token_ == Kind::DotToken;
            });
        default: return isIdentifier();
    }
}

bool Parser::isStartOfExpression()
{
    if (isStartOfLeftHandSideExpression())
        return true;
    switch (token_) {
        case Kind::PlusToken: case Kind::MinusToken: case Kind::TildeToken: case Kind::ExclamationToken: case Kind::DeleteKeyword:
        case Kind::TypeOfKeyword: case Kind::VoidKeyword: case Kind::PlusPlusToken: case Kind::MinusMinusToken: case Kind::LessThanToken:
        case Kind::AwaitKeyword: case Kind::YieldKeyword: case Kind::PrivateIdentifier: case Kind::AtToken:
            // ("yield" and "await" are always taken for an expression: the user may have forgotten the generator's star.)
            return true;
        default:
            // An operator without its left side: half an expression, and better read as one.
            return isBinaryOperator() || isIdentifier();
    }
}

bool Parser::isStartOfExpressionStatement()
{
    return token_ != Kind::OpenBraceToken && token_ != Kind::FunctionKeyword && token_ != Kind::ClassKeyword && token_ != Kind::AtToken &&
           isStartOfExpression();
}

bool Parser::isBinaryOperator() const noexcept
{
    if (token_ == Kind::InKeyword && isInContext(NodeFlags::DisallowInContext))
        return false;
    return getBinaryOperatorPrecedence(token_) > 0;
}

Node* Parser::parseExpression()
{
    // A decorator's expression has its own rules only at the top.
    return inContext(0, NodeFlags::DecoratorContext, [&] {
        const std::uint32_t pos = nodePos();
        Node* expression = parseAssignment();
        while (Node* comma = parseOptionalToken(Kind::CommaToken))
            expression = makeBinaryExpression(expression, comma, parseAssignment(), pos);
        return expression;
    });
}

Node* Parser::makeBinaryExpression(Node* left, Node* operatorToken, Node* right, std::uint32_t pos)
{
    Node* n = make(Kind::BinaryExpression);
    n->expression = left;
    n->token = operatorToken;
    n->initializer = right;
    if (isJavaScript() && !commonJsIndicator_ && isCommonJsIndicator(n))
        commonJsIndicator_ = n;
    return finishNode(n, pos);
}

Node* Parser::parseAssignmentExpressionOrHigher(bool allowReturnTypeInArrowFunction)
{
    if (isYieldExpression())
        return parseYieldExpression();
    if (Node* arrow = tryParseParenthesizedArrowFunctionExpression(allowReturnTypeInArrowFunction))
        return arrow;
    if (Node* arrow = tryParseAsyncSimpleArrowFunctionExpression(allowReturnTypeInArrowFunction))
        return arrow;
    const std::uint32_t pos = nodePos();
    const JSDocInfo jsDoc = jsDocInfo();
    // "x => ..." starts as an expression does.
    Node* expression = parseBinaryExpressionOrHigher(0);
    if (expression->kind == Kind::Identifier && token_ == Kind::EqualsGreaterThanToken)
        return parseSimpleArrowFunctionExpression(pos, expression, allowReturnTypeInArrowFunction, jsDoc, NodeList());
    // The operator is scanned again, because ">" alone is what the scanner gives for ">>=" and ">=".
    if (isLeftHandSideExpressionKind(expression->kind) && isAssignmentOperator(reScanGreaterToken())) {
        Node* operatorToken = parseTokenNode();
        return makeBinaryExpression(expression, operatorToken, parseAssignmentExpressionOrHigher(allowReturnTypeInArrowFunction), pos);
    }
    return parseConditionalExpressionRest(expression, pos, allowReturnTypeInArrowFunction);
}

bool Parser::isYieldExpression()
{
    if (token_ != Kind::YieldKeyword)
        return false;
    if (isInContext(NodeFlags::YieldContext))
        return true;
    // Outside a generator it is a name, unless something follows it that no name is followed by.
    return lookAhead([&] {
        nextToken();
        return isLiteralPropertyName() && !hasPrecedingLineBreak();
    });
}

Node* Parser::parseYieldExpression()
{
    const std::uint32_t pos = nodePos();
    Node* n = make(Kind::YieldExpression);
    nextToken();
    if (!hasPrecedingLineBreak() && (token_ == Kind::AsteriskToken || isStartOfExpression())) {
        n->token = parseOptionalToken(Kind::AsteriskToken);
        n->expression = parseAssignment();
    }
    return finishNode(n, pos);
}

Node* Parser::parseSimpleArrowFunctionExpression(std::uint32_t pos, Node* identifier, bool allowReturnTypeInArrowFunction, const JSDocInfo& jsDoc,
                                                 NodeList modifiers)
{
    Node* parameter = make(Kind::Parameter);
    parameter->name = identifier;
    finishNode(parameter, identifier->pos);
    Node* n = make(Kind::ArrowFunction);
    setModifiers(n, modifiers);
    stack_.push_back(parameter);
    n->list = makeList(stack_.size() - 1, parameter->pos, parameter->end);
    n->token = parseExpectedToken(Kind::EqualsGreaterThanToken);
    n->body = parseArrowFunctionExpressionBody(modifiers.present(), allowReturnTypeInArrowFunction);
    return finishNode(n, pos, jsDoc);
}

Node* Parser::tryParseParenthesizedArrowFunctionExpression(bool allowReturnTypeInArrowFunction)
{
    const Tri triState = isParenthesizedArrowFunctionExpression();
    if (triState == Tri::False)
        return nullptr;
    // Sure: read it with all its errors. Not sure: read it only when it has none that tell against it.
    if (triState == Tri::True)
        return parseParenthesizedArrowFunctionExpression(true, true);
    const std::uint32_t start = scanner_.tokenStart();
    if (std::find(notParenthesizedArrow_.begin(), notParenthesizedArrow_.end(), start) != notParenthesizedArrow_.end())
        return nullptr;
    return tryParse([&]() -> Node* {
        Node* result = parseParenthesizedArrowFunctionExpression(false, allowReturnTypeInArrowFunction);
        if (!result)
            notParenthesizedArrow_.push_back(start);  // not again for each expression around it
        return result;
    });
}

/// True: only an arrow function starts so. Unset: it may be one.
Tri Parser::isParenthesizedArrowFunctionExpression()
{
    if (token_ == Kind::EqualsGreaterThanToken)
        return Tri::True;  // "=>" without its parameters: read the body for what it is
    if (token_ != Kind::OpenParenToken && token_ != Kind::LessThanToken && token_ != Kind::AsyncKeyword)
        return Tri::False;
    return lookAhead([&] {
        if (token_ == Kind::AsyncKeyword) {
            nextToken();
            if (hasPrecedingLineBreak() || (token_ != Kind::OpenParenToken && token_ != Kind::LessThanToken))
                return Tri::False;
        }
        const Kind first = token_;
        const Kind second = nextToken();
        if (first == Kind::OpenParenToken) {
            if (second == Kind::CloseParenToken) {
                // "() =>", "(): T" and "() {" are; "()" and anything else is not.
                nextToken();
                return tri(token_ == Kind::EqualsGreaterThanToken || token_ == Kind::ColonToken || token_ == Kind::OpenBraceToken);
            }
            // "([" and "({" start a pattern or a literal.
            if (second == Kind::OpenBracketToken || second == Kind::OpenBraceToken)
                return Tri::Unset;
            if (second == Kind::DotDotDotToken)
                return Tri::True;
            // "(public x": wrong, but an arrow function. "async" may be the name of a parameter.
            if (isModifierKind(second) && second != Kind::AsyncKeyword && lookAhead([&] { nextToken(); return isIdentifier(); }))
                return tri(nextToken() != Kind::AsKeyword);  // "(x as T)" with a modifier's name for "x"
            if (!isIdentifier() && second != Kind::ThisKeyword)
                return Tri::False;
            switch (nextToken()) {
                case Kind::ColonToken: return Tri::True;  // "(x:"
                case Kind::QuestionToken:
                    nextToken();
                    // "(x?:", "(x?,", "(x?=" and "(x?)"; else a conditional expression
                    return tri(token_ == Kind::ColonToken || token_ == Kind::CommaToken || token_ == Kind::EqualsToken || token_ == Kind::CloseParenToken);
                case Kind::CommaToken: case Kind::EqualsToken: case Kind::CloseParenToken: return Tri::Unset;
                default: return Tri::False;
            }
        }
        // "<T"
        if (!isIdentifier() && token_ != Kind::ConstKeyword)
            return Tri::False;
        if (file_.languageVariant != LanguageVariant::JSX)
            return Tri::Unset;
        // In JSX "<T" starts an element, unless "<T extends U" or "<T," or "<T =" follows.
        parseOptional(Kind::ConstKeyword);
        const Kind third = nextToken();
        if (third == Kind::ExtendsKeyword) {
            const Kind fourth = nextToken();
            return tri(fourth != Kind::EqualsToken && fourth != Kind::GreaterThanToken && fourth != Kind::SlashToken);
        }
        return tri(third == Kind::CommaToken || third == Kind::EqualsToken);
    });
}

Node* Parser::parseParenthesizedArrowFunctionExpression(bool allowAmbiguity, bool allowReturnTypeInArrowFunction)
{
    const std::uint32_t pos = nodePos();
    const JSDocInfo jsDoc = jsDocInfo();
    Node* n = make(Kind::ArrowFunction);
    setModifiers(n, parseOneModifier(Kind::AsyncKeyword));
    const bool isAsync = n->modifiers.present();
    const unsigned flags = isAsync ? unsigned(SignatureContext::Await) : unsigned(SignatureContext::None);
    n->typeParameters = parseTypeParameters();
    if (!parseExpected(Kind::OpenParenToken)) {
        if (!allowAmbiguity)
            return nullptr;
        n->list = createMissingList();
    } else {
        n->list = parseParametersWorker(flags, allowAmbiguity);
        if (!n->list.present())
            return nullptr;
        if (!parseExpected(Kind::CloseParenToken) && !allowAmbiguity)
            return nullptr;
    }
    const bool hasReturnColon = token_ == Kind::ColonToken;
    n->type = parseReturnType(Kind::ColonToken, false);
    if (!allowAmbiguity && typeHasArrowFunctionBlockingParseError(n->type))
        return nullptr;
    // A signature alone is not enough: "(x)", "(x, y)" and "({ x })" are expressions too. What follows decides; "{" counts,
    // for an arrow function whose "=>" was forgotten.
    if (!allowAmbiguity && token_ != Kind::EqualsGreaterThanToken && token_ != Kind::OpenBraceToken)
        return nullptr;
    const Kind lastToken = token_;
    n->token = parseExpectedToken(Kind::EqualsGreaterThanToken);
    n->body = lastToken == Kind::EqualsGreaterThanToken || lastToken == Kind::OpenBraceToken
                  ? parseArrowFunctionExpressionBody(isAsync, allowReturnTypeInArrowFunction)
                  : parseIdentifier();
    // In "x ? (y) : z => ..." the ":" is the conditional's, unless one more ":" follows for it:
    //      a ? (b) : c => d        ->  a ? (b) : (c => d)
    //      a ? (b): c => d : e     ->  a ? ((b): c => d) : e
    if (!allowReturnTypeInArrowFunction && hasReturnColon && token_ != Kind::ColonToken)
        return nullptr;
    return finishNode(n, pos, jsDoc);
}

Node* Parser::tryParseAsyncSimpleArrowFunctionExpression(bool allowReturnTypeInArrowFunction)
{
    // "async x => ..."
    if (token_ != Kind::AsyncKeyword)
        return nullptr;
    const bool isArrow = lookAhead([&] {
        nextToken();
        // "async" on a line of its own is a name, and "async => x" has it for a parameter.
        if (hasPrecedingLineBreak() || token_ == Kind::EqualsGreaterThanToken)
            return false;
        const Node* expression = parseBinaryExpressionOrHigher(0);
        return !hasPrecedingLineBreak() && expression->kind == Kind::Identifier && token_ == Kind::EqualsGreaterThanToken;
    });
    if (!isArrow)
        return nullptr;
    const std::uint32_t pos = nodePos();
    const JSDocInfo jsDoc = jsDocInfo();
    const NodeList modifiers = parseOneModifier(Kind::AsyncKeyword);
    Node* expression = parseBinaryExpressionOrHigher(0);
    return parseSimpleArrowFunctionExpression(pos, expression, allowReturnTypeInArrowFunction, jsDoc, modifiers);
}

Node* Parser::parseArrowFunctionExpressionBody(bool isAsync, bool allowReturnTypeInArrowFunction)
{
    const unsigned flags = isAsync ? unsigned(SignatureContext::Await) : unsigned(SignatureContext::None);
    if (token_ == Kind::OpenBraceToken)
        return parseFunctionBlock(flags);
    // A statement that is no expression: the user forgot the "{". Read a block without it.
    if (token_ != Kind::SemicolonToken && token_ != Kind::FunctionKeyword && token_ != Kind::ClassKeyword && isStartOfStatement() &&
        !isStartOfExpressionStatement())
        return parseFunctionBlock(SignatureContext::IgnoreMissingOpenBrace | flags);
    return inContext(isAsync ? std::uint32_t(NodeFlags::AwaitContext) : 0,
                     NodeFlags::YieldContext | (isAsync ? 0 : std::uint32_t(NodeFlags::AwaitContext)),
                     [&] { return parseAssignmentExpressionOrHigher(allowReturnTypeInArrowFunction); });
}

Node* Parser::parseConditionalExpressionRest(Node* leftOperand, std::uint32_t pos, bool allowReturnTypeInArrowFunction)
{
    Node* question = parseOptionalToken(Kind::QuestionToken);
    if (!question)
        return leftOperand;
    Node* n = make(Kind::ConditionalExpression);
    n->expression = leftOperand;
    n->token = question;
    // "in" is allowed between "?" and ":", and an arrow function there must leave the ":" alone.
    n->initializer = inContext(0, NodeFlags::DisallowInContext | NodeFlags::DecoratorContext, [&] { return parseAssignmentExpressionOrHigher(false); });
    n->name = parseExpectedToken(Kind::ColonToken);
    n->body = n->name->pos != n->name->end ? parseAssignmentExpressionOrHigher(allowReturnTypeInArrowFunction)
                                           : createMissingNode(Kind::Identifier, false);
    return finishNode(n, pos);
}

Node* Parser::parseBinaryExpressionOrHigher(int precedence)
{
    const std::uint32_t pos = nodePos();
    Node* left = parseUnaryExpressionOrHigher();
    return parseBinaryExpressionRest(precedence, left, pos);
}

Node* Parser::parseBinaryExpressionRest(int precedence, Node* leftOperand, std::uint32_t pos)
{
    for (;;) {
        // ">" may be the start of ">>", ">=" and so on.
        reScanGreaterToken();
        const int newPrecedence = getBinaryOperatorPrecedence(token_);
        // "**" is the only operator that takes what is on its right first.
        const bool consume = token_ == Kind::AsteriskAsteriskToken ? newPrecedence >= precedence : newPrecedence > precedence;
        if (!consume || (token_ == Kind::InKeyword && isInContext(NodeFlags::DisallowInContext)))
            return leftOperand;
        // On a new line an "in" with escapes is a name.
        if ((token_ == Kind::InKeyword || token_ == Kind::InstanceOfKeyword) && hasPrecedingLineBreak() && nodeIsPresent(leftOperand) &&
            (scanner_.tokenFlags() & (TokenFlags::UnicodeEscape | TokenFlags::ExtendedUnicodeEscape)))
            return leftOperand;
        if ((leftOperand->kind == Kind::AsExpression || leftOperand->kind == Kind::SatisfiesExpression) && token_ != Kind::AsKeyword &&
            token_ != Kind::SatisfiesKeyword) {
            // Without the types it must mean the same: not so in "a + b as T * c".
            const Node* inner = leftOperand;
            while (inner->kind == Kind::AsExpression || inner->kind == Kind::SatisfiesExpression)
                inner = inner->expression;
            if (inner->kind == Kind::BinaryExpression) {
                const int innerPrecedence = getBinaryOperatorPrecedence(inner->token->kind);
                if (token_ == Kind::AsteriskAsteriskToken ? newPrecedence >= innerPrecedence : newPrecedence > innerPrecedence)
                    return leftOperand;
            }
            if (token_ == Kind::AsteriskAsteriskToken)
                checkLeftSideOfExponentiation(inner);
        }
        if (token_ == Kind::AsKeyword || token_ == Kind::SatisfiesKeyword) {
            // On the next line it is a name: "var x = foo" and then "as (Bar)".
            if (hasPrecedingLineBreak())
                return leftOperand;
            Node* n = make(token_ == Kind::AsKeyword ? Kind::AsExpression : Kind::SatisfiesExpression);
            nextToken();
            n->expression = leftOperand;
            n->type = parseType();
            leftOperand = finishNode(n, pos);
        } else {
            Node* operatorToken = parseTokenNode();
            leftOperand = makeBinaryExpression(leftOperand, operatorToken, parseBinaryExpressionOrHigher(newPrecedence), pos);
        }
    }
}

bool Parser::isUpdateExpression() const noexcept
{
    switch (token_) {
        case Kind::PlusToken: case Kind::MinusToken: case Kind::TildeToken: case Kind::ExclamationToken: case Kind::DeleteKeyword:
        case Kind::TypeOfKeyword: case Kind::VoidKeyword: case Kind::AwaitKeyword:
            return false;
        case Kind::LessThanToken: return file_.languageVariant == LanguageVariant::JSX;  // else a type assertion
        default: return true;
    }
}

Node* Parser::parseUnaryExpressionOrHigher()
{
    if (isUpdateExpression()) {
        const std::uint32_t pos = nodePos();
        Node* update = parseUpdateExpression();
        return token_ == Kind::AsteriskAsteriskToken ? parseBinaryExpressionRest(getBinaryOperatorPrecedence(token_), update, pos) : update;
    }
    Node* simple = parseSimpleUnaryExpression();
    if (token_ == Kind::AsteriskAsteriskToken)
        checkLeftSideOfExponentiation(simple);
    return simple;
}

/// "-x ** y" needs parentheses.
void Parser::checkLeftSideOfExponentiation(const Node* n)
{
    Kind unaryOperator;
    switch (n->kind) {
        case Kind::TypeAssertionExpression:
            parseErrorAtNode(n, Diagnostics::A_type_assertion_expression_is_not_allowed_in_the_left_hand_side_of_an_exponentiation_expression_Consider_enclosing_the_expression_in_parentheses);
            return;
        case Kind::PrefixUnaryExpression:
            if (n->op == Kind::PlusPlusToken || n->op == Kind::MinusMinusToken)
                return;
            unaryOperator = n->op;
            break;
        case Kind::DeleteExpression: unaryOperator = Kind::DeleteKeyword; break;
        case Kind::TypeOfExpression: unaryOperator = Kind::TypeOfKeyword; break;
        case Kind::VoidExpression: unaryOperator = Kind::VoidKeyword; break;
        case Kind::AwaitExpression: unaryOperator = Kind::AwaitKeyword; break;
        default: return;
    }
    parseErrorAtNode(n, Diagnostics::An_unary_expression_with_the_0_operator_is_not_allowed_in_the_left_hand_side_of_an_exponentiation_expression_Consider_enclosing_the_expression_in_parentheses,
                     tokenToString(unaryOperator));
}

bool Parser::isAwaitExpression()
{
    if (token_ != Kind::AwaitKeyword)
        return false;
    if (isInContext(NodeFlags::AwaitContext))
        return true;
    return lookAhead([&] {
        nextToken();
        return isLiteralPropertyName() && !hasPrecedingLineBreak();
    });
}

Node* Parser::parseSimpleUnaryExpression()
{
    const std::uint32_t pos = nodePos();
    Kind kind;
    switch (token_) {
        case Kind::PlusToken: case Kind::MinusToken: case Kind::TildeToken: case Kind::ExclamationToken:
            kind = Kind::PrefixUnaryExpression;
            break;
        case Kind::DeleteKeyword: kind = Kind::DeleteExpression; break;
        case Kind::TypeOfKeyword: kind = Kind::TypeOfExpression; break;
        case Kind::VoidKeyword: kind = Kind::VoidExpression; break;
        case Kind::LessThanToken: {
            // In JSX "+ <foo> bar" is no type assertion.
            if (file_.languageVariant == LanguageVariant::JSX)
                return parseJsxElementOrSelfClosingElementOrFragment(true, -1, nullptr, true);
            Node* n = make(Kind::TypeAssertionExpression);
            parseExpected(Kind::LessThanToken);
            n->type = parseType();
            parseExpected(Kind::GreaterThanToken);
            n->expression = parseSimpleUnaryExpression();
            return finishNode(n, pos);
        }
        case Kind::AwaitKeyword:
            if (!isAwaitExpression())
                return parseUpdateExpression();
            kind = Kind::AwaitExpression;
            break;
        default: return parseUpdateExpression();
    }
    Node* n = make(kind);
    if (kind == Kind::PrefixUnaryExpression)
        n->op = token_;
    nextToken();
    n->expression = parseSimpleUnaryExpression();
    return finishNode(n, pos);
}

Node* Parser::parseUpdateExpression()
{
    const std::uint32_t pos = nodePos();
    if (token_ == Kind::PlusPlusToken || token_ == Kind::MinusMinusToken) {
        Node* n = make(Kind::PrefixUnaryExpression);
        n->op = token_;
        nextToken();
        n->expression = parseLeftHandSideExpressionOrHigher();
        return finishNode(n, pos);
    }
    if (file_.languageVariant == LanguageVariant::JSX && token_ == Kind::LessThanToken &&
        lookAhead([&] { nextToken(); return tokenIsIdentifierOrKeyword(token_) || token_ == Kind::GreaterThanToken; }))
        return parseJsxElementOrSelfClosingElementOrFragment(true);
    Node* expression = parseLeftHandSideExpressionOrHigher();
    if ((token_ == Kind::PlusPlusToken || token_ == Kind::MinusMinusToken) && !hasPrecedingLineBreak()) {
        Node* n = make(Kind::PostfixUnaryExpression);
        n->op = token_;
        n->expression = expression;
        nextToken();
        return finishNode(n, pos);
    }
    return expression;
}

Node* Parser::parseLeftHandSideExpressionOrHigher()
{
    const std::uint32_t pos = nodePos();
    Node* expression;
    if (token_ == Kind::ImportKeyword && lookAhead([&] { nextToken(); return token_ == Kind::OpenParenToken || token_ == Kind::LessThanToken; })) {
        // import("x"), an ordinary call of the keyword
        expression = parseTokenNode();
    } else if (token_ == Kind::ImportKeyword && lookAhead([&] { return nextToken() == Kind::DotToken; })) {
        // import.meta, import.defer("x"), import.source("x")
        nextToken();
        nextToken();
        Node* n = make(Kind::MetaProperty);
        n->op = Kind::ImportKeyword;
        if ((scanner_.tokenValue() == "defer" || scanner_.tokenValue() == "source") &&
            (scanner_.tokenFlags() & (TokenFlags::UnicodeEscape | TokenFlags::ExtendedUnicodeEscape)))
            parseErrorAtCurrentToken(Diagnostics::Keywords_cannot_contain_escape_characters);
        n->name = parseIdentifierName();
        expression = finishNode(n, pos);
        references_.push_back(expression);
    } else if (token_ == Kind::SuperKeyword) {
        expression = parseSuperExpression();
    } else {
        expression = parsePrimaryExpression();
        expression = parseMemberExpressionRest(pos, expression, true);
    }
    return parseCallExpressionRest(pos, expression);
}

Node* Parser::parseSuperExpression()
{
    const std::uint32_t pos = nodePos();
    Node* expression = parseTokenNode();
    if (token_ == Kind::LessThanToken) {
        const std::uint32_t start = nodePos();
        const NodeList typeArguments = parseTypeArgumentsInExpression();
        if (typeArguments.present()) {
            if (isTemplateStartOfTaggedTemplate()) {
                // As for "super" with a template and no type arguments, only the missing name of a member is an error.
                parseErrorAtCurrentToken(Diagnostics::super_must_be_followed_by_an_argument_list_or_member_access);
                Node* const name = make(Kind::Identifier);
                name->text = intern("");
                name->pos = name->end = start;
                Node* const access = make(Kind::PropertyAccessExpression);
                access->expression = expression;
                access->name = name;
                finishNode(access, pos);
                access->end = start;
                return parseTaggedTemplateRest(pos, access, nullptr, typeArguments);
            }
            parseErrorAt(start, scanner_.tokenFullStart(), Diagnostics::super_may_not_use_type_arguments);
            Node* n = make(Kind::ExpressionWithTypeArguments);
            n->expression = expression;
            n->typeParameters = typeArguments;
            expression = finishNode(n, pos);
        }
    }
    if (token_ == Kind::OpenParenToken || token_ == Kind::DotToken || token_ == Kind::OpenBracketToken)
        return expression;
    // Nothing else can follow "super": ask for a dot, and read what comes as a property.
    parseExpected(Kind::DotToken, &Diagnostics::super_must_be_followed_by_an_argument_list_or_member_access);
    Node* n = make(Kind::PropertyAccessExpression);
    n->expression = expression;
    n->name = parseRightSideOfDot(true, true, true);
    return finishNode(n, pos);
}

/// In "a?.b!.c" the "!" is part of the chain.
bool Parser::tryReparseOptionalChain(Node* node)
{
    if (node->flags & NodeFlags::OptionalChain)
        return true;
    Node* expression = node;
    while (expression->kind == Kind::NonNullExpression && !(expression->flags & NodeFlags::OptionalChain))
        expression = expression->expression;
    if (expression == node || !(expression->flags & NodeFlags::OptionalChain))
        return false;
    for (; node != expression; node = node->expression)
        node->flags |= NodeFlags::OptionalChain;
    return true;
}

Node* Parser::parsePropertyAccessExpressionRest(std::uint32_t pos, Node* expression, Node* questionDotToken)
{
    Node* n = make(Kind::PropertyAccessExpression);
    n->name = parseRightSideOfDot(true, true, true);
    n->token = questionDotToken;
    n->expression = expression;
    if (questionDotToken || tryReparseOptionalChain(expression)) {
        n->flags |= NodeFlags::OptionalChain;
        if (n->name->kind == Kind::PrivateIdentifier)
            parseErrorAtNode(n->name, Diagnostics::An_optional_chain_cannot_contain_private_identifiers);
    }
    if (expression->kind == Kind::ExpressionWithTypeArguments && expression->typeParameters.present()) {
        const std::uint32_t start = expression->typeParameters.pos() - 1;
        parseErrorAt(start, skipBlanksAndComments(text_, expression->typeParameters.endPos()) + 1,
                     Diagnostics::An_instantiation_expression_cannot_be_followed_by_a_property_access);
    }
    return finishNode(n, pos);
}

Node* Parser::parseElementAccessExpressionRest(std::uint32_t pos, Node* expression, Node* questionDotToken)
{
    Node* n = make(Kind::ElementAccessExpression);
    n->expression = expression;
    n->token = questionDotToken;
    if (token_ == Kind::CloseBracketToken) {
        const std::uint32_t at = scanner_.tokenFullStart();
        n->initializer = makeIdentifier({}, at, at);
        parseErrorAt(at, at, Diagnostics::An_element_access_expression_should_take_an_argument);
    } else {
        n->initializer = allowInAnd(&Parser::parseExpression);
    }
    parseExpected(Kind::CloseBracketToken);
    if (questionDotToken || tryReparseOptionalChain(expression))
        n->flags |= NodeFlags::OptionalChain;
    return finishNode(n, pos);
}

Node* Parser::parseTaggedTemplateRest(std::uint32_t pos, Node* tag, Node* questionDotToken, NodeList typeArguments)
{
    Node* n = make(Kind::TaggedTemplateExpression);
    n->expression = tag;
    n->token = questionDotToken;
    n->typeParameters = typeArguments;
    if (token_ == Kind::NoSubstitutionTemplateLiteral) {
        token_ = scanner_.reScanTemplateToken(true);
        n->body = parseLiteralNode();
    } else {
        n->body = parseTemplateExpression(true);
    }
    if (questionDotToken || (tag->flags & NodeFlags::OptionalChain))
        n->flags |= NodeFlags::OptionalChain;
    return finishNode(n, pos);
}

bool Parser::isStartOfOptionalPropertyOrElementAccessChain()
{
    return token_ == Kind::QuestionDotToken && lookAhead([&] {
        nextToken();
        return tokenIsIdentifierOrKeyword(token_) || token_ == Kind::OpenBracketToken || isTemplateStartOfTaggedTemplate();
    });
}

Node* Parser::parseMemberExpressionRest(std::uint32_t pos, Node* expression, bool allowOptionalChain)
{
    for (;;) {
        Node* questionDot = nullptr;
        bool isPropertyAccess;
        if (allowOptionalChain && isStartOfOptionalPropertyOrElementAccessChain()) {
            questionDot = parseExpectedToken(Kind::QuestionDotToken);
            isPropertyAccess = tokenIsIdentifierOrKeyword(token_);
        } else {
            isPropertyAccess = parseOptional(Kind::DotToken);
        }
        if (isPropertyAccess) {
            expression = parsePropertyAccessExpressionRest(pos, expression, questionDot);
            continue;
        }
        // After a decorator "[" starts a computed name.
        if ((questionDot || !isInContext(NodeFlags::DecoratorContext)) && parseOptional(Kind::OpenBracketToken)) {
            expression = parseElementAccessExpressionRest(pos, expression, questionDot);
            continue;
        }
        if (isTemplateStartOfTaggedTemplate()) {
            // The type arguments before a template are the template's.
            expression = !questionDot && expression->kind == Kind::ExpressionWithTypeArguments
                             ? parseTaggedTemplateRest(pos, expression->expression, questionDot, expression->typeParameters)
                             : parseTaggedTemplateRest(pos, expression, questionDot, NodeList());
            continue;
        }
        if (!questionDot) {
            if (token_ == Kind::ExclamationToken && !hasPrecedingLineBreak()) {
                nextToken();
                Node* n = make(Kind::NonNullExpression);
                n->expression = expression;
                expression = finishNode(n, pos);
                continue;
            }
            const NodeList typeArguments = parseTypeArgumentsInExpression();
            if (typeArguments.present()) {
                Node* n = make(Kind::ExpressionWithTypeArguments);
                n->expression = expression;
                n->typeParameters = typeArguments;
                expression = finishNode(n, pos);
                continue;
            }
        }
        return expression;
    }
}

Node* Parser::parseCallExpressionRest(std::uint32_t pos, Node* expression)
{
    for (;;) {
        expression = parseMemberExpressionRest(pos, expression, true);
        NodeList typeArguments;
        Node* questionDot = parseOptionalToken(Kind::QuestionDotToken);
        if (questionDot) {
            typeArguments = parseTypeArgumentsInExpression();
            if (isTemplateStartOfTaggedTemplate()) {
                expression = parseTaggedTemplateRest(pos, expression, questionDot, typeArguments);
                continue;
            }
        }
        if (typeArguments.present() || token_ == Kind::OpenParenToken) {
            // The type arguments before "(" are the call's.
            if (!questionDot && expression->kind == Kind::ExpressionWithTypeArguments) {
                typeArguments = expression->typeParameters;
                expression = expression->expression;
            }
            Node* n = make(Kind::CallExpression);
            n->expression = expression;
            n->token = questionDot;
            n->typeParameters = typeArguments;
            n->list = parseArgumentList();
            if (questionDot || tryReparseOptionalChain(expression))
                n->flags |= NodeFlags::OptionalChain;
            const bool isImport = expression->kind == Kind::ImportKeyword ||
                                  (expression->kind == Kind::MetaProperty && expression->op == Kind::ImportKeyword);
            if (isImport || (isJavaScript() && expression->kind == Kind::Identifier && str(expression->text) == "require"))
                references_.push_back(n);
            if (isJavaScript() && !commonJsIndicator_ && isCommonJsIndicator(n))
                commonJsIndicator_ = n;
            expression = finishNode(n, pos);
            continue;
        }
        if (questionDot) {
            // "?." and nothing after it.
            Node* n = make(Kind::PropertyAccessExpression);
            n->name = createMissingNode(Kind::Identifier, false, &Diagnostics::Identifier_expected);
            n->expression = expression;
            n->token = questionDot;
            n->flags |= NodeFlags::OptionalChain;
            expression = finishNode(n, pos);
        }
        return expression;
    }
}

/// "<T>" in an expression, when what follows says that these are type arguments and no comparisons.
NodeList Parser::parseTypeArgumentsInExpression()
{
    // Never in a JavaScript file: there "a<b>(c)" compares.
    if (isJavaScript())
        return NodeList();
    const Mark m = mark();
    if (reScanLessThanToken() != Kind::LessThanToken) {
        rewind(m);
        return NodeList();
    }
    nextToken();
    const NodeList typeArguments = parseDelimitedList(ParsingContext::TypeArguments, [&] { return parseType(); });
    if (reScanGreaterToken() == Kind::GreaterThanToken) {
        nextToken();
        if (typeArguments.present() && canFollowTypeArgumentsInExpression())
            return typeArguments;
    }
    rewind(m);
    return NodeList();
}

bool Parser::canFollowTypeArgumentsInExpression()
{
    switch (token_) {
        case Kind::OpenParenToken: case Kind::NoSubstitutionTemplateLiteral: case Kind::TemplateHead:
            return true;  // a call, a tagged template
        case Kind::LessThanToken: case Kind::GreaterThanToken: case Kind::PlusToken: case Kind::MinusToken:
            return false;  // "a<b>>c", "a<b>+c": comparisons
        default:
            // Else only where no expression goes on.
            return hasPrecedingLineBreak() || isBinaryOperator() || !isStartOfExpression();
    }
}

Node* Parser::parseArgumentOrArrayLiteralElement()
{
    const std::uint32_t pos = nodePos();
    if (token_ == Kind::DotDotDotToken) {
        Node* n = make(Kind::SpreadElement);
        nextToken();
        n->expression = parseAssignment();
        return finishNode(n, pos);
    }
    if (token_ == Kind::CommaToken)
        return finishNode(make(Kind::OmittedExpression), pos);
    return parseAssignment();
}

NodeList Parser::parseArgumentList()
{
    parseExpected(Kind::OpenParenToken);
    const NodeList result = parseDelimitedList(ParsingContext::ArgumentExpressions, [&] {
        return inContext(0, NodeFlags::DisallowInContext | NodeFlags::DecoratorContext, [&] { return parseArgumentOrArrayLiteralElement(); });
    });
    parseExpected(Kind::CloseParenToken);
    return result;
}

Node* Parser::parsePrimaryExpression()
{
    switch (token_) {
        case Kind::NoSubstitutionTemplateLiteral:
            if (scanner_.tokenFlags() & TokenFlags::IsInvalid)
                token_ = scanner_.reScanTemplateToken(false);
            return parseLiteralNode();
        case Kind::NumericLiteral: case Kind::BigIntLiteral: case Kind::StringLiteral: return parseLiteralNode();
        case Kind::ThisKeyword: case Kind::SuperKeyword: case Kind::NullKeyword: case Kind::TrueKeyword: case Kind::FalseKeyword:
            return parseTokenNode();
        case Kind::OpenParenToken: return parseParenthesizedExpression();
        case Kind::OpenBracketToken: return parseArrayLiteralExpression();
        case Kind::OpenBraceToken: return parseObjectLiteralExpression();
        case Kind::AsyncKeyword:
            // "async function" on one line; else a name.
            if (lookAhead([&] { return nextToken() == Kind::FunctionKeyword && !hasPrecedingLineBreak(); }))
                return parseFunctionExpression();
            break;
        case Kind::AtToken: return parseDecoratedExpression();
        case Kind::ClassKeyword: return parseClassDeclarationOrExpression(nodePos(), jsDocInfo(), NodeList(), Kind::ClassExpression);
        case Kind::FunctionKeyword: return parseFunctionExpression();
        case Kind::NewKeyword: return parseNewExpressionOrNewDotTarget();
        case Kind::SlashToken: case Kind::SlashEqualsToken:
            token_ = scanner_.reScanSlashToken();
            if (token_ == Kind::RegularExpressionLiteral)
                return parseLiteralNode();
            break;
        case Kind::TemplateHead: return parseTemplateExpression(false);
        case Kind::PrivateIdentifier: return parsePrivateIdentifier();
        default: break;
    }
    return parseIdentifier(&Diagnostics::Expression_expected);
}

Node* Parser::parseParenthesizedExpression()
{
    const std::uint32_t pos = nodePos();
    const JSDocInfo jsDoc = jsDocInfo();
    Node* n = make(Kind::ParenthesizedExpression);
    parseExpected(Kind::OpenParenToken);
    n->expression = allowInAnd(&Parser::parseExpression);
    parseExpected(Kind::CloseParenToken);
    return finishNode(n, pos, jsDoc);
}

Node* Parser::parseArrayLiteralExpression()
{
    const std::uint32_t pos = nodePos();
    Node* n = make(Kind::ArrayLiteralExpression);
    const bool openParsed = parseExpected(Kind::OpenBracketToken);
    if (hasPrecedingLineBreak())
        n->flags |= NodeFlags::MultiLine;
    n->list = parseDelimitedList(ParsingContext::ArrayLiteralMembers, [&] { return parseArgumentOrArrayLiteralElement(); });
    parseExpectedMatchingBrackets(Kind::OpenBracketToken, Kind::CloseBracketToken, openParsed, pos);
    return finishNode(n, pos);
}

Node* Parser::parseObjectLiteralElement()
{
    const std::uint32_t pos = nodePos();
    const JSDocInfo jsDoc = jsDocInfo();
    if (parseOptional(Kind::DotDotDotToken)) {
        Node* n = make(Kind::SpreadAssignment);
        n->expression = parseAssignment();
        return finishNode(n, pos, jsDoc);
    }
    const NodeList modifiers = parseModifiers(true);
    if (parseContextualModifier(Kind::GetKeyword))
        return parseAccessorDeclaration(pos, jsDoc, modifiers, Kind::GetAccessor, SignatureContext::None);
    if (parseContextualModifier(Kind::SetKeyword))
        return parseAccessorDeclaration(pos, jsDoc, modifiers, Kind::SetAccessor, SignatureContext::None);
    Node* asterisk = parseOptionalToken(Kind::AsteriskToken);
    const bool tokenIsIdentifier = isIdentifier();
    Node* name = parsePropertyName();
    // "?" and "!" are wrong here, and the checker says so.
    Node* question = parseOptionalToken(Kind::QuestionToken);
    Node* exclamation = parseOptionalToken(Kind::ExclamationToken);
    if (asterisk || token_ == Kind::OpenParenToken || token_ == Kind::LessThanToken)
        return parseMethodDeclaration(pos, jsDoc, modifiers, asterisk, name, question, exclamation, nullptr);
    // "{ x }", and "{ x = 1 }", which only a pattern may have.
    Node* n;
    if (tokenIsIdentifier && token_ != Kind::ColonToken) {
        n = make(Kind::ShorthandPropertyAssignment);
        if (parseOptional(Kind::EqualsToken))
            n->initializer = allowInAnd(&Parser::parseAssignment);
    } else {
        n = make(Kind::PropertyAssignment);
        parseExpected(Kind::ColonToken);
        n->initializer = allowInAnd(&Parser::parseAssignment);
    }
    setModifiers(n, modifiers);
    n->name = name;
    n->token = question ? question : exclamation;
    return finishNode(n, pos, jsDoc);
}

Node* Parser::parseObjectLiteralExpression()
{
    const std::uint32_t pos = nodePos();
    Node* n = make(Kind::ObjectLiteralExpression);
    const bool openParsed = parseExpected(Kind::OpenBraceToken);
    if (hasPrecedingLineBreak())
        n->flags |= NodeFlags::MultiLine;
    n->list = parseDelimitedList(ParsingContext::ObjectLiteralMembers, [&] { return parseObjectLiteralElement(); }, true);
    parseExpectedMatchingBrackets(Kind::OpenBraceToken, Kind::CloseBraceToken, openParsed, pos);
    return finishNode(n, pos);
}

Node* Parser::parseFunctionExpression()
{
    // Not in the context of a decorator: "@((function () { ... })())".
    const std::uint32_t saved = contextFlags_;
    setContext(NodeFlags::DecoratorContext, false);
    const std::uint32_t pos = nodePos();
    const JSDocInfo jsDoc = jsDocInfo();
    Node* n = make(Kind::FunctionExpression);
    const std::size_t base = stack_.size();
    const std::uint32_t modifiersPos = scanner_.tokenFullStart();
    while (Node* m = tryParseModifier(false, false, false))
        stack_.push_back(m);
    if (stack_.size() > base)
        setModifiers(n, makeList(base, modifiersPos, scanner_.tokenFullStart()));
    parseExpected(Kind::FunctionKeyword);
    n->expression = parseOptionalToken(Kind::AsteriskToken);
    const bool isAsync = (n->modifierFlags & ModifierFlags::Async) != 0;
    const unsigned flags = (n->expression ? unsigned(SignatureContext::Yield) : 0u) | (isAsync ? unsigned(SignatureContext::Await) : 0u);
    // The function's name is inside the function, as to "yield" and "await".
    n->name = inContext((n->expression ? std::uint32_t(NodeFlags::YieldContext) : 0) | (isAsync ? std::uint32_t(NodeFlags::AwaitContext) : 0), 0,
                        [&] { return isBindingIdentifier() ? parseBindingIdentifier() : nullptr; });
    n->typeParameters = parseTypeParameters();
    n->list = parseParameters(flags);
    n->type = parseReturnType(Kind::ColonToken, false);
    n->body = parseFunctionBlock(flags);
    contextFlags_ = saved;
    return finishNode(n, pos, jsDoc);
}

Node* Parser::parseNewExpressionOrNewDotTarget()
{
    const std::uint32_t pos = nodePos();
    parseExpected(Kind::NewKeyword);
    if (parseOptional(Kind::DotToken)) {
        Node* n = make(Kind::MetaProperty);
        n->op = Kind::NewKeyword;
        n->name = parseIdentifierName();
        return finishNode(n, pos);
    }
    const std::uint32_t expressionPos = nodePos();
    Node* expression = parsePrimaryExpression();
    expression = parseMemberExpressionRest(expressionPos, expression, false);
    Node* n = make(Kind::NewExpression);
    if (expression->kind == Kind::ExpressionWithTypeArguments) {
        n->typeParameters = expression->typeParameters;
        expression = expression->expression;
    }
    if (token_ == Kind::QuestionDotToken)
        parseErrorAtCurrentToken(Diagnostics::Invalid_optional_chain_from_new_expression_Did_you_mean_to_call_0,
                                 text_.substr(expression->pos, expression->end - expression->pos));
    n->expression = expression;
    if (token_ == Kind::OpenParenToken)
        n->list = parseArgumentList();
    return finishNode(n, pos);
}

Node* Parser::parseDecoratedExpression()
{
    const std::uint32_t pos = nodePos();
    const JSDocInfo jsDoc = jsDocInfo();
    const NodeList modifiers = parseModifiers(true);
    if (token_ == Kind::ClassKeyword)
        return parseClassDeclarationOrExpression(pos, jsDoc, modifiers, Kind::ClassExpression);
    return createMissingNode(Kind::Identifier, true, &Diagnostics::Expression_expected);
}

// ------------------------------------------------------------------ JSX ---

namespace {

bool tagNamesAreEquivalent(const Node* a, const Node* b) noexcept
{
    if (a->kind != b->kind)
        return false;
    switch (a->kind) {
        case Kind::Identifier: return a->text == b->text;
        case Kind::ThisKeyword: return true;
        case Kind::JsxNamespacedName: return a->expression->text == b->expression->text && a->name->text == b->name->text;
        case Kind::PropertyAccessExpression:
            return a->name->text == b->name->text && tagNamesAreEquivalent(a->expression, b->expression);
        default: return false;
    }
}

}  // namespace

/// "topInvalidNodePosition" is where the first of several elements without a common parent starts, or -1.
Node* Parser::parseJsxElementOrSelfClosingElementOrFragment(bool inExpressionContext, std::int64_t topInvalidNodePosition,
                                                            const Node* openingTag, bool mustBeUnary)
{
    const std::uint32_t pos = nodePos(), fullStart = scanner_.tokenFullStart();
    Node* opening = parseJsxOpeningOrSelfClosingElementOrOpeningFragment(inExpressionContext);
    Node* result = opening;
    references_.push_back(opening);
    if (opening->kind == Kind::JsxOpeningElement) {
        result = make(Kind::JsxElement);
        result->expression = opening;
        result->list = parseJsxChildren(opening);
        Node* last = result->list.empty() ? nullptr : result->list.back();
        const auto isMismatch = [](const Node* e) { return !tagNamesAreEquivalent(e->expression->name, e->body->name); };
        if (last && last->kind == Kind::JsxElement && isMismatch(last) && tagNamesAreEquivalent(opening->name, last->body->name)) {
            // A child without its closing tag took this element's: <div>(...<span>...</div>) becomes
            // <div>(...<span>...</>)</div>. The error was reported with the child.
            Node* closing = last->body;
            const std::uint32_t end = last->list.endPos();
            Node* newClosing = make(Kind::JsxClosingElement);
            newClosing->name = makeIdentifier({}, end, end);
            last->body = finishNodeAt(newClosing, end, end);
            last->end = end;
            last->flags &= ~(NodeFlags::ThisNodeHasError | NodeFlags::ThisNodeOrAnySubNodesHasError);
            adoptAll(last);
            NodeList(result->list).p->endPos = end;
            result->body = closing;
        } else {
            result->body = parseJsxClosingElement(opening, inExpressionContext);
            if (!tagNamesAreEquivalent(opening->name, result->body->name)) {
                const auto textOf = [&](const Node* n) { return text_.substr(n->pos, n->end - n->pos); };
                // When the closing tag is the parent's, the opening one is wrong; else the closing one.
                // The error starts right after the "<" or "</", but at a missing name when there is none.
                const auto startOf = [](std::uint32_t afterToken, const Node* name) { return name->pos == name->end ? name->pos : afterToken; };
                const Node* closing = result->body;
                if (openingTag && openingTag->kind == Kind::JsxOpeningElement && tagNamesAreEquivalent(closing->name, openingTag->name))
                    parseErrorAt(startOf(opening->pos + 1, opening->name), opening->name->end,
                                 Diagnostics::JSX_element_0_has_no_corresponding_closing_tag, textOf(opening->name));
                else
                    parseErrorAt(startOf(closing->pos + 2, closing->name), closing->name->end,
                                 Diagnostics::Expected_corresponding_JSX_closing_tag_for_0, textOf(opening->name));
            }
        }
        finishNode(result, pos);
    } else if (opening->kind == Kind::JsxOpeningFragment) {
        result = make(Kind::JsxFragment);
        result->expression = opening;
        const std::uint32_t saved = fragmentFullStart_;
        fragmentFullStart_ = fullStart;
        result->list = parseJsxChildren(opening);
        fragmentFullStart_ = saved;
        result->body = parseJsxClosingFragment(inExpressionContext);
        finishNode(result, pos);
    }
    // "<div></div><div></div>" is no comparison: read the second element too and ask for one parent.
    if (!mustBeUnary && inExpressionContext && token_ == Kind::LessThanToken) {
        const std::int64_t top = topInvalidNodePosition < 0 ? std::int64_t(result->pos) : topInvalidNodePosition;
        Node* invalid = tryParse([&] { return parseJsxElementOrSelfClosingElementOrFragment(true, top); });
        if (invalid) {
            Node* n = make(Kind::BinaryExpression);
            n->expression = result;
            n->token = createMissingNode(Kind::CommaToken, false);
            n->token->pos = n->token->end = invalid->pos;
            n->initializer = invalid;
            parseErrorAt(std::uint32_t(top), invalid->end, Diagnostics::JSX_expressions_must_have_one_parent_element);
            return finishNode(n, pos);
        }
    }
    return result;
}

/// Null at the end of the children.
Node* Parser::parseJsxChild(const Node* openingTag, Kind token)
{
    switch (token) {
        case Kind::EndOfFileToken:
            // The error is at the tag that is not closed, not at the end of the file.
            if (openingTag->kind == Kind::JsxOpeningFragment)
                parseErrorAt(fragmentFullStart_, openingTag->end, Diagnostics::JSX_fragment_has_no_corresponding_closing_tag);
            else
                parseErrorAtNode(openingTag->name, Diagnostics::JSX_element_0_has_no_corresponding_closing_tag,
                                 text_.substr(openingTag->name->pos, openingTag->name->end - openingTag->name->pos));
            return nullptr;
        case Kind::JsxText: case Kind::JsxTextAllWhiteSpaces: {
            const std::uint32_t pos = nodePos();
            Node* n = make(Kind::JsxText);
            n->text = atom(scanner_.tokenValue());
            if (token == Kind::JsxTextAllWhiteSpaces)
                n->op = Kind::JsxTextAllWhiteSpaces;
            scanJsxText();
            return finishNode(n, pos);  // (blanks at the start are a part of the text: an error is shown there)
        }
        case Kind::OpenBraceToken: return parseJsxExpression(false);
        case Kind::LessThanToken: return parseJsxElementOrSelfClosingElementOrFragment(false, -1, openingTag);
        default: return nullptr;
    }
}

NodeList Parser::parseJsxChildren(const Node* openingTag)
{
    const std::size_t base = stack_.size();
    const std::uint32_t pos = scanner_.tokenFullStart();
    const std::uint32_t saved = parsingContext_;
    parsingContext_ |= 1u << unsigned(ParsingContext::JsxChildren);
    for (;;) {
        // (token_ stays what it was, as in TypeScript: the errors after a wrong "<<" depend on that.)
        Node* child = parseJsxChild(openingTag, scanner_.reScanJsxToken());
        if (!child)
            break;
        stack_.push_back(child);
        // A child that took the closing tag of this element ends it.
        if (openingTag->kind == Kind::JsxOpeningElement && child->kind == Kind::JsxElement &&
            !tagNamesAreEquivalent(child->expression->name, child->body->name) && tagNamesAreEquivalent(openingTag->name, child->body->name))
            break;
    }
    const std::uint32_t end = scanner_.tokenFullStart();
    parsingContext_ = saved;
    return makeList(base, pos, end);
}

Node* Parser::parseJsxOpeningOrSelfClosingElementOrOpeningFragment(bool inExpressionContext)
{
    const std::uint32_t pos = nodePos();
    parseExpected(Kind::LessThanToken);
    if (token_ == Kind::GreaterThanToken) {
        scanJsxText();
        return finishNode(make(Kind::JsxOpeningFragment), pos);
    }
    Node* n = make(Kind::JsxOpeningElement);
    n->name = parseJsxElementName();
    if (!isJavaScript())
        n->typeParameters = tryParseTypeArguments();
    const std::uint32_t attributesPos = nodePos();
    Node* attributes = make(Kind::JsxAttributes);
    attributes->list = parseList(ParsingContext::JsxAttributes, [&] { return parseJsxAttribute(); });
    n->body = finishNode(attributes, attributesPos);
    if (token_ == Kind::GreaterThanToken) {
        // The text starts right after ">", with its blanks.
        scanJsxText();
        return finishNode(n, pos);
    }
    n->kind = Kind::JsxSelfClosingElement;
    parseExpected(Kind::SlashToken);
    if (parseExpected(Kind::GreaterThanToken, nullptr, false)) {
        if (inExpressionContext)
            nextToken();
        else
            scanJsxText();
    }
    return finishNode(n, pos);
}

/// A name of JSX, which has "-" in it.
Node* Parser::parseJsxName(bool& isThis)
{
    token_ = scanner_.scanJsxIdentifier();
    isThis = token_ == Kind::ThisKeyword;
    if (token_ == Kind::PrivateIdentifier) {
        parseErrorAtCurrentToken(Diagnostics::Identifier_expected);
        nextToken();
        return makeIdentifier({}, scanner_.tokenFullStart(), scanner_.tokenFullStart());
    }
    return parseIdentifierNameErrorOnUnicodeEscapeSequence();
}

/// "x", "a:b" or "this".
Node* Parser::parseJsxTagName()
{
    const std::uint32_t pos = nodePos();
    bool isThis = false;
    Node* name = parseJsxName(isThis);
    if (parseOptional(Kind::ColonToken)) {
        Node* n = make(Kind::JsxNamespacedName);
        n->expression = name;
        n->name = parseJsxName(isThis);
        return finishNode(n, pos);
    }
    return isThis ? finishNode(make(Kind::ThisKeyword), pos) : name;
}

Node* Parser::parseJsxElementName()
{
    const std::uint32_t pos = nodePos();
    Node* expression = parseJsxTagName();
    if (expression->kind == Kind::JsxNamespacedName)
        return expression;  // "a:b.c" is not allowed
    while (parseOptional(Kind::DotToken)) {
        Node* n = make(Kind::PropertyAccessExpression);
        n->expression = expression;
        n->name = parseRightSideOfDot(true, false, false);
        expression = finishNode(n, pos);
    }
    return expression;
}

Node* Parser::parseJsxExpression(bool inExpressionContext)
{
    const std::uint32_t pos = nodePos();
    if (!parseExpected(Kind::OpenBraceToken))
        return nullptr;
    Node* n = make(Kind::JsxExpression);
    if (token_ != Kind::CloseBraceToken) {
        if (!inExpressionContext)
            n->token = parseOptionalToken(Kind::DotDotDotToken);
        // Only an assignment expression is allowed; the checker reports a comma.
        n->expression = parseExpression();
    }
    if (inExpressionContext)
        parseExpected(Kind::CloseBraceToken);
    else if (parseExpected(Kind::CloseBraceToken, nullptr, false))
        scanJsxText();
    return finishNode(n, pos);
}

Node* Parser::parseJsxAttributeValue()
{
    if (token_ != Kind::EqualsToken)
        return nullptr;
    token_ = scanner_.scanJsxAttributeValue();
    if (token_ == Kind::StringLiteral)
        return parseLiteralNode();
    if (token_ == Kind::OpenBraceToken)
        return parseJsxExpression(true);
    if (token_ == Kind::LessThanToken)
        return parseJsxElementOrSelfClosingElementOrFragment(true, -1, nullptr, true);
    parseErrorAtCurrentToken(Diagnostics::or_JSX_element_expected);
    return nullptr;
}

Node* Parser::parseJsxAttribute()
{
    const std::uint32_t pos = nodePos();
    if (token_ == Kind::OpenBraceToken) {
        Node* n = make(Kind::JsxSpreadAttribute);
        parseExpected(Kind::OpenBraceToken);
        parseExpected(Kind::DotDotDotToken);
        n->expression = parseExpression();
        parseExpected(Kind::CloseBraceToken);
        return finishNode(n, pos);
    }
    Node* n = make(Kind::JsxAttribute);
    bool isThis;
    n->name = parseJsxName(isThis);
    if (parseOptional(Kind::ColonToken)) {
        Node* namespaced = make(Kind::JsxNamespacedName);
        namespaced->expression = n->name;
        namespaced->name = parseJsxName(isThis);
        n->name = finishNode(namespaced, pos);
    }
    n->initializer = parseJsxAttributeValue();
    return finishNode(n, pos);
}

Node* Parser::parseJsxClosingElement(const Node* open, bool inExpressionContext)
{
    const std::uint32_t pos = nodePos();
    Node* n = make(Kind::JsxClosingElement);
    parseExpected(Kind::LessThanSlashToken);
    n->name = parseJsxElementName();
    if (parseExpected(Kind::GreaterThanToken, nullptr, false)) {
        // After the outermost element ordinary tokens follow, else text.
        if (inExpressionContext || !tagNamesAreEquivalent(open->name, n->name))
            nextToken();
        else
            scanJsxText();
    }
    return finishNode(n, pos);
}

Node* Parser::parseJsxClosingFragment(bool inExpressionContext)
{
    const std::uint32_t pos = nodePos();
    Node* n = make(Kind::JsxClosingFragment);
    parseExpected(Kind::LessThanSlashToken);
    if (parseExpected(Kind::GreaterThanToken, &Diagnostics::Expected_corresponding_closing_tag_for_JSX_fragment, false)) {
        if (inExpressionContext)
            nextToken();
        else
            scanJsxText();
    }
    return finishNode(n, pos);
}

}  // namespace tsc
}  // namespace internal
}  // namespace script
