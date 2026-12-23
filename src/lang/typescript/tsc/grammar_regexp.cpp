// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// checkGrammarRegularExpressionLiteral: the pattern of a regular expression literal, scanned for errors (TS1499 to TS1538,
// TS18062, TS18063). TypeScript has this in scanner.ts, as the inner functions of reScanSlashToken; the names are those.
//
// Positions are bytes of the source.

#include <cstdlib>
#include <set>

#include "script/internal/ecmascript/unicode.hpp"
#include "script/internal/tsc/checker.hpp"

namespace script {
namespace internal {
namespace tsc {

namespace {

namespace unicode = script::internal::ecmascript::unicode;

const std::string_view kGeneralCategories[] = {
    "C", "Other", "Cc", "Control", "cntrl", "Cf", "Format", "Cn", "Unassigned", "Co", "Private_Use", "Cs",
    "Surrogate", "L", "Letter", "LC", "Cased_Letter", "Ll", "Lowercase_Letter", "Lm", "Modifier_Letter", "Lo",
    "Other_Letter", "Lt", "Titlecase_Letter", "Lu", "Uppercase_Letter", "M", "Mark", "Combining_Mark", "Mc",
    "Spacing_Mark", "Me", "Enclosing_Mark", "Mn", "Nonspacing_Mark", "N", "Number", "Nd", "Decimal_Number", "digit",
    "Nl", "Letter_Number", "No", "Other_Number", "P", "Punctuation", "punct", "Pc", "Connector_Punctuation", "Pd",
    "Dash_Punctuation", "Pe", "Close_Punctuation", "Pf", "Final_Punctuation", "Pi", "Initial_Punctuation", "Po",
    "Other_Punctuation", "Ps", "Open_Punctuation", "S", "Symbol", "Sc", "Currency_Symbol", "Sk", "Modifier_Symbol",
    "Sm", "Math_Symbol", "So", "Other_Symbol", "Z", "Separator", "Zl", "Line_Separator", "Zp", "Paragraph_Separator",
    "Zs", "Space_Separator",
};
/// The scripts of Unicode 15.1, which is what TypeScript knows.
const std::string_view kScripts[] = {
    "Adlm", "Adlam", "Aghb", "Caucasian_Albanian", "Ahom", "Arab", "Arabic", "Armi", "Imperial_Aramaic", "Armn",
    "Armenian", "Avst", "Avestan", "Bali", "Balinese", "Bamu", "Bamum", "Bass", "Bassa_Vah", "Batk", "Batak", "Beng",
    "Bengali", "Bhks", "Bhaiksuki", "Bopo", "Bopomofo", "Brah", "Brahmi", "Brai", "Braille", "Bugi", "Buginese",
    "Buhd", "Buhid", "Cakm", "Chakma", "Cans", "Canadian_Aboriginal", "Cari", "Carian", "Cham", "Cher", "Cherokee",
    "Chrs", "Chorasmian", "Copt", "Coptic", "Qaac", "Cpmn", "Cypro_Minoan", "Cprt", "Cypriot", "Cyrl", "Cyrillic",
    "Deva", "Devanagari", "Diak", "Dives_Akuru", "Dogr", "Dogra", "Dsrt", "Deseret", "Dupl", "Duployan", "Egyp",
    "Egyptian_Hieroglyphs", "Elba", "Elbasan", "Elym", "Elymaic", "Ethi", "Ethiopic", "Geor", "Georgian", "Glag",
    "Glagolitic", "Gong", "Gunjala_Gondi", "Gonm", "Masaram_Gondi", "Goth", "Gothic", "Gran", "Grantha", "Grek",
    "Greek", "Gujr", "Gujarati", "Guru", "Gurmukhi", "Hang", "Hangul", "Hani", "Han", "Hano", "Hanunoo", "Hatr",
    "Hatran", "Hebr", "Hebrew", "Hira", "Hiragana", "Hluw", "Anatolian_Hieroglyphs", "Hmng", "Pahawh_Hmong", "Hmnp",
    "Nyiakeng_Puachue_Hmong", "Hrkt", "Katakana_Or_Hiragana", "Hung", "Old_Hungarian", "Ital", "Old_Italic", "Java",
    "Javanese", "Kali", "Kayah_Li", "Kana", "Katakana", "Kawi", "Khar", "Kharoshthi", "Khmr", "Khmer", "Khoj",
    "Khojki", "Kits", "Khitan_Small_Script", "Knda", "Kannada", "Kthi", "Kaithi", "Lana", "Tai_Tham", "Laoo", "Lao",
    "Latn", "Latin", "Lepc", "Lepcha", "Limb", "Limbu", "Lina", "Linear_A", "Linb", "Linear_B", "Lisu", "Lyci",
    "Lycian", "Lydi", "Lydian", "Mahj", "Mahajani", "Maka", "Makasar", "Mand", "Mandaic", "Mani", "Manichaean",
    "Marc", "Marchen", "Medf", "Medefaidrin", "Mend", "Mende_Kikakui", "Merc", "Meroitic_Cursive", "Mero",
    "Meroitic_Hieroglyphs", "Mlym", "Malayalam", "Modi", "Mong", "Mongolian", "Mroo", "Mro", "Mtei", "Meetei_Mayek",
    "Mult", "Multani", "Mymr", "Myanmar", "Nagm", "Nag_Mundari", "Nand", "Nandinagari", "Narb", "Old_North_Arabian",
    "Nbat", "Nabataean", "Newa", "Nkoo", "Nko", "Nshu", "Nushu", "Ogam", "Ogham", "Olck", "Ol_Chiki", "Orkh",
    "Old_Turkic", "Orya", "Oriya", "Osge", "Osage", "Osma", "Osmanya", "Ougr", "Old_Uyghur", "Palm", "Palmyrene",
    "Pauc", "Pau_Cin_Hau", "Perm", "Old_Permic", "Phag", "Phags_Pa", "Phli", "Inscriptional_Pahlavi", "Phlp",
    "Psalter_Pahlavi", "Phnx", "Phoenician", "Plrd", "Miao", "Prti", "Inscriptional_Parthian", "Rjng", "Rejang",
    "Rohg", "Hanifi_Rohingya", "Runr", "Runic", "Samr", "Samaritan", "Sarb", "Old_South_Arabian", "Saur",
    "Saurashtra", "Sgnw", "SignWriting", "Shaw", "Shavian", "Shrd", "Sharada", "Sidd", "Siddham", "Sind", "Khudawadi",
    "Sinh", "Sinhala", "Sogd", "Sogdian", "Sogo", "Old_Sogdian", "Sora", "Sora_Sompeng", "Soyo", "Soyombo", "Sund",
    "Sundanese", "Sylo", "Syloti_Nagri", "Syrc", "Syriac", "Tagb", "Tagbanwa", "Takr", "Takri", "Tale", "Tai_Le",
    "Talu", "New_Tai_Lue", "Taml", "Tamil", "Tang", "Tangut", "Tavt", "Tai_Viet", "Telu", "Telugu", "Tfng",
    "Tifinagh", "Tglg", "Tagalog", "Thaa", "Thaana", "Thai", "Tibt", "Tibetan", "Tirh", "Tirhuta", "Tnsa", "Tangsa",
    "Toto", "Ugar", "Ugaritic", "Vaii", "Vai", "Vith", "Vithkuqi", "Wara", "Warang_Citi", "Wcho", "Wancho", "Xpeo",
    "Old_Persian", "Xsux", "Cuneiform", "Yezi", "Yezidi", "Yiii", "Yi", "Zanb", "Zanabazar_Square", "Zinh",
    "Inherited", "Qaai", "Zyyy", "Common", "Zzzz", "Unknown",
};
const std::string_view kBinaryProperties[] = {
    "ASCII", "ASCII_Hex_Digit", "AHex", "Alphabetic", "Alpha", "Any", "Assigned", "Bidi_Control", "Bidi_C",
    "Bidi_Mirrored", "Bidi_M", "Case_Ignorable", "CI", "Cased", "Changes_When_Casefolded", "CWCF",
    "Changes_When_Casemapped", "CWCM", "Changes_When_Lowercased", "CWL", "Changes_When_NFKC_Casefolded", "CWKCF",
    "Changes_When_Titlecased", "CWT", "Changes_When_Uppercased", "CWU", "Dash", "Default_Ignorable_Code_Point", "DI",
    "Deprecated", "Dep", "Diacritic", "Dia", "Emoji", "Emoji_Component", "EComp", "Emoji_Modifier", "EMod",
    "Emoji_Modifier_Base", "EBase", "Emoji_Presentation", "EPres", "Extended_Pictographic", "ExtPict", "Extender",
    "Ext", "Grapheme_Base", "Gr_Base", "Grapheme_Extend", "Gr_Ext", "Hex_Digit", "Hex", "IDS_Binary_Operator", "IDSB",
    "IDS_Trinary_Operator", "IDST", "ID_Continue", "IDC", "ID_Start", "IDS", "Ideographic", "Ideo", "Join_Control",
    "Join_C", "Logical_Order_Exception", "LOE", "Lowercase", "Lower", "Math", "Noncharacter_Code_Point", "NChar",
    "Pattern_Syntax", "Pat_Syn", "Pattern_White_Space", "Pat_WS", "Quotation_Mark", "QMark", "Radical",
    "Regional_Indicator", "RI", "Sentence_Terminal", "STerm", "Soft_Dotted", "SD", "Terminal_Punctuation", "Term",
    "Unified_Ideograph", "UIdeo", "Uppercase", "Upper", "Variation_Selector", "VS", "White_Space", "space",
    "XID_Continue", "XIDC", "XID_Start", "XIDS",
};
const std::string_view kPropertiesOfStrings[] = {
    "Basic_Emoji", "Emoji_Keycap_Sequence", "RGI_Emoji_Modifier_Sequence", "RGI_Emoji_Flag_Sequence",
    "RGI_Emoji_Tag_Sequence", "RGI_Emoji_ZWJ_Sequence", "RGI_Emoji",
};
/// Names a "\p{name=value}" can start with, and whether the values are scripts.
struct NonBinaryProperty
{
    std::string_view name;
    bool isScript;
};
const NonBinaryProperty kNonBinaryProperties[] = {
    {"General_Category", false}, {"gc", false}, {"Script", true}, {"sc", true}, {"Script_Extensions", true}, {"scx", true},
};

template <std::size_t N>
bool has(const std::string_view (&names)[N], std::string_view name)
{
    for (const std::string_view n : names)
        if (n == name)
            return true;
    return false;
}

enum RegularExpressionFlags : unsigned
{
    NoFlags = 0, HasIndices = 1, Global = 2, IgnoreCase = 4, Multiline = 8, DotAll = 16, Unicode = 32, UnicodeSets = 64,
    Sticky = 128, AnyUnicodeMode = Unicode | UnicodeSets, Modifiers = IgnoreCase | Multiline | DotAll,
};

unsigned characterCodeToRegularExpressionFlag(char32_t ch)
{
    switch (ch) {
        case 'd': return HasIndices;
        case 'g': return Global;
        case 'i': return IgnoreCase;
        case 'm': return Multiline;
        case 's': return DotAll;
        case 'u': return Unicode;
        case 'v': return UnicodeSets;
        case 'y': return Sticky;
        default: return NoFlags;
    }
}

constexpr char32_t kEof = 0xFFFFFFFFu;

bool isDigit(char32_t c) { return c >= '0' && c <= '9'; }
bool isOctalDigit(char32_t c) { return c >= '0' && c <= '7'; }
bool isHexDigit(char32_t c) { return isDigit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }
bool isASCIILetter(char32_t c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
bool isWordCharacter(char32_t c) { return isASCIILetter(c) || isDigit(c) || c == '_'; }
bool isIdentifierStart(char32_t c)
{
    return isASCIILetter(c) || c == '$' || c == '_' || (c > 127 && c != kEof && unicode::isIdStart(c));
}
bool isIdentifierPart(char32_t c)
{
    return isWordCharacter(c) || c == '$' || (c > 127 && c != kEof && unicode::isIdContinue(c));
}

void appendUtf8(std::string& out, char32_t c)
{
    if (c < 0x80) {
        out += char(c);
    } else if (c < 0x800) {
        out += char(0xC0 | (c >> 6));
        out += char(0x80 | (c & 0x3F));
    } else if (c < 0x10000) {
        out += char(0xE0 | (c >> 12));
        out += char(0x80 | ((c >> 6) & 0x3F));
        out += char(0x80 | (c & 0x3F));
    } else {
        out += char(0xF0 | (c >> 18));
        out += char(0x80 | ((c >> 12) & 0x3F));
        out += char(0x80 | ((c >> 6) & 0x3F));
        out += char(0x80 | (c & 0x3F));
    }
}

/// What a class atom stands for: no single character (a class escape, an error), one, or a longer text.
struct Scanned
{
    enum Kind : unsigned char { Nothing, One, Several } kind = Nothing;
    char32_t value = 0;
    static Scanned one(char32_t c) { return {One, c}; }
    static Scanned several() { return {Several, 0}; }
    explicit operator bool() const { return kind != Nothing; }
};

/// Compares texts of digits, which may be longer than any number type.
bool isLargerNumber(std::string_view a, std::string_view b)
{
    a.remove_prefix(std::min(a.find_first_not_of('0'), a.size()));
    b.remove_prefix(std::min(b.find_first_not_of('0'), b.size()));
    return a.size() != b.size() ? a.size() > b.size() : a > b;
}

class RegularExpressionScanner
{
public:
    /// "body" and "bodyEnd" are inside the slashes. "report" gets a message, where, how long and an argument.
    using Report = std::function<void(const Message&, std::uint32_t, std::uint32_t, const MessageArgs&)>;
    RegularExpressionScanner(std::string_view text, ScriptTarget languageVersion, Report report)
        : text_(text), languageVersion_(languageVersion), report_(std::move(report))
    {}

    void scan(std::uint32_t start, std::uint32_t literalEnd);

private:
    enum class ClassSetExpressionType { Unknown, ClassUnion, ClassIntersection, ClassSubtraction };

    char32_t charCodeChecked(std::uint32_t p) const
    {
        return p < end_ ? char32_t(static_cast<unsigned char>(text_[p])) : kEof;
    }
    char32_t codePointChecked(std::uint32_t p, std::uint32_t& size) const;
    void error(const Message& message) { report_(message, pos_, 0, {}); }
    void error(const Message& message, std::uint32_t start, std::uint32_t length, const MessageArgs& args = {})
    {
        report_(message, start, length, args);
    }
    static std::string characters(char32_t c)
    {
        std::string s;
        appendUtf8(s, c);
        return s;
    }

    void checkRegularExpressionFlagAvailability(unsigned flag, std::uint32_t size);
    void scanRegularExpressionWorker(unsigned regExpFlags, bool namedCaptureGroups);
    void scanDisjunction(bool isInGroup);
    void scanAlternative(bool isInGroup);
    unsigned scanPatternModifiers(unsigned currFlags);
    void scanAtomEscape();
    bool scanDecimalEscape();
    Scanned scanCharacterEscape(bool atomEscape);
    Scanned scanEscapeSequence(bool atomEscape);
    Scanned scanExtendedUnicodeEscape();
    void scanGroupName(bool isReference);
    bool scanUnicodeEscapeOfName(char32_t& c);
    bool isClassContentExit(char32_t ch) const { return ch == ']' || ch == kEof || pos_ >= end_; }
    void scanClassRanges();
    void scanClassSetExpression();
    void scanClassSetSubExpression(ClassSetExpressionType expressionType);
    Scanned scanClassSetOperand();
    void scanClassStringDisjunctionContents();
    Scanned scanClassSetCharacter();
    Scanned scanClassAtom();
    bool scanCharacterClassEscape();
    std::string_view scanWordCharacters();
    std::string_view scanDigits();
    Scanned scanSourceCharacter();
    void scanExpectedChar(char ch);
    template <class Names>
    void suggest(std::string_view name, const Names& names, std::uint32_t start);
    /// True when the range from "min" to "max" is the wrong way round.
    static bool isOutOfOrder(const Scanned& min, const Scanned& max);

    std::string_view text_;
    ScriptTarget languageVersion_;
    Report report_;
    std::uint32_t pos_ = 0, end_ = 0;
    bool unicodeSetsMode_ = false, anyUnicodeMode_ = false, namedCaptureGroups_ = false;
    bool mayContainStrings_ = false;
    /// The first half of the character at "pos_" was taken: without the flags one past U+FFFF is two UTF-16 units, each
    /// of them an atom of its own.
    bool halfway_ = false;
    int numberOfCapturingGroups_ = 0;
    std::vector<std::string> groupSpecifiers_;
    struct Reference
    {
        std::uint32_t pos, end;
        std::string name;
        double value;
    };
    std::vector<Reference> groupNameReferences_, decimalEscapes_;
    using Scope = std::set<std::string>;
    std::vector<Scope> namedCapturingGroupsScopeStack_;
    Scope topNamedCapturingGroupsScope_;
};

char32_t RegularExpressionScanner::codePointChecked(std::uint32_t p, std::uint32_t& size) const
{
    const char32_t c = charCodeChecked(p);
    if (c == kEof) {
        size = 0;
        return c;
    }
    const auto next = [&](std::uint32_t i) { return char32_t(static_cast<unsigned char>(text_[p + i])) & 0x3F; };
    if (c >= 0xF0 && p + 3 < end_) {
        size = 4;
        return (c & 7) << 18 | next(1) << 12 | next(2) << 6 | next(3);
    }
    if (c >= 0xE0 && c < 0xF0 && p + 2 < end_) {
        size = 3;
        return (c & 15) << 12 | next(1) << 6 | next(2);
    }
    if (c >= 0xC0 && c < 0xE0 && p + 1 < end_) {
        size = 2;
        return (c & 31) << 6 | next(1);
    }
    size = 1;
    return c;
}

void RegularExpressionScanner::scan(std::uint32_t start, std::uint32_t literalEnd)
{
    end_ = literalEnd;
    pos_ = start + 1;
    const std::uint32_t startOfRegExpBody = pos_;
    bool inEscape = false, namedCaptureGroups = false;
    // A slash inside a character class does not end the literal. Nested classes (the "v" flag) do not count here: the
    // language finds the end of a literal without them.
    bool inCharacterClass = false;
    for (;;) {
        const char32_t ch = charCodeChecked(pos_);
        if (ch == kEof || ch == '\n' || ch == '\r')
            return;  // the scanner reported it
        if (inEscape) {
            inEscape = false;
        } else if (ch == '/' && !inCharacterClass) {
            break;
        } else if (ch == '[') {
            inCharacterClass = true;
        } else if (ch == '\\') {
            inEscape = true;
        } else if (ch == ']') {
            inCharacterClass = false;
        } else if (!inCharacterClass && ch == '(' && charCodeChecked(pos_ + 1) == '?' && charCodeChecked(pos_ + 2) == '<' &&
                   charCodeChecked(pos_ + 3) != '=' && charCodeChecked(pos_ + 3) != '!') {
            namedCaptureGroups = true;
        }
        ++pos_;
    }
    const std::uint32_t endOfRegExpBody = pos_;
    ++pos_;
    unsigned regExpFlags = NoFlags;
    for (;;) {
        std::uint32_t size = 0;
        const char32_t ch = codePointChecked(pos_, size);
        if (ch == kEof || !isIdentifierPart(ch))
            break;
        const unsigned flag = characterCodeToRegularExpressionFlag(ch);
        if (!flag) {
            error(Diagnostics::Unknown_regular_expression_flag, pos_, size);
        } else if (regExpFlags & flag) {
            error(Diagnostics::Duplicate_regular_expression_flag, pos_, size);
        } else if (((regExpFlags | flag) & AnyUnicodeMode) == AnyUnicodeMode) {
            error(Diagnostics::The_Unicode_u_flag_and_the_Unicode_Sets_v_flag_cannot_be_set_simultaneously, pos_, size);
        } else {
            regExpFlags |= flag;
            checkRegularExpressionFlagAvailability(flag, size);
        }
        pos_ += size;
    }
    pos_ = startOfRegExpBody;
    end_ = endOfRegExpBody;
    scanRegularExpressionWorker(regExpFlags, namedCaptureGroups);
}

void RegularExpressionScanner::checkRegularExpressionFlagAvailability(unsigned flag, std::uint32_t size)
{
    ScriptTarget availableFrom = ScriptTarget::None;
    const char* name = "";
    switch (flag) {
        case HasIndices: availableFrom = ScriptTarget::ES2022, name = "es2022"; break;
        case DotAll: availableFrom = ScriptTarget::ES2018, name = "es2018"; break;
        case UnicodeSets: availableFrom = ScriptTarget::ES2024, name = "es2024"; break;
        case Unicode:
        case Sticky: availableFrom = ScriptTarget::ES2015, name = "es6"; break;
        default: return;
    }
    if (languageVersion_ < availableFrom)
        error(Diagnostics::This_regular_expression_flag_is_only_available_when_targeting_0_or_later, pos_, size, {name});
}

template <class Names>
void RegularExpressionScanner::suggest(std::string_view name, const Names& names, std::uint32_t start)
{
    const int i = getSpellingSuggestion(name, std::size(names), [&](std::size_t n) { return std::string_view(names[n]); });
    if (i >= 0)
        error(Diagnostics::Did_you_mean_0, start, std::uint32_t(name.size()), {std::string_view(names[std::size_t(i)])});
}

void RegularExpressionScanner::scanRegularExpressionWorker(unsigned regExpFlags, bool namedCaptureGroups)
{
    unicodeSetsMode_ = (regExpFlags & UnicodeSets) != 0;
    // The syntax of Annex B is allowed without these flags, and strict with them. (TypeScript's scanner can also refuse
    // Annex B without them, but it never does.)
    anyUnicodeMode_ = (regExpFlags & AnyUnicodeMode) != 0;
    namedCaptureGroups_ = namedCaptureGroups;

    scanDisjunction(false);

    for (const Reference& reference : groupNameReferences_) {
        bool found = false;
        for (const std::string& name : groupSpecifiers_)
            found = found || name == reference.name;
        if (!found) {
            error(Diagnostics::There_is_no_capturing_group_named_0_in_this_regular_expression, reference.pos,
                  reference.end - reference.pos, {reference.name});
            const int i = getSpellingSuggestion(reference.name, groupSpecifiers_.size(),
                                                [&](std::size_t n) { return std::string_view(groupSpecifiers_[n]); });
            if (i >= 0)
                error(Diagnostics::Did_you_mean_0, reference.pos, reference.end - reference.pos,
                      {groupSpecifiers_[std::size_t(i)]});
        }
    }
    for (const Reference& escape : decimalEscapes_) {
        // Annex B takes such an escape for an octal number or for the digit itself. It is most likely a mistake all the same.
        if (escape.value > numberOfCapturingGroups_) {
            if (numberOfCapturingGroups_)
                error(Diagnostics::This_backreference_refers_to_a_group_that_does_not_exist_There_are_only_0_capturing_groups_in_this_regular_expression,
                      escape.pos, escape.end - escape.pos, {numberOfCapturingGroups_});
            else
                error(Diagnostics::This_backreference_refers_to_a_group_that_does_not_exist_There_are_no_capturing_groups_in_this_regular_expression,
                      escape.pos, escape.end - escape.pos);
        }
    }
}

// Disjunction ::= Alternative ('|' Alternative)*
void RegularExpressionScanner::scanDisjunction(bool isInGroup)
{
    // Two groups can have one name when no match takes part in both: when they are in different alternatives. The names of
    // all alternatives together are taken for what comes after.
    Scope names;
    for (;;) {
        namedCapturingGroupsScopeStack_.push_back(std::move(topNamedCapturingGroupsScope_));
        topNamedCapturingGroupsScope_.clear();
        scanAlternative(isInGroup);
        names.insert(topNamedCapturingGroupsScope_.begin(), topNamedCapturingGroupsScope_.end());
        topNamedCapturingGroupsScope_ = std::move(namedCapturingGroupsScopeStack_.back());
        namedCapturingGroupsScopeStack_.pop_back();
        if (charCodeChecked(pos_) != '|')
            break;
        ++pos_;
    }
    topNamedCapturingGroupsScope_.insert(names.begin(), names.end());
}

// Alternative ::= Term*
// Term ::= Assertion | Atom Quantifier?
// Assertion ::= '^' | '$' | '\b' | '\B' | '(?=' Disjunction ')' | '(?!' Disjunction ')' | '(?<=' Disjunction ')' |
//     '(?<!' Disjunction ')'
// Quantifier ::= ('*' | '+' | '?' | '{' DecimalDigits (',' DecimalDigits?)? '}') '?'?
// Atom ::= PatternCharacter | '.' | '\' AtomEscape | CharacterClass | '(?<' RegExpIdentifierName '>' Disjunction ')' |
//     '(?' RegularExpressionFlags ('-' RegularExpressionFlags)? ':' Disjunction ')'
void RegularExpressionScanner::scanAlternative(bool isInGroup)
{
    bool isPreviousTermQuantifiable = false;
    for (;;) {
        const std::uint32_t start = pos_;
        const char32_t ch = charCodeChecked(pos_);
        bool quantifier = false;
        switch (ch) {
            case kEof: return;
            case '^':
            case '$':
                ++pos_;
                isPreviousTermQuantifiable = false;
                break;
            case '\\':
                ++pos_;
                if (charCodeChecked(pos_) == 'b' || charCodeChecked(pos_) == 'B') {
                    ++pos_;
                    isPreviousTermQuantifiable = false;
                } else {
                    scanAtomEscape();
                    isPreviousTermQuantifiable = true;
                }
                break;
            case '(':
                ++pos_;
                if (charCodeChecked(pos_) == '?') {
                    ++pos_;
                    const char32_t kind = charCodeChecked(pos_);
                    if (kind == '=' || kind == '!') {
                        ++pos_;
                        // In Annex B a lookahead can be repeated.
                        isPreviousTermQuantifiable = !anyUnicodeMode_;
                    } else if (kind == '<') {
                        const std::uint32_t groupNameStart = pos_;
                        ++pos_;
                        if (charCodeChecked(pos_) == '=' || charCodeChecked(pos_) == '!') {
                            ++pos_;
                            isPreviousTermQuantifiable = false;
                        } else {
                            scanGroupName(false);
                            scanExpectedChar('>');
                            if (languageVersion_ < ScriptTarget::ES2018)
                                error(Diagnostics::Named_capturing_groups_are_only_available_when_targeting_ES2018_or_later,
                                      groupNameStart, pos_ - groupNameStart);
                            ++numberOfCapturingGroups_;
                            isPreviousTermQuantifiable = true;
                        }
                    } else {
                        const std::uint32_t modifiersStart = pos_;
                        const unsigned setFlags = scanPatternModifiers(NoFlags);
                        if (charCodeChecked(pos_) == '-') {
                            ++pos_;
                            scanPatternModifiers(setFlags);
                            if (pos_ == modifiersStart + 1)
                                error(Diagnostics::Subpattern_flags_must_be_present_when_there_is_a_minus_sign, modifiersStart,
                                      pos_ - modifiersStart);
                        }
                        if (pos_ > modifiersStart && languageVersion_ < ScriptTarget::ES2025)
                            error(Diagnostics::Regular_expression_pattern_modifiers_are_only_available_when_targeting_0_or_later,
                                  modifiersStart, pos_ - modifiersStart, {"es2025"});
                        scanExpectedChar(':');
                        isPreviousTermQuantifiable = true;
                    }
                } else {
                    ++numberOfCapturingGroups_;
                    isPreviousTermQuantifiable = true;
                }
                scanDisjunction(true);
                scanExpectedChar(')');
                break;
            case '{': {
                ++pos_;
                const std::uint32_t digitsStart = pos_;
                const std::string_view min = scanDigits();
                if (!anyUnicodeMode_ && min.empty()) {
                    isPreviousTermQuantifiable = true;
                    break;
                }
                if (charCodeChecked(pos_) == ',') {
                    ++pos_;
                    const std::string_view max = scanDigits();
                    if (min.empty()) {
                        if (!max.empty() || charCodeChecked(pos_) == '}') {
                            error(Diagnostics::Incomplete_quantifier_Digit_expected, digitsStart, 0);
                        } else {
                            error(Diagnostics::Unexpected_0_Did_you_mean_to_escape_it_with_backslash, start, 1, {"{"});
                            isPreviousTermQuantifiable = true;
                            break;
                        }
                    } else if (!max.empty() && isLargerNumber(min, max) &&
                               (anyUnicodeMode_ || charCodeChecked(pos_) == '}')) {
                        error(Diagnostics::Numbers_out_of_order_in_quantifier, digitsStart, pos_ - digitsStart);
                    }
                } else if (min.empty()) {
                    error(Diagnostics::Unexpected_0_Did_you_mean_to_escape_it_with_backslash, start, 1, {"{"});
                    isPreviousTermQuantifiable = true;
                    break;
                }
                if (charCodeChecked(pos_) != '}') {
                    if (anyUnicodeMode_) {
                        error(Diagnostics::_0_expected, pos_, 0, {"}"});
                        --pos_;
                    } else {
                        isPreviousTermQuantifiable = true;
                        break;
                    }
                }
                quantifier = true;
                break;
            }
            case '*':
            case '+':
            case '?': quantifier = true; break;
            case '.':
                ++pos_;
                isPreviousTermQuantifiable = true;
                break;
            case '[':
                ++pos_;
                if (unicodeSetsMode_)
                    scanClassSetExpression();
                else
                    scanClassRanges();
                scanExpectedChar(']');
                isPreviousTermQuantifiable = true;
                break;
            case ')':
            case ']':
            case '}':
                if (ch == ')' && isInGroup)
                    return;
                if (anyUnicodeMode_ || ch == ')')
                    error(Diagnostics::Unexpected_0_Did_you_mean_to_escape_it_with_backslash, pos_, 1, {characters(ch)});
                ++pos_;
                isPreviousTermQuantifiable = true;
                break;
            case '/':
            case '|': return;
            default:
                scanSourceCharacter();
                isPreviousTermQuantifiable = true;
                break;
        }
        if (quantifier) {
            ++pos_;
            if (charCodeChecked(pos_) == '?')  // not greedy
                ++pos_;
            if (!isPreviousTermQuantifiable)
                error(Diagnostics::There_is_nothing_available_for_repetition, start, pos_ - start);
            isPreviousTermQuantifiable = false;
        }
    }
}

unsigned RegularExpressionScanner::scanPatternModifiers(unsigned currFlags)
{
    for (;;) {
        std::uint32_t size = 0;
        const char32_t ch = codePointChecked(pos_, size);
        if (ch == kEof || !isIdentifierPart(ch))
            break;
        const unsigned flag = characterCodeToRegularExpressionFlag(ch);
        if (!flag) {
            error(Diagnostics::Unknown_regular_expression_flag, pos_, size);
        } else if (currFlags & flag) {
            error(Diagnostics::Duplicate_regular_expression_flag, pos_, size);
        } else if (!(flag & Modifiers)) {
            error(Diagnostics::This_regular_expression_flag_cannot_be_toggled_within_a_subpattern, pos_, size);
        } else {
            currFlags |= flag;
        }
        pos_ += size;
    }
    return currFlags;
}

// AtomEscape ::= DecimalEscape | CharacterClassEscape | CharacterEscape | 'k<' RegExpIdentifierName '>'
void RegularExpressionScanner::scanAtomEscape()
{
    switch (charCodeChecked(pos_)) {
        case 'k':
            ++pos_;
            if (charCodeChecked(pos_) == '<') {
                ++pos_;
                scanGroupName(true);
                scanExpectedChar('>');
            } else if (anyUnicodeMode_ || namedCaptureGroups_) {
                error(Diagnostics::k_must_be_followed_by_a_capturing_group_name_enclosed_in_angle_brackets, pos_ - 2, 2);
            }
            return;
        case 'q':
            if (unicodeSetsMode_) {
                ++pos_;
                error(Diagnostics::q_is_only_available_inside_character_class, pos_ - 2, 2);
                return;
            }
            break;
        default: break;
    }
    if (!scanCharacterClassEscape() && !scanDecimalEscape())
        scanCharacterEscape(true);
}

// DecimalEscape ::= [1-9] [0-9]*
bool RegularExpressionScanner::scanDecimalEscape()
{
    const char32_t ch = charCodeChecked(pos_);
    if (ch < '1' || ch > '9')
        return false;
    const std::uint32_t start = pos_;
    const std::string digits(scanDigits());
    decimalEscapes_.push_back({start, pos_, {}, std::strtod(digits.c_str(), nullptr)});
    return true;
}

// CharacterEscape ::= 'c' ControlLetter | IdentityEscape | (what scanEscapeSequence takes)
// IdentityEscape ::= '^' | '$' | '/' | '\' | '.' | '*' | '+' | '?' | '(' | ')' | '[' | ']' | '{' | '}' | '|'
Scanned RegularExpressionScanner::scanCharacterEscape(bool atomEscape)
{
    char32_t ch = charCodeChecked(pos_);
    switch (ch) {
        case kEof: error(Diagnostics::Undetermined_character_escape, pos_ - 1, 1); return Scanned::one('\\');
        case 'c':
            ++pos_;
            ch = charCodeChecked(pos_);
            if (isASCIILetter(ch)) {
                ++pos_;
                return Scanned::one(ch & 0x1F);
            }
            if (anyUnicodeMode_) {
                error(Diagnostics::c_must_be_followed_by_an_ASCII_letter, pos_ - 2, 2);
            } else if (atomEscape) {
                // Annex B: the backslash alone, when no control letter comes after "\c".
                --pos_;
                return Scanned::one('\\');
            }
            return Scanned::one(ch);
        case '^':
        case '$':
        case '/':
        case '\\':
        case '.':
        case '*':
        case '+':
        case '?':
        case '(':
        case ')':
        case '[':
        case ']':
        case '{':
        case '}':
        case '|': ++pos_; return Scanned::one(ch);
        default: --pos_; return scanEscapeSequence(atomEscape);
    }
}

/// From the backslash on: the escapes a string has too.
Scanned RegularExpressionScanner::scanEscapeSequence(bool atomEscape)
{
    const std::uint32_t start = pos_;
    ++pos_;
    std::uint32_t size = 0;
    const char32_t ch = codePointChecked(pos_, size);
    pos_ += size;
    switch (ch) {
        case '0':
            if (!isDigit(charCodeChecked(pos_)))
                return Scanned::one(0);
            [[fallthrough]];
        case '1':
        case '2':
        case '3':
            if (isOctalDigit(charCodeChecked(pos_)))
                ++pos_;
            [[fallthrough]];
        case '4':
        case '5':
        case '6':
        case '7': {
            if (isOctalDigit(charCodeChecked(pos_)))
                ++pos_;
            unsigned code = 0;
            for (std::uint32_t p = start + 1; p < pos_; ++p)
                code = code * 8 + unsigned(text_[p] - '0');
            const char* const hex = "0123456789abcdef";
            const std::string syntax = std::string("\\x") + hex[code >> 4 & 15] + hex[code & 15];
            if (!atomEscape && ch != '0')
                error(Diagnostics::Octal_escape_sequences_and_backreferences_are_not_allowed_in_a_character_class_If_this_was_intended_as_an_escape_sequence_use_the_syntax_0_instead,
                      start, pos_ - start, {syntax});
            else
                error(Diagnostics::Octal_escape_sequences_are_not_allowed_Use_the_syntax_0, start, pos_ - start, {syntax});
            return Scanned::one(code);
        }
        case '8':
        case '9':
            if (!atomEscape)
                error(Diagnostics::Decimal_escape_sequences_and_backreferences_are_not_allowed_in_a_character_class, start,
                      pos_ - start);
            else
                error(Diagnostics::Escape_sequence_0_is_not_allowed, start, pos_ - start, {text_.substr(start, pos_ - start)});
            return Scanned::one(ch);
        case 'b': return Scanned::one('\b');
        case 't': return Scanned::one('\t');
        case 'n': return Scanned::one('\n');
        case 'v': return Scanned::one('\v');
        case 'f': return Scanned::one('\f');
        case 'r': return Scanned::one('\r');
        case 'u': {
            if (charCodeChecked(pos_) == '{') {
                pos_ = start;
                const Scanned result = scanExtendedUnicodeEscape();
                if (!anyUnicodeMode_)
                    error(Diagnostics::Unicode_escape_sequences_are_only_available_when_the_Unicode_u_flag_or_the_Unicode_Sets_v_flag_is_set,
                          start, pos_ - start);
                return result;
            }
            for (; pos_ < start + 6; ++pos_)
                if (!isHexDigit(charCodeChecked(pos_))) {
                    error(Diagnostics::Hexadecimal_digit_expected);
                    return Scanned::several();
                }
            const auto hexAt = [&](std::uint32_t p) {
                return char32_t(std::strtoul(std::string(text_.substr(p, 4)).c_str(), nullptr, 16));
            };
            const char32_t lead = hexAt(start + 2);
            // With either flag two escaped halves of a surrogate pair are one character.
            if (anyUnicodeMode_ && lead >= 0xD800 && lead <= 0xDBFF && pos_ + 6 <= end_ && text_[pos_] == '\\' &&
                text_[pos_ + 1] == 'u') {
                for (std::uint32_t p = pos_ + 2; p < pos_ + 6; ++p)
                    if (!isHexDigit(charCodeChecked(p)))
                        return Scanned::one(lead);  // the next call reports it
                const char32_t trail = hexAt(pos_ + 2);
                if (trail >= 0xDC00 && trail <= 0xDFFF) {
                    pos_ += 6;
                    return Scanned::one(0x10000 + ((lead - 0xD800) << 10) + (trail - 0xDC00));
                }
            }
            return Scanned::one(lead);
        }
        case 'x':
            for (; pos_ < start + 4; ++pos_)
                if (!isHexDigit(charCodeChecked(pos_))) {
                    error(Diagnostics::Hexadecimal_digit_expected);
                    return Scanned::several();
                }
            return Scanned::one(char32_t(std::strtoul(std::string(text_.substr(start + 2, 2)).c_str(), nullptr, 16)));
        default:
            if (anyUnicodeMode_)
                error(Diagnostics::This_character_cannot_be_escaped_in_a_regular_expression, start, pos_ - start);
            return Scanned::one(ch);
    }
}

/// "\u{...}"; the position is at the backslash.
Scanned RegularExpressionScanner::scanExtendedUnicodeEscape()
{
    pos_ += 3;
    const std::uint32_t escapedStart = pos_;
    char32_t escapedValue = 0;
    for (; isHexDigit(charCodeChecked(pos_)); ++pos_) {
        const char32_t c = charCodeChecked(pos_);
        if (escapedValue <= 0x10FFFF)
            escapedValue = escapedValue * 16 + (isDigit(c) ? c - '0' : (c | 0x20) - 'a' + 10);
    }
    bool isInvalidExtendedEscape = false;
    if (pos_ == escapedStart) {
        error(Diagnostics::Hexadecimal_digit_expected);
        return Scanned::several();
    }
    if (escapedValue > 0x10FFFF) {
        error(Diagnostics::An_extended_Unicode_escape_value_must_be_between_0x0_and_0x10FFFF_inclusive, escapedStart,
              pos_ - escapedStart);
        isInvalidExtendedEscape = true;
    }
    if (pos_ >= end_) {
        error(Diagnostics::Unexpected_end_of_text);
        isInvalidExtendedEscape = true;
    } else if (charCodeChecked(pos_) == '}') {
        ++pos_;
    } else {
        error(Diagnostics::Unterminated_Unicode_escape_sequence);
        isInvalidExtendedEscape = true;
    }
    return isInvalidExtendedEscape ? Scanned::several() : Scanned::one(escapedValue);
}

/// A Unicode escape inside a group's name, if one is here.
bool RegularExpressionScanner::scanUnicodeEscapeOfName(char32_t& c)
{
    if (charCodeChecked(pos_) != '\\' || charCodeChecked(pos_ + 1) != 'u')
        return false;
    std::uint32_t p = pos_ + 2;
    const bool extended = charCodeChecked(p) == '{';
    p += extended;
    const std::uint32_t digits = p;
    c = 0;
    while (isHexDigit(charCodeChecked(p)) && (extended || p < digits + 4) && c <= 0x10FFFF) {
        const char32_t d = charCodeChecked(p++);
        c = c * 16 + (isDigit(d) ? d - '0' : (d | 0x20) - 'a' + 10);
    }
    if (p == digits || c > 0x10FFFF || (extended ? charCodeChecked(p) != '}' : p != digits + 4))
        return false;
    pos_ = p + extended;
    return true;
}

void RegularExpressionScanner::scanGroupName(bool isReference)
{
    const std::uint32_t tokenStart = pos_;
    std::string name;
    for (;;) {
        std::uint32_t size = 0;
        char32_t ch = codePointChecked(pos_, size);
        const std::uint32_t before = pos_;
        if (scanUnicodeEscapeOfName(ch)) {
            size = 0;
            // Two halves of a surrogate pair are one character, but not when one is written with braces.
            const std::uint32_t second = pos_;
            char32_t trail = 0;
            if (ch >= 0xD800 && ch <= 0xDBFF && charCodeChecked(before + 2) != '{' && charCodeChecked(second + 2) != '{' &&
                scanUnicodeEscapeOfName(trail)) {
                if (trail >= 0xDC00 && trail <= 0xDFFF)
                    ch = 0x10000 + ((ch - 0xD800) << 10) + (trail - 0xDC00);
                else
                    pos_ = second;
            }
        }
        if (ch == kEof || !(name.empty() ? isIdentifierStart(ch) : isIdentifierPart(ch))) {
            pos_ = before;
            break;
        }
        pos_ += size;
        appendUtf8(name, ch);
    }
    if (pos_ == tokenStart) {
        error(Diagnostics::Expected_a_capturing_group_name);
        return;
    }
    if (isReference) {
        groupNameReferences_.push_back({tokenStart, pos_, name, 0});
        return;
    }
    bool inScope = topNamedCapturingGroupsScope_.count(name) != 0;
    for (const Scope& scope : namedCapturingGroupsScopeStack_)
        inScope = inScope || scope.count(name) != 0;
    if (inScope) {
        error(Diagnostics::Named_capturing_groups_with_the_same_name_must_be_mutually_exclusive_to_each_other, tokenStart,
              pos_ - tokenStart);
        return;
    }
    topNamedCapturingGroupsScope_.insert(name);
    for (const std::string& other : groupSpecifiers_)
        if (other == name) {
            if (languageVersion_ >= ScriptTarget::ES2018 && languageVersion_ < ScriptTarget::ES2025)
                error(Diagnostics::Duplicate_named_capturing_groups_are_only_available_when_targeting_0_or_later, tokenStart,
                      pos_ - tokenStart, {"es2025"});
            return;
        }
    groupSpecifiers_.push_back(name);
}

bool RegularExpressionScanner::isOutOfOrder(const Scanned& min, const Scanned& max)
{
    return min.kind == Scanned::One && max.kind == Scanned::One && min.value > max.value;
}

// ClassRanges ::= '^'? (ClassAtom ('-' ClassAtom)?)*
void RegularExpressionScanner::scanClassRanges()
{
    if (charCodeChecked(pos_) == '^')
        ++pos_;
    for (;;) {
        if (isClassContentExit(charCodeChecked(pos_)))
            return;
        const std::uint32_t minStart = pos_;
        const Scanned minCharacter = scanClassAtom();
        if (charCodeChecked(pos_) == '-') {
            ++pos_;
            if (isClassContentExit(charCodeChecked(pos_)))
                return;
            if (!minCharacter && anyUnicodeMode_)
                error(Diagnostics::A_character_class_range_must_not_be_bounded_by_another_character_class, minStart,
                      pos_ - 1 - minStart);
            const std::uint32_t maxStart = pos_;
            const Scanned maxCharacter = scanClassAtom();
            if (!maxCharacter && anyUnicodeMode_) {
                error(Diagnostics::A_character_class_range_must_not_be_bounded_by_another_character_class, maxStart,
                      pos_ - maxStart);
                continue;
            }
            if (isOutOfOrder(minCharacter, maxCharacter))
                error(Diagnostics::Range_out_of_order_in_character_class, minStart, pos_ - minStart);
        }
    }
}

// ClassSetExpression ::= '^'? (ClassUnion | ClassIntersection | ClassSubtraction)
// ClassUnion ::= (ClassSetRange | ClassSetOperand)*
// ClassIntersection ::= ClassSetOperand ('&&' ClassSetOperand)+
// ClassSubtraction ::= ClassSetOperand ('--' ClassSetOperand)+
// ClassSetRange ::= ClassSetCharacter '-' ClassSetCharacter
void RegularExpressionScanner::scanClassSetExpression()
{
    const Message& onlySingleCharacters = Diagnostics::
        Anything_that_would_possibly_match_more_than_a_single_character_is_invalid_inside_a_negated_character_class;
    const Message& mixedOperators =
        Diagnostics::Operators_must_not_be_mixed_within_a_character_class_Wrap_it_in_a_nested_class_instead;
    const auto isOperator = [&](std::uint32_t p) {
        const char32_t c = charCodeChecked(p);
        return (c == '-' || c == '&') && charCodeChecked(p + 1) == c;
    };
    bool isCharacterComplement = false;
    if (charCodeChecked(pos_) == '^') {
        ++pos_;
        isCharacterComplement = true;
    }
    bool expressionMayContainStrings = false;
    char32_t ch = charCodeChecked(pos_);
    if (isClassContentExit(ch))
        return;
    std::uint32_t start = pos_;
    Scanned operand;
    if (isOperator(pos_)) {
        error(Diagnostics::Expected_a_class_set_operand);
        mayContainStrings_ = false;
    } else {
        operand = scanClassSetOperand();
    }
    if (isOperator(pos_)) {
        if (charCodeChecked(pos_) == '-') {
            if (isCharacterComplement && mayContainStrings_)
                error(onlySingleCharacters, start, pos_ - start);
            expressionMayContainStrings = mayContainStrings_;
            scanClassSetSubExpression(ClassSetExpressionType::ClassSubtraction);
        } else {
            scanClassSetSubExpression(ClassSetExpressionType::ClassIntersection);
            if (isCharacterComplement && mayContainStrings_)
                error(onlySingleCharacters, start, pos_ - start);
            expressionMayContainStrings = mayContainStrings_;
        }
        mayContainStrings_ = !isCharacterComplement && expressionMayContainStrings;
        return;
    }
    if (charCodeChecked(pos_) != '-' && charCodeChecked(pos_) != '&') {
        if (isCharacterComplement && mayContainStrings_)
            error(onlySingleCharacters, start, pos_ - start);
        expressionMayContainStrings = mayContainStrings_;
    }
    for (;;) {
        ch = charCodeChecked(pos_);
        if (ch == kEof)
            break;
        if (ch == '-') {
            ++pos_;
            ch = charCodeChecked(pos_);
            if (isClassContentExit(ch))
                break;
            if (ch == '-') {
                ++pos_;
                error(mixedOperators, pos_ - 2, 2);
                start = pos_ - 2;
                operand = Scanned::several();
                continue;
            }
            if (!operand)
                error(Diagnostics::A_character_class_range_must_not_be_bounded_by_another_character_class, start,
                      pos_ - 1 - start);
            const std::uint32_t secondStart = pos_;
            const Scanned secondOperand = scanClassSetOperand();
            if (isCharacterComplement && mayContainStrings_)
                error(onlySingleCharacters, secondStart, pos_ - secondStart);
            expressionMayContainStrings = expressionMayContainStrings || mayContainStrings_;
            if (!secondOperand)
                error(Diagnostics::A_character_class_range_must_not_be_bounded_by_another_character_class, secondStart,
                      pos_ - secondStart);
            else if (isOutOfOrder(operand, secondOperand))
                error(Diagnostics::Range_out_of_order_in_character_class, start, pos_ - start);
        } else if (ch == '&') {
            start = pos_;
            ++pos_;
            if (charCodeChecked(pos_) == '&') {
                ++pos_;
                error(mixedOperators, pos_ - 2, 2);
                if (charCodeChecked(pos_) == '&') {
                    error(Diagnostics::Unexpected_0_Did_you_mean_to_escape_it_with_backslash, pos_, 1, {"&"});
                    ++pos_;
                }
                operand = Scanned::several();
            } else {
                operand = Scanned::one('&');
            }
            continue;
        }
        if (isClassContentExit(charCodeChecked(pos_)))
            break;
        start = pos_;
        if (isOperator(pos_)) {
            error(mixedOperators, pos_, 2);
            pos_ += 2;
            operand = Scanned::several();
        } else {
            operand = scanClassSetOperand();
            if (isCharacterComplement && mayContainStrings_)
                error(onlySingleCharacters, start, pos_ - start);
            expressionMayContainStrings = expressionMayContainStrings || mayContainStrings_;
        }
    }
    mayContainStrings_ = !isCharacterComplement && expressionMayContainStrings;
}

void RegularExpressionScanner::scanClassSetSubExpression(ClassSetExpressionType expressionType)
{
    const Message& mixedOperators =
        Diagnostics::Operators_must_not_be_mixed_within_a_character_class_Wrap_it_in_a_nested_class_instead;
    const bool isIntersection = expressionType == ClassSetExpressionType::ClassIntersection;
    bool expressionMayContainStrings = mayContainStrings_;
    for (;;) {
        const char32_t ch = charCodeChecked(pos_);
        if (isClassContentExit(ch))
            break;
        if (ch == '-') {
            ++pos_;
            if (charCodeChecked(pos_) == '-') {
                ++pos_;
                if (isIntersection)
                    error(mixedOperators, pos_ - 2, 2);
            } else {
                error(mixedOperators, pos_ - 1, 1);
            }
        } else if (ch == '&') {
            ++pos_;
            if (charCodeChecked(pos_) == '&') {
                ++pos_;
                if (!isIntersection)
                    error(mixedOperators, pos_ - 2, 2);
                if (charCodeChecked(pos_) == '&') {
                    error(Diagnostics::Unexpected_0_Did_you_mean_to_escape_it_with_backslash, pos_, 1, {"&"});
                    ++pos_;
                }
            } else {
                error(Diagnostics::Unexpected_0_Did_you_mean_to_escape_it_with_backslash, pos_ - 1, 1, {"&"});
            }
        } else {
            error(Diagnostics::_0_expected, pos_, 0, {isIntersection ? "&&" : "--"});
        }
        if (isClassContentExit(charCodeChecked(pos_))) {
            error(Diagnostics::Expected_a_class_set_operand);
            break;
        }
        scanClassSetOperand();
        // This is right for an intersection. What a subtraction can match was decided by its first operand.
        expressionMayContainStrings = expressionMayContainStrings && mayContainStrings_;
    }
    mayContainStrings_ = expressionMayContainStrings;
}

// ClassSetOperand ::= '[' ClassSetExpression ']' | '\' CharacterClassEscape | '\q{' ClassStringDisjunctionContents '}' |
//     ClassSetCharacter
Scanned RegularExpressionScanner::scanClassSetOperand()
{
    mayContainStrings_ = false;
    switch (charCodeChecked(pos_)) {
        case kEof: return {};
        case '[':
            ++pos_;
            scanClassSetExpression();
            scanExpectedChar(']');
            return {};
        case '\\':
            ++pos_;
            if (scanCharacterClassEscape())
                return {};
            if (charCodeChecked(pos_) == 'q') {
                ++pos_;
                if (charCodeChecked(pos_) == '{') {
                    ++pos_;
                    scanClassStringDisjunctionContents();
                    scanExpectedChar('}');
                    return {};
                }
                error(Diagnostics::q_must_be_followed_by_string_alternatives_enclosed_in_braces, pos_ - 2, 2);
                return Scanned::one('q');
            }
            --pos_;
            break;
        default: break;
    }
    return scanClassSetCharacter();
}

// ClassStringDisjunctionContents ::= ClassSetCharacter* ('|' ClassSetCharacter*)*
void RegularExpressionScanner::scanClassStringDisjunctionContents()
{
    int characterCount = 0;
    for (;;) {
        switch (charCodeChecked(pos_)) {
            case kEof: return;
            case '}':
                if (characterCount != 1)
                    mayContainStrings_ = true;
                return;
            case '|':
                if (characterCount != 1)
                    mayContainStrings_ = true;
                ++pos_;
                characterCount = 0;
                break;
            default:
                scanClassSetCharacter();
                ++characterCount;
                break;
        }
    }
}

// ClassSetCharacter ::= SourceCharacter -- ClassSetSyntaxCharacter -- ClassSetReservedDoublePunctuator |
//     '\' (CharacterEscape | ClassSetReservedPunctuator | 'b')
Scanned RegularExpressionScanner::scanClassSetCharacter()
{
    const char32_t ch = charCodeChecked(pos_);
    if (ch == kEof)
        return {};
    if (ch == '\\') {
        ++pos_;
        const char32_t escaped = charCodeChecked(pos_);
        switch (escaped) {
            case 'b': ++pos_; return Scanned::one('\b');
            case '&':
            case '-':
            case '!':
            case '#':
            case '%':
            case ',':
            case ':':
            case ';':
            case '<':
            case '=':
            case '>':
            case '@':
            case 0x60:
            case '~': ++pos_; return Scanned::one(escaped);
            default: return scanCharacterEscape(false);
        }
    }
    if (ch == charCodeChecked(pos_ + 1) && ch < 0x80 && std::string_view("&!#%*+,.:;<=>?@\x60~").find(char(ch)) != std::string_view::npos) {
        error(Diagnostics::A_character_class_must_not_contain_a_reserved_double_punctuator_Did_you_mean_to_escape_it_with_backslash,
              pos_, 2);
        pos_ += 2;
        return Scanned::several();
    }
    switch (ch) {
        case '/':
        case '(':
        case ')':
        case '[':
        case ']':
        case '{':
        case '}':
        case '-':
        case '|':
            error(Diagnostics::Unexpected_0_Did_you_mean_to_escape_it_with_backslash, pos_, 1, {characters(ch)});
            ++pos_;
            return Scanned::one(ch);
        default: return scanSourceCharacter();
    }
}

// ClassAtom ::= SourceCharacter but not one of '\' or ']' | '\' ClassEscape
// ClassEscape ::= 'b' | '-' | CharacterClassEscape | CharacterEscape
Scanned RegularExpressionScanner::scanClassAtom()
{
    if (charCodeChecked(pos_) != '\\')
        return scanSourceCharacter();
    ++pos_;
    switch (charCodeChecked(pos_)) {
        case 'b': ++pos_; return Scanned::one('\b');
        case '-': ++pos_; return Scanned::one('-');
        default:
            if (scanCharacterClassEscape())
                return {};
            return scanCharacterEscape(false);
    }
}

// CharacterClassEscape ::= 'd' | 'D' | 's' | 'S' | 'w' | 'W' | ('P' | 'p') '{' UnicodePropertyValueExpression '}'
bool RegularExpressionScanner::scanCharacterClassEscape()
{
    const std::uint32_t start = pos_ - 1;
    const char32_t ch = charCodeChecked(pos_);
    switch (ch) {
        case 'd':
        case 'D':
        case 's':
        case 'S':
        case 'w':
        case 'W': ++pos_; return true;
        case 'P':
        case 'p': break;
        default: return false;
    }
    ++pos_;
    if (charCodeChecked(pos_) != '{') {
        if (anyUnicodeMode_) {
            error(Diagnostics::_0_must_be_followed_by_a_Unicode_property_value_expression_enclosed_in_braces, pos_ - 2, 2,
                  {characters(ch)});
            return true;
        }
        --pos_;
        return false;
    }
    ++pos_;
    const std::uint32_t nameStart = pos_;
    const std::string_view name = scanWordCharacters();
    if (charCodeChecked(pos_) == '=') {
        const NonBinaryProperty* property = nullptr;
        for (const NonBinaryProperty& p : kNonBinaryProperties)
            if (p.name == name)
                property = &p;
        if (name.empty()) {
            error(Diagnostics::Expected_a_Unicode_property_name);
        } else if (!property) {
            error(Diagnostics::Unknown_Unicode_property_name, nameStart, pos_ - nameStart);
            std::vector<std::string_view> names;
            for (const NonBinaryProperty& p : kNonBinaryProperties)
                names.push_back(p.name);
            suggest(name, names, nameStart);
        }
        ++pos_;
        const std::uint32_t valueStart = pos_;
        const std::string_view value = scanWordCharacters();
        if (value.empty()) {
            error(Diagnostics::Expected_a_Unicode_property_value);
        } else if (property && !(property->isScript ? has(kScripts, value) : has(kGeneralCategories, value))) {
            error(Diagnostics::Unknown_Unicode_property_value, valueStart, pos_ - valueStart);
            if (property->isScript)
                suggest(value, kScripts, valueStart);
            else
                suggest(value, kGeneralCategories, valueStart);
        }
    } else if (name.empty()) {
        error(Diagnostics::Expected_a_Unicode_property_name_or_value);
    } else if (has(kPropertiesOfStrings, name)) {
        if (!unicodeSetsMode_)
            error(Diagnostics::Any_Unicode_property_that_would_possibly_match_more_than_a_single_character_is_only_available_when_the_Unicode_Sets_v_flag_is_set,
                  nameStart, pos_ - nameStart);
        else if (ch == 'P')
            error(Diagnostics::Anything_that_would_possibly_match_more_than_a_single_character_is_invalid_inside_a_negated_character_class,
                  nameStart, pos_ - nameStart);
        else
            mayContainStrings_ = true;
    } else if (!has(kGeneralCategories, name) && !has(kBinaryProperties, name)) {
        error(Diagnostics::Unknown_Unicode_property_name_or_value, nameStart, pos_ - nameStart);
        std::vector<std::string_view> names(std::begin(kGeneralCategories), std::end(kGeneralCategories));
        names.insert(names.end(), std::begin(kBinaryProperties), std::end(kBinaryProperties));
        names.insert(names.end(), std::begin(kPropertiesOfStrings), std::end(kPropertiesOfStrings));
        suggest(name, names, nameStart);
    }
    scanExpectedChar('}');
    if (!anyUnicodeMode_)
        error(Diagnostics::Unicode_property_value_expressions_are_only_available_when_the_Unicode_u_flag_or_the_Unicode_Sets_v_flag_is_set,
              start, pos_ - start);
    return true;
}

std::string_view RegularExpressionScanner::scanWordCharacters()
{
    const std::uint32_t start = pos_;
    while (isWordCharacter(charCodeChecked(pos_)))
        ++pos_;
    return text_.substr(start, pos_ - start);
}

std::string_view RegularExpressionScanner::scanDigits()
{
    const std::uint32_t start = pos_;
    while (isDigit(charCodeChecked(pos_)))
        ++pos_;
    return text_.substr(start, pos_ - start);
}

Scanned RegularExpressionScanner::scanSourceCharacter()
{
    std::uint32_t size = 0;
    const char32_t c = codePointChecked(pos_, size);
    if (c > 0xFFFF && size && !anyUnicodeMode_) {
        halfway_ = !halfway_;
        if (halfway_)
            return Scanned::one(0xD800 + ((c - 0x10000) >> 10));
        pos_ += size;
        return Scanned::one(0xDC00 + ((c - 0x10000) & 0x3FF));
    }
    pos_ += size;
    return size ? Scanned::one(c) : Scanned();
}

void RegularExpressionScanner::scanExpectedChar(char ch)
{
    if (charCodeChecked(pos_) == char32_t(ch))
        ++pos_;
    else
        error(Diagnostics::_0_expected, pos_, 0, {std::string(1, ch)});
}

}  // namespace

bool Checker::checkGrammarRegularExpressionLiteral(Node* node)
{
    SourceFile* const sourceFile = getSourceFileOfNode(node);
    if (hasParseDiagnostics(sourceFile))
        return false;
    // As the parser does, report one error for a position; a message (a suggestion) belongs to the error before it.
    Diagnostic* lastError = nullptr;
    RegularExpressionScanner scanner(
        sourceFile->text, languageVersion,
        [&](const Message& message, std::uint32_t start, std::uint32_t length, const MessageArgs& args) {
            if (message.category == Category::Message && lastError && start == lastError->start && length == lastError->length) {
                std::vector<std::string> texts;
                for (const MessageArg& arg : args)
                    texts.push_back(arg.text);
                addRelatedInfo(lastError, createFileDiagnostic(sourceFile, start, length, message, texts));
            } else if (!lastError || start != lastError->start) {
                lastError = errorAt(sourceFile, start, length, message, args);
            }
        });
    scanner.scan(node->pos, node->end);
    return lastError != nullptr;
}

}  // namespace tsc
}  // namespace internal
}  // namespace script
