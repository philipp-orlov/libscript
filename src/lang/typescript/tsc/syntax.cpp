// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// What a syntax tree is made of, apart from parsing: names, memory, the texts of messages, positions. See syntax.hpp.
#include "script/internal/tsc/syntax.hpp"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdlib>
#include <functional>
#include <memory>
#include <mutex>

#include "mem/pool_allocator.hpp"
#include "script/internal/common.hpp"
#include "script/internal/tsc/parser.hpp"

#if defined(SCRIPT_TSC_NO_POOL)
#include <sanitizer/lsan_interface.h>
#endif

namespace script {
namespace internal {
namespace tsc {

// ------------------------------------------------------------------ names ---

namespace {

/// The names made before `main`, in lists by their hash. They never go. Each other name is of the check that reads it
/// (`PoolMemory::names`). A name is put in front of its list, so that the threads that parse need no lock.
constexpr std::size_t kPermanentLists = 512;
std::atomic<Atom> permanentNames[kPermanentLists];

bool isInternalName(std::string_view s) noexcept { return s.size() >= 2 && s[0] == '\xFE' && s[1] != '@' && s[1] != '#'; }

Atom findName(Atom from, Atom end, std::string_view text, std::size_t hash) noexcept
{
    for (; from != end; from = from->next)
        if (from->hash == hash && from->text == text)
            return from;
    return nullptr;
}

}  // namespace

Atom intern(std::string_view text)
{
    const std::size_t hash = std::hash<std::string_view>()(text);
    std::atomic<Atom>& permanent = permanentNames[hash % kPermanentLists];
    if (const Atom a = findName(permanent.load(std::memory_order_acquire), nullptr, text, hash))
        return a;
    std::atomic<Atom>* const names = PoolMemory::names();
    std::atomic<Atom>& list = names ? names[hash % PoolMemory::kNameLists] : permanent;
    Atom first = list.load(std::memory_order_acquire);
    if (const Atom a = findName(first, nullptr, text, hash))
        return a;
    const std::size_t bytes = sizeof(AtomText) + text.size() + 1;
    void* const p = names ? PoolMemory::takeName(bytes) : ::operator new(bytes);
    char* const chars = static_cast<char*>(p) + sizeof(AtomText);
    *std::copy(text.begin(), text.end(), chars) = 0;
    auto* const made = ::new (p) AtomText{{chars, text.size()}, hash, first};
    while (!list.compare_exchange_weak(first, made, std::memory_order_acq_rel, std::memory_order_acquire)) {
        // Another thread was first: it may have made the same name.
        if (const Atom a = findName(first, made->next, text, hash)) {
            if (names)
                PoolMemory::untakeName(p, bytes);
            else
                ::operator delete(p);
            return a;
        }
        made->next = first;
    }
    return made;
}

// The byte 0xFE is in no UTF-8 text, so no program can write these. "default", "export=", "this" and "module.exports" are
// names a program does write, and TypeScript has them as they are.
namespace InternalSymbolName {
const Atom Call = intern("\xFE" "call");
const Atom Constructor = intern("\xFE" "constructor");
const Atom New = intern("\xFE" "new");
const Atom Index = intern("\xFE" "index");
const Atom ExportStar = intern("\xFE" "export");
const Atom Global = intern("\xFE" "global");
const Atom Missing = intern("\xFE" "missing");
const Atom Type = intern("\xFE" "type");
const Atom Object = intern("\xFE" "object");
const Atom JSXAttributes = intern("\xFE" "jsxAttributes");
const Atom Class = intern("\xFE" "class");
const Atom Function = intern("\xFE" "function");
const Atom Computed = intern("\xFE" "computed");
const Atom Assignment = intern("\xFE" "assignment");
const Atom InstantiationExpression = intern("\xFE" "instantiationExpression");
const Atom ImportAttributes = intern("\xFE" "importAttributes");
const Atom ExportEquals = intern("export=");
const Atom Default = intern("default");
const Atom This = intern("this");
const Atom ModuleExports = intern("module.exports");
}  // namespace InternalSymbolName

namespace KnownName {
const Atom Module = intern("module");
const Atom Exports = intern("exports");
const Atom Prototype = intern("prototype");
const Atom EsModule = intern("__esModule");
const Atom Bind = intern("bind");
const Atom Zero = intern("0");
const Atom Length = intern("length");
const Atom HasInstance = intern("hasInstance");
const Atom HasInstanceFallback = intern("__@hasInstance");
const Atom Done = intern("done");
const Atom Value = intern("value");
const Atom Then = intern("then");
const Atom Const = intern("const");
const Atom Arguments = intern("arguments");
}  // namespace KnownName

bool isReservedMemberName(Atom name)
{
    // "\xFE@..." is the name of a unique symbol's property and "\xFE#..." a private name: both are members like others.
    return isInternalName(str(name));
}

// ------------------------------------------------------------------ memory ---

/// A list with no memory of a check, or one too large for its classes.
using Lone = mem::PoolAllocator<char, &compilePool>;

thread_local PoolMemory::Thread PoolMemory::thread_ = {};
thread_local std::vector<Node*> SourceFile::spareNodes;

PoolMemory::PoolMemory() : outer_(thread_.memory), root_(outer_ ? outer_->root_ : this), use_(this)
{
    if (outer_)
        return;
    const std::size_t bytes = kNameLists * sizeof(*names_);
    nameBlocks_.push_back(compilePool().acquire(bytes));
    names_ = static_cast<std::atomic<Atom>*>(nameBlocks_.back().data);
    std::uninitialized_value_construct_n(names_, kNameLists);
}

void* PoolMemory::moreNames(std::size_t bytes)
{
    PoolMemory* const root = thread_.memory->root_;
    const Block block = compilePool().acquire(std::max(bytes, std::size_t(64) * 1024));
    {
        const std::lock_guard<std::mutex> lock(root->mutex_);
        root->nameBlocks_.push_back(block);
    }
    thread_.nameAt = reinterpret_cast<std::uintptr_t>(block.data) + bytes;
    thread_.nameEnd = reinterpret_cast<std::uintptr_t>(block.data) + block.capacity;
    return block.data;
}

PoolMemory::~PoolMemory()
{
    for (const Block& block : nameBlocks_)
        compilePool().release(block);
    for (const Block& block : large_)
        compilePool().release(block);
    if (outer_) {
        const std::lock_guard<std::mutex> lock(outer_->mutex_);
        for (const auto* all : {&blocks_, &spare_})
            outer_->spare_.insert(outer_->spare_.end(), all->begin(), all->end());
        return;
    }
    for (const auto* all : {&blocks_, &spare_})
        for (const Block& block : *all)
            compilePool().release(block);
}

PoolMemory::Block PoolMemory::takeBlock()
{
#if !defined(SCRIPT_TSC_NO_POOL)
    for (PoolMemory* m = thread_.memory; m; m = m->outer_) {
        const std::lock_guard<std::mutex> lock(m->mutex_);
        if (!m->spare_.empty()) {
            const Block block = m->spare_.back();
            m->spare_.pop_back();
            return block;
        }
    }
#endif
    return compilePool().acquire(kBlock);
}

void PoolMemory::giveBlock(Block block) noexcept
{
#if !defined(SCRIPT_TSC_NO_POOL)
    if (PoolMemory* const m = thread_.memory) {
        const std::lock_guard<std::mutex> lock(m->mutex_);
        m->spare_.push_back(block);
        return;
    }
#endif
    compilePool().release(block);
}

PoolMemory::Use::Use(PoolMemory* memory) noexcept : before_(thread_)
{
#if !defined(SCRIPT_TSC_NO_POOL)
    if (memory && memory != before_.memory) {
        const std::lock_guard<std::mutex> lock(memory->mutex_);
        if (!memory->idleThreads_.empty()) {
            thread_ = memory->idleThreads_.back();
            memory->idleThreads_.pop_back();
            return;
        }
    }
#endif
    thread_ = Thread{memory, 0, 0, 0, 0, {}};
}

PoolMemory::Use::~Use()
{
#if !defined(SCRIPT_TSC_NO_POOL)
    if (PoolMemory* const memory = thread_.memory; memory && memory != before_.memory) {
        const std::lock_guard<std::mutex> lock(memory->mutex_);
        if (memory->idleThreads_.size() < 16)
            memory->idleThreads_.push_back(thread_);
    }
#endif
    thread_ = before_;
}

void* PoolMemory::more(std::size_t bytes, std::size_t c)
{
    PoolMemory* const memory = thread_.memory;
    if (c >= kClasses || !memory) {
#if defined(SCRIPT_TSC_NO_POOL)
        void* const p = std::malloc(bytes ? bytes : 1);
        if (!p)
            throw std::bad_alloc();
        if (memory)
            __lsan_ignore_object(p);  // the memory frees all it gave at its end, which it does not do in this build
        return p;
#else
        return Lone().allocate(bytes ? bytes : 1);
#endif
    }
    const std::size_t size =
        c < kSmall ? (c + 1) * 16 : ((c - kSmall) % 4 + 5) * (std::size_t(128) << (c - kSmall) / 4);
    if (thread_.end - thread_.at < size) {
        const Block block = size > kBlock ? compilePool().acquire(size) : takeBlock();
        {
            const std::lock_guard<std::mutex> lock(memory->mutex_);
            (size > kBlock ? memory->large_ : memory->blocks_).push_back(block);
        }
        if (size > 32 * 1024)
            return block.data;
        thread_.at = reinterpret_cast<std::uintptr_t>(block.data);
        thread_.end = thread_.at + kBlock;
    }
    void* const p = reinterpret_cast<void*>(thread_.at);
    thread_.at += size;
    return p;
}

void PoolMemory::drop(void* p, [[maybe_unused]] std::size_t bytes) noexcept
{
#if defined(SCRIPT_TSC_NO_POOL)
    std::free(p);
#else
    Lone().deallocate(static_cast<char*>(p), bytes ? bytes : 1);
#endif
}

Arena::~Arena()
{
    for (End* e = ends_; e; e = e->before)
        e->destroy(e->object);
    while (Block* const b = block_) {
        block_ = b->before;
        const PoolMemory::Block raw{b, b->capacity};
        if (b->pooled)
            PoolMemory::giveBlock(raw);
        else
            compilePool().release(raw);
    }
}

void Arena::onEnd(void* p, void (*destroy)(void*))
{
    ends_ = ::new (take(sizeof(End), alignof(End))) End{ends_, p, destroy};
}

void* Arena::more(std::size_t size, std::size_t align)
{
    // Small for a small file.
    const std::size_t least = sizeof(Block) + size + align;
    const bool pooled = total_ && least <= PoolMemory::kBlock;
    const PoolMemory::Block raw = pooled ? PoolMemory::takeBlock() : compilePool().acquire(std::max<std::size_t>(least, total_ ? std::size_t(64 * 1024) : firstBlock_));
    block_ = ::new (raw.data) Block{block_, raw.capacity, pooled};
    total_ += raw.capacity;
    const std::uintptr_t start = (reinterpret_cast<std::uintptr_t>(block_ + 1) + align - 1) & ~std::uintptr_t(align - 1);
    const std::uintptr_t blockEnd = reinterpret_cast<std::uintptr_t>(raw.data) + raw.capacity;
    // What is left of the block in use may be more than this one leaves.
    if (blockEnd - (start + size) > end_ - at_) {
        at_ = start + size;
        end_ = blockEnd;
    }
    return reinterpret_cast<void*>(start);
}

// ------------------------------------------------------------------ nodes ---

namespace {

/// The fields of a node of this kind: those of the table in syntax.hpp and what the binder sets.
constexpr std::uint32_t fieldsOf(Kind kind)
{
    constexpr auto bit = [](NodeField f) { return 1u << unsigned(f); };
    constexpr std::uint32_t text = bit(NodeField::Text), name = bit(NodeField::Name), expression = bit(NodeField::Expression),
        type = bit(NodeField::Type), initializer = bit(NodeField::Initializer), body = bit(NodeField::Body), token = bit(NodeField::Token),
        list = bit(NodeField::List), typeParameters = bit(NodeField::TypeParameters), modifiers = bit(NodeField::Modifiers),
        symbol = bit(NodeField::Symbol), locals = bit(NodeField::Locals), flow = bit(NodeField::FlowNode), ext = bit(NodeField::Ext);
    switch (kind) {
        case Kind::Identifier: return text | flow;
        case Kind::PrivateIdentifier: case Kind::NumericLiteral: case Kind::BigIntLiteral: case Kind::StringLiteral:
        case Kind::RegularExpressionLiteral: case Kind::JsxText: case Kind::JsxTextAllWhiteSpaces: return text;
        case Kind::NoSubstitutionTemplateLiteral: case Kind::TemplateHead: case Kind::TemplateMiddle: case Kind::TemplateTail: return text | ext;
        case Kind::ThisKeyword: case Kind::SuperKeyword: return flow;
        case Kind::QualifiedName: return expression | name | flow;
        case Kind::ComputedPropertyName: case Kind::Decorator: return expression;
        case Kind::TypeParameter: return name | type | initializer | modifiers | symbol;
        case Kind::Parameter: return name | token | body | type | initializer | modifiers | symbol;
        case Kind::PropertySignature: return name | token | type | modifiers | symbol;
        case Kind::PropertyDeclaration: return name | token | type | initializer | modifiers | symbol | locals | ext;
        case Kind::MethodSignature: case Kind::CallSignature: case Kind::ConstructSignature:
            return name | typeParameters | list | type | modifiers | token | symbol | locals | ext;
        case Kind::IndexSignature: return list | type | modifiers | symbol | locals | ext;
        case Kind::FunctionType: case Kind::ConstructorType: return typeParameters | list | type | modifiers | symbol | locals | ext;
        case Kind::MethodDeclaration: case Kind::Constructor: case Kind::GetAccessor: case Kind::SetAccessor:
        case Kind::FunctionDeclaration: case Kind::FunctionExpression:
            return name | typeParameters | list | type | body | modifiers | expression | token | symbol | locals | flow | ext;
        case Kind::ArrowFunction: return typeParameters | list | type | body | modifiers | token | symbol | locals | flow | ext;
        case Kind::ClassStaticBlockDeclaration: return body | modifiers | symbol | locals | ext;
        case Kind::TypePredicate: return name | type | token;
        case Kind::TypeReference: return name | typeParameters;
        case Kind::TypeQuery: return name | typeParameters;
        case Kind::TypeLiteral: return list | symbol;
        case Kind::ArrayType: case Kind::OptionalType: case Kind::RestType: case Kind::ParenthesizedType: case Kind::TypeOperator: return type;
        case Kind::TupleType: case Kind::UnionType: case Kind::IntersectionType: return list;
        case Kind::NamedTupleMember: return name | type | token | body | symbol;
        case Kind::ConditionalType: return expression | type | initializer | body | locals | ext;
        case Kind::InferType: return name;
        case Kind::IndexedAccessType: return type | initializer;
        case Kind::MappedType: return token | name | expression | body | type | list | symbol | locals | ext;
        case Kind::LiteralType: return expression;
        case Kind::TemplateLiteralType: case Kind::TemplateExpression: return expression | list;
        case Kind::TemplateLiteralTypeSpan: return type | name;
        case Kind::TemplateSpan: return expression | name;
        case Kind::ImportType: return expression | initializer | name | typeParameters;
        case Kind::ObjectBindingPattern: case Kind::ArrayBindingPattern: case Kind::ArrayLiteralExpression: return list;
        case Kind::BindingElement: return token | expression | name | initializer | symbol | flow;
        case Kind::ObjectLiteralExpression: return list | symbol;
        case Kind::PropertyAccessExpression: return expression | token | name | flow;
        case Kind::ElementAccessExpression: return expression | token | initializer | flow;
        case Kind::CallExpression: return expression | token | typeParameters | list;
        case Kind::NewExpression: return expression | typeParameters | list;
        case Kind::TaggedTemplateExpression: return expression | token | typeParameters | body;
        case Kind::TypeAssertionExpression: case Kind::AsExpression: case Kind::SatisfiesExpression: return expression | type;
        case Kind::ParenthesizedExpression: case Kind::DeleteExpression: case Kind::TypeOfExpression: case Kind::VoidExpression:
        case Kind::AwaitExpression: case Kind::SpreadElement: case Kind::NonNullExpression: case Kind::PrefixUnaryExpression:
        case Kind::PostfixUnaryExpression: return expression;
        case Kind::BinaryExpression: return expression | token | initializer;
        case Kind::ConditionalExpression: return expression | token | initializer | name | body;
        case Kind::YieldExpression: return token | expression;
        case Kind::ClassExpression: case Kind::ClassDeclaration: case Kind::InterfaceDeclaration:
            return name | typeParameters | list | modifiers | type | symbol | locals | flow | ext;
        case Kind::HeritageClause: return list;
        case Kind::ExpressionWithTypeArguments: return expression | typeParameters;
        case Kind::MetaProperty: return name | flow;
        case Kind::Block: return list | locals | flow | ext;
        case Kind::ModuleBlock: return list | flow;
        case Kind::CaseBlock: return list | locals | ext;
        case Kind::VariableStatement: return modifiers | body | flow;
        case Kind::VariableDeclaration: return name | token | type | initializer | symbol | ext;
        case Kind::VariableDeclarationList: return list;
        case Kind::ExpressionStatement: case Kind::ThrowStatement: case Kind::ReturnStatement: return expression | flow;
        case Kind::IfStatement: return expression | body | initializer | flow;
        case Kind::DoStatement: case Kind::WhileStatement: case Kind::WithStatement: return expression | body | flow;
        case Kind::ForStatement: return initializer | expression | type | body | locals | flow | ext;
        case Kind::ForInStatement: case Kind::ForOfStatement: return initializer | expression | body | token | locals | flow | ext;
        case Kind::ContinueStatement: case Kind::BreakStatement: return name | flow;
        case Kind::LabeledStatement: return name | body | flow;
        case Kind::SwitchStatement: return expression | body | flow;
        case Kind::CaseClause: case Kind::DefaultClause: return expression | list | ext;
        case Kind::TryStatement: return body | initializer | expression | flow;
        case Kind::CatchClause: return name | body | locals | ext;
        case Kind::TypeAliasDeclaration: return name | typeParameters | type | modifiers | symbol | locals | ext | flow;
        case Kind::EnumDeclaration: return name | list | modifiers | symbol | locals | ext | flow;
        case Kind::EnumMember: return name | initializer | symbol;
        case Kind::ModuleDeclaration: return name | body | modifiers | type | symbol | locals | ext | flow;
        case Kind::ImportEqualsDeclaration: return name | type | modifiers | symbol | flow;
        case Kind::ExternalModuleReference: return expression;
        case Kind::ImportDeclaration: return body | expression | initializer | modifiers | flow;
        case Kind::ImportClause: return name | body | symbol;
        case Kind::NamespaceImport: case Kind::NamespaceExport: case Kind::NamespaceExportDeclaration: return name | symbol;
        case Kind::NamedImports: case Kind::NamedExports: return list;
        case Kind::ImportSpecifier: case Kind::ExportSpecifier: return expression | name | symbol;
        case Kind::ExportAssignment: return expression | modifiers | token | symbol | flow;
        case Kind::ExportDeclaration: return body | expression | initializer | modifiers | symbol | flow;
        case Kind::JsxElement: case Kind::JsxFragment: return expression | list | body;
        case Kind::JsxOpeningElement: case Kind::JsxSelfClosingElement: return name | typeParameters | body;
        case Kind::JsxClosingElement: return name;
        case Kind::JsxAttribute: return name | initializer | symbol;
        case Kind::JsxAttributes: return list | symbol;
        case Kind::JsxSpreadAttribute: return expression;
        case Kind::JsxExpression: return token | expression;
        case Kind::JsxNamespacedName: return expression | name;
        case Kind::PropertyAssignment: case Kind::ShorthandPropertyAssignment: return name | initializer | token | modifiers | symbol;
        case Kind::SpreadAssignment: return expression | symbol;
        default:
            // A token has none. What is rare gets all of them when one is set.
            return 0;
    }
}

constexpr NodeShapes makeNodeShapes()
{
    NodeShapes shapes{};
    std::uint32_t known[128] = {};
    std::size_t count = 1;  // (0: the fields are somewhere else)
    for (std::size_t kind = 0; kind < std::size_t(Kind::Count); ++kind) {
        const std::uint32_t fields = fieldsOf(Kind(kind));
        std::size_t shape = 0;
        if (fields)
            for (shape = 1; shape < count && known[shape] != fields;)
                ++shape;
        if (shape == count) {
            known[count++] = fields;
            for (std::size_t f = 0; f < kNodeFields; ++f)
                if (fields >> f & 1)
                    shapes.place[shape][f] = ++shapes.size[shape];
        }
        shapes.ofKind[kind] = std::uint8_t(shape);
    }
    return shapes;
}

}  // namespace

constexpr NodeShapes kNodeShapes = makeNodeShapes();

Node* Node::make(Arena& arena, Kind kind)
{
    const std::uint8_t shape = kNodeShapes.ofKind[std::size_t(kind)];
    const std::size_t size = std::max<std::size_t>(kNodeShapes.size[shape], 1);
    Node* const n = ::new (arena.take(offsetof(Node, fields) + size * sizeof(void*), alignof(Node))) Node;
    std::memset(static_cast<void*>(n->fields), 0, size * sizeof(void*));
    n->kind = kind;
    n->shape = shape;
    return n;
}

void Node::setMoved(NodeField f, void* value)
{
    auto** all = shape == 0 ? static_cast<void**>(fields[0]) : nullptr;
    if (!all) {
        if (!value)
            return;
        all = static_cast<void**>(PoolMemory::take(kNodeFields * sizeof(void*)));
        for (std::size_t i = 0; i < kNodeFields; ++i)
            all[i] = get(NodeField(i));
        shape = 0;
        fields[0] = all;
    }
    all[std::size_t(f)] = value;
}

// ------------------------------------------------------------------ messages ---

std::string formatMessage(const Message& message, const std::vector<std::string>& args)
{
    std::string out;
    for (const char* p = message.text; *p; ++p) {
        if (*p == '{' && p[1] >= '0' && p[1] <= '9') {
            char* end;
            const unsigned long index = std::strtoul(p + 1, &end, 10);
            if (*end == '}' && index < args.size()) {
                out += args[index];
                p = end;
                continue;
            }
        }
        out += *p;
    }
    return out;
}

// ------------------------------------------------------------------ files ---

void SourceFile::lineAndColumn(std::uint32_t pos, std::uint32_t& line, std::uint32_t& column) const
{
    line = column = 0;
    if (lineStarts.empty())
        return;
    const auto it = std::upper_bound(lineStarts.begin(), lineStarts.end(), pos);
    line = std::uint32_t(it - lineStarts.begin()) - 1;
    const std::uint32_t end = std::min(pos, std::uint32_t(text.size()));
    std::uint32_t size;
    for (std::uint32_t p = lineStarts[line]; p < end; p += size)
        column += decodeCharacter(text, p, size) >= 0x10000 ? 2 : 1;
}

SourceFile* getSourceFileOfNode(const Node* node)
{
    while (node && node->kind != Kind::SourceFile)
        node = node->parent;
    return node ? static_cast<const SourceFileNode*>(node)->file : nullptr;
}

}  // namespace tsc
}  // namespace internal
}  // namespace script
