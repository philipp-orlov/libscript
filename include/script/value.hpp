// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// libscript -- a script value as seen from C++.
//
// `Value` is a 16-byte tagged union shared by every language the library
// runs. Primitives live inline; strings, symbols, objects, arrays and
// functions are reference-counted pointers into the owning Context's heap.
// Copying a Value is a refcount bump; holding one keeps the referent alive.
//
// The statically typed languages know which arithmetic to emit and use the
// tag only for boxing and the embedding boundary; the dynamic languages
// inspect it on every operation. Numbers produced by a dynamic language are
// always `Double`; a host may hand any numeric tag to any language.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "script/error.hpp"

namespace script {

namespace detail {
struct GCObject;
struct Access;
/// What `decRef` does once a count reaches zero; native code does the counting itself.
void destroyUnreferenced(GCObject*) noexcept;
/// What `incRef` does with a count that was zero: the cell is one that a collector finds, and this is the first holder
/// that the collector does not see.
void noteHeld(GCObject*) noexcept;
/// Where in a cell its count is. `GCObject` checks this; counting is too frequent to be a call, and its definition too
/// much of the engine to bring in here.
inline constexpr std::size_t kCellCountOffset = 8;
inline std::uint32_t& cellCount(GCObject* cell) noexcept
{
    return *reinterpret_cast<std::uint32_t*>(reinterpret_cast<char*>(cell) + kCellCountOffset);
}
inline void incRef(GCObject* cell) noexcept
{
    if (cell && cellCount(cell)++ == 0)
        noteHeld(cell);
}
inline void decRef(GCObject* cell) noexcept
{
    if (cell && --cellCount(cell) == 0)
        destroyUnreferenced(cell);
}
}  // namespace detail

class Context;
class Value;

/// The runtime shape of a value. The narrow integer types (`sbyte` .. `uint`)
/// travel as `Int`; `long`/`ulong` as `Long`. `Undefined` and `Symbol` exist
/// for the ECMAScript languages; a C# program never produces either.
enum class Type : std::uint8_t
{
    Undefined = 0,
    Null,
    Bool,
    Char,
    Int,     ///< sbyte, byte, short, ushort, int, uint
    Long,    ///< long, ulong
    Float,
    Double,  ///< every JavaScript number
    // --- everything below is a heap reference ---
    String,
    BigInt,    ///< a JavaScript bigint
    Symbol,
    Object,    ///< a class instance, or any JavaScript object (arrays and functions included)
    Array,     ///< a C# array
    Delegate,  ///< a C# delegate
};

const char* toString(Type) noexcept;

/// Property attributes, matching the ECMAScript property descriptor bits.
enum class PropertyFlags : std::uint8_t
{
    None = 0,
    Writable = 1u << 0,
    Enumerable = 1u << 1,
    Configurable = 1u << 2,
    Default = Writable | Enumerable | Configurable,
    ReadOnly = Enumerable,
    Hidden = Writable | Configurable,
};
constexpr PropertyFlags operator|(PropertyFlags a, PropertyFlags b) noexcept
{
    return PropertyFlags(std::uint8_t(a) | std::uint8_t(b));
}
constexpr bool operator&(PropertyFlags a, PropertyFlags b) noexcept
{
    return (std::uint8_t(a) & std::uint8_t(b)) != 0;
}

// ---------------------------------------------------------------- value ---

class Value
{
public:
    Value() noexcept : tag_(Type::Null), long_(0) {}
    ~Value()
    {
        if (heap())
            detail::decRef(obj_);
    }

    Value(const Value& o) noexcept : tag_(o.tag_), long_(o.long_)
    {
        if (heap())
            detail::incRef(obj_);
    }
    Value(Value&& o) noexcept : tag_(o.tag_), long_(o.long_)
    {
        // The whole of it: native code reads the payload of a reference without looking at the tag.
        o.tag_ = Type::Null;
        o.long_ = 0;
    }
    Value& operator=(const Value& o) noexcept
    {
        Value tmp(o);
        swap(tmp);
        return *this;
    }
    Value& operator=(Value&& o) noexcept
    {
        if (this != &o) {
            Value tmp(std::move(o));
            swap(tmp);
        }
        return *this;
    }
    void swap(Value& o) noexcept
    {
        std::swap(tag_, o.tag_);
        std::swap(long_, o.long_);
    }

    Value(std::nullptr_t) noexcept : Value() {}
    Value(bool b) noexcept : tag_(Type::Bool), long_(0) { bool_ = b; }
    Value(char16_t c) noexcept : tag_(Type::Char), long_(0) { int_ = std::int32_t(c); }
    Value(std::int32_t i) noexcept : tag_(Type::Int), long_(0) { int_ = i; }
    Value(std::uint32_t u) noexcept : tag_(Type::Int), long_(0) { int_ = std::int32_t(u); }
    Value(std::int64_t l) noexcept : tag_(Type::Long), long_(l) {}
    Value(std::uint64_t u) noexcept : tag_(Type::Long), long_(std::int64_t(u)) {}
    Value(float f) noexcept : tag_(Type::Float), long_(0) { float_ = f; }
    Value(double d) noexcept : tag_(Type::Double), long_(0) { double_ = d; }
    /// Strings are heap cells, so they need the Context that owns the heap:
    /// use `ctx.str("text")`, `ctx.value("text")` or a templated setter.
    Value(const char*) = delete;

    static Value null() noexcept { return Value(); }
    static Value undefined() noexcept
    {
        Value v;
        v.tag_ = Type::Undefined;
        return v;
    }

    // ------------------------------------------------------------ kinds ---

    Type type() const noexcept { return tag_; }
    bool isUndefined() const noexcept { return tag_ == Type::Undefined; }
    bool isNull() const noexcept { return tag_ == Type::Null; }
    bool isNullish() const noexcept { return tag_ <= Type::Null; }
    bool isBool() const noexcept { return tag_ == Type::Bool; }
    bool isChar() const noexcept { return tag_ == Type::Char; }
    bool isInt() const noexcept { return tag_ == Type::Int; }
    bool isLong() const noexcept { return tag_ == Type::Long; }
    bool isFloat() const noexcept { return tag_ == Type::Float; }
    bool isDouble() const noexcept { return tag_ == Type::Double; }
    bool isNumber() const noexcept { return tag_ >= Type::Int && tag_ <= Type::Double; }
    bool isString() const noexcept { return tag_ == Type::String; }
    bool isBigInt() const noexcept { return tag_ == Type::BigInt; }
    bool isSymbol() const noexcept { return tag_ == Type::Symbol; }
    bool isObject() const noexcept { return tag_ == Type::Object; }
    bool isReference() const noexcept { return tag_ >= Type::String; }
    /// A C# array or a JavaScript array.
    bool isArray() const noexcept;
    /// A delegate or a JavaScript function: something `call` accepts.
    bool isFunction() const noexcept;
    /// A `System.Exception` or an `Error` instance.
    bool isError() const noexcept;
    bool isPromise() const noexcept;
    /// True when the object wraps a C++ instance registered through `Class<T>`.
    bool isNative() const noexcept;
    /// A JavaScript `ArrayBuffer` or `SharedArrayBuffer`; a typed array; a `DataView`; a `Proxy`.
    bool isArrayBuffer() const noexcept;
    bool isTypedArray() const noexcept;
    bool isDataView() const noexcept;
    bool isProxy() const noexcept;

    /// The bytes of a JavaScript buffer, in place.
    struct Bytes
    {
        std::uint8_t* data = nullptr;
        std::size_t size = 0;
    };
    /// The bytes of an `ArrayBuffer`, or the window of a typed array or a `DataView` on its buffer. A detached buffer
    /// has none. Good until the program runs again: a resize or a transfer moves or frees them. Throws
    /// `Error(TypeError)` for any other value.
    Bytes bytes() const;
    /// Take the bytes of an `ArrayBuffer` away from the script, without a copy (of more than 8 KiB): the buffer is detached as by
    /// `transfer()` and the caller owns `*data` (`*size` bytes), to give back with `(*release)(*data, *owner)` from any
    /// thread, at any time, the context gone or not. A buffer without bytes gives `*data == nullptr` and no `*release`.
    /// Throws `Error(TypeError)` for a value that is not an ArrayBuffer, a detached one or a SharedArrayBuffer.
    void takeBytes(void** data, std::size_t* size, void (**release)(void* data, void* owner), void** owner) const;
    /// The memory of a `SharedArrayBuffer`, for `Context::newSharedArrayBuffer` of another context: it lives as long as
    /// a buffer or the pointer refers to it. The other buffer has the byte length this one has now. Call it on the
    /// thread of this value's context. Throws `Error(TypeError)` for any other value.
    std::shared_ptr<void> shareBytes() const;

    enum class PromiseState : std::uint8_t
    {
        Pending,
        Fulfilled,
        Rejected,
    };
    /// The state of a JavaScript promise; `*result`, when given, receives the value or reason of a settled one. Throws
    /// `Error(TypeError)` for any other value.
    PromiseState promiseState(Value* result = nullptr) const;

    /// The runtime type name: "System.Int32", "Geometry.Point", "object", "function".
    std::string typeName() const;
    /// The heap this value belongs to, or nullptr for a primitive.
    Context* context() const noexcept;

    // ------------------------------------------------------- conversion ---

    /// Truthiness: false for `null`, `undefined`, `false`, zero, NaN and the
    /// empty string; true for everything else. Never runs script.
    bool toBool() const noexcept;
    /// Numeric conversions. Integers truncate towards zero the way a cast
    /// does; a JavaScript object goes through its `valueOf` and may throw.
    /// (A number a script made is a double, and nearly always what is asked for: answered here, the rest out of line.)
    std::int32_t toInt() const
    {
        if (tag_ == Type::Double && double_ >= -2147483648.0 && double_ <= 2147483647.0)
            return std::int32_t(double_);
        return tag_ == Type::Int ? int_ : toIntSlow();
    }
    std::int64_t toLong() const;
    double toDouble() const { return tag_ == Type::Double ? double_ : toDoubleSlow(); }
    /// `ToString()`, encoded as UTF-8. May run a user `ToString`/`toString`
    /// override and therefore throw. A primitive with no heap behind it prints
    /// the way JSON would: `true`, `null`, `undefined`, `1e+21`.
    std::string toString() const;
    /// A string value's UTF-16 units, without a copy: valid while this value lives. Empty for a value that is no
    /// string (no conversion is made).
    std::u16string_view units() const;
    /// The characters of a string that is kept as bytes (`Context::strFill8`), each one a character below 256; `data()`
    /// is null for any other value, and for a string kept as UTF-16 units. Nothing is copied or converted. The view
    /// is good while this value lives and until anything reads the string's units (`units`, a script).
    std::string_view latin1() const noexcept;
    /// A string's UTF-8 (as `toString` makes it) written to `out` when it fits in `room` bytes; returns its length
    /// (written or not), or ~0 for a value that is no string: use `toString`. Makes nothing, and a rope is not joined.
    std::size_t copyUtf8(char* out, std::size_t room) const noexcept;
    /// A string's UTF-8 written at `out`, which has room for `utf8Length()` bytes; returns the end of what was written
    /// (`out` for a value that is no string). Makes nothing, and a rope is not joined.
    char* putUtf8(char* out) const noexcept;
    /// A string's characters written at `out`, which has room for `stringLength()` bytes, while they are ASCII: whether all
    /// are. For text that most likely is, in place of `utf8Length` and `putUtf8`.
    bool putAscii(char* out) const noexcept;
    /// The length of a string's UTF-8, as `toString` makes it, counted without a copy; ~0 for a value that is no string.
    std::size_t utf8Length() const noexcept;
    /// A string's UTF-8 handed to `sink(context, data, size)` in one or more pieces, with nothing made: a rope is walked
    /// a piece at a time (not joined), characters are transcoded through a buffer on the stack, and a long run of ASCII
    /// kept as bytes is passed as it is. The pieces are good only during the call. False, and nothing written, for a
    /// value that is no string. The sink must not run script or change the string.
    bool writeUtf8(void (*sink)(void* context, const char* data, std::size_t size), void* context) const;
    /// The same with any callable `sink(const char* data, std::size_t size)`.
    template <class Sink>
    bool writeUtf8(Sink&& sink) const
    {
        using S = std::remove_reference_t<Sink>;
        return writeUtf8([](void* c, const char* data, std::size_t size) { (*static_cast<S*>(c))(data, size); },
                         const_cast<void*>(static_cast<const void*>(&sink)));
    }
    /// The length of a string in UTF-16 units, with no look at its characters; 0 for any other value.
    std::size_t stringLength() const noexcept;
    /// A short, human-readable form for logs: strings are quoted, objects
    /// show their members one level deep.
    std::string inspect() const;
    /// `JSON.stringify(value, null, indent)` for JavaScript values and
    /// primitives. Returns "" for `undefined`.
    std::string toJson(int indent = 0) const;
    /// `toJson`, handed to `sink(context, data, size)` as UTF-8 in pieces of up to 64 KiB instead of made into one string:
    /// a JavaScript value of the VM core is written with a buffer of fixed size whatever the length of its text. Nothing
    /// for `undefined`. When a `toJSON` throws, what came before has been written already. The sink must not run script.
    void writeJson(void (*sink)(void* context, const char* data, std::size_t size), void* context, int indent = 0) const;
    /// The same with any callable `sink(const char* data, std::size_t size)`.
    template <class Sink>
    void writeJson(Sink&& sink, int indent = 0) const
    {
        using S = std::remove_reference_t<Sink>;
        writeJson([](void* c, const char* data, std::size_t size) { (*static_cast<S*>(c))(data, size); },
                  const_cast<void*>(static_cast<const void*>(&sink)), indent);
    }

    /// Identity: the same heap cell, or equal primitives of the same tag.
    bool sameReference(const Value& o) const noexcept;
    /// `===`: value equality for primitives and strings, identity for the rest.
    bool strictEquals(const Value& o) const noexcept;
    /// The language's own equality: `Object.Equals` for a C# value, `==` for
    /// a JavaScript one.
    bool equals(const Value& o) const;
    friend bool operator==(const Value& a, const Value& b) noexcept { return a.strictEquals(b); }
    friend bool operator!=(const Value& a, const Value& b) noexcept { return !a.strictEquals(b); }

    // ----------------------------------------------------------- members ---

    /// Read a field, property or JavaScript property by name. A C# type with
    /// no such member throws `ArgumentException`; a missing JavaScript
    /// property reads as `undefined`. A nullish receiver throws.
    Value get(std::string_view key) const;
    Value get(std::uint32_t index) const;
    Value get(const Value& key) const;
    /// String literals would otherwise be ambiguous between the overloads above.
    Value get(const char* key) const { return get(std::string_view(key)); }

    void set(std::string_view key, const Value& v);
    void set(std::uint32_t index, const Value& v);
    void set(const Value& key, const Value& v);
    void set(const char* key, const Value& v) { set(std::string_view(key), v); }
    /// Convert and store in one step: `obj.set("n", 42)`, `obj.set("s", "hi")`.
    template <class T, std::enable_if_t<!std::is_same_v<std::decay_t<T>, Value>, int> = 0>
    void set(std::string_view key, T&& v);
    template <class T, std::enable_if_t<!std::is_same_v<std::decay_t<T>, Value>, int> = 0>
    void set(const char* key, T&& v);

    bool has(std::string_view key) const;
    /// The member names the runtime type declares, base first; for a
    /// JavaScript object, its own enumerable keys in insertion order.
    std::vector<std::string> keys() const;
    /// Element count of an array, list or string; 0 otherwise.
    std::uint32_t length() const;
    /// The first `max` elements of an array into `out`, in one call (a native that reads its arguments from an
    /// array); a hole is undefined. Returns the array's length, which may be more than `max`. 0 for a value that is
    /// not an array.
    std::uint32_t elements(Value* out, std::uint32_t max) const;
    /// The same from element `from` on: up to `max` of them, for a native that walks a long array a stretch at a time.
    std::uint32_t elements(Value* out, std::uint32_t max, std::uint32_t from) const;
    /// The bytes of the elements of a JavaScript array from `from` on, up to `max` of them, as long as each is a
    /// `Uint8Array` (a hole or anything else ends them): how many were written. `length` gets the array's length (0 for a
    /// value that is no array). No value is made for an element; the bytes are good as those of `bytes()` are.
    std::uint32_t elementBytes(Bytes* out, std::uint32_t max, std::uint32_t from, std::uint32_t* length) const;
    /// Append to a JavaScript array or a `List<T>`.
    void push(const Value& v);

    // ------------------------------------------------ JavaScript objects ---

    void defineProperty(std::string_view key, const Value& v, PropertyFlags flags);
    void defineAccessor(std::string_view key, const Value& getter, const Value& setter,
                        PropertyFlags flags = PropertyFlags::Configurable | PropertyFlags::Enumerable);
    bool hasOwn(std::string_view key) const;
    bool remove(std::string_view key);  ///< `delete object[key]`
    Value prototype() const;
    void setPrototype(const Value& proto);

    // --------------------------------------------------------- callable ---

    /// Invoke a delegate or a function. Throws when the value is not callable.
    Value call(const std::vector<Value>& args = {}) const;
    /// The same with `count` arguments at `args`: no vector is made (a host that calls a function for every event).
    Value call(const Value* args, std::size_t count) const;
    Value callWithThis(const Value& thisValue, const std::vector<Value>& args) const;
    Value callWithThis(const Value& thisValue, const Value* args, std::size_t count) const;
    /// `this.Method(args...)`; a C# overload is picked from the arguments.
    Value invoke(std::string_view method, const std::vector<Value>& args = {}) const;
    Value invoke(std::string_view method, const Value* args, std::size_t count) const;
    /// `new f(args...)` for a JavaScript constructor.
    Value construct(const std::vector<Value>& args = {}) const;
    Value construct(const Value* args, std::size_t count) const;
    /// Convert every argument, then call: `fn(1, "two", true)`.
    template <class... A>
    Value operator()(A&&... args) const;

    // ----------------------------------------------------------- native ---

    /// The wrapped C++ instance if this object was created for `typeKey`,
    /// else nullptr. Prefer `Value::as<T*>()` from binding.hpp.
    void* nativeHandle(const void* typeKey) const noexcept;
    template <class T>
    T as() const;

    // --------------------------------------------------------- identity ---

    /// The cell of a string, object, array or function: one address for every Value of it while it lives, nullptr for
    /// anything else. It keeps nothing alive, which is what a host table of objects it must not hold (a cache of the
    /// wrappers it made) keeps, with the `type()`.
    const void* identity() const noexcept { return heap() ? obj_ : nullptr; }
    /// The value whose `type()` and `identity()` these were, as a new reference. Only while it lives: the table drops
    /// the entry from a finalizer of that very object (`Context::native`, `Context::attachNative`, the data of a host
    /// function), which runs before its cell goes. (A cell whose count is zero and that waits for the collector's scan
    /// is alive: the scan frees only what is still at zero.)
    static Value fromIdentity(Type type, const void* identity) noexcept
    {
        Value v;
        if (identity) {
            v.tag_ = type;
            v.obj_ = static_cast<detail::GCObject*>(const_cast<void*>(identity));
            detail::incRef(v.obj_);
        }
        return v;
    }

private:
    std::int32_t toIntSlow() const;
    double toDoubleSlow() const;
    bool heap() const noexcept { return tag_ >= Type::String; }

    Type tag_;
    union
    {
        bool bool_;
        std::int32_t int_;
        std::int64_t long_;
        float float_;
        double double_;
        detail::GCObject* obj_;
    };
    friend struct detail::Access;
};

static_assert(sizeof(Value) <= 16, "Value should stay pointer+tag sized");

// ------------------------------------------------------------ exception ---

/// A script exception that escaped into C++. `value()` is the exception
/// object: a `System.Exception` instance or whatever the script threw.
///
/// An exception naturally outlives the scope it unwinds through, and often
/// the Context that scope owned. The value is released only while its Context
/// is alive; afterwards `value()` reads as `null`.
class Exception : public Error
{
public:
    Exception(ErrorCode code, std::string message, Value value, std::string stack);
    ~Exception() override;
    Exception(const Exception&);
    Exception& operator=(const Exception&);

    const Value& value() const noexcept { return value_; }
    /// Newline-separated call stack captured where the throw happened.
    const std::string& stack() const noexcept { return stack_; }

private:
    void release() noexcept;

    Value value_;
    std::string stack_;
    std::weak_ptr<const bool> alive_;  ///< set while the value's Context exists
};

}  // namespace script
