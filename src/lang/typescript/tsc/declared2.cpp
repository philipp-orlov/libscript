// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The members of types: resolveStructuredTypeMembers for every kind of type, properties of unions and intersections,
// signatures with their return types and type predicates, index signatures; and the constraints, defaults, apparent and
// reduced forms of types. What declarations declare is in declared.cpp.
#include "script/internal/tsc/checker.hpp"

#include <algorithm>
#include <unordered_set>

namespace script {
namespace internal {
namespace tsc {

namespace {
/// Small functions of other parts of TypeScript's checker that no header declares. They have a namespace of their own, so
/// that a member of the same name in another part's declarations does not hide them.
namespace local {

bool isErrorType(Checker& c, Type* type)
{
    return type == c.errorType || ((type->flags & TypeFlags::Any) && type->aliasSymbol);
}

const TypeVec& typesOf(Type* type)
{
    return static_cast<UnionOrIntersectionType*>(type)->types;
}

bool isObjectWith(Type* type, std::uint32_t objectFlags)
{
    return (type->flags & TypeFlags::Object) && (type->objectFlags & objectFlags);
}

bool isTypeUsableAsPropertyName(Type* type)
{
    return (type->flags & TypeFlags::StringOrNumberLiteralOrUnique) != 0;
}

std::size_t length(const TypeVec* types)
{
    return types ? types->size() : 0;
}

/// Of a member's name: false for "__call", "__index" and the others that stand for no property. The names of unique symbols
/// and of private members are names of properties.
bool isPropertyName(Atom name)
{
    using namespace InternalSymbolName;
    return name != InternalSymbolName::Call && name != InternalSymbolName::Constructor && name != New &&
           name != Index && name != ExportStar && name != Global && name != Missing &&
           name != InternalSymbolName::Type && name != InternalSymbolName::Object && name != JSXAttributes &&
           name != InternalSymbolName::Class && name != InternalSymbolName::Function && name != Computed && name != Assignment &&
           name != InstantiationExpression && name != InternalSymbolName::ImportAttributes;
}

Symbol* createSymbolWithType(Checker& c, Symbol* source, Type* type)
{
    Symbol* symbol = c.createSymbol(source->flags, source->escapedName, source->checkFlags & CheckFlags::Readonly);
    symbol->declarations = source->declarations;
    symbol->parent = source->parent;
    symbol->valueDeclaration = source->valueDeclaration;
    SymbolLinks& links = c.getSymbolLinks(symbol);
    links.type = type;
    links.target = source;
    links.setNameType(c.getSymbolLinks(source).property.read().nameType);
    return symbol;
}

Symbol* getTargetSymbol(Checker& c, Symbol* s)
{
    // if symbol is instantiated its flags are not copied from the 'target' so we'll need to get back original 'target' symbol
    // to work with correct set of flags
    if (s->checkFlags & CheckFlags::Instantiated)
        if (Symbol* target = c.getSymbolLinks(s).target)
            return target;
    return s;
}

Type* getUnionOrIntersectionType(Checker& c, const TypeVec& types, std::uint32_t kind,
                                 UnionReduction reduction = UnionReduction::Literal)
{
    return kind != TypeFlags::Intersection ? c.getUnionType(types, reduction) : c.getIntersectionType(types);
}

// ---- free of "this" ----

bool isThislessType(const Node* node)
{
    switch (node->kind) {
        case Kind::AnyKeyword:
        case Kind::UnknownKeyword:
        case Kind::StringKeyword:
        case Kind::NumberKeyword:
        case Kind::BigIntKeyword:
        case Kind::BooleanKeyword:
        case Kind::SymbolKeyword:
        case Kind::ObjectKeyword:
        case Kind::VoidKeyword:
        case Kind::UndefinedKeyword:
        case Kind::NeverKeyword:
        case Kind::LiteralType: return true;
        case Kind::ArrayType: return isThislessType(node->type);
        case Kind::TypeReference:
            for (const Node* argument : node->typeArguments())
                if (!isThislessType(argument))
                    return false;
            return true;
        default: return false;
    }
}

/// A variable-like declaration is free of this references if it has a type annotation that is thisless, or if it has no type
/// annotation and no initializer (and is thus of type any).
bool isThislessVariableLikeDeclaration(const Node* node)
{
    const Node* typeNode = getEffectiveTypeAnnotationNode(node);
    return typeNode ? isThislessType(typeNode) : !hasInitializer(node);
}

/// A function-like declaration is considered free of "this" references if it has a return type annotation that is free of
/// this references and if each parameter is thisless and if each type parameter (if present) is thisless.
bool isThislessFunctionLikeDeclaration(const Node* node)
{
    const Node* returnType = getEffectiveReturnTypeNode(node);
    if (!node->is(Kind::Constructor) && !(returnType && isThislessType(returnType)))
        return false;
    for (const Node* parameter : node->list)
        if (!isThislessVariableLikeDeclaration(parameter))
            return false;
    for (const Node* typeParameter : getEffectiveTypeParameterDeclarations(node)) {
        const Node* constraint = getEffectiveConstraintOfTypeParameter(typeParameter);
        if (constraint && !isThislessType(constraint))
            return false;
    }
    return true;
}

/// Returns true if the class or interface member given by the symbol is free of "this" references. The function may return
/// false for symbols that are actually free of "this" references because it is not feasible to perform a complete analysis in
/// all cases. In particular, property members with types inferred from their initializers and function members with inferred
/// return types are conservatively assumed not to be free of "this" references.
bool isThisless(const Symbol* symbol)
{
    if (symbol->declarations.size() != 1)
        return false;
    const Node* declaration = symbol->declarations[0];
    switch (declaration->kind) {
        case Kind::PropertyDeclaration:
        case Kind::PropertySignature: return isThislessVariableLikeDeclaration(declaration);
        case Kind::MethodDeclaration:
        case Kind::MethodSignature:
        case Kind::Constructor:
        case Kind::GetAccessor:
        case Kind::SetAccessor: return isThislessFunctionLikeDeclaration(declaration);
        default: return false;
    }
}

/// The members of a class, an interface, a tuple or a reference to one, and those that it inherits.
struct InstantiatedMembers : SymbolTable::Later
{
    using PoolOnly = int;
    Checker& c;
    InterfaceType* const source;
    TypeMapper* const mapper;  ///< null: the members are those of the source
    const bool mappingThisOnly;
    TypeVec baseTypes;

    InstantiatedMembers(Checker& checker, InterfaceType* declared, TypeMapper* m, bool thisOnly)
        : c(checker), source(declared), mapper(m), mappingThisOnly(thisOnly)
    {}
    Symbol* find(Atom name) override
    {
        if (!isPropertyName(name))
            return nullptr;
        if (Symbol* own = findOwn(name); own && c.symbolIsValue(own))
            return make(own);
        for (Type* baseType : baseTypes)
            if (Symbol* inherited = c.getPropertyOfType(baseType, name, true); inherited && isInherited(inherited))
                return inherited;
        return nullptr;
    }
    void fill(SymbolTable& table, const SymbolTable& known) override
    {
        table.reserve(source->declaredProperties.size());
        for (Symbol* own : source->declaredProperties) {
            Symbol* made = known.getKnown(own->escapedName);
            table.set(own->escapedName, made ? made : make(own));
        }
        for (Type* baseType : baseTypes)
            c.addInheritedMembers(&table, c.getPropertiesOfType(baseType));
    }
    Symbol* findOwn(Atom name) const
    {
        if (source->declaredMembers)
            return source->declaredMembers->get(name);
        for (Symbol* own : source->declaredProperties)  // a tuple
            if (own->escapedName == name)
                return own;
        return nullptr;
    }
    Symbol* make(Symbol* own) { return !mapper || (mappingThisOnly && isThisless(own)) ? own : c.instantiateSymbol(own, mapper); }
    static bool isInherited(const Symbol* base)
    {
        return !(base->valueDeclaration && isPrivateIdentifierClassElementDeclaration(base->valueDeclaration) &&
                 isStatic(base->valueDeclaration));
    }
};

// ---- late bound names ----

/// The expression of a computed name (or of "x[e]" on the left of an assignment) that may be bound late: a.b.c only.
Node* getLateBindableExpression(const Node* name)
{
    if (!name)
        return nullptr;
    Node* expr = name->is(Kind::ComputedPropertyName)      ? name->expression
                 : name->is(Kind::ElementAccessExpression) ? name->initializer
                                                           : static_cast<Node*>(nullptr);
    return expr && isEntityNameExpression(expr) ? expr : nullptr;
}

Type* getTypeOfLateBindableName(Checker& c, Node* name)
{
    return name->is(Kind::ElementAccessExpression) ? c.checkExpressionCached(name->initializer)
                                                   : c.checkComputedPropertyName(name);
}

Node* getDeclarationNameOfMember(Node* declaration)
{
    return declaration->is(Kind::BinaryExpression) ? declaration->expression : declaration->name;
}

bool hasLateBindableIndexSignature(Checker& c, const Node* node)
{
    Node* name = getNameOfDeclaration(node);
    return getLateBindableExpression(name) &&
           c.isTypeAssignableTo(getTypeOfLateBindableName(c, name), c.stringNumberSymbolType);
}

NodeList getMembersOfDeclaration(const Node* node)
{
    switch (node->kind) {
        case Kind::InterfaceDeclaration:
        case Kind::ClassDeclaration:
        case Kind::ClassExpression:
        case Kind::TypeLiteral:
        case Kind::ObjectLiteralExpression: return node->list;
        default: return NodeList();
    }
}

void addDeclarationToLateBoundSymbol(Checker& c, Symbol* symbol, Node* member, std::uint32_t symbolFlags)
{
    c.getSymbolLinks(member->symbol).writeExtra().lateSymbol = symbol;
    // "this[key] = 1" says nothing new about a member the class has.
    if (symbol->declarations.empty() || !member->symbol->isReplaceableByMethod) {
        symbol->flags |= symbolFlags;
        symbol->declarations.push_back(member);
    }
    if (symbolFlags & SymbolFlags::Value)
        setValueDeclaration(symbol, member);
}

SymbolTable* combineSymbolTables(Checker& c, SymbolTable* first, SymbolTable* second)
{
    if (!first || first->empty())
        return second;
    if (!second || second->empty())
        return first;
    SymbolTable* combined = c.createSymbolTable();
    c.mergeSymbolTable(combined, first);
    c.mergeSymbolTable(combined, second);
    return combined;
}

// ---- index signatures ----

IndexInfo* findIndexInfo(const IndexInfoVec& infos, Type* keyType)
{
    for (IndexInfo* info : infos)
        if (info->keyType == keyType)
            return info;
    return nullptr;
}

void appendIndexInfo(Checker& c, IndexInfoVec& infos, IndexInfo* newInfo, bool isUnion)
{
    for (IndexInfo*& info : infos)
        if (info->keyType == newInfo->keyType) {
            const TypeVec types{info->type, newInfo->type};
            info = c.createIndexInfo(
                info->keyType, isUnion ? c.getUnionType(types) : c.getIntersectionType(types),
                isUnion ? info->isReadonly || newInfo->isReadonly : info->isReadonly && newInfo->isReadonly);
            return;
        }
    infos.push_back(newInfo);
}

bool isNumericName(Checker& c, Node* name)
{
    switch (name->kind) {
        case Kind::ComputedPropertyName:
            return c.isTypeAssignableToKind(c.checkComputedPropertyName(name), TypeFlags::NumberLike);
        case Kind::Identifier:
        case Kind::NumericLiteral:
        case Kind::StringLiteral: return isNumericLiteralName(str(name->text));
        default: return false;
    }
}

Node* getFirstNameOfSymbol(const Symbol* symbol)
{
    Node* declaration = symbol->declarations.empty() ? nullptr : symbol->declarations[0];
    return declaration && isNamedDeclaration(declaration) ? declaration->name : static_cast<Node*>(nullptr);
}

/// The index signature that properties with computed names imply (getObjectLiteralIndexInfo, from the first property on).
IndexInfo* getObjectLiteralIndexInfo(Checker& c, bool isReadonly, const SymbolVec& properties, Type* keyType)
{
    TypeVec propTypes;
    PoolVector<Node*> components;
    for (Symbol* prop : properties) {
        Node* name = getFirstNameOfSymbol(prop);
        const bool isSymbolWithSymbolName =
            isKnownSymbolName(prop->escapedName) ||
            (name && name->is(Kind::ComputedPropertyName) &&
             c.isTypeAssignableToKind(c.checkComputedPropertyName(name), TypeFlags::ESSymbolLike));
        const bool applies = keyType == c.stringType ? !isSymbolWithSymbolName
                             : keyType == c.numberType
                                 ? isNumericLiteralName(str(prop->escapedName)) || (name && isNumericName(c, name))
                                 : isSymbolWithSymbolName;
        if (!applies)
            continue;
        propTypes.push_back(c.getTypeOfSymbol(prop));
        if (name && name->is(Kind::ComputedPropertyName))
            components.push_back(prop->declarations[0]);
    }
    Type* unionType = propTypes.empty() ? c.undefinedType : c.getUnionType(propTypes, UnionReduction::Subtype);
    return c.createIndexInfo(keyType, unionType, isReadonly, nullptr, std::move(components));
}

// ---- mapped, conditional and indexed access types ----

bool isMappedTypeGenericIndexedAccess(Checker& c, Type* type)
{
    if (!(type->flags & TypeFlags::IndexedAccess))
        return false;
    auto* access = static_cast<IndexedAccessType*>(type);
    if (!isObjectWith(access->objectType, ObjectFlags::Mapped))
        return false;
    auto* objectType = static_cast<MappedType*>(access->objectType);
    return !c.isGenericMappedType(objectType) && c.isGenericIndexType(access->indexType) &&
           !(c.getMappedTypeModifiers(objectType) & MappedTypeModifiers::ExcludeOptional) &&
           !objectType->declaration->expression;
}

// ---- tuples and their labels ----

std::string getTupleElementLabelFromBindingElement(Node* node, std::size_t index, std::uint32_t elementFlags)
{
    if (node->name->is(Kind::Identifier)) {
        const std::string name(str(node->name->text));
        // "(...[x, y, ...z]: [number, number, ...number[]]) => ..." reads "(x: number, y: number, ...z: number[]) => ...", and
        // when the tuple goes on after "z", the elements are z_0, z_1, ...
        if (node->token)
            return elementFlags & ElementFlags::Variable ? name : name + "_" + std::to_string(index);
        return elementFlags & ElementFlags::Fixed ? name : name + "_n";
    }
    if (node->name->is(Kind::ArrayBindingPattern) && node->token) {
        const NodeList elements = node->name->list;
        Node* lastElement = !elements.empty() && elements.back()->is(Kind::BindingElement) ? elements.back() : nullptr;
        const bool hasRest = lastElement && lastElement->token;
        const std::size_t elementCount = elements.size() - (hasRest ? 1 : 0);
        if (index < elementCount) {
            if (elements[index]->is(Kind::BindingElement))
                return getTupleElementLabelFromBindingElement(elements[index], index, elementFlags);
        } else if (hasRest) {
            return getTupleElementLabelFromBindingElement(lastElement, index - elementCount, elementFlags);
        }
    }
    return "arg_" + std::to_string(index);
}

std::string getTupleElementLabel(Node* declaration, std::size_t index, Symbol* restSymbol, std::uint32_t elementFlags)
{
    if (declaration && declaration->name && declaration->name->is(Kind::Identifier))
        return std::string(str(declaration->name->text));
    Node* restParameter = restSymbol->valueDeclaration;
    if (restParameter && restParameter->is(Kind::Parameter))
        return getTupleElementLabelFromBindingElement(restParameter, index, elementFlags);
    return std::string(str(restSymbol->escapedName)) + "_" + std::to_string(index);
}

std::vector<std::string> getUniqAssociatedNamesFromTupleType(TupleType* target, Symbol* restSymbol)
{
    std::vector<std::string> names;
    std::vector<std::size_t> duplicates;
    std::unordered_set<std::string> uniqueNames;
    for (std::size_t i = 0; i < target->labeledElementDeclarations.size(); ++i) {
        names.push_back(
            getTupleElementLabel(target->labeledElementDeclarations[i], i, restSymbol, target->elementFlags[i]));
        if (!uniqueNames.insert(names[i]).second)
            duplicates.push_back(i);
    }
    std::unordered_map<std::string, int> counters;
    for (const std::size_t i : duplicates) {
        const auto known = counters.find(names[i]);
        int counter = known == counters.end() ? 1 : known->second;
        std::string name = names[i] + "_" + std::to_string(counter);
        while (!uniqueNames.insert(name).second)
            name = names[i] + "_" + std::to_string(++counter);
        names[i] = name;
        counters[name] = counter + 1;
    }
    return names;
}

// ---- JSDoc of JavaScript files ----

Node* getJSDocTag(const Node* host, Kind kind)
{
    if (!host || !host->ext)
        return nullptr;
    for (Node* doc : host->ext->jsDoc)
        for (Node* tag : doc->list)
            if (tag->kind == kind)
                return tag;
    return nullptr;
}

/// The node whose JSDoc speaks of a function: the function, or the statement or member it is the value of.
const Node* getJSDocHostOfFunction(const Node* func)
{
    if (!func || (func->ext && func->ext->jsDoc.present()) || !isFunctionExpressionOrArrowFunction(func))
        return func;
    const Node* parent = walkUpParenthesizedExpressions(func->parent);
    if (!parent)
        return func;
    if (parent->is(Kind::VariableDeclaration) && parent->parent && parent->parent->is(Kind::VariableDeclarationList))
        return parent->parent->parent;
    if (parent->is(Kind::BinaryExpression) && parent->parent && parent->parent->is(Kind::ExpressionStatement))
        return parent->parent;
    return parent;
}

bool isReadonlyArraySymbol(Checker& c, Symbol* symbol)
{
    return symbol && c.globalReadonlyArrayType && c.globalReadonlyArrayType->symbol &&
           c.getSymbolIfSameReference(symbol, c.globalReadonlyArrayType->symbol);
}

bool isArrayOrTupleSymbol(Checker& c, Symbol* symbol)
{
    return symbol && c.globalArrayType && c.globalArrayType->symbol &&
           (c.getSymbolIfSameReference(symbol, c.globalArrayType->symbol) || isReadonlyArraySymbol(c, symbol));
}

// ---- type references around "infer T" ----

TypeVec* getTypeParametersForTypeReferenceOrImport(Checker& c, Node* node)
{
    Type* type = c.getTypeFromTypeNode(node);
    if (isErrorType(c, type))
        return nullptr;
    Symbol* symbol = c.getNodeLinks(node).resolvedSymbol;
    if (!symbol)
        return nullptr;
    if (symbol->flags & SymbolFlags::TypeAlias)
        if (TypeVec* typeParameters = c.getSymbolLinks(symbol).extra().typeParameters)
            return typeParameters;
    return isObjectWith(type, ObjectFlags::Reference) ? c.getTargetOfReference(type)->localTypeParameters : nullptr;
}

Type* getEffectiveTypeArgumentAtIndex(Checker& c, Node* node, const TypeVec& typeParameters, std::size_t index)
{
    if (index < node->typeArguments().size())
        return c.getTypeFromTypeNode(node->typeArguments()[index]);
    const TypeVec typeArguments = c.getEffectiveTypeArguments(node, typeParameters);
    return index < typeArguments.size() ? typeArguments[index] : c.errorType;
}

}  // namespace local
}  // namespace

// ------------------------------------------------------------------ late bound members ---

/// Indicates whether a declaration name is definitely late-bindable. A declaration name is only late-bindable if:
/// - It is a ComputedPropertyName.
/// - Its expression is an Identifier or either a PropertyAccessExpression an ElementAccessExpression consisting only of these
///   same three types of nodes.
/// - The type of its expression is a string or numeric literal type, or is a unique symbol type.
bool Checker::isLateBindableName(const Node* node)
{
    return local::getLateBindableExpression(node) &&
           local::isTypeUsableAsPropertyName(local::getTypeOfLateBindableName(*this, const_cast<Node*>(node)));
}

bool Checker::hasLateBindableName(const Node* node)
{
    const Node* name = getNameOfDeclaration(node);
    return name && isLateBindableName(name);
}

/// Indicates whether a declaration has an early-bound name or a dynamic name that can be late-bound.
bool Checker::hasBindableName(const Node* node)
{
    return !hasDynamicName(node) || hasLateBindableName(node);
}

/// Gets the symbolic name for a member from its type.
Atom Checker::getPropertyNameFromType(Type* type)
{
    if (type->flags & TypeFlags::UniqueESSymbol)
        return static_cast<UniqueESSymbolType*>(type)->escapedName;
    auto* literal = static_cast<LiteralType*>(type);
    return type->flags & TypeFlags::StringLiteral ? literal->stringValue : intern(numberToString(literal->numberValue));
}

/// Performs late-binding of a dynamic member. This performs the same function for late-bound members that declareSymbol in the
/// binder performs for early-bound members. If a symbol is a dynamic name from a computed property, we perform an additional
/// "late" binding phase to attempt to resolve the name for the symbol from the type of the computed property's expression.
Symbol* Checker::lateBindMember(Symbol* parent, const SymbolTable* earlySymbols, SymbolTable* lateSymbols, Node* decl)
{
    NodeLinks& links = getNodeLinks(decl);
    if (links.resolvedSymbol)
        return links.resolvedSymbol;
    // In the event we attempt to resolve the late-bound name of this member recursively, fall back to the early-bound name of
    // this member.
    links.resolvedSymbol = decl->symbol;
    Node* declName = local::getDeclarationNameOfMember(decl);
    Type* type = local::getTypeOfLateBindableName(*this, declName);
    if (!local::isTypeUsableAsPropertyName(type))
        return links.resolvedSymbol;
    Atom memberName = getPropertyNameFromType(type);
    const std::uint32_t symbolFlags = decl->symbol->flags;

    // Get or add a late-bound symbol for the member. This allows us to merge late-bound accessor declarations.
    Symbol* lateSymbol = lateSymbols->get(memberName);
    if (!lateSymbol) {
        lateSymbol = createSymbol(SymbolFlags::None, memberName, CheckFlags::Late);
        lateSymbols->set(memberName, lateSymbol);
    }

    // Report an error if there's a late-bound member with the same name as another one and conflicting flags. Conflicts with
    // early-bound members are reported when the tables are merged.
    const std::uint32_t replaceable = decl->symbol->isReplaceableByMethod ? std::uint32_t(SymbolFlags::Method) : 0;
    if (lateSymbol->flags & getExcludedSymbolFlags(symbolFlags) & ~replaceable) {
        // If we have an existing early-bound member, combine its declarations so that we can report an error at each
        // declaration.
        PoolVector<Node*> declarations;
        if (Symbol* earlySymbol = earlySymbols ? earlySymbols->get(memberName) : nullptr)
            declarations = earlySymbol->declarations;
        declarations.insert(declarations.end(), lateSymbol->declarations.begin(), lateSymbol->declarations.end());
        const std::string name =
            type->flags & TypeFlags::UniqueESSymbol ? declarationNameToString(declName) : std::string(str(memberName));
        for (Node* declaration : declarations) {
            Node* declarationName = getNameOfDeclaration(declaration);
            error(declarationName ? declarationName : declaration, Diagnostics::Duplicate_identifier_0, {name});
        }
        error(declName, Diagnostics::Duplicate_identifier_0, {name});
        lateSymbol = createSymbol(SymbolFlags::None, memberName, CheckFlags::Late);
    }
    getSymbolLinks(lateSymbol).setNameType(type);
    local::addDeclarationToLateBoundSymbol(*this, lateSymbol, decl, symbolFlags);
    if (!lateSymbol->parent)
        lateSymbol->parent = parent;
    return links.resolvedSymbol = lateSymbol;
}

void Checker::lateBindIndexSignature(const SymbolTable* earlySymbols, SymbolTable* lateSymbols, Node* decl)
{
    Symbol* indexSymbol = lateSymbols->get(InternalSymbolName::Index);
    if (!indexSymbol) {
        // First time we've seen a late index signature: start from the early one.
        Symbol* early = earlySymbols ? earlySymbols->get(InternalSymbolName::Index) : nullptr;
        indexSymbol =
            createSymbol(early ? early->flags : SymbolFlags::None, InternalSymbolName::Index, CheckFlags::Late);
        if (early) {
            indexSymbol->declarations = early->declarations;
            indexSymbol->parent = early->parent;
        }
        lateSymbols->set(InternalSymbolName::Index, indexSymbol);
    }
    if (indexSymbol->declarations.empty() || !decl->symbol->isReplaceableByMethod)
        indexSymbol->declarations.push_back(decl);
}

SymbolTable* Checker::getResolvedMembersOrExportsOfSymbol(Symbol* symbol, bool exports)
{
    SymbolTable* SymbolLinksExtra::* const slot =
        exports ? &SymbolLinksExtra::resolvedExports : &SymbolLinksExtra::resolvedMembers;
    SymbolLinks& links = getSymbolLinks(symbol);
    if (links.extra().*slot)
        return links.extra().*slot;
    SymbolTable* earlySymbols = !exports                              ? symbol->members
                                : symbol->flags & SymbolFlags::Module ? getExportsOfModuleWorker(symbol)
                                                                      : symbol->exports;

    // In the event we recursively resolve the members/exports of the symbol, we set the initial value of
    // resolvedMembers/resolvedExports to the early-bound members/exports of the symbol.
    links.writeExtra().*slot = earlySymbols ? earlySymbols : emptySymbols;

    // fill in any as-yet-unresolved late-bound members.
    SymbolTable* lateSymbols = createSymbolTable();
    for (Node* decl : symbol->declarations)
        for (Node* member : local::getMembersOfDeclaration(decl)) {
            if (exports != hasStaticModifier(member) || !member->symbol)
                continue;
            if (hasLateBindableName(member))
                lateBindMember(symbol, earlySymbols, lateSymbols, member);
            else if (local::hasLateBindableIndexSignature(*this, member))
                lateBindIndexSignature(earlySymbols, lateSymbols, member);
        }
    // "f[key] = 1" and, in a static member, "this[key] = 1"
    if (const Symbol* assignments = exports && earlySymbols ? earlySymbols->get(InternalSymbolName::Assignment) : nullptr)
        for (Node* member : assignments->declarations) {
            const bool isInstanceMember = getAssignmentDeclarationKind(member) == AssignmentDeclarationKind::ThisProperty &&
                                          !isStatic(getThisContainer(member, false, false));
            if (!isInstanceMember && hasLateBindableName(member))
                lateBindMember(symbol, earlySymbols, lateSymbols, member);
        }
    Symbol* earlyIndex = earlySymbols ? earlySymbols->get(InternalSymbolName::Index) : nullptr;
    if (earlyIndex && lateSymbols->has(InternalSymbolName::Index)) {
        // The late index symbol has the declarations of the early one already: it takes its place, they are not merged.
        SymbolTable* others = createSymbolTable();
        for (const auto& entry : *earlySymbols)
            if (entry.second != earlyIndex)
                others->set(entry.first, entry.second);
        earlySymbols = others;
    }
    SymbolTable* resolved = local::combineSymbolTables(*this, earlySymbols, lateSymbols);
    return links.writeExtra().*slot = resolved ? resolved : emptySymbols;
}

/// Gets a SymbolTable containing both the early- and late-bound members of a symbol.
SymbolTable* Checker::getMembersOfSymbol(Symbol* symbol)
{
    if (symbol->flags & SymbolFlags::LateBindingContainer)
        return getResolvedMembersOrExportsOfSymbol(symbol, false);
    return symbol->members ? symbol->members : emptySymbols;
}

/// If a symbol is the dynamic name of the member of an object type, get the late-bound symbol for the member.
Symbol* Checker::getLateBoundSymbol(Symbol* symbol)
{
    if (!(symbol->flags & SymbolFlags::ClassMember) || symbol->escapedName != InternalSymbolName::Computed)
        return symbol;
    SymbolLinks& links = getSymbolLinks(symbol);
    if (!links.extra().lateSymbol) {
        bool isLate = false, isStaticMember = false;
        for (Node* declaration : symbol->declarations) {
            isLate = isLate || hasLateBindableName(declaration);
            isStaticMember = isStaticMember || hasStaticModifier(declaration);
        }
        if (isLate && symbol->parent) {
            // force late binding of members/exports. This will set the late-bound symbol
            Symbol* parent = getMergedSymbol(symbol->parent);
            if (isStaticMember)
                getExportsOfSymbol(parent);
            else
                getMembersOfSymbol(parent);
        }
        if (!links.extra().lateSymbol)
            links.writeExtra().lateSymbol = symbol;
    }
    return links.extra().lateSymbol;
}

// ------------------------------------------------------------------ making structured types ---

SymbolTable* Checker::createSymbolTable(const SymbolVec* symbols)
{
    SymbolTable* result = arena.make<SymbolTable>();
    if (symbols) {
        result->reserve(symbols->size());
        for (Symbol* symbol : *symbols)
            result->set(symbol->escapedName, symbol);
    }
    return result;
}

/// The members that are properties, in the order of TypeScript 7: by where they are declared. Those of a class, an interface
/// or a reference to one stay in the order of the table: the own ones, the late bound ones, then those of each base type.
SymbolVec Checker::getNamedMembers(const SymbolTable* members, bool sorted)
{
    SymbolVec result;
    for (const auto& entry : *members)
        if (local::isPropertyName(entry.first) && symbolIsValue(entry.second))
            result.push_back(entry.second);
    const auto before = [&](Symbol* a, Symbol* b) { return compareSymbols(a, b) < 0; };
    if (sorted && !std::is_sorted(result.begin(), result.end(), before))
        std::stable_sort(result.begin(), result.end(), before);
    return result;
}

/// The members a type has itself are there while its base types are instantiated: their type arguments may refer to it.
Symbol* Checker::getDeclaredPropertyOfResolvingType(const Type* type, Atom name)
{
    for (std::size_t i = resolvingObjectTypes.size(); i-- > 0;) {
        if (resolvingObjectTypes[i].type != type)
            continue;
        for (Symbol* known : resolvingObjectTypes[i].resolvedMembers)
            if (known->escapedName == name)
                return known;
        Symbol* resolved = nullptr;
        Symbol* own = nullptr;
        if (const SymbolTable* declared = resolveDeclaredMembers(resolvingObjectTypes[i].source)->declaredMembers)
            own = declared->get(name);
        if (own && local::isPropertyName(name) && symbolIsValue(own)) {
            TypeMapper* const mapper = resolvingObjectTypes[i].mapper;
            resolved = mapper ? instantiateSymbol(own, mapper) : own;
        } else {
            const TypeVec baseTypes = resolvingObjectTypes[i].baseTypes;
            for (Type* baseType : baseTypes) {
                Symbol* inherited = getPropertyOfType(baseType, name, true);
                if (inherited && local::InstantiatedMembers::isInherited(inherited)) {
                    resolved = inherited;
                    break;
                }
            }
        }
        if (resolved)
            resolvingObjectTypes[i].resolvedMembers.push_back(resolved);
        return resolved;
    }
    return nullptr;
}

void Checker::setStructuredTypeMembers(StructuredType* type, SymbolTable* members, SignatureVec callSignatures,
                                       SignatureVec constructSignatures, IndexInfoVec indexInfos)
{
    // New members each time: a caller may still be walking over the ones it got before.
    auto* resolved = arena.make<ResolvedMembers>();
    resolved->members = members;
    resolved->callSignatures = std::move(callSignatures);
    resolved->constructSignatures = std::move(constructSignatures);
    resolved->indexInfos = std::move(indexInfos);
    // This can loop back to getPropertyOfType() which would crash if the members were not there yet.
    type->resolved = resolved;
    type->objectFlags |= type->flags & TypeFlags::Object ? ObjectFlags::MembersResolved : 0u;
    if (members->later())
        resolved->propertiesComputed = false;
    else if (members != emptySymbols) {
        resolved->isNamingProperties = true;
        resolved->properties = getNamedMembers(
            members, !(type->flags & TypeFlags::Object) ||
                         !(type->objectFlags & (ObjectFlags::ClassOrInterface | ObjectFlags::Reference)));
        resolved->isNamingProperties = false;
    }
}

const SymbolVec& Checker::getPropertiesOfMembers(const ResolvedMembers* resolved)
{
    if (!resolved->propertiesComputed) {
        auto* members = const_cast<ResolvedMembers*>(resolved);
        members->properties = getNamedMembers(members->members, false);
        members->propertiesComputed = true;
    }
    return resolved->properties;
}

ObjectType* Checker::createAnonymousType(Symbol* symbol, SymbolTable* members, SignatureVec callSignatures,
                                         SignatureVec constructSignatures, IndexInfoVec indexInfos)
{
    ObjectType* type = createObjectType(ObjectFlags::Anonymous, symbol);
    setStructuredTypeMembers(type, members, std::move(callSignatures), std::move(constructSignatures),
                             std::move(indexInfos));
    return type;
}

void Checker::addInheritedMembers(SymbolTable* symbols, const SymbolVec& baseSymbols)
{
    for (Symbol* base : baseSymbols) {
        if (!local::InstantiatedMembers::isInherited(base))
            continue;
        if (!symbols->get(base->escapedName))
            symbols->set(base->escapedName, base);
    }
}

SymbolTable* Checker::createInstantiatedSymbolTable(const SymbolVec& symbols, TypeMapper* mapper, bool mappingThisOnly)
{
    SymbolTable* result = createSymbolTable();
    for (Symbol* symbol : symbols)
        result->set(symbol->escapedName,
                    mappingThisOnly && local::isThisless(symbol) ? symbol : instantiateSymbol(symbol, mapper));
    return result;
}

IndexInfoVec Checker::instantiateIndexInfos(const IndexInfoVec& indexInfos, TypeMapper* mapper)
{
    IndexInfoVec result;
    for (IndexInfo* info : indexInfos)
        result.push_back(instantiateIndexInfo(info, mapper));
    return result;
}

// ------------------------------------------------------------------ members of classes, interfaces and references ---

Type* Checker::getTypeWithThisArgument(Type* type, Type* thisArgument, bool needApparentType)
{
    if (local::isObjectWith(type, ObjectFlags::Reference)) {
        InterfaceType* target = getTargetOfReference(type);
        const TypeVec& typeArguments = getTypeArguments(type);
        if (local::length(target->typeParameters) != typeArguments.size())
            return type;
        TypeVec withThis = typeArguments;
        withThis.push_back(thisArgument ? thisArgument : target->thisType);
        return createTypeReference(target, &withThis);
    }
    if (type->flags & TypeFlags::Intersection) {
        const TypeVec& types = local::typesOf(type);
        TypeVec mapped;
        for (Type* t : types)
            mapped.push_back(getTypeWithThisArgument(t, thisArgument, needApparentType));
        return mapped != types ? getIntersectionType(mapped) : type;
    }
    return needApparentType ? getApparentType(type) : type;
}

InterfaceType* Checker::resolveDeclaredMembers(InterfaceType* type)
{
    // The one who made a tuple type gave it its members.
    if (type->declaredMembersResolved || (type->objectFlags & ObjectFlags::Tuple) || !type->symbol)
        return type;
    Symbol* symbol = type->symbol;
    SymbolTable* members = getMembersOfSymbol(symbol);
    type->declaredMembersResolved = true;
    type->declaredMembers = members;
    type->declaredProperties = getNamedMembers(members, false);
    // The signatures are empty until here in case of recursive types
    SignatureVec callSignatures = getSignaturesOfSymbol(members->get(InternalSymbolName::Call));
    type->declaredCallSignatures = std::move(callSignatures);
    SignatureVec constructSignatures = getSignaturesOfSymbol(members->get(InternalSymbolName::New));
    type->declaredConstructSignatures = std::move(constructSignatures);
    IndexInfoVec indexInfos = getIndexInfosOfSymbol(symbol);
    type->declaredIndexInfos = std::move(indexInfos);
    return type;
}

void Checker::resolveClassOrInterfaceMembers(InterfaceType* type)
{
    resolveObjectTypeMembers(type, resolveDeclaredMembers(type), noTypes, noTypes);
}

void Checker::resolveTypeReferenceMembers(TypeReference* type)
{
    InterfaceType* source = resolveDeclaredMembers(getTargetOfReference(type));
    TypeVec typeParameters = source->typeParameters ? *source->typeParameters : TypeVec();
    if (source->thisType)
        typeParameters.push_back(source->thisType);
    TypeVec typeArguments = getTypeArguments(type);
    if (typeArguments.size() != typeParameters.size())
        typeArguments.push_back(type);
    resolveObjectTypeMembers(type, source, typeParameters, typeArguments);
}

void Checker::resolveObjectTypeMembers(ObjectType* type, InterfaceType* source, const TypeVec& typeParameters,
                                       const TypeVec& typeArguments)
{
    TypeMapper* mapper = nullptr;
    SymbolTable* members;
    SignatureVec callSignatures, constructSignatures;
    IndexInfoVec indexInfos;
    if (typeArguments.size() >= typeParameters.size() &&
        std::equal(typeParameters.begin(), typeParameters.end(), typeArguments.begin())) {
        members = source->symbol ? getMembersOfSymbol(source->symbol) : createSymbolTable(&source->declaredProperties);
        callSignatures = source->declaredCallSignatures;
        constructSignatures = source->declaredConstructSignatures;
        indexInfos = source->declaredIndexInfos;
    } else {
        mapper = createTypeMapper(typeParameters, &typeArguments);
        if (!source->declaredProperties.empty() || !getBaseTypes(source).empty())
            members = arena.make<SymbolTable>(
                arena.make<local::InstantiatedMembers>(*this, source, mapper, typeParameters.size() == 1));
        else
            members = createInstantiatedSymbolTable(source->declaredProperties, mapper, typeParameters.size() == 1);
        callSignatures = instantiateSignatures(source->declaredCallSignatures, mapper);
        constructSignatures = instantiateSignatures(source->declaredConstructSignatures, mapper);
        indexInfos = instantiateIndexInfos(source->declaredIndexInfos, mapper);
    }
    const TypeVec& baseTypes = getBaseTypes(source);
    if (baseTypes.empty()) {
        setStructuredTypeMembers(type, members, std::move(callSignatures), std::move(constructSignatures),
                                 std::move(indexInfos));
        return;
    }
    if (!members->later()) {
        auto* symbolTable = arena.make<SymbolTable>(arena.make<local::InstantiatedMembers>(*this, source, nullptr, false));
        if (Symbol* sourceIndex = source->symbol ? getIndexSymbol(source->symbol) : nullptr)
            symbolTable->set(InternalSymbolName::Index, sourceIndex);
        members = symbolTable;
    }
    resolvingObjectTypes.push_back({type, source, mapper, {}, {}});
    TypeVec instantiatedBaseTypes = baseTypes;
    if (Type* thisArgument = typeArguments.empty() ? nullptr : typeArguments.back())
        for (Type*& baseType : instantiatedBaseTypes)
            baseType = getTypeWithThisArgument(mapper ? instantiateType(baseType, mapper) : baseType, thisArgument);
    resolvingObjectTypes.back().baseTypes = instantiatedBaseTypes;
    auto* const inherited = static_cast<local::InstantiatedMembers*>(members->later());
    // The members of the base types come before their signatures, which may ask for the members again.
    for (Type* baseType : instantiatedBaseTypes) {
        if (!(baseType->flags & TypeFlags::Object))
            getPropertiesOfType(baseType);
        else if (resolveStructuredTypeMembers(baseType)->isNamingProperties)
            continue;  // In a circle of modules: what is not known now is not inherited.
        inherited->baseTypes.push_back(baseType);
    }
    for (Type* baseType : instantiatedBaseTypes) {
        const SignatureVec& baseCalls = getSignaturesOfType(baseType, SignatureKind::Call);
        callSignatures.insert(callSignatures.end(), baseCalls.begin(), baseCalls.end());
        const SignatureVec& baseConstructs = getSignaturesOfType(baseType, SignatureKind::Construct);
        constructSignatures.insert(constructSignatures.end(), baseConstructs.begin(), baseConstructs.end());
        const IndexInfoVec inheritedIndexInfos =
            baseType != anyType ? getIndexInfosOfType(baseType) : IndexInfoVec{anyBaseTypeIndexInfo};
        const IndexInfoVec own = indexInfos;
        for (IndexInfo* info : inheritedIndexInfos)
            if (!local::findIndexInfo(own, info->keyType))
                indexInfos.push_back(info);
    }
    for (Symbol* known : resolvingObjectTypes.back().resolvedMembers)
        members->set(known->escapedName, known);
    resolvingObjectTypes.pop_back();
    setStructuredTypeMembers(type, members, std::move(callSignatures), std::move(constructSignatures),
                             std::move(indexInfos));
}

// ------------------------------------------------------------------ signatures that are made ---

Signature* Checker::createSignature(Node* declaration, TypeVec* typeParameters, Symbol* thisParameter,
                                    SymbolVec parameters, Type* resolvedReturnType,
                                    TypePredicate* resolvedTypePredicate, int minArgumentCount, std::uint32_t flags)
{
    Signature* sig = arena.make<Signature>();
    sig->id = ++signatureCount;
    sig->flags = flags;
    sig->declaration = declaration;
    sig->typeParameters = typeParameters && !typeParameters->empty() ? typeParameters : nullptr;
    sig->thisParameter = thisParameter;
    sig->parameters = std::move(parameters);
    sig->resolvedReturnType = resolvedReturnType;
    sig->resolvedTypePredicate = resolvedTypePredicate;
    sig->minArgumentCount = minArgumentCount;
    sig->checker = this;
    return sig;
}

Signature* Checker::cloneSignature(Signature* signature)
{
    Signature* result = createSignature(signature->declaration, signature->typeParameters, signature->thisParameter,
                                        signature->parameters, nullptr, nullptr, signature->minArgumentCount,
                                        signature->flags & SignatureFlags::PropagatingFlags);
    result->target = signature->target;
    result->mapper = signature->mapper;
    result->compositeSignatures = signature->compositeSignatures;
    result->compositeKind = signature->compositeKind;
    return result;
}

Signature* Checker::createUnionSignature(Signature* signature, SignatureVec unionSignatures)
{
    Signature* result = cloneSignature(signature);
    result->compositeSignatures = arena.make<SignatureVec>(std::move(unionSignatures));
    result->compositeKind = TypeFlags::Union;
    result->target = nullptr;
    result->mapper = nullptr;
    return result;
}

Signature* Checker::getOptionalCallSignature(Signature* signature, std::uint32_t callChainFlags)
{
    if ((signature->flags & SignatureFlags::CallChainFlags) == callChainFlags)
        return signature;
    Signature*& cached = callChainFlags == SignatureFlags::IsInnerCallChain ? signature->optionalCallSignatureInner
                                                                            : signature->optionalCallSignatureOuter;
    if (!cached) {
        cached = cloneSignature(signature);
        cached->flags |= callChainFlags;
    }
    return cached;
}

SymbolVec Checker::expandSignatureParametersWithTupleMembers(Signature* signature, Type* restType,
                                                             std::size_t restIndex, Symbol* restSymbol)
{
    const TypeVec& elementTypes = getTypeArguments(restType);
    auto* target = static_cast<TupleType*>(getTargetOfReference(restType));
    const std::vector<std::string> associatedNames = local::getUniqAssociatedNamesFromTupleType(target, restSymbol);
    SymbolVec result(signature->parameters.begin(), signature->parameters.begin() + std::ptrdiff_t(restIndex));
    for (std::size_t i = 0; i < target->elementFlags.size() && i < elementTypes.size(); ++i) {
        // Lookup the label from the individual tuple passed in before falling back to the signature rest parameter name
        Atom name = i < associatedNames.size() && !associatedNames[i].empty()
                        ? intern(associatedNames[i])
                        : getParameterNameAtPosition(signature, int(restIndex + i), restType);
        const std::uint32_t flags = target->elementFlags[i];
        const std::uint32_t checkFlags = flags & ElementFlags::Variable   ? CheckFlags::RestParameter
                                         : flags & ElementFlags::Optional ? CheckFlags::OptionalParameter
                                                                          : 0u;
        Symbol* symbol = createSymbol(SymbolFlags::FunctionScopedVariable, name, checkFlags);
        getSymbolLinks(symbol).type = flags & ElementFlags::Rest ? createArrayType(elementTypes[i]) : elementTypes[i];
        result.push_back(symbol);
    }
    return result;
}

std::vector<SymbolVec> Checker::getExpandedParameters(Signature* signature, bool skipUnionExpanding)
{
    if (signature->flags & SignatureFlags::HasRestParameter) {
        const std::size_t restIndex = signature->parameters.size() - 1;
        Symbol* restSymbol = signature->parameters[restIndex];
        Type* restType = getTypeOfSymbol(restSymbol);
        if (isTupleType(restType))
            return {expandSignatureParametersWithTupleMembers(signature, restType, restIndex, restSymbol)};
        if (!skipUnionExpanding && (restType->flags & TypeFlags::Union) &&
            everyType(restType, [&](Type* t) { return isTupleType(t); })) {
            std::vector<SymbolVec> result;
            for (Type* t : local::typesOf(restType))
                result.push_back(expandSignatureParametersWithTupleMembers(signature, t, restIndex, restSymbol));
            return result;
        }
    }
    return {signature->parameters};
}

SignatureVec Checker::getDefaultConstructSignatures(InterfaceType* classType)
{
    Type* baseConstructorType = getBaseConstructorTypeOfClass(classType);
    const SignatureVec& baseSignatures = getSignaturesOfType(baseConstructorType, SignatureKind::Construct);
    const Node* declaration = getClassLikeDeclarationOfSymbol(classType->symbol);
    const bool isAbstract = declaration && hasSyntacticModifier(declaration, ModifierFlags::Abstract);
    if (baseSignatures.empty())
        return {createSignature(nullptr, classType->localTypeParameters, nullptr, {}, classType, nullptr, 0,
                                isAbstract ? SignatureFlags::Abstract : SignatureFlags::None)};
    Node* baseTypeNode = getBaseTypeNodeOfClass(classType);
    const bool isJavaScript = isInJSFile(baseTypeNode);
    TypeVec* typeArguments = typeArgumentsFromTypeReferenceNode(baseTypeNode);
    const int typeArgCount = int(local::length(typeArguments));
    SignatureVec result;
    for (Signature* baseSig : baseSignatures) {
        const int minTypeArgumentCount = getMinTypeArgumentCount(baseSig->typeParameters);
        const int typeParamCount = int(local::length(baseSig->typeParameters));
        if (isJavaScript || (typeArgCount >= minTypeArgumentCount && typeArgCount <= typeParamCount)) {
            Signature* sig = typeParamCount
                                 ? createSignatureInstantiation(
                                       baseSig, fillMissingTypeArguments(typeArguments, baseSig->typeParameters,
                                                                         minTypeArgumentCount, isJavaScript))
                                 : cloneSignature(baseSig);
            sig->typeParameters = classType->localTypeParameters;
            sig->resolvedReturnType = classType;
            sig->flags = isAbstract ? sig->flags | SignatureFlags::Abstract
                                    : sig->flags & ~std::uint32_t(SignatureFlags::Abstract);
            result.push_back(sig);
        }
    }
    return result;
}

// ------------------------------------------------------------------ signatures of unions ---

SignatureVec Checker::findMatchingSignatures(const std::vector<SignatureVec>& signatureLists, Signature* signature,
                                             std::size_t listIndex)
{
    if (signature->typeParameters) {
        // We require an exact match for generic signatures, so we only return signatures from the first signature list and only
        // if they have exact matches in the other signature lists.
        if (listIndex > 0)
            return {};
        for (std::size_t i = 1; i < signatureLists.size(); ++i)
            if (!findMatchingSignature(signatureLists[i], signature, false, false, false))
                return {};
        return {signature};
    }
    SignatureVec result;
    for (std::size_t i = 0; i < signatureLists.size(); ++i) {
        // Allow matching non-generic signatures to have excess parameters (as a fallback if exact parameter match is not found)
        // and different return types. Prefer matching this types if possible.
        Signature* match =
            i == listIndex ? signature : findMatchingSignature(signatureLists[i], signature, false, false, true);
        if (!match)
            match = findMatchingSignature(signatureLists[i], signature, true, false, true);
        if (!match)
            return {};
        if (std::find(result.begin(), result.end(), match) == result.end())
            result.push_back(match);
    }
    return result;
}

/// The signatures of a union type are those signatures that are present in each of the constituent types. Generic signatures
/// must match exactly, but non-generic signatures are allowed to have extra optional parameters and may differ in return types.
/// When signatures differ in return types, the resulting return type is the union of the constituent return types.
SignatureVec Checker::getUnionSignatures(const std::vector<SignatureVec>& signatureLists)
{
    SignatureVec result;
    int indexWithLengthOverOne = -2;  // -2: none yet, -1: there are multiple overload sets
    for (std::size_t i = 0; i < signatureLists.size(); ++i) {
        if (signatureLists[i].empty())
            return {};
        if (signatureLists[i].size() > 1)
            indexWithLengthOverOne = indexWithLengthOverOne == -2 ? int(i) : -1;
        for (Signature* signature : signatureLists[i]) {
            // Only process signatures with parameter lists that aren't already in the result list
            if (!result.empty() && findMatchingSignature(result, signature, false, false, true))
                continue;
            SignatureVec unionSignatures = findMatchingSignatures(signatureLists, signature, i);
            if (unionSignatures.empty())
                continue;
            Signature* s = signature;
            // Union the result types when more than one signature matches
            if (unionSignatures.size() > 1) {
                Symbol* thisParameter = signature->thisParameter;
                Symbol* firstThisParameterOfUnionSignatures = nullptr;
                TypeVec thisTypes;
                for (Signature* sig : unionSignatures)
                    if (sig->thisParameter) {
                        if (!firstThisParameterOfUnionSignatures)
                            firstThisParameterOfUnionSignatures = sig->thisParameter;
                        thisTypes.push_back(getTypeOfSymbol(sig->thisParameter));
                    }
                if (firstThisParameterOfUnionSignatures)
                    thisParameter = local::createSymbolWithType(*this, firstThisParameterOfUnionSignatures,
                                                                getIntersectionType(thisTypes));
                s = createUnionSignature(signature, std::move(unionSignatures));
                s->thisParameter = thisParameter;
            }
            result.push_back(s);
        }
    }
    if (!result.empty() || indexWithLengthOverOne == -1 || signatureLists.empty())
        return result;
    // No sufficiently similar signature existed to subsume all the other signatures and we can only handle one overload set:
    // attempt to make all the parameters intersections of the parameters of each member.
    const std::size_t masterIndex = indexWithLengthOverOne >= 0 ? std::size_t(indexWithLengthOverOne) : 0;
    SignatureVec results = signatureLists[masterIndex];
    for (std::size_t i = 0; i < signatureLists.size(); ++i) {
        if (i == masterIndex)
            continue;
        Signature* signature = signatureLists[i][0];
        // Can't currently unify type parameters that differ
        if (signature->typeParameters)
            for (Signature* s : results)
                if (s->typeParameters && !compareTypeParametersIdentical(signature->typeParameters, s->typeParameters))
                    return {};
        for (Signature*& sig : results)
            sig = combineSignaturesOfUnionMembers(sig, signature);
    }
    return results;
}

bool Checker::compareTypeParametersIdentical(const TypeVec* sourceParams, const TypeVec* targetParams)
{
    if (local::length(sourceParams) != local::length(targetParams))
        return false;
    if (!sourceParams || !targetParams)
        return true;
    TypeMapper* mapper = createTypeMapper(*targetParams, sourceParams);
    for (std::size_t i = 0; i < sourceParams->size(); ++i) {
        Type* source = (*sourceParams)[i];
        Type* target = (*targetParams)[i];
        if (source == target)
            continue;
        // We instantiate the target type parameter constraints into the source types so we can recognize "<T, U extends T>" as
        // the same as "<A, B extends A>"
        Type* sourceConstraint = getConstraintFromTypeParameter(static_cast<TypeParameter*>(source));
        Type* targetConstraint = getConstraintFromTypeParameter(static_cast<TypeParameter*>(target));
        if (!isTypeIdenticalTo(sourceConstraint ? sourceConstraint : unknownType,
                               instantiateType(targetConstraint ? targetConstraint : unknownType, mapper)))
            return false;
        // We don't compare defaults - we just use the type parameter defaults from the first signature that seems to match.
    }
    return true;
}

Symbol* Checker::combineUnionThisParam(Symbol* left, Symbol* right, TypeMapper* mapper)
{
    if (!left || !right)
        return left ? left : right;
    // A signature "this" type might be a read or a write position... It's very possible that it should be invariant and we
    // should refuse to merge signatures if there are "this" types and they do not match. However, so as to be permissive when
    // calling, for now, we'll intersect the "this" types just like we do for param types in union signatures.
    Type* rightType = getTypeOfSymbol(right);
    Type* thisType =
        getIntersectionType({getTypeOfSymbol(left), mapper ? instantiateType(rightType, mapper) : rightType});
    return local::createSymbolWithType(*this, left, thisType);
}

SymbolVec Checker::combineUnionParameters(Signature* left, Signature* right, TypeMapper* mapper)
{
    const int leftCount = getParameterCount(left);
    const int rightCount = getParameterCount(right);
    Signature* longest = leftCount >= rightCount ? left : right;
    Signature* shorter = longest == left ? right : left;
    const int longestCount = longest == left ? leftCount : rightCount;
    const bool eitherHasEffectiveRest = hasEffectiveRestParameter(left) || hasEffectiveRestParameter(right);
    const bool needsExtraRestElement = eitherHasEffectiveRest && !hasEffectiveRestParameter(longest);
    const auto mapped = [&](Signature* of, Type* type) {
        return of == right && mapper ? instantiateType(type, mapper) : type;
    };
    SymbolVec params;
    for (int i = 0; i < longestCount; ++i) {
        Type* longestParamType = mapped(longest, tryGetTypeAtPosition(longest, i));
        Type* shorterParamType = tryGetTypeAtPosition(shorter, i);
        shorterParamType = mapped(shorter, shorterParamType ? shorterParamType : unknownType);
        Type* unionParamType = getIntersectionType({longestParamType, shorterParamType});
        const bool isRestParam = eitherHasEffectiveRest && !needsExtraRestElement && i == longestCount - 1;
        const bool isOptional = i >= getMinArgumentCount(longest) && i >= getMinArgumentCount(shorter);
        Atom leftName = i >= leftCount ? nullptr : getParameterNameAtPosition(left, i);
        Atom rightName = i >= rightCount ? nullptr : getParameterNameAtPosition(right, i);
        Atom paramName = leftName == rightName ? leftName : !leftName ? rightName : !rightName ? leftName : nullptr;
        Symbol* paramSymbol =
            createSymbol(SymbolFlags::FunctionScopedVariable | (isOptional && !isRestParam ? SymbolFlags::Optional : 0u),
                         paramName ? paramName : intern("arg" + std::to_string(i)),
                         isRestParam  ? CheckFlags::RestParameter
                         : isOptional ? CheckFlags::OptionalParameter
                                      : 0u);
        getSymbolLinks(paramSymbol).type = isRestParam ? createArrayType(unionParamType) : unionParamType;
        params.push_back(paramSymbol);
    }
    if (needsExtraRestElement) {
        Symbol* restParamSymbol =
            createSymbol(SymbolFlags::FunctionScopedVariable, intern("args"), CheckFlags::RestParameter);
        getSymbolLinks(restParamSymbol).type =
            mapped(shorter, createArrayType(getTypeAtPosition(shorter, longestCount)));
        params.push_back(restParamSymbol);
    }
    return params;
}

Signature* Checker::combineSignaturesOfUnionMembers(Signature* left, Signature* right)
{
    TypeVec* typeParams = left->typeParameters ? left->typeParameters : right->typeParameters;
    TypeMapper* paramMapper = nullptr;
    // We just use the type parameter defaults from the first signature
    if (left->typeParameters && right->typeParameters)
        paramMapper = createTypeMapper(*right->typeParameters, left->typeParameters);
    std::uint32_t flags =
        (left->flags | right->flags) & (SignatureFlags::PropagatingFlags & ~SignatureFlags::HasRestParameter);
    SymbolVec params = combineUnionParameters(left, right, paramMapper);
    if (!params.empty() && (params.back()->checkFlags & CheckFlags::RestParameter))
        flags |= SignatureFlags::HasRestParameter;
    Symbol* thisParam = combineUnionThisParam(left->thisParameter, right->thisParameter, paramMapper);
    const int minArgCount = std::max(left->minArgumentCount, right->minArgumentCount);
    Signature* result = createSignature(left->declaration, typeParams, thisParam, std::move(params), nullptr, nullptr,
                                        minArgCount, flags);
    const bool leftIsComposite = left->compositeKind != TypeFlags::Intersection && left->compositeSignatures;
    result->compositeKind = TypeFlags::Union;
    SignatureVec composite = leftIsComposite ? *left->compositeSignatures : SignatureVec{left};
    composite.push_back(right);
    result->compositeSignatures = arena.make<SignatureVec>(std::move(composite));
    if (paramMapper)
        result->mapper = leftIsComposite && left->mapper ? combineTypeMappers(left->mapper, paramMapper) : paramMapper;
    else if (leftIsComposite)
        result->mapper = left->mapper;
    return result;
}

IndexInfoVec Checker::getUnionIndexInfos(const TypeVec& types)
{
    IndexInfoVec result;
    if (types.empty())
        return result;
    for (IndexInfo* info : getIndexInfosOfType(types[0])) {
        Type* indexType = info->keyType;
        TypeVec valueTypes;
        bool isReadonly = false;
        for (Type* t : types) {
            IndexInfo* own = getIndexInfoOfType(t, indexType);
            if (!own)
                break;
            valueTypes.push_back(own->type);
            isReadonly = isReadonly || own->isReadonly;
        }
        if (valueTypes.size() == types.size())
            result.push_back(createIndexInfo(indexType, getUnionType(valueTypes), isReadonly));
    }
    return result;
}

void Checker::resolveUnionTypeMembers(UnionType* type)
{
    // The members and properties collections are empty for union types. To get all properties of a union type use
    // getPropertiesOfType (only the language service uses this).
    std::vector<SignatureVec> callLists, constructLists;
    for (Type* t : type->types)
        callLists.push_back(t == globalFunctionType ? SignatureVec{unknownSignature}
                                                    : getSignaturesOfType(t, SignatureKind::Call));
    SignatureVec callSignatures = getUnionSignatures(callLists);
    for (Type* t : type->types)
        constructLists.push_back(getSignaturesOfType(t, SignatureKind::Construct));
    SignatureVec constructSignatures = getUnionSignatures(constructLists);
    IndexInfoVec indexInfos = getUnionIndexInfos(type->types);
    setStructuredTypeMembers(type, emptySymbols, std::move(callSignatures), std::move(constructSignatures),
                             std::move(indexInfos));
}

void Checker::resolveIntersectionTypeMembers(IntersectionType* type)
{
    // The members and properties collections are empty for intersection types. To get all properties of an intersection type use
    // getPropertiesOfType (only the language service uses this).
    SignatureVec callSignatures, constructSignatures;
    IndexInfoVec indexInfos;
    const TypeVec& types = type->types;
    // findMixins: when every constructor type is a mixin constructor, the first one counts as the one that is mixed into.
    std::vector<bool> mixinFlags;
    std::size_t constructorTypeCount = 0, mixinCount = 0;
    for (Type* t : types) {
        constructorTypeCount += getSignaturesOfType(t, SignatureKind::Construct).empty() ? 0 : 1;
        mixinFlags.push_back(isMixinConstructorType(t));
        mixinCount += mixinFlags.back() ? 1 : 0;
    }
    if (constructorTypeCount > 0 && constructorTypeCount == mixinCount) {
        *std::find(mixinFlags.begin(), mixinFlags.end(), true) = false;
        --mixinCount;
    }
    const auto appendSignatures = [&](SignatureVec& signatures, const SignatureVec& newSignatures) {
        for (Signature* sig : newSignatures) {
            bool isNew = true;
            for (Signature* s : signatures)
                if (compareSignaturesIdentical(s, sig, false, false, false, [&](Type* a, Type* b) {
                        return compareTypesIdentical(a, b);
                    }) != Ternary::False) {
                    isNew = false;
                    break;
                }
            if (isNew)
                signatures.push_back(sig);
        }
    };
    for (std::size_t i = 0; i < types.size(); ++i) {
        Type* t = types[i];
        // When an intersection type contains mixin constructor types, the construct signatures from those types are discarded
        // and their return types are mixed into the return types of all other construct signatures in the intersection type.
        // For example, the intersection type '{ new(...args: any[]) => A } & { new(s: string) => B }' has a single construct
        // signature 'new(s: string) => A & B'.
        if (!mixinFlags[i]) {
            SignatureVec signatures = getSignaturesOfType(t, SignatureKind::Construct);
            if (mixinCount > 0)
                for (Signature*& s : signatures) {
                    Signature* clone = cloneSignature(s);
                    TypeVec mixedTypes;
                    for (std::size_t j = 0; j < types.size(); ++j) {
                        if (j == i)
                            mixedTypes.push_back(getReturnTypeOfSignature(s));
                        else if (mixinFlags[j])
                            mixedTypes.push_back(
                                getReturnTypeOfSignature(getSignaturesOfType(types[j], SignatureKind::Construct)[0]));
                    }
                    clone->resolvedReturnType = getIntersectionType(mixedTypes);
                    s = clone;
                }
            appendSignatures(constructSignatures, signatures);
        }
        appendSignatures(callSignatures, getSignaturesOfType(t, SignatureKind::Call));
        for (IndexInfo* info : getIndexInfosOfType(t))
            local::appendIndexInfo(*this, indexInfos, info, false);
    }
    setStructuredTypeMembers(type, emptySymbols, std::move(callSignatures), std::move(constructSignatures),
                             std::move(indexInfos));
}

// ------------------------------------------------------------------ members of anonymous types ---

void Checker::resolveAnonymousTypeMembers(ObjectType* type)
{
    if (type->target) {
        setStructuredTypeMembers(type, emptySymbols, {}, {}, {});
        SymbolTable* members =
            createInstantiatedSymbolTable(getPropertiesOfObjectType(type->target), type->mapper, false);
        SignatureVec callSignatures =
            instantiateSignatures(getSignaturesOfType(type->target, SignatureKind::Call), type->mapper);
        SignatureVec constructSignatures =
            instantiateSignatures(getSignaturesOfType(type->target, SignatureKind::Construct), type->mapper);
        IndexInfoVec indexInfos = instantiateIndexInfos(getIndexInfosOfType(type->target), type->mapper);
        setStructuredTypeMembers(type, members, std::move(callSignatures), std::move(constructSignatures),
                                 std::move(indexInfos));
        return;
    }
    if (!type->symbol)
        return;
    Symbol* symbol = getMergedSymbol(type->symbol);
    if (symbol->flags & SymbolFlags::TypeLiteral) {
        setStructuredTypeMembers(type, emptySymbols, {}, {}, {});
        SymbolTable* members = getMembersOfSymbol(symbol);
        SignatureVec callSignatures = getSignaturesOfSymbol(members->get(InternalSymbolName::Call));
        SignatureVec constructSignatures = getSignaturesOfSymbol(members->get(InternalSymbolName::New));
        IndexInfoVec indexInfos = getIndexInfosOfSymbol(symbol);
        setStructuredTypeMembers(type, members, std::move(callSignatures), std::move(constructSignatures),
                                 std::move(indexInfos));
        return;
    }
    // Combinations of function, class, enum and module
    SymbolTable* members = getExportsOfSymbol(symbol);
    IndexInfoVec indexInfos;
    if (symbol == globalThisSymbol) {
        SymbolTable* varsOnly = createSymbolTable();
        for (const auto& entry : *members) {
            Symbol* p = entry.second;
            const bool isAmbientModuleOnly =
                (p->flags & SymbolFlags::ValueModule) && !p->declarations.empty() &&
                std::all_of(p->declarations.begin(), p->declarations.end(), [](Node* d) { return isAmbientModule(d); });
            if (!(p->flags & SymbolFlags::BlockScoped) && !isAmbientModuleOnly)
                varsOnly->set(p->escapedName, p);
        }
        members = varsOnly;
    }
    IndexInfo* baseConstructorIndexInfo = nullptr;
    setStructuredTypeMembers(type, members, {}, {}, {});
    if (symbol->flags & SymbolFlags::Class) {
        Type* baseConstructorType = getBaseConstructorTypeOfClass(getDeclaredTypeOfClassOrInterface(symbol));
        if (baseConstructorType->flags & (TypeFlags::Object | TypeFlags::Intersection | TypeFlags::TypeVariable)) {
            const SymbolVec named = getNamedMembers(members);
            Symbol* index = members->get(InternalSymbolName::Index);
            members = createSymbolTable(&named);
            if (index)
                members->set(InternalSymbolName::Index, index);
            addInheritedMembers(members, getPropertiesOfType(baseConstructorType));
        } else if (baseConstructorType == anyType) {
            baseConstructorIndexInfo = anyBaseTypeIndexInfo;
        }
    }
    if (Symbol* indexSymbol = members->get(InternalSymbolName::Index)) {
        SymbolVec siblings;
        for (const auto& entry : *members)
            siblings.push_back(entry.second);
        indexInfos = getIndexInfosOfIndexSymbol(indexSymbol, siblings);
    } else {
        if (baseConstructorIndexInfo)
            indexInfos.push_back(baseConstructorIndexInfo);
        if (symbol->flags & SymbolFlags::Enum) {
            bool hasNumbers = (getDeclaredTypeOfSymbol(symbol)->flags & TypeFlags::Enum) != 0;
            const SymbolVec properties = getPropertiesOfMembers(type->resolved);
            for (std::size_t i = 0; !hasNumbers && i < properties.size(); ++i)
                hasNumbers = (getTypeOfSymbol(properties[i])->flags & TypeFlags::NumberLike) != 0;
            if (hasNumbers)
                indexInfos.push_back(enumNumberIndexInfo);
        }
    }
    setStructuredTypeMembers(type, members, {}, {}, std::move(indexInfos));
    // We resolve the members before computing the signatures because a signature may use typeof with a qualified name expression
    // that circularly references the type we are in the process of resolving (see issue #6072). The temporarily empty signature
    // list will never be observed because a qualified name can't reference signatures.
    if (symbol->flags & (SymbolFlags::Function | SymbolFlags::Method)) {
        SignatureVec callSignatures = getSignaturesOfSymbol(symbol);
        type->resolved->callSignatures = std::move(callSignatures);
    }
    // And likewise for construct signatures for classes
    if (symbol->flags & SymbolFlags::Class) {
        InterfaceType* classType = getDeclaredTypeOfClassOrInterface(symbol);
        SignatureVec constructSignatures =
            symbol->members ? getSignaturesOfSymbol(symbol->members->get(InternalSymbolName::Constructor))
                            : SignatureVec();
        if (constructSignatures.empty())
            constructSignatures = getDefaultConstructSignatures(classType);
        type->resolved->constructSignatures = std::move(constructSignatures);
    }
}

// ------------------------------------------------------------------ mapped types ---

Type* Checker::getTypeParameterFromMappedType(MappedType* type)
{
    if (!type->typeParameter)
        type->typeParameter = getDeclaredTypeOfTypeParameter(getSymbolOfDeclaration(type->declaration->name));
    return type->typeParameter;
}

Type* Checker::getConstraintTypeFromMappedType(MappedType* type)
{
    if (!type->constraintType) {
        Type* constraint = getConstraintOfTypeParameter(getTypeParameterFromMappedType(type));
        type->constraintType = constraint ? constraint : errorType;
    }
    return type->constraintType;
}

/// The "as" type, or null.
Type* Checker::getNameTypeFromMappedType(MappedType* type)
{
    if (!type->declaration->expression)
        return nullptr;
    if (!type->nameType) {
        Type* nameType = getTypeFromTypeNode(type->declaration->expression);
        nameType = type->mapper ? instantiateType(nameType, type->mapper) : nameType;
        type->nameType = nameType;
    }
    return type->nameType;
}

Type* Checker::getTemplateTypeFromMappedType(MappedType* type)
{
    if (!type->templateType) {
        Type* templateType = errorType;
        if (type->declaration->type) {
            templateType = addOptionality(getTypeFromTypeNode(type->declaration->type), true,
                                          (getMappedTypeModifiers(type) & MappedTypeModifiers::IncludeOptional) != 0);
            if (type->mapper)
                templateType = instantiateType(templateType, type->mapper);
        }
        type->templateType = templateType;
    }
    return type->templateType;
}

bool Checker::isMappedTypeWithKeyofConstraintDeclaration(MappedType* type)
{
    const Node* constraintDeclaration = getEffectiveConstraintOfTypeParameter(type->declaration->name);
    return constraintDeclaration && constraintDeclaration->is(Kind::TypeOperator) &&
           constraintDeclaration->op == Kind::KeyOfKeyword;
}

Type* Checker::getModifiersTypeFromMappedType(MappedType* type)
{
    if (type->modifiersType)
        return type->modifiersType;
    Type* modifiersType = unknownType;
    if (isMappedTypeWithKeyofConstraintDeclaration(type)) {
        // We have a { [P in keyof T]: X }. This is a homomorphic mapped type, and T is the modifiers type. We use the declared
        // type, since a "keyof T" that is instantiated may be a union that has forgotten T.
        modifiersType = getTypeFromTypeNode(getEffectiveConstraintOfTypeParameter(type->declaration->name)->type);
        if (type->mapper)
            modifiersType = instantiateType(modifiersType, type->mapper);
    } else {
        // Otherwise, get the declared constraint type, and if the constraint type is a type parameter, get the constraint of
        // that type parameter. If the resulting type is an indexed type 'keyof T', the modifiers type is T. This enables us to
        // recognize homomorphic mapped types of the form { [P in K]: X } where K extends keyof T.
        auto* declaredType = static_cast<MappedType*>(getTypeFromTypeNodeWorker(type->declaration));
        Type* constraint = getConstraintTypeFromMappedType(declaredType);
        Type* extendedConstraint =
            constraint->flags & TypeFlags::TypeParameter ? getConstraintOfTypeParameter(getNonDistributedTypeParameter(constraint))
                                                         : constraint;
        if (extendedConstraint && (extendedConstraint->flags & TypeFlags::Index)) {
            modifiersType = static_cast<IndexType*>(extendedConstraint)->type;
            if (type->mapper)
                modifiersType = instantiateType(modifiersType, type->mapper);
        }
    }
    return type->modifiersType = modifiersType;
}

std::uint32_t Checker::getMappedTypeModifiers(MappedType* type)
{
    const Node* readonlyToken = type->declaration->token;
    const Node* questionToken = type->declaration->body;
    return (readonlyToken ? readonlyToken->is(Kind::MinusToken) ? MappedTypeModifiers::ExcludeReadonly
                                                                : MappedTypeModifiers::IncludeReadonly
                          : 0u) |
           (questionToken ? questionToken->is(Kind::MinusToken) ? MappedTypeModifiers::ExcludeOptional
                                                                : MappedTypeModifiers::IncludeOptional
                          : 0u);
}

/// Return -1, 0, or 1, where -1 means optionality is stripped (i.e. -?), 0 means optionality is unchanged, and 1 means
/// optionality is added (i.e. +?).
int Checker::getMappedTypeOptionality(MappedType* type)
{
    const std::uint32_t modifiers = getMappedTypeModifiers(type);
    return modifiers & MappedTypeModifiers::ExcludeOptional   ? -1
           : modifiers & MappedTypeModifiers::IncludeOptional ? 1
                                                              : 0;
}

/// Return -1, 0, or 1, for stripped, unchanged, or added optionality respectively. When a homomorphic mapped type doesn't modify
/// optionality, recursively consult the optionality of the type being mapped over to see if it strips or adds optionality. For
/// intersections, return -1 or 1 when all constituents strip or add optionality, otherwise return 0.
int Checker::getCombinedMappedTypeOptionality(Type* type)
{
    if (local::isObjectWith(type, ObjectFlags::Mapped)) {
        const int optionality = getMappedTypeOptionality(static_cast<MappedType*>(type));
        return optionality
                   ? optionality
                   : getCombinedMappedTypeOptionality(getModifiersTypeFromMappedType(static_cast<MappedType*>(type)));
    }
    if (type->flags & TypeFlags::Intersection) {
        const TypeVec& types = local::typesOf(type);
        const int optionality = getCombinedMappedTypeOptionality(types[0]);
        for (std::size_t i = 1; i < types.size(); ++i)
            if (getCombinedMappedTypeOptionality(types[i]) != optionality)
                return 0;
        return optionality;
    }
    return 0;
}

bool Checker::isGenericMappedType(Type* type)
{
    if (!local::isObjectWith(type, ObjectFlags::Mapped))
        return false;
    auto* mapped = static_cast<MappedType*>(type);
    Type* constraint = getConstraintTypeFromMappedType(mapped);
    if (isGenericIndexType(constraint))
        return true;
    // A mapped type is generic if the 'as' clause references generic types other than the iteration type.
    //
    // To determine this, we substitute the constraint type (that we now know isn't generic) for the iteration type and check
    // whether the resulting type is generic. For example, given a type
    //
    //   type Foo<T, K> = { [P in "a" | "b" as P extends K ? P : never]: T[P] }
    //
    // we substitute "a" | "b" for P, and the result is still generic because of K.
    Type* nameType = getNameTypeFromMappedType(mapped);
    return nameType && isGenericIndexType(instantiateType(
                           nameType, makeUnaryTypeMapper(getTypeParameterFromMappedType(mapped), constraint)));
}

Checker::MappedTypeNameTypeKind Checker::getMappedTypeNameTypeKind(MappedType* type)
{
    Type* nameType = getNameTypeFromMappedType(type);
    if (!nameType)
        return MappedTypeNameTypeKind::None;
    return isTypeAssignableTo(nameType, getTypeParameterFromMappedType(type)) ? MappedTypeNameTypeKind::Filtering
                                                                              : MappedTypeNameTypeKind::Remapping;
}

/// Return the lower bound of the key type in a mapped type. Intuitively, the lower bound includes those keys that are known to
/// always be present, for example because of constraints on type parameters (e.g. 'keyof T' for some constrained T).
Type* Checker::getLowerBoundOfKeyType(Type* type)
{
    if (type->flags & TypeFlags::Index) {
        Type* t = getApparentType(static_cast<IndexType*>(type)->type);
        if (!isGenericTupleType(t))
            return getIndexType(t);
        auto* target = static_cast<TupleType*>(getTargetOfReference(t));
        TypeVec keys;
        for (std::uint32_t i = 0; i < target->fixedLength; ++i)
            keys.push_back(getStringLiteralType(std::string_view(std::to_string(i))));
        keys.push_back(getIndexType(target->readonly ? globalReadonlyArrayType : globalArrayType));
        return getUnionType(keys);
    }
    if (type->flags & TypeFlags::Conditional) {
        auto* conditional = static_cast<ConditionalType*>(type);
        if (conditional->root->isDistributive) {
            Type* checkType = conditional->checkType;
            Type* constraint = getLowerBoundOfKeyType(checkType);
            if (constraint != checkType)
                return getConditionalTypeInstantiation(
                    conditional, prependTypeMapping(conditional->root->checkType, constraint, conditional->mapper),
                    false);
        }
        return type;
    }
    if (type->flags & TypeFlags::Union)
        return mapType(type, [&](Type* t) { return getLowerBoundOfKeyType(t); }, true);
    if (type->flags & TypeFlags::Intersection) {
        // Similarly to getTypeFromIntersectionTypeNode, we preserve the special string & {}, number & {}, and bigint & {}
        // intersections that are used to prevent subtype reduction in union types.
        const TypeVec& types = local::typesOf(type);
        if (types.size() == 2 && (types[0]->flags & (TypeFlags::String | TypeFlags::Number | TypeFlags::BigInt)) &&
            types[1] == emptyTypeLiteralType)
            return type;
        TypeVec bounds;
        for (Type* t : types)
            bounds.push_back(getLowerBoundOfKeyType(t));
        return bounds == types ? type : getIntersectionType(bounds);
    }
    return type;
}

void Checker::forEachMappedTypePropertyKeyTypeAndSignatureKeyType(Type* type, std::uint32_t include, bool stringsOnly,
                                                                  FunctionRef<void(Type*)> cb)
{
    for (Symbol* prop : getPropertiesOfType(type))
        cb(getLiteralTypeFromProperty(prop, include));
    if (type->flags & TypeFlags::Any) {
        cb(stringType);
        return;
    }
    for (IndexInfo* info : getIndexInfosOfType(type))
        if (!stringsOnly || (info->keyType->flags & (TypeFlags::String | TypeFlags::TemplateLiteral)))
            cb(info->keyType);
}

/// Resolve the members of a mapped type { [P in K]: T }
void Checker::resolveMappedTypeMembers(MappedType* type)
{
    SymbolTable* members = createSymbolTable();
    IndexInfoVec indexInfos;
    // Resolve upfront an empty set of members so recursive references see an empty set.
    setStructuredTypeMembers(type, emptySymbols, {}, {}, {});
    // In { [P in K]: T }, we refer to P as the type parameter type, K as the constraint type, and T as the template type.
    Type* typeParameter = getTypeParameterFromMappedType(type);
    Type* constraintType = getConstraintTypeFromMappedType(type);
    MappedType* mappedType = type->target ? static_cast<MappedType*>(type->target) : type;
    Type* nameType = getNameTypeFromMappedType(mappedType);
    const bool shouldLinkPropDeclarations = getMappedTypeNameTypeKind(mappedType) != MappedTypeNameTypeKind::Remapping;
    Type* templateType = getTemplateTypeFromMappedType(mappedType);
    Type* modifiersType = getApparentType(getModifiersTypeFromMappedType(type));  // The 'T' in 'keyof T'
    const std::uint32_t templateModifiers = getMappedTypeModifiers(type);

    const auto addMemberForKeyTypeWorker = [&](Type* keyType, Type* propNameType) {
        // If the current iteration type constituent is a string literal type, create a property. Otherwise, for type string
        // create a string index signature.
        if (local::isTypeUsableAsPropertyName(propNameType)) {
            Atom propName = getPropertyNameFromType(propNameType);
            // String enum members from separate enums with identical values are distinct types with the same property name. Make
            // the resulting property have a name type that is the union of those enum member types.
            if (Symbol* existingProp = members->get(propName)) {
                SymbolLinks& links = getSymbolLinks(existingProp);
                links.setNameType(getUnionType({links.property.read().nameType, propNameType}));
                links.property.write().keyType = getUnionType({links.property.read().keyType, keyType});
                return;
            }
            Symbol* modifiersProp = local::isTypeUsableAsPropertyName(keyType)
                                        ? getPropertyOfType(modifiersType, getPropertyNameFromType(keyType))
                                        : nullptr;
            const bool isOptional = (templateModifiers & MappedTypeModifiers::IncludeOptional) ||
                                    (!(templateModifiers & MappedTypeModifiers::ExcludeOptional) && modifiersProp &&
                                     (modifiersProp->flags & SymbolFlags::Optional));
            const bool isReadonly = (templateModifiers & MappedTypeModifiers::IncludeReadonly) ||
                                    (!(templateModifiers & MappedTypeModifiers::ExcludeReadonly) && modifiersProp &&
                                     isReadonlySymbol(modifiersProp));
            const bool stripOptional =
                strictNullChecks && !isOptional && modifiersProp && (modifiersProp->flags & SymbolFlags::Optional);
            const std::uint32_t lateFlag = modifiersProp ? modifiersProp->checkFlags & CheckFlags::Late : 0;
            Symbol* prop = createSymbol(SymbolFlags::Property | (isOptional ? SymbolFlags::Optional : 0u), propName,
                                        lateFlag | CheckFlags::Mapped | (isReadonly ? CheckFlags::Readonly : 0u) |
                                            (stripOptional ? CheckFlags::StripOptional : 0u));
            SymbolLinks& links = getSymbolLinks(prop);
            links.property.write().mappedType = type;
            links.setNameType(propNameType);
            links.property.write().keyType = keyType;
            if (modifiersProp) {
                links.property.write().syntheticOrigin = modifiersProp;
                // If the mapped type has an "as XXX" clause, the property name likely won't match the declaration name and
                // multiple properties may map to the same name. Thus, we attach no declarations to the symbol.
                if (shouldLinkPropDeclarations)
                    prop->declarations = modifiersProp->declarations;
            }
            members->set(propName, prop);
        } else if (isValidIndexKeyType(propNameType) ||
                   (propNameType->flags & (TypeFlags::Any | TypeFlags::Enum))) {
            Type* indexKeyType = propNameType->flags & (TypeFlags::Any | TypeFlags::String)    ? stringType
                                 : propNameType->flags & (TypeFlags::Number | TypeFlags::Enum) ? numberType
                                                                                               : propNameType;
            Type* propType = instantiateType(templateType, appendTypeMapping(type->mapper, typeParameter, keyType));
            IndexInfo* modifiersIndexInfo = getApplicableIndexInfo(modifiersType, propNameType);
            const bool isReadonly = (templateModifiers & MappedTypeModifiers::IncludeReadonly) ||
                                    (!(templateModifiers & MappedTypeModifiers::ExcludeReadonly) &&
                                     modifiersIndexInfo && modifiersIndexInfo->isReadonly);
            local::appendIndexInfo(*this, indexInfos, createIndexInfo(indexKeyType, propType, isReadonly), true);
        }
    };
    const auto addMemberForKeyType = [&](Type* keyType) {
        Type* propNameType =
            nameType ? instantiateType(nameType, appendTypeMapping(type->mapper, typeParameter, keyType)) : keyType;
        forEachType(propNameType, [&](Type* t) { addMemberForKeyTypeWorker(keyType, t); });
    };
    if (isMappedTypeWithKeyofConstraintDeclaration(type))
        // We have a { [P in keyof T]: X }
        forEachMappedTypePropertyKeyTypeAndSignatureKeyType(modifiersType, TypeFlags::StringOrNumberLiteralOrUnique,
                                                            false, addMemberForKeyType);
    else
        forEachType(getLowerBoundOfKeyType(constraintType), addMemberForKeyType);
    setStructuredTypeMembers(type, members, {}, {}, std::move(indexInfos));
}

ResolvedMembers* Checker::resolveStructuredTypeMembers(Type* type)
{
    auto* structured = static_cast<StructuredType*>(type);
    if (!structured->resolved) {
        if (type->flags & TypeFlags::Object) {
            if (type->objectFlags & ObjectFlags::Reference)
                resolveTypeReferenceMembers(static_cast<TypeReference*>(type));
            else if (type->objectFlags & ObjectFlags::ClassOrInterface)
                resolveClassOrInterfaceMembers(static_cast<InterfaceType*>(type));
            else if (type->objectFlags & ObjectFlags::ReverseMapped) {
                ResolvedMembers* resolved = resolveReverseMappedTypeMembers(static_cast<ReverseMappedType*>(type));
                if (!structured->resolved)
                    structured->resolved = resolved;
            } else if (type->objectFlags & ObjectFlags::Mapped)
                resolveMappedTypeMembers(static_cast<MappedType*>(type));
            else if (type->objectFlags & ObjectFlags::Anonymous)
                resolveAnonymousTypeMembers(static_cast<ObjectType*>(type));
        } else if (type->flags & TypeFlags::Union) {
            resolveUnionTypeMembers(static_cast<UnionType*>(type));
        } else if (type->flags & TypeFlags::Intersection) {
            resolveIntersectionTypeMembers(static_cast<IntersectionType*>(type));
        }
        // An evolving array has no members of its own.
        if (!structured->resolved)
            setStructuredTypeMembers(structured, emptySymbols, {}, {}, {});
    }
    return structured->resolved;
}

// ------------------------------------------------------------------ properties ---

/// Return properties of an object type or an empty array for other types
const SymbolVec& Checker::getPropertiesOfObjectType(Type* type)
{
    return type->flags & TypeFlags::Object ? getPropertiesOfMembers(resolveStructuredTypeMembers(type)) : noSymbols;
}

/// If the given type is an object type and that type has a property by the given name, return the symbol for that property.
/// Otherwise return undefined.
Symbol* Checker::getPropertyOfObjectType(Type* type, Atom name)
{
    if (type && (type->flags & TypeFlags::Object)) {
        Symbol* symbol = resolveStructuredTypeMembers(type)->members->get(name);
        if (symbol && symbolIsValue(symbol))
            return symbol;
    }
    return nullptr;
}

/// About how many members a type has. Those that are not made yet stay so: an inherited one counts again where it is
/// declared again.
std::size_t Checker::countMembers(Type* type)
{
    if (!(type->flags & TypeFlags::Object))
        return getPropertiesOfType(type).size();
    const ResolvedMembers* const resolved = resolveStructuredTypeMembers(type);
    SymbolTable::Later* const later = resolved->propertiesComputed ? nullptr : resolved->members->later();
    if (!later)
        return getPropertiesOfMembers(resolved).size();
    const auto* const members = static_cast<local::InstantiatedMembers*>(later);
    std::size_t count = members->source->declaredProperties.size();
    for (Type* base : members->baseTypes)
        count += countMembers(base);
    return count;
}

/// The properties of a union type are those that are present in all constituent types, so we only need to check the
/// properties of one type without index signature: the first of those with the fewest properties. Null: check them all.
Type* Checker::getTypeWithFewestProperties(UnionOrIntersectionType* type)
{
    Type* smallest = nullptr;
    std::size_t fewest = 0;
    if (type->flags & TypeFlags::Union)
        for (Type* current : type->types)
            if (getIndexInfosOfType(current).empty()) {
                const std::size_t count = countMembers(getReducedApparentType(current));
                if (!smallest || count < fewest) {
                    smallest = current;
                    fewest = count;
                }
            }
    return smallest;
}

const SymbolVec& Checker::getPropertiesOfUnionOrIntersectionType(UnionOrIntersectionType* type)
{
    if (!type->resolvedProperties) {
        SymbolTable* members = createSymbolTable();
        Type* const smallest = getTypeWithFewestProperties(type);
        for (Type* current : type->types) {
            if (smallest && current != smallest)
                continue;
            for (Symbol* prop : getPropertiesOfType(current)) {
                if (members->has(prop->escapedName))
                    continue;
                // May be undefined if the property is private
                if (Symbol* combinedProp =
                        getPropertyOfUnionOrIntersectionType(
                        type, prop->escapedName, (type->flags & TypeFlags::Intersection) != 0))
                    members->set(prop->escapedName, combinedProp);
            }
        }
        type->resolvedProperties = arena.make<SymbolVec>(getNamedMembers(members));
    }
    return *type->resolvedProperties;
}

const SymbolVec& Checker::getPropertiesOfType(Type* type)
{
    type = getReducedApparentType(type);
    return type->flags & TypeFlags::UnionOrIntersection
               ? getPropertiesOfUnionOrIntersectionType(static_cast<UnionOrIntersectionType*>(type))
               : getPropertiesOfObjectType(type);
}

Symbol* Checker::createUnionOrIntersectionProperty(UnionOrIntersectionType* containingType, Atom name,
                                                   bool skipObjectFunctionPropertyAugment)
{
    Symbol* singleProp = nullptr;
    SymbolVec propSet;  // empty while there is one property at most
    std::unordered_set<Symbol*> propSetIndex;
    TypeVec indexTypes;
    const bool isUnion = (containingType->flags & TypeFlags::Union) != 0;
    // Flags we want to propagate to the property: a property of a union is optional when one of its parts is, a property of an
    // intersection when all of them are. Only properties that can be optional count.
    bool hasOptionalFlag = false;
    std::uint32_t optionalFlag = 0;
    std::uint32_t propFlags = SymbolFlags::Property;
    std::uint32_t syntheticFlag = CheckFlags::SyntheticMethod;
    std::uint32_t checkFlags = isUnion ? 0u : CheckFlags::Readonly;
    bool mergedInstantiations = false;
    for (Type* current : containingType->types) {
        Type* type = getApparentType(current);
        if (local::isErrorType(*this, type) || (type->flags & TypeFlags::Never))
            continue;
        Symbol* prop = getPropertyOfType(type, name, skipObjectFunctionPropertyAugment);
        const std::uint32_t modifiers = prop ? getDeclarationModifierFlagsFromSymbol(prop) : 0;
        if (prop) {
            if (prop->flags & SymbolFlags::ClassMember) {
                if (!hasOptionalFlag) {
                    hasOptionalFlag = true;
                    optionalFlag = isUnion ? SymbolFlags::None : SymbolFlags::Optional;
                }
                if (isUnion)
                    optionalFlag |= prop->flags & SymbolFlags::Optional;
                else
                    optionalFlag &= prop->flags;
            }
            if (!singleProp) {
                singleProp = prop;
                if (prop->flags & SymbolFlags::Accessor)
                    propFlags = prop->flags & SymbolFlags::Accessor;
            } else if (prop != singleProp) {
                const bool isInstantiation =
                    local::getTargetSymbol(*this, prop) == local::getTargetSymbol(*this, singleProp);
                // If the symbols are instances of one another with identical types - consider the symbols equivalent and just use
                // the first one, which thus allows us to avoid eliding private members when intersecting a (this-)instantiations
                // of a class with its raw base or another instance
                if (isInstantiation && compareProperties(singleProp, prop, [](Type* a, Type* b) {
                                           return a == b ? Ternary::True : Ternary::False;
                                       }) == Ternary::True) {
                    // If we merged instantiations of a generic type, we replicate the symbol parent resetting behavior we used to
                    // do when we recorded multiple distinct symbols so that we still get, eg, "Array<T>.length" printed back and
                    // not "Array<string>.length" when we're looking at a ".length" access on a "string[] | number[]"
                    mergedInstantiations =
                        singleProp->parent &&
                        local::length(getLocalTypeParametersOfClassOrInterfaceOrTypeAlias(singleProp->parent)) != 0;
                } else {
                    if (propSet.empty()) {
                        propSet.push_back(singleProp);
                        propSetIndex.insert(singleProp);
                    }
                    if (propSetIndex.insert(prop).second)
                        propSet.push_back(prop);
                }
                // Classes made by mixins are intersections, and a property that a derived class declares again replaces the
                // other one completely: only the same accessors in all parts make an accessor.
                if ((propFlags & SymbolFlags::Accessor) &&
                    (prop->flags & SymbolFlags::Accessor) != (propFlags & SymbolFlags::Accessor))
                    propFlags = SymbolFlags::Property;
            }
            if (isUnion && isReadonlySymbol(prop))
                checkFlags |= CheckFlags::Readonly;
            else if (!isUnion && !isReadonlySymbol(prop))
                checkFlags &= ~std::uint32_t(CheckFlags::Readonly);
            // (A setter may be less accessible than its getter.)
            const std::uint32_t writeModifiers = getDeclarationModifierFlagsFromSymbol(prop, /*isWrite*/ true);
            const auto isOnly = [](std::uint32_t flags, std::uint32_t modifier) {
                return (flags & modifier) && !(flags & ModifierFlags::Public);
            };
            checkFlags |= (isOnly(modifiers, ModifierFlags::Protected) ? CheckFlags::ContainsProtected
                           : isOnly(modifiers, ModifierFlags::Private) ? CheckFlags::ContainsPrivate
                                                                       : CheckFlags::ContainsPublic) |
                          (isOnly(writeModifiers, ModifierFlags::Protected) ? CheckFlags::ContainsWriteProtected
                           : isOnly(writeModifiers, ModifierFlags::Private) ? CheckFlags::ContainsWritePrivate
                                                                            : CheckFlags::ContainsWritePublic) |
                          (modifiers & ModifierFlags::Static ? CheckFlags::ContainsStatic : 0u);
            // isPrototypeProperty
            if (!(prop->flags & SymbolFlags::Method) && !(prop->checkFlags & CheckFlags::SyntheticMethod))
                syntheticFlag = CheckFlags::SyntheticProperty;
        } else if (isUnion) {
            IndexInfo* indexInfo = isKnownSymbolName(name) ? nullptr : getApplicableIndexInfoForName(type, name);
            if (indexInfo) {
                propFlags = SymbolFlags::Property;
                checkFlags |= CheckFlags::WritePartial | (indexInfo->isReadonly ? CheckFlags::Readonly : 0u);
                Type* indexType = indexInfo->type;
                if (isTupleType(type)) {
                    indexType = getRestTypeOfTupleType(type);
                    if (!indexType)
                        indexType = undefinedType;
                }
                indexTypes.push_back(indexType);
            } else if (local::isObjectWith(type, ObjectFlags::ObjectLiteral) &&
                       !(type->objectFlags & ObjectFlags::ContainsSpread)) {
                checkFlags |= CheckFlags::WritePartial;
                indexTypes.push_back(undefinedType);
            } else {
                checkFlags |= CheckFlags::ReadPartial;
            }
        }
    }
    const auto haveCommonDeclarations = [&] {
        // getCommonDeclarationsOfSymbols
        PoolVector<Node*> common;
        for (std::size_t i = 0; i < propSet.size(); ++i) {
            const PoolVector<Node*>& own = propSet[i]->declarations;
            if (i == 0)
                common = own;
            else
                common.erase(std::remove_if(common.begin(), common.end(),
                                            [&](Node* d) { return std::find(own.begin(), own.end(), d) == own.end(); }),
                             common.end());
            if (common.empty())
                return false;
        }
        return !common.empty();
    };
    if (!singleProp)
        return nullptr;
    constexpr std::uint32_t containsNonPublic = CheckFlags::ContainsPrivate | CheckFlags::ContainsProtected;
    constexpr std::uint32_t containsWriteNonPublic = CheckFlags::ContainsWritePrivate | CheckFlags::ContainsWriteProtected;
    if (isUnion && (!propSet.empty() || (checkFlags & CheckFlags::Partial)) &&
        (checkFlags & (containsNonPublic | containsWriteNonPublic)) && !haveCommonDeclarations()) {
        // A property of a union has a private or protected declaration in one constituent, but is missing or has a different
        // declaration in another constituent: it cannot be read. If only the setter is so, the most restricted one counts.
        if (checkFlags & containsNonPublic)
            return nullptr;
        checkFlags &= ~std::uint32_t(checkFlags & CheckFlags::ContainsWritePrivate
                                         ? CheckFlags::ContainsWritePublic | CheckFlags::ContainsWriteProtected
                                         : CheckFlags::ContainsWritePublic);
    }
    if (propSet.empty() && !(checkFlags & CheckFlags::ReadPartial) && indexTypes.empty()) {
        if (!mergedInstantiations)
            return singleProp;
        // No symbol from a union/intersection should have a ".parent" property (since unions/intersections don't act as symbol
        // parents), unless that parent is "reconstituted" from the "first value declaration" on the symbol (which is likely
        // different than its instantiated parent!). They also have a ".containingType" set.
        SymbolLinks& links = getSymbolLinks(singleProp);
        Symbol* clone = local::createSymbolWithType(*this, singleProp, getTypeOfSymbol(singleProp));
        const Symbol* declared = singleProp->valueDeclaration ? singleProp->valueDeclaration->symbol : static_cast<Symbol*>(nullptr);
        clone->parent = declared ? declared->parent : nullptr;
        SymbolLinks& cloneLinks = getSymbolLinks(clone);
        cloneLinks.property.write().containingType = containingType;
        cloneLinks.mapper = links.mapper;
        cloneLinks.property.write().writeType = getWriteTypeOfSymbol(singleProp);
        return clone;
    }
    if (propSet.empty())
        propSet.push_back(singleProp);
    PoolVector<Node*> declarations;
    Type* firstType = nullptr;
    Type* nameType = nullptr;
    TypeVec propTypes, writeTypes;
    bool hasWriteTypes = false;
    Node* firstValueDeclaration = nullptr;
    bool hasNonUniformValueDeclaration = false;
    for (Symbol* prop : propSet) {
        if (!firstValueDeclaration)
            firstValueDeclaration = prop->valueDeclaration;
        else if (prop->valueDeclaration && prop->valueDeclaration != firstValueDeclaration)
            hasNonUniformValueDeclaration = true;
        for (Node* declaration : prop->declarations)
            if (std::find(declarations.begin(), declarations.end(), declaration) == declarations.end())
                declarations.push_back(declaration);
        Type* type = getTypeOfSymbol(prop);
        if (!firstType) {
            firstType = type;
            nameType = getSymbolLinks(prop).property.read().nameType;
        }
        Type* writeType = getWriteTypeOfSymbol(prop);
        if (hasWriteTypes || writeType != type) {
            if (!hasWriteTypes)
                writeTypes = propTypes;
            hasWriteTypes = true;
            writeTypes.push_back(writeType);
        }
        if (type != firstType)
            checkFlags |= CheckFlags::HasNonUniformType;
        if (isLiteralType(type) || isPatternLiteralType(type))
            checkFlags |= CheckFlags::HasLiteralType;
        if ((type->flags & TypeFlags::Never) && type != uniqueLiteralType)
            checkFlags |= CheckFlags::HasNeverType;
        propTypes.push_back(type);
    }
    propTypes.insert(propTypes.end(), indexTypes.begin(), indexTypes.end());
    Symbol* result = createSymbol(propFlags | optionalFlag, name, syntheticFlag | checkFlags);
    SymbolLinks& links = getSymbolLinks(result);
    links.property.write().containingType = containingType;
    if (!hasNonUniformValueDeclaration && firstValueDeclaration) {
        result->valueDeclaration = firstValueDeclaration;
        // Inherit information about parent type.
        if (firstValueDeclaration->symbol && firstValueDeclaration->symbol->parent)
            result->parent = firstValueDeclaration->symbol->parent;
    }
    result->declarations = std::move(declarations);
    links.setNameType(nameType);
    if (propTypes.size() > 2) {
        // When propTypes has the potential to explode in size when normalized, defer normalization until absolutely needed
        result->checkFlags |= CheckFlags::DeferredType;
        links.writeExtra().deferralParent = containingType;
        links.writeExtra().deferralConstituents = arena.make<TypeVec>(std::move(propTypes));
        links.writeExtra().deferralWriteConstituents = hasWriteTypes ? arena.make<TypeVec>(std::move(writeTypes)) : nullptr;
    } else {
        links.type = isUnion ? getUnionType(propTypes) : getIntersectionType(propTypes);
        if (hasWriteTypes)
            links.property.write().writeType = isUnion ? getUnionType(writeTypes) : getIntersectionType(writeTypes);
    }
    return result;
}

/// Return the symbol for a given property in a union or intersection type, or undefined if the property does not exist in any
/// constituent. Note that the returned property may only be present in some constituents, in which case the property is
/// flagged with CheckFlags.ReadPartial.
Symbol* Checker::getUnionOrIntersectionProperty(UnionOrIntersectionType* type, Atom name,
                                                bool skipObjectFunctionPropertyAugment)
{
    SymbolTable*& cache = skipObjectFunctionPropertyAugment ? type->propertyCacheWithoutObjectFunctionPropertyAugment
                                                            : type->propertyCache;
    if (cache)
        if (Symbol* property = cache->get(name))
            return property;
    Symbol* property = createUnionOrIntersectionProperty(type, name, skipObjectFunctionPropertyAugment);
    if (property) {
        if (!cache)
            cache = createSymbolTable();
        cache->set(name, property);
        // Propagate an entry from the non-augmented cache to the augmented cache unless the property is partial.
        if (skipObjectFunctionPropertyAugment && !(property->checkFlags & CheckFlags::Partial)) {
            if (!type->propertyCache)
                type->propertyCache = createSymbolTable();
            if (!type->propertyCache->has(name))
                type->propertyCache->set(name, property);
        }
    }
    return property;
}

Symbol* Checker::getPropertyOfUnionOrIntersectionType(UnionOrIntersectionType* type, Atom name,
                                                      bool skipObjectFunctionPropertyAugment)
{
    Symbol* property = getUnionOrIntersectionProperty(type, name, skipObjectFunctionPropertyAugment);
    // We need to filter out partial properties in union types
    return property && !(property->checkFlags & CheckFlags::ReadPartial) ? property : nullptr;
}

/// Return the symbol for the property with the given name in the given type. Creates synthetic union properties when necessary,
/// maps primitive types and type parameters are to their apparent types, and augments with properties from Object and Function
/// as appropriate.
Symbol* Checker::getPropertyOfType(Type* type, Atom name, bool skipObjectFunctionPropertyAugment,
                                   bool includeTypeOnlyMembers)
{
    type = getReducedApparentType(type);
    if (type->flags & TypeFlags::Object) {
        if (!resolvingObjectTypes.empty() && !static_cast<ObjectType*>(type)->resolved)
            if (Symbol* declared = getDeclaredPropertyOfResolvingType(type, name))
                return declared;
        ResolvedMembers* resolved = resolveStructuredTypeMembers(type);
        Symbol* symbol = resolved->members->get(name);
        if (symbol && !includeTypeOnlyMembers && type->symbol && (type->symbol->flags & SymbolFlags::ValueModule)) {
            const auto* typeOnly = getSymbolLinks(type->symbol).extra().typeOnlyExportStarMap;
            if (typeOnly && typeOnly->count(name))
                return nullptr;
        }
        if (symbol && symbolIsValue(symbol, includeTypeOnlyMembers))
            return symbol;
        if (skipObjectFunctionPropertyAugment)
            return nullptr;
        Type* functionType = type == anyFunctionType                  ? globalFunctionType
                             : !resolved->callSignatures.empty()      ? globalCallableFunctionType
                             : !resolved->constructSignatures.empty() ? globalNewableFunctionType
                                                                      : nullptr;
        if (functionType)
            if (Symbol* functionProperty = getPropertyOfObjectType(functionType, name))
                return functionProperty;
        return getPropertyOfObjectType(globalObjectType, name);
    }
    if (type->flags & TypeFlags::Intersection) {
        auto* intersection = static_cast<IntersectionType*>(type);
        if (Symbol* prop = getPropertyOfUnionOrIntersectionType(intersection, name, true))
            return prop;
        return skipObjectFunctionPropertyAugment ? nullptr
                                                 : getPropertyOfUnionOrIntersectionType(intersection, name, false);
    }
    if (type->flags & TypeFlags::Union)
        return getPropertyOfUnionOrIntersectionType(static_cast<UnionType*>(type), name,
                                                    skipObjectFunctionPropertyAugment);
    return nullptr;
}

std::uint32_t Checker::getDeclarationModifierFlagsFromSymbol(Symbol* s, bool isWrite)
{
    if (s->checkFlags & CheckFlags::Synthetic) {
        const auto contains = [&](std::uint32_t read, std::uint32_t write) { return (s->checkFlags & (isWrite ? write : read)) != 0; };
        const std::uint32_t accessModifier =
            contains(CheckFlags::ContainsPublic, CheckFlags::ContainsWritePublic)         ? ModifierFlags::Public
            : contains(CheckFlags::ContainsProtected, CheckFlags::ContainsWriteProtected) ? ModifierFlags::Protected
            : contains(CheckFlags::ContainsPrivate, CheckFlags::ContainsWritePrivate)     ? ModifierFlags::Private
                                                                                          : 0u;
        return accessModifier | (s->checkFlags & CheckFlags::ContainsStatic ? ModifierFlags::Static : 0u);
    }
    if (s->valueDeclaration) {
        const Node* declaration = isWrite ? getDeclarationOfKind(s, Kind::SetAccessor) : nullptr;
        if (!declaration && (s->flags & SymbolFlags::GetAccessor))
            declaration = getDeclarationOfKind(s, Kind::GetAccessor);
        if (!declaration)
            declaration = s->valueDeclaration;
        const std::uint32_t flags = getCombinedModifierFlags(declaration);
        return s->parent && (s->parent->flags & SymbolFlags::Class)
                   ? flags
                   : flags & ~std::uint32_t(ModifierFlags::AccessibilityModifier);
    }
    if (s->flags & SymbolFlags::Prototype)
        return ModifierFlags::Public | ModifierFlags::Static;
    return 0;
}

/// Whether Object.defineProperty makes a property that cannot be written.
static bool isReadonlyAssignmentDeclaration(Checker& c, Node* declaration)
{
    if (!declaration->is(Kind::CallExpression) || getAssignmentDeclarationKind(declaration) == AssignmentDeclarationKind::None)
        return false;
    Type* descriptor = c.checkExpressionCached(declaration->list[2]);
    if (!c.getTypeOfPropertyOfType(descriptor, intern("value")))
        return !c.getPropertyOfType(descriptor, intern("set"));
    Symbol* writable = c.getPropertyOfType(descriptor, intern("writable"));
    if (!writable)
        return true;
    const auto isFalse = [&c](const Type* type) { return type == c.falseType || type == c.regularFalseType; };
    // (The type of "writable: false" is "boolean" when nothing asks for a literal.)
    const Node* property = writable->valueDeclaration;
    return isFalse(c.getTypeOfSymbol(writable)) ||
           (property && property->is(Kind::PropertyAssignment) && isFalse(c.checkExpression(property->initializer)));
}

/// The following symbols are considered read-only: properties with a 'readonly' modifier, variables declared with 'const', get
/// accessors without matching set accessors, enum members, and unions and intersections of the above (unions and intersections
/// eagerly set the flag on creation).
bool Checker::isReadonlySymbol(Symbol* symbol)
{
    return (symbol->checkFlags & CheckFlags::Readonly) ||
           ((symbol->flags & SymbolFlags::Property) &&
            (getDeclarationModifierFlagsFromSymbol(symbol) & ModifierFlags::Readonly)) ||
           ((symbol->flags & SymbolFlags::Variable) && symbol->valueDeclaration &&
            (getCombinedNodeFlags(symbol->valueDeclaration) & NodeFlags::Constant)) ||
           ((symbol->flags & SymbolFlags::Accessor) && !(symbol->flags & SymbolFlags::SetAccessor)) ||
           (symbol->flags & SymbolFlags::EnumMember) ||
           std::any_of(symbol->declarations.begin(), symbol->declarations.end(),
                       [this](Node* d) { return isReadonlyAssignmentDeclaration(*this, d); });
}

// ------------------------------------------------------------------ signatures of types ---

const SignatureVec& Checker::getSignaturesOfStructuredType(Type* type, SignatureKind kind)
{
    // A mapped type has none: its members need not be known for that.
    if (!(type->flags & TypeFlags::StructuredType) ||
        ((type->flags & TypeFlags::Object) && (type->objectFlags & (ObjectFlags::Mapped | ObjectFlags::ReverseMapped))))
        return noSignatures;
    const ResolvedMembers* resolved = resolveStructuredTypeMembers(type);
    return kind == SignatureKind::Call ? resolved->callSignatures : resolved->constructSignatures;
}

/// Return the signatures of the given kind in the given type. Creates synthetic union signatures when necessary and maps
/// primitive types and type parameters are to their apparent types.
const SignatureVec& Checker::getSignaturesOfType(Type* type, SignatureKind kind)
{
    const SignatureVec& result = getSignaturesOfStructuredType(getReducedApparentType(type), kind);
    if (kind != SignatureKind::Call || !result.empty() || !(type->flags & TypeFlags::Union))
        return result;
    const auto known = unionArrayFallbackSignatures.find(type);
    if (known != unionArrayFallbackSignatures.end())
        return *known->second;
    // If the union is all different instantiations of a member of the global array type...
    Atom memberName = nullptr;
    const bool isArrayMember = everyType(type, [&](Type* t) {
        if (!t->symbol || !t->symbol->parent || !local::isArrayOrTupleSymbol(*this, t->symbol->parent))
            return false;
        if (!memberName)
            memberName = t->symbol->escapedName;
        return memberName == t->symbol->escapedName;
    });
    const SignatureVec* fallback = &result;
    if (isArrayMember && memberName) {
        // Transform the type from "(A[] | B[])["member"]" to "(A | B)[]["member"]" (since we pretend array is covariant anyway)
        Type* arrayArg = mapType(type, [&](Type* t) {
            Type* arrayType =
                local::isReadonlyArraySymbol(*this, t->symbol->parent) ? globalReadonlyArrayType : globalArrayType;
            return getMappedType((*static_cast<InterfaceType*>(arrayType)->typeParameters)[0],
                                 static_cast<ObjectType*>(t)->mapper);
        });
        Type* arrayType = createArrayType(
            arrayArg, someType(type, [&](Type* t) { return local::isReadonlyArraySymbol(*this, t->symbol->parent); }));
        if (Type* memberType = getTypeOfPropertyOfType(arrayType, memberName))
            fallback = &getSignaturesOfType(memberType, kind);
    }
    unionArrayFallbackSignatures[type] = fallback;
    return *fallback;
}

SignatureVec Checker::getSignaturesOfSymbol(Symbol* symbol)
{
    SignatureVec result;
    if (!symbol)
        return result;
    for (std::size_t i = 0; i < symbol->declarations.size(); ++i) {
        Node* decl = symbol->declarations[i];
        if (!isFunctionLike(decl))
            continue;
        // Don't include signature if node is the implementation of an overloaded function. A node is considered an implementation
        // node if it has a body and the previous node is of the same kind and immediately precedes the implementation node (i.e.
        // has the same parent and ends where the implementation starts). Overloads that come from JSDoc comments are nodes at the
        // place of the comment.
        if (i > 0 && decl->body) {
            const Node* previous = symbol->declarations[i - 1];
            if (decl->parent == previous->parent && decl->kind == previous->kind &&
                ((previous->flags & NodeFlags::Reparsed) ||
                 skipTrivia(getSourceFileOfNode(decl)->text, previous->end) == decl->pos))
                continue;
        }
        // If this is a function or method declaration, get the signature from the @type tag for the sake of optional parameters.
        // Exclude contextually-typed kinds because we already apply the @type tag to the context, plus applying it here to the
        // initializer would suppress checks that the two are compatible.
        Signature* signature = !isFunctionExpressionOrArrowFunction(decl) && !isObjectLiteralMethod(decl)
                                   ? getSignatureOfTypeTag(decl)
                                   : nullptr;
        result.push_back(signature ? signature : getSignatureFromDeclaration(decl));
    }
    return result;
}

/// In a JavaScript file: the signature of the function type in "@type" before a function.
Signature* Checker::getSignatureOfTypeTag(Node* node)
{
    return node && node->ext && node->ext->fullSignature ? getSingleCallSignature(getTypeFromTypeNode(node->ext->fullSignature))
                                                         : nullptr;
}

TypeVec* Checker::getTypeParametersFromDeclaration(Node* declaration)
{
    return appendTypeParameters(nullptr, getEffectiveTypeParameterDeclarations(declaration));
}

bool Checker::isJSDocOptionalParameter(const Node* node)
{
    if (!node || !isInJSFile(node) || !node->is(Kind::Parameter))
        return false;
    if (node->type && node->type->is(Kind::JSDocOptionalType))
        return true;
    const Node* host = local::getJSDocHostOfFunction(node->parent);
    if (!host || !host->ext || !node->name || !node->name->is(Kind::Identifier))
        return false;
    for (Node* doc : host->ext->jsDoc)
        for (Node* tag : doc->list)
            if (tag->is(Kind::JSDocParameterTag) && tag->name && tag->name->is(Kind::Identifier) &&
                tag->name->text == node->name->text)
                return tag->token || (tag->type && tag->type->type && tag->type->type->is(Kind::JSDocOptionalType));
    return false;
}

bool Checker::isOptionalParameter(Node* node)
{
    if (hasQuestionToken(node) || isJSDocOptionalParameter(node))
        return true;
    if (!node->is(Kind::Parameter))
        return false;
    const NodeList parameters = node->parent->list;
    const int parameterIndex = int(std::find(parameters.begin(), parameters.end(), node) - parameters.begin());
    if (node->initializer) {
        // Only consider syntactic or instantiated parameters as optional, not "void" parameters as this function is used in
        // grammar checks and checking for "void" too early results in parameter types widening too early and causes some
        // noImplicitAny errors to be lost.
        return parameterIndex >= getMinArgumentCount(getSignatureFromDeclaration(node->parent), 1 | 2);
    }
    if (Node* iife = getImmediatelyInvokedFunctionExpression(node->parent))
        return !node->type && !node->token && parameterIndex >= int(getEffectiveCallArguments(iife).size());
    return false;
}

Signature* Checker::getSignatureFromDeclaration(Node* declaration)
{
    NodeLinks& links = getNodeLinks(declaration);
    if (links.resolvedSignature)
        return links.resolvedSignature;
    SymbolVec parameters;
    std::uint32_t flags = SignatureFlags::None;
    int minArgumentCount = 0;
    Symbol* thisParameter = nullptr;
    bool hasThisParameter = false;
    const Node* iife = getImmediatelyInvokedFunctionExpression(declaration);
    const bool isJS = isInJSFile(declaration);
    if (!iife && isJS && isFunctionLikeDeclaration(declaration) &&
        !(declaration->ext && declaration->ext->fullSignature) &&
        std::none_of(declaration->list.begin(), declaration->list.end(),
                     [](Node* p) { return getEffectiveTypeAnnotationNode(p) != nullptr; }))
        flags |= SignatureFlags::IsUntypedSignatureInJSFile;

    for (std::size_t i = 0; i < declaration->list.size(); ++i) {
        Node* param = declaration->list[i];
        Symbol* paramSymbol = param->symbol;
        const Node* type = param->type;
        // Include parameter symbol instead of property symbol in the signature
        if (paramSymbol && (paramSymbol->flags & SymbolFlags::Property) && !isBindingPattern(param->name))
            if (Symbol* resolvedSymbol =
                    resolveName(param, paramSymbol->escapedName, SymbolFlags::Value, nullptr, false))
                paramSymbol = resolvedSymbol;
        if (!paramSymbol)
            paramSymbol =
                createSymbol(SymbolFlags::FunctionScopedVariable,
                             param->name && param->name->text ? param->name->text : InternalSymbolName::Missing);
        if (i == 0 && paramSymbol->escapedName == InternalSymbolName::This) {
            hasThisParameter = true;
            thisParameter = param->symbol;
        } else {
            parameters.push_back(paramSymbol);
        }
        if (type && type->is(Kind::LiteralType))
            flags |= SignatureFlags::HasLiteralTypes;
        // Record a new minimum argument count if this is not an optional parameter
        const bool isOptional = isJSDocOptionalParameter(param) || param->initializer || param->body ||
                                isRestParameter(param) || (iife && parameters.size() > iife->list.size() && !type);
        if (!isOptional)
            minArgumentCount = int(parameters.size());
    }

    // If only one accessor includes a this-type annotation, the other behaves as if it had the same type annotation
    if (isAccessor(declaration) && hasBindableName(declaration) && (!hasThisParameter || !thisParameter)) {
        const Kind otherKind = declaration->is(Kind::GetAccessor) ? Kind::SetAccessor : Kind::GetAccessor;
        if (Node* other = getDeclarationOfKind(getSymbolOfDeclaration(declaration), otherKind)) {
            const Node* parameter = getThisParameter(other);
            thisParameter = parameter ? parameter->symbol : static_cast<Symbol*>(nullptr);
        }
    }
    if (isJS && !hasThisParameter) {
        const Node* thisTag = local::getJSDocTag(local::getJSDocHostOfFunction(declaration), Kind::JSDocThisTag);
        if (thisTag && thisTag->type && thisTag->type->type) {
            thisParameter = createSymbol(SymbolFlags::FunctionScopedVariable, InternalSymbolName::This);
            getSymbolLinks(thisParameter).type = getTypeFromTypeNode(thisTag->type->type);
        }
    }

    const bool isConstructor = declaration->is(Kind::Constructor);
    TypeVec* typeParameters =
        isConstructor
            ? getDeclaredTypeOfClassOrInterface(getMergedSymbol(declaration->parent->symbol))->localTypeParameters
            : getTypeParametersFromDeclaration(declaration);
    if (hasRestParameter(declaration))
        flags |= SignatureFlags::HasRestParameter;
    if ((declaration->is(Kind::ConstructorType) && hasSyntacticModifier(declaration, ModifierFlags::Abstract)) ||
        (isConstructor && hasSyntacticModifier(declaration->parent, ModifierFlags::Abstract)))
        flags |= SignatureFlags::Abstract;
    links.resolvedSignature = createSignature(declaration, typeParameters, thisParameter, std::move(parameters),
                                              nullptr, nullptr, minArgumentCount, flags);
    return links.resolvedSignature;
}

Type* Checker::getThisTypeOfSignature(Signature* signature)
{
    return signature->thisParameter ? getTypeOfSymbol(signature->thisParameter) : nullptr;
}

// ------------------------------------------------------------------ type predicates ---

TypePredicate* Checker::createTypePredicate(TypePredicateKind kind, Atom parameterName, int parameterIndex, Type* type)
{
    auto* predicate = arena.make<TypePredicate>();
    predicate->kind = kind;
    predicate->parameterName = parameterName;
    predicate->parameterIndex = parameterIndex;
    predicate->type = type;
    return predicate;
}

TypePredicate* Checker::createTypePredicateFromTypePredicateNode(Node* node, Signature* signature)
{
    const Node* parameterName = node->name;
    Type* type = node->type ? getTypeFromTypeNode(node->type) : nullptr;
    if (parameterName->is(Kind::ThisType))
        return createTypePredicate(node->token ? TypePredicateKind::AssertsThis : TypePredicateKind::This, nullptr, -1,
                                   type);
    int index = -1;
    for (std::size_t i = 0; index < 0 && i < signature->parameters.size(); ++i)
        if (signature->parameters[i]->escapedName == parameterName->text)
            index = int(i);
    return createTypePredicate(node->token ? TypePredicateKind::AssertsIdentifier : TypePredicateKind::Identifier,
                               parameterName->text, index, type);
}

TypePredicate* Checker::getTypePredicateOfSignature(Signature* signature)
{
    if (!signature->resolvedTypePredicate) {
        TypePredicate* predicate = nullptr;
        if (signature->target) {
            TypePredicate* targetTypePredicate = getTypePredicateOfSignature(signature->target);
            predicate =
                targetTypePredicate ? instantiateTypePredicate(targetTypePredicate, signature->mapper) : nullptr;
        } else if (signature->compositeSignatures) {
            predicate = getUnionOrIntersectionTypePredicate(*signature->compositeSignatures, signature->compositeKind);
        } else if (Node* declaration = signature->declaration) {
            Node* type = getEffectiveReturnTypeNode(declaration);
            Signature* jsdocSignature = type ? nullptr : getSignatureOfTypeTag(declaration);
            TypePredicate* jsdocPredicate =
                jsdocSignature && jsdocSignature != signature ? getTypePredicateOfSignature(jsdocSignature) : nullptr;
            if (type || jsdocPredicate) {
                predicate = type && type->is(Kind::TypePredicate)
                                ? createTypePredicateFromTypePredicateNode(type, signature)
                                : jsdocPredicate;
            } else if (isFunctionLikeDeclaration(declaration) &&
                       (!signature->resolvedReturnType ||
                        (signature->resolvedReturnType->flags & TypeFlags::Boolean)) &&
                       getParameterCount(signature) > 0) {
                signature->resolvedTypePredicate = noTypePredicate;  // avoid infinite loop
                predicate = getTypePredicateFromBody(declaration);
            }
        }
        signature->resolvedTypePredicate = predicate ? predicate : noTypePredicate;
    }
    return signature->resolvedTypePredicate == noTypePredicate ? nullptr : signature->resolvedTypePredicate;
}

TypePredicate* Checker::getUnionOrIntersectionTypePredicate(const SignatureVec& signatures, std::uint32_t kind)
{
    TypePredicate* last = nullptr;
    TypeVec types;
    for (Signature* sig : signatures) {
        if (TypePredicate* pred = getTypePredicateOfSignature(sig)) {
            // Constituent type predicates must all have matching kinds. We don't create composite type predicates for
            // assertions.
            if ((pred->kind != TypePredicateKind::Identifier && pred->kind != TypePredicateKind::This) ||
                (last && (last->kind != pred->kind || last->parameterIndex != pred->parameterIndex)))
                return nullptr;
            last = pred;
            types.push_back(pred->type);
        } else {
            // In composite union signatures we permit and ignore signatures with a return type "false".
            Type* returnType = kind != TypeFlags::Intersection ? getReturnTypeOfSignature(sig) : nullptr;
            if (returnType != falseType && returnType != regularFalseType)
                return nullptr;
        }
    }
    return last ? createTypePredicate(last->kind, last->parameterName, last->parameterIndex,
                                      local::getUnionOrIntersectionType(*this, types, kind))
                : nullptr;
}

// ------------------------------------------------------------------ return types ---

Type* Checker::getReturnTypeFromAnnotation(Node* declaration)
{
    if (!declaration)
        return nullptr;
    if (declaration->is(Kind::Constructor))
        return getDeclaredTypeOfClassOrInterface(getMergedSymbol(declaration->parent->symbol));
    if (Node* typeNode = getEffectiveReturnTypeNode(declaration))
        return getTypeFromTypeNode(typeNode);
    if (declaration->is(Kind::GetAccessor) && hasBindableName(declaration)) {
        Node* setter = getDeclarationOfKind(getSymbolOfDeclaration(declaration), Kind::SetAccessor);
        if (Type* setterType = getAnnotatedAccessorType(setter))
            return setterType;
    }
    Signature* signature = getSignatureOfTypeTag(declaration);
    return signature ? getReturnTypeOfSignature(signature) : nullptr;
}

Type* Checker::getReturnTypeOfSignature(Signature* signature)
{
    if (signature->resolvedReturnType)
        return signature->resolvedReturnType;
    if (!pushTypeResolution(signature, TypeSystemPropertyName::ResolvedReturnType))
        return errorType;
    Node* declaration = signature->declaration;
    Type* type;
    if (signature->target) {
        type = instantiateType(getReturnTypeOfSignature(signature->target), signature->mapper);
    } else if (signature->compositeSignatures) {
        TypeVec types;
        for (Signature* s : *signature->compositeSignatures)
            types.push_back(getReturnTypeOfSignature(s));
        type = local::getUnionOrIntersectionType(*this, types, signature->compositeKind, UnionReduction::Subtype);
        if (signature->mapper)
            type = instantiateType(type, signature->mapper);
    } else {
        type = getReturnTypeFromAnnotation(declaration);
        if (!type)
            type = !declaration || !declaration->body || nodeIsMissing(declaration->body)
                       ? anyType
                       : getReturnTypeFromBody(declaration);
    }
    if (signature->flags & SignatureFlags::IsInnerCallChain)
        type = addOptionalTypeMarker(type);
    else if (signature->flags & SignatureFlags::IsOuterCallChain)
        type = getOptionalType(type);
    if (!popTypeResolution()) {
        if (declaration) {
            if (Node* typeNode = getEffectiveReturnTypeNode(declaration)) {
                error(typeNode, Diagnostics::Return_type_annotation_circularly_references_itself);
            } else if (noImplicitAny) {
                if (Node* name = getNameOfDeclaration(declaration))
                    error(
                        name,
                        Diagnostics::
                            _0_implicitly_has_return_type_any_because_it_does_not_have_a_return_type_annotation_and_is_referenced_directly_or_indirectly_in_one_of_its_return_expressions,
                        {declarationNameToString(name)});
                else
                    error(
                        declaration,
                        Diagnostics::
                            Function_implicitly_has_return_type_any_because_it_does_not_have_a_return_type_annotation_and_is_referenced_directly_or_indirectly_in_one_of_its_return_expressions);
            }
        }
        type = anyType;
    }
    if (!signature->resolvedReturnType)
        signature->resolvedReturnType = type;
    return signature->resolvedReturnType;
}

bool Checker::isResolvingReturnTypeOfSignature(Signature* signature)
{
    if (signature->compositeSignatures)
        for (Signature* s : *signature->compositeSignatures)
            if (isResolvingReturnTypeOfSignature(s))
                return true;
    return !signature->resolvedReturnType &&
           findResolutionCycleStartIndex(signature, TypeSystemPropertyName::ResolvedReturnType) >= 0;
}

Type* Checker::tryGetRestTypeOfSignature(Signature* signature)
{
    if (!(signature->flags & SignatureFlags::HasRestParameter))
        return nullptr;
    Type* sigRestType = getTypeOfSymbol(signature->parameters.back());
    Type* restType = isTupleType(sigRestType) ? getRestTypeOfTupleType(sigRestType) : sigRestType;
    return restType ? getIndexTypeOfType(restType, numberType) : nullptr;
}

// ------------------------------------------------------------------ type arguments and instantiations of signatures ---

/// Gets the minimum number of type arguments needed to satisfy all non-optional type parameters.
int Checker::getMinTypeArgumentCount(const TypeVec* typeParameters)
{
    int minTypeArgumentCount = 0;
    if (typeParameters)
        for (std::size_t i = 0; i < typeParameters->size(); ++i)
            if (!hasTypeParameterDefault((*typeParameters)[i]))
                minTypeArgumentCount = int(i) + 1;
    return minTypeArgumentCount;
}

/// Fill in default types for unsupplied type arguments. If "typeArguments" is undefined when a default type is supplied, a new
/// list will be created. "isJavaScriptImplicitAny" fills in "any" in place of the unknown type.
TypeVec* Checker::fillMissingTypeArguments(const TypeVec* typeArguments, const TypeVec* typeParameters,
                                           int minTypeArgumentCount, bool isJavaScriptImplicitAny)
{
    const std::size_t numTypeParameters = local::length(typeParameters);
    if (!numTypeParameters)
        return arena.make<TypeVec>();
    const std::size_t numTypeArguments = local::length(typeArguments);
    TypeVec* result = typeArguments ? arena.make<TypeVec>(*typeArguments) : nullptr;
    if (isJavaScriptImplicitAny ||
        (int(numTypeArguments) >= minTypeArgumentCount && numTypeArguments <= numTypeParameters)) {
        if (!result)
            result = arena.make<TypeVec>();
        // Map invalid forward references in default types to the error type
        result->resize(std::max(numTypeArguments, numTypeParameters), errorType);
        Type* baseDefaultType = isJavaScriptImplicitAny ? anyType : unknownType;
        for (std::size_t i = numTypeArguments; i < numTypeParameters; ++i) {
            Type* defaultType = getDefaultFromTypeParameter((*typeParameters)[i]);
            if (isJavaScriptImplicitAny && defaultType &&
                (isTypeIdenticalTo(defaultType, unknownType) || isTypeIdenticalTo(defaultType, emptyObjectType)))
                defaultType = anyType;
            (*result)[i] =
                defaultType ? instantiateType(defaultType, createTypeMapper(*typeParameters, result)) : baseDefaultType;
        }
        result->resize(numTypeParameters);
    }
    return result;
}

bool Checker::hasCorrectTypeArgumentArity(Signature* signature, NodeList typeArguments)
{
    // If the user supplied type arguments, but the number of type arguments does not match the declared number of type
    // parameters, the call has an incorrect arity.
    return typeArguments.empty() || (int(typeArguments.size()) >= getMinTypeArgumentCount(signature->typeParameters) &&
                                     typeArguments.size() <= local::length(signature->typeParameters));
}

Signature* Checker::getSignatureInstantiation(Signature* signature, const TypeVec* typeArguments, bool isJavascript,
                                              const TypeVec* inferredTypeParameters)
{
    Signature* instantiatedSignature = getSignatureInstantiationWithoutFillingInTypeArguments(
        signature, fillMissingTypeArguments(typeArguments, signature->typeParameters,
                                            getMinTypeArgumentCount(signature->typeParameters), isJavascript));
    if (inferredTypeParameters) {
        if (Signature* returnSignature =
                getSingleCallOrConstructSignature(getReturnTypeOfSignature(instantiatedSignature))) {
            Signature* newReturnSignature = cloneSignature(returnSignature);
            newReturnSignature->typeParameters = arena.make<TypeVec>(*inferredTypeParameters);
            auto* newReturnType = static_cast<ObjectType*>(getOrCreateTypeFromSignature(newReturnSignature));
            newReturnType->mapper = instantiatedSignature->mapper;
            Signature* newInstantiatedSignature = cloneSignature(instantiatedSignature);
            newInstantiatedSignature->resolvedReturnType = newReturnType;
            return newInstantiatedSignature;
        }
    }
    return instantiatedSignature;
}

Signature* Checker::getSignatureInstantiationWithoutFillingInTypeArguments(Signature* signature,
                                                                           const TypeVec* typeArguments)
{
    if (!signature->instantiations)
        signature->instantiations = arena.make<IdMap<Signature*>>();
    const IdKey id = getTypeListId(typeArguments);
    const auto found = signature->instantiations->find(id);
    if (found != signature->instantiations->end())
        return found->second;
    Signature* instantiation = createSignatureInstantiation(signature, typeArguments);
    (*signature->instantiations)[id] = instantiation;
    return instantiation;
}

Signature* Checker::createSignatureInstantiation(Signature* signature, const TypeVec* typeArguments)
{
    // getTypeParametersForMapper
    TypeVec typeParameters;
    if (signature->typeParameters)
        for (Type* tp : *signature->typeParameters) {
            TypeMapper* own = tp->flags & TypeFlags::TypeParameter ? static_cast<TypeParameter*>(tp)->mapper : nullptr;
            typeParameters.push_back(own ? instantiateType(tp, own) : tp);
        }
    return instantiateSignature(signature, createTypeMapper(typeParameters, typeArguments), true);
}

Signature* Checker::getErasedSignature(Signature* signature)
{
    if (!signature->typeParameters)
        return signature;
    if (!signature->erasedSignatureCache) {
        // Create an instantiation of the signature where all type arguments are the any type.
        Signature* erased = instantiateSignature(signature, createTypeEraser(*signature->typeParameters), true);
        signature->erasedSignatureCache = erased;
    }
    return signature->erasedSignatureCache;
}

Signature* Checker::getCanonicalSignature(Signature* signature)
{
    if (!signature->typeParameters)
        return signature;
    if (!signature->canonicalSignatureCache) {
        // Create an instantiation of the signature where each unconstrained type parameter is replaced with its original. Each
        // constrained type parameter is replaced with its constraint.
        // Note that because some generic call signatures have scopes where some type parameters are independent of others, the
        // original type parameters are used, so that signatures with the same origin are related without inference.
        TypeVec typeArguments;
        for (Type* tp : *signature->typeParameters) {
            TypeParameter* target =
                tp->flags & TypeFlags::TypeParameter ? static_cast<TypeParameter*>(tp)->target : nullptr;
            typeArguments.push_back(target && !getConstraintOfTypeParameter(target) ? target : tp);
        }
        Signature* canonical = getSignatureInstantiation(signature, &typeArguments, isInJSFile(signature->declaration));
        signature->canonicalSignatureCache = canonical;
    }
    return signature->canonicalSignatureCache;
}

Signature* Checker::getBaseSignature(Signature* signature)
{
    TypeVec* typeParameters = signature->typeParameters;
    if (!typeParameters)
        return signature;
    if (signature->baseSignatureCache)
        return signature->baseSignatureCache;
    TypeVec constraints;
    for (Type* tp : *typeParameters) {
        Type* constraint = getConstraintOfTypeParameter(tp);
        constraints.push_back(constraint ? constraint : unknownType);
    }
    TypeMapper* baseConstraintMapper = createTypeMapper(*typeParameters, &constraints);
    TypeVec baseConstraints = instantiateTypes(*typeParameters, baseConstraintMapper);
    // Run N type params thru the immediate constraint mapper up to N times - this way their inter-constraint references are
    // normalized
    for (std::size_t i = 0; i + 1 < typeParameters->size(); ++i)
        baseConstraints = instantiateTypes(baseConstraints, baseConstraintMapper);
    // and then apply a type eraser to remove any remaining circularly dependent type parameters
    baseConstraints = instantiateTypes(baseConstraints, createTypeEraser(*typeParameters));
    return signature->baseSignatureCache =
               instantiateSignature(signature, createTypeMapper(*typeParameters, &baseConstraints), true);
}

Type* Checker::getOrCreateTypeFromSignature(Signature* signature, const TypeVec* outerTypeParameters)
{
    // There are two ways to declare a construct signature, one is by declaring a class constructor using the constructor
    // keyword, and the other is declaring a bare construct signature in an object type literal or interface (using the new
    // keyword). Each way of declaring a constructor will result in a different declaration kind.
    if (!signature->isolatedSignatureType) {
        Node* declaration = signature->declaration;
        // If declaration is undefined, it is likely to be the signature of the default constructor.
        const bool isConstructor = !declaration || declaration->is(Kind::Constructor) ||
                                   declaration->is(Kind::ConstructSignature) || declaration->is(Kind::ConstructorType);
        // The type must have a symbol with a "Function" flag and a declaration in order to be correctly flagged as possibly
        // containing type variables by "couldContainTypeVariables"
        ObjectType* type = createObjectType(ObjectFlags::Anonymous | ObjectFlags::SingleSignatureType,
                                            createSymbol(SymbolFlags::Function, InternalSymbolName::Function));
        if (declaration && !nodeIsSynthesized(declaration)) {
            type->symbol->declarations = {declaration};
            type->symbol->valueDeclaration = declaration;
        }
        if (outerTypeParameters)
            type->outerTypeParameters = arena.make<TypeVec>(*outerTypeParameters);
        else if (declaration)
            type->outerTypeParameters = getOuterTypeParameters(declaration, true);
        setStructuredTypeMembers(type, emptySymbols, isConstructor ? SignatureVec() : SignatureVec{signature},
                                 isConstructor ? SignatureVec{signature} : SignatureVec(), {});
        signature->isolatedSignatureType = type;
    }
    return signature->isolatedSignatureType;
}

// ------------------------------------------------------------------ index signatures ---

IndexInfo* Checker::createIndexInfo(Type* keyType, Type* type, bool isReadonly, Node* declaration,
                                    PoolVector<Node*> components)
{
    auto* info = arena.make<IndexInfo>();
    info->keyType = keyType;
    info->type = type;
    info->isReadonly = isReadonly;
    info->declaration = declaration;
    info->components = std::move(components);
    return info;
}

const IndexInfoVec& Checker::getIndexInfosOfStructuredType(Type* type)
{
    return type->flags & TypeFlags::StructuredType ? resolveStructuredTypeMembers(type)->indexInfos : noIndexInfos;
}

const IndexInfoVec& Checker::getIndexInfosOfType(Type* type)
{
    return getIndexInfosOfStructuredType(getReducedApparentType(type));
}

/// Return the indexing info of the given kind in the given type. Creates synthetic union/intersection index infos when
/// necessary, maps primitive types and type parameters are to their apparent types, and augments with properties from Object
/// and Function as appropriate.
IndexInfo* Checker::getIndexInfoOfType(Type* type, Type* keyType)
{
    return local::findIndexInfo(getIndexInfosOfType(type), keyType);
}

Type* Checker::getIndexTypeOfType(Type* type, Type* keyType)
{
    IndexInfo* info = getIndexInfoOfType(type, keyType);
    return info ? info->type : nullptr;
}

bool Checker::isApplicableIndexType(Type* source, Type* target)
{
    // A 'string' index signature applies to types assignable to 'string' or 'number', and a 'number' index signature applies to
    // types assignable to 'number' and numeric string literal types.
    return isTypeAssignableTo(source, target) || (target == stringType && isTypeAssignableTo(source, numberType)) ||
           (target == numberType && (source == numericStringType ||
                                     ((source->flags & TypeFlags::StringLiteral) &&
                                      isNumericLiteralName(str(static_cast<LiteralType*>(source)->stringValue)))));
}

IndexInfo* Checker::findApplicableIndexInfo(const IndexInfoVec& indexInfos, Type* keyType)
{
    // Index signatures applicable to a given key type: explicit ones for the key type first, 'string' only when there is no
    // other one.
    IndexInfo* stringIndexInfo = nullptr;
    IndexInfoVec applicableInfos;
    for (IndexInfo* info : indexInfos) {
        if (info->keyType == stringType)
            stringIndexInfo = info;
        else if (isApplicableIndexType(keyType, info->keyType))
            applicableInfos.push_back(info);
    }
    if (applicableInfos.size() > 1) {
        // When more than one index signature is applicable we create a synthetic IndexInfo. Instead of computing the intersected
        // key type, we just use unknownType for the key as nothing actually depends on the keyType property of the returned
        // IndexInfo.
        TypeVec types;
        bool isReadonly = true;
        for (IndexInfo* info : applicableInfos) {
            types.push_back(info->type);
            isReadonly = isReadonly && info->isReadonly;
        }
        return createIndexInfo(unknownType, getIntersectionType(types), isReadonly);
    }
    if (!applicableInfos.empty())
        return applicableInfos[0];
    return stringIndexInfo && isApplicableIndexType(keyType, stringType) ? stringIndexInfo : nullptr;
}

IndexInfoVec Checker::getApplicableIndexInfos(Type* type, Type* keyType)
{
    IndexInfoVec result;
    for (IndexInfo* info : getIndexInfosOfType(type))
        if (isApplicableIndexType(keyType, info->keyType))
            result.push_back(info);
    return result;
}

IndexInfo* Checker::getApplicableIndexInfo(Type* type, Type* keyType)
{
    return findApplicableIndexInfo(getIndexInfosOfType(type), keyType);
}

IndexInfo* Checker::getApplicableIndexInfoForName(Type* type, Atom name)
{
    const IndexInfoVec& infos = getIndexInfosOfType(type);
    // Most types have no index signature: no literal type is made for them.
    return infos.empty()
               ? nullptr
               : findApplicableIndexInfo(infos, isKnownSymbolName(name) ? esSymbolType : getStringLiteralType(name));
}

Symbol* Checker::getIndexSymbol(Symbol* symbol)
{
    return symbol->members ? getMembersOfSymbol(symbol)->get(InternalSymbolName::Index) : nullptr;
}

bool Checker::isValidIndexKeyType(Type* type)
{
    if ((type->flags & (TypeFlags::String | TypeFlags::Number | TypeFlags::ESSymbol)) || isPatternLiteralType(type))
        return true;
    if (!(type->flags & TypeFlags::Intersection) || isGenericType(type))
        return false;
    const auto& types = local::typesOf(type);
    return std::any_of(types.begin(), types.end(), [this](Type* t) { return isValidIndexKeyType(t); });
}

IndexInfoVec Checker::getIndexInfosOfSymbol(Symbol* symbol)
{
    Symbol* indexSymbol = getIndexSymbol(symbol);
    if (!indexSymbol)
        return {};
    SymbolVec siblings;
    for (const auto& entry : *getMembersOfSymbol(symbol))
        siblings.push_back(entry.second);
    return getIndexInfosOfIndexSymbol(indexSymbol, siblings);
}

/// Note intentional similarities to index signature building in checkObjectLiteral for parity
IndexInfoVec Checker::getIndexInfosOfIndexSymbol(Symbol* indexSymbol, const SymbolVec& siblingSymbols)
{
    IndexInfoVec indexInfos;
    // What computed names imply, for the keys string, number and symbol in this order.
    Type* const keyTypes[3] = {stringType, numberType, esSymbolType};
    bool hasComputed[3] = {false, false, false};
    bool readonlyComputed[3] = {true, true, true};
    SymbolVec allPropertySymbols;
    for (Node* declaration : indexSymbol->declarations) {
        if (declaration->is(Kind::IndexSignature)) {
            if (declaration->list.size() != 1 || !declaration->list[0]->type)
                continue;
            forEachType(getTypeFromTypeNode(declaration->list[0]->type), [&](Type* keyType) {
                if (isValidIndexKeyType(keyType) && !local::findIndexInfo(indexInfos, keyType))
                    indexInfos.push_back(
                        createIndexInfo(keyType, declaration->type ? getTypeFromTypeNode(declaration->type) : anyType,
                                        hasEffectiveModifier(declaration, ModifierFlags::Readonly), declaration));
            });
        } else if (local::hasLateBindableIndexSignature(*this, declaration)) {
            Type* keyType = local::getTypeOfLateBindableName(*this, local::getDeclarationNameOfMember(declaration));
            // Explicit index for key type takes priority
            if (local::findIndexInfo(indexInfos, keyType) || !isTypeAssignableTo(keyType, stringNumberSymbolType))
                continue;
            const int key = isTypeAssignableTo(keyType, numberType)     ? 1
                            : isTypeAssignableTo(keyType, esSymbolType) ? 2
                                                                        : 0;
            hasComputed[key] = true;
            if (!hasReadonlyModifier(declaration))
                readonlyComputed[key] = false;
            allPropertySymbols.push_back(declaration->symbol);
        }
    }
    for (Symbol* sibling : siblingSymbols)
        if (sibling != indexSymbol)
            allPropertySymbols.push_back(sibling);
    // aggregate similar index infos implied to be the same key to the same combined index info
    for (int key = 0; key < 3; ++key)
        if (hasComputed[key] && !local::findIndexInfo(indexInfos, keyTypes[key]))
            indexInfos.push_back(
                local::getObjectLiteralIndexInfo(*this, readonlyComputed[key], allPropertySymbols, keyTypes[key]));
    return indexInfos;
}

// ------------------------------------------------------------------ constraints ---

bool Checker::isThisTypeParameter(Type* type)
{
    return (type->flags & TypeFlags::TypeParameter) && static_cast<TypeParameter*>(type)->isThisType;
}

/// The type node after "extends" of a type parameter, or null.
Node* Checker::getConstraintDeclaration(Type* typeParameter)
{
    if (typeParameter->symbol)
        for (Node* declaration : typeParameter->symbol->declarations)
            if (declaration->is(Kind::TypeParameter))
                if (Node* constraint = getEffectiveConstraintOfTypeParameter(declaration))
                    return constraint;
    return nullptr;
}

/// The constraint that the place of "infer T" implies.
Type* Checker::getInferredTypeParameterConstraint(TypeParameter* typeParameter, bool omitTypeReferences)
{
    TypeVec inferences;
    if (!typeParameter->symbol)
        return nullptr;
    for (Node* declaration : typeParameter->symbol->declarations) {
        Node* inferNode = declaration->parent;
        if (!inferNode || !inferNode->is(Kind::InferType))
            continue;
        // When an 'infer T' declaration is immediately contained in a type reference node (such as 'Foo<infer T>'), T's
        // constraint is inferred from the constraint of the corresponding type parameter in 'Foo'. When multiple 'infer T'
        // declarations are present, we form an intersection of the inferred constraint types.
        Node* child = inferNode;
        Node* grandParent = inferNode->parent;
        while (grandParent && grandParent->is(Kind::ParenthesizedType)) {
            child = grandParent;
            grandParent = grandParent->parent;
        }
        if (!grandParent)
            continue;
        if (grandParent->is(Kind::TypeReference) && !omitTypeReferences) {
            const TypeVec* typeParameters = local::getTypeParametersForTypeReferenceOrImport(*this, grandParent);
            if (!typeParameters)
                continue;
            const NodeList typeArguments = grandParent->typeArguments();
            const std::size_t index =
                std::size_t(std::find(typeArguments.begin(), typeArguments.end(), child) - typeArguments.begin());
            Type* declaredConstraint =
                index < typeParameters->size() ? getConstraintOfTypeParameter((*typeParameters)[index]) : nullptr;
            if (!declaredConstraint)
                continue;
            // Type parameter constraints can reference other type parameters so constraints need to be instantiated. If
            // instantiation produces the type parameter itself, we discard that inference. For example, in
            //   type Foo<T extends string, U extends T> = [T, U];
            //   type Bar<T> = T extends Foo<infer X, infer X> ? Foo<X, X> : T;
            // the instantiated constraint for U is X, so we discard that inference.
            PoolVector<PoolFunction<Type*()>> targets;
            for (std::size_t i = 0; i < typeParameters->size(); ++i)
                targets.push_back([this, grandParent, typeParameters, i] {
                    return local::getEffectiveTypeArgumentAtIndex(*this, grandParent, *typeParameters, i);
                });
            Type* constraint =
                instantiateType(declaredConstraint, makeDeferredTypeMapper(*typeParameters, std::move(targets)));
            if (constraint != typeParameter)
                inferences.push_back(constraint);
        } else if (((grandParent->is(Kind::Parameter) || grandParent->is(Kind::NamedTupleMember)) &&
                    grandParent->token) ||
                   grandParent->is(Kind::RestType)) {
            // When an 'infer T' declaration is immediately contained in a rest parameter declaration, a rest type or a named rest
            // tuple element, we infer an 'unknown[]' constraint.
            inferences.push_back(createArrayType(unknownType));
        } else if (grandParent->is(Kind::TemplateLiteralTypeSpan)) {
            // When an 'infer T' declaration is immediately contained in a string template type, we infer a 'string' constraint.
            inferences.push_back(stringType);
        } else if (grandParent->is(Kind::TypeParameter) && grandParent->parent->is(Kind::MappedType)) {
            // When an 'infer T' declaration is in the constraint position of a mapped type, we infer a 'keyof any' constraint.
            inferences.push_back(stringNumberSymbolType);
        } else if (grandParent->is(Kind::MappedType) && grandParent->type &&
                   skipTypeParentheses(grandParent->type) == inferNode &&
                   grandParent->parent->is(Kind::ConditionalType) && grandParent->parent->type == grandParent &&
                   grandParent->parent->expression->is(Kind::MappedType) && grandParent->parent->expression->type) {
            // When an 'infer T' declaration is the template of a mapped type, and that mapped type is the extends clause of a
            // conditional whose check type is also a mapped type, give it a constraint equal to the template of the check type's
            // mapped type
            Node* checkMappedType = grandParent->parent->expression;
            Type* nodeType = getTypeFromTypeNode(checkMappedType->type);
            Node* keyDeclaration = checkMappedType->name;
            Type* keyType = keyDeclaration->type ? getTypeFromTypeNode(keyDeclaration->type) : stringNumberSymbolType;
            inferences.push_back(instantiateType(
                nodeType,
                makeUnaryTypeMapper(getDeclaredTypeOfTypeParameter(getSymbolOfDeclaration(keyDeclaration)), keyType)));
        }
    }
    return inferences.empty() ? nullptr : getIntersectionType(inferences);
}

/// This is a worker function. Use getConstraintOfTypeParameter which guards against circular constraints.
Type* Checker::getConstraintFromTypeParameter(TypeParameter* typeParameter)
{
    if (!typeParameter->constraint) {
        Type* constraint;
        if (typeParameter->target) {
            Type* targetConstraint = getConstraintOfTypeParameter(typeParameter->target);
            constraint = targetConstraint ? instantiateType(targetConstraint, typeParameter->mapper) : nullptr;
        } else if (Node* constraintDeclaration = getConstraintDeclaration(typeParameter)) {
            constraint = getTypeFromTypeNode(constraintDeclaration);
            // Allow errorType to propagate to keep downstream errors suppressed
            if ((constraint->flags & TypeFlags::Any) && !local::isErrorType(*this, constraint))
                // use stringNumberSymbolType as the base constraint for mapped type key constraints (unknown isn't assignable to
                // that, but any was), use unknown otherwise
                constraint =
                    constraintDeclaration->parent->parent->is(Kind::MappedType) ? stringNumberSymbolType : unknownType;
        } else {
            constraint = getInferredTypeParameterConstraint(typeParameter);
        }
        typeParameter->constraint = constraint ? constraint : noConstraintType;
    }
    return typeParameter->constraint == noConstraintType ? nullptr : typeParameter->constraint;
}

Symbol* Checker::getParentSymbolOfTypeParameter(TypeParameter* type)
{
    const Node* declaration = getDeclarationOfKind(type->symbol, Kind::TypeParameter);
    return declaration && declaration->parent ? getSymbolOfNode(declaration->parent) : nullptr;
}

Type* Checker::getConstraintOfType(Type* type)
{
    if (type->flags & TypeFlags::TypeParameter)
        return getConstraintOfTypeParameter(type);
    if (type->flags & TypeFlags::IndexedAccess)
        return getConstraintOfIndexedAccess(static_cast<IndexedAccessType*>(type));
    if (type->flags & TypeFlags::Conditional)
        return getConstraintOfConditionalType(static_cast<ConditionalType*>(type));
    return getBaseConstraintOfType(type);
}

Type* Checker::getConstraintOfTypeParameter(Type* typeParameter)
{
    // (Of a signature in a mapper the "type parameter" can be any type: getTypeParametersForMapper.)
    return hasNonCircularBaseConstraint(typeParameter) && (typeParameter->flags & TypeFlags::TypeParameter)
               ? getConstraintFromTypeParameter(static_cast<TypeParameter*>(typeParameter))
               : nullptr;
}

Type* Checker::getConstraintOfIndexedAccess(IndexedAccessType* type)
{
    return hasNonCircularBaseConstraint(type) ? getConstraintFromIndexedAccess(type) : nullptr;
}

Type* Checker::getConstraintFromIndexedAccess(IndexedAccessType* type)
{
    // For indexed access types of the form { [P in K]: E }[X], where K is non-generic and X is generic, we substitute an
    // instantiation of E where P is replaced with X.
    if (local::isMappedTypeGenericIndexedAccess(*this, type))
        return substituteIndexedMappedType(static_cast<MappedType*>(type->objectType), type->indexType);
    Type* indexConstraint = getSimplifiedTypeOrConstraint(type->indexType);
    if (indexConstraint && indexConstraint != type->indexType)
        if (Type* indexedAccess = getIndexedAccessTypeOrUndefined(type->objectType, indexConstraint, type->accessFlags))
            return indexedAccess;
    Type* objectConstraint = getSimplifiedTypeOrConstraint(type->objectType);
    if (objectConstraint && objectConstraint != type->objectType)
        return getIndexedAccessTypeOrUndefined(objectConstraint, type->indexType, type->accessFlags);
    return nullptr;
}

Type* Checker::getDefaultConstraintOfConditionalType(ConditionalType* type)
{
    if (!type->resolvedDefaultConstraint) {
        // An "any" branch of a conditional type would normally be viral - specifically, without special handling here, a
        // conditional type with a single branch of type "any" would be assignable to anything, since its constraint would resolve
        // as "any". To allow this to work, we only use the other branch.
        Type* trueConstraint = getInferTrueTypeFromConditionalType(type);
        Type* falseConstraint = getFalseTypeFromConditionalType(type);
        type->resolvedDefaultConstraint = isTypeAny(trueConstraint) ? falseConstraint
                                          : isTypeAny(falseConstraint)
                                              ? trueConstraint
                                              : getUnionType({trueConstraint, falseConstraint});
    }
    return type->resolvedDefaultConstraint;
}

Type* Checker::getConstraintOfDistributiveConditionalType(ConditionalType* type)
{
    if (type->constraintOfDistributiveComputed)
        return type->resolvedConstraintOfDistributive;
    // Check if we have a conditional type of the form 'T extends U ? X : Y', where T is a constrained type parameter. If so,
    // create an instantiation of the conditional type where T is replaced with its constraint. We do this because if the
    // constraint is a union type it will be distributed over the conditional type and possibly reduced. For example,
    // 'T extends undefined ? never : T' where 'T extends string | undefined' reduces to 'string'.
    if (type->root->isDistributive && type->caches.read().restrictiveInstantiation != type) {
        Type* simplified = getSimplifiedType(type->checkType, false);
        Type* constraint = simplified == type->checkType ? getConstraintOfType(simplified) : simplified;
        if (constraint && constraint != type->checkType) {
            TypeMapper* mapper = prependTypeMapping(type->root->checkType, constraint, type->mapper);
            Type* instantiated = getConditionalTypeInstantiation(type, mapper, true);
            if (!(instantiated->flags & TypeFlags::Never)) {
                type->constraintOfDistributiveComputed = true;
                return type->resolvedConstraintOfDistributive = instantiated;
            }
        }
    }
    type->constraintOfDistributiveComputed = true;
    return type->resolvedConstraintOfDistributive = nullptr;
}

Type* Checker::getConstraintFromConditionalType(ConditionalType* type)
{
    Type* constraint = getConstraintOfDistributiveConditionalType(type);
    return constraint ? constraint : getDefaultConstraintOfConditionalType(type);
}

Type* Checker::getConstraintOfConditionalType(ConditionalType* type)
{
    return hasNonCircularBaseConstraint(type) ? getConstraintFromConditionalType(type) : nullptr;
}

Type* Checker::getEffectiveConstraintOfIntersection(const TypeVec& types, bool targetIsUnion)
{
    TypeVec constraints;
    bool hasDisjointDomainType = false;
    const auto isDisjoint = [&](Type* t) {
        return (t->flags & TypeFlags::DisjointDomains) || isEmptyAnonymousObjectType(t);
    };
    for (Type* t : types) {
        if (t->flags & TypeFlags::Instantiable) {
            // We keep following constraints as long as we have an instantiable type that is known not to be circular or infinite
            // (hence we stop on index access types).
            Type* constraint = getConstraintOfType(t);
            while (constraint &&
                   (constraint->flags & (TypeFlags::TypeParameter | TypeFlags::Index | TypeFlags::Conditional)))
                constraint = getConstraintOfType(constraint);
            if (constraint) {
                constraints.push_back(constraint);
                if (targetIsUnion)
                    constraints.push_back(t);
            }
        } else if (isDisjoint(t)) {
            hasDisjointDomainType = true;
        }
    }
    // If the target is a union type or if we are intersecting with types belonging to one of the disjoint domains, we may end up
    // producing a constraint that hasn't been examined before.
    if (constraints.empty() || !(targetIsUnion || hasDisjointDomainType))
        return nullptr;
    if (hasDisjointDomainType)
        // We add any types belong to one of the disjoint domains because they might cause the final intersection operation to
        // reduce the union constraints.
        for (Type* t : types)
            if (isDisjoint(t))
                constraints.push_back(t);
    // The source types were normalized; ensure the result is normalized too.
    return getNormalizedType(getIntersectionType(constraints, IntersectionFlags::NoConstraintReduction), false);
}

Type* Checker::getBaseConstraintOfType(Type* type)
{
    if ((type->flags & (TypeFlags::InstantiableNonPrimitive | TypeFlags::UnionOrIntersection |
                        TypeFlags::TemplateLiteral | TypeFlags::StringMapping | TypeFlags::Index)) ||
        isGenericTupleType(type)) {
        Type* constraint = getResolvedBaseConstraint(type);
        return constraint != noConstraintType && constraint != circularConstraintType ? constraint : nullptr;
    }
    return nullptr;
}

/// This is similar to getBaseConstraintOfType except it returns the input type if there's no base constraint, instead of
/// undefined. It also doesn't map indexes to string, as where this is used this would be unneeded (and likely undesirable).
Type* Checker::getBaseConstraintOrType(Type* type)
{
    Type* constraint = getBaseConstraintOfType(type);
    return constraint ? constraint : type;
}

bool Checker::hasNonCircularBaseConstraint(Type* type)
{
    return getResolvedBaseConstraint(type) != circularConstraintType;
}

bool Checker::hasNonCircularConstraint(Type* typeParameter)
{
    return hasNonCircularBaseConstraint(typeParameter);
}

/// Return the resolved base constraint of a type variable. The noConstraintType singleton is returned if the type variable has
/// no constraint, and the circularConstraintType singleton is returned if the constraint circularly references the type variable.
Type* Checker::getResolvedBaseConstraint(Type* type)
{
    PoolVector<BaseConstraintFrame> stack;
    return getResolvedBaseConstraint(type, stack);
}

Type* Checker::getResolvedBaseConstraint(Type* type, PoolVector<BaseConstraintFrame>& stack)
{
    if (type->resolvedBaseConstraint)
        return type->resolvedBaseConstraint;
    if (!pushTypeResolution(type, TypeSystemPropertyName::ResolvedBaseConstraint))
        return circularConstraintType;
    Type* result = nullptr;
    // We always explore at least 10 levels of nested constraints, and up to 50 when no type repeats on the way. A type repeats
    // when it comes from the same declaration as an earlier one and is not older: Foo<T>, then Foo<Foo<T>>. A part of a type,
    // as T["a"] of T["a"]["a"], is older: that way ends.
    const void* identity = getRecursionIdentity(type);
    if (stack.size() < 10 ||
        (stack.size() < 50 && std::none_of(stack.begin(), stack.end(), [&](const BaseConstraintFrame& f) {
             return f.identity == identity && type->id >= f.id;
         }))) {
        stack.push_back({identity, type->id});
        result = computeBaseConstraint(getSimplifiedType(type, false), stack);
        stack.pop_back();
    }
    if (!popTypeResolution()) {
        if (type->flags & TypeFlags::TypeParameter) {
            if (Node* errorNode = getConstraintDeclaration(type)) {
                Diagnostic* diagnostic =
                    error(errorNode, Diagnostics::Type_parameter_0_has_a_circular_constraint, {typeToString(type)});
                if (diagnostic && currentNode && !isNodeDescendantOf(errorNode, currentNode) &&
                    !isNodeDescendantOf(currentNode, errorNode))
                    addRelatedInfo(diagnostic,
                                   createDiagnosticForNode(
                                       currentNode, Diagnostics::Circularity_originates_in_type_at_this_location));
            }
        }
        result = circularConstraintType;
    }
    if (!type->resolvedBaseConstraint)
        type->resolvedBaseConstraint = result ? result : noConstraintType;
    return type->resolvedBaseConstraint;
}

Type* Checker::getBaseConstraint(Type* type, PoolVector<BaseConstraintFrame>& stack)
{
    Type* constraint = getResolvedBaseConstraint(type, stack);
    return constraint != noConstraintType && constraint != circularConstraintType ? constraint : nullptr;
}

Type* Checker::computeBaseConstraint(Type* type, PoolVector<BaseConstraintFrame>& stack)
{
    if (type->flags & TypeFlags::TypeParameter) {
        auto* typeParameter = static_cast<TypeParameter*>(type);
        Type* constraint = getConstraintFromTypeParameter(typeParameter);
        return typeParameter->isThisType || !constraint ? constraint : getBaseConstraint(constraint, stack);
    }
    if (type->flags & TypeFlags::UnionOrIntersection) {
        const TypeVec& types = local::typesOf(type);
        TypeVec baseTypes;
        bool different = false;
        for (Type* t : types) {
            Type* baseType = getBaseConstraint(t, stack);
            different = different || baseType != t;
            if (baseType)
                baseTypes.push_back(baseType);
        }
        if (!different)
            return type;
        if (type->flags & TypeFlags::Union)
            return baseTypes.size() == types.size() ? getUnionType(baseTypes) : nullptr;
        return baseTypes.empty() ? nullptr : getIntersectionType(baseTypes);
    }
    if (type->flags & TypeFlags::Index) {
        Type* target = static_cast<IndexType*>(type)->type;
        if (isGenericMappedType(target)) {
            auto* mappedType = static_cast<MappedType*>(target);
            if (getNameTypeFromMappedType(mappedType) && !isMappedTypeWithKeyofConstraintDeclaration(mappedType))
                return getBaseConstraint(getIndexTypeForMappedType(mappedType, IndexFlags::None), stack);
        }
        return stringNumberSymbolType;
    }
    if (type->flags & TypeFlags::TemplateLiteral) {
        auto* templateType = static_cast<TemplateLiteralType*>(type);
        TypeVec constraints;
        for (Type* t : templateType->types)
            if (Type* constraint = getBaseConstraint(t, stack))
                constraints.push_back(constraint);
        return constraints.size() == templateType->types.size()
                   ? getTemplateLiteralType(templateType->texts, constraints)
                   : stringType;
    }
    if (type->flags & TypeFlags::StringMapping) {
        Type* mapped = static_cast<StringMappingType*>(type)->type;
        Type* constraint = getBaseConstraint(mapped, stack);
        return constraint && constraint != mapped ? getStringMappingType(type->symbol, constraint) : stringType;
    }
    if (type->flags & TypeFlags::IndexedAccess) {
        auto* access = static_cast<IndexedAccessType*>(type);
        // For indexed access types of the form { [P in K]: E }[X], where K is non-generic and X is generic, we substitute an
        // instantiation of E where P is replaced with X.
        if (local::isMappedTypeGenericIndexedAccess(*this, type))
            return getBaseConstraint(
                substituteIndexedMappedType(static_cast<MappedType*>(access->objectType), access->indexType), stack);
        Type* baseObjectType = getBaseConstraint(access->objectType, stack);
        Type* baseIndexType = getBaseConstraint(access->indexType, stack);
        Type* baseIndexedAccess =
            baseObjectType && baseIndexType
                ? getIndexedAccessTypeOrUndefined(baseObjectType, baseIndexType, access->accessFlags)
                : nullptr;
        return baseIndexedAccess ? getBaseConstraint(baseIndexedAccess, stack) : nullptr;
    }
    if (type->flags & TypeFlags::Conditional) {
        if (conditionalConstraintDepth >= 100)
            return nullptr;
        ++conditionalConstraintDepth;
        Type* constraint = getConstraintFromConditionalType(static_cast<ConditionalType*>(type));
        --conditionalConstraintDepth;
        return constraint ? getBaseConstraint(constraint, stack) : nullptr;
    }
    if (type->flags & TypeFlags::Substitution)
        return getBaseConstraint(getSubstitutionIntersection(static_cast<SubstitutionType*>(type)), stack);
    if (isGenericTupleType(type)) {
        // We substitute constraints for variadic elements only when the constraints are array types or non-variadic tuple types as
        // we want to avoid further (possibly unbounded) recursion.
        auto* target = static_cast<TupleType*>(getTargetOfReference(type));
        TypeVec newElements;
        const TypeVec elementTypes = getTypeArguments(type);
        for (std::size_t i = 0; i < target->elementFlags.size() && i < elementTypes.size(); ++i) {
            Type* v = elementTypes[i];
            Type* constraint =
                (v->flags & TypeFlags::TypeParameter) && (target->elementFlags[i] & ElementFlags::Variadic)
                    ? getBaseConstraint(v, stack)
                    : nullptr;
            const bool substitute = constraint && constraint != v && everyType(constraint, [&](Type* c) {
                                        return isArrayOrTupleType(c) && !isGenericTupleType(c);
                                    });
            newElements.push_back(substitute ? constraint : v);
        }
        return createTupleType(newElements, &target->elementFlags, target->readonly,
                               target->labeledElementDeclarations);
    }
    return type;
}

// ------------------------------------------------------------------ defaults ---

Type* Checker::getResolvedTypeParameterDefault(TypeParameter* typeParameter)
{
    if (!typeParameter->defaultType) {
        if (typeParameter->target) {
            Type* targetDefault = getResolvedTypeParameterDefault(typeParameter->target);
            const bool hasDefault = targetDefault != noConstraintType && targetDefault != circularConstraintType &&
                                    targetDefault != resolvingDefaultType;
            typeParameter->defaultType =
                hasDefault ? instantiateType(targetDefault, typeParameter->mapper) : noConstraintType;
        } else {
            // To block recursion, set the initial value to the resolvingDefaultType.
            typeParameter->defaultType = resolvingDefaultType;
            Node* defaultDeclaration = nullptr;
            if (typeParameter->symbol)
                for (Node* declaration : typeParameter->symbol->declarations)
                    if (declaration->is(Kind::TypeParameter) && declaration->initializer) {
                        defaultDeclaration = declaration->initializer;
                        break;
                    }
            Type* defaultType = defaultDeclaration ? getTypeFromTypeNode(defaultDeclaration) : noConstraintType;
            // If we have not been called recursively, set the correct default type.
            if (typeParameter->defaultType == resolvingDefaultType)
                typeParameter->defaultType = defaultType;
        }
    } else if (typeParameter->defaultType == resolvingDefaultType) {
        // If we are called recursively for this type parameter, mark the default as circular.
        typeParameter->defaultType = circularConstraintType;
    }
    return typeParameter->defaultType;
}

/// Gets the default type for a type parameter. If the type parameter is the result of an instantiation, this gets the
/// instantiated default type of its target. If the type parameter has no default type or the default is circular, null is
/// returned.
Type* Checker::getDefaultFromTypeParameter(Type* typeParameter)
{
    if (!(typeParameter->flags & TypeFlags::TypeParameter))
        return nullptr;
    Type* defaultType = getResolvedTypeParameterDefault(static_cast<TypeParameter*>(typeParameter));
    return defaultType != noConstraintType && defaultType != circularConstraintType ? defaultType : nullptr;
}

bool Checker::hasNonCircularTypeParameterDefault(Type* typeParameter)
{
    return getResolvedTypeParameterDefault(static_cast<TypeParameter*>(typeParameter)) != circularConstraintType;
}

/// Indicates whether the declaration of a typeParameter has a default type.
bool Checker::hasTypeParameterDefault(Type* typeParameter)
{
    if (typeParameter->symbol)
        for (Node* declaration : typeParameter->symbol->declarations)
            if (declaration->is(Kind::TypeParameter) && declaration->initializer)
                return true;
    return false;
}

// ------------------------------------------------------------------ apparent and reduced types ---

Type* Checker::getHomomorphicTypeVariable(MappedType* type)
{
    Type* constraintType = getConstraintTypeFromMappedType(type);
    if (!(constraintType->flags & TypeFlags::Index))
        return nullptr;
    Type* typeVariable = getActualTypeVariable(static_cast<IndexType*>(constraintType)->type);
    return typeVariable->flags & TypeFlags::TypeParameter ? typeVariable : nullptr;
}

Type* Checker::getApparentTypeOfMappedType(MappedType* type)
{
    if (!type->resolvedApparentType)
        type->resolvedApparentType = getResolvedApparentTypeOfMappedType(type);
    return type->resolvedApparentType;
}

Type* Checker::getResolvedApparentTypeOfMappedType(MappedType* type)
{
    MappedType* target = type->target ? static_cast<MappedType*>(type->target) : type;
    Type* typeVariable = getHomomorphicTypeVariable(target);
    if (typeVariable && !target->declaration->expression) {
        // We have a homomorphic mapped type or an instantiation of a homomorphic mapped type, i.e. a type of the form
        // { [P in keyof T]: X }. Obtain the modifiers type (the T of the keyof T), and if it is another generic mapped type,
        // recursively obtain its apparent type. Otherwise, obtain its base constraint. Then, if every constituent of the base
        // constraint is an array or tuple type, apply this mapped type to the base constraint. It is safe to recurse when the
        // mapped type doesn't reference itself because no recursive mapped types are ever generic.
        Type* modifiersType = getModifiersTypeFromMappedType(type);
        Type* baseConstraint = isGenericMappedType(modifiersType)
                                   ? getApparentTypeOfMappedType(static_cast<MappedType*>(modifiersType))
                                   : getBaseConstraintOfType(modifiersType);
        const auto isArrayOrTupleOrIntersection = [&](Type* t) {
            if (!(t->flags & TypeFlags::Intersection))
                return isArrayOrTupleType(t);
            const TypeVec& types = local::typesOf(t);
            return std::all_of(types.begin(), types.end(), [&](Type* part) { return isArrayOrTupleType(part); });
        };
        if (baseConstraint && everyType(baseConstraint, isArrayOrTupleOrIntersection))
            return instantiateType(target, prependTypeMapping(typeVariable, baseConstraint, type->mapper));
    }
    return type;
}

Type* Checker::getApparentTypeOfIntersectionType(IntersectionType* type, Type* thisArgument)
{
    if (type == thisArgument) {
        if (!type->resolvedApparentType) {
            Type* apparent = getTypeWithThisArgument(type, thisArgument, true);
            type->resolvedApparentType = apparent;
        }
        return type->resolvedApparentType;
    }
    const std::uint64_t key = (std::uint64_t(type->id) << 32) | thisArgument->id;
    const auto found = apparentIntersectionTypes.find(key);
    if (found != apparentIntersectionTypes.end())
        return found->second;
    Type* apparent = getTypeWithThisArgument(type, thisArgument, true);
    apparentIntersectionTypes[key] = apparent;
    return apparent;
}

/// For a type parameter, return the base constraint of the type parameter. For the string, number, boolean, and symbol primitive
/// types, return the corresponding object types. Otherwise return the type itself.
Type* Checker::getApparentType(Type* type)
{
    Type* t = type;
    if (type->flags & TypeFlags::Instantiable) {
        t = getBaseConstraintOfType(type);
        if (!t)
            t = unknownType;
    }
    if (t->flags & TypeFlags::Object) {
        if (t->objectFlags & ObjectFlags::Mapped)
            return getApparentTypeOfMappedType(static_cast<MappedType*>(t));
        return (t->objectFlags & ObjectFlags::Reference) && t != type ? getTypeWithThisArgument(t, type) : t;
    }
    if (t->flags & TypeFlags::Intersection)
        return getApparentTypeOfIntersectionType(static_cast<IntersectionType*>(t), type);
    if (t->flags & TypeFlags::StringLike)
        return globalStringType;
    if (t->flags & TypeFlags::NumberLike)
        return globalNumberType;
    if (t->flags & TypeFlags::BigIntLike)
        return getGlobalBigIntType();
    if (t->flags & TypeFlags::BooleanLike)
        return globalBooleanType;
    if (t->flags & TypeFlags::ESSymbolLike)
        return getGlobalESSymbolType();
    if (t->flags & TypeFlags::NonPrimitive)
        return emptyObjectType;
    if (t->flags & TypeFlags::Index)
        return stringNumberSymbolType;
    if ((t->flags & TypeFlags::Unknown) && !strictNullChecks)
        return emptyObjectType;
    return t;
}

/// Since getApparentType may return a non-reduced union or intersection type, we need to perform type reduction both before and
/// after obtaining the apparent type. For example, given a type parameter 'T extends A | B', the type 'T & X' becomes
/// 'A & X | B & X' after obtaining the apparent type, and we'd want to further reduce those intersections.
Type* Checker::getReducedApparentType(Type* type)
{
    return getReducedType(getApparentType(getReducedType(type)));
}

/// Return the reduced form of the given type. For a union type, it is a union of the normalized constituent types. For an
/// intersection of types containing one or more mututally exclusive discriminant properties, it is 'never'. For all other types,
/// it is simply the type itself. Discriminant properties are considered mutually exclusive when they are disjoint.
Type* Checker::getReducedType(Type* type)
{
    if ((type->flags & TypeFlags::Union) && (type->objectFlags & ObjectFlags::ContainsIntersections)) {
        auto* unionType = static_cast<UnionType*>(type);
        if (!unionType->resolvedReducedType) {
            Type* reduced = getReducedUnionType(unionType);
            unionType->resolvedReducedType = reduced;
        }
        return unionType->resolvedReducedType;
    }
    if (type->flags & TypeFlags::Intersection) {
        if (!(type->objectFlags & ObjectFlags::IsNeverIntersectionComputed)) {
            type->objectFlags |= ObjectFlags::IsNeverIntersectionComputed;
            auto* const intersection = static_cast<IntersectionType*>(type);
            if (!isMappingOfSameObjectType(intersection->types) && hasNeverReducedProperty(intersection))
                type->objectFlags |= ObjectFlags::IsNeverIntersection;
        }
        return type->objectFlags & ObjectFlags::IsNeverIntersection ? neverType : type;
    }
    return type;
}

/// Only a property that two of the types have can be one. So the members of the largest type need not be made.
bool Checker::isMappingOfSameObjectType(const TypeVec& types)
{
    const auto mapped = [this](Type* t) -> Type* {
        return t->objectFlags & ObjectFlags::Mapped ? getModifiersTypeFromMappedType(static_cast<MappedType*>(t)) : nullptr;
    };
    Type* const first = mapped(types[0]);
    return first && (first->flags & TypeFlags::Object) &&
           std::all_of(types.begin() + 1, types.end(), [&](Type* t) { return mapped(t) == first; });
}

bool Checker::hasNeverReducedProperty(IntersectionType* type)
{
    const auto isObject = [this](Type* t) { return (getReducedApparentType(t)->flags & TypeFlags::Object) != 0; };
    if (type->resolvedProperties || !std::all_of(type->types.begin(), type->types.end(), isObject)) {
        const SymbolVec& properties = getPropertiesOfUnionOrIntersectionType(type);
        return std::any_of(properties.begin(), properties.end(), [this](Symbol* prop) { return isNeverReducedProperty(prop); });
    }
    std::size_t largest = 0, most = 0;
    for (std::size_t i = 0; i < type->types.size(); ++i)
        if (const std::size_t count = countMembers(getReducedApparentType(type->types[i])); count > most) {
            largest = i;
            most = count;
        }
    for (std::size_t i = 0; i < type->types.size(); ++i) {
        if (i == largest)
            continue;
        for (Symbol* prop : getPropertiesOfType(type->types[i])) {
            const bool isShared = std::any_of(type->types.begin(), type->types.end(), [&](Type* other) {
                return other != type->types[i] && getPropertyOfType(other, prop->escapedName, true);
            });
            Symbol* const combined = isShared ? getPropertyOfUnionOrIntersectionType(type, prop->escapedName, true) : nullptr;
            if (combined && isNeverReducedProperty(combined))
                return true;
        }
    }
    return false;
}

Type* Checker::getReducedUnionType(UnionType* unionType)
{
    TypeVec reducedTypes;
    for (Type* t : unionType->types)
        reducedTypes.push_back(getReducedType(t));
    if (reducedTypes == unionType->types)
        return unionType;
    Type* reduced = getUnionType(reducedTypes);
    if (reduced->flags & TypeFlags::Union)
        static_cast<UnionType*>(reduced)->resolvedReducedType = reduced;
    return reduced;
}

bool Checker::isNeverReducedProperty(Symbol* prop)
{
    return isDiscriminantWithNeverType(prop) || isConflictingPrivateProperty(prop);
}

/// Return true for a synthetic non-optional property of non-uniform type, where at least one is a literal type and none is
/// never, and the intersection of the types is never.
bool Checker::isDiscriminantWithNeverType(Symbol* prop)
{
    return !(prop->flags & SymbolFlags::Optional) &&
           (prop->checkFlags & (CheckFlags::NonUniformAndLiteral | CheckFlags::HasNeverType)) ==
               CheckFlags::NonUniformAndLiteral &&
           (getTypeOfSymbol(prop)->flags & TypeFlags::Never);
}

/// Return true for a synthetic property with multiple declarations, at least one of which is private.
bool Checker::isConflictingPrivateProperty(Symbol* prop)
{
    return !prop->valueDeclaration && (prop->checkFlags & CheckFlags::ContainsPrivate);
}

DiagnosticMessageChain* Checker::elaborateNeverIntersection(DiagnosticMessageChain* errorInfo, Type* type)
{
    if (!(type->flags & TypeFlags::Intersection) || !(type->objectFlags & ObjectFlags::IsNeverIntersection))
        return errorInfo;
    const SymbolVec& properties = getPropertiesOfUnionOrIntersectionType(static_cast<IntersectionType*>(type));
    const auto chain = [&](const Message& message, Symbol* prop) {
        return chainDiagnosticMessages(
            errorInfo, message, {typeToString(type, nullptr, TypeFormatFlags::NoTypeReduction), symbolToString(prop)});
    };
    for (Symbol* prop : properties)
        if (isDiscriminantWithNeverType(prop))
            return chain(
                Diagnostics::
                    The_intersection_0_was_reduced_to_never_because_property_1_has_conflicting_types_in_some_constituents,
                prop);
    for (Symbol* prop : properties)
        if (isConflictingPrivateProperty(prop))
            return chain(
                Diagnostics::
                    The_intersection_0_was_reduced_to_never_because_property_1_exists_in_multiple_constituents_and_is_private_in_some,
                prop);
    return errorInfo;
}

}  // namespace tsc
}  // namespace internal
}  // namespace script
