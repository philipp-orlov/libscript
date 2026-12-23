// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Relations between types, first part: whether a type is assignable to, comparable to, a subtype of or identical to
// another one (TypeScript's checkTypeRelatedTo with its inner functions, here the class Relater), and what the error says
// when it is not. relations2.cpp has the comparisons of signatures, variances and the questions about types they need.
//
// The details of an error are a list, the innermost cause last. A function that tries something keeps the head of the list
// and puts it back when the try did not matter. As TypeScript 7 does it, two rules shorten the list while it grows:
//  - "Types of property 'x'" above "Types of property 'y'" become "The types of 'x.y'", through calls too ("x().y");
//  - "Type A is not assignable to type B" is left out where the detail below it already names both types.
#include "script/internal/tsc/checker.hpp"

#include <algorithm>
#include <deque>

namespace script {
namespace internal {
namespace tsc {

namespace {

namespace D = Diagnostics;

/// Which side of a comparison is a part of an intersection: what is checked for the whole must not be reported for the part.
namespace IntersectionState {
enum : unsigned
{
    None = 0,
    Source = 1,
    Target = 2
};
}  // namespace IntersectionState
/// Which of the two types is a step deeper than before; the other one is the same as in the caller.
namespace RecursionFlags {
enum : unsigned
{
    None = 0,
    Source = 1,
    Target = 2,
    Both = 3
};
}  // namespace RecursionFlags

bool isObjectLiteralType(const Type* type)
{
    return (type->flags & TypeFlags::Object) && (type->objectFlags & ObjectFlags::ObjectLiteral);
}

bool isReference(const Type* type)
{
    return (type->flags & TypeFlags::Object) && (type->objectFlags & ObjectFlags::Reference);
}

bool isMapped(const Type* type)
{
    return (type->flags & TypeFlags::Object) && (type->objectFlags & ObjectFlags::Mapped);
}

bool isHyphenatedJsxName(Atom name)
{
    return str(name).find('-') != std::string_view::npos;
}

bool isIgnoredJsxProperty(const Type* source, const Symbol* sourceProp)
{
    return (source->objectFlags & ObjectFlags::JsxAttributes) &&
           isHyphenatedJsxName(sourceProp->escapedName);
}

bool shouldCheckAsExcessProperty(const Symbol* prop, const Symbol* container)
{
    return prop->valueDeclaration && container && container->valueDeclaration &&
           prop->valueDeclaration->parent == container->valueDeclaration;
}

bool contains(const TypeVec& types, const Type* type)
{
    return std::find(types.begin(), types.end(), type) != types.end();
}

template <class T>
std::string joinNames(const PoolVector<T>& items, std::size_t count,
                      FunctionRef<std::string(T)> name)
{
    std::string text;
    for (std::size_t i = 0; i < count; ++i) {
        if (i)
            text += ", ";
        text += name(items[i]);
    }
    return text;
}

// ---- the names of results ----

bool isUnconstrainedTypeParameter(Checker& c, Type* type)
{
    return (type->flags & TypeFlags::TypeParameter) && !c.getConstraintOfTypeParameter(type);
}

bool isNonDeferredTypeReference(const Type* type)
{
    return isReference(type) && !static_cast<const ObjectType*>(type)->node;
}

bool isTypeReferenceWithGenericArguments(Checker& c, Type* type)
{
    if (!isNonDeferredTypeReference(type))
        return false;
    for (Type* t : c.getTypeArguments(type))
        if ((t->flags & TypeFlags::TypeParameter) || isTypeReferenceWithGenericArguments(c, t))
            return true;
    return false;
}

/// Writes references to generic types so that Foo<T, U> and Foo<V, W> have one name when their type parameters have no
/// constraints: only the place of a parameter counts then.
struct GenericReferenceKey
{
    Checker& c;
    const bool ignoreConstraints;
    TypeVec typeParameters;
    bool constrained = false;

    void append(IdKey& key, Type* type, int depth)
    {
        key += char32_t(c.getTargetOfReference(type)->id);
        for (Type* t : c.getTypeArguments(type)) {
            if (t->flags & TypeFlags::TypeParameter) {
                if (ignoreConstraints || isUnconstrainedTypeParameter(c, t)) {
                    const auto at = std::find(typeParameters.begin(), typeParameters.end(), t);
                    const std::uint32_t index = std::uint32_t(at - typeParameters.begin());
                    if (at == typeParameters.end())
                        typeParameters.push_back(t);
                    key += U'=';
                    key += char32_t(index);
                    continue;
                }
                constrained = true;
            } else if (depth < 4 && isTypeReferenceWithGenericArguments(c, t)) {
                key += U'<';
                append(key, t, depth + 1);
                key += U'>';
                continue;
            }
            key += U'-';
            key += char32_t(t->id);
        }
    }
};

constexpr char32_t kGenericKey = 0xFFFFFFFE, kConstrainedKey = 0xFFFFFFFF;

/// The name of a comparison in Relation::results. It starts with kConstrainedKey when it names a type parameter that has a
/// constraint.
IdKey getRelationKey(Checker& c, Type* source, Type* target, unsigned intersectionState,
                           const Relation& relation, bool ignoreConstraints)
{
    if (&relation == &c.identityRelation && source->id > target->id)
        std::swap(source, target);
    IdKey key;
    if (isTypeReferenceWithGenericArguments(c, source) &&
        isTypeReferenceWithGenericArguments(c, target)) {
        GenericReferenceKey writer{c, ignoreConstraints, {}};
        key += kGenericKey;
        writer.append(key, source, 0);
        key += U',';
        writer.append(key, target, 0);
        if (writer.constrained)
            key[0] = kConstrainedKey;
    } else {
        key += char32_t(source->id);
        key += char32_t(target->id);
    }
    key += char32_t(intersectionState);
    return key;
}

// ---- small questions ----

bool isPartialMappedType(Checker& c, Type* type)
{
    return isMapped(type) && (c.getMappedTypeModifiers(static_cast<MappedType*>(type)) &
                              MappedTypeModifiers::IncludeOptional);
}

bool isSingleElementGenericTupleType(Checker& c, Type* type)
{
    return c.isGenericTupleType(type) &&
           static_cast<TupleType*>(c.getTargetOfReference(type))->elementFlags.size() == 1;
}

bool isEmptyArrayLiteralType(Checker& c, Type* type)
{
    Type* elementType = c.getElementTypeOfArrayType(type);
    return elementType &&
           elementType == (c.strictNullChecks ? c.implicitNeverType : c.undefinedWideningType);
}

/// An access T[K] of a mapped type that is not generic itself, by a key that is.
bool isMappedTypeGenericIndexedAccess(Checker& c, Type* type)
{
    if (!(type->flags & TypeFlags::IndexedAccess))
        return false;
    auto* access = static_cast<IndexedAccessType*>(type);
    if (!isMapped(access->objectType) || c.isGenericMappedType(access->objectType) ||
        !c.isGenericIndexType(access->indexType))
        return false;
    auto* mapped = static_cast<MappedType*>(access->objectType);
    return !(c.getMappedTypeModifiers(mapped) & MappedTypeModifiers::ExcludeOptional) &&
           !mapped->declaration->expression;
}

/// True when the branches of a distributive conditional type name its check type.
bool isDistributionDependent(Checker& c, const ConditionalRoot* root)
{
    auto* checkType = static_cast<TypeParameter*>(root->checkType);
    return root->isDistributive &&
           (c.isTypeParameterPossiblyReferenced(checkType, root->node->initializer) ||
            c.isTypeParameterPossiblyReferenced(checkType, root->node->body));
}

bool templateLiteralTypesDefinitelyUnrelated(const TemplateLiteralType* source,
                                             const TemplateLiteralType* target)
{
    // Two template literal types with different text at their start or end have no string in common.
    const std::string_view sourceStart = str(source->texts.front()),
                           targetStart = str(target->texts.front());
    const std::string_view sourceEnd = str(source->texts.back()),
                           targetEnd = str(target->texts.back());
    const std::size_t startLen = std::min(sourceStart.size(), targetStart.size());
    const std::size_t endLen = std::min(sourceEnd.size(), targetEnd.size());
    return sourceStart.substr(0, startLen) != targetStart.substr(0, startLen) ||
           sourceEnd.substr(sourceEnd.size() - endLen) !=
               targetEnd.substr(targetEnd.size() - endLen);
}

Type* getKnownKeysOfTupleType(Checker& c, Type* type)
{
    auto* target = static_cast<TupleType*>(c.getTargetOfReference(type));
    TypeVec keys;
    for (std::uint32_t i = 0; i < target->fixedLength; ++i)
        keys.push_back(c.getStringLiteralType(std::to_string(i)));
    keys.push_back(
        c.getIndexType(target->readonly ? c.globalReadonlyArrayType : c.globalArrayType));
    return c.getUnionType(keys);
}

Type* getApparentMappedTypeKeys(Checker& c, Type* nameType, MappedType* targetType)
{
    Type* modifiersType = c.getApparentType(c.getModifiersTypeFromMappedType(targetType));
    TypeVec mappedKeys;
    c.forEachMappedTypePropertyKeyTypeAndSignatureKeyType(
        modifiersType, TypeFlags::StringOrNumberLiteralOrUnique, false, [&](Type* t) {
            mappedKeys.push_back(c.instantiateType(
                nameType, c.appendTypeMapping(targetType->mapper,
                                              c.getTypeParameterFromMappedType(targetType), t)));
        });
    return c.getUnionType(mappedKeys);
}

Type* filterPrimitivesIfContainsNonPrimitive(Checker& c, UnionType* type)
{
    if (c.maybeTypeOfKind(type, TypeFlags::NonPrimitive)) {
        Type* result =
            c.filterType(type, [](Type* t) { return !(t->flags & TypeFlags::Primitive); });
        if (!(result->flags & TypeFlags::Never))
            return result;
    }
    return type;
}

bool typeHasCallOrConstructSignatures(Checker& c, Type* type)
{
    return !c.getSignaturesOfType(type, SignatureKind::Call).empty() ||
           !c.getSignaturesOfType(type, SignatureKind::Construct).empty();
}

bool isExactOptionalPropertyMismatch(Checker& c, Type* source, Type* target)
{
    return source && target && c.maybeTypeOfKind(source, TypeFlags::Undefined) &&
           c.containsMissingType(target);
}

/// True when "undefined" is given to a property that may only be left out.
bool hasExactOptionalUnassignableProperties(Checker& c, Type* source, Type* target)
{
    if (c.isTupleType(source) && c.isTupleType(target))
        return false;
    for (Symbol* targetProp : c.getPropertiesOfType(target))
        if (isExactOptionalPropertyMismatch(
                c, c.getTypeOfPropertyOfType(source, targetProp->escapedName),
                c.getTypeOfSymbol(targetProp)))
            return true;
    return false;
}

// ---- who declares a property ----

/// The class that declares a property, or null.
Type* getDeclaringClass(Checker& c, Symbol* prop)
{
    return prop->parent && (prop->parent->flags & SymbolFlags::Class)
               ? c.getDeclaredTypeOfSymbol(c.getParentOfSymbol(prop))
               : nullptr;
}

/// Calls "test" on a property, or on each one that a property of a union or an intersection stands for, until it is true.
bool forEachProperty(Checker& c, Symbol* prop, FunctionRef<bool(Symbol*)> test)
{
    if (!(prop->checkFlags & CheckFlags::Synthetic))
        return test(prop);
    Type* containing = c.getSymbolLinks(prop).property.read().containingType;
    for (Type* t : static_cast<UnionOrIntersectionType*>(containing)->types) {
        Symbol* p = c.getPropertyOfType(t, prop->escapedName);
        if (p && forEachProperty(c, p, test))
            return true;
    }
    return false;
}

bool isPropertyInClassDerivedFrom(Checker& c, Symbol* prop, Type* baseClass)
{
    return forEachProperty(c, prop, [&](Symbol* sp) {
        Type* sourceClass = getDeclaringClass(c, sp);
        return sourceClass && baseClass && c.hasBaseType(sourceClass, baseClass);
    });
}

/// True when "sourceProp" comes from the class, or from one derived from the class, that declares the protected "targetProp".
bool isValidOverrideOf(Checker& c, Symbol* sourceProp, Symbol* targetProp)
{
    return !forEachProperty(c, targetProp, [&](Symbol* tp) {
        return (c.getDeclarationModifierFlagsFromSymbol(tp) & ModifierFlags::Protected) &&
               !isPropertyInClassDerivedFrom(c, sourceProp, getDeclaringClass(c, tp));
    });
}

// ---- the texts of errors ----

/// One line of an error's details, and the lines below it.
struct ErrorChain
{
    const ErrorChain* next;
    const Message* message;  ///< null: "ready" is the line, with what is below it
    MessageArgs args;
    const DiagnosticMessageChain* ready = nullptr;
};
struct RelatedInfo
{
    const RelatedInfo* previous;
    Diagnostic diagnostic;
};

bool isMessage(const ErrorChain* chain, const Message& message)
{
    return chain && chain->message && chain->message->code == message.code;
}

bool isExcessPropertyError(const ErrorChain* chain)
{
    return isMessage(
               chain,
               D::Object_literal_may_only_specify_known_properties_and_0_does_not_exist_in_type_1) ||
           isMessage(
               chain,
               D::Object_literal_may_only_specify_known_properties_but_0_does_not_exist_in_type_1_Did_you_mean_to_write_2);
}

bool isSignatureReturnError(const ErrorChain* chain)
{
    return isMessage(chain, D::Call_signature_return_types_0_and_1_are_incompatible) ||
           isMessage(chain, D::Construct_signature_return_types_0_and_1_are_incompatible) ||
           isMessage(chain,
                     D::Call_signatures_with_no_arguments_have_incompatible_return_types_0_and_1) ||
           isMessage(
               chain,
               D::Construct_signatures_with_no_arguments_have_incompatible_return_types_0_and_1);
}

/// "x" as it is, "\"a-b\"" as "[\"a-b\"]": a part of a path like x["a-b"].y.
std::string propertyNameArg(const std::string& name)
{
    if (!name.empty() && (name[0] == '"' || name[0] == '\'' || name[0] == '`'))
        return "[" + name + "]";
    return name;
}

std::string addToDottedName(std::string head, std::string_view name)
{
    if (head.compare(0, 4, "new ") == 0)
        head = "(" + head + ")";
    std::size_t at = 0;
    while (true) {
        if (name.substr(at, 1) == "(")
            ++at;
        else if (name.substr(at, 4) == "new ")
            at += 4;
        else
            break;
    }
    const std::string_view prefix = name.substr(0, at), suffix = name.substr(at);
    std::string result(prefix);
    result += head;
    if (suffix.empty() || suffix[0] != '[')
        result += '.';
    result += suffix;
    return result;
}

const char* visibilityToString(std::uint32_t flags)
{
    return flags == ModifierFlags::Private     ? "private"
           : flags == ModifierFlags::Protected ? "protected"
                                               : "public";
}

// ------------------------------------------------------------------ Relater ---

/// One run of checkTypeRelatedTo.
class Relater
{
public:
    Relater(Checker& checker, Relation& relation, Node* errorNode)
        : c(checker),
          relation_(relation),
          errorNode_(errorNode),
          identity_(&relation == &checker.identityRelation),
          comparable_(&relation == &checker.comparableRelation),
          assignable_(&relation == &checker.assignableRelation),
          subtype_(&relation == &checker.subtypeRelation),
          strictSubtype_(&relation == &checker.strictSubtypeRelation),
          relationCount_((16000000 - std::int64_t(relation.results.size())) >> 3)
    {}

    bool check(Type* source, Type* target, const Message* headMessage,
               FunctionRef<DiagnosticMessageChain*()> containingMessageChain,
               ErrorOutputContainer* errorOutput);

private:
    /// What is known about the error so far. Lists that share their tails, so that keeping and restoring one costs nothing.
    struct ErrorState
    {
        const ErrorChain* chain = nullptr;
        const RelatedInfo* related = nullptr;
    };

    Checker& c;
    Relation& relation_;
    Node* errorNode_;
    const bool identity_, comparable_, assignable_, subtype_, strictSubtype_;
    std::int64_t relationCount_;
    ErrorState error_;
    std::deque<ErrorChain> chains_;
    std::deque<RelatedInfo> relatedInfos_;
    PoolVector<IdKey> maybeKeys_;
    std::unordered_set<IdKey, IdKeyHash> maybeKeysSet_;
    TypeVec sourceStack_, targetStack_;
    unsigned expandingFlags_ = RecursionFlags::None;
    bool overflow_ = false;

    // reporting
    void reportError(const Message& message, MessageArgs args = {});
    void associateRelatedInfo(Diagnostic info);
    void reportRelationError(const Message* message, Type* source, Type* target);
    bool isAlreadyExplained(const Message& message, const std::string& sourceType,
                            const std::string& targetType) const;
    void tryElaborateErrorsForPrimitivesAndObjects(Type* source, Type* target);
    bool tryElaborateArrayLikeErrors(Type* source, Type* target, bool reportErrors);
    void reportErrorResults(Type* originalSource, Type* originalTarget, Type* source, Type* target,
                            const Message* headMessage);
    void reportUnmatchedProperty(Type* source, Type* target, Symbol* unmatchedProperty,
                                 bool requireOptionalProperties);
    Type* getSuggestedTypeForNonexistentStringLiteralType(LiteralType* source, UnionType* target);
    DiagnosticMessageChain* toMessageChain(const ErrorChain* chain);

    // comparing
    bool isSimpleTypeRelated(Type* source, Type* target, bool reportErrors);
    Ternary isRelatedTo(Type* originalSource, Type* originalTarget,
                        unsigned recursionFlags = RecursionFlags::Both, bool reportErrors = false,
                        const Message* headMessage = nullptr,
                        unsigned intersectionState = IntersectionState::None);
    bool hasExcessProperties(Type* source, Type* target, bool reportErrors);
    Type* getTypeOfPropertyInTypes(const TypeVec& types, Atom name);
    Ternary unionOrIntersectionRelatedTo(Type* source, Type* target, bool reportErrors,
                                         unsigned intersectionState);
    Ternary eachTypeRelatedToSomeType(UnionOrIntersectionType* source,
                                      UnionOrIntersectionType* target);
    Ternary typeRelatedToSomeType(Type* source, UnionOrIntersectionType* target, bool reportErrors,
                                  unsigned intersectionState);
    Ternary typeRelatedToEachType(Type* source, IntersectionType* target, bool reportErrors,
                                  unsigned intersectionState);
    Ternary someTypeRelatedToType(UnionOrIntersectionType* source, Type* target, bool reportErrors,
                                  unsigned intersectionState);
    Ternary eachTypeRelatedToType(UnionOrIntersectionType* source, Type* target, bool reportErrors,
                                  unsigned intersectionState);
    Ternary typeArgumentsRelatedTo(const TypeVec& sources, const TypeVec& targets,
                                   const PoolVector<std::uint32_t>& variances, bool reportErrors,
                                   unsigned intersectionState);
    Ternary recursiveTypeRelatedTo(Type* source, Type* target, bool reportErrors,
                                   unsigned intersectionState, unsigned recursionFlags);
    Ternary structuredTypeRelatedTo(Type* source, Type* target, bool reportErrors,
                                    unsigned intersectionState);
    Ternary structuredTypeRelatedToWorker(Type* source, Type* target, bool reportErrors,
                                          unsigned intersectionState, ErrorState saveErrorInfo);
    Ternary identityOfPartsRelatedTo(Type* source, Type* target);
    Ternary mappedTypeRelatedTo(MappedType* source, MappedType* target, bool reportErrors);
    Ternary typeRelatedToDiscriminatedType(Type* source, UnionType* target);
    Ternary propertyRelatedTo(Type* source, Type* target, Symbol* sourceProp, Symbol* targetProp,
                              FunctionRef<Type*(Symbol*)> getTypeOfSourceProperty,
                              bool reportErrors, unsigned intersectionState, bool skipOptional);
    using NameSet = PoolVector<Atom>;
    static bool isExcluded(const NameSet* names, Atom name)
    {
        return names && std::find(names->begin(), names->end(), name) != names->end();
    }
    Ternary propertiesRelatedTo(Type* source, Type* target, bool reportErrors,
                                const NameSet* excludedProperties, bool optionalsOnly,
                                unsigned intersectionState);
    Ternary tupleElementsRelatedTo(Type* source, Type* target, bool reportErrors,
                                   const NameSet* excludedProperties, unsigned intersectionState);
    Ternary propertiesIdenticalTo(Type* source, Type* target, const NameSet* excludedProperties);
    bool shouldReportUnmatchedPropertyError(Type* source, Type* target);
    Ternary signaturesRelatedTo(Type* source, Type* target, SignatureKind kind, bool reportErrors,
                                unsigned intersectionState);
    Ternary signatureRelatedTo(Signature* s, Signature* t, SignatureKind kind, bool erase,
                               bool reportErrors, unsigned intersectionState);
    Ternary signaturesIdenticalTo(Type* source, Type* target, SignatureKind kind);
    bool constructorVisibilitiesAreCompatible(Signature* sourceSignature,
                                              Signature* targetSignature, bool reportErrors);
    Ternary membersRelatedToIndexer(Type* source, IndexInfo* targetInfo, bool reportErrors,
                                    unsigned intersectionState);
    Ternary indexInfoRelatedTo(IndexInfo* sourceInfo, IndexInfo* targetInfo, bool reportErrors,
                               unsigned intersectionState);
    Ternary indexSignaturesRelatedTo(Type* source, Type* target, bool sourceIsPrimitive,
                                     bool reportErrors, unsigned intersectionState);
    Ternary typeRelatedToIndexInfo(Type* source, IndexInfo* targetInfo, bool reportErrors,
                                   unsigned intersectionState);
    Ternary indexSignaturesIdenticalTo(Type* source, Type* target);
};

bool Relater::check(Type* source, Type* target, const Message* headMessage,
                    FunctionRef<DiagnosticMessageChain*()> containingMessageChain,
                    ErrorOutputContainer* errorOutput)
{
    const Ternary result =
        isRelatedTo(source, target, RecursionFlags::Both, errorNode_ != nullptr, headMessage);
    if (overflow_) {
        // Remember the failure, so that the same types are not compared again and again.
        relation_
            .results[getRelationKey(c, source, target, IntersectionState::None, relation_, false)] =
            Relation::Failed | Relation::ComplexityOverflow;
        Diagnostic* diag = c.error(errorNode_ ? errorNode_ : c.currentNode,
                                   D::Excessive_complexity_comparing_types_0_and_1,
                                   {c.typeToString(source), c.typeToString(target)});
        if (errorOutput && diag)
            errorOutput->errors.push_back(*diag);
        return result != Ternary::False;
    }
    if (!error_.chain)
        return result != Ternary::False;

    DiagnosticMessageChain* chain = toMessageChain(error_.chain);
    if (containingMessageChain) {
        if (DiagnosticMessageChain* containing = containingMessageChain()) {
            DiagnosticMessageChain* last = containing;
            while (!last->next.empty())
                last = &last->next.front();
            if (chain)
                last->next.push_back(std::move(*chain));
            chain = containing;
        }
    }
    std::vector<Diagnostic> related;
    // A namespace import that was meant to be a default import explains why nothing can be called or constructed.
    if (headMessage && errorNode_ && result == Ternary::False && source->symbol) {
        Node* originatingImport = c.getOriginatingImport(source->symbol);
        Symbol* importTarget = c.getSymbolLinks(source->symbol).target;
        if (originatingImport && importTarget && !isImportCall(originatingImport) &&
            c.checkTypeRelatedTo(c.getTypeOfSymbol(importTarget), target, relation_, nullptr)) {
            related.push_back(c.createDiagnosticForNode(
                originatingImport,
                D::Type_originates_at_this_import_A_namespace_style_import_cannot_be_called_or_constructed_and_will_cause_a_failure_at_runtime_Consider_using_a_default_import_or_import_require_here_instead));
        }
    }
    const std::size_t own = related.size();
    for (const RelatedInfo* info = error_.related; info; info = info->previous)
        related.push_back(info->diagnostic);
    std::reverse(related.begin() + std::ptrdiff_t(own), related.end());
    c.reportDiagnostic(
        c.createDiagnosticForNodeFromMessageChain(errorNode_, chain, std::move(related)),
        errorOutput);
    return result != Ternary::False;
}

// ---- reporting ----

/// The lines about the return types of two signatures only say that one was there; they are not printed.
DiagnosticMessageChain* Relater::toMessageChain(const ErrorChain* chain)
{
    while (isSignatureReturnError(chain))
        chain = chain->next;
    if (!chain)
        return nullptr;
    const DiagnosticMessageChain* details = toMessageChain(chain->next);
    if (chain->ready) {
        auto* copy = c.arena.make<DiagnosticMessageChain>(*chain->ready);
        if (details)
            copy->next.push_back(*details);
        return copy;
    }
    return c.chainDiagnosticMessages(details, *chain->message, chain->args);
}

void Relater::reportError(const Message& message, MessageArgs args)
{
    const Message* used = &message;
    if (message.code == D::Types_of_property_0_are_incompatible.code) {
        if (isExcessPropertyError(error_.chain))
            return;
        const auto detail = [&]() { return error_.chain ? error_.chain->next : nullptr; };
        // The line above a detail names the two types; the names of the properties lead there without it.
        const auto dropTwo = [&]() { error_.chain = error_.chain->next->next; };
        std::string path = propertyNameArg(args[0].text);
        bool merged = false;
        if (const ErrorChain* below = detail(); isSignatureReturnError(below)) {
            const bool isConstruct =
                isMessage(below, D::Construct_signature_return_types_0_and_1_are_incompatible) ||
                isMessage(
                    below,
                    D::Construct_signatures_with_no_arguments_have_incompatible_return_types_0_and_1);
            const bool noArguments =
                isMessage(
                    below,
                    D::Call_signatures_with_no_arguments_have_incompatible_return_types_0_and_1) ||
                isMessage(
                    below,
                    D::Construct_signatures_with_no_arguments_have_incompatible_return_types_0_and_1);
            path = (isConstruct ? "new " : "") + path + (noArguments ? "()" : "(...)");
            used = &D::The_types_returned_by_0_are_incompatible_between_these_types;
            merged = true;
            dropTwo();
        }
        const ErrorChain* below = detail();
        if (isMessage(below, D::Types_of_property_0_are_incompatible) ||
            isMessage(below, D::The_types_of_0_are_incompatible_between_these_types) ||
            isMessage(below, D::The_types_returned_by_0_are_incompatible_between_these_types)) {
            const std::string& name = below->args[0].text;
            path = addToDottedName(path, isMessage(below, D::Types_of_property_0_are_incompatible)
                                             ? propertyNameArg(name)
                                             : name);
            if (!merged)
                used = &D::The_types_of_0_are_incompatible_between_these_types;
            merged = true;
            dropTwo();
        }
        if (merged)
            args = {std::move(path)};
    }
    chains_.push_back(ErrorChain{error_.chain, used, std::move(args), nullptr});
    error_.chain = &chains_.back();
}

void Relater::associateRelatedInfo(Diagnostic info)
{
    relatedInfos_.push_back(RelatedInfo{error_.related, std::move(info)});
    error_.related = &relatedInfos_.back();
}

Type* Relater::getSuggestedTypeForNonexistentStringLiteralType(LiteralType* source,
                                                               UnionType* target)
{
    std::vector<LiteralType*> candidates;
    for (Type* t : target->types)
        if (t->flags & TypeFlags::StringLiteral)
            candidates.push_back(static_cast<LiteralType*>(t));
    const int best =
        getSpellingSuggestion(str(source->stringValue), candidates.size(),
                              [&](std::size_t i) { return str(candidates[i]->stringValue); });
    return best < 0 ? nullptr : candidates[std::size_t(best)];
}

/// True when the detail that is already there names both types, or replaces the whole error.
bool Relater::isAlreadyExplained(const Message& message, const std::string& sourceType,
                                 const std::string& targetType) const
{
    const ErrorChain* detail = error_.chain;
    if (isExcessPropertyError(detail))
        return true;
    const auto names = [&](std::size_t first) {
        return detail->args[first].text == sourceType && detail->args[first + 1].text == targetType;
    };
    if (isMessage(detail, D::The_type_0_is_readonly_and_cannot_be_assigned_to_the_mutable_type_1))
        return names(0);
    // These say more than "is not assignable": both lines are printed.
    if (message.code == D::Class_0_incorrectly_implements_interface_1.code ||
        message.code ==
            D::Class_0_incorrectly_implements_class_1_Did_you_mean_to_extend_1_and_inherit_its_members_as_a_subclass
                .code ||
        message.code ==
            D::Conversion_of_type_0_to_type_1_may_be_a_mistake_because_neither_type_sufficiently_overlaps_with_the_other_If_this_was_intentional_convert_the_expression_to_unknown_first
                .code ||
        message.code == D::Its_return_type_0_is_not_a_valid_JSX_element.code ||
        message.code == D::Its_instance_type_0_is_not_a_valid_JSX_element.code)
        return false;
    if (isMessage(detail, D::Property_0_is_missing_in_type_1_but_required_in_type_2))
        return names(1);
    if (isMessage(detail, D::Type_0_is_missing_the_following_properties_from_type_1_Colon_2) ||
        isMessage(detail,
                  D::Type_0_is_missing_the_following_properties_from_type_1_Colon_2_and_3_more))
        return names(0);
    return false;
}

void Relater::reportRelationError(const Message* message, Type* source, Type* target)
{
    const auto [sourceType, targetType] = c.getTypeNamesForErrorDisplay(source, target);
    Type* generalizedSource = source;
    std::string generalizedSourceType = sourceType;
    // "Type 'number' is not assignable to type 'string'" says more than "Type '1' ...", unless the target has literal types.
    if (!(target->flags & TypeFlags::Never) && c.isLiteralType(source) &&
        !c.typeCouldHaveTopLevelSingletonTypes(target)) {
        generalizedSource = c.getBaseTypeOfLiteralType(source);
        generalizedSourceType = c.getTypeNameForErrorDisplay(generalizedSource);
    }
    // T[K] is as unknown as its object type is.
    const std::uint32_t targetFlags =
        (target->flags & TypeFlags::IndexedAccess) && !(source->flags & TypeFlags::IndexedAccess)
            ? static_cast<IndexedAccessType*>(target)->objectType->flags
            : target->flags;
    if ((targetFlags & TypeFlags::TypeParameter) && target != c.markerSuperTypeForCheck &&
        target != c.markerSubTypeForCheck) {
        Type* outside = Checker::getNonDistributedTypeParameter(target);
        Type* constraint = c.getBaseConstraintOfType(target);
        const bool generalizedFits =
            constraint && c.isTypeAssignableTo(generalizedSource, constraint);
        if (outside != target && c.isTypeAssignableTo(source, outside)) {
            reportError(D::_0_is_only_assignable_to_the_non_distributed_1_but_1_has_been_distributed_here,
                        {sourceType, targetType});
        } else if (generalizedFits || (constraint && c.isTypeAssignableTo(source, constraint))) {
            reportError(
                D::_0_is_assignable_to_the_constraint_of_type_1_but_1_could_be_instantiated_with_a_different_subtype_of_constraint_2,
                {generalizedFits ? generalizedSourceType : sourceType, targetType,
                 c.typeToString(constraint)});
        } else {
            error_.chain = nullptr;
            reportError(
                D::_0_could_be_instantiated_with_an_arbitrary_type_which_could_be_unrelated_to_1,
                {targetType, generalizedSourceType});
        }
    }
    if (!message) {
        if (comparable_) {
            message = &D::Type_0_is_not_comparable_to_type_1;
        } else if (sourceType == targetType) {
            message =
                &D::Type_0_is_not_assignable_to_type_1_Two_different_types_with_this_name_exist_but_they_are_unrelated;
        } else if (c.exactOptionalPropertyTypes &&
                   hasExactOptionalUnassignableProperties(c, source, target)) {
            message =
                &D::Type_0_is_not_assignable_to_type_1_with_exactOptionalPropertyTypes_Colon_true_Consider_adding_undefined_to_the_types_of_the_target_s_properties;
        } else {
            if ((source->flags & TypeFlags::StringLiteral) && (target->flags & TypeFlags::Union)) {
                Type* suggestedType = getSuggestedTypeForNonexistentStringLiteralType(
                    static_cast<LiteralType*>(source), static_cast<UnionType*>(target));
                if (suggestedType) {
                    reportError(D::Type_0_is_not_assignable_to_type_1_Did_you_mean_2,
                                {generalizedSourceType, targetType, c.typeToString(suggestedType)});
                    return;
                }
            }
            message = &D::Type_0_is_not_assignable_to_type_1;
        }
    } else if (message->code ==
                   D::Argument_of_type_0_is_not_assignable_to_parameter_of_type_1.code &&
               c.exactOptionalPropertyTypes &&
               hasExactOptionalUnassignableProperties(c, source, target)) {
        message =
            &D::Argument_of_type_0_is_not_assignable_to_parameter_of_type_1_with_exactOptionalPropertyTypes_Colon_true_Consider_adding_undefined_to_the_types_of_the_target_s_properties;
    }
    if (!isAlreadyExplained(*message, generalizedSourceType, targetType))
        reportError(*message, {generalizedSourceType, targetType});
}

void Relater::tryElaborateErrorsForPrimitivesAndObjects(Type* source, Type* target)
{
    if ((c.globalStringType == source && c.stringType == target) ||
        (c.globalNumberType == source && c.numberType == target) ||
        (c.globalBooleanType == source && c.booleanType == target) ||
        (c.esSymbolType == target && c.getGlobalESSymbolType() == source))
        reportError(D::_0_is_a_primitive_but_1_is_a_wrapper_object_Prefer_using_0_when_possible,
                    {c.typeToString(target), c.typeToString(source)});
}

/// Reports a readonly array or tuple that is given to a mutable one. The answer is whether a list of missing properties would
/// say anything useful: it does not when one side is an array and the other is no array.
bool Relater::tryElaborateArrayLikeErrors(Type* source, Type* target, bool reportErrors)
{
    const bool sourceIsTuple = c.isTupleType(source);
    const bool sourceIsReadonly =
        sourceIsTuple ? static_cast<TupleType*>(c.getTargetOfReference(source))->readonly
                      : c.isReadonlyArrayType(source);
    if (sourceIsReadonly && c.isMutableArrayOrTuple(target)) {
        if (reportErrors)
            reportError(D::The_type_0_is_readonly_and_cannot_be_assigned_to_the_mutable_type_1,
                        {c.typeToString(source), c.typeToString(target)});
        return false;
    }
    if (sourceIsTuple)
        return c.isArrayOrTupleType(target);
    if (c.isTupleType(target))
        return c.isArrayType(source);
    return true;
}

void Relater::reportErrorResults(Type* originalSource, Type* originalTarget, Type* source,
                                 Type* target, const Message* headMessage)
{
    if (originalSource->aliasSymbol || c.getSingleBaseForNonAugmentingSubtype(originalSource))
        source = originalSource;
    if (originalTarget->aliasSymbol || c.getSingleBaseForNonAugmentingSubtype(originalTarget))
        target = originalTarget;
    if ((source->flags & TypeFlags::Object) && (target->flags & TypeFlags::Object))
        tryElaborateArrayLikeErrors(source, target, true);
    if ((source->flags & TypeFlags::Object) && (target->flags & TypeFlags::Primitive)) {
        tryElaborateErrorsForPrimitivesAndObjects(source, target);
    } else if (source->symbol && (source->flags & TypeFlags::Object) &&
               c.globalObjectType == source) {
        reportError(
            D::The_Object_type_is_assignable_to_very_few_other_types_Did_you_mean_to_use_the_any_type_instead);
    } else if ((source->flags & TypeFlags::Object) &&
               (source->objectFlags & ObjectFlags::JsxAttributes) &&
               (target->flags & TypeFlags::Intersection)) {
        const TypeVec& targetTypes = static_cast<IntersectionType*>(target)->types;
        Type* intrinsicAttributes = c.getJsxType(intern("IntrinsicAttributes"), errorNode_);
        Type* intrinsicClassAttributes =
            c.getJsxType(intern("IntrinsicClassAttributes"), errorNode_);
        if (intrinsicAttributes != c.errorType && intrinsicClassAttributes != c.errorType &&
            (contains(targetTypes, intrinsicAttributes) ||
             contains(targetTypes, intrinsicClassAttributes)))
            return;  // "IntrinsicAttributes & Props" is a name that the program does not have
    } else if (const DiagnosticMessageChain* never =
                   c.elaborateNeverIntersection(nullptr, originalTarget)) {
        chains_.push_back(ErrorChain{error_.chain, nullptr, {}, never});
        error_.chain = &chains_.back();
    }
    reportRelationError(headMessage, source, target);
    if ((source->flags & TypeFlags::TypeParameter) && source->symbol &&
        !source->symbol->declarations.empty() && !c.getConstraintOfType(source)) {
        // Would a constraint help? Not when it leads back to the parameter itself.
        Node* declaration = source->symbol->declarations.front();
        TypeParameter* syntheticParam = c.createTypeParameter(source->symbol);
        syntheticParam->target = static_cast<TypeParameter*>(source);
        syntheticParam->constraint =
            c.instantiateType(target, c.makeUnaryTypeMapper(source, syntheticParam));
        if (c.hasNonCircularBaseConstraint(syntheticParam))
            associateRelatedInfo(c.createDiagnosticForNode(
                declaration, D::This_type_parameter_might_need_an_extends_0_constraint,
                {c.typeToString(target, declaration)}));
    }
}

void Relater::reportUnmatchedProperty(Type* source, Type* target, Symbol* unmatchedProperty,
                                      bool requireOptionalProperties)
{
    // Two private names with one text are different names: "missing" would be hard to understand.
    Node* declaration = unmatchedProperty->valueDeclaration;
    if (declaration && isPrivateIdentifier(declaration->name) && source->symbol &&
        (source->symbol->flags & SymbolFlags::Class)) {
        Atom description = declaration->name->text;
        Atom symbolTableKey = c.getSymbolNameForPrivateIdentifier(source->symbol, description);
        if (symbolTableKey && c.getPropertyOfType(source, symbolTableKey)) {
            const auto className = [&](Type* type) {
                Node* name = type->symbol && type->symbol->valueDeclaration
                                 ? getNameOfDeclaration(type->symbol->valueDeclaration)
                                 : nullptr;
                return name ? declarationNameToString(name) : std::string("(anonymous)");
            };
            reportError(
                D::Property_0_in_type_1_refers_to_a_different_member_that_cannot_be_accessed_from_within_type_2,
                {description, className(source), className(target)});
            return;
        }
    }
    const SymbolVec props =
        c.getUnmatchedProperties(source, target, requireOptionalProperties, false);
    if (props.size() == 1) {
        const std::string propName = c.symbolToString(unmatchedProperty);
        const auto [sourceType, targetType] = c.getTypeNamesForErrorDisplay(source, target);
        reportError(D::Property_0_is_missing_in_type_1_but_required_in_type_2,
                    {propName, sourceType, targetType});
        if (!unmatchedProperty->declarations.empty())
            associateRelatedInfo(c.createDiagnosticForNode(unmatchedProperty->declarations.front(),
                                                           D::_0_is_declared_here, {propName}));
    } else if (tryElaborateArrayLikeErrors(source, target, false)) {
        const auto [sourceType, targetType] = c.getTypeNamesForErrorDisplay(source, target);
        const auto nameOf = [&](Symbol* p) { return c.symbolToString(p); };
        if (props.size() > 5)  // arbitrary, as in TypeScript: a list that is too long is not read
            reportError(
                D::Type_0_is_missing_the_following_properties_from_type_1_Colon_2_and_3_more,
                {sourceType, targetType, joinNames<Symbol*>(props, 4, nameOf), props.size() - 4});
        else
            reportError(D::Type_0_is_missing_the_following_properties_from_type_1_Colon_2,
                        {sourceType, targetType, joinNames<Symbol*>(props, props.size(), nameOf)});
    }
}

// ---- comparing ----

bool Relater::isSimpleTypeRelated(Type* source, Type* target, bool reportErrors)
{
    if (comparable_ && !(target->flags & TypeFlags::Never) &&
        c.isSimpleTypeRelatedTo(target, source, relation_))
        return true;
    if (!reportErrors)
        return c.isSimpleTypeRelatedTo(source, target, relation_);
    return c.isSimpleTypeRelatedTo(
        source, target, relation_,
        [&](const Message& message, const MessageArgs& args) { reportError(message, args); });
}

/// Compares two types: with everything but True and False when the answer depends on a comparison that is still in work.
Ternary Relater::isRelatedTo(Type* originalSource, Type* originalTarget, unsigned recursionFlags,
                             bool reportErrors, const Message* headMessage,
                             unsigned intersectionState)
{
    if (originalSource == originalTarget)
        return Ternary::True;
    // An object and a primitive type are simple to tell apart, before either is normalized.
    if ((originalSource->flags & TypeFlags::Object) &&
        (originalTarget->flags & TypeFlags::Primitive)) {
        if (isSimpleTypeRelated(originalSource, originalTarget, reportErrors))
            return Ternary::True;
        if (reportErrors)
            reportErrorResults(originalSource, originalTarget, originalSource, originalTarget,
                               headMessage);
        return Ternary::False;
    }
    // Literal types lose their freshness, substitution types become what they stand for, and so on.
    Type* source = c.getNormalizedType(originalSource, false);
    Type* target = c.getNormalizedType(originalTarget, true);
    if (source == target)
        return Ternary::True;
    if (identity_) {
        if (source->flags != target->flags)
            return Ternary::False;
        if (source->flags & TypeFlags::Singleton)
            return Ternary::True;
        return recursiveTypeRelatedTo(source, target, false, IntersectionState::None,
                                      recursionFlags);
    }
    // A type parameter fits its own constraint; the constraint need not be worked out for that.
    if ((source->flags & TypeFlags::TypeParameter) && c.getConstraintOfType(source) == target)
        return Ternary::True;
    // What is never null or undefined is compared with the one other member of "T | null | undefined".
    if ((source->flags & TypeFlags::DefinitelyNonNullable) && (target->flags & TypeFlags::Union)) {
        const TypeVec& types = static_cast<UnionType*>(target)->types;
        Type* candidate = types.size() == 2 && (types[0]->flags & TypeFlags::Nullable) ? types[1]
                          : types.size() == 3 && (types[0]->flags & TypeFlags::Nullable) &&
                                  (types[1]->flags & TypeFlags::Nullable)
                              ? types[2]
                              : nullptr;
        if (candidate && !(candidate->flags & TypeFlags::Nullable)) {
            target = c.getNormalizedType(candidate, true);
            if (source == target)
                return Ternary::True;
        }
    }
    if (isSimpleTypeRelated(source, target, reportErrors))
        return Ternary::True;
    if ((source->flags | target->flags) & TypeFlags::StructuredOrInstantiable) {
        const bool isPerformingExcessPropertyChecks =
            !(intersectionState & IntersectionState::Target) && isObjectLiteralType(source) &&
            (source->objectFlags & ObjectFlags::FreshLiteral);
        if (isPerformingExcessPropertyChecks && hasExcessProperties(source, target, reportErrors)) {
            if (reportErrors)
                reportRelationError(headMessage, source,
                                    originalTarget->aliasSymbol ? originalTarget : target);
            return Ternary::False;
        }
        const bool isPerformingCommonPropertyChecks =
            (!comparable_ || c.isUnitType(source)) &&
            !(intersectionState & IntersectionState::Target) &&
            (source->flags &
             (TypeFlags::Primitive | TypeFlags::Object | TypeFlags::Intersection)) &&
            source != c.globalObjectType &&
            (target->flags & (TypeFlags::Object | TypeFlags::Intersection)) &&
            c.isWeakType(target) &&
            (!c.getPropertiesOfType(source).empty() || typeHasCallOrConstructSignatures(c, source));
        const bool isComparingJsxAttributes = (source->flags & TypeFlags::Object) &&
                                              (source->objectFlags & ObjectFlags::JsxAttributes);
        if (isPerformingCommonPropertyChecks &&
            !c.hasCommonProperties(source, target, isComparingJsxAttributes)) {
            if (reportErrors) {
                const std::string sourceString =
                    c.typeToString(originalSource->aliasSymbol ? originalSource : source);
                const std::string targetString =
                    c.typeToString(originalTarget->aliasSymbol ? originalTarget : target);
                const SignatureVec& calls = c.getSignaturesOfType(source, SignatureKind::Call);
                const SignatureVec& constructs =
                    c.getSignaturesOfType(source, SignatureKind::Construct);
                const auto returnFits = [&](const SignatureVec& signatures) {
                    return !signatures.empty() &&
                           isRelatedTo(c.getReturnTypeOfSignature(signatures[0]), target,
                                       RecursionFlags::Source) != Ternary::False;
                };
                if (returnFits(calls) || returnFits(constructs))
                    reportError(
                        D::Value_of_type_0_has_no_properties_in_common_with_type_1_Did_you_mean_to_call_it,
                        {sourceString, targetString});
                else
                    reportError(D::Type_0_has_no_properties_in_common_with_type_1,
                                {sourceString, targetString});
            }
            return Ternary::False;
        }
        // The result for a small union is quicker to find again than to look up.
        const bool skipCaching = ((source->flags & TypeFlags::Union) &&
                                  static_cast<UnionType*>(source)->types.size() < 4 &&
                                  !(target->flags & TypeFlags::Union)) ||
                                 ((target->flags & TypeFlags::Union) &&
                                  static_cast<UnionType*>(target)->types.size() < 4 &&
                                  !(source->flags & TypeFlags::StructuredOrInstantiable));
        const Ternary result =
            skipCaching
                ? unionOrIntersectionRelatedTo(source, target, reportErrors, intersectionState)
                : recursiveTypeRelatedTo(source, target, reportErrors, intersectionState,
                                         recursionFlags);
        if (result != Ternary::False)
            return result;
    }
    if (reportErrors)
        reportErrorResults(originalSource, originalTarget, source, target, headMessage);
    return Ternary::False;
}

/// An object literal may not have properties that the target does not know.
bool Relater::hasExcessProperties(Type* source, Type* target, bool reportErrors)
{
    if (!c.isExcessPropertyCheckTarget(target) ||
        (!c.noImplicitAny && (target->flags & TypeFlags::Object) &&
         (target->objectFlags & ObjectFlags::JSLiteral)))
        return false;
    const bool isComparingJsxAttributes = (source->objectFlags & ObjectFlags::JsxAttributes) != 0;
    if (assignable_ || comparable_) {
        const bool targetHasObject =
            target == c.globalObjectType ||
            ((target->flags & TypeFlags::Union) &&
             c.containsType(static_cast<UnionType*>(target)->types, c.globalObjectType));
        if (targetHasObject || (!isComparingJsxAttributes && c.isEmptyObjectType(target)))
            return false;
    }
    Type* reducedTarget = target;
    TypeVec checkTypes;
    if (target->flags & TypeFlags::Union) {
        auto* unionTarget = static_cast<UnionType*>(target);
        reducedTarget = c.findMatchingDiscriminantProperty(
            source, unionTarget, [&](Type* s, Type* t) { return isRelatedTo(s, t); });
        if (!reducedTarget)
            reducedTarget = filterPrimitivesIfContainsNonPrimitive(c, unionTarget);
        checkTypes = (reducedTarget->flags & TypeFlags::Union)
                         ? static_cast<UnionType*>(reducedTarget)->types
                         : TypeVec{reducedTarget};
    }
    for (Symbol* prop : c.getPropertiesOfType(source)) {
        if (!shouldCheckAsExcessProperty(prop, source->symbol) ||
            isIgnoredJsxProperty(source, prop))
            continue;
        if (!c.isKnownProperty(reducedTarget, prop->escapedName, isComparingJsxAttributes)) {
            if (!reportErrors || !errorNode_)
                return true;
            // Only the object types of the target were looked at: name only these.
            Type* errorTarget = c.filterType(
                reducedTarget, [&](Type* t) { return c.isExcessPropertyCheckTarget(t); });
            if (errorNode_->is(Kind::JsxAttributes) || isJsxOpeningLikeElement(errorNode_) ||
                isJsxOpeningLikeElement(errorNode_->parent)) {
                // The property of the children between two tags is no attribute: the error stays at the element then.
                if (prop->valueDeclaration && prop->valueDeclaration->is(Kind::JsxAttribute) &&
                    getSourceFileOfNode(errorNode_) ==
                        getSourceFileOfNode(prop->valueDeclaration->name))
                    errorNode_ = prop->valueDeclaration->name;
                const std::string propName = c.symbolToString(prop);
                const SymbolVec properties = c.getPropertiesOfType(errorTarget);
                const char* jsxSpecific = propName == "for"     ? "htmlFor"
                                          : propName == "class" ? "className"
                                                                : nullptr;
                Symbol* suggestion = nullptr;
                for (Symbol* p : properties)
                    if (!suggestion && jsxSpecific && symbolName(p) == jsxSpecific)
                        suggestion = p;
                if (!suggestion)
                    suggestion =
                        c.getSpellingSuggestionForName(propName, properties, SymbolFlags::Value);
                if (suggestion)
                    reportError(
                        D::Property_0_does_not_exist_on_type_1_Did_you_mean_2,
                        {propName, c.typeToString(errorTarget), c.symbolToString(suggestion)});
                else
                    reportError(D::Property_0_does_not_exist_on_type_1,
                                {propName, c.typeToString(errorTarget)});
                return true;
            }
            // The error is at the property, when it was written in this literal.
            Node* literal = source->symbol && !source->symbol->declarations.empty()
                                ? source->symbol->declarations.front()
                                : nullptr;
            std::string suggestion;
            if (prop->valueDeclaration && literal &&
                isNodeDescendantOf(prop->valueDeclaration, literal) &&
                getSourceFileOfNode(literal) == getSourceFileOfNode(errorNode_)) {
                Node* name = prop->valueDeclaration->name;
                errorNode_ = name;
                if (isIdentifier(name))
                    if (Symbol* suggested =
                            c.getSuggestedSymbolForNonexistentProperty(name, errorTarget))
                        suggestion = symbolName(suggested);
            }
            if (!suggestion.empty())
                reportError(
                    D::Object_literal_may_only_specify_known_properties_but_0_does_not_exist_in_type_1_Did_you_mean_to_write_2,
                    {c.symbolToString(prop), c.typeToString(errorTarget), suggestion});
            else
                reportError(
                    D::Object_literal_may_only_specify_known_properties_and_0_does_not_exist_in_type_1,
                    {c.symbolToString(prop), c.typeToString(errorTarget)});
            return true;
        }
        if (!checkTypes.empty() &&
            isRelatedTo(c.getTypeOfSymbol(prop),
                        getTypeOfPropertyInTypes(checkTypes, prop->escapedName),
                        RecursionFlags::Both, reportErrors) == Ternary::False) {
            if (reportErrors)
                reportError(D::Types_of_property_0_are_incompatible, {c.symbolToString(prop)});
            return true;
        }
    }
    return false;
}

Type* Relater::getTypeOfPropertyInTypes(const TypeVec& types, Atom name)
{
    TypeVec propTypes;
    for (Type* t : types) {
        Type* type = c.getApparentType(t);
        Symbol* prop = (type->flags & TypeFlags::UnionOrIntersection)
                           ? c.getPropertyOfUnionOrIntersectionType(
                                 static_cast<UnionOrIntersectionType*>(type), name)
                           : c.getPropertyOfObjectType(type, name);
        Type* propType = prop ? c.getTypeOfSymbol(prop) : nullptr;
        if (!propType) {
            IndexInfo* info = c.getApplicableIndexInfoForName(type, name);
            propType = info ? info->type : c.undefinedType;
        }
        propTypes.push_back(propType);
    }
    return c.getUnionType(propTypes);
}

// ---- unions and intersections ----

/// The order of these steps matters. A union on the left is taken apart first, then a union on the right, then an
/// intersection on the right, and an intersection on the left last: "A & B" may fit a target that neither A nor B fits.
Ternary Relater::unionOrIntersectionRelatedTo(Type* source, Type* target, bool reportErrors,
                                              unsigned intersectionState)
{
    if (source->flags & TypeFlags::Union) {
        auto* sourceUnion = static_cast<UnionType*>(source);
        if (target->flags & TypeFlags::Union) {
            auto* targetUnion = static_cast<UnionType*>(target);
            // A union that was made from "X & (A | B)" fits a target X, and so on: "origin" remembers what was written.
            if (sourceUnion->origin && (sourceUnion->origin->flags & TypeFlags::Intersection) &&
                target->aliasSymbol &&
                contains(static_cast<IntersectionType*>(sourceUnion->origin)->types, target))
                return Ternary::True;
            if (targetUnion->origin && (targetUnion->origin->flags & TypeFlags::Union) &&
                source->aliasSymbol &&
                contains(static_cast<UnionType*>(targetUnion->origin)->types, source))
                return Ternary::True;
        }
        const bool report = reportErrors && !(source->flags & TypeFlags::Primitive);
        return comparable_ ? someTypeRelatedToType(sourceUnion, target, report, intersectionState)
                           : eachTypeRelatedToType(sourceUnion, target, report, intersectionState);
    }
    if (target->flags & TypeFlags::Union)
        return typeRelatedToSomeType(c.getRegularTypeOfObjectLiteral(source),
                                     static_cast<UnionType*>(target),
                                     reportErrors && !(source->flags & TypeFlags::Primitive) &&
                                         !(target->flags & TypeFlags::Primitive),
                                     intersectionState);
    if (target->flags & TypeFlags::Intersection)
        return typeRelatedToEachType(source, static_cast<IntersectionType*>(target), reportErrors,
                                     IntersectionState::Target);
    // Comparing "T & string" with a primitive type: the constraint of T may leave nothing, or a primitive type.
    auto* sourceIntersection = static_cast<IntersectionType*>(source);
    if (comparable_ && (target->flags & TypeFlags::Primitive)) {
        bool changed = false;
        TypeVec constraints;
        for (Type* t : sourceIntersection->types) {
            Type* constraint = t;
            if (t->flags & TypeFlags::Instantiable) {
                constraint = c.getBaseConstraintOfType(t);
                if (!constraint)
                    constraint = c.unknownType;
            }
            changed = changed || constraint != t;
            constraints.push_back(constraint);
        }
        if (changed) {
            source = c.getIntersectionType(constraints);
            if (source->flags & TypeFlags::Never)
                return Ternary::False;
            if (!(source->flags & TypeFlags::Intersection)) {
                const Ternary related = isRelatedTo(source, target, RecursionFlags::Source);
                return related != Ternary::False
                           ? related
                           : isRelatedTo(target, source, RecursionFlags::Source);
            }
            sourceIntersection = static_cast<IntersectionType*>(source);
        }
    }
    // One member that fits is enough. No errors from here: the structure is compared next, and says more.
    return someTypeRelatedToType(sourceIntersection, target, false, IntersectionState::Source);
}

Ternary Relater::eachTypeRelatedToSomeType(UnionOrIntersectionType* source,
                                           UnionOrIntersectionType* target)
{
    Ternary result = Ternary::True;
    for (Type* sourceType : source->types) {
        const Ternary related =
            typeRelatedToSomeType(sourceType, target, false, IntersectionState::None);
        if (related == Ternary::False)
            return Ternary::False;
        result &= related;
    }
    return result;
}

Ternary Relater::typeRelatedToSomeType(Type* source, UnionOrIntersectionType* target,
                                       bool reportErrors, unsigned intersectionState)
{
    const TypeVec& targetTypes = target->types;
    if (target->flags & TypeFlags::Union) {
        if (c.containsType(targetTypes, source))
            return Ternary::True;
        // A literal type fits a union of primitive types only when the union has it, or its base type.
        if (!comparable_ && (target->objectFlags & ObjectFlags::PrimitiveUnion) &&
            !(source->flags & TypeFlags::EnumLiteral) &&
            ((source->flags &
              (TypeFlags::StringLiteral | TypeFlags::BooleanLiteral | TypeFlags::BigIntLiteral)) ||
             ((subtype_ || strictSubtype_) && (source->flags & TypeFlags::NumberLiteral)))) {
            auto* literal = static_cast<LiteralType*>(source);
            Type* alternateForm =
                source == literal->regularType ? literal->freshType : literal->regularType;
            Type* primitive = (source->flags & TypeFlags::StringLiteral)   ? c.stringType
                              : (source->flags & TypeFlags::NumberLiteral) ? c.numberType
                              : (source->flags & TypeFlags::BigIntLiteral) ? c.bigintType
                                                                           : nullptr;
            return (primitive && c.containsType(targetTypes, primitive)) ||
                           (alternateForm && c.containsType(targetTypes, alternateForm))
                       ? Ternary::True
                       : Ternary::False;
        }
        // A property with a different literal type in each member leads straight to the one to compare with.
        if (Type* match =
                c.getMatchingUnionConstituentForType(static_cast<UnionType*>(target), source)) {
            const Ternary related = isRelatedTo(source, match, RecursionFlags::Target, false,
                                                nullptr, intersectionState);
            if (related != Ternary::False)
                return related;
        }
    }
    for (Type* type : targetTypes) {
        const Ternary related =
            isRelatedTo(source, type, RecursionFlags::Target, false, nullptr, intersectionState);
        if (related != Ternary::False)
            return related;
    }
    if (reportErrors) {
        Type* bestMatchingType = c.getBestMatchingType(
            source, static_cast<UnionType*>(target),
            [&](Type* s, Type* t) { return isRelatedTo(s, t) != Ternary::False; });
        if (bestMatchingType)
            isRelatedTo(source, bestMatchingType, RecursionFlags::Target, true, nullptr,
                        intersectionState);
    }
    return Ternary::False;
}

Ternary Relater::typeRelatedToEachType(Type* source, IntersectionType* target, bool reportErrors,
                                       unsigned intersectionState)
{
    Ternary result = Ternary::True;
    for (Type* targetType : target->types) {
        const Ternary related = isRelatedTo(source, targetType, RecursionFlags::Target,
                                            reportErrors, nullptr, intersectionState);
        if (related == Ternary::False)
            return Ternary::False;
        result &= related;
    }
    return result;
}

Ternary Relater::someTypeRelatedToType(UnionOrIntersectionType* source, Type* target,
                                       bool reportErrors, unsigned intersectionState)
{
    const TypeVec& sourceTypes = source->types;
    if ((source->flags & TypeFlags::Union) && c.containsType(sourceTypes, target))
        return Ternary::True;
    for (std::size_t i = 0; i < sourceTypes.size(); ++i) {
        const Ternary related =
            isRelatedTo(sourceTypes[i], target, RecursionFlags::Source,
                        reportErrors && i + 1 == sourceTypes.size(), nullptr, intersectionState);
        if (related != Ternary::False)
            return related;
    }
    return Ternary::False;
}

Ternary Relater::eachTypeRelatedToType(UnionOrIntersectionType* source, Type* target,
                                       bool reportErrors, unsigned intersectionState)
{
    Ternary result = Ternary::True;
    const TypeVec& sourceTypes = source->types;
    // Two instantiations of one union have their members in the same places: compare these first. An "undefined" that only
    // the target has moves its members by one.
    Type* strippedTarget = target;
    if ((target->flags & TypeFlags::Union) && !(sourceTypes[0]->flags & TypeFlags::Undefined) &&
        (static_cast<UnionType*>(target)->types[0]->flags & TypeFlags::Undefined))
        strippedTarget = c.extractTypesOfKind(target, ~std::uint32_t(TypeFlags::Undefined));
    const TypeVec* targetTypes = (strippedTarget->flags & TypeFlags::Union)
                                     ? &static_cast<UnionType*>(strippedTarget)->types
                                     : nullptr;
    for (std::size_t i = 0; i < sourceTypes.size(); ++i) {
        Type* sourceType = sourceTypes[i];
        if (targetTypes && sourceTypes.size() >= targetTypes->size() &&
            sourceTypes.size() % targetTypes->size() == 0) {
            const Ternary related =
                isRelatedTo(sourceType, (*targetTypes)[i % targetTypes->size()],
                            RecursionFlags::Both, false, nullptr, intersectionState);
            if (related != Ternary::False) {
                result &= related;
                continue;
            }
        }
        const Ternary related = isRelatedTo(sourceType, target, RecursionFlags::Source,
                                            reportErrors, nullptr, intersectionState);
        if (related == Ternary::False)
            return Ternary::False;
        result &= related;
    }
    return result;
}

Ternary Relater::typeArgumentsRelatedTo(const TypeVec& sources, const TypeVec& targets,
                                        const PoolVector<std::uint32_t>& variances,
                                        bool reportErrors, unsigned intersectionState)
{
    if (sources.size() != targets.size() && identity_)
        return Ternary::False;
    const std::size_t length = std::min(sources.size(), targets.size());
    Ternary result = Ternary::True;
    for (std::size_t i = 0; i < length; ++i) {
        // A type argument with no variance is the "this" type of a class or an interface: it is covariant.
        const std::uint32_t varianceFlags =
            i < variances.size() ? variances[i] : std::uint32_t(VarianceFlags::Covariant);
        const std::uint32_t variance = varianceFlags & VarianceFlags::VarianceMask;
        if (variance == VarianceFlags::Independent)
            continue;
        Type* s = sources[i];
        Type* t = targets[i];
        Ternary related = Ternary::True;
        if (varianceFlags & VarianceFlags::Unmeasurable) {
            // Nothing was learned about this parameter from the markers: only identical arguments are sure to fit.
            related = identity_ ? isRelatedTo(s, t) : c.compareTypesIdentical(s, t);
            if (related == Ternary::False)
                return Ternary::False;
            result &= related;
            continue;
        }
        // What is measured with an unreliable variance is unreliable too.
        if (!c.varianceStack.empty() && (varianceFlags & VarianceFlags::Unreliable))
            c.instantiateType(s, c.reportUnreliableMapper);
        if (variance == VarianceFlags::Covariant) {
            related =
                isRelatedTo(s, t, RecursionFlags::Both, reportErrors, nullptr, intersectionState);
        } else if (variance == VarianceFlags::Contravariant) {
            related =
                isRelatedTo(t, s, RecursionFlags::Both, reportErrors, nullptr, intersectionState);
        } else if (variance == VarianceFlags::Bivariant) {
            // Try the contravariant direction in silence first: the error of the covariant one is easier to read.
            related = isRelatedTo(t, s);
            if (related == Ternary::False)
                related = isRelatedTo(s, t, RecursionFlags::Both, reportErrors, nullptr,
                                      intersectionState);
        } else {
            related =
                isRelatedTo(s, t, RecursionFlags::Both, reportErrors, nullptr, intersectionState);
            if (related != Ternary::False)
                related &= isRelatedTo(t, s, RecursionFlags::Both, reportErrors, nullptr,
                                       intersectionState);
        }
        if (related == Ternary::False)
            return Ternary::False;
        result &= related;
    }
    return result;
}

// ---- recursion ----

/// Compares two types that may contain themselves. A comparison that is met again while it is in work is taken to hold
/// (Maybe); when the outermost one holds, all of them do.
Ternary Relater::recursiveTypeRelatedTo(Type* source, Type* target, bool reportErrors,
                                        unsigned intersectionState, unsigned recursionFlags)
{
    if (overflow_)
        return Ternary::False;
    IdKey id = getRelationKey(c, source, target, intersectionState, relation_, false);
    if (const auto found = relation_.results.find(id); found != relation_.results.end()) {
        const std::uint8_t entry = found->second;
        // A failure is worked out once more when it is to be explained.
        if (!reportErrors || !(entry & Relation::Failed) || (entry & Relation::Overflow)) {
            // What the first comparison noted about marker types holds for this one too.
            c.reliabilityFlags |= entry & (Relation::ReportsUnmeasurable | Relation::ReportsUnreliable);
            if (reportErrors && (entry & Relation::Overflow))
                reportError(D::Excessive_complexity_comparing_types_0_and_1,
                            {c.typeToString(source), c.typeToString(target)});
            return (entry & Relation::Succeeded) ? Ternary::True : Ternary::False;
        }
    }
    if (relationCount_ <= 0) {
        overflow_ = true;
        return Ternary::False;
    }
    if (!maybeKeys_.empty()) {
        if (maybeKeysSet_.count(id))
            return Ternary::Maybe;
        // The key of a reference with a constrained type parameter names that parameter, so that recursion through new type
        // parameters would never meet the same key. The key without the constraints does.
        if (id[0] == kConstrainedKey && maybeKeysSet_.count(getRelationKey(c, source, target, intersectionState,
                                                               relation_, true)))
            return Ternary::Maybe;
        // TypeScript 7 takes what is nested this deep to be related, and does not remember it.
        if (sourceStack_.size() >= 100 || targetStack_.size() >= 100)
            return Ternary::Maybe;
    }
    const std::size_t maybeStart = maybeKeys_.size();
    maybeKeys_.push_back(id);
    maybeKeysSet_.insert(id);
    const unsigned saveExpandingFlags = expandingFlags_;
    if (recursionFlags & RecursionFlags::Source) {
        sourceStack_.push_back(source);
        if (!(expandingFlags_ & RecursionFlags::Source) &&
            c.isDeeplyNestedType(source, sourceStack_, int(sourceStack_.size())))
            expandingFlags_ |= RecursionFlags::Source;
    }
    if (recursionFlags & RecursionFlags::Target) {
        targetStack_.push_back(target);
        if (!(expandingFlags_ & RecursionFlags::Target) &&
            c.isDeeplyNestedType(target, targetStack_, int(targetStack_.size())))
            expandingFlags_ |= RecursionFlags::Target;
    }
    const std::uint32_t saveReliabilityFlags = c.reliabilityFlags;
    c.reliabilityFlags = 0;
    // Two types that both grow without end are related as far as anybody can tell.
    const Ternary result =
        expandingFlags_ == RecursionFlags::Both
            ? Ternary::Maybe
            : structuredTypeRelatedTo(source, target, reportErrors, intersectionState);
    const std::uint8_t propagatingVarianceFlags = std::uint8_t(c.reliabilityFlags);
    c.reliabilityFlags |= saveReliabilityFlags;
    if (recursionFlags & RecursionFlags::Source)
        sourceStack_.pop_back();
    if (recursionFlags & RecursionFlags::Target)
        targetStack_.pop_back();
    expandingFlags_ = saveExpandingFlags;

    const auto resetMaybeStack = [&](bool markAllAsSucceeded) {
        for (std::size_t i = maybeStart; i < maybeKeys_.size(); ++i) {
            maybeKeysSet_.erase(maybeKeys_[i]);
            if (markAllAsSucceeded) {
                relation_.results[maybeKeys_[i]] =
                    std::uint8_t(Relation::Succeeded | propagatingVarianceFlags);
                --relationCount_;
            }
        }
        maybeKeys_.resize(maybeStart);
    };
    if (result == Ternary::False) {
        // What is false under assumptions is false without them.
        relation_.results[id] = std::uint8_t(Relation::Failed | propagatingVarianceFlags);
        --relationCount_;
        resetMaybeStack(false);
    } else if (result == Ternary::True || (sourceStack_.empty() && targetStack_.empty())) {
        // Unknown means that a variance is still being computed: that is nothing to remember.
        resetMaybeStack(result == Ternary::True || result == Ternary::Maybe);
    }
    return result;
}

Ternary Relater::structuredTypeRelatedTo(Type* source, Type* target, bool reportErrors,
                                         unsigned intersectionState)
{
    const ErrorState saveErrorInfo = error_;
    Ternary result = structuredTypeRelatedToWorker(source, target, reportErrors, intersectionState,
                                                   saveErrorInfo);
    if (!identity_) {
        // The constraints of the members of an intersection may only fit together: with T extends "a" | "b", the type
        // T & ("a" | "c") fits "a". The same holds for a type parameter that is compared with a union.
        if (result == Ternary::False &&
            ((source->flags & TypeFlags::Intersection) ||
             ((source->flags & TypeFlags::TypeParameter) && (target->flags & TypeFlags::Union)))) {
            Type* constraint = c.getEffectiveConstraintOfIntersection(
                (source->flags & TypeFlags::Intersection)
                    ? static_cast<IntersectionType*>(source)->types
                    : TypeVec{source},
                (target->flags & TypeFlags::Union) != 0);
            if (constraint && c.everyType(constraint, [&](Type* t) { return t != source; }))
                result = isRelatedTo(constraint, target, RecursionFlags::Source, false, nullptr,
                                     intersectionState);
        }
        // The members of a target intersection were compared one by one, without the checks for excess properties and for
        // weak types in nested properties: these see the whole target here.
        if (result != Ternary::False && !(intersectionState & IntersectionState::Target) &&
            (target->flags & TypeFlags::Intersection) && !c.isGenericObjectType(target) &&
            (source->flags & (TypeFlags::Object | TypeFlags::Intersection))) {
            result &= propertiesRelatedTo(source, target, reportErrors, nullptr, false,
                                          IntersectionState::None);
            if (result != Ternary::False && isObjectLiteralType(source) &&
                (source->objectFlags & ObjectFlags::FreshLiteral))
                result &= indexSignaturesRelatedTo(source, target, false, reportErrors,
                                                   IntersectionState::None);
        }
        // One member of a source intersection fits, but another one may give an optional property of the target a wrong type.
        else if (result != Ternary::False && (target->flags & TypeFlags::Object) &&
                 !c.isGenericObjectType(target) && !c.isArrayOrTupleType(target) &&
                 (source->flags & TypeFlags::Intersection) &&
                 (c.getApparentType(source)->flags & TypeFlags::StructuredType)) {
            const TypeVec& types = static_cast<IntersectionType*>(source)->types;
            const bool skip = std::any_of(types.begin(), types.end(), [&](Type* t) {
                return t == target || (t->objectFlags & ObjectFlags::NonInferrableType);
            });
            if (!skip)
                result &= propertiesRelatedTo(source, target, reportErrors, nullptr, true,
                                              intersectionState);
        }
    }
    if (result != Ternary::False)
        error_ = saveErrorInfo;
    return result;
}

/// The parts of two types of one kind, for the identity relation. Unknown: they are objects, compare their members.
Ternary Relater::identityOfPartsRelatedTo(Type* source, Type* target)
{
    const auto both = [&](std::initializer_list<std::pair<Type*, Type*>> parts) {
        Ternary result = Ternary::True;
        for (const auto& [s, t] : parts) {
            result &= isRelatedTo(s, t);
            if (result == Ternary::False)
                break;
        }
        return result;
    };
    if (source->flags & TypeFlags::UnionOrIntersection) {
        auto* s = static_cast<UnionOrIntersectionType*>(source);
        auto* t = static_cast<UnionOrIntersectionType*>(target);
        Ternary result = eachTypeRelatedToSomeType(s, t);
        if (result != Ternary::False)
            result &= eachTypeRelatedToSomeType(t, s);
        return result;
    }
    if (source->flags & TypeFlags::Index)
        return isRelatedTo(static_cast<IndexType*>(source)->type,
                           static_cast<IndexType*>(target)->type);
    if (source->flags & TypeFlags::IndexedAccess) {
        auto* s = static_cast<IndexedAccessType*>(source);
        auto* t = static_cast<IndexedAccessType*>(target);
        return both({{s->objectType, t->objectType}, {s->indexType, t->indexType}});
    }
    if (source->flags & TypeFlags::Conditional) {
        auto* s = static_cast<ConditionalType*>(source);
        auto* t = static_cast<ConditionalType*>(target);
        if (s->root->isDistributive != t->root->isDistributive)
            return Ternary::False;
        s = c.getNonDistributedConditionalType(s);
        t = c.getNonDistributedConditionalType(t);
        Ternary result = both({{s->checkType, t->checkType}, {s->extendsType, t->extendsType}});
        if (result != Ternary::False)
            result &= isRelatedTo(c.getTrueTypeFromConditionalType(s),
                                  c.getTrueTypeFromConditionalType(t));
        if (result != Ternary::False)
            result &= isRelatedTo(c.getFalseTypeFromConditionalType(s),
                                  c.getFalseTypeFromConditionalType(t));
        return result;
    }
    if (source->flags & TypeFlags::Substitution) {
        auto* s = static_cast<SubstitutionType*>(source);
        auto* t = static_cast<SubstitutionType*>(target);
        return both({{s->baseType, t->baseType}, {s->constraint, t->constraint}});
    }
    if (source->flags & TypeFlags::TemplateLiteral) {
        auto* s = static_cast<TemplateLiteralType*>(source);
        auto* t = static_cast<TemplateLiteralType*>(target);
        Ternary result = s->texts == t->texts ? Ternary::True : Ternary::False;
        for (std::size_t i = 0; i < s->types.size() && result != Ternary::False; ++i)
            result &= isRelatedTo(s->types[i], t->types[i]);
        return result;
    }
    if (source->flags & TypeFlags::StringMapping)
        return source->symbol == target->symbol ? isRelatedTo(static_cast<StringMappingType*>(source)->type,
                                                              static_cast<StringMappingType*>(target)->type)
                                                : Ternary::False;
    return (source->flags & TypeFlags::Object) ? Ternary::Unknown : Ternary::False;
}

Ternary Relater::structuredTypeRelatedToWorker(Type* source, Type* target, bool reportErrors,
                                               unsigned intersectionState, ErrorState saveErrorInfo)
{
    Ternary result = Ternary::False;
    const ErrorChain* originalErrorInfo = nullptr;
    bool varianceCheckFailed = false;
    const std::uint32_t sourceFlags = source->flags;
    const std::uint32_t targetFlags = target->flags;
    const auto holds = [&](Ternary related) {
        result = related;
        return related != Ternary::False;
    };
    if (identity_) {
        const Ternary parts = identityOfPartsRelatedTo(source, target);
        if (parts != Ternary::Unknown || !(sourceFlags & TypeFlags::Object))
            return parts;
    } else if ((sourceFlags | targetFlags) & TypeFlags::UnionOrIntersection) {
        if (holds(unionOrIntersectionRelatedTo(source, target, reportErrors, intersectionState)))
            return result;
        // Taking the types apart in order does not find all that holds. What is left to look at as a whole:
        //  - a type parameter or the like, by its constraint;
        //  - an object and a union: { a: 0 | 1 } and { a: 0 } | { a: 1 }, or an object and an intersection;
        //  - an intersection: { a } & { b } and { a, b }, or a union or an intersection of such types.
        if (!((sourceFlags & TypeFlags::Instantiable) ||
              ((sourceFlags & TypeFlags::Object) && (targetFlags & TypeFlags::Union)) ||
              ((sourceFlags & TypeFlags::Intersection) &&
               (targetFlags & (TypeFlags::Object | TypeFlags::Union | TypeFlags::Instantiable)))))
            return Ternary::False;
    }

    // Compares type arguments by the variances of the parameters. No answer: compare the structures.
    const auto relateVariances = [&](const TypeVec& sourceTypeArguments,
                                     const TypeVec& targetTypeArguments,
                                     const PoolVector<std::uint32_t>& variances, Ternary& answer) {
        answer = typeArgumentsRelatedTo(sourceTypeArguments, targetTypeArguments, variances,
                                        reportErrors, intersectionState);
        if (answer != Ternary::False)
            return true;
        if (std::any_of(variances.begin(), variances.end(), [](std::uint32_t v) {
                return (v & VarianceFlags::AllowsStructuralFallback) != 0;
            })) {
            // The markers said nothing sure about some parameter, so that the structure may fit all the same.
            originalErrorInfo = nullptr;
            error_ = saveErrorInfo;
            return false;
        }
        // "void" as a covariant argument: a function that returns a value fits one that returns void.
        bool allowStructuralFallback = false;
        for (std::size_t i = 0; i < variances.size() && i < targetTypeArguments.size(); ++i)
            if ((variances[i] & VarianceFlags::VarianceMask) == VarianceFlags::Covariant &&
                (targetTypeArguments[i]->flags & TypeFlags::Void))
                allowStructuralFallback = true;
        varianceCheckFailed = !allowStructuralFallback;
        if (!variances.empty() && !allowStructuralFallback) {
            // The result is known. Only where a parameter is invariant the structure is compared for its error: it shows
            // which member makes it so.
            if (!(reportErrors &&
                  std::any_of(variances.begin(), variances.end(), [](std::uint32_t v) {
                      return (v & VarianceFlags::VarianceMask) == VarianceFlags::Invariant;
                  }))) {
                answer = Ternary::False;
                return true;
            }
            originalErrorInfo = error_.chain;
            error_ = saveErrorInfo;
        }
        return false;
    };

    // Two instantiations of one type alias. Only for types whose alias says something about their structure.
    if ((sourceFlags & (TypeFlags::Object | TypeFlags::Conditional)) && source->aliasSymbol &&
        source->aliasTypeArguments && source->aliasSymbol == target->aliasSymbol &&
        !(c.isMarkerType(source) || c.isMarkerType(target))) {
        const PoolVector<std::uint32_t>& variances = c.getAliasVariances(source->aliasSymbol);
        // None yet: this is a comparison that the computation of these variances makes.
        if (variances.empty())
            return Ternary::Unknown;
        const TypeVec* params = c.getSymbolLinks(source->aliasSymbol).extra().typeParameters;
        const int minParams = c.getMinTypeArgumentCount(params);
        const bool inJs = isInJSFile(source->aliasSymbol->valueDeclaration);
        const TypeVec* sourceTypes =
            c.fillMissingTypeArguments(source->aliasTypeArguments, params, minParams, inJs);
        const TypeVec* targetTypes =
            c.fillMissingTypeArguments(target->aliasTypeArguments, params, minParams, inJs);
        Ternary answer;
        if (sourceTypes && targetTypes &&
            relateVariances(*sourceTypes, *targetTypes, variances, answer))
            return answer;
    }

    // [...U] fits T when U does, U fits readonly [...T], and [...T] too when U is a mutable array or tuple.
    if (isSingleElementGenericTupleType(c, source) &&
        !static_cast<TupleType*>(c.getTargetOfReference(source))->readonly &&
        holds(isRelatedTo(c.getTypeArguments(source)[0], target, RecursionFlags::Source)))
        return result;
    if (isSingleElementGenericTupleType(c, target)) {
        Type* sourceConstraint = c.getBaseConstraintOfType(source);
        if ((static_cast<TupleType*>(c.getTargetOfReference(target))->readonly ||
             c.isMutableArrayOrTuple(sourceConstraint ? sourceConstraint : source)) &&
            holds(isRelatedTo(source, c.getTypeArguments(target)[0], RecursionFlags::Target)))
            return result;
    }

    if (targetFlags & TypeFlags::TypeParameter) {
        // { [P in Q]: X } fits T when keyof T fits Q and X fits T[Q].
        if (isMapped(source) && !static_cast<MappedType*>(source)->declaration->expression) {
            auto* mapped = static_cast<MappedType*>(source);
            if (isRelatedTo(c.getIndexType(target), c.getConstraintTypeFromMappedType(mapped)) !=
                    Ternary::False &&
                !(c.getMappedTypeModifiers(mapped) & MappedTypeModifiers::IncludeOptional)) {
                Type* templateType = c.getTemplateTypeFromMappedType(mapped);
                Type* indexedAccessType =
                    c.getIndexedAccessType(target, c.getTypeParameterFromMappedType(mapped));
                if (holds(isRelatedTo(templateType, indexedAccessType, RecursionFlags::Both,
                                      reportErrors)))
                    return result;
            }
        }
        if (comparable_ && (sourceFlags & TypeFlags::TypeParameter)) {
            // Two type parameters are comparable only when one extends the other.
            Type* constraint = c.getConstraintOfTypeParameter(source);
            while (constraint && c.someType(constraint, [](Type* t) {
                return (t->flags & TypeFlags::TypeParameter) != 0;
            })) {
                if (holds(isRelatedTo(constraint, target, RecursionFlags::Source)))
                    return result;
                constraint = (constraint->flags & TypeFlags::TypeParameter)
                                 ? c.getConstraintOfTypeParameter(constraint)
                                 : nullptr;
            }
            return Ternary::False;
        }
    } else if (targetFlags & TypeFlags::Index) {
        Type* targetType = static_cast<IndexType*>(target)->type;
        // keyof S fits keyof T when T fits S.
        if ((sourceFlags & TypeFlags::Index) &&
            holds(isRelatedTo(targetType, static_cast<IndexType*>(source)->type)))
            return result;
        if (c.isTupleType(targetType)) {
            // A tuple with elements that are not known yet has some keys that are.
            if (holds(isRelatedTo(source, getKnownKeysOfTupleType(c, targetType),
                                  RecursionFlags::Target, reportErrors)))
                return result;
        } else if (Type* constraint = c.getSimplifiedTypeOrConstraint(targetType)) {
            // Only a sure answer counts: "keyof" of a recursive constraint would hold by assumption alone.
            const std::uint32_t indexFlags =
                static_cast<IndexType*>(target)->indexFlags | IndexFlags::NoReducibleCheck;
            if (isRelatedTo(source, c.getIndexType(constraint, indexFlags), RecursionFlags::Target,
                            reportErrors) == Ternary::True)
                return Ternary::True;
        } else if (c.isGenericMappedType(targetType)) {
            auto* mapped = static_cast<MappedType*>(targetType);
            Type* nameType = c.getNameTypeFromMappedType(mapped);
            Type* targetKeys;
            if (nameType && c.isMappedTypeWithKeyofConstraintDeclaration(mapped))
                // The keys that are known already, and the ones that are not.
                targetKeys =
                    c.getUnionType({getApparentMappedTypeKeys(c, nameType, mapped), nameType});
            else
                targetKeys = nameType ? nameType : c.getConstraintTypeFromMappedType(mapped);
            if (isRelatedTo(source, targetKeys, RecursionFlags::Target, reportErrors) ==
                Ternary::True)
                return Ternary::True;
        }
    } else if (targetFlags & TypeFlags::IndexedAccess) {
        auto* access = static_cast<IndexedAccessType*>(target);
        if (sourceFlags & TypeFlags::IndexedAccess) {
            // S[K] fits T[J] when S fits T and K fits J.
            auto* sourceAccess = static_cast<IndexedAccessType*>(source);
            if (holds(isRelatedTo(sourceAccess->objectType, access->objectType,
                                  RecursionFlags::Both, reportErrors)))
                result &= isRelatedTo(sourceAccess->indexType, access->indexType,
                                      RecursionFlags::Both, reportErrors);
            if (result != Ternary::False)
                return result;
            if (reportErrors)
                originalErrorInfo = error_.chain;
        }
        // S fits T[K] when it fits what the constraint of T[K] lets one write.
        if (assignable_ || comparable_) {
            Type* baseObjectType = c.getBaseConstraintOfType(access->objectType);
            if (!baseObjectType)
                baseObjectType = access->objectType;
            Type* baseIndexType = c.getBaseConstraintOfType(access->indexType);
            if (!baseIndexType)
                baseIndexType = access->indexType;
            if (!c.isGenericObjectType(baseObjectType) && !c.isGenericIndexType(baseIndexType)) {
                const std::uint32_t accessFlags =
                    AccessFlags::Writing | (baseObjectType != access->objectType
                                                ? std::uint32_t(AccessFlags::NoIndexSignatures)
                                                : 0u);
                if (Type* constraint = c.getIndexedAccessTypeOrUndefined(
                        baseObjectType, baseIndexType, accessFlags)) {
                    if (reportErrors && originalErrorInfo)
                        error_ = saveErrorInfo;
                    if (holds(isRelatedTo(source, constraint, RecursionFlags::Target, reportErrors,
                                          nullptr, intersectionState)))
                        return result;
                    // The shorter one of the two explanations is the better one.
                    if (reportErrors && originalErrorInfo && error_.chain) {
                        const auto length = [](const ErrorChain* chain) {
                            std::size_t n = 0;
                            for (; chain; chain = chain->next)
                                ++n;
                            return n;
                        };
                        if (length(originalErrorInfo) <= length(error_.chain))
                            error_.chain = originalErrorInfo;
                    }
                }
            }
        }
        if (reportErrors)
            originalErrorInfo = nullptr;
    } else if (c.isGenericMappedType(target) && !identity_) {
        // S fits { [P in Q]: T } when Q fits keyof S and S[Q] fits T.
        auto* mapped = static_cast<MappedType*>(target);
        const bool keysRemapped = mapped->declaration->expression != nullptr;
        Type* templateType = c.getTemplateTypeFromMappedType(mapped);
        const std::uint32_t modifiers = c.getMappedTypeModifiers(mapped);
        if (!(modifiers & MappedTypeModifiers::ExcludeOptional)) {
            // S fits { [P in Q]: S[P] }.
            if (!keysRemapped && (templateType->flags & TypeFlags::IndexedAccess) &&
                static_cast<IndexedAccessType*>(templateType)->objectType == source &&
                static_cast<IndexedAccessType*>(templateType)->indexType ==
                    c.getTypeParameterFromMappedType(mapped))
                return Ternary::True;
            if (!c.isGenericMappedType(source)) {
                Type* targetKeys = keysRemapped ? c.getNameTypeFromMappedType(mapped)
                                                : c.getConstraintTypeFromMappedType(mapped);
                Type* sourceKeys = c.getIndexType(source, IndexFlags::NoIndexSignatures);
                // Of optional properties, only the ones the source may have need to fit.
                Type* filteredByApplicability =
                    (modifiers & MappedTypeModifiers::IncludeOptional)
                        ? c.getIntersectionType({targetKeys, sourceKeys})
                        : nullptr;
                if (filteredByApplicability
                        ? !(filteredByApplicability->flags & TypeFlags::Never)
                        : isRelatedTo(targetKeys, sourceKeys) != Ternary::False) {
                    Type* typeParameter = c.getTypeParameterFromMappedType(mapped);
                    // When T is Obj[P], S is compared with Obj, which gives better errors than S[P] with Obj[P].
                    Type* nonNullComponent =
                        c.extractTypesOfKind(templateType, ~std::uint32_t(TypeFlags::Nullable));
                    if (!keysRemapped && (nonNullComponent->flags & TypeFlags::IndexedAccess) &&
                        static_cast<IndexedAccessType*>(nonNullComponent)->indexType ==
                            typeParameter) {
                        if (holds(isRelatedTo(
                                source,
                                static_cast<IndexedAccessType*>(nonNullComponent)->objectType,
                                RecursionFlags::Target, reportErrors)))
                            return result;
                    } else {
                        Type* indexingType =
                            keysRemapped
                                ? (filteredByApplicability ? filteredByApplicability : targetKeys)
                            : filteredByApplicability
                                ? c.getIntersectionType({filteredByApplicability, typeParameter})
                                : typeParameter;
                        Type* indexedAccessType = c.getIndexedAccessType(source, indexingType);
                        if (holds(isRelatedTo(indexedAccessType, templateType, RecursionFlags::Both,
                                              reportErrors)))
                            return result;
                    }
                }
                originalErrorInfo = error_.chain;
                error_ = saveErrorInfo;
            }
        }
    } else if (targetFlags & TypeFlags::Conditional) {
        // One conditional type nested ten times over: assume that it grows without end.
        if (c.isDeeplyNestedType(target, targetStack_, int(targetStack_.size()), 10))
            return Ternary::Maybe;
        auto* conditional = static_cast<ConditionalType*>(target);
        // S fits "T extends U ? X : Y" when it fits both X and Y. Not with "infer", not where X or Y depend on the member of
        // T that is looked at, and not for two instantiations of one conditional type.
        if (!conditional->root->inferTypeParameters &&
            !isDistributionDependent(c, conditional->root) &&
            !((sourceFlags & TypeFlags::Conditional) &&
              static_cast<ConditionalType*>(source)->root == conditional->root)) {
            // The condition may be decided, and only its distribution deferred.
            const bool skipTrue =
                !c.isTypeAssignableTo(c.getPermissiveInstantiation(conditional->checkType),
                                      c.getPermissiveInstantiation(conditional->extendsType));
            const bool skipFalse =
                !skipTrue &&
                c.isTypeAssignableTo(c.getRestrictiveInstantiation(conditional->checkType),
                                     c.getRestrictiveInstantiation(conditional->extendsType));
            if (holds(skipTrue ? Ternary::True
                               : isRelatedTo(source, c.getTrueTypeFromConditionalType(conditional),
                                             RecursionFlags::Target, false, nullptr,
                                             intersectionState))) {
                result &=
                    skipFalse
                        ? Ternary::True
                        : isRelatedTo(source, c.getFalseTypeFromConditionalType(conditional),
                                      RecursionFlags::Target, false, nullptr, intersectionState);
                if (result != Ternary::False)
                    return result;
            }
        }
    } else if (targetFlags & TypeFlags::TemplateLiteral) {
        auto* targetTemplate = static_cast<TemplateLiteralType*>(target);
        if (sourceFlags & TypeFlags::TemplateLiteral) {
            if (comparable_)
                return templateLiteralTypesDefinitelyUnrelated(
                           static_cast<TemplateLiteralType*>(source), targetTemplate)
                           ? Ternary::False
                           : Ternary::True;
            // A placeholder says nothing sure about the variance of the type parameter in it.
            c.instantiateType(source, c.reportUnreliableMapper);
        }
        // (By this relation, so that a type that contains itself is found.)
        if (c.isTypeMatchedByTemplateLiteralType(source, targetTemplate, [this](Type* s, Type* t, bool reportErrors) {
                return isRelatedTo(s, t, RecursionFlags::Both, reportErrors);
            }))
            return Ternary::True;
    } else if (targetFlags & TypeFlags::StringMapping) {
        if (!(sourceFlags & TypeFlags::StringMapping) && c.isMemberOfStringMapping(source, target))
            return Ternary::True;
    }

    if (sourceFlags & TypeFlags::TypeVariable) {
        // Two accesses S[K] and T[J] were compared above.
        if (!((sourceFlags & TypeFlags::IndexedAccess) &&
              (targetFlags & TypeFlags::IndexedAccess))) {
            Type* constraint = c.getConstraintOfType(source);
            if (!constraint)
                constraint = c.unknownType;
            if (holds(isRelatedTo(constraint, target, RecursionFlags::Source, false, nullptr,
                                  intersectionState)))
                return result;
            // Once more with "this" in the constraint being the type itself.
            if (holds(isRelatedTo(c.getTypeWithThisArgument(constraint, source), target,
                                  RecursionFlags::Source,
                                  reportErrors && constraint != c.unknownType &&
                                      !(targetFlags & sourceFlags & TypeFlags::TypeParameter),
                                  nullptr, intersectionState)))
                return result;
            if (isMappedTypeGenericIndexedAccess(c, source)) {
                // { [P in K]: E }[X]: above, E was looked at with X for P. Now with the constraint of X.
                auto* access = static_cast<IndexedAccessType*>(source);
                if (Type* indexConstraint = c.getConstraintOfType(access->indexType))
                    if (holds(
                            isRelatedTo(c.getIndexedAccessType(access->objectType, indexConstraint),
                                        target, RecursionFlags::Source, reportErrors)))
                        return result;
            }
        }
    } else if (sourceFlags & TypeFlags::Index) {
        auto* index = static_cast<IndexType*>(source);
        const bool isDeferredMappedIndex =
            isMapped(index->type) && c.shouldDeferIndexType(index->type, index->indexFlags);
        if (holds(isRelatedTo(c.stringNumberSymbolType, target, RecursionFlags::Source,
                              reportErrors && !isDeferredMappedIndex)))
            return result;
        if (isDeferredMappedIndex) {
            // Here the names that are not known yet are left out: they are made from a type parameter of the mapped type
            // that nothing outside of it fits.
            auto* mapped = static_cast<MappedType*>(index->type);
            Type* nameType = c.getNameTypeFromMappedType(mapped);
            Type* sourceMappedKeys =
                nameType && c.isMappedTypeWithKeyofConstraintDeclaration(mapped)
                    ? getApparentMappedTypeKeys(c, nameType, mapped)
                : nameType ? nameType
                           : c.getConstraintTypeFromMappedType(mapped);
            if (holds(isRelatedTo(sourceMappedKeys, target, RecursionFlags::Source, reportErrors)))
                return result;
        }
    } else if ((sourceFlags & TypeFlags::TemplateLiteral) && !(targetFlags & TypeFlags::Object)) {
        if (!(targetFlags & TypeFlags::TemplateLiteral)) {
            Type* constraint = c.getBaseConstraintOfType(source);
            if (constraint && constraint != source &&
                holds(isRelatedTo(constraint, target, RecursionFlags::Source, reportErrors)))
                return result;
        }
    } else if (sourceFlags & TypeFlags::StringMapping) {
        if (targetFlags & TypeFlags::StringMapping) {
            if (source->symbol != target->symbol)
                return Ternary::False;
            if (holds(isRelatedTo(static_cast<StringMappingType*>(source)->type,
                                  static_cast<StringMappingType*>(target)->type,
                                  RecursionFlags::Both, reportErrors)))
                return result;
        } else {
            Type* constraint = c.getBaseConstraintOfType(source);
            if (constraint &&
                holds(isRelatedTo(constraint, target, RecursionFlags::Source, reportErrors)))
                return result;
        }
    } else if (sourceFlags & TypeFlags::Conditional) {
        if (c.isDeeplyNestedType(source, sourceStack_, int(sourceStack_.size()), 10))
            return Ternary::Maybe;
        auto* conditional = static_cast<ConditionalType*>(source);
        if (targetFlags & TypeFlags::Conditional) {
            // "T1 extends U1 ? X1 : Y1" fits "T2 extends U2 ? X2 : Y2" when U1 and U2 are identical, T1 and T2 are related, and
            // the branches fit. Both are compared in the form that is not distributed.
            auto* sourceConditional = c.getNonDistributedConditionalType(conditional);
            auto* targetConditional =
                c.getNonDistributedConditionalType(static_cast<ConditionalType*>(target));
            Type* sourceExtends = sourceConditional->extendsType;
            TypeMapper* mapper = nullptr;
            if (const TypeVec* sourceParams = sourceConditional->root->inferTypeParameters) {
                // The names of the "infer" types do not matter: take what they are in the target.
                InferenceContext* context = c.createInferenceContext(
                    *sourceParams, nullptr, InferenceFlags::None,
                    [this, intersectionState](Type* s, Type* t, bool report) {
                        return isRelatedTo(s, t, RecursionFlags::Both, report, nullptr,
                                           intersectionState);
                    });
                c.inferTypes(context->inferences, targetConditional->extendsType, sourceExtends,
                             InferencePriority::NoConstraints | InferencePriority::AlwaysStrict);
                sourceExtends = c.instantiateType(sourceExtends, context->mapper);
                mapper = context->mapper;
            }
            if (c.isTypeIdenticalTo(sourceExtends, targetConditional->extendsType) &&
                (isRelatedTo(sourceConditional->checkType, targetConditional->checkType) !=
                     Ternary::False ||
                 isRelatedTo(targetConditional->checkType, sourceConditional->checkType) !=
                     Ternary::False)) {
                Type* trueType = c.getTrueTypeFromConditionalType(sourceConditional);
                if (mapper)
                    trueType = c.instantiateType(trueType, mapper);
                if (holds(isRelatedTo(trueType, c.getTrueTypeFromConditionalType(targetConditional),
                                      RecursionFlags::Both, reportErrors)))
                    result &= isRelatedTo(c.getFalseTypeFromConditionalType(sourceConditional),
                                          c.getFalseTypeFromConditionalType(targetConditional),
                                          RecursionFlags::Both, reportErrors);
                if (result != Ternary::False)
                    return result;
            }
        }
        // A conditional type fits what both its branches fit.
        if (Type* defaultConstraint = c.getDefaultConstraintOfConditionalType(conditional))
            if (holds(isRelatedTo(defaultConstraint, target, RecursionFlags::Source, reportErrors)))
                return result;
        // The constraint of its check type may decide it. That is too rough for a target that is conditional too.
        Type* distributiveConstraint =
            !(targetFlags & TypeFlags::Conditional) && c.hasNonCircularConstraint(source)
                ? c.getConstraintOfDistributiveConditionalType(conditional)
                : nullptr;
        if (distributiveConstraint) {
            error_ = saveErrorInfo;
            if (holds(isRelatedTo(distributiveConstraint, target, RecursionFlags::Source,
                                  reportErrors)))
                return result;
        }
    } else {
        // An empty object fits every mapped type with "?".
        if (!subtype_ && !strictSubtype_ && isPartialMappedType(c, target) &&
            c.isEmptyObjectType(source))
            return Ternary::True;
        if (c.isGenericMappedType(target)) {
            if (c.isGenericMappedType(source) &&
                holds(mappedTypeRelatedTo(static_cast<MappedType*>(source),
                                          static_cast<MappedType*>(target), reportErrors)))
                return result;
            return Ternary::False;
        }
        const bool sourceIsPrimitive = (sourceFlags & TypeFlags::Primitive) != 0;
        if (!identity_)
            source = c.getApparentType(source);
        else if (c.isGenericMappedType(source))
            return Ternary::False;
        const auto isTupleThatFits = [&](Type* t) {
            return c.isTupleType(t) &&
                   !static_cast<TupleType*>(c.getTargetOfReference(t))->readonly;
        };
        if (isReference(source) && isReference(target) &&
            c.getTargetOfReference(source) == c.getTargetOfReference(target) &&
            !c.isTupleType(source) && !(c.isMarkerType(source) || c.isMarkerType(target))) {
            // [] has an element type that is no "never" without strictNullChecks, and still fits every array.
            if (isEmptyArrayLiteralType(c, source))
                return Ternary::True;
            // Two references to one generic type: compare the type arguments by the variances.
            const PoolVector<std::uint32_t>& variances =
                c.getVariances(c.getTargetOfReference(source));
            // None yet: this is a comparison that the computation of these variances makes.
            if (variances.empty())
                return Ternary::Unknown;
            Ternary answer;
            if (relateVariances(c.getTypeArguments(source), c.getTypeArguments(target), variances,
                                answer))
                return answer;
        } else if (c.isReadonlyArrayType(target)
                       ? c.everyType(source, [&](Type* t) { return c.isArrayOrTupleType(t); })
                       : c.isArrayType(target) && c.everyType(source, isTupleThatFits)) {
            if (identity_)
                return Ternary::False;
            Type* sourceElement = c.getIndexTypeOfType(source, c.numberType);
            Type* targetElement = c.getIndexTypeOfType(target, c.numberType);
            return isRelatedTo(sourceElement ? sourceElement : c.anyType,
                               targetElement ? targetElement : c.anyType, RecursionFlags::Both,
                               reportErrors);
        } else if (c.isGenericTupleType(source) && c.isTupleType(target) &&
                   !c.isGenericTupleType(target)) {
            Type* constraint = c.getBaseConstraintOrType(source);
            if (constraint != source)
                return isRelatedTo(constraint, target, RecursionFlags::Source, reportErrors);
        } else if ((subtype_ || strictSubtype_) && c.isEmptyObjectType(target) &&
                   (target->objectFlags & ObjectFlags::FreshLiteral) &&
                   !c.isEmptyObjectType(source)) {
            // A fresh {} has no other properties: nothing else is a subtype of it.
            return Ternary::False;
        }
        // The structures.
        if ((source->flags & (TypeFlags::Object | TypeFlags::Intersection)) &&
            (target->flags & TypeFlags::Object)) {
            // An error that was found above explains more than one in the structure.
            const bool reportStructuralErrors =
                reportErrors && error_.chain == saveErrorInfo.chain && !sourceIsPrimitive;
            result = propertiesRelatedTo(source, target, reportStructuralErrors, nullptr, false,
                                         intersectionState);
            if (result != Ternary::False)
                result &= signaturesRelatedTo(source, target, SignatureKind::Call,
                                              reportStructuralErrors, intersectionState);
            if (result != Ternary::False)
                result &= signaturesRelatedTo(source, target, SignatureKind::Construct,
                                              reportStructuralErrors, intersectionState);
            if (result != Ternary::False)
                result &= indexSignaturesRelatedTo(source, target, sourceIsPrimitive,
                                                   reportStructuralErrors, intersectionState);
            if (result != Ternary::False) {
                if (!varianceCheckFailed)
                    return result;
                // The variances say no, and the structure has nothing to explain it: the error is the one of the variances.
                if (originalErrorInfo)
                    error_.chain = originalErrorInfo;
                else if (!error_.chain)
                    error_.chain = saveErrorInfo.chain;
            }
        }
        // { a: 0 | 1 } fits { a: 0 } | { a: 1 } when each of its values has a member that it fits.
        if ((source->flags & (TypeFlags::Object | TypeFlags::Intersection)) &&
            (target->flags & TypeFlags::Union)) {
            Type* objectOnlyTarget = c.extractTypesOfKind(
                target, TypeFlags::Object | TypeFlags::Intersection | TypeFlags::Substitution);
            if (objectOnlyTarget->flags & TypeFlags::Union)
                if (holds(typeRelatedToDiscriminatedType(
                        source, static_cast<UnionType*>(objectOnlyTarget))))
                    return result;
        }
    }
    return Ternary::False;
}

/// { [P in S]: X } fits { [P in T]: Y } when T fits S, X fits Y and the modifiers agree.
Ternary Relater::mappedTypeRelatedTo(MappedType* source, MappedType* target, bool reportErrors)
{
    const bool modifiersRelated =
        comparable_ ||
        (identity_ ? c.getMappedTypeModifiers(source) == c.getMappedTypeModifiers(target)
                   : c.getCombinedMappedTypeOptionality(source) <=
                         c.getCombinedMappedTypeOptionality(target));
    if (!modifiersRelated)
        return Ternary::False;
    Type* targetConstraint = c.getConstraintTypeFromMappedType(target);
    Type* sourceConstraint = c.instantiateType(c.getConstraintTypeFromMappedType(source),
                                               c.getCombinedMappedTypeOptionality(source) < 0
                                                   ? c.reportUnmeasurableMapper
                                                   : c.reportUnreliableMapper);
    const Ternary result =
        isRelatedTo(targetConstraint, sourceConstraint, RecursionFlags::Both, reportErrors);
    if (result == Ternary::False)
        return result;
    TypeMapper* mapper = c.makeUnaryTypeMapper(c.getTypeParameterFromMappedType(source),
                                               c.getTypeParameterFromMappedType(target));
    const auto nameTypeOf = [&](MappedType* type) {
        Type* nameType = c.getNameTypeFromMappedType(type);
        return nameType ? c.instantiateType(nameType, mapper) : nullptr;
    };
    if (nameTypeOf(source) != nameTypeOf(target))
        return Ternary::False;
    return result & isRelatedTo(c.instantiateType(c.getTemplateTypeFromMappedType(source), mapper),
                                c.getTemplateTypeFromMappedType(target), RecursionFlags::Both,
                                reportErrors);
}

/// For each combination of the values that the discriminant properties of the source can have, some member of the target must
/// fit; then the other properties must fit all the members that were found.
Ternary Relater::typeRelatedToDiscriminatedType(Type* source, UnionType* target)
{
    const SymbolVec sourcePropertiesFiltered =
        c.findDiscriminantProperties(c.getPropertiesOfType(source), target);
    if (sourcePropertiesFiltered.empty())
        return Ternary::False;
    // More combinations than this take too long.
    std::size_t numCombinations = 1;
    for (Symbol* sourceProperty : sourcePropertiesFiltered) {
        numCombinations *= std::size_t(c.countTypes(c.getNonMissingTypeOfSymbol(sourceProperty)));
        if (numCombinations > 25)
            return Ternary::False;
    }
    std::vector<TypeVec> sourceDiscriminantTypes;
    NameSet excludedProperties;
    for (Symbol* sourceProperty : sourcePropertiesFiltered) {
        Type* type = c.getNonMissingTypeOfSymbol(sourceProperty);
        sourceDiscriminantTypes.push_back((type->flags & TypeFlags::Union)
                                              ? static_cast<UnionType*>(type)->types
                                              : TypeVec{type});
        excludedProperties.push_back(sourceProperty->escapedName);
    }
    TypeVec matchingTypes;
    for (std::size_t n = 0; n < numCombinations; ++n) {
        TypeVec combination(sourceDiscriminantTypes.size());
        std::size_t rest = n;
        for (std::size_t i = combination.size(); i-- > 0;) {
            combination[i] = sourceDiscriminantTypes[i][rest % sourceDiscriminantTypes[i].size()];
            rest /= sourceDiscriminantTypes[i].size();
        }
        bool hasMatch = false;
        for (Type* type : target->types) {
            bool fits = true;
            for (std::size_t i = 0; i < combination.size() && fits; ++i) {
                Symbol* sourceProperty = sourcePropertiesFiltered[i];
                Symbol* targetProperty = c.getPropertyOfType(type, sourceProperty->escapedName);
                if (!targetProperty)
                    fits = false;
                else if (sourceProperty != targetProperty)
                    fits =
                        propertyRelatedTo(
                            source, target, sourceProperty, targetProperty,
                            [&](Symbol*) { return combination[i]; }, false, IntersectionState::None,
                            c.strictNullChecks || comparable_) != Ternary::False;
            }
            if (!fits)
                continue;
            if (!contains(matchingTypes, type))
                matchingTypes.push_back(type);
            hasMatch = true;
        }
        if (!hasMatch)
            return Ternary::False;
    }
    Ternary result = Ternary::True;
    for (Type* type : matchingTypes) {
        result &= propertiesRelatedTo(source, type, false, &excludedProperties, false,
                                      IntersectionState::None);
        if (result != Ternary::False)
            result &= signaturesRelatedTo(source, type, SignatureKind::Call, false,
                                          IntersectionState::None);
        if (result != Ternary::False)
            result &= signaturesRelatedTo(source, type, SignatureKind::Construct, false,
                                          IntersectionState::None);
        // The index signature of a tuple holds the types of the excluded properties too: its elements were compared.
        if (result != Ternary::False && !(c.isTupleType(source) && c.isTupleType(type)))
            result &= indexSignaturesRelatedTo(source, type, false, false, IntersectionState::None);
        if (result == Ternary::False)
            return result;
    }
    return result;
}

// ---- properties ----

Ternary Relater::propertyRelatedTo(Type* source, Type* target, Symbol* sourceProp,
                                   Symbol* targetProp,
                                   FunctionRef<Type*(Symbol*)> getTypeOfSourceProperty,
                                   bool reportErrors, unsigned intersectionState, bool skipOptional)
{
    const std::uint32_t sourcePropFlags = c.getDeclarationModifierFlagsFromSymbol(sourceProp);
    const std::uint32_t targetPropFlags = c.getDeclarationModifierFlagsFromSymbol(targetProp);
    if ((sourcePropFlags | targetPropFlags) & ModifierFlags::Private) {
        if (sourceProp->valueDeclaration != targetProp->valueDeclaration) {
            if (reportErrors) {
                if (sourcePropFlags & targetPropFlags & ModifierFlags::Private) {
                    reportError(D::Types_have_separate_declarations_of_a_private_property_0,
                                {c.symbolToString(targetProp)});
                } else {
                    const bool inSource = (sourcePropFlags & ModifierFlags::Private) != 0;
                    reportError(
                        D::Property_0_is_private_in_type_1_but_not_in_type_2,
                        {c.symbolToString(targetProp), c.typeToString(inSource ? source : target),
                         c.typeToString(inSource ? target : source)});
                }
            }
            return Ternary::False;
        }
    } else if (targetPropFlags & ModifierFlags::Protected) {
        if (!isValidOverrideOf(c, sourceProp, targetProp)) {
            if (reportErrors) {
                Type* sourceClass = getDeclaringClass(c, sourceProp);
                Type* targetClass = getDeclaringClass(c, targetProp);
                reportError(D::Property_0_is_protected_but_type_1_is_not_a_class_derived_from_2,
                            {c.symbolToString(targetProp),
                             c.typeToString(sourceClass ? sourceClass : source),
                             c.typeToString(targetClass ? targetClass : target)});
            }
            return Ternary::False;
        }
    } else if (sourcePropFlags & ModifierFlags::Protected) {
        if (reportErrors)
            reportError(
                D::Property_0_is_protected_in_type_1_but_public_in_type_2,
                {c.symbolToString(targetProp), c.typeToString(source), c.typeToString(target)});
        return Ternary::False;
    }
    // { readonly a } is no strict subtype of { a }, so that of the two the second one is left of a union.
    if (strictSubtype_ && c.isReadonlySymbol(sourceProp) && !c.isReadonlySymbol(targetProp))
        return Ternary::False;
    // A property that some members of a target union do not have may be undefined.
    const bool targetIsOptional =
        c.strictNullChecks && (targetProp->checkFlags & CheckFlags::Partial);
    Type* effectiveTarget =
        c.addOptionality(c.getNonMissingTypeOfSymbol(targetProp), false, targetIsOptional);
    Ternary related = Ternary::True;
    if (!(effectiveTarget->flags & (strictSubtype_ ? std::uint32_t(TypeFlags::Any)
                                                   : std::uint32_t(TypeFlags::AnyOrUnknown))))
        related = isRelatedTo(getTypeOfSourceProperty(sourceProp), effectiveTarget,
                              RecursionFlags::Both, reportErrors, nullptr, intersectionState);
    if (related == Ternary::False) {
        if (reportErrors)
            reportError(D::Types_of_property_0_are_incompatible, {c.symbolToString(targetProp)});
        return Ternary::False;
    }
    // A property that must be there may not be optional in the source.
    if (!skipOptional && (sourceProp->flags & SymbolFlags::Optional) &&
        (targetProp->flags & SymbolFlags::ClassMember) &&
        !(targetProp->flags & SymbolFlags::Optional)) {
        if (reportErrors)
            reportError(
                D::Property_0_is_optional_in_type_1_but_required_in_type_2,
                {c.symbolToString(targetProp), c.typeToString(source), c.typeToString(target)});
        return Ternary::False;
    }
    return related;
}

/// A type with signatures and no properties of its own is a function: a missing property is not what is wrong with it.
bool Relater::shouldReportUnmatchedPropertyError(Type* source, Type* target)
{
    const bool calls = !c.getSignaturesOfStructuredType(source, SignatureKind::Call).empty();
    const bool constructs =
        !c.getSignaturesOfStructuredType(source, SignatureKind::Construct).empty();
    if ((calls || constructs) && c.getPropertiesOfObjectType(source).empty())
        return (calls && !c.getSignaturesOfType(target, SignatureKind::Call).empty()) ||
               (constructs && !c.getSignaturesOfType(target, SignatureKind::Construct).empty());
    return true;
}

Ternary Relater::tupleElementsRelatedTo(Type* source, Type* target, bool reportErrors,
                                        const NameSet* excludedProperties,
                                        unsigned intersectionState)
{
    auto* targetTuple = static_cast<TupleType*>(c.getTargetOfReference(target));
    auto* sourceTuple =
        c.isTupleType(source) ? static_cast<TupleType*>(c.getTargetOfReference(source)) : nullptr;
    if (!targetTuple->readonly &&
        (sourceTuple ? sourceTuple->readonly : c.isReadonlyArrayType(source)))
        return Ternary::False;
    const auto fail = [&](const Message& message, MessageArgs args) {
        if (reportErrors)
            reportError(message, std::move(args));
        return Ternary::False;
    };
    const int sourceArity = c.getTypeReferenceArity(source);
    const int targetArity = c.getTypeReferenceArity(target);
    const bool sourceHasRest = !sourceTuple || (sourceTuple->combinedFlags & ElementFlags::Rest);
    const bool targetHasRestElement = (targetTuple->combinedFlags & ElementFlags::Rest) != 0;
    const bool targetHasVariableElement = (targetTuple->combinedFlags & ElementFlags::Variable) != 0;
    const int sourceMinLength = sourceTuple ? int(sourceTuple->minLength) : 0;
    const int targetMinLength = int(targetTuple->minLength);
    if (!sourceHasRest && sourceArity < targetMinLength)
        return fail(D::Source_has_0_element_s_but_target_requires_1,
                    {sourceArity, targetMinLength});
    if (!targetHasVariableElement && targetArity < sourceMinLength)
        return fail(D::Source_has_0_element_s_but_target_allows_only_1,
                    {sourceMinLength, targetArity});
    if (!targetHasVariableElement && (sourceHasRest || targetArity < sourceArity)) {
        if (sourceMinLength < targetMinLength)
            return fail(D::Target_requires_0_element_s_but_source_may_have_fewer,
                        {targetMinLength});
        return fail(D::Target_allows_only_0_element_s_but_source_may_have_more, {targetArity});
    }
    const TypeVec sourceTypeArguments = c.getTypeArguments(source);
    const TypeVec targetTypeArguments = c.getTypeArguments(target);
    const int targetStartCount = c.getStartElementCount(targetTuple, ElementFlags::NonRest);
    const int targetEndCount = c.getEndElementCount(targetTuple, ElementFlags::NonRest);
    bool canExcludeDiscriminants = excludedProperties != nullptr;
    Ternary result = Ternary::True;
    for (int sourcePosition = 0; sourcePosition < sourceArity; ++sourcePosition) {
        const std::uint32_t sourceFlags =
            sourceTuple ? sourceTuple->elementFlags[std::size_t(sourcePosition)]
                        : std::uint32_t(ElementFlags::Rest);
        const int sourcePositionFromEnd = sourceArity - 1 - sourcePosition;
        // (A target with a variadic element and no rest element: how many it takes is not known.)
        if (!(targetHasRestElement && sourcePosition >= targetStartCount) && sourcePosition >= targetArity)
            return fail(D::Target_allows_only_0_element_s_but_source_may_have_more, {targetArity});
        const int targetPosition =
            targetHasRestElement && sourcePosition >= targetStartCount
                ? targetArity - 1 - std::min(sourcePositionFromEnd, targetEndCount)
                : sourcePosition;
        const std::uint32_t targetFlags = targetTuple->elementFlags[std::size_t(targetPosition)];
        if ((targetFlags & ElementFlags::Variadic) && !(sourceFlags & ElementFlags::Variadic))
            return fail(D::Source_provides_no_match_for_variadic_element_at_position_0_in_target,
                        {targetPosition});
        if ((sourceFlags & ElementFlags::Variadic) && !(targetFlags & ElementFlags::Variable))
            return fail(
                D::Variadic_element_at_position_0_in_source_does_not_match_element_at_position_1_in_target,
                {sourcePosition, targetPosition});
        if ((targetFlags & ElementFlags::Required) && !(sourceFlags & ElementFlags::Required))
            return fail(D::Source_provides_no_match_for_required_element_at_position_0_in_target,
                        {targetPosition});
        // After an element of unknown length a position is no property name any more.
        if (canExcludeDiscriminants) {
            if ((sourceFlags | targetFlags) & ElementFlags::Variable)
                canExcludeDiscriminants = false;
            else if (isExcluded(excludedProperties, intern(std::to_string(sourcePosition))))
                continue;
        }
        Type* sourceType =
            c.removeMissingType(sourceTypeArguments[std::size_t(sourcePosition)],
                                (sourceFlags & targetFlags & ElementFlags::Optional) != 0);
        Type* targetType = targetTypeArguments[std::size_t(targetPosition)];
        Type* targetCheckType =
            (sourceFlags & ElementFlags::Variadic) && (targetFlags & ElementFlags::Rest)
                ? c.createArrayType(targetType)
                : c.removeMissingType(targetType, (targetFlags & ElementFlags::Optional) != 0);
        const Ternary related = isRelatedTo(sourceType, targetCheckType, RecursionFlags::Both,
                                            reportErrors, nullptr, intersectionState);
        if (related == Ternary::False) {
            if (reportErrors && (targetArity > 1 || sourceArity > 1)) {
                const int lastRest = sourceArity - targetEndCount - 1;
                if (targetHasRestElement && sourcePosition >= targetStartCount &&
                    sourcePositionFromEnd >= targetEndCount && targetStartCount != lastRest)
                    reportError(
                        D::Type_at_positions_0_through_1_in_source_is_not_compatible_with_type_at_position_2_in_target,
                        {targetStartCount, lastRest, targetPosition});
                else
                    reportError(
                        D::Type_at_position_0_in_source_is_not_compatible_with_type_at_position_1_in_target,
                        {sourcePosition, targetPosition});
            }
            return Ternary::False;
        }
        result &= related;
    }
    return result;
}

Ternary Relater::propertiesRelatedTo(Type* source, Type* target, bool reportErrors,
                                     const NameSet* excludedProperties, bool optionalsOnly,
                                     unsigned intersectionState)
{
    if (identity_)
        return propertiesIdenticalTo(source, target, excludedProperties);
    if (c.isTupleType(target)) {
        if (c.isArrayOrTupleType(source))
            return tupleElementsRelatedTo(source, target, reportErrors, excludedProperties,
                                          intersectionState);
        if (static_cast<TupleType*>(c.getTargetOfReference(target))->combinedFlags &
            ElementFlags::Variable)
            return Ternary::False;
    }
    const bool requireOptionalProperties =
        (subtype_ || strictSubtype_) && !isObjectLiteralType(source) &&
        !isEmptyArrayLiteralType(c, source) && !c.isTupleType(source);
    if (Symbol* unmatchedProperty =
            c.getUnmatchedProperty(source, target, requireOptionalProperties, false)) {
        if (reportErrors && shouldReportUnmatchedPropertyError(source, target))
            reportUnmatchedProperty(source, target, unmatchedProperty, requireOptionalProperties);
        return Ternary::False;
    }
    if (isObjectLiteralType(target)) {
        for (Symbol* sourceProp : c.getPropertiesOfType(source)) {
            if (isExcluded(excludedProperties, sourceProp->escapedName) ||
                c.getPropertyOfObjectType(target, sourceProp->escapedName))
                continue;
            if (reportErrors)
                reportError(D::Property_0_does_not_exist_on_type_1,
                            {c.symbolToString(sourceProp), c.typeToString(target)});
            return Ternary::False;
        }
    }
    // Of two tuples, only the elements and "length" matter: the methods follow from them.
    const bool numericNamesOnly = c.isTupleType(source) && c.isTupleType(target);
    static const Atom lengthName = intern("length");
    Ternary result = Ternary::True;
    for (Symbol* targetProp : c.getPropertiesOfType(target)) {
        const Atom name = targetProp->escapedName;
        if (isExcluded(excludedProperties, name) || (targetProp->flags & SymbolFlags::Prototype) ||
            (numericNamesOnly && !isNumericLiteralName(str(name)) && name != lengthName) ||
            (optionalsOnly && !(targetProp->flags & SymbolFlags::Optional)))
            continue;
        Symbol* sourceProp = c.getPropertyOfType(source, name);
        if (!sourceProp || sourceProp == targetProp)
            continue;
        const Ternary related = propertyRelatedTo(
            source, target, sourceProp, targetProp,
            [&](Symbol* s) { return c.getNonMissingTypeOfSymbol(s); }, reportErrors,
            intersectionState, comparable_);
        if (related == Ternary::False)
            return Ternary::False;
        result &= related;
    }
    return result;
}

Ternary Relater::propertiesIdenticalTo(Type* source, Type* target,
                                       const NameSet* excludedProperties)
{
    if (!(source->flags & target->flags & TypeFlags::Object))
        return Ternary::False;
    const auto included = [&](Type* type) {
        SymbolVec properties;
        for (Symbol* p : c.getPropertiesOfObjectType(type))
            if (!isExcluded(excludedProperties, p->escapedName))
                properties.push_back(p);
        return properties;
    };
    const SymbolVec sourceProperties = included(source);
    if (sourceProperties.size() != included(target).size())
        return Ternary::False;
    Ternary result = Ternary::True;
    for (Symbol* sourceProp : sourceProperties) {
        Symbol* targetProp = c.getPropertyOfObjectType(target, sourceProp->escapedName);
        if (!targetProp)
            return Ternary::False;
        const Ternary related = c.compareProperties(
            sourceProp, targetProp, [&](Type* s, Type* t) { return isRelatedTo(s, t); });
        if (related == Ternary::False)
            return Ternary::False;
        result &= related;
    }
    return result;
}

// ---- signatures ----

Ternary Relater::signaturesRelatedTo(Type* source, Type* target, SignatureKind kind,
                                     bool reportErrors, unsigned intersectionState)
{
    if (identity_)
        return signaturesIdenticalTo(source, target, kind);
    // anyFunctionType is a subtype of every other function type.
    if (source == c.anyFunctionType)
        return Ternary::True;
    if (target == c.anyFunctionType)
        return Ternary::False;
    const SignatureVec& sourceSignatures = c.getSignaturesOfType(source, kind);
    const SignatureVec& targetSignatures = c.getSignaturesOfType(target, kind);
    if (kind == SignatureKind::Construct && !sourceSignatures.empty() &&
        !targetSignatures.empty()) {
        if ((sourceSignatures[0]->flags & SignatureFlags::Abstract) &&
            !(targetSignatures[0]->flags & SignatureFlags::Abstract)) {
            // "new" of an abstract class is an error wherever the class came from.
            if (reportErrors)
                reportError(
                    D::Cannot_assign_an_abstract_constructor_type_to_a_non_abstract_constructor_type);
            return Ternary::False;
        }
        if (!constructorVisibilitiesAreCompatible(sourceSignatures[0], targetSignatures[0],
                                                  reportErrors))
            return Ternary::False;
    }
    Ternary result = Ternary::True;
    if ((source->flags & target->flags & TypeFlags::Object) &&
        (source->objectFlags & target->objectFlags & (ObjectFlags::Instantiated | ObjectFlags::Reference)) &&
        source->symbol == target->symbol && sourceSignatures.size() == targetSignatures.size()) {
        // Two instantiations of one type, a method's mostly: their signatures are in the same places.
        for (std::size_t i = 0; i < targetSignatures.size(); ++i) {
            const Ternary related = signatureRelatedTo(sourceSignatures[i], targetSignatures[i],
                                                       kind, true, reportErrors, intersectionState);
            if (related == Ternary::False)
                return Ternary::False;
            result &= related;
        }
        return result;
    }
    if (sourceSignatures.size() == 1 && targetSignatures.size() == 1)
        // A single generic signature is instantiated in the context of the other one, not with "any".
        return signatureRelatedTo(sourceSignatures[0], targetSignatures[0], kind, comparable_,
                                  reportErrors, intersectionState);
    for (Signature* t : targetSignatures) {
        const ErrorState saveErrorInfo = error_;
        // Only the first overload is explained.
        bool shouldElaborateErrors = reportErrors;
        bool found = false;
        for (Signature* s : sourceSignatures) {
            const Ternary related =
                signatureRelatedTo(s, t, kind, true, shouldElaborateErrors, intersectionState);
            if (related != Ternary::False) {
                result &= related;
                error_ = saveErrorInfo;
                found = true;
                break;
            }
            shouldElaborateErrors = false;
        }
        if (found)
            continue;
        if (shouldElaborateErrors)
            reportError(D::Type_0_provides_no_match_for_the_signature_1,
                        {c.typeToString(source), c.signatureToString(t, nullptr, 0, int(kind))});
        return Ternary::False;
    }
    return result;
}

Ternary Relater::signatureRelatedTo(Signature* s, Signature* t, SignatureKind kind, bool erase,
                                    bool reportErrors, unsigned intersectionState)
{
    const std::uint32_t checkMode = subtype_ ? std::uint32_t(SignatureCheckMode::StrictTopSignature)
                                    : strictSubtype_
                                        ? std::uint32_t(SignatureCheckMode::StrictTopSignature |
                                                        SignatureCheckMode::StrictArity)
                                        : 0u;
    const bool noParameters = s->parameters.empty() && t->parameters.empty();
    const Message& returnMessage =
        kind == SignatureKind::Call
            ? (noParameters
                   ? D::Call_signatures_with_no_arguments_have_incompatible_return_types_0_and_1
                   : D::Call_signature_return_types_0_and_1_are_incompatible)
            : (noParameters
                   ? D::Construct_signatures_with_no_arguments_have_incompatible_return_types_0_and_1
                   : D::Construct_signature_return_types_0_and_1_are_incompatible);
    return c.compareSignaturesRelated(
        erase ? c.getErasedSignature(s) : s, erase ? c.getErasedSignature(t) : t, checkMode,
        reportErrors,
        [&](const Message& message, const MessageArgs& args) { reportError(message, args); },
        [&](Type*, Type*) { reportError(returnMessage); },
        [this, intersectionState](Type* sourceType, Type* targetType, bool report) {
            return isRelatedTo(sourceType, targetType, RecursionFlags::Both, report, nullptr,
                               intersectionState);
        },
        c.reportUnreliableMapper);
}

Ternary Relater::signaturesIdenticalTo(Type* source, Type* target, SignatureKind kind)
{
    const SignatureVec& sourceSignatures = c.getSignaturesOfType(source, kind);
    const SignatureVec& targetSignatures = c.getSignaturesOfType(target, kind);
    if (sourceSignatures.size() != targetSignatures.size())
        return Ternary::False;
    Ternary result = Ternary::True;
    for (std::size_t i = 0; i < sourceSignatures.size(); ++i) {
        const Ternary related = c.compareSignaturesIdentical(
            sourceSignatures[i], targetSignatures[i], false, false, false,
            [&](Type* s, Type* t) { return isRelatedTo(s, t); });
        if (related == Ternary::False)
            return Ternary::False;
        result &= related;
    }
    return result;
}

bool Relater::constructorVisibilitiesAreCompatible(Signature* sourceSignature,
                                                   Signature* targetSignature, bool reportErrors)
{
    if (!sourceSignature->declaration || !targetSignature->declaration)
        return true;
    const std::uint32_t sourceAccessibility =
        getEffectiveModifierFlags(sourceSignature->declaration) &
        ModifierFlags::NonPublicAccessibilityModifier;
    const std::uint32_t targetAccessibility =
        getEffectiveModifierFlags(targetSignature->declaration) &
        ModifierFlags::NonPublicAccessibilityModifier;
    if (targetAccessibility == ModifierFlags::Private ||
        (targetAccessibility == ModifierFlags::Protected &&
         sourceAccessibility != ModifierFlags::Private) ||
        (targetAccessibility != ModifierFlags::Protected && !sourceAccessibility))
        return true;
    if (reportErrors)
        reportError(
            D::Cannot_assign_a_0_constructor_type_to_a_1_constructor_type,
            {visibilityToString(sourceAccessibility), visibilityToString(targetAccessibility)});
    return false;
}

// ---- index signatures ----

Ternary Relater::membersRelatedToIndexer(Type* source, IndexInfo* targetInfo, bool reportErrors,
                                         unsigned intersectionState)
{
    Ternary result = Ternary::True;
    Type* keyType = targetInfo->keyType;
    const SymbolVec& props =
        (source->flags & TypeFlags::Intersection)
            ? c.getPropertiesOfUnionOrIntersectionType(static_cast<IntersectionType*>(source))
            : c.getPropertiesOfObjectType(source);
    for (Symbol* prop : props) {
        if (isIgnoredJsxProperty(source, prop) ||
            !c.isApplicableIndexType(
                c.getLiteralTypeFromProperty(prop, TypeFlags::StringOrNumberLiteralOrUnique),
                keyType))
            continue;
        Type* propType = c.getNonMissingTypeOfSymbol(prop);
        // The "undefined" of an optional property does not count: a missing property is no undefined value.
        Type* type = c.exactOptionalPropertyTypes || (propType->flags & TypeFlags::Undefined) ||
                             keyType == c.numberType || !(prop->flags & SymbolFlags::Optional)
                         ? propType
                         : c.getTypeWithFacts(propType, TypeFacts::NEUndefined);
        const Ternary related = isRelatedTo(type, targetInfo->type, RecursionFlags::Both,
                                            reportErrors, nullptr, intersectionState);
        if (related == Ternary::False) {
            if (reportErrors)
                reportError(D::Property_0_is_incompatible_with_index_signature,
                            {c.symbolToString(prop)});
            return Ternary::False;
        }
        result &= related;
    }
    for (IndexInfo* info : c.getIndexInfosOfType(source)) {
        if (!c.isApplicableIndexType(info->keyType, keyType))
            continue;
        const Ternary related =
            indexInfoRelatedTo(info, targetInfo, reportErrors, intersectionState);
        if (related == Ternary::False)
            return Ternary::False;
        result &= related;
    }
    return result;
}

Ternary Relater::indexInfoRelatedTo(IndexInfo* sourceInfo, IndexInfo* targetInfo, bool reportErrors,
                                    unsigned intersectionState)
{
    const Ternary related = isRelatedTo(sourceInfo->type, targetInfo->type, RecursionFlags::Both,
                                        reportErrors, nullptr, intersectionState);
    if (related == Ternary::False && reportErrors) {
        if (sourceInfo->keyType == targetInfo->keyType)
            reportError(D::_0_index_signatures_are_incompatible,
                        {c.typeToString(sourceInfo->keyType)});
        else
            reportError(D::_0_and_1_index_signatures_are_incompatible,
                        {c.typeToString(sourceInfo->keyType), c.typeToString(targetInfo->keyType)});
    }
    return related;
}

Ternary Relater::indexSignaturesRelatedTo(Type* source, Type* target, bool sourceIsPrimitive,
                                          bool reportErrors, unsigned intersectionState)
{
    if (identity_)
        return indexSignaturesIdenticalTo(source, target);
    const IndexInfoVec& indexInfos = c.getIndexInfosOfType(target);
    const bool targetHasStringIndex =
        std::any_of(indexInfos.begin(), indexInfos.end(),
                    [&](IndexInfo* info) { return info->keyType == c.stringType; });
    Ternary result = Ternary::True;
    for (IndexInfo* targetInfo : indexInfos) {
        // { [x: string]: any } takes every object.
        const Ternary related =
            !strictSubtype_ && !sourceIsPrimitive && targetHasStringIndex &&
                    (targetInfo->type->flags & TypeFlags::Any)
                ? Ternary::True
            : targetHasStringIndex && c.isGenericMappedType(source)
                ? isRelatedTo(c.getTemplateTypeFromMappedType(static_cast<MappedType*>(source)),
                              targetInfo->type, RecursionFlags::Both, reportErrors)
                : typeRelatedToIndexInfo(source, targetInfo, reportErrors, intersectionState);
        if (related == Ternary::False)
            return Ternary::False;
        result &= related;
    }
    return result;
}

Ternary Relater::typeRelatedToIndexInfo(Type* source, IndexInfo* targetInfo, bool reportErrors,
                                        unsigned intersectionState)
{
    if (IndexInfo* sourceInfo = c.getApplicableIndexInfo(source, targetInfo->keyType))
        return indexInfoRelatedTo(sourceInfo, targetInfo, reportErrors, intersectionState);
    // The members of an intersection have no index signature of their own making: the whole may have one.
    if (!(intersectionState & IntersectionState::Source) &&
        (!strictSubtype_ || ((source->flags & TypeFlags::Object) &&
                             (source->objectFlags & ObjectFlags::FreshLiteral))) &&
        c.isObjectTypeWithInferableIndex(source))
        return membersRelatedToIndexer(source, targetInfo, reportErrors, intersectionState);
    if (reportErrors)
        reportError(D::Index_signature_for_type_0_is_missing_in_type_1,
                    {c.typeToString(targetInfo->keyType), c.typeToString(source)});
    return Ternary::False;
}

Ternary Relater::indexSignaturesIdenticalTo(Type* source, Type* target)
{
    const IndexInfoVec& sourceInfos = c.getIndexInfosOfType(source);
    const IndexInfoVec& targetInfos = c.getIndexInfosOfType(target);
    if (sourceInfos.size() != targetInfos.size())
        return Ternary::False;
    for (IndexInfo* targetInfo : targetInfos) {
        IndexInfo* sourceInfo = c.getIndexInfoOfType(source, targetInfo->keyType);
        if (!sourceInfo || isRelatedTo(sourceInfo->type, targetInfo->type) == Ternary::False ||
            sourceInfo->isReadonly != targetInfo->isReadonly)
            return Ternary::False;
    }
    return Ternary::True;
}

}  // namespace

// ------------------------------------------------------------------ Checker ---

bool Checker::isTypeRelatedTo(Type* source, Type* target, Relation& relation)
{
    if (isFreshLiteralType(source))
        source = static_cast<LiteralType*>(source)->regularType;
    if (isFreshLiteralType(target))
        target = static_cast<LiteralType*>(target)->regularType;
    if (source == target)
        return true;
    if (&relation != &identityRelation) {
        if ((&relation == &comparableRelation && !(target->flags & TypeFlags::Never) &&
             isSimpleTypeRelatedTo(target, source, relation)) ||
            isSimpleTypeRelatedTo(source, target, relation))
            return true;
    } else if (!((source->flags | target->flags) &
                 (TypeFlags::UnionOrIntersection | TypeFlags::IndexedAccess |
                  TypeFlags::Conditional | TypeFlags::Substitution))) {
        // Types that cannot simplify to another kind of type: identical ones are of one kind.
        if (source->flags != target->flags)
            return false;
        if (source->flags & TypeFlags::Singleton)
            return true;
    }
    if (source->flags & target->flags & TypeFlags::Object) {
        const auto found = relation.results.find(
            getRelationKey(*this, source, target, IntersectionState::None, relation, false));
        if (found != relation.results.end()) {
            // (What was noted about marker types holds for this comparison too.)
            reliabilityFlags |= found->second & (Relation::ReportsUnmeasurable | Relation::ReportsUnreliable);
            return (found->second & Relation::Succeeded) != 0;
        }
    }
    if ((source->flags | target->flags) & TypeFlags::StructuredOrInstantiable)
        return checkTypeRelatedTo(source, target, relation, nullptr);
    return false;
}

Ternary Checker::compareTypesIdentical(Type* a, Type* b)
{
    return isTypeRelatedTo(a, b, identityRelation) ? Ternary::True : Ternary::False;
}

Ternary Checker::compareTypesAssignable(Type* a, Type* b)
{
    return isTypeRelatedTo(a, b, assignableRelation) ? Ternary::True : Ternary::False;
}

Ternary Checker::compareTypesSubtypeOf(Type* a, Type* b)
{
    return isTypeRelatedTo(a, b, subtypeRelation) ? Ternary::True : Ternary::False;
}

/// Checks that one type is related to another, and reports at "errorNode", when there is one, why it is not.
bool Checker::checkTypeRelatedTo(Type* source, Type* target, Relation& relation, Node* errorNode,
                                 const Message* headMessage,
                                 FunctionRef<DiagnosticMessageChain*()> containingMessageChain,
                                 ErrorOutputContainer* errorOutput)
{
    return Relater(*this, relation, errorNode)
        .check(source, target, headMessage, containingMessageChain, errorOutput);
}

bool Checker::checkTypeAssignableTo(Type* source, Type* target, Node* errorNode,
                                    const Message* headMessage,
                                    FunctionRef<DiagnosticMessageChain*()> containingMessageChain,
                                    ErrorOutputContainer* errorOutput)
{
    return checkTypeRelatedTo(source, target, assignableRelation, errorNode, headMessage,
                              containingMessageChain, errorOutput);
}

bool Checker::checkTypeComparableTo(Type* source, Type* target, Node* errorNode,
                                    const Message* headMessage,
                                    FunctionRef<DiagnosticMessageChain*()> containingMessageChain)
{
    return checkTypeRelatedTo(source, target, comparableRelation, errorNode, headMessage,
                              containingMessageChain);
}

bool Checker::checkTypeAssignableToAndOptionallyElaborate(
    Type* source, Type* target, Node* errorNode, Node* expr, const Message* headMessage,
    FunctionRef<DiagnosticMessageChain*()> containingMessageChain)
{
    return checkTypeRelatedToAndOptionallyElaborate(source, target, assignableRelation, errorNode,
                                                    expr, headMessage, containingMessageChain,
                                                    nullptr);
}

/// The same, but looks for the part of "expr" that is wrong, to report there.
bool Checker::checkTypeRelatedToAndOptionallyElaborate(
    Type* source, Type* target, Relation& relation, Node* errorNode, Node* expr,
    const Message* headMessage, FunctionRef<DiagnosticMessageChain*()> containingMessageChain,
    ErrorOutputContainer* errorOutput)
{
    if (isTypeRelatedTo(source, target, relation))
        return true;
    if (!errorNode || !elaborateError(expr, source, target, relation, headMessage,
                                      containingMessageChain, errorOutput))
        return checkTypeRelatedTo(source, target, relation, errorNode, headMessage,
                                  containingMessageChain, errorOutput);
    return false;
}

}  // namespace tsc
}  // namespace internal
}  // namespace script
