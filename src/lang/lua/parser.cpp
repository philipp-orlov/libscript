// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Lua parser: tokens in, the Lua syntax tree of parser.hpp out, every name resolved.
#include "script/internal/lua/parser.hpp"

#include "script/error.hpp"
#include "script/internal/stack_guard.hpp"

namespace script {
namespace internal {
namespace lua {

namespace {

/// Names a Lua local may have that the lowered program cannot give a binding as they are: the words JavaScript
/// reserves or treats specially, and the helper objects the lowered program reads.
const char* const kReserved[] = {
    "arguments", "await",      "case",     "catch",     "class",   "const",     "continue", "debugger",
    "default",   "delete",     "enum",     "eval",      "export",  "extends",   "finally",  "implements",
    "import",    "instanceof", "interface", "let",      "new",     "null",      "package",  "private",
    "protected", "public",     "static",   "super",     "switch",  "this",      "throw",    "try",
    "typeof",    "var",        "void",     "with",      "yield",   "undefined", "NaN",      "Infinity",
    "globalThis", "__lua",     "__luaG",   "async",     "of",      "get",       "set",      nullptr,
};

bool reserved(const String& name)
{
    for (const char* const* r = kReserved; *r; ++r) {
        if (name == ascii(*r))
            return true;
    }
    return false;
}

struct Priority
{
    int left;
    int right;
};

/// The binary operator a token stands for, and its priorities, as the reference interpreter's table has them.
bool binaryOp(Tok t, Op& op, Priority& p)
{
    switch (t) {
        case Tok::Plus: op = Op::Add; p = {10, 10}; return true;
        case Tok::Minus: op = Op::Sub; p = {10, 10}; return true;
        case Tok::Star: op = Op::Mul; p = {11, 11}; return true;
        case Tok::Percent: op = Op::Mod; p = {11, 11}; return true;
        case Tok::Caret: op = Op::Pow; p = {14, 13}; return true;
        case Tok::Slash: op = Op::Div; p = {11, 11}; return true;
        case Tok::DoubleSlash: op = Op::IDiv; p = {11, 11}; return true;
        case Tok::Amp: op = Op::BAnd; p = {6, 6}; return true;
        case Tok::Pipe: op = Op::BOr; p = {4, 4}; return true;
        case Tok::Tilde: op = Op::BXor; p = {5, 5}; return true;
        case Tok::Shl: op = Op::Shl; p = {7, 7}; return true;
        case Tok::Shr: op = Op::Shr; p = {7, 7}; return true;
        case Tok::Concat: op = Op::Concat; p = {9, 8}; return true;
        case Tok::EqEq: op = Op::Eq; p = {3, 3}; return true;
        case Tok::NotEq: op = Op::Ne; p = {3, 3}; return true;
        case Tok::Lt: op = Op::Lt; p = {3, 3}; return true;
        case Tok::Le: op = Op::Le; p = {3, 3}; return true;
        case Tok::Gt: op = Op::Gt; p = {3, 3}; return true;
        case Tok::Ge: op = Op::Ge; p = {3, 3}; return true;
        case Tok::And: op = Op::And; p = {2, 2}; return true;
        case Tok::Or: op = Op::Or; p = {1, 1}; return true;
        default: return false;
    }
}

constexpr int kUnaryPriority = 12;

bool isMulti(const Expr& e) noexcept
{
    return e.kind == EK::Call || e.kind == EK::Method || e.kind == EK::Vararg;
}

ExprPtr makeExpr(EK kind, std::uint32_t line)
{
    auto e = std::make_unique<Expr>();
    e->kind = kind;
    e->line = line;
    return e;
}

StatPtr makeStat(SK kind, std::uint32_t line)
{
    auto s = std::make_unique<Stat>();
    s->kind = kind;
    s->line = line;
    return s;
}

}  // namespace

// ---------------------------------------------------------------- plumbing ---

Parser::Parser(std::string_view source, std::string name) : name_(std::move(name))
{
    Lexer lexer(source, name_);
    toks_ = lexer.tokenize();
}

bool Parser::eat(Tok t)
{
    if (!is(t))
        return false;
    advance();
    return true;
}

std::string Parser::near() const
{
    const Token& t = peek();
    switch (t.type) {
        case Tok::Eof: return "<eof>";
        case Tok::Name: return toUtf8(t.text);
        case Tok::String: return toUtf8(t.text);
        case Tok::Number: return toUtf8(numberToString(t.number));
        default: {
            std::string s = tokenName(t.type);
            return s.size() > 2 ? s.substr(1, s.size() - 2) : s;
        }
    }
}

void Parser::expect(Tok t, const char* what)
{
    if (!eat(t))
        fail(std::string(what) + " expected near '" + near() + "'");
}

void Parser::expectMatch(Tok t, Tok open, std::uint32_t openLine)
{
    if (eat(t))
        return;
    if (openLine == peek().line)
        fail(std::string(tokenName(t)) + " expected near '" + near() + "'");
    fail(std::string(tokenName(t)) + " expected (to close " + tokenName(open) + " at line " +
         std::to_string(openLine) + ") near '" + near() + "'");
}

void Parser::fail(const std::string& message) const
{
    fail(peek().line, message);
}

void Parser::fail(std::uint32_t at, const std::string& message) const
{
    Lexer::fail(name_, at, message);
}

String Parser::name()
{
    if (!is(Tok::Name))
        fail("<name> expected near '" + near() + "'");
    return advance().text;
}

// ------------------------------------------------------------------ scopes ---

Local* Parser::declare(const String& name)
{
    auto local = std::make_unique<Local>();
    local->name = name;
    const int count = ++nameCounts_[name];
    local->js = count == 1 && !reserved(name) ? name : name + ascii("$" + std::to_string(count));
    Local* raw = local.get();
    locals_.push_back(std::move(local));
    return raw;
}

Local* Parser::resolve(const String& name) const
{
    for (auto f = functions_.rbegin(); f != functions_.rend(); ++f) {
        for (auto b = f->blocks.rbegin(); b != f->blocks.rend(); ++b) {
            for (auto l = b->rbegin(); l != b->rend(); ++l) {
                if ((*l)->name == name)
                    return *l;
            }
        }
    }
    return nullptr;
}

// ------------------------------------------------------------------- chunk ---

Chunk Parser::finish(std::unique_ptr<Function> main)
{
    Chunk chunk;
    chunk.main = std::move(main);
    chunk.locals = std::move(locals_);
    return chunk;
}

// A source that is a list of expressions gives their values; any other is a chunk. The first tokens tell which, so that
// nothing is parsed twice and no error is thrown on the way.
Chunk Parser::parse()
{
    switch (type()) {
        case Tok::Nil:
        case Tok::True:
        case Tok::False:
        case Tok::Number:
        case Tok::String:
        case Tok::Dots:
        case Tok::LBrace:
        case Tok::Not:
        case Tok::Minus:
        case Tok::Hash:
        case Tok::Tilde: return parseExpression();
        case Tok::Function: return type(1) == Tok::LParen ? parseExpression() : parseChunk();
        case Tok::Name:
        case Tok::LParen: return parseEither();
        default: return parseChunk();
    }
}

/// What starts with a name or a parenthesis: `x + 1` and `a, b` give values, `x = 1` and `f() g()` are chunks.
Chunk Parser::parseEither()
{
    auto main = std::make_unique<Function>();
    main->line = 0;
    main->name = ascii("main chunk");
    main->vararg = true;
    functions_.push_back(FunctionState{main.get(), {}, 0});
    openBlock();
    const std::uint32_t at = peek().line;
    std::vector<ExprPtr> values;
    values.push_back(suffixedExpression());
    Op op;
    Priority p;
    bool isStatement = !is(Tok::Eof) && !is(Tok::Comma) && !binaryOp(type(), op, p);
    if (!isStatement) {
        values.back() = expressionFrom(std::move(values.back()), 0);
        while (eat(Tok::Comma))
            values.push_back(expression());
        isStatement = is(Tok::Assign);
    }
    if (isStatement) {
        main->body.push_back(finishExprStatement(at, std::move(values)));
        for (StatPtr& s : block())
            main->body.push_back(std::move(s));
    } else {
        auto ret = makeStat(SK::Return, at);
        main->singleResult = values.size() == 1 && !isMulti(*values[0]);
        ret->values = std::move(values);
        main->body.push_back(std::move(ret));
    }
    if (!is(Tok::Eof))
        fail("'<eof>' expected near '" + near() + "'");
    closeBlock();
    functions_.pop_back();
    return finish(std::move(main));
}

Chunk Parser::parseChunk()
{
    auto main = std::make_unique<Function>();
    main->line = 0;
    main->name = ascii("main chunk");
    main->vararg = true;
    functions_.push_back(FunctionState{main.get(), {}, 0});
    openBlock();
    main->body = block();
    if (!is(Tok::Eof))
        fail("'<eof>' expected near '" + near() + "'");
    closeBlock();
    functions_.pop_back();
    return finish(std::move(main));
}

Chunk Parser::parseExpression()
{
    auto main = std::make_unique<Function>();
    main->name = ascii("main chunk");
    main->vararg = true;
    functions_.push_back(FunctionState{main.get(), {}, 0});
    openBlock();
    auto ret = makeStat(SK::Return, peek().line);
    ret->values = expressionList();
    if (!is(Tok::Eof))
        fail("'<eof>' expected near '" + near() + "'");
    main->singleResult = ret->values.size() <= 1 && !(ret->values.size() == 1 && isMulti(*ret->values[0]));
    main->body.push_back(std::move(ret));
    closeBlock();
    functions_.pop_back();
    return finish(std::move(main));
}

// -------------------------------------------------------------- statements ---

bool Parser::blockEnds() const noexcept
{
    switch (type()) {
        case Tok::Eof:
        case Tok::End:
        case Tok::Else:
        case Tok::Elseif:
        case Tok::Until: return true;
        default: return false;
    }
}

Block Parser::block()
{
    Block out;
    while (!blockEnds()) {
        if (is(Tok::Return)) {
            const std::uint32_t at = peek().line;
            advance();
            out.push_back(returnStatement(at));
            break;
        }
        statement(out);
    }
    return out;
}

void Parser::statement(Block& out)
{
    NestingScope nest(depth_);
    if (nest.tooDeep())
        fail("chunk has too many syntax levels");
    const std::uint32_t at = peek().line;
    switch (type()) {
        case Tok::Semicolon: advance(); return;
        case Tok::DoubleColon: {
            advance();
            auto s = makeStat(SK::Label, at);
            s->label = name();
            expect(Tok::DoubleColon, "'::'");
            out.push_back(std::move(s));
            return;
        }
        case Tok::Break: {
            advance();
            if (functions_.back().loops == 0)
                fail(at, "break outside a loop at line " + std::to_string(at) + " near '" + near() + "'");
            out.push_back(makeStat(SK::Break, at));
            return;
        }
        case Tok::Goto: {
            advance();
            auto s = makeStat(SK::Goto, at);
            s->label = name();
            out.push_back(std::move(s));
            return;
        }
        case Tok::Do: {
            advance();
            auto s = makeStat(SK::Do, at);
            openBlock();
            s->body = block();
            closeBlock();
            expectMatch(Tok::End, Tok::Do, at);
            out.push_back(std::move(s));
            return;
        }
        case Tok::While: {
            advance();
            auto s = makeStat(SK::While, at);
            s->cond = expression();
            expect(Tok::Do, "'do'");
            openBlock();
            ++functions_.back().loops;
            s->body = block();
            --functions_.back().loops;
            closeBlock();
            expectMatch(Tok::End, Tok::While, at);
            out.push_back(std::move(s));
            return;
        }
        case Tok::Repeat: {
            advance();
            auto s = makeStat(SK::Repeat, at);
            // The condition sees the body's locals.
            openBlock();
            ++functions_.back().loops;
            s->body = block();
            --functions_.back().loops;
            expectMatch(Tok::Until, Tok::Repeat, at);
            s->cond = expression();
            closeBlock();
            out.push_back(std::move(s));
            return;
        }
        case Tok::If: advance(); out.push_back(ifStatement(at)); return;
        case Tok::For: advance(); out.push_back(forStatement(at)); return;
        case Tok::Function: advance(); out.push_back(functionStatement(at)); return;
        case Tok::Local: advance(); out.push_back(localStatement(at)); return;
        default: out.push_back(exprStatement()); return;
    }
}

StatPtr Parser::ifStatement(std::uint32_t at)
{
    auto s = makeStat(SK::If, at);
    s->cond = expression();
    expect(Tok::Then, "'then'");
    openBlock();
    s->body = block();
    closeBlock();
    while (is(Tok::Elseif)) {
        advance();
        ExprPtr cond = expression();
        expect(Tok::Then, "'then'");
        openBlock();
        Block body = block();
        closeBlock();
        s->elseIfs.emplace_back(std::move(cond), std::move(body));
    }
    if (eat(Tok::Else)) {
        s->hasElse = true;
        openBlock();
        s->orElse = block();
        closeBlock();
    }
    expectMatch(Tok::End, Tok::If, at);
    return s;
}

StatPtr Parser::forStatement(std::uint32_t at)
{
    const String first = name();
    StatPtr s;
    if (is(Tok::Assign)) {
        advance();
        s = makeStat(SK::NumFor, at);
        s->values.push_back(expression());
        expect(Tok::Comma, "','");
        s->values.push_back(expression());
        if (eat(Tok::Comma))
            s->values.push_back(expression());
        expect(Tok::Do, "'do'");
        openBlock();
        Local* var = declare(first);
        activate(var);
        s->locals.push_back(var);
    } else if (is(Tok::Comma) || is(Tok::In)) {
        s = makeStat(SK::GenFor, at);
        std::vector<String> names{first};
        while (eat(Tok::Comma))
            names.push_back(name());
        expect(Tok::In, "'in'");
        s->values = expressionList();
        expect(Tok::Do, "'do'");
        openBlock();
        for (const String& n : names) {
            Local* var = declare(n);
            activate(var);
            s->locals.push_back(var);
        }
    } else {
        fail("'=' or 'in' expected near '" + near() + "'");
    }
    ++functions_.back().loops;
    s->body = block();
    --functions_.back().loops;
    closeBlock();
    expectMatch(Tok::End, Tok::For, at);
    return s;
}

StatPtr Parser::functionStatement(std::uint32_t at)
{
    // function a.b.c:m(...) body
    String full = name();
    ExprPtr target = nameExpression(full, at);
    bool isMethod = false;
    while (is(Tok::Dot) || is(Tok::Colon)) {
        isMethod = is(Tok::Colon);
        advance();
        const std::uint32_t keyAt = peek().line;
        const String key = name();
        full += (isMethod ? ascii(":") : ascii(".")) + key;
        ExprPtr index = makeExpr(EK::Index, keyAt);
        index->a = std::move(target);
        index->b = makeExpr(EK::String, keyAt);
        index->b->text = key;
        target = std::move(index);
        if (isMethod)
            break;
    }
    if (target->kind == EK::Local)
        target->local->assigned = true;
    auto s = makeStat(SK::Assign, at);
    ExprPtr fn = makeExpr(EK::Function, at);
    fn->function = functionBody(at, full, isMethod);
    s->targets.push_back(std::move(target));
    s->values.push_back(std::move(fn));
    return s;
}

StatPtr Parser::localStatement(std::uint32_t at)
{
    if (eat(Tok::Function)) {
        auto s = makeStat(SK::LocalFunction, at);
        const String n = name();
        Local* local = declare(n);
        activate(local);  // visible in its own body, for recursion
        ExprPtr fn = makeExpr(EK::Function, at);
        fn->function = functionBody(at, n, false);
        local->function = fn->function.get();
        s->locals.push_back(local);
        s->values.push_back(std::move(fn));
        return s;
    }
    auto s = makeStat(SK::Local, at);
    std::vector<Local*> declared;
    int closes = 0;
    do {
        Local* local = declare(name());
        if (eat(Tok::Lt)) {
            const String attrib = name();
            if (attrib == u"close") {
                local->close = true;
                ++closes;
            } else if (attrib != u"const") {
                fail("unknown attribute '" + toUtf8(attrib) + "'");
            }
            expect(Tok::Gt, "'>'");
        }
        declared.push_back(local);
    } while (eat(Tok::Comma));
    if (closes > 1)
        fail("multiple to-be-closed variables in local list");
    if (eat(Tok::Assign))
        s->values = expressionList();
    // In scope from the next statement on: `local x = x` reads the outer x.
    for (Local* local : declared)
        activate(local);
    s->locals = std::move(declared);
    return s;
}

StatPtr Parser::returnStatement(std::uint32_t at)
{
    auto s = makeStat(SK::Return, at);
    if (!blockEnds() && !is(Tok::Semicolon))
        s->values = expressionList();
    eat(Tok::Semicolon);
    if (!blockEnds())
        fail("'<eof>' expected near '" + near() + "'");
    Function* f = functions_.back().function;
    if (s->values.size() > 1 || (s->values.size() == 1 && isMulti(*s->values[0])))
        f->singleResult = false;
    return s;
}

StatPtr Parser::exprStatement()
{
    const std::uint32_t at = peek().line;
    std::vector<ExprPtr> first;
    first.push_back(suffixedExpression());
    return finishExprStatement(at, std::move(first));
}

StatPtr Parser::finishExprStatement(std::uint32_t at, std::vector<ExprPtr> parsed)
{
    if (parsed.size() > 1 || is(Tok::Assign) || is(Tok::Comma)) {
        auto s = makeStat(SK::Assign, at);
        for (ExprPtr& e : parsed)
            s->targets.push_back(std::move(e));
        while (eat(Tok::Comma))
            s->targets.push_back(suffixedExpression());
        expect(Tok::Assign, "'='");
        s->values = expressionList();
        for (const ExprPtr& t : s->targets) {
            if (t->kind == EK::Local) {
                t->local->assigned = true;
            } else if (t->kind != EK::Global && t->kind != EK::Index) {
                fail(t->line, "syntax error near '='");
            }
        }
        for (const ExprPtr& t : s->targets) {
            if (t->kind == EK::Local && t->local->close)
                fail(t->line, "attempt to assign to const variable '" + toUtf8(t->local->name) + "'");
        }
        return s;
    }
    if (parsed[0]->kind != EK::Call && parsed[0]->kind != EK::Method)
        fail("syntax error near '" + near() + "'");
    auto s = makeStat(SK::Call, at);
    s->values.push_back(std::move(parsed[0]));
    return s;
}

std::unique_ptr<Function> Parser::functionBody(std::uint32_t at, const String& fname, bool isMethod)
{
    auto fn = std::make_unique<Function>();
    fn->line = at;
    fn->name = fname;
    functions_.push_back(FunctionState{fn.get(), {}, 0});
    openBlock();
    if (isMethod) {
        Local* self = declare(ascii("self"));
        activate(self);
        fn->params.push_back(self);
    }
    expect(Tok::LParen, "'('");
    if (!is(Tok::RParen)) {
        do {
            if (eat(Tok::Dots)) {
                fn->vararg = true;
                break;
            }
            Local* p = declare(name());
            activate(p);
            fn->params.push_back(p);
        } while (eat(Tok::Comma));
    }
    expect(Tok::RParen, "')'");
    fn->body = block();
    expectMatch(Tok::End, Tok::Function, at);
    closeBlock();
    functions_.pop_back();
    return fn;
}

// ------------------------------------------------------------- expressions ---

std::vector<ExprPtr> Parser::expressionList()
{
    std::vector<ExprPtr> out;
    out.push_back(expression());
    while (eat(Tok::Comma))
        out.push_back(expression());
    return out;
}

ExprPtr Parser::expression(int limit)
{
    NestingScope nest(depth_);
    if (nest.tooDeep())
        fail("chunk has too many syntax levels");
    ExprPtr left;
    const std::uint32_t at = peek().line;
    Op unary = Op::Add;
    bool isUnary = true;
    switch (type()) {
        case Tok::Not: unary = Op::Not; break;
        case Tok::Minus: unary = Op::Neg; break;
        case Tok::Hash: unary = Op::Len; break;
        case Tok::Tilde: unary = Op::BNot; break;
        default: isUnary = false; break;
    }
    if (isUnary) {
        advance();
        ExprPtr operand = expression(kUnaryPriority);
        if (unary == Op::Neg && operand->kind == EK::Number) {
            operand->number = -operand->number;
            left = std::move(operand);
        } else {
            left = makeExpr(EK::Unary, at);
            left->op = unary;
            left->a = std::move(operand);
        }
    } else {
        left = simpleExpression();
    }
    return expressionFrom(std::move(left), limit);
}

/// The binary operators after `left` that bind tighter than `limit`.
ExprPtr Parser::expressionFrom(ExprPtr left, int limit)
{
    Op op;
    Priority p;
    while (binaryOp(type(), op, p) && p.left > limit) {
        const std::uint32_t opAt = peek().line;
        advance();
        ExprPtr right = expression(p.right);
        ExprPtr bin = makeExpr(EK::Binary, opAt);
        bin->op = op;
        bin->a = std::move(left);
        bin->b = std::move(right);
        left = std::move(bin);
    }
    return left;
}

ExprPtr Parser::simpleExpression()
{
    const std::uint32_t at = peek().line;
    switch (type()) {
        case Tok::Number: {
            ExprPtr e = makeExpr(EK::Number, at);
            e->number = advance().number;
            return e;
        }
        case Tok::String: {
            ExprPtr e = makeExpr(EK::String, at);
            e->text = advance().text;
            return e;
        }
        case Tok::Nil: advance(); return makeExpr(EK::Nil, at);
        case Tok::True: advance(); return makeExpr(EK::True, at);
        case Tok::False: advance(); return makeExpr(EK::False, at);
        case Tok::Dots:
            if (!functions_.back().function->vararg)
                fail("cannot use '...' outside a vararg function near '...'");
            advance();
            return makeExpr(EK::Vararg, at);
        case Tok::LBrace: return tableConstructor();
        case Tok::Function: {
            advance();
            ExprPtr e = makeExpr(EK::Function, at);
            e->function = functionBody(at, String(), false);
            return e;
        }
        default: return suffixedExpression();
    }
}

ExprPtr Parser::nameExpression(const String& n, std::uint32_t at)
{
    if (Local* local = resolve(n)) {
        ExprPtr e = makeExpr(EK::Local, at);
        e->local = local;
        return e;
    }
    ExprPtr e = makeExpr(EK::Global, at);
    e->text = n;
    return e;
}

ExprPtr Parser::primaryExpression()
{
    const std::uint32_t at = peek().line;
    if (is(Tok::Name)) {
        const String n = advance().text;
        return nameExpression(n, at);
    }
    if (eat(Tok::LParen)) {
        ExprPtr inner = expression();
        expectMatch(Tok::RParen, Tok::LParen, at);
        if (!isMulti(*inner))
            return inner;
        ExprPtr e = makeExpr(EK::Paren, at);
        e->a = std::move(inner);
        return e;
    }
    fail("unexpected symbol near '" + near() + "'");
}

ExprPtr Parser::suffixedExpression()
{
    ExprPtr e = primaryExpression();
    for (;;) {
        const std::uint32_t at = peek().line;
        switch (type()) {
            case Tok::Dot: {
                advance();
                ExprPtr index = makeExpr(EK::Index, at);
                index->a = std::move(e);
                index->b = makeExpr(EK::String, at);
                index->b->text = name();
                e = std::move(index);
                break;
            }
            case Tok::LBracket: {
                advance();
                ExprPtr index = makeExpr(EK::Index, at);
                index->a = std::move(e);
                index->b = expression();
                expect(Tok::RBracket, "']'");
                e = std::move(index);
                break;
            }
            case Tok::Colon: {
                advance();
                ExprPtr m = makeExpr(EK::Method, at);
                m->a = std::move(e);
                m->text = name();
                m->list = callArguments();
                e = std::move(m);
                break;
            }
            case Tok::LParen:
            case Tok::String:
            case Tok::LBrace: {
                ExprPtr c = makeExpr(EK::Call, at);
                c->a = std::move(e);
                c->list = callArguments();
                e = std::move(c);
                break;
            }
            default: return e;
        }
    }
}

std::vector<ExprPtr> Parser::callArguments()
{
    std::vector<ExprPtr> args;
    const std::uint32_t at = peek().line;
    if (is(Tok::String)) {
        ExprPtr s = makeExpr(EK::String, at);
        s->text = advance().text;
        args.push_back(std::move(s));
        return args;
    }
    if (is(Tok::LBrace)) {
        args.push_back(tableConstructor());
        return args;
    }
    if (!eat(Tok::LParen))
        fail("function arguments expected near '" + near() + "'");
    if (!is(Tok::RParen))
        args = expressionList();
    expectMatch(Tok::RParen, Tok::LParen, at);
    return args;
}

ExprPtr Parser::tableConstructor()
{
    const std::uint32_t at = peek().line;
    expect(Tok::LBrace, "'{'");
    ExprPtr t = makeExpr(EK::Table, at);
    while (!is(Tok::RBrace)) {
        Field f;
        if (is(Tok::LBracket)) {
            advance();
            f.key = expression();
            expect(Tok::RBracket, "']'");
            expect(Tok::Assign, "'='");
            f.value = expression();
        } else if (is(Tok::Name) && type(1) == Tok::Assign) {
            f.key = makeExpr(EK::String, peek().line);
            f.key->text = advance().text;
            advance();
            f.value = expression();
        } else {
            f.value = expression();
        }
        t->fields.push_back(std::move(f));
        if (!eat(Tok::Comma) && !eat(Tok::Semicolon))
            break;
    }
    expectMatch(Tok::RBrace, Tok::LBrace, at);
    return t;
}

}  // namespace lua
}  // namespace internal
}  // namespace script
