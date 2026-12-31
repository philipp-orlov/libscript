// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Tokenizer.

#include <array>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <unordered_map>

#include "base/ascii.hpp"
#include "base/number.hpp"
#include "base/utf16.hpp"
#include "script/internal/ecmascript/lexer.hpp"
#include "script/internal/ecmascript/numconv.hpp"
#include "script/internal/ecmascript/unicode.hpp"
#include "script/internal/stack_guard.hpp"

namespace script {
namespace internal {
namespace ecmascript {

namespace {

bool isIdStart(unsigned char c) noexcept
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == '$' || c >= 0x80;
}
bool isIdPart(unsigned char c) noexcept
{
    return isIdStart(c) || (c >= '0' && c <= '9');
}

/// Whether a code point past ASCII may be in a name: ID_Start for the first character, ID_Continue, ZWNJ or ZWJ after it.
bool isIdCodePoint(std::uint32_t cp, bool first)
{
    if (first)
        return unicode::isIdStart(char32_t(cp));
    return unicode::isIdContinue(char32_t(cp)) || cp == 0x200C || cp == 0x200D;
}

/// The length in bytes of the UTF-8 sequence at `i` when its code point may be in a name, and 0 when it may not (a
/// space, a symbol, or bytes that are not UTF-8).
std::size_t idSequenceAt(std::string_view src, std::size_t i, bool first)
{
    const auto a = static_cast<unsigned char>(src[i]);
    const std::size_t n = a >= 0xF0 ? 4 : a >= 0xE0 ? 3 : a >= 0xC0 ? 2 : 0;
    if (!n || i + n > src.size())
        return 0;
    std::uint32_t cp = a & (0xFFu >> (n + 1));
    for (std::size_t k = 1; k < n; ++k) {
        const auto b = static_cast<unsigned char>(src[i + k]);
        if ((b & 0xC0) != 0x80)
            return 0;
        cp = (cp << 6) | (b & 0x3Fu);
    }
    return isIdCodePoint(cp, first) ? n : 0;
}

/// The end of the run of name characters that starts at `i`. `first` says whether the run begins the name.
std::size_t idRunEnd(std::string_view src, std::size_t i, bool first, bool& ascii)
{
    while (i < src.size()) {
        const auto c = static_cast<unsigned char>(src[i]);
        if (c < 0x80) {
            if (!isIdPart(c))
                break;
            ++i;
        } else {
            const std::size_t n = idSequenceAt(src, i, first);
            if (!n)
                break;
            ascii = false;
            i += n;
        }
        first = false;
    }
    return i;
}

/// Whether a `/` at `at` in a substitution starting at `start` begins a literal: it does after an operator or an opening
/// bracket, not after something that ends an operand.
bool regexCanStartAfter(std::string_view src, std::size_t start, std::size_t at) noexcept
{
    std::size_t i = at;
    while (i > start && (src[i - 1] == ' ' || src[i - 1] == '\t' || src[i - 1] == '\n' || src[i - 1] == '\r'))
        --i;
    if (i == start)
        return true;
    const char c = src[i - 1];
    if (c == ')' || c == ']' || c == '}' || isIdPart(static_cast<unsigned char>(c)) || c == '"' || c == '\'' || c == '`')
        return false;
    return true;
}
bool isDigit(char c) noexcept
{
    return c >= '0' && c <= '9';
}
bool isHex(char c) noexcept
{
    return isDigit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}
const std::unordered_map<std::string, Tok>& keywordTable()
{
    static const std::unordered_map<std::string, Tok> table = {
        {"break", Tok::Break},
        {"case", Tok::Case},
        {"catch", Tok::Catch},
        {"class", Tok::Class},
        {"const", Tok::Const},
        {"continue", Tok::Continue},
        {"debugger", Tok::Debugger},
        {"default", Tok::Default},
        {"delete", Tok::Delete},
        {"do", Tok::Do},
        {"else", Tok::Else},
        {"extends", Tok::Extends},
        {"finally", Tok::Finally},
        {"for", Tok::For},
        {"function", Tok::Function},
        {"if", Tok::If},
        {"in", Tok::In},
        {"instanceof", Tok::InstanceOf},
        {"let", Tok::Let},
        {"new", Tok::New},
        {"return", Tok::Return},
        {"static", Tok::Static},
        {"super", Tok::Super},
        {"switch", Tok::Switch},
        {"this", Tok::This},
        {"throw", Tok::Throw},
        {"try", Tok::Try},
        {"typeof", Tok::TypeOf},
        {"var", Tok::Var},
        {"void", Tok::Void},
        {"while", Tok::While},
        {"with", Tok::With},
        {"yield", Tok::Yield},
        {"async", Tok::Async},
        {"await", Tok::Await},
        {"of", Tok::Of},
        {"get", Tok::Get},
        {"set", Tok::Set},
        {"true", Tok::True},
        {"false", Tok::False},
        {"null", Tok::Null},

        {"interface", Tok::Interface},
        {"type", Tok::Type},
        {"enum", Tok::Enum},
        {"implements", Tok::Implements},
        {"declare", Tok::Declare},
        {"namespace", Tok::Namespace},
        {"abstract", Tok::Abstract},
        {"readonly", Tok::Readonly},
        {"keyof", Tok::KeyOf},
        {"as", Tok::As},
        {"satisfies", Tok::Satisfies},
        {"is", Tok::Is},
        {"public", Tok::Public},
        {"private", Tok::Private},
        {"protected", Tok::Protected},
        {"override", Tok::Override},
        {"export", Tok::Export},
    };
    return table;
}

}  // namespace

const char* tokenName(Tok t) noexcept
{
    switch (t) {
        case Tok::Eof: return "end of input";
        case Tok::Identifier: return "identifier";
        case Tok::PrivateName: return "private name";
        case Tok::Number: return "number";
        case Tok::StringLit: return "string";
        case Tok::Template: return "template literal";
        case Tok::Regex: return "regular expression";
        case Tok::LBrace: return "'{'";
        case Tok::RBrace: return "'}'";
        case Tok::LParen: return "'('";
        case Tok::RParen: return "')'";
        case Tok::LBracket: return "'['";
        case Tok::RBracket: return "']'";
        case Tok::Semicolon: return "';'";
        case Tok::Comma: return "','";
        case Tok::Dot: return "'.'";
        case Tok::Ellipsis: return "'...'";
        case Tok::Colon: return "':'";
        case Tok::Arrow: return "'=>'";
        case Tok::Assign: return "'='";
        case Tok::At: return "'@'";
        default: return "token";
    }
}

Tok keywordOf(StringView word) noexcept
{
    // Every keyword is two to ten lower-case letters: most names are turned away by their first letter or length,
    // and the rest are looked for among the few keywords of that length.
    constexpr std::size_t kLongest = 10;
    const std::size_t n = word.size();
    if (n < 2 || n > kLongest)
        return Tok::Identifier;
    char narrow[kLongest];
    for (std::size_t i = 0; i < n; ++i) {
        const Char c = word[i];
        if (c < u'a' || c > u'z')
            return Tok::Identifier;
        narrow[i] = char(c);
    }
    static const auto byLength = [] {
        std::array<std::vector<std::pair<std::string_view, Tok>>, kLongest + 1> buckets;
        for (const auto& [text, tok] : keywordTable())
            buckets[text.size()].emplace_back(text, tok);
        return buckets;
    }();
    for (const auto& [text, tok] : byLength[n]) {
        if (text[0] == narrow[0] && std::memcmp(text.data(), narrow, n) == 0)
            return tok;
    }
    return Tok::Identifier;
}

void Lexer::fail(const std::string& message) const
{
    fail(*name_, line_, message);
}

void Lexer::fail(const std::string& sourceName, std::uint32_t line, const std::string& message)
{
    throw Error(ErrorCode::SyntaxError, sourceName + ":" + std::to_string(line) + ": " + message);
}

/// The characters beyond ASCII that separate tokens, in UTF-8, stepping over one if it is next.
bool Lexer::unicodeSpace(bool& sawNewline)
{
    const auto a = static_cast<unsigned char>(peek());
    const auto b = static_cast<unsigned char>(peek(1));
    const auto c = static_cast<unsigned char>(peek(2));
    if (a == 0xC2 && b == 0xA0) {  // no-break space
        pos_ += 2;
        return true;
    }
    if (a == 0xE2 && b == 0x80 && (c == 0xA8 || c == 0xA9)) {  // line and paragraph separators
        ++line_;
        sawNewline = true;
        pos_ += 3;
        return true;
    }
    const bool space = (a == 0xEF && b == 0xBB && c == 0xBF) || (a == 0xE1 && b == 0x9A && c == 0x80) ||
                       (a == 0xE2 && b == 0x80 && ((c >= 0x80 && c <= 0x8A) || c == 0xAF)) ||
                       (a == 0xE2 && b == 0x81 && c == 0x9F) || (a == 0xE3 && b == 0x80 && c == 0x80);
    if (space)
        pos_ += 3;
    return space;
}

bool Lexer::skipSpace(bool sawNewline)
{
    // A hashbang line (`#!/usr/bin/env node`) at the very start is a comment.
    if (pos_ == 0 && peek() == '#' && peek(1) == '!')
        while (pos_ < src_.size() && src_[pos_] != '\n' && src_[pos_] != '\r' &&
               !(src_[pos_] == '\xe2' && pos_ + 2 < src_.size() && src_[pos_ + 1] == '\x80' &&
                 (src_[pos_ + 2] == '\xa8' || src_[pos_ + 2] == '\xa9')))
            ++pos_;
    for (;;) {
        const char c = peek();
        if (c == '\n' || c == '\r') {
            // A CR is a line terminator too, and CRLF is one.
            if (c == '\n' || peek(1) != '\n')
                ++line_;
            sawNewline = true;
            ++pos_;
        } else if (c == ' ' || c == '\t' || c == '\f' || c == '\v') {
            ++pos_;
        } else if ((c == '/' && peek(1) == '/') ||
                   // Annex B: `<!--` starts a line comment anywhere, `-->` only when nothing but space and comments
                   // came before it on its line.
                   (c == '<' && peek(1) == '!' && peek(2) == '-' && peek(3) == '-') ||
                   (c == '-' && peek(1) == '-' && peek(2) == '>' && (sawNewline || !anyToken_))) {
            htmlComment_ = htmlComment_ || c != '/';
            // To the end of the line, whichever terminator ends it: LF, CR, U+2028 or U+2029.
            while (pos_ < src_.size() && src_[pos_] != '\n' && src_[pos_] != '\r' &&
                   !(src_[pos_] == '\xe2' && pos_ + 2 < src_.size() && src_[pos_ + 1] == '\x80' &&
                     (src_[pos_ + 2] == '\xa8' || src_[pos_ + 2] == '\xa9')))
                ++pos_;
        } else if (c == '/' && peek(1) == '*') {
            pos_ += 2;
            const std::size_t text = pos_;
            for (;;) {
                // Most of a comment is plain text: one look at a table for each byte of it.
                static const auto kPlain = [] {
                    std::array<bool, 256> plain;
                    plain.fill(true);
                    plain[std::size_t('*')] = plain[std::size_t('\n')] = plain[std::size_t('\r')] = plain[0xE2] = false;
                    return plain;
                }();
                while (pos_ < src_.size() && kPlain[static_cast<unsigned char>(src_[pos_])])
                    ++pos_;
                if (pos_ >= src_.size())
                    fail("unterminated comment");
                if (src_[pos_] == '\n' || src_[pos_] == '\r') {
                    if (src_[pos_] == '\n' || peek(1) != '\n')
                        ++line_;
                    sawNewline = true;
                } else if (src_[pos_] == '\xe2' && pos_ + 2 < src_.size() && src_[pos_ + 1] == '\x80' &&
                           (src_[pos_ + 2] == '\xa8' || src_[pos_ + 2] == '\xa9')) {
                    ++line_;
                    sawNewline = true;
                } else if (src_[pos_] == '*' && peek(1) == '/') {
                    // `/* @__PURE__ */` and `/* #__PURE__ */`, before a call.
                    // (No longer than that with its spaces: a long comment is not searched.)
                    if (pos_ - text <= 16 && src_.substr(text, pos_ - text).find("__PURE__") != std::string_view::npos)
                        pureNext_ = true;
                    pos_ += 2;
                    break;
                }
                ++pos_;
            }
        } else if (static_cast<unsigned char>(c) >= 0xC2 && unicodeSpace(sawNewline)) {
            // Taken as it went by.
        } else {
            return sawNewline;
        }
    }
}

void Lexer::readEscape(String& out)
{
    const char c = peek();
    ++pos_;
    switch (c) {
        case 'n': out.push_back(u'\n'); return;
        case 't': out.push_back(u'\t'); return;
        case 'r': out.push_back(u'\r'); return;
        case 'b': out.push_back(u'\b'); return;
        case 'f': out.push_back(u'\f'); return;
        case 'v': out.push_back(u'\v'); return;
        case '0':
        case '1':
        case '2':
        case '3':
        case '4':
        case '5':
        case '6':
        case '7': {
            if (c == '0' && !isDigit(peek())) {
                out.push_back(u'\0');
                return;
            }
            // Annex B's legacy octal escape: up to three digits, and no more than 0377. An error in strict code, which
            // the compiler knows and this does not.
            unsigned value = unsigned(c - '0');
            const int most = c <= '3' ? 2 : 1;
            for (int i = 0; i < most && peek() >= '0' && peek() <= '7'; ++i) {
                value = value * 8 + unsigned(peek() - '0');
                ++pos_;
            }
            out.push_back(Char(value));
            sawLegacyEscape_ = true;
            return;
        }
        case '8':
        case '9':
            // `\8` and `\9` are the digits themselves, in sloppy code.
            out.push_back(Char(c));
            sawLegacyEscape_ = true;
            return;
        case '\n': ++line_; return;  // line continuation
        case '\r':
            // CR and CRLF end a line as LF does.
            if (pos_ < src_.size() && src_[pos_] == '\n')
                ++pos_;
            ++line_;
            return;
        case 'x': {
            if (!isHex(peek()) || !isHex(peek(1)))
                fail("malformed \\x escape");
            out.push_back(Char(base::hexValue(peek()) * 16 + base::hexValue(peek(1))));
            pos_ += 2;
            return;
        }
        case 'u': {
            if (peek() == '{') {
                ++pos_;
                char32_t cp = 0;
                if (!isHex(peek()))
                    fail("malformed \\u{} escape");
                while (isHex(peek())) {
                    cp = cp * 16 + char32_t(base::hexValue(peek()));
                    ++pos_;
                    if (cp > 0x10ffff)
                        fail("code point out of range");
                }
                if (peek() != '}')
                    fail("unterminated \\u{} escape");
                ++pos_;
                base::appendCodePointUtf16(out, cp);
                return;
            }
            for (int i = 0; i < 4; ++i) {
                if (!isHex(peek(std::size_t(i))))
                    fail("malformed \\u escape");
            }
            Char v = 0;
            for (int i = 0; i < 4; ++i)
                v = Char(v * 16 + base::hexValue(peek(std::size_t(i))));
            pos_ += 4;
            out.push_back(v);
            return;
        }
        default: {
            // The whole character, which can be more than one byte.
            const std::size_t start = pos_ - 1;
            while (pos_ < src_.size() && (static_cast<unsigned char>(src_[pos_]) & 0xc0) == 0x80)
                ++pos_;
            const std::string_view text = src_.substr(start, pos_ - start);
            // U+2028 and U+2029 after the backslash continue the line, as LF and CR do.
            if (text == "\xe2\x80\xa8" || text == "\xe2\x80\xa9") {
                ++line_;
                return;
            }
            out += fromUtf8(text);
            return;
        }
    }
}

void Lexer::readString(Token& t, char quote)
{
    t.type = Tok::StringLit;
    ++pos_;
    // Most literals are ASCII as it stands.
    static const auto kPlain = [] {
        std::array<bool, 256> plain{};
        for (std::size_t c = 0; c < 0x80; ++c)
            plain[c] = c != '"' && c != '\'' && c != '\\' && c != '\n' && c != '\r';
        return plain;
    }();
    constexpr std::size_t kBlock = 32;
    const std::size_t first = pos_;
    for (;;) {
        while (pos_ < src_.size() && (kPlain[static_cast<unsigned char>(src_[pos_])] || (src_[pos_] != quote && (src_[pos_] == '"' || src_[pos_] == '\''))))
            if ((++pos_ - first) % kBlock == 0)
                break;
        if (pos_ == first || (pos_ - first) % kBlock != 0)
            break;
        // A long one: whole blocks of plain characters.
        const std::size_t from = pos_;
        while (src_.size() - pos_ >= kBlock) {
            unsigned char other = 0;
            for (std::size_t k = 0; k < kBlock; ++k) {
                const auto c = static_cast<unsigned char>(src_[pos_ + k]);
                other |= static_cast<unsigned char>((c == static_cast<unsigned char>(quote)) | (c == '\\') | (c == '\n') | (c == '\r') | (c >> 7));
            }
            if (other)
                break;
            pos_ += kBlock;
        }
        if (pos_ == from && (pos_ >= src_.size() || !(kPlain[static_cast<unsigned char>(src_[pos_])] || (src_[pos_] != quote && (src_[pos_] == '"' || src_[pos_] == '\'')))))
            break;
    }
    if (skim_ && pos_ < src_.size() && src_[pos_] == quote) {
        ++pos_;
        return;
    }
    constexpr std::size_t kLong = 1u << 14;
    if (pos_ - first >= kLong && pos_ < src_.size() && src_[pos_] == quote) {
        t.text = tree_->literal(src_.substr(first, pos_ - first));
        ++pos_;
        return;
    }
    String text(src_.data() + first, src_.data() + pos_);
    for (;;) {
        if (pos_ >= src_.size())
            fail("unterminated string");
        const char c = src_[pos_];
        if (c == quote) {
            ++pos_;
            break;
        }
        if (c == '\n' || c == '\r')
            fail("unterminated string");
        if (c == '\\') {
            ++pos_;
            t.escaped = true;
            readEscape(text);
            if (sawLegacyEscape_) {
                t.legacyOctal = true;
                sawLegacyEscape_ = false;
            }
            continue;
        }
        std::size_t start = pos_;
        while (pos_ < src_.size() && src_[pos_] != quote && src_[pos_] != '\\' &&
               src_[pos_] != '\n' && src_[pos_] != '\r')
            ++pos_;
        text += fromUtf8(src_.substr(start, pos_ - start));
    }
    t.text = tree_->literal(std::move(text));
}

void Lexer::skipSubstitution()
{
    NestingScope nest(substitutions_);
    if (nest.tooDeep())
        throwTooDeep("expression");
    const std::size_t start = pos_;
    // Scan to the matching brace, stepping over nested braces, strings, comments,
    // regular expressions and nested template literals (to any depth).
    int depth = 1;
    while (pos_ < src_.size() && depth > 0) {
        const char e = src_[pos_];
        if (e == '{') {
            ++depth;
        } else if (e == '}') {
            if (--depth == 0)
                break;
        } else if (e == '\'' || e == '"') {
            const char q = e;
            ++pos_;
            while (pos_ < src_.size() && src_[pos_] != q) {
                if (src_[pos_] == '\\')
                    ++pos_;
                ++pos_;
            }
        } else if (e == '`') {
            ++pos_;
            skipTemplateText();
        } else if (e == '/' && pos_ + 1 < src_.size() && src_[pos_ + 1] == '/') {
            while (pos_ + 1 < src_.size() && src_[pos_ + 1] != '\n')
                ++pos_;
        } else if (e == '/' && pos_ + 1 < src_.size() && src_[pos_ + 1] == '*') {
            pos_ += 2;
            while (pos_ + 1 < src_.size() && !(src_[pos_] == '*' && src_[pos_ + 1] == '/')) {
                if (src_[pos_] == '\n')
                    ++line_;
                ++pos_;
            }
            ++pos_;
        } else if (e == '/' && regexCanStartAfter(src_, start, pos_)) {
            // A regular expression literal, whose brackets and quotes mean nothing out here.
            bool inClass = false;
            ++pos_;
            while (pos_ < src_.size() && src_[pos_] != '\n') {
                const char r = src_[pos_];
                if (r == '\\')
                    ++pos_;
                else if (r == '[')
                    inClass = true;
                else if (r == ']')
                    inClass = false;
                else if (r == '/' && !inClass)
                    break;
                ++pos_;
            }
        } else if (e == '\n') {
            ++line_;
        }
        ++pos_;
    }
}

void Lexer::skipTemplateText()
{
    while (pos_ < src_.size() && src_[pos_] != '`') {
        if (src_[pos_] == '\\') {
            ++pos_;
        } else if (src_[pos_] == '$' && pos_ + 1 < src_.size() && src_[pos_ + 1] == '{') {
            pos_ += 2;
            skipSubstitution();
        } else if (src_[pos_] == '\n') {
            ++line_;
        }
        ++pos_;
    }
}

void Lexer::readTemplate(Token& t)
{
    t.type = Tok::Template;
    TemplateText& parts = *::new (tree_->take(sizeof(TemplateText))) TemplateText();
    t.parts = &parts;
    ++pos_;  // opening backtick
    String chunk;
    std::size_t rawStart = pos_;
    const auto keepRaw = [&](std::size_t end) {
        if (skim_)
            return;
        const std::string_view raw = src_.substr(rawStart, end - rawStart);
        if (raw.find('\r') == std::string_view::npos)
            return parts.raws.push_back(treeText(StringView(fromUtf8(raw))));
        // Line endings come out as one, whatever they were in the file.
        std::string plain;
        for (std::size_t i = 0; i < raw.size(); ++i) {
            if (raw[i] == '\r') {
                plain.push_back('\n');
                if (i + 1 < raw.size() && raw[i + 1] == '\n')
                    ++i;
            } else {
                plain.push_back(raw[i]);
            }
        }
        parts.raws.push_back(treeText(StringView(fromUtf8(plain))));
    };
    bool bad = false;  // the chunk being read has an escape that is none
    const auto closeChunk = [&] {
        if (bad) {
            while (parts.badParts.size() + 1 < parts.parts.size())
                parts.badParts.push_back(0);
            parts.badParts.push_back(1);
        }
        bad = false;
    };
    for (;;) {
        if (pos_ >= src_.size())
            fail("unterminated template literal");
        const char c = src_[pos_];
        if (c == '`') {
            keepRaw(pos_);
            ++pos_;
            parts.parts.push_back(treeText(StringView(chunk)));
            closeChunk();
            break;
        }
        if (c == '\\') {
            ++pos_;
            try {
                readEscape(chunk);
                if (sawLegacyEscape_) {
                    sawLegacyEscape_ = false;
                    fail("an octal escape is not allowed in a template");
                }
            } catch (const Error& e) {
                // Not an error yet: a tag may take the chunk as written.
                bad = true;
                if (parts.badEscape.empty())
                    parts.badEscape = treeText(std::string_view(e.what()));
            }
            continue;
        }
        if (c == '$' && peek(1) == '{') {
            parts.parts.push_back(treeText(StringView(chunk)));
            closeChunk();
            keepRaw(pos_);
            chunk.clear();
            pos_ += 2;
            const std::size_t start = pos_;
            skipSubstitution();
            if (pos_ >= src_.size())
                fail("unterminated template substitution");
            parts.exprs.push_back(src_.substr(start, pos_ - start));
            ++pos_;  // closing brace
            rawStart = pos_;
            continue;
        }
        if (c == '\n')
            ++line_;
        const std::size_t start = pos_;
        while (pos_ < src_.size() && src_[pos_] != '`' && src_[pos_] != '\\' &&
               !(src_[pos_] == '$' && peek(1) == '{')) {
            if (src_[pos_] == '\n' && pos_ != start)
                ++line_;
            ++pos_;
        }
        // The cooked text too has one line ending for CR LF and for CR alone, as the raw text does.
        const std::string_view piece = src_.substr(start, pos_ - start);
        if (skim_)
            continue;
        if (piece.find('\r') == std::string_view::npos) {
            chunk += fromUtf8(piece);
        } else {
            std::string plain;
            for (std::size_t i = 0; i < piece.size(); ++i) {
                if (piece[i] == '\r') {
                    plain.push_back('\n');
                    if (i + 1 < piece.size() && piece[i + 1] == '\n')
                        ++i;
                } else {
                    plain.push_back(piece[i]);
                }
            }
            chunk += fromUtf8(plain);
        }
    }
}

/// Digits, with a point in them or not, as most numbers are: a whole number below 2^53 and a power of ten up to 10^22 are exact
/// doubles, so that one division rounds as it should.
bool Lexer::plainNumber(std::size_t& at, double& value) const noexcept
{
    static constexpr double kTen[] = {1e0, 1e1, 1e2, 1e3, 1e4, 1e5, 1e6, 1e7, 1e8, 1e9, 1e10, 1e11, 1e12, 1e13, 1e14, 1e15};
    const char *const end = src_.data() + src_.size(), *const from = src_.data() + at, *p = from;
    std::uint64_t digits = 0;
    for (; p != end && isDigit(*p); ++p)
        digits = digits * 10 + std::uint64_t(*p - '0');
    const std::size_t whole = std::size_t(p - from);
    std::size_t fraction = 0;
    if (whole && p != end && *p == '.')
        for (++p; p != end && isDigit(*p); ++p, ++fraction)
            digits = digits * 10 + std::uint64_t(*p - '0');
    if (!whole || whole + fraction > 15 || (whole > 1 && *from == '0'))
        return false;
    value = fraction ? double(digits) / kTen[fraction] : double(digits);
    at = std::size_t(p - src_.data());
    return true;
}

std::size_t Lexer::numberRun(bool minus, Vec<double>* out)
{
    std::uint32_t line = line_;
    auto space = [&](std::size_t at) {
        for (; at < src_.size(); ++at) {
            const char c = src_[at];
            if (c == '\n' || (c == '\r' && !(at + 1 < src_.size() && src_[at + 1] == '\n')))
                ++line;
            else if (c != ' ' && c != '\t' && c != '\r')
                break;
        }
        return at < src_.size() ? at : src_.size();
    };
    std::size_t n = 0, at = pos_;
    for (bool first = minus;; first = false) {
        bool negative = first;
        if (!first) {
            at = space(at);
            if (at >= src_.size() || src_[at] != ',')
                break;
            at = space(at + 1);
            if (at < src_.size() && src_[at] == '-') {
                negative = true;
                ++at;
            }
        }
        double value;
        if (!plainNumber(at, value))
            break;
        const std::size_t end = at;
        const std::uint32_t endLine = line;
        at = space(at);
        if (at >= src_.size() || (src_[at] != ',' && src_[at] != ']'))
            break;
        at = pos_ = end;
        line = line_ = endLine;
        ++n;
        if (out)
            out->push_back(negative ? -value : value);
    }
    return n;
}

void Lexer::readNumber(Token& t)
{
    t.type = Tok::Number;
    const std::size_t start = pos_;
    {
        // Most numbers.
        std::size_t at = start;
        double value;
        if (plainNumber(at, value)) {
            const char next = at < src_.size() ? src_[at] : '\0';
            if (!isIdPart(static_cast<unsigned char>(next)) && next != '.') {
                t.number = value;
                pos_ = at;
                return;
            }
        }
    }

    auto digits = [&](bool (*ok)(char)) {
        while (pos_ < src_.size() && (ok(src_[pos_]) || src_[pos_] == '_'))
            ++pos_;
    };

    if (peek() == '0' && (peek(1) == 'x' || peek(1) == 'X' || peek(1) == 'o' || peek(1) == 'O' ||
                          peek(1) == 'b' || peek(1) == 'B')) {
        const char kind = peek(1);
        pos_ += 2;
        const std::size_t digitStart = pos_;
        digits(+[](char c) { return isHex(c); });
        const int radix = (kind == 'x' || kind == 'X') ? 16 : (kind == 'o' || kind == 'O') ? 8 : 2;
        double acc = 0;
        bool any = false;
        for (std::size_t i = digitStart; i < pos_; ++i) {
            if (src_[i] == '_')
                continue;
            const int v = base::hexValue(src_[i]);
            if (v >= radix)
                fail("invalid digit in numeric literal");
            acc = acc * radix + v;
            any = true;
        }
        if (!any)
            fail("missing digits in numeric literal");
        t.number = acc;
    } else if (peek() == '0' && isDigit(peek(1))) {
        // `017` is octal and `019` decimal, as old programs wrote them; neither has a fraction or a separator.
        ++pos_;
        bool octal = true;
        double acc = 0;
        while (pos_ < src_.size() && isDigit(src_[pos_])) {
            octal = octal && src_[pos_] < '8';
            ++pos_;
        }
        for (std::size_t i = start + 1; i < pos_; ++i)
            acc = acc * (octal ? 8 : 10) + (src_[i] - '0');
        if (!octal && peek() == '.') {
            ++pos_;
            digits(+[](char c) { return isDigit(c); });
            acc = base::parseDouble(std::string(src_.substr(start, pos_ - start))).value;
        }
        t.number = acc;
        t.legacyOctal = true;
        if (peek() == '_' || peek() == 'n' || (octal && peek() == '.'))
            fail("a legacy octal literal has no separator, fraction or BigInt suffix");
    } else {
        digits(+[](char c) { return isDigit(c); });
        if (peek() == '.') {
            ++pos_;
            digits(+[](char c) { return isDigit(c); });
        }
        if (peek() == 'e' || peek() == 'E') {
            ++pos_;
            if (peek() == '+' || peek() == '-')
                ++pos_;
            if (!isDigit(peek()))
                fail("missing exponent digits");
            digits(+[](char c) { return isDigit(c); });
        }
        std::string text;
        for (std::size_t i = start; i < pos_; ++i) {
            if (src_[i] != '_')
                text.push_back(src_[i]);
        }
        t.number = base::parseDouble(text).value;
    }

    // A separator stands between two digits, and never right after a prefix or a leading zero.
    for (std::size_t i = start; i < pos_; ++i) {
        if (src_[i] != '_')
            continue;
        const bool hex = src_[start] == '0' && start + 1 < pos_ && (src_[start + 1] == 'x' || src_[start + 1] == 'X');
        const auto digit = [&](std::size_t at) { return at >= start && at < pos_ && (hex ? isHex(src_[at]) : isDigit(src_[at])); };
        const bool afterPrefix = i == start + 2 && src_[start] == '0' && !isDigit(src_[start + 1]);
        const bool afterLeadingZero = i == start + 1 && src_[start] == '0';
        if (i == start || !digit(i - 1) || !digit(i + 1) || afterPrefix || afterLeadingZero)
            fail("a numeric separator must stand between two digits");
    }
    if (peek() == 'n') {
        std::string text;
        for (std::size_t i = start; i < pos_; ++i) {
            if (src_[i] == '.' || src_[i] == 'e' || src_[i] == 'E')
                if (!(src_[start] == '0' && (src_[start + 1] == 'x' || src_[start + 1] == 'X')))
                    fail("a BigInt literal is a whole number");
            if (src_[i] != '_')
                text.push_back(src_[i]);
        }
        if (text.size() > 1 && text[0] == '0' && isDigit(text[1]))
            fail("a BigInt literal has no leading zero");
        ++pos_;
        t.type = Tok::BigIntLit;
        t.text = tree_->literal(fromUtf8(text));
    }
    // A byte past ASCII begins a name only when its code point may: a no-break space or a line separator does not.
    if (static_cast<unsigned char>(peek()) >= 0x80 ? idSequenceAt(src_, pos_, true) != 0 : isIdStart(static_cast<unsigned char>(peek())))
        fail("identifier immediately after a number");
}

void Lexer::readIdentifier(Token& t)
{
    const std::size_t start = pos_;
    bool ascii = true;
    pos_ = idRunEnd(src_, pos_, true, ascii);
    if (ascii && peek() != '\\') {
        // Nearly every name is ASCII, each byte a character as it is.
        t.text = tree_->names().ascii(src_.data() + start, pos_ - start, src_.data() + src_.size());
        t.type = t.text.name()->keyword;
        return;
    }
    String text = fromUtf8(src_.substr(start, pos_ - start));
    // `\u0061` and `\u{61}` are the letter they name, in any part of a name.
    bool escaped = false;
    while (peek() == '\\') {
        if (peek(1) != 'u')
            fail("unexpected character '\\'");
        pos_ += 2;
        std::uint32_t code = 0;
        if (peek() == '{') {
            ++pos_;
            int digits = 0;
            while (peek() != '}') {
                const int d = std::isxdigit(static_cast<unsigned char>(peek())) ? base::hexValue(peek()) : -1;
                if (d < 0 || (code = code * 16 + std::uint32_t(d)) > 0x10FFFF)
                    fail("invalid Unicode escape in a name");
                ++pos_;
                ++digits;
            }
            ++pos_;
            if (!digits)
                fail("invalid Unicode escape in a name");
        } else {
            for (int i = 0; i < 4; ++i, ++pos_) {
                const int d = std::isxdigit(static_cast<unsigned char>(peek())) ? base::hexValue(peek()) : -1;
                if (d < 0)
                    fail("invalid Unicode escape in a name");
                code = code * 16 + std::uint32_t(d);
            }
        }
        const bool fits = code >= 0x80 ? isIdCodePoint(code, text.empty())
                          : text.empty() ? isIdStart(static_cast<unsigned char>(code)) : isIdPart(static_cast<unsigned char>(code));
        if (!fits)
            fail("that escape does not name a letter of a name");
        base::appendCodePointUtf16(text, code);
        escaped = true;
        const std::size_t more = pos_;
        pos_ = idRunEnd(src_, pos_, false, ascii);
        text += fromUtf8(src_.substr(more, pos_ - more));
    }
    t.text = tree_->names().name(text);
    t.type = t.text.name()->keyword;
    t.escaped = escaped;
    // A word spelled with an escape is a name, and not the keyword: a property may be called that, a variable may not.
    if (escaped && t.type != Tok::Identifier) {
        t.escapedKeyword = true;
        t.type = Tok::Identifier;
    }
}

void Lexer::rescanAsRegex(Token& slash)
{
    pos_ -= slash.type == Tok::SlashAssign ? 2 : 1;
    const bool newlineBefore = slash.newlineBefore;
    next(slash, true);
    slash.newlineBefore = newlineBefore;
}

std::uint32_t Lexer::columnAt(std::size_t at)
{
    if (line_ != colLine_) {
        // The line breaks: CR, LF and U+2028/U+2029 (E2 80 A8/A9), the same ones that count lines.
        std::size_t s = at;
        while (s > 0) {
            const char c = src_[s - 1];
            if (c == '\n' || c == '\r')
                break;
            if ((c == '\xa8' || c == '\xa9') && s >= 3 && src_[s - 2] == '\x80' && src_[s - 3] == '\xe2')
                break;
            --s;
        }
        lineStart_ = s;
        colLine_ = line_;
    }
    return std::uint32_t(at - lineStart_ + 1);
}

namespace {

/// What a byte is to `Lexer::next`.
enum : std::uint8_t { kDigit = 1, kLetter = 2, kOther = 4, kMark = 8 };  // (a digit is in a name but does not start it)
struct ByteTable
{
    std::uint8_t kind[256] = {};
    Tok mark[256] = {};  ///< of a mark that starts no longer one
    ByteTable()
    {
        for (int c = 0; c < 256; ++c)
            kind[c] = c >= 0x80 || c == '\\' ? kOther : isIdStart(static_cast<unsigned char>(c)) ? kLetter : isDigit(char(c)) ? kDigit : 0;
        constexpr std::pair<char, Tok> kMarks[] = {{'{', Tok::LBrace}, {'}', Tok::RBrace}, {'(', Tok::LParen}, {')', Tok::RParen},
            {'[', Tok::LBracket}, {']', Tok::RBracket}, {';', Tok::Semicolon}, {',', Tok::Comma}, {':', Tok::Colon}, {'~', Tok::Tilde}};
        for (const auto& [c, tok] : kMarks) {
            kind[std::size_t(c)] = kMark;
            mark[std::size_t(c)] = tok;
        }
    }
};
const ByteTable kBytes;

}  // namespace

void Lexer::next(Token& out, bool regexAllowed)
{
    const auto* const src = reinterpret_cast<const unsigned char*>(src_.data());
    const std::size_t size = src_.size();
    std::size_t at = pos_;
    bool newline = false;
    for (; at < size; ++at) {
        if (src[at] == '\n') {
            colLine_ = ++line_;
            lineStart_ = at + 1;
            newline = true;
        } else if (src[at] != ' ' && src[at] != '\t') {
            break;
        }
    }
    unsigned char c = at < size ? src[at] : 0;
    pos_ = at;
    // A comment, or another blank.
    if (!(kBytes.kind[c] & (kDigit | kLetter | kMark)) && at < size) {
        newline = skipSpace(newline);
        at = pos_;
        c = at < size ? src[at] : 0;
    }
    anyToken_ = true;
    out.newlineBefore = newline;
    out.escapedKeyword = out.escaped = out.legacyOctal = false;
    out.pureBefore = pureNext_;
    pureNext_ = false;
    out.line = line_;
    out.start = std::uint32_t(at);
    out.col = columnAt(at);  // (before the token: it may span lines)
    out.text = NameRef();
    if (kBytes.kind[c] == kLetter && at < size) {
        std::size_t end = at + 1;
        while (end < size && (kBytes.kind[src[end]] & (kLetter | kDigit)))
            ++end;
        if (end == size || kBytes.kind[src[end]] != kOther) {
            Name* const name = tree_->names().ascii(src_.data() + at, end - at, src_.data() + size);
            out.text = name;
            out.type = name->keyword;
            out.end = std::uint32_t(end);
            pos_ = end;
            return;
        }
    } else if (kBytes.kind[c] == kMark) {
        out.type = kBytes.mark[c];
        out.end = std::uint32_t(at + 1);
        pos_ = at + 1;
        return;
    }
    out.type = Tok::Eof;
    readToken(out, regexAllowed);
    out.end = std::uint32_t(pos_);
}

void Lexer::readToken(Token& t, bool regexAllowed)
{
    if (pos_ >= src_.size())
        return;

    const char c = src_[pos_];
    if (static_cast<unsigned char>(c) >= 0x80 ? idSequenceAt(src_, pos_, true) != 0 : isIdStart(static_cast<unsigned char>(c)) || c == '\\')
        return readIdentifier(t);
    if (isDigit(c) || (c == '.' && isDigit(peek(1))))
        return readNumber(t);
    if (c == '"' || c == '\'')
        return readString(t, c);
    if (c == '`')
        return readTemplate(t);
    if (c == '#') {
        ++pos_;
        readIdentifier(t);
        t.type = Tok::PrivateName;
        return;
    }
    if (c == '/' && regexAllowed) {
        const std::size_t save = pos_;
        ++pos_;
        bool inClass = false;
        bool ok = false;
        while (pos_ < src_.size()) {
            const char e = src_[pos_];
            if (e == '\\') {
                // A line can no more end after a backslash than anywhere else in a literal.
                if (pos_ + 1 < src_.size() && (src_[pos_ + 1] == '\n' || src_[pos_ + 1] == '\r'))
                    break;
                // (U+2028 and U+2029 after the backslash end the line below.)
                pos_ += pos_ + 1 < src_.size() && src_[pos_ + 1] == '\xe2' ? 1 : 2;
                continue;
            }
            if (e == '\n' || e == '\r')
                break;
            // U+2028 and U+2029.
            if (e == '\xe2' && pos_ + 2 < src_.size() && src_[pos_ + 1] == '\x80' && (src_[pos_ + 2] == '\xa8' || src_[pos_ + 2] == '\xa9'))
                break;
            if (e == '[')
                inClass = true;
            else if (e == ']')
                inClass = false;
            else if (e == '/' && !inClass) {
                ++pos_;
                bool ascii = true;
                pos_ = idRunEnd(src_, pos_, false, ascii);
                ok = true;
                break;
            }
            ++pos_;
        }
        if (ok) {
            t.type = Tok::Regex;
            t.text = tree_->literal(fromUtf8(src_.substr(save, pos_ - save)));
            return;
        }
        pos_ = save;
    }

    auto take = [&](std::size_t n, Tok type) {
        pos_ += n;
        t.type = type;
    };

    switch (c) {
        case '{': return take(1, Tok::LBrace);
        case '}': return take(1, Tok::RBrace);
        case '(': return take(1, Tok::LParen);
        case ')': return take(1, Tok::RParen);
        case '[': return take(1, Tok::LBracket);
        case ']': return take(1, Tok::RBracket);
        case ';': return take(1, Tok::Semicolon);
        case ',': return take(1, Tok::Comma);
        case ':': return take(1, Tok::Colon);
        case '~': return take(1, Tok::Tilde);
        case '.':
            if (peek(1) == '.' && peek(2) == '.')
                return take(3, Tok::Ellipsis);
            return take(1, Tok::Dot);
        case '?':
            if (peek(1) == '?' && peek(2) == '=')
                return take(3, Tok::NullishAssign);
            if (peek(1) == '?')
                return take(2, Tok::QuestionQuestion);
            if (peek(1) == '.' && !isDigit(peek(2)))
                return take(2, Tok::QuestionDot);
            return take(1, Tok::Question);
        case '=':
            if (peek(1) == '=' && peek(2) == '=')
                return take(3, Tok::EqEqEq);
            if (peek(1) == '=')
                return take(2, Tok::EqEq);
            if (peek(1) == '>')
                return take(2, Tok::Arrow);
            return take(1, Tok::Assign);
        case '!':
            if (peek(1) == '=' && peek(2) == '=')
                return take(3, Tok::NotEqEq);
            if (peek(1) == '=')
                return take(2, Tok::NotEq);
            return take(1, Tok::Bang);
        case '+':
            if (peek(1) == '+')
                return take(2, Tok::PlusPlus);
            if (peek(1) == '=')
                return take(2, Tok::PlusAssign);
            return take(1, Tok::Plus);
        case '-':
            if (peek(1) == '-')
                return take(2, Tok::MinusMinus);
            if (peek(1) == '=')
                return take(2, Tok::MinusAssign);
            return take(1, Tok::Minus);
        case '*':
            if (peek(1) == '*' && peek(2) == '=')
                return take(3, Tok::StarStarAssign);
            if (peek(1) == '*')
                return take(2, Tok::StarStar);
            if (peek(1) == '=')
                return take(2, Tok::StarAssign);
            return take(1, Tok::Star);
        case '/':
            if (peek(1) == '=')
                return take(2, Tok::SlashAssign);
            return take(1, Tok::Slash);
        case '%':
            if (peek(1) == '=')
                return take(2, Tok::PercentAssign);
            return take(1, Tok::Percent);
        case '&':
            if (peek(1) == '&' && peek(2) == '=')
                return take(3, Tok::AndAssign);
            if (peek(1) == '&')
                return take(2, Tok::AndAnd);
            if (peek(1) == '=')
                return take(2, Tok::AmpAssign);
            return take(1, Tok::Amp);
        case '|':
            if (peek(1) == '|' && peek(2) == '=')
                return take(3, Tok::OrAssign);
            if (peek(1) == '|')
                return take(2, Tok::OrOr);
            if (peek(1) == '=')
                return take(2, Tok::PipeAssign);
            return take(1, Tok::Pipe);
        case '^':
            if (peek(1) == '=')
                return take(2, Tok::CaretAssign);
            return take(1, Tok::Caret);
        case '<':
            if (peek(1) == '<' && peek(2) == '=')
                return take(3, Tok::ShlAssign);
            if (peek(1) == '<')
                return take(2, Tok::Shl);
            if (peek(1) == '=')
                return take(2, Tok::Le);
            return take(1, Tok::Lt);
        case '>':
            if (peek(1) == '>' && peek(2) == '>' && peek(3) == '=')
                return take(4, Tok::UShrAssign);
            if (peek(1) == '>' && peek(2) == '>')
                return take(3, Tok::UShr);
            if (peek(1) == '>' && peek(2) == '=')
                return take(3, Tok::ShrAssign);
            if (peek(1) == '>')
                return take(2, Tok::Shr);
            if (peek(1) == '=')
                return take(2, Tok::Ge);
            return take(1, Tok::Gt);
        case '@': return take(1, Tok::At);
        default: break;
    }
    fail(std::string("unexpected character '") + c + "'");
}

}  // namespace ecmascript
}  // namespace internal
}  // namespace script
