// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Tokenizer. Reads UTF-8 source, produces tokens whose names are of the tree's table (`NameTable`) and whose literals are
// already decoded into UTF-16.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "script/internal/common.hpp"
#include "script/internal/ecmascript/tree_memory.hpp"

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

/// What a template literal has. It arrives split already: `parts` are the cooked chunks and `exprs` the raw source of each
/// `${...}`, re-parsed by the parser.
struct TemplateText
{
    TreeSpan<StringView> parts;
    TreeSpan<std::string_view> exprs;  ///< in the source
    /// Each chunk as written, for a tag to see.
    TreeSpan<StringView> raws;
    /// A template with an escape that is none (`\xg`, `\1`): 1 for each such chunk of `parts`, and what is wrong with the
    /// first. Only a tagged template may have one (the chunk is undefined to the tag); empty when there is none.
    TreeSpan<std::uint8_t> badParts;
    std::string_view badEscape;
};
static_assert(std::is_trivially_destructible_v<TemplateText>, "nobody destroys what a tree has");

struct Token
{
    Tok type = Tok::Eof;
    bool newlineBefore = false;  ///< drives automatic semicolon insertion
    /// An escape spelled this word, which was then no keyword.
    bool escapedKeyword = false;
    /// A name written with an escape: it is not one of the words that mean something only in their place (`from`, `target`).
    bool escaped = false;
    /// A number written with a leading zero, `017` or `09`.
    bool legacyOctal = false;
    /// A comment with `__PURE__` stands before it: the call that starts here has no effect (`Node::pureCall`).
    bool pureBefore = false;
    std::uint32_t line = 1;
    /// Where it is in the source, in bytes: from its first character to just past its last.
    std::uint32_t start = 0;
    std::uint32_t end = 0;
    std::uint32_t col = 0;  ///< the column of `start`, 1-based, in bytes
    NameRef text;                 ///< identifier name or string value
    union
    {
        double number = 0;             ///< of a Number
        const TemplateText* parts;     ///< of a Template
    };
};

/// A single-pass tokenizer. Division and regular-expression literals are told
/// apart by the parser, which asks for a token knowing whether an operand or
/// an operator may come next.
class Lexer
{
public:
    bool sawHtmlComment() const { return htmlComment_; }
    /// `name`, the source's in messages, must outlive the lexer.
    Lexer(std::string_view source, const std::string& name) : src_(source), name_(&name), tree_(&TreeMemory::current()) {}

    /// Read the next token. `regexAllowed` selects the `/` interpretation.
    Token next(bool regexAllowed = true)
    {
        Token t;
        next(t, regexAllowed);
        return t;
    }
    void next(Token& out, bool regexAllowed = true);
    /// Leaves out the values of the tokens that nobody will ask for: of strings and templates (those with an escape may have one).
    void skim() noexcept { skim_ = true; }
    /// `slash` was the last token read: back up and read it again as a regular expression literal.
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

    std::string_view source() const noexcept { return src_; }
    /// Read `source` from its start instead.
    void restart(std::string_view source) noexcept
    {
        src_ = source;
        pos_ = lineStart_ = 0;
        line_ = 1;
        colLine_ = 0;
        anyToken_ = false;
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

    /// Inside an array literal, right after a number (or, with `minus`, after the `-` before one): steps over the numbers in
    /// decimal digits that follow, each a whole element, and stops before the comma or the bracket after the last. How many, with
    /// that first one if `minus`; their values to `out` when somebody wants them. 0, with nothing read, when the first is no whole element.
    std::size_t numberRun(bool minus, Vec<double>* out);

private:
    bool plainNumber(std::size_t& at, double& value) const noexcept;
    char peek(std::size_t ahead = 0) const noexcept
    {
        return pos_ + ahead < src_.size() ? src_[pos_ + ahead] : '\0';
    }
    bool skipSpace(bool sawNewline);  ///< returns true when a line terminator was crossed
    void readToken(Token& t, bool regexAllowed);
    void readNumber(Token& t);
    void readString(Token& t, char quote);
    void readTemplate(Token& t);
    /// Step over the code of a template substitution, from just after its `${` to its closing brace.
    void skipSubstitution();
    std::size_t substitutions_ = 0;  ///< how many `skipSubstitution` is in, one inside the other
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
    const std::string* name_;
    TreeMemory* tree_;
    bool skim_ = false;
    std::size_t pos_ = 0;
    std::uint32_t line_ = 1;
    /// Columns: where line `colLine_` starts. Only a token on another line than the token before looks back for the line
    /// break before it (past the line's indentation, no further); the others reuse it. A seek works the same way.
    std::uint32_t colLine_ = 0;
    std::size_t lineStart_ = 0;
    std::uint32_t columnAt(std::size_t at);
};

/// The token at the cursor, and the one after it once somebody asks: they are the same whoever reads them, as `/` is read as a
/// division until the parser says that an operand is wanted (`Lexer::rescanAsRegex`).
struct TokenReader
{
    explicit TokenReader(const Lexer& lexer) : lexer_(lexer), ahead_(lexer) {}

    void read(bool regexAllowed = false)
    {
        if (peeked_) {
            cur_ = next_;
            lexer_ = ahead_;
            peeked_ = false;
        } else {
            lexer_.next(cur_, regexAllowed);
        }
    }
    const Token& peek()
    {
        if (!peeked_) {
            ahead_ = lexer_;
            ahead_.next(next_, false);
            peeked_ = true;
        }
        return next_;
    }
    void seek(std::size_t pos, std::uint32_t line, std::size_t lineStart = std::size_t(-1))
    {
        lexer_.seek(pos, line, lineStart);
        peeked_ = false;
    }

    Lexer lexer_;
    Token cur_;
    Lexer ahead_;   ///< after `next_`
    Token next_;
    bool peeked_ = false;
};

}  // namespace ecmascript
}  // namespace internal
}  // namespace script
