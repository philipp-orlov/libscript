// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The syntax tree.
//
// One node type carries every construct. The alternative -- sixty small
// classes -- buys little here because the compiler visits nodes through a
// single switch anyway, and the flat layout keeps the parser and the compiler
// half their size. Each kind documents which of `a`..`d` and `list` it uses.
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "script/internal/common.hpp"
#include "script/internal/ecmascript/lexer.hpp"

namespace script {
namespace internal {
namespace ecmascript {

enum class NK : std::uint8_t
{
    // ---- expressions -------------------------------------- a b c d list --
    NumberLit,     //                                        text/number
    StringLit,     //                                        text
    BoolLit,       //                                        number != 0
    NullLit,       //
    Identifier,    //                                        text
    ThisExpr,      //
    SuperExpr,     //
    TemplateLit,   //                                        list = expressions, strs
    ArrayLit,      //                                        list = elements (may hold Spread/Hole)
    ObjectLit,     //                                        list = Property nodes
    Property,      // a=key  b=value                         text, computed, propKind
    FunctionExpr,  // d=body                                 list = params, text = name
    ArrowExpr,     // d=body                                 list = params
    ClassExpr,     // a=superclass                           list = MethodDef, text = name
    MethodDef,     // a=key  b=FunctionExpr                  isStatic, computed, propKind
    FieldDef,      // a=key  b=initialiser                   isStatic, computed
    Unary,         // a=operand                              op
    Update,        // a=operand                              op, prefix
    Binary,        // a=left b=right                         op
    Logical,       // a=left b=right                         op (&& || ??)
    Assign,        // a=target b=value                       op
    Conditional,   // a=test b=then c=else
    Call,          // a=callee                               list = args, optional
    NewExpr,       // a=callee                               list = args
    Member,        // a=object b=computed key                text, computed, optional
    Sequence,      //                                        list
    Spread,        // a=argument
    Yield,         // a=argument (may be null)               prefix = `yield*`
    Await,         // a=argument
    NewTarget,     //                                        `new.target`
    BigIntLit,     //                                        text = the digits, with any 0x, 0o or 0b
    RegExpLit,     //                                        text = pattern, strs[0] = flags
    TemplateObject,//                                        strs = cooked, raws: the first argument of a tagged template
    StaticBlock,   // d=block
    FieldInit,     // a=computed key or private name  b=value  text, computed, propKind: what a field or private method does to `this`
    Hole,          // elision in an array literal
    Decorators,    //                                        list = the expression after each `@`: the d of a ClassExpr, MethodDef or FieldDef;
                   // prefix = TypeScript's old decorators, which a parameter may have too: `erase` makes them calls

    // ---- patterns ----------------------------------------------------------
    ArrayPattern,   //                                        list
    ObjectPattern,  //                                        list = Property
    AssignPattern,  // a=target b=default
    RestElement,    // a=target

    // ---- statements --------------------------------------------------------
    Program,        //                                        list
    ExprStatement,  // a=expression
    VarDecl,        //                                        list = Declarator, varKind
    Declarator,     // a=target b=init
    Block,          //                                        list
    If,             // a=test b=then c=else
    For,            // a=init b=test c=update d=body
    ForIn,          // a=left b=right d=body                  varKind (Invalid = plain target)
    ForOf,          // a=left b=right d=body                  varKind
    While,          // a=test d=body
    DoWhile,        // a=test d=body
    ReturnStmt,     // a=argument
    BreakStmt,      //                                        text = label
    ContinueStmt,   //                                        text = label
    ThrowStmt,      // a=argument
    Try,            // a=block b=catchParam c=catchBody d=finally
    Switch,         // a=discriminant                         list = SwitchCase
    SwitchCase,     // a=test (null for default)              list = body
    Labeled,        // d=body                                 text
    FunctionDecl,   // a=FunctionExpr                         text
    ClassDecl,      // a=ClassExpr                            text
    Empty,
    With,           // a=object d=body                         sloppy code only

    // ---- TypeScript expressions and declarations ---------------------------
    AsExpr,          // a=expression  type=target              op = As|Satisfies
    NonNull,         // a=expression                           `e!`
    TypeAlias,       // type=aliased type                      text, typeParams
    InterfaceDecl,   // type=TypeLit  list=extends TypeRefs     text, typeParams
    EnumDecl,        //                                        list = EnumMember, text
    EnumMember,      // a=initialiser                          text
    ModuleDecl,      //                                        list = body, text
    TypeParam,       // a=constraint b=default                 text
    HeritageClause,  //                                        list = TypeRef

    // ---- type syntax -------------------------------------------------------
    // These never reach the compiler: `erase` removes them once the checker
    // has run. They hang off `Node::type`, never off `a`..`d`.
    TypeRef,           //                                        text, list = arguments
    TypeLit,           //                                        list = TypeMember
    TypeMember,        // a=key (computed index signature)        text, type, optional, readOnly
    ArrayType,         // type=element
    TupleType,         //                                        list = element types
    UnionType,         //                                        list
    IntersectionType,  //                                        list
    FunctionType,      // type=return                            list = params
    ConstructorType,   // type=return                            list = params
    LiteralType,       //                                        text/number, op = True|False|Null
    TypeQuery,         //                                        text = `typeof name`
    KeyOfType,         // type=operand
    IndexedAccess,     // type=object  b=index type
    TypePredicate,     // type=asserted type                     text = parameter name
};

enum class VarKind : std::uint8_t
{
    Var,
    Let,
    Const,
    None,  ///< `for (x of y)` without a declaration
    Using,       ///< `using x = value`: a constant whose value is disposed of when its block ends
    AwaitUsing,  ///< `await using x = value`
};

/// A `using` or an `await using` declaration.
constexpr bool isUsing(VarKind kind) noexcept { return kind == VarKind::Using || kind == VarKind::AwaitUsing; }

enum class PropKind : std::uint8_t
{
    Init,
    Getter,
    Setter,
    Method,
    Constructor,
    Spread,
};

/// `public`/`private`/`protected` on a class member. Only `Public` has runtime
/// meaning; the others are checked and then erased.
enum class Visibility : std::uint8_t
{
    Public,
    Protected,
    Private,
};

struct Node;
struct FunctionSummary;
using NodePtr = std::unique_ptr<Node>;

/// What few nodes have: the chunks of a template literal, and TypeScript's type parameters. Kept apart so that the many
/// nodes without them do not carry three empty vectors each.
struct NodeExtra
{
    std::vector<String> strs;  ///< cooked chunks of a template literal
    std::vector<String> raws;  ///< the same as written, for a tag
    std::vector<std::uint8_t> noCooked;  ///< 1 for a chunk of a tagged template that has no cooked form (`Token::badParts`)
    std::vector<NodePtr> typeParams;
    /// FunctionExpr, ArrowExpr: the parser stepped over it, for it is known: the node has no parameters and no body.
    const FunctionSummary* known = nullptr;
};

struct Node final
{
    NK kind = NK::Empty;
    Tok op = Tok::Eof;
    VarKind varKind = VarKind::Var;
    PropKind propKind = PropKind::Init;
    std::uint32_t line = 0;
    /// A function's or class's text in the source, in bytes, for `Function.prototype.toString`; both 0 when unknown.
    std::uint32_t srcStart = 0;
    std::uint32_t srcEnd = 0;
    /// The column (1-based, in bytes) of the token the parser was at when it made the node; a call's is where its
    /// callee is named (a method's name), as JavaScriptCore reports it. 0: not known.
    std::uint32_t col = 0;
    std::uint32_t nameCol = 0;  ///< a member read: the column of the property's name, for a call of it. A FunctionExpr, an ArrowExpr: the line breaks in it
    Visibility visibility = Visibility::Public;
    bool computed : 1;     ///< (StringLit: written with an escape or a line continuation, so it is no directive)
    /// `__proto__: value` in an object literal, which sets the prototype rather than making a property.
    bool setsProto : 1;
    bool isStatic : 1;
    bool prefix : 1;      ///< (FunctionDecl: a label was before it)
    bool bindMethod : 1;  ///< a Member: reading a method makes a bound method, as Python says
    bool optional : 1;  ///< `?.` member access or call, or `x?:` on a binding
    bool namedExpr : 1; ///< FunctionExpr written `function name() {}`: the name binds inside
    bool readOnly : 1;  ///< `readonly` property or `readonly T[]`
    bool declared : 1;  ///< ambient: `declare`, or a signature with no body
    bool exported : 1;  ///< `export`, which only means anything in a namespace
    bool isAbstract : 1;
    bool isParamProp : 1;  ///< a constructor parameter that declares a field
    bool allocatesThis : 1;  ///< ClassExpr: Python's way, where `self` exists before the base's `__init__` runs
    bool isMethod : 1;     ///< FunctionExpr: a method or accessor, or what runs a field: `super.x` means something
    bool legacyOctal : 1;  ///< NumberLit written as `017`: an error in strict code
    bool isPrivate : 1;    ///< a member named `#x`; an Identifier that is such a name
    bool isGenerator : 1;  ///< FunctionExpr: `function*`
    bool isAsync : 1;      ///< FunctionExpr, ArrowExpr: `async`; ForOf: `for await`
    /// FunctionExpr, ArrowExpr, ClassExpr: whether a call of `eval` is anywhere inside, 1 or 0 as the parser saw it;
    /// -1 for a node that did not come from the parser, which is answered by looking.
    std::int8_t evalInside = -1;
    bool arrowExprBody : 1;  ///< ArrowExpr: the body is an expression (the block holds its `return`)
    /// A parameter of a module's function that stands for an imported binding: a read is of the property
    /// `extra().strs[0]` of the namespace object it holds, and a write is an error.
    bool importBinding : 1;
    /// Call, NewExpr: written after `/* @__PURE__ */`: the call has no effect, and what nobody reads of it may go.
    bool pureCall : 1;
    /// Member, Call: written in parentheses, `(a?.b).c`: a `?.` inside short-circuits no further than the parentheses.
    bool parenthesized : 1;
    /// FunctionExpr, as the parser of a script in JavaScript saw it: nothing inside it names `arguments`; it has no
    /// function, class or `eval` inside; no `+=` and no `x = a + b`. False: not known.
    bool noArguments : 1;
    bool noFunctions : 1;
    bool noAppends : 1;
    bool isAccessor : 1;  ///< FieldDef written with `accessor`: a private slot, and a getter and a setter of it

    String text;
    double number = 0;

    NodePtr a, b, c, d;
    std::vector<NodePtr> list;

    /// The type annotation written on this node, if any: the declared type of a
    /// binding, the return type of a function, the operand of a type operator.
    NodePtr type;

    /// The node's extra parts: read from a node without them, empty; written, made then.
    const NodeExtra& extra() const { return extra_ ? *extra_ : noExtra(); }
    NodeExtra& writeExtra()
    {
        if (!extra_)
            extra_ = std::make_unique<NodeExtra>();
        return *extra_;
    }
    bool hasExtra() const noexcept { return extra_ != nullptr; }
    /// Type parameters or arguments, when there are some.
    void setTypeParams(std::vector<NodePtr> params)
    {
        if (!params.empty())
            writeExtra().typeParams = std::move(params);
    }

    /// A run `a + b + c + ...` is as deep in `a` as it is long: taken apart in a loop, which needs no stack. (A refused
    /// program's tree is destroyed on the way out, where Microsoft's exception handling has not popped the stack yet.)
    ~Node()
    {
        for (NodePtr next = std::move(a); next;)
            next = std::move(next->a);
    }
    Node(const Node&) = delete;
    Node& operator=(const Node&) = delete;

    /// (The flags are bit-fields, so that a node is 24 bytes smaller: a tree has a million. They get their values here.)
    explicit Node(NK k, std::uint32_t ln = 0)
        : kind(k), line(ln), computed(false), setsProto(false), isStatic(false), prefix(false), bindMethod(false),
          optional(false), namedExpr(false), readOnly(false), declared(false), exported(false),
          isAbstract(false), isParamProp(false), allocatesThis(false), isMethod(false), legacyOctal(false),
          isPrivate(false), isGenerator(false), isAsync(false), arrowExprBody(false), importBinding(false),
          pureCall(false), parenthesized(false), noArguments(false), noFunctions(false), noAppends(false), isAccessor(false)
    {}

private:
    std::unique_ptr<NodeExtra> extra_;
    static const NodeExtra& noExtra() noexcept;

public:

    /// Nodes come by the hundred thousand and go together, so they are carved from blocks of their own instead of each
    /// being a `malloc`; a block goes back when the last node in it does.
    static void* operator new(std::size_t size);
    static void operator delete(void* p) noexcept;
    /// While on, this thread's nodes come from blocks of megabytes, which the system backs with huge pages: for the
    /// tree of a large source. Turn it off when the tree is made.
    static void largeTree(bool on) noexcept;

    /// Where this thread makes its next node, and how many it has. When all nodes made since are gone, `rewind` makes the
    /// next ones in their place: the parser drops the tree of one function after another, in memory that stays in the cache.
    struct Mark
    {
        const void* block;
        std::size_t used, alive;
    };
    static Mark mark() noexcept;
    static void rewind(const Mark& mark) noexcept;
};

/// The column the parser is at, which each node it makes takes (0 outside parsing).
inline thread_local std::uint32_t t_nodeColumn = 0;

inline NodePtr makeNode(NK k, std::uint32_t line = 0)
{
    auto n = std::make_unique<Node>(k, line);
    n->col = t_nodeColumn;
    return n;
}

}  // namespace ecmascript
}  // namespace internal
}  // namespace script
