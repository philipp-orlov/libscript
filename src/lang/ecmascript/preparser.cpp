// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

#include "script/internal/ecmascript/preparser.hpp"

#include "script/internal/ecmascript/operators.hpp"
#include "script/internal/ecmascript/regexp.hpp"
#include "script/internal/ecmascript/skim_ahead.hpp"
#include "script/internal/stack_guard.hpp"

#include <algorithm>
#include <utility>

namespace script {
namespace internal {
namespace ecmascript {

template <class Read>
const FunctionSummary* PreParser::reading(const TokenReader& tokens, bool inClass, std::size_t depth, std::size_t exprDepth, const Read& read)
{
    static_cast<TokenReader&>(*this) = tokens;
    const bool htmlBefore = lexer_.sawHtmlComment();
    lexer_.skim();
    ahead_.skim();
    failed_ = pieces_ = noIn_ = false;
    covers_ = 0;
    depth_ = depth, exprDepth_ = exprDepth, inClass_ = inClass;
    const std::uint32_t start = cur_.start, line = cur_.line;
    settled_ = prevEnd_ = start;
    const FunctionSummary* known = nullptr;
    try {
        known = read(start, line);
        if (lexer_.sawHtmlComment() != htmlBefore)
            fail();
        // (A private name of no class: the parser says so. Whether the classes around have it, the compiler looks.)
        if (!inClass)
            for (const Name* name : mentions_)
                if (name->text[0] == u'#')
                    fail();
    } catch (const Error&) {
        fail();  // (of the lexer)
    }
    if (failed_)
        known = nullptr;
    for (std::size_t i = decls_.size(); i-- > 0;)  // (there are some when it gave up)
        decls_[i].name->decl = decls_[i].outer;
    decls_.clear();
    settled_ = std::max(settled_, prevEnd_);
    fn_ = nullptr;
    scope_ = 0;
    mentions_.clear();
    stored_.clear();
    labels_.clear();
    loopLabels_.clear();
    return known;
}

const FunctionSummary* PreParser::read(const TokenReader& tokens, bool isArrow, bool isDeclaration, bool inClass, std::size_t depth, std::size_t exprDepth)
{
    return reading(tokens, inClass, depth, exprDepth, [&](std::uint32_t start, std::uint32_t line) {
        return isArrow ? arrow(start, line, true) : function(start, line, isDeclaration, true);
    });
}

const FunctionSummary* PreParser::readMethod(const TokenReader& tokens, std::uint32_t start, bool async, bool generator, int accessor, bool inClass,
                                             std::size_t depth, std::size_t exprDepth)
{
    return reading(tokens, inClass, depth, exprDepth,
                   [&](std::uint32_t, std::uint32_t line) { return method(start, line, async, generator, accessor, kSuper); });
}

// ------------------------------------------------------------- tokens ---

/// What follows is the end of the source, for whoever asks: every loop ends, and nothing more is read.
void PreParser::fail() noexcept
{
    failed_ = true;
    cur_.type = Tok::Eof;
    cur_.text = NameRef();
}

void PreParser::advance()
{
    if (failed_)
        return;
    prevEnd_ = cur_.end;
    prevLine_ = cur_.line;
    TokenReader::read();
}

bool PreParser::eat(Tok t)
{
    if (cur_.type != t)
        return false;
    advance();
    return true;
}

void PreParser::expect(Tok t)
{
    if (!eat(t))
        fail();
}

void PreParser::semicolon()
{
    if (!eat(Tok::Semicolon) && !at(Tok::RBrace) && !at(Tok::Eof) && !cur_.newlineBefore)
        fail();
}

void PreParser::back(const Place& to)
{
    if (failed_)
        return;
    settled_ = std::max(settled_, prevEnd_);
    seek(to.start, to.line, to.lineStart);
    TokenReader::read();
    mentions_.resize(to.mentions);
    stored_.resize(to.stored);
    covers_ = to.covers;
    fn_->mark = names_.newMark();
}

// -------------------------------------------------------------- names ---

void PreParser::declare(Name* name, Bind kind)
{
    if (kind == Bind::Var) {
        for (std::uint32_t d = name->decl; d > fn_->decls; d = decls_[d - 1].outer)
            if (decls_[d - 1].kind == Bind::Lexical)
                return fail();
        if (name->decl > scope_)
            return;
    } else if (name->decl > scope_) {
        return fail();
    }
    decls_.push_back({name, name->decl, kind});
    name->decl = std::uint32_t(decls_.size());
}

/// The `var`s of a block are the scope's around it too.
void PreParser::closeScope(std::size_t outer)
{
    for (std::size_t i = decls_.size(); i-- > scope_;)
        decls_[i].name->decl = decls_[i].outer;
    std::size_t kept = scope_;
    for (std::size_t i = scope_; i < decls_.size(); ++i) {
        Name* const name = decls_[i].name;
        if (decls_[i].kind != Bind::Var || name->decl > outer)
            continue;
        decls_[kept] = {name, name->decl, Bind::Var};
        name->decl = std::uint32_t(++kept);
    }
    decls_.resize(kept);
    scope_ = outer;
}

void PreParser::mention(Name* name)
{
    if (name == names_.arguments)
        if (const Function* f = owner(); f && (f->of & kNoArguments))
            return fail();
    if (std::exchange(name->mark, fn_->mark) != fn_->mark)
        mentions_.push_back(name);
}

void PreParser::stores(Name* name)
{
    if (name == names_.arguments || name == names_.eval)
        fail();
    stored_.push_back(name);
}

bool PreParser::variable(const Token& t) noexcept
{
    switch (t.type) {
        case Tok::Identifier: return !t.escapedKeyword && t.text != u"import" && t.text != u"package";
        case Tok::Of:
        case Tok::Get:
        case Tok::Set:
        case Tok::Async:
        case Tok::Type:
        case Tok::Declare:
        case Tok::Namespace:
        case Tok::Abstract:
        case Tok::Readonly:
        case Tok::KeyOf:
        case Tok::As:
        case Tok::Satisfies:
        case Tok::Is:
        case Tok::Override: return true;
        default: return false;
    }
}

// ---------------------------------------------------------- functions ---

/// Starts reading `f`; what comes back is the scope around it.
std::size_t PreParser::enter(Function& f)
{
    fn_ = &f;
    f.mark = names_.newMark();
    f.decls = decls_.size(), f.mentions = mentions_.size(), f.stored = stored_.size(), f.labels = labels_.size();
    f.covers = covers_;
    return std::exchange(scope_, decls_.size());
}

const FunctionSummary* PreParser::function(std::uint32_t start, std::uint32_t line, bool isDeclaration, bool atTop)
{
    if (texts_ && !atTop && !pieces_)
        if (const FunctionSummary* known = texts_->find(lexer_.source().substr(start), isDeclaration); known && known->checked)
            return stepOver(*known, start, line);
    if (functions_.ahead && !atTop && !pieces_ && start != keepAt_)
        if (const FunctionSummary* known = functions_.ahead->find(start); known && !known->isArrow && !known->isMethod && known->isDeclaration == isDeclaration)
            return stepOver(*known, start, line);
    Function f{fn_, false, false, false};
    f.async = eat(Tok::Async);
    expect(Tok::Function);
    f.generator = eat(Tok::Star);
    Name* name = nullptr;
    if (variable()) {
        name = cur_.text.name();
        if (name == names_.arguments || name == names_.eval)
            fail();
        advance();
    } else if (isDeclaration || !at(Tok::LParen)) {
        fail();
    }
    if (failed_)
        return nullptr;
    if (isDeclaration && !atTop) {
        declare(name, fn_->blocks ? Bind::Lexical : Bind::Var);
        stores(name);
    }
    const FlagReset allowIn(noIn_);
    const std::size_t outer = enter(f);
    parameters();
    body();
    scope_ = outer;
    return finish(f, name, !isDeclaration, isDeclaration, false, start, line);
}

/// A function that an earlier program had too.
const FunctionSummary* PreParser::stepOver(const FunctionSummary& known, std::uint32_t start, std::uint32_t line)
{
    FunctionSummary s = known;
    s.names = &names_;
    s.known = true;
    s.start = start;
    if (s.name)
        s.name = names_.name(s.name->text);
    if (s.isDeclaration) {
        declare(s.name, fn_->blocks ? Bind::Lexical : Bind::Var);
        stores(s.name);
    }
    if (failed_)
        return nullptr;
    for (Name*& name : s.mentioned)
        mention(name = names_.name(name->text));
    for (Name*& name : s.stored)
        stored_.push_back(name = names_.name(name->text));
    prevEnd_ = start + s.size;
    prevLine_ = line + s.lines;
    seek(prevEnd_, prevLine_);
    TokenReader::read();
    return &(functions_.functions[start] = std::move(s));
}

/// A method, from its parameters on, or a constructor (`kSuperCall`, or `start` ~0).
const FunctionSummary* PreParser::method(std::uint32_t start, std::uint32_t line, bool async, bool generator, int accessor, std::uint8_t of)
{
    if (functions_.ahead && fn_ && start != ~0u && !pieces_ && !async && !generator && accessor < 0 && of == kSuper)
        if (const FunctionSummary* known = functions_.ahead->find(start); known && known->isMethod)
            return stepOver(*known, start, line);
    Function f{fn_, false, async, generator, of};
    const FlagReset allowIn(noIn_);
    const std::size_t outer = enter(f);
    parameters();
    if (accessor >= 0 && (f.nparams != accessor || f.rest))
        fail();
    body();
    scope_ = outer;
    return finish(f, nullptr, false, false, true, start, line);
}

PreParser::Function* PreParser::owner() const noexcept
{
    Function* f = fn_;
    while (f && f->arrow)
        f = f->outer;
    return f;
}

/// As the parser's: `async` is a modifier of the member, not its name.
bool PreParser::asyncMethodAhead()
{
    const Token& after = peek();
    return !after.newlineBefore && after.type != Tok::LParen && after.type != Tok::Assign && after.type != Tok::Semicolon &&
           after.type != Tok::RBrace && after.type != Tok::Colon && after.type != Tok::Comma;
}

void PreParser::mentionPrivate()
{
    mention(names_.name(u'#' + String(cur_.text)));
    advance();
}

void PreParser::initializer(bool isBlock)
{
    Function f{fn_, false, false, false, std::uint8_t(kSuper | kNoArguments | (isBlock ? kNoReturn : 0))};
    f.parameters = false;
    const FlagReset allowIn(noIn_);
    const std::size_t outer = enter(f);
    if (isBlock)
        body();
    else
        assignment();
    scope_ = outer;
    finish(f, nullptr, false, false, true, ~0u, 0);
}

/// At `class`. A member with a decorator, an `accessor` field and a key that hides `constructor` in an escape are the parser's.
void PreParser::classLiteral(bool isDeclaration)
{
    NestingScope nest(exprDepth_);
    if (nest.tooDeep())
        fail();
    advance();
    if (variable()) {
        Name* const name = cur_.text.name();
        if (name == names_.arguments || name == names_.eval)
            fail();
        if (failed_)
            return;
        if (isDeclaration)
            declare(name, Bind::Lexical);
        stores(name);
        advance();
    } else if (isDeclaration) {
        fail();
    }
    const std::size_t mentions = mentions_.size();
    const bool derived = eat(Tok::Extends);
    if (derived && callOrMember(primary(), true).kind == Kind::Arrow)
        fail();
    // (What it extends is outside its private names. A name of its own there is a mistake that the compiler finds.)
    for (std::size_t i = mentions; i < mentions_.size(); ++i)
        if (mentions_[i]->text[0] == u'#')
            fail();
    expect(Tok::LBrace);
    struct Private
    {
        Name* name;
        unsigned kind;  ///< 1 a getter, 2 a setter, 4 anything else; and 8 when it is static
    };
    Vec<Private> privates;
    bool hasConstructor = false;
    while (!at(Tok::RBrace) && !failed_) {
        if (eat(Tok::Semicolon))
            continue;
        const auto names = [&] {  // (the word before the cursor's next token is the name of the member)
            const Tok after = peek().type;
            return after == Tok::LParen || after == Tok::Assign || after == Tok::Semicolon || after == Tok::RBrace;
        };
        bool isStatic = false;
        if (at(Tok::Static) && !names()) {
            isStatic = true;
            advance();
            if (at(Tok::LBrace)) {
                initializer(true);
                continue;
            }
        }
        const std::uint32_t start = cur_.start, line = cur_.line;
        if (at(Tok::Identifier) && cur_.text == u"accessor" && !names() && !peek().newlineBefore)
            fail();
        bool async = false;
        int accessor = -1;
        if (at(Tok::Async) && asyncMethodAhead()) {
            async = true;
            advance();
        }
        const bool generator = eat(Tok::Star);
        if (!async && !generator && (at(Tok::Get) || at(Tok::Set)) && !names() && peek().type != Tok::Star) {
            accessor = at(Tok::Set);
            advance();
        }
        const bool computed = at(Tok::LBracket), isPrivate = at(Tok::PrivateName);
        const bool isString = at(Tok::StringLit);
        const std::u16string_view text = cur_.text;
        // (The text of a string is not kept: one that may be a special name, the parser reads.)
        if (isString) {
            const std::string_view key = lexer_.source().substr(cur_.start + 1, cur_.end - cur_.start - 2);
            if (key == "constructor" || key == "prototype" || key.find('\\') != key.npos)
                fail();
        }
        const bool named = !computed && !isPrivate && !isString;
        const bool isConstructor = named && !isStatic && text == u"constructor";
        if (named && isStatic && text == u"prototype")
            fail();
        Name* privateName = nullptr;
        if (isPrivate) {
            if (text == u"constructor")
                fail();
            privateName = names_.name(u'#' + String(text));
            advance();
        } else {
            propertyKey();
        }
        if (failed_)
            return;
        const bool isMethod = at(Tok::LParen);
        if (isPrivate) {
            const unsigned kind = (isMethod && accessor >= 0 ? accessor + 1u : 4u) | (isStatic ? 8u : 0u);
            for (Private& p : privates)
                if (p.name == privateName) {
                    if ((p.kind | kind) != ((p.kind & 8u) | 3u) || (kind & 8u) != (p.kind & 8u) || p.kind == kind)
                        return fail();
                }
            privates.push_back({privateName, kind});
        }
        if (isMethod) {
            if (isConstructor && (std::exchange(hasConstructor, true) || async || generator || accessor >= 0))
                fail();
            // (Left to compile, it is read from its start again, on its own: not with a key that is code of the function around it.)
            method(isConstructor || computed || line != cur_.line ? ~0u : start, line, async, generator, accessor,
                   std::uint8_t(kSuper | (isConstructor && derived ? kSuperCall : 0)));
            continue;
        }
        if (async || generator || accessor >= 0 || isConstructor)
            fail();
        if (named && text == u"constructor")
            fail();  // (a static field: the compiler says so)
        if (eat(Tok::Assign))
            initializer(false);
        semicolon();
    }
    advance();
    // Its private names are its own. (A later mention of the same name is one of a class around it.)
    const auto own = [&](Name* n) {
        return n->text[0] == u'#' && std::any_of(privates.begin(), privates.end(), [&](const Private& p) { return p.name == n; });
    };
    if (!privates.empty())
        mentions_.erase(std::remove_if(mentions_.begin() + std::ptrdiff_t(mentions), mentions_.end(),
                                       [&](Name* n) {
                                           if (!own(n))
                                               return false;
                                           n->mark = 0;
                                           return true;
                                       }),
                        mentions_.end());
}

/// At an arrow function: the caller knows that it is one.
const FunctionSummary* PreParser::arrow(std::uint32_t start, std::uint32_t line, bool atTop)
{
    Function f{fn_, true, false, false};
    if (at(Tok::Async) && peek().type != Tok::Arrow) {
        f.async = true;
        advance();
    }
    const std::size_t outer = enter(f);
    if (at(Tok::LParen)) {
        parameters();
    } else if (variable()) {
        bindingTarget(Bind::Param);
        f.nparams = f.length = 1;
    } else {
        fail();
    }
    if (cur_.newlineBefore)
        fail();
    expect(Tok::Arrow);
    bool waits = false;
    if (at(Tok::LBrace)) {
        const FlagReset allowIn(noIn_);
        body();
        waits = true;
    } else if (atTop) {
        fail();  // (an arrow function with an expression for a body is not left to compile)
    } else {
        f.parameters = false;
        assignment();
    }
    scope_ = outer;
    return finish(f, nullptr, false, false, false, waits ? start : ~0u, line);
}

void PreParser::parameters()
{
    Function& f = *fn_;
    expect(Tok::LParen);
    std::size_t count = 0;
    while (!at(Tok::RParen) && !failed_) {
        if (eat(Tok::Ellipsis)) {
            bindingTarget(Bind::Param);
            f.simple = false;
            f.rest = true;
            if (!at(Tok::RParen))
                fail();
            break;
        }
        const bool isPattern = bindingTarget(Bind::Param);
        const bool hasDefault = eat(Tok::Assign);
        if (hasDefault)
            assignment();
        f.simple = f.simple && !isPattern && !hasDefault;
        f.defaults = f.defaults || hasDefault;
        ++count;
        f.nparams = std::uint16_t(count);
        if (!f.defaults)
            f.length = std::uint16_t(count);
        if (!at(Tok::RParen))
            expect(Tok::Comma);
    }
    expect(Tok::RParen);
    f.parameters = false;
}

/// The body of a function in braces, in the scope of its parameters.
void PreParser::body()
{
    if (++depth_ > 400 || nativeStackLow())
        return fail();
    expect(Tok::LBrace);
    // (A directive with parameters that are not simple is an error.)
    if (at(Tok::StringLit) && lexer_.source().substr(cur_.start + 1, 10) == "use strict") {
        if (!fn_->simple)
            fail();
        fn_->strict = cur_.end - cur_.start == 12 && (peek().type == Tok::Semicolon || peek().type == Tok::RBrace);
    }
    while (!at(Tok::RBrace) && !failed_)
        statement();
    advance();
    --depth_;
}

/// The end of a function: what it leaves to the code around it, and its summary if it is to wait.
const FunctionSummary* PreParser::finish(Function& f, Name* name, bool namedExpr, bool isDeclaration, bool isMethod, std::uint32_t start,
                                         std::uint32_t line)
{
    fn_ = f.outer;
    if (covers_ != f.covers)  // (nothing outside makes a pattern of a literal inside)
        fail();
    if (failed_)
        return nullptr;
    bool waits = start != ~0u && !pieces_ && start != keepAt_ && prevEnd_ - start >= functions_.least;
    // Called where it stands: it is compiled with what is around it.
    if (!isMethod && (at(Tok::LParen) || at(Tok::Dot) || (at(Tok::RParen) && (lexer_.mayStart('(') || lexer_.mayStart('.')))))
        waits = false;
    // The names it declares are its own, but where the parameters have expressions, which run before the body's names exist.
    const std::uint32_t mark = names_.newMark();
    const auto leave = [&](Names& list, std::size_t from, std::uint32_t seen) {
        list.erase(std::remove_if(list.begin() + std::ptrdiff_t(from), list.end(),
                                  [&](Name* n) {
                                      if (std::exchange(n->mark, seen) == seen || (f.simple && (n->decl > f.decls || (namedExpr && n == name))))
                                          return true;
                                      return !f.arrow && (n == names_.arguments || n == names_.self || n == names_.newTarget);
                                  }),
                   list.end());
    };
    leave(stored_, f.stored, mark);
    leave(mentions_, f.mentions, names_.newMark());
    for (std::size_t i = decls_.size(); i-- > f.decls;)
        decls_[i].name->decl = decls_[i].outer;
    decls_.resize(f.decls);
    labels_.resize(f.labels);
    loopLabels_.resize(f.labels);
    const auto from = mentions_.begin() + std::ptrdiff_t(f.mentions);
    if (f.arrow && waits) {
        // (`this` of a derived constructor is not there before `super()` returned: the parser reads the constructor.)
        const Function* const around = owner();
        const bool noThis = around ? (around->of & kSuperCall) != 0 : inClass_;
        waits = !f.usesSuper && std::none_of(from, mentions_.end(), [&](Name* n) { return (noThis && n == names_.self) || n == names_.arguments; });
    }
    // (They are the outer function's from here on.)
    if (f.outer)
        f.outer->mark = names_.newMark();
    if (!waits)
        return nullptr;
    FunctionSummary s;
    s.names = &names_;
    s.start = start;
    s.size = prevEnd_ - start;
    s.lines = prevLine_ - line;
    s.name = name;
    s.isArrow = f.arrow;
    s.isDeclaration = isDeclaration;
    s.namedExpr = namedExpr && name;
    s.isAsync = f.async;
    s.isGenerator = f.generator;
    s.isMethod = isMethod;
    s.strict = f.strict;
    s.usesSuper = f.usesSuper;
    s.checked = true;
    s.nparams = f.nparams;
    s.length = f.length;
    s.mentioned.assign(from, mentions_.end());
    s.stored.assign(stored_.begin() + std::ptrdiff_t(f.stored), stored_.end());
    return &(functions_.functions[start] = std::move(s));
}

// --------------------------------------------------------- statements ---

void PreParser::statement()
{
    if (++depth_ > 400 || nativeStackLow())
        return fail();
    struct Pop
    {
        std::size_t& d;
        ~Pop() { --d; }
    } pop{depth_};
    switch (cur_.type) {
        case Tok::LBrace: return block(true);
        case Tok::Semicolon: return advance();
        case Tok::Var: advance(); return variables(Bind::Var, false);
        case Tok::Let: {
            advance();
            if (!variable() && !at(Tok::LBracket) && !at(Tok::LBrace))
                return fail();  // (a variable named let)
            return variables(Bind::Lexical, false);
        }
        case Tok::Const: advance(); return variables(Bind::Lexical, true);
        case Tok::If:
            advance();
            expect(Tok::LParen);
            expression();
            expect(Tok::RParen);
            bodyStatement(false);
            if (eat(Tok::Else))
                bodyStatement(false);
            return;
        case Tok::For: return forStatement();
        case Tok::While:
            advance();
            expect(Tok::LParen);
            expression();
            expect(Tok::RParen);
            return bodyStatement(true);
        case Tok::Do:
            advance();
            bodyStatement(true);
            expect(Tok::While);
            expect(Tok::LParen);
            expression();
            expect(Tok::RParen);
            eat(Tok::Semicolon);
            return;
        case Tok::Try: return tryStatement();
        case Tok::Switch: return switchStatement();
        case Tok::Function: function(cur_.start, cur_.line, true, false); return;
        case Tok::Async:
            if (const Token& after = peek(); after.type == Tok::Function && !after.newlineBefore) {
                function(cur_.start, cur_.line, true, false);
                return;
            }
            break;
        case Tok::Debugger: advance(); return semicolon();
        case Tok::Return:
            if (fn_->of & kNoReturn)
                return fail();
            advance();
            if (!at(Tok::Semicolon) && !at(Tok::RBrace) && !at(Tok::Eof) && !cur_.newlineBefore)
                expression();
            return semicolon();
        case Tok::Break:
        case Tok::Continue: {
            const bool isBreak = at(Tok::Break);
            advance();
            if (variable() && !cur_.newlineBefore) {
                const auto from = labels_.begin() + std::ptrdiff_t(fn_->labels);
                const auto label = std::find(from, labels_.end(), cur_.text.name());
                if (label == labels_.end() || (!isBreak && !loopLabels_[std::size_t(label - labels_.begin())]))
                    return fail();
                advance();
            } else if (!(isBreak ? fn_->breaks : fn_->loops)) {
                return fail();
            }
            return semicolon();
        }
        case Tok::Throw:
            advance();
            if (cur_.newlineBefore)
                return fail();
            expression();
            return semicolon();
        case Tok::Class: return classLiteral(true);
        case Tok::At:
        case Tok::With: return fail();
        case Tok::Identifier:
            if (cur_.text == u"using") {
                const Token& after = peek();
                if (!after.newlineBefore && after.type != Tok::Dot && after.type != Tok::LParen && after.type != Tok::Assign)
                    return fail();
            }
            break;
        default: break;
    }
    if (variable() && lexer_.mayStart(':') && peek().type == Tok::Colon) {
        Name* const label = cur_.text.name();
        if (std::find(labels_.begin() + std::ptrdiff_t(fn_->labels), labels_.end(), label) != labels_.end())
            return fail();
        advance();
        advance();
        // (Of a loop, when one follows this label and the ones after it.)
        bool loop = at(Tok::For) || at(Tok::While) || at(Tok::Do);
        if (!loop && variable() && peek().type == Tok::Colon)
            return fail();
        labels_.push_back(label);
        loopLabels_.push_back(loop);
        bodyStatement(false);
        if (!failed_) {
            labels_.pop_back();
            loopLabels_.pop_back();
        }
        return;
    }
    expression();
    semicolon();
}

/// The body of an `if`, a loop or a label: no declaration.
void PreParser::bodyStatement(bool loop)
{
    if (at(Tok::Function) || at(Tok::Class) || at(Tok::Const) || at(Tok::Let) || (at(Tok::Async) && peek().type == Tok::Function))
        return fail();
    fn_->loops += loop;
    fn_->breaks += loop;
    statement();
    fn_->loops -= loop;
    fn_->breaks -= loop;
}

void PreParser::block(bool ownScope)
{
    expect(Tok::LBrace);
    const auto statements = [&] {
        while (!at(Tok::RBrace) && !failed_)
            statement();
    };
    if (ownScope) {
        const Scope scope(*this);
        statements();
    } else {
        statements();
    }
    advance();
}

void PreParser::variables(Bind kind, bool isConst)
{
    do {
        const std::size_t from = stored_.size();
        const bool isPattern = bindingTarget(kind);
        if (eat(Tok::Assign))
            assignment();
        else if (isPattern || isConst)
            return fail();
        else
            stored_.resize(from);  // (no value: no store)
    } while (eat(Tok::Comma));
    semicolon();
}

void PreParser::forStatement()
{
    advance();
    const bool forAwait = at(Tok::Await) && fn_->async && !fn_->parameters;
    if (forAwait)
        advance();
    expect(Tok::LParen);
    const Scope scope(*this);
    bool each = false;
    if (at(Tok::Var) || at(Tok::Let) || at(Tok::Const)) {
        const bool isConst = at(Tok::Const);
        const Bind kind = at(Tok::Var) ? Bind::Var : Bind::Lexical;
        advance();
        bool isPattern = bindingTarget(kind);
        if (at(Tok::In) || at(Tok::Of)) {
            each = true;
        } else {
            noIn_ = true;
            for (;;) {
                if (eat(Tok::Assign))
                    assignment();
                else if (isPattern || isConst)
                    fail();
                if (!eat(Tok::Comma))
                    break;
                isPattern = bindingTarget(kind);
            }
            noIn_ = false;
        }
    } else if (!at(Tok::Semicolon)) {
        const bool asyncHead = at(Tok::Async);
        const Place start = place();
        noIn_ = true;
        const Expr head = expression();
        noIn_ = false;
        if (at(Tok::In) || at(Tok::Of)) {
            if (at(Tok::Of) && asyncHead)
                fail();
            assignTo(head, &start);
            each = true;
        }
    }
    if (each) {
        if (at(Tok::Of)) {
            advance();
            assignment();
        } else {
            if (forAwait)
                fail();
            expect(Tok::In);
            expression();
        }
    } else {
        if (forAwait)
            fail();
        expect(Tok::Semicolon);
        if (!at(Tok::Semicolon))
            expression();
        expect(Tok::Semicolon);
        if (!at(Tok::RParen))
            expression();
    }
    expect(Tok::RParen);
    bodyStatement(true);
}

void PreParser::tryStatement()
{
    advance();
    block(true);
    bool any = false;
    if (eat(Tok::Catch)) {
        any = true;
        const Scope scope(*this);
        if (eat(Tok::LParen)) {
            bindingTarget(Bind::Lexical);
            expect(Tok::RParen);
        }
        block(false);
    }
    if (eat(Tok::Finally))
        block(true);
    else if (!any)
        fail();
}

void PreParser::switchStatement()
{
    advance();
    expect(Tok::LParen);
    expression();
    expect(Tok::RParen);
    expect(Tok::LBrace);
    const Scope scope(*this);
    ++fn_->breaks;
    bool sawDefault = false;
    while (!at(Tok::RBrace) && !failed_) {
        if (eat(Tok::Case)) {
            expression();
        } else {
            expect(Tok::Default);
            if (std::exchange(sawDefault, true))
                fail();
        }
        expect(Tok::Colon);
        while (!at(Tok::Case) && !at(Tok::Default) && !at(Tok::RBrace) && !failed_)
            statement();
    }
    --fn_->breaks;
    advance();
}

// ----------------------------------------------------------- patterns ---

bool PreParser::bindingTarget(Bind kind)
{
    NestingScope nest(exprDepth_);
    if (nest.tooDeep())
        fail();
    if (variable()) {
        Name* const name = cur_.text.name();
        mention(name);
        if (name == names_.arguments || name == names_.eval)
            fail();
        if (failed_)
            return false;
        if (kind != Bind::Param)
            stored_.push_back(name);
        declare(name, kind);
        advance();
        return false;
    }
    if (eat(Tok::LBracket)) {
        while (!at(Tok::RBracket) && !failed_) {
            if (eat(Tok::Comma))
                continue;
            if (eat(Tok::Ellipsis)) {
                bindingTarget(kind);
                if (!at(Tok::RBracket))
                    fail();
                break;
            }
            bindingTarget(kind);
            if (eat(Tok::Assign))
                assignment();
            if (!at(Tok::RBracket))
                expect(Tok::Comma);
        }
        advance();
        return true;
    }
    expect(Tok::LBrace);
    while (!at(Tok::RBrace) && !failed_) {
        if (eat(Tok::Ellipsis)) {
            if (bindingTarget(kind) || !at(Tok::RBrace))
                fail();
            break;
        }
        if (variable() && peek().type != Tok::Colon) {
            bindingTarget(kind);
        } else {
            propertyKey();
            expect(Tok::Colon);
            bindingTarget(kind);
        }
        if (eat(Tok::Assign))
            assignment();
        if (!at(Tok::RBrace))
            expect(Tok::Comma);
    }
    advance();
    return true;
}

/// The key of a property, of a literal or of a pattern.
void PreParser::propertyKey()
{
    if (eat(Tok::LBracket)) {
        const FlagReset allowIn(noIn_);
        assignment();
        return expect(Tok::RBracket);
    }
    // (A string or a number has no text here, a keyword its own.)
    if (at(Tok::PrivateName) || cur_.legacyOctal || (!at(Tok::StringLit) && !at(Tok::Number) && cur_.text.empty()))
        return fail();
    advance();
}

void PreParser::pattern()
{
    NestingScope nest(exprDepth_);
    if (nest.tooDeep())
        fail();
    if (eat(Tok::LBracket)) {
        while (!at(Tok::RBracket) && !failed_) {
            if (eat(Tok::Comma))
                continue;
            const bool rest = eat(Tok::Ellipsis);
            patternTarget();
            if (rest) {
                if (!at(Tok::RBracket))
                    fail();
                break;
            }
            if (eat(Tok::Assign))
                assignment();
            if (!at(Tok::RBracket))
                expect(Tok::Comma);
        }
        return advance();
    }
    expect(Tok::LBrace);
    while (!at(Tok::RBrace) && !failed_) {
        if (eat(Tok::Ellipsis)) {
            if (at(Tok::LBrace) || at(Tok::LBracket))
                fail();
            patternTarget();
            if (!at(Tok::RBrace))
                fail();
            break;
        }
        if (variable() && peek().type != Tok::Colon) {
            mention(cur_.text.name());
            stores(cur_.text.name());
            advance();
        } else {
            propertyKey();
            expect(Tok::Colon);
            patternTarget();
        }
        if (eat(Tok::Assign))
            assignment();
        if (!at(Tok::RBrace))
            expect(Tok::Comma);
    }
    advance();
}

/// One target in a pattern: a pattern, a variable or a member.
void PreParser::patternTarget()
{
    if (at(Tok::LBracket) || at(Tok::LBrace)) {
        pattern();
        if (!at(Tok::Comma) && !at(Tok::RBracket) && !at(Tok::RBrace) && !at(Tok::Assign))
            fail();  // (a member of a literal)
        return;
    }
    const FlagReset allowIn(noIn_);
    assignTo(callOrMember(primary(), true), nullptr);
}

void PreParser::assignTo(const Expr& e, const Place* from)
{
    if (e.kind == Kind::Name) {
        stores(e.name);
    } else if (from && (e.kind == Kind::Array || e.kind == Kind::Object)) {
        back(*from);
        pattern();
    } else if (e.kind != Kind::Member) {
        fail();
    }
}

// -------------------------------------------------------- expressions ---

PreParser::Expr PreParser::expression()
{
    const Expr first = assignment();
    if (!at(Tok::Comma))
        return first;
    while (eat(Tok::Comma))
        assignment();
    return {};
}

PreParser::Expr PreParser::assignment()
{
    NestingScope nest(exprDepth_);
    if (nest.tooDeep())
        fail();
    if (at(Tok::Yield) && fn_->generator && !fn_->parameters) {
        advance();
        if (cur_.newlineBefore)
            return {};
        const bool all = eat(Tok::Star);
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
                if (all)
                    fail();
                return {};
            default: assignment(); return {};
        }
    }
    const std::uint32_t start = cur_.start;
    arrowStart_ = start;
    if (variable() && ((lexer_.mayStart('=') && peek().type == Tok::Arrow) ||
                       (at(Tok::Async) && !peek().newlineBefore && variable(peek())))) {
        arrow(start, cur_.line, false);
        return {Kind::Arrow};
    }
    if (!at(Tok::LBracket) && !at(Tok::LBrace)) {
        const Expr left = conditional();
        if (!isAssignOp(cur_.type) || left.kind == Kind::Arrow)
            return left;
        if (left.kind == Kind::Array || left.kind == Kind::Object)
            fail();
        assignTo(left, nullptr);
        advance();
        assignment();
        return {};
    }
    const Place from = place();
    const Expr left = conditional();
    if (!isAssignOp(cur_.type))
        return left;
    if (left.kind != Kind::Member && !at(Tok::Assign))
        fail();
    assignTo(left, &from);
    advance();
    assignment();
    return {};
}

PreParser::Expr PreParser::conditional()
{
    const Expr test = binary(1);
    if (!at(Tok::Question) || test.kind == Kind::Arrow)
        return test;
    advance();
    {
        const FlagReset allowIn(noIn_);
        assignment();
    }
    expect(Tok::Colon);
    assignment();
    return {};
}

PreParser::Expr PreParser::binary(int least)
{
    bool unaryLeft = false;
    switch (cur_.type) {
        case Tok::Bang:
        case Tok::Tilde:
        case Tok::Plus:
        case Tok::Minus:
        case Tok::TypeOf:
        case Tok::Void:
        case Tok::Delete:
        case Tok::Await: unaryLeft = true; break;
        default: break;
    }
    Expr left;
    if (at(Tok::PrivateName)) {
        // `#x in o`.
        if (least > precedenceOf(Tok::In) || noIn_)
            fail();
        mentionPrivate();
        if (!at(Tok::In))
            fail();
    } else {
        left = unary();
    }
    if (left.kind == Kind::Arrow)
        return left;
    for (std::size_t links = 1;; ++links) {
        const Tok op = cur_.type;
        const int prec = precedenceOf(op);
        if (prec == 0 || prec < least || (noIn_ && op == Tok::In))
            return left;
        if ((op == Tok::StarStar && unaryLeft) || links >= kMaxChainLength) {
            fail();
            return {};
        }
        unaryLeft = false;
        advance();
        NestingScope nest(exprDepth_);  // (`a ** b ** c ...` goes down at each)
        if (nest.tooDeep())
            fail();
        const Expr right = binary(op == Tok::StarStar ? prec : prec + 1);
        if (right.kind == Kind::Arrow)
            fail();
        const bool nullish = op == Tok::QuestionQuestion;
        if (nullish || op == Tok::AndAnd || op == Tok::OrOr) {
            const Kind other = nullish ? Kind::Or : Kind::Nullish;
            if (left.kind == other || right.kind == other)
                fail();
            left = {nullish ? Kind::Nullish : Kind::Or};
        } else {
            left = {};
        }
    }
}

PreParser::Expr PreParser::unary()
{
    switch (cur_.type) {
        case Tok::Await:
            if (!fn_->async || fn_->parameters)
                fail();
            [[fallthrough]];
        case Tok::Bang:
        case Tok::Tilde:
        case Tok::Plus:
        case Tok::Minus:
        case Tok::TypeOf:
        case Tok::Void:
        case Tok::Delete: {
            NestingScope nest(exprDepth_);
            if (nest.tooDeep())
                fail();
            const bool isDelete = at(Tok::Delete);
            advance();
            const Expr e = unary();
            if (isDelete && e.isPrivate)
                fail();
            if (e.kind == Kind::Arrow || (isDelete && e.kind == Kind::Name))
                fail();
            return {};
        }
        case Tok::PlusPlus:
        case Tok::MinusMinus: {
            NestingScope nest(exprDepth_);
            if (nest.tooDeep())
                fail();
            advance();
            assignTo(unary(), nullptr);
            return {};
        }
        default: break;
    }
    const Expr base = callOrMember(primary(), true);
    if ((at(Tok::PlusPlus) || at(Tok::MinusMinus)) && !cur_.newlineBefore && base.kind != Kind::Arrow) {
        assignTo(base, nullptr);
        advance();
        return {};
    }
    return base;
}

PreParser::Expr PreParser::callOrMember(Expr base, bool allowCall)
{
    if (base.kind == Kind::Arrow)
        return base;
    for (std::size_t links = 1;; ++links) {
        if (links > kMaxChainLength)
            fail();
        switch (cur_.type) {
            case Tok::Dot:
                advance();
                base = {base.kind == Kind::Chain ? Kind::Chain : Kind::Member, nullptr, at(Tok::PrivateName)};
                if (base.isPrivate) {
                    mentionPrivate();
                } else {
                    if (cur_.text.empty() || at(Tok::StringLit) || at(Tok::BigIntLit))
                        fail();
                    advance();
                }
                break;
            case Tok::QuestionDot:
                advance();
                if (at(Tok::LParen) && allowCall) {
                    if (base.name == names_.eval)
                        fail();
                    arguments(false);
                } else if (at(Tok::LBracket)) {
                    advance();
                    const FlagReset allowIn(noIn_);
                    expression();
                    expect(Tok::RBracket);
                } else if (at(Tok::PrivateName)) {
                    mentionPrivate();
                    base = {Kind::Chain, nullptr, true};
                    break;
                } else {
                    if (cur_.text.empty() || at(Tok::StringLit) || at(Tok::BigIntLit))
                        fail();
                    advance();
                }
                base = {Kind::Chain};
                break;
            case Tok::LBracket: {
                advance();
                const FlagReset allowIn(noIn_);
                expression();
                expect(Tok::RBracket);
                base = {base.kind == Kind::Chain ? Kind::Chain : Kind::Member};
                break;
            }
            case Tok::LParen:
                if (!allowCall)
                    return base;
                if (base.name == names_.eval)
                    fail();
                arguments(false);
                base = {base.kind == Kind::Chain ? Kind::Chain : Kind::Value};
                break;
            case Tok::Template:
                if (base.kind == Kind::Chain || base.name == names_.eval)
                    fail();
                templateLiteral(true);
                base = {};
                break;
            default: return base;
        }
    }
}

void PreParser::arguments(bool executor)
{
    const FlagReset allowIn(noIn_);
    expect(Tok::LParen);
    if (executor)
        keepAt_ = cur_.start;
    while (!at(Tok::RParen) && !failed_) {
        eat(Tok::Ellipsis);
        assignment();
        if (!at(Tok::RParen))
            expect(Tok::Comma);
    }
    advance();
}

PreParser::Expr PreParser::primary()
{
    const std::uint32_t arrowStart = std::exchange(arrowStart_, ~0u);
    switch (cur_.type) {
        case Tok::Number:
        case Tok::StringLit:
            if (cur_.legacyOctal)
                fail();
            [[fallthrough]];
        case Tok::True:
        case Tok::False:
        case Tok::Null: advance(); return {};
        case Tok::This:
            if (fn_->arrow)
                mention(names_.self);
            advance();
            return {};
        case Tok::Template: templateLiteral(false); return {};
        case Tok::Function: {
            const FlagReset allowIn(noIn_);
            function(cur_.start, cur_.line, false, false);
            return {Kind::Function};
        }
        case Tok::Class: classLiteral(false); return {};
        case Tok::Super: {
            Function* const f = owner();
            if (!f || !(f->of & kSuper))
                fail();
            advance();
            if (failed_)
                return {};
            for (Function* inner = fn_; inner != f; inner = inner->outer)
                inner->usesSuper = true;
            f->usesSuper = true;
            if (fn_->arrow)
                mention(names_.self);
            if (at(Tok::LParen)) {
                if (!(f->of & kSuperCall))
                    fail();
                arguments(false);
                return {};
            }
            // (`super.#x` and `super` alone are errors.)
            if (at(Tok::Dot) ? peek().type == Tok::PrivateName : !at(Tok::LBracket))
                fail();
            return callOrMember({}, true);
        }
        case Tok::LBracket: arrayLiteral(); return {Kind::Array};
        case Tok::LBrace: objectLiteral(); return {Kind::Object};
        case Tok::LParen:
            if (cur_.start == arrowStart && arrows_.count(cur_.start)) {
                arrow(cur_.start, cur_.line, false);
                return {Kind::Arrow};
            }
            return parenthesized();
        case Tok::Slash:
        case Tok::SlashAssign:
        case Tok::Regex: {
            if (!at(Tok::Regex)) {
                lexer_.rescanAsRegex(cur_);
                peeked_ = false;
            }
            if (!at(Tok::Regex)) {
                fail();
                return {};
            }
            const std::u16string_view text = cur_.text;
            const std::size_t close = text.rfind(u'/');
            std::string error;
            if (checkRegExps_ && regex::literalError(text.substr(1, close - 1), text.substr(close + 1), error))
                fail();
            advance();
            return {};
        }
        case Tok::Async:
            if (const Token& after = peek(); after.type == Tok::Function && !after.newlineBefore) {
                const FlagReset allowIn(noIn_);
                function(cur_.start, cur_.line, false, false);
                return {Kind::Function};
            } else if (after.type == Tok::LParen && !after.newlineBefore && cur_.start == arrowStart) {
                // `async (...)` is a call unless an arrow follows.
                const Place start = place();
                mention(cur_.text.name());
                advance();
                arguments(false);
                if (!at(Tok::Arrow))
                    return callOrMember({}, true);
                back(start);
                arrow(cur_.start, cur_.line, false);
                return {Kind::Arrow};
            }
            break;
        case Tok::New: {
            advance();
            if (eat(Tok::Dot)) {
                if (cur_.text != u"target" || cur_.escaped)
                    fail();
                advance();
                mention(names_.newTarget);
                return {};
            }
            NestingScope nest(exprDepth_);
            if (nest.tooDeep())
                fail();
            const bool promise = at(Tok::Identifier) && cur_.text == u"Promise";
            const Expr callee = callOrMember(primary(), false);
            if (callee.kind == Kind::Chain || callee.kind == Kind::Arrow)
                fail();
            if (at(Tok::LParen))
                arguments(promise && callee.kind == Kind::Name);
            return {};
        }
        default: break;
    }
    if (!variable()) {
        fail();
        return {};
    }
    Name* const name = cur_.text.name();
    mention(name);
    advance();
    return {Kind::Name, name};
}

/// At a `(` that starts an operand: an expression in parentheses, or the parameters of an arrow function, which are read again.
PreParser::Expr PreParser::parenthesized()
{
    const Place start = place();
    const std::uint32_t open = cur_.start;
    advance();
    Expr inner;
    bool isArrow = at(Tok::RParen) || at(Tok::Ellipsis);
    if (!isArrow) {
        const FlagReset allowIn(noIn_);
        inner = assignment();
        while (!isArrow && eat(Tok::Comma)) {
            inner = {};
            isArrow = at(Tok::RParen) || at(Tok::Ellipsis);
            if (!isArrow)
                assignment();
        }
        if (!isArrow) {
            expect(Tok::RParen);
            isArrow = at(Tok::Arrow);
        }
    }
    if (isArrow) {
        if (failed_)
            return {};
        back(start);
        arrows_.insert(open);
        arrow(open, cur_.line, false);
        return {Kind::Arrow};
    }
    // (A name keeps what a call or a `delete` of it asks for; a function in parentheses is no more than a value.)
    return inner.kind == Kind::Name || inner.kind == Kind::Member ? inner : Expr{Kind::Value, nullptr, inner.isPrivate};
}

void PreParser::arrayLiteral()
{
    const FlagReset allowIn(noIn_);
    advance();
    while (!at(Tok::RBracket) && !failed_) {
        if (eat(Tok::Comma))
            continue;
        if ((at(Tok::Number) || at(Tok::Minus)) && !peeked_ && lexer_.numberRun(at(Tok::Minus), nullptr)) {
            advance();
        } else {
            eat(Tok::Ellipsis);
            assignment();
        }
        if (!at(Tok::RBracket))
            expect(Tok::Comma);
    }
    advance();
}

void PreParser::objectLiteral()
{
    const FlagReset allowIn(noIn_);
    advance();
    bool proto = false;
    while (!at(Tok::RBrace) && !failed_) {
        if (eat(Tok::Ellipsis)) {
            assignment();
            if (!at(Tok::RBrace))
                expect(Tok::Comma);
            continue;
        }
        const std::uint32_t propStart = cur_.start, propLine = cur_.line;
        bool async = false;
        int accessor = -1;
        const auto modifies = [&] {
            const Token& after = peek();
            return after.type != Tok::Colon && after.type != Tok::Comma && after.type != Tok::RBrace && after.type != Tok::LParen &&
                   after.type != Tok::Assign;
        };
        if (at(Tok::Async) && modifies()) {
            async = true;
            advance();
            if (cur_.newlineBefore)
                fail();
        }
        const bool generator = eat(Tok::Star);
        if (!async && !generator && (at(Tok::Get) || at(Tok::Set)) && modifies()) {
            accessor = at(Tok::Set);
            advance();
        }
        const bool shorthand = variable();
        Name* const name = cur_.text.name();
        const bool isProto = name ? name == names_.proto || (!name->only && name->text == names_.proto->text) : at(Tok::StringLit) && lexer_.source().substr(cur_.start + 1, cur_.end - cur_.start - 2) == "__proto__";
        const bool computed = at(Tok::LBracket);
        propertyKey();
        if (at(Tok::LParen)) {
            method(propLine == cur_.line && !computed ? propStart : ~0u, propLine, async, generator, accessor, kSuper);
        } else if (async || generator || accessor >= 0) {
            fail();
        } else if (eat(Tok::Colon)) {
            if (isProto && !computed && std::exchange(proto, true))
                ++covers_;
            assignment();
        } else if (!shorthand) {
            fail();
        } else {
            mention(name);
            if (eat(Tok::Assign)) {
                ++covers_;
                assignment();
            }
        }
        if (!at(Tok::RBrace))
            expect(Tok::Comma);
    }
    advance();
}

void PreParser::templateLiteral(bool tagged)
{
    const TemplateText& text = *cur_.parts;
    if (!tagged && !text.badParts.empty())
        fail();
    if (failed_)
        return;
    if (!text.exprs.empty()) {
        // Each piece is read as a source of its own, as the parser does.
        const TokenReader after = *this;
        const FlagReset allowIn(noIn_);
        const bool pieces = std::exchange(pieces_, true);
        for (const std::string_view piece : text.exprs) {
            lexer_.restart(piece);
            peeked_ = false;
            TokenReader::read();
            expression();
            if (!at(Tok::Eof))
                fail();
            if (failed_)
                return;
        }
        pieces_ = pieces;
        static_cast<TokenReader&>(*this) = after;
    }
    advance();
}

}  // namespace ecmascript
}  // namespace internal
}  // namespace script
