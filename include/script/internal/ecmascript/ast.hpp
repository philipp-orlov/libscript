// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The syntax tree.
//
// One node type carries every construct. The alternative -- sixty small
// classes -- buys little here because the compiler visits nodes through a
// single switch anyway, and the flat layout keeps the parser and the compiler
// half their size. Each kind documents which of `a`..`d` and `list` it uses.
#pragma once

#include <algorithm>
#include <cstdint>
#include <iterator>
#include <memory>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include "script/internal/common.hpp"
#include "script/internal/ecmascript/lexer.hpp"
#include "script/internal/ecmascript/tree_memory.hpp"

namespace script {
namespace internal {
namespace ecmascript {

enum class NK : std::uint8_t
{
    // ---- expressions -------------------------------------- a b c d list --
    NumberLit,     //                                        text/number
    NumberRun,     // of an ArrayLit: many numbers one after another       numbers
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

/// The one place that names a node. A node goes with the memory its tree is in (`TreeMemory`), not with this.
class NodePtr
{
public:
    NodePtr() = default;
    NodePtr(std::nullptr_t) noexcept {}
    explicit NodePtr(Node* node) noexcept : node_(node) {}
    NodePtr(NodePtr&& other) noexcept : node_(std::exchange(other.node_, nullptr)) {}
    NodePtr& operator=(NodePtr&& other) noexcept
    {
        node_ = std::exchange(other.node_, nullptr);
        return *this;
    }
    Node* get() const noexcept { return node_; }
    Node* release() noexcept { return std::exchange(node_, nullptr); }
    void reset() noexcept { node_ = nullptr; }
    Node& operator*() const noexcept { return *node_; }
    Node* operator->() const noexcept { return node_; }
    explicit operator bool() const noexcept { return node_ != nullptr; }
    friend bool operator==(const NodePtr& p, std::nullptr_t) noexcept { return !p.node_; }
    friend bool operator!=(const NodePtr& p, std::nullptr_t) noexcept { return p.node_; }

private:
    Node* node_ = nullptr;
};

/// The nodes of a list, in the memory of the tree.
class NodeList
{
public:
    using value_type = NodePtr;
    NodeList() = default;
    NodeList(NodeList&& other) noexcept
        : data_(std::exchange(other.data_, nullptr)), size_(std::exchange(other.size_, 0)), room_(std::exchange(other.room_, 0))
    {}
    NodeList& operator=(NodeList&& other) noexcept
    {
        data_ = std::exchange(other.data_, nullptr);
        size_ = std::exchange(other.size_, 0);
        room_ = std::exchange(other.room_, 0);
        return *this;
    }

    std::size_t size() const noexcept { return size_; }
    bool empty() const noexcept { return size_ == 0; }
    NodePtr* begin() noexcept { return data_; }
    NodePtr* end() noexcept { return data_ + size_; }
    const NodePtr* begin() const noexcept { return data_; }
    const NodePtr* end() const noexcept { return data_ + size_; }
    std::reverse_iterator<NodePtr*> rbegin() noexcept { return std::reverse_iterator<NodePtr*>(end()); }
    std::reverse_iterator<NodePtr*> rend() noexcept { return std::reverse_iterator<NodePtr*>(begin()); }
    NodePtr& operator[](std::size_t i) noexcept { return data_[i]; }
    const NodePtr& operator[](std::size_t i) const noexcept { return data_[i]; }
    NodePtr& front() noexcept { return data_[0]; }
    const NodePtr& front() const noexcept { return data_[0]; }
    NodePtr& back() noexcept { return data_[size_ - 1]; }
    const NodePtr& back() const noexcept { return data_[size_ - 1]; }

    void push_back(NodePtr node)
    {
        if (size_ == room_)
            grow();
        ::new (data_ + size_) NodePtr(std::move(node));
        ++size_;
    }
    void insert(NodePtr* at, NodePtr node)
    {
        const std::size_t i = std::size_t(at - data_);
        push_back(std::move(node));
        std::rotate(data_ + i, data_ + size_ - 1, data_ + size_);
    }
    /// The nodes of `from` before `at`; `from` is then empty.
    void insert(NodePtr* at, NodeList from)
    {
        const std::size_t i = std::size_t(at - data_), n = from.size();
        for (NodePtr& node : from)
            push_back(std::move(node));
        std::rotate(data_ + i, data_ + size_ - n, data_ + size_);
    }
    void erase(NodePtr* at)
    {
        std::move(at + 1, end(), at);
        --size_;
    }
    void pop_back() noexcept { --size_; }
    /// Only the first `size` of them.
    void cut(std::size_t size) noexcept { size_ = std::uint32_t(size); }
    void clear() noexcept { size_ = 0; }

private:
    void grow();
    NodePtr* data_ = nullptr;
    std::uint32_t size_ = 0, room_ = 0;
};

/// What few nodes have: the chunks of a template literal, and TypeScript's type parameters. Kept apart so that the many
/// nodes without them do not carry three empty vectors each.
struct NodeExtra
{
    TreeSpan<StringView> strs;  ///< cooked chunks of a template literal
    TreeSpan<StringView> raws;  ///< the same as written, for a tag
    TreeSpan<std::uint8_t> noCooked;  ///< 1 for a chunk of a tagged template that has no cooked form (`TemplateText::badParts`)
    NodeList typeParams;
    /// FunctionExpr, ArrowExpr: the parser stepped over it, for it is known: the node has no parameters and no body.
    const FunctionSummary* known = nullptr;
};
static_assert(std::is_trivially_destructible_v<NodeExtra>, "nobody destroys the nodes of a tree");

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

    NameRef text;
    union
    {
        double number = 0;
        const Vec<double>* numbers;  ///< of a NumberRun
    };

    NodePtr a, b, c, d;
    NodeList list;

    /// The type annotation written on this node, if any: the declared type of a
    /// binding, the return type of a function, the operand of a type operator.
    NodePtr type;

    /// The node's extra parts: read from a node without them, empty; written, made then.
    const NodeExtra& extra() const { return extra_ ? *extra_ : noExtra(); }
    NodeExtra& writeExtra()
    {
        if (!extra_)
            extra_ = ::new (TreeMemory::current().take(sizeof(NodeExtra))) NodeExtra();
        return *extra_;
    }
    bool hasExtra() const noexcept { return extra_ != nullptr; }
    /// Type parameters or arguments, when there are some.
    void setTypeParams(NodeList params)
    {
        if (!params.empty())
            writeExtra().typeParams = std::move(params);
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
    NodeExtra* extra_ = nullptr;
    static const NodeExtra& noExtra() noexcept;
};
static_assert(std::is_trivially_destructible_v<Node>, "nobody destroys the nodes of a tree");

/// A node in the thread's newest `TreeMemory`.
inline NodePtr makeNode(NK k, std::uint32_t line = 0)
{
    TreeMemory& tree = TreeMemory::current();
    NodePtr n(::new (tree.take(sizeof(Node))) Node(k, line));
    n->col = tree.column;
    return n;
}

inline void NodeList::grow()
{
    TreeMemory& tree = TreeMemory::current();
    const std::uint32_t room = room_ ? room_ * 2 : 4;
    if (!room_ || !tree.extend(data_, room_ * sizeof(NodePtr), room * sizeof(NodePtr))) {
        auto* data = static_cast<NodePtr*>(tree.take(room * sizeof(NodePtr)));
        std::uninitialized_move(begin(), end(), data);
        data_ = data;
    }
    room_ = room;
}

}  // namespace ecmascript
}  // namespace internal
}  // namespace script
