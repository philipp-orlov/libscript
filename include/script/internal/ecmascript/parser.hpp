// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Recursive-descent parser with operator-precedence expression parsing.
#pragma once

#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "script/internal/ecmascript/ast.hpp"
#include "script/internal/ecmascript/lexer.hpp"

namespace script {
struct SourceReplacements;
namespace internal {
namespace ecmascript {

/// Parses a whole script. Throws `Error(ErrorCode::SyntaxError)` on the first
/// problem, with the source name and line in the message.
///
/// One parser serves both ECMAScript languages: with `typescript` false every
/// TypeScript-only construct -- annotations, `as`, generics, `enum`,
/// `interface`, access modifiers -- is refused where JavaScript would refuse
/// it, and the contextual keywords are just names.
/// What a module's `import` and `export` declarations say (`Parser::parseModule`). Each import binding is a parameter of
/// the module's function after `%module`, in the order of `imports`.
struct ModuleSyntax
{
    struct Request
    {
        String specifier;
        String type;  ///< `with { type: "json" }`; empty when not given
        /// `import defer * as ns from` gives "defer" and `import source x from` gives "source"; empty for the others.
        /// The import of such a request has `*` as its name: the deferred namespace, or the source of the module.
        String phase;
        /// More than the bindings of an import asks for it (`import "x"`, `export * from "x"`): it stays without them.
        bool needed = false;
    };
    struct Import
    {
        std::uint32_t request = 0;
        String local;
        String imported;  ///< `*` for `import * as local`
    };
    struct LocalExport
    {
        String exported;
        String local;
        /// The binding never changes once it is set (`const`, or a function or class no code assigns to): its value may
        /// be copied once the module has run.
        bool fixed = false;
    };
    struct IndirectExport
    {
        String exported;
        std::uint32_t request = 0;
        String imported;  ///< `*` for `export * as exported from`
    };
    std::vector<Request> requests;
    std::vector<Import> imports;
    std::vector<LocalExport> locals;
    std::vector<IndirectExport> indirect;
    std::vector<std::uint32_t> stars;  ///< `export * from`: requests
    bool hasModuleSyntax = false;      ///< an `import` or `export` declaration, or `await` at the top level
    bool topLevelAwait = false;
};

class FunctionTexts;
struct FunctionSummary;
struct ProgramFunctions;
class FunctionSink;
class PreParser;

class Parser : private TokenReader
{
public:
    Parser(std::string_view source, std::string sourceName, bool typescript = true);
    ~Parser();

    /// Read JSX, whatever the name of the source ends with.
    void readJsx() { configureJsx(true); }
    NodePtr parseProgram();
    /// A source as a module, made into a program whose value is one function. With module syntax (`out.hasModuleSyntax`)
    /// it is strict, async when the top level awaits, and takes `(%module, <each import binding>)`; it calls
    /// `%module.export([name, getter, ...])` first, for every local export. Without, it is the source as the body of a
    /// sloppy function that takes `scriptParams` and then `%module` (a CommonJS wrapper). `import(x)` is
    /// `%module.import(x)` and `import.meta` is `%module.meta` in either. A module with module syntax that names one
    /// of `scriptParams` (as Bun allows `require` in an ES module) reads it from `%module`: its function binds each such
    /// name to `%module.<name>` and runs the module's own code in an inner function, where the module may declare the
    /// same name itself.
    NodePtr parseModule(ModuleSyntax& out, const std::vector<String>& scriptParams);
    std::size_t sourceBytes() const noexcept { return source_.size(); }
    /// The function whose text starts at byte `start`, on line `line`, parsed again on its own: a plain function needs
    /// nothing of what is around it. `lineStart`, when known, is where the line starts (`Lexer::seek`).
    NodePtr parseFunctionAt(std::uint32_t start, std::uint32_t line, bool isDeclaration, std::size_t lineStart = std::size_t(-1));
    /// The arrow function whose text starts at byte `start`, parsed again on its own: its parameters and a body in braces.
    NodePtr parseArrowAt(std::uint32_t start, std::uint32_t line, std::size_t lineStart = std::size_t(-1));
    /// The method or accessor whose text starts at byte `start` (`FunctionSummary::isMethod`), parsed again on its own.
    NodePtr parseMethodAt(std::uint32_t start, std::uint32_t line, std::size_t lineStart = std::size_t(-1));
    /// After `parseFunctionAt` or `parseArrowAt`: where the function's first line starts, for the next function on it.
    std::size_t seekLineStart() const noexcept { return seekLineStart_; }
    /// A regular expression literal is then taken as its text, with no check of the pattern. For a caller that only
    /// prints the source again (the bundler): the check compiles the pattern, case tables and all, and the program
    /// that runs the output checks it anyway. A file of 9 MB with some thousands of literals spent 5% there.
    void skipRegExpChecks() noexcept { checkRegExps_ = false; }
    /// `parseModule` then does not look for the exports that never change (`ModuleSyntax::LocalExport::fixed`): none
    /// is marked. For a caller that does not ask (the bundler): the look walks the whole tree once more.
    void skipFixedExports() noexcept { findFixed_ = false; }
    /// Whether `parseModule` takes out the imports whose names no code reads. If not called: in TypeScript only.
    void dropUnreadImports(bool drop) noexcept { dropUnread_ = drop; }
    /// `parseModule` then makes the function of a module a generator function (`ModuleInfo::twoStep`): the compiler has
    /// it stop after its call of `%module.export`.
    void twoStepModule() noexcept { twoStep_ = true; }
    /// The functions that `texts` knows are stepped over (`NodeExtra::known`): for a script in JavaScript.
    void useTexts(FunctionTexts* texts) noexcept { texts_ = texts; }
    /// Step over the functions of `known`, which is of this source (those inside the one `parseFunctionAt` or
    /// `parseArrowAt` is about to read).
    void useKnown(const ProgramFunctions* known) noexcept { known_ = known; }
    /// The tree is for the compiler alone: many numbers in an array literal are one node (`NK::NumberRun`).
    void useNumberRuns() noexcept { numberRuns_ = true; }
    /// Tell `sink` of the functions read, for a source in JavaScript; a node of one it summarizes stands for it
    /// (`NodeExtra::known`) as if it had been stepped over.
    void useSink(FunctionSink* sink) noexcept { sink_ = sink; }
    /// Leave functions of a source in JavaScript to compile, into `functions` (whose table has the names of the tree), without
    /// making their trees, where that can be done (`PreParser`).
    void skim(ProgramFunctions& functions);

private:
    bool checkRegExps_ = true;
    bool findFixed_ = true;
    bool dropUnread_ = false;
    bool legacyDecorators_ = false;  ///< TypeScript's old decorators: "/* @experimentalDecorators " is in the source
    bool twoStep_ = false;
    FunctionTexts* texts_ = nullptr;
    const ProgramFunctions* known_ = nullptr;
    FunctionSink* sink_ = nullptr;
    std::uint32_t inClass_ = 0;       ///< the classes around the token
    std::uint32_t keepAt_ = ~0u;      ///< where a function starts whose tree is wanted: a promise's executor, a default export
    std::uint32_t partStart_ = 0;  ///< where the function that is read again starts
    std::unique_ptr<PreParser> skim_;
    std::uint32_t groupStart_ = ~0u;  ///< where an operand starts that is probably called where it stands, if it is a function
    /// The function at the cursor, read without a tree and stepped over; null when it has to be read.
    NodePtr skimmed(NK kind, bool isDeclaration);
    /// The function that starts at the token, if it is one to step over.
    const FunctionSummary* knownInner(bool isArrow) const;
    const FunctionSummary* knownAt(std::uint32_t start) const;
    /// The same for the method whose parameters start at the token, and whose text starts at `start`: stepped over when it is
    /// known, read without a tree if it can be, else null.
    NodePtr leftMethod(std::uint32_t start, std::uint32_t line, PropKind kind, bool async, bool generator);
    /// Steps over it, whose text starts at `start`: the node that stands for it.
    NodePtr stepOver(const FunctionSummary& known, NK kind, std::uint32_t start);
    NodePtr stepOver(const FunctionSummary& known, NK kind) { return stepOver(known, kind, cur_.start); }
    /// Names that a function stepped over reads, for `noteName`.
    void noteNames(const FunctionSummary& known);
    /// What a function read may change: the state before it.
    struct BeforeFunction
    {
        TreeMemory::Mark memory;
        std::size_t patterns;
    };
    BeforeFunction beforeFunction() const { return {TreeMemory::current().mark(), patternOnly_.size()}; }
    /// `n`, a function just read, or what stands for it when the sink has made its summary.
    NodePtr functionDone(NodePtr n, const BeforeFunction& before);
    std::uint32_t blockEndLine_ = 0;  ///< the line of the last block's closing brace
    // ---- token plumbing ----
    void advance();
    bool at(Tok t) const noexcept { return cur_.type == t; }
    bool eat(Tok t);
    void expect(Tok t, const char* what);
    void semicolon();  ///< consumes `;`, or applies automatic insertion
    /// Consumes one `>`. Nested generics close as `>>` or `>>>`, which the
    /// lexer has already merged into a shift, so the surplus is pushed back by
    /// rewriting the current token rather than by re-lexing.
    void closeAngle();
    [[noreturn]] void fail(const std::string& message) const;
    /// Tokens that may stand in for an identifier: contextual keywords.
    static bool identifierLike(Tok t) noexcept;
    /// After a `.` or in a property key, every keyword is just a name.
    NameRef propertyName();

    // ---- statements ----
    NodePtr statement();
    NodePtr block();
    NodePtr varStatement(VarKind kind);
    /// At `using x` or `await using x`, which start a declaration: the kind; `None` at anything else. In the head of a
    /// `for`, `using of` starts one only before `=`.
    VarKind usingAhead(bool forHead);
    /// The `= initialiser` part of a declaration whose target is parsed.
    NodePtr declarator(NodePtr target, VarKind kind);
    NodePtr ifStatement();
    NodePtr forStatement();
    NodePtr whileStatement();
    NodePtr doStatement();
    NodePtr tryStatement();
    NodePtr switchStatement();
    NodePtr functionDeclaration();
    NodePtr classDeclaration(bool isAbstract);

    // ---- TypeScript declarations ----
    NodePtr typeAliasDeclaration();
    NodePtr interfaceDeclaration();
    NodePtr enumDeclaration(bool isConst);
    NodePtr namespaceDeclaration();
    /// `declare ...`: the body is parsed and then marked ambient.
    NodePtr ambientDeclaration();
    /// True when the current contextual keyword really does open a declaration
    /// rather than name a variable -- `type x = 1` against `type = 1`.
    bool startsDeclaration(Tok keyword);

    // ---- types ----
    /// `: T` if one is written, else null.
    NodePtr typeAnnotation();
    NodePtr typeExpr();  ///< the whole grammar, unions included
    NodePtr intersectionType();
    NodePtr postfixType();  ///< `T[]` and `T[K]` suffixes
    NodePtr primaryType();
    NodePtr typeLiteral();
    NodePtr typeMember();
    NodePtr tupleType();
    /// A parenthesised type or a function type; told apart the same way an
    /// arrow function is.
    NodePtr parenOrFunctionType();
    NodeList typeParameterList();  ///< `<T extends C = D, ...>`
    NodeList typeArguments();      ///< `<A, B>`
    /// True when the `<` at the cursor opens type arguments to a call rather
    /// than a less-than. Implemented by scanning to the matching `>`.
    bool looksLikeTypeArguments();
    /// True when the `<` at the cursor opens a generic arrow function.
    bool looksLikeGenericArrow();

    // ---- expressions ----
    NodePtr expression();  ///< comma operator
    NodePtr assignment();
    NodePtr conditional();
    NodePtr binary(int minPrecedence);
    NodePtr unary();
    NodePtr postfix();
    NodePtr callOrMember(NodePtr base, bool allowCall);
    NodePtr primary();
    NodePtr objectLiteral();
    NodePtr numberRun();
    NodePtr arrayLiteral();
    NodePtr templateLiteral(bool tagged = false);

    // ---- JSX (sources named .jsx or .tsx) ----
    /// How JSX is lowered. Automatic (the default): `jsx`, `jsxs` and `Fragment` from `<importSource>/jsx-runtime`,
    /// imported by the module under hidden names. Classic: calls of `factory`, with `fragment` for `<>`. The pragmas
    /// `@jsxRuntime`, `@jsxImportSource`, `@jsx` and `@jsxFrag` in the source set them, so a function parsed again
    /// later is lowered the same way. `@jsxDev` picks the automatic runtime's development form, as Bun outside
    /// production: `jsxDEV(type, props, key, isStaticChildren, undefined, this)` from `<importSource>/jsx-dev-runtime`.
    struct Jsx
    {
        bool enabled = false;
        bool automatic = true;
        bool dev = false;
        String factory;
        String fragment;
        String importSource;
    };
    Jsx jsx_;
    /// The automatic runtime's names the source used: 1 `jsx` (`jsxDEV` in the development form), 2 `jsxs`,
    /// 4 `Fragment`.
    unsigned jsxUsed_ = 0;
    /// Where reading by hand is inside an element: a byte offset and its line.
    std::size_t jsxPos_ = 0;
    std::uint32_t jsxLine_ = 1;
    void configureJsx(bool always = false);
    /// An element or fragment; `cur_` is its `<`. Leaves `cur_` at the token after it.
    NodePtr jsxElement();
    /// The element whose `<` is just before `jsxPos_`; leaves `jsxPos_` after its last `>`.
    NodePtr jsxElementAt();
    /// An expression in braces, `jsxPos_` just after the `{`; null when empty. Leaves `jsxPos_` after the `}`.
    NodePtr jsxBraced(bool allowSpread, bool& spread);
    void jsxSkipSpace();
    std::string jsxName(bool tag);
    [[noreturn]] void jsxFail(const std::string& message) const;
    NodePtr functionExpression(bool isDeclaration);
    NodePtr classExpression(bool isDeclaration, bool isAbstract);
    NodePtr decoratorList();
    /// `evalBefore` is the count of `eval` calls when the arrow's text began, its parameters included.
    NodePtr arrowFromParams(NodeList params, NodePtr returnType, std::uint32_t line, std::uint32_t evalBefore);
    NodeList argumentList(bool executor = false);  ///< `executor`: of `new Promise`
    /// `allowModifiers` admits `private x: T` constructor parameter properties.
    NodeList parameterList(bool allowModifiers = false);

    // ---- patterns ----
    NodePtr bindingTarget();
    /// A binding target with an optional `= default`.
    NodePtr bindingElement();
    NodePtr arrayPattern();
    NodePtr objectPattern();
    /// Reinterpret an already-parsed expression as an assignment target.
    NodePtr toPattern(NodePtr expr);
    /// True when the parenthesised run starting at the current `(` is an arrow
    /// parameter list. Implemented by scanning to the matching `)`.
    bool looksLikeArrow();

    std::string name_;
    std::size_t seekLineStart_ = std::size_t(-1);
    /// The next token into `cur_`; nodes made from now on take its column.
    void lexNext(bool regexAllowed)
    {
        read(regexAllowed);
        TreeMemory& tree = TreeMemory::current();
        tree.column = cur_.col;
        argumentsNames_ += cur_.text.is(tree.names().arguments);
    }
    /// Where a call of `callee` is reported: a method's name, else where the callee starts.
    static std::uint32_t calleeColumn(const Node& callee)
    {
        return callee.kind == NK::Member && callee.nameCol ? callee.nameCol : callee.col;
    }
    /// Where the token before `cur_` ended, in bytes: the end of whatever was parsed last.
    std::uint32_t prevEnd_ = 0;
    /// Parsing a piece of a template literal, whose offsets are not the source's.
    bool noSourceRanges_ = false;
    /// Records `n`'s text as running from `start` to the end of the last token, unless offsets mean nothing here.
    NodePtr withSource(NodePtr n, std::uint32_t start)
    {
        if (!noSourceRanges_ && n) {
            n->srcStart = start;
            n->srcEnd = prevEnd_;
        }
        return n;
    }
    std::string_view source_;
    std::size_t depth_ = 0;  ///< guards against pathological nesting
    std::size_t exprDepth_ = 0;  ///< the same for expressions
    /// Tokens `looksLikeArrow` has scanned ahead so far, and the most it may scan in this source. Every `(` that
    /// starts an expression is scanned to its closing `)`, so nested parentheses make the work grow with the product
    /// of the nesting and the length; the cap keeps hostile input at a few times the length of the source.
    std::size_t lookahead_ = 0;
    std::size_t lookaheadLimit_ = 0;
    /// What scanning ahead found out about the `(`s it went past, by the offset just after each: whether an arrow
    /// follows its `)`. The tokens from there on are the same whoever reads them, so each is scanned once.
    std::unordered_map<std::size_t, bool> arrowAfter_;
    bool ambient_ = false;   ///< inside `declare`: bodies are not required
    bool noIn_ = false;      ///< parsing a for-in head: `in` ends the expression
    bool numberRuns_ = false;
    std::size_t triedRun_ = 0;  ///< up to here there is none that is long enough
    /// How many calls of a name `eval` have been parsed: a function holds one if the count moved while it was parsed.
    std::uint32_t evalCalls_ = 0;
    /// The same for the functions and classes, the name `arguments` and the assignments that `Node::noAppends` is about.
    std::uint32_t functions_ = 0, argumentsNames_ = 0, appends_ = 0;
    void noteCallee(const Node& callee)
    {
        if (callee.kind == NK::Identifier && callee.text.is(TreeMemory::current().names().eval))
            ++evalCalls_;
    }
    bool arrowIsAsync_ = false;  ///< the arrow function about to be parsed was written `async`
    bool inParameters_ = false;
    bool letIsName_ = false;  ///< the statement about to be read is the body of another: a `let` at its start is a name
    bool inStaticBlock_ = false;
    NodePtr decorators_;  ///< the decorators written before `export`, for the class that follows
    bool inGenerator_ = false;  ///< `yield` is an operator here, not a name
    bool inAsync_ = false;      ///< `await` is an operator here, not a name
    std::uint32_t fnDepth_ = 0;  ///< functions around the token (a module's own function not counted)
    std::uint32_t plainFnDepth_ = 0;  ///< those of them that are no arrow functions
    /// What a module does not allow and a script in a function does (a `return` at the top level, `new.target` there,
    /// an HTML comment is found at the end): the first one seen, reported when the source turns out to be a module.
    std::string moduleError_;
    void noteModuleError(const char* message)
    {
        if (module_ && moduleError_.empty())
            moduleError_ = message;
    }
    /// Parsing a module (`parseModule`): its declarations go here; null otherwise.
    ModuleSyntax* module_ = nullptr;
    /// A module's script parameter names (`require`, `__dirname`, ...), and which of them its code names (bit i for
    /// name i): an ES module that names one reads it from `%module` (see `parseModule`).
    const std::vector<String>* scriptNames_ = nullptr;
    std::uint32_t scriptNamesUsed_ = 0;
    void noteName(const String& name)
    {
        if (!scriptNames_)
            return;
        for (std::size_t i = 0; i < scriptNames_->size() && i < 32; ++i)
            if ((*scriptNames_)[i] == name)
                scriptNamesUsed_ |= 1u << i;
    }
    bool importEqualsAhead(Lexer probe) const;
    NodePtr importEquals(std::uint32_t line);
    bool oldNamespaceAhead();
    std::uint32_t moduleRequest(String specifier, String type, String phase = {}, bool needed = true);
    /// A string that names an import or an export: fails for a lone surrogate.
    void checkModuleName(const String& name);
    /// What only a module's whole body tells: its functions are declared once, and what it exports is declared.
    void checkModuleNames(const ModuleSyntax& out, const NodeList& body);
    /// Takes out the imports whose names no code reads (`dropUnread_`), and the modules nothing asks for then.
    void dropImports(ModuleSyntax& out, const NodeList& body) const;
    /// `with { type: "json" }` after a module specifier: the type, or empty.
    String importAttributes();
    NodePtr importDeclaration();
    NodePtr exportDeclaration();
    /// The kind of function whose parameters and body are about to be parsed, which those words depend on.
    struct FunctionKind
    {
        Parser& parser;
        bool generator, async;
        bool parameters, staticBlock;
        bool arrow = false;
        std::vector<String> labels;
        FunctionKind(Parser& p, bool isGenerator, bool isAsync, bool isArrow = false)
            : parser(p), generator(p.inGenerator_), async(p.inAsync_), parameters(p.inParameters_), staticBlock(p.inStaticBlock_)
        {
            labels.swap(p.labels_);
            ++p.fnDepth_;
            ++p.functions_;
            arrow = isArrow;
            if (!isArrow)
                ++p.plainFnDepth_;
            p.inGenerator_ = isGenerator;
            p.inAsync_ = isAsync;
            p.inParameters_ = false;
            // (An arrow function's parameters are parsed before this: `await` names nothing there.)
            p.inStaticBlock_ = false;
        }
        ~FunctionKind()
        {
            --parser.fnDepth_;
            if (!arrow)
                --parser.plainFnDepth_;
            parser.labels_.swap(labels);
            parser.inGenerator_ = generator;
            parser.inAsync_ = async;
            parser.inParameters_ = parameters;
            parser.inStaticBlock_ = staticBlock;
        }
    };
    struct FlagSet
    {
        bool& flag;
        bool old;
        FlagSet(bool& f, bool value) : flag(f), old(f) { f = value; }
        ~FlagSet() { flag = old; }
    };
    /// `async` followed by what makes it a modifier of a method rather than the method's name.
    void checkReference();
    /// Refuse `n` as what an assignment, `++` or `--` writes to when it is an optional chain or `import.meta`.
    void checkTarget(const Node& n);
    /// Object literals that are valid as assignment patterns only (`{ a = 1 }`, `__proto__` twice), with their lines:
    /// `toPattern` takes one out, and one left at the end of the source is an error.
    std::vector<std::pair<const Node*, std::uint32_t>> patternOnly_;
    void checkPatternOnly();
    std::vector<String> labels_;  ///< the labels around the statement, of the function being parsed
    bool part_ = false;  ///< parsing one function of a source that was parsed before (`parseFunctionAt`): what is around it is not known
    bool noLabelledFunction_ = false;  ///< the statement is the body of a loop, an `if` or a `with`
    void privateMember(Node& member);
    /// A statement that is the body of an `if`, a loop or a label: no declarations.
    NodePtr bodyStatement(bool allowsFunction, bool labelBody = false);
    bool asyncMethodAhead();
    bool asyncFunctionAhead();
    bool asyncArrowAhead();
    bool typescript_ = true; ///< accept the TypeScript syntax on top of JavaScript
};

/// Replaces in the tree of a module (`Parser::parseModule` of `source`) the names that `what` says, where they are no
/// locals. Whether there was one. (In printer.cpp, which knows the scopes.)
bool replaceInTree(NodePtr& tree, const ModuleSyntax& syntax, std::string_view source, const SourceReplacements& what);

}  // namespace ecmascript
}  // namespace internal
}  // namespace script
