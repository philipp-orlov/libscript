// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Tokenizer. Reads UTF-8 source, produces tokens whose text payloads are
// already decoded into UTF-16.
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "script/internal/common.hpp"

namespace script {
namespace internal {
namespace ecmascript {

enum class Tok : std::uint8_t
{
    Eof,
    Identifier,
    PrivateName,  // #field
    Number,
    StringLit,
    Template,  // a whole `...${...}...` literal, pre-split
    BigIntLit, // text = the digits, with any 0x, 0o or 0b
    Regex,     // recognised so the error can say so

    // punctuation
    LBrace,
    RBrace,
    LParen,
    RParen,
    LBracket,
    RBracket,
    Semicolon,
    Comma,
    Dot,
    Ellipsis,
    Colon,
    Question,
    QuestionDot,
    QuestionQuestion,
    Arrow,
    Assign,
    PlusAssign,
    MinusAssign,
    StarAssign,
    SlashAssign,
    PercentAssign,
    StarStarAssign,
    ShlAssign,
    ShrAssign,
    UShrAssign,
    AmpAssign,
    PipeAssign,
    CaretAssign,
    AndAssign,
    OrAssign,
    NullishAssign,
    Plus,
    Minus,
    Star,
    Slash,
    Percent,
    StarStar,
    PlusPlus,
    MinusMinus,
    Shl,
    Shr,
    UShr,
    Amp,
    Pipe,
    Caret,
    Tilde,
    Bang,
    Lt,
    Gt,
    Le,
    Ge,
    EqEq,
    NotEq,
    EqEqEq,
    NotEqEq,
    AndAnd,
    OrOr,
    At,  // `@`, before a decorator

    // keywords
    Break,
    Case,
    Catch,
    Class,
    Const,
    Continue,
    Debugger,
    Default,
    Delete,
    Do,
    Else,
    Extends,
    Finally,
    For,
    Function,
    If,
    In,
    InstanceOf,
    Let,
    New,
    Return,
    Static,
    Super,
    Switch,
    This,
    Throw,
    Try,
    TypeOf,
    Var,
    Void,
    While,
    With,
    Yield,
    Async,
    Await,
    Of,
    Get,
    Set,
    True,
    False,
    Null,

    // TypeScript. All of these except `enum` are contextual: `identifierLike`
    // lets every one of them still be spelled as an ordinary name.
    Interface,
    Type,
    Enum,
    Implements,
    Declare,
    Namespace,
    Abstract,
    Readonly,
    KeyOf,
    As,
    Satisfies,
    Is,
    Public,
    Private,
    Protected,
    Override,
    Export,
};

const char* tokenName(Tok t) noexcept;

struct Token
{
    Tok type = Tok::Eof;
    std::uint32_t line = 1;
    bool newlineBefore = false;  ///< drives automatic semicolon insertion
    String text;                 ///< identifier name or string value
    double number = 0;
    /// Template literals arrive pre-split: `parts` are the cooked chunks and
    /// `exprs` the raw source of each `${...}`, re-parsed by the parser.
    std::vector<String> parts;
    std::vector<std::string> exprs;
    /// Each chunk as written, for a tag to see.
    std::vector<String> raws;
    /// A template with an escape that is none (`\xg`, `\1`): 1 for each such chunk of `parts`, and what is wrong with the
    /// first. Only a tagged template may have one (the chunk is undefined to the tag); empty when there is none.
    std::vector<std::uint8_t> badParts;
    std::string badEscape;
    bool isTemplate = false;  ///< there may be something in the five above
    /// An escape spelled this word, which was then no keyword.
    bool escapedKeyword = false;
    /// A name written with an escape: it is not one of the words that mean something only in their place (`from`, `target`).
    bool escaped = false;
    /// A number written with a leading zero, `017` or `09`.
    bool legacyOctal = false;
    /// A comment with `__PURE__` stands before it: the call that starts here has no effect (`Node::pureCall`).
    bool pureBefore = false;
    /// Where it is in the source, in bytes: from its first character to just past its last.
    std::uint32_t start = 0;
    std::uint32_t end = 0;
    std::uint32_t col = 0;  ///< the column of `start`, 1-based, in bytes

    /// Back to a fresh token, keeping the buffers of `text`, `parts`, `exprs` and `raws` for the next one.
    void reset() noexcept
    {
        type = Tok::Eof;
        line = 1;
        newlineBefore = false;
        text.clear();
        number = 0;
        if (isTemplate) {
            parts.clear();
            badParts.clear();
            badEscape.clear();
            exprs.clear();
            raws.clear();
            isTemplate = false;
        }
        escapedKeyword = false;
        escaped = false;
        legacyOctal = false;
        pureBefore = false;
        start = 0;
        end = 0;
        col = 0;
    }
};

/// A single-pass tokenizer. Division and regular-expression literals are told
/// apart by the parser, which asks for a token knowing whether an operand or
/// an operator may come next.
class Lexer
{
public:
    bool sawHtmlComment() const { return htmlComment_; }
    Lexer(std::string_view source, std::string name);

    /// Read the next token. `regexAllowed` selects the `/` interpretation.
    Token next(bool regexAllowed = true);
    /// The same, into `out`, which keeps what buffers it has: the parser reads every token this way.
    void next(Token& out, bool regexAllowed = true);
    /// `slash` was the last token read: back up and read it again as a regular expression literal.
    Token rescanAsRegex(const Token& slash);
    /// The same, with `slash` turned into the literal.
    void rescanAsRegex(Token& slash);

    /// Whether the next token may start with `c` (certainly not, when false), from a look at the characters only.
    bool mayStart(char c) const noexcept
    {
        std::size_t at = pos_;
        while (at < src_.size() && (src_[at] == ' ' || src_[at] == '\t' || src_[at] == '\n' || src_[at] == '\r'))
            ++at;
        const char next = at < src_.size() ? src_[at] : '\0';
        // What a comment (`<!--` and `-->` too) or a blank beyond ASCII hides is not known.
        const char second = at + 1 < src_.size() ? src_[at + 1] : '\0';
        return next == c || next == '/' || static_cast<unsigned char>(next) > 0x7F || (next == '<' && second == '!') ||
               (next == '-' && second == '-');
    }

    /// The byte reading goes on at.
    std::size_t offset() const noexcept { return pos_; }
    /// Go on reading at byte `pos`, which is on line `line`: where a function's text starts, to read it again.
    /// `lineStart`, when the caller knows it, is where that line starts: the lexer then does not look back for it
    /// (on a minified line of megabytes, each function read again looked back to the start).
    void seek(std::size_t pos, std::uint32_t line, std::size_t lineStart = std::size_t(-1)) noexcept
    {
        pos_ = pos;
        line_ = line;
        if (lineStart <= pos) {
            colLine_ = line;
            lineStart_ = lineStart;
        }
    }
    /// Where line `line` starts, if the lexer has found it; `std::size_t(-1)` otherwise.
    std::size_t knownLineStart(std::uint32_t line) const noexcept { return colLine_ == line ? lineStart_ : std::size_t(-1); }

    [[noreturn]] void fail(const std::string& message) const;
    [[noreturn]] static void fail(const std::string& sourceName, std::uint32_t line,
                                  const std::string& message);

private:
    char peek(std::size_t ahead = 0) const noexcept
    {
        return pos_ + ahead < src_.size() ? src_[pos_ + ahead] : '\0';
    }
    /// The next token when it is a word in ASCII or a mark that starts no longer one, after nothing but spaces and line feeds.
    bool nextPlain(Token& out);
    bool skipSpace();  ///< returns true when a line terminator was crossed
    void readToken(Token& t, bool regexAllowed);
    void readNumber(Token& t);
    void readString(Token& t, char quote);
    void readTemplate(Token& t);
    /// Step over the code of a template substitution, from just after its `${` to its closing brace.
    void skipSubstitution();
    /// Step over a template literal, from just after its opening backquote to its closing one.
    void skipTemplateText();
    void readIdentifier(Token& t);
    void readEscape(String& out);
    /// The last escape was a legacy octal one, or `\8` or `\9`: fine in sloppy code, an error in strict code or a template.
    bool sawLegacyEscape_ = false;
    bool pureNext_ = false;  ///< a comment with `__PURE__` was skipped since the last token
    bool anyToken_ = false;  ///< a token was read: `-->` at the start of the source, after comments only, is a comment
    bool htmlComment_ = false;  ///< a comment that `<!--` or `-->` starts was skipped: a module has none

    bool unicodeSpace(bool& sawNewline);
    std::string_view src_;
    std::shared_ptr<const std::string> name_;  ///< shared: a look ahead copies the lexer
    std::size_t pos_ = 0;
    std::uint32_t line_ = 1;
    /// Columns: where line `colLine_` starts. Only a token on another line than the token before looks back for the line
    /// break before it (past the line's indentation, no further); the others reuse it. A seek works the same way.
    std::uint32_t colLine_ = 0;
    std::size_t lineStart_ = 0;
    std::uint32_t columnAt(std::size_t at);
};

/// Maps an identifier to its keyword token, or `Tok::Identifier`.
Tok keywordOf(StringView word) noexcept;

}  // namespace ecmascript
}  // namespace internal
}  // namespace script
