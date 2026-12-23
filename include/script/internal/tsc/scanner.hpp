// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// From text to tokens: TypeScript's scanner.ts, under the same names.
//
// Only the parser and the JSDoc parser use it. A token's value is a view of the text where it is written without escapes,
// and of the arena where not, so nothing is allocated for an ordinary token.
#pragma once

#include "script/internal/tsc/syntax.hpp"

namespace script {
namespace internal {
namespace tsc {

/// What the scanner noticed about a token (and about the blanks and comments before it).
namespace TokenFlags {
enum : std::uint32_t
{
    None = 0, PrecedingLineBreak = 1u << 0, PrecedingJSDocComment = 1u << 1, Unterminated = 1u << 2, ExtendedUnicodeEscape = 1u << 3,
    Scientific = 1u << 4, Octal = 1u << 5, HexSpecifier = 1u << 6, BinarySpecifier = 1u << 7, OctalSpecifier = 1u << 8,
    ContainsSeparator = 1u << 9, UnicodeEscape = 1u << 10, ContainsInvalidEscape = 1u << 11, HexEscape = 1u << 12,
    ContainsLeadingZero = 1u << 13, ContainsInvalidSeparator = 1u << 14, PrecedingJSDocLeadingAsterisks = 1u << 15,
    SingleQuote = 1u << 16, PrecedingJSDocWithDeprecated = 1u << 17,
    BinaryOrOctalSpecifier = BinarySpecifier | OctalSpecifier, WithSpecifier = HexSpecifier | BinaryOrOctalSpecifier,
    IsInvalid = Octal | ContainsLeadingZero | ContainsInvalidSeparator | ContainsInvalidEscape,
};
}

/// The tokens of a JSDoc comment outside its types that no program text has.
enum class JSDocToken : std::uint8_t
{
    EndOfFile, WhitespaceTrivia, NewLineTrivia, AtToken, AsteriskToken, OpenBraceToken, CloseBraceToken, OpenBracketToken,
    CloseBracketToken, OpenParenToken, CloseParenToken, LessThanToken, GreaterThanToken, EqualsToken, CommaToken, DotToken,
    BacktickToken, HashToken, Identifier, Unknown,
};

/// One UTF-8 character at "pos" and how many bytes it takes; a byte that starts none is U+FFFD of one byte.
char32_t decodeCharacter(std::string_view text, std::uint32_t pos, std::uint32_t& size) noexcept;
/// Adds a character to UTF-8 text; the two halves of a surrogate pair become one character.
void appendCharacter(std::string& out, char32_t c);
/// "text" with two halves of a surrogate pair next to each other as the one character they are.
std::string combineSurrogatePairs(std::string text);
bool isWhiteSpaceSingleLine(char32_t c) noexcept;
bool isLineBreak(char32_t c) noexcept;
bool isIdentifierStart(char32_t c) noexcept;
bool isIdentifierPart(char32_t c) noexcept;
/// The keyword a word is, or Identifier.
Kind stringToKeyword(std::string_view word) noexcept;
/// Every keyword, in the order of the kinds from FirstKeyword.
const char* keywordText(Kind keyword) noexcept;
/// Past the blanks and comments at "pos" (utilities.hpp has "skipTrivia", which other parts use).
std::uint32_t skipBlanksAndComments(std::string_view text, std::uint32_t pos, bool stopAfterLineBreak = false,
                                    bool stopAtComments = false) noexcept;

class Scanner
{
public:
    /// What a look ahead saves and puts back.
    struct State
    {
        std::uint32_t pos = 0;
        std::uint32_t fullStart = 0;   ///< where the last token ended: the blanks and comments before this one start here
        std::uint32_t start = 0;       ///< of the token itself
        std::uint32_t tokenFlags = 0;
        std::uint32_t directives = 0;  ///< how many comment directives there were
        std::uint32_t jsDocStart = 0, jsDocEnd = 0;  ///< the last JSDoc comment before the token
        Kind token = Kind::Unknown;
        std::string_view value;
    };
    using OnError = void (*)(void* parser, const Message& message, std::uint32_t pos, std::uint32_t length,
                             std::string_view argument);

    Scanner(std::string_view text, Arena& arena, OnError onError, void* parser)
        : text_(text), end_(std::uint32_t(text.size())), arena_(arena), onError_(onError), parser_(parser)
    {}

    const State& state() const noexcept { return s_; }
    void restore(const State& s)
    {
        s_ = s;
        commentDirectives.resize(s.directives);
    }
    void setLanguageVariant(LanguageVariant v) noexcept { jsx_ = v == LanguageVariant::JSX; }
    /// Limits the scanner to [start, end) of the text, for a JSDoc comment.
    void setRange(std::uint32_t start, std::uint32_t end) noexcept;
    void resetTokenState(std::uint32_t pos) noexcept;
    /// Inside a type of a JSDoc comment a "*" that starts a line is no token.
    void setInJSDocType(bool on) noexcept { inJSDocType_ += on ? 1 : -1; }

    Kind token() const noexcept { return s_.token; }
    std::uint32_t tokenFullStart() const noexcept { return s_.fullStart; }
    std::uint32_t tokenStart() const noexcept { return s_.start; }
    std::uint32_t tokenEnd() const noexcept { return s_.pos; }
    std::string_view tokenText() const noexcept { return text_.substr(s_.start, s_.pos - s_.start); }
    std::string_view tokenValue() const noexcept { return s_.value; }
    std::uint32_t tokenFlags() const noexcept { return s_.tokenFlags; }
    bool hasPrecedingLineBreak() const noexcept { return (s_.tokenFlags & TokenFlags::PrecedingLineBreak) != 0; }

    Kind scan();
    Kind reScanGreaterToken();
    Kind reScanAsteriskEqualsToken();
    Kind reScanSlashToken();
    Kind reScanTemplateToken(bool isTaggedTemplate);
    Kind reScanLessThanToken();
    Kind reScanQuestionToken();
    Kind reScanInvalidIdentifier();
    Kind scanJsxToken() { return scanJsxTokenWorker(true); }
    Kind reScanJsxToken(bool allowMultilineJsxText = true);
    Kind scanJsxIdentifier();
    Kind scanJsxAttributeValue();
    /// The next token of a comment's text. Its text is "tokenText()".
    JSDocToken scanJSDocToken();

    std::vector<CommentDirective> commentDirectives;

private:
    int at(std::uint32_t pos) const noexcept { return pos < end_ ? int(static_cast<unsigned char>(text_[pos])) : -1; }
    void error(const Message& message) { error(message, s_.pos, 0); }
    void error(const Message& message, std::uint32_t pos, std::uint32_t length, std::string_view argument = {})
    {
        if (onError_)
            onError_(parser_, message, pos, length, argument);
    }
    Kind punctuation(Kind kind, std::uint32_t length) noexcept
    {
        s_.pos += length;
        return s_.token = kind;
    }
    std::string_view keep(const std::string& value);
    bool scanWord();
    bool scanIdentifierPartsSlow(std::uint32_t from, std::string_view prefix);
    char32_t peekUnicodeEscape(std::uint32_t pos, std::uint32_t& length) const noexcept;
    void scanString(bool jsxAttributeString);
    Kind scanTemplateAndSetTokenValue(bool shouldEmitInvalidEscapeError);
    void scanEscapeSequence(std::string& out, bool reportErrors);
    void scanExtendedUnicodeEscape(std::string& out, bool reportErrors);
    Kind scanNumber();
    std::string scanNumberFragment();
    bool scanDigits() noexcept;
    void checkForIdentifierStartAfterNumericLiteral(std::uint32_t numericStart, bool isScientific);
    Kind scanRadixNumber(int radix);
    Kind finishInteger(int radix, std::string_view digits);
    void setNumberValue(std::string_view decimal);
    void scanMultiLineComment();
    void processCommentDirective(std::uint32_t start, std::uint32_t end, bool multiLine);
    bool isConflictMarker(std::uint32_t pos) const noexcept;
    void scanConflictMarkerTrivia();
    Kind scanJsxTokenWorker(bool allowMultilineJsxText);
    Kind scanInvalidCharacter();

    std::string_view text_;
    std::uint32_t end_;
    Arena& arena_;
    OnError onError_;
    void* parser_;
    State s_;
    bool jsx_ = false;
    int inJSDocType_ = 0;
};

}  // namespace tsc
}  // namespace internal
}  // namespace script
