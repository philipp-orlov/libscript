// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Making types: literals, unions, intersections, references, arrays and tuples; and the type each kind of type node
// stands for. What works on types that are there already (mappers, keyof, T[K], conditional types) is in instantiate.cpp.

#include <algorithm>
#include <cstring>

#include "script/internal/tsc/checker.hpp"

namespace script {
namespace internal {
namespace tsc {

namespace {

/// Marks in the keys of the tables: no type or symbol has such a number.
constexpr char32_t kAliasMark = 0xFFFFFF01, kArgumentsMark = 0xFFFFFF02, kUnionMark = 0xFFFFFF03,
                   kIntersectionMark = 0xFFFFFF04, kIndexMark = 0xFFFFFF05, kListMark = 0xFFFFFF06,
                   kNoReductionMark = 0xFFFFFF07;

template <class T>
bool contains(const PoolVector<T>& list, const T& value)
{
    return std::find(list.begin(), list.end(), value) != list.end();
}

template <class T>
void pushIfUnique(PoolVector<T>& list, const T& value)
{
    if (!contains(list, value))
        list.push_back(value);
}

// ------------------------------------------------------------------ order ---

int compareText(std::string_view a, std::string_view b)
{
    const int c = a.compare(b);
    return c < 0 ? -1 : c > 0 ? 1 : 0;
}

template <class T>
int compareValues(T a, T b)
{
    return a < b ? -1 : b < a ? 1 : 0;
}

/// Decimal digits with "-" in front of a negative number, by value.
int compareBigInts(std::string_view a, std::string_view b)
{
    const bool negativeA = !a.empty() && a[0] == '-', negativeB = !b.empty() && b[0] == '-';
    if (negativeA != negativeB)
        return negativeA ? -1 : 1;
    const int c = a.size() != b.size() ? compareValues(a.size(), b.size()) : compareText(a, b);
    return negativeA ? -c : c;
}

/// By file, in the order of the program, and by place in the file.
int compareNodes(const Node* a, const Node* b)
{
    if (a == b)
        return 0;
    if (!a)
        return 1;
    if (!b)
        return -1;
    if (a->parent && a->parent == b->parent)
        return compareValues(a->pos, b->pos);
    const SourceFile* fileA = getSourceFileOfNode(a);
    const SourceFile* fileB = getSourceFileOfNode(b);
    if (fileA != fileB)
        return compareValues(fileA ? fileA->index : 0, fileB ? fileB->index : 0);
    return compareValues(a->pos, b->pos);
}

int compareTypeLists(Checker& c, const TypeVec* a, const TypeVec* b)
{
    const std::size_t sizeA = a ? a->size() : 0, sizeB = b ? b->size() : 0;
    if (sizeA != sizeB)
        return compareValues(sizeA, sizeB);
    for (std::size_t i = 0; i < sizeA; ++i)
        if (const int r = c.compareTypes((*a)[i], (*b)[i]))
            return r;
    return 0;
}

/// The kinds of mapper TypeScript 7 tells apart when it sorts; the others are all alike to it.
int mapperKindOrder(const TypeMapper* m)
{
    switch (m->kind) {
        case TypeMapper::Kind::Simple: return 1;
        case TypeMapper::Kind::Array: return 2;
        case TypeMapper::Kind::Merged: return 3;
        default: return 0;
    }
}

int compareTypeMappers(Checker& c, const TypeMapper* a, const TypeMapper* b)
{
    if (a == b)
        return 0;
    if (!a)
        return 1;
    if (!b)
        return -1;
    const int kindA = mapperKindOrder(a), kindB = mapperKindOrder(b);
    if (kindA != kindB)
        return kindA - kindB;
    switch (kindA) {
        case 1: {
            const int r = c.compareTypes(a->source, b->source);
            return r ? r : c.compareTypes(a->targetType, b->targetType);
        }
        case 2: {
            const int r = compareTypeLists(c, &a->lists->sources, &b->lists->sources);
            return r ? r : compareTypeLists(c, &a->lists->targets, &b->lists->targets);
        }
        case 3: {
            const int r = compareTypeMappers(c, a->mapper1, b->mapper1);
            return r ? r : compareTypeMappers(c, a->mapper2, b->mapper2);
        }
        default: return 0;
    }
}

int compareElementLabels(const Node* a, const Node* b)
{
    if (a == b)
        return 0;
    if (!a)
        return -1;
    if (!b)
        return 1;
    return compareText(a->name ? str(a->name->text) : std::string_view(),
                       b->name ? str(b->name->text) : std::string_view());
}

int compareTupleTypes(const TupleType* a, const TupleType* b)
{
    if (a == b)
        return 0;
    if (a->readonly != b->readonly)
        return a->readonly ? 1 : -1;
    if (a->elementFlags.size() != b->elementFlags.size())
        return compareValues(a->elementFlags.size(), b->elementFlags.size());
    for (std::size_t i = 0; i < a->elementFlags.size(); ++i)
        if (const int r = compareValues(a->elementFlags[i], b->elementFlags[i]))
            return r;
    auto label = [](const TupleType* t, std::size_t i) {
        return i < t->labeledElementDeclarations.size() ? t->labeledElementDeclarations[i] : nullptr;
    };
    for (std::size_t i = 0; i < a->elementFlags.size(); ++i)
        if (const int r = compareElementLabels(label(a, i), label(b, i)))
            return r;
    return 0;
}

std::uint32_t getSortOrderFlags(const Type* t)
{
    // Every enum-like unit type counts as "Enum": those are sorted by their symbols.
    if ((t->flags & (TypeFlags::EnumLiteral | TypeFlags::Enum)) && !(t->flags & TypeFlags::Union))
        return TypeFlags::Enum;
    return t->flags;
}

Symbol* getTypeNameSymbol(const Type* t)
{
    if (t->aliasSymbol)
        return t->aliasSymbol;
    if ((t->flags & (TypeFlags::TypeParameter | TypeFlags::StringMapping)) ||
        ((t->flags & TypeFlags::Object) && (t->objectFlags & (ObjectFlags::ClassOrInterface | ObjectFlags::Reference))))
        return t->symbol;
    return nullptr;
}

/// Named types by name, before those without; of one alias, by its type arguments.
int compareTypeNames(Checker& c, const Type* a, const Type* b)
{
    const Symbol* symbolA = getTypeNameSymbol(a);
    const Symbol* symbolB = getTypeNameSymbol(b);
    if (symbolA == symbolB)
        return a->aliasSymbol ? compareTypeLists(c, a->aliasTypeArguments, b->aliasTypeArguments) : 0;
    if (!symbolA)
        return 1;
    if (!symbolB)
        return -1;
    return compareText(str(symbolA->escapedName), str(symbolB->escapedName));
}

// ------------------------------------------------------------------ type nodes ---

bool isReadonlyTypeOperator(const Node* n)
{
    return n && n->is(Kind::TypeOperator) && n->op == Kind::ReadonlyKeyword;
}

/// X of X[], of (X[]) and of [...X[]].
Node* getArrayElementTypeNode(Node* node)
{
    switch (node->kind) {
        case Kind::ParenthesizedType: return getArrayElementTypeNode(node->type);
        case Kind::TupleType:
            if (node->list.size() == 1) {
                node = node->list[0];
                if (node->is(Kind::RestType) || (node->is(Kind::NamedTupleMember) && node->token))
                    return getArrayElementTypeNode(node->type);
            }
            return nullptr;
        case Kind::ArrayType: return node->type;
        default: return nullptr;
    }
}

std::uint32_t getRestTypeElementFlags(const Node* node)
{
    return getArrayElementTypeNode(node->type) ? ElementFlags::Rest : ElementFlags::Variadic;
}

std::uint32_t getTupleElementFlags(const Node* node)
{
    switch (node->kind) {
        case Kind::OptionalType: return ElementFlags::Optional;
        case Kind::RestType: return getRestTypeElementFlags(node);
        case Kind::NamedTupleMember:
            return node->body    ? ElementFlags::Optional
                   : node->token ? getRestTypeElementFlags(node)
                                 : ElementFlags::Required;
        default: return ElementFlags::Required;
    }
}

Node* memberIfLabeledElementDeclaration(Node* member)
{
    return member->is(Kind::NamedTupleMember) || member->is(Kind::Parameter) ? member : nullptr;
}

/// True when the node is reached from a type alias's declaration through nodes that do not put off its resolution.
bool isResolvedByTypeAlias(const Node* node)
{
    for (const Node* parent = node->parent; parent; parent = parent->parent)
        switch (parent->kind) {
            case Kind::ParenthesizedType:
            case Kind::NamedTupleMember:
            case Kind::TypeReference:
            case Kind::UnionType:
            case Kind::IntersectionType:
            case Kind::IndexedAccessType:
            case Kind::ConditionalType:
            case Kind::TypeOperator:
            case Kind::ArrayType:
            case Kind::TupleType: break;
            case Kind::TypeAliasDeclaration: return true;
            default: return false;
        }
    return false;
}

bool isUnaryTupleTypeNode(const Node* node)
{
    return node->is(Kind::TupleType) && node->list.size() == 1;
}

bool isLiteralImportTypeNode(const Node* n)
{
    return n->expression && n->expression->is(Kind::LiteralType) && n->expression->expression &&
           n->expression->expression->is(Kind::StringLiteral);
}

/// A type node out of a JSDoc comment: some names mean something else there.
bool isJSDocTypeReference(const Node* node)
{
    return node->is(Kind::TypeReference) && isInJSFile(node);
}

bool isLocalTypeAlias(const Symbol* symbol)
{
    const Node* declaration = getDeclarationOfKind(symbol, Kind::TypeAliasDeclaration);
    return declaration && getContainingFunction(declaration);
}

bool isValidESSymbolDeclaration(const Node* node)
{
    if (node->is(Kind::VariableDeclaration))
        return isVarConst(node) && isIdentifier(node->name) && node->parent->is(Kind::VariableDeclarationList) &&
               node->parent->parent->is(Kind::VariableStatement);
    if (node->is(Kind::PropertyDeclaration))
        return hasReadonlyModifier(node) && hasStaticModifier(node);
    return node->is(Kind::PropertySignature) && hasReadonlyModifier(node);
}

Node* getTypeReferenceName(Node* node)
{
    if (node->is(Kind::TypeReference))
        return node->name;
    // A heritage clause may hold any expression; a name is the only one that is a type.
    if (node->is(Kind::ExpressionWithTypeArguments) && isEntityNameExpression(node->expression))
        return node->expression;
    return nullptr;
}

std::string getSymbolPath(const Symbol* symbol)
{
    const std::string name(str(symbol->escapedName));
    return symbol->parent ? getSymbolPath(symbol->parent) + "." + name : name;
}

}  // namespace

// ================================================================== making types ===

Type* Checker::createTypeWithId(Type* type, std::uint32_t flags)
{
    type->flags = flags;
    type->id = ++typeCount;
    return type;
}

ObjectType* Checker::createObjectType(std::uint32_t objectFlags, Symbol* symbol)
{
    ObjectType* type;
    if (objectFlags & ObjectFlags::Mapped)
        type = arena.make<MappedType>();
    else if (objectFlags & ObjectFlags::ReverseMapped)
        type = arena.make<ReverseMappedType>();
    else if (objectFlags & ObjectFlags::Tuple)
        type = arena.make<TupleType>();
    else if (objectFlags & ObjectFlags::ClassOrInterface)
        type = arena.make<InterfaceType>();
    else if (objectFlags & ObjectFlags::Reference)
        type = arena.make<TypeReference>();
    else
        type = arena.make<ObjectType>();
    createTypeWithId(type, TypeFlags::Object);
    type->objectFlags = objectFlags;
    type->symbol = symbol;
    return type;
}

TypeParameter* Checker::createTypeParameter(Symbol* symbol)
{
    auto* type = arena.make<TypeParameter>();
    createTypeWithId(type, TypeFlags::TypeParameter);
    type->symbol = symbol;
    return type;
}

Type* Checker::createIntrinsicType(std::uint32_t flags, const char* name, std::uint32_t objectFlags,
                                   const char* debugName)
{
    auto* type = arena.make<IntrinsicType>();
    createTypeWithId(type, flags);
    type->intrinsicName = name;
    type->debugIntrinsicName = debugName;
    type->objectFlags = objectFlags;
    return type;
}

LiteralType* Checker::createLiteralType(std::uint32_t flags, Symbol* symbol, const LiteralType* like)
{
    auto* type = arena.make<LiteralType>();
    createTypeWithId(type, flags);
    type->symbol = symbol;
    if (like) {
        type->stringValue = like->stringValue;
        type->numberValue = like->numberValue;
        type->booleanValue = like->booleanValue;
    }
    type->regularType = type;
    return type;
}

Type* Checker::getStringLiteralType(Atom value)
{
    LiteralType*& type = stringLiteralTypes_[value];
    if (!type) {
        type = createLiteralType(TypeFlags::StringLiteral);
        type->stringValue = value;
    }
    return type;
}

Type* Checker::getNumberLiteralType(double value)
{
    if (value == 0)
        value = 0;  // -0 is the same key
    std::uint64_t key;
    std::memcpy(&key, &value, sizeof(key));
    LiteralType*& type = numberLiteralTypes_[key];
    if (!type) {
        type = createLiteralType(TypeFlags::NumberLiteral);
        type->numberValue = value;
    }
    return type;
}

Type* Checker::getBigIntLiteralType(Atom digitsWithSign)
{
    LiteralType*& type = bigIntLiteralTypes_[digitsWithSign];
    if (!type) {
        type = createLiteralType(TypeFlags::BigIntLiteral);
        type->stringValue = digitsWithSign;
    }
    return type;
}

Type* Checker::getEnumLiteralType(Atom stringValue, double numberValue, bool isString, std::uint32_t enumId,
                                  Symbol* symbol)
{
    const std::string key =
        std::to_string(enumId) + (isString ? "@" + std::string(str(stringValue)) : "#" + numberToString(numberValue));
    LiteralType*& type = enumLiteralTypes_[key];
    if (!type) {
        type = createLiteralType(
            TypeFlags::EnumLiteral | (isString ? TypeFlags::StringLiteral : TypeFlags::NumberLiteral), symbol);
        type->stringValue = isString ? stringValue : nullptr;
        type->numberValue = isString ? 0 : numberValue;
    }
    return type;
}

Type* Checker::getESSymbolLikeTypeForNode(Node* node)
{
    if (isValidESSymbolDeclaration(node))
        if (Symbol* symbol = getSymbolOfNode(node)) {
            SymbolLinks& links = getSymbolLinks(symbol);
            if (!links.extra().uniqueESSymbolType) {
                auto* type = arena.make<UniqueESSymbolType>();
                createTypeWithId(type, TypeFlags::UniqueESSymbol);
                type->symbol = symbol;
                type->escapedName =
                    intern("\xFE@" + std::string(str(symbol->escapedName)) + "@" + std::to_string(symbol->id));
                links.writeExtra().uniqueESSymbolType = type;
            }
            return links.extra().uniqueESSymbolType;
        }
    return esSymbolType;
}

Type* Checker::getFreshTypeOfLiteralType(Type* type)
{
    if (!(type->flags & TypeFlags::Freshable))
        return type;
    auto* literal = static_cast<LiteralType*>(type);
    if (!literal->freshType) {
        LiteralType* fresh = createLiteralType(literal->flags, literal->symbol, literal);
        fresh->regularType = literal;
        fresh->freshType = fresh;
        literal->freshType = fresh;
    }
    return literal->freshType;
}

Type* Checker::getRegularTypeOfLiteralType(Type* type)
{
    if (type->flags & TypeFlags::Freshable) {
        Type* regular = static_cast<LiteralType*>(type)->regularType;
        return regular ? regular : type;
    }
    if (type->flags & TypeFlags::Union) {
        auto* unionType = static_cast<UnionType*>(type);
        if (!unionType->regularType)
            unionType->regularType = mapType(type, [this](Type* t) { return getRegularTypeOfLiteralType(t); });
        return unionType->regularType;
    }
    return type;
}

bool Checker::isFreshLiteralType(Type* type)
{
    return (type->flags & TypeFlags::Freshable) && static_cast<LiteralType*>(type)->freshType == type;
}

// ================================================================== the order of types ===

int Checker::compareSymbols(Symbol* a, Symbol* b)
{
    if (a == b)
        return 0;
    if (!a)
        return 1;
    if (!b)
        return -1;
    if (!a->declarations.empty() && !b->declarations.empty()) {
        if (const int r = compareNodes(a->declarations[0], b->declarations[0]))
            return r;
    } else if (!a->declarations.empty()) {
        return -1;
    } else if (!b->declarations.empty()) {
        return 1;
    }
    if (const int r = compareText(str(a->escapedName), str(b->escapedName)))
        return r;
    // Only symbols without a declaration and with one name come here.
    return compareValues(a->id, b->id);
}

int Checker::compareTypes(Type* a, Type* b)
{
    if (a == b)
        return 0;
    if (!a)
        return -1;
    if (!b)
        return 1;
    if (const int r = compareValues(getSortOrderFlags(a), getSortOrderFlags(b)))
        return r;
    if (const int r = compareTypeNames(*this, a, b))
        return r;
    const std::uint32_t flags = a->flags;
    int r = 0;
    if (flags & TypeFlags::Singleton) {
        // by number, below
    } else if (flags & TypeFlags::Object) {
        r = compareSymbols(a->symbol, b->symbol);
        const bool referenceA = a->objectFlags & ObjectFlags::Reference,
                   referenceB = b->objectFlags & ObjectFlags::Reference;
        auto* objectA = static_cast<ObjectType*>(a);
        auto* objectB = static_cast<ObjectType*>(b);
        if (r) {
            // by symbol
        } else if (referenceA && referenceB) {
            InterfaceType* targetA = getTargetOfReference(a);
            InterfaceType* targetB = getTargetOfReference(b);
            // Tuples have no symbol: their elements order them.
            if ((targetA->objectFlags & ObjectFlags::Tuple) && (targetB->objectFlags & ObjectFlags::Tuple))
                r = compareTupleTypes(static_cast<TupleType*>(targetA), static_cast<TupleType*>(targetB));
            if (r)
                return r;
            if (!objectA->node && !objectB->node) {
                r = compareTypeLists(*this, static_cast<TypeReference*>(a)->resolvedTypeArguments,
                                     static_cast<TypeReference*>(b)->resolvedTypeArguments);
            } else {
                r = compareNodes(objectA->node, objectB->node);
                if (!r)
                    r = compareTypeMappers(*this, objectA->mapper, objectB->mapper);
            }
        } else if (referenceA) {
            return -1;
        } else if (referenceB) {
            return 1;
        } else {
            r = compareValues(a->objectFlags & ObjectFlags::ObjectTypeKindMask,
                              b->objectFlags & ObjectFlags::ObjectTypeKindMask);
            if (!r)
                r = compareTypeMappers(*this, objectA->mapper, objectB->mapper);
        }
    } else if (flags & TypeFlags::Union) {
        auto* unionA = static_cast<UnionType*>(a);
        auto* unionB = static_cast<UnionType*>(b);
        if (!unionA->origin && !unionB->origin)
            r = compareTypeLists(*this, &unionA->types, &unionB->types);
        else if (!unionA->origin)
            return 1;
        else if (!unionB->origin)
            return -1;
        else
            r = compareTypes(unionA->origin, unionB->origin);
    } else if (flags & TypeFlags::Intersection) {
        r = compareTypeLists(*this, &static_cast<IntersectionType*>(a)->types,
                             &static_cast<IntersectionType*>(b)->types);
    } else if (flags & (TypeFlags::Enum | TypeFlags::EnumLiteral | TypeFlags::UniqueESSymbol)) {
        r = compareSymbols(a->symbol, b->symbol);
    } else if (flags & TypeFlags::StringLiteral) {
        r = compareText(str(static_cast<LiteralType*>(a)->stringValue), str(static_cast<LiteralType*>(b)->stringValue));
    } else if (flags & TypeFlags::NumberLiteral) {
        const double valueA = static_cast<LiteralType*>(a)->numberValue,
                     valueB = static_cast<LiteralType*>(b)->numberValue;
        // NaN comes first.
        r = valueA != valueA || valueB != valueB ? compareValues(valueA == valueA, valueB == valueB)
                                                 : compareValues(valueA, valueB);
    } else if (flags & TypeFlags::BigIntLiteral) {
        r = compareBigInts(str(static_cast<LiteralType*>(a)->stringValue),
                           str(static_cast<LiteralType*>(b)->stringValue));
    } else if (flags & TypeFlags::BooleanLiteral) {
        r = compareValues(static_cast<LiteralType*>(a)->booleanValue, static_cast<LiteralType*>(b)->booleanValue);
    } else if (flags & TypeFlags::TypeParameter) {
        r = compareSymbols(a->symbol, b->symbol);
    } else if (flags & TypeFlags::Index) {
        r = compareTypes(static_cast<IndexType*>(a)->type, static_cast<IndexType*>(b)->type);
        if (!r)
            r = compareValues(static_cast<IndexType*>(a)->indexFlags, static_cast<IndexType*>(b)->indexFlags);
    } else if (flags & TypeFlags::IndexedAccess) {
        r = compareTypes(static_cast<IndexedAccessType*>(a)->objectType,
                         static_cast<IndexedAccessType*>(b)->objectType);
        if (!r)
            r = compareTypes(static_cast<IndexedAccessType*>(a)->indexType,
                             static_cast<IndexedAccessType*>(b)->indexType);
    } else if (flags & TypeFlags::Conditional) {
        r = compareNodes(static_cast<ConditionalType*>(a)->root->node, static_cast<ConditionalType*>(b)->root->node);
        if (!r)
            r = compareTypeMappers(*this, static_cast<ConditionalType*>(a)->mapper,
                                   static_cast<ConditionalType*>(b)->mapper);
    } else if (flags & TypeFlags::Substitution) {
        r = compareTypes(static_cast<SubstitutionType*>(a)->baseType, static_cast<SubstitutionType*>(b)->baseType);
        if (!r)
            r = compareTypes(static_cast<SubstitutionType*>(a)->constraint,
                             static_cast<SubstitutionType*>(b)->constraint);
    } else if (flags & TypeFlags::TemplateLiteral) {
        auto* templateA = static_cast<TemplateLiteralType*>(a);
        auto* templateB = static_cast<TemplateLiteralType*>(b);
        const std::size_t count = std::min(templateA->texts.size(), templateB->texts.size());
        for (std::size_t i = 0; i < count && !r; ++i)
            r = compareText(str(templateA->texts[i]), str(templateB->texts[i]));
        if (!r)
            r = compareValues(templateA->texts.size(), templateB->texts.size());
        if (!r)
            r = compareTypeLists(*this, &templateA->types, &templateB->types);
    } else if (flags & TypeFlags::StringMapping) {
        r = compareTypes(static_cast<StringMappingType*>(a)->type, static_cast<StringMappingType*>(b)->type);
    }
    // In the order they were made.
    return r ? r : compareValues(a->id, b->id);
}

bool Checker::containsType(const TypeVec& types, Type* type)
{
    if (types.size() <= 16)
        return contains(types, type);
    const auto it =
        std::lower_bound(types.begin(), types.end(), type, [this](Type* a, Type* b) { return compareTypes(a, b) < 0; });
    return it != types.end() && *it == type;
}

/// Puts a type into a sorted list; false when it is in there. Types that come in their order are looked for after the one
/// before: "next" is the place behind that.
bool Checker::insertType(TypeVec& types, Type* type, std::size_t* next)
{
    const auto from = types.begin() + (next ? std::ptrdiff_t(*next) : 0);
    auto it = from;
    if (from == types.end() || *from != type) {
        const auto less = [this](Type* a, Type* b) { return compareTypes(a, b) < 0; };
        it = from == types.end() || less(types.back(), type) ? types.end() : std::lower_bound(from, types.end(), type, less);
    }
    const bool isNew = it == types.end() || *it != type;
    if (isNew)
        it = types.insert(it, type);
    if (next)
        *next = std::size_t(it - types.begin()) + 1;
    return isNew;
}

IdKey Checker::getTypeListId(const TypeVec* types)
{
    IdKey id;
    if (types) {
        id.reserve(types->size());
        for (const Type* t : *types)
            id.push_back(char32_t(t->id));
    }
    return id;
}

IdKey Checker::getAliasId(Symbol* aliasSymbol, const TypeVec* aliasTypeArguments)
{
    IdKey id;
    if (aliasSymbol) {
        id.push_back(kAliasMark);
        id.push_back(char32_t(aliasSymbol->id));
        if (aliasTypeArguments) {
            id.push_back(kArgumentsMark);
            id += getTypeListId(aliasTypeArguments);
        }
    }
    return id;
}

std::uint32_t Checker::getPropagatingFlagsOfTypes(const TypeVec* types, std::uint32_t excludeKinds)
{
    std::uint32_t result = 0;
    if (types)
        for (const Type* t : *types)
            if (!(t->flags & excludeKinds) && (t->flags & TypeFlags::ObjectFlagsType))
                result |= t->objectFlags;
    return result & ObjectFlags::PropagatingFlags;
}

bool Checker::isErrorTypeOrUnresolved(Type* type)
{
    // The only "any" types with an alias are those of references to names that were not found.
    return type == errorType || ((type->flags & TypeFlags::Any) && type->aliasSymbol);
}

// ================================================================== unions ===

std::uint32_t Checker::addTypeToUnion(TypeVec& typeSet, std::uint32_t includes, Type* type, std::size_t* next)
{
    const std::uint32_t flags = type->flags;
    if (flags & TypeFlags::Never)
        return includes;
    includes |= flags & TypeFlags::IncludesMask;
    if (flags & TypeFlags::Instantiable)
        includes |= TypeFlags::IncludesInstantiable;
    if ((flags & TypeFlags::Intersection) && (type->objectFlags & ObjectFlags::IsConstrainedTypeVariable))
        includes |= TypeFlags::IncludesConstrainedTypeVariable;
    if (type == wildcardType)
        includes |= TypeFlags::IncludesWildcard;
    if (isErrorTypeOrUnresolved(type))
        includes |= TypeFlags::IncludesError;
    if (!strictNullChecks && (flags & TypeFlags::Nullable)) {
        if (!(type->objectFlags & ObjectFlags::ContainsWideningType))
            includes |= TypeFlags::IncludesNonWideningType;
    } else {
        insertType(typeSet, type, next);
    }
    return includes;
}

std::uint32_t Checker::addTypesToUnion(TypeVec& typeSet, std::uint32_t includes, const TypeVec& types)
{
    Type* lastType = nullptr;
    for (Type* type : types)
        // One type often comes several times in a row.
        if (type != lastType) {
            if (type->flags & TypeFlags::Union) {
                auto* unionType = static_cast<UnionType*>(type);
                if (type->aliasSymbol || unionType->origin)
                    includes |= TypeFlags::Union;
                // These are sorted, and none of them is a union.
                std::size_t next = 0;
                for (Type* t : unionType->types)
                    includes = addTypeToUnion(typeSet, includes, t, &next);
            } else {
                includes = addTypeToUnion(typeSet, includes, type);
            }
            lastType = type;
        }
    return includes;
}

void Checker::removeRedundantLiteralTypes(TypeVec& types, std::uint32_t includes, bool reduceVoidUndefined)
{
    const TypeVec all = types;
    types.erase(
        std::remove_if(
            types.begin(), types.end(),
            [&](Type* t) {
                const std::uint32_t flags = t->flags;
                return ((flags & (TypeFlags::StringLiteral | TypeFlags::TemplateLiteral | TypeFlags::StringMapping)) &&
                        (includes & TypeFlags::String)) ||
                       ((flags & TypeFlags::NumberLiteral) && (includes & TypeFlags::Number)) ||
                       ((flags & TypeFlags::BigIntLiteral) && (includes & TypeFlags::BigInt)) ||
                       ((flags & TypeFlags::UniqueESSymbol) && (includes & TypeFlags::ESSymbol)) ||
                       (reduceVoidUndefined && (flags & TypeFlags::Undefined) && (includes & TypeFlags::Void)) ||
                       (isFreshLiteralType(t) && containsType(all, static_cast<LiteralType*>(t)->regularType));
            }),
        types.end());
}

void Checker::removeStringLiteralsMatchedByTemplateLiterals(TypeVec& types)
{
    TypeVec templates;
    for (Type* t : types)
        if (t->flags & (TypeFlags::TemplateLiteral | TypeFlags::StringMapping))
            templates.push_back(t);
    if (templates.empty())
        return;
    // The unions of the DOM have hundreds of both, and most templates start with the same few letters.
    bool starts[256] = {}, any = false;
    for (Type* t : templates) {
        const std::string_view start = t->flags & TypeFlags::TemplateLiteral ? str(static_cast<TemplateLiteralType*>(t)->texts.front()) : "";
        if (start.empty())
            any = true;
        else
            starts[static_cast<unsigned char>(start[0])] = true;
    }
    const auto mayMatch = [&](Type* t) {
        const std::string_view text = str(static_cast<LiteralType*>(t)->stringValue);
        return any || (!text.empty() && starts[static_cast<unsigned char>(text[0])]);
    };
    types.erase(std::remove_if(types.begin(), types.end(),
                               [&](Type* t) {
                                   return (t->flags & TypeFlags::StringLiteral) && mayMatch(t) &&
                                          std::any_of(templates.begin(), templates.end(), [&](Type* p) {
                                              return p->flags & TypeFlags::TemplateLiteral
                                                         ? isTypeMatchedByTemplateLiteralType(
                                                               t, static_cast<TemplateLiteralType*>(p))
                                                         : isMemberOfStringMapping(t, p);
                                          });
                               }),
                types.end());
}

/// Of T & string | T & number, where T extends string | number, makes T.
void Checker::removeConstrainedTypeVariables(TypeVec& types)
{
    auto isConstraining = [](const Type* t) {
        return (t->flags & TypeFlags::Intersection) && (t->objectFlags & ObjectFlags::IsConstrainedTypeVariable);
    };
    auto variableIndex = [](Type* t) -> std::size_t {
        return static_cast<IntersectionType*>(t)->types[0]->flags & TypeFlags::TypeVariable ? 0 : 1;
    };
    TypeVec typeVariables;
    for (Type* t : types)
        if (isConstraining(t))
            pushIfUnique(typeVariables, static_cast<IntersectionType*>(t)->types[variableIndex(t)]);
    for (Type* typeVariable : typeVariables) {
        TypeVec primitives;
        for (Type* t : types)
            if (isConstraining(t)) {
                const std::size_t index = variableIndex(t);
                if (static_cast<IntersectionType*>(t)->types[index] == typeVariable)
                    insertType(primitives, static_cast<IntersectionType*>(t)->types[1 - index]);
            }
        // When every member of the variable's constraint has such an intersection, together they are the variable.
        Type* constraint = getBaseConstraintOfType(typeVariable);
        if (constraint && everyType(constraint, [&](Type* t) { return containsType(primitives, t); })) {
            types.erase(std::remove_if(types.begin(), types.end(),
                                       [&](Type* t) {
                                           if (!isConstraining(t))
                                               return false;
                                           const std::size_t index = variableIndex(t);
                                           return static_cast<IntersectionType*>(t)->types[index] == typeVariable &&
                                                  containsType(primitives,
                                                               static_cast<IntersectionType*>(t)->types[1 - index]);
                                       }),
                        types.end());
            insertType(types, typeVariable);
        }
    }
}

static void addNamedUnions(TypeVec& namedUnions, const TypeVec& types)
{
    for (Type* t : types)
        if (t->flags & TypeFlags::Union) {
            Type* origin = static_cast<UnionType*>(t)->origin;
            if (t->aliasSymbol || (origin && !(origin->flags & TypeFlags::Union)))
                pushIfUnique(namedUnions, t);
            else if (origin)
                addNamedUnions(namedUnions, static_cast<UnionType*>(origin)->types);
        }
}

Type* Checker::createOriginUnionOrIntersectionType(std::uint32_t flags, TypeVec types)
{
    auto* type = arena.make<UnionOrIntersectionType>();
    createTypeWithId(type, flags);
    type->types = std::move(types);
    return type;
}

Type* Checker::getUnionType(const TypeVec& types, UnionReduction reduction, Symbol* aliasSymbol,
                            const TypeVec* aliasTypeArguments, Type* origin)
{
    if (types.empty())
        return neverType;
    if (types.size() == 1)
        return types[0];
    // A union with one more type (undefined, mostly) is asked for again and again.
    if (types.size() == 2 && !origin && ((types[0]->flags | types[1]->flags) & TypeFlags::Union)) {
        IdKey key{char32_t(std::min(types[0]->id, types[1]->id)), char32_t(reduction),
                           char32_t(std::max(types[0]->id, types[1]->id))};
        key += getAliasId(aliasSymbol, aliasTypeArguments);
        const auto it = unionOfUnionTypes_.find(key);
        if (it != unionOfUnionTypes_.end())
            return it->second;
        Type* result = getUnionTypeWorker(types, reduction, aliasSymbol, aliasTypeArguments, nullptr);
        unionOfUnionTypes_.emplace(std::move(key), result);
        return result;
    }
    return getUnionTypeWorker(types, reduction, aliasSymbol, aliasTypeArguments, origin);
}

Type* Checker::getUnionTypeWorker(const TypeVec& types, UnionReduction reduction, Symbol* aliasSymbol,
                                  const TypeVec* aliasTypeArguments, Type* origin)
{
    TypeVec typeSet;
    const std::uint32_t includes = addTypesToUnion(typeSet, 0, types);
    if (reduction != UnionReduction::None) {
        if (includes & TypeFlags::AnyOrUnknown) {
            if (!(includes & TypeFlags::Any))
                return unknownType;
            return includes & TypeFlags::IncludesWildcard ? wildcardType
                   : includes & TypeFlags::IncludesError  ? errorType
                                                          : anyType;
        }
        // "missing" says no more than "undefined" beside it.
        if ((includes & TypeFlags::Undefined) && missingType != undefinedType && contains(typeSet, undefinedType))
            typeSet.erase(std::remove(typeSet.begin(), typeSet.end(), missingType), typeSet.end());
        if ((includes & (TypeFlags::Enum | TypeFlags::Literal | TypeFlags::UniqueESSymbol | TypeFlags::TemplateLiteral |
                         TypeFlags::StringMapping)) ||
            ((includes & TypeFlags::Void) && (includes & TypeFlags::Undefined)))
            removeRedundantLiteralTypes(typeSet, includes, reduction == UnionReduction::Subtype);
        if ((includes & TypeFlags::StringLiteral) &&
            (includes & (TypeFlags::TemplateLiteral | TypeFlags::StringMapping)))
            removeStringLiteralsMatchedByTemplateLiterals(typeSet);
        if (includes & TypeFlags::IncludesConstrainedTypeVariable)
            removeConstrainedTypeVariables(typeSet);
        if (reduction == UnionReduction::Subtype) {
            TypeVec* reduced = removeSubtypes(std::move(typeSet), (includes & TypeFlags::Object) != 0);
            if (!reduced)
                return errorType;
            typeSet = *reduced;
        }
        if (typeSet.empty()) {
            if (includes & TypeFlags::Null)
                return includes & TypeFlags::IncludesNonWideningType ? nullType : nullWideningType;
            if (includes & TypeFlags::Undefined)
                return includes & TypeFlags::IncludesNonWideningType ? undefinedType : undefinedWideningType;
            return neverType;
        }
    }
    if (!origin && (includes & TypeFlags::Union)) {
        TypeVec namedUnions;
        addNamedUnions(namedUnions, types);
        TypeVec reducedTypes;
        for (Type* t : typeSet)
            if (std::none_of(namedUnions.begin(), namedUnions.end(),
                             [&](Type* u) { return containsType(static_cast<UnionType*>(u)->types, t); }))
                reducedTypes.push_back(t);
        if (!aliasSymbol && namedUnions.size() == 1 && reducedTypes.empty())
            return namedUnions[0];
        // The names are kept only when the named unions do not overlap.
        std::size_t namedTypesCount = 0;
        for (Type* u : namedUnions)
            namedTypesCount += static_cast<UnionType*>(u)->types.size();
        if (namedTypesCount + reducedTypes.size() == typeSet.size()) {
            for (Type* t : namedUnions)
                insertType(reducedTypes, t);
            origin = createOriginUnionOrIntersectionType(TypeFlags::Union, std::move(reducedTypes));
        }
    }
    const std::uint32_t objectFlags =
        (includes & TypeFlags::NotPrimitiveUnion ? 0 : std::uint32_t(ObjectFlags::PrimitiveUnion)) |
        (includes & TypeFlags::Intersection ? std::uint32_t(ObjectFlags::ContainsIntersections) : 0);
    return getUnionTypeFromSortedList(std::move(typeSet), objectFlags, aliasSymbol, aliasTypeArguments, origin);
}

Type* Checker::getUnionTypeFromSortedList(TypeVec types, std::uint32_t objectFlags, Symbol* aliasSymbol,
                                          const TypeVec* aliasTypeArguments, Type* origin)
{
    if (types.empty())
        return neverType;
    if (types.size() == 1)
        return types[0];
    IdKey key;
    if (!origin) {
        key = getTypeListId(&types);
    } else if (origin->flags & TypeFlags::Union) {
        key = kUnionMark + getTypeListId(&static_cast<UnionType*>(origin)->types);
    } else if (origin->flags & TypeFlags::Intersection) {
        key = kIntersectionMark + getTypeListId(&static_cast<IntersectionType*>(origin)->types);
    } else {
        // The origin alone is not enough: "keyof x" can have several values while the members of x are being resolved.
        key = {kIndexMark, char32_t(static_cast<IndexType*>(origin)->type->id), kListMark};
        key += getTypeListId(&types);
    }
    key += getAliasId(aliasSymbol, aliasTypeArguments);
    Type*& slot = unionTypes_[key];
    if (!slot) {
        auto* type = arena.make<UnionType>();
        createTypeWithId(type, TypeFlags::Union);
        type->objectFlags = objectFlags | getPropagatingFlagsOfTypes(&types, TypeFlags::Nullable);
        type->types = std::move(types);
        type->origin = origin;
        type->aliasSymbol = aliasSymbol;
        type->aliasTypeArguments = aliasTypeArguments;
        if (type->types.size() == 2 && (type->types[0]->flags & TypeFlags::BooleanLiteral) &&
            (type->types[1]->flags & TypeFlags::BooleanLiteral))
            type->flags |= TypeFlags::Boolean;
        slot = type;
    }
    return slot;
}

// ================================================================== intersections ===

std::uint32_t Checker::addTypeToIntersection(TypeVec& typeSet, std::uint32_t includes, Type* type)
{
    const std::uint32_t flags = type->flags;
    if (flags & TypeFlags::Intersection)
        return addTypesToIntersection(typeSet, includes, static_cast<IntersectionType*>(type)->types);
    if (isEmptyAnonymousObjectType(type)) {
        if (!(includes & TypeFlags::IncludesEmptyObject)) {
            includes |= TypeFlags::IncludesEmptyObject;
            typeSet.push_back(type);
        }
        return includes;
    }
    if (flags & TypeFlags::AnyOrUnknown) {
        if (type == wildcardType)
            includes |= TypeFlags::IncludesWildcard;
        if (isErrorTypeOrUnresolved(type))
            includes |= TypeFlags::IncludesError;
    } else if (strictNullChecks || !(flags & TypeFlags::Nullable)) {
        if (type == missingType && missingType != undefinedType) {
            includes |= TypeFlags::IncludesMissingType;
            type = undefinedType;
        }
        if (!contains(typeSet, type)) {
            if ((type->flags & TypeFlags::Unit) && (includes & TypeFlags::Unit)) {
                // The member of an enum is a subtype of the plain literal with its value.
                const auto isMemberOf = [](const Type* member, const Type* literal) {
                    if (!(member->flags & TypeFlags::EnumLiteral) || (literal->flags & TypeFlags::EnumLiteral))
                        return false;
                    const auto *const a = static_cast<const LiteralType*>(member), *const b = static_cast<const LiteralType*>(literal);
                    return (member->flags & literal->flags & TypeFlags::StringLiteral) ? a->stringValue == b->stringValue
                           : (member->flags & literal->flags & TypeFlags::NumberLiteral) != 0 && a->numberValue == b->numberValue;
                };
                for (Type*& other : typeSet) {
                    if (isMemberOf(type, other)) {
                        other = type;
                        return includes | (flags & TypeFlags::IncludesMask);
                    }
                    if (isMemberOf(other, type))
                        return includes;
                }
                // Two different unit types: NonPrimitive beside them makes the intersection empty.
                includes |= TypeFlags::NonPrimitive;
            }
            typeSet.push_back(type);
        }
    }
    return includes | (flags & TypeFlags::IncludesMask);
}

std::uint32_t Checker::addTypesToIntersection(TypeVec& typeSet, std::uint32_t includes, const TypeVec& types)
{
    for (Type* type : types)
        includes = addTypeToIntersection(typeSet, includes, getRegularTypeOfLiteralType(type));
    return includes;
}

void Checker::removeRedundantSupertypes(TypeVec& types, std::uint32_t includes)
{
    types.erase(
        std::remove_if(types.begin(), types.end(),
                       [&](Type* t) {
                           return ((t->flags & TypeFlags::String) &&
                                   (includes & (TypeFlags::StringLiteral | TypeFlags::TemplateLiteral |
                                                TypeFlags::StringMapping))) ||
                                  ((t->flags & TypeFlags::Number) && (includes & TypeFlags::NumberLiteral)) ||
                                  ((t->flags & TypeFlags::BigInt) && (includes & TypeFlags::BigIntLiteral)) ||
                                  ((t->flags & TypeFlags::ESSymbol) && (includes & TypeFlags::UniqueESSymbol)) ||
                                  ((t->flags & TypeFlags::Void) && (includes & TypeFlags::Undefined)) ||
                                  ((includes & TypeFlags::DefinitelyNonNullable) && isEmptyAnonymousObjectType(t));
                       }),
        types.end());
}

/// Drops the patterns a literal beside them matches; true when one does not match: then nothing does.
bool Checker::extractRedundantTemplateLiterals(TypeVec& types)
{
    TypeVec literals;
    for (Type* t : types)
        if (t->flags & TypeFlags::StringLiteral)
            literals.push_back(t);
    for (std::size_t i = types.size(); i-- > 0;) {
        Type* t = types[i];
        if (!(t->flags & (TypeFlags::TemplateLiteral | TypeFlags::StringMapping)))
            continue;
        for (Type* literal : literals) {
            if (isTypeSubtypeOf(literal, t)) {
                types.erase(types.begin() + std::ptrdiff_t(i));
                break;
            }
            if (isPatternLiteralType(t))
                return true;
        }
    }
    return false;
}

bool Checker::eachUnionContains(const TypeVec& unionTypes, Type* type)
{
    for (Type* u : unionTypes) {
        const TypeVec& types = static_cast<UnionType*>(u)->types;
        if (containsType(types, type))
            continue;
        if ((type->flags & TypeFlags::EnumLiteral) && (type->flags & TypeFlags::StringOrNumberLiteral)) {
            // The member of an enum is a subtype of the plain literal with its value.
            const auto* const literal = static_cast<const LiteralType*>(type);
            if (containsType(types, type->flags & TypeFlags::StringLiteral ? getStringLiteralType(literal->stringValue)
                                                                          : getNumberLiteralType(literal->numberValue)))
                continue;
        }
        if (type == missingType)
            return containsType(types, undefinedType);
        if (type == undefinedType)
            return containsType(types, missingType);
        Type* primitive = type->flags & TypeFlags::StringLiteral                       ? stringType
                          : type->flags & (TypeFlags::Enum | TypeFlags::NumberLiteral) ? numberType
                          : type->flags & TypeFlags::BigIntLiteral                     ? bigintType
                          : type->flags & TypeFlags::UniqueESSymbol                    ? esSymbolType
                                                                                       : nullptr;
        if (!primitive || !containsType(types, primitive))
            return false;
    }
    return true;
}

/// Makes one union of the unions of primitive types in the list; false when there is at most one.
bool Checker::intersectUnionsOfPrimitiveTypes(TypeVec& types)
{
    auto isPrimitiveUnion = [](const Type* t) {
        return (t->flags & TypeFlags::Union) && (t->objectFlags & ObjectFlags::PrimitiveUnion);
    };
    const auto first = std::find_if(types.begin(), types.end(), isPrimitiveUnion);
    if (first == types.end())
        return false;
    const std::size_t index = std::size_t(first - types.begin());
    TypeVec unionTypes{types[index]};
    for (std::size_t i = index + 1; i < types.size();)
        if (isPrimitiveUnion(types[i])) {
            unionTypes.push_back(types[i]);
            types.erase(types.begin() + std::ptrdiff_t(i));
        } else {
            ++i;
        }
    if (unionTypes.size() == 1)
        return false;
    TypeVec checked, result;
    for (Type* u : unionTypes)
        for (Type* t : static_cast<UnionType*>(u)->types)
            if (insertType(checked, t) && eachUnionContains(unionTypes, t)) {
                // undefined and missing come first, and count as one here.
                if (missingType != undefinedType && !result.empty()) {
                    if (t == undefinedType && result[0] == missingType)
                        continue;
                    if (t == missingType && result[0] == undefinedType) {
                        result[0] = missingType;
                        continue;
                    }
                }
                insertType(result, t);
            }
    types[index] = getUnionTypeFromSortedList(std::move(result), ObjectFlags::PrimitiveUnion);
    return true;
}

Type* Checker::createIntersectionType(TypeVec types, std::uint32_t objectFlags, Symbol* aliasSymbol,
                                      const TypeVec* aliasTypeArguments)
{
    auto* type = arena.make<IntersectionType>();
    createTypeWithId(type, TypeFlags::Intersection);
    type->objectFlags = objectFlags | getPropagatingFlagsOfTypes(&types, TypeFlags::Nullable);
    type->types = std::move(types);
    type->aliasSymbol = aliasSymbol;
    type->aliasTypeArguments = aliasTypeArguments;
    return type;
}

static std::size_t getConstituentCountOfTypes(const TypeVec& types);
static std::size_t getConstituentCount(const Type* type)
{
    if (!(type->flags & TypeFlags::UnionOrIntersection) || type->aliasSymbol)
        return 1;
    const auto* combined = static_cast<const UnionOrIntersectionType*>(type);
    if ((type->flags & TypeFlags::Union) && combined->origin)
        return getConstituentCount(combined->origin);
    return getConstituentCountOfTypes(combined->types);
}
static std::size_t getConstituentCountOfTypes(const TypeVec& types)
{
    std::size_t count = 0;
    for (const Type* t : types)
        count += getConstituentCount(t);
    return count;
}

static std::size_t getCrossProductUnionSize(const TypeVec& types)
{
    std::size_t size = 1;
    for (const Type* t : types) {
        if (t->flags & TypeFlags::Union)
            size = std::min<std::size_t>(size * static_cast<const UnionType*>(t)->types.size(), std::size_t(1) << 40);
        else if (t->flags & TypeFlags::Never)
            return 0;
    }
    return size;
}

bool Checker::checkCrossProductUnionSize(std::size_t size)
{
    if (size < 100000)
        return true;
    error(currentNode, Diagnostics::Expression_produces_a_union_type_that_is_too_complex_to_represent);
    return false;
}

bool Checker::checkCrossProductUnionOfTypes(const TypeVec& types)
{
    return checkCrossProductUnionSize(getCrossProductUnionSize(types));
}

TypeVec Checker::getCrossProductIntersections(const TypeVec& types, unsigned flags)
{
    const std::size_t count = getCrossProductUnionSize(types);
    TypeVec intersections;
    for (std::size_t i = 0; i < count; ++i) {
        TypeVec constituents = types;
        std::size_t n = i;
        for (std::size_t j = types.size(); j-- > 0;)
            if (types[j]->flags & TypeFlags::Union) {
                const TypeVec& sourceTypes = static_cast<UnionType*>(types[j])->types;
                constituents[j] = sourceTypes[n % sourceTypes.size()];
                n /= sourceTypes.size();
            }
        Type* t = getIntersectionType(constituents, flags);
        if (!(t->flags & TypeFlags::Never))
            intersections.push_back(t);
    }
    return intersections;
}

Type* Checker::getIntersectionType(const TypeVec& types, unsigned flags, Symbol* aliasSymbol,
                                   const TypeVec* aliasTypeArguments)
{
    TypeVec typeSet;
    const std::uint32_t includes = addTypesToIntersection(typeSet, 0, types);
    std::uint32_t objectFlags = 0;
    if (includes & TypeFlags::Never)
        return contains(typeSet, silentNeverType) ? silentNeverType : neverType;
    // Types no value has: an object type and null or undefined, or two kinds of primitive types.
    auto disjoint = [&](std::uint32_t domain) {
        return (includes & domain) && (includes & (TypeFlags::DisjointDomains & ~domain));
    };
    if ((strictNullChecks && (includes & TypeFlags::Nullable) &&
         (includes & (TypeFlags::Object | TypeFlags::NonPrimitive | TypeFlags::IncludesEmptyObject))) ||
        disjoint(TypeFlags::NonPrimitive) || disjoint(TypeFlags::StringLike) || disjoint(TypeFlags::NumberLike) ||
        disjoint(TypeFlags::BigIntLike) || disjoint(TypeFlags::ESSymbolLike) || disjoint(TypeFlags::VoidLike))
        return neverType;
    if ((includes & (TypeFlags::TemplateLiteral | TypeFlags::StringMapping)) && (includes & TypeFlags::StringLiteral) &&
        extractRedundantTemplateLiterals(typeSet))
        return neverType;
    if (includes & TypeFlags::Any)
        return includes & TypeFlags::IncludesWildcard ? wildcardType
               : includes & TypeFlags::IncludesError  ? errorType
                                                      : anyType;
    if (!strictNullChecks && (includes & TypeFlags::Nullable))
        return includes & TypeFlags::IncludesEmptyObject ? neverType
               : includes & TypeFlags::Undefined         ? undefinedType
                                                         : nullType;
    if (((includes & TypeFlags::String) &&
         (includes & (TypeFlags::StringLiteral | TypeFlags::TemplateLiteral | TypeFlags::StringMapping))) ||
        ((includes & TypeFlags::Number) && (includes & TypeFlags::NumberLiteral)) ||
        ((includes & TypeFlags::BigInt) && (includes & TypeFlags::BigIntLiteral)) ||
        ((includes & TypeFlags::ESSymbol) && (includes & TypeFlags::UniqueESSymbol)) ||
        ((includes & TypeFlags::Void) && (includes & TypeFlags::Undefined)) ||
        ((includes & TypeFlags::IncludesEmptyObject) && (includes & TypeFlags::DefinitelyNonNullable)))
        if (!(flags & IntersectionFlags::NoSupertypeReduction))
            removeRedundantSupertypes(typeSet, includes);
    if (includes & TypeFlags::IncludesMissingType)
        std::replace(typeSet.begin(), typeSet.end(), undefinedType, missingType);
    if (typeSet.empty())
        return unknownType;
    if (typeSet.size() == 1)
        return typeSet[0];
    if (typeSet.size() == 2 && !(flags & IntersectionFlags::NoConstraintReduction)) {
        const std::size_t typeVarIndex = typeSet[0]->flags & TypeFlags::TypeVariable ? 0 : 1;
        Type* typeVariable = typeSet[typeVarIndex];
        Type* primitiveType = typeSet[1 - typeVarIndex];
        const bool isPrimitive = (primitiveType->flags & (TypeFlags::Primitive | TypeFlags::NonPrimitive)) &&
                                 !isGenericStringLikeType(primitiveType);
        if ((typeVariable->flags & TypeFlags::TypeVariable) &&
            (isPrimitive || (includes & TypeFlags::IncludesEmptyObject))) {
            // T & P: T a type variable, P a primitive type, "object" or {}.
            Type* constraint = getBaseConstraintOfType(typeVariable);
            if (constraint && everyType(constraint, [this](Type* t) {
                    return (t->flags & (TypeFlags::Primitive | TypeFlags::NonPrimitive)) ||
                           isEmptyAnonymousObjectType(t);
                })) {
                if (isTypeStrictSubtypeOf(constraint, primitiveType))
                    return typeVariable;
                if (!((constraint->flags & TypeFlags::Union) &&
                      someType(constraint, [&](Type* t) { return isTypeStrictSubtypeOf(t, primitiveType); })) &&
                    !isTypeStrictSubtypeOf(primitiveType, constraint))
                    // Neither says anything about the other: nothing is both.
                    return neverType;
                // Kept, but marked: a union of such intersections can become T again (removeConstrainedTypeVariables).
                objectFlags = ObjectFlags::IsConstrainedTypeVariable;
            }
        }
    }
    IdKey key = getTypeListId(&typeSet);
    if (flags & IntersectionFlags::NoConstraintReduction)
        key.push_back(kNoReductionMark);
    else
        key += getAliasId(aliasSymbol, aliasTypeArguments);
    const auto found = intersectionTypes_.find(key);
    if (found != intersectionTypes_.end())
        return found->second;
    auto removeFromEach = [&](std::uint32_t flag) {
        for (Type*& t : typeSet)
            t = filterType(t, [&](Type* u) { return !(u->flags & flag); });
    };
    Type* result;
    if (!(includes & TypeFlags::Union)) {
        result = createIntersectionType(std::move(typeSet), objectFlags, aliasSymbol, aliasTypeArguments);
    } else if (intersectUnionsOfPrimitiveTypes(typeSet)) {
        // The list is shorter now, and its flags are others: from the start. It happens once at most.
        result = getIntersectionType(typeSet, flags, aliasSymbol, aliasTypeArguments);
    } else if (std::all_of(typeSet.begin(), typeSet.end(), [](Type* t) {
                   return (t->flags & TypeFlags::Union) &&
                          (static_cast<UnionType*>(t)->types[0]->flags & TypeFlags::Undefined);
               })) {
        Type* undefinedPart =
            std::any_of(typeSet.begin(), typeSet.end(), [this](Type* t) { return containsMissingType(t); })
                ? missingType
                : undefinedType;
        removeFromEach(TypeFlags::Undefined);
        result = getUnionType({getIntersectionType(typeSet, flags), undefinedPart});
    } else if (std::all_of(typeSet.begin(), typeSet.end(), [](Type* t) {
                   return (t->flags & TypeFlags::Union) &&
                          ((static_cast<UnionType*>(t)->types[0]->flags & TypeFlags::Null) ||
                           (static_cast<UnionType*>(t)->types[1]->flags & TypeFlags::Null));
               })) {
        removeFromEach(TypeFlags::Null);
        result = getUnionType({getIntersectionType(typeSet, flags), nullType});
    } else if (typeSet.size() >= 3 && types.size() > 2) {
        // A & B & C & D as (A & B) & (C & D): each half may reduce before the cross product of both is made.
        const auto middle = typeSet.begin() + std::ptrdiff_t(typeSet.size() / 2);
        result = getIntersectionType({getIntersectionType(TypeVec(typeSet.begin(), middle), flags),
                                      getIntersectionType(TypeVec(middle, typeSet.end()), flags)},
                                     flags, aliasSymbol, aliasTypeArguments);
    } else {
        // X & (A | B) & (C | D) becomes X & A & C | X & A & D | X & B & C | X & B & D.
        if (!checkCrossProductUnionOfTypes(typeSet))
            return errorType;
        const TypeVec constituents = getCrossProductIntersections(typeSet, flags);
        // The form it was written in is kept where that is the shorter one.
        Type* origin = nullptr;
        if (std::any_of(constituents.begin(), constituents.end(),
                        [](Type* t) { return (t->flags & TypeFlags::Intersection) != 0; }) &&
            getConstituentCountOfTypes(constituents) > getConstituentCountOfTypes(typeSet))
            origin = createOriginUnionOrIntersectionType(TypeFlags::Intersection, typeSet);
        result = getUnionType(constituents, UnionReduction::Literal, aliasSymbol, aliasTypeArguments, origin);
    }
    intersectionTypes_.emplace(std::move(key), result);
    return result;
}

// ================================================================== references, arrays, tuples ===

TypeReference* Checker::createTypeReference(InterfaceType* target, const TypeVec* typeArguments)
{
    if (!target->instantiations)
        target->instantiations = arena.make<IdMap<Type*>>();
    Type*& slot = (*target->instantiations)[getTypeListId(typeArguments)];
    if (!slot) {
        auto* type = static_cast<TypeReference*>(createObjectType(ObjectFlags::Reference, target->symbol));
        type->objectFlags |= getPropagatingFlagsOfTypes(typeArguments);
        type->target = target;
        type->resolvedTypeArguments = arena.make<TypeVec>(typeArguments ? *typeArguments : TypeVec());
        slot = type;
    }
    return static_cast<TypeReference*>(slot);
}

TypeReference* Checker::createDeferredTypeReference(InterfaceType* target, Node* node, TypeMapper* mapper,
                                                    Symbol* aliasSymbol, const TypeVec* aliasTypeArguments)
{
    if (!aliasSymbol) {
        aliasSymbol = getAliasSymbolForTypeNode(node);
        aliasTypeArguments = instantiateTypesOrNull(getTypeArgumentsForAliasSymbol(aliasSymbol), mapper);
    }
    auto* type = static_cast<TypeReference*>(createObjectType(ObjectFlags::Reference, target->symbol));
    type->target = target;
    type->node = node;
    type->mapper = mapper;
    type->aliasSymbol = aliasSymbol;
    type->aliasTypeArguments = aliasTypeArguments;
    return type;
}

/// "a" and then "b"; null when both are.
TypeVec* Checker::concatenateTypes(const TypeVec* a, const TypeVec* b)
{
    if (!a && !b)
        return nullptr;
    auto* result = arena.make<TypeVec>(a ? *a : TypeVec());
    if (b)
        result->insert(result->end(), b->begin(), b->end());
    return result;
}

const TypeVec& Checker::getTypeArguments(Type* reference)
{
    auto* type = static_cast<TypeReference*>(reference);
    if (type->resolvedTypeArguments)
        return *type->resolvedTypeArguments;
    InterfaceType* target = getTargetOfReference(type);
    // What a circular reference gets: its own outer parameters, and errors for the rest.
    auto errorArguments = [&]() -> TypeVec* {
        const TypeVec errors(target->localTypeParameters ? target->localTypeParameters->size() : 0, errorType);
        return arena.make<TypeVec>(*concatenateTypes(target->outerTypeParameters, &errors));
    };
    if (!pushTypeResolution(type, TypeSystemPropertyName::ResolvedTypeArguments))
        return *errorArguments();
    Node* node = type->node;
    TypeVec typeArguments;
    if (node) {
        if (node->is(Kind::TypeReference)) {
            if (target->outerTypeParameters)
                typeArguments = *target->outerTypeParameters;
            const TypeVec own = getEffectiveTypeArguments(node, *target->localTypeParameters);
            typeArguments.insert(typeArguments.end(), own.begin(), own.end());
        } else if (node->is(Kind::ArrayType)) {
            typeArguments.push_back(getTypeFromTypeNode(node->type));
        } else {
            for (Node* element : node->list)
                typeArguments.push_back(getTypeFromTypeNode(element));
        }
    }
    if (popTypeResolution()) {
        if (!type->resolvedTypeArguments)
            type->resolvedTypeArguments = arena.make<TypeVec>(
                type->mapper ? instantiateTypes(typeArguments, type->mapper) : std::move(typeArguments));
    } else {
        if (!type->resolvedTypeArguments)
            type->resolvedTypeArguments = errorArguments();
        if (target->symbol)
            error(node ? node : currentNode, Diagnostics::Type_arguments_for_0_circularly_reference_themselves,
                  {symbolToString(target->symbol)});
        else
            error(node ? node : currentNode, Diagnostics::Tuple_type_arguments_circularly_reference_themselves);
    }
    return *type->resolvedTypeArguments;
}

int Checker::getTypeReferenceArity(Type* reference)
{
    const TypeVec* typeParameters = getTargetOfReference(reference)->typeParameters;
    return typeParameters ? int(typeParameters->size()) : 0;
}

Type* Checker::createTypeFromGenericGlobalType(Type* genericGlobalType, const TypeVec& typeArguments)
{
    return genericGlobalType != emptyGenericType
               ? createTypeReference(static_cast<InterfaceType*>(genericGlobalType), &typeArguments)
               : emptyObjectType;
}

Type* Checker::createArrayType(Type* elementType, bool readonly)
{
    return createTypeFromGenericGlobalType(readonly ? globalReadonlyArrayType : globalArrayType, {elementType});
}

Type* Checker::createTupleType(const TypeVec& elementTypes, const PoolVector<std::uint32_t>* elementFlags,
                               bool readonly, const PoolVector<Node*>& namedMemberDeclarations)
{
    TupleType* target = getTupleTargetType(
        elementFlags ? *elementFlags : PoolVector<std::uint32_t>(elementTypes.size(), ElementFlags::Required),
        readonly, namedMemberDeclarations);
    if (target == emptyGenericType)
        return emptyObjectType;
    return elementTypes.empty() ? target : createNormalizedTypeReference(target, &elementTypes);
}

TupleType* Checker::getTupleTargetType(const PoolVector<std::uint32_t>& elementFlags, bool readonly,
                                       const PoolVector<Node*>& namedMemberDeclarations)
{
    // [...X[]] is X[].
    if (elementFlags.size() == 1 && (elementFlags[0] & ElementFlags::Rest))
        return static_cast<TupleType*>(readonly ? globalReadonlyArrayType : globalArrayType);
    std::string key;
    for (const std::uint32_t f : elementFlags)
        key += f & ElementFlags::Required ? '#' : f & ElementFlags::Optional ? '?' : f & ElementFlags::Rest ? '.' : '*';
    if (readonly)
        key += 'R';
    if (std::any_of(namedMemberDeclarations.begin(), namedMemberDeclarations.end(),
                    [](const Node* n) { return n != nullptr; }))
        for (const Node* n : namedMemberDeclarations)
            key +=
                "," + (n ? (n->id ? std::to_string(n->id) : "@" + std::to_string(reinterpret_cast<std::uintptr_t>(n)))
                         : std::string("_"));
    TupleType*& slot = tupleTypes_[key];
    if (!slot)
        slot = createTupleTargetType(elementFlags, readonly, namedMemberDeclarations);
    return slot;
}

/// The generic tuple with these elements: a class with a type parameter for each element, properties "0", "1"... for the
/// ones with a fixed place, "length", and an array of the elements as its base.
TupleType* Checker::createTupleTargetType(const PoolVector<std::uint32_t>& elementFlags, bool readonly,
                                          const PoolVector<Node*>& namedMemberDeclarations)
{
    const std::size_t arity = elementFlags.size();
    std::uint32_t minLength = 0, combinedFlags = 0;
    TypeVec* typeParameters = arity ? arena.make<TypeVec>() : nullptr;
    SymbolVec properties;
    const std::uint32_t checkFlags = readonly ? std::uint32_t(CheckFlags::Readonly) : 0;
    for (std::size_t i = 0; i < arity; ++i) {
        const std::uint32_t flags = elementFlags[i];
        TypeParameter* typeParameter = createTypeParameter();
        typeParameters->push_back(typeParameter);
        combinedFlags |= flags;
        if (flags & (ElementFlags::Required | ElementFlags::Variadic))
            ++minLength;
        if (!(combinedFlags & ElementFlags::Variable)) {
            Symbol* property = createSymbol(
                SymbolFlags::Property | (flags & ElementFlags::Optional ? std::uint32_t(SymbolFlags::Optional) : 0),
                intern(std::to_string(i)), checkFlags);
            getSymbolLinks(property).type = typeParameter;
            properties.push_back(property);
        }
    }
    const std::size_t fixedLength = properties.size();
    Symbol* lengthSymbol = createSymbol(SymbolFlags::Property, intern("length"), checkFlags);
    if (combinedFlags & ElementFlags::Variable) {
        getSymbolLinks(lengthSymbol).type = numberType;
    } else {
        TypeVec literalTypes;
        for (std::size_t i = minLength; i <= arity; ++i)
            literalTypes.push_back(getNumberLiteralType(double(i)));
        getSymbolLinks(lengthSymbol).type = getUnionType(literalTypes);
    }
    properties.push_back(lengthSymbol);
    auto* type = static_cast<TupleType*>(createObjectType(ObjectFlags::Tuple | ObjectFlags::Reference));
    type->typeParameters = typeParameters;
    type->localTypeParameters = typeParameters;
    type->instantiations = arena.make<IdMap<Type*>>();
    type->instantiations->emplace(getTypeListId(typeParameters), type);
    type->target = type;
    type->resolvedTypeArguments = typeParameters ? typeParameters : arena.make<TypeVec>();
    TypeParameter* thisType = createTypeParameter();
    thisType->isThisType = true;
    thisType->constraint = type;
    type->thisType = thisType;
    type->declaredMembersResolved = true;
    type->declaredProperties = std::move(properties);
    type->elementFlags = elementFlags;
    type->minLength = minLength;
    type->fixedLength = std::uint32_t(fixedLength);
    type->combinedFlags = combinedFlags;
    type->readonly = readonly;
    type->labeledElementDeclarations = namedMemberDeclarations;
    return type;
}

Type* Checker::createNormalizedTypeReference(InterfaceType* target, const TypeVec* typeArguments)
{
    if (target->objectFlags & ObjectFlags::Tuple)
        return createNormalizedTupleType(static_cast<TupleType*>(target), typeArguments ? *typeArguments : TypeVec());
    return createTypeReference(target, typeArguments);
}

/// An array, or a type that can be used as one.
bool Checker::isArrayOrArrayLikeType(Type* type)
{
    return isArrayType(type) ||
           (!(type->flags & TypeFlags::Nullable) && isTypeAssignableTo(type, anyReadonlyArrayType));
}

/// Makes a tuple type with these elements. Afterwards every variadic element is generic, and without those the elements are
/// either required ones, optional ones and at most one rest element, or required ones, a rest element and required ones.
Type* Checker::createNormalizedTupleType(TupleType* target, const TypeVec& elementTypes)
{
    if (!(target->combinedFlags & ElementFlags::NonRequired))
        return createTypeReference(target, &elementTypes);
    const std::size_t count = std::min(elementTypes.size(), target->elementFlags.size());
    if (target->combinedFlags & ElementFlags::Variadic) {
        // [A, ...(B | C), D] is [A, ...B, D] | [A, ...C, D].
        for (std::size_t unionIndex = 0; unionIndex < count; ++unionIndex) {
            if (!(target->elementFlags[unionIndex] & ElementFlags::Variadic) ||
                !(elementTypes[unionIndex]->flags & (TypeFlags::Never | TypeFlags::Union)))
                continue;
            TypeVec spreads;
            for (std::size_t i = 0; i < count; ++i)
                spreads.push_back(target->elementFlags[i] & ElementFlags::Variadic ? elementTypes[i] : unknownType);
            if (!checkCrossProductUnionOfTypes(spreads))
                return errorType;
            return mapType(elementTypes[unionIndex], [&](Type* t) {
                TypeVec replaced = elementTypes;
                replaced[unionIndex] = t;
                return createNormalizedTupleType(target, replaced);
            });
        }
    }
    TypeVec expandedTypes;
    PoolVector<std::uint32_t> expandedFlags;
    PoolVector<Node*> expandedDeclarations;
    int lastRequiredIndex = -1, firstRestIndex = -1, lastOptionalOrRestIndex = -1;
    auto labelOf = [](const TupleType* t, std::size_t i) {
        return i < t->labeledElementDeclarations.size() ? t->labeledElementDeclarations[i] : nullptr;
    };
    auto addElement = [&](Type* type, std::uint32_t flags, Node* declaration) {
        const int index = int(expandedFlags.size());
        if (flags & ElementFlags::Required)
            lastRequiredIndex = index;
        if ((flags & ElementFlags::Rest) && firstRestIndex < 0)
            firstRestIndex = index;
        if (flags & (ElementFlags::Optional | ElementFlags::Rest))
            lastOptionalOrRestIndex = index;
        expandedTypes.push_back(flags & ElementFlags::Optional ? addOptionality(type, /*isProperty*/ true) : type);
        expandedFlags.push_back(flags);
        expandedDeclarations.push_back(declaration);
    };
    for (std::size_t i = 0; i < count; ++i) {
        Type* type = elementTypes[i];
        const std::uint32_t flags = target->elementFlags[i];
        if (!(flags & ElementFlags::Variadic)) {
            addElement(type, flags, labelOf(target, i));
        } else if (type->flags & TypeFlags::Any) {
            addElement(type, ElementFlags::Rest, labelOf(target, i));
        } else if ((type->flags & TypeFlags::InstantiableNonPrimitive) || isGenericMappedType(type) ||
                   ((type->flags & TypeFlags::Intersection) && isGenericObjectType(type))) {
            addElement(type, ElementFlags::Variadic, labelOf(target, i));
        } else if (isTupleType(type)) {
            const TypeVec elements = getTupleElementTypes(type);
            if (elements.size() + expandedTypes.size() >= 10000) {
                error(currentNode, isPartOfTypeNode(currentNode)
                                       ? Diagnostics::Type_produces_a_tuple_type_that_is_too_large_to_represent
                                       : Diagnostics::Expression_produces_a_tuple_type_that_is_too_large_to_represent);
                return errorType;
            }
            const auto* spread = static_cast<TupleType*>(getTargetOfReference(type));
            for (std::size_t n = 0; n < elements.size(); ++n)
                addElement(elements[n], spread->elementFlags[n], labelOf(spread, n));
        } else {
            Type* elementType = isArrayOrArrayLikeType(type) ? getIndexTypeOfType(type, numberType) : nullptr;
            addElement(elementType ? elementType : errorType, ElementFlags::Rest, labelOf(target, i));
        }
    }
    // An optional element before a required one is required.
    for (int i = 0; i < lastRequiredIndex; ++i)
        if (expandedFlags[std::size_t(i)] & ElementFlags::Optional)
            expandedFlags[std::size_t(i)] = ElementFlags::Required;
    if (firstRestIndex >= 0 && firstRestIndex < lastOptionalOrRestIndex) {
        // Everything from the first rest element to the last optional or rest one becomes one rest element.
        TypeVec merged;
        for (int i = firstRestIndex; i <= lastOptionalOrRestIndex; ++i) {
            Type* t = expandedTypes[std::size_t(i)];
            merged.push_back(
                expandedFlags[std::size_t(i)] & ElementFlags::Variadic ? getIndexedAccessType(t, numberType) : t);
        }
        expandedTypes[std::size_t(firstRestIndex)] = getUnionType(merged);
        const auto from = std::ptrdiff_t(firstRestIndex) + 1, to = std::ptrdiff_t(lastOptionalOrRestIndex) + 1;
        expandedTypes.erase(expandedTypes.begin() + from, expandedTypes.begin() + to);
        expandedFlags.erase(expandedFlags.begin() + from, expandedFlags.begin() + to);
        expandedDeclarations.erase(expandedDeclarations.begin() + from, expandedDeclarations.begin() + to);
    }
    TupleType* tupleTarget = getTupleTargetType(expandedFlags, target->readonly, expandedDeclarations);
    if (tupleTarget == emptyGenericType)
        return emptyObjectType;
    return expandedFlags.empty() ? static_cast<Type*>(tupleTarget) : createTypeReference(tupleTarget, &expandedTypes);
}

/// The element types of a tuple type, without the "this" argument a base type may have at the end.
TypeVec Checker::getTupleElementTypes(Type* tupleType)
{
    const TypeVec& typeArguments = getTypeArguments(tupleType);
    const std::size_t arity = std::size_t(getTypeReferenceArity(tupleType));
    return typeArguments.size() <= arity
               ? typeArguments
               : TypeVec(typeArguments.begin(), typeArguments.begin() + std::ptrdiff_t(arity));
}

Type* Checker::sliceTupleType(Type* type, int index, int endSkipCount)
{
    const auto* target = static_cast<TupleType*>(getTargetOfReference(type));
    const int endIndex = getTypeReferenceArity(type) - std::max(endSkipCount, 0);
    if (index > int(target->fixedLength)) {
        Type* restType = getRestTypeOfTupleType(type);
        return restType ? createArrayType(restType) : createTupleType({});
    }
    if (index >= endIndex)
        return createTupleType({});
    TypeVec types;
    PoolVector<std::uint32_t> flags;
    PoolVector<Node*> labels;
    const TypeVec typeArguments = getTypeArguments(type);
    for (int i = index; i < endIndex; ++i) {
        types.push_back(typeArguments[std::size_t(i)]);
        flags.push_back(target->elementFlags[std::size_t(i)]);
        if (std::size_t(i) < target->labeledElementDeclarations.size())
            labels.push_back(target->labeledElementDeclarations[std::size_t(i)]);
    }
    return createTupleType(types, &flags, /*readonly*/ false, labels);
}

Type* Checker::getRestTypeOfTupleType(Type* type)
{
    return getElementTypeOfSliceOfTupleType(type,
                                            int(static_cast<TupleType*>(getTargetOfReference(type))->fixedLength));
}

/// How many elements at the start have one of the flags.
int Checker::getStartElementCount(TupleType* type, std::uint32_t flags)
{
    std::size_t i = 0;
    while (i < type->elementFlags.size() && (type->elementFlags[i] & flags))
        ++i;
    return int(i);
}

/// How many elements at the end have one of the flags.
int Checker::getEndElementCount(TupleType* type, std::uint32_t flags)
{
    std::size_t i = type->elementFlags.size();
    while (i > 0 && (type->elementFlags[i - 1] & flags))
        --i;
    return int(type->elementFlags.size() - i);
}

int Checker::getTotalFixedElementCount(TupleType* type)
{
    return int(type->fixedLength) + getEndElementCount(type, ElementFlags::Fixed);
}

Type* Checker::getElementTypeOfSliceOfTupleType(Type* type, int index, int endSkipCount, bool writing,
                                                bool noReductions)
{
    const int length = getTypeReferenceArity(type) - endSkipCount;
    if (index >= length)
        return nullptr;
    const TypeVec typeArguments = getTypeArguments(type);
    const auto* target = static_cast<TupleType*>(getTargetOfReference(type));
    TypeVec elementTypes;
    for (int i = index; i < length; ++i) {
        Type* t = typeArguments[std::size_t(i)];
        elementTypes.push_back(
            target->elementFlags[std::size_t(i)] & ElementFlags::Variadic ? getIndexedAccessType(t, numberType) : t);
    }
    return writing ? getIntersectionType(elementTypes)
                   : getUnionType(elementTypes, noReductions ? UnionReduction::None : UnionReduction::Literal);
}

bool Checker::isArrayType(Type* type)
{
    if (!(type->flags & TypeFlags::Object) || !(type->objectFlags & ObjectFlags::Reference))
        return false;
    const Type* target = getTargetOfReference(type);
    return target == globalArrayType || target == globalReadonlyArrayType;
}

bool Checker::isReadonlyArrayType(Type* type)
{
    return (type->flags & TypeFlags::Object) && (type->objectFlags & ObjectFlags::Reference) &&
           getTargetOfReference(type) == globalReadonlyArrayType;
}

bool Checker::isMutableArrayOrTuple(Type* type)
{
    return (isArrayType(type) && !isReadonlyArrayType(type)) ||
           (isTupleType(type) && !static_cast<TupleType*>(getTargetOfReference(type))->readonly);
}

bool Checker::isArrayOrTupleType(Type* type)
{
    return isArrayType(type) || isTupleType(type);
}

bool Checker::isTupleType(Type* type)
{
    return (type->flags & TypeFlags::Object) && (type->objectFlags & ObjectFlags::Reference) &&
           (getTargetOfReference(type)->objectFlags & ObjectFlags::Tuple);
}

bool Checker::isGenericTupleType(Type* type)
{
    return isTupleType(type) &&
           (static_cast<TupleType*>(getTargetOfReference(type))->combinedFlags & ElementFlags::Variadic);
}

Type* Checker::getElementTypeOfArrayType(Type* type)
{
    return isArrayType(type) ? getTypeArguments(type)[0] : nullptr;
}

// ================================================================== type nodes ===

Type* Checker::getTypeFromTypeNode(Node* node)
{
    return getConditionalFlowTypeOfType(getTypeFromTypeNodeWorker(node), node);
}

TypeVec Checker::getTypesFromTypeNodes(NodeList nodes)
{
    TypeVec types;
    types.reserve(nodes.size());
    for (Node* n : nodes)
        types.push_back(getTypeFromTypeNode(n));
    return types;
}

Type* Checker::getTypeFromTypeNodeWorker(Node* node)
{
    switch (node->kind) {
        case Kind::AnyKeyword:
        case Kind::JSDocAllType: return anyType;
        case Kind::UnknownKeyword: return unknownType;
        case Kind::StringKeyword: return stringType;
        case Kind::NumberKeyword: return numberType;
        case Kind::BigIntKeyword: return bigintType;
        case Kind::BooleanKeyword: return booleanType;
        case Kind::SymbolKeyword: return esSymbolType;
        case Kind::VoidKeyword: return voidType;
        case Kind::UndefinedKeyword: return undefinedType;
        case Kind::NullKeyword: return nullType;
        case Kind::NeverKeyword: return neverType;
        case Kind::ObjectKeyword: return nonPrimitiveType;
        case Kind::IntrinsicKeyword: return intrinsicMarkerType;
        case Kind::ThisType:
        case Kind::ThisKeyword: return getTypeFromThisTypeNode(node);
        case Kind::LiteralType: return getTypeFromLiteralTypeNode(node);
        case Kind::TypeReference:
        case Kind::ExpressionWithTypeArguments: return getTypeFromTypeReference(node);
        case Kind::TypePredicate: return node->token ? voidType : booleanType;
        case Kind::TypeQuery: return getTypeFromTypeQueryNode(node);
        case Kind::ArrayType:
        case Kind::TupleType: return getTypeFromArrayOrTupleTypeNode(node);
        case Kind::OptionalType: return addOptionality(getTypeFromTypeNode(node->type), /*isProperty*/ true);
        case Kind::UnionType: return getTypeFromUnionTypeNode(node);
        case Kind::IntersectionType: return getTypeFromIntersectionTypeNode(node);
        case Kind::JSDocNullableType: {
            Type* type = getTypeFromTypeNode(node->type);
            return strictNullChecks ? getNullableType(type, TypeFlags::Null) : type;
        }
        case Kind::JSDocOptionalType: return addOptionality(getTypeFromTypeNode(node->type));
        case Kind::JSDocVariadicType: return createArrayType(getTypeFromTypeNode(node->type));
        case Kind::NamedTupleMember: return getTypeFromNamedTupleTypeNode(node);
        case Kind::ParenthesizedType:
        case Kind::JSDocNonNullableType:
        case Kind::JSDocTypeExpression: return getTypeFromTypeNode(node->type);
        case Kind::RestType: return getTypeFromRestTypeNode(node);
        case Kind::FunctionType:
        case Kind::ConstructorType:
        case Kind::TypeLiteral: return getTypeFromTypeLiteralOrFunctionOrConstructorTypeNode(node);
        case Kind::TypeOperator: return getTypeFromTypeOperatorNode(node);
        case Kind::IndexedAccessType: return getTypeFromIndexedAccessTypeNode(node);
        case Kind::MappedType: return getTypeFromMappedTypeNode(node);
        case Kind::ConditionalType: return getTypeFromConditionalTypeNode(node);
        case Kind::InferType: return getTypeFromInferTypeNode(node);
        case Kind::TemplateLiteralType: return getTypeFromTemplateTypeNode(node);
        case Kind::ImportType: return getTypeFromImportTypeNode(node);
        case Kind::Identifier:
        case Kind::QualifiedName:
        case Kind::PropertyAccessExpression: {
            // The name in a type reference or a heritage clause; the left side of a dot is a namespace.
            const Node* parent = node->parent;
            const bool isLeftSide = (parent->is(Kind::QualifiedName) || parent->is(Kind::PropertyAccessExpression)) &&
                                    parent->expression == node;
            Symbol* symbol =
                resolveEntityName(node, isLeftSide ? SymbolFlags::Namespace : SymbolFlags::Type, /*ignoreErrors*/ true);
            return symbol && symbol != unknownSymbol ? getDeclaredTypeOfSymbol(symbol) : errorType;
        }
        default: return errorType;
    }
}

// ---- names ----

/// Stands for a name that was not found, so that messages can still print it. One symbol for each dotted name.
Symbol* Checker::getUnresolvedSymbolForEntityName(Node* name)
{
    const bool isDotted = name->is(Kind::QualifiedName) || name->is(Kind::PropertyAccessExpression);
    const Node* identifier = isDotted ? name->name : name;
    if (str(identifier->text).empty())
        return unknownSymbol;
    Symbol* parentSymbol = isDotted ? getUnresolvedSymbolForEntityName(name->expression) : nullptr;
    const std::string path =
        (parentSymbol ? getSymbolPath(parentSymbol) + "." : std::string()) + std::string(str(identifier->text));
    Symbol*& slot = unresolvedSymbolsByPath_[path];
    if (!slot) {
        slot = createSymbol(SymbolFlags::TypeAlias, identifier->text, CheckFlags::Unresolved);
        slot->parent = parentSymbol;
        getSymbolLinks(slot).writeExtra().declaredType = unresolvedType;
    }
    return slot;
}

Symbol* Checker::resolveTypeReferenceName(Node* typeReference, std::uint32_t meaning, bool ignoreErrors)
{
    Node* name = getTypeReferenceName(typeReference);
    if (!name)
        return unknownSymbol;
    Symbol* symbol = resolveEntityName(name, meaning, ignoreErrors);
    if (symbol && symbol != unknownSymbol)
        return symbol;
    return ignoreErrors ? unknownSymbol : getUnresolvedSymbolForEntityName(name);
}

Symbol* Checker::getSymbolFromTypeReference(Node* node)
{
    NodeLinks& links = getNodeLinks(node);
    if (!links.resolvedSymbol)
        links.resolvedSymbol = isConstTypeReference(node) && isAssertionExpression(node->parent)
                                   ? unknownSymbol
                                   : resolveTypeReferenceName(node, SymbolFlags::Type);
    return links.resolvedSymbol;
}

bool Checker::checkNoTypeArguments(Node* node, Symbol* symbol)
{
    if (!node->typeArguments().present())
        return true;
    error(node, Diagnostics::Type_0_is_not_generic,
          {symbol       ? symbolToString(symbol)
           : node->name ? declarationNameToString(node->name)
                        : std::string("(anonymous)")});
    return false;
}

/// The names JSDoc comments have for types: {String}, {Object<string, number>}.
Type* Checker::getIntendedTypeFromJSDocTypeReference(Node* node)
{
    if (!isJSDocTypeReference(node) || !isIdentifier(node->name))
        return nullptr;
    const NodeList typeArguments = node->typeArguments();
    const std::string_view name = str(node->name->text);
    auto plain = [&](Type* type) {
        checkNoTypeArguments(node);
        return type;
    };
    if (name == "String")
        return plain(stringType);
    if (name == "Number")
        return plain(numberType);
    if (name == "BigInt")
        return plain(bigintType);
    if (name == "Boolean")
        return plain(booleanType);
    if (name == "Void")
        return plain(voidType);
    if (name == "Undefined")
        return plain(undefinedType);
    if (name == "Null")
        return plain(nullType);
    if (name == "Function" || name == "function")
        return plain(globalFunctionType);
    if (name == "array")
        return typeArguments.empty() && !noImplicitAny ? anyArrayType : nullptr;
    if (name == "promise")
        return typeArguments.empty() && !noImplicitAny ? createPromiseType(anyType) : nullptr;
    if (name == "Object") {
        if (typeArguments.size() == 2) {
            Symbol* record = getGlobalRecordSymbol();
            if (!record || !isValidIndexKeyType(getTypeFromTypeNode(typeArguments[0])))
                return anyType;
            const TypeVec arguments = getTypesFromTypeNodes(typeArguments);
            return getTypeAliasInstantiation(record, &arguments);
        }
        return noImplicitAny ? nullptr : plain(anyType);
    }
    return nullptr;
}

Type* Checker::getTypeFromTypeReference(Node* node)
{
    NodeLinks& links = getNodeLinks(node);
    if (!links.resolvedType) {
        // The "const" of "x as const" is no name.
        if (isConstTypeReference(node) && isAssertionExpression(node->parent)) {
            links.resolvedSymbol = unknownSymbol;
            return links.resolvedType = checkExpressionCached(node->parent->expression);
        }
        Type* type = getIntendedTypeFromJSDocTypeReference(node);
        Symbol* symbol = nullptr;
        if (!type) {
            symbol = resolveTypeReferenceName(node, SymbolFlags::Type);
            type = getTypeReferenceType(node, symbol);
        }
        links.resolvedSymbol = symbol;
        links.resolvedType = type;
    }
    return links.resolvedType;
}

Type* Checker::getTypeReferenceType(Node* node, Symbol* symbol)
{
    if (symbol == unknownSymbol)
        return errorType;
    if (symbol->flags & (SymbolFlags::Class | SymbolFlags::Interface))
        return getTypeFromClassOrInterfaceReference(node, symbol);
    if (symbol->flags & SymbolFlags::TypeAlias)
        return getTypeFromTypeAliasReference(node, symbol);
    // An enum or a type parameter: never generic.
    if (Type* type = tryGetDeclaredTypeOfSymbol(symbol))
        return checkNoTypeArguments(node, symbol)
                   ? getDistributedTypeFromTypeParameter(getRegularTypeOfLiteralType(type), node)
                   : errorType;
    return errorType;
}

TypeParameter* Checker::getDistributedTypeParameter(TypeParameter* typeParameter)
{
    if (!typeParameter->distributed) {
        TypeParameter* distributed = createTypeParameter(typeParameter->symbol);
        distributed->constraint = typeParameter;
        distributed->nonDistributed = typeParameter;
        typeParameter->distributed = distributed;
    }
    return typeParameter->distributed;
}

/// Whether the node is, or is inside, "T extends U ? X : Y" with the type parameter for T, or with any when there is none.
bool Checker::isInDistributiveContext(Node* node, const Symbol* typeParameter)
{
    for (; node && !isStatement(node); node = node->parent) {
        if (!node->is(Kind::ConditionalType))
            continue;
        Node* checkType = node->expression;
        if (!checkType->is(Kind::TypeReference) || !isIdentifier(checkType->name) || checkType->typeArguments().present() ||
            (typeParameter && checkType->name->text != typeParameter->escapedName))
            continue;
        const Symbol* symbol = getSymbolFromTypeReference(checkType);
        if (symbol && (symbol->flags & SymbolFlags::TypeParameter) && (!typeParameter || symbol == typeParameter))
            return true;
    }
    return false;
}

Type* Checker::getDistributedTypeFromTypeParameter(Type* type, Node* node)
{
    return (type->flags & TypeFlags::TypeParameter) && isInDistributiveContext(node, type->symbol)
               ? getDistributedTypeParameter(static_cast<TypeParameter*>(type))
               : type;
}

/// The conditional type as it is for the type parameter outside (before that, its branches are about one member).
ConditionalType* Checker::getNonDistributedConditionalType(ConditionalType* type)
{
    Type* outside = getNonDistributedTypeParameter(type->checkType);
    if (outside == type->checkType)
        return type;
    Type* result = instantiateType(type, makeUnaryTypeMapper(outside, outside));
    return result->flags & TypeFlags::Conditional ? static_cast<ConditionalType*>(result) : type;
}

Type* Checker::getTypeFromClassOrInterfaceReference(Node* node, Symbol* symbol)
{
    auto* type = static_cast<InterfaceType*>(getDeclaredTypeOfSymbol(getMergedSymbol(symbol)));
    const TypeVec* typeParameters = type->localTypeParameters;
    if (!typeParameters)
        return checkNoTypeArguments(node, symbol) ? type : errorType;
    const int numTypeArguments = int(node->typeArguments().size());
    const int minTypeArgumentCount = getMinTypeArgumentCount(typeParameters);
    const int maxTypeArgumentCount = int(typeParameters->size());
    const bool isJs = isInJSFile(node);
    if (!(isJs && !noImplicitAny) &&
        (numTypeArguments < minTypeArgumentCount || numTypeArguments > maxTypeArgumentCount)) {
        const bool missingAugmentsTag =
            isJs && node->is(Kind::ExpressionWithTypeArguments) && !node->parent->is(Kind::JSDocAugmentsTag) &&
            node->parent->op != Kind::ImplementsKeyword;
        const Message& message =
            minTypeArgumentCount == maxTypeArgumentCount
                ? (missingAugmentsTag ? Diagnostics::Expected_0_type_arguments_provide_these_with_an_extends_tag
                                      : Diagnostics::Generic_type_0_requires_1_type_argument_s)
                : (missingAugmentsTag ? Diagnostics::Expected_0_1_type_arguments_provide_these_with_an_extends_tag
                                      : Diagnostics::Generic_type_0_requires_between_1_and_2_type_arguments);
        error(node, message,
              {typeToString(type, nullptr, TypeFormatFlags::WriteArrayAsGenericType), minTypeArgumentCount,
               maxTypeArgumentCount});
        // In JavaScript the missing ones are filled in with "any".
        if (!isJs)
            return errorType;
    }
    if (node->is(Kind::TypeReference) && isDeferredTypeReferenceNode(node, numTypeArguments != maxTypeArgumentCount))
        return createDeferredTypeReference(type, node);
    // The type parameters of what is around the class are its first type arguments: a reference does not write them.
    const TypeVec* own =
        fillMissingTypeArguments(typeArgumentsFromTypeReferenceNode(node), typeParameters, minTypeArgumentCount, isJs);
    const std::uint32_t lastTypeId = typeCount;
    TypeReference* reference = createTypeReference(type, concatenateTypes(type->outerTypeParameters, own));
    noteWrittenReference(reference, lastTypeId);
    return reference;
}

Type* Checker::getTypeAliasInstantiation(Symbol* symbol, const TypeVec* typeArguments, Symbol* aliasSymbol,
                                         const TypeVec* aliasTypeArguments)
{
    Type* type = getDeclaredTypeOfSymbol(symbol);
    if (type == intrinsicMarkerType && typeArguments && typeArguments->size() == 1) {
        const std::string_view name = str(symbol->escapedName);
        if (name == "NoInfer")
            return getNoInferType((*typeArguments)[0]);
        if (name == "Uppercase" || name == "Lowercase" || name == "Capitalize" || name == "Uncapitalize")
            return getStringMappingType(symbol, (*typeArguments)[0]);
    }
    SymbolLinks& links = getSymbolLinks(symbol);
    const TypeVec* typeParameters = links.extra().typeParameters;
    if (!links.extra().instantiations)
        links.writeExtra().instantiations = arena.make<IdMap<Type*>>();
    IdKey key = getTypeListId(typeArguments) + getAliasId(aliasSymbol, aliasTypeArguments);
    const auto found = links.extra().instantiations->find(key);
    if (found != links.extra().instantiations->end())
        return found->second;
    const TypeVec* filled = fillMissingTypeArguments(
        typeArguments, typeParameters, getMinTypeArgumentCount(typeParameters), isInJSFile(symbol->valueDeclaration));
    Type* instantiation = instantiateTypeWithAlias(
        type, createTypeMapper(typeParameters ? *typeParameters : TypeVec(), filled), aliasSymbol, aliasTypeArguments);
    (*links.extra().instantiations)[std::move(key)] = instantiation;
    return instantiation;
}

Type* Checker::getTypeFromTypeAliasReference(Node* node, Symbol* symbol)
{
    if (symbol->checkFlags & CheckFlags::Unresolved) {
        const TypeVec* typeArguments = typeArgumentsFromTypeReferenceNode(node);
        Type*& slot = errorTypes_[getAliasId(symbol, typeArguments)];
        if (!slot) {
            slot = createIntrinsicType(TypeFlags::Any, "error");
            slot->aliasSymbol = symbol;
            slot->aliasTypeArguments = typeArguments;
        }
        return slot;
    }
    Type* type = getDeclaredTypeOfSymbol(symbol);
    const TypeVec* typeParameters = getSymbolLinks(symbol).extra().typeParameters;
    if (!typeParameters)
        return checkNoTypeArguments(node, symbol) ? type : errorType;
    const int numTypeArguments = int(node->typeArguments().size());
    const int minTypeArgumentCount = getMinTypeArgumentCount(typeParameters);
    const int maxTypeArgumentCount = int(typeParameters->size());
    if (numTypeArguments < minTypeArgumentCount || numTypeArguments > maxTypeArgumentCount) {
        error(node,
              minTypeArgumentCount == maxTypeArgumentCount
                  ? Diagnostics::Generic_type_0_requires_1_type_argument_s
                  : Diagnostics::Generic_type_0_requires_between_1_and_2_type_arguments,
              {symbolToString(symbol), minTypeArgumentCount, maxTypeArgumentCount});
        return errorType;
    }
    // "type A = B<string>" gives the type the name A, but not when A is local to a function and B is not: A may then be
    // out of reach where the type is printed.
    Symbol* aliasSymbol = getAliasSymbolForTypeNode(node);
    Symbol* newAliasSymbol =
        aliasSymbol && (isLocalTypeAlias(symbol) || !isLocalTypeAlias(aliasSymbol)) ? aliasSymbol : nullptr;
    const TypeVec* aliasTypeArguments = nullptr;
    if (newAliasSymbol) {
        aliasTypeArguments = getTypeArgumentsForAliasSymbol(newAliasSymbol);
    } else if (node->is(Kind::TypeReference) || node->is(Kind::ExpressionWithTypeArguments)) {
        // Through an import: the name at the end of the chain.
        Symbol* alias = resolveTypeReferenceName(node, SymbolFlags::Alias, /*ignoreErrors*/ true);
        if (alias && alias != unknownSymbol) {
            Symbol* resolved = resolveAlias(alias);
            newAliasSymbol = resolved && (resolved->flags & SymbolFlags::TypeAlias) ? resolved : nullptr;
            aliasTypeArguments = typeArgumentsFromTypeReferenceNode(node);
            if (!aliasTypeArguments)
                aliasTypeArguments = arena.make<TypeVec>();
        }
    }
    return getTypeAliasInstantiation(symbol, typeArgumentsFromTypeReferenceNode(node), newAliasSymbol,
                                     aliasTypeArguments);
}

TypeVec* Checker::typeArgumentsFromTypeReferenceNode(Node* node)
{
    return node->typeArguments().present() ? arena.make<TypeVec>(getTypesFromTypeNodes(node->typeArguments()))
                                           : nullptr;
}

TypeVec Checker::getEffectiveTypeArguments(Node* node, const TypeVec& typeParameters)
{
    const TypeVec given = getTypesFromTypeNodes(node->typeArguments());
    const TypeVec* filled =
        fillMissingTypeArguments(&given, &typeParameters, getMinTypeArgumentCount(&typeParameters), isInJSFile(node));
    return filled ? *filled : given;
}

Symbol* Checker::getAliasSymbolForTypeNode(Node* node)
{
    Node* host = node->parent;
    while (host &&
           (host->is(Kind::ParenthesizedType) || host->is(Kind::JSDocTypeExpression) || isReadonlyTypeOperator(host)))
        host = host->parent;
    return host && host->is(Kind::TypeAliasDeclaration) ? getSymbolOfDeclaration(host) : nullptr;
}

TypeVec* Checker::getTypeArgumentsForAliasSymbol(Symbol* symbol)
{
    return symbol ? getLocalTypeParametersOfClassOrInterfaceOrTypeAlias(symbol) : nullptr;
}

// ---- deferred references ----

bool Checker::mayResolveTypeAlias(Node* node)
{
    switch (node->kind) {
        case Kind::TypeReference:
            return isJSDocTypeReference(node) ||
                   (resolveTypeReferenceName(node, SymbolFlags::Type)->flags & SymbolFlags::TypeAlias);
        case Kind::TypeQuery: return true;
        case Kind::TypeOperator: return node->op != Kind::UniqueKeyword && mayResolveTypeAlias(node->type);
        case Kind::RestType: return !node->type->is(Kind::ArrayType) || mayResolveTypeAlias(node->type->type);
        case Kind::ParenthesizedType:
        case Kind::OptionalType:
        case Kind::NamedTupleMember:
        case Kind::JSDocOptionalType:
        case Kind::JSDocNullableType:
        case Kind::JSDocNonNullableType:
        case Kind::JSDocTypeExpression: return mayResolveTypeAlias(node->type);
        case Kind::UnionType:
        case Kind::IntersectionType:
            return std::any_of(node->list.begin(), node->list.end(),
                               [this](Node* n) { return mayResolveTypeAlias(n); });
        case Kind::IndexedAccessType: return mayResolveTypeAlias(node->type) || mayResolveTypeAlias(node->initializer);
        case Kind::ConditionalType:
            return mayResolveTypeAlias(node->expression) || mayResolveTypeAlias(node->type) ||
                   mayResolveTypeAlias(node->initializer) || mayResolveTypeAlias(node->body);
        default: return false;
    }
}

/// True when the type arguments of an array, a tuple or a reference are worked out later, because they may lead back to
/// the type alias the node is in: "type Json = string | Json[]".
bool Checker::isDeferredTypeReferenceNode(Node* node, bool hasDefaultTypeArguments)
{
    if (getAliasSymbolForTypeNode(node))
        return true;
    if (!isResolvedByTypeAlias(node))
        return false;
    if (node->is(Kind::ArrayType))
        return mayResolveTypeAlias(node->type);
    if (!node->is(Kind::TupleType) && hasDefaultTypeArguments)
        return true;
    const NodeList parts = node->is(Kind::TupleType) ? node->list : node->typeArguments();
    return std::any_of(parts.begin(), parts.end(), [this](Node* n) { return mayResolveTypeAlias(n); });
}

// ---- the kinds of type nodes ----

InterfaceType* Checker::getArrayOrTupleTargetType(Node* node)
{
    const bool readonly = isReadonlyTypeOperator(node->parent);
    if (getArrayElementTypeNode(node))
        return static_cast<InterfaceType*>(readonly ? globalReadonlyArrayType : globalArrayType);
    PoolVector<std::uint32_t> elementFlags;
    PoolVector<Node*> labels;
    for (Node* element : node->list) {
        elementFlags.push_back(getTupleElementFlags(element));
        labels.push_back(memberIfLabeledElementDeclaration(element));
    }
    return getTupleTargetType(elementFlags, readonly, labels);
}

Type* Checker::getTypeFromArrayOrTupleTypeNode(Node* node)
{
    NodeLinks& links = getNodeLinks(node);
    if (!links.resolvedType) {
        InterfaceType* target = getArrayOrTupleTargetType(node);
        const bool hasVariadicElement =
            node->is(Kind::TupleType) && std::any_of(node->list.begin(), node->list.end(), [](const Node* e) {
                return (getTupleElementFlags(e) & ElementFlags::Variadic) != 0;
            });
        if (target == emptyGenericType) {
            links.resolvedType = emptyObjectType;
        } else if (!hasVariadicElement && isDeferredTypeReferenceNode(node)) {
            links.resolvedType = node->is(Kind::TupleType) && node->list.empty()
                                     ? static_cast<Type*>(target)
                                     : createDeferredTypeReference(target, node);
        } else {
            const TypeVec elementTypes = node->is(Kind::ArrayType) ? TypeVec{getTypeFromTypeNode(node->type)}
                                                                   : getTypesFromTypeNodes(node->list);
            const std::uint32_t lastTypeId = typeCount;
            links.resolvedType = createNormalizedTypeReference(target, &elementTypes);
            noteWrittenReference(links.resolvedType, lastTypeId);
        }
    }
    return links.resolvedType;
}

Type* Checker::getTypeFromRestTypeNode(Node* node)
{
    NodeLinks& links = getNodeLinks(node);
    if (!links.resolvedType) {
        Node* elementType = getArrayElementTypeNode(node->type);
        links.resolvedType = getTypeFromTypeNode(elementType ? elementType : node->type);
    }
    return links.resolvedType;
}

Type* Checker::getTypeFromNamedTupleTypeNode(Node* node)
{
    NodeLinks& links = getNodeLinks(node);
    if (!links.resolvedType)
        links.resolvedType = node->token ? getTypeFromRestTypeNode(node)
                                         : addOptionality(getTypeFromTypeNode(node->type), /*isProperty*/ true,
                                                          /*isOptional*/ node->body != nullptr);
    return links.resolvedType;
}

Type* Checker::getTypeFromUnionTypeNode(Node* node)
{
    NodeLinks& links = getNodeLinks(node);
    if (!links.resolvedType) {
        Symbol* aliasSymbol = getAliasSymbolForTypeNode(node);
        links.resolvedType = getUnionType(getTypesFromTypeNodes(node->list), UnionReduction::Literal, aliasSymbol,
                                          getTypeArgumentsForAliasSymbol(aliasSymbol));
    }
    return links.resolvedType;
}

Type* Checker::getTypeFromIntersectionTypeNode(Node* node)
{
    NodeLinks& links = getNodeLinks(node);
    if (!links.resolvedType) {
        Symbol* aliasSymbol = getAliasSymbolForTypeNode(node);
        const TypeVec types = getTypesFromTypeNodes(node->list);
        // "string & {}" stays: a string that a union with literals does not swallow.
        Type* other = unknownType;
        if (types.size() == 2)
            other = types[0] == emptyTypeLiteralType   ? types[1]
                    : types[1] == emptyTypeLiteralType ? types[0]
                                                       : unknownType;
        const bool noSupertypeReduction =
            (other->flags & (TypeFlags::String | TypeFlags::Number | TypeFlags::BigInt)) ||
            ((other->flags & TypeFlags::TemplateLiteral) && isPatternLiteralType(other));
        links.resolvedType = getIntersectionType(
            types, noSupertypeReduction ? IntersectionFlags::NoSupertypeReduction : IntersectionFlags::None,
            aliasSymbol, getTypeArgumentsForAliasSymbol(aliasSymbol));
    }
    return links.resolvedType;
}

Type* Checker::getTypeFromTypeLiteralOrFunctionOrConstructorTypeNode(Node* node)
{
    NodeLinks& links = getNodeLinks(node);
    if (!links.resolvedType) {
        // The members are resolved when they are needed.
        Symbol* aliasSymbol = getAliasSymbolForTypeNode(node);
        const SymbolTable* members = node->symbol ? getMembersOfSymbol(node->symbol) : nullptr;
        if ((!members || members->empty()) && !(node->symbol && aliasSymbol)) {
            links.resolvedType = emptyTypeLiteralType;
        } else {
            ObjectType* type = createObjectType(ObjectFlags::Anonymous, node->symbol);
            type->aliasSymbol = aliasSymbol;
            type->aliasTypeArguments = getTypeArgumentsForAliasSymbol(aliasSymbol);
            links.resolvedType = type;
        }
    }
    return links.resolvedType;
}

Type* Checker::getTypeFromTypeOperatorNode(Node* node)
{
    NodeLinks& links = getNodeLinks(node);
    if (!links.resolvedType) {
        if (node->op == Kind::KeyOfKeyword)
            links.resolvedType = getIndexType(getTypeFromTypeNode(node->type));
        else if (node->op == Kind::UniqueKeyword)
            links.resolvedType = node->type->is(Kind::SymbolKeyword)
                                     ? getESSymbolLikeTypeForNode(walkUpParenthesizedTypes(node->parent))
                                     : errorType;
        else
            links.resolvedType = getTypeFromTypeNode(node->type);
    }
    return links.resolvedType;
}

Type* Checker::getTypeFromIndexedAccessTypeNode(Node* node)
{
    NodeLinks& links = getNodeLinks(node);
    if (!links.resolvedType) {
        Type* objectType = getTypeFromTypeNode(node->type);
        Type* indexType = getTypeFromTypeNode(node->initializer);
        Symbol* aliasSymbol = getAliasSymbolForTypeNode(node);
        links.resolvedType = getIndexedAccessType(objectType, indexType, AccessFlags::None, node, aliasSymbol,
                                                  getTypeArgumentsForAliasSymbol(aliasSymbol));
    }
    return links.resolvedType;
}

Type* Checker::getTypeFromMappedTypeNode(Node* node)
{
    NodeLinks& links = getNodeLinks(node);
    if (!links.resolvedType) {
        auto* type = static_cast<MappedType*>(createObjectType(ObjectFlags::Mapped, node->symbol));
        type->declaration = node;
        type->aliasSymbol = getAliasSymbolForTypeNode(node);
        type->aliasTypeArguments = getTypeArgumentsForAliasSymbol(type->aliasSymbol);
        links.resolvedType = type;
        // Now, so that a constraint that leads back to itself through type aliases is an error.
        getConstraintTypeFromMappedType(type);
    }
    return links.resolvedType;
}

Type* Checker::getTypeFromConditionalTypeNode(Node* node)
{
    NodeLinks& links = getNodeLinks(node);
    if (!links.resolvedType) {
        Type* checkType = getTypeFromTypeNode(node->expression);
        Symbol* aliasSymbol = getAliasSymbolForTypeNode(node);
        const TypeVec* aliasTypeArguments = getTypeArgumentsForAliasSymbol(aliasSymbol);
        TypeVec* allOuterTypeParameters = getOuterTypeParameters(node, /*includeThisTypes*/ true);
        TypeVec* outerTypeParameters = allOuterTypeParameters;
        if (allOuterTypeParameters && !aliasTypeArguments) {
            outerTypeParameters = arena.make<TypeVec>();
            for (Type* tp : *allOuterTypeParameters)
                if (isTypeParameterPossiblyReferenced(static_cast<TypeParameter*>(tp), node))
                    outerTypeParameters->push_back(tp);
        }
        auto* root = arena.make<ConditionalRoot>();
        root->node = node;
        root->checkType = checkType;
        root->extendsType = getTypeFromTypeNode(node->type);
        root->isDistributive = (checkType->flags & TypeFlags::TypeParameter) != 0;
        root->inferTypeParameters = getInferTypeParameters(node);
        root->outerTypeParameters = outerTypeParameters;
        root->aliasSymbol = aliasSymbol;
        root->aliasTypeArguments = aliasTypeArguments;
        links.resolvedType = getConditionalType(root, nullptr, /*forConstraint*/ false);
        if (outerTypeParameters) {
            root->instantiations = arena.make<IdMap<Type*>>();
            // (Where a type parameter is distributed, an instantiation puts the one outside in its place: another type.)
            if (!isInDistributiveContext(node, nullptr))
                root->instantiations->emplace(getTypeListId(outerTypeParameters), links.resolvedType);
        }
    }
    return links.resolvedType;
}

TypeVec* Checker::getInferTypeParameters(Node* conditionalTypeNode)
{
    TypeVec* result = nullptr;
    if (conditionalTypeNode->locals)
        for (const auto& entry : *conditionalTypeNode->locals)
            if (entry.second->flags & SymbolFlags::TypeParameter) {
                if (!result)
                    result = arena.make<TypeVec>();
                result->push_back(getDeclaredTypeOfSymbol(entry.second));
            }
    return result;
}

Type* Checker::getTypeFromInferTypeNode(Node* node)
{
    NodeLinks& links = getNodeLinks(node);
    if (!links.resolvedType)
        links.resolvedType = getDeclaredTypeOfTypeParameter(getSymbolOfDeclaration(node->name));
    return links.resolvedType;
}

Type* Checker::getTypeFromTemplateTypeNode(Node* node)
{
    NodeLinks& links = getNodeLinks(node);
    if (!links.resolvedType) {
        PoolVector<Atom> texts{node->expression->text};
        TypeVec types;
        for (const Node* span : node->list) {
            texts.push_back(span->name->text);
            types.push_back(getTypeFromTypeNode(span->type));
        }
        links.resolvedType = getTemplateLiteralType(texts, types);
    }
    return links.resolvedType;
}

Type* Checker::getTypeFromLiteralTypeNode(Node* node)
{
    if (node->expression->is(Kind::NullKeyword))
        return nullType;
    NodeLinks& links = getNodeLinks(node);
    if (!links.resolvedType)
        links.resolvedType = getRegularTypeOfLiteralType(checkExpression(node->expression));
    return links.resolvedType;
}

Type* Checker::getTypeFromTypeQueryNode(Node* node)
{
    NodeLinks& links = getNodeLinks(node);
    if (!links.resolvedType)
        links.resolvedType = getRegularTypeOfLiteralType(getWidenedType(checkExpressionWithTypeArguments(node)));
    return links.resolvedType;
}

Type* Checker::getThisType(Node* node)
{
    Node* container =
        getThisContainer(node, /*includeArrowFunctions*/ false, /*includeClassComputedPropertyName*/ false);
    Node* parent = container ? container->parent : nullptr;
    if (parent && (isClassLike(parent) || parent->is(Kind::InterfaceDeclaration)) && !isStatic(container) &&
        (!container->is(Kind::Constructor) || isNodeDescendantOf(node, container->body)))
        return getDeclaredTypeOfClassOrInterface(getSymbolOfDeclaration(parent))->thisType;
    error(node, Diagnostics::A_this_type_is_available_only_in_a_non_static_member_of_a_class_or_interface);
    return errorType;
}

Type* Checker::getTypeFromThisTypeNode(Node* node)
{
    NodeLinks& links = getNodeLinks(node);
    if (!links.resolvedType)
        links.resolvedType = getThisType(node);
    return links.resolvedType;
}

Type* Checker::getTypeFromImportTypeNode(Node* node)
{
    NodeLinks& links = getNodeLinks(node);
    if (links.resolvedType)
        return links.resolvedType;
    auto fail = [&] {
        links.resolvedSymbol = unknownSymbol;
        return links.resolvedType = errorType;
    };
    if (!isLiteralImportTypeNode(node)) {
        error(node->expression, Diagnostics::String_literal_expected);
        return fail();
    }
    const bool isTypeOf = node->op == Kind::TypeOfKeyword;
    const std::uint32_t targetMeaning = isTypeOf ? SymbolFlags::Value : SymbolFlags::Type;
    Node* specifier = node->expression->expression;
    Symbol* innerModuleSymbol = resolveExternalModuleName(node, specifier);
    if (!innerModuleSymbol)
        return fail();
    Symbol* moduleSymbol = resolveExternalModuleSymbol(innerModuleSymbol, /*dontResolveAlias*/ false);
    auto typeOfSymbol = [&](Symbol* symbol) {
        Symbol* resolvedSymbol = resolveImportSymbolType(node, links, symbol, targetMeaning);
        // The type of the symbol itself, not of what it stands for: it is cached on the alias.
        return isTypeOf ? getInstantiationExpressionType(getTypeOfSymbol(symbol), node)
                        : getTypeReferenceType(node, resolvedSymbol);
    };
    if (nodeIsMissing(node->name)) {
        if (getSymbolFlags(moduleSymbol) & targetMeaning)
            return links.resolvedType = typeOfSymbol(moduleSymbol);
        error(node,
              isTypeOf ? Diagnostics::Module_0_does_not_refer_to_a_value_but_is_used_as_a_value_here
                       : Diagnostics::
                             Module_0_does_not_refer_to_a_type_but_is_used_as_a_type_here_Did_you_mean_typeof_import_0,
              {specifier->text});
        return fail();
    }
    PoolVector<Node*> names;
    for (Node* n = node->name; n; n = n->is(Kind::QualifiedName) ? n->expression : static_cast<Node*>(nullptr))
        names.insert(names.begin(), n->is(Kind::QualifiedName) ? n->name : n);
    Symbol* currentNamespace = moduleSymbol;
    for (std::size_t i = 0; i < names.size(); ++i) {
        Node* current = names[i];
        const std::uint32_t meaning = i + 1 < names.size() ? std::uint32_t(SymbolFlags::Namespace) : targetMeaning;
        // The names after "typeof import(...)" are properties, as in an expression; the others are exports.
        Symbol* mergedResolvedSymbol = getMergedSymbol(resolveSymbol(currentNamespace));
        Symbol* next = isTypeOf ? getPropertyOfType(getTypeOfSymbol(mergedResolvedSymbol), current->text,
                                                    /*skipObjectFunctionPropertyAugment*/ false,
                                                    /*includeTypeOnlyMembers*/ true)
                                : getSymbol(getExportsOfSymbol(mergedResolvedSymbol), current->text, meaning);
        if (!next) {
            error(current, Diagnostics::Namespace_0_has_no_exported_member_1,
                  {getFullyQualifiedName(currentNamespace), declarationNameToString(current)});
            return links.resolvedType = errorType;
        }
        getNodeLinks(current).resolvedSymbol = next;
        getNodeLinks(current->parent).resolvedSymbol = next;
        currentNamespace = next;
    }
    return links.resolvedType = typeOfSymbol(currentNamespace);
}

// ---- a type in the true branch of a conditional type ----

Type* Checker::getImpliedConstraint(Type* type, Type* checkType, Type* extendsType)
{
    auto isUnaryTuple = [this](Type* t) { return isTupleType(t) && getTypeReferenceArity(t) == 1; };
    if (isUnaryTuple(checkType) && isUnaryTuple(extendsType))
        return getImpliedConstraint(type, getTypeArguments(checkType)[0], getTypeArguments(extendsType)[0]);
    return getActualTypeVariable(checkType) == getActualTypeVariable(type) ? extendsType : nullptr;
}

/// The same from the nodes: "extends" is resolved only when it is about the type.
Type* Checker::getImpliedConstraintOfNodes(Type* type, Node* checkType, Node* extendsType)
{
    if (isUnaryTupleTypeNode(checkType) && isUnaryTupleTypeNode(extendsType))
        return getImpliedConstraintOfNodes(type, checkType->list[0], extendsType->list[0]);
    return getActualTypeVariable(getTypeFromTypeNode(checkType)) == getActualTypeVariable(type)
               ? getTypeFromTypeNode(extendsType)
               : nullptr;
}

/// In "T extends U ? X : Y", a T inside X is known to be a U: it becomes a substitution type.
Type* Checker::getConditionalFlowTypeOfType(Type* type, Node* node)
{
    TypeVec constraints;
    bool covariant = true;
    while (node && !isStatement(node) && !node->is(Kind::JSDoc)) {
        Node* parent = node->parent;
        if (!parent)
            break;
        // Only a parameter turns the direction around. A type variable is substituted in both directions.
        if (parent->is(Kind::Parameter))
            covariant = !covariant;
        if ((covariant || (type->flags & TypeFlags::TypeVariable)) && parent->is(Kind::ConditionalType) &&
            node == parent->initializer) {
            if (Type* constraint = getImpliedConstraintOfNodes(type, parent->expression, parent->type))
                constraints.push_back(constraint);
        } else if ((type->flags & TypeFlags::TypeParameter) && parent->is(Kind::MappedType) && !parent->expression &&
                   node == parent->type) {
            // In { [K in keyof T]: X }, where T is an array or a tuple, a K inside X is a number too.
            auto* mappedType = static_cast<MappedType*>(getTypeFromTypeNode(parent));
            if (getTypeParameterFromMappedType(mappedType) == getActualTypeVariable(type))
                if (Type* typeParameter = getHomomorphicTypeVariable(mappedType)) {
                    Type* constraint = getConstraintOfTypeParameter(typeParameter);
                    if (constraint && everyType(constraint, [this](Type* t) { return isArrayOrTupleType(t); }))
                        constraints.push_back(getUnionType({numberType, numericStringType}));
                }
        }
        node = parent;
    }
    return constraints.empty() ? type : getSubstitutionType(type, getIntersectionType(constraints));
}

bool Checker::isUnwrappedReturnTypeUndefinedVoidOrAny(Node* func, Type* returnType)
{
    Type* type = unwrapReturnType(returnType, getFunctionFlags(func));
    return type && (maybeTypeOfKind(type, TypeFlags::Void) || (type->flags & (TypeFlags::Any | TypeFlags::Undefined)));
}

}  // namespace tsc
}  // namespace internal
}  // namespace script
