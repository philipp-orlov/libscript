// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The JSDoc comments of JavaScript files, and what such a file may not have.
//
// As in TypeScript 7 the types in a comment become ordinary nodes of the tree: "@param {number} a" is the type of the
// parameter, "@typedef" a type alias before the statement, "@type" on "(x)" an "as" expression in the parentheses. The nodes
// that come from a comment have the flag Reparsed. The tags are kept too (NodeExt::jsDoc). The errors in comments go to
// SourceFile::bindDiagnostics, which count only when the file is checked: so do these.
#include <algorithm>
#include <cctype>

#include "script/internal/tsc/parser.hpp"
#include "script/internal/tsc/utilities.hpp"

namespace script {
namespace internal {
namespace tsc {

namespace {

bool isBlank(char c) noexcept
{
    return c == ' ' || c == '\t' || c == '\v' || c == '\f';
}

bool isFunctionLikeWithJSDoc(const Node* n) noexcept
{
    switch (n->kind) {
        case Kind::FunctionDeclaration: case Kind::MethodDeclaration: case Kind::Constructor: case Kind::GetAccessor:
        case Kind::SetAccessor: case Kind::FunctionExpression: case Kind::ArrowFunction:
            return true;
        default: return false;
    }
}

/// "Object", "object", and arrays of them: properties may follow in tags of their own.
bool isObjectOrObjectArrayTypeReference(const Node* type) noexcept
{
    if (type->kind == Kind::ObjectKeyword)
        return true;
    if (type->kind == Kind::ArrayType)
        return isObjectOrObjectArrayTypeReference(type->type);
    return type->kind == Kind::TypeReference && type->name->kind == Kind::Identifier && str(type->name->text) == "Object" &&
           !type->typeParameters.present();
}

bool sameEntityName(const Node* a, const Node* b) noexcept
{
    if (a->kind != b->kind)
        return false;
    if (a->kind == Kind::Identifier)
        return a->text == b->text;
    return a->name->text == b->name->text && sameEntityName(a->expression, b->expression);
}

}  // namespace

/// Reads one comment. The scanner is limited to its text; outside of types it gives the tokens of comments.
class Parser::JSDocParser
{
public:
    explicit JSDocParser(Parser& parser) : p_(parser) {}

    /// The tags of the comment at [start, end), or null without any.
    Node* parse(std::uint32_t start, std::uint32_t end);
    /// Whether that comment had an "@deprecated".
    bool isDeprecated() const noexcept { return isDeprecated_; }

private:
    enum Target : unsigned { Property = 1, Parameter = 2, CallbackParameter = 4 };

    void next() { token_ = p_.scanner_.scanJSDocToken(); }
    std::uint32_t start() const noexcept { return p_.scanner_.tokenStart(); }
    std::uint32_t fullStart() const noexcept { return p_.scanner_.tokenFullStart(); }
    /// Back from the tokens of types to those of the comment.
    void resume()
    {
        p_.scanner_.resetTokenState(start());
        next();
    }
    template <class F>
    bool attempt(F&& f)
    {
        const Mark m = p_.mark();
        const JSDocToken token = token_;
        if (f())
            return true;
        p_.rewind(m);
        token_ = token;
        return false;
    }
    Node* finish(Node* n, std::uint32_t pos, std::uint32_t end) { return p_.finishNodeAt(n, pos, end); }
    static Node* reparsed(Node* n) noexcept
    {
        n->flags |= NodeFlags::Reparsed;
        return n;
    }

    void skipWhitespace();
    void skipWhitespaceOrAsterisk();
    bool onlyBlanksFollow() const noexcept;
    bool skipComment();
    std::uint32_t endOfLinkWord(std::uint32_t brace) const noexcept;
    void checkLinkName(std::uint32_t at);
    void checkMemberName();
    Node* parseIdentifier();
    Node* parseEntityName();
    Node* parseTypeExpression(bool mayOmitBraces);
    Node* tryParseTypeExpression();
    void parseTag();
    Node* parsePropertyLikeTag(std::uint32_t tagStart, Target target);
    Node* parseChildTag(unsigned targets, const Node* parentName);
    Node* parseNestedTypeLiteral(const Node* typeExpression, const Node* name, Target target);
    Node* makeTypeLiteral(std::size_t base, bool isArrayType);
    Node* makeProperty(Node* tag);
    Node* makeParameter(Node* tag);
    Node* parseSignature(std::uint32_t tagStart, bool isCallback);
    void parseTypedefTag(Node* tag, std::uint32_t tagStart);
    void parseCallbackTag(Node* tag, std::uint32_t tagStart);
    void parseFullName(Node* tag);
    void parseTemplateTag(Node* tag);
    void misplacedTemplateTag(const Node* tag);
    void parseImportTag(Node* tag);
    void parseHeritageTag(Node* tag);
    void parseSeeTag();
    void duplicateTag(Kind kind, std::uint32_t nameStart, std::string_view name);

    Parser& p_;
    JSDocToken token_ = JSDocToken::EndOfFile;
    bool isDeprecated_ = false;
    std::uint32_t end_ = 0;
    std::size_t base_ = 0;  ///< of the tags on the stack of the parser
};

// ------------------------------------------------------------------ comments ---

bool Parser::JSDocParser::onlyBlanksFollow() const noexcept
{
    std::uint32_t i = start();
    while (i < end_ && (isBlank(p_.text_[i]) || p_.text_[i] == '\n' || p_.text_[i] == '\r'))
        ++i;
    return i == end_;
}

void Parser::JSDocParser::skipWhitespace()
{
    if (onlyBlanksFollow())
        return;  // (so that a tag does not reach to the end of the comment)
    while (token_ == JSDocToken::WhitespaceTrivia || token_ == JSDocToken::NewLineTrivia)
        next();
}

void Parser::JSDocParser::skipWhitespaceOrAsterisk()
{
    if (onlyBlanksFollow())
        return;
    bool precedingLineBreak = false;
    while (token_ == JSDocToken::WhitespaceTrivia || token_ == JSDocToken::NewLineTrivia ||
           (precedingLineBreak && token_ == JSDocToken::AsteriskToken)) {
        if (token_ == JSDocToken::NewLineTrivia)
            precedingLineBreak = true;
        else if (token_ == JSDocToken::AsteriskToken)
            precedingLineBreak = false;
        next();
    }
}

/// Goes to the "@" of the next tag, or to the end. Says whether there was any text before it.
bool Parser::JSDocParser::skipComment()
{
    const std::string_view text = p_.text_;
    std::uint32_t i = start();
    const char before = text[i - 1];
    // (Right after something else an "@" starts no tag: "{@import("a")}".)
    bool lineStart = isBlank(before) || before == '\n' || before == '\r' || before == '*', any = false, backtick = false, fence = false;
    for (; i < end_; ++i) {
        const char c = text[i];
        if (c == '\n' || c == '\r') {
            lineStart = true;
            backtick = false;
            continue;
        }
        if (isBlank(c) || (lineStart && c == '*'))
            continue;
        if (c == '`') {
            if (text.substr(i, 3) == "```") {
                fence = !fence;
                backtick = false;
                i += 2;
            } else {
                backtick = !backtick;
            }
        } else if (!fence && !backtick) {
            if (c == '@' && (lineStart || (isBlank(text[i - 1]) && i + 1 < end_ && !isBlank(text[i + 1]) && text[i + 1] != '\n' && text[i + 1] != '\r')))
                break;
            if (c == '{') {
                // {@link x} is no tag.
                if (const std::uint32_t nameStart = endOfLinkWord(i)) {
                    checkLinkName(nameStart);
                    while (i + 1 < end_ && text[i] != '}' && text[i + 1] != '\n')
                        ++i;
                }
            }
        }
        lineStart = false;
        any = true;
    }
    p_.scanner_.resetTokenState(i);
    next();
    return any;
}

/// Where "{@link", "{@linkcode" or "{@linkplain" at "brace" ends, or 0 when there is none of them.
std::uint32_t Parser::JSDocParser::endOfLinkWord(std::uint32_t brace) const noexcept
{
    const std::string_view text = p_.text_.substr(0, end_);
    for (const std::string_view word : {"{@linkcode", "{@linkplain", "{@link"})
        if (text.substr(brace, word.size()) == word) {
            const std::uint32_t end = brace + std::uint32_t(word.size());
            return end < end_ && (text[end] == '_' || text[end] == '$' || text[end] == '-' || std::isalnum(static_cast<unsigned char>(text[end]))) ? 0 : end;
        }
    return 0;
}

/// The name after "{@link": "A.b#c". It says nothing to the checker, but an error in it counts.
void Parser::JSDocParser::checkLinkName(std::uint32_t at)
{
    p_.scanner_.resetTokenState(at);
    p_.nextTokenWithoutCheck();
    if (!tokenIsIdentifierOrKeyword(p_.token_))
        return;
    p_.parseIdentifierName();
    while (p_.parseOptional(Kind::DotToken))
        if (p_.token_ != Kind::PrivateIdentifier)
            p_.parseIdentifierName();
    if (p_.token_ != Kind::PrivateIdentifier)
        return;
    p_.scanner_.resetTokenState(start() + 1);  // after the "#"
    next();
    checkMemberName();
}

/// The token after the "#" of "A#b" is no property name but an identifier.
void Parser::JSDocParser::checkMemberName()
{
    const bool isName = token_ == JSDocToken::Identifier;
    const Kind keyword = isName ? stringToKeyword(p_.scanner_.tokenText()) : Kind::Unknown;
    if (keyword >= Kind::FirstReservedWord && keyword <= Kind::LastReservedWord)
        p_.parseErrorAt(start(), p_.scanner_.tokenEnd(), Diagnostics::Identifier_expected_0_is_a_reserved_word_that_cannot_be_used_here,
                        p_.scanner_.tokenText());
    else if (!isName)
        p_.parseErrorAt(start(), p_.scanner_.tokenEnd(), Diagnostics::Identifier_expected);
}

Node* Parser::JSDocParser::parse(std::uint32_t start, std::uint32_t end)
{
    end_ = end;
    base_ = p_.stack_.size();
    p_.scanner_.setRange(start, end);
    next();
    skipComment();
    while (token_ == JSDocToken::AtToken)
        parseTag();
    if (p_.stack_.size() == base_)
        return nullptr;
    Node* doc = p_.make(Kind::JSDoc);
    doc->list = p_.makeList(base_, start, end);
    return finish(doc, start, end);
}

// ------------------------------------------------------------------ names and types ---

/// Null when there is no name.
Node* Parser::JSDocParser::parseIdentifier()
{
    if (token_ != JSDocToken::Identifier)
        return nullptr;
    Node* n = p_.makeIdentifier(p_.scanner_.tokenValue(), start(), p_.scanner_.tokenEnd());
    next();
    return n;
}

/// "a.b.c", also as "a[].b"
Node* Parser::JSDocParser::parseEntityName()
{
    const std::uint32_t pos = start();
    const auto skipBrackets = [&] {
        if (token_ != JSDocToken::OpenBracketToken)
            return;
        next();
        if (token_ == JSDocToken::CloseBracketToken)
            next();
    };
    Node* entity = parseIdentifier();
    if (!entity)
        return nullptr;
    skipBrackets();
    while (token_ == JSDocToken::DotToken) {
        next();
        Node* name = parseIdentifier();
        if (!name)
            break;
        skipBrackets();
        Node* qualified = p_.make(Kind::QualifiedName);
        qualified->expression = entity;
        qualified->name = name;
        entity = finish(qualified, pos, fullStart());
    }
    return entity;
}

/// "{ type }", also "{type=}" and "{...type}". The token is the "{", or the first of the type when the braces may be left out.
Node* Parser::JSDocParser::parseTypeExpression(bool mayOmitBraces)
{
    const std::uint32_t pos = start();
    const bool hasBrace = token_ == JSDocToken::OpenBraceToken;
    if (!hasBrace && !mayOmitBraces)
        p_.parseErrorAt(pos, p_.scanner_.tokenEnd(), Diagnostics::_0_expected, "{");
    if (!hasBrace)
        p_.scanner_.resetTokenState(pos);
    p_.nextTokenWithoutCheck();
    p_.scanner_.setInJSDocType(true);  // (after the first token: TypeScript takes a "*" there for the type "*")
    const std::uint32_t typePos = start();
    const bool isVariadic = p_.parseOptional(Kind::DotDotDotToken);
    Node* type = p_.parseTypeOrTypePredicate();
    if (isVariadic) {
        Node* n = p_.make(Kind::JSDocVariadicType);
        n->type = type;
        type = p_.finishNode(n, typePos);
    }
    if (p_.parseOptional(Kind::EqualsToken)) {
        Node* n = p_.make(Kind::JSDocOptionalType);
        n->type = type;
        type = p_.finishNode(n, typePos);
    }
    p_.scanner_.setInJSDocType(false);
    Node* expression = p_.make(Kind::JSDocTypeExpression);
    expression->type = reparsed(type);
    std::uint32_t end = fullStart();
    if (hasBrace && p_.token_ == Kind::CloseBraceToken) {
        end = p_.scanner_.tokenEnd();
        next();
    } else {
        if (hasBrace)
            p_.parseErrorAtCurrentToken(Diagnostics::_0_expected, "}");
        p_.scanner_.resetTokenState(end);
        next();
    }
    return finish(expression, pos, end);
}

Node* Parser::JSDocParser::tryParseTypeExpression()
{
    skipWhitespaceOrAsterisk();
    return token_ == JSDocToken::OpenBraceToken && !endOfLinkWord(start()) ? parseTypeExpression(false) : nullptr;
}

// ------------------------------------------------------------------ tags ---

/// "'type' tag already specified."
void Parser::JSDocParser::duplicateTag(Kind kind, std::uint32_t nameStart, std::string_view name)
{
    for (std::size_t i = base_; i < p_.stack_.size(); ++i)
        if (p_.stack_[i]->kind == kind) {
            p_.parseErrorAt(nameStart, nameStart + std::uint32_t(name.size()), Diagnostics::_0_tag_already_specified, name);
            return;
        }
}

void Parser::JSDocParser::parseTag()
{
    const std::uint32_t pos = start();
    next();
    const std::uint32_t nameStart = start();
    const std::string_view name = token_ == JSDocToken::Identifier ? p_.scanner_.tokenText() : std::string_view();
    if (!name.empty())
        next();
    else if (token_ == JSDocToken::WhitespaceTrivia || token_ == JSDocToken::NewLineTrivia || token_ == JSDocToken::EndOfFile)
        p_.parseErrorAt(nameStart, p_.scanner_.tokenEnd(), Diagnostics::Identifier_expected);
    skipWhitespaceOrAsterisk();
    Node* tag = p_.make(Kind::JSDocTag);
    bool keep = true;
    if (name == "type") {
        tag->kind = Kind::JSDocTypeTag;
        duplicateTag(tag->kind, nameStart, name);
        tag->type = parseTypeExpression(true);
    } else if (name == "satisfies") {
        tag->kind = Kind::JSDocSatisfiesTag;
        tag->name = p_.makeIdentifier(name, nameStart, nameStart + 9);  // (the place of its errors)
        tag->type = parseTypeExpression(false);
    } else if (name == "return" || name == "returns") {
        tag->kind = Kind::JSDocReturnTag;
        duplicateTag(tag->kind, nameStart, name);
        tag->type = tryParseTypeExpression();
    } else if (name == "this") {
        tag->kind = Kind::JSDocThisTag;
        // The name of the parameter it becomes.
        tag->name = p_.makeIdentifier(name, nameStart, nameStart + 4);
        tag->type = parseTypeExpression(true);
    } else if (name == "param" || name == "arg" || name == "argument") {
        p_.stack_.push_back(parsePropertyLikeTag(pos, Parameter));
        return;
    } else if (name == "template") {
        parseTemplateTag(tag);
    } else if (name == "typedef") {
        parseTypedefTag(tag, pos);
        p_.stack_.push_back(tag);
        return;
    } else if (name == "callback") {
        parseCallbackTag(tag, pos);
        p_.stack_.push_back(tag);
        return;
    } else if (name == "overload") {
        tag->kind = Kind::JSDocOverloadTag;
        tag->name = p_.makeIdentifier(name, nameStart, nameStart + 8);
        skipComment();
        tag->type = parseSignature(pos, false);
        p_.stack_.push_back(finish(tag, pos, fullStart()));
        return;
    } else if (name == "augments" || name == "extends") {
        tag->kind = Kind::JSDocAugmentsTag;
        parseHeritageTag(tag);
    } else if (name == "implements") {
        tag->kind = Kind::JSDocImplementsTag;
        parseHeritageTag(tag);
    } else if (name == "import") {
        parseImportTag(tag);
    } else if (name == "public" || name == "private" || name == "protected" || name == "readonly" || name == "override") {
        tag->kind = Kind::JSDocModifierTag;
        tag->op = stringToKeyword(name);
    } else if (name == "throws" || name == "exception") {
        // The type says nothing to the checker, but an error in it counts.
        tryParseTypeExpression();
        keep = false;
    } else if (name == "see") {
        parseSeeTag();
        keep = false;
    } else {
        isDeprecated_ = isDeprecated_ || name == "deprecated";
        if (name == "author")  // "@author name <a@b.c>"
            while (token_ != JSDocToken::GreaterThanToken && token_ != JSDocToken::NewLineTrivia && token_ != JSDocToken::EndOfFile)
                next();
        keep = false;
    }
    const std::uint32_t end = fullStart();
    const bool hasComment = skipComment();
    // The tag of an import ends with it.
    finish(tag, pos, tag->kind == Kind::JSDocImportTag && !hasComment ? end : fullStart());
    if (keep)
        p_.stack_.push_back(tag);
}

/// "{type} name", "{type} [name=default]", "name {type}", with the tags of the properties of "name" after it.
Node* Parser::JSDocParser::parsePropertyLikeTag(std::uint32_t tagStart, Target target)
{
    Node* tag = p_.make(Kind::JSDocParameterTag);
    Node* typeExpression = tryParseTypeExpression();
    const bool isNameFirst = !typeExpression;
    skipWhitespaceOrAsterisk();
    const std::uint32_t namePos = start();
    const bool isBracketed = token_ == JSDocToken::OpenBracketToken;
    if (isBracketed) {
        next();
        skipWhitespace();
    }
    const bool isBackquoted = token_ == JSDocToken::BacktickToken;
    if (isBackquoted)
        next();
    Node* name = parseEntityName();
    if (!name) {
        if (target == Property)
            p_.parseErrorAt(start(), p_.scanner_.tokenEnd(), Diagnostics::Identifier_expected);
        name = p_.makeIdentifier({}, start(), start());
    }
    if (isBackquoted && token_ == JSDocToken::BacktickToken)
        next();
    if (isBracketed) {
        tag->token = finish(p_.make(Kind::QuestionToken), namePos, namePos + 1);
        skipWhitespace();
        if (token_ == JSDocToken::EqualsToken) {
            p_.nextTokenWithoutCheck();
            tag->initializer = p_.parseExpression();
            if (p_.token_ != Kind::CloseBracketToken)
                p_.parseErrorAtCurrentToken(Diagnostics::_0_expected, "]");
            p_.scanner_.resetTokenState(start());
            next();
        } else if (token_ != JSDocToken::CloseBracketToken) {
            p_.parseErrorAt(start(), p_.scanner_.tokenEnd(), Diagnostics::_0_expected, "]");
        }
        if (token_ == JSDocToken::CloseBracketToken)
            next();
    }
    if (isNameFirst)
        typeExpression = tryParseTypeExpression();
    skipComment();
    if (Node* nested = typeExpression ? parseNestedTypeLiteral(typeExpression, name, target) : nullptr) {
        typeExpression->type = nested;
        finish(typeExpression, typeExpression->pos, typeExpression->end);
    }
    tag->name = name;
    tag->type = typeExpression;
    return finish(tag, tagStart, fullStart());
}

/// "@param {Object} o" with "@param {number} o.a" after it: the type is "{ a: number }".
Node* Parser::JSDocParser::parseNestedTypeLiteral(const Node* typeExpression, const Node* name, Target target)
{
    if (!isObjectOrObjectArrayTypeReference(typeExpression->type))
        return nullptr;
    const std::size_t base = p_.stack_.size();
    while (Node* child = parseChildTag(target, name)) {
        if (child->kind == Kind::JSDocTemplateTag)
            p_.parseErrorAt(child->pos + 1, child->pos + 9, Diagnostics::A_JSDoc_template_tag_may_not_follow_a_typedef_callback_or_overload_tag);
        else
            p_.stack_.push_back(makeProperty(child));
    }
    return p_.stack_.size() > base ? makeTypeLiteral(base, typeExpression->type->kind == Kind::ArrayType) : nullptr;
}

/// A tag that belongs to the one before it, or null, with nothing read, when the next one does not.
Node* Parser::JSDocParser::parseChildTag(unsigned targets, const Node* parentName)
{
    Node* child = nullptr;
    attempt([&] {
        if (token_ != JSDocToken::AtToken)
            return false;
        const std::uint32_t pos = start();
        next();
        if (token_ != JSDocToken::Identifier)
            return false;
        const std::string_view name = p_.scanner_.tokenText();
        const std::uint32_t nameStart = start();
        next();
        skipWhitespaceOrAsterisk();
        if (name == "type" && targets == Property && !parentName) {
            child = p_.make(Kind::JSDocTypeTag);
            child->type = parseTypeExpression(true);
        } else if (name == "template") {
            child = p_.make(Kind::JSDocTag);
            parseTemplateTag(child);
        } else if (name == "this" && targets == CallbackParameter && !parentName) {
            child = p_.make(Kind::JSDocThisTag);
            child->name = p_.makeIdentifier(name, nameStart, nameStart + 4);
            child->type = parseTypeExpression(true);
        } else {
            const unsigned kind = name == "prop" || name == "property" ? unsigned(Property)
                                  : name == "param" || name == "arg" || name == "argument" ? Parameter | CallbackParameter : 0u;
            if (!(kind & targets))
                return false;
            child = parsePropertyLikeTag(pos, Target(targets));
            if (parentName && !nodeIsMissing(child->name) &&
                (child->name->kind == Kind::Identifier || !sameEntityName(parentName, child->name->expression)))
                child = nullptr;
            return child != nullptr;
        }
        skipComment();
        finish(child, pos, fullStart());
        return true;
    });
    return child;
}

/// The properties on the stack as "{ ... }", or "{ ... }[]".
Node* Parser::JSDocParser::makeTypeLiteral(std::size_t base, bool isArrayType)
{
    const std::uint32_t pos = p_.stack_[base]->pos, end = fullStart();
    Node* literal = p_.make(Kind::TypeLiteral);
    literal->list = p_.makeList(base, pos, end);
    reparsed(finish(literal, pos, end));
    if (!isArrayType)
        return literal;
    Node* array = p_.make(Kind::ArrayType);
    array->type = literal;
    return reparsed(finish(array, pos, end));
}

namespace {

/// "[name]" or "{type=}"
bool isOptionalTag(const Node* tag) noexcept
{
    return tag->token || (tag->type && tag->type->type->kind == Kind::JSDocOptionalType);
}

}  // namespace

Node* Parser::JSDocParser::makeProperty(Node* tag)
{
    Node* n = p_.make(Kind::PropertySignature);
    n->name = reparsed(tag->name->kind == Kind::QualifiedName ? tag->name->name : tag->name);
    if (isOptionalTag(tag))
        n->token = reparsed(finish(p_.make(Kind::QuestionToken), tag->pos, tag->end));
    n->type = tag->type ? tag->type->type : static_cast<Node*>(nullptr);
    return reparsed(finish(n, tag->pos, tag->end));
}

Node* Parser::JSDocParser::makeParameter(Node* tag)
{
    Node* n = p_.make(Kind::Parameter);
    n->name = reparsed(tag->name);
    if (tag->kind != Kind::JSDocThisTag && isOptionalTag(tag))
        n->body = reparsed(finish(p_.make(Kind::QuestionToken), tag->pos, tag->end));
    n->type = tag->type ? tag->type->type : static_cast<Node*>(nullptr);
    if (n->type && n->type->kind == Kind::JSDocVariadicType) {  // "...T" is "...name: T", so T must be an array type
        n->token = reparsed(finish(p_.make(Kind::DotDotDotToken), tag->pos, tag->end));
        n->type = n->type->type;
    }
    return reparsed(finish(n, tag->pos, tag->end));
}

void Parser::JSDocParser::misplacedTemplateTag(const Node* tag)
{
    p_.parseErrorAt(tag->pos + 1, tag->pos + 9, Diagnostics::A_JSDoc_template_tag_may_not_follow_a_typedef_callback_or_overload_tag);
}

/// The parameters and the return type of "@callback" and "@overload" as a FunctionType.
Node* Parser::JSDocParser::parseSignature(std::uint32_t tagStart, bool isCallback)
{
    const std::uint32_t pos = token_ == JSDocToken::AtToken ? start() : fullStart();
    Node* n = p_.make(Kind::FunctionType);
    const std::size_t base = p_.stack_.size();
    while (Node* child = parseChildTag(CallbackParameter, nullptr)) {
        if (child->kind == Kind::JSDocTemplateTag) {
            misplacedTemplateTag(child);
            continue;
        }
        if (child->name->kind == Kind::Identifier && !str(child->name->text).empty())
            p_.stack_.push_back(makeParameter(child));
    }
    n->list = p_.makeList(base, pos, fullStart());
    attempt([&] {
        if (token_ != JSDocToken::AtToken)
            return false;
        next();
        const std::string_view name = p_.scanner_.tokenText();
        if (name != "return" && name != "returns")
            return false;
        next();
        Node* type = tryParseTypeExpression();
        skipComment();
        n->type = type ? type->type : static_cast<Node*>(nullptr);
        return true;
    });
    if (!n->type && isCallback)
        n->type = reparsed(finish(p_.make(Kind::AnyKeyword), fullStart(), fullStart()));
    (void)tagStart;
    return reparsed(finish(n, pos, fullStart()));
}

/// The name of a "@typedef" or a "@callback", with the namespaces it is in: the list of the tag.
void Parser::JSDocParser::parseFullName(Node* tag)
{
    const std::size_t base = p_.stack_.size();
    const std::uint32_t pos = start();
    while (Node* name = parseIdentifier()) {
        p_.stack_.push_back(reparsed(name));
        if (token_ != JSDocToken::DotToken)
            break;
        next();
    }
    tag->list = p_.makeList(base, pos, fullStart());
}

void Parser::JSDocParser::parseTypedefTag(Node* tag, std::uint32_t tagStart)
{
    tag->kind = Kind::JSDocTypedefTag;
    Node* typeExpression = tryParseTypeExpression();
    skipWhitespaceOrAsterisk();
    const std::uint32_t nameStart = start();
    parseFullName(tag);
    std::uint32_t end = !tag->list.empty() ? tag->list.back()->end : typeExpression ? typeExpression->end : fullStart();
    if (tag->list.empty() && !typeExpression)
        p_.parseErrorAt(nameStart, p_.scanner_.tokenEnd(), Diagnostics::Identifier_expected);
    if (skipComment())
        end = fullStart();
    if (typeExpression)
        tag->type = typeExpression->type;
    if (!typeExpression || isObjectOrObjectArrayTypeReference(typeExpression->type)) {
        const bool isArrayType = typeExpression && typeExpression->type->kind == Kind::ArrayType;
        const Node* typeTag = nullptr;
        const std::size_t base = p_.stack_.size();
        while (Node* child = parseChildTag(Property, nullptr)) {
            if (child->kind == Kind::JSDocTemplateTag) {
                misplacedTemplateTag(child);
                continue;
            }
            if (child->kind != Kind::JSDocTypeTag) {
                p_.stack_.push_back(makeProperty(child));
            } else if (typeTag) {
                p_.parseErrorAt(child->type->end, child->type->end + 1, Diagnostics::A_JSDoc_typedef_comment_may_not_contain_multiple_type_tags);
                break;
            } else {
                typeTag = child;
            }
        }
        if (p_.stack_.size() > base || typeTag)
            end = fullStart();
        if (typeTag && !isObjectOrObjectArrayTypeReference(typeTag->type->type)) {
            p_.stack_.resize(base);
            tag->type = typeTag->type->type;
        } else if (p_.stack_.size() > base) {
            tag->type = makeTypeLiteral(base, isArrayType);
        } else if (typeTag) {
            tag->type = typeTag->type->type;
        }
    }
    if (tag->list.empty() && tag->type) {
        p_.jsDocMissingNames_.push_back(nameStart - 1);
        const std::uint32_t namePos = typeExpression ? typeExpression->end : nameStart;
        const std::size_t base = p_.stack_.size();
        p_.stack_.push_back(reparsed(p_.makeIdentifier({}, namePos, namePos)));
        tag->list = p_.makeList(base, namePos, namePos);
    }
    finish(tag, tagStart, end);
}

void Parser::JSDocParser::parseCallbackTag(Node* tag, std::uint32_t tagStart)
{
    tag->kind = Kind::JSDocCallbackTag;
    parseFullName(tag);
    if (tag->list.empty())
        p_.parseErrorAt(start(), p_.scanner_.tokenEnd(), Diagnostics::Identifier_expected);
    skipComment();
    tag->type = parseSignature(tagStart, true);
    finish(tag, tagStart, fullStart());
}

/// "{constraint} T, U", "[T=default]", "const T"
void Parser::JSDocParser::parseTemplateTag(Node* tag)
{
    tag->kind = Kind::JSDocTemplateTag;
    if (token_ == JSDocToken::OpenBraceToken)
        tag->type = parseTypeExpression(false);
    const std::size_t base = p_.stack_.size();
    const std::uint32_t pos = start();
    for (;;) {
        skipWhitespace();
        const std::uint32_t parameterPos = start();
        const bool isBracketed = token_ == JSDocToken::OpenBracketToken;
        if (isBracketed) {
            next();
            skipWhitespace();
        }
        Node* parameter = p_.make(Kind::TypeParameter);
        Node* name = parseIdentifier();
        const std::size_t modifiersBase = p_.stack_.size();
        while (name && isModifierKind(stringToKeyword(str(name->text))) && token_ == JSDocToken::WhitespaceTrivia) {
            skipWhitespace();
            if (token_ != JSDocToken::Identifier)
                break;
            p_.stack_.push_back(finish(p_.make(stringToKeyword(str(name->text))), name->pos, name->end));
            name = parseIdentifier();
        }
        if (p_.stack_.size() > modifiersBase)
            p_.setModifiers(parameter, p_.makeList(modifiersBase, parameterPos, name->pos));
        if (!name) {
            p_.parseErrorAt(start(), p_.scanner_.tokenEnd(), Diagnostics::Unexpected_token_A_type_parameter_name_was_expected_without_curly_braces);
            break;
        }
        if (isBracketed) {
            skipWhitespace();
            if (token_ == JSDocToken::EqualsToken) {
                p_.scanner_.setInJSDocType(true);
                p_.nextTokenWithoutCheck();
                parameter->initializer = reparsed(p_.parseType());
                p_.scanner_.setInJSDocType(false);
                if (p_.token_ != Kind::CloseBracketToken)
                    p_.parseErrorAtCurrentToken(Diagnostics::_0_expected, "]");
                resume();
            } else {
                p_.parseErrorAt(start(), p_.scanner_.tokenEnd(), Diagnostics::_0_expected, "=");
            }
            if (token_ == JSDocToken::CloseBracketToken)
                next();
        }
        parameter->name = name;
        // Only the first name has the constraint.
        if (tag->type && p_.stack_.size() == base)
            parameter->type = tag->type->type;
        p_.stack_.push_back(reparsed(finish(parameter, parameterPos, fullStart())));
        skipWhitespaceOrAsterisk();
        if (token_ != JSDocToken::CommaToken)
            break;
        next();
    }
    tag->typeParameters = p_.makeList(base, pos, fullStart());
}

/// '@import { A } from "x"': an import declaration of types.
void Parser::JSDocParser::parseImportTag(Node* tag)
{
    tag->kind = Kind::JSDocImportTag;
    p_.scanner_.resetTokenState(start());
    p_.scanner_.setInJSDocType(true);
    p_.nextTokenWithoutCheck();
    const std::uint32_t pos = start();
    Node* identifier = p_.isIdentifier() ? p_.parseIdentifier() : nullptr;
    if (identifier || p_.token_ == Kind::AsteriskToken || p_.token_ == Kind::OpenBraceToken) {
        tag->body = reparsed(p_.parseImportClause(identifier, pos, Kind::TypeKeyword));
        p_.parseExpected(Kind::FromKeyword);
    }
    tag->expression = reparsed(p_.parseModuleSpecifier());
    if (tag->expression->kind != Kind::StringLiteral && !nodeIsMissing(tag->expression))
        p_.parseErrorAtNode(tag->expression, Diagnostics::String_literal_expected);
    tag->initializer = p_.tryParseImportAttributes();
    if (tag->initializer)
        reparsed(tag->initializer);
    p_.scanner_.setInJSDocType(false);
    p_.scanner_.resetTokenState(fullStart());
    next();
}

/// "{Base<string>}" or "Base": an ExpressionWithTypeArguments.
void Parser::JSDocParser::parseHeritageTag(Node* tag)
{
    const bool hasBrace = token_ == JSDocToken::OpenBraceToken;
    if (!hasBrace && token_ != JSDocToken::Identifier)
        p_.parseErrorAt(start(), p_.scanner_.tokenEnd(), Diagnostics::Identifier_expected);
    if (!hasBrace)
        p_.scanner_.resetTokenState(start());
    p_.scanner_.setInJSDocType(true);
    p_.nextTokenWithoutCheck();
    const std::uint32_t pos = start();
    const auto parseName = [&] {
        return p_.token_ == Kind::EndOfFileToken && hasBrace ? p_.createMissingNode(Kind::Identifier, false, &Diagnostics::Identifier_expected)
                                                             : p_.parseIdentifierName();
    };
    Node* n = p_.make(Kind::ExpressionWithTypeArguments);
    n->expression = parseName();
    while (p_.parseOptional(Kind::DotToken)) {
        Node* access = p_.make(Kind::PropertyAccessExpression);
        access->expression = n->expression;
        access->name = parseName();
        n->expression = p_.finishNode(access, pos);
    }
    n->typeParameters = p_.tryParseTypeArguments();
    for (Node* argument : n->typeParameters)
        reparsed(argument);
    tag->expression = reparsed(p_.finishNode(n, pos));
    p_.scanner_.setInJSDocType(false);
    if (hasBrace && p_.token_ == Kind::CloseBraceToken) {
        next();
        return;
    }
    if (hasBrace)
        p_.parseErrorAtCurrentToken(Diagnostics::_0_expected, "}");
    p_.scanner_.resetTokenState(fullStart());
    next();
}

/// "@see name", "@see {name}": the name says nothing to the checker, but an error in it counts.
void Parser::JSDocParser::parseSeeTag()
{
    const bool hasBrace = token_ == JSDocToken::OpenBraceToken;
    if (hasBrace && p_.text_[start() + 1] == '@')
        return;  // {@link x}
    const auto skipBlanks = [&] {
        while (hasBrace && (token_ == JSDocToken::WhitespaceTrivia || token_ == JSDocToken::NewLineTrivia))
            next();
    };
    if (hasBrace)
        next();
    skipBlanks();
    while (parseIdentifier()) {
        skipBlanks();
        const bool isDot = token_ == JSDocToken::DotToken;
        if (!isDot && token_ != JSDocToken::HashToken)
            break;
        next();
        if (!isDot && token_ == JSDocToken::Identifier) {
            checkMemberName();
            next();
            skipBlanks();
            break;
        }
        skipBlanks();
        if (isDot && token_ != JSDocToken::Identifier)
            p_.parseErrorAt(start(), p_.scanner_.tokenEnd(), Diagnostics::Identifier_expected);
    }
    if (hasBrace && token_ != JSDocToken::CloseBraceToken)
        p_.parseErrorAt(start(), p_.scanner_.tokenEnd(), Diagnostics::_0_expected, "}");
}

// ------------------------------------------------------------------ from tags to the tree ---

namespace {

/// The value of an assignment, of the last one in "a = b = value".
Node* valueOfAssignment(Node* n) noexcept
{
    while (n->initializer->kind == Kind::BinaryExpression && n->initializer->token->kind == Kind::EqualsToken)
        n = n->initializer;
    return n->initializer;
}

/// "A" and "A", "a.B" and "a.B"
bool sameHeritageName(const Node* a, const Node* b) noexcept
{
    if (a->kind == Kind::Identifier && b->kind == Kind::Identifier)
        return a->text == b->text;
    return a->kind == Kind::PropertyAccessExpression && b->kind == a->kind && a->name->text == b->name->text &&
           sameHeritageName(a->expression, b->expression);
}

Node* assignmentOf(const Node* n) noexcept
{
    return n->kind == Kind::ExpressionStatement && n->expression->kind == Kind::BinaryExpression &&
           n->expression->token->kind == Kind::EqualsToken ? n->expression : static_cast<Node*>(nullptr);
}

Node* firstDeclarationOf(const Node* n) noexcept
{
    return n->body->list.empty() ? nullptr : n->body->list[0];
}

/// The function that the comment before "n" speaks of.
Node* functionOf(Node* n) noexcept
{
    if (isFunctionLikeWithJSDoc(n))
        return n;
    Node* value = nullptr;
    switch (n->kind) {
        case Kind::VariableStatement:
            if (const Node* declaration = firstDeclarationOf(n))
                value = declaration->initializer;
            break;
        case Kind::VariableDeclaration: case Kind::PropertyDeclaration: case Kind::PropertyAssignment: value = n->initializer; break;
        case Kind::ReturnStatement: case Kind::ExportAssignment: value = n->expression; break;
        case Kind::ExpressionStatement:
            if (Node* assignment = assignmentOf(n))
                value = valueOfAssignment(assignment);
            break;
        default: break;
    }
    if (value && value->kind == Kind::SatisfiesExpression && (value->type->flags & NodeFlags::Reparsed))
        value = value->expression;  // (a "@satisfies" before this tag)
    return value && (value->kind == Kind::FunctionExpression || value->kind == Kind::ArrowFunction) ? value : nullptr;
}

}  // namespace

/// A copy of a node of the tree with ids of its own, where a comment gives one node to several declarations.
Node* Parser::cloneNode(const Node* n)
{
    if (!n)
        return nullptr;
    Node* copy = make(n->kind);
    copy->op = n->op;
    copy->flags = n->flags;
    copy->pos = n->pos;
    copy->end = n->end;
    copy->modifierFlags = n->modifierFlags;
    copy->text = n->text;
    copy->ext = n->ext;
    copy->name = cloneNode(n->name);
    copy->expression = cloneNode(n->expression);
    copy->type = cloneNode(n->type);
    copy->initializer = cloneNode(n->initializer);
    copy->body = cloneNode(n->body);
    copy->token = cloneNode(n->token);
    copy->list = cloneList(n->list);
    copy->typeParameters = cloneList(n->typeParameters);
    copy->modifiers = cloneList(n->modifiers);
    adoptAll(copy);
    return copy;
}

NodeList Parser::cloneList(NodeList list)
{
    if (!list.present())
        return list;
    const std::size_t base = stack_.size();
    for (const Node* n : list)
        stack_.push_back(cloneNode(n));
    return makeList(base, list.pos(), list.endPos(), list.hasTrailingComma());
}

/// The type parameters of the "@template" tags of a comment. Beside a "@typedef" or "@callback" they belong to that.
NodeList Parser::templateParametersOf(const Node* doc, bool isTypedefOrCallback)
{
    const std::size_t base = stack_.size();
    std::uint32_t pos = 0, end = 0;
    for (const Node* tag : doc->list) {
        if (!isTypedefOrCallback && (tag->kind == Kind::JSDocTypedefTag || tag->kind == Kind::JSDocCallbackTag)) {
            stack_.resize(base);
            break;
        }
        if (tag->kind != Kind::JSDocTemplateTag)
            continue;
        for (const Node* parameter : tag->typeParameters) {
            if (stack_.size() == base)
                pos = tag->pos;
            end = parameter->end;
            stack_.push_back(cloneNode(parameter));
        }
    }
    return stack_.size() > base ? makeList(base, pos, end) : NodeList();
}

/// "@typedef", "@callback", "@overload" and "@import" make a statement or a member of their own before the node.
void Parser::reparseUnhosted(const Node* tag, const Node* host, const Node* doc)
{
    const auto finish = [&](Node* n, std::uint32_t pos, std::uint32_t end) {
        finishNodeAt(n, pos, end);
        n->flags |= NodeFlags::Reparsed;
        return n;
    };
    if (tag->kind == Kind::JSDocImportTag) {
        if (!tag->body)
            return;
        Node* n = make(Kind::ImportDeclaration);
        n->body = tag->body;
        n->expression = tag->expression;
        n->initializer = tag->initializer;
        jsDocStatements_.push_back(finish(n, tag->pos, tag->end));
        return;
    }
    if (tag->kind == Kind::JSDocOverloadTag) {
        const bool isMember = host->kind == Kind::MethodDeclaration || host->kind == Kind::Constructor;
        if (host->kind != Kind::FunctionDeclaration && !(isMember && listKind_ == ParsingContext::ClassMembers))
            return;
        Node* n = make(host->kind);
        setModifiers(n, cloneList(host->modifiers));
        n->name = cloneNode(host->name);
        if (n->name) {
            n->name->flags |= NodeFlags::Reparsed;
            if (host->kind == Kind::FunctionDeclaration && n->name->pos == n->name->end)
                parseErrorAt(n->name->pos - 1, n->name->pos, Diagnostics::Identifier_expected);
        }
        n->typeParameters = templateParametersOf(doc, false);
        n->list = tag->type->list;
        n->type = tag->type->type;
        jsDocStatements_.push_back(finish(n, tag->name->pos, tag->name->end));
        return;
    }
    if (tag->list.empty() || !tag->type)
        return;
    const auto exported = [&](Node* n, std::uint32_t pos, std::uint32_t end) {
        const std::size_t base = stack_.size();
        stack_.push_back(finish(make(Kind::ExportKeyword), pos, end));
        setModifiers(n, makeList(base, pos, end));
    };
    Node* n = make(Kind::TypeAliasDeclaration);
    const std::size_t last = tag->list.size() - 1;
    if (last)
        exported(n, tag->pos, tag->end);
    n->name = tag->list[last];
    n->typeParameters = templateParametersOf(doc, true);
    n->type = tag->type;
    n->flags |= NodeFlags::HasJSDoc;
    finish(n, tag->pos, tag->end);
    // "A.B.C": a type alias in a namespace in a namespace.
    for (std::size_t i = last; i-- > 0;) {
        const std::uint32_t pos = tag->list[i]->pos, end = tag->list[last]->end;
        const std::size_t base = stack_.size();
        stack_.push_back(n);
        Node* block = make(Kind::ModuleBlock);
        block->list = makeList(base, pos, end);
        Node* module = make(Kind::ModuleDeclaration);
        if (i)
            exported(module, pos, end);
        module->name = tag->list[i];
        module->body = finish(block, pos, end);
        module->flags |= NodeFlags::Namespace;
        n = finish(module, pos, end);
    }
    jsDocStatements_.push_back(n);
}

/// The tags that say something of the node itself. "n" is the node with the comment.
void Parser::reparseHosted(const Node* tag, Node* n, const Node* doc)
{
    // Parents and error flags of what changed, up to the node with the comment.
    const auto changed = [&](Node* node) {
        adoptAll(node);
        for (; node != n && node->parent; node = node->parent)
            node->parent->flags |= node->flags & NodeFlags::ThisNodeOrAnySubNodesHasError;
    };
    const auto wrap = [&](Node* parent, auto& expression, Kind kind) {
        if (!expression)
            return;
        Node* around = make(kind);
        around->expression = expression;
        around->type = tag->type->type;
        if (kind == Kind::SatisfiesExpression)
            around->name = tag->name;
        expression = finishNodeAt(around, expression->pos, expression->end);
        changed(parent);
    };
    const auto setType = [&](Node* node) {
        if (node && !node->type) {
            node->type = tag->type->type;
            changed(node);
        }
    };
    Node* assignment = assignmentOf(n);
    switch (tag->kind) {
        case Kind::JSDocTypeTag:
            switch (n->kind) {
                case Kind::VariableStatement: setType(firstDeclarationOf(n)); break;
                case Kind::VariableDeclaration: case Kind::PropertyDeclaration: case Kind::PropertyAssignment:
                case Kind::ShorthandPropertyAssignment: case Kind::Parameter: case Kind::ExportAssignment: case Kind::GetAccessor:
                    setType(n);
                    break;
                case Kind::ReturnStatement: case Kind::ParenthesizedExpression: wrap(n, n->expression, Kind::AsExpression); break;
                case Kind::FunctionDeclaration: case Kind::MethodDeclaration: case Kind::FunctionExpression: case Kind::ArrowFunction:
                    // Only for a function without any other type, also from the tags before this one.
                    if (!n->typeParameters.present() && !n->type &&
                        std::none_of(n->list.begin(), n->list.end(), [](const Node* parameter) { return parameter->type != nullptr; })) {
                        ext(n).fullSignature = tag->type->type;
                        tag->type->type->parent = n;
                    }
                    break;
                default:
                    if (assignment && (assignment->expression->kind == Kind::PropertyAccessExpression ||
                                       assignment->expression->kind == Kind::ElementAccessExpression))
                        setType(assignment);
                    break;
            }
            break;
        case Kind::JSDocSatisfiesTag:
            switch (n->kind) {
                case Kind::VariableStatement:
                    if (Node* declaration = firstDeclarationOf(n))
                        wrap(declaration, declaration->initializer, Kind::SatisfiesExpression);
                    break;
                case Kind::VariableDeclaration: case Kind::PropertyDeclaration: case Kind::PropertyAssignment:
                    wrap(n, n->initializer, Kind::SatisfiesExpression);
                    break;
                case Kind::ReturnStatement: case Kind::ParenthesizedExpression: case Kind::ExportAssignment:
                    wrap(n, n->expression, Kind::SatisfiesExpression);
                    break;
                default:
                    if (assignment && (assignment->expression->kind == Kind::PropertyAccessExpression ||
                                       assignment->expression->kind == Kind::ElementAccessExpression))
                        wrap(assignment, assignment->initializer, Kind::SatisfiesExpression);
                    break;
            }
            break;
        case Kind::JSDocTemplateTag: {
            Node* host = n->kind == Kind::ClassDeclaration ? n : functionOf(n);
            if (host && !host->typeParameters.present() && !(host->ext && host->ext->fullSignature)) {
                host->typeParameters = templateParametersOf(doc, false);
                changed(host);
            }
            break;
        }
        case Kind::JSDocParameterTag: {
            Node* function = functionOf(n);
            if (!function || (function->ext && function->ext->fullSignature))
                break;
            // By its name; a pattern has none, nor has a tag without one, so there the place counts.
            std::size_t tagIndex = 0;
            for (const Node* other : doc->list) {
                if (other == tag)
                    break;
                tagIndex += other->kind == Kind::JSDocParameterTag;
            }
            std::size_t index = 0;
            for (Node* parameter : function->list) {
                if (parameter->flags & NodeFlags::Reparsed)
                    continue;  // the one that "@this" made
                const bool isMatch = parameter->name->kind == Kind::Identifier && !(tag->name->kind == Kind::Identifier && str(tag->name->text).empty())
                                         ? tag->name->kind == Kind::Identifier && tag->name->text == parameter->name->text
                                         : index == tagIndex;
                ++index;
                if (!isMatch)
                    continue;
                if (tag->type && !parameter->type)
                    parameter->type = tag->type->type;
                if (!parameter->body && (tag->token || (tag->type && tag->type->type->kind == Kind::JSDocOptionalType))) {
                    parameter->body = finishNodeAt(make(Kind::QuestionToken), tag->pos, tag->end);
                    parameter->body->flags |= NodeFlags::Reparsed;
                }
                changed(parameter);
                break;
            }
            break;
        }
        case Kind::JSDocReturnTag:
            if (tag->type && !(n->ext && n->ext->fullSignature))
                setType(functionOf(n));
            break;
        case Kind::JSDocThisTag: {
            Node* function = functionOf(n);
            if (!function || (!function->list.empty() && str(function->list[0]->name->text) == "this"))
                break;
            Node* parameter = make(Kind::Parameter);
            parameter->name = tag->name;
            parameter->type = tag->type->type;
            finishNodeAt(parameter, tag->name->pos, tag->name->end);
            parameter->flags |= NodeFlags::Reparsed;
            const std::size_t base = stack_.size();
            stack_.push_back(parameter);
            stack_.insert(stack_.end(), function->list.begin(), function->list.end());
            function->list = makeList(base, function->list.pos(), function->list.endPos(), function->list.hasTrailingComma());
            changed(function);
            break;
        }
        case Kind::JSDocModifierTag: {
            const bool isMember = n->kind == Kind::PropertyDeclaration || isFunctionLikeWithJSDoc(n);
            Node* host = assignment ? assignment : isMember && listKind_ == ParsingContext::ClassMembers ? n : nullptr;
            if (!host || (host->modifierFlags & modifierToFlag(tag->op)))
                break;
            const std::size_t base = stack_.size();
            stack_.insert(stack_.end(), host->modifiers.begin(), host->modifiers.end());
            Node* modifier = finishNodeAt(make(tag->op), tag->pos, tag->end);
            modifier->flags |= NodeFlags::Reparsed;
            stack_.push_back(modifier);
            setModifiers(host, makeList(base, host->modifiers.present() ? host->modifiers.pos() : tag->pos,
                                        host->modifiers.present() ? host->modifiers.endPos() : tag->end));
            changed(host);
            break;
        }
        case Kind::JSDocAugmentsTag:
            if (n->kind != Kind::ClassDeclaration)
                break;
            for (Node* clause : heritageClauses(n))
                if (clause->op == Kind::ExtendsKeyword && !clause->list.empty() && !clause->list[0]->typeParameters.present() &&
                    tag->expression->typeParameters.present() &&
                    (!isEntityNameExpression(clause->list[0]->expression) ||
                     sameHeritageName(clause->list[0]->expression, tag->expression->expression))) {
                    // A copy: the ones of the tag are not bound, so a name that they declare themselves is not found there.
                    clause->list[0]->typeParameters = cloneList(tag->expression->typeParameters);
                    changed(clause->list[0]);
                }
            break;
        case Kind::JSDocImplementsTag: {
            if (n->kind != Kind::ClassDeclaration)
                break;
            Node* clause = nullptr;
            for (Node* other : heritageClauses(n))
                if (other->op == Kind::ImplementsKeyword)
                    clause = other;
            const bool isNew = !clause;
            if (isNew) {
                clause = make(Kind::HeritageClause);
                clause->op = Kind::ImplementsKeyword;
            }
            std::size_t base = stack_.size();
            stack_.insert(stack_.end(), clause->list.begin(), clause->list.end());
            stack_.push_back(tag->expression);
            clause->list = makeList(base, isNew ? tag->expression->pos : clause->list.pos(), tag->expression->end);
            if (isNew) {
                finishNodeAt(clause, tag->expression->pos, tag->expression->end);
                clause->flags |= NodeFlags::Reparsed;
                Node* all = n->type ? n->type : make(Kind::HeritageClause);
                base = stack_.size();
                stack_.insert(stack_.end(), all->list.begin(), all->list.end());
                stack_.push_back(clause);
                all->list = makeList(base, all->list.present() ? all->list.pos() : clause->pos, clause->end);
                if (!n->type) {
                    finishNodeAt(all, clause->pos, clause->end);
                    n->type = all;
                }
                adoptAll(n);
                clause->parent = n;  // (the class, as the parser has it for other clauses)
            }
            changed(clause);
            break;
        }
        default: break;
    }
}

Node* Parser::withJSDoc(Node* n, const JSDocInfo& jsDoc)
{
    if (!jsDoc.has)
        return n;
    if (isJavaScript()) {
        parseJSDocOf(n, jsDoc);
        return n;
    }
    n->flags |= NodeFlags::HasJSDoc | (jsDoc.deprecated ? std::uint32_t(NodeFlags::Deprecated) : 0);
    return n;
}

void Parser::parseJSDocOf(Node* n, const JSDocInfo& jsDoc)
{
    // A comment on the line of the token before it belongs to that token, but for these nodes.
    bool collecting = jsDoc.fullStart == 0;
    switch (n->kind) {
        case Kind::Parameter: case Kind::TypeParameter: case Kind::FunctionExpression: case Kind::ArrowFunction:
        case Kind::ParenthesizedExpression: case Kind::VariableDeclaration: case Kind::ExportSpecifier:
            collecting = true;
            break;
        default: break;
    }
    std::vector<std::pair<std::uint32_t, std::uint32_t>> comments;
    std::uint32_t p = jsDoc.fullStart;
    if (p == 0 && text_.substr(0, 2) == "#!")
        p = std::uint32_t(std::min(text_.find('\n'), text_.size()));
    while (p < jsDoc.end) {
        if (text_[p] == '\n' || text_[p] == '\r') {
            collecting = true;
            ++p;
        } else if (text_.substr(p, 2) == "/*") {
            const std::uint32_t end = std::uint32_t(std::min(text_.find("*/", p + 2), text_.size() - 2)) + 2;
            if (collecting && end - p > 4 && text_[p + 2] == '*')
                comments.emplace_back(p, end);
            p = end;
        } else if (text_.substr(p, 2) == "//") {
            p = std::uint32_t(std::min(text_.find_first_of("\r\n", p), text_.size()));
        } else {
            ++p;
        }
    }
    if (comments.empty())
        return;
    n->flags |= NodeFlags::HasJSDoc;

    const Scanner::State state = scanner_.state();
    const Kind token = token_;
    const bool hasParseError = hasParseError_;
    const std::size_t errors = file_.parseDiagnostics.size();
    hasParseError_ = false;
    inJSDoc_ = true;
    const std::size_t base = stack_.size();
    for (const auto& comment : comments) {
        JSDocParser parser(*this);
        if (Node* doc = parser.parse(comment.first + 3, comment.second - 2))
            stack_.push_back(doc);
        if (parser.isDeprecated())
            n->flags |= NodeFlags::Deprecated;
    }
    inJSDoc_ = false;
    const std::vector<Diagnostic> found(file_.parseDiagnostics.begin() + std::ptrdiff_t(errors), file_.parseDiagnostics.end());
    file_.parseDiagnostics.resize(errors);
    file_.bindDiagnostics.insert(file_.bindDiagnostics.end(), found.begin(), found.end());
    // The only errors of comments that count without a check of the file: a type or an overload without a name.
    for (const std::uint32_t at : jsDocMissingNames_)
        parseErrorAt(at, at + 1, Diagnostics::Identifier_expected);
    jsDocMissingNames_.clear();
    const bool lastHasTags = stack_.size() > base && stack_.back()->pos == comments.back().first + 3;
    if (stack_.size() > base) {
        const NodeList docs = makeList(base, comments.front().first, comments.back().second);
        ext(n).jsDoc = docs;
        for (Node* doc : docs)
            doc->parent = n;
        for (const Node* doc : docs)
            for (const Node* tag : doc->list)
                if (tag->kind == Kind::JSDocTypedefTag || tag->kind == Kind::JSDocCallbackTag || tag->kind == Kind::JSDocImportTag ||
                    tag->kind == Kind::JSDocOverloadTag)
                    reparseUnhosted(tag, n, doc);
        // Of several comments the last one speaks of the node.
        if (lastHasTags)
            for (const Node* tag : docs.back()->list)
                reparseHosted(tag, n, docs.back());
    }
    scanner_.setRange(0, std::uint32_t(text_.size()));
    scanner_.restore(state);
    token_ = token;
    hasParseError_ = hasParseError;
}

/// An element of a list, after the statements and members that the comments in it made: those from "firstMade" on, the ones
/// before are of a list around this one. Types and imports go up to the next list of statements.
void Parser::pushListElement(Node* element, ParsingContext kind, std::size_t firstMade)
{
    if (jsDocStatements_.size() > firstMade) {
        const bool isStatementList = kind == ParsingContext::SourceElements || kind == ParsingContext::BlockStatements;
        std::size_t kept = firstMade;
        for (std::size_t i = firstMade; i < jsDocStatements_.size(); ++i) {
            Node* const n = jsDocStatements_[i];
            const bool isFunction = n->kind == Kind::FunctionDeclaration || n->kind == Kind::MethodDeclaration || n->kind == Kind::Constructor;
            if (isFunction || isStatementList)
                stack_.push_back(n);
            else
                jsDocStatements_[kept++] = n;
        }
        jsDocStatements_.resize(kept);
    }
    if (element)
        stack_.push_back(element);
}

// ------------------------------------------------------------------ TypeScript in JavaScript ---

/// Reports what only a TypeScript file may have.
void Parser::collectJSSyntacticDiagnostics(Node* n)
{
    if (!n || (n->flags & NodeFlags::Reparsed) || n->kind == Kind::MissingDeclaration)
        return;
    const auto reportAt = [&](std::uint32_t start, std::uint32_t end, const Message& message, std::string_view argument = {}) {
        Diagnostic d;
        d.file = &file_;
        d.start = start;
        d.length = end - start;
        d.code = message.code;
        d.category = message.category;
        d.messageText = formatMessage(message, {std::string(argument)});
        file_.jsSyntacticDiagnostics.push_back(std::move(d));
        return &file_.jsSyntacticDiagnostics.back();
    };
    const auto report = [&](const Node* at, const Message& message, std::string_view argument = {}) {
        const std::uint32_t pos = at->pos == at->end ? skipTrivia(text_, at->pos) : at->pos;  // (a name that is missing)
        return reportAt(pos, std::max(pos, at->end), message, argument);
    };
    const auto isWritten = [](const Node* node) { return node && !(node->flags & NodeFlags::Reparsed); };
    const auto isWrittenList = [&](NodeList list) { return !list.empty() && isWritten(list[0]); };
    const auto checkModifiers = [&](bool isConstValid) {
        for (const Node* m : n->modifiers) {
            const bool isTypeScript = (modifierToFlag(m->kind) & ModifierFlags::TypeScriptModifier) != 0;
            if (isWritten(m) && isTypeScript && !(isConstValid && m->kind == Kind::ConstKeyword))
                report(m, Diagnostics::The_0_modifier_can_only_be_used_in_TypeScript_files, tokenToString(m->kind));
        }
    };
    const auto checkTypeAnnotation = [&](const Node* type) {
        if (isWritten(type))
            report(type, Diagnostics::Type_annotations_can_only_be_used_in_TypeScript_files);
    };
    const auto walkTypes = [&](NodeList list) {
        for (Node* child : list)
            collectJSDiagnosticsInType(child);
    };
    const auto checkQuestion = [&](const Node* token) {
        if (isWritten(token) && token->kind == Kind::QuestionToken)
            report(token, Diagnostics::The_0_modifier_can_only_be_used_in_TypeScript_files, "?");
    };
    const auto walk = [&](Node* child) { collectJSSyntacticDiagnostics(child); };
    const auto walkAll = [&](NodeList list) {
        for (Node* child : list)
            walk(child);
    };

    // Decorators.
    const auto firstDecorator = [&](std::size_t from) -> const Node* {
        for (std::size_t i = from; i < n->modifiers.size(); ++i)
            if (n->modifiers[i]->kind == Kind::Decorator)
                return n->modifiers[i];
        return nullptr;
    };
    if (const Node* decorator = firstDecorator(0)) {
        switch (n->kind) {
            case Kind::PropertyAssignment: case Kind::ShorthandPropertyAssignment: case Kind::FunctionDeclaration: case Kind::Constructor:
            case Kind::IndexSignature: case Kind::ClassStaticBlockDeclaration: case Kind::VariableStatement:
            case Kind::InterfaceDeclaration: case Kind::TypeAliasDeclaration: case Kind::EnumDeclaration: case Kind::ModuleDeclaration:
            case Kind::ImportEqualsDeclaration: case Kind::ImportDeclaration: case Kind::NamespaceExportDeclaration:
            case Kind::ExportDeclaration: case Kind::ExportAssignment:
                report(decorator, Diagnostics::Decorators_are_not_valid_here);
                break;
            case Kind::ClassDeclaration: {
                std::size_t exportIndex = n->modifiers.size(), defaultIndex = n->modifiers.size(), first = n->modifiers.size();
                for (std::size_t i = n->modifiers.size(); i-- > 0;) {
                    const Kind kind = n->modifiers[i]->kind;
                    (kind == Kind::ExportKeyword ? exportIndex : kind == Kind::DefaultKeyword ? defaultIndex : kind == Kind::Decorator ? first : i) = i;
                }
                if (exportIndex == n->modifiers.size())
                    break;
                if (first > exportIndex && defaultIndex < n->modifiers.size() && first < defaultIndex) {
                    report(decorator, Diagnostics::Decorators_are_not_valid_here);
                } else if (first < exportIndex) {
                    if (const Node* trailing = firstDecorator(exportIndex)) {
                        Diagnostic* d = report(trailing, Diagnostics::Decorators_may_not_appear_after_export_or_export_default_if_they_also_appear_before_export);
                        Diagnostic related;
                        related.file = &file_;
                        related.start = decorator->pos;
                        related.length = decorator->end - decorator->pos;
                        related.code = Diagnostics::Decorator_used_before_export_here.code;
                        related.category = Diagnostics::Decorator_used_before_export_here.category;
                        related.messageText = formatMessage(Diagnostics::Decorator_used_before_export_here);
                        d->relatedInformation.push_back(std::move(related));
                    }
                }
                break;
            }
            default: break;
        }
    }

    switch (n->kind) {
        case Kind::ImportDeclaration:
            if (n->body && n->body->op == Kind::TypeKeyword) {
                report(n, Diagnostics::_0_declarations_can_only_be_used_in_TypeScript_files, "import type");
                return;
            }
            break;
        case Kind::ExportDeclaration:
            if (n->op == Kind::TypeKeyword) {
                report(n, Diagnostics::_0_declarations_can_only_be_used_in_TypeScript_files, "export type");
                return;
            }
            break;
        case Kind::ImportSpecifier: case Kind::ExportSpecifier:
            if (n->op == Kind::TypeKeyword)
                report(n, Diagnostics::_0_declarations_can_only_be_used_in_TypeScript_files,
                       n->kind == Kind::ImportSpecifier ? "import...type" : "export...type");
            return;
        case Kind::ImportEqualsDeclaration: report(n, Diagnostics::import_can_only_be_used_in_TypeScript_files); return;
        case Kind::ExportAssignment:
            if (n->token)
                report(n, Diagnostics::export_can_only_be_used_in_TypeScript_files);
            walk(n->expression);
            return;
        case Kind::HeritageClause:
            if (n->op == Kind::ImplementsKeyword) {
                report(n, Diagnostics::implements_clauses_can_only_be_used_in_TypeScript_files);
                walkTypes(n->list);
                return;
            }
            break;
        case Kind::InterfaceDeclaration:
            report(n->name, Diagnostics::_0_declarations_can_only_be_used_in_TypeScript_files, "interface");
            collectJSDiagnosticsInType(n);
            return;
        case Kind::TypeAliasDeclaration:
            report(n->name, Diagnostics::Type_aliases_can_only_be_used_in_TypeScript_files);
            collectJSDiagnosticsInType(n);
            return;
        case Kind::EnumDeclaration:
            report(n->name, Diagnostics::_0_declarations_can_only_be_used_in_TypeScript_files, "enum");
            break;
        case Kind::ModuleDeclaration:
            if (n->name->kind == Kind::Identifier && !(n->flags & NodeFlags::GlobalAugmentation))
                report(n->name, Diagnostics::_0_declarations_can_only_be_used_in_TypeScript_files,
                       n->flags & NodeFlags::Namespace ? "namespace" : "module");
            walk(n->body);
            return;
        case Kind::NonNullExpression: report(n, Diagnostics::Non_null_assertions_can_only_be_used_in_TypeScript_files); break;
        case Kind::AsExpression: case Kind::SatisfiesExpression:
            if (isWritten(n->type))
                report(n->type, n->kind == Kind::AsExpression ? Diagnostics::Type_assertion_expressions_can_only_be_used_in_TypeScript_files
                                                              : Diagnostics::Type_satisfaction_expressions_can_only_be_used_in_TypeScript_files);
            walk(n->expression);
            collectJSDiagnosticsInType(n->type);
            return;
        case Kind::IndexSignature:
            report(n, Diagnostics::Signature_declarations_can_only_be_used_in_TypeScript_files);
            collectJSDiagnosticsInType(n);
            return;
        case Kind::VariableStatement: checkModifiers(true); break;
        case Kind::ClassDeclaration: case Kind::ClassExpression:
            checkModifiers(false);
            if (isWrittenList(n->typeParameters))
                reportAt(n->typeParameters[0]->pos, n->typeParameters.endPos(), Diagnostics::Type_parameter_declarations_can_only_be_used_in_TypeScript_files);
            break;
        case Kind::PropertyDeclaration:
            checkModifiers(false);
            checkQuestion(n->token);
            checkTypeAnnotation(n->type);
            walkAll(n->modifiers);
            walk(n->name);
            collectJSDiagnosticsInType(n->type);
            walk(n->initializer);
            return;
        case Kind::Parameter:
            if (n->modifierFlags & ~std::uint32_t(ModifierFlags::Decorator))
                reportAt(n->modifiers[0]->pos, n->modifiers.back()->end, Diagnostics::Parameter_modifiers_can_only_be_used_in_TypeScript_files);
            checkQuestion(n->body);
            checkTypeAnnotation(n->type);
            walk(n->name);
            collectJSDiagnosticsInType(n->type);
            walk(n->initializer);
            return;
        case Kind::VariableDeclaration:
            checkTypeAnnotation(n->type);
            walk(n->name);
            collectJSDiagnosticsInType(n->type);
            walk(n->initializer);
            return;
        case Kind::FunctionDeclaration: case Kind::MethodDeclaration: case Kind::Constructor: case Kind::GetAccessor: case Kind::SetAccessor:
        case Kind::FunctionExpression: case Kind::ArrowFunction:
            checkModifiers(false);
            if (isWrittenList(n->typeParameters))
                reportAt(n->typeParameters[0]->pos, n->typeParameters.endPos(), Diagnostics::Type_parameter_declarations_can_only_be_used_in_TypeScript_files);
            if (!n->body)
                report(n, Diagnostics::Signature_declarations_can_only_be_used_in_TypeScript_files);
            else
                checkTypeAnnotation(n->type);
            if (n->kind == Kind::MethodDeclaration)
                checkQuestion(n->token);
            walkAll(n->modifiers);
            walk(n->name);
            walkTypes(n->typeParameters);
            walkAll(n->list);
            collectJSDiagnosticsInType(n->type);
            walk(n->body);
            return;
        case Kind::CallExpression: case Kind::NewExpression: case Kind::ExpressionWithTypeArguments: case Kind::JsxSelfClosingElement:
        case Kind::JsxOpeningElement: case Kind::TaggedTemplateExpression:
            if (isWrittenList(n->typeParameters))
                reportAt(n->typeParameters.pos(), n->typeParameters.endPos(), Diagnostics::Type_arguments_can_only_be_used_in_TypeScript_files);
            break;
        case Kind::PropertyAssignment: case Kind::ShorthandPropertyAssignment:
            walk(n->name);
            walk(n->initializer);
            return;
        case Kind::BinaryExpression: {
            // Without recursion on the left side: "a + b + c + ..." can be long.
            PoolVector<Node*> operands;
            for (Node* left = n; ; left = left->expression) {
                operands.push_back(left->initializer);
                if (left->expression->kind != Kind::BinaryExpression) {
                    operands.push_back(left->expression);
                    break;
                }
            }
            for (std::size_t i = operands.size(); i-- > 0;)
                walk(operands[i]);
            return;
        }
        default: break;
    }
    for (Node* child : std::initializer_list<Node*>{n->name, n->expression, n->initializer, n->body})
        walk(child);
    // The increment of "for", and the heritage clauses.
    if (n->kind == Kind::ForStatement || n->kind == Kind::ClassDeclaration || n->kind == Kind::ClassExpression || n->kind == Kind::HeritageClause)
        walk(n->type);
    walkAll(n->modifiers);
    walkTypes(n->typeParameters);  // (parameters or arguments)
    walkAll(n->list);
}

/// A type has one error, for all of it. But the parameter of a set accessor, the body of an accessor, and expressions
/// have their own ones, however deep they are.
void Parser::collectJSDiagnosticsInType(Node* n)
{
    if (!n || (n->flags & NodeFlags::Reparsed))
        return;
    const bool isAccessor = n->kind == Kind::GetAccessor || n->kind == Kind::SetAccessor;
    switch (n->kind) {
        case Kind::GetAccessor: case Kind::SetAccessor: case Kind::PropertySignature: case Kind::MethodSignature: case Kind::CallSignature:
        case Kind::ConstructSignature: case Kind::IndexSignature: case Kind::TypeParameter: case Kind::Parameter: case Kind::HeritageClause:
        case Kind::ExpressionWithTypeArguments: case Kind::InterfaceDeclaration: case Kind::TypeAliasDeclaration:
            break;
        default:
            if (n->kind >= Kind::FirstTypeNode && n->kind <= Kind::LastTypeNode)
                break;
            collectJSSyntacticDiagnostics(n);
            return;
    }
    for (Node* child : std::initializer_list<Node*>{n->name, n->expression, n->type, n->initializer})
        collectJSDiagnosticsInType(child);
    for (Node* child : n->typeParameters)
        collectJSDiagnosticsInType(child);
    for (Node* child : n->list)
        isAccessor ? collectJSSyntacticDiagnostics(child) : collectJSDiagnosticsInType(child);
    isAccessor ? collectJSSyntacticDiagnostics(n->body) : collectJSDiagnosticsInType(n->body);
}

}  // namespace tsc
}  // namespace internal
}  // namespace script
