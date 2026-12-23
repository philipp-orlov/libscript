// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// From a tree to symbols: TypeScript's binder.ts, under the same names.
//
// One walk over a file finds what each declaration declares and in which container, reports what cannot be declared
// twice, and links the places of the program where a variable may have another type into the control flow graph.
//
// Since TypeScript 7 every file is strict code (but a declaration file that is no module), what cannot be reached is a flag of
// the statement, which the checker reports, and an assignment of a JavaScript file that declares something is itself the
// declaration, not its left side.
#include "script/internal/tsc/utilities.hpp"

#include <algorithm>
#include <unordered_set>

#include "script/internal/tsc/scanner.hpp"

namespace script {
namespace internal {
namespace tsc {

namespace {

namespace ContainerFlags {
enum : unsigned
{
    None = 0,
    IsContainer = 1 << 0,             ///< what is declared in it is found in its symbol or its locals
    IsBlockScopedContainer = 1 << 1,  ///< "let", "const", classes and functions of a block are declared in it
    IsControlFlowContainer = 1 << 2,  ///< it starts a control flow graph
    IsFunctionLike = 1 << 3,
    IsFunctionExpression = 1 << 4,
    HasLocals = 1 << 5,
    IsObjectLiteralOrClassExpressionMethodOrAccessor = 1 << 6,
};
}

unsigned getContainerFlags(const Node* node)
{
    using namespace ContainerFlags;
    switch (node->kind) {
        case Kind::ClassExpression:
        case Kind::ClassDeclaration:
        case Kind::EnumDeclaration:
        case Kind::ObjectLiteralExpression:
        case Kind::TypeLiteral:
        case Kind::JsxAttributes:
        case Kind::InterfaceDeclaration: return IsContainer;
        case Kind::ModuleDeclaration:
        case Kind::TypeAliasDeclaration:
        case Kind::MappedType:
        case Kind::IndexSignature: return IsContainer | HasLocals;
        case Kind::SourceFile: return IsContainer | IsControlFlowContainer | HasLocals;
        case Kind::GetAccessor:
        case Kind::SetAccessor:
        case Kind::MethodDeclaration:
            return IsContainer | IsControlFlowContainer | HasLocals | IsFunctionLike |
                   (isObjectLiteralOrClassExpressionMethodOrAccessor(node) ? unsigned(IsObjectLiteralOrClassExpressionMethodOrAccessor)
                                                                           : 0u);
        case Kind::Constructor:
        case Kind::FunctionDeclaration:
        case Kind::MethodSignature:
        case Kind::CallSignature:
        case Kind::FunctionType:
        case Kind::ConstructSignature:
        case Kind::ConstructorType:
        case Kind::ClassStaticBlockDeclaration: return IsContainer | IsControlFlowContainer | HasLocals | IsFunctionLike;
        case Kind::FunctionExpression:
        case Kind::ArrowFunction: return IsContainer | IsControlFlowContainer | HasLocals | IsFunctionLike | IsFunctionExpression;
        case Kind::ModuleBlock: return IsControlFlowContainer;
        case Kind::PropertyDeclaration: return node->initializer ? IsControlFlowContainer : None;
        case Kind::CatchClause:
        case Kind::ForStatement:
        case Kind::ForInStatement:
        case Kind::ForOfStatement:
        case Kind::CaseBlock: return IsBlockScopedContainer | HasLocals;
        case Kind::Block:
            // The block of a function is no container of its own: otherwise "function f(x) { let x; }" would be no error.
            return isFunctionLike(node->parent) || node->parent->is(Kind::ClassStaticBlockDeclaration)
                       ? unsigned(None)
                       : IsBlockScopedContainer | HasLocals;
        default: return None;
    }
}

/// "{0}*{1}": 0 stars: no pattern. More than one: an error.
std::size_t starsIn(std::string_view text) { return std::size_t(std::count(text.begin(), text.end(), '*')); }

std::string_view removeFileExtension(std::string_view path)
{
    for (std::string_view extension : {".d.ts", ".d.mts", ".d.cts", ".mjs", ".mts", ".cjs", ".cts", ".ts", ".js", ".tsx", ".jsx", ".json"})
        if (path.size() > extension.size() && path.substr(path.size() - extension.size()) == extension)
            return path.substr(0, path.size() - extension.size());
    return path;
}

/// Whether it can be written where a type is narrowed: "x", "this", "x.y", "x[0]", "x[y]".
bool isNarrowableReference(const Node* e)
{
    switch (e->kind) {
        case Kind::Identifier:
        case Kind::ThisKeyword:
        case Kind::SuperKeyword:
        case Kind::MetaProperty: return true;
        case Kind::PropertyAccessExpression:
        case Kind::ParenthesizedExpression:
        case Kind::NonNullExpression: return isNarrowableReference(e->expression);
        case Kind::ElementAccessExpression:
            return (isStringOrNumericLiteralLike(e->initializer) || isEntityNameExpression(e->initializer)) &&
                   isNarrowableReference(e->expression);
        case Kind::BinaryExpression:
            return (e->token->is(Kind::CommaToken) && isNarrowableReference(e->initializer)) ||
                   (isAssignmentOperator(e->token->kind) && isLeftHandSideExpression(e->expression));
        default: return false;
    }
}
bool containsNarrowableReference(const Node* e)
{
    for (; !isNarrowableReference(e); e = e->expression)
        if (!isOptionalChain(e))
            return false;
    return true;
}
bool isNarrowableOperand(const Node* e)
{
    if (e->is(Kind::ParenthesizedExpression))
        return isNarrowableOperand(e->expression);
    if (e->is(Kind::BinaryExpression)) {
        if (e->token->is(Kind::EqualsToken))
            return isNarrowableOperand(e->expression);
        if (e->token->is(Kind::CommaToken))
            return isNarrowableOperand(e->initializer);
    }
    return containsNarrowableReference(e);
}

/// Whether a condition says anything about the type of a variable: if not, it needs no node in the graph.
bool isNarrowingExpression(const Node* e)
{
    switch (e->kind) {
        case Kind::Identifier:
        case Kind::ThisKeyword: return true;
        case Kind::PropertyAccessExpression:
        case Kind::ElementAccessExpression: return containsNarrowableReference(e);
        case Kind::CallExpression:
            for (const Node* argument : e->list)
                if (containsNarrowableReference(argument))
                    return true;
            return e->expression->is(Kind::PropertyAccessExpression) && containsNarrowableReference(e->expression->expression);
        case Kind::ParenthesizedExpression:
        case Kind::NonNullExpression:
        case Kind::TypeOfExpression: return isNarrowingExpression(e->expression);
        case Kind::PrefixUnaryExpression: return e->op == Kind::ExclamationToken && isNarrowingExpression(e->expression);
        case Kind::BinaryExpression: break;
        default: return false;
    }
    switch (e->token->kind) {
        case Kind::EqualsToken:
        case Kind::BarBarEqualsToken:
        case Kind::AmpersandAmpersandEqualsToken:
        case Kind::QuestionQuestionEqualsToken: return containsNarrowableReference(e->expression);
        case Kind::EqualsEqualsToken:
        case Kind::ExclamationEqualsToken:
        case Kind::EqualsEqualsEqualsToken:
        case Kind::ExclamationEqualsEqualsToken: {
            const Node* left = skipParentheses(e->expression);
            const Node* right = skipParentheses(e->initializer);
            const auto isTypeofOperands = [](const Node* a, const Node* b) {
                return a->is(Kind::TypeOfExpression) && isNarrowableOperand(a->expression) && isStringLiteralLike(b);
            };
            const auto isBoolean = [](const Node* x) { return x->is(Kind::TrueKeyword) || x->is(Kind::FalseKeyword); };
            return isNarrowableOperand(left) || isNarrowableOperand(right) || isTypeofOperands(right, left) ||
                   isTypeofOperands(left, right) || (isBoolean(right) && isNarrowingExpression(left)) ||
                   (isBoolean(left) && isNarrowingExpression(right));
        }
        case Kind::InstanceOfKeyword: return isNarrowableOperand(e->expression);
        case Kind::InKeyword:
        case Kind::CommaToken: return isNarrowingExpression(e->initializer);
        default: return false;
    }
}

bool isLogicalAssignment(const Node* e)
{
    e = skipParentheses(e);
    return e->is(Kind::BinaryExpression) && isLogicalOrCoalescingAssignmentOperator(e->token->kind);
}
bool isLogicalExpression(const Node* e)
{
    while (e->is(Kind::ParenthesizedExpression) || (e->is(Kind::PrefixUnaryExpression) && e->op == Kind::ExclamationToken))
        e = e->expression;
    return e->is(Kind::BinaryExpression) && isLogicalOrCoalescingBinaryOperator(e->token->kind);
}
/// Whether the value of a logical expression is used as a value, and not as (a part of) a condition.
bool isTopLevelLogicalExpression(const Node* n)
{
    while (n->parent->is(Kind::ParenthesizedExpression) ||
           (n->parent->is(Kind::PrefixUnaryExpression) && n->parent->op == Kind::ExclamationToken))
        n = n->parent;
    const Node* parent = n->parent;
    switch (parent->kind) {
        case Kind::IfStatement:
        case Kind::WhileStatement:
        case Kind::DoStatement:
        case Kind::ForStatement:
        case Kind::ConditionalExpression:
            if (parent->expression == n)
                return false;
            break;
        default: break;
    }
    return !isLogicalExpression(parent) && !(isOptionalChain(parent) && parent->expression == n);
}

/// What runs, and so is worth a word when it cannot be reached: a type or a function is not.
bool isPotentiallyExecutableNode(const Node* n)
{
    if (n->kind >= Kind::FirstStatement && n->kind <= Kind::LastStatement) {
        if (!n->is(Kind::VariableStatement))
            return true;
        if (n->body->flags & NodeFlags::BlockScoped)
            return true;
        // "var x;" does nothing where it stands.
        for (const Node* d : n->body->list)
            if (d->initializer)
                return true;
        return false;
    }
    return n->is(Kind::ClassDeclaration) || n->is(Kind::EnumDeclaration) || n->is(Kind::ModuleDeclaration);
}

/// What a JavaScript file can add properties to: "const f = () => {}; f.x = 1", and in such a file also a class and "{}".
/// (A TypeScript file may do so with functions.)
bool isExpandoInitializer(const Node* e)
{
    return e && (isFunctionExpressionOrArrowFunction(e) ||
                 (isInJSFile(e) && (e->is(Kind::ClassExpression) || (e->is(Kind::ObjectLiteralExpression) && e->list.empty()))));
}
bool isAliasableExpression(const Node* e) { return isEntityNameExpression(e) || e->is(Kind::ClassExpression); }

// Two members of one name that are a property and an accessor are no conflict here: the checker compares members itself.
constexpr std::uint32_t kPropertyExcludes = SymbolFlags::Value & ~(SymbolFlags::Property | SymbolFlags::Accessor);

class Binder
{
public:
    Binder(SourceFile& file, const CompilerOptions& options) : file_(file), options_(options), arena_(file.arena) {}

    void bindSourceFile()
    {
        Node* node = file_.node;
        js_ = isInJSFile(node) && !isJsonSourceFile(&file_);
        if (js_)
            findCommonJsModuleIndicator();
        unreachableFlow_ = newFlowNode(FlowFlags::Unreachable);
        currentFlow_ = unreachableFlow_;
        bind(node);
        if (js_)
            bindDeferredJavaScriptNames(node);
        if (isExternalOrCommonJsModule(&file_))
            bindTypesBesideExportEquals(node->symbol);
        bindDeferredExpandoAssignments();
        file_.isBound = true;
    }

private:
    struct ActiveLabel
    {
        ActiveLabel* next;
        Atom name;
        FlowNode* breakTarget;
        FlowNode* continueTarget;
        bool referenced;
    };
    struct ExpandoAssignment
    {
        Node* node;
        Node* container;
        Node* blockScopeContainer;
    };

    /// Names of a JavaScript file that come after all others: the type aliases made of "@typedef", and "module" and "exports" of a
    /// CommonJS module that declares none itself.
    void bindDeferredJavaScriptNames(Node* fileNode)
    {
        container_ = blockScopeContainer_ = fileNode;
        for (Node* statement : fileNode->list)
            if (isJSTypeAlias(statement))
                bindBlockScopedDeclaration(statement, SymbolFlags::TypeAlias, SymbolFlags::TypeAliasExcludes);
        container_ = blockScopeContainer_ = nullptr;
        if (!isCommonJsModule())
            return;
        static const Atom kModule = intern("module"), kExports = intern("exports");
        const auto declareVariable = [this, fileNode](SymbolTable& table, Atom name, std::uint32_t flags) {
            Symbol* const symbol = createSymbol(flags | SymbolFlags::ModuleExports, name);
            symbol->declarations.push_back(fileNode);
            symbol->valueDeclaration = fileNode;
            table.set(name, symbol);
            return symbol;
        };
        SymbolTable& locals = localsOf(fileNode);
        if (!locals.has(kModule)) {
            Symbol* const module = declareVariable(locals, kModule, SymbolFlags::FunctionScopedVariable);
            declareVariable(membersOf(module), kExports, SymbolFlags::Property)->parent = module;
        }
        if (!locals.has(kExports))
            declareVariable(locals, kExports, SymbolFlags::FunctionScopedVariable);
    }

    /// The types and namespaces that a module exports beside "export =" become exports of what it exports.
    void bindTypesBesideExportEquals(Symbol* module)
    {
        Symbol* const exportEquals =
            module && module->exports ? module->exports->get(InternalSymbolName::ExportEquals) : nullptr;
        if (!exportEquals)
            return;
        for (const auto& entry : *module->exports) {
            if (entry.second == exportEquals || !(entry.second->flags & (SymbolFlags::Type | SymbolFlags::Namespace)))
                continue;
            exportsOf(exportEquals).set(entry.first, entry.second);
            exportEquals->flags |= SymbolFlags::NamespaceModule;
        }
    }

    // ------------------------------------------------------------------ errors ---

    void addDiagnostic(Diagnostic d) { file_.bindDiagnostics.push_back(std::move(d)); }
    Diagnostic createDiagnostic(const Node* node, const Message& message, const std::vector<std::string>& args = {})
    {
        std::uint32_t start = 0, length = 0;
        getErrorSpanForNode(&file_, node, start, length);
        return createFileDiagnostic(&file_, start, length, message, args);
    }
    void errorOnNode(const Node* node, const Message& message, const std::vector<std::string>& args = {})
    {
        addDiagnostic(createDiagnostic(node, message, args));
    }
    void errorOnFirstToken(const Node* node, const Message& message, const std::vector<std::string>& args = {})
    {
        std::uint32_t start = 0, length = 0;
        getSpanOfTokenAtPosition(&file_, node->pos, start, length);
        addDiagnostic(createFileDiagnostic(&file_, start, length, message, args));
    }

    // ------------------------------------------------------------------ symbols ---

    NodeExt& ext(Node* node)
    {
        if (!node->ext)
            node->ext = arena_.make<NodeExt>();
        return *node->ext;
    }
    Symbol* createSymbol(std::uint32_t flags, Atom name)
    {
        Symbol* s = arena_.make<Symbol>();
        s->flags = flags;
        s->escapedName = name ? name : InternalSymbolName::Missing;
        s->id = std::uint32_t(file_.symbols.size());
        file_.symbols.push_back(s);
        return s;
    }
    SymbolTable& exportsOf(Symbol* s)
    {
        if (!s->exports)
            s->exports = arena_.make<SymbolTable>();
        return *s->exports;
    }
    SymbolTable& membersOf(Symbol* s)
    {
        if (!s->members)
            s->members = arena_.make<SymbolTable>();
        return *s->members;
    }
    /// Made with the first name in it. That is when the container joins the chain of those that have locals.
    SymbolTable& localsOf(Node* container)
    {
        if (!container->locals) {
            container->locals = arena_.make<SymbolTable>();
            if (lastContainer_)
                ext(lastContainer_).nextContainer = container;
            lastContainer_ = container;
        }
        return *container->locals;
    }

    void addDeclarationToSymbol(Symbol* symbol, Node* node, std::uint32_t flags)
    {
        node->symbol = symbol;
        if (flags & (SymbolFlags::Class | SymbolFlags::Enum | SymbolFlags::Module | SymbolFlags::Variable))
            exportsOf(symbol);
        if (flags & (SymbolFlags::Class | SymbolFlags::Interface | SymbolFlags::TypeLiteral | SymbolFlags::ObjectLiteral))
            membersOf(symbol);
        tsc::addDeclarationToSymbol(symbol, node, flags);
        if (!symbol->constEnumOnlyModule)
            symbol->flags &= ~std::uint32_t(SymbolFlags::ConstEnumOnlyModule);
    }

    /// The name of a declaration in a table; null when it has none. Not for a computed name.
    Atom getDeclarationName(Node* node)
    {
        if (node->is(Kind::ExportAssignment))
            return node->token ? InternalSymbolName::ExportEquals : InternalSymbolName::Default;
        if (node->is(Kind::BinaryExpression) && getAssignmentDeclarationKind(node) == AssignmentDeclarationKind::ModuleExports)
            return InternalSymbolName::ExportEquals;
        if (const Node* name = getNameOfDeclaration(node)) {
            if (isAmbientModule(node))
                return isGlobalScopeAugmentation(node) ? InternalSymbolName::Global
                                                       : intern(std::string("\"").append(str(name->text)).append("\""));
            if (name->is(Kind::PrivateIdentifier)) {
                // (Outside of a class it is an error already.)
                const Node* containingClass = getContainingClass(node);
                return containingClass && containingClass->symbol ? getSymbolNameForPrivateIdentifier(containingClass->symbol, name->text)
                                                                  : nullptr;
            }
            if (name->is(Kind::BigIntLiteral))
                return nullptr;  // it names no property
            return getPropertyNameForPropertyNameNode(name);
        }
        switch (node->kind) {
            case Kind::Constructor: return InternalSymbolName::Constructor;
            case Kind::FunctionType:
            case Kind::CallSignature: return InternalSymbolName::Call;
            case Kind::ConstructorType:
            case Kind::ConstructSignature: return InternalSymbolName::New;
            case Kind::IndexSignature: return InternalSymbolName::Index;
            case Kind::ExportDeclaration: return InternalSymbolName::ExportStar;
            case Kind::SourceFile: return InternalSymbolName::ExportEquals;  // a JSON file: "export = {...}"
            default: return nullptr;
        }
    }
    /// A name for "#x" that no other class of the program has. The number of the symbol will not do: it changes when the
    /// program numbers the symbols of all its files. So it is the file and the place of the class.
    Atom getSymbolNameForPrivateIdentifier(const Symbol* containingClassSymbol, Atom description)
    {
        std::string name("\xFE#");
        name.append(file_.path).append(":").append(std::to_string(containingClassSymbol->valueDeclaration->pos));
        return intern(name.append("@").append(str(description)));
    }
    std::string getDisplayName(Node* node)
    {
        if (isNamedDeclaration(node))
            return declarationNameToString(node->name);
        const Atom name = getDeclarationName(node);
        const std::string_view text = str(name ? name : InternalSymbolName::Missing);
        return !text.empty() && text[0] == '\xFE' ? std::string("__").append(text.substr(1)) : std::string(text);
    }

    /// Makes the symbol of a declaration, or adds the declaration to the one of that name, when the two may be merged.
    Symbol* declareSymbol(SymbolTable& table, Symbol* parent, Node* node, std::uint32_t includes, std::uint32_t excludes,
                          bool isReplaceableByMethod = false, Atom internalName = nullptr)
    {
        const bool isDefaultExport = hasSyntacticModifier(node, ModifierFlags::Default) ||
                                     (node->is(Kind::ExportSpecifier) && node->name->text == InternalSymbolName::Default);
        // The export symbol of an exported default function or class is always "default", its local one has its name.
        const Atom name = internalName                ? internalName
                          : isDefaultExport && parent ? InternalSymbolName::Default
                                                      : getDeclarationName(node);
        Symbol* symbol = nullptr;
        if (!name) {
            symbol = createSymbol(SymbolFlags::None, InternalSymbolName::Missing);
        } else {
            symbol = table.get(name);
            if (!symbol) {
                symbol = createSymbol(SymbolFlags::None, name);
                symbol->isReplaceableByMethod = isReplaceableByMethod;
                table.set(name, symbol);
            } else if (isReplaceableByMethod && !symbol->isReplaceableByMethod) {
                // "this.x = 1" says nothing new about an "x" the class has.
                return symbol;
            } else if (symbol->flags & excludes) {
                if (symbol->isReplaceableByMethod) {
                    symbol = createSymbol(SymbolFlags::None, name);
                    table.set(name, symbol);
                } else if (!((includes & SymbolFlags::Variable) && (symbol->flags & SymbolFlags::Assignment)) &&
                           !((includes & SymbolFlags::Assignment) && (symbol->flags & SymbolFlags::Variable))) {
                    reportConflict(symbol, node, includes, isDefaultExport);
                    // An accessor that something else has the name of counts as both, so that it is not read-only.
                    if ((symbol->flags & SymbolFlags::Accessor) &&
                        (symbol->flags & SymbolFlags::Accessor) != (includes & SymbolFlags::Accessor))
                        symbol->flags |= SymbolFlags::Accessor;
                    symbol = createSymbol(SymbolFlags::None, name);
                }
            }
        }
        addDeclarationToSymbol(symbol, node, includes);
        if (!symbol->parent)
            symbol->parent = parent;
        return symbol;
    }

    void reportConflict(Symbol* symbol, Node* node, std::uint32_t includes, bool isDefaultExport)
    {
        const Message* message = symbol->flags & SymbolFlags::BlockScopedVariable ? &Diagnostics::Cannot_redeclare_block_scoped_variable_0
                                                                                  : &Diagnostics::Duplicate_identifier_0;
        bool messageNeedsName = true;
        if ((symbol->flags & SymbolFlags::Enum) || (includes & SymbolFlags::Enum)) {
            message = &Diagnostics::Enum_declarations_can_only_merge_with_namespace_or_other_enum_declarations;
            messageNeedsName = false;
        }
        bool multipleDefaultExports = false;
        if (!symbol->declarations.empty() && (isDefaultExport || (node->is(Kind::ExportAssignment) && !node->token))) {
            message = &Diagnostics::A_module_cannot_have_multiple_default_exports;
            messageNeedsName = false;
            multipleDefaultExports = true;
        }
        std::vector<Diagnostic> related;
        // "export type T;": perhaps "export type { T }" was meant.
        if (node->is(Kind::TypeAliasDeclaration) && nodeIsMissing(node->type) && hasSyntacticModifier(node, ModifierFlags::Export) &&
            (symbol->flags & (SymbolFlags::Alias | SymbolFlags::Type | SymbolFlags::Namespace)))
            related.push_back(createDiagnostic(node, Diagnostics::Did_you_mean_0,
                                               {std::string("export type { ").append(str(node->name->text)).append(" }")}));
        const auto conflictAt = [&](const Node* at, Node* declaration) {
            return messageNeedsName ? createDiagnostic(at, *message, {getDisplayName(declaration)}) : createDiagnostic(at, *message);
        };
        const Node* declarationName = getNameOfDeclaration(node);
        if (!declarationName)
            declarationName = node;
        bool first = true;
        for (Node* declaration : symbol->declarations) {
            const Node* at = getNameOfDeclaration(declaration);
            if (!at)
                at = declaration;
            Diagnostic d = conflictAt(at, declaration);
            if (multipleDefaultExports) {
                d.relatedInformation.push_back(createDiagnostic(
                    declarationName, first ? Diagnostics::Another_export_default_is_here : Diagnostics::and_here));
                related.push_back(createDiagnostic(at, Diagnostics::The_first_export_default_is_here));
            }
            addDiagnostic(std::move(d));
            first = false;
        }
        Diagnostic d = conflictAt(declarationName, node);
        d.relatedInformation = std::move(related);
        addDiagnostic(std::move(d));
    }

    /// Made of a "@typedef" at the top of a file.
    static bool isJSTypeAlias(const Node* node)
    {
        return node->is(Kind::TypeAliasDeclaration) && (node->flags & NodeFlags::Reparsed) && isInJSFile(node) &&
               node->parent->is(Kind::SourceFile);
    }

    Symbol* declareModuleMember(Node* node, std::uint32_t flags, std::uint32_t excludes)
    {
        // (The namespace "A" of a "@typedef A.B" stays inside a CommonJS module.)
        const bool hasExportModifier =
            (getCombinedModifierFlags(node) & ModifierFlags::Export) != 0 ||
            (isImplicitlyExportedJSDocDeclaration(node) && (isJSTypeAlias(node) || isExternalModule(&file_)));
        Symbol* module = container_->symbol;
        if (flags & SymbolFlags::Alias) {
            if (node->is(Kind::ExportSpecifier) || (node->is(Kind::ImportEqualsDeclaration) && hasExportModifier))
                return declareSymbol(exportsOf(module), module, node, flags, excludes);
            return declareSymbol(localsOf(container_), nullptr, node, flags, excludes);
        }
        // An exported declaration has two symbols. The one in the locals stands for the exported one inside the module, and
        // is what a declaration that is not exported may conflict with: "export function f() {} let f".
        if (!isAmbientModule(node) && (hasExportModifier || (container_->flags & NodeFlags::ExportContext))) {
            // (What an unnamed default declares cannot be named inside.)
            if (hasSyntacticModifier(node, ModifierFlags::Default) && !getDeclarationName(node))
                return declareSymbol(exportsOf(module), module, node, flags, excludes);
            Symbol* local = declareSymbol(localsOf(container_), nullptr, node,
                                          flags & SymbolFlags::Value ? std::uint32_t(SymbolFlags::ExportValue) : 0u, excludes);
            local->exportSymbol = declareSymbol(exportsOf(module), module, node, flags, excludes);
            ext(node).localSymbol = local;
            return local;
        }
        return declareSymbol(localsOf(container_), nullptr, node, flags, excludes);
    }

    Symbol* declareSymbolAndAddToSymbolTable(Node* node, std::uint32_t flags, std::uint32_t excludes)
    {
        switch (container_->kind) {
            case Kind::ModuleDeclaration: return declareModuleMember(node, flags, excludes);
            case Kind::SourceFile:
                return isExternalOrCommonJsModule(&file_) ? declareModuleMember(node, flags, excludes)
                                                          : declareSymbol(localsOf(container_), nullptr, node, flags, excludes);
            case Kind::ClassExpression:
            case Kind::ClassDeclaration:
                return declareSymbol(isStatic(node) ? exportsOf(container_->symbol) : membersOf(container_->symbol), container_->symbol,
                                     node, flags, excludes);
            case Kind::EnumDeclaration:
                return declareSymbol(exportsOf(container_->symbol), container_->symbol, node, flags, excludes);
            case Kind::TypeLiteral:
            case Kind::ObjectLiteralExpression:
            case Kind::InterfaceDeclaration:
            case Kind::JsxAttributes:
                return declareSymbol(membersOf(container_->symbol), container_->symbol, node, flags, excludes);
            default:
                // Functions, signatures, type aliases, mapped types: what is declared in them is in their locals.
                return declareSymbol(localsOf(container_), nullptr, node, flags, excludes);
        }
    }

    Symbol* bindBlockScopedDeclaration(Node* node, std::uint32_t flags, std::uint32_t excludes)
    {
        if (blockScopeContainer_->is(Kind::ModuleDeclaration) ||
            (blockScopeContainer_->is(Kind::SourceFile) && isExternalOrCommonJsModule(&file_)))
            return declareModuleMember(node, flags, excludes);
        return declareSymbol(localsOf(blockScopeContainer_), nullptr, node, flags, excludes);
    }

    Symbol* bindAnonymousDeclaration(Node* node, std::uint32_t flags, Atom name)
    {
        Symbol* symbol = createSymbol(flags, name);
        if (flags & (SymbolFlags::EnumMember | SymbolFlags::ClassMember))
            symbol->parent = container_->symbol;
        addDeclarationToSymbol(symbol, node, flags);
        return symbol;
    }

    // ------------------------------------------------------------------ declarations ---

    void bindDeclaration(Node* node)
    {
        namespace S = SymbolFlags;
        switch (node->kind) {
            case Kind::TypeParameter: return bindTypeParameter(node);
            case Kind::Parameter: return bindParameter(node);
            case Kind::VariableDeclaration: return bindVariableDeclarationOrBindingElement(node);
            case Kind::BindingElement: node->flowNode = currentFlow_; return bindVariableDeclarationOrBindingElement(node);
            case Kind::PropertyDeclaration:
            case Kind::PropertySignature: {
                const std::uint32_t optional = hasQuestionToken(node) ? std::uint32_t(S::Optional) : 0u;
                if (isAutoAccessorPropertyDeclaration(node))
                    return bindPropertyOrMethodOrAccessor(node, S::Accessor | optional, S::Value & ~S::Property);
                return bindPropertyOrMethodOrAccessor(node, S::Property | optional, kPropertyExcludes);
            }
            case Kind::PropertyAssignment:
            case Kind::ShorthandPropertyAssignment: return bindPropertyOrMethodOrAccessor(node, S::Property, kPropertyExcludes);
            case Kind::EnumMember: return bindPropertyOrMethodOrAccessor(node, S::EnumMember, S::EnumMemberExcludes);
            case Kind::CallSignature:
            case Kind::ConstructSignature:
            case Kind::IndexSignature: declareSymbolAndAddToSymbolTable(node, S::Signature, S::None); return;
            case Kind::MethodDeclaration:
            case Kind::MethodSignature:
                return bindPropertyOrMethodOrAccessor(node, S::Method | (hasQuestionToken(node) ? std::uint32_t(S::Optional) : 0u),
                                                      node->parent->is(Kind::ObjectLiteralExpression) ? std::uint32_t(S::Value)
                                                                                                      : std::uint32_t(S::MethodExcludes));
            case Kind::Constructor: declareSymbolAndAddToSymbolTable(node, S::Constructor, S::None); return;
            case Kind::GetAccessor: return bindPropertyOrMethodOrAccessor(node, S::GetAccessor, S::GetAccessorExcludes & ~S::Property);
            case Kind::SetAccessor: return bindPropertyOrMethodOrAccessor(node, S::SetAccessor, S::SetAccessorExcludes & ~S::Property);
            case Kind::FunctionDeclaration:
                checkStrictModeFunctionName(node);
                bindBlockScopedDeclaration(node, S::Function, S::FunctionExcludes);
                return;
            case Kind::FunctionType:
            case Kind::ConstructorType: return bindFunctionOrConstructorType(node);
            case Kind::TypeLiteral:
            case Kind::MappedType: bindAnonymousDeclaration(node, S::TypeLiteral, InternalSymbolName::Type); return;
            case Kind::ObjectLiteralExpression: bindAnonymousDeclaration(node, S::ObjectLiteral, InternalSymbolName::Object); return;
            case Kind::FunctionExpression:
            case Kind::ArrowFunction:
                node->flowNode = currentFlow_;
                checkStrictModeFunctionName(node);
                bindAnonymousDeclaration(node, S::Function, node->name ? node->name->text : InternalSymbolName::Function);
                return;
            case Kind::ClassExpression:
            case Kind::ClassDeclaration: return bindClassLikeDeclaration(node);
            case Kind::InterfaceDeclaration: bindBlockScopedDeclaration(node, S::Interface, S::InterfaceExcludes); return;
            case Kind::TypeAliasDeclaration:
                if (!isJSTypeAlias(node))  // bindDeferredJavaScriptNames does that
                    bindBlockScopedDeclaration(node, S::TypeAlias, S::TypeAliasExcludes);
                return;
            case Kind::EnumDeclaration:
                if (isEnumConst(node))
                    bindBlockScopedDeclaration(node, S::ConstEnum, S::ConstEnumExcludes);
                else
                    bindBlockScopedDeclaration(node, S::RegularEnum, S::RegularEnumExcludes);
                return;
            case Kind::ModuleDeclaration: return bindModuleDeclaration(node);
            case Kind::JsxAttributes: bindAnonymousDeclaration(node, S::ObjectLiteral, InternalSymbolName::JSXAttributes); return;
            case Kind::JsxAttribute: declareSymbolAndAddToSymbolTable(node, S::Property, kPropertyExcludes); return;
            case Kind::ImportEqualsDeclaration:
            case Kind::NamespaceImport:
            case Kind::ImportSpecifier:
            case Kind::ExportSpecifier: declareSymbolAndAddToSymbolTable(node, S::Alias, S::AliasExcludes); return;
            case Kind::ImportClause:
                if (node->name)
                    declareSymbolAndAddToSymbolTable(node, S::Alias, S::AliasExcludes);
                return;
            case Kind::NamespaceExportDeclaration: return bindNamespaceExportDeclaration(node);
            case Kind::ExportDeclaration: return bindExportDeclaration(node);
            case Kind::ExportAssignment: return bindExportAssignment(node);
            case Kind::SourceFile: return bindSourceFileIfExternalModule(node);
            case Kind::BinaryExpression:
                bindAssignmentDeclaration(node);
                if (isAssignmentOperator(node->token->kind) && isLeftHandSideExpression(node->expression))
                    checkStrictModeEvalOrArguments(node, node->expression);
                return;
            case Kind::CallExpression:
                if (js_)
                    bindAssignmentDeclaration(node);
                return;
            default: return;
        }
    }

    void bindTypeParameter(Node* node)
    {
        if (node->parent->is(Kind::InferType)) {
            // It belongs to the conditional type whose "extends" it is in.
            const Node* n = node->parent;
            while (n->parent && !(n->parent->is(Kind::ConditionalType) && n->parent->type == n))
                n = n->parent;
            if (n->parent)
                declareSymbol(localsOf(n->parent), nullptr, node, SymbolFlags::TypeParameter, SymbolFlags::TypeParameterExcludes);
            else
                bindAnonymousDeclaration(node, SymbolFlags::TypeParameter, getDeclarationName(node));
            return;
        }
        declareSymbolAndAddToSymbolTable(node, SymbolFlags::TypeParameter, SymbolFlags::TypeParameterExcludes);
    }

    void bindParameter(Node* node)
    {
        if (!(node->flags & NodeFlags::Ambient))
            checkStrictModeEvalOrArguments(node, node->name);
        if (isBindingPattern(node->name)) {
            const NodeList parameters = node->parent->list;
            const std::size_t index = std::size_t(std::find(parameters.begin(), parameters.end(), node) - parameters.begin());
            bindAnonymousDeclaration(node, SymbolFlags::FunctionScopedVariable, intern("__" + std::to_string(index)));
        } else {
            declareSymbolAndAddToSymbolTable(node, SymbolFlags::FunctionScopedVariable, SymbolFlags::ParameterExcludes);
        }
        // "constructor(private x)" declares a property too.
        if (isParameterPropertyDeclaration(node, node->parent)) {
            Symbol* cls = node->parent->parent->symbol;
            if (cls)
                declareSymbol(membersOf(cls), cls, node,
                              SymbolFlags::Property | (hasQuestionToken(node) ? std::uint32_t(SymbolFlags::Optional) : 0u), kPropertyExcludes);
        }
    }

    void bindVariableDeclarationOrBindingElement(Node* node)
    {
        checkStrictModeEvalOrArguments(node, node->name);
        if (!node->name || isBindingPattern(node->name))
            return;
        const Node* variable = node->is(Kind::BindingElement) ? node->parent->parent : node;
        if (js_ && isVariableDeclarationInitializedToRequire(variable) && !(getCombinedModifierFlags(node) & ModifierFlags::Export))
            // "const x = require('x')" is an import.
            declareSymbolAndAddToSymbolTable(node, SymbolFlags::Alias, SymbolFlags::AliasExcludes);
        else if (isBlockOrCatchScoped(node))
            bindBlockScopedDeclaration(node, SymbolFlags::BlockScopedVariable, SymbolFlags::BlockScopedVariableExcludes);
        else if (isPartOfParameterDeclaration(node))
            // "function f({ x }, x)" is an error, "var x; var x" is not.
            declareSymbolAndAddToSymbolTable(node, SymbolFlags::FunctionScopedVariable, SymbolFlags::ParameterExcludes);
        else
            declareSymbolAndAddToSymbolTable(node, SymbolFlags::FunctionScopedVariable, SymbolFlags::FunctionScopedVariableExcludes);
    }

    void bindPropertyOrMethodOrAccessor(Node* node, std::uint32_t flags, std::uint32_t excludes)
    {
        if (isObjectLiteralOrClassExpressionMethodOrAccessor(node))
            node->flowNode = currentFlow_;
        if (hasDynamicName(node))
            bindAnonymousDeclaration(node, flags, InternalSymbolName::Computed);
        else
            declareSymbolAndAddToSymbolTable(node, flags, excludes);
    }

    void bindFunctionOrConstructorType(Node* node)
    {
        // The symbols are those "{ (x: T): R }" would have: a type literal with one signature.
        Symbol* symbol = createSymbol(SymbolFlags::Signature, getDeclarationName(node));
        addDeclarationToSymbol(symbol, node, SymbolFlags::Signature);
        Symbol* typeLiteralSymbol = createSymbol(SymbolFlags::TypeLiteral, InternalSymbolName::Type);
        addDeclarationToSymbol(typeLiteralSymbol, node, SymbolFlags::TypeLiteral);
        membersOf(typeLiteralSymbol).set(symbol->escapedName, symbol);
    }

    void bindClassLikeDeclaration(Node* node)
    {
        if (node->name && !(node->flags & NodeFlags::Ambient))
            checkStrictModeEvalOrArguments(node->name, node->name);
        if (node->is(Kind::ClassDeclaration))
            bindBlockScopedDeclaration(node, SymbolFlags::Class, SymbolFlags::ClassExcludes);
        else
            bindAnonymousDeclaration(node, SymbolFlags::Class, node->name ? node->name->text : InternalSymbolName::Class);
        // Every class has a static "prototype" whose type is an instance of the class. It is no declaration, so that a class
        // cannot declare one of its own.
        Symbol* symbol = node->symbol;
        static const Atom prototype = intern("prototype");
        Symbol* prototypeSymbol = createSymbol(SymbolFlags::Property | SymbolFlags::Prototype, prototype);
        const Symbol* old = exportsOf(symbol).get(prototype);
        if (old && !old->declarations.empty())
            errorOnNode(old->declarations[0], Diagnostics::Duplicate_identifier_0, {"prototype"});
        exportsOf(symbol).set(prototype, prototypeSymbol);
        prototypeSymbol->parent = symbol;
    }

    // ---- modules ----

    /// In "declare module" and in a .d.ts file everything is exported, unless an export says what is.
    void setExportContextFlag(Node* node)
    {
        const Node* body = node->is(Kind::SourceFile) ? node : node->body;
        bool hasExportDeclarations = false;
        if (body && !body->is(Kind::ModuleDeclaration))
            for (const Node* statement : body->list)
                hasExportDeclarations =
                    hasExportDeclarations || statement->is(Kind::ExportDeclaration) || statement->is(Kind::ExportAssignment);
        if ((node->flags & NodeFlags::Ambient) && !hasExportDeclarations)
            node->flags |= NodeFlags::ExportContext;
        else
            node->flags &= ~std::uint32_t(NodeFlags::ExportContext);
    }

    void bindModuleDeclaration(Node* node)
    {
        setExportContextFlag(node);
        if (isAmbientModule(node)) {
            if (hasSyntacticModifier(node, ModifierFlags::Export))
                errorOnFirstToken(node, Diagnostics::export_modifier_cannot_be_applied_to_ambient_modules_and_module_augmentations_since_they_are_always_visible);
            const bool named = node->name->is(Kind::StringLiteral);
            const std::size_t stars = named ? starsIn(str(node->name->text)) : 0;
            // One of these for each set of attributes: a checker puts those with the same ones together.
            const bool hasAttributes = stars > 0 && node->type && !node->type->list.empty();
            if (isModuleAugmentationExternal(node)) {
                if (hasAttributes)
                    bindAnonymousDeclaration(node, SymbolFlags::ValueModule, getDeclarationName(node));
                else
                    declareModuleSymbol(node);
                return;
            }
            if (stars > 1)
                errorOnFirstToken(node->name, Diagnostics::Pattern_0_can_have_at_most_one_Asterisk_character, {std::string(str(node->name->text))});
            Symbol* symbol = hasAttributes ? bindAnonymousDeclaration(node, SymbolFlags::ValueModule, getDeclarationName(node))
                                           : declareSymbolAndAddToSymbolTable(node, SymbolFlags::ValueModule, SymbolFlags::ValueModuleExcludes);
            if (stars == 1)
                file_.patternAmbientModules.push_back(symbol);
            return;
        }
        const ModuleInstanceState state = declareModuleSymbol(node);
        if (state == ModuleInstanceState::NonInstantiated)
            return;
        // It is a module of const enums only when each of its declarations is, and nothing else is merged with it.
        Symbol* symbol = node->symbol;
        const bool first = instantiatedModules_.insert(symbol).second;
        symbol->constEnumOnlyModule = !(symbol->flags & (SymbolFlags::Function | SymbolFlags::Class | SymbolFlags::RegularEnum)) &&
                                      state == ModuleInstanceState::ConstEnumOnly && (first || symbol->constEnumOnlyModule);
        if (symbol->constEnumOnlyModule)
            symbol->flags |= SymbolFlags::ConstEnumOnlyModule;
        else
            symbol->flags &= ~std::uint32_t(SymbolFlags::ConstEnumOnlyModule);
    }
    ModuleInstanceState declareModuleSymbol(Node* node)
    {
        const ModuleInstanceState state = getModuleInstanceState(node);
        if (state != ModuleInstanceState::NonInstantiated)
            declareSymbolAndAddToSymbolTable(node, SymbolFlags::ValueModule, SymbolFlags::ValueModuleExcludes);
        else
            declareSymbolAndAddToSymbolTable(node, SymbolFlags::NamespaceModule, SymbolFlags::NamespaceModuleExcludes);
        return state;
    }

    void bindSourceFileIfExternalModule(Node* node)
    {
        setExportContextFlag(node);
        const bool json = isJsonSourceFile(&file_);
        if (!json && !isExternalOrCommonJsModule(&file_))
            return;
        Symbol* module = bindAnonymousDeclaration(
            node, SymbolFlags::ValueModule, intern(std::string("\"").append(removeFileExtension(file_.fileName)).append("\"")));
        if (json) {
            // The file is its own "export =".
            declareSymbol(exportsOf(module), module, node, SymbolFlags::Property, SymbolFlags::All);
            node->symbol = module;
        }
    }

    void bindNamespaceExportDeclaration(Node* node)
    {
        if (!node->modifiers.empty())
            errorOnNode(node, Diagnostics::Modifiers_cannot_appear_here);
        const Message* message = !node->parent->is(Kind::SourceFile) ? &Diagnostics::Global_module_exports_may_only_appear_at_top_level
                                 : !isExternalModule(&file_)         ? &Diagnostics::Global_module_exports_may_only_appear_in_module_files
                                 : !file_.isDeclarationFile ? &Diagnostics::Global_module_exports_may_only_appear_in_declaration_files
                                                            : nullptr;
        if (message) {
            errorOnNode(node, *message);
            return;
        }
        Symbol* module = file_.node->symbol;
        if (!module->globalExports)
            module->globalExports = arena_.make<SymbolTable>();
        declareSymbol(*module->globalExports, module, node, SymbolFlags::Alias, SymbolFlags::AliasExcludes);
    }

    void bindExportDeclaration(Node* node)
    {
        Symbol* module = container_->symbol;
        if (!module || !module->exports)
            // "export *" in something that is no module: the checker says so.
            bindAnonymousDeclaration(node, SymbolFlags::ExportStar, getDeclarationName(node));
        else if (!node->body)
            declareSymbol(*module->exports, module, node, SymbolFlags::ExportStar, SymbolFlags::None);
        else if (node->body->is(Kind::NamespaceExport))
            declareSymbol(*module->exports, module, node->body, SymbolFlags::Alias, SymbolFlags::AliasExcludes);
    }

    void bindExportAssignment(Node* node)
    {
        Symbol* module = container_->symbol;
        if (!module || !module->exports) {
            bindAnonymousDeclaration(node, SymbolFlags::Value, getDeclarationName(node));
            return;
        }
        // "export default x" and "export = x" name something else, or are the value of an expression.
        const std::uint32_t flags = isAliasableExpression(node->expression) ? SymbolFlags::Alias : SymbolFlags::Property;
        Symbol* symbol = declareSymbol(*module->exports, module, node, flags, SymbolFlags::All);
        if (node->token)
            setValueDeclaration(symbol, node);
    }

    // ------------------------------------------------------------------ assignments that declare ---

    /// Whether a JavaScript file is a CommonJS module: it exports something as Node's modules do, or calls "require".
    void findCommonJsModuleIndicator()
    {
        const Node* external = file_.externalModuleIndicator;
        if (file_.commonJsModuleIndicator || (external && external != file_.node))
            return;
        PoolVector<Node*> stack{file_.node};
        PoolVector<Node*> children;
        while (!stack.empty()) {
            Node* node = stack.back();
            stack.pop_back();
            switch (node->is(Kind::BinaryExpression) || node->is(Kind::CallExpression) ? getAssignmentDeclarationKind(node)
                                                                                      : AssignmentDeclarationKind::None) {
                case AssignmentDeclarationKind::ExportsProperty:
                case AssignmentDeclarationKind::ModuleExports:
                case AssignmentDeclarationKind::ObjectDefinePropertyExports: file_.commonJsModuleIndicator = node; return;
                default:
                    if (isRequireCall(node, false)) {
                        file_.commonJsModuleIndicator = node;
                        return;
                    }
            }
            children.clear();
            forEachChild(node, [&children](Node* child) {
                children.push_back(child);
                return false;
            });
            stack.insert(stack.end(), children.rbegin(), children.rend());
        }
    }
    /// (In a file with "import" or "export" the names "module" and "exports" mean nothing.)
    bool isCommonJsModule() const
    {
        return file_.commonJsModuleIndicator && (!file_.externalModuleIndicator || file_.externalModuleIndicator == file_.node);
    }

    void bindAssignmentDeclaration(Node* node)
    {
        switch (getAssignmentDeclarationKind(node)) {
            case AssignmentDeclarationKind::ModuleExports:
                if (isCommonJsModule()) {
                    Symbol* module = file_.node->symbol;
                    const std::uint32_t flags =
                        isAliasableExpression(node->initializer)
                            ? std::uint32_t(SymbolFlags::Alias)
                            : SymbolFlags::Property | SymbolFlags::ExportValue;
                    setValueDeclaration(declareSymbol(exportsOf(module), module, node, flags | SymbolFlags::Assignment, SymbolFlags::None),
                                        node);
                }
                return;
            case AssignmentDeclarationKind::ExportsProperty:
            case AssignmentDeclarationKind::ObjectDefinePropertyExports:
                if (isCommonJsModule()) {
                    Symbol* module = file_.node->symbol;
                    const bool alias = node->is(Kind::BinaryExpression) && isAliasableExpression(node->initializer);
                    declareSymbol(exportsOf(module), module, node,
                                  (alias ? std::uint32_t(SymbolFlags::Alias) : SymbolFlags::Property | SymbolFlags::ExportValue) |
                                      SymbolFlags::Assignment,
                                  SymbolFlags::None);
                }
                return;
            case AssignmentDeclarationKind::ThisProperty: return bindThisPropertyAssignment(node);
            case AssignmentDeclarationKind::Property:
            case AssignmentDeclarationKind::ObjectDefinePropertyValue:
                // What it adds to may be declared further down.
                expandoAssignments_.push_back({node, container_, blockScopeContainer_});
                return;
            default: return;
        }
    }

    /// "this.x = 1" in a member of a class or an object of a JavaScript file declares "x", unless the class does.
    void bindThisPropertyAssignment(Node* node)
    {
        if (node->expression->is(Kind::PropertyAccessExpression) && node->expression->name->is(Kind::PrivateIdentifier))
            return;
        const Node* thisContainer = getThisContainer(node, false, false);
        if (!thisContainer || !thisContainer->parent ||  // (at the top level of a file)
            !(isClassLike(thisContainer->parent) || thisContainer->parent->is(Kind::ObjectLiteralExpression)))
            return;
        Symbol* cls = thisContainer->parent->symbol;
        if (!cls)
            return;
        SymbolTable& table = isStatic(thisContainer) ? exportsOf(cls) : membersOf(cls);
        const bool dynamic = hasDynamicName(node);
        // Where the checker looks for "this[key] = 1" of all members, the static ones and the others.
        if (dynamic)
            declareSymbol(exportsOf(cls), cls, node, SymbolFlags::Property, SymbolFlags::None, false, InternalSymbolName::Assignment);
        declareSymbol(table, cls, node, SymbolFlags::Property | (dynamic ? 0u : std::uint32_t(SymbolFlags::Assignment)), SymbolFlags::None,
                      true, dynamic ? InternalSymbolName::Computed : nullptr);
    }

    /// "f.x = 1", where "f" is a function, or in a JavaScript file also a class or a variable that starts as "{}".
    void bindDeferredExpandoAssignments()
    {
        for (const ExpandoAssignment& a : expandoAssignments_) {
            Node* target = a.node->is(Kind::CallExpression) ? a.node->list[0] : a.node->expression->expression;
            Symbol* symbol = lookupEntity(target, a.blockScopeContainer);
            if (!symbol)
                symbol = lookupEntity(target, a.container);
            symbol = getInitializerSymbol(symbol);
            if (!symbol)
                continue;
            // The checker finds those with a computed name in the declarations of the one symbol named "Assignment".
            const Atom internalName = hasDynamicName(a.node) ? InternalSymbolName::Assignment : nullptr;
            declareSymbol(exportsOf(symbol), symbol, a.node, SymbolFlags::Property | SymbolFlags::Assignment, SymbolFlags::None, false,
                          internalName);
        }
    }
    static Symbol* lookupName(Atom name, const Node* container)
    {
        if (container->locals)
            if (Symbol* local = container->locals->get(name))
                return local->exportSymbol ? local->exportSymbol : local;
        return container->symbol && container->symbol->exports ? container->symbol->exports->get(name) : nullptr;
    }
    static Symbol* lookupEntity(const Node* node, const Node* container)
    {
        if (node->is(Kind::Identifier))
            return lookupName(node->text, container);
        const Symbol* symbol = getInitializerSymbol(lookupEntity(node->expression, container));
        const Node* name = node->is(Kind::PropertyAccessExpression) ? node->name : skipParentheses(node->initializer);
        return symbol && symbol->exports ? symbol->exports->get(name->text) : nullptr;
    }
    /// The symbol of what a variable or a property was made as.
    static Symbol* getInitializerSymbol(Symbol* symbol)
    {
        const Node* declaration = symbol ? symbol->valueDeclaration : nullptr;
        if (!declaration)
            return nullptr;
        const bool js = isInJSFile(declaration);
        if (declaration->is(Kind::FunctionDeclaration) || (js && declaration->is(Kind::ClassDeclaration)))
            return symbol;
        const Node* initializer = nullptr;
        if ((declaration->is(Kind::VariableDeclaration) && (js || (declaration->parent->flags & NodeFlags::Const))) ||
            (js && declaration->is(Kind::BinaryExpression)))
            initializer = declaration->initializer;
        return isExpandoInitializer(initializer) ? initializer->symbol : static_cast<Symbol*>(nullptr);
    }

    // ------------------------------------------------------------------ strict mode ---

    const Message& getStrictModeIdentifierMessage(const Node* node) const
    {
        if (getContainingClass(node))
            return Diagnostics::Identifier_expected_0_is_a_reserved_word_in_strict_mode_Class_definitions_are_automatically_in_strict_mode;
        return isExternalModule(&file_)
                   ? Diagnostics::Identifier_expected_0_is_a_reserved_word_in_strict_mode_Modules_are_automatically_in_strict_mode
                   : Diagnostics::Identifier_expected_0_is_a_reserved_word_in_strict_mode;
    }
    void checkContextualIdentifier(const Node* node)
    {
        if (!file_.parseDiagnostics.empty() || (node->flags & NodeFlags::Ambient))
            return;
        const Kind keyword = stringToKeyword(str(node->text));
        if (keyword == Kind::Identifier || isIdentifierName(node))
            return;
        if (node->parent->is(Kind::TypeParameter) && (node->parent->flags & NodeFlags::Reparsed))
            return;  // the name of a "@template" tag
        if (keyword >= Kind::FirstFutureReservedWord && keyword <= Kind::LastFutureReservedWord) {
            errorOnNode(node, getStrictModeIdentifierMessage(node), {declarationNameToString(node)});
        } else if (keyword == Kind::AwaitKeyword) {
            if (isExternalModule(&file_) && isInTopLevelContext(node))
                errorOnNode(node, Diagnostics::Identifier_expected_0_is_a_reserved_word_at_the_top_level_of_a_module,
                            {declarationNameToString(node)});
            else if (node->flags & NodeFlags::AwaitContext)
                errorOnNode(node, Diagnostics::Identifier_expected_0_is_a_reserved_word_that_cannot_be_used_here,
                            {declarationNameToString(node)});
        }
    }
    void checkPrivateIdentifier(const Node* node)
    {
        if (str(node->text) == "#constructor" && file_.parseDiagnostics.empty())
            errorOnNode(node, Diagnostics::constructor_is_a_reserved_word);
    }
    void checkStrictModeEvalOrArguments(const Node* contextNode, const Node* name)
    {
        if (!name || !name->is(Kind::Identifier))
            return;
        const std::string_view text = str(name->text);
        if (text != "eval" && text != "arguments")
            return;
        const Message& message =
            getContainingClass(contextNode)
                ? Diagnostics::Code_contained_in_a_class_is_evaluated_in_JavaScript_s_strict_mode_which_does_not_allow_this_use_of_0_For_more_information_see_https_Colon_Slash_Slashdeveloper_mozilla_org_Slashen_US_Slashdocs_SlashWeb_SlashJavaScript_SlashReference_SlashStrict_mode
            : isExternalModule(&file_) ? Diagnostics::Invalid_use_of_0_Modules_are_automatically_in_strict_mode
                                       : Diagnostics::Invalid_use_of_0_in_strict_mode;
        errorOnNode(name, message, {std::string(text)});
    }
    void checkStrictModeFunctionName(const Node* node)
    {
        if (!(node->flags & NodeFlags::Ambient))
            checkStrictModeEvalOrArguments(node, node->name);
    }

    // ------------------------------------------------------------------ the walk ---

    void bind(Node* node)
    {
        if (!node)
            return;
        bindWorker(node);
        // A token or a name has nothing in it.
        if (node->kind <= Kind::LastKeyword)
            return;
        const unsigned containerFlags = getContainerFlags(node);
        if (containerFlags == ContainerFlags::None)
            bindChildren(node);
        else
            bindContainer(node, containerFlags);
    }

    void bindWorker(Node* node)
    {
        switch (node->kind) {
            case Kind::Identifier:
                node->flowNode = currentFlow_;
                checkContextualIdentifier(node);
                return;
            case Kind::ThisKeyword:
            case Kind::SuperKeyword:
            case Kind::MetaProperty: node->flowNode = currentFlow_; return;
            case Kind::QualifiedName:
                if (isPartOfTypeQuery(node))
                    node->flowNode = currentFlow_;
                return;
            case Kind::PrivateIdentifier: checkPrivateIdentifier(node); return;
            case Kind::PropertyAccessExpression:
            case Kind::ElementAccessExpression:
                if (isNarrowableReference(node))
                    node->flowNode = currentFlow_;
                return;
            case Kind::CatchClause:
                if (node->name)
                    checkStrictModeEvalOrArguments(node, node->name->name);
                return;
            case Kind::DeleteExpression:
                if (node->expression->is(Kind::Identifier))
                    errorOnNode(node->expression, Diagnostics::delete_cannot_be_called_on_an_identifier_in_strict_mode);
                return;
            case Kind::PostfixUnaryExpression: checkStrictModeEvalOrArguments(node, node->expression); return;
            case Kind::PrefixUnaryExpression:
                if (node->op == Kind::PlusPlusToken || node->op == Kind::MinusMinusToken)
                    checkStrictModeEvalOrArguments(node, node->expression);
                return;
            case Kind::WithStatement:
                errorOnFirstToken(node, Diagnostics::with_statements_are_not_allowed_in_strict_mode);
                return;
            case Kind::LabeledStatement:
                if (isDeclarationStatement(node->body) || node->body->is(Kind::VariableStatement))
                    errorOnFirstToken(node->name, Diagnostics::A_label_is_not_allowed_here);
                return;
            default: bindDeclaration(node); return;
        }
    }

    void bindContainer(Node* node, unsigned containerFlags)
    {
        Node* const saveContainer = container_;
        Node* const saveBlockScopeContainer = blockScopeContainer_;
        if (containerFlags & ContainerFlags::IsContainer)
            container_ = blockScopeContainer_ = node;
        else if (containerFlags & ContainerFlags::IsBlockScopedContainer)
            blockScopeContainer_ = node;
        if (!(containerFlags & ContainerFlags::IsControlFlowContainer)) {
            bindChildren(node);
            container_ = saveContainer;
            blockScopeContainer_ = saveBlockScopeContainer;
            return;
        }

        FlowNode* const saveCurrentFlow = currentFlow_;
        FlowNode* const saveBreakTarget = currentBreakTarget_;
        FlowNode* const saveContinueTarget = currentContinueTarget_;
        FlowNode* const saveReturnTarget = currentReturnTarget_;
        FlowNode* const saveExceptionTarget = currentExceptionTarget_;
        ActiveLabel* const saveActiveLabelList = activeLabelList_;
        const bool saveHasExplicitReturn = hasExplicitReturn_;
        const bool isImmediatelyInvoked =
            ((containerFlags & ContainerFlags::IsFunctionExpression) && !hasSyntacticModifier(node, ModifierFlags::Async) &&
             !isGeneratorFunction(node) && getImmediatelyInvokedFunctionExpression(node)) ||
            node->is(Kind::ClassStaticBlockDeclaration);
        // A function that is called where it stands is a part of the flow around it: a "return" in it is as a "break".
        if (!isImmediatelyInvoked) {
            currentFlow_ = newFlowNode(FlowFlags::Start);
            if (containerFlags & (ContainerFlags::IsFunctionExpression | ContainerFlags::IsObjectLiteralOrClassExpressionMethodOrAccessor))
                currentFlow_->node = node;
        }
        // Where the returns of a constructor meet, the checks of property initialization start.
        const bool jsFunction = isInJSFile(node) && (node->is(Kind::FunctionDeclaration) || node->is(Kind::FunctionExpression));
        currentReturnTarget_ =
            isImmediatelyInvoked || node->is(Kind::Constructor) || jsFunction ? newFlowNode(FlowFlags::BranchLabel) : nullptr;
        currentExceptionTarget_ = nullptr;
        currentBreakTarget_ = nullptr;
        currentContinueTarget_ = nullptr;
        activeLabelList_ = nullptr;
        hasExplicitReturn_ = false;
        bindChildren(node);
        if (!(currentFlow_->flags & FlowFlags::Unreachable) && (containerFlags & ContainerFlags::IsFunctionLike) &&
            nodeIsPresent(node->body)) {
            node->flags |= NodeFlags::HasImplicitReturn;
            if (hasExplicitReturn_)
                node->flags |= NodeFlags::HasExplicitReturn;
            ext(node).endFlowNode = currentFlow_;
        }
        if (node->is(Kind::SourceFile))
            ext(node).endFlowNode = currentFlow_;
        else if (isAmbientModule(node))
            bindTypesBesideExportEquals(node->symbol);
        if (currentReturnTarget_) {
            addAntecedent(currentReturnTarget_, currentFlow_);
            currentFlow_ = finishFlowLabel(currentReturnTarget_);
            if (node->is(Kind::Constructor) || node->is(Kind::ClassStaticBlockDeclaration) || jsFunction)
                ext(node).returnFlowNode = currentFlow_;
        }
        if (!isImmediatelyInvoked)
            currentFlow_ = saveCurrentFlow;
        currentBreakTarget_ = saveBreakTarget;
        currentContinueTarget_ = saveContinueTarget;
        currentReturnTarget_ = saveReturnTarget;
        currentExceptionTarget_ = saveExceptionTarget;
        activeLabelList_ = saveActiveLabelList;
        hasExplicitReturn_ = saveHasExplicitReturn;
        container_ = saveContainer;
        blockScopeContainer_ = saveBlockScopeContainer;
    }

    void bindEach(NodeList list)
    {
        for (Node* node : list)
            bind(node);
    }
    /// Functions first: they can be called above the place where they are written.
    void bindEachFunctionsFirst(NodeList list)
    {
        for (Node* node : list)
            if (node->is(Kind::FunctionDeclaration))
                bind(node);
        for (Node* node : list)
            if (!node->is(Kind::FunctionDeclaration))
                bind(node);
    }
    void bindEachChild(Node* node)
    {
        forEachChild(node, [this](Node* child) {
            bind(child);
            return false;
        });
    }

    void bindChildren(Node* node)
    {
        // Few nodes can be in the pattern of a destructuring assignment; those set it again.
        const bool saveInAssignmentPattern = inAssignmentPattern_;
        inAssignmentPattern_ = false;
        bindChildrenWorker(node, saveInAssignmentPattern);
        inAssignmentPattern_ = saveInAssignmentPattern;
    }
    void bindChildrenWorker(Node* node, bool inAssignmentPattern)
    {
        if (currentFlow_ == unreachableFlow_) {
            if (isPotentiallyExecutableNode(node))
                node->flags |= NodeFlags::Unreachable;
            return bindEachChild(node);
        }
        if (node->kind >= Kind::FirstStatement && node->kind <= Kind::LastStatement)
            node->flowNode = currentFlow_;
        switch (node->kind) {
            case Kind::WhileStatement: return bindWhileStatement(node);
            case Kind::DoStatement: return bindDoStatement(node);
            case Kind::ForStatement: return bindForStatement(node);
            case Kind::ForInStatement:
            case Kind::ForOfStatement: return bindForInOrForOfStatement(node);
            case Kind::IfStatement: return bindIfStatement(node);
            case Kind::ReturnStatement:
            case Kind::ThrowStatement: return bindReturnOrThrow(node);
            case Kind::BreakStatement:
            case Kind::ContinueStatement: return bindBreakOrContinueStatement(node);
            case Kind::TryStatement: return bindTryStatement(node);
            case Kind::SwitchStatement: return bindSwitchStatement(node);
            case Kind::CaseBlock: return bindCaseBlock(node);
            case Kind::CaseClause: return bindCaseClause(node);
            case Kind::ExpressionStatement:
                bind(node->expression);
                maybeBindExpressionFlowIfCall(node->expression);
                return;
            case Kind::LabeledStatement: return bindLabeledStatement(node);
            case Kind::PrefixUnaryExpression: return bindPrefixUnaryExpressionFlow(node);
            case Kind::PostfixUnaryExpression:
                bindEachChild(node);
                if (node->op == Kind::PlusPlusToken || node->op == Kind::MinusMinusToken)
                    bindAssignmentTargetFlow(node->expression);
                return;
            case Kind::BinaryExpression:
                if (isDestructuringAssignment(node)) {
                    inAssignmentPattern_ = inAssignmentPattern;
                    return bindDestructuringAssignmentFlow(node);
                }
                return bindBinaryExpressionFlow(node);
            case Kind::DeleteExpression:
                bindEachChild(node);
                if (node->expression->is(Kind::PropertyAccessExpression))
                    bindAssignmentTargetFlow(node->expression);
                return;
            case Kind::ConditionalExpression: return bindConditionalExpressionFlow(node);
            case Kind::VariableDeclaration:
                bindEachChild(node);
                if (node->initializer || isForInOrOfStatement(node->parent->parent))
                    bindInitializedVariableFlow(node);
                return;
            case Kind::PropertyAccessExpression:
            case Kind::ElementAccessExpression:
            case Kind::NonNullExpression:
                if (isOptionalChain(node))
                    return bindOptionalChainFlow(node);
                return bindEachChild(node);
            case Kind::CallExpression: return bindCallExpressionFlow(node);
            case Kind::SourceFile:
                bindEachFunctionsFirst(node->list);
                return bind(node->token);
            case Kind::Block:
            case Kind::ModuleBlock: return bindEachFunctionsFirst(node->list);
            case Kind::BindingElement:
                // The default value is evaluated before what is in the pattern gets a value.
                bind(node->token);
                bind(node->expression);
                bindInitializer(node->initializer);
                return bind(node->name);
            case Kind::Parameter:
                bindEach(node->modifiers);
                bind(node->token);
                bind(node->body);
                bind(node->type);
                bindInitializer(node->initializer);
                return bind(node->name);
            case Kind::ObjectLiteralExpression:
            case Kind::ArrayLiteralExpression:
            case Kind::PropertyAssignment:
            case Kind::SpreadElement: inAssignmentPattern_ = inAssignmentPattern; return bindEachChild(node);
            default: return bindEachChild(node);
        }
    }

    // ------------------------------------------------------------------ flow nodes ---

    FlowNode* newFlowNode(std::uint32_t flags)
    {
        FlowNode* flow = arena_.make<FlowNode>();
        flow->flags = flags;
        flow->id = std::uint32_t(file_.flows.size());
        file_.flows.push_back(flow);
        return flow;
    }
    FlowNode* createFlowNode(std::uint32_t flags, Node* node, FlowNode* antecedent)
    {
        FlowNode* flow = newFlowNode(flags);
        flow->node = node;
        flow->antecedent = antecedent;
        return flow;
    }
    FlowNode* createBranchLabel() { return newFlowNode(FlowFlags::BranchLabel); }
    FlowNode* createLoopLabel() { return newFlowNode(FlowFlags::LoopLabel); }
    /// "target" as if only "antecedents" led to it, until "antecedent" is passed.
    FlowNode* createReduceLabel(FlowNode* target, FlowList* antecedents, FlowNode* antecedent)
    {
        FlowNode* flow = createFlowNode(FlowFlags::ReduceLabel, nullptr, antecedent);
        flow->target = target;
        flow->antecedents = antecedents;
        return flow;
    }
    static void setFlowNodeReferenced(FlowNode* flow)
    {
        // Referenced once: "Referenced"; more than once: "Shared", and worth a cache.
        flow->flags |= flow->flags & FlowFlags::Referenced ? FlowFlags::Shared : FlowFlags::Referenced;
    }
    void addAntecedent(FlowNode* label, FlowNode* antecedent)
    {
        if (antecedent->flags & FlowFlags::Unreachable)
            return;
        FlowList** last = &label->antecedents;
        for (; *last; last = &(*last)->next)
            if ((*last)->flow == antecedent)
                return;
        *last = arena_.make<FlowList>();
        (*last)->flow = antecedent;
        setFlowNodeReferenced(antecedent);
    }
    FlowNode* finishFlowLabel(FlowNode* label)
    {
        if (!label->antecedents)
            return unreachableFlow_;
        return label->antecedents->next ? label : label->antecedents->flow;
    }
    /// The flow where "expression" is true, or false.
    FlowNode* createFlowCondition(std::uint32_t flags, FlowNode* antecedent, Node* expression)
    {
        if (antecedent->flags & FlowFlags::Unreachable)
            return antecedent;
        if (!expression)
            return flags & FlowFlags::TrueCondition ? antecedent : unreachableFlow_;
        if ((expression->is(Kind::TrueKeyword) ? (flags & FlowFlags::FalseCondition) != 0
                                               : expression->is(Kind::FalseKeyword) && (flags & FlowFlags::TrueCondition)) &&
            !isExpressionOfOptionalChainRoot(expression) && !isNullishCoalesce(expression->parent))
            return unreachableFlow_;
        if (!isNarrowingExpression(expression))
            return antecedent;
        setFlowNodeReferenced(antecedent);
        return createFlowNode(flags, expression, antecedent);
    }
    FlowNode* createFlowSwitchClause(FlowNode* antecedent, Node* switchStatement, std::size_t clauseStart, std::size_t clauseEnd)
    {
        setFlowNodeReferenced(antecedent);
        FlowNode* flow = createFlowNode(FlowFlags::SwitchClause, switchStatement, antecedent);
        flow->clauseStart = std::uint32_t(clauseStart);
        flow->clauseEnd = std::uint32_t(clauseEnd);
        return flow;
    }
    /// An assignment, a call or a change of an array. An exception may be thrown right after it.
    FlowNode* createFlowMutation(std::uint32_t flags, FlowNode* antecedent, Node* node)
    {
        setFlowNodeReferenced(antecedent);
        hasFlowEffects_ = true;
        FlowNode* flow = createFlowNode(flags, node, antecedent);
        if (currentExceptionTarget_)
            addAntecedent(currentExceptionTarget_, flow);
        return flow;
    }
    FlowNode* createFlowCall(FlowNode* antecedent, Node* node)
    {
        setFlowNodeReferenced(antecedent);
        hasFlowEffects_ = true;
        return createFlowNode(FlowFlags::Call, node, antecedent);
    }

    // ------------------------------------------------------------------ flow of statements ---

    void bindWithTargets(Node* node, FlowNode* trueTarget, FlowNode* falseTarget, void (Binder::*action)(Node*))
    {
        FlowNode* const saveTrueTarget = currentTrueTarget_;
        FlowNode* const saveFalseTarget = currentFalseTarget_;
        currentTrueTarget_ = trueTarget;
        currentFalseTarget_ = falseTarget;
        (this->*action)(node);
        currentTrueTarget_ = saveTrueTarget;
        currentFalseTarget_ = saveFalseTarget;
    }
    void addConditions(Node* node, FlowNode* trueTarget, FlowNode* falseTarget)
    {
        addAntecedent(trueTarget, createFlowCondition(FlowFlags::TrueCondition, currentFlow_, node));
        addAntecedent(falseTarget, createFlowCondition(FlowFlags::FalseCondition, currentFlow_, node));
    }
    void bindCondition(Node* node, FlowNode* trueTarget, FlowNode* falseTarget)
    {
        bindWithTargets(node, trueTarget, falseTarget, &Binder::bind);
        // (A logical expression and a chain have led to the targets themselves.)
        if (!node || (!isLogicalAssignment(node) && !isLogicalExpression(node) &&
                      !(isOptionalChain(node) && isOutermostOptionalChain(node))))
            addConditions(node, trueTarget, falseTarget);
    }
    void bindIterativeStatement(Node* node, FlowNode* breakTarget, FlowNode* continueTarget)
    {
        FlowNode* const saveBreakTarget = currentBreakTarget_;
        FlowNode* const saveContinueTarget = currentContinueTarget_;
        currentBreakTarget_ = breakTarget;
        currentContinueTarget_ = continueTarget;
        bind(node);
        currentBreakTarget_ = saveBreakTarget;
        currentContinueTarget_ = saveContinueTarget;
    }
    /// The labels right before a loop are what "continue" may name.
    FlowNode* setContinueTarget(const Node* node, FlowNode* target)
    {
        for (ActiveLabel* label = activeLabelList_; label && node->parent->is(Kind::LabeledStatement); label = label->next) {
            label->continueTarget = target;
            node = node->parent;
        }
        return target;
    }

    void bindWhileStatement(Node* node)
    {
        FlowNode* preWhileLabel = setContinueTarget(node, createLoopLabel());
        FlowNode* preBodyLabel = createBranchLabel();
        FlowNode* postWhileLabel = createBranchLabel();
        addAntecedent(preWhileLabel, currentFlow_);
        currentFlow_ = preWhileLabel;
        bindCondition(node->expression, preBodyLabel, postWhileLabel);
        currentFlow_ = finishFlowLabel(preBodyLabel);
        bindIterativeStatement(node->body, postWhileLabel, preWhileLabel);
        addAntecedent(preWhileLabel, currentFlow_);
        currentFlow_ = finishFlowLabel(postWhileLabel);
    }
    void bindDoStatement(Node* node)
    {
        FlowNode* preDoLabel = createLoopLabel();
        FlowNode* preConditionLabel = setContinueTarget(node, createBranchLabel());
        FlowNode* postDoLabel = createBranchLabel();
        addAntecedent(preDoLabel, currentFlow_);
        currentFlow_ = preDoLabel;
        bindIterativeStatement(node->body, postDoLabel, preConditionLabel);
        addAntecedent(preConditionLabel, currentFlow_);
        currentFlow_ = finishFlowLabel(preConditionLabel);
        bindCondition(node->expression, preDoLabel, postDoLabel);
        currentFlow_ = finishFlowLabel(postDoLabel);
    }
    void bindForStatement(Node* node)
    {
        // (TypeScript lets "continue label" skip the incrementor, and so its types say.)
        bind(node->initializer);
        if (currentFlow_->flags & FlowFlags::Unreachable) {
            // The initializer throws. A loop label would have only the way back from its own end: a circle.
            bind(node->expression);
            bind(node->body);
            bind(node->type);
            return;
        }
        FlowNode* preLoopLabel = setContinueTarget(node, createLoopLabel());
        FlowNode* preBodyLabel = createBranchLabel();
        FlowNode* preIncrementorLabel = createBranchLabel();
        FlowNode* postLoopLabel = createBranchLabel();
        addAntecedent(preLoopLabel, currentFlow_);
        currentFlow_ = preLoopLabel;
        bindCondition(node->expression, preBodyLabel, postLoopLabel);
        currentFlow_ = finishFlowLabel(preBodyLabel);
        bindIterativeStatement(node->body, postLoopLabel, preIncrementorLabel);
        addAntecedent(preIncrementorLabel, currentFlow_);
        currentFlow_ = finishFlowLabel(preIncrementorLabel);
        bind(node->type);
        addAntecedent(preLoopLabel, currentFlow_);
        currentFlow_ = finishFlowLabel(postLoopLabel);
    }
    void bindForInOrForOfStatement(Node* node)
    {
        bind(node->expression);
        if (currentFlow_->flags & FlowFlags::Unreachable) {
            // (As in a "for" statement.)
            bind(node->initializer);
            bind(node->body);
            return;
        }
        FlowNode* preLoopLabel = setContinueTarget(node, createLoopLabel());
        FlowNode* postLoopLabel = createBranchLabel();
        addAntecedent(preLoopLabel, currentFlow_);
        currentFlow_ = preLoopLabel;
        bind(node->token);
        addAntecedent(postLoopLabel, currentFlow_);
        bind(node->initializer);
        if (!node->initializer->is(Kind::VariableDeclarationList))
            bindAssignmentTargetFlow(node->initializer);
        bindIterativeStatement(node->body, postLoopLabel, preLoopLabel);
        addAntecedent(preLoopLabel, currentFlow_);
        currentFlow_ = finishFlowLabel(postLoopLabel);
    }
    void bindIfStatement(Node* node)
    {
        FlowNode* thenLabel = createBranchLabel();
        FlowNode* elseLabel = createBranchLabel();
        FlowNode* postIfLabel = createBranchLabel();
        bindCondition(node->expression, thenLabel, elseLabel);
        currentFlow_ = finishFlowLabel(thenLabel);
        bind(node->body);
        addAntecedent(postIfLabel, currentFlow_);
        currentFlow_ = finishFlowLabel(elseLabel);
        bind(node->initializer);
        addAntecedent(postIfLabel, currentFlow_);
        currentFlow_ = finishFlowLabel(postIfLabel);
    }
    void bindReturnOrThrow(Node* node)
    {
        bind(node->expression);
        if (node->is(Kind::ReturnStatement)) {
            hasExplicitReturn_ = true;
            if (currentReturnTarget_)
                addAntecedent(currentReturnTarget_, currentFlow_);
        }
        currentFlow_ = unreachableFlow_;
        hasFlowEffects_ = true;
    }
    void bindBreakOrContinueStatement(Node* node)
    {
        const bool isBreak = node->is(Kind::BreakStatement);
        FlowNode* target = isBreak ? currentBreakTarget_ : currentContinueTarget_;
        if (node->name) {
            bind(node->name);
            ActiveLabel* label = activeLabelList_;
            while (label && label->name != node->name->text)
                label = label->next;
            if (!label)
                return;
            label->referenced = true;
            target = isBreak ? label->breakTarget : label->continueTarget;
        }
        if (target) {
            addAntecedent(target, currentFlow_);
            currentFlow_ = unreachableFlow_;
            hasFlowEffects_ = true;
        }
    }
    /// A copy of "head" with "tail" behind it.
    FlowList* combineFlowLists(const FlowList* head, FlowList* tail)
    {
        FlowList* result = nullptr;
        FlowList** last = &result;
        for (; head; head = head->next) {
            *last = arena_.make<FlowList>();
            (*last)->flow = head->flow;
            last = &(*last)->next;
        }
        *last = tail;
        return result;
    }
    void bindTryStatement(Node* node)
    {
        // The "finally" block is entered from the normal end of the "try" and "catch" blocks, from any place in them that may
        // throw, and from their "return"s; after it each of the three goes on where it was going. So the graph has one node
        // for all that lead in, and one "ReduceLabel" for each way out, which leaves only what belongs to it.
        FlowNode* const saveReturnTarget = currentReturnTarget_;
        FlowNode* const saveExceptionTarget = currentExceptionTarget_;
        FlowNode* normalExitLabel = createBranchLabel();
        FlowNode* returnLabel = createBranchLabel();
        FlowNode* exceptionLabel = createBranchLabel();
        Node* const catchClause = node->initializer;
        Node* const finallyBlock = node->expression;
        if (finallyBlock)
            currentReturnTarget_ = returnLabel;
        addAntecedent(exceptionLabel, currentFlow_);
        currentExceptionTarget_ = exceptionLabel;
        bind(node->body);
        addAntecedent(normalExitLabel, currentFlow_);
        if (catchClause) {
            currentFlow_ = finishFlowLabel(exceptionLabel);
            // What the "catch" block throws goes to the "finally" block, and with it the start of the "catch" block itself.
            exceptionLabel = createBranchLabel();
            addAntecedent(exceptionLabel, currentFlow_);
            currentExceptionTarget_ = exceptionLabel;
            bind(catchClause);
            addAntecedent(normalExitLabel, currentFlow_);
        }
        currentReturnTarget_ = saveReturnTarget;
        currentExceptionTarget_ = saveExceptionTarget;
        if (!finallyBlock) {
            currentFlow_ = finishFlowLabel(normalExitLabel);
            return;
        }
        FlowNode* finallyLabel = createBranchLabel();
        finallyLabel->antecedents =
            combineFlowLists(normalExitLabel->antecedents, combineFlowLists(exceptionLabel->antecedents, returnLabel->antecedents));
        currentFlow_ = finallyLabel;
        bind(finallyBlock);
        if (currentFlow_->flags & FlowFlags::Unreachable) {
            currentFlow_ = unreachableFlow_;
            return;
        }
        if (currentReturnTarget_ && returnLabel->antecedents)
            addAntecedent(currentReturnTarget_, createReduceLabel(finallyLabel, returnLabel->antecedents, currentFlow_));
        if (currentExceptionTarget_ && exceptionLabel->antecedents)
            addAntecedent(currentExceptionTarget_, createReduceLabel(finallyLabel, exceptionLabel->antecedents, currentFlow_));
        currentFlow_ = normalExitLabel->antecedents ? createReduceLabel(finallyLabel, normalExitLabel->antecedents, currentFlow_)
                                                    : unreachableFlow_;
    }
    void bindSwitchStatement(Node* node)
    {
        FlowNode* postSwitchLabel = createBranchLabel();
        bind(node->expression);
        FlowNode* const saveBreakTarget = currentBreakTarget_;
        FlowNode* const savePreSwitchCaseFlow = preSwitchCaseFlow_;
        currentBreakTarget_ = postSwitchLabel;
        preSwitchCaseFlow_ = currentFlow_;
        bind(node->body);
        addAntecedent(postSwitchLabel, currentFlow_);
        const NodeList clauses = node->body->list;
        if (std::none_of(clauses.begin(), clauses.end(), [](const Node* c) { return c->is(Kind::DefaultClause); }))
            // "No clause was taken": an empty range of them.
            addAntecedent(postSwitchLabel, createFlowSwitchClause(preSwitchCaseFlow_, node, 0, 0));
        currentBreakTarget_ = saveBreakTarget;
        preSwitchCaseFlow_ = savePreSwitchCaseFlow;
        currentFlow_ = finishFlowLabel(postSwitchLabel);
    }
    void bindCaseBlock(Node* node)
    {
        const NodeList clauses = node->list;
        const Node* expression = node->parent->expression;
        const bool isNarrowingSwitch = expression->is(Kind::TrueKeyword) || isNarrowingExpression(expression);
        FlowNode* fallthroughFlow = unreachableFlow_;
        for (std::size_t i = 0; i < clauses.size(); ++i) {
            const std::size_t clauseStart = i;
            // Clauses with nothing in them go with the next one.
            while (clauses[i]->list.empty() && i + 1 < clauses.size()) {
                if (fallthroughFlow == unreachableFlow_)
                    currentFlow_ = preSwitchCaseFlow_;
                bind(clauses[i]);
                ++i;
            }
            FlowNode* preCaseLabel = createBranchLabel();
            addAntecedent(preCaseLabel, isNarrowingSwitch ? createFlowSwitchClause(preSwitchCaseFlow_, node->parent, clauseStart, i + 1)
                                                          : preSwitchCaseFlow_);
            addAntecedent(preCaseLabel, fallthroughFlow);
            currentFlow_ = finishFlowLabel(preCaseLabel);
            bind(clauses[i]);
            fallthroughFlow = currentFlow_;
            if (!(currentFlow_->flags & FlowFlags::Unreachable) && i + 1 != clauses.size() && isTrue(options_.noFallthroughCasesInSwitch))
                ext(clauses[i]).fallthroughFlowNode = currentFlow_;
        }
    }
    void bindCaseClause(Node* node)
    {
        FlowNode* const saveCurrentFlow = currentFlow_;
        currentFlow_ = preSwitchCaseFlow_;
        bind(node->expression);
        currentFlow_ = saveCurrentFlow;
        bindEach(node->list);
    }
    void bindLabeledStatement(Node* node)
    {
        FlowNode* postStatementLabel = createBranchLabel();
        ActiveLabel label{activeLabelList_, node->name->text, postStatementLabel, nullptr, false};
        activeLabelList_ = &label;
        bind(node->name);
        bind(node->body);
        activeLabelList_ = label.next;
        // (The checker reports it, as it does with statements.)
        if (!label.referenced)
            node->name->flags |= NodeFlags::Unreachable;
        addAntecedent(postStatementLabel, currentFlow_);
        currentFlow_ = finishFlowLabel(postStatementLabel);
    }
    /// A call that is a statement may assert something, or never return. Only the checker can tell.
    void maybeBindExpressionFlowIfCall(Node* node)
    {
        if (node->is(Kind::CallExpression) && !node->expression->is(Kind::SuperKeyword) && isDottedName(node->expression))
            currentFlow_ = createFlowCall(currentFlow_, node);
    }

    // ------------------------------------------------------------------ flow of expressions ---

    void bindDestructuringTargetFlow(Node* node)
    {
        bindAssignmentTargetFlow(node->is(Kind::BinaryExpression) && node->token->is(Kind::EqualsToken) ? node->expression : node);
    }
    void bindAssignmentTargetFlow(Node* node)
    {
        if (isNarrowableReference(node)) {
            currentFlow_ = createFlowMutation(FlowFlags::Assignment, currentFlow_, node);
        } else if (node->is(Kind::ArrayLiteralExpression)) {
            for (Node* e : node->list)
                if (e->is(Kind::SpreadElement))
                    bindAssignmentTargetFlow(e->expression);
                else
                    bindDestructuringTargetFlow(e);
        } else if (node->is(Kind::ObjectLiteralExpression)) {
            for (Node* p : node->list)
                if (p->is(Kind::PropertyAssignment))
                    bindDestructuringTargetFlow(p->initializer);
                else if (p->is(Kind::ShorthandPropertyAssignment))
                    bindAssignmentTargetFlow(p->name);
                else if (p->is(Kind::SpreadAssignment))
                    bindAssignmentTargetFlow(p->expression);
        }
    }
    void bindDestructuringAssignmentFlow(Node* node)
    {
        if (inAssignmentPattern_) {
            // Inside a pattern it is a default value, and that is evaluated first.
            inAssignmentPattern_ = false;
            bind(node->token);
            bind(node->initializer);
            inAssignmentPattern_ = true;
            bind(node->expression);
            bind(node->type);
        } else {
            inAssignmentPattern_ = true;
            bind(node->expression);
            bind(node->type);
            inAssignmentPattern_ = false;
            bind(node->token);
            bind(node->initializer);
        }
        bindAssignmentTargetFlow(node->expression);
    }

    /// Runs "action" where the results of a logical expression meet again. The label is needed only when something in it changed
    /// the flow.
    void bindTopLevelLogical(Node* node, void (Binder::*action)(Node*, FlowNode*, FlowNode*))
    {
        FlowNode* postExpressionLabel = createBranchLabel();
        FlowNode* const saveCurrentFlow = currentFlow_;
        const bool saveHasFlowEffects = hasFlowEffects_;
        hasFlowEffects_ = false;
        (this->*action)(node, postExpressionLabel, postExpressionLabel);
        currentFlow_ = hasFlowEffects_ ? finishFlowLabel(postExpressionLabel) : saveCurrentFlow;
        hasFlowEffects_ = hasFlowEffects_ || saveHasFlowEffects;
    }
    void bindLogicalLikeExpression(Node* node, FlowNode* trueTarget, FlowNode* falseTarget)
    {
        FlowNode* preRightLabel = createBranchLabel();
        const Kind op = node->token->kind;
        if (op == Kind::AmpersandAmpersandToken || op == Kind::AmpersandAmpersandEqualsToken)
            bindCondition(node->expression, preRightLabel, falseTarget);
        else
            bindCondition(node->expression, trueTarget, preRightLabel);
        currentFlow_ = finishFlowLabel(preRightLabel);
        bind(node->token);
        if (isLogicalOrCoalescingAssignmentOperator(op)) {
            bindWithTargets(node->initializer, trueTarget, falseTarget, &Binder::bind);
            bindAssignmentTargetFlow(node->expression);
            addConditions(node, trueTarget, falseTarget);
        } else {
            bindCondition(node->initializer, trueTarget, falseTarget);
        }
    }
    void bindPrefixUnaryExpressionFlow(Node* node)
    {
        if (node->op == Kind::ExclamationToken) {
            std::swap(currentTrueTarget_, currentFalseTarget_);
            bindEachChild(node);
            std::swap(currentTrueTarget_, currentFalseTarget_);
            return;
        }
        bindEachChild(node);
        if (node->op == Kind::PlusPlusToken || node->op == Kind::MinusMinusToken)
            bindAssignmentTargetFlow(node->expression);
    }

    static bool isLogicalOperator(Kind op) { return isLogicalOrCoalescingBinaryOperator(op) || isLogicalOrCoalescingAssignmentOperator(op); }
    void bindBinaryExpressionFlow(Node* node)
    {
        if (isLogicalOperator(node->token->kind)) {
            if (isTopLevelLogicalExpression(node))
                bindTopLevelLogical(node, &Binder::bindLogicalLikeExpression);
            else
                bindLogicalLikeExpression(node, currentTrueTarget_, currentFalseTarget_);
            return;
        }
        // "a + b + c + ..." may go on for thousands of operands, each in the left side of the next: no recursion for these.
        PoolVector<Node*> chain{node};
        Node* left = node->expression;
        while (left->is(Kind::BinaryExpression) && !isLogicalOperator(left->token->kind) && !isDestructuringAssignment(left)) {
            bindWorker(left);
            chain.push_back(left);
            left = left->expression;
        }
        bind(left);
        for (std::size_t i = chain.size(); i-- > 0;) {
            Node* n = chain[i];
            const Kind op = n->token->kind;
            if (op == Kind::CommaToken)
                maybeBindExpressionFlowIfCall(n->expression);
            bind(n->type);
            bind(n->token);
            bind(n->initializer);
            if (op == Kind::CommaToken)
                maybeBindExpressionFlowIfCall(n->initializer);
            if (isAssignmentOperator(op) && !isAssignmentTarget(n)) {
                bindAssignmentTargetFlow(n->expression);
                if (op == Kind::EqualsToken && n->expression->is(Kind::ElementAccessExpression) &&
                    isNarrowableOperand(n->expression->expression))
                    currentFlow_ = createFlowMutation(FlowFlags::ArrayMutation, currentFlow_, n);
            }
        }
    }
    void bindConditionalExpressionFlow(Node* node)
    {
        FlowNode* trueLabel = createBranchLabel();
        FlowNode* falseLabel = createBranchLabel();
        FlowNode* postExpressionLabel = createBranchLabel();
        FlowNode* const saveCurrentFlow = currentFlow_;
        const bool saveHasFlowEffects = hasFlowEffects_;
        hasFlowEffects_ = false;
        bindCondition(node->expression, trueLabel, falseLabel);
        currentFlow_ = finishFlowLabel(trueLabel);
        bind(node->token);
        bind(node->initializer);
        addAntecedent(postExpressionLabel, currentFlow_);
        currentFlow_ = finishFlowLabel(falseLabel);
        bind(node->name);
        bind(node->body);
        addAntecedent(postExpressionLabel, currentFlow_);
        currentFlow_ = hasFlowEffects_ ? finishFlowLabel(postExpressionLabel) : saveCurrentFlow;
        hasFlowEffects_ = hasFlowEffects_ || saveHasFlowEffects;
    }
    void bindInitializedVariableFlow(Node* node)
    {
        if (node->is(Kind::OmittedExpression))
            return;
        if (isBindingPattern(node->name)) {
            for (Node* child : node->name->list)
                bindInitializedVariableFlow(child);
            return;
        }
        currentFlow_ = createFlowMutation(FlowFlags::Assignment, currentFlow_, node);
    }
    /// A default value may be evaluated or not.
    void bindInitializer(Node* node)
    {
        if (!node)
            return;
        FlowNode* const entryFlow = currentFlow_;
        bind(node);
        if (entryFlow == unreachableFlow_ || entryFlow == currentFlow_)
            return;
        FlowNode* exitFlow = createBranchLabel();
        addAntecedent(exitFlow, entryFlow);
        addAntecedent(exitFlow, currentFlow_);
        currentFlow_ = finishFlowLabel(exitFlow);
    }

    // "a?.b.c" is as "a && a.b.c": where "a" is nothing, all of the chain is passed over.
    void bindOptionalExpression(Node* node, FlowNode* trueTarget, FlowNode* falseTarget)
    {
        bindWithTargets(node, trueTarget, falseTarget, &Binder::bind);
        if (!isOptionalChain(node) || isOutermostOptionalChain(node))
            addConditions(node, trueTarget, falseTarget);
    }
    void bindOptionalChainRest(Node* node)
    {
        bind(node->token);
        switch (node->kind) {
            case Kind::PropertyAccessExpression: bind(node->name); break;
            case Kind::ElementAccessExpression: bind(node->initializer); break;
            case Kind::CallExpression:
                bindEach(node->typeParameters);
                bindEach(node->list);
                break;
            default: break;
        }
    }
    void bindOptionalChain(Node* node, FlowNode* trueTarget, FlowNode* falseTarget)
    {
        FlowNode* preChainLabel = isOptionalChainRoot(node) ? createBranchLabel() : nullptr;
        bindOptionalExpression(node->expression, preChainLabel ? preChainLabel : trueTarget, falseTarget);
        if (preChainLabel)
            currentFlow_ = finishFlowLabel(preChainLabel);
        bindWithTargets(node, trueTarget, falseTarget, &Binder::bindOptionalChainRest);
        if (isOutermostOptionalChain(node))
            addConditions(node, trueTarget, falseTarget);
    }
    void bindOptionalChainFlow(Node* node)
    {
        if (isTopLevelLogicalExpression(node))
            bindTopLevelLogical(node, &Binder::bindOptionalChain);
        else
            bindOptionalChain(node, currentTrueTarget_, currentFalseTarget_);
    }
    void bindCallExpressionFlow(Node* node)
    {
        if (isOptionalChain(node)) {
            bindOptionalChainFlow(node);
        } else if (isFunctionExpressionOrArrowFunction(skipParentheses(node->expression))) {
            // The arguments are evaluated before the body of a function that is called where it stands.
            bindEach(node->typeParameters);
            bindEach(node->list);
            bind(node->expression);
        } else {
            bindEachChild(node);
            if (node->expression->is(Kind::SuperKeyword))
                currentFlow_ = createFlowCall(currentFlow_, node);
        }
        const Node* callee = node->expression;
        if (callee->is(Kind::PropertyAccessExpression) && isPushOrUnshiftIdentifier(callee->name) && isNarrowableOperand(callee->expression))
            currentFlow_ = createFlowMutation(FlowFlags::ArrayMutation, currentFlow_, node);
    }

    SourceFile& file_;
    const CompilerOptions& options_;
    Arena& arena_;
    bool js_ = false;

    Node* container_ = nullptr;
    Node* blockScopeContainer_ = nullptr;
    Node* lastContainer_ = nullptr;
    std::vector<ExpandoAssignment> expandoAssignments_;
    std::unordered_set<const Symbol*> instantiatedModules_;

    // The state of the flow. Targets are labels: where "break", a "return" of a function called on the spot, an exception ... go.
    FlowNode* unreachableFlow_ = nullptr;
    FlowNode* currentFlow_ = nullptr;
    FlowNode* currentBreakTarget_ = nullptr;
    FlowNode* currentContinueTarget_ = nullptr;
    FlowNode* currentReturnTarget_ = nullptr;
    FlowNode* currentTrueTarget_ = nullptr;
    FlowNode* currentFalseTarget_ = nullptr;
    FlowNode* currentExceptionTarget_ = nullptr;
    FlowNode* preSwitchCaseFlow_ = nullptr;
    ActiveLabel* activeLabelList_ = nullptr;
    bool hasExplicitReturn_ = false;
    bool hasFlowEffects_ = false;
    bool inAssignmentPattern_ = false;
};

}  // namespace

void bindSourceFile(SourceFile& file, const CompilerOptions& options) { Binder(file, options).bindSourceFile(); }

Node* getEnclosingContainer(const Node* n)
{
    for (n = n ? n->parent : nullptr; n; n = n->parent)
        if (getContainerFlags(n) & ContainerFlags::IsContainer)
            return const_cast<Node*>(n);
    return nullptr;
}

}  // namespace tsc
}  // namespace internal
}  // namespace script
