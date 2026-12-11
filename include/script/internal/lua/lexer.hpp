// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Lua tokenizer. Reads UTF-8 source and produces the whole token stream at once. Long strings and long comments
// (`[[...]]`, `[==[...]==]`) are read here, and every string literal arrives with its escapes already decoded.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "script/internal/common.hpp"

namespace script {
namespace internal {
namespace lua {

enum class Tok : std::uint8_t
{
    Eof,
    Name,
    Number,
    String,

    // keywords
    And,
    Break,
    Do,
    Else,
    Elseif,
    End,
    False,
    For,
    Function,
    Goto,
    If,
    In,
    Local,
    Nil,
    Not,
    Or,
    Repeat,
    Return,
    Then,
    True,
    Until,
    While,

    // operators and punctuation
    Plus,
    Minus,
    Star,
    Slash,
    DoubleSlash,
    Percent,
    Caret,
    Hash,
    Amp,
    Tilde,
    Pipe,
    Shl,
    Shr,
    EqEq,
    NotEq,
    Le,
    Ge,
    Lt,
    Gt,
    Assign,
    LParen,
    RParen,
    LBrace,
    RBrace,
    LBracket,
    RBracket,
    DoubleColon,
    Semicolon,
    Colon,
    Comma,
    Dot,
    Concat,
    Dots,
};

struct Token
{
    Tok type = Tok::Eof;
    std::uint32_t line = 0;
    String text;        ///< a name, or a string literal's decoded text
    double number = 0;  ///< a number literal's value
};

const char* tokenName(Tok type) noexcept;

class Lexer
{
public:
    Lexer(std::string_view source, const std::string& name);

    /// Every token, ending with `Eof`. Throws `Error(SyntaxError)`.
    std::vector<Token> tokenize();

    [[noreturn]] static void fail(const std::string& sourceName, std::uint32_t line, const std::string& message);

private:
    [[noreturn]] void fail(const std::string& message) const;
    char peek(std::size_t ahead = 0) const noexcept
    {
        const std::size_t i = pos_ + ahead;
        return i < src_.size() ? src_[i] : '\0';
    }
    void newline();
    /// `[` followed by `=`* and `[`: the number of `=`, or -1 when this is not a long bracket.
    int longBracketLevel() const noexcept;
    std::string longString(int level);
    std::string quotedString(char quote);
    double numberLiteral();
    void skipComment();

    std::string_view src_;
    std::string name_;
    std::size_t pos_ = 0;
    std::uint32_t line_ = 1;
};

/// A Lua string's bytes as the engine's string: UTF-8 when they are valid UTF-8, one character per byte otherwise.
String luaString(std::string_view bytes);

}  // namespace lua
}  // namespace internal
}  // namespace script
