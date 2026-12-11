// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Lua tokenizer: see the header.
#include "script/internal/lua/lexer.hpp"

#include <cmath>
#include <cstdlib>

#include "script/error.hpp"

namespace script {
namespace internal {
namespace lua {

namespace {

struct Keyword
{
    const char* text;
    Tok type;
};

constexpr Keyword kKeywords[] = {
    {"and", Tok::And},       {"break", Tok::Break},   {"do", Tok::Do},         {"else", Tok::Else},
    {"elseif", Tok::Elseif}, {"end", Tok::End},       {"false", Tok::False},   {"for", Tok::For},
    {"function", Tok::Function}, {"goto", Tok::Goto}, {"if", Tok::If},         {"in", Tok::In},
    {"local", Tok::Local},   {"nil", Tok::Nil},       {"not", Tok::Not},       {"or", Tok::Or},
    {"repeat", Tok::Repeat}, {"return", Tok::Return}, {"then", Tok::Then},     {"true", Tok::True},
    {"until", Tok::Until},   {"while", Tok::While},
};

bool isNameStart(char c) noexcept
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

bool isDigit(char c) noexcept
{
    return c >= '0' && c <= '9';
}

bool isHexDigit(char c) noexcept
{
    return isDigit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

int hexValue(char c) noexcept
{
    if (isDigit(c))
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    return c - 'A' + 10;
}

void appendUtf8(std::string& out, std::uint32_t cp)
{
    if (cp < 0x80) {
        out += char(cp);
    } else if (cp < 0x800) {
        out += char(0xC0 | (cp >> 6));
        out += char(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        out += char(0xE0 | (cp >> 12));
        out += char(0x80 | ((cp >> 6) & 0x3F));
        out += char(0x80 | (cp & 0x3F));
    } else {
        out += char(0xF0 | (cp >> 18));
        out += char(0x80 | ((cp >> 12) & 0x3F));
        out += char(0x80 | ((cp >> 6) & 0x3F));
        out += char(0x80 | (cp & 0x3F));
    }
}

bool validUtf8(std::string_view s) noexcept
{
    std::size_t i = 0;
    while (i < s.size()) {
        const auto c = static_cast<unsigned char>(s[i]);
        std::size_t extra = 0;
        if (c < 0x80)
            extra = 0;
        else if ((c & 0xE0) == 0xC0 && c >= 0xC2)
            extra = 1;
        else if ((c & 0xF0) == 0xE0)
            extra = 2;
        else if ((c & 0xF8) == 0xF0 && c <= 0xF4)
            extra = 3;
        else
            return false;
        for (std::size_t k = 1; k <= extra; ++k) {
            if (i + k >= s.size() || (static_cast<unsigned char>(s[i + k]) & 0xC0) != 0x80)
                return false;
        }
        i += extra + 1;
    }
    return true;
}

}  // namespace

String luaString(std::string_view bytes)
{
    if (validUtf8(bytes))
        return fromUtf8(bytes);
    String out;
    out.reserve(bytes.size());
    for (char c : bytes)
        out += Char(static_cast<unsigned char>(c));
    return out;
}

const char* tokenName(Tok type) noexcept
{
    switch (type) {
        case Tok::Eof: return "<eof>";
        case Tok::Name: return "<name>";
        case Tok::Number: return "<number>";
        case Tok::String: return "<string>";
        case Tok::And: return "'and'";
        case Tok::Break: return "'break'";
        case Tok::Do: return "'do'";
        case Tok::Else: return "'else'";
        case Tok::Elseif: return "'elseif'";
        case Tok::End: return "'end'";
        case Tok::False: return "'false'";
        case Tok::For: return "'for'";
        case Tok::Function: return "'function'";
        case Tok::Goto: return "'goto'";
        case Tok::If: return "'if'";
        case Tok::In: return "'in'";
        case Tok::Local: return "'local'";
        case Tok::Nil: return "'nil'";
        case Tok::Not: return "'not'";
        case Tok::Or: return "'or'";
        case Tok::Repeat: return "'repeat'";
        case Tok::Return: return "'return'";
        case Tok::Then: return "'then'";
        case Tok::True: return "'true'";
        case Tok::Until: return "'until'";
        case Tok::While: return "'while'";
        case Tok::Plus: return "'+'";
        case Tok::Minus: return "'-'";
        case Tok::Star: return "'*'";
        case Tok::Slash: return "'/'";
        case Tok::DoubleSlash: return "'//'";
        case Tok::Percent: return "'%'";
        case Tok::Caret: return "'^'";
        case Tok::Hash: return "'#'";
        case Tok::Amp: return "'&'";
        case Tok::Tilde: return "'~'";
        case Tok::Pipe: return "'|'";
        case Tok::Shl: return "'<<'";
        case Tok::Shr: return "'>>'";
        case Tok::EqEq: return "'=='";
        case Tok::NotEq: return "'~='";
        case Tok::Le: return "'<='";
        case Tok::Ge: return "'>='";
        case Tok::Lt: return "'<'";
        case Tok::Gt: return "'>'";
        case Tok::Assign: return "'='";
        case Tok::LParen: return "'('";
        case Tok::RParen: return "')'";
        case Tok::LBrace: return "'{'";
        case Tok::RBrace: return "'}'";
        case Tok::LBracket: return "'['";
        case Tok::RBracket: return "']'";
        case Tok::DoubleColon: return "'::'";
        case Tok::Semicolon: return "';'";
        case Tok::Colon: return "':'";
        case Tok::Comma: return "','";
        case Tok::Dot: return "'.'";
        case Tok::Concat: return "'..'";
        case Tok::Dots: return "'...'";
    }
    return "?";
}

Lexer::Lexer(std::string_view source, const std::string& name) : src_(source), name_(name)
{
    // A first line starting with '#' (a Unix "shebang") is skipped, as the reference interpreter does.
    if (!src_.empty() && src_[0] == '#') {
        while (pos_ < src_.size() && src_[pos_] != '\n')
            ++pos_;
    }
}

void Lexer::fail(const std::string& sourceName, std::uint32_t line, const std::string& message)
{
    throw Error(ErrorCode::SyntaxError, sourceName + ":" + std::to_string(line) + ": " + message);
}

void Lexer::fail(const std::string& message) const
{
    fail(name_, line_, message);
}

void Lexer::newline()
{
    // \n, \r, \r\n and \n\r each count as one line break.
    const char c = peek();
    ++pos_;
    if ((peek() == '\n' || peek() == '\r') && peek() != c)
        ++pos_;
    ++line_;
}

int Lexer::longBracketLevel() const noexcept
{
    if (peek() != '[')
        return -1;
    std::size_t i = 1;
    int level = 0;
    while (peek(i) == '=') {
        ++level;
        ++i;
    }
    return peek(i) == '[' ? level : -1;
}

std::string Lexer::longString(int level)
{
    const std::uint32_t startLine = line_;
    pos_ += std::size_t(level) + 2;
    // A line break right after the opening bracket is not part of the string.
    if (peek() == '\r' || peek() == '\n')
        newline();
    std::string out;
    for (;;) {
        if (pos_ >= src_.size())
            fail(name_, startLine, "unfinished long string or comment");
        const char c = peek();
        if (c == ']') {
            std::size_t i = 1;
            int closing = 0;
            while (peek(i) == '=') {
                ++closing;
                ++i;
            }
            if (closing == level && peek(i) == ']') {
                pos_ += i + 1;
                return out;
            }
            out += c;
            ++pos_;
        } else if (c == '\r' || c == '\n') {
            newline();
            out += '\n';
        } else {
            out += c;
            ++pos_;
        }
    }
}

std::string Lexer::quotedString(char quote)
{
    ++pos_;
    std::string out;
    for (;;) {
        if (pos_ >= src_.size())
            fail("unfinished string");
        const char c = peek();
        if (c == quote) {
            ++pos_;
            return out;
        }
        if (c == '\n' || c == '\r')
            fail("unfinished string");
        if (c != '\\') {
            out += c;
            ++pos_;
            continue;
        }
        ++pos_;
        const char e = peek();
        switch (e) {
            case 'a': out += '\a'; ++pos_; break;
            case 'b': out += '\b'; ++pos_; break;
            case 'f': out += '\f'; ++pos_; break;
            case 'n': out += '\n'; ++pos_; break;
            case 'r': out += '\r'; ++pos_; break;
            case 't': out += '\t'; ++pos_; break;
            case 'v': out += '\v'; ++pos_; break;
            case '\\': out += '\\'; ++pos_; break;
            case '"': out += '"'; ++pos_; break;
            case '\'': out += '\''; ++pos_; break;
            case '\n':
            case '\r':
                newline();
                out += '\n';
                break;
            case 'x': {
                ++pos_;
                if (!isHexDigit(peek()) || !isHexDigit(peek(1)))
                    fail("hexadecimal digit expected in escape sequence");
                out += char(hexValue(peek()) * 16 + hexValue(peek(1)));
                pos_ += 2;
                break;
            }
            case 'z': {
                // Skips the white space that follows, line breaks included.
                ++pos_;
                for (;;) {
                    const char w = peek();
                    if (w == '\n' || w == '\r')
                        newline();
                    else if (w == ' ' || w == '\t' || w == '\f' || w == '\v')
                        ++pos_;
                    else
                        break;
                }
                break;
            }
            case 'u': {
                ++pos_;
                if (peek() != '{')
                    fail("missing '{' in \\u{xxxx}");
                ++pos_;
                std::uint32_t cp = 0;
                int digits = 0;
                while (isHexDigit(peek())) {
                    cp = cp * 16 + std::uint32_t(hexValue(peek()));
                    if (cp > 0x7FFFFFFFu)
                        fail("UTF-8 value too large");
                    ++pos_;
                    ++digits;
                }
                if (!digits)
                    fail("hexadecimal digit expected in escape sequence");
                if (peek() != '}')
                    fail("missing '}' in \\u{xxxx}");
                ++pos_;
                if (cp > 0x10FFFF)
                    fail("UTF-8 value too large");
                appendUtf8(out, cp);
                break;
            }
            default: {
                if (!isDigit(e))
                    fail("invalid escape sequence '\\" + std::string(1, e) + "'");
                int value = 0;
                for (int i = 0; i < 3 && isDigit(peek()); ++i) {
                    value = value * 10 + (peek() - '0');
                    ++pos_;
                }
                if (value > 255)
                    fail("decimal escape too large");
                out += char(value);
                break;
            }
        }
    }
}

double Lexer::numberLiteral()
{
    const std::size_t start = pos_;
    if (peek() == '0' && (peek(1) == 'x' || peek(1) == 'X')) {
        pos_ += 2;
        double mantissa = 0;
        int exponent = 0;
        bool any = false;
        while (isHexDigit(peek())) {
            mantissa = mantissa * 16 + hexValue(peek());
            ++pos_;
            any = true;
        }
        if (peek() == '.') {
            ++pos_;
            while (isHexDigit(peek())) {
                mantissa = mantissa * 16 + hexValue(peek());
                exponent -= 4;
                ++pos_;
                any = true;
            }
        }
        if (!any)
            fail("malformed number near '" + std::string(src_.substr(start, pos_ - start)) + "'");
        if (peek() == 'p' || peek() == 'P') {
            ++pos_;
            int sign = 1;
            if (peek() == '+' || peek() == '-') {
                sign = peek() == '-' ? -1 : 1;
                ++pos_;
            }
            if (!isDigit(peek()))
                fail("malformed number near '" + std::string(src_.substr(start, pos_ - start)) + "'");
            int e = 0;
            while (isDigit(peek())) {
                e = e < 100000 ? e * 10 + (peek() - '0') : e;
                ++pos_;
            }
            exponent += sign * e;
        }
        if (isNameStart(peek()) || isDigit(peek()))
            fail("malformed number near '" + std::string(src_.substr(start, pos_ - start + 1)) + "'");
        return std::ldexp(mantissa, exponent);
    }
    while (isDigit(peek()))
        ++pos_;
    if (peek() == '.') {
        ++pos_;
        while (isDigit(peek()))
            ++pos_;
    }
    if (peek() == 'e' || peek() == 'E') {
        ++pos_;
        if (peek() == '+' || peek() == '-')
            ++pos_;
        if (!isDigit(peek()))
            fail("malformed number near '" + std::string(src_.substr(start, pos_ - start)) + "'");
        while (isDigit(peek()))
            ++pos_;
    }
    if (isNameStart(peek()) || peek() == '.')
        fail("malformed number near '" + std::string(src_.substr(start, pos_ - start + 1)) + "'");
    const std::string text(src_.substr(start, pos_ - start));
    return std::strtod(text.c_str(), nullptr);
}

void Lexer::skipComment()
{
    // At "--".
    pos_ += 2;
    const int level = longBracketLevel();
    if (level >= 0) {
        longString(level);
        return;
    }
    while (pos_ < src_.size() && peek() != '\n' && peek() != '\r')
        ++pos_;
}

std::vector<Token> Lexer::tokenize()
{
    std::vector<Token> out;
    auto push = [&](Tok type, std::size_t width) {
        Token t;
        t.type = type;
        t.line = line_;
        out.push_back(std::move(t));
        pos_ += width;
    };
    for (;;) {
        const char c = peek();
        if (pos_ >= src_.size()) {
            push(Tok::Eof, 0);
            return out;
        }
        switch (c) {
            case '\n':
            case '\r': newline(); continue;
            case ' ':
            case '\t':
            case '\f':
            case '\v': ++pos_; continue;
            case '-':
                if (peek(1) == '-') {
                    skipComment();
                    continue;
                }
                push(Tok::Minus, 1);
                continue;
            case '+': push(Tok::Plus, 1); continue;
            case '*': push(Tok::Star, 1); continue;
            case '/': peek(1) == '/' ? push(Tok::DoubleSlash, 2) : push(Tok::Slash, 1); continue;
            case '%': push(Tok::Percent, 1); continue;
            case '^': push(Tok::Caret, 1); continue;
            case '#': push(Tok::Hash, 1); continue;
            case '&': push(Tok::Amp, 1); continue;
            case '~': peek(1) == '=' ? push(Tok::NotEq, 2) : push(Tok::Tilde, 1); continue;
            case '|': push(Tok::Pipe, 1); continue;
            case '<':
                if (peek(1) == '<')
                    push(Tok::Shl, 2);
                else if (peek(1) == '=')
                    push(Tok::Le, 2);
                else
                    push(Tok::Lt, 1);
                continue;
            case '>':
                if (peek(1) == '>')
                    push(Tok::Shr, 2);
                else if (peek(1) == '=')
                    push(Tok::Ge, 2);
                else
                    push(Tok::Gt, 1);
                continue;
            case '=': peek(1) == '=' ? push(Tok::EqEq, 2) : push(Tok::Assign, 1); continue;
            case '(': push(Tok::LParen, 1); continue;
            case ')': push(Tok::RParen, 1); continue;
            case '{': push(Tok::LBrace, 1); continue;
            case '}': push(Tok::RBrace, 1); continue;
            case ']': push(Tok::RBracket, 1); continue;
            case ';': push(Tok::Semicolon, 1); continue;
            case ':': peek(1) == ':' ? push(Tok::DoubleColon, 2) : push(Tok::Colon, 1); continue;
            case ',': push(Tok::Comma, 1); continue;
            case '[': {
                const int level = longBracketLevel();
                if (level < 0) {
                    push(Tok::LBracket, 1);
                    continue;
                }
                Token t;
                t.type = Tok::String;
                t.line = line_;
                t.text = luaString(longString(level));
                out.push_back(std::move(t));
                continue;
            }
            case '"':
            case '\'': {
                Token t;
                t.type = Tok::String;
                t.line = line_;
                t.text = luaString(quotedString(c));
                out.push_back(std::move(t));
                continue;
            }
            case '.':
                if (peek(1) == '.') {
                    peek(2) == '.' ? push(Tok::Dots, 3) : push(Tok::Concat, 2);
                    continue;
                }
                if (!isDigit(peek(1))) {
                    push(Tok::Dot, 1);
                    continue;
                }
                break;
            default: break;
        }
        if (isDigit(c) || c == '.') {
            Token t;
            t.type = Tok::Number;
            t.line = line_;
            t.number = numberLiteral();
            out.push_back(std::move(t));
            continue;
        }
        if (isNameStart(c)) {
            const std::size_t start = pos_;
            while (isNameStart(peek()) || isDigit(peek()))
                ++pos_;
            const std::string_view word = src_.substr(start, pos_ - start);
            Token t;
            t.type = Tok::Name;
            t.line = line_;
            for (const Keyword& k : kKeywords) {
                if (word == k.text) {
                    t.type = k.type;
                    break;
                }
            }
            if (t.type == Tok::Name)
                t.text = fromUtf8(word);
            out.push_back(std::move(t));
            continue;
        }
        if (static_cast<unsigned char>(c) < 0x20 || static_cast<unsigned char>(c) >= 0x7F)
            fail("unexpected symbol near '<\\" + std::to_string(static_cast<unsigned char>(c)) + ">'");
        fail(std::string("unexpected symbol near '") + c + "'");
    }
}

}  // namespace lua
}  // namespace internal
}  // namespace script
