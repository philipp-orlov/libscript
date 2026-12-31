// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// C and C++ tokenizer. Reads UTF-8 source and produces the whole token
// stream, with the preprocessor already applied to the extent the front end
// supports it: `#include` lines are dropped (the library is built in),
// object-like `#define` macros are expanded in place, and every other
// directive is skipped. Function-like macros are refused. With `cpp` on, the
// C++ keywords are keywords; otherwise they are identifiers.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "script/internal/common.hpp"

namespace script {
namespace internal {
namespace typed {
struct Arena;
}
namespace c {

enum class Tok : std::uint8_t
{
    Eof,
    Identifier,
    IntLit,     ///< value in `intValue`; `isUnsigned`, `isLong` from the suffix
    FloatLit,   ///< value in `realValue`; `isFloat` for an `f` suffix
    CharLit,    ///< value in `intValue`
    StringLit,  ///< cooked text in `text`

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
    Arrow,      // ->
    Colon,
    ColonColon, // ::
    Question,
    Ellipsis,
    Assign,
    PlusAssign,
    MinusAssign,
    StarAssign,
    SlashAssign,
    PercentAssign,
    ShlAssign,
    ShrAssign,
    AmpAssign,
    PipeAssign,
    CaretAssign,
    Plus,
    Minus,
    Star,
    Slash,
    Percent,
    PlusPlus,
    MinusMinus,
    Shl,
    Shr,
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
    AndAnd,
    OrOr,

    // keywords
    Auto,
    Bool,       // _Bool and bool
    Break,
    Case,
    Char,
    Const,
    Continue,
    Default,
    Do,
    Double,
    Else,
    Enum,
    Extern,
    False,
    Float,
    For,
    Goto,
    If,
    Inline,
    Int,
    Long,
    Register,
    Restrict,
    Return,
    Short,
    Signed,
    Sizeof,
    Static,
    Struct,
    Switch,
    True,
    Typedef,
    Union,
    Unsigned,
    Void,
    Volatile,
    While,

    // C++ only
    Class,
    Public,
    Private,
    Protected,
    This,
    New,
    Delete,
    Namespace,
    Using,
    Virtual,
    Override,
    Nullptr,
    Try,
    Catch,
    Throw,
    Template,
    Typename,
    Operator,
    Friend,
    Explicit,
    Constexpr,
    Mutable,
    Noexcept,
    StaticCast,
    DynamicCast,
    ConstCast,
    ReinterpretCast,
};

const char* tokenName(Tok t) noexcept;

struct Token
{
    Tok type = Tok::Eof;
    bool isUnsigned = false;
    bool isLong = false;
    bool isFloat = false;
    std::uint32_t line = 1;
    std::uint32_t column = 1;
    std::uint32_t length = 0;  ///< of `chars`
    union
    {
        std::int64_t intValue = 0;  ///< of an integer or a character
        double realValue;           ///< of a FloatLit
        const Char* chars;          ///< identifier name or string value, in the arena
    };

    void setText(StringView text) noexcept
    {
        chars = text.data();
        length = std::uint32_t(text.size());
    }
    /// Empty for a token without one.
    StringView view() const noexcept { return length ? StringView(chars, length) : StringView(); }
    String text() const { return String(view()); }
};
static_assert(sizeof(Token) == 24 && std::is_trivially_copyable_v<Token>);

class Lexer
{
public:
    /// `name`, the source's in messages, must outlive the lexer. The texts of the tokens go to `arena`.
    Lexer(std::string_view source, const std::string& name, typed::Arena& arena, bool cpp = false);

    /// The whole stream, ending in `Eof`. Throws `Error(SyntaxError)`.
    Vec<Token> tokenize();

    [[noreturn]] static void fail(const std::string& sourceName, std::uint32_t line,
                                  const std::string& message);

private:
    char peek(std::size_t ahead = 0) const noexcept
    {
        return pos_ + ahead < src_.size() ? src_[pos_ + ahead] : '\0';
    }
    [[noreturn]] void fail(const std::string& message) const { fail(name_, line_, message); }

    /// Skip whitespace and comments; returns true at the start of a line.
    void skipSpace();
    void directive(Vec<Token>& out);
    bool readToken(Vec<Token>& out);
    Token readNumber();
    Token readChar();
    Token readString();
    Token readIdentifier();
    std::uint32_t readEscape();
    void emit(Vec<Token>& out, const Token& token);

    std::string_view src_;
    const std::string& name_;
    typed::Arena& arena_;
    bool cpp_ = false;
    std::size_t pos_ = 0;
    std::size_t lineStart_ = 0;
    std::uint32_t line_ = 1;
    bool atLineStart_ = true;
    /// Object-like macros, by name, as the tokens that replace them.
    PoolMap<String, Vec<Token>> macros_;
    int expansionDepth_ = 0;
};

Tok keywordOf(std::string_view word, bool cpp) noexcept;

}  // namespace c
}  // namespace internal
}  // namespace script
