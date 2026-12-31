// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Recursive-descent parser.

#include <algorithm>
#include <cctype>
#include <cstring>
#include <string>
#include <vector>
#include <utility>

#include "base/utf16.hpp"
#include "script/internal/ecmascript/parser.hpp"
#include "script/internal/ecmascript/function_texts.hpp"
#include "script/internal/ecmascript/bigint.hpp"
#include "script/internal/ecmascript/numconv.hpp"
#include "script/internal/ecmascript/operators.hpp"
#include "script/internal/ecmascript/preparser.hpp"
#include "script/internal/ecmascript/skim_ahead.hpp"
#include "script/internal/ecmascript/regexp.hpp"
#include "script/internal/stack_guard.hpp"

namespace script {
namespace internal {
namespace ecmascript {

namespace {

/// A `/` right after one of these is division; anywhere else it starts a
/// regular expression literal.
bool operandJustEnded(Tok t) noexcept
{
    switch (t) {
        case Tok::Identifier:
        case Tok::Number:
        case Tok::BigIntLit:
        case Tok::StringLit:
        case Tok::Template:
        case Tok::Regex:
        case Tok::RParen:
        case Tok::RBracket:
        case Tok::RBrace:
        case Tok::This:
        case Tok::Super:
        case Tok::True:
        case Tok::False:
        case Tok::Null:
        case Tok::PlusPlus:
        case Tok::MinusMinus: return true;
        default: return false;
    }
}

/// Where `as` and `satisfies` sit: with the relational operators.
constexpr int kRelationalPrecedence = 8;

/// Tokens that can never appear inside a type argument list. Meeting one means
/// the `<` that started the scan was a less-than after all.
bool typeTokenRejected(Tok t) noexcept
{
    switch (t) {
        case Tok::Plus:
        case Tok::Star:
        case Tok::Slash:
        case Tok::Percent:
        case Tok::StarStar:
        case Tok::PlusPlus:
        case Tok::MinusMinus:
        case Tok::AndAnd:
        case Tok::OrOr:
        case Tok::QuestionQuestion:
        case Tok::EqEq:
        case Tok::NotEq:
        case Tok::EqEqEq:
        case Tok::NotEqEq:
        case Tok::Le:
        case Tok::Ge:
        case Tok::Bang:
        case Tok::Tilde:
        case Tok::Caret:
        case Tok::Regex:
        case Tok::Template: return true;
        default: return false;
    }
}

/// Scan a probe lexer from just past a `<` to the matching `>`. Brackets are
/// tracked so that `<T extends (a: number) => void>` stays balanced, and `>>`
/// and `>>>` close two and three levels because that is how the lexer hands
/// nested generics over.
bool scanPastAngles(Lexer& probe)
{
    int angle = 1;
    int bracket = 0;
    for (int guard = 0; guard < 4096; ++guard) {
        const Token t = probe.next(false);
        switch (t.type) {
            case Tok::LParen:
            case Tok::LBracket:
            case Tok::LBrace: ++bracket; continue;
            case Tok::RParen:
            case Tok::RBracket:
            case Tok::RBrace:
                if (--bracket < 0)
                    return false;
                continue;
            case Tok::Eof:
            case Tok::Slash:
            case Tok::SlashAssign:  // (a quotient or a regular expression: no type has one, and what is behind may be no tokens)
            case Tok::Semicolon: return false;
            default: break;
        }
        if (bracket > 0)
            continue;
        switch (t.type) {
            case Tok::Lt: ++angle; break;
            case Tok::Gt:
                if (--angle == 0)
                    return true;
                break;
            case Tok::Shr:
                angle -= 2;
                if (angle <= 0)
                    return angle == 0;
                break;
            case Tok::UShr:
                angle -= 3;
                if (angle <= 0)
                    return angle == 0;
                break;
            default:
                if (typeTokenRejected(t.type))
                    return false;
                break;
        }
    }
    return false;
}

/// Skip over a type on a probe lexer and report the token that ended it. Used
/// to tell `(a): T => ...` from a parenthesised expression.
Tok scanPastType(Lexer& probe)
{
    int depth = 0;
    for (int guard = 0; guard < 4096; ++guard) {
        const Token t = probe.next(false);
        if (t.type == Tok::Eof || t.type == Tok::Slash || t.type == Tok::SlashAssign)
            return Tok::Eof;
        switch (t.type) {
            case Tok::LParen:
            case Tok::LBracket:
            case Tok::LBrace:
            case Tok::Lt: ++depth; break;
            case Tok::RParen:
            case Tok::RBracket:
            case Tok::RBrace:
            case Tok::Gt:
                if (depth == 0)
                    return t.type;
                --depth;
                break;
            case Tok::Shr:
                depth -= 2;
                if (depth < 0)
                    return t.type;
                break;
            case Tok::Arrow:
            case Tok::Comma:
            case Tok::Semicolon:
            case Tok::Assign:
            case Tok::Colon:
                if (depth == 0)
                    return t.type;
                break;
            default: break;
        }
    }
    return Tok::Eof;
}

}  // namespace

Parser::Parser(std::string_view source, std::string sourceName, bool typescript)
    : TokenReader(Lexer(source, name_)), name_(std::move(sourceName)), source_(source),
      typescript_(typescript)
{
    dropUnread_ = typescript;
    legacyDecorators_ = typescript && source.find("/* @experimentalDecorators ") != std::string_view::npos;
    lookaheadLimit_ = 32 * source.size() + 100000;
    configureJsx();
    lexNext(false);
}

void Parser::advance()
{
    prevEnd_ = cur_.end;
    lexNext(false);
}

bool Parser::eat(Tok t)
{
    if (cur_.type != t)
        return false;
    advance();
    return true;
}

void Parser::expect(Tok t, const char* what)
{
    if (cur_.type != t)
        fail(std::string("expected ") + what + " but found " + tokenName(cur_.type));
    advance();
}

void Parser::fail(const std::string& message) const
{
    Lexer::fail(name_, cur_.line, message);
}

void Parser::closeAngle()
{
    switch (cur_.type) {
        case Tok::Gt: advance(); return;
        case Tok::Shr: cur_.type = Tok::Gt; return;
        case Tok::UShr: cur_.type = Tok::Shr; return;
        case Tok::Ge: cur_.type = Tok::Assign; return;
        default: fail(std::string("expected '>' but found ") + tokenName(cur_.type));
    }
}

bool Parser::identifierLike(Tok t) noexcept
{
    switch (t) {
        case Tok::Identifier:
        case Tok::Of:
        case Tok::Get:
        case Tok::Set:
        case Tok::Static:
        case Tok::Async:
        case Tok::Await:
        case Tok::Let:
        case Tok::Yield:
        // Every TypeScript keyword but `enum` is contextual, so each one is
        // still a legal variable, parameter or property name.
        case Tok::Interface:
        case Tok::Type:
        case Tok::Implements:
        case Tok::Declare:
        case Tok::Namespace:
        case Tok::Abstract:
        case Tok::Readonly:
        case Tok::KeyOf:
        case Tok::As:
        case Tok::Satisfies:
        case Tok::Is:
        case Tok::Public:
        case Tok::Private:
        case Tok::Protected:
        case Tok::Override:
        case Tok::Export: return true;
        default: return false;
    }
}

/// `type`, `interface` and friends open a declaration only when the next token
/// could be the name being declared. Everywhere else they are just names.
bool Parser::startsDeclaration(Tok keyword)
{
    if (!typescript_ || cur_.type != keyword)
        return false;
    const Token after = peek();
    switch (keyword) {
        case Tok::Declare:
        case Tok::Export:
            switch (after.type) {
                case Tok::Var:
                case Tok::Let:
                case Tok::Const:
                case Tok::Function:
                case Tok::Class:
                case Tok::Enum:
                case Tok::Abstract:
                case Tok::Namespace:
                case Tok::Interface:
                case Tok::Type: return !after.newlineBefore;
                case Tok::Declare: return keyword == Tok::Export && !after.newlineBefore;
                case Tok::Identifier: return keyword == Tok::Export && after.text == u"import";
                default: return false;
            }
        case Tok::Abstract: return after.type == Tok::Class && !after.newlineBefore;
        default: return identifierLike(after.type) && !after.newlineBefore;
    }
}

/// `module X {`, the old way to write `namespace X {`.
bool Parser::oldNamespaceAhead()
{
    if (!typescript_ || !at(Tok::Identifier) || cur_.text != u"module")
        return false;
    const Token name = peek();
    Lexer probe = ahead_;
    if (!identifierLike(name.type) || name.newlineBefore)
        return false;
    const Tok after = probe.next(false).type;
    return after == Tok::LBrace || after == Tok::Dot;
}

NameRef Parser::propertyName()
{
    if (cur_.type == Tok::StringLit || cur_.type == Tok::Number || !cur_.text.empty()) {
        NameRef name = cur_.text;
        if (cur_.type == Tok::Number)
            name = numberToString(cur_.number);
        else if (cur_.type == Tok::BigIntLit)
            name = bigint::literalToDecimal(cur_.text);
        else if (cur_.type == Tok::StringLit)
            name = cur_.text.str();
        advance();
        return name;
    }
    fail("expected a property name");
}

void Parser::semicolon()
{
    if (eat(Tok::Semicolon))
        return;
    if (at(Tok::RBrace) || at(Tok::Eof) || cur_.newlineBefore)
        return;
    fail(std::string("expected ';' but found ") + tokenName(cur_.type));
}

// ------------------------------------------------------------- program ---

NodePtr Parser::parseProgram()
{
    NodePtr program = makeNode(NK::Program, 1);
    while (!at(Tok::Eof))
        program->list.push_back(statement());
    checkPatternOnly();
    if (jsxUsed_ && jsx_.automatic)
        fail("JSX with the automatic runtime needs a module (or the pragma @jsxRuntime classic)");
    return program;
}

// --------------------------------------------------------------- modules ---

namespace {

NodePtr identifier(const String& name, std::uint32_t line)
{
    NodePtr n = makeNode(NK::Identifier, line);
    n->text = name;
    return n;
}

NodePtr stringLiteral(const String& text, std::uint32_t line)
{
    NodePtr n = makeNode(NK::StringLit, line);
    n->text = text;
    return n;
}

/// The names a declaration binds: of a variable statement's patterns, a function's, a class's, an enum's or a namespace's.
void boundNames(const Node& n, Vec<String>& out)
{
    switch (n.kind) {
        case NK::Identifier: out.push_back(n.text); break;
        case NK::VarDecl:
            for (const NodePtr& d : n.list)
                if (d && d->a)
                    boundNames(*d->a, out);
            break;
        case NK::ArrayPattern:
        case NK::ObjectPattern:
            for (const NodePtr& e : n.list)
                if (e)
                    boundNames(*e, out);
            break;
        case NK::Property:
            if (n.b)
                boundNames(*n.b, out);
            break;
        case NK::AssignPattern:
        case NK::RestElement:
            if (n.a)
                boundNames(*n.a, out);
            break;
        case NK::FunctionDecl:
        case NK::ClassDecl:
        case NK::EnumDecl:
        case NK::ModuleDecl:
            if (!n.declared && !n.text.empty())
                out.push_back(n.text);
            break;
        default: break;
    }
}

/// The names some code assigns to, wherever it is: a binding that is not among them never changes once it is set.
void assignedNames(const Node& n, Vec<String>& out)
{
    if ((n.kind == NK::Assign || n.kind == NK::Update || n.kind == NK::ForIn || n.kind == NK::ForOf) && n.a) {
        if (n.kind != NK::ForIn && n.kind != NK::ForOf)
            boundNames(*n.a, out);
        else if (n.a->kind != NK::VarDecl)
            boundNames(*n.a, out);
    }
    for (const NodePtr* child : {&n.a, &n.b, &n.c, &n.d})
        if (*child)
            assignedNames(**child, out);
    for (const NodePtr& child : n.list)
        if (child)
            assignedNames(*child, out);
}

}  // namespace

void Parser::checkModuleName(const String& name)
{
    for (std::size_t i = 0; i < name.size(); ++i) {
        const char16_t c = name[i];
        if (base::isHighSurrogate(c) && i + 1 < name.size() && base::isLowSurrogate(name[i + 1]))
            ++i;
        else if (c >= base::kFirstSurrogate && c <= base::kLastSurrogate)
            fail("a string that names an import or an export has no lone surrogate");
    }
}

/// The names that `var` declares in `n` and in the statements inside it, not in a function.
static void varNames(const Node& n, Vec<String>& out)
{
    switch (n.kind) {
        case NK::FunctionDecl: case NK::FunctionExpr: case NK::ArrowExpr: case NK::ClassDecl: case NK::ClassExpr:
            return;
        case NK::VarDecl:
            if (n.varKind == VarKind::Var)
                boundNames(n, out);
            break;
        default: break;
    }
    for (const NodePtr* child : {&n.a, &n.b, &n.c, &n.d})
        if (*child)
            varNames(**child, out);
    for (const NodePtr& child : n.list)
        if (child)
            varNames(*child, out);
}

void Parser::checkModuleNames(const ModuleSyntax& out, const NodeList& body)
{
    // A function at the top level of a module is declared as `let` declares: once, and no `var` has its name.
    Vec<String> functions, lexical, vars;
    for (const NodePtr& st : body) {
        if (!st)
            continue;
        if (st->kind == NK::FunctionDecl && !st->declared)
            functions.push_back(st->text);
        else if (st->kind == NK::ClassDecl || (st->kind == NK::VarDecl && st->varKind != VarKind::Var))
            boundNames(*st, lexical);
        else
            varNames(*st, vars);
    }
    for (std::size_t i = 0; i < functions.size(); ++i)
        if (std::find(functions.begin(), functions.begin() + std::ptrdiff_t(i), functions[i]) != functions.begin() + std::ptrdiff_t(i) ||
            std::find(vars.begin(), vars.end(), functions[i]) != vars.end())
            fail("Identifier '" + toUtf8(functions[i]) + "' has already been declared");
    // A name that is exported is declared in the module.
    for (const ModuleSyntax::LocalExport& e : out.locals) {
        const auto in = [&](const Vec<String>& names) { return std::find(names.begin(), names.end(), e.local) != names.end(); };
        bool imported = false;
        for (const ModuleSyntax::Import& i : out.imports)
            imported = imported || i.local == e.local;
        if (!imported && !in(functions) && !in(lexical) && !in(vars))
            fail("the export '" + toUtf8(e.local) + "' is not declared in the module");
    }
}

void Parser::dropImports(ModuleSyntax& out, const NodeList& body) const
{
    Vec<String> read;
    for (const ModuleSyntax::LocalExport& e : out.locals)
        read.push_back(e.local);
    Vec<const Node*> todo;
    if (dropUnread_)
        for (const NodePtr& st : body)
            todo.push_back(st.get());
    // (A name that something else declares counts too: the import then stays, which does no harm.)
    while (!todo.empty()) {
        const Node* n = todo.back();
        todo.pop_back();
        if (!n)
            continue;
        if (n->kind == NK::Identifier &&
            std::any_of(out.imports.begin(), out.imports.end(), [&](const ModuleSyntax::Import& i) { return i.local == n->text; }) &&
            std::find(read.begin(), read.end(), n->text) == read.end())
            read.push_back(n->text);
        for (const NodePtr* child : {&n->a, &n->b, &n->c, &n->d})
            todo.push_back(child->get());
        for (const NodePtr& child : n->list)
            todo.push_back(child.get());
    }
    if (dropUnread_)
        out.imports.erase(std::remove_if(out.imports.begin(), out.imports.end(),
                                         [&](const ModuleSyntax::Import& i) { return std::find(read.begin(), read.end(), i.local) == read.end(); }),
                          out.imports.end());
    for (const ModuleSyntax::Import& i : out.imports)
        out.requests[i.request].needed = true;
    Vec<std::uint32_t> place(out.requests.size());
    Vec<ModuleSyntax::Request> requests;
    for (std::size_t i = 0; i < out.requests.size(); ++i) {
        place[i] = std::uint32_t(requests.size());
        if (out.requests[i].needed)
            requests.push_back(std::move(out.requests[i]));
    }
    out.requests = std::move(requests);
    for (ModuleSyntax::Import& i : out.imports)
        i.request = place[i.request];
    for (ModuleSyntax::IndirectExport& e : out.indirect)
        e.request = place[e.request];
    for (std::uint32_t& star : out.stars)
        star = place[star];
}

std::uint32_t Parser::moduleRequest(String specifier, String type, String phase, bool needed)
{
    Vec<ModuleSyntax::Request>& requests = module_->requests;
    for (std::size_t i = 0; i < requests.size(); ++i)
        if (requests[i].specifier == specifier && requests[i].type == type && requests[i].phase == phase) {
            requests[i].needed = requests[i].needed || needed;
            return std::uint32_t(i);
        }
    requests.push_back(ModuleSyntax::Request{std::move(specifier), std::move(type), std::move(phase), needed});
    return std::uint32_t(requests.size() - 1);
}

String Parser::importAttributes()
{
    String type;
    if (!(at(Tok::With) || (at(Tok::Identifier) && cur_.text == u"assert" && !cur_.newlineBefore)))
        return type;
    advance();
    expect(Tok::LBrace, "'{'");
    Vec<String> keys;
    while (!at(Tok::RBrace)) {
        String key = at(Tok::StringLit) ? cur_.text : propertyName();
        if (at(Tok::StringLit))
            advance();
        if (std::find(keys.begin(), keys.end(), key) != keys.end())
            fail("the import attribute '" + toUtf8(key) + "' is given twice");
        keys.push_back(key);
        expect(Tok::Colon, "':'");
        if (!at(Tok::StringLit))
            fail("an import attribute's value must be a string");
        if (key == u"type")
            type = cur_.text;
        advance();
        if (!eat(Tok::Comma))
            break;
    }
    expect(Tok::RBrace, "'}'");
    return type;
}

/// `x = require("y")` and `x = A.B`, after `import`: TypeScript's names for a CommonJS module and for a part of a namespace.
bool Parser::importEqualsAhead(Lexer probe) const { return typescript_ && probe.next(false).type == Tok::Assign; }

NodePtr Parser::importEquals(std::uint32_t line)
{
    NodePtr decl = makeNode(NK::VarDecl, line);
    decl->varKind = VarKind::Const;
    NodePtr target = identifier(cur_.text, line);
    advance();
    advance();  // =
    NodePtr d = makeNode(NK::Declarator, line);
    d->a = std::move(target);
    d->b = assignment();
    decl->list.push_back(std::move(d));
    semicolon();
    return decl;
}

NodePtr Parser::importDeclaration()
{
    const std::uint32_t line = cur_.line;
    advance();  // import
    const bool hadModuleSyntax = module_->hasModuleSyntax;
    module_->hasModuleSyntax = true;
    struct Pending
    {
        String local, imported;
    };
    Vec<Pending> bindings;
    bool typeOnly = false;
    bool hasType = false;  // `import { type X } from`
    if (typescript_ && at(Tok::Type)) {
        // `import type X from`, `import type { X } from`, `import type * as X from`; but `import type from "x"` imports
        // a default named `type`.
        const Token after = peek();
        if (after.type == Tok::LBrace || after.type == Tok::Star ||
            (identifierLike(after.type) && !(after.type == Tok::Identifier && after.text == u"from"))) {
            typeOnly = true;
            advance();
        }
    }
    if (at(Tok::StringLit)) {
        String specifier = cur_.text;
        advance();
        String type = importAttributes();
        semicolon();
        moduleRequest(std::move(specifier), std::move(type));
        return makeNode(NK::Empty, line);
    }
    String phase;
    if (at(Tok::Identifier) && !cur_.escaped && (cur_.text == u"defer" || cur_.text == u"source")) {
        // `import defer * as ns from "x"` and `import source x from "x"`; but `import defer from "x"` and
        // `import source from "x"` import a default of that name.
        const Token after = peek();
        Lexer probe = ahead_;
        if (cur_.text == u"defer"
                ? after.type == Tok::Star
                : identifierLike(after.type) && (!(after.type == Tok::Identifier && after.text == u"from") ||
                                                 [&] { const Token third = probe.next(false);
                                                       return third.type == Tok::Identifier && third.text == u"from"; }())) {
            phase = cur_.text;
            advance();
        }
    }
    if (phase == u"source") {
        bindings.push_back(Pending{cur_.text, ascii("*")});
        advance();
        goto from;
    }
    if (identifierLike(cur_.type) && !at(Tok::LBrace)) {
        if (importEqualsAhead(lexer_)) {
            module_->hasModuleSyntax = hadModuleSyntax;
            return importEquals(line);
        }
        bindings.push_back(Pending{cur_.text, ascii("default")});
        advance();
        if (!eat(Tok::Comma))
            goto from;
    }
    if (eat(Tok::Star)) {
        if (!(at(Tok::As) || (at(Tok::Identifier) && cur_.text == u"as" && !cur_.escaped)))
            fail("expected 'as' after 'import *'");
        advance();
        if (!identifierLike(cur_.type))
            fail("expected a name after 'import * as'");
        bindings.push_back(Pending{cur_.text, ascii("*")});
        advance();
    } else if (eat(Tok::LBrace)) {
        while (!at(Tok::RBrace)) {
            bool skip = typeOnly;
            if (typescript_ && at(Tok::Type)) {
                const Token after = peek();
                if (after.type != Tok::Comma && after.type != Tok::RBrace && !(after.type == Tok::As || after.text == u"as")) {
                    skip = true;
                    advance();
                }
            }
            String imported;
            if (at(Tok::StringLit)) {
                checkModuleName(cur_.text);
                imported = cur_.text;
                advance();
            } else {
                imported = propertyName();
            }
            String local = imported;
            if (at(Tok::As) || (at(Tok::Identifier) && cur_.text == u"as" && !cur_.escaped)) {
                advance();
                if (!identifierLike(cur_.type))
                    fail("expected a name after 'as'");
                local = cur_.text;
                advance();
            }
            if (!skip)
                bindings.push_back(Pending{local, imported});
            hasType = hasType || skip;
            if (!eat(Tok::Comma))
                break;
        }
        expect(Tok::RBrace, "'}'");
    } else {
        fail("expected an import clause");
    }
from:
    if (!(at(Tok::Identifier) && cur_.text == u"from" && !cur_.escaped))
        fail("expected 'from' after the import clause");
    advance();
    if (!at(Tok::StringLit))
        fail("expected a module specifier");
    String specifier = cur_.text;
    advance();
    String type = importAttributes();
    semicolon();
    if (typeOnly)
        return makeNode(NK::Empty, line);
    const std::uint32_t request = moduleRequest(std::move(specifier), std::move(type), std::move(phase), bindings.empty() && !hasType);
    for (Pending& b : bindings) {
        for (const ModuleSyntax::Import& i : module_->imports)
            if (i.local == b.local)
                fail("Identifier '" + toUtf8(b.local) + "' has already been declared");
        module_->imports.push_back(ModuleSyntax::Import{request, std::move(b.local), std::move(b.imported)});
    }
    return makeNode(NK::Empty, line);
}

NodePtr Parser::exportDeclaration()
{
    const std::uint32_t line = cur_.line;
    advance();  // export
    const bool hadModuleSyntax = module_->hasModuleSyntax;
    module_->hasModuleSyntax = true;
    auto fromClause = [&]() -> std::uint32_t {
        advance();  // from
        if (!at(Tok::StringLit))
            fail("expected a module specifier");
        String specifier = cur_.text;
        advance();
        String type = importAttributes();
        semicolon();
        return moduleRequest(std::move(specifier), std::move(type));
    };
    auto isFrom = [&] { return at(Tok::Identifier) && cur_.text == u"from" && !cur_.escaped; };
    auto isAs = [&] { return at(Tok::As) || (at(Tok::Identifier) && cur_.text == u"as" && !cur_.escaped); };
    if (eat(Tok::Star)) {
        if (isAs()) {
            advance();
            if (at(Tok::StringLit))
                checkModuleName(cur_.text);
            String exported = at(Tok::StringLit) ? cur_.text : propertyName();
            if (at(Tok::StringLit))
                advance();
            if (!isFrom())
                fail("expected 'from'");
            const std::uint32_t request = fromClause();
            module_->indirect.push_back(ModuleSyntax::IndirectExport{std::move(exported), request, ascii("*")});
        } else {
            if (!isFrom())
                fail("expected 'from' after 'export *'");
            module_->stars.push_back(fromClause());
        }
        return makeNode(NK::Empty, line);
    }
    bool typeOnly = false;
    if (typescript_ && at(Tok::Type)) {
        if (peek().type == Tok::LBrace) {
            typeOnly = true;
            advance();
        }
    }
    if (at(Tok::LBrace)) {
        advance();
        struct Pair
        {
            String local, exported;
        };
        Vec<Pair> pairs;
        bool stringLocal = false;
        while (!at(Tok::RBrace)) {
            bool skip = typeOnly;
            if (typescript_ && at(Tok::Type)) {
                const Token after = peek();
                if (after.type != Tok::Comma && after.type != Tok::RBrace && !(after.type == Tok::As || after.text == u"as")) {
                    skip = true;
                    advance();
                }
            }
            if (at(Tok::StringLit))
                checkModuleName(cur_.text), stringLocal = true;
            String local = at(Tok::StringLit) ? cur_.text : propertyName();
            if (at(Tok::StringLit))
                advance();
            String exported = local;
            if (isAs()) {
                advance();
                if (at(Tok::StringLit))
                    checkModuleName(cur_.text);
                exported = at(Tok::StringLit) ? cur_.text : propertyName();
                if (at(Tok::StringLit))
                    advance();
            }
            if (!skip)
                pairs.push_back(Pair{std::move(local), std::move(exported)});
            if (!eat(Tok::Comma))
                break;
        }
        expect(Tok::RBrace, "'}'");
        if (isFrom()) {
            const std::uint32_t request = fromClause();
            for (Pair& p : pairs)
                module_->indirect.push_back(ModuleSyntax::IndirectExport{std::move(p.exported), request, std::move(p.local)});
        } else {
            if (stringLocal)
                fail("a string names an export of another module only");
            semicolon();
            for (Pair& p : pairs)
                module_->locals.push_back(ModuleSyntax::LocalExport{std::move(p.exported), std::move(p.local), false});
        }
        return makeNode(NK::Empty, line);
    }
    if (at(Tok::Default)) {
        advance();
        const String hidden = ascii("%default");
        NodePtr decl;
        if (at(Tok::Function) || (at(Tok::Async) && asyncFunctionAhead())) {
            keepAt_ = cur_.start;
            NodePtr fn = functionExpression(false);
            fn->namedExpr = false;
            decl = makeNode(NK::FunctionDecl, line);
            if (fn->text.empty()) {
                // Its name is "default". Marked as a named expression, a function compiled later from its text is read
                // again as an expression, which needs no name (`default` itself is a word no code can write).
                fn->text = ascii("default");
                fn->namedExpr = true;
            }
            decl->text = fn->text == u"default" ? hidden : fn->text;
            decl->a = std::move(fn);
        } else if (at(Tok::Class) || at(Tok::At) || (typescript_ && at(Tok::Abstract))) {
            const bool isAbstract = eat(Tok::Abstract);
            NodePtr cls = classExpression(false, isAbstract);
            decl = makeNode(NK::ClassDecl, line);
            if (cls->text.empty())
                cls->text = ascii("default");
            decl->text = cls->text == u"default" ? hidden : cls->text;
            decl->a = std::move(cls);
        } else if (typescript_ && at(Tok::Interface)) {
            return statement();
        } else {
            decl = makeNode(NK::VarDecl, line);
            decl->varKind = VarKind::Const;
            NodePtr d = makeNode(NK::Declarator, line);
            d->a = identifier(hidden, line);
            d->b = assignment();
            decl->list.push_back(std::move(d));
            semicolon();
        }
        module_->locals.push_back(ModuleSyntax::LocalExport{ascii("default"), decl->text.empty() ? hidden : decl->text, true});
        return decl;
    }
    if (typescript_ && at(Tok::Assign)) {
        // `export = value`: what a CommonJS module sets `module.exports` to.
        advance();
        module_->hasModuleSyntax = hadModuleSyntax;
        NodePtr target = makeNode(NK::Member, line);
        target->a = identifier(ascii("module"), line);
        noteName(target->a->text);
        target->text = ascii("exports");
        NodePtr set = makeNode(NK::Assign, line);
        set->op = Tok::Assign;
        set->a = std::move(target);
        set->b = assignment();
        semicolon();
        NodePtr statement = makeNode(NK::ExprStatement, line);
        statement->a = std::move(set);
        return statement;
    }
    if (typescript_ && isAs()) {
        // `export as namespace X`: a declaration for scripts that a module does not need.
        while (!at(Tok::Semicolon) && !at(Tok::Eof) && !cur_.newlineBefore)
            advance();
        eat(Tok::Semicolon);
        return makeNode(NK::Empty, line);
    }
    NodePtr decl = statement();
    Vec<String> names;
    boundNames(*decl, names);
    const bool isConst = decl->kind == NK::VarDecl && decl->varKind == VarKind::Const;
    const bool fixedKind = isConst || decl->kind == NK::FunctionDecl ||
                           (decl->kind == NK::ClassDecl && !legacyDecorators_);  // (its decorators may give another class)
    // (An enum or a namespace may go on with what an earlier declaration exports.)
    const bool merges = decl->kind == NK::EnumDecl || decl->kind == NK::ModuleDecl;
    if (!decl->declared)
        for (String& name : names)
            if (!merges || std::none_of(module_->locals.begin(), module_->locals.end(),
                                        [&](const ModuleSyntax::LocalExport& e) { return e.exported == name; }))
                module_->locals.push_back(ModuleSyntax::LocalExport{name, name, fixedKind});
    return decl;
}

NodePtr Parser::parseModule(ModuleSyntax& out, const Vec<String>& scriptParams)
{
    module_ = &out;
    moduleError_.clear();
    scriptNames_ = &scriptParams;
    scriptNamesUsed_ = 0;
    struct Reset
    {
        Parser& p;
        ~Reset()
        {
            p.module_ = nullptr;
            p.scriptNames_ = nullptr;
        }
    } reset{*this};
    NodeList body;
    {
        // `await` at the top level makes it a module whose function is async.
        FlagSet async(inAsync_, true);
        while (!at(Tok::Eof))
            body.push_back(statement());
    }
    checkPatternOnly();
    if (out.hasModuleSyntax || out.topLevelAwait) {
        if (lexer_.sawHtmlComment())
            noteModuleError("a module has no HTML comment");
        if (!moduleError_.empty())
            fail(moduleError_);
        if (!typescript_)
            checkModuleNames(out, body);
        if ((typescript_ || dropUnread_) && !out.requests.empty())
            dropImports(out, body);
    }
    if (!typescript_) {
        // A name is exported once.
        Vec<String> exported;
        for (const ModuleSyntax::LocalExport& e : out.locals)
            exported.push_back(e.exported);
        for (const ModuleSyntax::IndirectExport& e : out.indirect)
            exported.push_back(e.exported);
        std::sort(exported.begin(), exported.end());
        const auto twice = std::adjacent_find(exported.begin(), exported.end());
        if (twice != exported.end())
            fail("the name '" + toUtf8(*twice) + "' is exported twice");
    }
    if (out.topLevelAwait)
        out.hasModuleSyntax = true;
    if (jsxUsed_ && jsx_.automatic) {
        // JSX with the automatic runtime imports what it calls, which makes the source a module.
        out.hasModuleSyntax = true;
        String specifier = jsx_.importSource;
        specifier += ascii(jsx_.dev ? "/jsx-dev-runtime" : "/jsx-runtime");
        const std::uint32_t request = moduleRequest(std::move(specifier), String());
        const char* const names[] = {jsx_.dev ? "jsxDEV" : "jsx", "jsxs", "Fragment"};
        for (int i = 0; i < 3; ++i) {
            if (jsxUsed_ & (1u << i)) {
                String local = ascii("%");
                local += ascii(names[i]);
                out.imports.push_back(ModuleSyntax::Import{request, std::move(local), ascii(names[i])});
            }
        }
    }

    NodePtr fn = makeNode(NK::FunctionExpr, 1);
    fn->evalInside = -1;
    NodePtr block = makeNode(NK::Block, 1);
    if (!out.hasModuleSyntax) {
        for (const String& p : scriptParams)
            fn->list.push_back(identifier(p, 1));
        fn->list.push_back(identifier(ascii("%module"), 1));
        block->list = std::move(body);
    } else {
        fn->isAsync = out.topLevelAwait;
        fn->list.push_back(identifier(ascii("%module"), 1));
        // A local export of a name that was imported passes the import on.
        Vec<ModuleSyntax::LocalExport> locals;
        for (ModuleSyntax::LocalExport& e : out.locals) {
            const ModuleSyntax::Import* imported = nullptr;
            for (const ModuleSyntax::Import& i : out.imports)
                if (i.local == e.local)
                    imported = &i;
            if (imported)
                out.indirect.push_back(ModuleSyntax::IndirectExport{e.exported, imported->request, imported->imported});
            else
                locals.push_back(std::move(e));
        }
        out.locals = std::move(locals);
        for (const ModuleSyntax::Import& i : out.imports) {
            NodePtr param = identifier(i.local, 1);
            // (A namespace is a binding no code assigns, with no name to read of it.)
            param->importBinding = true;
            if (i.imported != u"*")
                param->writeExtra().strs.push_back(treeText(StringView(i.imported)));
            fn->list.push_back(std::move(param));
        }
        Vec<String> assigned;
        for (const NodePtr& st : body)
            if (st && findFixed_)
                assignedNames(*st, assigned);
        NodePtr strict = makeNode(NK::ExprStatement, 1);
        strict->a = stringLiteral(ascii("use strict"), 1);
        block->list.push_back(std::move(strict));
        if (!out.locals.empty()) {
            // %module.export([name, () => local, ...]): before anything runs, so that a module in a cycle sees the
            // bindings (a read before a `let` or `const` has run is still the error it should be).
            NodePtr list = makeNode(NK::ArrayLit, 1);
            for (ModuleSyntax::LocalExport& e : out.locals) {
                if (e.fixed && (!findFixed_ || std::find(assigned.begin(), assigned.end(), e.local) != assigned.end()))
                    e.fixed = false;
                list->list.push_back(stringLiteral(e.exported, 1));
                NodePtr getter = makeNode(NK::ArrowExpr, 1);
                getter->arrowExprBody = true;
                getter->evalInside = 0;
                NodePtr ret = makeNode(NK::ReturnStmt, 1);
                ret->a = identifier(e.local, 1);
                NodePtr getterBody = makeNode(NK::Block, 1);
                getterBody->list.push_back(std::move(ret));
                getter->d = std::move(getterBody);
                list->list.push_back(std::move(getter));
            }
            NodePtr member = makeNode(NK::Member, 1);
            member->a = identifier(ascii("%module"), 1);
            member->text = ascii("export");
            NodePtr call = makeNode(NK::Call, 1);
            call->a = std::move(member);
            call->list.push_back(std::move(list));
            NodePtr st = makeNode(NK::ExprStatement, 1);
            st->a = std::move(call);
            block->list.push_back(std::move(st));
        }
        for (NodePtr& st : body)
            block->list.push_back(std::move(st));
        if (scriptNamesUsed_) {
            // const <name> = %module.<name>, for each script name the module names; then the module's own code (all
            // but "use strict") in an inner function, called at once, whose result (a promise when the module awaits)
            // is the module function's.
            NodePtr inner = makeNode(NK::FunctionExpr, 1);
            inner->isAsync = out.topLevelAwait;
            NodePtr innerBlock = makeNode(NK::Block, 1);
            for (std::size_t i = 1; i < block->list.size(); ++i)
                innerBlock->list.push_back(std::move(block->list[i]));
            block->list.cut(1);
            inner->d = std::move(innerBlock);
            NodePtr decl = makeNode(NK::VarDecl, 1);
            decl->varKind = VarKind::Const;
            for (std::size_t i = 0; i < scriptParams.size() && i < 32; ++i) {
                if (!(scriptNamesUsed_ & (1u << i)))
                    continue;
                NodePtr member = makeNode(NK::Member, 1);
                member->a = identifier(ascii("%module"), 1);
                member->text = scriptParams[i];
                NodePtr d = makeNode(NK::Declarator, 1);
                d->a = identifier(scriptParams[i], 1);
                d->b = std::move(member);
                decl->list.push_back(std::move(d));
            }
            block->list.push_back(std::move(decl));
            inner->isGenerator = twoStep_;
            NodePtr call = makeNode(NK::Call, 1);
            call->a = std::move(inner);
            NodePtr ret = makeNode(NK::ReturnStmt, 1);
            ret->a = std::move(call);
            block->list.push_back(std::move(ret));
            fn->isAsync = false;
        } else {
            fn->isGenerator = twoStep_;
        }
    }
    fn->d = std::move(block);
    NodePtr program = makeNode(NK::Program, 1);
    NodePtr st = makeNode(NK::ExprStatement, 1);
    st->a = std::move(fn);
    program->list.push_back(std::move(st));
    return program;
}

NodePtr Parser::parseFunctionAt(std::uint32_t start, std::uint32_t line, bool isDeclaration, std::size_t lineStart)
{
    seek(start, line, lineStart);
    prevEnd_ = start;
    lexNext(false);
    seekLineStart_ = lexer_.knownLineStart(line);
    part_ = true;
    partStart_ = start;
    return functionExpression(isDeclaration);
}

NodePtr Parser::parseArrowAt(std::uint32_t start, std::uint32_t line, std::size_t lineStart)
{
    seek(start, line, lineStart);
    prevEnd_ = start;
    lexNext(false);
    seekLineStart_ = lexer_.knownLineStart(line);
    part_ = true;
    partStart_ = start;
    NodePtr n = assignment();
    if (n->kind != NK::ArrowExpr)
        fail("an arrow function was expected");
    return n;
}

NodePtr Parser::parseMethodAt(std::uint32_t start, std::uint32_t line, std::size_t lineStart)
{
    seek(start, line, lineStart);
    prevEnd_ = start;
    lexNext(false);
    seekLineStart_ = lexer_.knownLineStart(line);
    part_ = true;
    partStart_ = start;
    NodePtr n = makeNode(NK::FunctionExpr, line);
    n->isMethod = true;
    n->isAsync = at(Tok::Async) && asyncMethodAhead();
    if (n->isAsync)
        advance();
    n->isGenerator = eat(Tok::Star);
    if (!n->isAsync && !n->isGenerator && (at(Tok::Get) || at(Tok::Set)) && peek().type != Tok::LParen)
        advance();
    if (at(Tok::PrivateName)) {
        n->text = ascii("#") + cur_.text;
        advance();
    } else {
        n->text = propertyName();
    }
    const FunctionKind kind(*this, n->isGenerator, n->isAsync);
    const std::uint32_t functions = functions_, argumentsNames = argumentsNames_, appends = appends_;
    n->list = parameterList();
    n->d = block();
    n->nameCol = blockEndLine_ - n->line;
    n->evalInside = evalCalls_ != 0;
    n->noArguments = argumentsNames_ == argumentsNames && !n->evalInside;
    n->noFunctions = functions_ == functions && !n->evalInside;
    n->noAppends = appends_ == appends;
    return withSource(std::move(n), start);
}

NodePtr Parser::statement()
{
    if (++depth_ > 400 || nativeStackLow())
        fail("source is nested too deeply");
    struct Pop
    {
        std::size_t* d;
        ~Pop() { --*d; }
    } pop{&depth_};
    const bool noLabelFn = noLabelledFunction_;
    noLabelledFunction_ = false;

    const std::uint32_t line = cur_.line;
    if (module_ && depth_ == 1) {
        if (at(Tok::Export))
            return exportDeclaration();
        if (at(Tok::Identifier) && cur_.text == u"import") {
            const Tok after = peek().type;
            if (after != Tok::LParen && after != Tok::Dot)
                return importDeclaration();
        }
    }
    if (const VarKind kind = usingAhead(false); kind != VarKind::None) {
        if (!module_ && fnDepth_ == 0 && depth_ == 1)
            fail("a 'using' declaration cannot be at the top level of a script");
        if (kind == VarKind::AwaitUsing) {
            if (module_ && fnDepth_ == 0)
                module_->topLevelAwait = true;
            advance();
        }
        advance();
        return varStatement(kind);
    }
    switch (cur_.type) {
        case Tok::LBrace: return block();
        case Tok::Semicolon: advance(); return makeNode(NK::Empty, line);
        case Tok::Var: advance(); return varStatement(VarKind::Var);
        case Tok::Let: {
            // `let = 1`, `let.x` and the like are of a variable named let.
            const Tok after = peek().type;
            const bool name = letIsName_;
            letIsName_ = false;
            if (name || (!identifierLike(after) && after != Tok::LBracket && after != Tok::LBrace))
                break;
            advance();
            return varStatement(VarKind::Let);
        }
        case Tok::Const: {
            if (typescript_ && peek().type == Tok::Enum) {
                advance();
                return enumDeclaration(true);
            }
            advance();
            return varStatement(VarKind::Const);
        }
        case Tok::If: return ifStatement();
        case Tok::For: return forStatement();
        case Tok::While: return whileStatement();
        case Tok::Do: return doStatement();
        case Tok::Try: return tryStatement();
        case Tok::Switch: return switchStatement();
        case Tok::Function: return functionDeclaration();
        case Tok::Class: return classDeclaration(false);
        case Tok::At: {
            // Decorators come before a class, or before the `export` of one.
            decorators_ = decoratorList();
            if (module_ && depth_ == 1 && at(Tok::Export)) {
                Token after = peek();
                Lexer probe = ahead_;
                if (after.type == Tok::Default)
                    after = probe.next(false);
                if (after.type != Tok::Class)
                    fail("decorators need a class");
                return exportDeclaration();
            }
            if (startsDeclaration(Tok::Export)) {  // in a namespace
                advance();
                NodePtr n = classDeclaration(false);
                n->exported = true;
                return n;
            }
            if (!at(Tok::Class))
                fail("decorators need a class");
            return classDeclaration(false);
        }
        case Tok::Enum:
            if (!typescript_)
                fail("'enum' is TypeScript syntax");
            return enumDeclaration(false);
        case Tok::Async:
            if (asyncFunctionAhead())
                return functionDeclaration();
            break;
        case Tok::With: {
            // Strict code may not have it; the compiler, which knows the code's strictness, says so.
            advance();
            NodePtr n = makeNode(NK::With, line);
            expect(Tok::LParen, "'('");
            n->a = expression();
            expect(Tok::RParen, "')'");
            n->d = bodyStatement(false);
            return n;
        }
        case Tok::Debugger:
            advance();
            semicolon();
            return makeNode(NK::Empty, line);
        case Tok::Return: {
            if (inStaticBlock_)
                fail("a class static block cannot return");
            if (fnDepth_ == 0)
                noteModuleError("Illegal return statement");
            advance();
            NodePtr n = makeNode(NK::ReturnStmt, line);
            if (!at(Tok::Semicolon) && !at(Tok::RBrace) && !at(Tok::Eof) && !cur_.newlineBefore)
                n->a = expression();
            semicolon();
            return n;
        }
        case Tok::Break:
        case Tok::Continue: {
            const bool isBreak = at(Tok::Break);
            advance();
            NodePtr n = makeNode(isBreak ? NK::BreakStmt : NK::ContinueStmt, line);
            if (identifierLike(cur_.type) && !cur_.newlineBefore) {
                n->text = cur_.text;
                advance();
            }
            semicolon();
            return n;
        }
        case Tok::Throw: {
            advance();
            if (cur_.newlineBefore)
                fail("no line break is allowed after 'throw'");
            NodePtr n = makeNode(NK::ThrowStmt, line);
            n->a = expression();
            semicolon();
            return n;
        }
        default: break;
    }

    // Contextual keywords that open a declaration when a name follows.
    if (startsDeclaration(Tok::Export)) {
        // There is no module system, so `export` says only that a namespace
        // makes this name visible on the object it becomes.
        advance();
        NodePtr n = statement();
        n->exported = true;
        return n;
    }
    if (startsDeclaration(Tok::Type))
        return typeAliasDeclaration();
    if (startsDeclaration(Tok::Interface))
        return interfaceDeclaration();
    if (startsDeclaration(Tok::Namespace) || oldNamespaceAhead())
        return namespaceDeclaration();
    if (typescript_ && at(Tok::Identifier) && cur_.text == u"import") {
        Lexer probe = lexer_;
        if (identifierLike(probe.next(false).type) && importEqualsAhead(probe)) {
            advance();
            return importEquals(line);
        }
    }
    if (startsDeclaration(Tok::Declare))
        return ambientDeclaration();
    if (startsDeclaration(Tok::Abstract)) {
        advance();
        return classDeclaration(true);
    }

    // A labelled statement is an identifier followed by ':'.
    if (identifierLike(cur_.type) && lexer_.mayStart(':')) {
        const Token after = peek();
        if (after.type == Tok::Colon) {
            checkReference();
            NodePtr n = makeNode(NK::Labeled, line);
            n->text = cur_.text;
            if (std::find(labels_.begin(), labels_.end(), n->text) != labels_.end())
                fail("the label '" + toUtf8(n->text) + "' is there already");
            advance();
            advance();
            if (noLabelFn && at(Tok::Function))
                fail("a labelled function cannot be the body of this statement");
            labels_.push_back(n->text);
            n->d = bodyStatement(true, !noLabelFn);
            labels_.pop_back();
            if (n->d && n->d->kind == NK::FunctionDecl) {
                // A label does nothing to a function declaration, which is hoisted as one without it.
                n->d->prefix = true;
                return std::move(n->d);
            }
            return n;
        }
    }

    NodePtr n = makeNode(NK::ExprStatement, line);
    n->a = expression();
    semicolon();
    return n;
}

NodePtr Parser::block()
{
    NodePtr n = makeNode(NK::Block, cur_.line);
    expect(Tok::LBrace, "'{'");
    while (!at(Tok::RBrace)) {
        if (at(Tok::Eof))
            fail("unterminated block");
        n->list.push_back(statement());
    }
    blockEndLine_ = cur_.line;
    advance();
    return n;
}

VarKind Parser::usingAhead(bool forHead)
{
    if (!at(Tok::Identifier) && !(at(Tok::Await) && inAsync_))
        return VarKind::None;
    const bool awaited = at(Tok::Await);
    if (!awaited && (cur_.text != u"using" || cur_.escapedKeyword))
        return VarKind::None;
    Lexer probe = lexer_;
    if (awaited) {
        const Token word = probe.next(false);
        if (word.newlineBefore || word.type != Tok::Identifier || word.text != u"using" || word.escapedKeyword)
            return VarKind::None;
    }
    const Token name = probe.next(false);
    if (name.newlineBefore || !identifierLike(name.type))
        return VarKind::None;
    if (forHead && !awaited && name.type == Tok::Of && probe.next(false).type != Tok::Assign)
        return VarKind::None;
    return awaited ? VarKind::AwaitUsing : VarKind::Using;
}

NodePtr Parser::declarator(NodePtr target, VarKind kind)
{
    if (isUsing(kind) && target->kind != NK::Identifier)
        fail("a 'using' declaration declares names, not patterns");
    NodePtr d = makeNode(NK::Declarator, target->line);
    // `let x!: T` only suppresses a definite-assignment check we do not make.
    if (typescript_ && at(Tok::Bang) && !cur_.newlineBefore)
        advance();
    d->type = typeAnnotation();
    d->a = std::move(target);
    if (eat(Tok::Assign))
        d->b = assignment();
    else if (kind == VarKind::Const && !d->type && !ambient_)
        fail("a 'const' declaration must have an initialiser");
    else if (isUsing(kind))
        fail("a 'using' declaration must have an initializer");
    return d;
}

NodePtr Parser::varStatement(VarKind kind)
{
    NodePtr n = makeNode(NK::VarDecl, cur_.line);
    n->varKind = kind;
    n->declared = ambient_;
    do
        n->list.push_back(declarator(bindingTarget(), kind));
    while (eat(Tok::Comma));
    semicolon();
    return n;
}

NodePtr Parser::ifStatement()
{
    NodePtr n = makeNode(NK::If, cur_.line);
    advance();
    expect(Tok::LParen, "'('");
    n->a = expression();
    expect(Tok::RParen, "')'");
    n->b = bodyStatement(true);
    if (eat(Tok::Else))
        n->c = bodyStatement(true);
    return n;
}

NodePtr Parser::whileStatement()
{
    NodePtr n = makeNode(NK::While, cur_.line);
    advance();
    expect(Tok::LParen, "'('");
    n->a = expression();
    expect(Tok::RParen, "')'");
    n->d = bodyStatement(false);
    return n;
}

NodePtr Parser::doStatement()
{
    NodePtr n = makeNode(NK::DoWhile, cur_.line);
    advance();
    n->d = bodyStatement(false);
    expect(Tok::While, "'while'");
    expect(Tok::LParen, "'('");
    n->a = expression();
    expect(Tok::RParen, "')'");
    eat(Tok::Semicolon);
    return n;
}

NodePtr Parser::forStatement()
{
    const std::uint32_t line = cur_.line;
    advance();
    const bool forAwait = at(Tok::Await) && inAsync_;
    if (forAwait) {
        if (module_ && fnDepth_ == 0)
            module_->topLevelAwait = true;
        advance();
    }
    expect(Tok::LParen, "'('");

    NodePtr init;
    VarKind kind = VarKind::None;
    const VarKind usingKind = usingAhead(true);
    bool letName = false;  // `for (let; ;)`, `for (let = 1; ;)`, `for (let in o)`: a variable named let
    if (at(Tok::Let)) {
        const Tok after = peek().type;
        letName = !identifierLike(after) && after != Tok::LBracket && after != Tok::LBrace;
    }
    if (at(Tok::Var) || (at(Tok::Let) && !letName) || at(Tok::Const) || usingKind != VarKind::None) {
        kind = usingKind != VarKind::None ? usingKind : at(Tok::Var) ? VarKind::Var : at(Tok::Let) ? VarKind::Let : VarKind::Const;
        if (kind == VarKind::AwaitUsing) {
            if (module_ && fnDepth_ == 0)
                module_->topLevelAwait = true;
            advance();
        }
        advance();
        NodePtr target = bindingTarget();
        NodePtr annotation = typeAnnotation();
        if (isUsing(kind) && at(Tok::In))
            fail("a 'using' declaration cannot be the head of a for-in loop");
        if (at(Tok::In) || at(Tok::Of)) {
            const bool isOf = at(Tok::Of);
            if (forAwait && !isOf)
                fail("'for await' needs 'of'");
            advance();
            NodePtr n = makeNode(isOf ? NK::ForOf : NK::ForIn, line);
            n->isAsync = forAwait;
            n->varKind = kind;
            n->type = std::move(annotation);
            n->a = std::move(target);
            n->b = isOf ? assignment() : expression();
            expect(Tok::RParen, "')'");
            n->d = bodyStatement(false);
            return n;
        }
        // Not a for-in/of: the target starts an ordinary declaration list.
        init = makeNode(NK::VarDecl, line);
        init->varKind = kind;
        noIn_ = true;  // an `in` after an initializer ends it
        NodePtr first = declarator(std::move(target), kind);
        noIn_ = false;
        if (annotation)
            first->type = std::move(annotation);
        init->list.push_back(std::move(first));
        if (forAwait && at(Tok::In))
            fail("'for await' needs 'of'");
        if (kind == VarKind::Var && at(Tok::In) && init->list[0]->a->kind == NK::Identifier && init->list[0]->b) {
            // Annex B: `for (var a = 1 in o)`, in sloppy code. Read as `{ var a = 1; for (var a in o) ...; }`; the mark
            // on the declaration is for the compiler, which knows strict code and refuses it there.
            advance();
            NodePtr loop = makeNode(NK::ForIn, line);
            loop->varKind = kind;
            loop->a = makeNode(NK::Identifier, line);
            loop->a->text = init->list[0]->a->text;
            loop->b = expression();
            expect(Tok::RParen, "')'");
            loop->d = bodyStatement(false);
            init->parenthesized = true;
            NodePtr both = makeNode(NK::Block, line);
            both->list.push_back(std::move(init));
            both->list.push_back(std::move(loop));
            return both;
        }
        noIn_ = true;
        while (eat(Tok::Comma))
            init->list.push_back(declarator(bindingTarget(), kind));
        noIn_ = false;
    } else if (!at(Tok::Semicolon)) {
        // `for (x in o)`: the head must stop at `in` instead of parsing
        // `x in o` as one expression.
        const bool asyncHead = at(Tok::Async) && !cur_.escapedKeyword;
        noIn_ = true;
        NodePtr head = expression();
        noIn_ = false;
        if (at(Tok::In) || at(Tok::Of)) {
            const bool isOf = at(Tok::Of);
            if (forAwait && !isOf)
                fail("'for await' needs 'of'");
            if (isOf && !forAwait && asyncHead && head->kind == NK::Identifier)
                fail("'for (async of' is not a loop head");
            advance();
            NodePtr n = makeNode(isOf ? NK::ForOf : NK::ForIn, line);
            n->isAsync = forAwait;
            n->varKind = VarKind::None;
            n->a = toPattern(std::move(head));
            n->b = isOf ? assignment() : expression();
            expect(Tok::RParen, "')'");
            n->d = bodyStatement(false);
            return n;
        }
        init = makeNode(NK::ExprStatement, line);
        init->a = std::move(head);
    }

    if (forAwait)
        fail("'for await' needs 'of'");
    NodePtr n = makeNode(NK::For, line);
    n->varKind = kind;
    n->a = std::move(init);
    expect(Tok::Semicolon, "';'");
    if (!at(Tok::Semicolon))
        n->b = expression();
    expect(Tok::Semicolon, "';'");
    if (!at(Tok::RParen))
        n->c = expression();
    expect(Tok::RParen, "')'");
    n->d = bodyStatement(false);
    return n;
}

NodePtr Parser::tryStatement()
{
    NodePtr n = makeNode(NK::Try, cur_.line);
    advance();
    n->a = block();
    if (eat(Tok::Catch)) {
        if (eat(Tok::LParen)) {
            n->b = bindingTarget();
            n->b->type = typeAnnotation();
            expect(Tok::RParen, "')'");
        }
        n->c = block();
    }
    if (eat(Tok::Finally))
        n->d = block();
    if (!n->c && !n->d)
        fail("'try' needs a 'catch' or a 'finally'");
    return n;
}

NodePtr Parser::switchStatement()
{
    NodePtr n = makeNode(NK::Switch, cur_.line);
    advance();
    expect(Tok::LParen, "'('");
    n->a = expression();
    expect(Tok::RParen, "')'");
    expect(Tok::LBrace, "'{'");
    bool sawDefault = false;
    while (!at(Tok::RBrace)) {
        if (at(Tok::Eof))
            fail("unterminated switch");
        NodePtr c = makeNode(NK::SwitchCase, cur_.line);
        if (eat(Tok::Case)) {
            c->a = expression();
        } else {
            expect(Tok::Default, "'case' or 'default'");
            if (sawDefault)
                fail("more than one 'default' clause");
            sawDefault = true;
        }
        expect(Tok::Colon, "':'");
        while (!at(Tok::Case) && !at(Tok::Default) && !at(Tok::RBrace)) {
            if (usingAhead(false) != VarKind::None)
                fail("a 'using' declaration cannot be in a case clause: put it in a block");
            c->list.push_back(statement());
        }
        n->list.push_back(std::move(c));
    }
    advance();
    return n;
}

bool Parser::asyncMethodAhead()
{
    const Token after = peek();
    if (after.newlineBefore)
        return false;
    switch (after.type) {
        case Tok::LParen:
        case Tok::Assign:
        case Tok::Semicolon:
        case Tok::RBrace:
        case Tok::Colon:
        case Tok::Question:
        case Tok::Comma:
        case Tok::Lt: return false;
        default: return true;
    }
}

bool Parser::asyncFunctionAhead()
{
    const Token after = peek();
    return after.type == Tok::Function && !after.newlineBefore;
}

bool Parser::asyncArrowAhead()
{
    const Token after = peek();
    Lexer probe = ahead_;
    if (after.newlineBefore)
        return false;
    if (identifierLike(after.type))
        return probe.next(false).type == Tok::Arrow;
    if (after.type != Tok::LParen)
        return false;
    // `async (...)` is a call unless an arrow follows the closing parenthesis.
    int depth = 1;
    while (depth > 0) {
        const Token t = probe.next(false);
        if (t.type == Tok::Eof)
            return false;
        if (t.type == Tok::LParen || t.type == Tok::LBracket || t.type == Tok::LBrace)
            ++depth;
        else if (t.type == Tok::RParen || t.type == Tok::RBracket || t.type == Tok::RBrace)
            --depth;
    }
    const Token next = probe.next(false);
    return next.type == Tok::Arrow || (typescript_ && next.type == Tok::Colon);
}

NodePtr Parser::functionDeclaration()
{
    const std::uint32_t line = cur_.line;
    NodePtr fn = functionExpression(true);
    NodePtr n = makeNode(NK::FunctionDecl, line);
    n->text = fn->text;
    n->declared = fn->declared;
    n->a = std::move(fn);
    return n;
}

NodePtr Parser::classDeclaration(bool isAbstract)
{
    const std::uint32_t line = cur_.line;
    NodePtr cls = classExpression(true, isAbstract);
    NodePtr n = makeNode(NK::ClassDecl, line);
    n->text = cls->text;
    n->declared = ambient_;
    n->a = std::move(cls);
    return n;
}

// --------------------------------------------- TypeScript declarations ---

NodePtr Parser::typeAliasDeclaration()
{
    NodePtr n = makeNode(NK::TypeAlias, cur_.line);
    advance();  // `type`
    n->text = cur_.text;
    advance();
    if (at(Tok::Lt))
        n->setTypeParams(typeParameterList());
    expect(Tok::Assign, "'='");
    n->type = typeExpr();
    semicolon();
    return n;
}

NodePtr Parser::interfaceDeclaration()
{
    NodePtr n = makeNode(NK::InterfaceDecl, cur_.line);
    advance();  // `interface`
    n->text = cur_.text;
    advance();
    if (at(Tok::Lt))
        n->setTypeParams(typeParameterList());
    if (at(Tok::Extends)) {
        advance();
        NodePtr heritage = makeNode(NK::HeritageClause, cur_.line);
        do
            heritage->list.push_back(primaryType());
        while (eat(Tok::Comma));
        n->c = std::move(heritage);
    }
    n->type = typeLiteral();
    return n;
}

NodePtr Parser::enumDeclaration(bool isConst)
{
    NodePtr n = makeNode(NK::EnumDecl, cur_.line);
    n->isStatic = isConst;
    n->declared = ambient_;
    expect(Tok::Enum, "'enum'");
    if (!identifierLike(cur_.type))
        fail("an enum declaration needs a name");
    n->text = cur_.text;
    advance();
    expect(Tok::LBrace, "'{'");
    while (!at(Tok::RBrace)) {
        if (at(Tok::Eof))
            fail("unterminated enum body");
        NodePtr member = makeNode(NK::EnumMember, cur_.line);
        member->text = propertyName();
        if (eat(Tok::Assign))
            member->a = assignment();
        n->list.push_back(std::move(member));
        if (!at(Tok::RBrace))
            expect(Tok::Comma, "','");
    }
    advance();
    return n;
}

NodePtr Parser::namespaceDeclaration()
{
    advance();  // `namespace`
    NodePtr outer = makeNode(NK::ModuleDecl, cur_.line);
    outer->declared = ambient_;
    if (!identifierLike(cur_.type))
        fail("a namespace declaration needs a name");
    outer->text = cur_.text;
    advance();

    // `namespace a.b {}` is shorthand for a namespace inside a namespace, and
    // the inner one is exported from the outer.
    Node* innermost = outer.get();
    while (eat(Tok::Dot)) {
        NodePtr inner = makeNode(NK::ModuleDecl, cur_.line);
        inner->exported = true;
        inner->declared = ambient_;
        inner->text = propertyName();
        Node* next = inner.get();
        innermost->list.push_back(std::move(inner));
        innermost = next;
    }

    expect(Tok::LBrace, "'{'");
    while (!at(Tok::RBrace)) {
        if (at(Tok::Eof))
            fail("unterminated namespace body");
        innermost->list.push_back(statement());
    }
    advance();
    // A namespace with nothing but types is no value.
    const bool hasValue = std::any_of(innermost->list.begin(), innermost->list.end(), [](const NodePtr& s) {
        return !s->declared && s->kind != NK::Empty && s->kind != NK::TypeAlias && s->kind != NK::InterfaceDecl;
    });
    if (!hasValue)
        for (Node* m = outer.get();; m = m->list[0].get()) {
            m->declared = true;
            if (m == innermost)
                break;
        }
    return outer;
}

NodePtr Parser::ambientDeclaration()
{
    const bool wasAmbient = ambient_;
    ambient_ = true;
    advance();  // `declare`
    NodePtr n = statement();
    ambient_ = wasAmbient;
    n->declared = true;
    return n;
}

// ---------------------------------------------------------- type syntax ---

NodePtr Parser::typeAnnotation()
{
    if (!typescript_ || !eat(Tok::Colon))
        return nullptr;
    // `x: this is Foo` is a type predicate; so is a bare `x is Foo`.
    if (identifierLike(cur_.type) || at(Tok::This)) {
        if (peek().type == Tok::Is) {
            NodePtr n = makeNode(NK::TypePredicate, cur_.line);
            n->text = cur_.text;
            advance();
            advance();
            n->type = typeExpr();
            return n;
        }
    }
    return typeExpr();
}

NodePtr Parser::typeExpr()
{
    if (++depth_ > 400 || nativeStackLow())
        fail("type is nested too deeply");
    struct Pop
    {
        std::size_t* d;
        ~Pop() { --*d; }
    } pop{&depth_};

    eat(Tok::Pipe);  // a leading `|` is allowed, for multi-line unions
    NodePtr first = intersectionType();
    if (!at(Tok::Pipe))
        return first;
    NodePtr n = makeNode(NK::UnionType, first->line);
    n->list.push_back(std::move(first));
    while (eat(Tok::Pipe))
        n->list.push_back(intersectionType());
    return n;
}

NodePtr Parser::intersectionType()
{
    eat(Tok::Amp);
    NodePtr first = postfixType();
    if (!at(Tok::Amp))
        return first;
    NodePtr n = makeNode(NK::IntersectionType, first->line);
    n->list.push_back(std::move(first));
    while (eat(Tok::Amp))
        n->list.push_back(postfixType());
    return n;
}

NodePtr Parser::postfixType()
{
    NodePtr base = primaryType();
    while (at(Tok::LBracket) && !cur_.newlineBefore) {
        advance();
        if (eat(Tok::RBracket)) {
            NodePtr n = makeNode(NK::ArrayType, base->line);
            n->type = std::move(base);
            base = std::move(n);
            continue;
        }
        NodePtr n = makeNode(NK::IndexedAccess, base->line);
        n->type = std::move(base);
        n->b = typeExpr();
        expect(Tok::RBracket, "']'");
        base = std::move(n);
    }
    return base;
}

NodePtr Parser::primaryType()
{
    const std::uint32_t line = cur_.line;
    switch (cur_.type) {
        case Tok::KeyOf: {
            advance();
            NodePtr n = makeNode(NK::KeyOfType, line);
            n->type = primaryType();
            return n;
        }
        case Tok::Readonly: {
            // `readonly T[]` and `readonly [A, B]`: checked, then forgotten.
            advance();
            NodePtr n = postfixType();
            n->readOnly = true;
            return n;
        }
        case Tok::TypeOf: {
            advance();
            NodePtr n = makeNode(NK::TypeQuery, line);
            if (!identifierLike(cur_.type))
                fail("expected a name after 'typeof'");
            n->text = cur_.text;
            advance();
            while (eat(Tok::Dot)) {
                n->text = n->text + (u"." + propertyName());
            }
            return n;
        }
        case Tok::New: {
            advance();
            NodePtr n = makeNode(NK::ConstructorType, line);
            if (at(Tok::Lt))
                n->setTypeParams(typeParameterList());
            n->list = parameterList();
            expect(Tok::Arrow, "'=>'");
            n->type = typeExpr();
            return n;
        }
        case Tok::LParen:
        case Tok::Lt: return parenOrFunctionType();
        case Tok::LBrace: return typeLiteral();
        case Tok::LBracket: return tupleType();
        case Tok::StringLit: {
            NodePtr n = makeNode(NK::LiteralType, line);
            n->op = Tok::StringLit;
            n->text = cur_.text;
            advance();
            return n;
        }
        case Tok::Number: {
            NodePtr n = makeNode(NK::LiteralType, line);
            n->op = Tok::Number;
            n->number = cur_.number;
            advance();
            return n;
        }
        case Tok::Minus: {
            advance();
            if (!at(Tok::Number))
                fail("expected a number after '-' in a type");
            NodePtr n = makeNode(NK::LiteralType, line);
            n->op = Tok::Number;
            n->number = -cur_.number;
            advance();
            return n;
        }
        case Tok::True:
        case Tok::False:
        case Tok::Null: {
            NodePtr n = makeNode(NK::LiteralType, line);
            n->op = cur_.type;
            advance();
            return n;
        }
        case Tok::Void: {
            advance();
            NodePtr n = makeNode(NK::TypeRef, line);
            n->text = ascii("void");
            return n;
        }
        case Tok::This: {
            advance();
            NodePtr n = makeNode(NK::TypeRef, line);
            n->text = ascii("this");
            return n;
        }
        case Tok::Const: {
            // Only ever the `const` of `x as const`.
            advance();
            NodePtr n = makeNode(NK::TypeRef, line);
            n->text = ascii("const");
            return n;
        }
        default: break;
    }
    if (!identifierLike(cur_.type))
        fail(std::string("expected a type but found ") + tokenName(cur_.type));

    NodePtr n = makeNode(NK::TypeRef, line);
    n->text = cur_.text;
    advance();
    while (at(Tok::Dot)) {
        advance();
        n->text = n->text + (u"." + propertyName());
    }
    if (at(Tok::Lt))
        n->list = typeArguments();
    return n;
}

NodePtr Parser::parenOrFunctionType()
{
    // `(` opens either a parenthesised type or a function type; the same probe
    // that finds an arrow function finds the difference.
    if (at(Tok::Lt) || looksLikeArrow()) {
        NodePtr n = makeNode(NK::FunctionType, cur_.line);
        if (at(Tok::Lt))
            n->setTypeParams(typeParameterList());
        n->list = parameterList();
        expect(Tok::Arrow, "'=>'");
        n->type = typeExpr();
        return n;
    }
    advance();  // `(`
    NodePtr inner = typeExpr();
    expect(Tok::RParen, "')'");
    return inner;
}

NodePtr Parser::tupleType()
{
    NodePtr n = makeNode(NK::TupleType, cur_.line);
    expect(Tok::LBracket, "'['");
    while (!at(Tok::RBracket)) {
        if (at(Tok::Eof))
            fail("unterminated tuple type");
        const bool rest = eat(Tok::Ellipsis);
        // A labelled element -- `[start: number, end: number]` -- names the
        // slot for readers only.
        if (identifierLike(cur_.type)) {
            const Token after = peek();
            if (after.type == Tok::Colon) {
                advance();
                advance();
            } else if (after.type == Tok::Question) {
                advance();
                advance();
                expect(Tok::Colon, "':'");
            }
        }
        NodePtr element = typeExpr();
        element->optional = eat(Tok::Question);
        if (rest) {
            NodePtr r = makeNode(NK::RestElement, element->line);
            r->type = std::move(element);
            element = std::move(r);
        }
        n->list.push_back(std::move(element));
        if (!at(Tok::RBracket))
            expect(Tok::Comma, "','");
    }
    advance();
    return n;
}

NodePtr Parser::typeLiteral()
{
    NodePtr n = makeNode(NK::TypeLit, cur_.line);
    expect(Tok::LBrace, "'{'");
    while (!at(Tok::RBrace)) {
        if (at(Tok::Eof))
            fail("unterminated type body");
        if (eat(Tok::Semicolon) || eat(Tok::Comma))
            continue;
        n->list.push_back(typeMember());
        if (!at(Tok::RBrace) && !at(Tok::Semicolon) && !at(Tok::Comma) && !cur_.newlineBefore)
            fail(std::string("expected ';' between members but found ") + tokenName(cur_.type));
    }
    advance();
    return n;
}

NodePtr Parser::typeMember()
{
    NodePtr m = makeNode(NK::TypeMember, cur_.line);
    if (at(Tok::Readonly)) {
        const Token after = peek();
        if (identifierLike(after.type) || after.type == Tok::LBracket ||
            after.type == Tok::StringLit) {
            m->readOnly = true;
            advance();
        }
    }

    // A call or construct signature has no name at all.
    if (at(Tok::LParen) || at(Tok::Lt) || at(Tok::New)) {
        const bool isNew = at(Tok::New);
        if (isNew)
            advance();
        m->propKind = isNew ? PropKind::Constructor : PropKind::Method;
        NodePtr fn = makeNode(isNew ? NK::ConstructorType : NK::FunctionType, m->line);
        if (at(Tok::Lt))
            fn->setTypeParams(typeParameterList());
        fn->list = parameterList();
        fn->type = typeAnnotation();
        m->type = std::move(fn);
        return m;
    }

    // `[key: string]: T` -- an index signature, as opposed to a computed key.
    if (at(Tok::LBracket)) {
        const Token name = peek();
        Lexer probe = ahead_;
        if (identifierLike(name.type) && probe.next(false).type == Tok::Colon) {
            advance();
            m->computed = true;
            advance();  // the key's name, which nothing reads
            advance();  // ':'
            m->a = typeExpr();
            expect(Tok::RBracket, "']'");
            m->type = typeAnnotation();
            if (!m->type)
                fail("an index signature needs a type");
            return m;
        }
        // `[Symbol.iterator]()` is the one computed key that means something.
        // It is stored under a name no identifier can spell.
        if (name.type == Tok::Identifier && name.text == u"Symbol") {
            advance();
            advance();
            expect(Tok::Dot, "'.'");
            m->text = ascii("@@") + propertyName();
            expect(Tok::RBracket, "']'");
            m->optional = eat(Tok::Question);
            if (at(Tok::LParen) || at(Tok::Lt)) {
                m->propKind = PropKind::Method;
                NodePtr fn = makeNode(NK::FunctionType, m->line);
                if (at(Tok::Lt))
                    fn->setTypeParams(typeParameterList());
                fn->list = parameterList();
                fn->type = typeAnnotation();
                m->type = std::move(fn);
                return m;
            }
            m->type = typeAnnotation();
            if (!m->type)
                fail("expected ':' and a type after a symbol member");
            return m;
        }
        fail("computed property names are not allowed in a type");
    }

    m->text = propertyName();
    m->optional = eat(Tok::Question);
    if (at(Tok::LParen) || at(Tok::Lt)) {
        m->propKind = PropKind::Method;
        NodePtr fn = makeNode(NK::FunctionType, m->line);
        if (at(Tok::Lt))
            fn->setTypeParams(typeParameterList());
        fn->list = parameterList();
        fn->type = typeAnnotation();
        m->type = std::move(fn);
        return m;
    }
    m->type = typeAnnotation();
    if (!m->type)
        fail("expected ':' and a type after '" + toUtf8(m->text) + "'");
    return m;
}

NodeList Parser::typeParameterList()
{
    NodeList params;
    expect(Tok::Lt, "'<'");
    while (!at(Tok::Gt) && !at(Tok::Shr) && !at(Tok::UShr)) {
        if (at(Tok::Eof))
            fail("unterminated type parameter list");
        NodePtr p = makeNode(NK::TypeParam, cur_.line);
        if (!identifierLike(cur_.type))
            fail("expected a type parameter name");
        p->text = cur_.text;
        advance();
        if (eat(Tok::Extends))
            p->a = typeExpr();
        if (eat(Tok::Assign))
            p->b = typeExpr();
        params.push_back(std::move(p));
        if (!at(Tok::Gt) && !at(Tok::Shr) && !at(Tok::UShr))
            expect(Tok::Comma, "','");
    }
    closeAngle();
    return params;
}

NodeList Parser::typeArguments()
{
    NodeList args;
    expect(Tok::Lt, "'<'");
    while (!at(Tok::Gt) && !at(Tok::Shr) && !at(Tok::UShr)) {
        if (at(Tok::Eof))
            fail("unterminated type argument list");
        args.push_back(typeExpr());
        if (!at(Tok::Gt) && !at(Tok::Shr) && !at(Tok::UShr))
            expect(Tok::Comma, "','");
    }
    closeAngle();
    return args;
}

// ------------------------------------------------------------ patterns ---

/// `yield` and `await` where they are operators, and a keyword written with an escape, name nothing.
void Parser::checkReference()
{
    if (cur_.escapedKeyword) {
        // A word that is a keyword only in some code is a name in the rest, written with an escape or not. (Strict code
        // refuses its reserved words by their text, in the compiler.)
        static const std::u16string_view names[] = {u"implements", u"interface", u"let", u"package", u"private", u"protected",
                                                    u"public", u"static", u"async", u"of", u"get", u"set"};
        const std::u16string_view word(cur_.text.str().data(), cur_.text.size());
        bool name = std::find(std::begin(names), std::end(names), word) != std::end(names) || (word == u"yield" && !inGenerator_);
        if (word == u"await" && !inAsync_ && !inStaticBlock_) {
            name = true;
            noteModuleError("'await' is not a name in a module");
        }
        if (!name)
            fail("a keyword cannot be written with an escape");
    }
    if (at(Tok::Export) || (at(Tok::Identifier) && cur_.text == u"import"))
        fail("'" + toUtf8(cur_.text) + "' is a keyword, not a name");
    if (at(Tok::Yield) && inGenerator_)
        fail("'yield' is not a name in a generator");
    if (at(Tok::Await) && (inAsync_ || inStaticBlock_))
        fail("'await' is not a name here");
    if (at(Tok::Await) && !cur_.escapedKeyword)
        noteModuleError("'await' is not a name in a module");
}

void Parser::checkTarget(const Node& target)
{
    if (target.kind == NK::Member && target.a && target.a->kind == NK::Identifier && target.a->text == u"%module" && target.text == u"meta")
        fail("import.meta cannot be assigned to");
    // (Parentheses end a chain: `(a?.b).c` is a target, `(a?.b)` is none.)
    for (const Node* n = &target; n && (n->kind == NK::Member || n->kind == NK::Call) && (n == &target || !n->parenthesized); n = n->a.get())
        if (n->optional)
            fail("an optional chain cannot be assigned to");
}

void Parser::checkPatternOnly()
{
    if (!patternOnly_.empty())
        Lexer::fail(name_, patternOnly_.front().second, "an object literal cannot have a property with a default value or '__proto__' twice");
}

NodePtr Parser::bodyStatement(bool allowsFunction, bool labelBody)
{
    bool refused = at(Tok::Class) || at(Tok::Const) || at(Tok::At);
    if (at(Tok::Function))
        refused = !allowsFunction;
    if ((at(Tok::Async) && asyncFunctionAhead()) || usingAhead(false) != VarKind::None)
        refused = true;
    if (at(Tok::Let)) {
        const Token after = peek();
        refused = after.type == Tok::LBracket || (!after.newlineBefore && (identifierLike(after.type) || after.type == Tok::LBrace));
    }
    if (refused)
        fail("a declaration cannot be the body of this statement");
    if (at(Tok::Function) && allowsFunction) {
        if (peek().type == Tok::Star)
            fail("a generator cannot be the body of this statement");
    }
    noLabelledFunction_ = !labelBody;
    // (A `let` that was not refused is a variable of that name: the body of a statement is no declaration.)
    letIsName_ = at(Tok::Let);
    NodePtr body = statement();
    letIsName_ = false;
    return body;
}

NodePtr Parser::bindingTarget()
{
    NestingScope nest(exprDepth_);
    if (nest.tooDeep())
        fail("expression is nested too deeply");
    if (identifierLike(cur_.type))
        checkReference();
    if (at(Tok::LBracket))
        return arrayPattern();
    if (at(Tok::LBrace))
        return objectPattern();
    if (!identifierLike(cur_.type))
        fail(std::string("expected a binding name but found ") + tokenName(cur_.type));
    NodePtr n = makeNode(NK::Identifier, cur_.line);
    n->text = cur_.text;
    advance();
    return n;
}

NodePtr Parser::bindingElement()
{
    NodePtr target = bindingTarget();
    if (!eat(Tok::Assign))
        return target;
    NodePtr def = makeNode(NK::AssignPattern, target->line);
    def->a = std::move(target);
    def->b = assignment();
    return def;
}

NodePtr Parser::arrayPattern()
{
    NodePtr n = makeNode(NK::ArrayPattern, cur_.line);
    expect(Tok::LBracket, "'['");
    while (!at(Tok::RBracket)) {
        if (at(Tok::Comma)) {
            advance();
            n->list.push_back(makeNode(NK::Hole, cur_.line));
            continue;
        }
        if (eat(Tok::Ellipsis)) {
            NodePtr rest = makeNode(NK::RestElement, cur_.line);
            rest->a = bindingTarget();
            n->list.push_back(std::move(rest));
            if (!at(Tok::RBracket))
                fail("a rest element must be the last");
            continue;
        } else {
            n->list.push_back(bindingElement());
        }
        if (!at(Tok::RBracket))
            expect(Tok::Comma, "','");
    }
    advance();
    return n;
}

NodePtr Parser::objectPattern()
{
    NodePtr n = makeNode(NK::ObjectPattern, cur_.line);
    expect(Tok::LBrace, "'{'");
    while (!at(Tok::RBrace)) {
        if (eat(Tok::Ellipsis)) {
            NodePtr rest = makeNode(NK::RestElement, cur_.line);
            rest->a = bindingTarget();
            if (rest->a->kind != NK::Identifier)
                fail("the rest of an object pattern is a name");
            n->list.push_back(std::move(rest));
            if (!at(Tok::RBrace))
                fail("a rest element must be the last");
            continue;
        } else {
            NodePtr prop = makeNode(NK::Property, cur_.line);
            if (at(Tok::LBracket)) {
                advance();
                prop->computed = true;
                prop->a = assignment();
                expect(Tok::RBracket, "']'");
                expect(Tok::Colon, "':'");
                prop->b = bindingTarget();
            } else {
                if (at(Tok::PrivateName))
                    fail("a pattern has no private names");
                const bool shorthandOk = identifierLike(cur_.type) && !cur_.escapedKeyword && !at(Tok::Export) &&
                                         !(at(Tok::Identifier) && cur_.text == u"import") && !(at(Tok::Yield) && inGenerator_) &&
                                         !(at(Tok::Await) && (inAsync_ || inStaticBlock_));
                prop->text = propertyName();
                if (eat(Tok::Colon)) {
                    prop->b = bindingTarget();
                } else {
                    if (!shorthandOk)
                        fail("expected ':' after a property name that is no variable's");
                    NodePtr id = makeNode(NK::Identifier, prop->line);
                    id->text = prop->text;
                    prop->b = std::move(id);
                }
            }
            if (eat(Tok::Assign)) {
                NodePtr def = makeNode(NK::AssignPattern, prop->line);
                def->a = std::move(prop->b);
                def->b = assignment();
                prop->b = std::move(def);
            }
            n->list.push_back(std::move(prop));
        }
        if (!at(Tok::RBrace))
            expect(Tok::Comma, "','");
    }
    advance();
    return n;
}

NodePtr Parser::toPattern(NodePtr expr)
{
    if (!expr)
        return expr;
    switch (expr->kind) {
        case NK::ArrayLit: {
            if (expr->parenthesized)
                fail("invalid assignment target");
            NodePtr n = makeNode(NK::ArrayPattern, expr->line);
            for (NodePtr& e : expr->list) {
                if (e->kind == NK::Spread) {
                    if (&e != &expr->list.back() || e->optional)
                        fail("a rest element must be the last");
                    if (e->a->kind == NK::Assign)
                        fail("a rest element cannot have a default value");
                    NodePtr rest = makeNode(NK::RestElement, e->line);
                    rest->a = toPattern(std::move(e->a));
                    n->list.push_back(std::move(rest));
                } else {
                    n->list.push_back(toPattern(std::move(e)));
                }
            }
            return n;
        }
        case NK::ObjectLit: {
            if (expr->parenthesized)
                fail("invalid assignment target");
            NodePtr n = makeNode(NK::ObjectPattern, expr->line);
            for (std::size_t i = patternOnly_.size(); i-- > 0;) {
                bool mine = patternOnly_[i].first == expr.get();
                for (const NodePtr& p : expr->list)
                    mine = mine || patternOnly_[i].first == p.get();
                if (mine)
                    patternOnly_.erase(patternOnly_.begin() + std::ptrdiff_t(i));
            }
            for (NodePtr& p : expr->list) {
                if (p->propKind == PropKind::Spread) {
                    if (&p != &expr->list.back() || p->optional)
                        fail("a rest element must be the last");
                    if (p->a->kind != NK::Identifier && p->a->kind != NK::Member)
                        fail("the rest element of an object pattern must be a variable or a property");
                    NodePtr rest = makeNode(NK::RestElement, p->line);
                    rest->a = toPattern(std::move(p->a));
                    n->list.push_back(std::move(rest));
                    continue;
                }
                if (p->propKind != PropKind::Init)
                    fail("this property cannot be an assignment target");
                p->b = toPattern(std::move(p->b));
                n->list.push_back(std::move(p));
            }
            return n;
        }
        case NK::Assign: {
            if (expr->op != Tok::Assign || expr->parenthesized)
                fail("invalid assignment target");
            NodePtr n = makeNode(NK::AssignPattern, expr->line);
            n->a = toPattern(std::move(expr->a));
            n->b = std::move(expr->b);
            return n;
        }
        case NK::Spread: {
            NodePtr n = makeNode(NK::RestElement, expr->line);
            n->a = toPattern(std::move(expr->a));
            return n;
        }
        case NK::Member: checkTarget(*expr); return expr;
        case NK::Call:
            // (Annex B lets sloppy code have a call here, an error only when it runs; the compiler refuses the rest.)
            checkTarget(*expr);
            return expr;
        case NK::Identifier:
        case NK::Hole:
        case NK::ArrayPattern:
        case NK::ObjectPattern:
        case NK::AssignPattern:
        case NK::RestElement: return expr;
        default: fail("invalid assignment target");
    }
}

// --------------------------------------------------------- expressions ---

NodePtr Parser::expression()
{
    NodePtr first = assignment();
    if (!at(Tok::Comma))
        return first;
    NodePtr n = makeNode(NK::Sequence, first->line);
    n->list.push_back(std::move(first));
    while (eat(Tok::Comma))
        n->list.push_back(assignment());
    return n;
}

NodePtr Parser::assignment()
{
    NestingScope nest(exprDepth_);
    if (nest.tooDeep())
        fail("expression is nested too deeply");
    const std::uint32_t exprStart = cur_.start;
    const std::uint32_t evalBefore = evalCalls_;
    if (at(Tok::Yield) && inGenerator_) {
        if (inParameters_)
            fail("'yield' cannot be used in a generator's parameters");
        NodePtr n = makeNode(NK::Yield, cur_.line);
        advance();
        if (!cur_.newlineBefore) {
            n->prefix = eat(Tok::Star);
            switch (cur_.type) {
                case Tok::RParen:
                case Tok::RBracket:
                case Tok::RBrace:
                case Tok::Comma:
                case Tok::Semicolon:
                case Tok::Colon:
                case Tok::In:
                case Tok::Of:
                case Tok::Eof:
                    if (n->prefix)
                        fail("'yield*' needs an operand");
                    break;
                default: n->a = assignment(); break;
            }
        }
        return n;
    }
    if (known_ && (at(Tok::LParen) || at(Tok::Async) || (identifierLike(cur_.type) && lexer_.mayStart('='))))
        if (const FunctionSummary* known = knownInner(true))
            return stepOver(*known, NK::ArrowExpr);
    const BeforeFunction before = beforeFunction();
    if (at(Tok::Async) && asyncArrowAhead()) {
        const std::uint32_t line = cur_.line;
        advance();
        NodeList params;
        if (at(Tok::LParen)) {
            const FunctionKind kind(*this, false, true);
            params = parameterList();
        } else {
            if (at(Tok::Await) || cur_.text == u"await")
                fail("'await' is not a name here");
            NodePtr param = makeNode(NK::Identifier, cur_.line);
            param->text = cur_.text;
            advance();
            params.push_back(std::move(param));
        }
        NodePtr returnType = at(Tok::Colon) ? typeAnnotation() : nullptr;
        if (cur_.newlineBefore)
            fail("'=>' cannot start a line");
        expect(Tok::Arrow, "'=>'");
        arrowIsAsync_ = true;
        return functionDone(withSource(arrowFromParams(std::move(params), std::move(returnType), line, evalBefore), exprStart), before);
    }

    // `x => ...` and `(a, b) => ...`
    if (identifierLike(cur_.type) && lexer_.mayStart('=')) {
        if (const Token arrow = peek(); arrow.type == Tok::Arrow) {
            if (arrow.newlineBefore)
                fail("'=>' cannot start a line");
            checkReference();
            NodePtr param = makeNode(NK::Identifier, cur_.line);
            param->text = cur_.text;
            const std::uint32_t line = cur_.line;
            advance();
            advance();
            NodeList params;
            params.push_back(std::move(param));
            return functionDone(withSource(arrowFromParams(std::move(params), nullptr, line, evalBefore), exprStart), before);
        }
    }
    if ((at(Tok::LParen) && looksLikeArrow()) || (at(Tok::Lt) && looksLikeGenericArrow())) {
        if (NodePtr n = skimmed(NK::ArrowExpr, false))
            return n;
        const std::uint32_t line = cur_.line;
        NodeList generics;
        if (at(Tok::Lt))
            generics = typeParameterList();
        NodeList params = parameterList();
        NodePtr returnType = typeAnnotation();
        if (cur_.newlineBefore)
            fail("'=>' cannot start a line");
        expect(Tok::Arrow, "'=>'");
        NodePtr arrow = withSource(arrowFromParams(std::move(params), std::move(returnType), line, evalBefore), exprStart);
        arrow->setTypeParams(std::move(generics));
        return functionDone(std::move(arrow), before);
    }

    NodePtr left = conditional();
    if (!isAssignOp(cur_.type))
        return left;

    NodePtr n = makeNode(NK::Assign, left->line);
    n->op = cur_.type;
    advance();
    if (n->op != Tok::Assign)
        checkTarget(*left);
    n->a = (n->op == Tok::Assign) ? toPattern(std::move(left)) : std::move(left);
    n->b = assignment();
    appends_ += n->op == Tok::PlusAssign || (n->op == Tok::Assign && n->b->kind == NK::Binary && n->b->op == Tok::Plus);
    return n;
}

NodePtr Parser::conditional()
{
    NodePtr test = binary(1);
    if (!at(Tok::Question))
        return test;
    NodePtr n = makeNode(NK::Conditional, test->line);
    advance();
    n->a = std::move(test);
    {
        FlagReset allowIn(noIn_);  // between `?` and `:` an `in` is the operator, in the head of a `for` too
        n->b = assignment();
    }
    expect(Tok::Colon, "':'");
    n->c = assignment();
    return n;
}

NodePtr Parser::binary(int minPrecedence)
{
    // `-a ** b` is ambiguous and so an early error; `(-a) ** b` and `++a ** b` begin with something else.
    bool unaryLeft = false;
    switch (cur_.type) {
        case Tok::Bang:
        case Tok::Tilde:
        case Tok::Plus:
        case Tok::Minus:
        case Tok::TypeOf:
        case Tok::Void:
        case Tok::Delete: unaryLeft = true; break;
        case Tok::Await: unaryLeft = inAsync_; break;
        default: break;
    }
    NodePtr left = unary();
    // `#x in o`: the name is the left side of a relational `in` only.
    if (left->kind == NK::Identifier && left->isPrivate && (minPrecedence > kRelationalPrecedence || noIn_))
        fail("a private name is only valid in a member access or before 'in'");
    std::size_t links = 0;
    for (;;) {
        if (++links > kMaxChainLength)
            fail("expression is too long; split it into parts");
        // `as` and `satisfies` bind like a relational operator, and like one
        // they may not start a new line of their own.
        if (typescript_ && (at(Tok::As) || at(Tok::Satisfies)) && !cur_.newlineBefore) {
            if (kRelationalPrecedence < minPrecedence)
                return left;
            NodePtr n = makeNode(NK::AsExpr, left->line);
            n->op = cur_.type;
            advance();
            n->a = std::move(left);
            n->type = typeExpr();
            left = std::move(n);
            unaryLeft = false;
            continue;
        }
        const int prec = precedenceOf(cur_.type);
        if (prec == 0 || prec < minPrecedence)
            return left;
        if (noIn_ && cur_.type == Tok::In)
            return left;  // the `in` of a for-in head, not the operator
        const Tok op = cur_.type;
        if (op == Tok::StarStar && unaryLeft)
            fail("a unary operator needs parentheses before '**'");
        unaryLeft = false;
        advance();
        NodePtr right;
        if (op == Tok::StarStar) {
            // The only right-associative binary operator: `a ** b ** c ...` goes down at each.
            NestingScope nest(exprDepth_);
            if (nest.tooDeep())
                fail("expression is nested too deeply");
            right = binary(prec);
        } else {
            right = binary(prec + 1);
        }
        const bool logical = op == Tok::AndAnd || op == Tok::OrOr || op == Tok::QuestionQuestion;
        // `??` does not mix with `&&` and `||` without parentheses.
        const auto mixes = [&](const Node& side) {
            return side.kind == NK::Logical && !side.parenthesized && ((side.op == Tok::QuestionQuestion) != (op == Tok::QuestionQuestion));
        };
        if (logical && (mixes(*left) || mixes(*right)))
            fail("'?" "?' needs parentheses beside '&&' or '||'");
        NodePtr n = makeNode(logical ? NK::Logical : NK::Binary, left->line);
        n->op = op;
        n->a = std::move(left);
        n->b = std::move(right);
        left = std::move(n);
    }
}

NodePtr Parser::unary()
{
    NestingScope nest(exprDepth_);
    if (nest.tooDeep())
        fail("expression is nested too deeply");
    const std::uint32_t line = cur_.line;
    if (at(Tok::Await) && inAsync_) {
        if (inParameters_)
            fail("'await' cannot be used in an async function's parameters");
        if (module_ && fnDepth_ == 0)
            module_->topLevelAwait = true;
        NodePtr n = makeNode(NK::Await, line);
        advance();
        n->a = unary();
        return n;
    }
    switch (cur_.type) {
        case Tok::Bang:
        case Tok::Tilde:
        case Tok::Plus:
        case Tok::Minus:
        case Tok::TypeOf:
        case Tok::Void:
        case Tok::Delete: {
            NodePtr n = makeNode(NK::Unary, line);
            n->op = cur_.type;
            advance();
            groupStart_ = cur_.start;
            n->a = unary();
            return n;
        }
        case Tok::PlusPlus:
        case Tok::MinusMinus: {
            NodePtr n = makeNode(NK::Update, line);
            n->op = cur_.type;
            n->prefix = true;
            advance();
            n->a = unary();
            checkTarget(*n->a);
            return n;
        }
        default: return postfix();
    }
}

NodePtr Parser::postfix()
{
    const bool pure = cur_.pureBefore;
    NodePtr base = callOrMember(primary(), true);
    if (pure && (base->kind == NK::Call || base->kind == NK::NewExpr))
        base->pureCall = true;
    if ((at(Tok::PlusPlus) || at(Tok::MinusMinus)) && !cur_.newlineBefore) {
        NodePtr n = makeNode(NK::Update, base->line);
        n->op = cur_.type;
        n->prefix = false;
        checkTarget(*base);
        n->a = std::move(base);
        advance();
        return n;
    }
    return base;
}

void Parser::privateMember(Node& member)
{
    // A computed access whose key is the variable holding the private name: every kind of assignment to a member then
    // works the same, and what is different about it is in what such a key does when it is used.
    member.computed = true;
    member.b = makeNode(NK::Identifier, cur_.line);
    member.b->text = ascii("#") + cur_.text;
    member.b->isPrivate = true;
    advance();
}

NodePtr Parser::callOrMember(NodePtr base, bool allowCall)
{
    std::size_t links = 0;
    for (;;) {
        if (++links > kMaxChainLength)
            fail("expression is too long; split it into parts");
        if (at(Tok::Dot)) {
            advance();
            NodePtr n = makeNode(NK::Member, base->line);
            n->nameCol = n->col;  // the property's name; a read is reported where the object starts
            n->col = base->col;
            n->a = std::move(base);
            if (at(Tok::PrivateName) && n->a->kind == NK::SuperExpr)
                fail("'super' has no private names");
            if (at(Tok::PrivateName))
                privateMember(*n);
            else if (at(Tok::StringLit) || at(Tok::Number) || at(Tok::BigIntLit))
                fail("expected a property name after '.'");
            else
                n->text = propertyName();
            base = std::move(n);
        } else if (at(Tok::QuestionDot)) {
            advance();
            if (at(Tok::LParen) && allowCall) {
                NodePtr n = makeNode(NK::Call, base->line);
                n->col = calleeColumn(*base);
                n->optional = true;
                noteCallee(*base);
                n->a = std::move(base);
                n->list = argumentList();
                base = std::move(n);
                continue;
            }
            NodePtr n = makeNode(NK::Member, base->line);
            n->nameCol = at(Tok::LBracket) ? 0 : n->col;
            n->col = base->col;
            n->optional = true;
            n->a = std::move(base);
            if (at(Tok::LBracket)) {
                advance();
                n->computed = true;
                {
                    FlagReset allowIn(noIn_);
                    n->b = expression();
                }
                expect(Tok::RBracket, "']'");
            } else if (at(Tok::PrivateName)) {
                privateMember(*n);
            } else {
                n->text = propertyName();
            }
            base = std::move(n);
        } else if (at(Tok::LBracket)) {
            advance();
            NodePtr n = makeNode(NK::Member, base->line);
            n->col = base->col;
            n->computed = true;
            n->a = std::move(base);
            {
                FlagReset allowIn(noIn_);
                n->b = expression();
            }
            expect(Tok::RBracket, "']'");
            base = std::move(n);
        } else if (at(Tok::LParen) && allowCall) {
            NodePtr n = makeNode(NK::Call, base->line);
            n->col = calleeColumn(*base);
            noteCallee(*base);
            n->a = std::move(base);
            n->list = argumentList();
            base = std::move(n);
        } else if (typescript_ && at(Tok::Bang) && !cur_.newlineBefore) {
            // A non-null assertion. `!=` and `!==` lex as single tokens, so a
            // bare `!` right after an operand can only be this.
            advance();
            NodePtr n = makeNode(NK::NonNull, base->line);
            n->a = std::move(base);
            base = std::move(n);
        } else if (at(Tok::Lt) && allowCall && looksLikeTypeArguments()) {
            NodeList args = typeArguments();
            if (!at(Tok::LParen))
                fail("expected an argument list after type arguments");
            NodePtr n = makeNode(NK::Call, base->line);
            noteCallee(*base);
            n->a = std::move(base);
            n->setTypeParams(std::move(args));
            n->list = argumentList();
            base = std::move(n);
        } else if (at(Tok::Template)) {
            for (const Node* link = base.get(); link && (link->kind == NK::Member || link->kind == NK::Call) && !link->parenthesized; link = link->a.get())
                if (link->optional)
                    fail("a template cannot follow an optional chain");
            NodePtr n = makeNode(NK::Call, base->line);
            noteCallee(*base);
            n->a = std::move(base);
            NodePtr strings = makeNode(NK::TemplateObject, cur_.line);
            strings->writeExtra().strs = cur_.parts->parts;
            strings->writeExtra().raws = cur_.parts->raws;
            strings->writeExtra().noCooked = cur_.parts->badParts;
            NodePtr literal = templateLiteral(true);
            n->list.push_back(std::move(strings));
            for (NodePtr& e : literal->list)
                n->list.push_back(std::move(e));
            base = std::move(n);
        } else {
            return base;
        }
    }
}

NodeList Parser::argumentList(bool executor)
{
    NodeList args;
    FlagReset allowIn(noIn_);
    expect(Tok::LParen, "'('");
    if (executor)
        keepAt_ = cur_.start;
    while (!at(Tok::RParen)) {
        if (eat(Tok::Ellipsis)) {
            NodePtr s = makeNode(NK::Spread, cur_.line);
            s->a = assignment();
            args.push_back(std::move(s));
        } else {
            args.push_back(assignment());
        }
        if (!at(Tok::RParen))
            expect(Tok::Comma, "','");
    }
    advance();
    return args;
}

bool Parser::looksLikeArrow()
{
    if (auto known = arrowAfter_.find(cur_.end); known != arrowAfter_.end())
        return known->second;
    Lexer probe = lexer_;
    int depth = 1;
    Token t;
    Vec<std::size_t> open;
    // The scan guesses at `/` after `}` without knowing whether a block or an object literal ended there; when it guesses
    // a division and the rest is a regular expression that does not lex as tokens, what it scanned was no parameter list.
    try {
        t = probe.next(true);
        // What cannot start a parameter list ends the question here, and so does a name that no `,`, `)`, `=`, `:` or `?`
        // follows: the scan to the closing `)` would lex a parenthesized function (a whole library, often) twice.
        switch (t.type) {
        case Tok::Function: case Tok::LParen: case Tok::Number: case Tok::StringLit: case Tok::Template:
        case Tok::BigIntLit: case Tok::Regex:
            return false;
        case Tok::Identifier: {
            Lexer second = probe;
            const Tok after = second.next(false).type;
            if (after != Tok::Comma && after != Tok::RParen && after != Tok::Assign && after != Tok::Colon &&
                after != Tok::Question)
                return false;
            break;
        }
        default: break;
        }
        while (t.type != Tok::Eof) {
            if (++lookahead_ > lookaheadLimit_)
                fail("source is too deeply parenthesised to parse");
            std::size_t closed = std::size_t(-1);
            if (t.type == Tok::LParen) {
                ++depth;
                open.push_back(probe.offset());
            } else if (t.type == Tok::RParen) {
                if (--depth == 0)
                    break;
                closed = open.back();
                open.pop_back();
            }
            t = probe.next(!operandJustEnded(t.type));
            // A `(` inside, closed: what follows its `)` is known now. A type annotation there is left to a scan of its own.
            if (closed != std::size_t(-1) && !(typescript_ && t.type == Tok::Colon))
                arrowAfter_.emplace(closed, t.type == Tok::Arrow);
        }
    } catch (const Error&) {
        if (lookahead_ > lookaheadLimit_)
            throw;
        return false;
    }
    if (t.type != Tok::RParen)
        return false;
    t = probe.next(false);
    if (t.type == Tok::Arrow)
        return true;
    if (!typescript_ || t.type != Tok::Colon)
        return false;
    // A return type annotation stands between the `)` and the `=>`. Scan over
    // it: anything that closes the enclosing expression first means this was a
    // parenthesised expression after all.
    return scanPastType(probe) == Tok::Arrow;
}

bool Parser::looksLikeGenericArrow()
{
    if (!typescript_)
        return false;
    if (jsx_.enabled) {
        // In TSX `<T>` starts an element: a generic arrow is written `<T,>` or `<T extends U>`.
        Lexer probe = lexer_;
        if (!identifierLike(probe.next(false).type))
            return false;
        const Tok after = probe.next(false).type;
        if (after != Tok::Comma && after != Tok::Extends)
            return false;
    }
    Lexer probe = lexer_;
    return scanPastAngles(probe) && probe.next(false).type == Tok::LParen;
}

bool Parser::looksLikeTypeArguments()
{
    if (!typescript_)
        return false;
    Lexer probe = lexer_;
    if (!scanPastAngles(probe))
        return false;
    const Tok after = probe.next(false).type;
    return after == Tok::LParen || after == Tok::Template;
}

NodePtr Parser::arrowFromParams(NodeList params, NodePtr returnType, std::uint32_t line, std::uint32_t evalBefore)
{
    NodePtr n = makeNode(NK::ArrowExpr, line);
    n->list = std::move(params);
    n->type = std::move(returnType);
    n->isAsync = arrowIsAsync_;
    arrowIsAsync_ = false;
    const FunctionKind kind(*this, false, n->isAsync, true);
    if (at(Tok::LBrace)) {
        FlagReset allowIn(noIn_);
        n->d = block();
        n->nameCol = blockEndLine_ - line;
    } else {
        n->arrowExprBody = true;
        NodePtr body = makeNode(NK::Block, cur_.line);
        NodePtr ret = makeNode(NK::ReturnStmt, cur_.line);
        ret->a = assignment();
        body->list.push_back(std::move(ret));
        n->d = std::move(body);
    }
    n->evalInside = evalCalls_ != evalBefore;
    return n;
}

NodeList Parser::parameterList(bool allowModifiers)
{
    FlagSet inParameters(inParameters_, true);
    NodeList params;
    expect(Tok::LParen, "'('");
    while (!at(Tok::RParen)) {
        const std::uint32_t line = cur_.line;
        if (eat(Tok::Ellipsis)) {
            NodePtr rest = makeNode(NK::RestElement, line);
            rest->a = bindingTarget();
            rest->type = typeAnnotation();
            params.push_back(std::move(rest));
            if (!at(Tok::RParen))
                fail("a rest parameter must be the last");
            continue;
        }

        NodePtr decorators;
        if (legacyDecorators_ && at(Tok::At))
            decorators = decoratorList();

        // `constructor(private readonly x: T)` declares a field as well as a
        // parameter. The modifiers are only legal where a constructor body can
        // receive the assignment.
        Visibility visibility = Visibility::Public;
        bool isParamProp = false;
        bool readOnly = false;
        for (;;) {
            const Tok t = cur_.type;
            if (!typescript_ || (t != Tok::Public && t != Tok::Private && t != Tok::Protected &&
                                 t != Tok::Readonly && t != Tok::Override))
                break;
            const Token after = peek();
            if (!identifierLike(after.type) && after.type != Tok::Readonly &&
                after.type != Tok::LBrace && after.type != Tok::LBracket)
                break;  // the modifier word is really the parameter's name
            if (!allowModifiers)
                fail("parameter properties are only allowed in a constructor");
            if (t == Tok::Readonly)
                readOnly = true;
            else if (t == Tok::Private)
                visibility = Visibility::Private;
            else if (t == Tok::Protected)
                visibility = Visibility::Protected;
            isParamProp = true;
            advance();
        }

        NodePtr target = bindingTarget();
        const bool optional = typescript_ && eat(Tok::Question);
        NodePtr annotation = typeAnnotation();
        NodePtr param = std::move(target);
        if (eat(Tok::Assign)) {
            NodePtr def = makeNode(NK::AssignPattern, line);
            def->a = std::move(param);
            def->b = assignment();
            param = std::move(def);
        }
        param->type = std::move(annotation);
        param->optional = optional;
        param->readOnly = readOnly;
        param->visibility = visibility;
        param->isParamProp = isParamProp;
        param->d = std::move(decorators);
        params.push_back(std::move(param));
        if (!at(Tok::RParen))
            expect(Tok::Comma, "','");
    }
    advance();
    return params;
}

const FunctionSummary* Parser::knownInner(bool isArrow) const
{
    if (!known_ || (part_ && cur_.start == partStart_))
        return nullptr;
    const FunctionSummary* const known = knownAt(cur_.start);
    return known && known->isArrow == isArrow && !known->isMethod ? known : nullptr;
}

/// (While the program itself is read, `skimmed` and `leftMethod` ask for what was read ahead.)
const FunctionSummary* Parser::knownAt(std::uint32_t start) const
{
    if (const auto it = known_->functions.find(start); it != known_->functions.end())
        return &it->second;
    return !skim_ && known_->ahead ? known_->ahead->find(start) : nullptr;
}

/// The node that stands for a function whose tree nobody has.
static NodePtr nodeFor(const FunctionSummary& known, NK kind, std::uint32_t line)
{
    NodePtr n = makeNode(kind, line);
    n->isAsync = known.isAsync;
    n->isGenerator = known.isGenerator;
    NameTable& names = TreeMemory::current().names();
    if (known.name)
        n->text = known.names == &names ? known.name : names.name(known.name->text);
    n->namedExpr = known.namedExpr;
    n->isMethod = known.isMethod;
    n->evalInside = 0;
    n->nameCol = known.lines;
    n->writeExtra().known = &known;
    return n;
}

NodePtr Parser::functionDone(NodePtr n, const BeforeFunction& before)
{
    if (!sink_ || inClass_ || typescript_ || noSourceRanges_ || n->srcStart == keepAt_ || (part_ && n->srcStart == partStart_))
        return n;
    // A function called where it stands is compiled with what is around it: `function () {}()`, `(function () {})()`, and
    // the same with `.call`.
    if (at(Tok::LParen) || at(Tok::Dot) || (at(Tok::RParen) && (lexer_.mayStart('(') || lexer_.mayStart('.'))))
        return n;
    const FunctionSummary* known = sink_->functionRead(*n);
    if (!known)
        return n;
    if (patternOnly_.size() > before.patterns)  // (nothing outside makes a pattern of a literal inside)
        checkPatternOnly();
    const NK kind = n->kind;
    const std::uint32_t line = n->line, col = n->col, start = n->srcStart, end = n->srcEnd;
    // (Not when the token after it has a literal, which would go too.)
    if (!at(Tok::Template) && (!cur_.text.name() || cur_.text.name()->only)) {
        TreeMemory::current().rewind(before.memory);
        peeked_ = false;
    }
    n = nodeFor(*known, kind, line);
    n->col = col;
    n->srcStart = start;
    n->srcEnd = end;
    return n;
}

Parser::~Parser() = default;

void Parser::skim(ProgramFunctions& functions)
{
    if (typescript_ || jsx_.enabled)
        return;
    known_ = &functions;
    skim_ = std::make_unique<PreParser>(static_cast<const TokenReader&>(*this), functions, texts_, checkRegExps_);
}

NodePtr Parser::skimmed(NK kind, bool isDeclaration)
{
    if (!skim_ || cur_.start < skim_->settled() || cur_.start == keepAt_ || cur_.start == groupStart_)
        return nullptr;
    if (known_->ahead && kind == NK::FunctionExpr)
        if (const FunctionSummary* known = known_->ahead->find(cur_.start); known && !known->isArrow && !known->isMethod && known->isDeclaration == isDeclaration) {
            noteNames(*known);
            return stepOver(*known, kind);
        }
    TreeMemory& tree = TreeMemory::current();
    const TreeMemory::Mark before = tree.mark();
    const FunctionSummary* const known = skim_->read(*this, kind == NK::ArrowExpr, isDeclaration, inClass_ != 0, depth_, exprDepth_);
    tree.rewind(before);
    if (!known)
        return nullptr;
    noteNames(*known);
    return stepOver(*known, kind);
}

void Parser::noteNames(const FunctionSummary& known)
{
    if (scriptNames_)
        for (const Name* name : known.mentioned)
            noteName(name->text);
}

NodePtr Parser::leftMethod(std::uint32_t start, std::uint32_t line, PropKind kind, bool async, bool generator)
{
    if (known_ && !(part_ && start == partStart_))
        if (const FunctionSummary* known = knownAt(start); known && known->isMethod)
            return stepOver(*known, NK::FunctionExpr, start);
    if (!skim_ || noSourceRanges_ || line != cur_.line || start < skim_->settled())
        return nullptr;
    if (known_->ahead && !async && !generator && kind != PropKind::Getter && kind != PropKind::Setter)
        if (const FunctionSummary* known = known_->ahead->find(start); known && known->isMethod) {
            noteNames(*known);
            return stepOver(*known, NK::FunctionExpr, start);
        }
    TreeMemory& tree = TreeMemory::current();
    const TreeMemory::Mark before = tree.mark();
    const int accessor = kind == PropKind::Getter ? 0 : kind == PropKind::Setter ? 1 : -1;
    const FunctionSummary* const known = skim_->readMethod(*this, start, async, generator, accessor, inClass_ != 0, depth_, exprDepth_);
    tree.rewind(before);
    if (!known)
        return nullptr;
    noteNames(*known);
    return stepOver(*known, NK::FunctionExpr, start);
}

NodePtr Parser::stepOver(const FunctionSummary& known, NK kind, std::uint32_t start)
{
    NodePtr n = nodeFor(known, kind, cur_.line);
    if (plainFnDepth_ == 0 && known.isArrow && std::any_of(known.mentioned.begin(), known.mentioned.end(), [](const Name* name) { return name->text == u"%newtarget"; }))
        noteModuleError("new.target is for a function");
    ++functions_;
    seek(start + known.size, n->line + known.lines);
    prevEnd_ = start + known.size;
    lexNext(false);
    return withSource(std::move(n), start);
}

NodePtr Parser::functionExpression(bool isDeclaration)
{
    const std::uint32_t start = cur_.start;
    if (texts_ && !noSourceRanges_ && !typescript_ && !module_ && !jsx_.enabled)
        if (const FunctionSummary* known = texts_->find(source_.substr(start), isDeclaration))
            return stepOver(*known, NK::FunctionExpr);
    if (const FunctionSummary* known = knownInner(false))
        return stepOver(*known, NK::FunctionExpr);
    if (NodePtr n = skimmed(NK::FunctionExpr, isDeclaration))
        return n;
    const BeforeFunction before = beforeFunction();
    const std::uint32_t evalBefore = evalCalls_;
    NodePtr n = makeNode(NK::FunctionExpr, cur_.line);
    n->isAsync = eat(Tok::Async);
    expect(Tok::Function, "'function'");
    n->isGenerator = eat(Tok::Star);
    if (identifierLike(cur_.type)) {
        if (isDeclaration)
            checkReference();  // the name is one of the scope around the function
        else if (cur_.escapedKeyword || (at(Tok::Yield) && n->isGenerator) || (at(Tok::Await) && n->isAsync))
            fail("a function expression cannot have this name");
        else if (at(Tok::Export) || (at(Tok::Identifier) && cur_.text == u"import"))
            fail("'" + toUtf8(cur_.text) + "' is a keyword, not a name");
        n->text = cur_.text;
        n->namedExpr = !isDeclaration;
        advance();
    } else if (isDeclaration) {
        fail("a function declaration needs a name");
    }
    const FunctionKind kind(*this, n->isGenerator, n->isAsync);
    const std::uint32_t functions = functions_, argumentsNames = argumentsNames_, appends = appends_;
    if (typescript_ && at(Tok::Lt))
        n->setTypeParams(typeParameterList());
    n->list = parameterList();
    n->type = typeAnnotation();
    if (ambient_) {
        n->declared = true;
        semicolon();
        n->evalInside = evalCalls_ != evalBefore;
        return n;
    }
    n->d = block();
    n->nameCol = blockEndLine_ - n->line;
    n->evalInside = evalCalls_ != evalBefore;
    if (!typescript_ && !module_) {
        n->noArguments = argumentsNames_ == argumentsNames && !n->evalInside;
        n->noFunctions = functions_ == functions && !n->evalInside;
        n->noAppends = appends_ == appends;
    }
    return functionDone(withSource(std::move(n), start), before);
}

/// `@a.b`, `@a.b(arguments)` and `@(expression)`, one after another: the decorators of a class or of a class element.
NodePtr Parser::decoratorList()
{
    NodePtr list = makeNode(NK::Decorators, cur_.line);
    list->prefix = legacyDecorators_;
    if (legacyDecorators_) {
        // What `erase` calls (a function compiled later says here which names it reads).
        noteName(ascii("__legacyDecorateClassTS"));
        noteName(ascii("__legacyDecorateParamTS"));
    }
    while (eat(Tok::At)) {
        if (at(Tok::LParen)) {
            list->list.push_back(primary());
            continue;
        }
        if (!identifierLike(cur_.type))
            fail("expected a name or '(' after '@'");
        checkReference();
        NodePtr d = makeNode(NK::Identifier, cur_.line);
        d->text = cur_.text;
        noteName(d->text);
        advance();
        while (eat(Tok::Dot)) {
            NodePtr member = makeNode(NK::Member, d->line);
            member->a = std::move(d);
            if (at(Tok::PrivateName))
                privateMember(*member);
            else if (at(Tok::StringLit) || at(Tok::Number) || at(Tok::BigIntLit))
                fail("expected a property name after '.'");
            else
                member->text = propertyName();
            d = std::move(member);
        }
        if (at(Tok::LParen)) {
            NodePtr call = makeNode(NK::Call, d->line);
            call->a = std::move(d);
            call->list = argumentList();
            d = std::move(call);
        }
        list->list.push_back(std::move(d));
    }
    return list;
}

NodePtr Parser::classExpression(bool isDeclaration, bool isAbstract)
{
    ++inClass_;
    struct Leave
    {
        std::uint32_t& depth;
        ~Leave() { --depth; }
    } leave{inClass_};
    const std::uint32_t start = cur_.start;
    const std::uint32_t evalBefore = evalCalls_;
    NodePtr decorators = std::move(decorators_);
    if (at(Tok::At)) {
        if (decorators)
            fail("decorators come before 'export' or after it, not both");
        decorators = decoratorList();
    }
    NodePtr n = makeNode(NK::ClassExpr, cur_.line);
    ++functions_;
    n->isAbstract = isAbstract;
    n->d = std::move(decorators);
    expect(Tok::Class, "'class'");
    if (identifierLike(cur_.type)) {
        checkReference();
        n->text = cur_.text;
        advance();
    } else if (isDeclaration) {
        fail("a class declaration needs a name");
    }
    if (typescript_ && at(Tok::Lt))
        n->setTypeParams(typeParameterList());
    if (eat(Tok::Extends)) {
        n->a = callOrMember(primary(), true);
        if (typescript_ && at(Tok::Lt))
            n->a->setTypeParams(typeArguments());
    }
    if (typescript_ && eat(Tok::Implements)) {
        NodePtr heritage = makeNode(NK::HeritageClause, cur_.line);
        do
            heritage->list.push_back(primaryType());
        while (eat(Tok::Comma));
        n->c = std::move(heritage);
    }
    expect(Tok::LBrace, "'{'");

    while (!at(Tok::RBrace)) {
        if (at(Tok::Eof))
            fail("unterminated class body");
        if (eat(Tok::Semicolon))
            continue;

        NodePtr memberDecorators;
        if (at(Tok::At))
            memberDecorators = decoratorList();
        bool isStatic = false;
        bool readOnly = false;
        bool memberAbstract = false;
        bool ambientMember = ambient_;
        Visibility visibility = Visibility::Public;
        // Modifiers, in any order. Each word is a modifier only when something
        // that can follow one comes next; otherwise it names the member.
        for (;;) {
            const Tok t = cur_.type;
            if (!typescript_ && t != Tok::Static)
                break;
            if (t != Tok::Static && t != Tok::Public && t != Tok::Private && t != Tok::Protected &&
                t != Tok::Readonly && t != Tok::Abstract && t != Tok::Override && t != Tok::Declare)
                break;
            const Token after = peek();
            if (after.type == Tok::LParen || after.type == Tok::Assign ||
                after.type == Tok::Colon || after.type == Tok::Semicolon ||
                after.type == Tok::RBrace || after.type == Tok::Question || after.type == Tok::Lt ||
                (after.newlineBefore && t == Tok::Static && after.type == Tok::Eof))
                break;  // the modifier word is really the member's name
            switch (t) {
                case Tok::Static: isStatic = true; break;
                case Tok::Readonly: readOnly = true; break;
                case Tok::Abstract: memberAbstract = true; break;
                case Tok::Private: visibility = Visibility::Private; break;
                case Tok::Protected: visibility = Visibility::Protected; break;
                case Tok::Declare: ambientMember = true; break;
                default: break;
            }
            advance();
        }

        // A method's text starts here: after `static`, with `async`, `get` or `*` and the name.
        const std::uint32_t memberStart = cur_.start, memberLine = cur_.line;
        if (isStatic && at(Tok::LBrace)) {
            if (memberDecorators)
                fail("a static block takes no decorators");
            NodePtr staticBlock = makeNode(NK::StaticBlock, cur_.line);
            staticBlock->isStatic = true;
            const FunctionKind blockKind(*this, false, false);
            inStaticBlock_ = true;
            staticBlock->d = block();
            n->list.push_back(std::move(staticBlock));
            continue;
        }
        // `accessor name`: a field with a getter and a setter. Before a line end, `accessor` is the name of a field.
        bool isAccessor = false;
        if (at(Tok::Identifier) && cur_.text == u"accessor" && !cur_.escaped) {
            const Token after = peek();
            if (!after.newlineBefore && after.type != Tok::LParen && after.type != Tok::Assign && after.type != Tok::Semicolon &&
                after.type != Tok::RBrace && after.type != Tok::Eof &&
                !(typescript_ && (after.type == Tok::Colon || after.type == Tok::Question || after.type == Tok::Bang || after.type == Tok::Lt))) {
                isAccessor = true;
                advance();
            }
        }
        const bool memberAsync = at(Tok::Async) && asyncMethodAhead();
        if (memberAsync)
            advance();
        const bool memberGenerator = eat(Tok::Star);
        PropKind kind = PropKind::Method;
        if (!memberAsync && !memberGenerator && (at(Tok::Get) || at(Tok::Set))) {
            const Token after = peek();
            if (after.type != Tok::LParen && after.type != Tok::Assign &&
                after.type != Tok::Semicolon && after.type != Tok::RBrace && after.type != Tok::Star &&
                after.type != Tok::Colon && after.type != Tok::Question) {
                kind = at(Tok::Get) ? PropKind::Getter : PropKind::Setter;
                advance();
            }
        }

        NodePtr key;
        bool computed = false;
        bool isPrivate = false;
        const std::uint32_t line = cur_.line;
        if (at(Tok::LBracket)) {
            const Token name = peek();
            Lexer probe = ahead_;
            if (typescript_ && identifierLike(name.type) && probe.next(false).type == Tok::Colon) {
                // An index signature declares nothing at run time.
                NodePtr member = typeMember();
                member->isStatic = isStatic;
                n->list.push_back(std::move(member));
                semicolon();
                continue;
            }
            advance();
            computed = true;
            key = assignment();
            expect(Tok::RBracket, "']'");
        } else if (at(Tok::PrivateName)) {
            isPrivate = true;
            key = makeNode(NK::StringLit, line);
            key->text = ascii("#") + cur_.text;
            advance();
        } else {
            key = makeNode(NK::StringLit, line);
            key->text = propertyName();
        }

        if (legacyDecorators_ && memberDecorators && (isPrivate || isAccessor))
            fail("with experimentalDecorators, a private name or an accessor field takes no decorators");
        const bool optional = typescript_ && eat(Tok::Question);
        if (typescript_ && at(Tok::Bang) && !cur_.newlineBefore)
            advance();  // definite assignment; nothing to check here

        if (at(Tok::LParen) || (typescript_ && at(Tok::Lt))) {
            const bool isConstructor = kind == PropKind::Method && !computed && !isStatic &&
                                       key->text == u"constructor";
            if (isAccessor)
                fail("'accessor' is for a field");
            if (isConstructor && memberDecorators)
                fail("a constructor takes no decorators");
            const std::uint32_t memberEvalBefore = evalCalls_;
            NodePtr fn = isConstructor || computed ? nullptr : leftMethod(memberStart, memberLine, kind, memberAsync, memberGenerator);
            if (fn) {
                fn->text = key->text;
            } else {
                fn = makeNode(NK::FunctionExpr, line);
                if (!computed)
                    fn->text = key->text;
                fn->isAsync = memberAsync;
                fn->isGenerator = memberGenerator;
                fn->isMethod = true;
                const FunctionKind functionKind(*this, memberGenerator, memberAsync);
                if (at(Tok::Lt))
                    fn->setTypeParams(typeParameterList());
                fn->list = parameterList(isConstructor);
                if (kind == PropKind::Getter && !fn->list.empty())
                    fail("a getter has no parameters");
                if (kind == PropKind::Setter && (fn->list.size() != 1 || fn->list[0]->kind == NK::RestElement))
                    fail("a setter has one parameter");
                fn->type = typeAnnotation();
                // An abstract or ambient method, and a bare overload signature,
                // declare a type and emit nothing.
                if (memberAbstract || ambientMember || (typescript_ && !at(Tok::LBrace))) {
                    fn->declared = true;
                    semicolon();
                    fn->evalInside = evalCalls_ != memberEvalBefore;
                } else {
                    fn->d = block();
                    fn->evalInside = evalCalls_ != memberEvalBefore;
                    fn = withSource(std::move(fn), memberStart);
                }
            }

            NodePtr m = makeNode(NK::MethodDef, line);
            m->isStatic = isStatic;
            m->computed = computed;
            m->propKind = isConstructor ? PropKind::Constructor : kind;
            m->optional = optional;
            m->visibility = visibility;
            m->isAbstract = memberAbstract;
            m->isPrivate = isPrivate;
            m->declared = fn->declared;
            m->a = std::move(key);
            m->b = std::move(fn);
            m->d = std::move(memberDecorators);
            n->list.push_back(std::move(m));
            continue;
        }

        NodePtr f = makeNode(NK::FieldDef, line);
        f->isStatic = isStatic;
        f->computed = computed;
        f->optional = optional;
        f->readOnly = readOnly;
        f->visibility = visibility;
        f->isAbstract = memberAbstract;
        f->declared = memberAbstract || ambientMember;
        f->isPrivate = isPrivate;
        f->isAccessor = isAccessor;
        f->a = std::move(key);
        f->d = std::move(memberDecorators);
        f->type = typeAnnotation();
        if (eat(Tok::Assign)) {
            const FunctionKind fieldKind(*this, false, false);
            f->b = assignment();
        }
        semicolon();
        n->list.push_back(std::move(f));
    }
    advance();
    n->evalInside = evalCalls_ != evalBefore;
    return withSource(std::move(n), start);
}

/// The numbers from the cursor on as one node, when many follow each other and the tree goes to the compiler.
NodePtr Parser::numberRun()
{
    constexpr std::size_t kMany = 64;
    if (!numberRuns_ || !(at(Tok::Number) || at(Tok::Minus)) || peeked_ || cur_.legacyOctal)
        return nullptr;
    const std::size_t pos = lexer_.offset();
    if (pos <= triedRun_)
        return nullptr;
    const Lexer before = lexer_;
    Vec<double> values;
    if (at(Tok::Number))
        values.push_back(cur_.number);
    if (!lexer_.numberRun(at(Tok::Minus), &values) || values.size() < kMany) {
        triedRun_ = lexer_.offset();  // (not again at each of those few)
        lexer_ = before;
        return nullptr;
    }
    NodePtr n = makeNode(NK::NumberRun, cur_.line);
    n->numbers = TreeMemory::current().own<Vec<double>>(std::move(values));
    advance();
    return n;
}

NodePtr Parser::arrayLiteral()
{
    NodePtr n = makeNode(NK::ArrayLit, cur_.line);
    expect(Tok::LBracket, "'['");
    while (!at(Tok::RBracket)) {
        if (at(Tok::Comma)) {
            advance();
            n->list.push_back(makeNode(NK::Hole, cur_.line));
            continue;
        }
        if (NodePtr run = numberRun()) {
            n->list.push_back(std::move(run));
        } else if (eat(Tok::Ellipsis)) {
            NodePtr s = makeNode(NK::Spread, cur_.line);
            s->a = assignment();
            n->list.push_back(std::move(s));
        } else {
            n->list.push_back(assignment());
        }
        if (!at(Tok::RBracket)) {
            expect(Tok::Comma, "','");
            // (A spread with a comma after it is no rest element, should this turn out to be a pattern.)
            if (n->list.back()->kind == NK::Spread)
                n->list.back()->optional = true;
        }
    }
    advance();
    return n;
}

NodePtr Parser::objectLiteral()
{
    NodePtr n = makeNode(NK::ObjectLit, cur_.line);
    expect(Tok::LBrace, "'{'");
    while (!at(Tok::RBrace)) {
        const std::uint32_t line = cur_.line;
        if (eat(Tok::Ellipsis)) {
            NodePtr p = makeNode(NK::Property, line);
            p->propKind = PropKind::Spread;
            p->a = assignment();
            p->optional = at(Tok::Comma);  // (no rest element of a pattern then)
            n->list.push_back(std::move(p));
            if (!at(Tok::RBrace))
                expect(Tok::Comma, "','");
            continue;
        }

        const std::uint32_t propStart = cur_.start;
        const bool memberAsync = at(Tok::Async) && asyncMethodAhead();
        if (memberAsync)
            advance();
        const bool memberGenerator = eat(Tok::Star);
        PropKind kind = PropKind::Init;
        if (!memberAsync && !memberGenerator && (at(Tok::Get) || at(Tok::Set))) {
            const Token after = peek();
            if (after.type != Tok::Colon && after.type != Tok::Comma && after.type != Tok::RBrace &&
                after.type != Tok::LParen) {
                kind = at(Tok::Get) ? PropKind::Getter : PropKind::Setter;
                advance();
            }
        }

        NodePtr p = makeNode(NK::Property, line);
        p->propKind = kind;
        bool shorthandOk = false;
        if (at(Tok::LBracket)) {
            advance();
            p->computed = true;
            p->a = assignment();
            expect(Tok::RBracket, "']'");
        } else {
            shorthandOk = identifierLike(cur_.type) && !cur_.escapedKeyword && !at(Tok::Export) &&
                          !(at(Tok::Identifier) && cur_.text == u"import") && !(at(Tok::Yield) && inGenerator_) &&
                          !(at(Tok::Await) && (inAsync_ || inStaticBlock_));
            if (at(Tok::PrivateName))
                fail("an object literal has no private names");
            p->text = propertyName();
        }

        if (at(Tok::LParen) || (typescript_ && at(Tok::Lt))) {
            const std::uint32_t evalBefore = evalCalls_;
            NodePtr fn = p->computed ? nullptr : leftMethod(propStart, line, kind, memberAsync, memberGenerator);
            if (fn) {
                fn->text = p->text;
            } else {
                fn = makeNode(NK::FunctionExpr, line);
                fn->text = p->text;
                fn->isAsync = memberAsync;
                fn->isGenerator = memberGenerator;
                fn->isMethod = true;
                const FunctionKind functionKind(*this, memberGenerator, memberAsync);
                if (at(Tok::Lt))
                    fn->setTypeParams(typeParameterList());
                fn->list = parameterList();
                if (kind == PropKind::Getter && !fn->list.empty())
                    fail("a getter has no parameters");
                if (kind == PropKind::Setter && (fn->list.size() != 1 || fn->list[0]->kind == NK::RestElement))
                    fail("a setter has one parameter");
                fn->type = typeAnnotation();
                fn->d = block();
                fn->evalInside = evalCalls_ != evalBefore;
                fn = withSource(std::move(fn), propStart);
            }
            p->b = std::move(fn);
            if (kind == PropKind::Init)
                p->propKind = PropKind::Method;
        } else if (memberAsync || memberGenerator) {
            fail("a generator or async method needs a parameter list");
        } else if (kind != PropKind::Init) {
            fail("an accessor needs a parameter list");
        } else if (eat(Tok::Colon)) {
            p->setsProto = !p->computed && p->text == u"__proto__";
            if (p->setsProto)
                for (const NodePtr& other : n->list)
                    if (other->setsProto && (patternOnly_.empty() || patternOnly_.back().first != n.get()))
                        patternOnly_.emplace_back(n.get(), line);
            p->b = assignment();
        } else {
            // `{ x }` is a read of the variable x, which a keyword cannot be.
            if (!shorthandOk)
                fail("expected ':' after a property name that is no variable's");
            NodePtr id = makeNode(NK::Identifier, line);
            id->text = p->text;
            noteName(id->text);
            if (at(Tok::Assign)) {
                // Only meaningful once the literal is reinterpreted as a
                // destructuring pattern; `toPattern` picks it up from here.
                advance();
                NodePtr def = makeNode(NK::Assign, line);
                def->op = Tok::Assign;
                def->a = std::move(id);
                def->b = assignment();
                p->b = std::move(def);
                patternOnly_.emplace_back(p.get(), line);
            } else {
                p->b = std::move(id);
            }
        }
        n->list.push_back(std::move(p));
        if (!at(Tok::RBrace))
            expect(Tok::Comma, "','");
    }
    advance();
    return n;
}

NodePtr Parser::templateLiteral(bool tagged)
{
    const TemplateText& text = *cur_.parts;
    if (!tagged && !text.badParts.empty())
        throw Error(ErrorCode::SyntaxError, std::string(text.badEscape));
    NodePtr n = makeNode(NK::TemplateLit, cur_.line);
    n->writeExtra().strs = text.parts;
    for (const std::string_view raw : text.exprs) {
        Parser sub(raw, name_);
        sub.noSourceRanges_ = true;
        sub.depth_ = depth_;
        sub.exprDepth_ = exprDepth_;
        sub.typescript_ = typescript_;
        sub.inGenerator_ = inGenerator_;
        sub.inAsync_ = inAsync_;
        sub.jsx_ = jsx_;
        sub.scriptNames_ = scriptNames_;
        NodePtr e = sub.expression();
        jsxUsed_ |= sub.jsxUsed_;
        scriptNamesUsed_ |= sub.scriptNamesUsed_;
        evalCalls_ += sub.evalCalls_;
        functions_ += sub.functions_;
        argumentsNames_ += sub.argumentsNames_;
        appends_ += sub.appends_;
        n->list.push_back(std::move(e));
    }
    advance();
    return n;
}

NodePtr Parser::primary()
{
    FlagReset allowIn(noIn_);
    const std::uint32_t line = cur_.line;
    switch (cur_.type) {
        case Tok::Number: {
            NodePtr n = makeNode(NK::NumberLit, line);
            n->number = cur_.number;
            n->legacyOctal = cur_.legacyOctal;
            advance();
            return n;
        }
        case Tok::StringLit: {
            NodePtr n = makeNode(NK::StringLit, line);
            n->text = cur_.text;
            n->legacyOctal = cur_.legacyOctal;
            n->computed = cur_.escaped;
            advance();
            return n;
        }
        case Tok::BigIntLit: {
            NodePtr n = makeNode(NK::BigIntLit, line);
            n->text = cur_.text;
            advance();
            return n;
        }
        case Tok::Template: return templateLiteral();
        case Tok::True:
        case Tok::False: {
            NodePtr n = makeNode(NK::BoolLit, line);
            n->number = at(Tok::True) ? 1 : 0;
            advance();
            return n;
        }
        case Tok::Null: {
            NodePtr n = makeNode(NK::NullLit, line);
            advance();
            return n;
        }
        case Tok::This: {
            NodePtr n = makeNode(NK::ThisExpr, line);
            advance();
            return n;
        }
        case Tok::Super: {
            NodePtr n = makeNode(NK::SuperExpr, line);
            advance();
            if (!typescript_ && !at(Tok::Dot) && !at(Tok::LBracket) && !at(Tok::LParen))
                fail("'super' keyword unexpected here");
            return n;
        }
        case Tok::Function: return functionExpression(false);
        case Tok::Class:
        case Tok::At: return classExpression(false, false);
        case Tok::LBracket: return arrayLiteral();
        case Tok::LBrace: return objectLiteral();
        case Tok::Slash:
        case Tok::SlashAssign:
            // Only a parser knows an operand is wanted here: what was read as a division is the start of a literal.
            lexer_.rescanAsRegex(cur_);
            peeked_ = false;
            TreeMemory::current().column = cur_.col;
            if (!at(Tok::Regex))
                fail("unterminated regular expression literal");
            [[fallthrough]];
        case Tok::Regex: {
            const std::size_t close = cur_.text.str().rfind(u'/');
            NodePtr n = makeNode(NK::RegExpLit, line);
            n->text = TreeMemory::current().literal(cur_.text.str().substr(1, close - 1));
            n->writeExtra().strs.push_back(treeText(StringView(cur_.text).substr(close + 1)));
            std::string error;
            if (checkRegExps_ && regex::literalError(n->text, n->extra().strs[0], error))
                fail("invalid regular expression: " + error);
            advance();
            return n;
        }
        case Tok::Async:
            if (asyncFunctionAhead())
                return functionExpression(false);
            break;
        case Tok::PrivateName: {
            // Only `#x in o`.
            NodePtr n = makeNode(NK::Identifier, line);
            n->text = ascii("#") + cur_.text;
            n->isPrivate = true;
            advance();
            if (!at(Tok::In))
                fail("a private name is only valid in a member access or before 'in'");
            return n;
        }
        case Tok::New: {
            advance();
            if (eat(Tok::Dot)) {
                if (cur_.text != u"target" || cur_.escaped)
                    fail("expected 'new.target'");
                advance();
                if (plainFnDepth_ == 0)
                    noteModuleError("new.target is for a function");
                return makeNode(NK::NewTarget, line);
            }
            NestingScope nest(exprDepth_);
            if (nest.tooDeep())
                fail("expression is nested too deeply");
            NodePtr n = makeNode(NK::NewExpr, line);
            if (at(Tok::Identifier) && cur_.text == u"import" && !cur_.escaped) {
                Token after = peek();
                Lexer probe = ahead_;
                if (after.type == Tok::Dot) {
                    // (`new import.defer(x)` and `new import.source(x)` likewise.)
                    after = probe.next(false);
                    after = after.text == u"defer" || after.text == u"source" ? probe.next(false) : Token{};
                }
                if (after.type == Tok::LParen)
                    fail("'new' cannot take an import()");
            }
            n->a = callOrMember(primary(), false);
            for (const Node* p = n->a.get(); p && !p->parenthesized && (p->kind == NK::Member || p->kind == NK::Call); p = p->a.get())
                if (p->optional)
                    fail("'new' cannot take an optional chain");
            n->col = calleeColumn(*n->a);  // `new X()` is reported where X is named
            if (at(Tok::Lt) && looksLikeTypeArguments())
                n->setTypeParams(typeArguments());
            if (at(Tok::LParen))
                n->list = argumentList(n->a->kind == NK::Identifier && n->a->text == u"Promise");
            return n;
        }
        case Tok::LParen: {
            advance();
            groupStart_ = cur_.start;
            NodePtr inner = expression();
            expect(Tok::RParen, "')'");
            // (A member or a call for the optional chain it ends; a name because it then gives no name to a function
            // assigned to it; the others because they are no assignment pattern.)
            if (inner->kind == NK::Member || inner->kind == NK::Call || inner->kind == NK::ArrayLit || inner->kind == NK::ObjectLit ||
                inner->kind == NK::Assign || inner->kind == NK::Logical || inner->kind == NK::Identifier)
                inner->parenthesized = true;
            return inner;
        }
        case Tok::Lt:
            if (jsx_.enabled)
                return jsxElement();
            break;
        default: break;
    }
    if (at(Tok::Identifier) && cur_.text == u"import" && !cur_.escaped) {
        // `import(specifier)` and `import.meta`: what the module's `%module` gives.
        const Tok after = peek().type;
        if (after == Tok::LParen || after == Tok::Dot) {
            advance();
            NodePtr module = makeNode(NK::Identifier, line);
            module->text = ascii("%module");
            NodePtr member = makeNode(NK::Member, line);
            member->a = std::move(module);
            member->text = ascii("import");
            if (eat(Tok::Dot)) {
                // `import.defer(x)` and `import.source(x)`: `%module.importDefer` and `%module.importSource`.
                Lexer call = lexer_;
                const bool phase = !cur_.escaped && (cur_.text == u"defer" || cur_.text == u"source") && call.next(false).type == Tok::LParen;
                if (phase) {
                    member->text = ascii(cur_.text == u"defer" ? "importDefer" : "importSource");
                    advance();
                } else {
                    if (cur_.text != u"meta" || cur_.escaped)
                        fail("expected 'import.meta'");
                    if (!module_ && !part_)
                        fail("import.meta is for a module");
                    advance();
                    member->text = ascii("meta");
                    return member;
                }
            }
            NodePtr call = makeNode(NK::Call, line);
            call->a = std::move(member);
            call->list = argumentList();
            if (call->list.empty() || call->list.size() > 2)
                fail("import() takes a specifier and an optional options object");
            for (const NodePtr& argument : call->list)
                if (argument->kind == NK::Spread)
                    fail("import() takes no spread argument");
            return call;
        }
    }
    if (identifierLike(cur_.type)) {
        checkReference();
        NodePtr n = makeNode(NK::Identifier, line);
        n->text = cur_.text;
        noteName(n->text);
        advance();
        return n;
    }
    fail(std::string("unexpected ") + tokenName(cur_.type));
}

// ------------------------------------------------------------------- JSX ---

namespace {

bool endsWith(std::string_view s, std::string_view suffix)
{
    return s.size() >= suffix.size() && s.substr(s.size() - suffix.size()) == suffix;
}

bool jsxIdentStart(unsigned char c) { return std::isalpha(c) || c == '_' || c == '$' || c >= 0x80; }
bool jsxIdentPart(unsigned char c) { return jsxIdentStart(c) || std::isdigit(c) || c == '-'; }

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

/// `&amp;`, `&#123;` and `&#x7B;` in JSX text and attribute strings, as HTML reads them; an unknown one stays as written.
std::string decodeEntities(std::string_view in)
{
    static const struct
    {
        const char* name;
        std::uint32_t cp;
    } kNamed[] = {
        {"amp", '&'}, {"lt", '<'}, {"gt", '>'}, {"quot", '"'}, {"apos", '\''}, {"nbsp", 0xA0}, {"copy", 0xA9},
        {"reg", 0xAE}, {"trade", 0x2122}, {"hellip", 0x2026}, {"mdash", 0x2014}, {"ndash", 0x2013}, {"lsquo", 0x2018},
        {"rsquo", 0x2019}, {"ldquo", 0x201C}, {"rdquo", 0x201D}, {"laquo", 0xAB}, {"raquo", 0xBB}, {"times", 0xD7},
        {"divide", 0xF7}, {"middot", 0xB7}, {"bull", 0x2022}, {"larr", 0x2190}, {"rarr", 0x2192}, {"uarr", 0x2191},
        {"darr", 0x2193}, {"euro", 0x20AC}, {"pound", 0xA3}, {"yen", 0xA5}, {"cent", 0xA2}, {"deg", 0xB0},
        {"plusmn", 0xB1}, {"para", 0xB6}, {"sect", 0xA7}, {"shy", 0xAD}, {"ensp", 0x2002}, {"emsp", 0x2003},
        {"thinsp", 0x2009}, {"zwj", 0x200D}, {"zwnj", 0x200C}, {"check", 0x2713}, {"hearts", 0x2665}, {"star", 0x2606},
    };
    std::string out;
    out.reserve(in.size());
    for (std::size_t i = 0; i < in.size(); ++i) {
        if (in[i] != '&') {
            out += in[i];
            continue;
        }
        const std::size_t semi = in.find(';', i + 1);
        if (semi == std::string_view::npos || semi - i > 10) {
            out += '&';
            continue;
        }
        const std::string_view body = in.substr(i + 1, semi - i - 1);
        std::uint32_t cp = 0;
        bool ok = false;
        if (body.size() > 1 && body[0] == '#') {
            const bool hex = body[1] == 'x' || body[1] == 'X';
            const std::string_view digits = body.substr(hex ? 2 : 1);
            ok = !digits.empty();
            for (char c : digits) {
                const int d = std::isdigit(static_cast<unsigned char>(c)) ? c - '0'
                              : hex && std::isxdigit(static_cast<unsigned char>(c)) ? (std::tolower(c) - 'a' + 10) : -1;
                if (d < 0 || cp > 0x10FFFF) {
                    ok = false;
                    break;
                }
                cp = cp * (hex ? 16 : 10) + std::uint32_t(d);
            }
            ok = ok && cp <= 0x10FFFF;
        } else {
            for (const auto& e : kNamed)
                if (body == e.name) {
                    cp = e.cp;
                    ok = true;
                }
        }
        if (!ok) {
            out += '&';
            continue;
        }
        appendUtf8(out, cp);
        i = semi;
    }
    return out;
}

/// JSX text as React sees it: each line trimmed of the spaces and tabs at its ends (but the first line's start and the
/// last line's end), empty lines dropped, the rest joined by one space. Empty: no child.
std::string cleanJsxText(const std::string& text)
{
    Vec<std::string> lines;
    std::size_t start = 0;
    for (std::size_t i = 0; i <= text.size(); ++i) {
        if (i == text.size() || text[i] == '\n' || text[i] == '\r') {
            lines.push_back(text.substr(start, i - start));
            if (i + 1 < text.size() && text[i] == '\r' && text[i + 1] == '\n')
                ++i;
            start = i + 1;
        }
    }
    std::size_t lastNonEmpty = 0;
    for (std::size_t i = 0; i < lines.size(); ++i)
        if (lines[i].find_first_not_of(" \t") != std::string::npos)
            lastNonEmpty = i;
    std::string out;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        std::string line = lines[i];
        for (char& c : line)
            if (c == '\t')
                c = ' ';
        if (i != 0)
            line.erase(0, line.find_first_not_of(' ') == std::string::npos ? line.size() : line.find_first_not_of(' '));
        if (i + 1 != lines.size()) {
            const std::size_t last = line.find_last_not_of(' ');
            line.erase(last == std::string::npos ? 0 : last + 1);
        }
        if (line.empty())
            continue;
        if (i != lastNonEmpty)
            line += ' ';
        out += line;
    }
    return out;
}

/// `a.b.c` as member reads; `this` as the receiver.
NodePtr memberChain(const String& dotted, std::uint32_t line)
{
    NodePtr out;
    std::size_t start = 0;
    for (;;) {
        const std::size_t dot = dotted.find(u'.', start);
        String part = dotted.substr(start, dot == String::npos ? String::npos : dot - start);
        if (!out) {
            out = part == u"this" ? makeNode(NK::ThisExpr, line) : identifier(part, line);
        } else {
            NodePtr m = makeNode(NK::Member, line);
            m->a = std::move(out);
            m->text = std::move(part);
            out = std::move(m);
        }
        if (dot == String::npos)
            return out;
        start = dot + 1;
    }
}

/// The word after `@jsx<tag>` in a comment, or empty.
std::string jsxPragma(std::string_view src, std::string_view tag)
{
    std::string key = "@jsx";
    key += tag;
    for (std::size_t at = src.find(key); at != std::string_view::npos; at = src.find(key, at + 1)) {
        std::size_t i = at + key.size();
        if (i >= src.size() || (src[i] != ' ' && src[i] != '\t'))
            continue;  // `@jsxFrag` is no `@jsx`
        while (i < src.size() && (src[i] == ' ' || src[i] == '\t'))
            ++i;
        const std::size_t start = i;
        while (i < src.size() && (std::isalnum(static_cast<unsigned char>(src[i])) || std::strchr("_$.@/-", src[i])))
            ++i;
        if (i > start)
            return std::string(src.substr(start, i - start));
    }
    return {};
}

}  // namespace

void Parser::configureJsx(bool always)
{
    jsx_.enabled = always || endsWith(name_, ".jsx") || endsWith(name_, ".tsx");
    if (!jsx_.enabled)
        return;
    jsx_.factory = ascii("React.createElement");
    jsx_.fragment = ascii("React.Fragment");
    jsx_.importSource = ascii("react");
    if (source_.find("@jsx") == std::string_view::npos)
        return;
    const std::string runtime = jsxPragma(source_, "Runtime");
    const std::string factory = jsxPragma(source_, "");
    const std::string fragment = jsxPragma(source_, "Frag");
    const std::string importSource = jsxPragma(source_, "ImportSource");
    // A factory named without a runtime means the classic one, as in Babel and TypeScript.
    jsx_.automatic = runtime.empty() ? factory.empty() : runtime == "automatic";
    for (std::size_t at = source_.find("@jsxDev"); at != std::string_view::npos; at = source_.find("@jsxDev", at + 1)) {
        const std::size_t end = at + 7;
        if (end >= source_.size() || !(std::isalnum(static_cast<unsigned char>(source_[end])) || source_[end] == '_'))
            jsx_.dev = true;
    }
    if (!factory.empty())
        jsx_.factory = fromUtf8(factory);
    if (!fragment.empty())
        jsx_.fragment = fromUtf8(fragment);
    if (!importSource.empty())
        jsx_.importSource = fromUtf8(importSource);
}

void Parser::jsxFail(const std::string& message) const { Lexer::fail(name_, jsxLine_, message); }

void Parser::jsxSkipSpace()
{
    while (jsxPos_ < source_.size()) {
        const char c = source_[jsxPos_];
        if (c == '\n') {
            ++jsxLine_;
            ++jsxPos_;
        } else if (c == ' ' || c == '\t' || c == '\r') {
            ++jsxPos_;
        } else if (c == '/' && jsxPos_ + 1 < source_.size() && source_[jsxPos_ + 1] == '/') {
            while (jsxPos_ < source_.size() && source_[jsxPos_] != '\n')
                ++jsxPos_;
        } else if (c == '/' && jsxPos_ + 1 < source_.size() && source_[jsxPos_ + 1] == '*') {
            const std::size_t end = source_.find("*/", jsxPos_ + 2);
            if (end == std::string_view::npos)
                jsxFail("unterminated comment");
            for (std::size_t i = jsxPos_; i < end; ++i)
                jsxLine_ += source_[i] == '\n';
            jsxPos_ = end + 2;
        } else {
            return;
        }
    }
}

std::string Parser::jsxName(bool tag)
{
    std::string out;
    for (;;) {
        if (jsxPos_ >= source_.size() || !jsxIdentStart(static_cast<unsigned char>(source_[jsxPos_])))
            jsxFail(tag ? "expected an element name after '<'" : "expected an attribute name");
        while (jsxPos_ < source_.size() && jsxIdentPart(static_cast<unsigned char>(source_[jsxPos_])))
            out += source_[jsxPos_++];
        if (jsxPos_ < source_.size() && source_[jsxPos_] == ':') {
            if (tag)
                jsxFail("JSX namespace names such as '" + out + ":...' are not supported");
            out += source_[jsxPos_++];
            continue;
        }
        if (tag && jsxPos_ < source_.size() && source_[jsxPos_] == '.') {
            out += source_[jsxPos_++];
            continue;
        }
        return out;
    }
}

NodePtr Parser::jsxBraced(bool allowSpread, bool& spread)
{
    spread = false;
    seek(jsxPos_, jsxLine_);
    prevEnd_ = std::uint32_t(jsxPos_);
    lexNext(true);
    NodePtr e;
    if (!at(Tok::RBrace)) {
        if (allowSpread && eat(Tok::Ellipsis))
            spread = true;
        FlagReset allowIn(noIn_);
        e = assignment();
        if (!at(Tok::RBrace))
            fail("expected '}' to close the JSX expression");
    }
    jsxPos_ = cur_.end;
    jsxLine_ = cur_.line;
    return e;
}

NodePtr Parser::jsxElement()
{
    jsxPos_ = cur_.end;
    jsxLine_ = cur_.line;
    NodePtr n = jsxElementAt();
    seek(jsxPos_, jsxLine_);
    prevEnd_ = std::uint32_t(jsxPos_);
    lexNext(false);
    return n;
}

NodePtr Parser::jsxElementAt()
{
    if (++depth_ > 1000)
        jsxFail("JSX is nested too deeply");
    struct Depth
    {
        std::size_t& d;
        ~Depth() { --d; }
    } depthGuard{depth_};
    const std::uint32_t line = jsxLine_;
    jsxSkipSpace();
    const bool fragment = jsxPos_ < source_.size() && source_[jsxPos_] == '>';
    std::string name;
    struct Attr
    {
        String name;   ///< empty for a spread
        NodePtr value;
    };
    Vec<Attr> attrs;
    bool selfClosing = false;
    if (fragment) {
        ++jsxPos_;
    } else {
        name = jsxName(true);
        for (;;) {
            jsxSkipSpace();
            if (jsxPos_ >= source_.size())
                jsxFail("unterminated JSX element <" + name + ">");
            const char c = source_[jsxPos_];
            if (c == '/') {
                ++jsxPos_;
                jsxSkipSpace();
                if (jsxPos_ >= source_.size() || source_[jsxPos_] != '>')
                    jsxFail("expected '>' after '/' in <" + name + ">");
                ++jsxPos_;
                selfClosing = true;
                break;
            }
            if (c == '>') {
                ++jsxPos_;
                break;
            }
            if (c == '{') {
                ++jsxPos_;
                bool spread = false;
                NodePtr e = jsxBraced(true, spread);
                if (!spread || !e)
                    jsxFail("expected '...' in a JSX attribute spread");
                attrs.push_back(Attr{String(), std::move(e)});
                continue;
            }
            const std::uint32_t attrLine = jsxLine_;
            String attrName = fromUtf8(jsxName(false));
            jsxSkipSpace();
            NodePtr value;
            if (jsxPos_ < source_.size() && source_[jsxPos_] == '=') {
                ++jsxPos_;
                jsxSkipSpace();
                const char q = jsxPos_ < source_.size() ? source_[jsxPos_] : '\0';
                if (q == '"' || q == '\'') {
                    const std::size_t end = source_.find(q, jsxPos_ + 1);
                    if (end == std::string_view::npos)
                        jsxFail("unterminated JSX attribute string");
                    const std::string_view raw = source_.substr(jsxPos_ + 1, end - jsxPos_ - 1);
                    for (char ch : raw)
                        jsxLine_ += ch == '\n';
                    value = stringLiteral(fromUtf8(decodeEntities(raw)), attrLine);
                    jsxPos_ = end + 1;
                } else if (q == '{') {
                    ++jsxPos_;
                    bool spread = false;
                    value = jsxBraced(false, spread);
                    if (!value)
                        jsxFail("a JSX attribute value in braces cannot be empty");
                } else if (q == '<') {
                    ++jsxPos_;
                    value = jsxElementAt();
                } else {
                    jsxFail("expected a string, '{' or an element after '='");
                }
            } else {
                value = makeNode(NK::BoolLit, attrLine);
                value->number = 1;
            }
            attrs.push_back(Attr{std::move(attrName), std::move(value)});
        }
    }

    NodeList children;
    if (!selfClosing) {
        for (;;) {
            const std::size_t textStart = jsxPos_;
            const std::uint32_t textLine = jsxLine_;
            while (jsxPos_ < source_.size() && source_[jsxPos_] != '<' && source_[jsxPos_] != '{') {
                if (source_[jsxPos_] == '>' || source_[jsxPos_] == '}')
                    jsxFail(std::string("unexpected '") + source_[jsxPos_] + "' in JSX text (write {'" + source_[jsxPos_] + "'})");
                jsxLine_ += source_[jsxPos_] == '\n';
                ++jsxPos_;
            }
            if (jsxPos_ > textStart) {
                const std::string text = cleanJsxText(decodeEntities(source_.substr(textStart, jsxPos_ - textStart)));
                if (!text.empty())
                    children.push_back(stringLiteral(fromUtf8(text), textLine));
            }
            if (jsxPos_ >= source_.size())
                jsxFail(fragment ? "unterminated JSX fragment" : "unterminated JSX element <" + name + ">");
            if (source_[jsxPos_] == '{') {
                ++jsxPos_;
                const std::uint32_t exprLine = jsxLine_;
                bool spread = false;
                NodePtr e = jsxBraced(true, spread);
                if (!e)
                    continue;  // `{}` or `{/* a comment */}`
                if (spread) {
                    NodePtr s = makeNode(NK::Spread, exprLine);
                    s->a = std::move(e);
                    e = std::move(s);
                }
                children.push_back(std::move(e));
                continue;
            }
            ++jsxPos_;  // '<'
            std::size_t peek = jsxPos_;
            while (peek < source_.size() && (source_[peek] == ' ' || source_[peek] == '\t' || source_[peek] == '\n' || source_[peek] == '\r'))
                ++peek;
            if (peek < source_.size() && source_[peek] == '/') {
                jsxSkipSpace();
                ++jsxPos_;
                jsxSkipSpace();
                std::string closing;
                if (jsxPos_ < source_.size() && source_[jsxPos_] != '>')
                    closing = jsxName(true);
                if (closing != name)
                    jsxFail(fragment ? "expected '</>' to close the fragment, not '</" + closing + ">'"
                                     : "expected '</" + name + ">' to close <" + name + ">, not '</" + closing + ">'");
                jsxSkipSpace();
                if (jsxPos_ >= source_.size() || source_[jsxPos_] != '>')
                    jsxFail("expected '>'");
                ++jsxPos_;
                break;
            }
            children.push_back(jsxElementAt());
        }
    }

    // The type: a lower-case name (or one with a '-') is an intrinsic element's tag; else a component, read by name.
    NodePtr type;
    if (fragment) {
        if (jsx_.automatic) {
            jsxUsed_ |= 4;
            type = identifier(ascii("%Fragment"), line);
        } else {
            type = memberChain(jsx_.fragment, line);
        }
    } else if ((std::islower(static_cast<unsigned char>(name[0])) && name.find('.') == std::string::npos) ||
               name.find('-') != std::string::npos) {
        type = stringLiteral(fromUtf8(name), line);
    } else {
        type = memberChain(fromUtf8(name), line);
    }

    NodePtr props = makeNode(NK::ObjectLit, line);
    NodePtr key;
    bool spreadSeen = false;
    for (Attr& a : attrs) {
        NodePtr p = makeNode(NK::Property, line);
        if (a.name.empty()) {
            spreadSeen = true;
            p->propKind = PropKind::Spread;
            p->a = std::move(a.value);
        } else if (jsx_.automatic && !spreadSeen && a.name == u"key") {
            // The key goes apart (the third argument); after a spread it stays a prop, so that the spread cannot undo it.
            key = std::move(a.value);
            continue;
        } else {
            p->text = std::move(a.name);
            p->b = std::move(a.value);
        }
        props->list.push_back(std::move(p));
    }

    NodePtr call = makeNode(NK::Call, line);
    if (jsx_.automatic) {
        const bool many = children.size() > 1 || (children.size() == 1 && children[0]->kind == NK::Spread);
        if (children.size() == 1 && !many) {
            NodePtr p = makeNode(NK::Property, line);
            p->text = ascii("children");
            p->b = std::move(children[0]);
            props->list.push_back(std::move(p));
        } else if (many) {
            NodePtr list = makeNode(NK::ArrayLit, line);
            list->list = std::move(children);
            NodePtr p = makeNode(NK::Property, line);
            p->text = ascii("children");
            p->b = std::move(list);
            props->list.push_back(std::move(p));
        }
        if (jsx_.dev) {
            // jsxDEV(type, props, key, isStaticChildren, source, self), as Bun emits it.
            jsxUsed_ |= 1;
            call->a = identifier(ascii("%jsxDEV"), line);
            call->list.push_back(std::move(type));
            call->list.push_back(std::move(props));
            call->list.push_back(key ? std::move(key) : identifier(ascii("undefined"), line));
            NodePtr isStatic = makeNode(NK::BoolLit, line);
            isStatic->number = many ? 1 : 0;
            call->list.push_back(std::move(isStatic));
            call->list.push_back(identifier(ascii("undefined"), line));
            call->list.push_back(makeNode(NK::ThisExpr, line));
            return call;
        }
        jsxUsed_ |= many ? 2 : 1;
        call->a = identifier(ascii(many ? "%jsxs" : "%jsx"), line);
        call->list.push_back(std::move(type));
        call->list.push_back(std::move(props));
        if (key)
            call->list.push_back(std::move(key));
    } else {
        call->a = memberChain(jsx_.factory, line);
        call->list.push_back(std::move(type));
        if (props->list.empty())
            call->list.push_back(makeNode(NK::NullLit, line));
        else
            call->list.push_back(std::move(props));
        for (NodePtr& c : children)
            call->list.push_back(std::move(c));
    }
    return call;
}

}  // namespace ecmascript
}  // namespace internal
}  // namespace script
