// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Types, signatures and what else one checker makes. All of it is the checker's own: no other thread sees it.
#pragma once

#include <cmath>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "script/internal/tsc/syntax.hpp"

namespace script {
namespace internal {
namespace tsc {

/// A view of a function or a lambda that outlives the call: a parameter only.
template <class F>
class FunctionRef;
template <class R, class... A>
class FunctionRef<R(A...)>
{
public:
    FunctionRef(std::nullptr_t = nullptr) noexcept {}
    template <class F, class = std::enable_if_t<!std::is_same_v<std::decay_t<F>, FunctionRef> && !std::is_same_v<std::decay_t<F>, std::nullptr_t>>>
    FunctionRef(F&& f) noexcept
        : object_(const_cast<void*>(static_cast<const void*>(std::addressof(f)))),
          call_([](void* o, A... a) -> R { return (*static_cast<std::remove_reference_t<F>*>(o))(std::forward<A>(a)...); })
    {}
    R operator()(A... a) const { return call_(object_, std::forward<A>(a)...); }
    explicit operator bool() const noexcept { return call_ != nullptr; }

private:
    void* object_ = nullptr;
    R (*call_)(void*, A...) = nullptr;
};

/// The bits are in the order TypeScript 7 sorts the members of a union by.
namespace TypeFlags {
enum : std::uint32_t
{
    None = 0, Any = 1u << 0, Unknown = 1u << 1, Undefined = 1u << 2, Null = 1u << 3, Void = 1u << 4, String = 1u << 5,
    Number = 1u << 6, BigInt = 1u << 7, Boolean = 1u << 8, ESSymbol = 1u << 9, StringLiteral = 1u << 10, NumberLiteral = 1u << 11,
    BigIntLiteral = 1u << 12, BooleanLiteral = 1u << 13, UniqueESSymbol = 1u << 14, EnumLiteral = 1u << 15, Enum = 1u << 16,
    NonPrimitive = 1u << 17, Never = 1u << 18, TypeParameter = 1u << 19, Object = 1u << 20, Index = 1u << 21,
    TemplateLiteral = 1u << 22, StringMapping = 1u << 23, Substitution = 1u << 24, IndexedAccess = 1u << 25,
    Conditional = 1u << 26, Union = 1u << 27, Intersection = 1u << 28,
    AnyOrUnknown = Any | Unknown, Nullable = Undefined | Null, Literal = StringLiteral | NumberLiteral | BigIntLiteral | BooleanLiteral,
    Unit = Enum | Literal | UniqueESSymbol | Nullable, Freshable = Enum | Literal, StringOrNumberLiteral = StringLiteral | NumberLiteral,
    StringOrNumberLiteralOrUnique = StringLiteral | NumberLiteral | UniqueESSymbol,
    DefinitelyFalsy = StringLiteral | NumberLiteral | BigIntLiteral | BooleanLiteral | Void | Undefined | Null,
    PossiblyFalsy = DefinitelyFalsy | String | Number | BigInt | Boolean,
    Intrinsic = Any | Unknown | String | Number | BigInt | ESSymbol | Void | Undefined | Null | Never | NonPrimitive,
    StringLike = String | StringLiteral | TemplateLiteral | StringMapping, NumberLike = Number | NumberLiteral | Enum,
    BigIntLike = BigInt | BigIntLiteral, BooleanLike = Boolean | BooleanLiteral, EnumLike = Enum | EnumLiteral,
    ESSymbolLike = ESSymbol | UniqueESSymbol, VoidLike = Void | Undefined,
    Primitive = StringLike | NumberLike | BigIntLike | BooleanLike | EnumLike | ESSymbolLike | VoidLike | Null,
    DefinitelyNonNullable = StringLike | NumberLike | BigIntLike | BooleanLike | EnumLike | ESSymbolLike | Object | NonPrimitive,
    DisjointDomains = NonPrimitive | StringLike | NumberLike | BigIntLike | BooleanLike | ESSymbolLike | VoidLike | Null,
    UnionOrIntersection = Union | Intersection, StructuredType = Object | Union | Intersection,
    TypeVariable = TypeParameter | IndexedAccess, InstantiableNonPrimitive = TypeVariable | Conditional | Substitution,
    InstantiablePrimitive = Index | TemplateLiteral | StringMapping, Instantiable = InstantiableNonPrimitive | InstantiablePrimitive,
    StructuredOrInstantiable = StructuredType | Instantiable, ObjectFlagsType = Any | Nullable | Never | Object | Union | Intersection,
    Simplifiable = IndexedAccess | Conditional | Index, Singleton = Any | Unknown | String | Number | Boolean | BigInt | ESSymbol | Void | Undefined | Null | Never | NonPrimitive,
    Narrowable = Any | Unknown | StructuredOrInstantiable | StringLike | NumberLike | BigIntLike | BooleanLike | ESSymbol | UniqueESSymbol | NonPrimitive,
    IncludesMask = Any | Unknown | Primitive | Never | Object | Union | Intersection | NonPrimitive | TemplateLiteral | StringMapping,
    // bits with another meaning while a union or an intersection is made
    IncludesMissingType = TypeParameter, IncludesNonWideningType = Index, IncludesWildcard = IndexedAccess,
    IncludesEmptyObject = Conditional, IncludesInstantiable = Substitution, IncludesConstrainedTypeVariable = 1u << 29,
    IncludesError = 1u << 30, NotPrimitiveUnion = Any | Unknown | Void | Never | Object | Intersection | IncludesInstantiable,
};
}

namespace ObjectFlags {
enum : std::uint32_t
{
    None = 0, Class = 1u << 0, Interface = 1u << 1, Reference = 1u << 2, Tuple = 1u << 3, Anonymous = 1u << 4, Mapped = 1u << 5,
    Instantiated = 1u << 6, ObjectLiteral = 1u << 7, EvolvingArray = 1u << 8, ObjectLiteralPatternWithComputedProperties = 1u << 9,
    ReverseMapped = 1u << 10, JsxAttributes = 1u << 11, JSLiteral = 1u << 12, FreshLiteral = 1u << 13, ArrayLiteral = 1u << 14,
    PrimitiveUnion = 1u << 15, ContainsWideningType = 1u << 16, ContainsObjectOrArrayLiteral = 1u << 17,
    NonInferrableType = 1u << 18, CouldContainTypeVariablesComputed = 1u << 19, CouldContainTypeVariables = 1u << 20,
    MembersResolved = 1u << 21,
    ClassOrInterface = Class | Interface, RequiresWidening = ContainsWideningType | ContainsObjectOrArrayLiteral,
    PropagatingFlags = ContainsWideningType | ContainsObjectOrArrayLiteral | NonInferrableType,
    InstantiatedMapped = Mapped | Instantiated, ObjectTypeKindMask = ClassOrInterface | Reference | Tuple | Anonymous | Mapped | ReverseMapped | EvolvingArray,
    // of object types
    ContainsSpread = 1u << 22, ObjectRestType = 1u << 23, InstantiationExpressionType = 1u << 24, SingleSignatureType = 1u << 25,
    IsClassInstanceClone = 1u << 26, IdenticalBaseTypeCalculated = 1u << 27, IdenticalBaseTypeExists = 1u << 28,
    // of substitution, template literal types...
    IsGenericTypeComputed = 1u << 22, IsGenericObjectType = 1u << 23, IsGenericIndexType = 1u << 24,
    IsGenericType = IsGenericObjectType | IsGenericIndexType,
    // of unions
    ContainsIntersections = 1u << 25, IsUnknownLikeUnionComputed = 1u << 26, IsUnknownLikeUnion = 1u << 27,
    // of intersections
    IsNeverIntersectionComputed = 1u << 25, IsNeverIntersection = 1u << 26, IsConstrainedTypeVariable = 1u << 27,
};
}

namespace CheckFlags {
enum : std::uint32_t
{
    None = 0, Instantiated = 1u << 0, SyntheticProperty = 1u << 1, SyntheticMethod = 1u << 2, Readonly = 1u << 3,
    ReadPartial = 1u << 4, WritePartial = 1u << 5, HasNonUniformType = 1u << 6, HasLiteralType = 1u << 7, ContainsPublic = 1u << 8,
    ContainsProtected = 1u << 9, ContainsPrivate = 1u << 10, ContainsStatic = 1u << 11, Late = 1u << 12, ReverseMapped = 1u << 13,
    OptionalParameter = 1u << 14, RestParameter = 1u << 15, DeferredType = 1u << 16, HasNeverType = 1u << 17, Mapped = 1u << 18,
    StripOptional = 1u << 19, Unresolved = 1u << 20, IsDiscriminantComputed = 1u << 21, IsDiscriminant = 1u << 22,
    ContainsWritePublic = 1u << 23, ContainsWriteProtected = 1u << 24, ContainsWritePrivate = 1u << 25,
    Synthetic = SyntheticProperty | SyntheticMethod, NonUniformAndLiteral = HasNonUniformType | HasLiteralType,
    Partial = ReadPartial | WritePartial,
};
}

namespace SignatureFlags {
enum : std::uint32_t
{
    None = 0, HasRestParameter = 1u << 0, HasLiteralTypes = 1u << 1, Abstract = 1u << 2, IsInnerCallChain = 1u << 3,
    IsOuterCallChain = 1u << 4, IsUntypedSignatureInJSFile = 1u << 5, IsNonInferrable = 1u << 6,
    IsSignatureCandidateForOverloadFailure = 1u << 7, PropagatingFlags = HasRestParameter | HasLiteralTypes | Abstract | IsUntypedSignatureInJSFile | IsSignatureCandidateForOverloadFailure,
    CallChainFlags = IsInnerCallChain | IsOuterCallChain,
};
}

namespace ElementFlags {
enum : std::uint32_t
{
    None = 0, Required = 1u << 0, Optional = 1u << 1, Rest = 1u << 2, Variadic = 1u << 3, Fixed = Required | Optional,
    Variable = Rest | Variadic, NonRequired = Optional | Rest | Variadic, NonRest = Required | Optional | Variadic,
};
}

namespace AccessFlags {
enum : std::uint32_t
{
    None = 0, IncludeUndefined = 1u << 0, NoIndexSignatures = 1u << 1, Writing = 1u << 2, CacheSymbol = 1u << 3,
    AllowMissing = 1u << 4, ExpressionPosition = 1u << 5, ReportDeprecated = 1u << 6, SuppressNoImplicitAnyError = 1u << 7,
    Contextual = 1u << 8, Persistent = IncludeUndefined,
};
}
namespace IndexFlags { enum : std::uint32_t { None = 0, StringsOnly = 1, NoIndexSignatures = 2, NoReducibleCheck = 4 }; }
namespace VarianceFlags {
enum : std::uint32_t
{
    Invariant = 0, Covariant = 1, Contravariant = 2, Bivariant = 3, Independent = 4, VarianceMask = 7, Unmeasurable = 8,
    Unreliable = 16, AllowsStructuralFallback = Unmeasurable | Unreliable,
};
}
namespace MappedTypeModifiers { enum : std::uint32_t { None = 0, IncludeReadonly = 1, ExcludeReadonly = 2, IncludeOptional = 4, ExcludeOptional = 8 }; }

enum class Ternary : std::int8_t { False = 0, Unknown = 1, Maybe = 3, True = -1 };
inline Ternary operator&(Ternary a, Ternary b) noexcept { return Ternary(std::int8_t(std::int8_t(a) & std::int8_t(b))); }
inline Ternary& operator&=(Ternary& a, Ternary b) noexcept { return a = a & b; }
enum class IndexKind : std::uint8_t { String, Number };
enum class SignatureKind : std::uint8_t { Call, Construct };
enum class UnionReduction : std::uint8_t { None, Literal, Subtype };
namespace IntersectionFlags { enum : unsigned { None = 0, NoSupertypeReduction = 1, NoConstraintReduction = 2 }; }
enum class TypePredicateKind : std::uint8_t { This, Identifier, AssertsThis, AssertsIdentifier };
enum class IterationTypeKind : std::uint8_t { Yield, Return, Next };

/// How an expression is checked.
namespace CheckMode {
enum : std::uint32_t
{
    Normal = 0, Contextual = 1u << 0, Inferential = 1u << 1, SkipContextSensitive = 1u << 2, SkipGenericFunctions = 1u << 3,
    IsForSignatureHelp = 1u << 4, RestBindingElement = 1u << 5, TypeOnly = 1u << 6,
};
}
namespace ContextFlags { enum : std::uint32_t { None = 0, Signature = 1, NoConstraints = 2, IgnoreNodeInferences = 4, SkipBindingPatterns = 8 }; }
namespace SignatureCheckMode {
enum : std::uint32_t
{
    None = 0, BivariantCallback = 1u << 0, StrictCallback = 1u << 1, IgnoreReturnTypes = 1u << 2, StrictArity = 1u << 3,
    StrictTopSignature = 1u << 4, Callback = BivariantCallback | StrictCallback,
};
}
namespace InferencePriority {
enum : std::int32_t
{
    None = 0, NakedTypeVariable = 1 << 0, SpeculativeTuple = 1 << 1, SubstituteSource = 1 << 2, HomomorphicMappedType = 1 << 3,
    PartialHomomorphicMappedType = 1 << 4, MappedTypeConstraint = 1 << 5, ContravariantConditional = 1 << 6, ReturnType = 1 << 7,
    LiteralKeyof = 1 << 8, NoConstraints = 1 << 9, AlwaysStrict = 1 << 10, MaxValue = 1 << 11, Circularity = -1,
    PriorityImpliesCombination = ReturnType | MappedTypeConstraint | LiteralKeyof | AlwaysStrict,
};
}
namespace InferenceFlags { enum : std::uint32_t { None = 0, NoDefault = 1, AnyDefault = 2, SkippedGenericFunction = 4, NoConstraintChecks = 8 }; }

/// What is known to be true of a value of a type (TypeScript's TypeFacts, bit for bit).
namespace TypeFacts {
enum : std::uint32_t
{
    None = 0, TypeofEQString = 1u << 0, TypeofEQNumber = 1u << 1, TypeofEQBigInt = 1u << 2, TypeofEQBoolean = 1u << 3,
    TypeofEQSymbol = 1u << 4, TypeofEQObject = 1u << 5, TypeofEQFunction = 1u << 6, TypeofEQHostObject = 1u << 7,
    TypeofNEString = 1u << 8, TypeofNENumber = 1u << 9, TypeofNEBigInt = 1u << 10, TypeofNEBoolean = 1u << 11,
    TypeofNESymbol = 1u << 12, TypeofNEObject = 1u << 13, TypeofNEFunction = 1u << 14, TypeofNEHostObject = 1u << 15,
    EQUndefined = 1u << 16, EQNull = 1u << 17, EQUndefinedOrNull = 1u << 18, NEUndefined = 1u << 19, NENull = 1u << 20,
    NEUndefinedOrNull = 1u << 21, Truthy = 1u << 22, Falsy = 1u << 23, IsUndefined = 1u << 24, IsNull = 1u << 25,
    IsUndefinedOrNull = IsUndefined | IsNull, All = (1u << 27) - 1,
};
}

struct Type;
struct Signature;
struct InferenceContext;
struct ConditionalRoot;
struct TypeMapper;

using TypeVec = PoolVector<Type*>;
using SymbolVec = PoolVector<Symbol*>;
using SignatureVec = PoolVector<Signature*>;

struct IndexInfo
{
    using PoolOnly = int;
    Type* keyType = nullptr;
    Type* type = nullptr;
    bool isReadonly = false;
    Node* declaration = nullptr;
    PoolVector<Node*> components;
};
using IndexInfoVec = PoolVector<IndexInfo*>;

/// The members of an object, union or intersection type, once they are resolved.
struct ResolvedMembers
{
    using PoolOnly = int;
    SymbolTable* members = nullptr;
    SymbolVec properties;                    ///< Checker::getPropertiesOfMembers makes them when they are asked for
    bool propertiesComputed = true;
    bool isNamingProperties = false;         ///< "properties" is empty as yet: which members are values is being found out
    SignatureVec callSignatures, constructSignatures;
    IndexInfoVec indexInfos;
};

/// The part of an object that few objects need: made when something is written to it.
template <class T>
class Rare
{
public:
    const T& read() const noexcept
    {
        static const T none;
        return part_ ? *part_ : none;
    }
    T& write()
    {
        if (!part_)
            part_ = new (PoolMemory::take(sizeof(T))) T();
        return *part_;
    }

private:
    T* part_ = nullptr;
};

/// Types that are made from a type, when they are asked for.
struct TypeCaches
{
    Type* permissiveInstantiation = nullptr;
    Type* restrictiveInstantiation = nullptr;
    Type* uniqueLiteralFilledInstantiation = nullptr;
    Type* widened = nullptr;
    Type* resolvedIndexType = nullptr;        ///< keyof this type
    Type* resolvedStringIndexType = nullptr;
};

struct Type
{
    using PoolOnly = int;
    std::uint32_t flags = 0;        ///< TypeFlags
    std::uint32_t objectFlags = 0;  ///< ObjectFlags; 0 where the type has none
    std::uint32_t id = 0;
    Symbol* symbol = nullptr;
    Symbol* aliasSymbol = nullptr;
    const TypeVec* aliasTypeArguments = nullptr;
    Type* resolvedBaseConstraint = nullptr;
    Rare<TypeCaches> caches;
};

struct IntrinsicType : Type
{
    std::string intrinsicName;
    const char* debugIntrinsicName = nullptr;
};

/// StringLiteral, NumberLiteral, BigIntLiteral, BooleanLiteral and the members of an enum.
struct LiteralType : Type
{
    Atom stringValue = nullptr;     ///< StringLiteral; BigIntLiteral: the decimal digits with "-" in front of a negative one
    double numberValue = 0;         ///< NumberLiteral
    bool booleanValue = false;
    Type* freshType = nullptr;
    Type* regularType = nullptr;
};
struct UniqueESSymbolType : Type
{
    Atom escapedName = nullptr;     ///< a name no program can write: the property key it stands for
};

struct StructuredType : Type
{
    ResolvedMembers* resolved = nullptr;    ///< resolveStructuredTypeMembers
};

struct ObjectType;
struct ObjectTypeExtra
{
    Type* elementType = nullptr;            ///< EvolvingArray
    Type* finalArrayType = nullptr;         ///< EvolvingArray
    Node* pattern = nullptr;                ///< the destructuring pattern a type was made from
    ObjectType* regularType = nullptr;      ///< a fresh object literal: the regular one
    Type* cachedEquivalentBaseType = nullptr;
};

struct ObjectType : StructuredType
{
    // an instantiated anonymous, mapped or deferred reference type
    ObjectType* target = nullptr;           ///< AnonymousType, MappedType: what it is an instantiation of
    TypeMapper* mapper = nullptr;
    IdMap<Type*>* instantiations = nullptr;
    // a type literal: the node an instantiation expression came from
    Node* node = nullptr;                   ///< InstantiationExpressionType: the node; TypeReference: a deferred array, tuple or reference node
    // SingleSignatureType
    TypeVec* outerTypeParameters = nullptr; ///< InterfaceType too
    Rare<ObjectTypeExtra> extra;
};

/// A reference to a generic class, interface or tuple; "target" is the InterfaceType.
struct TypeReference : ObjectType
{
    TypeVec* resolvedTypeArguments = nullptr;
};

/// A class or an interface with its declared members: generic, it is a reference to itself.
struct InterfaceType : TypeReference
{
    TypeVec* typeParameters = nullptr;       ///< outer and local ones; null when there are none
    TypeVec* localTypeParameters = nullptr;
    Type* thisType = nullptr;                ///< a TypeParameter
    Type* resolvedBaseConstructorType = nullptr;
    TypeVec* resolvedBaseTypes = nullptr;
    bool baseTypesResolved = false;
    bool declaredMembersResolved = false;
    SymbolTable* declaredMembers = nullptr;
    SymbolVec declaredProperties;
    SignatureVec declaredCallSignatures, declaredConstructSignatures;
    IndexInfoVec declaredIndexInfos;
    PoolVector<std::uint32_t>* variances = nullptr;  ///< getVariances; an empty list while they are computed
};

struct TupleType : InterfaceType
{
    PoolVector<std::uint32_t> elementFlags;
    std::uint32_t minLength = 0;     ///< required and variadic elements
    std::uint32_t fixedLength = 0;   ///< the elements before the first Rest or Variadic one
    std::uint32_t combinedFlags = 0;
    bool readonly = false;
    PoolVector<Node*> labeledElementDeclarations;  ///< a NamedTupleMember, a Parameter or null for each; or empty
};

struct MappedType : ObjectType
{
    Node* declaration = nullptr;             ///< the MappedType node
    Type* typeParameter = nullptr;
    Type* constraintType = nullptr;
    Type* nameType = nullptr;
    Type* templateType = nullptr;
    Type* modifiersType = nullptr;
    Type* resolvedApparentType = nullptr;
    bool containsError = false;
};
struct ReverseMappedType : ObjectType
{
    Type* source = nullptr;
    Type* mappedType = nullptr;
    Type* constraintType = nullptr;
};

struct UnionOrIntersectionType : StructuredType
{
    TypeVec types;
    SymbolTable* propertyCache = nullptr;
    SymbolTable* propertyCacheWithoutObjectFunctionPropertyAugment = nullptr;
    SymbolVec* resolvedProperties = nullptr;
    Type* resolvedReducedType = nullptr;
    Type* regularType = nullptr;
    // unions
    Type* origin = nullptr;
    Atom keyPropertyName = nullptr;
    bool keyPropertyNameComputed = false;
    std::unordered_map<std::uint32_t, Type*>* constituentMap = nullptr;
    Type* arrayFallback = nullptr;
    // intersections
    Type* resolvedApparentType = nullptr;
    Type* uniqueLiteralFilled = nullptr;
};
using UnionType = UnionOrIntersectionType;
using IntersectionType = UnionOrIntersectionType;

struct TypeParameter : Type
{
    Type* constraint = nullptr;              ///< noConstraintType once it is known to have none
    Type* defaultType = nullptr;             ///< resolvedDefaultType
    TypeParameter* target = nullptr;         ///< an instantiation of this one
    TypeMapper* mapper = nullptr;
    bool isThisType = false;
    /// "T extends U ? X : Y" is worked out for each member of a union T by itself. In X and Y, and in U, T stands for one such
    /// member: that is a type parameter of its own, which T is the constraint of (TypeScript 7.1).
    TypeParameter* distributed = nullptr;    ///< of T: the one inside, once it is made
    TypeParameter* nonDistributed = nullptr; ///< of the one inside: T
};
struct IndexType : Type
{
    Type* type = nullptr;
    std::uint32_t indexFlags = 0;
};
struct IndexedAccessType : Type
{
    Type* objectType = nullptr;
    Type* indexType = nullptr;
    std::uint32_t accessFlags = 0;
    Type* constraint = nullptr;
    Type* simplifiedForReading = nullptr;
    Type* simplifiedForWriting = nullptr;
};
struct TemplateLiteralType : Type
{
    PoolVector<Atom> texts;                 ///< one more than "types"
    TypeVec types;
};
/// Uppercase<T>, Lowercase<T>, Capitalize<T>, Uncapitalize<T>: "symbol" says which.
struct StringMappingType : Type
{
    Type* type = nullptr;
};
struct SubstitutionType : Type
{
    Type* baseType = nullptr;
    Type* constraint = nullptr;
};

struct ConditionalRoot
{
    Node* node = nullptr;                    ///< the ConditionalType node
    Type* checkType = nullptr;
    Type* extendsType = nullptr;
    bool isDistributive = false;
    TypeVec* inferTypeParameters = nullptr;
    TypeVec* outerTypeParameters = nullptr;
    IdMap<Type*>* instantiations = nullptr;
    Symbol* aliasSymbol = nullptr;
    const TypeVec* aliasTypeArguments = nullptr;
};
struct ConditionalType : Type
{
    ConditionalRoot* root = nullptr;
    Type* checkType = nullptr;
    Type* extendsType = nullptr;
    Type* resolvedTrueType = nullptr;
    Type* resolvedFalseType = nullptr;
    Type* resolvedInferTrueType = nullptr;
    Type* resolvedDefaultConstraint = nullptr;
    Type* resolvedConstraintOfDistributive = nullptr;
    bool constraintOfDistributiveComputed = false;
    TypeMapper* mapper = nullptr;
    TypeMapper* combinedMapper = nullptr;
};

struct TypePredicate
{
    TypePredicateKind kind = TypePredicateKind::Identifier;
    Atom parameterName = nullptr;
    int parameterIndex = -1;
    Type* type = nullptr;
};

struct Signature
{
    using PoolOnly = int;
    std::uint32_t flags = 0;                 ///< SignatureFlags
    std::uint32_t id = 0;
    Node* declaration = nullptr;
    TypeVec* typeParameters = nullptr;       ///< null: not generic
    Symbol* thisParameter = nullptr;
    SymbolVec parameters;
    int minArgumentCount = 0;
    int resolvedMinArgumentCount = -1;
    Type* resolvedReturnType = nullptr;
    TypePredicate* resolvedTypePredicate = nullptr;  ///< noTypePredicate once it is known to have none
    Signature* target = nullptr;
    TypeMapper* mapper = nullptr;
    /// Of a signature of a union or intersection type: the signatures it combines. "compositeKind" is TypeFlags::Union or ::Intersection.
    SignatureVec* compositeSignatures = nullptr;
    std::uint32_t compositeKind = 0;
    Signature* erasedSignatureCache = nullptr;
    Signature* canonicalSignatureCache = nullptr;
    Signature* baseSignatureCache = nullptr;
    Signature* optionalCallSignatureInner = nullptr;
    Signature* optionalCallSignatureOuter = nullptr;
    ObjectType* isolatedSignatureType = nullptr;
    IdMap<Signature*>* instantiations = nullptr;
    void* checker = nullptr;
};

/// Type parameters to types. Made by the functions of mapper.cpp only.
struct TypeMapper
{
    using PoolOnly = int;
    enum class Kind : std::uint8_t { Simple, Array, Deferred, Function, Composite, Merged } kind = Kind::Simple;
    struct Lists
    {
        using PoolOnly = int;
        TypeVec sources;
        TypeVec targets;                     ///< Array; empty: every source becomes any
        PoolVector<PoolFunction<Type*()>> deferredTargets;
    };
    union                                    // there are millions of mappers
    {
        Type* source = nullptr;              ///< Simple
        Lists* lists;                        ///< Array, Deferred
        PoolFunction<Type*(Type*)>* func;    ///< Function
        TypeMapper* mapper1;                 ///< Composite, Merged
    };
    union
    {
        Type* targetType = nullptr;          ///< Simple
        TypeMapper* mapper2;                 ///< Composite, Merged
    };
};

struct InferenceInfo
{
    Type* typeParameter = nullptr;
    TypeVec* candidates = nullptr;
    TypeVec* contraCandidates = nullptr;
    Type* inferredType = nullptr;
    std::int32_t priority = 0;               ///< hasPriority false: "undefined"
    bool hasPriority = false;
    bool topLevel = true;
    bool isFixed = false;
    int impliedArity = -1;
};
/// A comparison of types, with an optional place to report to.
using TypeComparer = PoolFunction<Ternary(Type*, Type*, bool reportErrors)>;
struct IntraExpressionInferenceSite
{
    Node* node = nullptr;
    Type* type = nullptr;
};
struct InferenceContext
{
    using PoolOnly = int;
    PoolVector<InferenceInfo*> inferences;
    Signature* signature = nullptr;
    std::uint32_t flags = 0;                 ///< InferenceFlags
    TypeComparer compareTypes;
    TypeMapper* mapper = nullptr;
    TypeMapper* nonFixingMapper = nullptr;
    TypeMapper* returnMapper = nullptr;
    TypeVec* inferredTypeParameters = nullptr;
    PoolVector<IntraExpressionInferenceSite> intraExpressionInferenceSites;
    InferenceContext* outerReturnMapperContext = nullptr;
    TypeMapper* outerReturnMapper = nullptr;
};

struct IterationTypes
{
    Type* yieldType = nullptr;
    Type* returnType = nullptr;
    Type* nextType = nullptr;
};

struct WideningContext
{
    WideningContext* parent = nullptr;
    Atom propertyName = nullptr;
    TypeVec* siblings = nullptr;
    bool siblingsComputed = false;
    SymbolVec* resolvedProperties = nullptr;
};

/// Bits of NodeLinks::flags (NodeCheckFlags of TypeScript).
namespace NodeCheckFlags {
enum : std::uint32_t
{
    None = 0, TypeChecked = 1u << 0, LexicalThis = 1u << 1, CaptureThis = 1u << 2, CaptureNewTarget = 1u << 3, SuperInstance = 1u << 4,
    SuperStatic = 1u << 5, ContextChecked = 1u << 6, MethodWithSuperPropertyAccessInAsync = 1u << 7,
    MethodWithSuperPropertyAssignmentInAsync = 1u << 8, CaptureArguments = 1u << 9, EnumValuesComputed = 1u << 10,
    AssignmentsMarked = 1u << 11, ContainsConstructorReference = 1u << 12, InCheckIdentifier = 1u << 13, PartiallyTypeChecked = 1u << 14,
    InitializerIsUndefined = 1u << 15, InitializerIsUndefinedComputed = 1u << 16,
};
}

/// The value of an enum member or of a constant expression.
struct EvaluatorResult
{
    enum class Kind : std::uint8_t { None, Number, String } kind = Kind::None;
    double number = 0;
    Atom string = nullptr;
    bool isSyntacticallyString = false;
    bool resolvedOtherFiles = false;
    bool hasExternalReferences = false;
};

/// What only few nodes need.
struct NodeLinksExtra
{
    using PoolOnly = int;
    Signature* effectsSignature = nullptr;   ///< unknownSignature once it is known to have none
    EvaluatorResult enumMemberValue;
    int jsxFlags = 0;                        ///< 1: IntrinsicNamedElement, 2: IntrinsicIndexedElement
    Type* resolvedJsxElementAttributesType = nullptr;
    TypeVec* outerTypeParameters = nullptr;  ///< of a type node: the type parameters it refers to
    Type* declarationRequiresScopeChange = nullptr;
    TypeVec* switchTypes = nullptr;
    Type* contextFreeType = nullptr;
    Type* assertionExpressionType = nullptr;
    Type* type = nullptr;                    ///< of a SyntheticExpression
    bool isSpread = false;                   ///< of a SyntheticExpression
    Node* tupleNameSource = nullptr;         ///< of a SyntheticExpression
};

/// What a checker knows about a node. There are millions of them.
struct NodeLinks
{
    std::uint32_t flags = 0;                 ///< NodeCheckFlags
    std::int8_t isVisible = -1;
    std::int8_t isExhaustive = -1;           ///< of a switch statement: -1 not known, 2 being computed, 0 or 1
    bool hasReportedStatementInAmbientContext = false;
    bool deferredNodesQueued = false;
    Type* resolvedType = nullptr;            ///< of a type node, or of an expression
    Signature* resolvedSignature = nullptr;  ///< of a call, or the signature a declaration is
    Symbol* resolvedSymbol = nullptr;

    const NodeLinksExtra& extra() const noexcept { return extra_.read(); }
    NodeLinksExtra& writeExtra() { return extra_.write(); }

private:
    Rare<NodeLinksExtra> extra_;
};

/// What few symbols have.
struct SymbolLinksExtra
{
    using PoolOnly = int;
    Type* uniqueESSymbolType = nullptr;
    Type* declaredType = nullptr;
    TypeVec* typeParameters = nullptr;       ///< of a type alias
    IdMap<Type*>* instantiations = nullptr;  ///< of a type alias
    PoolVector<std::uint32_t>* aliasVariances = nullptr;
    Symbol* aliasTarget = nullptr;           ///< resolvingSymbol while it is resolved
    Symbol* immediateTarget = nullptr;
    Symbol* leftSpread = nullptr;
    Symbol* rightSpread = nullptr;
    Type* propertyType = nullptr;            ///< of a property of a reverse mapped type
    Type* constraintType = nullptr;
    Type* deferralParent = nullptr;          ///< CheckFlags::DeferredType
    TypeVec* deferralConstituents = nullptr;
    TypeVec* deferralWriteConstituents = nullptr;
    SymbolTable* resolvedExports = nullptr;  ///< of a module, with those of "export *"
    SymbolTable* resolvedMembers = nullptr;  ///< with the late bound ones
    std::unordered_map<Atom, Node*>* typeOnlyExportStarMap = nullptr;
    Node* typeOnlyDeclaration = nullptr;     ///< the "import type" an alias goes through
    bool exportsSomeValue = false, exportsSomeValueComputed = false;
    std::unordered_map<std::uint32_t, Symbol*>* specifierCache = nullptr;
    PoolVector<Symbol*>* extendedContainers = nullptr;
    SymbolTable* lateSymbols = nullptr;
    Symbol* lateSymbol = nullptr;
    bool isConstructorDeclaredProperty = false, isConstructorDeclaredPropertyComputed = false;
    Node* bindingElement = nullptr;
    int lastAssignmentPos = 0;               ///< markNodeAssignments; negative: definitely assigned later
    Type* functionOrConstructorType = nullptr;
    TypeVec* outerTypeParameters = nullptr;
    int accessibleChainCacheVersion = 0;
};

/// What it knows about a property that a checker made.
struct PropertyLinks
{
    Type* writeType = nullptr;
    Type* nameType = nullptr;                ///< a mapped property's or a late bound member's name
    Symbol* syntheticOrigin = nullptr;
    Type* containingType = nullptr;          ///< of a property of a union or intersection
    Type* mappedType = nullptr;              ///< of a property of a mapped type
    Type* keyType = nullptr;
};

/// What a checker knows about a symbol. There are millions of them.
struct SymbolLinks
{
    Type* type = nullptr;                    ///< of the value
    Symbol* target = nullptr;                ///< of an instantiated symbol
    TypeMapper* mapper = nullptr;
    Rare<PropertyLinks> property;
    std::uint32_t declarationModifierFlagsPlusOne = 0;
    std::uint32_t referencedFlags : 31;      ///< not 0: the symbol was used (checkUnusedIdentifiers)
    std::uint32_t isDiscriminantProperty : 1;

    SymbolLinks() noexcept : referencedFlags(0), isDiscriminantProperty(0) {}

    const SymbolLinksExtra& extra() const noexcept { return extra_.read(); }
    SymbolLinksExtra& writeExtra() { return extra_.write(); }
    void setNameType(Type* t)
    {
        if (t != property.read().nameType)
            property.write().nameType = t;
    }

private:
    Rare<SymbolLinksExtra> extra_;
};

}  // namespace tsc
}  // namespace internal
}  // namespace script
