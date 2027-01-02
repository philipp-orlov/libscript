// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// What every cell of the vm core starts with: sixteen bytes, the count at offset 8 where `script::Value` expects it.
//
// An old cell (`detail::GCObject`) starts with a virtual table pointer, whose byte 7 is zero for an address below 2^56.
// A new cell has `0x80 | Kind` there, which is how shared code tells the families apart. There are no virtual functions
// on a new cell: destroying one, listing its children and sizing it are `switch`es on its kind in src/vm/cell.cpp.
#pragma once

#include <cstddef>
#include <cstdint>

#include "script/internal/vm/value.hpp"

namespace script {
namespace internal {
namespace vm {

enum class Kind : std::uint8_t
{
    Object = 1,  ///< any JavaScript object; `cls` says which
    Box,         ///< a captured variable
    GetterSetter,
};

/// What an object is. Only the first three have a struct in this phase; the rest are named so a class has one number.
enum class ObjClass : std::uint8_t
{
    Plain = 0,
    Array,
    Function,
    Error,
    Boolean,
    Number,
    String,
    Symbol,
    BigInt,
    Date,
    RegExp,
    Map,
    Set,
    WeakMap,
    WeakSet,
    Promise,
    ArrayBuffer,
    TypedArray,
    DataView,
    Proxy,
    Iterator,
    Arguments,
    Generator,
    Global,
    Native,
    RegExpCell,  ///< a RegExp whose state is in its cell (`JSObject::embeddedState`); a subclass instance is `RegExp`
    /// An `Arguments` object whose `length` was written or that was given an index at or past it (`slowArguments`):
    /// a `JSArray` cell with no elements, every index and `length` an ordinary property kept by name.
    SlowArguments,
    /// An array with an index or a `length` too far past its elements for them to be kept in a row (`makeSparse`): a
    /// `JSArray` cell with no elements, every index and `length` an ordinary property kept by name. It stays one. Code
    /// that asks for an `Array` does not get it, and takes the steps the language has for any object.
    SparseArray,
    AsyncGenerator,  ///< as `Generator`, with the requests that wait (`bi::AsyncGenRequests`)
    /// An `Array` by what `JSObject::cls` says, whose elements are stored for what they are (`JSArray`): int32s (or
    /// holes) only, and doubles (or holes) only, unboxed. Only the header's byte tells them from an `Array`: `Array` with
    /// a bit above `kClassMask`.
    IntArray = 0x41,
    NumArray = 0x81,
    /// A `TypedArray` by what `JSObject::cls` says, on an immutable ArrayBuffer: no store changes its elements. Only the
    /// header's byte tells it from a `TypedArray`, so compiled code, which compares that byte, leaves its stores (and its
    /// reads) to the runtime. Below `IntArray`: what is at or above that is an array of int32s or of doubles.
    FixedTypedArray = 0x20 | TypedArray,
};
inline constexpr std::uint8_t kClassMask = 0x1F;
static_assert(std::uint8_t(ObjClass::AsyncGenerator) <= kClassMask, "");

namespace cellflags {
inline constexpr std::uint8_t kImmortal = 1;      ///< never freed: the count starts at 0x40000000
inline constexpr std::uint8_t kFinalizer = 2;     ///< in the list of `VM::needsFinalizer`
inline constexpr std::uint8_t kIsProto = 4;       ///< some shape tree's prototype
inline constexpr std::uint8_t kHasRare = 8;       ///< `slots[-2]` holds a `Rare*`
inline constexpr std::uint8_t kNotExtensible = 16;
inline constexpr std::uint8_t kFrozen = 32;
inline constexpr std::uint8_t kBuffered = 64;     ///< in the old-candidate buffer
inline constexpr std::uint8_t kAcyclic = 128;
}  // namespace cellflags

inline constexpr std::uint32_t kImmortalCount = 0x40000000u;

struct CellHeader
{
    std::uint32_t shape;  ///<  0  ShapeId for objects, 0 otherwise. Native code compares this with an immediate.
    std::uint8_t aux;     ///<  4  objects: the number of inline slots
    std::uint8_t flags;   ///<  5  `cellflags`
    /// 6  ObjClass for objects, `Plain` for others. A string, a symbol or a BigInt has the high bytes of its table of
    /// virtual functions here, which are zero: a cell with any class but `Plain` is an object of it, with no look at `kind`.
    std::uint8_t cls;
    std::uint8_t kind;    ///<  7  0x80 | Kind. Never zero.
    std::uint32_t rc;     ///<  8  how many holders there are that the collector does not see (`script::Value`)
    std::uint8_t gc;      ///< 12  `kHeldGc`, `kLoggedGc`, or 0
    std::uint8_t own8;    ///< 13  of the class: a promise's state (`JSPromise`), else 0
    std::uint16_t own16;  ///< 14  of the class: how many pairs of a promise's functions ran, a function's `nUpvals`, else 0
};
static_assert(sizeof(CellHeader) == 16, "a cell header is sixteen bytes");
static_assert(offsetof(CellHeader, rc) == detail::kCellCountOffset, "the count sits where script::Value counts");

/// `CellHeader::gc` of a cell in `ContextImpl::held`.
inline constexpr std::uint8_t kHeldGc = 1;
/// `CellHeader::gc` of a young cell or an old cell already in `VM::remembered_` for the next nursery micro-sweep.
inline constexpr std::uint8_t kLoggedGc = 2;

/// Whether a cell belongs to the new family.
inline bool isVmCell(const detail::GCObject* cell) noexcept
{
    return (__atomic_load_n(reinterpret_cast<const std::uint8_t*>(cell) + 7, __ATOMIC_RELAXED) & 0x80) != 0;
}
inline CellHeader* headerOf(CellPtr cell) noexcept
{
    return reinterpret_cast<CellHeader*>(cell);
}
inline const CellHeader* headerOf(const detail::GCObject* cell) noexcept
{
    return reinterpret_cast<const CellHeader*>(cell);
}
inline Kind kindOf(const detail::GCObject* cell) noexcept
{
    return Kind(headerOf(cell)->kind & 0x7F);
}

}  // namespace vm
}  // namespace internal
}  // namespace script
