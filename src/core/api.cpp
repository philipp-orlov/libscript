// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The public API: Value, Context, Assembly. Every entry point takes the
// context's lock, decides which engine a value or a source belongs to, and
// hands over.
#if defined(__aarch64__)
#include <arm_neon.h>
#elif defined(__x86_64__)
#include <emmintrin.h>
#include <tmmintrin.h>
#endif
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <sstream>

#include "script/script.hpp"
#include "base/status.hpp"
#include "base/utf16.hpp"
#include "sys/file.hpp"
#include "script/internal/context.hpp"
#include "script/internal/helpers.hpp"
#if SCRIPT_VM
#include "script/internal/vm/host.hpp"
#include "script/internal/code_region.hpp"
#endif

#if SCRIPT_ENGINE_TYPED
#include "script/internal/typed/module.hpp"
#include "script/internal/typed/numconv.hpp"
#include "script/internal/typed/runtime.hpp"
#include "script/internal/typed/vm.hpp"
#endif
#if SCRIPT_VM
#include "script/internal/ecmascript/numconv.hpp"
#endif

namespace script {

using namespace internal;

// ------------------------------------------------------------- versions ---

const char* version() noexcept
{
    return SCRIPT_VERSION;
}

const char* toString(ErrorCode code) noexcept
{
    switch (code) {
        case ErrorCode::Ok: return "Ok";
        case ErrorCode::Exception: return "Exception";
        case ErrorCode::SyntaxError: return "SyntaxError";
        case ErrorCode::CompileError: return "CompileError";
        case ErrorCode::TypeError: return "TypeError";
        case ErrorCode::RangeError: return "RangeError";
        case ErrorCode::ReferenceError: return "ReferenceError";
        case ErrorCode::EvalError: return "EvalError";
        case ErrorCode::UriError: return "URIError";
        case ErrorCode::NullReference: return "NullReferenceException";
        case ErrorCode::InvalidCast: return "InvalidCastException";
        case ErrorCode::IndexOutOfRange: return "IndexOutOfRangeException";
        case ErrorCode::ArgumentException: return "ArgumentException";
        case ErrorCode::ArgumentNull: return "ArgumentNullException";
        case ErrorCode::ArgumentOutOfRange: return "ArgumentOutOfRangeException";
        case ErrorCode::DivideByZero: return "DivideByZeroException";
        case ErrorCode::Overflow: return "OverflowException";
        case ErrorCode::InvalidOperation: return "InvalidOperationException";
        case ErrorCode::NotSupported: return "NotSupportedException";
        case ErrorCode::KeyNotFound: return "KeyNotFoundException";
        case ErrorCode::FormatException: return "FormatException";
        case ErrorCode::InternalError: return "InternalError";
        case ErrorCode::StackOverflow: return "StackOverflowException";
        case ErrorCode::OutOfMemory: return "OutOfMemoryException";
        case ErrorCode::Interrupted: return "Interrupted";
        case ErrorCode::BadImage: return "BadImageFormatException";
    }
    return "Error";
}

const char* exceptionTypeName(ErrorCode code) noexcept
{
    switch (code) {
        case ErrorCode::NullReference: return "System.NullReferenceException";
        case ErrorCode::InvalidCast: return "System.InvalidCastException";
        case ErrorCode::IndexOutOfRange: return "System.IndexOutOfRangeException";
        case ErrorCode::ArgumentException: return "System.ArgumentException";
        case ErrorCode::ArgumentNull: return "System.ArgumentNullException";
        case ErrorCode::ArgumentOutOfRange: return "System.ArgumentOutOfRangeException";
        case ErrorCode::DivideByZero: return "System.DivideByZeroException";
        case ErrorCode::Overflow: return "System.OverflowException";
        case ErrorCode::InvalidOperation: return "System.InvalidOperationException";
        case ErrorCode::NotSupported: return "System.NotSupportedException";
        case ErrorCode::KeyNotFound: return "System.Collections.Generic.KeyNotFoundException";
        case ErrorCode::FormatException: return "System.FormatException";
        case ErrorCode::OutOfMemory: return "System.OutOfMemoryException";
        case ErrorCode::StackOverflow: return "System.StackOverflowException";
        default: return "System.Exception";
    }
}

const char* toString(Type type) noexcept
{
    switch (type) {
        case Type::Undefined: return "undefined";
        case Type::Null: return "null";
        case Type::Bool: return "bool";
        case Type::Char: return "char";
        case Type::Int: return "int";
        case Type::Long: return "long";
        case Type::Float: return "float";
        case Type::Double: return "double";
        case Type::String: return "string";
        case Type::BigInt: return "bigint";
        case Type::Symbol: return "symbol";
        case Type::Object: return "object";
        case Type::Array: return "array";
        case Type::Delegate: return "delegate";
    }
    return "?";
}

std::string Diagnostic::toString() const
{
    std::string out = file + "(" + std::to_string(line);
    if (column)
        out += "," + std::to_string(column);
    out += "): error";
    if (code) {
        const char* prefix = language == Language::CSharp       ? "CS"
                             : language == Language::TypeScript ? "TS"
                             : language == Language::JavaScript ? "JS"
                             : language == Language::Python     ? "PY"
                             : language == Language::C          ? "C"
                             : language == Language::Lua        ? "LUA"
                                                                : "";
        out += std::string(" ") + prefix + std::to_string(code);
    }
    return out + ": " + message;
}

CompileError::CompileError(std::vector<Diagnostic> diagnostics)
    : Error(ErrorCode::CompileError,
            diagnostics.empty() ? "the program did not compile" : diagnostics.front().toString()),
      diagnostics_(std::move(diagnostics))
{}

// ------------------------------------------------------------ exception ---

Exception::Exception(ErrorCode code, std::string message, Value value, std::string stack)
    : Error(code, message), value_(std::move(value)), stack_(std::move(stack))
{
    if (Context* ctx = value_.context())
        alive_ = ctx->impl()->alive;
}

Exception::Exception(const Exception& o)
    : Error(o), stack_(o.stack_), alive_(o.alive_)
{
    if (alive_.expired() && o.value_.isReference())
        value_ = Value();  // the heap is gone; do not touch it
    else
        value_ = o.value_;
}

Exception& Exception::operator=(const Exception& o)
{
    if (this != &o) {
        release();
        Error::operator=(o);
        stack_ = o.stack_;
        alive_ = o.alive_;
        value_ = alive_.expired() && o.value_.isReference() ? Value() : o.value_;
    }
    return *this;
}

Exception::~Exception()
{
    release();
}

/// Forget the value without releasing it when its Context has already torn
/// its heap down: releasing would touch freed memory.
void Exception::release() noexcept
{
    if (value_.isReference() && alive_.expired())
        detail::Access::retag(value_, Type::Null);
}

// -------------------------------------------------------------- helpers ---

namespace {

/// Takes the context lock for the duration of a public call. Reentrant, so a
/// native function calling back into the API does not deadlock.
class Guard
{
public:
    BASE_ALWAYS_INLINE explicit Guard(ContextImpl* impl) : lock_(impl), stack_(impl)
    {
        if (impl)
            ++impl->hostEntries;
    }
    Guard(const Guard&) = delete;
    Guard& operator=(const Guard&) = delete;

private:
    internal::EngineLock lock_;
    internal::EngineStack stack_;
};

GCObject* cellOf(const Value& v) noexcept
{
    GCObject* p = detail::Access::ptr(v);
#if SCRIPT_VM
    // A cell of the vm core has another layout: what reads the old header must not see it.
    if (p && vm::isVmCell(p))
        return nullptr;
#endif
    return p;
}
ContextImpl* contextOf(const Value& v) noexcept
{
#if SCRIPT_VM
    if (vm::host::owns(v))
        return &vm::host::contextOf(v);
#endif
    GCObject* p = cellOf(v);
    return p ? internal::ContextImpl::ofCell(p) : nullptr;
}
[[maybe_unused]] bool isTyped(const Value& v) noexcept
{
    GCObject* p = cellOf(v);
    return p && detail::isTypedCell(internal::cellKind(p));
}

ContextImpl& need(const Value& v, const char* what)
{
    ContextImpl* rt = contextOf(v);
    if (!rt)
        throw Error(ErrorCode::NullReference, std::string(what) + " needs an object or a string");
    return *rt;
}

[[noreturn]] void notSupported(const char* what)
{
    throw Error(ErrorCode::NotSupported, std::string(what) + " is not supported for this value");
}

[[noreturn]] void noEngine(const char* what)
{
    throw Error(ErrorCode::NotSupported,
                std::string(what) + " needs an engine this build of libscript does not contain");
}

/// ECMAScript ToInt32: well defined for every double, including the ones a
/// plain cast is not.
std::int32_t toInt32(double d) noexcept
{
    // Nearly every number asked for as an int32 is one: no call into the math library for it. (A NaN fails both tests.)
    if (d >= -2147483648.0 && d <= 2147483647.0)
        return std::int32_t(d);
    if (!std::isfinite(d))
        return 0;
    d = std::trunc(d);
    d = std::fmod(d, 4294967296.0);
    if (d < 0)
        d += 4294967296.0;
    return std::int32_t(std::uint32_t(d));
}

std::int64_t toInt64(double d) noexcept
{
    if (!std::isfinite(d))
        return 0;
    if (d >= 9223372036854775807.0)
        return std::numeric_limits<std::int64_t>::max();
    if (d <= -9223372036854775808.0)
        return std::numeric_limits<std::int64_t>::min();
    return std::int64_t(d);
}

double stringToDouble(StringView text)
{
#if SCRIPT_VM
    return ecmascript::stringToNumber(text);
#elif SCRIPT_ENGINE_TYPED
    double out = 0;
    return typed::parseDouble(text, out) ? out : std::nan("");
#else
    (void)text;
    return std::nan("");
#endif
}

/// `String(primitive)` for a value with no heap behind it.
std::string primitiveToString(const Value& v)
{
    switch (v.type()) {
        case Type::Undefined: return "undefined";
        case Type::Null: return "null";
        case Type::Bool: return detail::Access::boolean(v) ? "true" : "false";
        case Type::Char: return toUtf8(String(1, Char(detail::Access::i4(v))));
        case Type::Int: return std::to_string(detail::Access::i4(v));
        case Type::Long: return std::to_string(detail::Access::i8(v));
        case Type::Float: return toUtf8(numberToString(detail::Access::r4(v)));
        case Type::Double: return toUtf8(numberToString(detail::Access::r8(v)));
        default: return "";
    }
}

std::string quoteJson(StringView s)
{
    String out;
    appendJsonQuoted(s, out);
    return toUtf8(out);
}

}  // namespace

// ---------------------------------------------------------------- value ---

Context* Value::context() const noexcept
{
    ContextImpl* rt = contextOf(*this);
    return rt ? rt->owner : nullptr;
}

bool Value::isArray() const noexcept
{
#if SCRIPT_VM
    if (vm::host::owns(*this))
        return vm::host::isArray(*this);
#endif
    if (tag_ == Type::Array)
        return true;
    return false;
}

bool Value::isFunction() const noexcept
{
#if SCRIPT_VM
    if (vm::host::owns(*this))
        return vm::host::isFunction(*this);
#endif
    if (tag_ == Type::Delegate)
        return true;
    return false;
}

bool Value::isError() const noexcept
{
#if SCRIPT_VM
    if (vm::host::owns(*this))
        return vm::host::isError(*this);
#endif
    GCObject* cell = cellOf(*this);
    if (!cell || !internal::ContextImpl::ofCell(cell))
        return false;
#if SCRIPT_ENGINE_TYPED
    if (detail::isTypedCell(internal::cellKind(cell))) {
        typed::Runtime* rt = internal::ContextImpl::ofCell(cell)->typedIfAny();
        const typed::TypeInfo* type = typed::typeOfCell(cell);
        return rt && type && rt->types->core().exceptionType &&
               type->derivesFrom(rt->types->core().exceptionType);
    }
#endif
    return false;
}

bool Value::isPromise() const noexcept
{
#if SCRIPT_VM
    if (vm::host::owns(*this))
        return vm::host::promiseState(*this, nullptr) >= 0;
#endif
    return false;
}

bool Value::isArrayBuffer() const noexcept
{
#if SCRIPT_VM
    if (vm::host::owns(*this))
        return vm::host::isArrayBuffer(*this);
#endif
    return false;
}

bool Value::isTypedArray() const noexcept
{
#if SCRIPT_VM
    if (vm::host::owns(*this))
        return vm::host::isTypedArray(*this);
#endif
    return false;
}

bool Value::isDataView() const noexcept
{
#if SCRIPT_VM
    if (vm::host::owns(*this))
        return vm::host::isDataView(*this);
#endif
    return false;
}

bool Value::isProxy() const noexcept
{
#if SCRIPT_VM
    if (vm::host::owns(*this))
        return vm::host::isProxy(*this);
#endif
    return false;
}

Value::Bytes Value::bytes() const
{
#if SCRIPT_VM
    Bytes out;
    if (vm::host::owns(*this) && vm::host::bytes(*this, &out.data, &out.size))
        return out;
#endif
    throw Error(ErrorCode::TypeError, "not an ArrayBuffer, a typed array or a DataView");
}

void Value::takeBytes(void** data, std::size_t* size, void (**release)(void*, void*), void** owner) const
{
#if SCRIPT_VM
    if (vm::host::owns(*this)) {
        const int r = vm::host::takeBytes(*this, data, size, release, owner);
        if (r > 0)
            return;
        if (r < 0)
            throw Error(ErrorCode::TypeError, "the ArrayBuffer is detached or shared");
    }
#endif
    throw Error(ErrorCode::TypeError, "not an ArrayBuffer");
}

std::shared_ptr<void> Value::shareBytes() const
{
#if SCRIPT_VM
    if (vm::host::owns(*this)) {
        if (std::shared_ptr<void> memory = vm::host::shareBytes(*this))
            return memory;
    }
#endif
    throw Error(ErrorCode::TypeError, "not a SharedArrayBuffer");
}

Value::PromiseState Value::promiseState(Value* result) const
{
#if SCRIPT_VM
    if (vm::host::owns(*this)) {
        const int state = vm::host::promiseState(*this, result);
        if (state >= 0)
            return PromiseState(state);
    }
#endif
    (void)result;
    throw Error(ErrorCode::TypeError, "not a promise");
}

bool Value::isNative() const noexcept
{
#if SCRIPT_VM
    if (vm::host::owns(*this))
        return vm::host::isNative(*this);
#endif
    GCObject* cell = cellOf(*this);
    if (!cell)
        return false;
    if (internal::cellKind(cell) == CellKind::Native)
        return true;
    return false;
}

std::string Value::typeName() const
{
#if SCRIPT_VM
    if (vm::host::owns(*this))
        return vm::host::typeName(*this);
#endif
    GCObject* cell = cellOf(*this);
    if (!cell)
        return script::toString(tag_);
#if SCRIPT_ENGINE_TYPED
    if (detail::isTypedCell(internal::cellKind(cell)) || internal::cellKind(cell) == CellKind::String) {
        if (typed::Runtime* rt = internal::ContextImpl::ofCell(cell) ? internal::ContextImpl::ofCell(cell)->typedIfAny() : nullptr)
            return rt->types->describe(typed::typeOf(*rt, *this));
    }
#endif
    if (isFunction())
        return "function";
    return script::toString(tag_);
}

bool Value::toBool() const noexcept
{
    switch (tag_) {
        case Type::Undefined:
        case Type::Null: return false;
        case Type::Bool: return detail::Access::boolean(*this);
        case Type::Char:
        case Type::Int: return detail::Access::i4(*this) != 0;
        case Type::Long: return detail::Access::i8(*this) != 0;
        case Type::Float: return detail::Access::r4(*this) != 0 && !std::isnan(detail::Access::r4(*this));
        case Type::Double:
            return detail::Access::r8(*this) != 0 && !std::isnan(detail::Access::r8(*this));
        case Type::String: return asStringCell(cellOf(*this))->length != 0;
        default: return true;
    }
}

double Value::toDoubleSlow() const
{
    if (tag_ == Type::Double)
        return detail::Access::r8(*this);
#if SCRIPT_VM
    if (vm::host::owns(*this))
        return vm::host::toDouble(*this);
#endif
    if (!heap())
        return tag_ == Type::Undefined ? std::nan("") : numberOf(*this);
    if (tag_ == Type::String)
        return stringToDouble(asStringCell(cellOf(*this))->text());
    return 0;
}

std::int32_t Value::toIntSlow() const
{
    switch (tag_) {
        case Type::Bool: return detail::Access::boolean(*this) ? 1 : 0;
        case Type::Char:
        case Type::Int: return detail::Access::i4(*this);
        case Type::Long: return std::int32_t(detail::Access::i8(*this));
        case Type::Double: return toInt32(detail::Access::r8(*this));
        default: return toInt32(toDouble());
    }
}

std::int64_t Value::toLong() const
{
    switch (tag_) {
        case Type::Bool: return detail::Access::boolean(*this) ? 1 : 0;
        case Type::Char:
        case Type::Int: return detail::Access::i4(*this);
        case Type::Long: return detail::Access::i8(*this);
        case Type::Double: return toInt64(detail::Access::r8(*this));
        default: return toInt64(toDouble());
    }
}

std::u16string_view Value::units() const
{
    if (tag_ != Type::String)
        return {};
#if SCRIPT_VM
    if (vm::host::owns(*this))
        return vm::host::units(*this);
#endif
    GCObject* cell = cellOf(*this);
    if (!cell || internal::cellKind(cell) != CellKind::String)
        return {};
    return asStringCell(cell)->text();
}

std::string_view Value::latin1() const noexcept
{
    if (tag_ != Type::String)
        return {};
    GCObject* cell = cellOf(*this);
    if (!cell || internal::cellKind(cell) != CellKind::String)
        return {};
    const auto* text = asStringCell(cell);
    const std::uint8_t* bytes = text->latin1();
    return bytes ? std::string_view(reinterpret_cast<const char*>(bytes), text->length) : std::string_view();
}

namespace {

/// The string cell of a value, or null.
const StringCell* stringCellOf(const Value& v) noexcept
{
    if (v.type() != Type::String)
        return nullptr;
    GCObject* cell = cellOf(v);
    return cell && internal::cellKind(cell) == CellKind::String ? asStringCell(cell) : nullptr;
}

using base::isHighSurrogate;
using base::isLowSurrogate;

/// Eight bytes at `p` all below 0x80.
inline bool asciiWord(const std::uint8_t* p) noexcept
{
    std::uint64_t w;
    std::memcpy(&w, p, 8);
    return !(w & 0x8080808080808080ull);
}

#if defined(__aarch64__)
/// Sixty-four units at `p` that are all ASCII. (The wide steps of the loops below: a test of one register for them all.)
inline bool asciiUnits64(const std::uint16_t* p) noexcept
{
    const uint16x8x4_t a = vld1q_u16_x4(p), b = vld1q_u16_x4(p + 32);
    const uint16x8_t x = vorrq_u16(vorrq_u16(a.val[0], a.val[1]), vorrq_u16(a.val[2], a.val[3]));
    const uint16x8_t y = vorrq_u16(vorrq_u16(b.val[0], b.val[1]), vorrq_u16(b.val[2], b.val[3]));
    return vmaxvq_u16(vorrq_u16(x, y)) < 0x80;
}
#endif

/// Sixteen units at `p` narrowed to bytes at `out` (written whatever they are): whether all are ASCII.
inline bool narrowAscii16(const Char* p, char* out) noexcept
{
#if defined(__aarch64__)
    const uint16x8_t a = vld1q_u16(reinterpret_cast<const std::uint16_t*>(p));
    const uint16x8_t b = vld1q_u16(reinterpret_cast<const std::uint16_t*>(p + 8));
    vst1q_u8(reinterpret_cast<std::uint8_t*>(out), vcombine_u8(vmovn_u16(a), vmovn_u16(b)));
    return vmaxvq_u16(vorrq_u16(a, b)) < 0x80;
#elif defined(__x86_64__)
    const __m128i a = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p));
    const __m128i b = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + 8));
    const __m128i high = _mm_and_si128(_mm_or_si128(a, b), _mm_set1_epi16(short(0xFF80)));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(out), _mm_packus_epi16(a, b));
    return _mm_movemask_epi8(_mm_cmpeq_epi16(high, _mm_setzero_si128())) == 0xFFFF;
#else
    std::uint32_t all = 0;
    for (int k = 0; k < 16; ++k) {
        all |= p[k];
        out[k] = char(p[k]);
    }
    return all < 0x80;
#endif
}

/// Units from `p` narrowed to bytes at `o`, sixty-four at a time while they are ASCII: how many (0 where there are no wide
/// steps).
inline std::size_t narrowAsciiBlocks([[maybe_unused]] const Char* p, [[maybe_unused]] std::size_t n, [[maybe_unused]] char*& o) noexcept
{
    std::size_t i = 0;
#if defined(__aarch64__)
    for (const auto* q = reinterpret_cast<const std::uint16_t*>(p); i + 64 <= n && asciiUnits64(q + i); i += 64, o += 64) {
        const uint16x8x4_t a = vld1q_u16_x4(q + i), b = vld1q_u16_x4(q + i + 32);
        const auto low = [](uint16x8_t x, uint16x8_t y) { return vuzp1q_u8(vreinterpretq_u8_u16(x), vreinterpretq_u8_u16(y)); };
        const uint8x16x4_t bytes{{low(a.val[0], a.val[1]), low(a.val[2], a.val[3]), low(b.val[0], b.val[1]), low(b.val[2], b.val[3])}};
        vst1q_u8_x4(reinterpret_cast<std::uint8_t*>(o), bytes);
    }
#endif
    return i;
}

/// Where the run of ASCII units that starts at `i` ends: sixteen units at a time, then four units a word.
inline std::size_t asciiUnitsEnd(const Char* p, std::size_t i, std::size_t n) noexcept
{
#if defined(__aarch64__)
    for (; i + 16 <= n; i += 16) {
        const uint16x8_t a = vld1q_u16(reinterpret_cast<const std::uint16_t*>(p + i));
        const uint16x8_t b = vld1q_u16(reinterpret_cast<const std::uint16_t*>(p + i + 8));
        if (vmaxvq_u16(vorrq_u16(a, b)) >= 0x80)
            break;
    }
#elif defined(__x86_64__)
    for (const __m128i mask = _mm_set1_epi16(short(0xFF80)), zero = _mm_setzero_si128(); i + 16 <= n; i += 16) {
        const __m128i a = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + i));
        const __m128i b = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + i + 8));
        if (_mm_movemask_epi8(_mm_cmpeq_epi16(_mm_and_si128(_mm_or_si128(a, b), mask), zero)) != 0xFFFF)
            break;
    }
#endif
    for (std::uint64_t w; i + 4 <= n && (std::memcpy(&w, p + i, 8), !(w & 0xFF80FF80FF80FF80ull));)
        i += 4;
    while (i < n && p[i] < 0x80)
        ++i;
    return i;
}

/// Where the run of ASCII bytes that starts at `i` ends: sixteen at a time, then eight a word.
inline std::size_t asciiBytesEnd(const std::uint8_t* p, std::size_t i, std::size_t n) noexcept
{
#if defined(__aarch64__)
    for (; i + 16 <= n && vmaxvq_u8(vld1q_u8(p + i)) < 0x80; i += 16) {
    }
#elif defined(__x86_64__)
    for (; i + 16 <= n && _mm_movemask_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p + i))) == 0; i += 16) {
    }
#endif
    while (i + 8 <= n && asciiWord(p + i))
        i += 8;
    while (i < n && p[i] < 0x80)
        ++i;
    return i;
}

/// How many of `n` bytes at `p` are 128 and up.
inline std::size_t countHighBytes(const std::uint8_t* p, std::size_t n) noexcept
{
    std::size_t count = 0, i = 0;
#if defined(__aarch64__)
    while (i + 128 <= n) {
        // (four a step in each byte of the two sums)
        uint8x16_t s = vdupq_n_u8(0), t = s;
        for (const std::size_t end = i + 128 * std::min<std::size_t>((n - i) / 128, 63); i < end; i += 128) {
            const uint8x16x4_t a = vld1q_u8_x4(p + i), b = vld1q_u8_x4(p + i + 64);
            s = vaddq_u8(s, vsraq_n_u8(vshrq_n_u8(a.val[0], 7), a.val[1], 7));
            s = vaddq_u8(s, vsraq_n_u8(vshrq_n_u8(a.val[2], 7), a.val[3], 7));
            t = vaddq_u8(t, vsraq_n_u8(vshrq_n_u8(b.val[0], 7), b.val[1], 7));
            t = vaddq_u8(t, vsraq_n_u8(vshrq_n_u8(b.val[2], 7), b.val[3], 7));
        }
        count += vaddlvq_u8(s) + vaddlvq_u8(t);
    }
    while (i + 16 <= n) {
        // (a byte of the sum holds 255 at most: that many vectors, then the sum is taken out)
        std::size_t blocks = (n - i) / 16;
        if (blocks > 255)
            blocks = 255;
        uint8x16_t sum = vdupq_n_u8(0);
        for (const std::size_t end = i + 16 * blocks; i < end; i += 16)
            sum = vsubq_u8(sum, vcltzq_s8(vreinterpretq_s8_u8(vld1q_u8(p + i))));
        count += vaddlvq_u8(sum);
    }
#elif defined(__x86_64__)
    if (i + 16 <= n) {
        const __m128i zero = _mm_setzero_si128(), one = _mm_set1_epi8(1);
        __m128i sum = zero;
        for (; i + 16 <= n; i += 16) {
            const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + i));
            sum = _mm_add_epi64(sum, _mm_sad_epu8(_mm_and_si128(_mm_srli_epi16(v, 7), one), zero));
        }
        count += std::size_t(_mm_cvtsi128_si64(_mm_add_epi64(sum, _mm_unpackhi_epi64(sum, sum))));
    }
#endif
    // (the top bits of eight bytes summed by one multiply)
    for (; i + 8 <= n; i += 8) {
        std::uint64_t w;
        std::memcpy(&w, p + i, 8);
        count += std::size_t((((w >> 7) & 0x0101010101010101ull) * 0x0101010101010101ull) >> 56);
    }
    for (; i < n; ++i)
        count += p[i] >> 7;
    return count;
}

/// Eight characters of one or two bytes each, as sixteen bytes [first, second] a character (the second of a one-byte
/// character is whatever), packed by one table shuffle: for the mask of those that take two, where each byte of the
/// result is among the sixteen (0x80: none, which reads as zero), and how many bytes the result is.
struct Pack12
{
    std::uint8_t at[256][16];
    std::uint8_t size[256];
};
constexpr Pack12 makePack12() noexcept
{
    Pack12 t{};
    for (int m = 0; m < 256; ++m) {
        int k = 0;
        for (int c = 0; c < 8; ++c) {
            t.at[m][k++] = std::uint8_t(2 * c);
            if ((m >> c) & 1)
                t.at[m][k++] = std::uint8_t(2 * c + 1);
        }
        t.size[m] = std::uint8_t(k);
        for (; k < 16; ++k)
            t.at[m][k] = 0x80;
    }
    return t;
}
alignas(16) constexpr Pack12 kPack12 = makePack12();

/// Latin-1 bytes at `p` as UTF-8 at `o`, sixteen at a time: how many of the `n` were read (the rest, fewer than
/// twenty-four, is the caller's). A block of plain ASCII is copied, and sixty-four at a time after it while that
/// holds; any other block is packed by the table, eight characters a shuffle, however its accents lie. Each store is
/// sixteen bytes whatever the block makes: `o` has room for the UTF-8 of all `n`, which is `n` bytes at least, and what
/// a store writes past its block is written again by the blocks after it.
#if defined(__aarch64__)
inline std::size_t latin1Blocks(const std::uint8_t* p, std::size_t n, std::uint8_t*& out) noexcept
{
    static const std::uint8_t kBit[16] = {1, 2, 4, 8, 16, 32, 64, 128, 1, 2, 4, 8, 16, 32, 64, 128};
    const uint8x16_t bit = vld1q_u8(kBit);
    std::uint8_t* o = out;
    std::size_t i = 0;
    while (i + 16 <= n) {
        const uint8x16_t v = vld1q_u8(p + i);
        if (vmaxvq_u8(v) < 0x80) {
            vst1q_u8(o, v);
            i += 16;
            o += 16;
            for (; i + 64 <= n; i += 64, o += 64) {
                const uint8x16_t a = vld1q_u8(p + i), b = vld1q_u8(p + i + 16);
                const uint8x16_t c = vld1q_u8(p + i + 32), d = vld1q_u8(p + i + 48);
                if (vmaxvq_u8(vorrq_u8(vorrq_u8(a, b), vorrq_u8(c, d))) >= 0x80)
                    break;
                vst1q_u8(o, a);
                vst1q_u8(o + 16, b);
                vst1q_u8(o + 32, c);
                vst1q_u8(o + 48, d);
            }
            continue;
        }
        if (n - i < 24)
            break;  // (the second store of this block might pass the end)
        const uint8x16_t two = vcltzq_s8(vreinterpretq_s8_u8(v));
        const uint8x16_t first = vbslq_u8(two, vorrq_u8(vshrq_n_u8(v, 6), vdupq_n_u8(0xC0)), v);
        const uint8x16_t second = vandq_u8(v, vdupq_n_u8(0xBF));
        const uint8x16_t bits = vandq_u8(two, bit);
        const unsigned m0 = vaddv_u8(vget_low_u8(bits)), m1 = vaddv_u8(vget_high_u8(bits));
        vst1q_u8(o, vqtbl1q_u8(vzip1q_u8(first, second), vld1q_u8(kPack12.at[m0])));
        o += kPack12.size[m0];
        vst1q_u8(o, vqtbl1q_u8(vzip2q_u8(first, second), vld1q_u8(kPack12.at[m1])));
        o += kPack12.size[m1];
        i += 16;
    }
    out = o;
    return i;
}

/// UTF-16 units at `p` from `i` as UTF-8 at `o`, eight at a time while all eight are below 0x800 (one or two bytes
/// each) and sixteen units are left (a store is sixteen bytes): where that stopped. It also stops after a block of
/// plain ASCII, which the caller narrows faster.
inline std::size_t pack12Units(const Char* p, std::size_t i, std::size_t n, std::uint8_t*& out) noexcept
{
    static const std::uint8_t kBit[8] = {1, 2, 4, 8, 16, 32, 64, 128};
    const uint8x8_t bit = vld1_u8(kBit);
    std::uint8_t* o = out;
    while (n - i >= 16) {
        const uint16x8_t v = vld1q_u16(reinterpret_cast<const std::uint16_t*>(p + i));
        if (vmaxvq_u16(v) >= 0x800)
            break;
        const uint16x8_t two = vcgeq_u16(v, vdupq_n_u16(0x80));
        // (the two bytes of a unit as the low and high byte of its lane)
        const uint16x8_t pair = vorrq_u16(
            vorrq_u16(vshrq_n_u16(v, 6), vshlq_n_u16(vandq_u16(v, vdupq_n_u16(0x3F)), 8)), vdupq_n_u16(0x80C0));
        const unsigned m = vaddv_u8(vand_u8(vmovn_u16(two), bit));
        vst1q_u8(o, vqtbl1q_u8(vreinterpretq_u8_u16(vbslq_u16(two, pair, v)), vld1q_u8(kPack12.at[m])));
        o += kPack12.size[m];
        i += 8;
        if (!m)
            break;
    }
    out = o;
    return i;
}
#elif defined(__x86_64__)
/// (the shuffle is SSSE3's: every x86-64 processor since 2006 has it, and one without goes the slow way)
inline bool hasShuffle() noexcept
{
    static const bool has = __builtin_cpu_supports("ssse3");
    return has;
}

__attribute__((target("ssse3"))) std::size_t latin1BlocksShuffle(const std::uint8_t* p, std::size_t n,
                                                                  std::uint8_t*& out) noexcept
{
    const __m128i zero = _mm_setzero_si128();
    std::uint8_t* o = out;
    std::size_t i = 0;
    while (i + 16 <= n) {
        const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + i));
        const unsigned m = unsigned(_mm_movemask_epi8(v));
        if (!m) {
            _mm_storeu_si128(reinterpret_cast<__m128i*>(o), v);
            i += 16;
            o += 16;
            for (; i + 64 <= n; i += 64, o += 64) {
                const __m128i a = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + i));
                const __m128i b = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + i + 16));
                const __m128i c = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + i + 32));
                const __m128i d = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + i + 48));
                if (_mm_movemask_epi8(_mm_or_si128(_mm_or_si128(a, b), _mm_or_si128(c, d))))
                    break;
                _mm_storeu_si128(reinterpret_cast<__m128i*>(o), a);
                _mm_storeu_si128(reinterpret_cast<__m128i*>(o + 16), b);
                _mm_storeu_si128(reinterpret_cast<__m128i*>(o + 32), c);
                _mm_storeu_si128(reinterpret_cast<__m128i*>(o + 48), d);
            }
            continue;
        }
        if (n - i < 24)
            break;  // (the second store of this block might pass the end)
        const __m128i two = _mm_cmpgt_epi8(zero, v);
        const __m128i lead = _mm_or_si128(_mm_and_si128(_mm_srli_epi16(v, 6), _mm_set1_epi8(3)), _mm_set1_epi8(char(0xC0)));
        const __m128i first = _mm_or_si128(_mm_and_si128(two, lead), _mm_andnot_si128(two, v));
        const __m128i second = _mm_and_si128(v, _mm_set1_epi8(char(0xBF)));
        const unsigned m0 = m & 0xFF, m1 = m >> 8;
        _mm_storeu_si128(reinterpret_cast<__m128i*>(o),
                         _mm_shuffle_epi8(_mm_unpacklo_epi8(first, second),
                                          _mm_load_si128(reinterpret_cast<const __m128i*>(kPack12.at[m0]))));
        o += kPack12.size[m0];
        _mm_storeu_si128(reinterpret_cast<__m128i*>(o),
                         _mm_shuffle_epi8(_mm_unpackhi_epi8(first, second),
                                          _mm_load_si128(reinterpret_cast<const __m128i*>(kPack12.at[m1]))));
        o += kPack12.size[m1];
        i += 16;
    }
    out = o;
    return i;
}
inline std::size_t latin1Blocks(const std::uint8_t* p, std::size_t n, std::uint8_t*& out) noexcept
{
    return hasShuffle() ? latin1BlocksShuffle(p, n, out) : 0;
}

/// UTF-16 units at `p` from `i` as UTF-8 at `o`, eight at a time while all eight are below 0x800 (one or two bytes
/// each) and sixteen units are left (a store is sixteen bytes): where that stopped. It also stops after a block of
/// plain ASCII, which the caller narrows faster.
__attribute__((target("ssse3"))) std::size_t pack12UnitsShuffle(const Char* p, std::size_t i, std::size_t n,
                                                                 std::uint8_t*& out) noexcept
{
    const __m128i zero = _mm_setzero_si128(), top = _mm_set1_epi16(short(0xF800));
    std::uint8_t* o = out;
    while (n - i >= 16) {
        const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + i));
        if (_mm_movemask_epi8(_mm_cmpeq_epi16(_mm_and_si128(v, top), zero)) != 0xFFFF)
            break;
        const __m128i two = _mm_cmpgt_epi16(v, _mm_set1_epi16(0x7F));
        // (the two bytes of a unit as the low and high byte of its lane)
        const __m128i pair = _mm_or_si128(
            _mm_or_si128(_mm_srli_epi16(v, 6), _mm_slli_epi16(_mm_and_si128(v, _mm_set1_epi16(0x3F)), 8)),
            _mm_set1_epi16(short(0x80C0)));
        const unsigned m = unsigned(_mm_movemask_epi8(_mm_packs_epi16(two, zero)));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(o),
                         _mm_shuffle_epi8(_mm_or_si128(_mm_and_si128(two, pair), _mm_andnot_si128(two, v)),
                                          _mm_load_si128(reinterpret_cast<const __m128i*>(kPack12.at[m]))));
        o += kPack12.size[m];
        i += 8;
        if (!m)
            break;
    }
    out = o;
    return i;
}
inline std::size_t pack12Units(const Char* p, std::size_t i, std::size_t n, std::uint8_t*& out) noexcept
{
    return hasShuffle() ? pack12UnitsShuffle(p, i, n, out) : i;
}
#else
inline std::size_t latin1Blocks(const std::uint8_t*, std::size_t, std::uint8_t*&) noexcept
{
    return 0;
}
inline std::size_t pack12Units(const Char*, std::size_t i, std::size_t, std::uint8_t*&) noexcept
{
    return i;
}
#endif

#if !defined(__x86_64__) && !defined(__aarch64__)
/// The bytes sixteen units at `p` take in UTF-8, when none of them is a surrogate; -1 when one is.
inline int utf8More16(const Char* p) noexcept
{
    int n = 16;
    for (int k = 0; k < 16; ++k) {
        const std::uint32_t c = p[k];
        if ((c & 0xF800) == base::kFirstSurrogate)
            return -1;
        n += (c >= 0x80) + (c >= 0x800);
    }
    return n;
}
#endif

/// From unit `i` of `n` at `p`, sixteen units or more at a time: where that stopped, with the bytes those units take in
/// UTF-8 added to `bytes`. It may stop at any step with a surrogate.
inline std::size_t utf8CountRun(const Char* p, std::size_t i, std::size_t n, std::size_t& bytes) noexcept
{
#if defined(__x86_64__)
    // A unit below 0x80 has no bit of 0xFF80, one below 0x800 none of 0xF800: each compare with zero is 0 or -1 in its
    // lane, the lanes sum them (four a step at most, so the sum is taken out every 4096 steps), and the units take 48
    // bytes a step less one for each -1.
    const __m128i top = _mm_set1_epi16(short(0xF800)), sur = _mm_set1_epi16(short(base::kFirstSurrogate)), zero = _mm_setzero_si128();
    const __m128i low = _mm_set1_epi16(short(0xFF80));
    // (plain text first: thirty-two units a step while all are ASCII)
    for (; i + 32 <= n; i += 32, bytes += 32) {
        const __m128i all = _mm_or_si128(_mm_or_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p + i)),
                                                      _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + i + 8))),
                                         _mm_or_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p + i + 16)),
                                                      _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + i + 24))));
        if (_mm_movemask_epi8(_mm_cmpeq_epi16(_mm_and_si128(all, low), zero)) != 0xFFFF)
            break;
    }
    while (i + 16 <= n) {
        __m128i sum = zero;
        std::size_t steps = 0;
        bool stop = false;
        for (; i + 16 <= n && steps < 4096; i += 16, ++steps) {
            const __m128i a = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + i));
            const __m128i b = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + i + 8));
            const __m128i ta = _mm_and_si128(a, top), tb = _mm_and_si128(b, top);
            if (_mm_movemask_epi8(_mm_or_si128(_mm_cmpeq_epi16(ta, sur), _mm_cmpeq_epi16(tb, sur)))) {
                stop = true;
                break;
            }
            sum = _mm_add_epi16(sum, _mm_add_epi16(_mm_add_epi16(_mm_cmpeq_epi16(ta, zero), _mm_cmpeq_epi16(tb, zero)),
                                                   _mm_add_epi16(_mm_cmpeq_epi16(_mm_and_si128(a, low), zero),
                                                                 _mm_cmpeq_epi16(_mm_and_si128(b, low), zero))));
        }
        const __m128i less = _mm_sub_epi16(zero, sum);  // (16384 a lane at most)
        __m128i wide = _mm_add_epi32(_mm_unpacklo_epi16(less, zero), _mm_unpackhi_epi16(less, zero));
        wide = _mm_add_epi32(wide, _mm_shuffle_epi32(wide, 0x4E));
        wide = _mm_add_epi32(wide, _mm_shuffle_epi32(wide, 0xB1));
        bytes += 48 * steps - std::size_t(std::uint32_t(_mm_cvtsi128_si32(wide)));
        if (stop)
            break;
    }
#else
#if defined(__aarch64__)
    const auto* q = reinterpret_cast<const std::uint16_t*>(p);
    // Of each unit: one byte, one more from 0x80 on, one more from 0x800 on: the top bits of the unit, and of its sixteenth,
    // as bytes that stop at 255. A surrogate is below 0x800 once `kFirstSurrogate` is taken out of it.
    const uint16x8_t half = vdupq_n_u16(base::kFirstSurrogate);
    const auto sixteen = [&](uint8x16_t more, uint16x8_t a, uint16x8_t b) {
        more = vsraq_n_u8(more, vqmovn_high_u16(vqmovn_u16(a), b), 7);
        return vsraq_n_u8(more, vqshrn_high_n_u16(vqshrn_n_u16(a, 4), b, 4), 7);
    };
    while (i + 32 <= n) {
        uint8x16_t more = vdupq_n_u8(0);  // (four a step in a lane at most)
        const std::size_t from = i, end = i + 32 * std::min<std::size_t>((n - i) / 32, 63);
        for (; i < end; i += 32) {
            const uint16x8x4_t v = vld1q_u16_x4(q + i);
            const uint16x8_t least = vminq_u16(vminq_u16(veorq_u16(v.val[0], half), veorq_u16(v.val[1], half)),
                                               vminq_u16(veorq_u16(v.val[2], half), veorq_u16(v.val[3], half)));
            if (vminvq_u16(least) < 0x800)
                break;
            more = sixteen(sixteen(more, v.val[0], v.val[1]), v.val[2], v.val[3]);
        }
        bytes += i - from + vaddlvq_u8(more);
        if (i == end)
            continue;
        if (i + 33 > n)
            break;
        // Some are surrogates: three bytes each as any other unit, and two less for a high one with a low one behind it.
        uint16x8_t pairs = vdupq_n_u16(0);  // (less one for each)
        for (std::size_t k = i; k < i + 32; k += 8) {
            const uint16x8_t top = vdupq_n_u16(0xFC00), v = vandq_u16(vld1q_u16(q + k), top), next = vandq_u16(vld1q_u16(q + k + 1), top);
            pairs = vaddq_u16(pairs, vandq_u16(vceqq_u16(v, half), vceqq_u16(next, vdupq_n_u16(0xDC00))));
        }
        const uint16x8x4_t v = vld1q_u16_x4(q + i);
        more = sixteen(sixteen(vdupq_n_u8(0), v.val[0], v.val[1]), v.val[2], v.val[3]);
        bytes += 32 + vaddlvq_u8(more) - 2 * std::size_t(vaddvq_u16(vsubq_u16(vdupq_n_u16(0), pairs)));
        i += 32;
    }
    for (; i + 16 <= n; i += 16) {
        const uint16x8_t a = vld1q_u16(q + i), b = vld1q_u16(q + i + 8);
        if (vminvq_u16(vminq_u16(veorq_u16(a, half), veorq_u16(b, half))) < 0x800)
            break;
        bytes += 16 + vaddlvq_u8(sixteen(vdupq_n_u8(0), a, b));
    }
#else
    for (; i + 16 <= n; i += 16) {
        const int k = utf8More16(p + i);
        if (k < 0)
            break;
        bytes += std::size_t(k);
    }
#endif
#endif
    return i;
}

/// The UTF-8 of a string's pieces in order, as `toUtf8` makes it of the whole: a pair of surrogates is one character even
/// when a rope has its halves in two pieces, a lone one is written as it is. Through a buffer on the stack, handed to the
/// sink when full; a long run of ASCII in a piece of bytes goes to the sink as it is.
struct Utf8Out
{
    void (*sink)(void* context, const char* data, std::size_t size);
    void* context;
    std::uint32_t high = 0;  ///< a high surrogate that ended the last piece
    std::size_t used = 0;
    char buf[4096];  // not cleared: with no constructor, `Utf8Out out{sink, context}` zeroed all 4 KiB on every call

    Utf8Out(void (*s)(void*, const char*, std::size_t), void* c) noexcept : sink(s), context(c) {}

    void flush()
    {
        if (used)
            sink(context, buf, used);
        used = 0;
    }
    void room(std::size_t n)
    {
        if (sizeof buf - used < n)
            flush();
    }
    void put(std::uint32_t c)
    {
        room(4);
        char* o = buf + used;
        if (c < 0x80) {
            o[0] = char(c);
            used += 1;
        } else if (c < 0x800) {
            o[0] = char(0xC0 | (c >> 6));
            o[1] = char(0x80 | (c & 0x3F));
            used += 2;
        } else if (c < 0x10000) {
            o[0] = char(0xE0 | (c >> 12));
            o[1] = char(0x80 | ((c >> 6) & 0x3F));
            o[2] = char(0x80 | (c & 0x3F));
            used += 3;
        } else {
            o[0] = char(0xF0 | (c >> 18));
            o[1] = char(0x80 | ((c >> 12) & 0x3F));
            o[2] = char(0x80 | ((c >> 6) & 0x3F));
            o[3] = char(0x80 | (c & 0x3F));
            used += 4;
        }
    }
    void bytes(const std::uint8_t* p, std::size_t n)
    {
        if (high) {
            put(high);
            high = 0;
        }
        std::size_t i = 0;
        while (i < n) {
            const std::size_t j = asciiBytesEnd(p, i, n);
            if (j - i >= 256) {
                flush();
                sink(context, reinterpret_cast<const char*>(p + i), j - i);
            } else {
                while (i < j) {
                    const std::size_t k = std::min(j - i, sizeof buf - used);
                    std::memcpy(buf + used, p + i, k);
                    used += k;
                    i += k;
                    if (i < j)
                        flush();
                }
            }
            i = j;
            if (i < n)
                put(p[i++]);
        }
    }
    void units(const Char* p, std::size_t n)
    {
        for (std::size_t i = 0; i < n;) {
            if (!high) {
                // a run of ASCII, narrowed into the buffer: sixteen units at a time, then what is left of the run
                while (i + 16 <= n) {
                    if (sizeof buf - used < 16)
                        flush();
                    if (!narrowAscii16(p + i, buf + used))
                        break;
                    used += 16;
                    i += 16;
                }
                const std::size_t j = asciiUnitsEnd(p, i, n);
                while (i < j) {
                    if (used == sizeof buf)
                        flush();
                    const std::size_t k = std::min(j - i, sizeof buf - used);
                    for (std::size_t t = 0; t < k; ++t)
                        buf[used + t] = char(p[i + t]);
                    used += k;
                    i += k;
                }
                if (i == n)
                    break;
            }
            const std::uint32_t c = p[i++];
            if (high) {
                const std::uint32_t h = high;
                high = 0;
                if (isLowSurrogate(c)) {
                    put(base::joinSurrogates(h, c));
                    continue;
                }
                put(h);
            }
            if (isHighSurrogate(c))
                high = c;
            else
                put(c);
        }
    }
    void finish()
    {
        if (high)
            put(high);
        high = 0;
        flush();
    }
};

/// The length `Utf8Out` writes, counted the same way.
struct Utf8Count
{
    std::size_t n = 0;
    bool high = false;
    void bytes(const std::uint8_t* p, std::size_t count)
    {
        if (high)
            n += 3;
        high = false;
        n += count;
        n += countHighBytes(p, count);  // one more byte for each character of 128 and up
    }
    void units(const Char* p, std::size_t count)
    {
        for (std::size_t i = 0; i < count;) {
            // sixteen units at a time while none is a surrogate: a byte each, one more for 0x80 and up, one more for 0x800
            // and up
            if (!high)
                i = utf8CountRun(p, i, count, n);
            // then one by one the sixteen that have one, or the last ones
            for (const std::size_t stop = std::min(count, i + 16); i < stop;) {
                const std::uint32_t c = p[i++];
                if (high) {
                    high = false;
                    if (isLowSurrogate(c)) {
                        n += 4;  // (the pair)
                        continue;
                    }
                    n += 3;
                }
                if (isHighSurrogate(c))
                    high = true;
                else
                    n += 1 + (c >= 0x80) + (c >= 0x800);
            }
        }
    }
};

#if defined(__aarch64__)
/// For the lengths less one of four units in UTF-8 (two bits each, the first unit lowest): where their bytes come from in
/// the 16 bytes of the four, in which each unit has its three bytes at the front of its place.
constexpr auto kPack123 = [] {
    std::array<std::array<std::uint8_t, 16>, 256> t{};
    for (unsigned m = 0; m < 256; ++m) {
        unsigned k = 0;
        for (unsigned u = 0; u < 4; ++u)
            for (unsigned b = 0; b <= ((m >> (2 * u)) & 3) && b < 3; ++b)
                t[m][k++] = std::uint8_t(4 * u + b);
        while (k < 16)
            t[m][k++] = 255;
    }
    return t;
}();

/// Units from `i` on as UTF-8 at `o`, eight in a step, up to a step with a surrogate or after one without a unit of three
/// bytes; gives where it stopped. (A step writes at most 32 bytes: 32 units are left, which take a byte each at least.)
[[gnu::noinline]] std::size_t pack123Units(const Char* p, std::size_t i, std::size_t n, char*& o) noexcept
{
    auto* out = reinterpret_cast<std::uint8_t*>(o);
    for (bool more = true; more && i + 32 <= n; i += 8) {
        const uint16x8_t v = vld1q_u16(reinterpret_cast<const std::uint16_t*>(p + i));
        if (vmaxvq_u16(vceqq_u16(vandq_u16(v, vdupq_n_u16(0xF800)), vdupq_n_u16(base::kFirstSurrogate))))
            break;
        const uint8x8_t low = vmovn_u16(v), is1 = vmovn_u16(vcltq_u16(v, vdupq_n_u16(0x80))), is12 = vmovn_u16(vcltq_u16(v, vdupq_n_u16(0x800)));
        const uint8x8_t last = vorr_u8(vand_u8(low, vdup_n_u8(0x3F)), vdup_n_u8(0x80)), six = vand_u8(vshrn_n_u16(v, 6), vdup_n_u8(0x3F));
        const uint8x8_t top = vorr_u8(vmovn_u16(vshrq_n_u16(v, 12)), vdup_n_u8(0xE0));
        const uint8x8_t b0 = vbsl_u8(is1, low, vbsl_u8(is12, vorr_u8(six, vdup_n_u8(0xC0)), top));
        const uint8x8_t b1 = vbsl_u8(is12, last, vorr_u8(six, vdup_n_u8(0x80)));
        const uint16x8_t firsts = vreinterpretq_u16_u8(vzip1q_u8(vcombine_u8(b0, b0), vcombine_u8(b1, b1)));
        const uint16x8_t thirds = vreinterpretq_u16_u8(vzip1q_u8(vcombine_u8(last, last), vcombine_u8(last, last)));
        const std::uint64_t lengths = vget_lane_u64(vreinterpret_u64_u8(vadd_u8(vadd_u8(is1, is12), vdup_n_u8(2))), 0);  // less one
        const auto four = [&](uint16x8_t bytes, std::uint32_t w) {
            vst1q_u8(out, vqtbl1q_u8(vreinterpretq_u8_u16(bytes), vld1q_u8(kPack123[(w | (w >> 6) | (w >> 12) | (w >> 18)) & 0xFF].data())));
            out += 4 + ((w * 0x01010101u) >> 24);
        };
        more = vget_lane_u64(vreinterpret_u64_u8(is12), 0) != ~std::uint64_t(0);
        four(vzip1q_u16(firsts, thirds), std::uint32_t(lengths));
        four(vzip2q_u16(firsts, thirds), std::uint32_t(lengths >> 32));
    }
    o = reinterpret_cast<char*>(out);
    return i;
}
#endif

/// What `Utf8Out` writes, straight into memory that has room for it (`Utf8Count` says how much).
struct Utf8Direct
{
    char* o;
    std::uint32_t high = 0;
    void put(std::uint32_t cp) noexcept
    {
        if (cp < 0x800) {
            o[0] = char(0xC0 | (cp >> 6));
            o[1] = char(0x80 | (cp & 0x3F));
            o += 2;
        } else if (cp < 0x10000) {
            o[0] = char(0xE0 | (cp >> 12));
            o[1] = char(0x80 | ((cp >> 6) & 0x3F));
            o[2] = char(0x80 | (cp & 0x3F));
            o += 3;
        } else {
            o[0] = char(0xF0 | (cp >> 18));
            o[1] = char(0x80 | ((cp >> 12) & 0x3F));
            o[2] = char(0x80 | ((cp >> 6) & 0x3F));
            o[3] = char(0x80 | (cp & 0x3F));
            o += 4;
        }
    }
    void bytes(const std::uint8_t* p, std::size_t n) noexcept
    {
        if (high) {
            put(high);
            high = 0;
        }
        auto* to = reinterpret_cast<std::uint8_t*>(o);
        std::size_t i = latin1Blocks(p, n, to);
        o = reinterpret_cast<char*>(to);
        // what the blocks left: runs of ASCII a word at a time, the others two bytes each
        while (i < n) {
            const std::size_t j = asciiBytesEnd(p, i, n);
            std::memcpy(o, p + i, j - i);
            o += j - i;
            for (i = j; i < n && p[i] >= 0x80; ++i) {
                o[0] = char(0xC0 | (p[i] >> 6));
                o[1] = char(0x80 | (p[i] & 0x3F));
                o += 2;
            }
        }
    }
    void units(const Char* p, std::size_t n) noexcept
    {
        std::size_t i = 0;
        if (high && n) {
            // the half the piece before ended with: a pair with this one's first unit, or written alone
            const std::uint32_t h = high;
            high = 0;
            if (isLowSurrogate(p[0])) {
                put(base::joinSurrogates(h, p[0]));
                i = 1;
            } else {
                put(h);
            }
        }
        // (how many units go one by one before the blocks are tried again: more each time the blocks read nothing)
        std::size_t slow = 8;
        while (i < n) {
            // a run of ASCII narrowed sixteen units at a time (the sixteen bytes are written whatever they are: there
            // is room, the units take a byte each at least)
            const std::size_t from = i;
            for (; i + 16 <= n && narrowAscii16(p + i, o); i += 16)
                if (o += 16; i - from == 32) {  // a long one
                    const std::size_t more = narrowAsciiBlocks(p + i + 16, n - i - 16, o);
                    i += more;
                }
            // then blocks of units below 0x800, packed by the table
            {
                auto* to = reinterpret_cast<std::uint8_t*>(o);
                const std::size_t j = pack12Units(p, i, n, to);
                o = reinterpret_cast<char*>(to);
                if (j != i) {
                    i = j;
                    slow = 8;
                    continue;
                }
            }
#if defined(__aarch64__)
            // then blocks of units of any length but surrogates
            if (const std::size_t j = pack123Units(p, i, n, o); j != i) {
                i = j;
                slow = 8;
                continue;
            }
#endif
            // then unit by unit: to the end when fewer than sixteen are left
            for (const std::size_t stop = n - i < 16 + slow ? n : i + slow; i < stop;) {
                const std::uint32_t c = p[i++];
                if (c < 0x80) {
                    *o++ = char(c);
                } else if (c < 0x800) {
                    o[0] = char(0xC0 | (c >> 6));
                    o[1] = char(0x80 | (c & 0x3F));
                    o += 2;
                } else if (!isHighSurrogate(c)) {
                    put(c);
                } else if (i == n) {
                    high = c;  // (its other half may start the next piece)
                } else if (isLowSurrogate(p[i])) {
                    put(base::joinSurrogates(c, p[i]));
                    ++i;
                } else {
                    put(c);
                }
            }
            if (slow < 64)
                slow *= 2;
        }
    }
    void finish() noexcept
    {
        if (high)
            put(high);
        high = 0;
    }
};

/// What of a string is ASCII, written straight into memory with room for a byte a character; it stops at the first that is
/// not.
struct AsciiDirect
{
    char* o;
    bool all = true;
    void bytes(const std::uint8_t* p, std::size_t n) noexcept
    {
        std::size_t i = 0;
#if defined(__aarch64__)
        for (; all && i + 64 <= n; i += 64, o += 64) {
            const uint8x16x4_t v = vld1q_u8_x4(p + i);
            vst1q_u8_x4(reinterpret_cast<std::uint8_t*>(o), v);
            all = vmaxvq_u8(vorrq_u8(vorrq_u8(v.val[0], v.val[1]), vorrq_u8(v.val[2], v.val[3]))) < 0x80;
        }
#endif
        all = all && asciiBytesEnd(p, i, n) == n;
        if (all && i < n)
            std::memcpy(o, p + i, n - i);
        o += n - i;
    }
    void units(const Char* p, std::size_t n) noexcept
    {
        std::size_t i = narrowAsciiBlocks(p, n, o);
        for (; i + 16 <= n && narrowAscii16(p + i, o); i += 16)
            o += 16;
        for (; i < n && p[i] < 0x80; ++i)
            *o++ = char(p[i]);
        all = i == n;
    }
};

template <class Walker>
void walkPieces(const StringCell* text, Walker& w)
{
    text->eachPiece(
        [](void* context, const Char* units, const std::uint8_t* bytes, std::size_t count) {
            auto* walker = static_cast<Walker*>(context);
            if (bytes)
                walker->bytes(bytes, count);
            else
                walker->units(units, count);
            return true;
        },
        &w);
}

}  // namespace

bool Value::writeUtf8(void (*sink)(void* context, const char* data, std::size_t size), void* context) const
{
    const StringCell* text = stringCellOf(*this);
    if (!text)
        return false;
    Utf8Out out{sink, context};
    walkPieces(text, out);
    out.finish();
    return true;
}

std::size_t Value::utf8Length() const noexcept
{
    const StringCell* text = stringCellOf(*this);
    if (!text)
        return ~std::size_t(0);
    Utf8Count count;
    walkPieces(text, count);
    return count.n + (count.high ? 3 : 0);
}

std::size_t Value::copyUtf8(char* out, std::size_t room) const noexcept
{
    const std::size_t n = utf8Length();
    if (n == ~std::size_t(0) || n > room)
        return n;
    putUtf8(out);
    return n;
}

bool Value::putAscii(char* out) const noexcept
{
    const StringCell* text = stringCellOf(*this);
    if (!text)
        return false;
    AsciiDirect to{out};
    text->eachPiece(
        [](void* context, const Char* units, const std::uint8_t* bytes, std::size_t count) {
            auto* w = static_cast<AsciiDirect*>(context);
            if (bytes)
                w->bytes(bytes, count);
            else
                w->units(units, count);
            return w->all;
        },
        &to);
    return to.all;
}

char* Value::putUtf8(char* out) const noexcept
{
    const StringCell* text = stringCellOf(*this);
    if (!text)
        return out;
    if (!(text->bits & StringCell::kOutOfLine) && text->length <= 64) {
        // Short and ASCII, as most of what goes to a host function: done in one pass.
        const StringView s = text->text();
        Char all = 0;
        for (std::size_t i = 0; i < s.size(); ++i) {
            out[i] = char(s[i]);
            all |= s[i];
        }
        if (all < 0x80)
            return out + s.size();
    }
    Utf8Direct to{out};
    walkPieces(text, to);
    to.finish();
    return to.o;
}

std::size_t Value::stringLength() const noexcept
{
    if (tag_ != Type::String)
        return 0;
    GCObject* cell = cellOf(*this);
    return cell && internal::cellKind(cell) == CellKind::String ? asStringCell(cell)->length : 0;
}

std::string Value::toString() const
{
    if (const StringCell* text = stringCellOf(*this)) {
        constexpr std::size_t kFew = 64;
        if (text->length <= kFew) {
            char few[3 * kFew];
            return std::string(few, putUtf8(few));
        }
        std::string out(utf8Length(), '\0');
        putUtf8(out.data());
        return out;
    }
#if SCRIPT_VM
    if (vm::host::owns(*this))
        return vm::host::toString(*this);
#endif
    GCObject* cell = cellOf(*this);
    if (!cell)
        return primitiveToString(*this);
#if SCRIPT_VM
    if (internal::cellKind(cell) == CellKind::BigInt)
        return vm::host::bigintText(*this);
#endif
    ContextImpl& rt = need(*this, "toString");
    Guard guard(&rt);
#if SCRIPT_ENGINE_TYPED
    if (detail::isTypedCell(internal::cellKind(cell)))
        return toUtf8(typed::toStringValue(rt.typed(), *this));
#endif
    if (internal::cellKind(cell) == CellKind::Box)
        return static_cast<Box*>(cell)->value.toString();
    return script::toString(tag_);
}

std::string Value::inspect() const
{
#if SCRIPT_VM
    if (vm::host::owns(*this))
        return vm::host::inspect(*this);
#endif
    if (isString())
        return "\"" + toString() + "\"";
    GCObject* cell = cellOf(*this);
    if (!cell)
        return primitiveToString(*this);
    ContextImpl& rt = need(*this, "inspect");
    Guard guard(&rt);
#if SCRIPT_ENGINE_TYPED
    if (detail::isTypedCell(internal::cellKind(cell))) {
        if (internal::cellKind(cell) == CellKind::Array) {
            auto* array = static_cast<typed::CSArray*>(cell);
            std::string out = "[";
            for (std::uint32_t i = 0; i < array->length; ++i) {
                if (i)
                    out += ", ";
                if (i == 16) {
                    out += "...";
                    break;
                }
                out += array->get(i).inspect();
            }
            return out + "]";
        }
        const typed::TypeInfo* type = typed::typeOfCell(cell);
        if (internal::cellKind(cell) == CellKind::Instance && type) {
            auto* instance = static_cast<typed::CSInstance*>(cell);
            std::string out = toUtf8(type->name) + " { ";
            bool first = true;
            for (const typed::TypeInfo* t = type; t; t = t->base) {
                for (const typed::FieldInfo& field : t->fields) {
                    if (!first)
                        out += ", ";
                    first = false;
                    out += toUtf8(field.name) + " = " + instance->at(field.slot).inspect();
                }
            }
            return out + " }";
        }
        return toString();
    }
#endif
    return toString();
}

void Value::writeJson(void (*sink)(void* context, const char* data, std::size_t size), void* context, int indent) const
{
#if SCRIPT_VM
    if (vm::host::owns(*this)) {
        vm::host::writeJson(*this, indent, sink, context);
        return;
    }
#endif
    const std::string text = toJson(indent);
    if (!text.empty())
        sink(context, text.data(), text.size());
}

std::string Value::toJson(int indent) const
{
#if SCRIPT_VM
    if (vm::host::owns(*this))
        return vm::host::toJson(*this, indent);
#endif
    GCObject* cell = cellOf(*this);
    if (!cell) {
        switch (tag_) {
            case Type::Undefined: return "";
            case Type::Float:
            case Type::Double: return std::isfinite(numberOf(*this)) ? primitiveToString(*this) : "null";
            case Type::Char: return quoteJson(String(1, Char(detail::Access::i4(*this))));
            default: return primitiveToString(*this);
        }
    }
    if (internal::cellKind(cell) == CellKind::String)
        return quoteJson(asStringCell(cell)->text());
    (void)indent;
    notSupported("toJson");
}

bool Value::sameReference(const Value& o) const noexcept
{
    if (heap() || o.heap())
        return detail::Access::ptr(*this) == detail::Access::ptr(o) && tag_ == o.tag_;
    return strictEquals(o);
}

bool Value::strictEquals(const Value& o) const noexcept
{
    const bool numeric = (isNumber() || isChar()) && (o.isNumber() || o.isChar());
    if (numeric)
        return numberOf(*this) == numberOf(o);
    if (tag_ != o.tag_)
        return false;
    switch (tag_) {
        case Type::Undefined:
        case Type::Null: return true;
        case Type::Bool: return detail::Access::boolean(*this) == detail::Access::boolean(o);
        case Type::String: {
            auto* a = asStringCell(cellOf(*this));
            auto* b = asStringCell(cellOf(o));
            return a == b || (a && b && a->text() == b->text());
        }
        default: return detail::Access::ptr(*this) == detail::Access::ptr(o);
    }
}

bool Value::equals(const Value& o) const
{
#if SCRIPT_VM
    if (vm::host::owns(*this))
        return strictEquals(o);
#endif
#if SCRIPT_ENGINE_TYPED
    return typed::valueEquals(*this, o);
#else
    return strictEquals(o) || (isNullish() && o.isNullish());
#endif
}

Value Value::get(std::string_view key) const
{
#if SCRIPT_VM
    if (vm::host::owns(*this))
        return vm::host::get(*this, key);
#endif
    ContextImpl& rt = need(*this, "get");
    Guard guard(&rt);
#if SCRIPT_ENGINE_TYPED
    {
        typed::Runtime& t = rt.typed();
        const String name = fromUtf8(key);
        const typed::TypeInfo* type = typed::typeOf(t, *this);
        if (!type)
            throw Error(ErrorCode::NullReference, "the value is null");
        if (const typed::FieldInfo* field = type->findField(name)) {
            if (field->isConst)
                return field->constValue;
            if (field->isStatic)
                return type->assembly ? type->assembly->statics[field->slot] : Value();
            auto* instance = static_cast<typed::CSInstance*>(cellOf(*this));
            return instance ? instance->at(field->slot) : Value();
        }
        if (const typed::PropertyInfo* prop = type->findProperty(name)) {
            if (!prop->getter)
                throw Error(ErrorCode::NotSupported, "the property has no getter");
            Value self = *this;
            return typed::invoke(t, typed::resolveVirtual(t, self, prop->getter), &self, 1);
        }
        throw Error(ErrorCode::ArgumentException, "'" + t.types->describe(type) +
                                                      "' has no member '" + std::string(key) + "'");
    }
#else
    notSupported("get");
#endif
}

Value Value::get(std::uint32_t index) const
{
#if SCRIPT_VM
    if (vm::host::owns(*this))
        return vm::host::get(*this, index);
#endif
    GCObject* cell = cellOf(*this);
    if (!cell)
        throw Error(ErrorCode::NullReference, "the value is null");
    ContextImpl& rt = *internal::ContextImpl::ofCell(cell);
    Guard guard(&rt);
    switch (internal::cellKind(cell)) {
#if SCRIPT_ENGINE_TYPED
        case CellKind::Array: {
            auto* array = static_cast<typed::CSArray*>(cell);
            if (index >= array->length)
                throw Error(ErrorCode::IndexOutOfRange, "the index is outside the array");
            return array->get(index);
        }
        case CellKind::List: {
            auto* list = static_cast<typed::CSList*>(cell);
            if (index >= list->items.size())
                throw Error(ErrorCode::IndexOutOfRange, "the index is outside the list");
            return list->items[index];
        }
#endif
        case CellKind::String: {
            auto* text = asStringCell(cell);
            if (index >= text->length)
                throw Error(ErrorCode::IndexOutOfRange, "the index is outside the string");
            if (const std::uint8_t* narrow = text->latin1())
                return Value(char16_t(narrow[index]));
            return Value(char16_t(text->text()[index]));
        }
        default: notSupported("get by index");
    }
}

Value Value::get(const Value& key) const
{
#if SCRIPT_VM
    if (vm::host::owns(*this))
        return vm::host::get(*this, key);
#endif
    ContextImpl& rt = need(*this, "get");
    Guard guard(&rt);
    if (key.isNumber())
        return get(std::uint32_t(key.toInt()));
    return get(std::string_view(key.toString()));
}

void Value::set(std::string_view key, const Value& v)
{
#if SCRIPT_VM
    if (vm::host::owns(*this))
        return vm::host::set(*this, key, v);
#endif
    ContextImpl& rt = need(*this, "set");
    Guard guard(&rt);
#if SCRIPT_ENGINE_TYPED
    {
        typed::Runtime& t = rt.typed();
        const String name = fromUtf8(key);
        const typed::TypeInfo* type = typed::typeOf(t, *this);
        if (!type)
            throw Error(ErrorCode::NullReference, "the value is null");
        if (const typed::FieldInfo* field = type->findField(name)) {
            if (field->isConst)
                throw Error(ErrorCode::InvalidOperation, "the field is constant");
            if (field->isStatic) {
                if (type->assembly)
                    type->assembly->statics[field->slot] = v;
                return;
            }
            if (auto* instance = static_cast<typed::CSInstance*>(cellOf(*this)))
                instance->at(field->slot) = v;
            return;
        }
        if (const typed::PropertyInfo* prop = type->findProperty(name)) {
            if (!prop->setter)
                throw Error(ErrorCode::NotSupported, "the property has no setter");
            Value args[2] = {*this, v};
            typed::invoke(t, typed::resolveVirtual(t, args[0], prop->setter), args, 2);
            return;
        }
        throw Error(ErrorCode::ArgumentException, "'" + t.types->describe(type) +
                                                      "' has no member '" + std::string(key) + "'");
    }
#else
    (void)v;
    notSupported("set");
#endif
}

void Value::set(std::uint32_t index, const Value& v)
{
#if SCRIPT_VM
    if (vm::host::owns(*this))
        return vm::host::set(*this, index, v);
#endif
    GCObject* cell = cellOf(*this);
    if (!cell)
        throw Error(ErrorCode::NullReference, "the value is null");
    ContextImpl& rt = *internal::ContextImpl::ofCell(cell);
    Guard guard(&rt);
    switch (internal::cellKind(cell)) {
#if SCRIPT_ENGINE_TYPED
        case CellKind::Array: {
            auto* array = static_cast<typed::CSArray*>(cell);
            if (index >= array->length)
                throw Error(ErrorCode::IndexOutOfRange, "the index is outside the array");
            array->set(index, v);
            return;
        }
        case CellKind::List: {
            auto* list = static_cast<typed::CSList*>(cell);
            if (index >= list->items.size())
                throw Error(ErrorCode::IndexOutOfRange, "the index is outside the list");
            list->items[index] = v;
            return;
        }
#endif
        default: notSupported("set by index");
    }
}

void Value::set(const Value& key, const Value& v)
{
#if SCRIPT_VM
    if (vm::host::owns(*this))
        return vm::host::set(*this, key, v);
#endif
    ContextImpl& rt = need(*this, "set");
    Guard guard(&rt);
    if (key.isNumber())
        set(std::uint32_t(key.toInt()), v);
    else
        set(std::string_view(key.toString()), v);
}

bool Value::has(std::string_view key) const
{
#if SCRIPT_VM
    if (vm::host::owns(*this))
        return vm::host::has(*this, key);
#endif
    ContextImpl* rt = contextOf(*this);
    if (!rt)
        return false;
    Guard guard(rt);
#if SCRIPT_ENGINE_TYPED
    {
        const typed::TypeInfo* type = typed::typeOf(rt->typed(), *this);
        const String name = fromUtf8(key);
        return type && (type->findField(name) || type->findProperty(name));
    }
#else
    return false;
#endif
}

std::vector<std::string> Value::keys() const
{
#if SCRIPT_VM
    if (vm::host::owns(*this))
        return vm::host::keys(*this);
#endif
    std::vector<std::string> names;
    ContextImpl* rt = contextOf(*this);
    if (!rt)
        return names;
    Guard guard(rt);
#if SCRIPT_ENGINE_TYPED
    if (isTyped(*this)) {
        const typed::TypeInfo* type = typed::typeOf(rt->typed(), *this);
        for (const typed::TypeInfo* t = type; t; t = t->base) {
            for (const typed::FieldInfo& field : t->fields)
                names.push_back(toUtf8(field.name));
            for (const typed::PropertyInfo& prop : t->props)
                names.push_back(toUtf8(prop.name));
        }
    }
#endif
    return names;
}

std::uint32_t Value::elements(Value* out, std::uint32_t max) const
{
    if (!isArray())
        return 0;
#if SCRIPT_VM
    std::uint32_t count = 0;
    if (vm::host::owns(*this) && vm::host::elements(*this, out, max, &count))
        return count;
#endif
    const std::uint32_t n = length();
    for (std::uint32_t i = 0; i < n && i < max; ++i)
        out[i] = get(i);
    return n;
}

std::uint32_t Value::elements(Value* out, std::uint32_t max, std::uint32_t from) const
{
    if (!isArray())
        return 0;
#if SCRIPT_VM
    std::uint32_t count = 0;
    if (vm::host::owns(*this) && vm::host::elements(*this, out, max, &count, from))
        return count;
#endif
    const std::uint32_t n = length();
    for (std::uint32_t i = from, k = 0; i < n && k < max; ++i, ++k)
        out[k] = get(i);
    return n;
}

std::uint32_t Value::elementBytes(Bytes* out, std::uint32_t max, std::uint32_t from, std::uint32_t* length) const
{
    *length = 0;
#if SCRIPT_VM
    if (vm::host::owns(*this))
        return vm::host::elementBytes(*this, out, max, from, length);
#endif
    (void)out;
    (void)max;
    (void)from;
    return 0;
}

std::uint32_t Value::length() const
{
#if SCRIPT_VM
    if (vm::host::owns(*this))
        return vm::host::length(*this);
#endif
    GCObject* cell = cellOf(*this);
    if (!cell)
        return 0;
    switch (internal::cellKind(cell)) {
        case CellKind::String: return asStringCell(cell)->length;
#if SCRIPT_ENGINE_TYPED
        case CellKind::Array: return static_cast<typed::CSArray*>(cell)->length;
        case CellKind::List: return std::uint32_t(static_cast<typed::CSList*>(cell)->items.size());
#endif
        default: return 0;
    }
}

void Value::push(const Value& v)
{
#if SCRIPT_VM
    if (vm::host::owns(*this))
        return vm::host::push(*this, v);
#endif
    GCObject* cell = cellOf(*this);
    if (!cell)
        throw Error(ErrorCode::NullReference, "the value is null");
    Guard guard(internal::ContextImpl::ofCell(cell));
#if SCRIPT_ENGINE_TYPED
    if (internal::cellKind(cell) == CellKind::List) {
        static_cast<typed::CSList*>(cell)->add(v);
        return;
    }
#endif
    (void)v;
    throw Error(ErrorCode::InvalidCast, "push needs an array or a list");
}


void Value::defineProperty(std::string_view key, const Value& v, PropertyFlags flags)
{
#if SCRIPT_VM
    if (vm::host::owns(*this))
        return vm::host::defineProperty(*this, key, v, flags);
#endif
    (void)key;
    (void)v;
    (void)flags;
    noEngine("defineProperty");
}

void Value::defineAccessor(std::string_view key, const Value& getterFn, const Value& setterFn,
                           PropertyFlags flags)
{
#if SCRIPT_VM
    if (vm::host::owns(*this)) {
        vm::host::defineAccessor(*this, key, getterFn, setterFn, flags);
        return;
    }
#endif
    (void)key;
    (void)getterFn;
    (void)setterFn;
    (void)flags;
    noEngine("defineAccessor");
}

bool Value::hasOwn(std::string_view key) const
{
#if SCRIPT_VM
    if (vm::host::owns(*this))
        return vm::host::hasOwn(*this, key);
#endif
    return has(key);
}

bool Value::remove(std::string_view key)
{
#if SCRIPT_VM
    if (vm::host::owns(*this))
        return vm::host::remove(*this, key);
#endif
    (void)key;
    noEngine("remove");
}

Value Value::prototype() const
{
#if SCRIPT_VM
    if (vm::host::owns(*this))
        return vm::host::prototype(*this);
#endif
    return Value::null();
}

void Value::setPrototype(const Value& proto)
{
#if SCRIPT_VM
    if (vm::host::owns(*this))
        return vm::host::setPrototype(*this, proto);
#endif
    (void)proto;
    noEngine("setPrototype");
}

Value Value::call(const std::vector<Value>& args) const
{
    return callWithThis(Value::undefined(), args);
}

Value Value::call(const Value* args, std::size_t count) const
{
#if SCRIPT_VM
    if (vm::host::owns(*this))
        return vm::host::call(*this, args, count);
#endif
    return callWithThis(Value::undefined(), args, count);
}

Value Value::callWithThis(const Value& thisValue, const std::vector<Value>& args) const
{
    return callWithThis(thisValue, args.data(), args.size());
}

Value Value::callWithThis(const Value& thisValue, const Value* args, std::size_t count) const
{
#if SCRIPT_VM
    if (vm::host::owns(*this))
        return vm::host::call(*this, thisValue, args, count);
#endif
    ContextImpl& rt = need(*this, "call");
    Guard guard(&rt);
#if SCRIPT_ENGINE_TYPED
    if (tag_ == Type::Delegate) {
        ContextImpl::ArgBuffer buffer(rt);
        std::vector<Value>& copy = buffer.args;
        copy.assign(args, args + count);
        return typed::invokeDelegate(rt.typed(), *this, copy.data(), std::uint32_t(copy.size()));
    }
#endif
    (void)thisValue;
    (void)args;
    (void)count;
    throw Error(ErrorCode::NotSupported, "the value is not callable");
}

Value Value::invoke(std::string_view method, const std::vector<Value>& args) const
{
    return invoke(method, args.data(), args.size());
}

Value Value::invoke(std::string_view method, const Value* args, std::size_t count) const
{
#if SCRIPT_VM
    if (vm::host::owns(*this))
        return vm::host::invoke(*this, method, args, count);
#endif
    ContextImpl& rt = need(*this, "invoke");
    Guard guard(&rt);
#if SCRIPT_ENGINE_TYPED
    {
        typed::Runtime& t = rt.typed();
        const typed::TypeInfo* type = typed::typeOf(t, *this);
        if (!type)
            throw Error(ErrorCode::NullReference, "the value is null");
        Vec<typed::MethodInfo*> candidates;
        type->collectMethods(fromUtf8(method), candidates);
        for (typed::MethodInfo* candidate : candidates) {
            if (candidate->params.size() != count)
                continue;
            ContextImpl::ArgBuffer buffer(rt);
            std::vector<Value>& call = buffer.args;
            call.reserve(count + 1);
            if (!candidate->isStatic())
                call.push_back(*this);
            call.insert(call.end(), args, args + count);
            const typed::MethodInfo* target =
                candidate->isStatic() ? candidate : typed::resolveVirtual(t, *this, candidate);
            return typed::invoke(t, target, call.data(), std::uint32_t(call.size()));
        }
        throw Error(ErrorCode::ArgumentException, "no method '" + std::string(method) +
                                                      "' takes " + std::to_string(count) +
                                                      " argument(s)");
    }
#else
    (void)args;
    (void)count;
    notSupported("invoke");
#endif
}

Value Value::construct(const std::vector<Value>& args) const
{
    return construct(args.data(), args.size());
}

Value Value::construct(const Value* args, std::size_t count) const
{
#if SCRIPT_VM
    if (vm::host::owns(*this))
        return vm::host::construct(*this, args, count);
#endif
    (void)args;
    (void)count;
    noEngine("construct");
}

void* Value::nativeHandle(const void* typeKey) const noexcept
{
#if SCRIPT_VM
    if (vm::host::owns(*this))
        return vm::host::nativeHandle(*this, typeKey);
#endif
    GCObject* cell = cellOf(*this);
    if (!cell)
        return nullptr;
    if (internal::cellKind(cell) == CellKind::Native) {
        auto* native = static_cast<NativeCell*>(cell);
        return native->slot.typeKey == typeKey ? native->slot.data : nullptr;
    }
    (void)typeKey;
    return nullptr;
}

// -------------------------------------------------------------- callinfo ---

namespace {

[[noreturn]] void raise(ContextImpl& rt, EngineKind engine, ErrorCode code,
                        const std::string& message)
{
#if SCRIPT_ENGINE_TYPED
    if (engine == EngineKind::Typed)
        typed::throwError(rt.typed(), code, message);
#endif
    (void)rt;
    (void)engine;
    throw Error(code, message);
}

Value makeExceptionFor(ContextImpl& rt, EngineKind engine, ErrorCode code,
                       std::string_view message)
{
#if SCRIPT_ENGINE_TYPED
    if (engine == EngineKind::Typed)
        return rt.typed().makeException(code, fromUtf8(message));
#endif
#if SCRIPT_VM
    if (engine == EngineKind::Vm)
        return vm::host::makeException(rt, code, message);
#endif
    (void)rt;
    (void)engine;
    (void)message;
    noEngine("makeException");
}

}  // namespace

const Value& CallInfo::missing() noexcept
{
    static const Value none = Value::undefined();
    return none;
}

void CallInfo::fail(ErrorCode code, std::string_view message) const
{
    ContextImpl& rt = *ctx_->impl();
    raise(rt, rt.engineFor(Language::Auto), code, std::string(message));
}

// ------------------------------------------------------------- assembly ---

Assembly::Assembly() = default;
Assembly::Assembly(Assembly&&) noexcept = default;
Assembly::Assembly(const Assembly&) = default;
Assembly::Assembly(std::shared_ptr<CompiledUnit> impl) : impl_(std::move(impl)) {}

namespace {

/// Drop a unit under its context's lock: a JavaScript program's constants
/// are heap values, and releasing them races with a thread running in the
/// same context. After the context is gone the unit holds nothing live.
void dropUnit(std::shared_ptr<CompiledUnit>& unit)
{
    if (!unit)
        return;
    const std::shared_ptr<const bool> keep = unit->alive.lock();
    if (keep && unit->context) {
        Guard guard(unit->context);
        unit.reset();
    } else {
        unit.reset();
    }
}

}  // namespace

Assembly::~Assembly()
{
    dropUnit(impl_);
}

Assembly& Assembly::operator=(Assembly&& o) noexcept
{
    if (this != &o) {
        dropUnit(impl_);
        impl_ = std::move(o.impl_);
    }
    return *this;
}

Assembly& Assembly::operator=(const Assembly& o)
{
    if (this != &o) {
        dropUnit(impl_);
        impl_ = o.impl_;
    }
    return *this;
}

const std::string& Assembly::name() const noexcept
{
    static const std::string none;
    return impl_ ? impl_->name : none;
}

Language Assembly::language() const noexcept
{
    return impl_ ? impl_->language : Language::Auto;
}

std::vector<std::string> Assembly::methods() const
{
    return impl_ ? impl_->methods() : std::vector<std::string>();
}

std::string Assembly::entryPoint() const
{
    return impl_ ? impl_->entryPoint() : std::string();
}

std::vector<std::uint8_t> Assembly::serialize() const
{
    if (!impl_)
        return {};
#if SCRIPT_ENGINE_TYPED
    if (auto* image = dynamic_cast<typed::AssemblyImpl*>(impl_.get()))
        return typed::writeImage(*image);
#endif
    std::vector<std::uint8_t> out;
    if (impl_->writeImage(out))
        return out;
    throw Error(ErrorCode::NotSupported,
                std::string("a ") + toString(impl_->language) + " assembly has no portable image");
}

std::size_t Assembly::imageSize() const noexcept
{
    return impl_ ? impl_->imageSize() : 0;
}

// -------------------------------------------------------------- context ---

Context::Context() : Context(Options{}) {}

namespace {

Context::Options withEnvironment(const Context::Options& options)
{
    Context::Options out = options;
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
    if (const char* mode = std::getenv("SCRIPT_JIT")) {
        if (std::strcmp(mode, "eager") == 0) {
            out.jit.mode = JitOptions::Mode::Eager;
            out.compile.native = true;
        } else if (std::strncmp(mode, "tiered:", 7) == 0) {
            out.jit.mode = JitOptions::Mode::Tiered;
            out.jit.threshold = std::uint32_t(std::atoi(mode + 7));
        } else if (std::strcmp(mode, "off") == 0) {
            out.jit.mode = JitOptions::Mode::Off;
        }
    }
#endif
    return out;
}

}  // namespace

Context::Context(const Options& options) : impl_(std::make_unique<ContextImpl>(*this, withEnvironment(options)))
{
    impl_->print = [](std::string_view text, bool isError) {
        std::FILE* out = isError ? stderr : stdout;
        std::fwrite(text.data(), 1, text.size(), out);
    };
    impl_->unhandledRejection = [impl = impl_.get()](const Value& reason, const Value&) {
        std::string text;
        try {
            text = reason.inspect();
        } catch (...) {
            text = "<unprintable>";
        }
        if (impl->print)
            impl->print("Unhandled promise rejection: " + text + "\n", true);
    };
}

Context::~Context() = default;

Context::Context(Context&& other) noexcept : impl_(std::move(other.impl_))
{
    if (impl_)
        impl_->owner = this;
}

Context& Context::operator=(Context&& other) noexcept
{
    if (this != &other) {
        impl_ = std::move(other.impl_);
        if (impl_)
            impl_->owner = this;
    }
    return *this;
}

Context::Lock::Lock(Context& ctx) : ctx_(&ctx)
{
    if (ctx_->impl_->options.threadSafe)
        ctx_->impl_->mtx.lock();
    ++ctx_->impl_->hostEntries;
}

Context::Lock::~Lock()
{
    if (ctx_->impl_->options.threadSafe)
        ctx_->impl_->mtx.unlock();
}

namespace {

/// The front end for a source: named outright, else by the file's extension,
/// else the context's default, else the first one the build contains.
const LanguageInfo& frontEndFor(ContextImpl& rt, std::string_view name, Language requested)
{
    Language language = requested;
    if (language == Language::Auto)
        language = languageOfFile(name);
    if (language == Language::Auto)
        language = rt.options.language;
    if (language == Language::Auto) {
        const auto& table = languageTable();
        if (table.empty())
            throw Error(ErrorCode::NotSupported, "this build of libscript contains no language");
        language = table.front()->id;
    }
    (void)rt;
    const LanguageInfo* info = languageInfo(language);
    if (!info)
        throw Error(ErrorCode::NotSupported, std::string("this build of libscript has no ") +
                                                 toString(language) + " support");
    return *info;
}

const LanguageInfo& frontEndOf(const Assembly& assembly)
{
    if (!assembly)
        throw Error(ErrorCode::ArgumentException, "the assembly is empty");
    const LanguageInfo* info = languageInfo(assembly.language());
    if (!info)
        throw Error(ErrorCode::NotSupported, "the assembly's language is not in this build");
    return *info;
}

std::string readSource(const std::string& path)
{
    try {
        return sys::readWholeFile(path);
    } catch (const base::Error&) {
        throw Error(ErrorCode::ArgumentException, "cannot open '" + path + "'");
    }
}

}  // namespace

std::vector<Diagnostic> Context::diagnose(std::string_view source, std::string_view name,
                                          Assembly* out, Language language)
{
    Guard guard(impl_.get());
    const LanguageInfo& front = frontEndFor(*impl_, name, language);
    impl_->lastEngine = front.engine;
    const bool wasDiagnosing = impl_->diagnosing;
    impl_->diagnosing = (out == nullptr);
    struct ResetDiagnosing
    {
        bool& flag;
        bool saved;
        ~ResetDiagnosing() { flag = saved; }
    } resetDiagnosing{impl_->diagnosing, wasDiagnosing};
    std::vector<Diagnostic> diagnostics;
    std::shared_ptr<CompiledUnit> unit = front.compile(*impl_, source, name, diagnostics);
    if (unit) {
        unit->context = impl_.get();
        unit->alive = impl_->alive;
        if (out)
            *out = Assembly(unit);
    }
    return diagnostics;
}

Assembly Context::compile(std::string_view source, std::string_view name, Language language)
{
    Assembly assembly;
    std::vector<Diagnostic> diagnostics = diagnose(source, name, &assembly, language);
    if (!diagnostics.empty())
        throw CompileError(std::move(diagnostics));
    return assembly;
}

Assembly Context::compileModule(std::string_view source, std::string_view name, ModuleInfo& info,
                                const std::vector<std::string>& scriptParams, Language language, bool lazy)
{
    Guard guard(impl_.get());
    const LanguageInfo& front = frontEndFor(*impl_, name, language);
    if (!front.compileModule)
        throw Error(ErrorCode::NotSupported, std::string(front.name) + " has no modules on this core");
    impl_->lastEngine = front.engine;
    const bool twoStep = info.twoStep, jsx = info.jsx, hostScope = info.hostScope;
    const SourceReplacements* const replace = info.replace;
    info = ModuleInfo{};
    info.twoStep = twoStep;
    info.jsx = jsx;
    info.hostScope = hostScope;
    info.replace = replace;
    std::shared_ptr<CompiledUnit> unit = front.compileModule(*impl_, source, name, scriptParams, info, lazy);
    unit->context = impl_.get();
    unit->alive = impl_->alive;
    return Assembly(unit);
}

Assembly Context::compileModule(ParsedModule&& module, ModuleInfo& info)
{
    Guard guard(impl_.get());
    const LanguageInfo& front = frontEndFor(*impl_, "", Language::JavaScript);
    impl_->lastEngine = front.engine;
    info = ModuleInfo{};
    std::shared_ptr<CompiledUnit> unit = front.compileParsed(*impl_, module, info);
    unit->context = impl_.get();
    unit->alive = impl_->alive;
    return Assembly(unit);
}

Assembly Context::loadImage(const void* data, std::size_t bytes, std::string_view source, std::string_view name,
                            bool bytesStay)
{
    Guard guard(impl_.get());
    const LanguageInfo& front = frontEndFor(*impl_, name, Language::JavaScript);
    if (!front.loadImage)
        return Assembly();
    std::shared_ptr<CompiledUnit> unit = front.loadImage(*impl_, data, bytes, source, name, bytesStay);
    if (!unit)
        return Assembly();
    impl_->lastEngine = front.engine;
    unit->context = impl_.get();
    unit->alive = impl_->alive;
    return Assembly(unit);
}

Assembly Context::compileFile(const std::string& path, Language language)
{
    return compile(readSource(path), path, language);
}

Assembly Context::load(const void* data, std::size_t bytes)
{
    Guard guard(impl_.get());
#if SCRIPT_ENGINE_TYPED
    typed::Runtime& rt = impl_->typed();
    rt.syncHostClasses();
    impl_->lastEngine = EngineKind::Typed;
    auto assembly = typed::readImage(rt, data, bytes);
    // An image does not say which typed language wrote it, and they all run
    // the same way; it belongs to whichever this build has.
    assembly->language = Language::Auto;
    for (Language candidate : {Language::CSharp, Language::C, Language::Cpp}) {
        if (internal::languageInfo(candidate)) {
            assembly->language = candidate;
            break;
        }
    }
    assembly->context = impl_.get();
    assembly->alive = impl_->alive;
    rt.assemblies.push_back(assembly);
    if (rt.jit && (impl_->options.compile.native ||
                   impl_->options.jit.mode == JitOptions::Mode::Eager))
        rt.jit->compileAll(rt, *assembly);
    return Assembly(assembly);
#else
    (void)data;
    (void)bytes;
    noEngine("load");
#endif
}

std::size_t Context::compileNative(const Assembly& assembly)
{
    Guard guard(impl_.get());
#if SCRIPT_ENGINE_TYPED
    auto* image = dynamic_cast<typed::AssemblyImpl*>(assembly.impl());
    typed::Runtime* rt = impl_->typedIfAny();
    if (!image || !rt || !rt->jit)
        return 0;
    return rt->jit->compileAll(*rt, *image);
#else
    (void)assembly;
    return 0;
#endif
}

Value Context::run(const Assembly& assembly, const std::vector<Value>& args)
{
    Guard guard(impl_.get());
    const LanguageInfo& front = frontEndOf(assembly);
    impl_->lastEngine = front.engine;
    return front.run(*impl_, *assembly.impl(), args);
}

Value Context::run(const Assembly& assembly, const Value* args, std::size_t count)
{
    Guard guard(impl_.get());
    ContextImpl::ArgBuffer buffer(*impl_);
    buffer.args.assign(args, args + count);
    return run(assembly, buffer.args);
}

Value Context::call(const Assembly& assembly, std::string_view qualifiedMethod,
                    const std::vector<Value>& args)
{
    return call(assembly, qualifiedMethod, args.data(), args.size());
}

Value Context::call(const Assembly& assembly, std::string_view qualifiedMethod, const Value* args, std::size_t count)
{
    Guard guard(impl_.get());
#if SCRIPT_ENGINE_TYPED
    auto* image = dynamic_cast<typed::AssemblyImpl*>(assembly.impl());
    if (!image)
        throw Error(ErrorCode::ArgumentException, "call needs a C# assembly");
    typed::Runtime& rt = impl_->typed();
    rt.ensureInitialized();
    typed::MethodInfo* method = image->findMethod(fromUtf8(qualifiedMethod));
    if (!method)
        throw Error(ErrorCode::ArgumentException,
                    "no method '" + std::string(qualifiedMethod) + "' in the assembly");
    ContextImpl::ArgBuffer buffer(*impl_);
    std::vector<Value>& call = buffer.args;
    call.assign(args, args + count);
    return typed::invoke(rt, method, call.data(), std::uint32_t(call.size()));
#else
    (void)assembly;
    (void)qualifiedMethod;
    (void)args;
    (void)count;
    noEngine("call");
#endif
}

Value Context::eval(std::string_view source, std::string_view name, Language language)
{
    // One lock across compile, run and the assembly's release, so another
    // thread never sees the heap between them.
    Guard guard(impl_.get());
    Assembly assembly = compile(source, name, language);
    return run(assembly);
}

Value Context::evalFile(const std::string& path, Language language)
{
    Guard guard(impl_.get());
    Assembly assembly = compileFile(path, language);
    return run(assembly);
}

void Context::declare(std::string_view declarations)
{
    Guard guard(impl_.get());
    bool accepted = false;
    for (const LanguageInfo* info : languageTable()) {
        if (info->declare) {
            info->declare(*impl_, declarations);
            accepted = true;
        }
    }
    if (!accepted)
        throw Error(ErrorCode::NotSupported, "no language in this build takes declarations");
}

Value Context::global() const
{
#if SCRIPT_VM
    return vm::host::global(*impl_);
#else
    noEngine("global");
#endif
}

void Context::keepHostGlobals()
{
#if SCRIPT_VM
    vm::host::keepHostGlobals(*impl_);
#else
    noEngine("global");
#endif
}

void Context::setHostGlobal([[maybe_unused]] std::string_view name, [[maybe_unused]] const Value& value)
{
#if SCRIPT_VM
    vm::host::setHostGlobal(*impl_, name, value);
#else
    noEngine("global");
#endif
}

// --------------------------------------------------------------- realms ---

#if SCRIPT_VM
Context::Realm Context::createRealm()
{
    Guard guard(impl_.get());
    return vm::host::createRealm(*impl_);
}

Context::Realm Context::realm() const
{
    return vm::host::currentRealm(*impl_);
}

void Context::releaseRealm(Realm realm)
{
    Guard guard(impl_.get());
    vm::host::releaseRealm(*impl_, realm);
}

Context::RealmScope::RealmScope(Context& ctx, Realm realm) : ctx_(&ctx), back_(vm::host::currentRealm(*ctx.impl_))
{
    if (ctx_->impl_->options.threadSafe)
        ctx_->impl_->mtx.lock();
    if (realm == back_)
        return;
    try {
        vm::host::enterRealm(*ctx_->impl_, realm);
    } catch (...) {
        if (ctx_->impl_->options.threadSafe)
            ctx_->impl_->mtx.unlock();
        throw;
    }
    entered_ = true;
}

Context::RealmScope::~RealmScope()
{
    if (entered_)
        vm::host::leaveRealm(*ctx_->impl_, back_);
    if (ctx_->impl_->options.threadSafe)
        ctx_->impl_->mtx.unlock();
}
#else
Context::Realm Context::createRealm()
{
    noEngine("createRealm");
}

Context::Realm Context::realm() const
{
    return 0;
}

void Context::releaseRealm(Realm) {}

Context::RealmScope::RealmScope(Context& ctx, Realm) : ctx_(&ctx), back_(0) {}

Context::RealmScope::~RealmScope() = default;
#endif

// ------------------------------------------------------------ factories ---

Value Context::str(std::string_view utf8)
{
    Guard guard(impl_.get());
    // Long ASCII text (JSON, base64, hex, most file contents) widens straight into the string's cell: no UTF-16 copy on
    // the way, which for a large text is as large as the string.
    if (utf8.size() > ContextImpl::kInternedLength) {
        bool ascii = true;
        for (const char c : utf8)
            if (static_cast<unsigned char>(c) >= 0x80) {
                ascii = false;
                break;
            }
        if (ascii && utf8.size() >= ContextImpl::kLatin1Length) {
            internal::StringCell* cell = impl_->newStringLatin1(utf8.size());
            std::memcpy(const_cast<std::uint8_t*>(cell->latin1()), utf8.data(), utf8.size());
            return detail::Access::adopt(Type::String, cell);
        }
        if (ascii) {
            internal::StringCell* cell = impl_->newStringUnset(utf8.size());
            char16_t* units = reinterpret_cast<char16_t*>(cell + 1);
            for (std::size_t i = 0; i < utf8.size(); ++i)
                units[i] = static_cast<unsigned char>(utf8[i]);
            return detail::Access::adopt(Type::String, cell);
        }
    }
    if (utf8.size() > 3 * ContextImpl::kInternedLength)  // (too long to be interned, however it decodes)
        return detail::Access::adopt(Type::String, impl_->newText(utf8));
    return impl_->str(fromUtf8(utf8));
}

Value Context::newExternalLatin1(const void* data, std::size_t length, ReleaseBytes release, void* owner)
{
    Guard guard(impl_.get());
    return impl_->externalString(data, length, true, release, owner);
}

Value Context::newExternalString(const char16_t* data, std::size_t length, ReleaseBytes release, void* owner)
{
    Guard guard(impl_.get());
    return impl_->externalString(data, length, false, release, owner);
}

Value Context::text(std::string_view utf8)
{
    Guard guard(impl_.get());
    if (utf8.empty())
        return impl_->str(internal::StringView());
    return detail::Access::adopt(Type::String, impl_->newText(utf8));
}

/// Text the host makes (decoded bytes, a digest): most of it is read once and dropped.
static Value shortText(internal::ContextImpl& ctx, internal::StringView text)
{
#if SCRIPT_VM
    return vm::host::shortText(ctx, text);
#else
    return ctx.str(text);
#endif
}

Value Context::strFill(std::size_t length, void (*fill)(char16_t* units, void* state), void* state)
{
    Guard guard(impl_.get());
    if (length <= ContextImpl::kInternedLength) {
        char16_t buffer[ContextImpl::kInternedLength];
        fill(buffer, state);
        return shortText(*impl_, internal::StringView(buffer, length));
    }
    internal::StringCell* cell = impl_->newStringUnset(length);
    fill(reinterpret_cast<char16_t*>(cell + 1), state);
    return detail::Access::adopt(Type::String, cell);
}

Value Context::strFill8(std::size_t length, void (*fill)(std::uint8_t* bytes, void* state), void* state)
{
    Guard guard(impl_.get());
    if (length < ContextImpl::kLatin1Length) {
        // Short: widened from the bytes.
        std::uint8_t bytes[ContextImpl::kLatin1Length];
        fill(bytes, state);
        char16_t units[ContextImpl::kLatin1Length];
        for (std::size_t i = 0; i < length; ++i)
            units[i] = bytes[i];
        return shortText(*impl_, internal::StringView(units, length));
    }
    internal::StringCell* cell = impl_->newStringLatin1(length);
    fill(const_cast<std::uint8_t*>(cell->latin1()), state);
    return detail::Access::adopt(Type::String, cell);
}

Value Context::symbol(std::string_view description)
{
#if SCRIPT_VM
    return vm::host::makeSymbol(*impl_, description);
#else
    (void)description;
    noEngine("symbol");
#endif
}

Value Context::bigUint64(std::uint64_t value)
{
#if SCRIPT_VM
    return vm::host::makeBigUint64(*impl_, value);
#else
    (void)value;
    noEngine("bigint");
#endif
}

Value Context::bigInt64(std::int64_t value)
{
#if SCRIPT_VM
    return vm::host::makeBigInt64(*impl_, value);
#else
    (void)value;
    noEngine("bigint");
#endif
}

Value Context::object()
{
#if SCRIPT_VM
    return vm::host::makeObject(*impl_);
#else
    noEngine("object");
#endif
}

Value Context::array(const Value* items, std::size_t count)
{
#if SCRIPT_VM
    return vm::host::makeArray(*impl_, items, count);
#else
    return array(std::vector<Value>(items, items + count));
#endif
}

Value Context::object(const Value* keys, const Value* values, std::size_t count)
{
#if SCRIPT_VM
    return vm::host::makeRecord(*impl_, keys, values, count);
#else
    Value out = object();
    for (std::size_t i = 0; i < count; ++i)
        out.set(keys[i], values[i]);
    return out;
#endif
}

bool Context::appendRow(const Value& rows, const Value* like, const RowCell* cells, std::size_t count)
{
#if SCRIPT_VM
    return vm::host::appendRow(*impl_, rows, like, cells, count);
#else
    return false;
#endif
}

Value Context::objectLike(const Value& like, const Value* values, std::size_t count)
{
#if SCRIPT_VM
    return vm::host::makeRecordLike(*impl_, like, values, count);
#else
    return Value::undefined();
#endif
}

Value Context::array(std::size_t reserve)
{
#if SCRIPT_VM
    return vm::host::makeArray(*impl_, reserve);
#else
    (void)reserve;
    noEngine("array");
#endif
}

Value Context::array(const std::vector<Value>& items)
{
    Guard guard(impl_.get());
#if SCRIPT_ENGINE_TYPED
    // While the typed engine is running -- a host method it called is
    // returning a std::vector -- it wants a T[] (object[] for a mix), not a
    // JavaScript array. Without the vm core that is the only choice.
    if (impl_->lastEngine == EngineKind::Typed || !SCRIPT_VM) {
        Type element = items.empty() ? Type::Object : items.front().type();
        for (const Value& v : items) {
            if (v.type() != element)
                element = Type::Object;
        }
        Value array = newArray(element, std::int32_t(items.size()));
        for (std::size_t i = 0; i < items.size(); ++i)
            array.set(std::uint32_t(i), items[i]);
        return array;
    }
#endif
#if SCRIPT_VM
    return vm::host::makeArray(*impl_, items);
#else
    (void)items;
    noEngine("array");
#endif
}

Value Context::function(std::string_view name, NativeFunction fn, int arity)
{
#if SCRIPT_VM
    return vm::host::makeFunction(*impl_, name, std::move(fn), arity);
#else
    (void)name;
    (void)fn;
    (void)arity;
    noEngine("function");
#endif
}

void Context::numberEntry([[maybe_unused]] const Value& fn, [[maybe_unused]] void* data,
                          [[maybe_unused]] bool (*entry)(void* data, NumberEntry& out))
{
#if SCRIPT_VM
    vm::host::setNumberEntry(fn, data, entry);
#endif
}

void Context::setQuick([[maybe_unused]] const Value& fn, [[maybe_unused]] QuickEntry entry)
{
#if SCRIPT_VM
    static_assert(sizeof(vm::JSValue) == sizeof(std::uint64_t));
    vm::host::setQuick(fn, reinterpret_cast<vm::DirectNative>(entry));
#endif
}

Value Context::numberFunction(std::string_view name, NumberFunction fn, void* data, int arity, bool returnsValue,
                              void (*release)(void* data), [[maybe_unused]] bool (*entry)(void* data, NumberEntry& out))
{
#if SCRIPT_VM
    return vm::host::makeNumberFunction(*impl_, name, fn, data, arity, returnsValue, release, entry);
#else
    // Without the vm core: the same function through the general call.
    struct Holder
    {
        void* data;
        void (*release)(void*);
        ~Holder()
        {
            if (release)
                release(data);
        }
    };
    auto holder = std::make_shared<Holder>(Holder{data, release});
    const std::size_t least = std::size_t(arity < 0 ? 0 : arity);
    return function(name, [fn, holder, least, returnsValue](CallInfo& ci) -> Value {
        std::vector<double> numbers(std::max(ci.size(), least), std::numeric_limits<double>::quiet_NaN());
        for (std::size_t i = 0; i < ci.size(); ++i)
            numbers[i] = ci.arg(i).toDouble();
        const double result = fn(holder->data, numbers.data(), numbers.size());
        return returnsValue ? Value(result) : Value::undefined();
    }, arity);
#endif
}

Value Context::newObject(const Assembly& assembly, std::string_view typeName,
                         const std::vector<Value>& args)
{
    Guard guard(impl_.get());
#if SCRIPT_ENGINE_TYPED
    typed::Runtime& rt = impl_->typed();
    auto* image = dynamic_cast<typed::AssemblyImpl*>(assembly.impl());
    const typed::TypeInfo* type = image ? image->findType(fromUtf8(typeName)) : nullptr;
    if (!type)
        type = rt.types->find(fromUtf8(typeName));
    if (!type)
        throw Error(ErrorCode::ArgumentException, "no type '" + std::string(typeName) + "'");
    rt.ensureInitialized();

    Vec<typed::MethodInfo*> ctors;
    type->collectMethods(ascii(".ctor"), ctors);
    for (typed::MethodInfo* ctor : ctors) {
        if (ctor->params.size() != args.size())
            continue;
        std::vector<Value> call = args;
        return typed::construct(rt, ctor, call.data(), std::uint32_t(call.size()));
    }
    throw Error(ErrorCode::ArgumentException, "no matching constructor");
#else
    (void)assembly;
    (void)typeName;
    (void)args;
    noEngine("newObject");
#endif
}

Value Context::newArray(Type elementType, std::int32_t length)
{
    Guard guard(impl_.get());
#if SCRIPT_ENGINE_TYPED
    typed::Runtime& rt = impl_->typed();
    const typed::CoreTypes& core = rt.types->core();
    const typed::TypeInfo* element = core.objectType;
    switch (elementType) {
        case Type::Bool: element = core.boolType; break;
        case Type::Char: element = core.charType; break;
        case Type::Int: element = core.intType; break;
        case Type::Long: element = core.longType; break;
        case Type::Float: element = core.floatType; break;
        case Type::Double: element = core.doubleType; break;
        case Type::String: element = core.stringType; break;
        default: break;
    }
    return typed::newArrayOf(rt, element, length);
#else
    (void)elementType;
    (void)length;
    noEngine("newArray");
#endif
}

Value Context::newArray(std::string_view elementType, std::int32_t length)
{
    Guard guard(impl_.get());
#if SCRIPT_ENGINE_TYPED
    typed::Runtime& rt = impl_->typed();
    rt.syncHostClasses();
    const typed::TypeInfo* element = typed::resolveTypeName(rt, fromUtf8(elementType));
    if (!element)
        throw Error(ErrorCode::ArgumentException, "no type '" + std::string(elementType) + "'");
    return typed::newArrayOf(rt, element, length);
#else
    (void)elementType;
    (void)length;
    noEngine("newArray");
#endif
}

Value Context::makeException(ErrorCode kind, std::string_view message)
{
    Guard guard(impl_.get());
    return makeExceptionFor(*impl_, impl_->engineFor(Language::Auto), kind, message);
}

void Context::fail(ErrorCode kind, std::string_view message)
{
    Guard guard(impl_.get());
    raise(*impl_, impl_->engineFor(Language::Auto), kind, std::string(message));
}

Value Context::parseJson(std::string_view text)
{
#if SCRIPT_VM
    return vm::host::parseJson(*impl_, text);
#else
    (void)text;
    noEngine("parseJson");
#endif
}

// ------------------------------------------------------- bytes, promises ---

#if !SCRIPT_VM
namespace {

[[noreturn]] void vmOnly(const char* what)
{
    throw Error(ErrorCode::NotSupported, std::string(what) + " needs the vm core");
}

}  // namespace
#endif

#if SCRIPT_VM
#define SCRIPT_VM_ONLY(what, ...) return __VA_ARGS__;
#else
#define SCRIPT_VM_ONLY(what, ...) vmOnly(what);
#endif

Value Context::newArrayBuffer(std::size_t size) { SCRIPT_VM_ONLY("newArrayBuffer", vm::host::newArrayBuffer(*impl_, size)) }

Value Context::newArrayBuffer(void* data, std::size_t size, ReleaseBytes release, void* owner)
{
    SCRIPT_VM_ONLY("newArrayBuffer", vm::host::newExternalArrayBuffer(*impl_, data, size, release, owner))
}

Value Context::newSharedArrayBuffer(const std::shared_ptr<void>& memory)
{
    SCRIPT_VM_ONLY("newSharedArrayBuffer", vm::host::newSharedArrayBuffer(*impl_, memory))
}

Value Context::newSharedArrayBuffer(void* data, std::size_t size, ReleaseBytes release, void* owner)
{
    SCRIPT_VM_ONLY("newSharedArrayBuffer", vm::host::newExternalSharedArrayBuffer(*impl_, data, size, release, owner))
}


Value Context::newHtmlDDA() { SCRIPT_VM_ONLY("newHtmlDDA", vm::host::newHtmlDDA(*impl_)) }

bool Context::cloneData(const Value& value, Value& copy) { SCRIPT_VM_ONLY("cloneData", vm::host::cloneData(*impl_, value, copy)) }

bool Context::packData(const Value& value, std::string& bytes) { SCRIPT_VM_ONLY("packData", vm::host::packData(*impl_, value, bytes)) }

Value Context::unpackData(std::string_view bytes) { SCRIPT_VM_ONLY("unpackData", vm::host::unpackData(*impl_, bytes)) }

Value Context::newUint8Array(const Value& buffer, std::size_t offset, std::size_t length)
{
    SCRIPT_VM_ONLY("newUint8Array", vm::host::newUint8Array(*impl_, buffer, offset, length))
}

Value Context::newUint8Array(std::size_t length) { SCRIPT_VM_ONLY("newUint8Array", vm::host::newUint8Array(*impl_, length, nullptr)) }

Value Context::newUint8ArrayUncleared(std::size_t length, const Value& prototype)
{
    SCRIPT_VM_ONLY("newUint8ArrayUncleared", vm::host::newUint8Array(*impl_, length, prototype.isObject() ? &prototype : nullptr, false))
}

Value Context::newUint8Array(std::size_t length, const Value& prototype)
{
    SCRIPT_VM_ONLY("newUint8Array", vm::host::newUint8Array(*impl_, length, &prototype))
}

Value Context::newPromise() { SCRIPT_VM_ONLY("newPromise", vm::host::newPromise(*impl_)) }

void Context::resolvePromise(const Value& promise, const Value& value)
{
    SCRIPT_VM_ONLY("resolvePromise", vm::host::settlePromise(*impl_, promise, false, value))
}

void Context::rejectPromise(const Value& promise, const Value& reason)
{
    SCRIPT_VM_ONLY("rejectPromise", vm::host::settlePromise(*impl_, promise, true, reason))
}

void Context::watchPromise(const Value& promise, const Value& onFulfilled, const Value& onRejected)
{
    SCRIPT_VM_ONLY("watchPromise", vm::host::watchPromise(*impl_, promise, onFulfilled, onRejected))
}

Value Context::resolvedPromise(const Value& value)
{
    if (value.isPromise())
        return value;
    Value p = newPromise();
    resolvePromise(p, value);
    return p;
}

Value Context::rejectedPromise(const Value& reason)
{
    Value p = newPromise();
    rejectPromise(p, reason);
    return p;
}

void Context::enqueueMicrotask(const Value& fn) { SCRIPT_VM_ONLY("enqueueMicrotask", vm::host::enqueueMicrotask(*impl_, fn)) }
Value Context::asyncContextFunction() { SCRIPT_VM_ONLY("asyncContextFunction", vm::host::asyncContextFunction(*impl_)) }
Value Context::cloneDataFunction() { SCRIPT_VM_ONLY("cloneDataFunction", vm::host::cloneDataFunction(*impl_)) }
Value Context::bytesFunctions() { SCRIPT_VM_ONLY("bytesFunctions", vm::host::bytesFunctions(*impl_)) }
Value Context::kindFunctions() { SCRIPT_VM_ONLY("kindFunctions", vm::host::kindFunctions(*impl_)) }
Value Context::sameDataFunction() { SCRIPT_VM_ONLY("sameDataFunction", vm::host::sameDataFunction(*impl_)) }
Value Context::asyncContext() { SCRIPT_VM_ONLY("asyncContext", vm::host::asyncContext(*impl_)) }
void Context::setAsyncContext(const Value& value) { SCRIPT_VM_ONLY("setAsyncContext", vm::host::setAsyncContext(*impl_, value)) }

bool Context::hasPendingJobs() const
{
#if SCRIPT_VM
    if (vm::host::hasPendingJobs(*impl_))
        return true;
#endif
    return false;
}

std::vector<std::uint8_t> Context::builtinImage(std::string_view name)
{
#if SCRIPT_VM
    return vm::host::builtinImage(*impl_, name);
#else
    (void)name;
    return {};
#endif
}

void setBuiltinImage(std::string_view name, const void* data, std::size_t bytes)
{
#if SCRIPT_VM
    vm::host::setBuiltinImage(name, data, bytes);
#else
    (void)name;
    (void)data;
    (void)bytes;
#endif
}

double Context::settleAsyncWaits(double waitMs)
{
#if SCRIPT_VM
    return vm::host::settleAsyncWaits(*impl_, waitMs);
#else
    (void)waitMs;
    return -1;
#endif
}

#undef SCRIPT_VM_ONLY

// ------------------------------------------------------------- bindings ---

Context::HostClass Context::hostClass(std::string_view name)
{
    Guard guard(impl_.get());
    HostClassInfo* info = impl_->findHostClass(name);
    if (!info) {
        impl_->hostClasses.push_back(std::make_unique<HostClassInfo>());
        info = impl_->hostClasses.back().get();
        info->name = std::string(name);
    }
    return HostClass(*this, info);
}

void Context::declareHostMember(void* hostType, const HostMember& member, NativeFunction fn,
                                NativeFunction setter)
{
    Guard guard(impl_.get());
    auto* info = static_cast<HostClassInfo*>(hostType);
    info->members.push_back(HostClassInfo::Member{member, std::move(fn), std::move(setter)});
}

void Context::bindClassKey(void* hostType, const void* typeKey)
{
    Guard guard(impl_.get());
    static_cast<HostClassInfo*>(hostType)->typeKey = typeKey;
}

bool Context::isClassRegistered(const void* typeKey) const
{
    Guard guard(impl_.get());
    return impl_->hostClassForKey(typeKey) != nullptr;
}

Value Context::native(const void* typeKey, void* instance, Finalizer finalizer, void* owner)
{
    Guard guard(impl_.get());
#if SCRIPT_VM
    return vm::host::hostWrapper(*impl_, typeKey, instance, finalizer, owner);
#else
    auto* cell = impl_->newCell<NativeCell>();
    Value result = detail::Access::adopt(Type::Object, cell);
    cell->slot.typeKey = typeKey;
    cell->slot.data = instance;
    cell->slot.owner = owner;
    cell->slot.finalizer = finalizer;
#if SCRIPT_ENGINE_TYPED
    // The typed engine wants the class up front when it is around; otherwise
    // it looks the wrapper up the first time it meets it.
    if (typed::Runtime* rt = impl_->typedIfAny()) {
        rt->syncHostClasses();
        const auto it = rt->nativeClasses.find(typeKey);
        if (it != rt->nativeClasses.end())
            cell->typedType = it->second;
    }
#endif
    return result;
#endif
}

void Context::hold(const Value& holder, const Value& value)
{
#if SCRIPT_VM
    vm::host::hold(*impl_, holder, value);
#else
    (void)holder;
    (void)value;
    vmOnly("hold");
#endif
}

void Context::unhold(const Value& holder, const Value& value) noexcept
{
#if SCRIPT_VM
    vm::host::unhold(*impl_, holder, value);
#else
    (void)holder;
    (void)value;
#endif
}

std::uint32_t Context::holdAt(const Value& holder, const Value& value)
{
#if SCRIPT_VM
    return vm::host::holdAt(*impl_, holder, value);
#else
    vmOnly("holdAt");
#endif
}

void Context::unholdAt(const Value& holder, std::uint32_t place) noexcept
{
#if SCRIPT_VM
    vm::host::unholdAt(*impl_, holder, place);
#else
    (void)holder;
    (void)place;
#endif
}

void Context::attachNative(const Value& object, const void* typeKey, void* instance,
                           Finalizer finalizer, void* owner)
{
#if SCRIPT_VM
    Guard guard(impl_.get());
    vm::host::attachNative(*impl_, object, typeKey, instance, finalizer, owner);
#else
    (void)object;
    (void)typeKey;
    (void)instance;
    (void)finalizer;
    (void)owner;
    noEngine("attachNative");
#endif
}

Value Context::classPrototype(const void* typeKey)
{
#if SCRIPT_VM
    return vm::host::hostPrototype(*impl_, typeKey);
#else
    (void)typeKey;
    noEngine("classPrototype");
#endif
}

Value Context::classConstructor(const void* typeKey)
{
#if SCRIPT_VM
    return vm::host::hostConstructor(*impl_, typeKey);
#else
    (void)typeKey;
    noEngine("classConstructor");
#endif
}

// --------------------------------------------------------- housekeeping ---

std::size_t Context::runJobs()
{
    Guard guard(impl_.get());
    std::size_t ran = 0;
#if SCRIPT_VM
    if (vm::VM* vm = impl_->vmIfAny()) {
        ContextImpl::ActiveEngine active(*impl_, EngineKind::Vm);
        ran += vm->runJobs();
    }
#endif
    return ran;
}

void Context::collectGarbage()
{
    Guard guard(impl_.get());
    impl_->askedByHost = impl_->apiDepth == 1;  // (this call)
    impl_->collectCycles();
    impl_->askedByHost = false;
    // Asked for by the host: hand back what this thread keeps for the next small buffers too.
    internal::payload_cache::flushThisThread();
}

Context::Stats Context::stats(bool cells) const
{
    Guard guard(impl_.get());
    --impl_->hostEntries;  // a look, which is all an interrupt handler may do
    Stats out;
    out.liveObjects = impl_->liveObjects;
    out.liveStrings = impl_->liveStrings;
    out.heapBytes = impl_->usedBytes();
    out.reservedBytes = impl_->heap_ ? impl_->heap_->stats().committedBytes : 0;
#if SCRIPT_VM
    if (vm::VM* vm = impl_->vmIfAny()) {
        const TraceHeap& traced = *impl_->traced;
        out.reservedBytes += traced.reservedBytes();
        for (const GCObject* cell : impl_->largeTraced_)
            out.reservedBytes += ContextImpl::cellBytesOf(cell);
        out.pendingJobs = vm->jobs.size();
        if (cells) {
            out.liveObjects += traced.countCells(TraceHeap::Space::Cells);
            out.liveStrings += traced.countCells(TraceHeap::Space::Leaves) + traced.countCells(TraceHeap::Space::Links) +
                               impl_->largeTraced_.size();
        }
        const vm::VM::MemoryFigures f = vm->memoryFigures();
        out.shapesAlive = f.shapesAlive;
        out.shapeIdsUsed = f.shapeIdsUsed;
        out.shapeIdsRetired = f.shapeIdsRetired;
        out.shapeIdsLimit = f.shapeIdsLimit;
        out.codeRetiredBytes = f.codeRetiredBytes;
        out.codeDroppedBytes = f.codeDroppedBytes;
        out.valueStackBytes = f.valueStackBytes;
        out.tableBytes = f.tableBytes;
        const vm::jit::CodeRegionStats code = vm::jit::codeRegionStats();
        out.codeHoleBytes = code.holes;
        out.codeLostBytes = code.lost;
        out.nativeCodeBytes += code.used;  // (process-wide: the region is shared by every context)
    }
#endif
    {
        const mem::Stats ps = payloadPool().stats();
        out.payloadMappedBytes = ps.mappedBytes;
        out.payloadRetainedBytes = ps.retainedBytes;
    }
    out.totalAllocated = impl_->totalAllocated;
    out.gcRuns = impl_->gcRuns;
    out.gcFreed = impl_->gcFreed;
    out.strings = impl_->stringTable.size();
#if SCRIPT_ENGINE_TYPED
    if (typed::Runtime* rt = impl_->typedIfAny()) {
        out.assemblies = rt->assemblies.size();
        out.methodsCompiled = rt->jit ? rt->jit->compiledCount() : 0;
        out.nativeCodeBytes += rt->jit ? rt->jit->codeBytes() : 0;
    }
#endif
    return out;
}

const char* Context::jitBackend() const noexcept
{
#if SCRIPT_ENGINE_TYPED
    typed::Runtime* rt = impl_->typedIfAny();
    return rt && rt->jit ? rt->jit->backendName() : "interpreter";
#else
    return "interpreter";
#endif
}

void Context::setRuntimeCode(bool on)
{
    Guard guard(impl_.get());
    impl_->options.runtimeCode = on;
}

void Context::programBegins() noexcept { internal::programBegins(true); }

bool Context::runtimeCode() const noexcept
{
    return impl_->options.runtimeCode;
}

void Context::setInterruptHandler(std::function<bool()> handler)
{
    Guard guard(impl_.get());
    impl_->interrupt = std::move(handler);
    impl_->interruptSet = impl_->interrupt ? 1u : 0u;
    if (impl_->interruptSet)
        impl_->interruptArmed();
}

void Context::setPrintHandler(std::function<void(std::string_view, bool)> handler)
{
    Guard guard(impl_.get());
    impl_->print = std::move(handler);
}

void Context::setReadLineHandler(std::function<bool(std::string&)> handler)
{
    Guard guard(impl_.get());
    impl_->readLine = std::move(handler);
}

void Context::setUnhandledRejectionHandler(std::function<void(const Value&)> handler)
{
    std::function<void(const Value&, const Value&)> both;
    if (handler)
        both = [handler = std::move(handler)](const Value& reason, const Value&) { handler(reason); };
    setUnhandledRejectionHandler(std::move(both));
}

void Context::setUnhandledRejectionHandler(std::function<void(const Value&, const Value&)> handler)
{
    Guard guard(impl_.get());
    impl_->unhandledRejection = std::move(handler);
}

void Context::setJobErrorHandler(std::function<void(const Value&)> handler)
{
    Guard guard(impl_.get());
    impl_->jobError = std::move(handler);
}

void Context::setPrepareStackHandler(std::function<void(const Value&)> handler)
{
    Guard guard(impl_.get());
    impl_->prepareStack = std::move(handler);
}

void Context::setShadowRealmHandler(std::function<void(Realm)> handler)
{
    Guard guard(impl_.get());
    impl_->shadowRealm = std::move(handler);
}

}  // namespace script
