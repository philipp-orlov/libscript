// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Reads a function that is left to compile without making its tree: what comes out is the summary of it and of each such
// function inside it. It knows plain JavaScript, and strict code: at anything else, and at any error, it gives up, and the
// parser reads the function instead (which also says what is wrong). A function it accepts has no early error of any kind.
#pragma once

#include "script/internal/ecmascript/function_texts.hpp"
#include "script/internal/ecmascript/lexer.hpp"

#include <cstdint>
#include <unordered_set>
#include <vector>

namespace script {
namespace internal {
namespace ecmascript {

class PreParser : private TokenReader
{
public:
    /// `texts`: the functions of earlier programs, if they are kept.
    PreParser(const TokenReader& tokens, ProgramFunctions& functions, FunctionTexts* texts, bool checkRegExps)
        : TokenReader(tokens), names_(functions.names), functions_(functions), texts_(texts), checkRegExps_(checkRegExps)
    {}

    /// The function or arrow function that starts at the cursor of `tokens`: its summary, now in `functions`. Null when it gave
    /// up or the function is none to leave to compile; the functions inside it that it has read are in `functions` all the same.
    /// The nesting the parser is at counts for what it reads.
    const FunctionSummary* read(const TokenReader& tokens, bool isArrow, bool isDeclaration, bool inClass, std::size_t depth, std::size_t exprDepth);
    /// The method whose parameters start at the cursor and whose text starts at `start`, on the same line. `accessor`: how
    /// many parameters it may have, -1 for any. `inClass`, here and above: there may be private names around it.
    const FunctionSummary* readMethod(const TokenReader& tokens, std::uint32_t start, bool async, bool generator, int accessor, bool inClass,
                                      std::size_t depth, std::size_t exprDepth);
    /// After null: no function that starts before this byte and is not in `functions` is worth another try.
    std::uint32_t settled() const noexcept { return settled_; }

private:
    enum class Kind : std::uint8_t
    {
        Value,    ///< nothing can be assigned to it
        Name,     ///< a variable
        Member,
        Chain,    ///< a member or call with `?.` in it, not in parentheses
        Array,    ///< a literal, which may turn out to be a pattern
        Object,
        Or,       ///< `||` or `&&`, not in parentheses
        Nullish,  ///< `??`, likewise
        Function,
        Arrow,    ///< nothing may follow it in an expression
    };
    struct Expr
    {
        Kind kind = Kind::Value;
        Name* name = nullptr;
        bool isPrivate = false;  ///< a member or a chain that ends in `.#x`
    };
    /// What the code of a method, a constructor, a field or a static block may do that other code may not, and may not.
    enum Of : std::uint8_t
    {
        kPlain = 0,
        kSuper = 1,        ///< `super.x`
        kSuperCall = 2,    ///< `super()`
        kNoArguments = 4,  ///< no `arguments`
        kNoReturn = 8,     ///< no `return`
    };
    enum class Bind : std::uint8_t
    {
        Lexical,  ///< `let`, `const`, a function of a block, the parameter of a catch clause
        Var,
        Param,
    };
    /// A name declared in a scope that is open.
    struct Decl
    {
        Name* name;
        std::uint32_t outer;  ///< `Name::decl` around it
        Bind kind;
    };
    struct Function
    {
        Function* outer;
        bool arrow, async, generator;
        std::uint8_t of = kPlain;
        bool usesSuper = false, strict = false;
        bool simple = true;        ///< no parameter is a pattern, a rest or has a default
        bool parameters = true;    ///< at them
        std::uint32_t mark = 0;    ///< of the names that are in `mentions_` for it
        std::size_t decls = 0, mentions = 0, stored = 0, labels = 0, covers = 0;
        unsigned blocks = 0;             ///< the scopes around the statement
        unsigned loops = 0, breaks = 0;  ///< the loops around it; and the switches too
        std::uint16_t nparams = 0, length = 0;
        bool rest = false, defaults = false;
    };
    /// Where to read again from.
    struct Place
    {
        std::uint32_t start, line;
        std::size_t lineStart, mentions, stored, covers;
    };
    struct Scope
    {
        PreParser& p;
        std::size_t start;
        explicit Scope(PreParser& parser) : p(parser), start(parser.scope_)
        {
            p.scope_ = p.decls_.size();
            ++p.fn_->blocks;
        }
        ~Scope()
        {
            --p.fn_->blocks;
            p.closeScope(start);
        }
    };

    void fail() noexcept;
    void advance();
    bool at(Tok t) const noexcept { return cur_.type == t; }
    bool eat(Tok t);
    void expect(Tok t);
    void semicolon();
    Place place() const
    {
        return {cur_.start, cur_.line, lexer_.knownLineStart(cur_.line), mentions_.size(), stored_.size(), covers_};
    }
    void back(const Place& to);

    void closeScope(std::size_t outer);
    void declare(Name* name, Bind kind);
    void mention(Name* name);
    void stores(Name* name);
    /// Whether a token names a variable, in code of any kind.
    static bool variable(const Token& t) noexcept;
    bool variable() const noexcept { return variable(cur_); }

    std::size_t enter(Function& f);
    const FunctionSummary* function(std::uint32_t start, std::uint32_t line, bool isDeclaration, bool atTop);
    const FunctionSummary* stepOver(const FunctionSummary& known, std::uint32_t start, std::uint32_t line);
    const FunctionSummary* arrow(std::uint32_t start, std::uint32_t line, bool atTop);
    const FunctionSummary* finish(Function& f, Name* name, bool namedExpr, bool isDeclaration, bool isMethod, std::uint32_t start, std::uint32_t line);
    const FunctionSummary* method(std::uint32_t start, std::uint32_t line, bool async, bool generator, int accessor, std::uint8_t of);
    template <class Read>
    const FunctionSummary* reading(const TokenReader& tokens, bool inClass, std::size_t depth, std::size_t exprDepth, const Read& read);
    /// The function whose `this` the code at the cursor has; null when that is one around what is read.
    Function* owner() const noexcept;
    void classLiteral(bool isDeclaration);
    /// The value of a field, or a static block.
    void initializer(bool block);
    void mentionPrivate();
    bool asyncMethodAhead();
    void parameters();
    void body();

    void statement();
    void bodyStatement(bool loop);
    void block(bool ownScope);
    void variables(Bind kind, bool isConst);
    void forStatement();
    void tryStatement();
    void switchStatement();

    /// Binds; whether it was a pattern.
    bool bindingTarget(Bind kind);
    void propertyKey();
    /// The literal at the cursor is a pattern of an assignment.
    void pattern();
    void patternTarget();

    Expr expression();
    Expr assignment();
    Expr conditional();
    Expr binary(int least);
    Expr unary();
    Expr callOrMember(Expr base, bool allowCall);
    Expr primary();
    Expr parenthesized();
    void arguments(bool executor);
    void arrayLiteral();
    void objectLiteral();
    void templateLiteral(bool tagged);
    /// What a store to `e`, which started at `from`, does; `e` may be read again as a pattern.
    void assignTo(const Expr& e, const Place* from);

    NameTable& names_;
    ProgramFunctions& functions_;
    FunctionTexts* const texts_;
    const bool checkRegExps_;
    bool failed_ = false;
    bool noIn_ = false;
    bool pieces_ = false;  ///< in a piece of a template, whose offsets are not the source's
    std::uint32_t settled_ = 0;
    bool inClass_ = false;  ///< `read`
    std::uint32_t prevEnd_ = 0, prevLine_ = 1;
    std::uint32_t arrowStart_ = ~0u;  ///< where an expression starts that may be an arrow function
    std::uint32_t keepAt_ = ~0u;      ///< where a function starts that is not to wait: a promise's executor
    std::size_t depth_ = 0, exprDepth_ = 0;
    /// The literals read so far that only a pattern may hold (`{a = 1}`, `__proto__` twice).
    std::size_t covers_ = 0;
    Function* fn_ = nullptr;
    std::vector<Decl> decls_;
    std::size_t scope_ = 0;  ///< where the innermost scope starts in `decls_`
    Names mentions_, stored_;
    Names labels_;
    std::vector<char> loopLabels_;  ///< of each label, whether it is of a loop
    std::unordered_set<std::uint32_t> arrows_;  ///< the `(` that were found to start an arrow function
};

}  // namespace ecmascript
}  // namespace internal
}  // namespace script
