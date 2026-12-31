// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Lua parser and lowering. The parser reads a chunk into a small Lua syntax tree, resolving every name to a local or a
// global as it goes (Lua's scoping is lexical and known in one pass). The lowering then rewrites the tree into the
// ECMAScript syntax tree: a chunk becomes one function, a Lua function a JavaScript function, a local
// a `let`. What Lua and JavaScript mean differently -- truth, arithmetic, indexing, calls, several results -- goes
// through the `__lua` helper object the registration installs (see lua.cpp), and Lua's global names are properties
// of `__luaG`, an object whose prototype is the engine's global object.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>

#include "script/internal/ecmascript/ast.hpp"
#include "script/internal/lua/lexer.hpp"

namespace script {
namespace internal {
namespace lua {

struct Function;
struct Expr;
struct Stat;
using ecmascript::NameRef;
using ecmascript::TreeSpan;
/// In the memory of the thread's newest tree, as all of the Lua tree is: nobody destroys it.
using ExprPtr = Expr*;
using StatPtr = Stat*;
using Block = TreeSpan<StatPtr>;
using ExprList = TreeSpan<ExprPtr>;

/// One local variable (a parameter, a `local`, a loop variable).
struct Local
{
    NameRef name;
    NameRef js;              ///< its name in the lowered program, unique in the chunk
    bool assigned = false;   ///< written somewhere after its declaration
    bool close = false;      ///< `<close>`
    Function* function = nullptr;  ///< set for `local function f`: what a call of `f` calls while it is not assigned
};

enum class EK : std::uint8_t
{
    Nil,
    True,
    False,
    Number,
    String,
    Vararg,
    Function,
    Table,
    Local,
    Global,
    Index,   ///< a[b]
    Call,    ///< a(list)
    Method,  ///< a:text(list)
    Binary,  ///< a op b
    Unary,   ///< op a
    Paren,   ///< (a): one value
};

enum class Op : std::uint8_t
{
    Add,
    Sub,
    Mul,
    Div,
    IDiv,
    Mod,
    Pow,
    Concat,
    Eq,
    Ne,
    Lt,
    Le,
    Gt,
    Ge,
    And,
    Or,
    BAnd,
    BOr,
    BXor,
    Shl,
    Shr,
    Neg,
    Not,
    Len,
    BNot,
};

struct Field
{
    ExprPtr key = nullptr;  ///< null: positional
    ExprPtr value = nullptr;
};

struct Expr
{
    EK kind = EK::Nil;
    Op op = Op::Add;
    std::uint32_t line = 0;
    double number = 0;
    NameRef text;  ///< a string's text, a global's or a method's name
    Local* local = nullptr;
    ExprPtr a = nullptr, b = nullptr;
    ExprList list;               ///< a call's arguments
    TreeSpan<Field> fields;      ///< a table constructor's fields
    Function* function = nullptr;
};

struct Function
{
    std::uint32_t line = 0;
    NameRef name;  ///< for stack traces
    TreeSpan<Local*> params;
    bool vararg = false;
    Block body;
    /// Every `return` gives at most one value, and none of them a call or `...`: a call of it needs no unpacking.
    bool singleResult = true;
};

enum class SK : std::uint8_t
{
    Local,        ///< local names = values
    Assign,       ///< targets = values
    Call,         ///< a call as a statement (in values[0])
    Do,
    While,        ///< while cond do body
    Repeat,       ///< repeat body until cond
    If,           ///< if cond then body {elseif} [else orElse]
    NumFor,       ///< for locals[0] = values[0], values[1] [, values[2]] do body
    GenFor,       ///< for locals in values do body
    Return,
    Break,
    Goto,
    Label,
    LocalFunction,  ///< local function locals[0]  (function in values[0])
};

struct ElseIf
{
    ExprPtr cond;
    Block body;
};

struct Stat
{
    SK kind = SK::Do;
    std::uint32_t line = 0;
    TreeSpan<Local*> locals;
    ExprList targets;
    ExprList values;
    ExprPtr cond = nullptr;
    Block body;
    TreeSpan<ElseIf> elseIfs;
    Block orElse;
    bool hasElse = false;
    NameRef label;
};

class Parser
{
public:
    Parser(std::string_view source, std::string name);

    /// The source as an expression list (`return <source>`) when it is one, as the interactive prompt reads it, so that
    /// `6 * 7` evaluates to 42; as a chunk otherwise. Throws the chunk's `Error(SyntaxError)` when it is neither.
    Function* parse();
    /// The whole chunk. Throws `Error(SyntaxError)`.
    Function* parseChunk();
    /// The source read as `return <source>`, which is how an expression evaluates (the interactive prompt does the
    /// same). Throws `Error(SyntaxError)` when it is not one expression list.
    Function* parseExpression();
    Function* parseEither();

private:
    const Token& peek() const noexcept { return cur_; }
    Tok type() const noexcept { return cur_.type; }
    /// The type of the token after the current one.
    Tok nextType()
    {
        if (!ahead_) {
            next_ = lexer_.next();
            ahead_ = true;
        }
        return next_.type;
    }
    bool is(Tok t) const noexcept { return type() == t; }
    Token advance()
    {
        const Token was = cur_;
        cur_ = ahead_ ? next_ : lexer_.next();
        ahead_ = false;
        return was;
    }
    bool eat(Tok t);
    void expect(Tok t, const char* what);
    void expectMatch(Tok t, Tok open, std::uint32_t openLine);
    [[noreturn]] void fail(const std::string& message) const;
    [[noreturn]] void fail(std::uint32_t line, const std::string& message) const;
    std::string near() const;
    NameRef name();

    // ---- scopes ----
    struct FunctionState
    {
        Function* function = nullptr;
        Vec<Vec<Local*>> blocks;
        int loops = 0;
    };
    Vec<FunctionState> functions_;
    Local* declare(NameRef name);
    Local* resolve(NameRef name) const;
    void openBlock() { functions_.back().blocks.emplace_back(); }
    void closeBlock() { functions_.back().blocks.pop_back(); }
    void activate(Local* local) { functions_.back().blocks.back().push_back(local); }

    // ---- statements ----
    Block block();  ///< statements up to a block end (not consumed)
    bool blockEnds() const noexcept;
    void statement(Block& out);
    StatPtr ifStatement(std::uint32_t at);
    StatPtr forStatement(std::uint32_t at);
    StatPtr functionStatement(std::uint32_t at);
    StatPtr localStatement(std::uint32_t at);
    StatPtr returnStatement(std::uint32_t at);
    StatPtr exprStatement();
    /// The assignment or call whose first expressions are `parsed`.
    StatPtr finishExprStatement(std::uint32_t at, ExprList parsed);
    Function* functionBody(std::uint32_t at, NameRef name, bool isMethod);

    // ---- expressions ----
    ExprPtr expression(int limit = 0);
    ExprPtr expressionFrom(ExprPtr left, int limit);
    ExprList expressionList();
    ExprPtr simpleExpression();
    ExprPtr primaryExpression();
    ExprPtr suffixedExpression();
    ExprPtr tableConstructor();
    ExprList callArguments();
    ExprPtr nameExpression(NameRef name, std::uint32_t at);

    std::string name_;
    Lexer lexer_;
    Token cur_, next_;
    bool ahead_ = false;  ///< `next_` is read
    PoolMap<const ecmascript::Name*, int> nameCounts_;
    std::size_t depth_ = 0;
};

/// The chunk as the engine's syntax tree: a program whose one statement calls the chunk's function, so the program's
/// value is what the chunk returns.
ecmascript::NodePtr lower(Function& main, const std::string& name);

/// Parse and lower a source. Throws `Error(SyntaxError)`.
ecmascript::NodePtr compile(std::string_view source, const std::string& name);

}  // namespace lua
}  // namespace internal
}  // namespace script
