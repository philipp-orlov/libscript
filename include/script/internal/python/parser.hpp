// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Python parser. Recursive descent over the token stream, producing the
// ECMAScript syntax tree directly: there is no Python tree
// in between, because every Python construct the front end accepts has a
// JavaScript spelling and the rewrite is local. Whatever has none --
// generators, `with`, `**kwargs`, multiple inheritance -- is refused here with
// a `SyntaxError` that says so.
//
// The rewrites that are not one-to-one live in the `__py` helper object the
// registration installs (see python.cpp): indexing goes through
// `__py.getitem`, truth tests through `__py.truthy`, `in` through
// `__py.contains`, `==` through `__py.eq` unless one side is a literal, and
// the dozen method names whose Python and JavaScript meanings differ go
// through `__py.m_<name>`.
#pragma once

#include <cstdint>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "script/internal/ecmascript/ast.hpp"
#include "script/internal/python/lexer.hpp"

namespace script {
namespace internal {
namespace python {

class Parser
{
public:
    /// `source` and `name`, the source's in messages, must outlive the parser.
    Parser(std::string_view source, const std::string& name);

    /// A whole module, as an `NK::Program`. Throws `Error(SyntaxError)`.
    ecmascript::NodePtr parseModule();

private:
    using Node = ecmascript::Node;
    using NodePtr = ecmascript::NodePtr;
    using NodeList = ecmascript::NodeList;
    using NK = ecmascript::NK;
    using JTok = ecmascript::Tok;

    // ---- token plumbing ----
    const Token& peek(std::size_t ahead = 0) const noexcept
    {
        const std::size_t i = pos_ + ahead;
        return i < toks_.size() ? toks_[i] : toks_.back();
    }
    Tok type(std::size_t ahead = 0) const noexcept { return peek(ahead).type; }
    const Token& advance() { return toks_[pos_ < toks_.size() - 1 ? pos_++ : pos_]; }
    bool is(Tok t) const noexcept { return type() == t; }
    bool eat(Tok t);
    void expect(Tok t, const char* what);
    [[noreturn]] void fail(const std::string& message) const;
    [[noreturn]] void fail(std::uint32_t line, const std::string& message) const;
    std::uint32_t line() const noexcept { return peek().line; }

    // ---- scopes ----
    /// One function, module or class body being parsed. A function's assigned
    /// names become a `let` at the top of its body; the module's become a
    /// `var`, which is how they land on the global object.
    struct Scope
    {
        enum class Kind : std::uint8_t
        {
            Module,
            Function,
            Class,
        } kind = Kind::Module;
        /// False for a lambda or comprehension: it emits no declarations, so
        /// its temporaries belong to the enclosing function.
        bool holdsTemps = true;
        Vec<String> declared;
        using Names = std::set<String, std::less<String>, PoolAlloc<String>>;
        Names seen;
        Names params;
        Names globals;
        Names nonlocals;
        /// Set on a method's scope: the name its first parameter gave `self`.
        String selfName;
        /// Set on a class scope, for `Base.__init__(self, ...)` and `super()`.
        String className;
        String baseName;
        /// A `raise` with no operand rethrows this.
        String currentException;
    };
    Vec<Scope> scopes_;
    Scope& scope() { return scopes_.back(); }
    /// The nearest function or module scope.
    Scope& varScope();
    const Scope* classScope() const;
    void declareName(const String& name);
    String newTemp();
    void newTempNamed(const String& name);
    NodePtr shortCircuit(bool isOr, NodePtr left, NodePtr right, std::uint32_t at);
    NodePtr declarations(Scope& s, ecmascript::VarKind kind, std::uint32_t at);

    // ---- statements ----
    void statement(NodeList& out);
    void simpleStatement(NodeList& out);
    void expressionOrAssignment(NodeList& out);
    NodePtr block();  ///< `:` NEWLINE INDENT ... DEDENT, or `:` simple statements
    NodePtr ifStatement();
    NodePtr whileStatement();
    NodePtr forStatement();
    NodePtr tryStatement();
    NodePtr functionDef(Vec<String> decorators, bool inClass, ecmascript::PropKind& kind,
                        bool& isStatic);
    void classDef(NodeList& out);
    void decorated(NodeList& out);
    NodePtr importStatement();
    NodePtr assignTo(NodePtr target, NodePtr value, std::uint32_t at);
    NodePtr augmentedAssign(NodePtr target, Tok op, NodePtr value, std::uint32_t at);
    /// Turn an expression that was parsed as a value into an assignment target.
    NodePtr toTarget(NodePtr expr, bool declare);
    NodeList parameters(bool isMethod, String* selfName);

    // ---- expressions ----
    NodePtr expression();       ///< anything, `a if c else b` and `lambda` included
    NodePtr exprList();         ///< `a, b` -> tuple; a single expression otherwise
    NodePtr exprListNoCond();   ///< the same, without conditional/lambda (a `for` head)
    NodePtr lambda();
    NodePtr ternary();
    NodePtr orTest();
    NodePtr andTest();
    NodePtr notTest();
    NodePtr comparison();
    NodePtr comparisonOne(Tok op, bool negate, NodePtr left, NodePtr right, std::uint32_t at);
    NodePtr bitOr();
    NodePtr bitXor();
    NodePtr bitAnd();
    NodePtr shift();
    NodePtr arith();
    NodePtr term();
    NodePtr factor();
    NodePtr power();
    NodePtr primary();
    NodePtr atom();
    NodePtr trailers(NodePtr base);
    NodePtr callExpression(NodePtr callee, std::uint32_t at);
    NodePtr subscript(NodePtr base, std::uint32_t at);
    NodePtr stringAtom();
    NodePtr fstring(const FString& text, std::uint32_t at);
    NodePtr listDisplay();
    NodePtr dictOrSetDisplay();
    NodePtr parenthesized();
    /// `expr for x in xs if c ...` after the first element has been parsed.
    NodePtr comprehension(NodePtr element, NodePtr value, int kind);
    NodePtr starred();

    // ---- lowering helpers ----
    static NodePtr make(NK kind, std::uint32_t at) { return ecmascript::makeNode(kind, at); }
    NodePtr ident(StringView name, std::uint32_t at);
    NodePtr member(NodePtr object, StringView name, std::uint32_t at);
    NodePtr call(NodePtr callee, NodeList args, std::uint32_t at);
    /// `__py.<name>(args...)`.
    NodePtr helper(const char* name, NodeList args, std::uint32_t at);
    NodePtr number(double value, std::uint32_t at);
    NodePtr string(const String& text, std::uint32_t at);
    NodePtr undefinedValue(std::uint32_t at);
    NodePtr binary(JTok op, NodePtr a, NodePtr b, std::uint32_t at);
    NodePtr logical(JTok op, NodePtr a, NodePtr b, std::uint32_t at);
    NodePtr unary(JTok op, NodePtr a, std::uint32_t at);
    NodePtr assign(NodePtr target, NodePtr value, std::uint32_t at);
    NodePtr exprStatement(NodePtr e);
    NodePtr blockOf(NodeList statements, std::uint32_t at);
    NodePtr constDecl(const String& name, NodePtr init, std::uint32_t at);
    /// Wrap a condition in `__py.truthy` unless it is already a boolean.
    NodePtr truth(NodePtr e);
    static bool isBoolish(const Node& n);
    static bool isLiteral(const Node& n);
    static NodePtr clone(const Node& n);
    static bool isNoneLiteral(const Node& n);
    static bool containsSuperCall(const Node& n);
    static void collectNames(const Node& target, Vec<String>& out);

    // ---- calls with keyword arguments ----
    struct Signature
    {
        Vec<String> params;
        bool variadic = false;
    };
    struct PendingCall
    {
        Node* call = nullptr;
        String callee;
        Vec<std::pair<String, NodePtr>> keywords;
        std::uint32_t line = 0;
    };
    PoolMap<String, Signature> functions_;
    PoolSet<String> classes_;
    Vec<PendingCall> pendingCalls_;
    void resolveKeywordCalls();
    bool isKnownClass(StringView name) const;

    Vec<Token> toks_;
    std::size_t pos_ = 0;
    const std::string& name_;
    int tempCounter_ = 0;
    std::size_t depth_ = 0;  ///< levels of nested statements and expressions being parsed
};

}  // namespace python
}  // namespace internal
}  // namespace script
