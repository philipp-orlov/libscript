// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The syntax tree of the whole-program type checker ("libscript --check", "pechka check").
//
// The checker is built as TypeScript's own is: scanner, parser, binder, checker, each function under the name it has
// there, so that a rule can be compared with the original. The tree that runs (ecmascript/ast.hpp) is a different one: it
// is lowered while it is parsed, and it stops at the first error.
//
// Trees, symbols and flow nodes are made once per file and are read-only afterwards: several checkers on several threads
// read them. What a checker finds out about a node or a symbol goes into its own links (checker.hpp), never into these.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

#include "base/hash.hpp"
#include "script/internal/tsc/pool.hpp"

namespace script {
namespace internal {
namespace tsc {

// ------------------------------------------------------------------ names ---

/// A name, once in the process: two names are equal when their pointers are. The text is UTF-8 (a lone surrogate as WTF-8).
struct AtomText
{
    std::string_view text;  ///< its bytes are behind this, and a zero after them
    std::size_t hash;
    const AtomText* next;  ///< in the table of names
};
using Atom = const AtomText*;
/// Thread safe, without a lock. The name lives as long as the outermost `PoolMemory` of the thread. So a variable that lives
/// longer holds only a name made before `main`, which stays: one of `InternalSymbolName` or `KnownName`.
Atom intern(std::string_view text);
/// The empty string for null.
inline std::string_view str(Atom a) noexcept { return a ? a->text : std::string_view(); }

/// Names no program can write, for the symbols of what has no name of its own ("__call" in TypeScript).
namespace InternalSymbolName {
extern const Atom Call, Constructor, New, Index, ExportStar, Global, Missing, Type, Object, JSXAttributes, Class, Function,
    Computed, Assignment, InstantiationExpression, ImportAttributes, ExportEquals, Default, This, ModuleExports;
}

/// Names of programs that the checker asks for.
namespace KnownName {
extern const Atom Module, Exports, Prototype, EsModule, Bind, Zero, Length, HasInstance, HasInstanceFallback, Done, Value, Then,
    Const, Arguments;
}  // namespace KnownName
/// True for one of these, and for a name made by "getPropertyNameForUniqueESSymbol" or for a private name.
bool isReservedMemberName(Atom name);

// ------------------------------------------------------------------ memory ---

/// Memory that goes all at once. What is made in it is never destroyed, so it must need no destructor or be registered.
class Arena
{
public:
    Arena() = default;
    ~Arena();
    Arena(const Arena&) = delete;
    Arena& operator=(const Arena&) = delete;
    void* take(std::size_t size, std::size_t align = alignof(std::max_align_t))
    {
        std::uintptr_t p = (at_ + align - 1) & ~std::uintptr_t(align - 1);
        if (p + size > end_)
            return more(size, align);
        at_ = p + size;
        return reinterpret_cast<void*>(p);
    }
    /// A destructor that does something runs when the arena goes.
    template <class T, class... Args>
    T* make(Args&&... args)
    {
        T* p = ::new (take(sizeof(T), alignof(T))) T(std::forward<Args>(args)...);
        if constexpr (!std::is_trivially_destructible_v<T>)
            if constexpr (!needsNoDestructor<T>(0))
                onEnd(p, [](void* q) { static_cast<T*>(q)->~T(); });
        return p;
    }
    /// A pool vector or map, and a struct that says so with "PoolOnly": all it holds is in the memory of the check.
    template <class T>
    static constexpr auto needsNoDestructor(int) -> decltype(typename T::PoolOnly(), true) { return true; }
    template <class T>
    static constexpr auto needsNoDestructor(int) -> std::enable_if_t<std::is_same_v<typename T::allocator_type, PoolAllocator<typename T::value_type>>, bool> { return true; }
    template <class T>
    static constexpr bool needsNoDestructor(long) { return false; }
    void onEnd(void* p, void (*destroy)(void*));
    void setFirstBlock(std::size_t bytes) noexcept { firstBlock_ = bytes; }
    std::size_t used() const noexcept { return total_; }

private:
    void* more(std::size_t size, std::size_t align);
    std::uintptr_t at_ = 0, end_ = 0;
    std::size_t total_ = 0;
    std::size_t firstBlock_ = 64 * 1024;
    /// At the start of each block, of which the pool gave `capacity` bytes. `pooled`: one of `PoolMemory::takeBlock`.
    struct Block
    {
        Block* before;
        std::size_t capacity;
        bool pooled;
    };
    struct End
    {
        End* before;
        void* object;
        void (*destroy)(void*);
    };
    Block* block_ = nullptr;
    End* ends_ = nullptr;
};

// ------------------------------------------------------------------ kinds ---

/// TypeScript's SyntaxKind.
enum class Kind : std::uint16_t
{
    Unknown, EndOfFileToken,
    // literals
    NumericLiteral, BigIntLiteral, StringLiteral, JsxText, JsxTextAllWhiteSpaces, RegularExpressionLiteral,
    NoSubstitutionTemplateLiteral, TemplateHead, TemplateMiddle, TemplateTail,
    // punctuation
    OpenBraceToken, CloseBraceToken, OpenParenToken, CloseParenToken, OpenBracketToken, CloseBracketToken, DotToken,
    DotDotDotToken, SemicolonToken, CommaToken, QuestionDotToken, LessThanToken, LessThanSlashToken, GreaterThanToken,
    LessThanEqualsToken, GreaterThanEqualsToken, EqualsEqualsToken, ExclamationEqualsToken, EqualsEqualsEqualsToken,
    ExclamationEqualsEqualsToken, EqualsGreaterThanToken, PlusToken, MinusToken, AsteriskToken, AsteriskAsteriskToken,
    SlashToken, PercentToken, PlusPlusToken, MinusMinusToken, LessThanLessThanToken, GreaterThanGreaterThanToken,
    GreaterThanGreaterThanGreaterThanToken, AmpersandToken, BarToken, CaretToken, ExclamationToken, TildeToken,
    AmpersandAmpersandToken, BarBarToken, QuestionToken, ColonToken, AtToken, QuestionQuestionToken, BacktickToken, HashToken,
    EqualsToken, PlusEqualsToken, MinusEqualsToken, AsteriskEqualsToken, AsteriskAsteriskEqualsToken, SlashEqualsToken,
    PercentEqualsToken, LessThanLessThanEqualsToken, GreaterThanGreaterThanEqualsToken,
    GreaterThanGreaterThanGreaterThanEqualsToken, AmpersandEqualsToken, BarEqualsToken, BarBarEqualsToken,
    AmpersandAmpersandEqualsToken, QuestionQuestionEqualsToken, CaretEqualsToken,
    Identifier, PrivateIdentifier,
    // reserved words
    BreakKeyword, CaseKeyword, CatchKeyword, ClassKeyword, ConstKeyword, ContinueKeyword, DebuggerKeyword, DefaultKeyword,
    DeleteKeyword, DoKeyword, ElseKeyword, EnumKeyword, ExportKeyword, ExtendsKeyword, FalseKeyword, FinallyKeyword, ForKeyword,
    FunctionKeyword, IfKeyword, ImportKeyword, InKeyword, InstanceOfKeyword, NewKeyword, NullKeyword, ReturnKeyword,
    SuperKeyword, SwitchKeyword, ThisKeyword, ThrowKeyword, TrueKeyword, TryKeyword, TypeOfKeyword, VarKeyword, VoidKeyword,
    WhileKeyword, WithKeyword,
    // strict mode reserved words
    ImplementsKeyword, InterfaceKeyword, LetKeyword, PackageKeyword, PrivateKeyword, ProtectedKeyword, PublicKeyword,
    StaticKeyword, YieldKeyword,
    // contextual keywords
    AbstractKeyword, AccessorKeyword, AsKeyword, AssertsKeyword, AssertKeyword, AnyKeyword, AsyncKeyword, AwaitKeyword,
    BooleanKeyword, ConstructorKeyword, DeclareKeyword, GetKeyword, InferKeyword, IntrinsicKeyword, IsKeyword, KeyOfKeyword,
    ModuleKeyword, NamespaceKeyword, NeverKeyword, OutKeyword, ReadonlyKeyword, RequireKeyword, NumberKeyword, ObjectKeyword,
    SatisfiesKeyword, SetKeyword, StringKeyword, SymbolKeyword, TypeKeyword, UndefinedKeyword, UniqueKeyword, UnknownKeyword,
    UsingKeyword, FromKeyword, GlobalKeyword, BigIntKeyword, OverrideKeyword, DeferKeyword, OfKeyword,
    // names
    QualifiedName, ComputedPropertyName,
    // signature elements
    TypeParameter, Parameter, Decorator,
    // type members
    PropertySignature, PropertyDeclaration, MethodSignature, MethodDeclaration, ClassStaticBlockDeclaration, Constructor,
    GetAccessor, SetAccessor, CallSignature, ConstructSignature, IndexSignature,
    // types
    TypePredicate, TypeReference, FunctionType, ConstructorType, TypeQuery, TypeLiteral, ArrayType, TupleType, OptionalType,
    RestType, UnionType, IntersectionType, ConditionalType, InferType, ParenthesizedType, ThisType, TypeOperator,
    IndexedAccessType, MappedType, LiteralType, NamedTupleMember, TemplateLiteralType, TemplateLiteralTypeSpan, ImportType,
    // binding patterns
    ObjectBindingPattern, ArrayBindingPattern, BindingElement,
    // expressions
    ArrayLiteralExpression, ObjectLiteralExpression, PropertyAccessExpression, ElementAccessExpression, CallExpression,
    NewExpression, TaggedTemplateExpression, TypeAssertionExpression, ParenthesizedExpression, FunctionExpression, ArrowFunction,
    DeleteExpression, TypeOfExpression, VoidExpression, AwaitExpression, PrefixUnaryExpression, PostfixUnaryExpression,
    BinaryExpression, ConditionalExpression, TemplateExpression, YieldExpression, SpreadElement, ClassExpression,
    OmittedExpression, ExpressionWithTypeArguments, AsExpression, NonNullExpression, MetaProperty, SyntheticExpression,
    SatisfiesExpression,
    TemplateSpan, SemicolonClassElement,
    // statements
    Block, EmptyStatement, VariableStatement, ExpressionStatement, IfStatement, DoStatement, WhileStatement, ForStatement,
    ForInStatement, ForOfStatement, ContinueStatement, BreakStatement, ReturnStatement, WithStatement, SwitchStatement,
    LabeledStatement, ThrowStatement, TryStatement, DebuggerStatement, VariableDeclaration, VariableDeclarationList,
    FunctionDeclaration, ClassDeclaration, InterfaceDeclaration, TypeAliasDeclaration, EnumDeclaration, ModuleDeclaration,
    ModuleBlock, CaseBlock, NamespaceExportDeclaration, ImportEqualsDeclaration, ImportDeclaration, ImportClause,
    NamespaceImport, NamedImports, ImportSpecifier, ExportAssignment, ExportDeclaration, NamedExports, NamespaceExport,
    ExportSpecifier, MissingDeclaration, ExternalModuleReference,
    // JSX
    JsxElement, JsxSelfClosingElement, JsxOpeningElement, JsxClosingElement, JsxFragment, JsxOpeningFragment,
    JsxClosingFragment, JsxAttribute, JsxAttributes, JsxSpreadAttribute, JsxExpression, JsxNamespacedName,
    // clauses
    CaseClause, DefaultClause, HeritageClause, CatchClause, ImportAttributes, ImportAttribute,
    PropertyAssignment, ShorthandPropertyAssignment, SpreadAssignment, EnumMember, SourceFile,
    // JSDoc, in JavaScript files only: what the checker reads of a comment is turned into ordinary type nodes
    JSDoc, JSDocTypeExpression, JSDocNullableType, JSDocNonNullableType, JSDocOptionalType, JSDocVariadicType, JSDocAllType,
    JSDocTypeTag, JSDocParameterTag, JSDocReturnTag, JSDocSatisfiesTag, JSDocThisTag, JSDocTemplateTag, JSDocTypedefTag,
    JSDocCallbackTag, JSDocOverloadTag, JSDocAugmentsTag, JSDocImplementsTag, JSDocImportTag, JSDocModifierTag, JSDocTag,
    Count,

    FirstAssignment = EqualsToken, LastAssignment = CaretEqualsToken,
    FirstCompoundAssignment = PlusEqualsToken, LastCompoundAssignment = CaretEqualsToken,
    FirstReservedWord = BreakKeyword, LastReservedWord = WithKeyword,
    FirstKeyword = BreakKeyword, LastKeyword = OfKeyword,
    FirstFutureReservedWord = ImplementsKeyword, LastFutureReservedWord = YieldKeyword,
    FirstTypeNode = TypePredicate, LastTypeNode = ImportType,
    FirstStatement = VariableStatement, LastStatement = DebuggerStatement,
    FirstBinaryOperator = LessThanToken, LastBinaryOperator = CaretEqualsToken,
};

namespace NodeFlags {
enum : std::uint32_t
{
    None = 0,
    Let = 1u << 0, Const = 1u << 1, Using = 1u << 2, AwaitUsing = Const | Using, BlockScoped = Let | Const | Using,
    Constant = Const | Using,
    NestedNamespace = 1u << 3,      ///< the inner declaration of "namespace a.b {}"
    Synthesized = 1u << 4,
    Namespace = 1u << 5,            ///< written "namespace", not "module"
    OptionalChain = 1u << 6,        ///< a link of a chain with "?." in it
    ExportContext = 1u << 7,        ///< an ambient body where everything is exported (setExportContextFlag)
    HasImplicitReturn = 1u << 8, HasExplicitReturn = 1u << 9,  ///< of a function-like node, set by the binder
    GlobalAugmentation = 1u << 10,  ///< "declare global"
    HasAsyncFunctions = 1u << 11,
    DisallowInContext = 1u << 12, YieldContext = 1u << 13, DecoratorContext = 1u << 14, AwaitContext = 1u << 15,
    DisallowConditionalTypesContext = 1u << 16,
    ThisNodeHasError = 1u << 17,
    JavaScriptFile = 1u << 18,
    ThisNodeOrAnySubNodesHasError = 1u << 19,
    HasJSDoc = 1u << 20,
    Reparsed = 1u << 21,            ///< a type node that came from a JSDoc comment
    Ambient = 1u << 22,             ///< inside "declare" or a .d.ts file
    InWithStatement = 1u << 23,
    TypeExcludesFlags = YieldContext | AwaitContext,
    Unreachable = 1u << 24,         ///< a statement the binder found unreachable
    SingleQuote = 1u << 25,         ///< a string literal written with single quotes
    Deprecated = 1u << 26,          ///< has a "@deprecated" JSDoc tag
    MultiLine = 1u << 27,
    HasExtendedUnicodeEscape = 1u << 28,
    IdentifierIsInParameterInitializer = 1u << 29,
    ContextFlags = DisallowInContext | DisallowConditionalTypesContext | YieldContext | DecoratorContext | AwaitContext |
                   JavaScriptFile | InWithStatement | Ambient,
};
}

/// "Kind"s of modifiers as bits, as TypeScript has them.
namespace ModifierFlags {
enum : std::uint32_t
{
    None = 0, Public = 1u << 0, Private = 1u << 1, Protected = 1u << 2, Readonly = 1u << 3, Override = 1u << 4,
    Export = 1u << 5, Abstract = 1u << 6, Ambient = 1u << 7, Static = 1u << 8, Accessor = 1u << 9, Async = 1u << 10,
    Default = 1u << 11, Const = 1u << 12, In = 1u << 13, Out = 1u << 14, Decorator = 1u << 15,
    AccessibilityModifier = Public | Private | Protected,
    ParameterPropertyModifier = AccessibilityModifier | Readonly | Override,
    NonPublicAccessibilityModifier = Private | Protected,
    TypeScriptModifier = Ambient | Public | Private | Protected | Readonly | Abstract | Const | Override | In | Out,
    ExportDefault = Export | Default,
};
}

struct Node;
struct Symbol;
struct SourceFile;
struct FlowNode;
class SymbolTable;

struct NodeArray
{
    Node** data = nullptr;
    std::uint32_t count = 0;
    std::uint32_t pos = 0, endPos = 0;  ///< without the brackets
    bool hasTrailingComma = false;
    bool isMissingList = false;
};

/// A list of nodes, or none: a list that is not there is as an empty one, and "present()" tells them apart.
struct NodeList
{
    NodeArray* p = nullptr;
    Node* const* begin() const noexcept { return p ? p->data : nullptr; }
    Node* const* end() const noexcept { return p ? p->data + p->count : nullptr; }
    std::size_t size() const noexcept { return p ? p->count : 0; }
    bool empty() const noexcept { return size() == 0; }
    bool present() const noexcept { return p != nullptr; }
    Node* operator[](std::size_t i) const noexcept { return p->data[i]; }
    Node* back() const noexcept { return p->data[p->count - 1]; }
    std::uint32_t pos() const noexcept { return p ? p->pos : 0; }
    std::uint32_t endPos() const noexcept { return p ? p->endPos : 0; }
    bool hasTrailingComma() const noexcept { return p && p->hasTrailingComma; }
};

/// What few nodes have.
struct NodeExt
{
    Symbol* localSymbol = nullptr;       ///< of an exported declaration: the symbol inside the module
    Node* nextContainer = nullptr;       ///< the next container that has locals, in the order of the source
    FlowNode* endFlowNode = nullptr;     ///< of a function-like node or a source file: the flow at the end of the body
    FlowNode* returnFlowNode = nullptr;  ///< of a constructor, a static block or a function in a JavaScript file
    FlowNode* fallthroughFlowNode = nullptr;  ///< of a case clause
    std::string_view rawText;            ///< of a template chunk: as written
    NodeList jsDoc;                      ///< JavaScript files: the JSDoc nodes before this node
    Node* fullSignature = nullptr;       ///< of a function declaration or a method there: the type of "@type"
    std::uint32_t tokenFlags = 0;        ///< of a literal: TokenFlags of the scanner
};

/// The fields that not every node has, each of one pointer.
enum class NodeField : std::uint8_t
{
    Text, Name, Expression, Type, Initializer, Body, Token, List, TypeParameters, Modifiers, Symbol, Locals, FlowNode, Ext, Count
};

/// Reads and writes as a member of the node it is in: "n->name". A node has only the fields its kind uses (nodeShape), the
/// others are null: most nodes are identifiers and tokens.
template <class T, NodeField F>
class NodePart
{
public:
    NodePart() = default;
    NodePart(const NodePart&) = delete;
    operator T() const noexcept;
    T operator->() const noexcept { return *this; }
    T operator=(T value);
    T operator=(const NodePart& other) { return *this = T(other); }
};
template <NodeField F>
class NodePart<NodeList, F>
{
public:
    NodePart() = default;
    NodePart(const NodePart&) = delete;
    operator NodeList() const noexcept;
    NodeList operator=(NodeList value);
    NodeList operator=(const NodePart& other) { return *this = NodeList(other); }
    Node* const* begin() const noexcept { return NodeList(*this).begin(); }
    Node* const* end() const noexcept { return NodeList(*this).end(); }
    std::size_t size() const noexcept { return NodeList(*this).size(); }
    bool empty() const noexcept { return NodeList(*this).empty(); }
    bool present() const noexcept { return NodeList(*this).present(); }
    Node* operator[](std::size_t i) const noexcept { return NodeList(*this)[i]; }
    Node* back() const noexcept { return NodeList(*this).back(); }
    std::uint32_t pos() const noexcept { return NodeList(*this).pos(); }
    std::uint32_t endPos() const noexcept { return NodeList(*this).endPos(); }
    bool hasTrailingComma() const noexcept { return NodeList(*this).hasTrailingComma(); }
};

/// One node. Which field holds what is the same for every kind as far as it can be; see the table below.
struct Node
{
    union
    {
        Kind kind = Kind::Unknown;
        // (These have no memory of their own: at the address of the node, they find it by theirs.)
        NodePart<Atom, NodeField::Text> text;
        NodePart<Node*, NodeField::Name> name;
        NodePart<Node*, NodeField::Expression> expression;
        NodePart<Node*, NodeField::Type> type;
        NodePart<Node*, NodeField::Initializer> initializer;
        NodePart<Node*, NodeField::Body> body;
        NodePart<Node*, NodeField::Token> token;
        NodePart<NodeList, NodeField::List> list;
        NodePart<NodeList, NodeField::TypeParameters> typeParameters;
        NodePart<NodeList, NodeField::Modifiers> modifiers;
        NodePart<Symbol*, NodeField::Symbol> symbol;       ///< of a declaration, set by the binder
        NodePart<SymbolTable*, NodeField::Locals> locals;  ///< of a container, set by the binder; null when it has none
        NodePart<FlowNode*, NodeField::FlowNode> flowNode; ///< set by the binder where TypeScript sets it
        NodePart<NodeExt*, NodeField::Ext> ext;
    };
    /// The operator of a PrefixUnaryExpression or PostfixUnaryExpression; of a TypeOperator (keyof, unique, readonly); of a
    /// HeritageClause (extends, implements); of a MetaProperty (new, import); the phase of an ImportClause (TypeKeyword,
    /// DeferKeyword) or Unknown; TypeKeyword for a type-only ExportDeclaration, ImportSpecifier, ExportSpecifier or
    /// ImportEqualsDeclaration; of ImportAttributes "with" or "assert".
    Kind op : 9;
    std::uint16_t shape : 7;          ///< which fields it has (kNodeShapes)
    std::uint32_t flags = 0;          ///< NodeFlags
    std::uint32_t pos = 0;            ///< the start of the first token: WITHOUT the blanks and comments before it
    std::uint32_t end = 0;
    std::uint32_t id = 0;             ///< unique in the program. 0: made by a checker
    std::uint32_t modifierFlags = 0;  ///< of "modifiers", made by the parser (JSDoc modifiers of a JavaScript file too)
    Node* parent = nullptr;
    /// The fields of its shape, as many as there are behind the node. Shape 0: a pointer to all fields, null while none is set.
    void* fields[1] = {nullptr};

    Node() noexcept : op(Kind::Unknown), shape(0) {}
    Node(const Node&) = delete;
    Node& operator=(const Node&) = delete;
    /// A node with the fields that its kind uses. Another field can be set all the same: it moves them out.
    static Node* make(Arena& arena, Kind kind);

    void* get(NodeField f) const noexcept;
    void set(NodeField f, void* value);
    NodeList typeArguments() const noexcept { return typeParameters; }
    bool is(Kind k) const noexcept { return kind == k; }

private:
    void setMoved(NodeField f, void* value);
};
static_assert(sizeof(Node) == 40 && std::size_t(Kind::Count) <= 512);

constexpr std::size_t kNodeFields = std::size_t(NodeField::Count);
/// For each shape the place of each field in Node::fields plus one; 0: it has none.
struct NodeShapes
{
    std::uint8_t place[128][16];
    std::uint8_t size[128];
    std::uint8_t ofKind[std::size_t(Kind::Count)];
};
extern const NodeShapes kNodeShapes;

inline void* Node::get(NodeField f) const noexcept
{
    if (shape == 0) {
        void* const* const all = static_cast<void* const*>(fields[0]);
        return all ? all[std::size_t(f)] : nullptr;
    }
    const std::uint8_t at = kNodeShapes.place[shape][std::size_t(f)];
    return at ? static_cast<void* const*>(fields)[at - 1] : nullptr;
}
inline void Node::set(NodeField f, void* value)
{
    const std::uint8_t at = kNodeShapes.place[shape][std::size_t(f)];
    if (at)
        static_cast<void**>(fields)[at - 1] = value;
    else if (value || shape == 0)
        setMoved(f, value);
}
template <class T, NodeField F>
inline NodePart<T, F>::operator T() const noexcept
{
    return static_cast<T>(reinterpret_cast<const Node*>(this)->get(F));
}
template <class T, NodeField F>
inline T NodePart<T, F>::operator=(T value)
{
    reinterpret_cast<Node*>(this)->set(F, const_cast<void*>(static_cast<const void*>(value)));
    return value;
}
template <NodeField F>
inline NodePart<NodeList, F>::operator NodeList() const noexcept
{
    return NodeList{static_cast<NodeArray*>(reinterpret_cast<const Node*>(this)->get(F))};
}
template <NodeField F>
inline NodeList NodePart<NodeList, F>::operator=(NodeList value)
{
    reinterpret_cast<Node*>(this)->set(F, value.p);
    return value;
}
/* The fields of each kind. "?" is what may be null. A Kind not listed is a token: it has no fields.

   Identifier, PrivateIdentifier ("#x" with the "#")   text
   NumericLiteral   text = the value printed as JavaScript prints a number      BigIntLiteral  text = "123n", in decimal
   StringLiteral, NoSubstitutionTemplateLiteral, TemplateHead/Middle/Tail   text = the cooked value; ext->rawText for templates
   RegularExpressionLiteral   text = "/x/g"              JsxText  text (kind JsxText also when all is white space:
                                                          op = JsxTextAllWhiteSpaces then)
   QualifiedName              expression = left, name = right
   ComputedPropertyName       expression
   TypeParameter              name, type? = constraint, initializer? = default, modifiers; expression? only for error recovery
   Parameter                  name (a name or a pattern), token? = "...", body? = "?" token, type?, initializer?, modifiers
   Decorator                  expression
   PropertySignature, PropertyDeclaration   name, token? = "?" or "!", type?, initializer?, modifiers
   MethodSignature, MethodDeclaration, Constructor, GetAccessor, SetAccessor, CallSignature, ConstructSignature,
   FunctionType, ConstructorType, FunctionDeclaration, FunctionExpression, ArrowFunction
                              name?, typeParameters?, list = parameters, type? = return type, body?, modifiers,
                              expression? = the "*" token, token? = "?" or "!" token (methods) or "=>" (ArrowFunction)
   IndexSignature             list = parameters, type, modifiers
   ClassStaticBlockDeclaration  body, modifiers
   TypePredicate              name = parameter name (Identifier or ThisType), type?, token? = "asserts"
   TypeReference              name (Identifier or QualifiedName), typeParameters? = type arguments
   TypeQuery                  name = exprName (Identifier, QualifiedName or ImportType), typeParameters? = type arguments
   TypeLiteral                list = members
   ArrayType, OptionalType, RestType, ParenthesizedType, TypeOperator (op)   type
   TupleType                  list = elements             NamedTupleMember  name, type, token? = "...", body? = "?"
   UnionType, IntersectionType  list = types
   ConditionalType            expression = check type, type = extends type, initializer = true type, body = false type
   InferType                  name = a TypeParameter node
   IndexedAccessType          type = object type, initializer = index type
   MappedType                 token? = "readonly", "+" or "-"; name = a TypeParameter node (its "type" is the constraint);
                              expression? = the "as" type; body? = "?", "+" or "-"; type?; list = members (an error, usually empty)
   LiteralType                expression = a literal, null, true, false or a PrefixUnaryExpression
   TemplateLiteralType        expression = head, list = TemplateLiteralTypeSpan (type, name = TemplateMiddle or TemplateTail)
   ImportType                 expression = argument (a LiteralType), initializer? = ImportAttributes, name? = qualifier,
                              typeParameters? = type arguments, op = TypeOfKeyword for "typeof import(...)"
   ObjectBindingPattern, ArrayBindingPattern   list = BindingElement or OmittedExpression
   BindingElement             token? = "...", expression? = property name, name, initializer?
   ArrayLiteralExpression, ObjectLiteralExpression   list
   PropertyAccessExpression   expression, token? = "?.", name
   ElementAccessExpression    expression, token? = "?.", initializer = argument
   CallExpression             expression, token? = "?.", typeParameters? = type arguments, list = arguments
   NewExpression              expression, typeParameters?, list = arguments (not present for "new X")
   TaggedTemplateExpression   expression = tag, token? = "?.", typeParameters?, body = template
   TypeAssertionExpression, AsExpression, SatisfiesExpression   expression, type
   ParenthesizedExpression, DeleteExpression, TypeOfExpression, VoidExpression, AwaitExpression, SpreadElement,
   NonNullExpression          expression
   PrefixUnaryExpression, PostfixUnaryExpression   op, expression = operand
   BinaryExpression           expression = left, token = operator, initializer = right
   ConditionalExpression      expression = condition, token = "?", initializer = when true, name = ":", body = when false
   TemplateExpression         expression = head, list = TemplateSpan (expression, name = TemplateMiddle or TemplateTail)
   YieldExpression            token? = "*", expression?
   ClassExpression, ClassDeclaration, InterfaceDeclaration
                              name?, typeParameters?, list = members, modifiers, body? = a node SyntaxList: never; the heritage
                              clauses are the list of the node "type" (kind HeritageClause with op Unknown), see heritageClauses()
   HeritageClause             op = extends or implements, list = ExpressionWithTypeArguments
   ExpressionWithTypeArguments  expression, typeParameters? = type arguments
   MetaProperty               op, name
   SyntheticExpression        made by a checker: type and flags are in its links
   Block, ModuleBlock, CaseBlock   list
   VariableStatement          modifiers, body = VariableDeclarationList (list; the flags Let, Const, Using, AwaitUsing)
   VariableDeclaration        name, token? = "!", type?, initializer?
   ExpressionStatement, ThrowStatement, ReturnStatement (?)   expression
   IfStatement                expression, body = then, initializer? = else
   DoStatement, WhileStatement, WithStatement   expression, body
   ForStatement               initializer?, expression? = condition, type? = incrementor, body
   ForInStatement, ForOfStatement   initializer, expression, body, token? = "await"
   ContinueStatement, BreakStatement   name? = label          LabeledStatement  name = label, body
   SwitchStatement            expression, body = CaseBlock    CaseClause  expression, list; DefaultClause  list
   TryStatement               body = try block, initializer? = CatchClause, expression? = finally block
   CatchClause                name? = a VariableDeclaration, body
   TypeAliasDeclaration       name, typeParameters?, type, modifiers
   EnumDeclaration            name, list = EnumMember (name, initializer?), modifiers
   ModuleDeclaration          name (Identifier or StringLiteral), body? = ModuleBlock or ModuleDeclaration, modifiers,
                              type? = TypeLiteral, the import attributes of 'declare module "*.css" with { type: "css" }'
   NamespaceExportDeclaration name                             ("export as namespace X")
   ImportEqualsDeclaration    name, type = the module reference (an entity name or ExternalModuleReference), modifiers, op
   ExternalModuleReference    expression
   ImportDeclaration          body? = ImportClause, expression = module specifier, initializer? = ImportAttributes, modifiers
   ImportClause               op = phase, name? = default import, body? = NamespaceImport (name) or NamedImports (list)
   ImportSpecifier, ExportSpecifier   op, expression? = property name (what is before "as"), name
   ExportAssignment           expression, modifiers, token? = "=" for "export = x" (isExportEquals)
   ExportDeclaration          op, body? = NamedExports (list) or NamespaceExport (name), expression? = module specifier,
                              initializer? = ImportAttributes, modifiers
   ImportAttributes           op, list = ImportAttribute (name, initializer)
   JsxElement                 expression = JsxOpeningElement, list = children, body = JsxClosingElement
   JsxOpeningElement, JsxSelfClosingElement   name = tag name, typeParameters? = type arguments, body = JsxAttributes (list)
   JsxClosingElement          name
   JsxFragment                expression = JsxOpeningFragment, list = children, body = JsxClosingFragment
   JsxAttribute               name (Identifier or JsxNamespacedName), initializer? (StringLiteral, JsxExpression, JsxElement...)
   JsxSpreadAttribute         expression                       JsxExpression  token? = "...", expression?
   JsxNamespacedName          expression = namespace, name
   PropertyAssignment         name, initializer, token? = "?" or "!" (an error), modifiers
   ShorthandPropertyAssignment  name, initializer? = "= x" (objectAssignmentInitializer), token? = "?" or "!", modifiers
   SpreadAssignment           expression
   SourceFile                 list = statements, token = the EndOfFileToken
   JSDoc                      list = tags
   JSDocTypeExpression        type          JSDocNullableType, JSDocNonNullableType, JSDocOptionalType, JSDocVariadicType  type
   JSDocTypeTag, JSDocReturnTag, JSDocSatisfiesTag, JSDocThisTag   type? = JSDocTypeExpression
   JSDocParameterTag          name, type? = JSDocTypeExpression, token? = present for "[name]", initializer? = its default
   JSDocTemplateTag           type? = constraint, typeParameters
   JSDocTypedefTag, JSDocCallbackTag, JSDocOverloadTag, JSDocImportTag   see the parser: they are also made into ordinary
                              nodes with the flag Reparsed
   JSDocAugmentsTag, JSDocImplementsTag   expression = ExpressionWithTypeArguments
   JSDocModifierTag           op = PublicKeyword, PrivateKeyword, ProtectedKeyword, ReadonlyKeyword, OverrideKeyword
*/

/// The heritage clauses of a class or an interface.
inline NodeList heritageClauses(const Node* n) noexcept { return n->type ? n->type->list : NodeList(); }

// ------------------------------------------------------------------ symbols ---

namespace SymbolFlags {
enum : std::uint32_t
{
    None = 0, FunctionScopedVariable = 1u << 0, BlockScopedVariable = 1u << 1, Property = 1u << 2, EnumMember = 1u << 3,
    Function = 1u << 4, Class = 1u << 5, Interface = 1u << 6, ConstEnum = 1u << 7, RegularEnum = 1u << 8, ValueModule = 1u << 9,
    NamespaceModule = 1u << 10, TypeLiteral = 1u << 11, ObjectLiteral = 1u << 12, Method = 1u << 13, Constructor = 1u << 14,
    GetAccessor = 1u << 15, SetAccessor = 1u << 16, Signature = 1u << 17, TypeParameter = 1u << 18, TypeAlias = 1u << 19,
    ExportValue = 1u << 20, Alias = 1u << 21, Prototype = 1u << 22, ExportStar = 1u << 23, Optional = 1u << 24,
    Transient = 1u << 25, Assignment = 1u << 26, ModuleExports = 1u << 27, ConstEnumOnlyModule = 1u << 28,
    ReplaceableByMethod = 1u << 29, GlobalLookup = 1u << 30,
    All = 0x3FFFFFFFu,
    Enum = RegularEnum | ConstEnum, Variable = FunctionScopedVariable | BlockScopedVariable,
    Value = Variable | Property | EnumMember | ObjectLiteral | Function | Class | Enum | ValueModule | Method | GetAccessor |
            SetAccessor,
    Type = Class | Interface | Enum | EnumMember | TypeLiteral | TypeParameter | TypeAlias,
    Namespace = ValueModule | NamespaceModule | Enum, Module = ValueModule | NamespaceModule, Accessor = GetAccessor | SetAccessor,
    FunctionScopedVariableExcludes = Value & ~FunctionScopedVariable, BlockScopedVariableExcludes = Value, ParameterExcludes = Value,
    PropertyExcludes = Value & ~Property, EnumMemberExcludes = Value | Type,
    FunctionExcludes = Value & ~(Function | ValueModule | Class),
    ClassExcludes = (Value | Type) & ~(ValueModule | Interface | Function), InterfaceExcludes = Type & ~(Interface | Class),
    RegularEnumExcludes = (Value | Type) & ~(RegularEnum | ValueModule), ConstEnumExcludes = (Value | Type) & ~ConstEnum,
    ValueModuleExcludes = Value & ~(Function | Class | RegularEnum | ValueModule), NamespaceModuleExcludes = 0,
    MethodExcludes = Value & ~Method, GetAccessorExcludes = Value & ~SetAccessor, SetAccessorExcludes = Value & ~GetAccessor,
    AccessorExcludes = Value & ~Accessor, TypeParameterExcludes = Type & ~TypeParameter, TypeAliasExcludes = Type,
    AliasExcludes = Alias,
    ModuleMember = Variable | Function | Class | Interface | Enum | Module | TypeAlias | Alias,
    ExportHasLocal = Function | Class | Enum | ValueModule, BlockScoped = BlockScopedVariable | Class | Enum,
    PropertyOrAccessor = Property | Accessor, ClassMember = Method | Accessor | Property,
    ExportSupportsDefaultModifier = Class | Function | Interface,
    Classifiable = Class | Enum | TypeAlias | Interface | TypeParameter | Module | Alias,
    LateBindingContainer = Class | Interface | TypeLiteral | ObjectLiteral | Function,
};
}

/// Names to symbols, in the order they came (as a JavaScript Map keeps them).
class SymbolTable
{
public:
    using PoolOnly = int;
    /// The members of a reference to a generic type are made one by one, when they are asked for: most never are.
    struct Later
    {
        virtual Symbol* find(Atom name) = 0;
        /// Puts all of them into an empty table, those in "known" as they are.
        virtual void fill(SymbolTable& table, const SymbolTable& known) = 0;

    protected:
        ~Later() = default;
    };
    SymbolTable() = default;
    explicit SymbolTable(Later* later) : later_(later) {}
    SymbolTable(const SymbolTable& other) : entries_((other.makeAll(), other.entries_)), index_(other.index_) {}
    SymbolTable& operator=(const SymbolTable&) = delete;
    Later* later() const noexcept { return later_; }

    Symbol* get(Atom name) const
    {
        Symbol* const known = getKnown(name);
        if (known || !later_)
            return known;
        Symbol* const made = later_->find(name);
        if (made)
            const_cast<SymbolTable*>(this)->set(name, made);
        return made;
    }
    /// The same without making one.
    Symbol* getKnown(Atom name) const noexcept
    {
        if (index_.empty()) {
            for (const auto& e : entries_)
                if (e.first == name)
                    return e.second;
            return nullptr;
        }
        const std::uint32_t at = index_[slot(name)];
        return at ? entries_[at - 1].second : nullptr;
    }
    bool has(Atom name) const { return get(name) != nullptr; }
    void set(Atom name, Symbol* symbol)
    {
        if (!index_.empty()) {
            std::uint32_t& at = index_[slot(name)];
            if (at) {
                entries_[at - 1].second = symbol;
                return;
            }
            entries_.emplace_back(name, symbol);
            at = std::uint32_t(entries_.size());
            if (entries_.size() * 4 > index_.size() * 3)
                makeIndex();
            return;
        }
        for (auto& e : entries_)
            if (e.first == name) {
                e.second = symbol;
                return;
            }
        entries_.emplace_back(name, symbol);
        if (entries_.size() > kNoIndex)
            makeIndex();
    }
    void reserve(std::size_t size)
    {
        entries_.reserve(size);
        if (size > kNoIndex && index_.size() < size * 2)
            makeIndex();
    }
    std::size_t size() const { return makeAll(), entries_.size(); }
    bool empty() const { return size() == 0; }
    /// Entries are std::pair<Atom, Symbol*>. Do not add to the table inside such a loop.
    auto begin() const { return makeAll(), entries_.begin(); }
    auto end() const { return makeAll(), entries_.end(); }

private:
    void makeAll() const
    {
        if (later_)
            const_cast<SymbolTable*>(this)->makeAllNow();
    }
    void makeAllNow()
    {
        Later* const later = later_;
        later_ = nullptr;
        SymbolTable known;
        known.entries_.swap(entries_);
        known.index_.swap(index_);
        later->fill(*this, known);
        for (const auto& e : known.entries_)  // what was put in besides
            set(e.first, e.second);
    }
    /// Where the name is in the index, or the empty place where it belongs.
    std::size_t slot(Atom name) const noexcept
    {
        std::size_t i = std::size_t((reinterpret_cast<std::uintptr_t>(name) * base::kGoldenRatio64) >> 32);
        for (;; ++i) {
            i &= index_.size() - 1;
            if (!index_[i] || entries_[index_[i] - 1].first == name)
                return i;
        }
    }
    static constexpr std::size_t kNoIndex = 12;  ///< a table of so many entries has none
    void makeIndex()
    {
        std::size_t size = 32;
        while (size < entries_.capacity() * 2)
            size *= 2;
        index_.assign(size, 0);
        for (std::size_t i = 0; i < entries_.size(); ++i)
            index_[slot(entries_[i].first)] = std::uint32_t(i + 1);
    }
    PoolVector<std::pair<Atom, Symbol*>> entries_;
    PoolVector<std::uint32_t> index_;  ///< the place in "entries_" plus one, by the hash of the name; empty for a small table
    Later* later_ = nullptr;           ///< null once all members are made
};

/// What few symbols have: those that contain others, and what an export stands for.
struct SymbolExt
{
    SymbolTable* members = nullptr;
    SymbolTable* exports = nullptr;
    SymbolTable* globalExports = nullptr;
    Symbol* exportSymbol = nullptr;
    bool constEnumOnlyModule = false;
    bool isReplaceableByMethod = false;
};
/// Reads and writes a field of SymbolExt as a member of the symbol it is in: "symbol->members". (As NodePart.)
template <class T, T SymbolExt::*F>
class SymbolPart
{
public:
    SymbolPart() = default;
    SymbolPart(const SymbolPart&) = delete;
    operator T() const noexcept;
    T operator->() const noexcept { return *this; }
    T operator=(T value);
    T operator=(const SymbolPart& other) { return *this = T(other); }
};

struct Symbol
{
    using PoolOnly = int;
    union
    {
        std::uint32_t flags = 0;   ///< SymbolFlags
        SymbolPart<SymbolTable*, &SymbolExt::members> members;
        SymbolPart<SymbolTable*, &SymbolExt::exports> exports;
        SymbolPart<SymbolTable*, &SymbolExt::globalExports> globalExports;  ///< of a file with "export as namespace"
        SymbolPart<Symbol*, &SymbolExt::exportSymbol> exportSymbol;  ///< of a local symbol: the exported one it stands for
        SymbolPart<bool, &SymbolExt::constEnumOnlyModule> constEnumOnlyModule;
        SymbolPart<bool, &SymbolExt::isReplaceableByMethod> isReplaceableByMethod;
    };
    std::uint32_t checkFlags = 0;  ///< CheckFlags, of a transient symbol (checker.hpp)
    std::uint32_t id = 0;          ///< unique in the program for a file's symbols; a checker numbers its own after them
    Atom escapedName = nullptr;
    PoolVector<Node*> declarations;
    Node* valueDeclaration = nullptr;
    Symbol* parent = nullptr;
    SymbolExt* ext = nullptr;

    Symbol() noexcept {}
};

template <class T, T SymbolExt::*F>
inline SymbolPart<T, F>::operator T() const noexcept
{
    const SymbolExt* const ext = reinterpret_cast<const Symbol*>(this)->ext;
    return ext ? ext->*F : T();
}
template <class T, T SymbolExt::*F>
inline T SymbolPart<T, F>::operator=(T value)
{
    SymbolExt*& ext = reinterpret_cast<Symbol*>(this)->ext;
    if (!ext) {
        if (!value)
            return value;
        ext = ::new (PoolMemory::take(sizeof(SymbolExt))) SymbolExt();
    }
    return ext->*F = value;
}

// ------------------------------------------------------------------ flow ---

namespace FlowFlags {
enum : std::uint32_t
{
    Unreachable = 1u << 0, Start = 1u << 1, BranchLabel = 1u << 2, LoopLabel = 1u << 3, Assignment = 1u << 4,
    TrueCondition = 1u << 5, FalseCondition = 1u << 6, SwitchClause = 1u << 7, ArrayMutation = 1u << 8, Call = 1u << 9,
    ReduceLabel = 1u << 10, Referenced = 1u << 11, Shared = 1u << 12,
    Label = BranchLabel | LoopLabel, Condition = TrueCondition | FalseCondition,
};
}

struct FlowList
{
    FlowNode* flow = nullptr;
    FlowList* next = nullptr;
};

struct FlowNode
{
    std::uint32_t flags = 0;
    std::uint32_t id = 0;  ///< unique in the program
    Node* node = nullptr;  ///< Start: a function expression, an arrow function or a method, or null. Assignment, Condition, Call,
                           ///< ArrayMutation: the node. SwitchClause: the switch statement
    std::uint32_t clauseStart = 0, clauseEnd = 0;  ///< SwitchClause
    FlowNode* antecedent = nullptr;                ///< all but labels
    FlowList* antecedents = nullptr;               ///< labels (in the order they were added); ReduceLabel: the reduced list
    FlowNode* target = nullptr;                    ///< ReduceLabel
};

// ------------------------------------------------------------------ messages ---

enum class Category : std::uint8_t { Warning, Error, Suggestion, Message };

struct Message
{
    std::uint16_t code;
    Category category;
    const char* text;
};

/// The texts of TypeScript's messages, by the names it has for them: Diagnostics::Type_0_is_not_assignable_to_type_1.
namespace Diagnostics {
#include "script/internal/tsc/messages.inc"
}

/// A message with its details below it, each line indented by two more than its parent.
struct DiagnosticMessageChain
{
    std::string messageText;
    int code = 0;
    Category category = Category::Error;
    std::vector<DiagnosticMessageChain> next;
};

struct Diagnostic
{
    SourceFile* file = nullptr;  ///< null: about no file
    std::uint32_t start = 0, length = 0;
    int code = 0;
    Category category = Category::Error;
    std::string messageText;
    std::vector<DiagnosticMessageChain> next;        ///< the details
    std::vector<Diagnostic> relatedInformation;
    bool reportsUnnecessary = false;
};

/// The text of a message, with {0}, {1}... replaced.
std::string formatMessage(const Message& message, const std::vector<std::string>& args = {});

// ------------------------------------------------------------------ files ---

enum class ScriptKind : std::uint8_t { Unknown, JS, JSX, TS, TSX, External, JSON, Deferred };
enum class LanguageVariant : std::uint8_t { Standard, JSX };
/// ESNext as a "module" value counts as an ES format; None: not decided ("CommonJS or not" does not matter).
enum class ModuleFormat : std::uint8_t { None, CommonJS, ESM };

struct CommentDirective
{
    std::uint32_t pos = 0, end = 0;
    bool expectError = false;  ///< @ts-expect-error; else @ts-ignore
};

struct FileReference
{
    std::uint32_t pos = 0, end = 0;  ///< of the name inside the quotes
    std::string fileName;
    ModuleFormat resolutionMode = ModuleFormat::None;  ///< of types=""
    bool preserve = false;
};

struct SourceFile
{
    std::string fileName;            ///< absolute, with "/"; "bundled:///libs/lib.es5.d.ts" for a library file
    std::string path;                ///< the same as a key: lower case where the file system ignores case
    std::string_view text;           ///< without a byte order mark; lives as long as the program
    std::string ownedText;           ///< "text" is this, when it is no other memory
    Node* node = nullptr;            ///< of kind SourceFile; its symbol is the module's, its locals are the file's
    ScriptKind scriptKind = ScriptKind::Unknown;
    LanguageVariant languageVariant = LanguageVariant::Standard;
    bool isDeclarationFile = false;
    bool hasNoDefaultLib = false;    ///< a library file
    bool isDefaultLib = false;
    int checkJsDirective = 0;        ///< 1: @ts-check, -1: @ts-nocheck, 0: neither
    std::vector<CommentDirective> commentDirectives;
    std::vector<FileReference> referencedFiles, typeReferenceDirectives, libReferenceDirectives;
    std::string jsxPragma, jsxFragPragma, jsxImportSourcePragma, jsxRuntimePragma;
    Node* externalModuleIndicator = nullptr;  ///< not null: an ES module (the SourceFile node itself with moduleDetection force)
    Node* commonJsModuleIndicator = nullptr;  ///< JavaScript files
    PoolVector<Node*> imports;               ///< the specifiers (string literals) of import, export, import(), require() and import types
    PoolVector<Node*> moduleAugmentations;   ///< names of "declare module" in a module: string literals, and the identifier "global"
    PoolVector<Atom> ambientModuleNames;     ///< names of "declare module" in a script
    std::vector<Diagnostic> parseDiagnostics, bindDiagnostics, jsSyntacticDiagnostics;
    PoolVector<std::uint32_t> lineStarts;
    ModuleFormat impliedNodeFormat = ModuleFormat::None;  ///< by its extension and package.json, for node16 and later
    std::string packageJsonScope;             ///< path of the package.json it is in, when "impliedNodeFormat" was asked for
    std::string packageJsonType;              ///< the "type" in there
    std::uint32_t index = 0;                  ///< in Program::files
    bool isBound = false;                     ///< "bindSourceFile" has made the symbols and the flow
    /// What has a number in this file, at the place that is its number. The loader makes it one of the program, and empties the lists.
    std::vector<Node*> nodes{nullptr};
    static thread_local std::vector<Node*> spareNodes;  ///< the memory of such a list, for the next file that this thread reads
    std::vector<Symbol*> symbols{nullptr};
    std::vector<FlowNode*> flows{nullptr};
    std::vector<std::unique_ptr<SourceFile>> parts;  ///< that it was parsed in: they own the nodes of their statements
    PoolVector<Symbol*> patternAmbientModules;
    PoolVector<Node*> classifiableNames;
    bool usesUriStyleNodeCoreModules = false;
    bool isFromNodeModules = false;           ///< sourceFileMayBeEmitted / isSourceFileFromExternalLibrary
    Arena arena;

    /// Zero-based line and column; the column counts UTF-16 units, as TypeScript does.
    void lineAndColumn(std::uint32_t pos, std::uint32_t& line, std::uint32_t& column) const;
};

/// The file a node is in.
SourceFile* getSourceFileOfNode(const Node* node);

}  // namespace tsc
}  // namespace internal
}  // namespace script
