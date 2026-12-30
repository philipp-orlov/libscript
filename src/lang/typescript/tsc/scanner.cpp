// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// TypeScript's scanner: text to tokens. See scanner.hpp.
#include "script/internal/tsc/scanner.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>

#include "base/utf16.hpp"
#include "script/internal/common.hpp"
#include "script/internal/ecmascript/numconv.hpp"
#include "script/internal/ecmascript/unicode.hpp"

namespace script {
namespace internal {
namespace tsc {

// ------------------------------------------------------------------ characters ---

char32_t decodeCharacter(std::string_view text, std::uint32_t pos, std::uint32_t& size) noexcept
{
    size = 1;
    const auto byte = [&](std::uint32_t i) { return i < text.size() ? std::uint32_t(static_cast<unsigned char>(text[i])) : 0u; };
    const std::uint32_t c = byte(pos);
    if (c < 0x80)
        return c;
    const auto more = [&](std::uint32_t i) { return (byte(pos + i) & 0xC0) == 0x80; };
    if (c >= 0xC2 && c < 0xE0 && more(1)) {
        size = 2;
        return (c & 0x1F) << 6 | (byte(pos + 1) & 0x3F);
    }
    if (c >= 0xE0 && c < 0xF0 && more(1) && more(2)) {
        const char32_t r = (c & 0x0F) << 12 | (byte(pos + 1) & 0x3F) << 6 | (byte(pos + 2) & 0x3F);
        if (r >= 0x800) {
            size = 3;
            return r;
        }
    }
    if (c >= 0xF0 && c < 0xF5 && more(1) && more(2) && more(3)) {
        const char32_t r = (c & 0x07) << 18 | (byte(pos + 1) & 0x3F) << 12 | (byte(pos + 2) & 0x3F) << 6 | (byte(pos + 3) & 0x3F);
        if (r >= 0x10000 && r <= 0x10FFFF) {
            size = 4;
            return r;
        }
    }
    return 0xFFFD;
}

void appendCharacter(std::string& out, char32_t c)
{
    const auto put = [&](std::uint32_t b) { out += char(static_cast<unsigned char>(b)); };
    if (base::isLowSurrogate(c) && out.size() >= 3) {  // the second half of a pair, when the first is just before it
        const auto b = [&](std::size_t back) { return std::uint32_t(static_cast<unsigned char>(out[out.size() - back])); };
        if (b(3) == 0xED && (b(2) & 0xF0) == 0xA0 && (b(1) & 0xC0) == 0x80) {
            const char32_t high = 0xD000 | (b(2) & 0x3F) << 6 | (b(1) & 0x3F);
            out.resize(out.size() - 3);
            c = base::joinSurrogates(high, c);
        }
    }
    if (c < 0x80) {
        put(c);
    } else if (c < 0x800) {
        put(0xC0 | c >> 6), put(0x80 | (c & 0x3F));
    } else if (c < 0x10000) {
        put(0xE0 | c >> 12), put(0x80 | (c >> 6 & 0x3F)), put(0x80 | (c & 0x3F));
    } else {
        put(0xF0 | c >> 18), put(0x80 | (c >> 12 & 0x3F)), put(0x80 | (c >> 6 & 0x3F)), put(0x80 | (c & 0x3F));
    }
}

std::string combineSurrogatePairs(std::string text)
{
    if (text.find('\xED') == std::string::npos)
        return text;
    std::string out;
    for (std::uint32_t i = 0, size = 0; i < text.size(); i += size) {
        const char32_t c = decodeCharacter(text, i, size);
        if (c >= 0xDC00 && c <= 0xDFFF)
            appendCharacter(out, c);
        else
            out.append(text, i, size);
    }
    return out;
}

bool isWhiteSpaceSingleLine(char32_t c) noexcept
{
    return c == ' ' || c == '\t' || c == '\v' || c == '\f' ||
           (c >= 0x85 && (c == 0x85 || c == 0xA0 || c == 0x1680 || (c >= 0x2000 && c <= 0x200B) || c == 0x202F || c == 0x205F ||
                          c == 0x3000 || c == 0xFEFF));
}

bool isLineBreak(char32_t c) noexcept
{
    return c == '\n' || c == '\r' || c == 0x2028 || c == 0x2029;
}

namespace {

/// What an ASCII character can be part of.
enum : std::uint8_t { kIdStart = 1, kIdPart = 2, kDigit = 4, kHex = 8 };
constexpr std::array<std::uint8_t, 256> makeClasses()
{
    std::array<std::uint8_t, 256> t{};
    for (int c = 0; c < 128; ++c) {
        const bool letter = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == '$';
        const bool digit = c >= '0' && c <= '9';
        const bool hex = digit || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
        t[std::size_t(c)] = std::uint8_t((letter ? kIdStart | kIdPart : 0) | (digit ? kDigit | kIdPart : 0) | (hex ? kHex : 0));
    }
    return t;
}
constexpr std::array<std::uint8_t, 256> kClasses = makeClasses();
bool is(int c, std::uint8_t what) noexcept { return c >= 0 && (kClasses[std::size_t(c)] & what) != 0; }
bool isDigit(int c) noexcept { return c >= '0' && c <= '9'; }
bool isOctalDigit(int c) noexcept { return c >= '0' && c <= '7'; }
bool isHexDigit(int c) noexcept { return is(c, kHex); }
int hexValue(int c) noexcept { return c <= '9' ? c - '0' : (c | 0x20) - 'a' + 10; }

constexpr const char* kKeywords[] = {
    "break", "case", "catch", "class", "const", "continue", "debugger", "default", "delete", "do", "else", "enum", "export",
    "extends", "false", "finally", "for", "function", "if", "import", "in", "instanceof", "new", "null", "return", "super",
    "switch", "this", "throw", "true", "try", "typeof", "var", "void", "while", "with", "implements", "interface", "let",
    "package", "private", "protected", "public", "static", "yield", "abstract", "accessor", "as", "asserts", "assert", "any",
    "async", "await", "boolean", "constructor", "declare", "get", "infer", "intrinsic", "is", "keyof", "module", "namespace",
    "never", "out", "readonly", "require", "number", "object", "satisfies", "set", "string", "symbol", "type", "undefined",
    "unique", "unknown", "using", "from", "global", "bigint", "override", "defer", "of",
};
constexpr std::size_t kKeywordCount = sizeof kKeywords / sizeof kKeywords[0];
static_assert(kKeywordCount == std::size_t(Kind::LastKeyword) - std::size_t(Kind::FirstKeyword) + 1, "a text for each keyword");

/// A hash table made by the compiler: a word is looked at once or twice.
struct KeywordTable
{
    static constexpr std::size_t kSize = 512;
    std::uint8_t slot[kSize]{};  // 1 + the index of the keyword; 0: none
    std::uint8_t length[kKeywordCount]{};
};
constexpr std::size_t keywordHash(const char* p, std::size_t n) noexcept
{
    return (std::size_t(static_cast<unsigned char>(p[0])) * 7 + std::size_t(static_cast<unsigned char>(p[1])) * 31 +
            std::size_t(static_cast<unsigned char>(p[n - 1])) * 5 + n * 61) % KeywordTable::kSize;
}
constexpr KeywordTable makeKeywordTable()
{
    KeywordTable t;
    for (std::size_t i = 0; i < kKeywordCount; ++i) {
        std::size_t n = 0;
        while (kKeywords[i][n])
            ++n;
        t.length[i] = std::uint8_t(n);
        std::size_t h = keywordHash(kKeywords[i], n);
        while (t.slot[h])
            h = (h + 1) % KeywordTable::kSize;
        t.slot[h] = std::uint8_t(i + 1);
    }
    return t;
}
constexpr KeywordTable kKeywordTable = makeKeywordTable();

/// parseInt of digits of a radix, as a double.
double digitsValue(std::string_view digits, int radix)
{
    ecmascript::RadixDigits d(radix);
    for (const char c : digits)
        d.digit(hexValue(static_cast<unsigned char>(c)));
    return d.value();
}

/// The digits of a bigint in decimal (parsePseudoBigInt).
std::string bigIntDigits(std::string_view digits, int radix)
{
    if (radix == 10) {
        const std::size_t first = digits.find_first_not_of('0');
        return first == std::string_view::npos ? "0" : std::string(digits.substr(first));
    }
    PoolVector<std::uint32_t> parts{0};  // nine decimal digits each, the lowest first
    for (const char c : digits) {
        std::uint64_t carry = std::uint64_t(hexValue(static_cast<unsigned char>(c)));
        for (std::uint32_t& part : parts) {
            carry += std::uint64_t(part) * std::uint64_t(radix);
            part = std::uint32_t(carry % 1000000000);
            carry /= 1000000000;
        }
        if (carry)
            parts.push_back(std::uint32_t(carry));
    }
    std::string out = std::to_string(parts.back());
    for (std::size_t i = parts.size() - 1; i-- > 0;) {
        const std::string part = std::to_string(parts[i]);
        out.append(9 - part.size(), '0').append(part);
    }
    return out;
}

}  // namespace

bool isIdentifierStart(char32_t c) noexcept
{
    return c < 0x80 ? is(int(c), kIdStart) : ecmascript::unicode::isIdStart(c);
}

bool isIdentifierPart(char32_t c) noexcept
{
    return c < 0x80 ? is(int(c), kIdPart) : c == 0x200C || c == 0x200D || ecmascript::unicode::isIdContinue(c);
}

Kind stringToKeyword(std::string_view word) noexcept
{
    if (word.size() < 2 || word.size() > 11 || word[0] < 'a' || word[0] > 'z')
        return Kind::Identifier;
    for (std::size_t h = keywordHash(word.data(), word.size()); kKeywordTable.slot[h]; h = (h + 1) % KeywordTable::kSize) {
        const std::size_t i = kKeywordTable.slot[h] - 1u;
        if (kKeywordTable.length[i] == word.size() && std::memcmp(kKeywords[i], word.data(), word.size()) == 0)
            return Kind(std::size_t(Kind::FirstKeyword) + i);
    }
    return Kind::Identifier;
}

const char* keywordText(Kind keyword) noexcept
{
    return kKeywords[std::size_t(keyword) - std::size_t(Kind::FirstKeyword)];
}

namespace {

/// Seven marks and, unless they are "=", a blank; at the start of a line.
bool isConflictMarkerAt(std::string_view text, std::uint32_t pos) noexcept
{
    if (pos + 7 >= text.size())
        return false;
    if (pos) {
        std::uint32_t before = pos - 1, size;
        while (before && (static_cast<unsigned char>(text[before]) & 0xC0) == 0x80)
            --before;
        if (!isLineBreak(decodeCharacter(text, before, size)))
            return false;
    }
    const char mark = text[pos];
    for (std::uint32_t i = 1; i < 7; ++i)
        if (text[pos + i] != mark)
            return false;
    return mark == '=' || text[pos + 7] == ' ';
}

/// Past a conflict marker: its whole line, and for "|||||||" and "=======" all up to the next marker.
std::uint32_t pastConflictMarker(std::string_view text, std::uint32_t pos) noexcept
{
    const char mark = text[pos];
    std::uint32_t size = 1;
    if (mark == '<' || mark == '>') {
        while (pos < text.size() && !isLineBreak(decodeCharacter(text, pos, size)))
            pos += size;
        return pos;
    }
    // Consume everything from the start of a "|||||||" or "=======" marker to the start of the next one.
    while (pos < text.size()) {
        const char c = text[pos];
        if ((c == '=' || c == '>') && c != mark && isConflictMarkerAt(text, pos))
            break;
        ++pos;
    }
    return pos;
}

}  // namespace

std::uint32_t skipBlanksAndComments(std::string_view text, std::uint32_t pos, bool stopAfterLineBreak, bool stopAtComments) noexcept
{
    const auto at = [&](std::uint32_t i) { return i < text.size() ? int(static_cast<unsigned char>(text[i])) : -1; };
    bool newLine = false;
    for (;;) {
        const int c = at(pos);
        std::uint32_t size = 1;
        switch (c) {
            case '\r':
                if (at(pos + 1) == '\n')
                    ++pos;
                [[fallthrough]];
            case '\n':
                ++pos;
                if (stopAfterLineBreak)
                    return pos;
                newLine = true;
                continue;
            case '\t': case '\v': case '\f': case ' ': ++pos; continue;
            case '/':
                if (stopAtComments)
                    return pos;
                if (at(pos + 1) == '/') {
                    pos += 2;
                    while (pos < text.size() && !isLineBreak(decodeCharacter(text, pos, size)))
                        pos += size;
                    continue;
                }
                if (at(pos + 1) == '*') {
                    const std::size_t end = text.find("*/", pos + 2);
                    pos = end == std::string_view::npos ? std::uint32_t(text.size()) : std::uint32_t(end) + 2;
                    continue;
                }
                return pos;
            case '<': case '|': case '=': case '>':
                if (!isConflictMarkerAt(text, pos))
                    return pos;
                pos = pastConflictMarker(text, pos);
                continue;
            case '#':
                if (pos || at(1) != '!')
                    return pos;
                while (pos < text.size() && !isLineBreak(decodeCharacter(text, pos, size)))
                    pos += size;
                continue;
            default:
                if (c >= 0x80) {
                    const char32_t wide = decodeCharacter(text, pos, size);
                    if (isLineBreak(wide) || isWhiteSpaceSingleLine(wide)) {
                        pos += size;
                        newLine = newLine || isLineBreak(wide);
                        if (stopAfterLineBreak && isLineBreak(wide))
                            return pos;
                        continue;
                    }
                }
                return pos;
        }
    }
}

// ------------------------------------------------------------------ the scanner ---

void Scanner::setRange(std::uint32_t start, std::uint32_t end) noexcept
{
    end_ = end;
    resetTokenState(start);
}

void Scanner::resetTokenState(std::uint32_t pos) noexcept
{
    const std::uint32_t directives = s_.directives;
    s_ = State();
    s_.pos = s_.fullStart = s_.start = pos;
    s_.directives = directives;
}

std::string_view Scanner::keep(const std::string& value)
{
    if (value.empty())
        return {};
    char* p = static_cast<char*>(arena_.take(value.size(), 1));
    std::memcpy(p, value.data(), value.size());
    return std::string_view(p, value.size());
}

Kind Scanner::scan()
{
    s_.fullStart = s_.pos;
    s_.tokenFlags = 0;
    bool asteriskSeen = false;
    for (;;) {
        s_.start = s_.pos;
        const int c = at(s_.pos);
        switch (c) {
            case -1: return s_.token = Kind::EndOfFileToken;
            case '\n': case '\r':
                s_.tokenFlags |= TokenFlags::PrecedingLineBreak;
                ++s_.pos;
                continue;
            case ' ': case '\t': case '\v': case '\f': ++s_.pos; continue;
            case '!':
                if (at(s_.pos + 1) == '=')
                    return at(s_.pos + 2) == '=' ? punctuation(Kind::ExclamationEqualsEqualsToken, 3)
                                                 : punctuation(Kind::ExclamationEqualsToken, 2);
                return punctuation(Kind::ExclamationToken, 1);
            case '"': case '\'': scanString(false); return s_.token = Kind::StringLiteral;
            case '`': return s_.token = scanTemplateAndSetTokenValue(false);
            case '%': return at(s_.pos + 1) == '=' ? punctuation(Kind::PercentEqualsToken, 2) : punctuation(Kind::PercentToken, 1);
            case '&':
                if (at(s_.pos + 1) == '&')
                    return at(s_.pos + 2) == '=' ? punctuation(Kind::AmpersandAmpersandEqualsToken, 3)
                                                 : punctuation(Kind::AmpersandAmpersandToken, 2);
                return at(s_.pos + 1) == '=' ? punctuation(Kind::AmpersandEqualsToken, 2) : punctuation(Kind::AmpersandToken, 1);
            case '(': return punctuation(Kind::OpenParenToken, 1);
            case ')': return punctuation(Kind::CloseParenToken, 1);
            case '*':
                if (at(s_.pos + 1) == '=')
                    return punctuation(Kind::AsteriskEqualsToken, 2);
                if (at(s_.pos + 1) == '*')
                    return at(s_.pos + 2) == '=' ? punctuation(Kind::AsteriskAsteriskEqualsToken, 3)
                                                 : punctuation(Kind::AsteriskAsteriskToken, 2);
                ++s_.pos;
                if (inJSDocType_ && !asteriskSeen && (s_.tokenFlags & TokenFlags::PrecedingLineBreak)) {
                    // An asterisk that starts a line of a JSDoc comment is not part of the type.
                    s_.tokenFlags |= TokenFlags::PrecedingJSDocLeadingAsterisks;
                    asteriskSeen = true;
                    continue;
                }
                return s_.token = Kind::AsteriskToken;
            case '+':
                if (at(s_.pos + 1) == '+')
                    return punctuation(Kind::PlusPlusToken, 2);
                return at(s_.pos + 1) == '=' ? punctuation(Kind::PlusEqualsToken, 2) : punctuation(Kind::PlusToken, 1);
            case ',': return punctuation(Kind::CommaToken, 1);
            case '-':
                if (at(s_.pos + 1) == '-')
                    return punctuation(Kind::MinusMinusToken, 2);
                return at(s_.pos + 1) == '=' ? punctuation(Kind::MinusEqualsToken, 2) : punctuation(Kind::MinusToken, 1);
            case '.':
                if (isDigit(at(s_.pos + 1)))
                    return s_.token = scanNumber();
                if (at(s_.pos + 1) == '.' && at(s_.pos + 2) == '.')
                    return punctuation(Kind::DotDotDotToken, 3);
                return punctuation(Kind::DotToken, 1);
            case '/':
                if (at(s_.pos + 1) == '/') {
                    s_.pos += 2;
                    std::uint32_t size = 1;
                    while (s_.pos < end_) {
                        const int d = at(s_.pos);
                        if (d == '\n' || d == '\r' || (d == 0xE2 && isLineBreak(decodeCharacter(text_, s_.pos, size))))
                            break;
                        ++s_.pos;
                    }
                    processCommentDirective(s_.start, s_.pos, false);
                    continue;
                }
                if (at(s_.pos + 1) == '*') {
                    scanMultiLineComment();
                    continue;
                }
                return at(s_.pos + 1) == '=' ? punctuation(Kind::SlashEqualsToken, 2) : punctuation(Kind::SlashToken, 1);
            case '0': {
                const int x = at(s_.pos + 1) | 0x20;
                if (at(s_.pos + 1) >= 0 && (x == 'x' || x == 'b' || x == 'o'))
                    return s_.token = scanRadixNumber(x == 'x' ? 16 : x == 'b' ? 2 : 8);
                return s_.token = scanNumber();
            }
            case '1': case '2': case '3': case '4': case '5': case '6': case '7': case '8': case '9':
                return s_.token = scanNumber();
            case ':': return punctuation(Kind::ColonToken, 1);
            case ';': return punctuation(Kind::SemicolonToken, 1);
            case '<':
                if (isConflictMarker(s_.pos)) {
                    scanConflictMarkerTrivia();
                    continue;
                }
                if (at(s_.pos + 1) == '<')
                    return at(s_.pos + 2) == '=' ? punctuation(Kind::LessThanLessThanEqualsToken, 3)
                                                 : punctuation(Kind::LessThanLessThanToken, 2);
                if (at(s_.pos + 1) == '=')
                    return punctuation(Kind::LessThanEqualsToken, 2);
                if (jsx_ && at(s_.pos + 1) == '/' && at(s_.pos + 2) != '*')
                    return punctuation(Kind::LessThanSlashToken, 2);
                return punctuation(Kind::LessThanToken, 1);
            case '=':
                if (isConflictMarker(s_.pos)) {
                    scanConflictMarkerTrivia();
                    continue;
                }
                if (at(s_.pos + 1) == '=')
                    return at(s_.pos + 2) == '=' ? punctuation(Kind::EqualsEqualsEqualsToken, 3)
                                                 : punctuation(Kind::EqualsEqualsToken, 2);
                return at(s_.pos + 1) == '>' ? punctuation(Kind::EqualsGreaterThanToken, 2) : punctuation(Kind::EqualsToken, 1);
            case '>':
                if (isConflictMarker(s_.pos)) {
                    scanConflictMarkerTrivia();
                    continue;
                }
                return punctuation(Kind::GreaterThanToken, 1);
            case '?':
                if (at(s_.pos + 1) == '.' && !isDigit(at(s_.pos + 2)))
                    return punctuation(Kind::QuestionDotToken, 2);
                if (at(s_.pos + 1) == '?')
                    return at(s_.pos + 2) == '=' ? punctuation(Kind::QuestionQuestionEqualsToken, 3)
                                                 : punctuation(Kind::QuestionQuestionToken, 2);
                return punctuation(Kind::QuestionToken, 1);
            case '[': return punctuation(Kind::OpenBracketToken, 1);
            case ']': return punctuation(Kind::CloseBracketToken, 1);
            case '^': return at(s_.pos + 1) == '=' ? punctuation(Kind::CaretEqualsToken, 2) : punctuation(Kind::CaretToken, 1);
            case '{': return punctuation(Kind::OpenBraceToken, 1);
            case '|':
                if (isConflictMarker(s_.pos)) {
                    scanConflictMarkerTrivia();
                    continue;
                }
                if (at(s_.pos + 1) == '|')
                    return at(s_.pos + 2) == '=' ? punctuation(Kind::BarBarEqualsToken, 3) : punctuation(Kind::BarBarToken, 2);
                return at(s_.pos + 1) == '=' ? punctuation(Kind::BarEqualsToken, 2) : punctuation(Kind::BarToken, 1);
            case '}': return punctuation(Kind::CloseBraceToken, 1);
            case '~': return punctuation(Kind::TildeToken, 1);
            case '@': return punctuation(Kind::AtToken, 1);
            case '#': {
                if (at(s_.pos + 1) == '!') {
                    if (s_.pos == 0) {
                        s_.pos = skipBlanksAndComments(text_.substr(0, end_), 0, true);
                        while (s_.pos && (text_[s_.pos - 1] == '\n' || text_[s_.pos - 1] == '\r'))
                            --s_.pos;  // (the line break itself is a token flag)
                        continue;
                    }
                    error(Diagnostics::can_only_be_used_at_the_start_of_a_file, s_.pos, 2);
                    s_.pos += 2;
                    return s_.token = Kind::Unknown;
                }
                ++s_.pos;
                if (!scanWord()) {
                    s_.value = "#";
                    error(Diagnostics::Invalid_character, s_.pos - 1, 1);
                }
                return s_.token = Kind::PrivateIdentifier;
            }
            default:
                if (scanWord())
                    return s_.token = stringToKeyword(s_.value);
                if (c >= 0x80) {
                    std::uint32_t size;
                    const char32_t wide = decodeCharacter(text_, s_.pos, size);
                    if (isWhiteSpaceSingleLine(wide)) {
                        s_.pos += size;
                        continue;
                    }
                    if (isLineBreak(wide)) {
                        s_.tokenFlags |= TokenFlags::PrecedingLineBreak;
                        s_.pos += size;
                        continue;
                    }
                    if (wide == 0xFFFD) {
                        error(Diagnostics::File_appears_to_be_binary, 0, 0);
                        s_.pos = end_;
                        return s_.token = Kind::Unknown;
                    }
                }
                return scanInvalidCharacter();
        }
    }
}

Kind Scanner::scanInvalidCharacter()
{
    std::uint32_t size = 1;
    decodeCharacter(text_, s_.pos, size);
    error(Diagnostics::Invalid_character, s_.pos, size);
    s_.pos += size;
    return s_.token = Kind::Unknown;
}

/// An identifier or a keyword at the position, into "value"; after "#" the value has it in front.
bool Scanner::scanWord()
{
    const std::uint32_t from = s_.pos;
    const bool isPrivate = s_.start < from;
    std::uint32_t p = from;
    if (is(at(p), kIdStart)) {
        do
            ++p;
        while (is(at(p), kIdPart));
        const int c = at(p);
        if (c < 0x80 && c != '\\') {
            s_.pos = p;
            s_.value = text_.substr(s_.start, p - s_.start);
            return true;
        }
    }
    std::uint32_t size;
    const int c = at(from);
    if (c == '\\') {
        if (!isIdentifierStart(peekUnicodeEscape(from, size)))
            return false;
    } else if (c < 0x80 ? !is(c, kIdStart) : !isIdentifierStart(decodeCharacter(text_, from, size))) {
        return false;
    }
    return scanIdentifierPartsSlow(from, isPrivate ? "#" : "");
}

/// The character a "\uXXXX" or "\u{X}" stands for and its length, or one that is in no identifier.
char32_t Scanner::peekUnicodeEscape(std::uint32_t pos, std::uint32_t& length) const noexcept
{
    constexpr char32_t kNone = 0xFFFFFFFF;
    length = 0;
    if (at(pos) != '\\' || at(pos + 1) != 'u')
        return kNone;
    std::uint32_t p = pos + 2;
    char32_t value = 0;
    if (at(p) == '{') {
        const std::uint32_t digits = ++p;
        for (; isHexDigit(at(p)); ++p)
            value = std::min<char32_t>(value * 16 + char32_t(hexValue(at(p))), 0x110000);
        if (p == digits || at(p) != '}' || value > 0x10FFFF)
            return kNone;
        ++p;
    } else {
        for (const std::uint32_t end = p + 4; p < end; ++p) {
            if (!isHexDigit(at(p)))
                return kNone;
            value = value * 16 + char32_t(hexValue(at(p)));
        }
    }
    length = p - pos;
    return value;
}

/// The rest of an identifier with characters beyond ASCII or escapes in it.
bool Scanner::scanIdentifierPartsSlow(std::uint32_t from, std::string_view prefix)
{
    std::string cooked(prefix);
    bool escaped = false;
    std::uint32_t p = from, size;
    for (;;) {
        const int c = at(p);
        if (is(c, kIdPart)) {
            cooked += char(c);
            ++p;
        } else if (c >= 0x80) {
            const char32_t wide = decodeCharacter(text_, p, size);
            if (!isIdentifierPart(wide))
                break;
            cooked.append(text_.substr(p, size));
            p += size;
        } else if (c == '\\') {
            const char32_t wide = peekUnicodeEscape(p, size);
            if (wide == 0xFFFFFFFF || !isIdentifierPart(wide))
                break;
            s_.tokenFlags |= at(p + 2) == '{' ? TokenFlags::ExtendedUnicodeEscape : TokenFlags::UnicodeEscape;
            appendCharacter(cooked, wide);
            escaped = true;
            p += size;
        } else {
            break;
        }
    }
    s_.pos = p;
    s_.value = escaped ? keep(cooked) : text_.substr(s_.start, p - s_.start);
    return true;
}

// ---- comments ----

void Scanner::scanMultiLineComment()
{
    const std::uint32_t start = s_.start;
    s_.pos += 2;
    const bool isJSDoc = at(s_.pos) == '*' && at(s_.pos + 1) != '/';
    bool closed = false;
    std::uint32_t lastLineStart = start;
    while (s_.pos < end_) {
        const int c = at(s_.pos);
        if (c == '*' && at(s_.pos + 1) == '/') {
            s_.pos += 2;
            closed = true;
            break;
        }
        std::uint32_t size = 1;
        if (c == '\n' || c == '\r' || (c == 0xE2 && isLineBreak(decodeCharacter(text_, s_.pos, size)))) {
            lastLineStart = s_.pos + size;
            s_.tokenFlags |= TokenFlags::PrecedingLineBreak;
        }
        s_.pos += size;
    }
    if (isJSDoc) {
        s_.tokenFlags |= TokenFlags::PrecedingJSDocComment;
        s_.jsDocStart = start;
        s_.jsDocEnd = s_.pos;
        const std::string_view comment = text_.substr(start, s_.pos - start);
        for (std::size_t p = comment.find("@deprecated"); p != std::string_view::npos; p = comment.find("@deprecated", p + 1))
            if (p + 11 < comment.size() && std::string_view(" \t\r\n*}").find(comment[p + 11]) != std::string_view::npos)
                s_.tokenFlags |= TokenFlags::PrecedingJSDocWithDeprecated;
    }
    processCommentDirective(lastLineStart, s_.pos, true);
    if (!closed)
        error(Diagnostics::Asterisk_Slash_expected);
}

/// "@ts-ignore" and "@ts-expect-error" at the start of a comment, or of its last line.
void Scanner::processCommentDirective(std::uint32_t start, std::uint32_t end, bool multiLine)
{
    std::uint32_t p = start;
    const auto skipBlanks = [&] {
        while (p < end && (text_[p] == ' ' || text_[p] == '\t'))
            ++p;
    };
    if (multiLine) {
        skipBlanks();
        while (p < end && (text_[p] == '/' || text_[p] == '*'))
            ++p;
    } else {
        p += 2;
        while (p < end && text_[p] == '/')
            ++p;
    }
    skipBlanks();
    if (p >= end || text_[p] != '@')
        return;
    const std::string_view rest = text_.substr(p + 1, end - p - 1);
    CommentDirective directive;
    if (rest.substr(0, 15) == "ts-expect-error")
        directive.expectError = true;
    else if (rest.substr(0, 9) != "ts-ignore")
        return;
    directive.pos = start;
    directive.end = end;
    commentDirectives.push_back(directive);
    s_.directives = std::uint32_t(commentDirectives.size());
}

bool Scanner::isConflictMarker(std::uint32_t pos) const noexcept
{
    return at(pos + 1) == text_[pos] && isConflictMarkerAt(text_.substr(0, end_), pos);
}

void Scanner::scanConflictMarkerTrivia()
{
    error(Diagnostics::Merge_conflict_marker_encountered, s_.pos, 7);
    s_.pos = pastConflictMarker(text_.substr(0, end_), s_.pos);
}

// ---- strings and templates ----

void Scanner::scanString(bool jsxAttributeString)
{
    const int quote = at(s_.pos);
    if (quote == '\'')
        s_.tokenFlags |= TokenFlags::SingleQuote;
    std::uint32_t start = ++s_.pos;
    std::string cooked;
    bool isCooked = false;
    const auto value = [&] {
        const std::string_view rest = text_.substr(start, s_.pos - start);
        s_.value = isCooked ? keep(cooked.append(rest)) : rest;
    };
    for (;;) {
        const int c = at(s_.pos);
        if (c == quote) {
            value();
            ++s_.pos;
            return;
        }
        if (c == -1 || ((c == '\n' || c == '\r') && !jsxAttributeString)) {
            value();
            s_.tokenFlags |= TokenFlags::Unterminated;
            error(Diagnostics::Unterminated_string_literal);
            return;
        }
        if (c == '\\' && !jsxAttributeString) {
            cooked.append(text_.substr(start, s_.pos - start));
            isCooked = true;
            scanEscapeSequence(cooked, true);
            start = s_.pos;
            continue;
        }
        ++s_.pos;
    }
}

Kind Scanner::scanTemplateAndSetTokenValue(bool shouldEmitInvalidEscapeError)
{
    const bool startedWithBacktick = at(s_.pos) == '`';
    std::uint32_t start = ++s_.pos;
    std::string cooked;
    bool isCooked = false;
    const auto value = [&] {
        const std::string_view rest = text_.substr(start, s_.pos - start);
        s_.value = isCooked ? keep(cooked.append(rest)) : rest;
    };
    for (;;) {
        const int c = at(s_.pos);
        if (c == -1) {
            value();
            s_.tokenFlags |= TokenFlags::Unterminated;
            error(Diagnostics::Unterminated_template_literal);
            return startedWithBacktick ? Kind::NoSubstitutionTemplateLiteral : Kind::TemplateTail;
        }
        if (c == '`') {
            value();
            ++s_.pos;
            return startedWithBacktick ? Kind::NoSubstitutionTemplateLiteral : Kind::TemplateTail;
        }
        if (c == '$' && at(s_.pos + 1) == '{') {
            value();
            s_.pos += 2;
            return startedWithBacktick ? Kind::TemplateHead : Kind::TemplateMiddle;
        }
        if (c == '\\') {
            cooked.append(text_.substr(start, s_.pos - start));
            isCooked = true;
            scanEscapeSequence(cooked, shouldEmitInvalidEscapeError);
            start = s_.pos;
            continue;
        }
        if (c == '\r') {  // the value of a template has "\n" for "\r\n" and "\r"
            cooked.append(text_.substr(start, s_.pos - start)) += '\n';
            isCooked = true;
            s_.pos += at(s_.pos + 1) == '\n' ? 2 : 1;
            start = s_.pos;
            continue;
        }
        ++s_.pos;
    }
}

void Scanner::scanEscapeSequence(std::string& out, bool reportErrors)
{
    const std::uint32_t start = s_.pos++;
    const auto written = [&] { return text_.substr(start, s_.pos - start); };
    if (s_.pos >= end_) {
        error(Diagnostics::Unexpected_end_of_text);
        return;
    }
    std::uint32_t size;
    const char32_t c = decodeCharacter(text_, s_.pos, size);
    s_.pos += size;
    switch (c) {
        case '0':
            // "\08" is "\0" and "8".
            if (!isDigit(at(s_.pos))) {
                out += '\0';
                return;
            }
            [[fallthrough]];
        case '1': case '2': case '3':
            if (isOctalDigit(at(s_.pos)))
                ++s_.pos;
            [[fallthrough]];
        case '4': case '5': case '6': case '7': {
            if (isOctalDigit(at(s_.pos)))
                ++s_.pos;
            s_.tokenFlags |= TokenFlags::ContainsInvalidEscape;
            if (!reportErrors) {
                out.append(written());
                return;
            }
            char32_t code = 0;
            for (std::uint32_t i = start + 1; i < s_.pos; ++i)
                code = code * 8 + char32_t(text_[i] - '0');
            char hex[8];
            std::snprintf(hex, sizeof hex, "\\x%02x", unsigned(code));
            error(Diagnostics::Octal_escape_sequences_are_not_allowed_Use_the_syntax_0, start, s_.pos - start, hex);
            appendCharacter(out, code);
            return;
        }
        case '8': case '9':
            s_.tokenFlags |= TokenFlags::ContainsInvalidEscape;
            if (!reportErrors) {
                out.append(written());
                return;
            }
            error(Diagnostics::Escape_sequence_0_is_not_allowed, start, s_.pos - start, written());
            out += char(c);
            return;
        case 'b': out += '\b'; return;
        case 't': out += '\t'; return;
        case 'n': out += '\n'; return;
        case 'v': out += '\v'; return;
        case 'f': out += '\f'; return;
        case 'r': out += '\r'; return;
        case 'u':
            if (at(s_.pos) == '{') {
                s_.pos = start;
                scanExtendedUnicodeEscape(out, reportErrors);
                return;
            }
            [[fallthrough]];
        case 'x': {
            char32_t code = 0;
            for (const std::uint32_t end = start + (c == 'u' ? 6 : 4); s_.pos < end; ++s_.pos) {
                if (!isHexDigit(at(s_.pos))) {
                    s_.tokenFlags |= TokenFlags::ContainsInvalidEscape;
                    if (reportErrors)
                        error(Diagnostics::Hexadecimal_digit_expected);
                    out.append(written());
                    return;
                }
                code = code * 16 + char32_t(hexValue(at(s_.pos)));
            }
            s_.tokenFlags |= c == 'u' ? TokenFlags::UnicodeEscape : TokenFlags::HexEscape;
            appendCharacter(out, code);
            return;
        }
        case '\r':
            if (at(s_.pos) == '\n')
                ++s_.pos;
            return;
        case '\n': case 0x2028: case 0x2029: return;
        default: out.append(text_.substr(start + 1, size)); return;
    }
}

/// "\u{X}" at the position.
void Scanner::scanExtendedUnicodeEscape(std::string& out, bool reportErrors)
{
    const std::uint32_t start = s_.pos;
    s_.pos += 3;
    const std::uint32_t digits = s_.pos;
    char32_t code = 0;
    for (; isHexDigit(at(s_.pos)); ++s_.pos)
        code = std::min<char32_t>(code * 16 + char32_t(hexValue(at(s_.pos))), 0x110000);
    bool isInvalid = false;
    const auto wrong = [&](const Message& message, std::uint32_t pos, std::uint32_t length) {
        if (reportErrors)
            error(message, pos, length);
        isInvalid = true;
    };
    if (s_.pos == digits)
        wrong(Diagnostics::Hexadecimal_digit_expected, s_.pos, 0);
    else if (code > 0x10FFFF)
        wrong(Diagnostics::An_extended_Unicode_escape_value_must_be_between_0x0_and_0x10FFFF_inclusive, digits, s_.pos - digits);
    if (s_.pos >= end_)
        wrong(Diagnostics::Unexpected_end_of_text, s_.pos, 0);
    else if (at(s_.pos) == '}')
        ++s_.pos;
    else
        wrong(Diagnostics::Unterminated_Unicode_escape_sequence, s_.pos, 0);
    if (isInvalid) {
        s_.tokenFlags |= TokenFlags::ContainsInvalidEscape;
        out.append(text_.substr(start, s_.pos - start));
        return;
    }
    s_.tokenFlags |= TokenFlags::ExtendedUnicodeEscape;
    appendCharacter(out, code);
}

// ---- numbers ----

bool Scanner::scanDigits() noexcept
{
    bool isOctal = true;
    for (; isDigit(at(s_.pos)); ++s_.pos)
        isOctal = isOctal && isOctalDigit(at(s_.pos));
    return isOctal;
}

/// Digits with separators between them; the text without the separators.
std::string Scanner::scanNumberFragment()
{
    std::uint32_t start = s_.pos;
    bool allowSeparator = false, isPreviousTokenSeparator = false;
    std::string result;
    for (;;) {
        const int c = at(s_.pos);
        if (c == '_') {
            s_.tokenFlags |= TokenFlags::ContainsSeparator;
            if (allowSeparator) {
                allowSeparator = false;
                isPreviousTokenSeparator = true;
                result.append(text_.substr(start, s_.pos - start));
            } else {
                s_.tokenFlags |= TokenFlags::ContainsInvalidSeparator;
                error(isPreviousTokenSeparator ? Diagnostics::Multiple_consecutive_numeric_separators_are_not_permitted
                                               : Diagnostics::Numeric_separators_are_not_allowed_here,
                      s_.pos, 1);
            }
            start = ++s_.pos;
        } else if (isDigit(c)) {
            allowSeparator = true;
            isPreviousTokenSeparator = false;
            ++s_.pos;
        } else {
            break;
        }
    }
    if (s_.pos && text_[s_.pos - 1] == '_') {
        s_.tokenFlags |= TokenFlags::ContainsInvalidSeparator;
        error(Diagnostics::Numeric_separators_are_not_allowed_here, s_.pos - 1, 1);
    }
    return result.append(text_.substr(start, s_.pos - start));
}

/// The value of a decimal number, printed as JavaScript prints it.
void Scanner::setNumberValue(std::string_view decimal)
{
    const double value = ecmascript::stringToNumber(fromUtf8(decimal));
    s_.value = keep(toUtf8(numberToString(value)));
}

Kind Scanner::scanNumber()
{
    const std::uint32_t start = s_.pos;
    // By far the most numbers are a few digits and nothing else.
    std::uint32_t p = start;
    while (isDigit(at(p)))
        ++p;
    const int after = at(p);
    if (p > start && p - start <= 15 && (text_[start] != '0' || p == start + 1) && after < 0x80 && after != '.' && after != '_' &&
        after != '\\' && !is(after, kIdPart)) {
        s_.pos = p;
        s_.value = text_.substr(start, p - start);
        return Kind::NumericLiteral;
    }
    std::string number;
    if (at(s_.pos) == '0') {
        ++s_.pos;
        if (at(s_.pos) == '_') {
            s_.tokenFlags |= TokenFlags::ContainsSeparator | TokenFlags::ContainsInvalidSeparator;
            error(Diagnostics::Numeric_separators_are_not_allowed_here, s_.pos, 1);
            --s_.pos;
            number = scanNumberFragment();
        } else {
            const std::uint32_t digits = s_.pos;
            const bool isOctal = scanDigits();
            const std::string_view rest = text_.substr(digits, s_.pos - digits);
            if (!isOctal) {
                s_.tokenFlags |= TokenFlags::ContainsLeadingZero;
                number = std::string(rest);
            } else if (rest.empty()) {
                number = "0";
            } else {
                const double value = digitsValue(rest, 8);
                s_.value = keep(toUtf8(numberToString(value)));
                s_.tokenFlags |= TokenFlags::Octal;
                const bool withMinus = s_.token == Kind::MinusToken;
                const std::uint32_t from = withMinus ? start - 1 : start;
                const std::size_t first = rest.find_first_not_of('0');
                const std::string literal = (withMinus ? "-0o" : "0o") +
                                            (first == std::string_view::npos ? "0" : std::string(rest.substr(first)));
                error(Diagnostics::Octal_literals_are_not_allowed_Use_the_syntax_0, from, s_.pos - from, literal);
                return Kind::NumericLiteral;
            }
        }
    } else {
        number = scanNumberFragment();
    }
    bool hasFraction = false;
    if (at(s_.pos) == '.') {
        ++s_.pos;
        hasFraction = true;
        number.append(".").append(scanNumberFragment());
    }
    std::uint32_t end = s_.pos;
    if (at(s_.pos) == 'E' || at(s_.pos) == 'e') {
        ++s_.pos;
        s_.tokenFlags |= TokenFlags::Scientific;
        if (at(s_.pos) == '+' || at(s_.pos) == '-')
            ++s_.pos;
        const std::uint32_t digits = s_.pos;
        const std::string exponent = scanNumberFragment();
        if (exponent.empty()) {
            error(Diagnostics::Digit_expected);
        } else {
            number.append(text_.substr(end, digits - end)).append(exponent);
            end = s_.pos;
        }
    }
    if (s_.tokenFlags & TokenFlags::ContainsLeadingZero) {
        error(Diagnostics::Decimals_with_leading_zeros_are_not_allowed, start, end - start);
        setNumberValue(number);
        return Kind::NumericLiteral;
    }
    if (hasFraction || (s_.tokenFlags & TokenFlags::Scientific)) {
        checkForIdentifierStartAfterNumericLiteral(start, (s_.tokenFlags & TokenFlags::Scientific) != 0);
        setNumberValue(number);
        return Kind::NumericLiteral;
    }
    const Kind kind = finishInteger(10, number);
    checkForIdentifierStartAfterNumericLiteral(start, false);
    return kind;
}

void Scanner::checkForIdentifierStartAfterNumericLiteral(std::uint32_t numericStart, bool isScientific)
{
    const std::uint32_t from = s_.pos;
    const State before = s_;
    std::uint32_t size;
    const int c = at(from);
    if (c == '\\' || c < 0 || (c < 0x80 ? !is(c, kIdStart) : !isIdentifierStart(decodeCharacter(text_, from, size))))
        return;
    scanIdentifierPartsSlow(from, "");
    const std::uint32_t length = s_.pos - from;
    if (length == 1 && text_[from] == 'n') {
        error(isScientific ? Diagnostics::A_bigint_literal_cannot_use_exponential_notation
                           : Diagnostics::A_bigint_literal_must_be_an_integer,
              numericStart, from - numericStart + 1);
        s_.value = before.value;
    } else {
        error(Diagnostics::An_identifier_or_keyword_cannot_immediately_follow_a_numeric_literal, from, length);
        s_.pos = from;
        s_.value = before.value;
    }
}

/// "0x", "0b" and "0o" numbers.
Kind Scanner::scanRadixNumber(int radix)
{
    s_.pos += 2;
    std::string digits;
    bool allowSeparator = false, isPreviousTokenSeparator = false;
    for (;; ++s_.pos) {
        const int c = at(s_.pos);
        if (c == '_') {
            s_.tokenFlags |= TokenFlags::ContainsSeparator;
            if (allowSeparator) {
                allowSeparator = false;
                isPreviousTokenSeparator = true;
            } else {
                error(isPreviousTokenSeparator ? Diagnostics::Multiple_consecutive_numeric_separators_are_not_permitted
                                               : Diagnostics::Numeric_separators_are_not_allowed_here,
                      s_.pos, 1);
            }
            continue;
        }
        allowSeparator = true;
        isPreviousTokenSeparator = false;
        if (!isHexDigit(c) || hexValue(c) >= radix)
            break;
        digits += char(c);
    }
    if (text_[s_.pos - 1] == '_')
        error(Diagnostics::Numeric_separators_are_not_allowed_here, s_.pos - 1, 1);
    if (digits.empty()) {
        error(radix == 16 ? Diagnostics::Hexadecimal_digit_expected
                          : radix == 2 ? Diagnostics::Binary_digit_expected : Diagnostics::Octal_digit_expected);
        digits = "0";
    }
    s_.tokenFlags |= radix == 16 ? TokenFlags::HexSpecifier : radix == 2 ? TokenFlags::BinarySpecifier : TokenFlags::OctalSpecifier;
    return finishInteger(radix, digits);
}

/// checkBigIntSuffix: an "n" makes it a bigint.
Kind Scanner::finishInteger(int radix, std::string_view digits)
{
    if (at(s_.pos) == 'n') {
        ++s_.pos;
        s_.value = keep(bigIntDigits(digits, radix) + "n");
        return Kind::BigIntLiteral;
    }
    if (radix == 10)
        setNumberValue(digits);
    else
        s_.value = keep(toUtf8(numberToString(digitsValue(digits, radix))));
    return Kind::NumericLiteral;
}

// ---- scanning a token again as something else ----

Kind Scanner::reScanGreaterToken()
{
    if (s_.token != Kind::GreaterThanToken)
        return s_.token;
    if (at(s_.pos) == '>') {
        if (at(s_.pos + 1) == '>')
            return at(s_.pos + 2) == '=' ? punctuation(Kind::GreaterThanGreaterThanGreaterThanEqualsToken, 3)
                                         : punctuation(Kind::GreaterThanGreaterThanGreaterThanToken, 2);
        return at(s_.pos + 1) == '=' ? punctuation(Kind::GreaterThanGreaterThanEqualsToken, 2)
                                     : punctuation(Kind::GreaterThanGreaterThanToken, 1);
    }
    return at(s_.pos) == '=' ? punctuation(Kind::GreaterThanEqualsToken, 1) : s_.token;
}

Kind Scanner::reScanAsteriskEqualsToken()
{
    s_.pos = s_.start + 1;
    return s_.token = Kind::EqualsToken;
}

Kind Scanner::reScanSlashToken()
{
    if (s_.token != Kind::SlashToken && s_.token != Kind::SlashEqualsToken)
        return s_.token;
    // First to the end of the regular expression.
    const std::uint32_t bodyStart = s_.start + 1;
    bool inEscape = false, inCharacterClass = false;
    s_.pos = bodyStart;
    for (;; ++s_.pos) {
        const int c = at(s_.pos);
        // The end of the file or of the line: it is not terminated. (U+2028 and U+2029 pass, as in TypeScript 7.)
        if (c == -1 || c == '\n' || c == '\r') {
            s_.tokenFlags |= TokenFlags::Unterminated;
            break;
        }
        if (inEscape) {
            inEscape = false;
        } else if (c == '/' && !inCharacterClass) {
            break;
        } else if (c == '[') {
            inCharacterClass = true;
        } else if (c == '\\') {
            inEscape = true;
        } else if (c == ']') {
            inCharacterClass = false;
        }
    }
    const std::uint32_t bodyEnd = s_.pos;
    if (s_.tokenFlags & TokenFlags::Unterminated) {
        // An unbalanced bracket is the best guess for where the expression was meant to end.
        s_.pos = bodyStart;
        inEscape = false;
        int classDepth = 0, groupDepth = 0;
        bool inDecimalQuantifier = false;
        for (; s_.pos < bodyEnd; ++s_.pos) {
            const int c = at(s_.pos);
            if (inEscape) {
                inEscape = false;
            } else if (c == '\\') {
                inEscape = true;
            } else if (c == '[') {
                ++classDepth;
            } else if (c == ']' && classDepth) {
                --classDepth;
            } else if (!classDepth) {
                if (c == '{') {
                    inDecimalQuantifier = true;
                } else if (c == '}' && inDecimalQuantifier) {
                    inDecimalQuantifier = false;
                } else if (!inDecimalQuantifier) {
                    if (c == '(')
                        ++groupDepth;
                    else if (c == ')' && groupDepth)
                        --groupDepth;
                    else if (c == ')' || c == ']' || c == '}')
                        break;
                }
            }
        }
        // White space and semicolons at the end are not likely to be part of it.
        while (s_.pos > bodyStart && (std::strchr(" \t\v\f;", text_[s_.pos - 1]) != nullptr))
            --s_.pos;
        error(Diagnostics::Unterminated_regular_expression_literal, s_.start, s_.pos - s_.start);
    } else {
        ++s_.pos;  // the slash, and then the flags
        std::uint32_t size = 0;
        while (s_.pos < end_ && isIdentifierPart(decodeCharacter(text_, s_.pos, size)))
            s_.pos += size;
    }
    s_.value = tokenText();
    return s_.token = Kind::RegularExpressionLiteral;
}

/// Continues a template after its "}". A tagged template may have wrong escapes in it.
Kind Scanner::reScanTemplateToken(bool isTaggedTemplate)
{
    s_.pos = s_.start;
    return s_.token = scanTemplateAndSetTokenValue(!isTaggedTemplate);
}

Kind Scanner::reScanLessThanToken()
{
    if (s_.token == Kind::LessThanLessThanToken) {
        s_.pos = s_.start + 1;
        s_.token = Kind::LessThanToken;
    }
    return s_.token;
}

Kind Scanner::reScanQuestionToken()
{
    s_.pos = s_.start + 1;
    return s_.token = Kind::QuestionToken;
}

Kind Scanner::reScanInvalidIdentifier()
{
    s_.pos = s_.start = s_.fullStart;
    s_.tokenFlags = 0;
    if (scanWord())
        return s_.token = stringToKeyword(s_.value);
    std::uint32_t size;
    decodeCharacter(text_, s_.pos, size);
    s_.pos += size;
    return s_.token;
}

// ---- JSX ----

Kind Scanner::reScanJsxToken(bool allowMultilineJsxText)
{
    s_.pos = s_.start = s_.fullStart;
    return s_.token = scanJsxTokenWorker(allowMultilineJsxText);
}

Kind Scanner::scanJsxTokenWorker(bool allowMultilineJsxText)
{
    s_.fullStart = s_.start = s_.pos;
    s_.tokenFlags = 0;
    const int first = at(s_.pos);
    if (first == -1)
        return s_.token = Kind::EndOfFileToken;
    if (first == '<')
        return at(s_.pos + 1) == '/' ? punctuation(Kind::LessThanSlashToken, 2) : punctuation(Kind::LessThanToken, 1);
    if (first == '{')
        return punctuation(Kind::OpenBraceToken, 1);
    // The first place that is not white space of one line: 0 when there is none yet, -1 after a line break. Text that is
    // all white space with a line break in it is nothing.
    std::int64_t firstNonWhitespace = 0;
    while (s_.pos < end_) {
        const int c = at(s_.pos);
        if (c == '{')
            break;
        if (c == '<') {
            if (isConflictMarker(s_.pos)) {
                scanConflictMarkerTrivia();
                return s_.token = Kind::Unknown;
            }
            break;
        }
        if (c == '>')
            error(Diagnostics::Unexpected_token_Did_you_mean_or_gt, s_.pos, 1);
        if (c == '}')
            error(Diagnostics::Unexpected_token_Did_you_mean_or_rbrace, s_.pos, 1);
        std::uint32_t size;
        const char32_t wide = decodeCharacter(text_, s_.pos, size);
        if (isLineBreak(wide) && firstNonWhitespace == 0)
            firstNonWhitespace = -1;
        else if (!allowMultilineJsxText && isLineBreak(wide) && firstNonWhitespace > 0)
            break;  // the text goes on in the next token
        else if (!isLineBreak(wide) && !isWhiteSpaceSingleLine(wide))
            firstNonWhitespace = s_.pos;
        s_.pos += size;
    }
    s_.value = text_.substr(s_.fullStart, s_.pos - s_.fullStart);
    return s_.token = firstNonWhitespace == -1 ? Kind::JsxTextAllWhiteSpaces : Kind::JsxText;
}

/// Names in JSX have "-" in them.
Kind Scanner::scanJsxIdentifier()
{
    if (s_.token != Kind::Identifier && !(s_.token >= Kind::FirstKeyword && s_.token <= Kind::LastKeyword))
        return s_.token;
    const std::uint32_t wordEnd = s_.pos;
    std::uint32_t plainStart = wordEnd;  // what follows is not in "rest" yet
    std::string rest;
    std::uint32_t size;
    while (s_.pos < end_) {
        if (at(s_.pos) == '-') {
            ++s_.pos;
            continue;
        }
        const bool isEscape = at(s_.pos) == '\\';
        const char32_t part = isEscape ? peekUnicodeEscape(s_.pos, size) : decodeCharacter(text_, s_.pos, size);
        if (part == 0xFFFFFFFF || !isIdentifierPart(part))
            break;
        if (isEscape) {
            s_.tokenFlags |= at(s_.pos + 2) == '{' ? TokenFlags::ExtendedUnicodeEscape : TokenFlags::UnicodeEscape;
            rest.append(text_.substr(plainStart, s_.pos - plainStart));
            appendCharacter(rest, part);
            plainStart = s_.pos + size;
        }
        s_.pos += size;
    }
    if (s_.pos != wordEnd)
        s_.value = keep(std::string(s_.value).append(rest).append(text_.substr(plainStart, s_.pos - plainStart)));
    return s_.token = stringToKeyword(s_.value);
}

Kind Scanner::scanJsxAttributeValue()
{
    s_.fullStart = s_.pos;
    std::uint32_t start = s_.pos;
    while (at(start) == ' ' || at(start) == '\t' || at(start) == '\r' || at(start) == '\n')
        ++start;
    const int c = at(start);
    if (c != '"' && c != '\'')
        return scan();  // not an attribute value: an ordinary token
    s_.start = s_.pos = start;
    s_.tokenFlags = 0;
    scanString(true);
    return s_.token = Kind::StringLiteral;
}

// ---- JSDoc ----

JSDocToken Scanner::scanJSDocToken()
{
    s_.fullStart = s_.start = s_.pos;
    s_.tokenFlags = 0;
    const int c = at(s_.pos);
    if (c == -1)
        return JSDocToken::EndOfFile;
    std::uint32_t size;
    const char32_t wide = decodeCharacter(text_, s_.pos, size);
    const auto one = [&](JSDocToken t) {
        ++s_.pos;
        return t;
    };
    switch (c) {
        case '\t': case '\v': case '\f': case ' ':
            while (isWhiteSpaceSingleLine(decodeCharacter(text_, s_.pos, size)) && s_.pos < end_)
                s_.pos += size;
            return JSDocToken::WhitespaceTrivia;
        case '@': return one(JSDocToken::AtToken);
        case '\r':
            if (at(s_.pos + 1) == '\n')
                ++s_.pos;
            [[fallthrough]];
        case '\n': s_.tokenFlags |= TokenFlags::PrecedingLineBreak; return one(JSDocToken::NewLineTrivia);
        case '*': return one(JSDocToken::AsteriskToken);
        case '{': return one(JSDocToken::OpenBraceToken);
        case '}': return one(JSDocToken::CloseBraceToken);
        case '[': return one(JSDocToken::OpenBracketToken);
        case ']': return one(JSDocToken::CloseBracketToken);
        case '(': return one(JSDocToken::OpenParenToken);
        case ')': return one(JSDocToken::CloseParenToken);
        case '<': return one(JSDocToken::LessThanToken);
        case '>': return one(JSDocToken::GreaterThanToken);
        case '=': return one(JSDocToken::EqualsToken);
        case ',': return one(JSDocToken::CommaToken);
        case '.': return one(JSDocToken::DotToken);
        case '`': return one(JSDocToken::BacktickToken);
        case '#': return one(JSDocToken::HashToken);
        default: break;
    }
    if (isIdentifierStart(c == '\\' ? peekUnicodeEscape(s_.pos, size) : wide)) {
        std::string cooked;
        bool escaped = false;
        std::uint32_t p = s_.pos;
        while (p < end_) {
            const bool isEscape = text_[p] == '\\';
            const char32_t part = isEscape ? peekUnicodeEscape(p, size) : decodeCharacter(text_, p, size);
            if (!isIdentifierPart(part) && part != '-')
                break;
            if (isEscape) {
                if (!escaped)
                    cooked = text_.substr(s_.start, p - s_.start);
                escaped = true;
                appendCharacter(cooked, part);
            } else if (escaped) {
                cooked.append(text_.substr(p, size));
            }
            p += size;
        }
        s_.pos = p;
        s_.value = escaped ? keep(cooked) : tokenText();
        s_.token = stringToKeyword(s_.value);
        return JSDocToken::Identifier;
    }
    s_.pos += size;
    return JSDocToken::Unknown;
}

}  // namespace tsc
}  // namespace internal
}  // namespace script
