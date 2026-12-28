// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The syntax tree printed as JavaScript again (script/transpile.hpp). The tree is the one the compiler gets: types
// erased, JSX made into calls, a module made into one function. Parentheses come from the precedence of each node, not
// from the source.
#include "base/number.hpp"
#include "script/transpile.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstring>
#include <thread>
#if defined(__GLIBC__)
#include <malloc.h>
#endif
#if defined(__linux__)
#include <pthread.h>
#include <sched.h>
#endif
#include <unordered_map>
#include <unordered_set>

#include "base/utf16.hpp"
#include "script/config.hpp"
#include "script/internal/ecmascript/parser.hpp"
#if SCRIPT_LANG_TYPESCRIPT
#include "script/internal/ecmascript/erase.hpp"
#include "script/internal/tsc/erase.hpp"
#endif

namespace script {

namespace {

using internal::Char;
using internal::String;
using internal::StringView;
using internal::toUtf8;
using namespace internal::ecmascript;

struct StringHash
{
    std::size_t operator()(const String& s) const noexcept { return std::hash<StringView>()(StringView(s.data(), s.size())); }
};
template <class V>
using NameMap = std::unordered_map<String, V, StringHash>;
using NameSet = std::unordered_set<String, StringHash>;

// Binding power of each kind of expression: a child with less than its place needs parentheses.
enum Prec : int
{
    kSeq = 0,
    kAssign = 1,  // assignment, arrow, yield
    kCond = 2,
    kNullish = 3,
    kOr = 4,
    kAnd = 5,
    kBitOr = 6,
    kBitXor = 7,
    kBitAnd = 8,
    kEq = 9,
    kRel = 10,
    kShift = 11,
    kAdd = 12,
    kMul = 13,
    kExp = 14,
    kUnary = 15,  // prefix operators, await
    kPostfix = 16,
    kCall = 18,  // call, member, new with arguments
    kPrimary = 19,
};

int binaryPrec(Tok op)
{
    switch (op) {
        case Tok::QuestionQuestion: return kNullish;
        case Tok::OrOr: return kOr;
        case Tok::AndAnd: return kAnd;
        case Tok::Pipe: return kBitOr;
        case Tok::Caret: return kBitXor;
        case Tok::Amp: return kBitAnd;
        case Tok::EqEq:
        case Tok::NotEq:
        case Tok::EqEqEq:
        case Tok::NotEqEq: return kEq;
        case Tok::Lt:
        case Tok::Gt:
        case Tok::Le:
        case Tok::Ge:
        case Tok::In:
        case Tok::InstanceOf: return kRel;
        case Tok::Shl:
        case Tok::Shr:
        case Tok::UShr: return kShift;
        case Tok::Plus:
        case Tok::Minus: return kAdd;
        case Tok::Star:
        case Tok::Slash:
        case Tok::Percent: return kMul;
        case Tok::StarStar: return kExp;
        default: return kPrimary;
    }
}

const char* opText(Tok op)
{
    switch (op) {
        case Tok::QuestionQuestion: return "??";
        case Tok::OrOr: return "||";
        case Tok::AndAnd: return "&&";
        case Tok::Pipe: return "|";
        case Tok::Caret: return "^";
        case Tok::Amp: return "&";
        case Tok::EqEq: return "==";
        case Tok::NotEq: return "!=";
        case Tok::EqEqEq: return "===";
        case Tok::NotEqEq: return "!==";
        case Tok::Lt: return "<";
        case Tok::Gt: return ">";
        case Tok::Le: return "<=";
        case Tok::Ge: return ">=";
        case Tok::In: return "in";
        case Tok::InstanceOf: return "instanceof";
        case Tok::Shl: return "<<";
        case Tok::Shr: return ">>";
        case Tok::UShr: return ">>>";
        case Tok::Plus: return "+";
        case Tok::Minus: return "-";
        case Tok::Star: return "*";
        case Tok::Slash: return "/";
        case Tok::Percent: return "%";
        case Tok::StarStar: return "**";
        case Tok::Assign: return "=";
        case Tok::PlusAssign: return "+=";
        case Tok::MinusAssign: return "-=";
        case Tok::StarAssign: return "*=";
        case Tok::SlashAssign: return "/=";
        case Tok::PercentAssign: return "%=";
        case Tok::StarStarAssign: return "**=";
        case Tok::ShlAssign: return "<<=";
        case Tok::ShrAssign: return ">>=";
        case Tok::UShrAssign: return ">>>=";
        case Tok::AmpAssign: return "&=";
        case Tok::PipeAssign: return "|=";
        case Tok::CaretAssign: return "^=";
        case Tok::AndAssign: return "&&=";
        case Tok::OrAssign: return "||=";
        case Tok::NullishAssign: return "?\?=";
        case Tok::Bang: return "!";
        case Tok::Tilde: return "~";
        case Tok::TypeOf: return "typeof";
        case Tok::Void: return "void";
        case Tok::Delete: return "delete";
        case Tok::PlusPlus: return "++";
        case Tok::MinusMinus: return "--";
        default: return "?";
    }
}

bool identChar(unsigned char c) { return std::isalnum(c) || c == '_' || c == '$' || c >= 0x80; }

/// An ASCII name: what may stand bare as a property key or after a dot. (A key with other characters gets quotes: the
/// same key, without a table of which characters may start a name.)
bool isIdentifierName(StringView s)
{
    if (s.empty())
        return false;
    for (std::size_t i = 0; i < s.size(); ++i) {
        const Char c = s[i];
        if (c >= 0x80 || !(std::isalpha(int(c)) || c == u'_' || c == u'$' || (i > 0 && std::isdigit(int(c)))))
            return false;
    }
    return true;
}

bool isArrayIndex(StringView s)
{
    if (s.empty() || s.size() > 9 || (s.size() > 1 && s[0] == u'0'))
        return false;
    for (Char c : s)
        if (c < u'0' || c > u'9')
            return false;
    return true;
}

void appendCodePoint(std::string& out, std::uint32_t cp)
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

void hexEscape(std::string& out, unsigned v, bool unicode)
{
    static const char kDigits[] = "0123456789abcdef";
    out += unicode ? "\\u" : "\\x";
    for (int shift = unicode ? 12 : 4; shift >= 0; shift -= 4)
        out += kDigits[(v >> shift) & 0xF];
}

/// The UTF-16 text as UTF-8 inside a literal: `quote` is `"` or a backquote (a template's cooked text).
void escapeInto(std::string& out, StringView s, char quote)
{
    for (std::size_t i = 0; i < s.size(); ++i) {
        const Char c = s[i];
        if (base::isHighSurrogate(c) && i + 1 < s.size() && base::isLowSurrogate(s[i + 1])) {
            appendCodePoint(out, base::joinSurrogates(c, s[i + 1]));
            ++i;
            continue;
        }
        if (c >= base::kFirstSurrogate && c <= base::kLastSurrogate) {
            hexEscape(out, c, true);  // a lone surrogate has no UTF-8 form
            continue;
        }
        switch (c) {
            case u'\\': out += "\\\\"; continue;
            case u'\n': out += "\\n"; continue;
            case u'\r': out += "\\r"; continue;
            case u'\t': out += "\\t"; continue;
            case u'\b': out += "\\b"; continue;
            case u'\f': out += "\\f"; continue;
            case u'\v': out += "\\v"; continue;
            case 0x2028:
            case 0x2029: hexEscape(out, c, true); continue;
            default: break;
        }
        if (c == Char(quote)) {
            out += '\\';
            out += quote;
            continue;
        }
        if (quote == '`' && c == u'$' && i + 1 < s.size() && s[i + 1] == u'{') {
            out += "\\$";
            continue;
        }
        if (c < 0x20) {
            hexEscape(out, c, false);
            continue;
        }
        appendCodePoint(out, c);
    }
}

std::string numberText(double x)
{
    if (std::isinf(x))
        return "1e999";
    if (std::isnan(x))
        return "NaN";
    if (x == std::floor(x) && std::fabs(x) < 1e21) {
        char buf[32];
        std::snprintf(buf, sizeof buf, "%.0f", x);
        return buf;
    }
    char buf[base::kMaxShortest];
    std::string s(buf, base::formatShortest(x, buf));
    if (s.rfind("0.", 0) == 0)
        s.erase(0, 1);  // .5 for 0.5
    return s;
}

/// The names a pattern binds.
void patternNames(const Node& n, std::vector<const String*>& out)
{
    switch (n.kind) {
        case NK::Identifier: out.push_back(&n.text.str()); break;
        case NK::ArrayPattern:
        case NK::ObjectPattern:
            for (const NodePtr& e : n.list)
                if (e)
                    patternNames(*e, out);
            break;
        case NK::Property:
            if (n.b)
                patternNames(*n.b, out);
            break;
        case NK::AssignPattern:
        case NK::RestElement:
            if (n.a)
                patternNames(*n.a, out);
            break;
        default: break;
    }
}

class Printer
{
public:
    Printer(const TranspileOptions& options, TranspileResult& result)
        : options_(options), result_(result), min_(options.minify), indent_(options.indent)
    {
    }

    void module(const Node& program, const ModuleSyntax& syntax);
    void statementsOf(const Node& program)
    {
        for (const NodePtr& s : program.list)
            if (s)
                statement(*s, true);
    }
    std::string take() { return std::move(out_); }
    /// Room for the output of a source of `bytes`: about as long, and a text that grows by doubling is copied whole
    /// each time (9 MB printed: 24 MB of pages written for the copies).
    void reserve(std::size_t bytes) { out_.reserve(bytes); }

private:
    // ---- output ----
    /// Appends `text`, with a space first where the two would run together.
    void put(std::string_view text)
    {
        if (text.empty())
            return;
        if (!out_.empty()) {
            const unsigned char last = static_cast<unsigned char>(out_.back());
            const unsigned char first = static_cast<unsigned char>(text[0]);
            if ((identChar(last) && identChar(first)) || (last == '+' && first == '+') || (last == '-' && first == '-') ||
                (last == '/' && first == '/') || (last == '<' && text.substr(0, 3) == "!--"))
                out_ += ' ';
        }
        out_.append(text);
    }
    void sp()
    {
        if (!min_)
            out_ += ' ';
    }
    void nl()
    {
        if (min_)
            return;
        out_ += '\n';
        out_.append(std::size_t(indent_ > 0 ? indent_ : 0) * 2, ' ');
    }
    void name(StringView text);
    /// `whole` false: a read of one property of it (`TranspileResult::ImportUse`).
    void reference(const Node& id, bool whole = true);
    void stringLiteral(StringView s)
    {
        std::string q = "\"";
        escapeInto(q, s, '"');
        q += '"';
        put(q);
    }
    void key(const Node* computedKey, bool computed, StringView text, bool isPrivate = false);

    // ---- statements ----
    void statement(const Node& n, bool inList);
    void body(const Node& n);  // the body of if, for, while, labeled: a statement on its own
    void block(const Node& n, bool functionBody = false);
    void varDecl(const Node& n, bool withSemicolon);
    void function(const Node& fn, StringView bindingName, bool isDeclaration);
    void cls(const Node& c, StringView bindingName);
    void decorators(const Node& n);
    void params(const NodeList& list);
    void defaultName(const Node& decl);

    // ---- expressions ----
    int precOf(const Node& n) const;
    void expr(const Node& n, int min);
    void exprInner(const Node& n);
    void pattern(const Node& n);
    void args(const NodeList& list, std::size_t from = 0);
    bool defined(const Node& n);
    bool dropped(const Node& call);

    // ---- scopes: which imported names an inner declaration hides ----
    void pushNames(const std::vector<const String*>& names);
    void popNames(std::size_t count);
    void lexicalNames(const NodeList& statements, std::vector<const String*>& out) const;
    void varNames(const Node& n, std::vector<const String*>& out) const;
    bool hidden(const String& name) const
    {
        auto it = hidden_.find(name);
        return it != hidden_.end() && it->second > 0;
    }
    /// The use of the import binding that `id` reads, or null.
    TranspileResult::ImportUse* importUseOf(const Node& id)
    {
        if (bindings_.empty() || id.kind != NK::Identifier)
            return nullptr;
        auto it = bindings_.find(id.text);
        return it != bindings_.end() && !hidden(id.text) ? &result_.importUses[it->second] : nullptr;
    }

    const TranspileOptions& options_;
    TranspileResult& result_;
    bool min_;
    std::string out_;
    int indent_ = 0;
    bool noIn_ = false;
    bool moduleForm_ = false;  ///< printing an ES module: `%module` reads are `import()` and `import.meta`
    NameMap<String> imports_;  ///< Function form: an import binding's local name -> the name it reads
    NameMap<std::size_t> bindings_;  ///< Function form: an import binding's local name -> its `importUses`
    /// Names whose hiding matters: the imports, `require`, the roots of the defines, and what the top level of a module
    /// in parts declares. The value is the number of such a top-level name, or -1.
    NameMap<std::int32_t> tracked_;
    // ---- the parts of an ES module (TranspileResult::parts) ----
    TranspileResult::Part* part_ = nullptr;  ///< the part being printed: it takes what its code reads
    std::vector<std::uint32_t> readBy_;      ///< per top-level name: the number + 1 of the last part that read it
    bool evalSeen_ = false;
    const Node* aliasInit_ = nullptr;  ///< the binding read of a part with an `alias`
    /// A read (or a write) of the name `name` in the part being printed.
    void noteTop(const String& name)
    {
        if (!part_)
            return;
        const auto it = tracked_.find(name);
        if (it != tracked_.end())
            noteTop(name, it->second);
    }
    void noteTop(const String& name, std::int32_t number)
    {
        if (!part_ || number < 0 || hidden(name))
            return;
        const std::uint32_t stamp = std::uint32_t(result_.parts.size()) + 1;
        if (readBy_[std::size_t(number)] != stamp) {
            readBy_[std::size_t(number)] = stamp;
            result_.partNames.push_back(std::uint32_t(number));
            ++part_->reads;
        }
    }
    /// A read of the import binding `use` in the part being printed: of its value, or of the property `name`.
    void notePartImport(const TranspileResult::ImportUse* use, const std::string* name)
    {
        if (!part_)
            return;
        const std::uint32_t index = std::uint32_t(use - result_.importUses.data());
        TranspileResult::Part::Import* mine = nullptr;
        for (TranspileResult::Part::Import& i : part_->imports)
            if (i.import == index)
                mine = &i;
        if (!mine) {
            part_->imports.push_back(TranspileResult::Part::Import{index, false, {}});
            mine = &part_->imports.back();
        }
        if (!name)
            mine->whole = true;
        else if (std::find(mine->names.begin(), mine->names.end(), *name) == mine->names.end())
            mine->names.push_back(*name);
    }
    bool pureExpr(const Node& n) const;
    bool pureClass(const Node& c) const;
    bool pureStatement(const Node& s, std::vector<std::uint32_t>& declares) const;
    /// Whether `name` is a binding of the module in parts: of its top level, or an import.
    bool moduleBinding(const String& name) const
    {
        const auto it = tracked_.find(name);
        return it != tracked_.end() && (it->second >= 0 || bindings_.count(name)) && !hidden(name);
    }
    void moduleParts(const Node& body);

public:
    bool evalSeen() const noexcept { return evalSeen_; }
    /// Where each node goes that a define or a drop replaces, with its new text (`replaceInTree`). Null: nowhere.
    std::unordered_map<const Node*, std::string>* replaced = nullptr;

private:
    NameMap<int> hidden_;
    std::vector<const String*> scopeNames_;
    std::unordered_map<std::string, std::string> defines_;  ///< dotted name -> source text
    NameSet defineRoots_;     ///< the first name of each define
    NameSet moduleLocals_;    ///< names the module's own top level declares: a define of one does not apply
    bool target_ = false;     ///< printing what is assigned to: no define applies
    std::unordered_set<std::string> requireSeen_, importSeen_;
    int tryDepth_ = 0;  ///< `try` and `catch` blocks around what is printed (not `finally`)
    std::unordered_set<std::string> requireInTry_, requireOutsideTry_;

public:
    /// `TranspileResult::optionalRequires`, once the module is printed.
    void finishRequires()
    {
        for (const std::string& spec : result_.requireCalls)
            if (requireInTry_.count(spec) && !requireOutsideTry_.count(spec))
                result_.optionalRequires.push_back(spec);
    }
};

void Printer::name(StringView text)
{
    const bool hidden = !text.empty() && text[0] == u'%';  // a name of the engine's own: `__$` and the rest
    if (hidden)
        text = text.substr(1);
    // A short ASCII name (nearly every one) goes out from the stack, with no string made for it.
    char narrow[64];
    std::size_t n = 0;
    if (text.size() + 3 <= sizeof narrow) {
        if (hidden) {
            std::memcpy(narrow, "__$", 3);
            n = 3;
        }
        for (const Char c : text) {
            if (c >= 0x80) {
                n = 0;
                break;
            }
            narrow[n++] = char(c);
        }
        if (n == text.size() + (hidden ? 3 : 0)) {
            put(std::string_view(narrow, n));
            return;
        }
    }
    put(hidden ? "__$" + toUtf8(text) : toUtf8(text));
}

void Printer::reference(const Node& id, bool whole)
{
    // Most names are locals, which no table here knows: one look says so.
    const auto tracked = tracked_.find(id.text);
    if (tracked == tracked_.end()) {
        name(id.text);
        return;
    }
    if (!defines_.empty() && defineRoots_.count(id.text) && defined(id))
        return;
    noteTop(id.text, tracked->second);
    if (TranspileResult::ImportUse* use = importUseOf(id)) {
        if (whole) {
            use->whole = true;
            if (&id != aliasInit_)
                notePartImport(use, nullptr);
        }
    }
    if (!imports_.empty()) {
        auto it = imports_.find(id.text);
        if (it != imports_.end() && !hidden(id.text)) {
            name(id.text);
            if (isIdentifierName(it->second)) {
                put(".");
                put(toUtf8(it->second));
            } else {
                put("[");
                stringLiteral(it->second);
                put("]");
            }
            return;
        }
    }
    name(id.text);
}

/// When `n` (a name or a chain of property reads on one) is a define, prints its text and says so.
bool Printer::defined(const Node& n)
{
    if (target_)
        return false;
    const Node* at = &n;
    std::vector<const String*> parts;
    while (at->kind == NK::Member) {
        if (at->computed || at->optional || !at->a)
            return false;
        parts.push_back(&at->text.str());
        at = at->a.get();
    }
    if (at->kind != NK::Identifier || !defineRoots_.count(at->text) || hidden(at->text) || moduleLocals_.count(at->text) ||
        imports_.count(at->text))
        return false;
    std::string dotted = toUtf8(at->text);
    for (auto it = parts.rbegin(); it != parts.rend(); ++it) {
        dotted += '.';
        dotted += toUtf8(**it);
    }
    const auto found = defines_.find(dotted);
    if (found == defines_.end())
        return false;
    const std::string& text = found->second;
    if (replaced)
        replaced->emplace(&n, text);
    // A literal or a name stands as it is; anything else in parentheses.
    bool simple = !text.empty();
    if (simple && (text[0] == '"' || text[0] == '\'')) {
        simple = text.size() >= 2 && text.back() == text[0] && text.find(text[0], 1) == text.size() - 1;
    } else {
        for (char c : text)
            if (!(identChar(static_cast<unsigned char>(c)) || c == '.'))
                simple = false;
    }
    if (simple) {
        put(text);
    } else {
        put("(");
        out_ += text;
        put(")");
    }
    return true;
}

/// When `call` calls a name of `options_.drop`, or a property under one, prints `void 0` and says so.
bool Printer::dropped(const Node& call)
{
    const Node* at = call.a.get();
    std::vector<const String*> parts;
    while (at->kind == NK::Member && !at->computed && at->a) {
        parts.push_back(&at->text.str());
        at = at->a.get();
    }
    if (at->kind != NK::Identifier || !defineRoots_.count(at->text) || hidden(at->text) || moduleLocals_.count(at->text) ||
        imports_.count(at->text))
        return false;
    std::string dotted = toUtf8(at->text);
    const auto listed = [&] { return std::find(options_.drop.begin(), options_.drop.end(), dotted) != options_.drop.end(); };
    bool found = listed();
    for (auto it = parts.rbegin(); it != parts.rend() && !found; ++it) {
        dotted += '.';
        dotted += toUtf8(**it);
        found = listed();
    }
    if (!found)
        return false;
    if (replaced)
        replaced->emplace(&call, "void 0");
    put("(void 0)");
    return true;
}

void Printer::key(const Node* computedKey, bool computed, StringView text, bool isPrivate)
{
    if (computed) {
        put("[");
        expr(*computedKey, kAssign);
        put("]");
    } else if (isPrivate) {
        put(toUtf8(text));
    } else if (isIdentifierName(text) || isArrayIndex(text)) {
        put(toUtf8(text));
    } else {
        stringLiteral(text);
    }
}

// ------------------------------------------------------------- scopes ---

void Printer::pushNames(const std::vector<const String*>& names)
{
    for (const String* n : names) {
        ++hidden_[*n];
        scopeNames_.push_back(n);
    }
}

void Printer::popNames(std::size_t count)
{
    for (std::size_t i = 0; i < count; ++i) {
        --hidden_[*scopeNames_.back()];
        scopeNames_.pop_back();
    }
}

void Printer::lexicalNames(const NodeList& statements, std::vector<const String*>& out) const
{
    for (const NodePtr& s : statements) {
        if (!s)
            continue;
        if (s->kind == NK::VarDecl && s->varKind != VarKind::Var) {
            for (const NodePtr& d : s->list)
                if (d && d->a)
                    patternNames(*d->a, out);
        } else if ((s->kind == NK::ClassDecl || s->kind == NK::FunctionDecl) && !s->text.empty()) {
            out.push_back(&s->text.str());
        }
    }
}

void Printer::varNames(const Node& n, std::vector<const String*>& out) const
{
    switch (n.kind) {
        case NK::VarDecl:
            if (n.varKind == VarKind::Var)
                for (const NodePtr& d : n.list)
                    if (d && d->a)
                        patternNames(*d->a, out);
            return;
        case NK::ForIn:
        case NK::ForOf:
            if (n.varKind == VarKind::Var && n.a)
                patternNames(*n.a, out);
            if (n.d)
                varNames(*n.d, out);
            return;
        case NK::For:
            if (n.a)
                varNames(*n.a, out);
            if (n.d)
                varNames(*n.d, out);
            return;
        case NK::Block:
        case NK::Program:
        case NK::SwitchCase:
            for (const NodePtr& s : n.list)
                if (s)
                    varNames(*s, out);
            return;
        case NK::Switch:
            for (const NodePtr& c : n.list)
                if (c)
                    varNames(*c, out);
            return;
        case NK::If:
        case NK::Try:
            for (const NodePtr* c : {&n.a, &n.b, &n.c, &n.d})
                if (*c && (*c)->kind != NK::Identifier)
                    varNames(**c, out);
            return;
        case NK::While:
        case NK::DoWhile:
        case NK::Labeled:
        case NK::With:
            if (n.d)
                varNames(*n.d, out);
            return;
        default: return;
    }
}

// --------------------------------------------------------- statements ---

void Printer::block(const Node& n, bool functionBody)
{
    std::size_t pushed = 0;
    if (!tracked_.empty() && !functionBody) {
        std::vector<const String*> names;
        lexicalNames(n.list, names);
        names.erase(std::remove_if(names.begin(), names.end(), [&](const String* s) { return !tracked_.count(*s); }), names.end());
        pushNames(names);
        pushed = names.size();
    }
    put("{");
    ++indent_;
    bool any = false;
    for (const NodePtr& s : n.list) {
        if (!s || s->kind == NK::Empty)
            continue;
        nl();
        statement(*s, true);
        any = true;
    }
    --indent_;
    if (any)
        nl();
    put("}");
    popNames(pushed);
}

void Printer::body(const Node& n)
{
    if (n.kind == NK::Empty) {
        put(";");
        return;
    }
    if (n.kind == NK::Block) {
        sp();
        block(n);
        return;
    }
    ++indent_;
    nl();
    statement(n, false);
    --indent_;
}

void Printer::varDecl(const Node& n, bool withSemicolon)
{
    put(n.varKind == VarKind::Let ? "let" : n.varKind == VarKind::Const ? "const" : n.varKind == VarKind::Using ? "using" : n.varKind == VarKind::AwaitUsing ? "await using" : "var");
    bool first = true;
    for (const NodePtr& d : n.list) {
        if (!d)
            continue;
        if (!first)
            put(",");
        if (!first || !min_)
            out_ += ' ';
        first = false;
        pattern(*d->a);
        if (d->b) {
            sp();
            put("=");
            sp();
            expr(*d->b, kAssign);
        }
    }
    if (withSemicolon)
        put(";");
}

void Printer::statement(const Node& n, bool inList)
{
    switch (n.kind) {
        case NK::Empty:
            if (!inList)
                put(";");
            return;
        case NK::ExprStatement: {
            // A statement may not start with `{`, `function`, `class` or `let [`: those would read as something else.
            std::size_t start = out_.size();
            expr(*n.a, kSeq);
            while (start < out_.size() && out_[start] == ' ')
                ++start;
            const std::string_view text = std::string_view(out_).substr(start);
            auto startsWord = [&](std::string_view w) {
                return text.substr(0, w.size()) == w && (text.size() == w.size() || !identChar(static_cast<unsigned char>(text[w.size()])));
            };
            if (!text.empty() && (text[0] == '{' || startsWord("function") || startsWord("class") || text.rfind("let[", 0) == 0 ||
                                  text.rfind("let [", 0) == 0 || (startsWord("async") && text.find("function") == 6))) {
                out_.insert(start, "(");
                out_ += ')';
            }
            put(";");
            return;
        }
        case NK::VarDecl:
            if (!n.declared)
                varDecl(n, true);
            return;
        case NK::Block: block(n); return;
        case NK::If:
            put("if");
            sp();
            put("(");
            expr(*n.a, kSeq);
            put(")");
            if (n.c && n.b->kind != NK::Block) {
                // `if (a) if (b) x; else y` would give the `else` to the inner `if`.
                sp();
                put("{");
                ++indent_;
                nl();
                statement(*n.b, false);
                --indent_;
                nl();
                put("}");
            } else {
                body(*n.b);
            }
            if (n.c) {
                sp();  // the `then` part ends with a brace either way
                put("else");
                if (n.c->kind == NK::If) {
                    out_ += ' ';
                    statement(*n.c, false);
                } else {
                    body(*n.c);
                }
            }
            return;
        case NK::For: {
            std::size_t pushed = 0;
            if (!tracked_.empty() && n.a && n.a->kind == NK::VarDecl && n.a->varKind != VarKind::Var) {
                std::vector<const String*> names;
                for (const NodePtr& d : n.a->list)
                    if (d && d->a)
                        patternNames(*d->a, names);
                names.erase(std::remove_if(names.begin(), names.end(), [&](const String* s) { return !tracked_.count(*s); }), names.end());
                pushNames(names);
                pushed = names.size();
            }
            put("for");
            sp();
            put("(");
            if (n.a) {
                const bool saved = noIn_;
                noIn_ = true;
                if (n.a->kind == NK::VarDecl)
                    varDecl(*n.a, false);
                else
                    expr(*n.a->a, kSeq);
                noIn_ = saved;
            }
            put(";");
            if (n.b) {
                sp();
                expr(*n.b, kSeq);
            }
            put(";");
            if (n.c) {
                sp();
                expr(*n.c, kSeq);
            }
            put(")");
            body(*n.d);
            popNames(pushed);
            return;
        }
        case NK::ForIn:
        case NK::ForOf: {
            std::size_t pushed = 0;
            if (!tracked_.empty() && (n.varKind == VarKind::Let || n.varKind == VarKind::Const)) {
                std::vector<const String*> names;
                patternNames(*n.a, names);
                names.erase(std::remove_if(names.begin(), names.end(), [&](const String* s) { return !tracked_.count(*s); }), names.end());
                pushNames(names);
                pushed = names.size();
            }
            put("for");
            if (n.isAsync)
                put(" await");
            sp();
            put("(");
            if (n.varKind != VarKind::None) {
                put(n.varKind == VarKind::Let ? "let" : n.varKind == VarKind::Const ? "const" : n.varKind == VarKind::Using ? "using" : n.varKind == VarKind::AwaitUsing ? "await using" : "var");
                out_ += ' ';
                pattern(*n.a);
            } else if (n.a->kind == NK::Identifier || n.a->kind == NK::Member) {
                const bool saved = noIn_;
                noIn_ = true;
                expr(*n.a, kCall);
                noIn_ = saved;
            } else {
                pattern(*n.a);
            }
            put(n.kind == NK::ForOf ? " of " : " in ");
            expr(*n.b, n.kind == NK::ForOf ? kAssign : kSeq);
            put(")");
            body(*n.d);
            popNames(pushed);
            return;
        }
        case NK::While:
            put("while");
            sp();
            put("(");
            expr(*n.a, kSeq);
            put(")");
            body(*n.d);
            return;
        case NK::DoWhile:
            put("do");
            if (n.d->kind == NK::Block) {
                sp();
                block(*n.d);
                sp();
            } else {
                out_ += ' ';
                statement(*n.d, false);
                nl();
            }
            put("while");
            sp();
            put("(");
            expr(*n.a, kSeq);
            put(");");
            return;
        case NK::ReturnStmt:
            put("return");
            if (n.a) {
                out_ += ' ';
                expr(*n.a, kSeq);
            }
            put(";");
            return;
        case NK::BreakStmt:
        case NK::ContinueStmt:
            put(n.kind == NK::BreakStmt ? "break" : "continue");
            if (!n.text.empty()) {
                out_ += ' ';
                name(n.text);
            }
            put(";");
            return;
        case NK::ThrowStmt:
            put("throw");
            out_ += ' ';
            expr(*n.a, kSeq);
            put(";");
            return;
        case NK::Try:
            put("try");
            sp();
            ++tryDepth_;
            block(*n.a);
            --tryDepth_;
            if (n.c) {
                sp();
                put("catch");
                std::size_t pushed = 0;
                if (n.b) {
                    if (!tracked_.empty()) {
                        std::vector<const String*> names;
                        patternNames(*n.b, names);
                        names.erase(std::remove_if(names.begin(), names.end(), [&](const String* s) { return !tracked_.count(*s); }), names.end());
                        pushNames(names);
                        pushed = names.size();
                    }
                    sp();
                    put("(");
                    pattern(*n.b);
                    put(")");
                }
                sp();
                ++tryDepth_;
                block(*n.c);
                --tryDepth_;
                popNames(pushed);
            }
            if (n.d) {
                sp();
                put("finally");
                sp();
                block(*n.d);
            }
            return;
        case NK::Switch: {
            put("switch");
            sp();
            put("(");
            expr(*n.a, kSeq);
            put(")");
            sp();
            std::size_t pushed = 0;
            if (!tracked_.empty()) {
                std::vector<const String*> names;
                for (const NodePtr& c : n.list)
                    if (c)
                        lexicalNames(c->list, names);
                names.erase(std::remove_if(names.begin(), names.end(), [&](const String* s) { return !tracked_.count(*s); }), names.end());
                pushNames(names);
                pushed = names.size();
            }
            put("{");
            for (const NodePtr& c : n.list) {
                nl();
                if (c->a) {
                    put("case");
                    out_ += ' ';
                    expr(*c->a, kSeq);
                    put(":");
                } else {
                    put("default:");
                }
                ++indent_;
                for (const NodePtr& s : c->list) {
                    if (!s || s->kind == NK::Empty)
                        continue;
                    nl();
                    statement(*s, true);
                }
                --indent_;
            }
            nl();
            put("}");
            popNames(pushed);
            return;
        }
        case NK::Labeled:
            name(n.text);
            put(":");
            if (n.d->kind == NK::Empty) {
                put(";");
                return;
            }
            sp();
            statement(*n.d, false);
            return;
        case NK::FunctionDecl:
            if (n.declared || !n.a || !n.a->d)
                return;
            function(*n.a, n.text, true);
            defaultName(n);
            return;
        case NK::ClassDecl:
            if (n.declared)
                return;
            cls(*n.a, n.text);
            defaultName(n);
            return;
        case NK::With:
            put("with");
            sp();
            put("(");
            expr(*n.a, kSeq);
            put(")");
            body(*n.d);
            return;
        case NK::Program:
            statementsOf(n);
            return;
        default:
            // Type declarations: erased already, nothing to print.
            return;
    }
}

/// `export default function () {}` binds `%default`, printed `__$default`; the function's name is still "default".
/// (A class with its own static `name` keeps that.)
void Printer::defaultName(const Node& decl)
{
    if (decl.text != u"%default")
        return;
    if (decl.kind == NK::ClassDecl)
        for (const NodePtr& m : decl.a->list)
            if (m && m->isStatic && !m->computed && m->a && m->a->text == u"name")
                return;
    nl();
    put("Object.defineProperty(__$default,");
    sp();
    put("\"name\",");
    sp();
    put("{");
    sp();
    put("value:");
    sp();
    put("\"default\"");
    sp();
    put("});");
}

void Printer::params(const NodeList& list)
{
    put("(");
    bool first = true;
    for (const NodePtr& p : list) {
        if (!first) {
            put(",");
            sp();
        }
        first = false;
        pattern(*p);
    }
    put(")");
}

void Printer::function(const Node& fn, StringView bindingName, bool isDeclaration)
{
    std::size_t pushed = 0;
    if (!tracked_.empty()) {
        std::vector<const String*> names;
        for (const NodePtr& p : fn.list)
            if (p)
                patternNames(*p, names);
        if (fn.kind == NK::FunctionExpr && fn.namedExpr && !fn.text.empty())
            names.push_back(&fn.text.str());
        if (fn.d) {
            varNames(*fn.d, names);
            lexicalNames(fn.d->list, names);
        }
        names.erase(std::remove_if(names.begin(), names.end(), [&](const String* s) { return !tracked_.count(*s); }), names.end());
        pushNames(names);
        pushed = names.size();
    }
    const bool saved = noIn_;
    noIn_ = false;
    if (fn.kind == NK::ArrowExpr) {
        if (fn.isAsync)
            put("async");
        params(fn.list);
        sp();
        put("=>");
        sp();
        if (fn.arrowExprBody && fn.d && fn.d->list.size() == 1 && fn.d->list[0]->kind == NK::ReturnStmt && fn.d->list[0]->a) {
            const std::size_t start = out_.size();
            expr(*fn.d->list[0]->a, kAssign);
            if (start < out_.size() && out_[start] == '{') {
                out_.insert(start, "(");
                out_ += ')';
            }
        } else {
            block(*fn.d, true);
        }
    } else {
        if (fn.isAsync)
            put("async ");
        put("function");
        if (fn.isGenerator)
            put("*");
        if (!bindingName.empty()) {
            out_ += ' ';
            name(bindingName);
        } else if (!isDeclaration && fn.namedExpr && !fn.text.empty() && fn.text != u"default") {
            out_ += ' ';
            name(fn.text);
        }
        params(fn.list);
        sp();
        block(*fn.d, true);
    }
    noIn_ = saved;
    popNames(pushed);
}

/// The decorators of a class or of a class element, each as `@(expression)`.
void Printer::decorators(const Node& n)
{
    if (!n.d)
        return;
    for (const NodePtr& d : n.d->list) {
        put("@(");
        expr(*d, kSeq);
        put(")");
        sp();
    }
}

void Printer::cls(const Node& c, StringView bindingName)
{
    std::size_t pushed = 0;
    const StringView own = !bindingName.empty() ? bindingName : (c.text == u"default" ? StringView() : StringView(c.text));
    decorators(c);
    put("class");
    if (!own.empty()) {
        out_ += ' ';
        name(own);
        if (!tracked_.empty() && tracked_.count(String(own))) {
            std::vector<const String*> names{&c.text.str()};
            pushNames(names);
            pushed = 1;
        }
    }
    if (c.a) {
        put(" extends ");
        expr(*c.a, kCall);
    }
    sp();
    put("{");
    ++indent_;
    const bool saved = noIn_;
    noIn_ = false;
    for (const NodePtr& m : c.list) {
        if (!m || m->declared)
            continue;
        if (m->kind == NK::StaticBlock) {
            nl();
            put("static");
            sp();
            block(*m->d, false);
            continue;
        }
        if (m->kind == NK::MethodDef) {
            const Node& fn = *m->b;
            if (!fn.d)
                continue;
            nl();
            decorators(*m);
            if (m->isStatic)
                put("static ");
            if (fn.isAsync)
                put("async ");
            if (m->propKind == PropKind::Getter)
                put("get ");
            else if (m->propKind == PropKind::Setter)
                put("set ");
            if (fn.isGenerator)
                put("*");
            key(m->a.get(), m->computed, m->computed ? StringView() : StringView(m->a->text), m->isPrivate);
            std::size_t fnPushed = 0;
            if (!tracked_.empty()) {
                std::vector<const String*> names;
                for (const NodePtr& p : fn.list)
                    if (p)
                        patternNames(*p, names);
                varNames(*fn.d, names);
                lexicalNames(fn.d->list, names);
                names.erase(std::remove_if(names.begin(), names.end(), [&](const String* s) { return !tracked_.count(*s); }), names.end());
                pushNames(names);
                fnPushed = names.size();
            }
            params(fn.list);
            sp();
            block(*fn.d, true);
            popNames(fnPushed);
            continue;
        }
        if (m->kind == NK::FieldDef) {
            nl();
            decorators(*m);
            if (m->isStatic)
                put("static ");
            if (m->isAccessor)
                put("accessor ");
            key(m->a.get(), m->computed, m->computed ? StringView() : StringView(m->a->text), m->isPrivate);
            if (m->b) {
                sp();
                put("=");
                sp();
                expr(*m->b, kAssign);
            }
            put(";");
        }
    }
    noIn_ = saved;
    --indent_;
    nl();
    put("}");
    popNames(pushed);
}

// -------------------------------------------------------- expressions ---

int Printer::precOf(const Node& n) const
{
    switch (n.kind) {
        case NK::Sequence: return kSeq;
        case NK::Assign:
        case NK::ArrowExpr:
        case NK::Yield:
        case NK::Spread: return kAssign;
        case NK::Conditional: return kCond;
        case NK::Binary:
        case NK::Logical: return binaryPrec(n.op);
        case NK::Unary:
        case NK::Await: return kUnary;
        case NK::Update: return n.prefix ? kUnary : kPostfix;
        case NK::Call:
        case NK::Member:
        case NK::NewExpr: return kCall;
        case NK::AsExpr:
        case NK::NonNull: return n.a ? precOf(*n.a) : kPrimary;
        default: return kPrimary;
    }
}

void Printer::expr(const Node& n, int min)
{
    const int p = precOf(n);
    bool paren = p < min;
    if (noIn_ && (n.kind == NK::Binary && n.op == Tok::In))
        paren = true;
    if (paren) {
        put("(");
        const bool saved = noIn_;
        noIn_ = false;
        exprInner(n);
        noIn_ = saved;
        put(")");
    } else {
        exprInner(n);
    }
}

void Printer::args(const NodeList& list, std::size_t from)
{
    const bool saved = noIn_;
    noIn_ = false;
    put("(");
    for (std::size_t i = from; i < list.size(); ++i) {
        if (i > from) {
            put(",");
            sp();
        }
        expr(*list[i], kAssign);
    }
    put(")");
    noIn_ = saved;
}

/// The object of a member read, a callee, or the class after `new`, printed so the reader binds it the same way.
bool callInChain(const Node& n)
{
    const Node* at = &n;
    for (;;) {
        if (at->kind == NK::Call)
            return true;
        if (at->kind == NK::Member && at->a) {
            at = at->a.get();
            continue;
        }
        return false;
    }
}

void Printer::exprInner(const Node& n)
{
    switch (n.kind) {
        case NK::NumberLit: put(numberText(n.number)); return;
        case NK::StringLit: stringLiteral(n.text); return;
        case NK::BoolLit: put(n.number != 0 ? "true" : "false"); return;
        case NK::NullLit: put("null"); return;
        case NK::Identifier: reference(n); return;
        case NK::ThisExpr: put("this"); return;
        case NK::SuperExpr: put("super"); return;
        case NK::NewTarget: put("new.target"); return;
        case NK::BigIntLit: put(toUtf8(n.text) + "n"); return;
        case NK::RegExpLit: put("/" + toUtf8(n.text) + "/" + toUtf8(n.extra().strs.empty() ? String() : n.extra().strs[0])); return;
        case NK::TemplateLit: {
            const auto& strs = n.extra().strs;
            put("`");
            for (std::size_t i = 0; i < strs.size(); ++i) {
                std::string part;
                escapeInto(part, strs[i], '`');
                out_ += part;
                if (i < n.list.size()) {
                    out_ += "${";
                    const bool saved = noIn_;
                    noIn_ = false;
                    exprInner(*n.list[i]);
                    noIn_ = saved;
                    out_ += "}";
                }
            }
            out_ += '`';
            return;
        }
        case NK::ArrayLit: {
            const bool saved = noIn_;
            noIn_ = false;
            put("[");
            for (std::size_t i = 0; i < n.list.size(); ++i) {
                if (i > 0) {
                    put(",");
                    if (n.list[i]->kind != NK::Hole)
                        sp();
                }
                if (n.list[i]->kind != NK::Hole)
                    expr(*n.list[i], kAssign);
            }
            if (!n.list.empty() && n.list.back()->kind == NK::Hole)
                put(",");
            put("]");
            noIn_ = saved;
            return;
        }
        case NK::ObjectLit: {
            const bool saved = noIn_;
            noIn_ = false;
            put("{");
            for (std::size_t i = 0; i < n.list.size(); ++i) {
                const Node& p = *n.list[i];
                if (i > 0)
                    put(",");
                sp();
                if (p.propKind == PropKind::Spread) {
                    put("...");
                    expr(*p.a, kAssign);
                    continue;
                }
                if (p.propKind == PropKind::Init) {
                    // `{ x }` stays short when x is a plain local read.
                    if (!p.computed && !p.setsProto && p.b && p.b->kind == NK::Identifier && p.b->text == p.text &&
                        !(imports_.count(p.text) && !hidden(p.text)) && !importUseOf(*p.b) && !defineRoots_.count(p.text) && isIdentifierName(p.text) &&
                        p.text[0] != u'%') {
                        noteTop(p.text);
                        name(p.text);
                        continue;
                    }
                    key(p.a.get(), p.computed, p.text);
                    put(":");
                    sp();
                    expr(*p.b, kAssign);
                    continue;
                }
                const Node& fn = *p.b;
                if (fn.isAsync)
                    put("async ");
                if (p.propKind == PropKind::Getter)
                    put("get ");
                else if (p.propKind == PropKind::Setter)
                    put("set ");
                if (fn.isGenerator)
                    put("*");
                key(p.a.get(), p.computed, p.text);
                std::size_t pushed = 0;
                if (!tracked_.empty()) {
                    std::vector<const String*> names;
                    for (const NodePtr& q : fn.list)
                        if (q)
                            patternNames(*q, names);
                    varNames(*fn.d, names);
                    lexicalNames(fn.d->list, names);
                    names.erase(std::remove_if(names.begin(), names.end(), [&](const String* s) { return !tracked_.count(*s); }), names.end());
                    pushNames(names);
                    pushed = names.size();
                }
                params(fn.list);
                sp();
                block(*fn.d, true);
                popNames(pushed);
            }
            if (!n.list.empty())
                sp();
            put("}");
            noIn_ = saved;
            return;
        }
        case NK::FunctionExpr:
        case NK::ArrowExpr: function(n, StringView(), false); return;
        case NK::ClassExpr: cls(n, StringView()); return;
        case NK::Unary: {
            const char* op = opText(n.op);
            put(op);
            if (std::isalpha(static_cast<unsigned char>(op[0])))
                out_ += ' ';
            const bool saved = target_;
            target_ = n.op == Tok::Delete;  // `delete process.env.X` keeps its operand
            expr(*n.a, kUnary);
            target_ = saved;
            return;
        }
        case NK::Update: {
            const bool saved = target_;
            target_ = true;
            if (n.prefix) {
                put(opText(n.op));
                expr(*n.a, kUnary);
            } else {
                expr(*n.a, kCall);
                put(opText(n.op));
            }
            target_ = saved;
            return;
        }
        case NK::Binary:
        case NK::Logical: {
            const int p = binaryPrec(n.op);
            int left = p, right = p + 1;
            if (n.op == Tok::StarStar) {
                left = kPostfix;
                right = kExp;
            }
            auto mixes = [&](const Node& child) {
                // `??` does not mix with `||` or `&&` without parentheses.
                if (child.kind != NK::Logical)
                    return false;
                const bool childNullish = child.op == Tok::QuestionQuestion;
                const bool nullish = n.op == Tok::QuestionQuestion;
                return n.kind == NK::Logical && childNullish != nullish;
            };
            expr(*n.a, mixes(*n.a) ? kPrimary : left);
            const char* op = opText(n.op);
            if (std::isalpha(static_cast<unsigned char>(op[0]))) {
                out_ += ' ';
                out_ += op;
                out_ += ' ';
            } else {
                sp();
                put(op);
                sp();
            }
            expr(*n.b, mixes(*n.b) ? kPrimary : right);
            return;
        }
        case NK::Assign: {
            const bool saved = target_;
            target_ = true;
            if (n.a->kind == NK::ObjectPattern || n.a->kind == NK::ArrayPattern || n.a->kind == NK::AssignPattern)
                pattern(*n.a);
            else
                expr(*n.a, kCall);
            target_ = saved;
            sp();
            put(opText(n.op));
            sp();
            expr(*n.b, kAssign);
            return;
        }
        case NK::Conditional:
            expr(*n.a, kNullish);
            sp();
            put("?");
            sp();
            {
                const bool saved = noIn_;
                noIn_ = false;
                expr(*n.b, kAssign);
                noIn_ = saved;
            }
            sp();
            put(":");
            sp();
            expr(*n.c, kAssign);
            return;
        case NK::Call: {
            if (!options_.drop.empty() && dropped(n))
                return;
            const Node& callee = *n.a;
            // import(x) of an ES module printed as one.
            if (callee.kind == NK::Member && !callee.computed && callee.a && callee.a->kind == NK::Identifier &&
                callee.a->text == u"%module" && callee.text == u"import") {
                if (!n.list.empty() && n.list[0]->kind == NK::StringLit) {
                    std::string spec = toUtf8(n.list[0]->text);
                    if (importSeen_.insert(spec).second)
                        result_.dynamicImports.push_back(spec);
                }
                if (moduleForm_)
                    put("import");
                else
                    expr(callee, kCall);
                args(n.list);
                return;
            }
            if (callee.kind == NK::Identifier && callee.text == u"require" && n.list.size() == 1 &&
                n.list[0]->kind == NK::StringLit && !hidden(callee.text)) {
                std::string spec = toUtf8(n.list[0]->text);
                (tryDepth_ ? requireInTry_ : requireOutsideTry_).insert(spec);
                if (requireSeen_.insert(spec).second)
                    result_.requireCalls.push_back(spec);
            }
            // What `eval` reads is not known here.
            if (callee.kind == NK::Identifier && callee.text == u"eval")
                for (TranspileResult::ImportUse& use : result_.importUses)
                    use.whole = true;
            if (callee.kind == NK::Identifier && callee.text == u"eval")
                evalSeen_ = true;
            if (!n.list.empty() && n.list[0]->kind == NK::TemplateObject) {
                // A tagged template: the strings as written.
                expr(callee, kCall);
                const auto& raws = n.list[0]->extra().raws;
                out_ += '`';
                for (std::size_t i = 0; i < raws.size(); ++i) {
                    out_ += toUtf8(raws[i]);
                    if (i + 1 < n.list.size()) {
                        out_ += "${";
                        exprInner(*n.list[i + 1]);
                        out_ += "}";
                    }
                }
                out_ += '`';
                return;
            }
            if (callee.parenthesized) {
                // `(a?.b)()`: the parentheses end the chain, so they stay.
                put("(");
                exprInner(callee);
                put(")");
            } else {
                expr(callee, kCall);
            }
            if (n.optional)
                put("?.");
            args(n.list);
            return;
        }
        case NK::NewExpr:
            put("new ");
            if (precOf(*n.a) < kCall || callInChain(*n.a) || n.a->kind == NK::NewExpr) {
                put("(");
                exprInner(*n.a);
                put(")");
            } else {
                exprInner(*n.a);
            }
            args(n.list);
            return;
        case NK::Member: {
            if (!defines_.empty() && defined(n))
                return;
            const Node& object = *n.a;
            if (object.kind == NK::Identifier && object.text == u"%module" && moduleForm_ && !n.computed && n.text == u"meta") {
                put("import.meta");
                return;
            }
            if (object.kind == NK::NumberLit || object.parenthesized) {
                put("(");
                exprInner(object);
                put(")");
            } else if (TranspileResult::ImportUse* use = n.computed ? nullptr : importUseOf(object)) {
                // `binding.name`: a read of that one property.
                std::string read = toUtf8(n.text);
                notePartImport(use, &read);
                if (std::find(use->names.begin(), use->names.end(), read) == use->names.end())
                    use->names.push_back(std::move(read));
                reference(object, false);
            } else {
                expr(object, kCall);
            }
            if (n.computed && n.b && n.b->kind == NK::Identifier && n.b->isPrivate) {
                put(n.optional ? "?." : ".");
                put(toUtf8(n.b->text));
                return;
            }
            if (n.computed) {
                if (n.optional)
                    put("?.");
                put("[");
                const bool saved = noIn_, savedTarget = target_;
                noIn_ = false;
                target_ = false;  // the key is a value
                expr(*n.b, kSeq);
                noIn_ = saved;
                target_ = savedTarget;
                put("]");
                return;
            }
            put(n.optional ? "?." : ".");
            put(toUtf8(n.text));
            return;
        }
        case NK::Sequence:
            for (std::size_t i = 0; i < n.list.size(); ++i) {
                if (i > 0) {
                    put(",");
                    sp();
                }
                expr(*n.list[i], kAssign);
            }
            return;
        case NK::Spread:
            put("...");
            expr(*n.a, kAssign);
            return;
        case NK::Yield:
            put(n.prefix ? "yield*" : "yield");
            if (n.a) {
                if (!n.prefix)
                    out_ += ' ';
                else
                    sp();
                expr(*n.a, kAssign);
            }
            return;
        case NK::Await:
            put("await ");
            expr(*n.a, kUnary);
            return;
        case NK::AsExpr:
        case NK::NonNull: exprInner(*n.a); return;
        case NK::ArrayPattern:
        case NK::ObjectPattern:
        case NK::AssignPattern:
        case NK::RestElement: pattern(n); return;
        case NK::Hole: return;
        default: put("undefined"); return;
    }
}

void Printer::pattern(const Node& n)
{
    switch (n.kind) {
        case NK::Identifier:
            noteTop(n.text);
            name(n.text);
            return;
        case NK::Member: expr(n, kCall); return;
        case NK::ArrayPattern:
            put("[");
            for (std::size_t i = 0; i < n.list.size(); ++i) {
                if (i > 0) {
                    put(",");
                    if (n.list[i]->kind != NK::Hole)
                        sp();
                }
                if (n.list[i]->kind != NK::Hole)
                    pattern(*n.list[i]);
            }
            if (!n.list.empty() && n.list.back()->kind == NK::Hole)
                put(",");
            put("]");
            return;
        case NK::ObjectPattern:
            put("{");
            for (std::size_t i = 0; i < n.list.size(); ++i) {
                const Node& p = *n.list[i];
                if (i > 0)
                    put(",");
                sp();
                if (p.kind == NK::RestElement) {
                    pattern(p);
                    continue;
                }
                const Node* target = p.b.get();
                const Node* bare = target && target->kind == NK::AssignPattern ? target->a.get() : target;
                if (!p.computed && bare && bare->kind == NK::Identifier && bare->text == p.text && isIdentifierName(p.text)) {
                    pattern(*target);
                    continue;
                }
                key(p.a.get(), p.computed, p.text);
                put(":");
                sp();
                pattern(*target);
            }
            if (!n.list.empty())
                sp();
            put("}");
            return;
        case NK::AssignPattern: {
            pattern(*n.a);
            sp();
            put("=");
            sp();
            const bool saved = target_;
            target_ = false;  // the default is a value
            expr(*n.b, kAssign);
            target_ = saved;
            return;
        }
        case NK::RestElement:
            put("...");
            pattern(*n.a);
            return;
        case NK::Hole: return;
        default: expr(n, kCall); return;
    }
}

// ------------------------------------------------------------ modules ---

/// An expression that only makes a value: it runs no code of the program and cannot throw.
bool Printer::pureExpr(const Node& n) const
{
    switch (n.kind) {
        case NK::NumberLit:
        case NK::StringLit:
        case NK::BoolLit:
        case NK::NullLit:
        case NK::BigIntLit:
        case NK::RegExpLit:
        case NK::FunctionExpr:
        case NK::ArrowExpr: return true;
        case NK::TemplateLit: return n.list.empty();
        case NK::ClassExpr: return pureClass(n);
        case NK::Identifier:
            // A binding of the module, or a global that is always there.
            if (moduleBinding(n.text))
                return true;
            for (const char16_t* global : {u"undefined", u"NaN", u"Infinity", u"Object", u"Function", u"Array", u"Error", u"TypeError",
                                           u"RangeError", u"SyntaxError", u"ReferenceError", u"EvalError", u"URIError", u"Symbol",
                                           u"Promise", u"Map", u"Set", u"WeakMap", u"WeakSet", u"RegExp", u"Date", u"Number",
                                           u"String", u"Boolean", u"Math", u"JSON", u"Reflect", u"Proxy", u"globalThis"})
                if (n.text == global)
                    return true;
            return false;
        case NK::Unary:
            if (n.op == Tok::TypeOf)
                return n.a && (n.a->kind == NK::Identifier || pureExpr(*n.a));
            return (n.op == Tok::Bang || n.op == Tok::Minus || n.op == Tok::Plus || n.op == Tok::Tilde || n.op == Tok::Void) && n.a &&
                   (n.a->kind == NK::NumberLit || n.a->kind == NK::StringLit || n.a->kind == NK::BoolLit || n.a->kind == NK::NullLit);
        case NK::Binary: return (n.op == Tok::EqEqEq || n.op == Tok::NotEqEq) && pureExpr(*n.a) && pureExpr(*n.b);
        case NK::Logical: return pureExpr(*n.a) && pureExpr(*n.b);
        case NK::Conditional: return pureExpr(*n.a) && pureExpr(*n.b) && pureExpr(*n.c);
        case NK::Member:
            // A property of a global of the language: `Object.create`, `Symbol.iterator`.
            return !n.computed && !n.optional && n.a && n.a->kind == NK::Identifier && !tracked_.count(n.a->text) &&
                   pureExpr(*n.a);
        case NK::Call:
        case NK::NewExpr:
            // Written after `/* @__PURE__ */`: only its arguments can have an effect.
            if (!n.pureCall)
                return false;
            for (const NodePtr& a : n.list)
                if (!a || !pureExpr(*a))
                    return false;
            return true;
        case NK::ArrayLit:
            for (const NodePtr& e : n.list)
                if (e && e->kind != NK::Hole && !pureExpr(*e))
                    return false;
            return true;
        case NK::ObjectLit:
            for (const NodePtr& e : n.list) {
                if (!e || e->kind != NK::Property || e->computed || e->setsProto || e->propKind == PropKind::Spread)
                    return false;
                if (e->propKind == PropKind::Init && (!e->b || !pureExpr(*e->b)))
                    return false;
            }
            return true;
        default: return false;
    }
}

/// A class whose making runs no code: no static block, no computed key, no static field with an effect, no decorator.
bool Printer::pureClass(const Node& c) const
{
    if (c.d || (c.a && !(c.a->kind == NK::Identifier && pureExpr(*c.a))))
        return false;
    for (const NodePtr& m : c.list) {
        if (!m || m->declared)
            continue;
        if (m->computed || m->d)
            return false;
        if (m->kind == NK::MethodDef)
            continue;
        if (m->kind != NK::FieldDef || (m->isStatic && m->b && !pureExpr(*m->b)))
            return false;
    }
    return true;
}

/// A statement that only declares names: `declares` gets their numbers.
bool Printer::pureStatement(const Node& s, std::vector<std::uint32_t>& declares) const
{
    const auto declare = [&](const String& name) {
        const auto it = tracked_.find(name);
        if (it == tracked_.end() || it->second < 0)
            return false;
        declares.push_back(std::uint32_t(it->second));
        return true;
    };
    switch (s.kind) {
        case NK::FunctionDecl: return s.declared || !s.a || !s.a->d || declare(s.text);
        case NK::ClassDecl: return s.declared || (s.a && pureClass(*s.a) && declare(s.text));
        case NK::VarDecl:
            if (s.declared)
                return true;
            for (const NodePtr& d : s.list) {
                if (!d)
                    continue;
                if (!d->a || d->a->kind != NK::Identifier || (d->b && !pureExpr(*d->b)) || !declare(d->a->text))
                    return false;
            }
            return true;
        default: return false;
    }
}

/// The body of an ES module's function, with `TranspileResult::parts`.
void Printer::moduleParts(const Node& body)
{
    {
        std::vector<const String*> names;
        varNames(body, names);
        lexicalNames(body.list, names);
        std::int32_t count = 0;
        for (const String* n : names) {
            std::int32_t& number = tracked_.emplace(*n, -1).first->second;
            if (number < 0)
                number = count++;
        }
        readBy_.assign(std::size_t(count), 0);
        result_.topLevelNames = std::uint32_t(count);
    }
    using Part = TranspileResult::Part;
    std::uint32_t at = 0;  // where the part being printed starts
    const auto close = [&](Part&& part) {
        part.begin = at;
        part.end = at = std::uint32_t(out_.size());
        part_ = nullptr;
        result_.parts.push_back(std::move(part));
    };
    put("{");
    ++indent_;
    bool any = false;
    for (std::size_t i = 0; i < body.list.size(); ++i) {
        const Node* s = body.list[i].get();
        if (!s || s->kind == NK::Empty)
            continue;
        any = true;
        if (i == 0) {  // "use strict", in the head
            nl();
            statement(*s, true);
            continue;
        }
        // `%module.export([name, () => local, ...])`: an entry is a part.
        const Node* call = s->kind == NK::ExprStatement && s->a && s->a->kind == NK::Call ? s->a.get() : nullptr;
        if (i == 1 && call && call->a->kind == NK::Member && call->a->a->kind == NK::Identifier && call->a->a->text == u"%module" &&
            call->a->text == u"export" && call->list.size() == 1 && call->list[0]->kind == NK::ArrayLit) {
            nl();
            expr(*call->a, kCall);
            put("([");
            close(Part{});
            const NodeList& entries = call->list[0]->list;
            for (std::size_t k = 0; k + 1 < entries.size(); k += 2) {
                Part part;
                part.kind = Part::Kind::Export;
                part.names = std::uint32_t(result_.partNames.size());
                const std::string exported = toUtf8(entries[k]->text);
                for (std::size_t e = 0; e < result_.info.exports.size(); ++e)
                    if (result_.info.exports[e].request == ModuleInfo::kLocal && result_.info.exports[e].name == exported)
                        part.exported = std::uint32_t(e);
                part_ = &part;
                if (k > 0)
                    sp();
                stringLiteral(entries[k]->text);
                put(",");
                sp();
                expr(*entries[k + 1], kAssign);
                put(",");  // (after the last one too: the entries before it may be left out)
                close(std::move(part));
            }
            put("]);");
            close(Part{});
            continue;
        }
        if (at != out_.size())
            close(Part{});
        Part part;
        part.names = std::uint32_t(result_.partNames.size());
        part.kind = pureStatement(*s, result_.partNames) ? Part::Kind::Declaration : Part::Kind::Effect;
        if (part.kind == Part::Kind::Effect)
            result_.partNames.resize(part.names);
        part.declares = std::uint32_t(result_.partNames.size()) - part.names;
        // `export default binding;` is `%default = binding`.
        if (part.kind == Part::Kind::Declaration && s->kind == NK::VarDecl && s->list.size() == 1 && s->list[0]->b &&
            s->list[0]->a->text == u"%default") {
            if (const TranspileResult::ImportUse* use = importUseOf(*s->list[0]->b)) {
                part.alias = std::int32_t(use - result_.importUses.data());
                aliasInit_ = s->list[0]->b.get();
            }
        }
        part_ = &part;
        nl();
        statement(*s, true);
        // (A part that is left out takes its end with it: each one ends its own statement.)
        if (min_ && !out_.empty() && out_.back() != ';' && out_.back() != '}')
            out_ += ';';
        close(std::move(part));
    }
    --indent_;
    if (any)
        nl();
    put("}");
    close(Part{});
}

void Printer::module(const Node& program, const ModuleSyntax& syntax)
{
    const Node& fn = *program.list[0]->a;
    const Node& body = *fn.d;
    const bool isModule = syntax.hasModuleSyntax;
    tracked_.emplace(internal::ascii("require"), -1);
    const auto addRoot = [&](const std::string& name) {
        const String root = internal::fromUtf8(name.substr(0, name.find('.')));
        defineRoots_.insert(root);
        tracked_.emplace(root, -1);
    };
    for (const auto& [name, text] : options_.defines) {
        defines_[name] = text;
        addRoot(name);
    }
    for (const std::string& name : options_.drop)
        addRoot(name);
    if (!defineRoots_.empty()) {
        // What the module's own top level declares hides a define of that name, as an inner declaration does.
        std::vector<const String*> names;
        for (const NodePtr& p : fn.list)
            if (p)
                patternNames(*p, names);
        varNames(body, names);
        lexicalNames(body.list, names);
        for (const String* n : names)
            moduleLocals_.insert(*n);
    }

    if (options_.form == TranspileOptions::Form::Function) {
        for (const NodePtr& p : fn.list) {
            if (p->importBinding && !p->extra().strs.empty()) {
                imports_.emplace(p->text, p->extra().strs[0]);
                tracked_.emplace(p->text, -1);
            }
        }
        // The import bindings are the parameters after `%module`, in the order of `syntax.imports`.
        if (isModule && fn.list.size() == syntax.imports.size() + 1) {
            result_.importUses.resize(syntax.imports.size());
            for (std::size_t i = 0; i < syntax.imports.size(); ++i) {
                bindings_.emplace(fn.list[i + 1]->text, i);
                tracked_.emplace(fn.list[i + 1]->text, -1);
            }        }
        if (fn.isAsync)
            put("async ");
        put("function");
        params(fn.list);
        sp();
        // (A module that names a script parameter has its code in an inner function, and ends in a `return`.)
        if (isModule && !bindings_.empty() == !syntax.imports.empty() && !body.list.empty() && body.list.back() &&
            body.list.back()->kind != NK::ReturnStmt)
            moduleParts(body);
        else
            block(body, true);
        return;
    }

    // An ES module again.
    moduleForm_ = true;
    if (!isModule) {
        for (const NodePtr& s : body.list) {
            if (!s || s->kind == NK::Empty)
                continue;
            statement(*s, true);
            nl();
        }
        return;
    }
    auto quoted = [](const String& s) {
        std::string q = "\"";
        escapeInto(q, s, '"');
        return q + "\"";
    };
    auto exportName = [&](const String& s) { return isIdentifierName(s) ? toUtf8(s) : quoted(s); };
    auto attributes = [&](const ModuleSyntax::Request& r) {
        return r.type.empty() ? std::string() : std::string(min_ ? "with{type:" : " with { type: ") + quoted(r.type) + (min_ ? "}" : " }");
    };
    // Imports, by request, in the order of the requests.
    for (std::uint32_t r = 0; r < syntax.requests.size(); ++r) {
        std::string def, star;
        std::vector<std::string> named;
        for (const ModuleSyntax::Import& i : syntax.imports) {
            if (i.request != r)
                continue;
            std::string local = i.local[0] == u'%' ? "__$" + toUtf8(i.local.substr(1)) : toUtf8(i.local);
            if (i.imported == u"*")
                star = local;
            else if (i.imported == u"default" && def.empty())
                def = local;
            else
                named.push_back(exportName(i.imported) == local ? local : exportName(i.imported) + " as " + local);
        }
        bool reexported = false;
        for (const ModuleSyntax::IndirectExport& e : syntax.indirect)
            reexported |= e.request == r;
        for (std::uint32_t s : syntax.stars)
            reexported |= s == r;
        if (def.empty() && star.empty() && named.empty()) {
            if (!reexported) {
                put("import " + quoted(syntax.requests[r].specifier) + attributes(syntax.requests[r]) + ";");
                nl();
            }
            continue;
        }
        std::string clause = def;
        if (!star.empty())
            clause += (clause.empty() ? "" : ", ") + std::string("* as ") + star;
        if (!named.empty()) {
            std::string list;
            for (const std::string& n : named)
                list += (list.empty() ? "" : ", ") + n;
            if (!star.empty()) {
                // `import d, * as ns, { a }` is not a form: the names in a second declaration.
                put("import " + clause + " from " + quoted(syntax.requests[r].specifier) + attributes(syntax.requests[r]) + ";");
                nl();
                clause.clear();
            }
            clause += (clause.empty() ? "" : ", ") + std::string("{ ") + list + " }";
        }
        put("import " + clause + " from " + quoted(syntax.requests[r].specifier) + attributes(syntax.requests[r]) + ";");
        nl();
    }
    // The body without the parser's "use strict" and its `%module.export(...)` call.
    std::size_t from = 1;
    if (!syntax.locals.empty())
        ++from;
    std::vector<const ModuleSyntax::LocalExport*> rest;
    for (const ModuleSyntax::LocalExport& e : syntax.locals)
        rest.push_back(&e);
    for (std::size_t i = from; i < body.list.size(); ++i) {
        const Node* s = body.list[i].get();
        if (!s || s->kind == NK::Empty)
            continue;
        const bool isDefault = (s->kind == NK::FunctionDecl || s->kind == NK::ClassDecl) ? s->text == u"%default"
            : s->kind == NK::VarDecl && s->list.size() == 1 && s->list[0]->a && s->list[0]->a->kind == NK::Identifier &&
                s->list[0]->a->text == u"%default";
        if (isDefault) {
            rest.erase(std::remove_if(rest.begin(), rest.end(), [](const ModuleSyntax::LocalExport* e) { return e->local == u"%default"; }), rest.end());
            put("export default ");
            if (s->kind == NK::FunctionDecl)
                function(*s->a, StringView(), true);
            else if (s->kind == NK::ClassDecl)
                cls(*s->a, StringView());
            else {
                const std::size_t start = out_.size();
                expr(*s->list[0]->b, kAssign);
                const std::string_view text = std::string_view(out_).substr(start);
                if (text.rfind("function", 0) == 0 || text.rfind("class", 0) == 0 || text.rfind("async function", 0) == 0) {
                    out_.insert(start, "(");
                    out_ += ')';
                }
                put(";");
            }
            nl();
            continue;
        }
        statement(*s, true);
        nl();
    }
    if (!rest.empty()) {
        std::string list;
        for (const ModuleSyntax::LocalExport* e : rest) {
            const std::string local = e->local[0] == u'%' ? "__$" + toUtf8(e->local.substr(1)) : toUtf8(e->local);
            const std::string exported = exportName(e->exported);
            list += (list.empty() ? "" : ", ") + (local == exported ? local : local + " as " + exported);
        }
        put("export { " + list + " };");
        nl();
    }
    for (const ModuleSyntax::IndirectExport& e : syntax.indirect) {
        const std::string tail = " from " + quoted(syntax.requests[e.request].specifier) + attributes(syntax.requests[e.request]) + ";";
        if (e.imported == u"*")
            put("export * as " + exportName(e.exported) + tail);
        else
            put("export { " + (e.imported == e.exported ? exportName(e.imported) : exportName(e.imported) + " as " + exportName(e.exported)) + " }" + tail);
        nl();
    }
    for (std::uint32_t s : syntax.stars) {
        put("export * from " + quoted(syntax.requests[s].specifier) + attributes(syntax.requests[s]) + ";");
        nl();
    }
}

/// From this size of source the tree is freed apart (see transpile): below it a thread costs more than it saves.
constexpr std::size_t kFreeApartBytes = std::size_t(512) << 10;

/// The parameters of a script's function `fn` whose names its top level declares with `let`, `const` or `class` get names that no code
/// reads: the source is one that runs as a module, where they are free.
void giveWay(Node& fn)
{
    std::vector<const String*> names;
    for (const NodePtr& s : fn.d->list) {
        if (s->kind == NK::ClassDecl)
            names.push_back(&s->text.str());
        else if (s->kind == NK::VarDecl && s->varKind != VarKind::Var)
            for (const NodePtr& d : s->list)
                if (d->a)
                    patternNames(*d->a, names);
    }
    for (const NodePtr& p : fn.list)
        if (std::any_of(names.begin(), names.end(), [&](const String* name) { return *name == p->text.str(); }))
            p->text = internal::ascii("%own_") + p->text.str();
}

/// `owned`, when given, is the text that `source` views: it is freed once it is parsed.
TranspileResult transpileSource(std::string_view source, std::string* owned, std::string_view name, const TranspileOptions& options)
{
#if !SCRIPT_LANG_TYPESCRIPT
    if (options.typescript)
        throw Error(ErrorCode::InvalidOperation, "this build of the engine has no TypeScript");
#endif
    const std::size_t bytes = source.size();
    const bool large = bytes >= kFreeApartBytes;
    ModuleSyntax syntax;
    std::optional<TreeMemory> memory(std::in_place);
    memory->large(large);
    NodePtr tree;
    const auto parse = [&](std::string_view text) {
        syntax = ModuleSyntax();
        Parser parser(text, std::string(name), options.typescript);
        parser.skipRegExpChecks();
        if (!options.fixedExports)
            parser.skipFixedExports();
        if (options.dropUnreadImports)
            parser.dropUnreadImports(*options.dropUnreadImports);
        std::vector<String> params;
        if (options.form == TranspileOptions::Form::Function)
            for (const std::string& p : options.scriptParams)
                params.push_back(internal::fromUtf8(p));
        internal::payload_cache::treeArena(true);
        try {
            tree = parser.parseModule(syntax, params);
        } catch (...) {
            internal::payload_cache::treeArena(false);
            throw;
        }
        internal::payload_cache::treeArena(false);
    };
#if SCRIPT_TYPECHECK
    // The parser knows the common type syntax. A source with other type syntax goes without its types.
    std::optional<std::string> decorated;
    if (options.typescript && internal::tsc::legacyDecorators(source))
        decorated = internal::tsc::eraseTypes(source, name);
    try {
        parse(decorated ? *decorated : source);
    } catch (const Error& e) {
        const std::optional<std::string> plain = options.typescript && !decorated && e.code() == ErrorCode::SyntaxError
                                                     ? internal::tsc::eraseTypes(source, name)
                                                     : std::nullopt;
        if (!plain)
            throw;
        parse(*plain);
    }
#else
    parse(source);
#endif
    // The tree has its own copies of the names and the literals: the printer does not read the source.
    if (owned)
        std::string().swap(*owned);
#if SCRIPT_LANG_TYPESCRIPT
    if (options.typescript)
        erase(*tree);
#endif
    if (!syntax.hasModuleSyntax && !options.scriptParams.empty())
        giveWay(*tree->list[0]->a);
    TranspileResult result;
    ModuleInfo& info = result.info;
    for (const ModuleSyntax::Request& r : syntax.requests)
        info.requests.push_back(ModuleInfo::Request{toUtf8(r.specifier), toUtf8(r.type), toUtf8(r.phase)});
    for (const ModuleSyntax::Import& i : syntax.imports)
        info.imports.push_back(ModuleInfo::Import{i.request, toUtf8(i.imported)});
    for (const ModuleSyntax::LocalExport& e : syntax.locals)
        info.exports.push_back(ModuleInfo::Export{toUtf8(e.exported), ModuleInfo::kLocal, std::string(), e.fixed});
    for (const ModuleSyntax::IndirectExport& e : syntax.indirect)
        info.exports.push_back(ModuleInfo::Export{toUtf8(e.exported), e.request, toUtf8(e.imported), false});
    info.starExports = syntax.stars;
    info.isModule = syntax.hasModuleSyntax;
    info.isAsync = syntax.topLevelAwait;

    Printer printer(options, result);
    printer.reserve(bytes);
    printer.module(*tree, syntax);
    printer.finishRequires();
    result.code = printer.take();
    if (!options.minify && (result.code.empty() || result.code.back() != '\n'))
        result.code += '\n';
    if (printer.evalSeen())
        result.parts.clear();  // what `eval` reads is not known
    if (!result.parts.empty())
        result.parts.back().end = std::uint32_t(result.code.size());
    // What the tree of a large source held goes back to the system on a thread of its own: the caller has what it asked for.
    if (large) {
        memory.reset();
        std::thread([] {
#if defined(__linux__)
            // Only when no other thread wants the core: on a machine of one core the caller goes on first.
            sched_param idle{};
            ::pthread_setschedparam(::pthread_self(), SCHED_IDLE, &idle);
#endif
            // Now, not at the next compile or collection: its blocks (the pool keeps some mapped for the next tree, without
            // their pages) and what the allocator holds free.
            internal::compilePool().trim();
#if defined(__GLIBC__)
            ::malloc_trim(0);
#endif
        }).detach();
    }
    return result;
}

}  // namespace

namespace {

/// Puts each node of `replaced` in `at` and below it in place: the expression its text is, at the node's own line.
void replaceNodes(NodePtr& at, std::unordered_map<const Node*, std::string>& replaced)
{
    for (NodePtr* p = &at; *p; p = &(*p)->a) {
        if (const auto it = replaced.find(p->get()); it != replaced.end()) {
            NodePtr program = Parser("(" + it->second + ")", "define", false).parseProgram();
            if (program->list.size() != 1 || program->list[0]->kind != NK::ExprStatement)
                throw Error(ErrorCode::SyntaxError, "a define is one expression: " + it->second);
            NodePtr value = std::move(program->list[0]->a);
            const std::uint32_t line = (*p)->line, col = (*p)->col;
            for (Node* n = value.get(); n; n = n->a.get()) {
                n->line = line;
                n->col = col;
            }
            *p = std::move(value);
            return;
        }
        for (NodePtr* child : {&(*p)->b, &(*p)->c, &(*p)->d})
            if (*child)
                replaceNodes(*child, replaced);
        for (NodePtr& child : (*p)->list)
            if (child)
                replaceNodes(child, replaced);
    }
}

}  // namespace

bool internal::ecmascript::replaceInTree(NodePtr& tree, const ModuleSyntax& syntax, std::string_view source, const SourceReplacements& what)
{
    const auto named = [&](const std::string& name) { return source.find(name.substr(0, name.find('.'))) != std::string_view::npos; };
    TranspileOptions options;
    for (const auto& d : what.defines)
        if (named(d.first))
            options.defines.push_back(d);
    for (const std::string& d : what.drop)
        if (named(d))
            options.drop.push_back(d);
    if (options.defines.empty() && options.drop.empty())
        return false;
    // The printer knows which names are locals: it prints the module, and says what it would have replaced.
    std::unordered_map<const Node*, std::string> replaced;
    TranspileResult unused;
    Printer printer(options, unused);
    printer.replaced = &replaced;
    printer.module(*tree, syntax);
    if (replaced.empty())
        return false;
    replaceNodes(tree, replaced);
    return true;
}

TranspileResult transpile(std::string_view source, std::string_view name, const TranspileOptions& options)
{
    return transpileSource(source, nullptr, name, options);
}

TranspileResult transpileOwned(std::string source, std::string_view name, const TranspileOptions& options)
{
    return transpileSource(source, &source, name, options);
}

}  // namespace script
