// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

#include "base/hash.hpp"

#include "script/internal/ecmascript/bigint.hpp"
#include "script/internal/stack_guard.hpp"
#include "script/internal/vm/host.hpp"

#include <algorithm>
#include <cstdlib>
#include <limits>
#include <memory>
#include <mutex>

#include "script/internal/vm/convert.hpp"
#include "script/internal/vm/operators.hpp"
#include "builtins_util.hpp"
#include "parts.hpp"
#include "script/internal/vm/image.hpp"
#if SCRIPT_LANG_PYTHON
#include "script/internal/python/prelude.hpp"
#endif
#if SCRIPT_LANG_LUA
#include "script/internal/lua/prelude.hpp"
#endif

namespace script {
namespace internal {
namespace vm {
namespace host {

namespace {

/// The context lock, for the length of one operation, when the context asks for it.
class Locked
{
public:
    BASE_ALWAYS_INLINE explicit Locked(ContextImpl& rt) : lock_(&rt), stack_(&rt) {}
    Locked(const Locked&) = delete;
    Locked& operator=(const Locked&) = delete;

private:
    EngineLock lock_;
    EngineStack stack_;
};

VM& vmFor(const Value& v) noexcept
{
    return vmOf(detail::Access::ptr(v));
}

/// A result of the VM as a `Value`: raises what is pending.
Value finish(VM& vm, JSValue r)
{
    if (r.isException())
        raisePending(vm);
    Value out = toValue(vm, r);
    release(r);
    return out;
}

Key keyOf(VM& vm, std::string_view text)
{
    // ASCII of up to 64 bytes (every name a host is likely to use): widened on the stack, no string made for it.
    if (text.size() <= 64) {
        Char wide[64];
        std::size_t i = 0;
        for (; i < text.size() && static_cast<unsigned char>(text[i]) < 0x80; ++i)
            wide[i] = Char(text[i]);
        if (i == text.size())
            return vm.internKey(StringView(wide, i));
    }
    return vm.internKey(fromUtf8(text));
}

void quote(std::string& out, const std::string& s)
{
    out += '\'';
    out += s;
    out += '\'';
}

void render(VM& vm, JSValue v, int depth, std::string& out)
{
    if (isString(v)) {
        quote(out, toUtf8(asString(v)->text()));
        return;
    }
    if (!isObject(v)) {
        out += describe(vm, v);
        return;
    }
    if (isFunction(v)) {
        JSValue name = getProperty(vm, v, vm.atoms.name);
        std::string text = name.isException() ? "" : describe(vm, name);
        if (name.isException())
            vm.clearException();
        else
            release(name);
        out += text.empty() ? "[Function (anonymous)]" : "[Function: " + text + "]";
        return;
    }
    JSObject* o = asObject(v);
    if (o->cls() == ObjClass::Error) {
        JSValue s = toStringValue(vm, v);
        if (s.isException()) {
            vm.clearException();
            out += "[Error]";
        } else {
            out += toUtf8(asString(s)->text());
            release(s);
        }
        return;
    }
    if (depth > 2) {
        out += isArray(v) ? "[Array]" : "[Object]";
        return;
    }
    if (isArray(v)) {
        auto* a = static_cast<JSArray*>(o);
        out += "[";
        for (std::uint32_t i = 0; i < a->length; ++i) {
            out += i ? ", " : " ";
            if (a->holeAt(i))
                out += "<empty>";
            else
                render(vm, a->get(i), depth + 1, out);
        }
        out += a->length ? " ]" : "]";
        return;
    }
    out += "{";
    bool first = true;
    o->forEachOwn(vm, [&](Key k, std::uint8_t attrs, JSValue value) {
        if (!(attrs & attr::kEnumerable) || k->kind != detail::CellKind::String)
            return;
        out += first ? " " : ", ";
        first = false;
        out += toUtf8(static_cast<StringCell*>(k)->text()) + ": ";
        if (attrs & attr::kAccessor)
            out += "[Getter/Setter]";
        else
            render(vm, value, depth + 1, out);
    });
    out += first ? "}" : " }";
}

/// The arguments of a host call as engine values, kept alive for as long as this lives. Up to eight sit inline; more go
/// in the VM's buffer for this nesting level (`VM::hostArgs`), kept between calls: no heap call either way.
class ArgList
{
public:
    ArgList(VM& vm, const std::vector<Value>& args) : ArgList(vm, args.data(), args.size()) {}
    ArgList(VM& vm, const Value* args, std::size_t count) : vm_(vm), count_(std::uint32_t(count))
    {
        JSValue* values = inlineValues_;
        if (count > kInline) {
            if (vm.hostArgDepth == vm.hostArgs.size())
                vm.hostArgs.push_back(std::make_unique<internal::Vec<JSValue>>());
            more_ = vm.hostArgs[vm.hostArgDepth].get();
            more_->resize(count);
            ++vm.hostArgDepth;
            values = more_->data();
        }
        std::size_t i = 0;
        try {
            for (; i < count; ++i)
                values[i] = fromValue(vm, args[i]);
        } catch (...) {
            count_ = std::uint32_t(i);
            data_ = values;
            leave();
            throw;
        }
        data_ = values;
    }
    ArgList(const ArgList&) = delete;
    ArgList& operator=(const ArgList&) = delete;
    ~ArgList() { leave(); }
    const JSValue* data() const { return data_; }
    std::uint32_t size() const { return count_; }

private:
    void leave() noexcept
    {
        for (std::uint32_t i = 0; i < count_; ++i)
            release(data_[i]);
        if (more_) {
            more_->clear();
            --vm_.hostArgDepth;
        }
    }
    static constexpr std::size_t kInline = 8;
    VM& vm_;
    std::uint32_t count_;
    JSValue* data_ = nullptr;
    internal::Vec<JSValue>* more_ = nullptr;
    JSValue inlineValues_[kInline];
};

}  // namespace

std::string inspectValue(VM& vm, JSValue v)
{
    std::string out;
    render(vm, v, 0, out);
    return out;
}

ContextImpl& contextOf(const Value& v) noexcept
{
    return vmFor(v).ctx;
}

bool isArray(const Value& v) noexcept
{
    return vm::isArray(JSValue::cell(detail::Access::ptr(v)));
}

bool isFunction(const Value& v) noexcept
{
    return vm::isFunction(JSValue::cell(detail::Access::ptr(v)));
}

bool isError(const Value& v) noexcept
{
    return asObject(JSValue::cell(detail::Access::ptr(v)))->cls() == ObjClass::Error;
}

std::string typeName(const Value& v)
{
    return isFunction(v) ? "function" : script::toString(v.type());
}

double toDouble(const Value& v)
{
    VM& vm = vmFor(v);
    Locked lock(vm.ctx);
    Handle h = Handle::adopt(fromValue(vm, v));
    double d;
    if (!toNumber(vm, h.get(), &d))
        raisePending(vm);
    return d;
}

std::string toString(const Value& v)
{
    VM& vm = vmFor(v);
    Locked lock(vm.ctx);
    Handle h = Handle::adopt(fromValue(vm, v));
    JSValue s = toStringValue(vm, h.get());
    if (s.isException())
        raisePending(vm);
    std::string out = toUtf8(asString(s)->text());
    release(s);
    return out;
}

std::u16string_view units(const Value& v)
{
    VM& vm = vmFor(v);
    Locked lock(vm.ctx);
    JSValue s = fromValue(vm, v);
    std::u16string_view out;
    if (isString(s))
        out = asString(s)->text();  // `v` holds the string, so its characters stay
    release(s);
    return out;
}

std::string inspect(const Value& v)
{
    VM& vm = vmFor(v);
    Locked lock(vm.ctx);
    Handle h = Handle::adopt(fromValue(vm, v));
    std::string out;
    render(vm, h.get(), 0, out);
    return out;
}

Value get(const Value& v, std::string_view key)
{
    VM& vm = vmFor(v);
    Locked lock(vm.ctx);
    Handle self = Handle::adopt(fromValue(vm, v));
    Key k = keyOf(vm, key);
    JSValue r = getProperty(vm, self.get(), k);
    detail::decRef(k);
    return finish(vm, r);
}

Value get(const Value& v, std::uint32_t index)
{
    VM& vm = vmFor(v);
    Locked lock(vm.ctx);
    Handle self = Handle::adopt(fromValue(vm, v));
    // An element of an array that is there (a native that reads its arguments from one): no key is made for it.
    if (isObject(self.get()) && asObject(self.get())->cls() == ObjClass::Array) {
        auto* a = static_cast<JSArray*>(asObject(self.get()));
        if (index < a->length && !a->holeAt(index)) {
            const JSValue element = a->get(index);
            retain(element);
            return finish(vm, element);
        }
    }
    Key k = toPropertyKey(vm, JSValue::boxNumber(double(index)));
    JSValue r = getProperty(vm, self.get(), k);
    detail::decRef(k);
    return finish(vm, r);
}

Value get(const Value& v, const Value& key)
{
    VM& vm = vmFor(v);
    Locked lock(vm.ctx);
    Handle self = Handle::adopt(fromValue(vm, v));
    Handle kv = Handle::adopt(fromValue(vm, key));
    JSValue prim = toPrimitive(vm, kv.get(), true);
    if (prim.isException())
        raisePending(vm);
    Key k = toPropertyKey(vm, prim);
    release(prim);
    if (!k)
        raisePending(vm);
    JSValue r = getProperty(vm, self.get(), k);
    detail::decRef(k);
    return finish(vm, r);
}

namespace {

void store(VM& vm, JSValue self, Key k, const Value& value)
{
    Handle val = Handle::adopt(fromValue(vm, value));
    const bool ok = setProperty(vm, self, k, val.get(), true);
    detail::decRef(k);
    if (!ok && !vm.exception.isUndefined())
        raisePending(vm);
}

}  // namespace

void set(const Value& v, std::string_view key, const Value& value)
{
    VM& vm = vmFor(v);
    Locked lock(vm.ctx);
    Handle self = Handle::adopt(fromValue(vm, v));
    store(vm, self.get(), keyOf(vm, key), value);
}

void set(const Value& v, std::uint32_t index, const Value& value)
{
    VM& vm = vmFor(v);
    Locked lock(vm.ctx);
    Handle self = Handle::adopt(fromValue(vm, v));
    store(vm, self.get(), toPropertyKey(vm, JSValue::boxNumber(double(index))), value);
}

void set(const Value& v, const Value& key, const Value& value)
{
    VM& vm = vmFor(v);
    Locked lock(vm.ctx);
    Handle self = Handle::adopt(fromValue(vm, v));
    Handle kv = Handle::adopt(fromValue(vm, key));
    JSValue prim = toPrimitive(vm, kv.get(), true);
    if (prim.isException())
        raisePending(vm);
    Key k = toPropertyKey(vm, prim);
    release(prim);
    if (!k)
        raisePending(vm);
    store(vm, self.get(), k, value);
}

bool has(const Value& v, std::string_view key)
{
    VM& vm = vmFor(v);
    Locked lock(vm.ctx);
    Handle self = Handle::adopt(fromValue(vm, v));
    Key k = keyOf(vm, key);
    const bool r = hasProperty(vm, self.get(), k);
    detail::decRef(k);
    return r;
}

bool hasOwn(const Value& v, std::string_view key)
{
    VM& vm = vmFor(v);
    Locked lock(vm.ctx);
    JSObject* o = asObject(JSValue::cell(detail::Access::ptr(v)));
    Key k = keyOf(vm, key);
    bool r = o->findOwn(vm, k) != nullptr;
    std::uint32_t index;
    if (o->cls() == ObjClass::Array) {
        auto* a = static_cast<JSArray*>(o);
        r = r || k == vm.atoms.length || (arrayIndexOf(k, &index) && !a->at(index).isHole());
    }
    detail::decRef(k);
    return r;
}

bool remove(const Value& v, std::string_view key)
{
    VM& vm = vmFor(v);
    Locked lock(vm.ctx);
    Handle self = Handle::adopt(fromValue(vm, v));
    Key k = keyOf(vm, key);
    const bool r = deleteProperty(vm, self.get(), k, false);
    detail::decRef(k);
    return r;
}

std::vector<std::string> keys(const Value& v)
{
    VM& vm = vmFor(v);
    Locked lock(vm.ctx);
    JSObject* o = asObject(JSValue::cell(detail::Access::ptr(v)));
    std::vector<std::string> out;
    if (o->cls() == ObjClass::Array) {
        auto* a = static_cast<JSArray*>(o);
        for (std::uint32_t i = 0; i < a->length; ++i)
            if (!a->holeAt(i))
                out.push_back(std::to_string(i));
    }
    o->forEachOwn(vm, [&](Key k, std::uint8_t attrs, JSValue) {
        if ((attrs & attr::kEnumerable) && k->kind == detail::CellKind::String)
            out.push_back(toUtf8(static_cast<StringCell*>(k)->text()));
    });
    return out;
}

std::uint32_t length(const Value& v)
{
    if (isArray(v))
        return static_cast<JSArray*>(asObject(JSValue::cell(detail::Access::ptr(v))))->length;
    VM& vm = vmFor(v);
    Locked lock(vm.ctx);
    Handle self = Handle::adopt(fromValue(vm, v));
    JSValue r = getProperty(vm, self.get(), vm.atoms.length);
    if (r.isException())
        raisePending(vm);
    const std::uint32_t n = r.isNumber() ? std::uint32_t(r.asNumber()) : 0;
    release(r);
    return n;
}

void push(const Value& v, const Value& value)
{
    VM& vm = vmFor(v);
    Locked lock(vm.ctx);
    if (!isArray(v))
        throw Error(ErrorCode::NotSupported, "push needs an array");
    auto* a = static_cast<JSArray*>(asObject(JSValue::cell(detail::Access::ptr(v))));
    a->append(vm, fromValue(vm, value));
}

void defineProperty(const Value& v, std::string_view key, const Value& value, PropertyFlags flags)
{
    VM& vm = vmFor(v);
    Locked lock(vm.ctx);
    JSObject* o = asObject(JSValue::cell(detail::Access::ptr(v)));
    Key k = keyOf(vm, key);
    const bool ok = defineOwn(vm, o, k, fromValue(vm, value), std::uint8_t(flags));
    detail::decRef(k);
    if (!ok)
        throw Error(ErrorCode::TypeError, "Cannot redefine property: " + std::string(key));
}

void defineAccessor(const Value& v, std::string_view key, const Value& getterFn, const Value& setterFn, PropertyFlags flags)
{
    VM& vm = vmFor(v);
    Locked lock(vm.ctx);
    JSObject* o = asObject(JSValue::cell(detail::Access::ptr(v)));
    Handle getter = Handle::adopt(fromValue(vm, getterFn));
    Handle setter = Handle::adopt(fromValue(vm, setterFn));
    Key k = keyOf(vm, key);
    const bool ok = vm::defineAccessor(vm, o, k, getter.get(), setter.get(), std::uint8_t(std::uint8_t(flags) & ~attr::kWritable));
    detail::decRef(k);
    if (!ok)
        throw Error(ErrorCode::TypeError, "Cannot redefine property: " + std::string(key));
}

namespace {

/// `JSON.stringify(v, undefined, indent)` as the script sees it (a replaced one included); with `sink`, the built-in one
/// writes to it instead of making a string. An owned result; an exception is raised.
JSValue callStringify(VM& vm, const Value& v, int indent, VM::JsonSink* sink)
{
    Key json = keyOf(vm, "JSON"), stringify = keyOf(vm, "stringify");
    JSValue object = getProperty(vm, toJSValue(vm.global), json);
    detail::decRef(json);
    if (object.isException())
        raisePending(vm);
    Handle objectKeep = Handle::adopt(object);
    JSValue fn = getProperty(vm, object, stringify);
    detail::decRef(stringify);
    if (fn.isException())
        raisePending(vm);
    Handle fnKeep = Handle::adopt(fn);
    Handle value = Handle::adopt(fromValue(vm, v));
    const JSValue args[3] = {value.get(), JSValue::undefined(), JSValue::int32(indent < 0 ? 0 : indent > 10 ? 10 : indent)};
    vm.jsonSink = sink && bi::isJsonStringify(fn) ? sink : nullptr;
    JSValue r = vm.call(fn, object, args, 3);
    vm.jsonSink = nullptr;
    if (r.isException())
        raisePending(vm);
    return r;
}

}  // namespace

std::string toJson(const Value& v, int indent)
{
    VM& vm = vmFor(v);
    Locked lock(vm.ctx);
    const JSValue r = callStringify(vm, v, indent, nullptr);
    Handle result = Handle::adopt(r);
    if (!isString(r))
        return std::string();
    // A long result is a Latin-1 cell: its bytes to UTF-8 directly (ASCII runs copied whole), not widened first.
    const StringCell* cell = asString(r);
    if (const std::uint8_t* bytes = cell->latin1()) {
        const std::size_t n = cell->length;
        std::size_t high = 0;
        for (std::size_t k = 0; k < n; ++k)
            high += bytes[k] >> 7;
        std::string out(n + high, '\0');
        if (!high) {
            std::memcpy(out.data(), bytes, n);
            return out;
        }
        char* o = out.data();
        for (std::size_t k = 0; k < n; ++k) {
            const std::uint8_t u = bytes[k];
            if (u < 0x80) {
                *o++ = char(u);
            } else {
                *o++ = char(0xC0 | (u >> 6));
                *o++ = char(0x80 | (u & 0x3F));
            }
        }
        return out;
    }
    return toUtf8(cell->text());
}

void writeJson(const Value& v, int indent, void (*write)(void* context, const char* data, std::size_t size), void* context)
{
    VM& vm = vmFor(v);
    Locked lock(vm.ctx);
    VM::JsonSink sink{write, context};
    const JSValue r = callStringify(vm, v, indent, &sink);
    Handle result = Handle::adopt(r);
    if (isString(r)) {
        // (A JSON.stringify a script put in place made a string: that, at once.)
        const std::string text = toUtf8(asString(r)->text());
        if (!text.empty())
            write(context, text.data(), text.size());
    }
}

Value prototype(const Value& v)
{
    VM& vm = vmFor(v);
    JSObject* p = asObject(JSValue::cell(detail::Access::ptr(v)))->proto(vm);
    return p ? detail::Access::make(Type::Object, reinterpret_cast<CellPtr>(p)) : Value::null();
}

void setPrototype(const Value& v, const Value& proto)
{
    VM& vm = vmFor(v);
    Locked lock(vm.ctx);
    JSObject* o = asObject(JSValue::cell(detail::Access::ptr(v)));
    JSObject* p = owns(proto) ? asObject(JSValue::cell(detail::Access::ptr(proto))) : nullptr;
    if (p && o->wouldCycle(vm, p))
        throw Error(ErrorCode::TypeError, "cyclic prototype chain");
    o->setProto(vm, p);
}

Value call(const Value& fn, const Value& thisValue, const Value* args, std::size_t count)
{
    VM& vm = vmFor(fn);
    Locked lock(vm.ctx);
    ContextImpl::ActiveEngine active(vm.ctx, EngineKind::Vm);
    Handle callee = Handle::adopt(fromValue(vm, fn));
    Handle self = Handle::adopt(fromValue(vm, thisValue));
    ArgList argv(vm, args, count);
    return finish(vm, vm.call(callee.get(), self.get(), argv.data(), argv.size()));
}

Value call(const Value& fn, const Value* args, std::size_t count)
{
    VM& vm = vmFor(fn);
    Locked lock(vm.ctx);
    ContextImpl::ActiveEngine active(vm.ctx, EngineKind::Vm);
    Handle callee = Handle::adopt(fromValue(vm, fn));
    ArgList argv(vm, args, count);
    return finish(vm, vm.call(callee.get(), JSValue::undefined(), argv.data(), argv.size()));
}

Value invoke(const Value& v, std::string_view method, const Value* args, std::size_t count)
{
    VM& vm = vmFor(v);
    Locked lock(vm.ctx);
    ContextImpl::ActiveEngine active(vm.ctx, EngineKind::Vm);
    Handle self = Handle::adopt(fromValue(vm, v));
    Key k = keyOf(vm, method);
    JSValue fn = getProperty(vm, self.get(), k);
    detail::decRef(k);
    if (fn.isException())
        raisePending(vm);
    Handle callee = Handle::adopt(fn);
    ArgList argv(vm, args, count);
    return finish(vm, vm.call(callee.get(), self.get(), argv.data(), argv.size()));
}

Value construct(const Value& fn, const Value* args, std::size_t count)
{
    VM& vm = vmFor(fn);
    Locked lock(vm.ctx);
    ContextImpl::ActiveEngine active(vm.ctx, EngineKind::Vm);
    Handle callee = Handle::adopt(fromValue(vm, fn));
    ArgList argv(vm, args, count);
    return finish(vm, vm.construct(callee.get(), argv.data(), argv.size()));
}

void raisePending(VM& vm)
{
    JSValue thrown = vm.exception;
    vm.exception = JSValue::undefined();
    const ErrorCode raised = vm.exceptionCode;
    vm.exceptionCode = ErrorCode::Ok;
    Handle keep = Handle::adopt(thrown);
    std::string message;
    JSValue text = toStringValue(vm, thrown);
    if (text.isException()) {
        vm.clearException();
        message = "uncaught exception";
    } else {
        message = toUtf8(asString(text)->text());
        release(text);
    }
    // An error keeps its class across the boundary: the code is the one whose prototype it inherits from.
    ErrorCode code = ErrorCode::Exception;
    if (raised == ErrorCode::StackOverflow || raised == ErrorCode::Interrupted) {
        code = raised;
    } else if (isObject(thrown)) {
        for (JSObject* p = asObject(thrown)->proto(vm); p && code == ErrorCode::Exception; p = p->proto(vm)) {
            for (std::size_t i = 0; i < 48; ++i) {
                if (vm.errorProtos[i] == p && i != std::size_t(ErrorCode::Exception) && i != std::size_t(ErrorCode::StackOverflow) &&
                    i != std::size_t(ErrorCode::InternalError)) {
                    code = ErrorCode(i);
                    break;
                }
            }
        }
    }
    // The frames an error captured when it was made, without the heading line.
    std::string frames;
    if (isObject(thrown)) {
        JSValue stack = getProperty(vm, thrown, vm.internKey(std::string_view("stack")));
        if (!stack.isException()) {
            if (isString(stack)) {
                const std::string whole = toUtf8(asString(stack)->text());
                const std::size_t at = whole.find("\n    at ");
                if (at != std::string::npos)
                    frames = whole.substr(at + 1);
            }
            release(stack);
        } else {
            vm.clearException();
        }
    }
    Value value = toValue(vm, thrown);
    throw Exception(code, message, value, frames);
}


// ---------------------------------------------------------------- what Context makes ---

namespace {

/// A function the host gave (a `NativeFunction`), kept with the function object that calls it.
/// The state of an object the host made, with the values the host gave it to hold (`Context::hold`): references the
/// collector walks, which a value kept in the host's own data is not.
struct HostState : NativeState
{
    internal::Vec<Handle> held;
    internal::Vec<Handle> places;        ///< what `holdAt` gave a place each
    Vec<std::uint32_t> spare;  ///< the places with nothing (room for every place: giving one back cannot fail)
    /// The way in for compiled code (`Context::NumberEntry`), of a function that has one.
    struct Entry
    {
        bool (*make)(void*, Context::NumberEntry&) = nullptr;  ///< asked once, then null
        void* data = nullptr;
        Context::NumberEntry entry;
    };
    std::unique_ptr<Entry> entry;
    void clear(VM&) noexcept override
    {
        held.clear();
        places.clear();
        spare.clear();
    }
    void values(Vec<JSValue>& out) const override
    {
        for (const Handle& h : held)
            out.push_back(h.get());
        for (const Handle& h : places)
            if (h.get().isCell())
                out.push_back(h.get());
    }
    HostKind hostKind() const noexcept override { return kHostState; }
};

struct HostFunction : HostState
{
    NativeFunction fn;
    /// The closure's captured values go with the held ones: at the end of the context every cell is still there when
    /// this runs, and not when the function's own cell is freed.
    void clear(VM& vm) noexcept override
    {
        HostState::clear(vm);
        NativeFunction().swap(fn);
    }
};

/// The C++ instance a wrapper object stands for: what `Context::native` and `attachNative` set.
struct HostInstance : HostState
{
    const void* typeKey = nullptr;
    void* data = nullptr;
    void* owner = nullptr;
    Context::Finalizer finalizer = nullptr;
    HostKind hostKind() const noexcept override { return kHostInstance; }
    ~HostInstance() override
    {
        if (finalizer) {
            Context::Finalizer run = finalizer;
            finalizer = nullptr;
            run(owner ? owner : data);
        }
    }
};

/// `v` as a `Value` at `to` that takes no count: the caller of a host function holds what it passes for the length of the call.
/// Such a value is never destroyed.
inline void lend(void* to, VM& vm, JSValue v)
{
    if (v.isCell())
        detail::Access::lend(to, isVmCell(v.asCell()) ? Type::Object : typeOfCell(v.asCell()), v.asCell());
    else
        new (to) Value(toValue(vm, v));
}

/// What a host function does with an exception of its own.
JSValue hostCall(VM& vm, JSValue self, const JSValue* args, std::uint32_t argc, void* data)
{
    auto* state = static_cast<HostFunction*>(data);
    ContextImpl& ctx = vm.ctx;
    alignas(Value) std::byte few[8 * sizeof(Value)];
    // Memory only: what is in it is lent (`lend`), so nothing is destroyed.
    struct MoreArgs
    {
        Value* p = nullptr;
        std::uint32_t n = 0;
        ~MoreArgs()
        {
            if (p)
                PoolAlloc<Value>().deallocate(p, n);
        }
    } more;
    if (argc > 8) {
        more.p = PoolAlloc<Value>().allocate(argc);
        more.n = argc;
    }
    Value* const to = more.p ? more.p : reinterpret_cast<Value*>(few);
    for (std::uint32_t i = 0; i < argc; ++i)
        lend(to + i, vm, args[i]);
    alignas(Value) std::byte receiver[sizeof(Value)];
    lend(receiver, vm, self);
    const Value& thisValue = *std::launder(reinterpret_cast<const Value*>(receiver));
    const bool isNew = !vm.newTarget.isUndefined();
    CallInfo info = detail::Access::makeCallInfo(ctx.owner, &thisValue, to, argc, isNew);
    ContextImpl::ActiveEngine active(ctx, EngineKind::Vm);
    try {
        const Value result = state->fn(info);
        return fromValue(vm, result);
    } catch (const Exception& e) {
        vm.clearException();
        vm.exception = fromValue(vm, e.value());
        vm.exceptionCode = e.code();
    } catch (const Error& e) {
        vm.throwError(e.code(), e.what());
    } catch (const std::exception& e) {
        vm.throwError(ErrorCode::InternalError, e.what());
    }
    return JSValue::exception();
}

/// A function of numbers the host gave (`Context::numberFunction`).
struct NumberHost : HostState
{
    Context::NumberFunction fn = nullptr;
    void* data = nullptr;
    void (*release)(void*) = nullptr;
    std::uint32_t arity = 0;
    bool returnsValue = true;
    /// The data goes with the held values, as the closure of a host function: at the end of the context every cell is
    /// still there when this runs, and not when the function's own cell is freed.
    void clear(VM& vm) noexcept override
    {
        HostState::clear(vm);
        if (release)
            std::exchange(release, nullptr)(data);
    }
    ~NumberHost() override
    {
        if (release)
            release(data);
    }
};

JSValue numberCall(VM& vm, JSValue, const JSValue* args, std::uint32_t argc, void* data)
{
    auto* state = static_cast<NumberHost*>(data);
    double small[8];
    Vec<double> large;
    double* numbers = small;
    const std::uint32_t count = std::max(argc, state->arity);
    if (count > 8) {
        large.resize(count);
        numbers = large.data();
    }
    for (std::uint32_t i = 0; i < argc; ++i) {
        if (args[i].isNumber())
            numbers[i] = args[i].asNumber();
        else if (!toNumber(vm, args[i], &numbers[i]))
            return JSValue::exception();
    }
    for (std::uint32_t i = argc; i < count; ++i)
        numbers[i] = std::numeric_limits<double>::quiet_NaN();
    ContextImpl& ctx = vm.ctx;
    ContextImpl::ActiveEngine active(ctx, EngineKind::Vm);
    try {
        const double result = state->fn(state->data, numbers, count);
        return state->returnsValue ? JSValue::boxNumber(result) : JSValue::undefined();
    } catch (const Exception& e) {
        vm.clearException();
        vm.exception = fromValue(vm, e.value());
        vm.exceptionCode = e.code();
    } catch (const Error& e) {
        vm.throwError(e.code(), e.what());
    } catch (const std::exception& e) {
        vm.throwError(ErrorCode::InternalError, e.what());
    }
    return JSValue::exception();
}

/// A function object for `fn`, with the count its creation gave.
JSFunction* newHostFunction(VM& vm, std::string_view name, NativeFunction fn, int arity)
{
    auto holder = std::make_unique<HostFunction>();
    holder->fn = std::move(fn);
    HostFunction* state = holder.get();
    Key key = vm.internKey(fromUtf8(name));
    JSFunction* f = vm.newNativeFunction(vm.protos.function, hostCall, state, key, std::uint32_t(arity < 0 ? 0 : arity));
    detail::decRef(key);
    f->rareOf(vm).ext = holder.release();
    // What a host hands over may well be called with `new`.
    f->flags |= JSFunction::kConstructor;
    return f;
}

Value adopt(VM& vm, JSValue created)
{
    Value out = toValue(vm, created);
    release(created);
    return out;
}

HostInstance* instanceOf(JSValue v) noexcept
{
    if (!isObject(v))
        return nullptr;
    Rare* r = asObject(v)->rare();
    return r && r->ext && r->ext->hostKind() == NativeState::kHostInstance ? static_cast<HostInstance*>(r->ext) : nullptr;
}

void installMember(VM& vm, JSObject* target, JSObject* proto, const HostClassInfo::Member& member)
{
    const HostMember& spec = member.spec;
    const int arity = int(spec.csharpParams.size());
    JSObject* where = spec.isStatic || spec.kind == HostMember::Constant ? target : proto;
    if (spec.kind == HostMember::Constructor) {
        auto* ctor = static_cast<JSFunction*>(target);
        static_cast<HostFunction*>(ctor->rareOf(vm).ext)->fn = member.fn;
        ctor->rareOf(vm).fnLength = std::uint32_t(arity);
        if (!(ctor->flags & JSFunction::kLazyProps)) {
            Key k = vm.atoms.length;
            if (JSValue* slot = ctor->findOwn(vm, k))
                *slot = JSValue::int32(arity);
        }
        return;
    }
    if (!where)
        return;
    Key key = vm.internKey(fromUtf8(spec.name));
    if (spec.kind == HostMember::Method) {
        JSFunction* f = newHostFunction(vm, spec.name, member.fn, arity);
        where->putOwn(vm, key, toJSValue(f), attr::kWritable | attr::kConfigurable);
    } else {
        JSFunction* getter = newHostFunction(vm, "get " + spec.name, member.fn, 0);
        Handle getterKeep = Handle::adopt(toJSValue(getter));
        JSValue setter = JSValue::undefined();
        Handle setterKeep;
        if (member.setter) {
            JSFunction* s = newHostFunction(vm, "set " + spec.name, member.setter, 1);
            setterKeep = Handle::adopt(toJSValue(s));
            setter = toJSValue(s);
        }
        defineAccessor(vm, where, key, toJSValue(getter), setter, attr::kConfigurable | attr::kEnumerable);
    }
    detail::decRef(key);
}

}  // namespace

void syncHostClasses(ContextImpl& ctx)
{
    VM& vm = ctx.vm();
    for (auto& owned : ctx.hostClasses) {
        HostClassInfo& info = *owned;
        auto it = vm.hostBindings.find(&info);
        if (it == vm.hostBindings.end()) {
            JSObject* target;
            JSObject* proto = nullptr;
            if (info.typeKey) {
                proto = vm.newObject(vm.protos.object);
                JSFunction* ctor = newHostFunction(
                    vm, info.name, [](CallInfo& ci) -> Value { ci.fail(ErrorCode::TypeError, "this class has no constructor"); }, 0);
                ctor->materialize(vm);
                detail::incRef(reinterpret_cast<CellPtr>(proto));
                ctor->putOwn(vm, vm.atoms.prototype, toJSValue(proto), 0);
                detail::incRef(reinterpret_cast<CellPtr>(ctor));
                proto->putOwn(vm, vm.atoms.constructor, toJSValue(ctor), attr::kWritable | attr::kConfigurable);
                target = ctor;
            } else {
                target = vm.newObject(vm.protos.object);
            }
            Key name = vm.internKey(fromUtf8(info.name));
            detail::incRef(reinterpret_cast<CellPtr>(target));
            vm.global->putOwn(vm, name, toJSValue(target), attr::kWritable | attr::kConfigurable);
            detail::decRef(name);
            it = vm.hostBindings.emplace(&info, RealmState::HostBinding{target, proto, 0}).first;
        }
        std::size_t& done = it->second.installed;
        for (; done < info.members.size(); ++done)
            installMember(vm, it->second.first, it->second.second, info.members[done]);
    }
}

Value global(ContextImpl& ctx)
{
    VM& vm = ctx.vm();
    Locked lock(ctx);
    syncHostClasses(ctx);
    return toValue(vm, toJSValue(vm.global));
}

void keepHostGlobals(ContextImpl& ctx)
{
    Locked lock(ctx);
    ctx.vm().keepHostGlobals();
}

void setHostGlobal(ContextImpl& ctx, std::string_view name, const Value& value)
{
    VM& vm = ctx.vm();
    Locked lock(ctx);
    const Key key = keyOf(vm, name);
    vm.setHostGlobal(key, fromValue(vm, value), attr::kWritable | attr::kConfigurable);
    detail::decRef(key);
}

std::uint32_t createRealm(ContextImpl& ctx)
{
    VM& vm = ctx.vm();
    Locked lock(ctx);
    return vm.createRealm();
}

void releaseRealm(ContextImpl& ctx, std::uint32_t realm)
{
    VM& vm = ctx.vm();
    Locked lock(ctx);
    vm.releaseRealm(realm);
}

std::uint32_t currentRealm(ContextImpl& ctx)
{
    return ctx.vm().realmBits >> JSFunction::kRealmShift;
}

void enterRealm(ContextImpl& ctx, std::uint32_t realm)
{
    VM& vm = ctx.vm();
    if (realm >= std::max<std::size_t>(vm.realms_.size(), 1) || (realm && !vm.realms_[realm].state))
        throw Error(ErrorCode::TypeError, "no such realm");
    if (!vm.enterRealm(realm)) {
        vm.clearException();
        throw Error(ErrorCode::TypeError, "the realm is gone");
    }
}

void leaveRealm(ContextImpl& ctx, std::uint32_t realm) noexcept
{
    ctx.vm().leaveRealm(realm);
}

/// Calls a handler of the host; what it throws becomes the VM's exception, and the result is then false.
template <class F>
static bool callHandler(VM& vm, F&& handler)
{
    try {
        handler();
        return true;
    } catch (const Exception& e) {
        vm.clearException();
        vm.exception = fromValue(vm, e.value());
        vm.exceptionCode = e.code();
    } catch (const Error& e) {
        vm.throwError(e.code(), e.what());
    } catch (const std::exception& e) {
        vm.throwError(ErrorCode::InternalError, e.what());
    }
    return false;
}

bool shadowRealmMade(VM& vm, std::uint32_t realm)
{
    return !vm.ctx.shadowRealm || callHandler(vm, [&] { vm.ctx.shadowRealm(realm); });
}

bool stackPrepared(VM& vm, JSValue error)
{
    return callHandler(vm, [&] { vm.ctx.prepareStack(toValue(vm, error)); });
}

Value shortText(ContextImpl& ctx, StringView text)
{
    VM& vm = ctx.vm();
    return adopt(vm, bi::textOnce(vm, text));
}

Value makeSymbol(ContextImpl& ctx, std::string_view description)
{
    VM& vm = ctx.vm();
    Locked lock(ctx);
    return adopt(vm, vm.newSymbol(fromUtf8(description), true));
}

Value makeBigUint64(ContextImpl& ctx, std::uint64_t value)
{
    VM& vm = ctx.vm();
    Locked lock(ctx);
    return adopt(vm, bigintFromInt64(vm, std::int64_t(value), true));
}

Value makeBigInt64(ContextImpl& ctx, std::int64_t value)
{
    VM& vm = ctx.vm();
    Locked lock(ctx);
    return adopt(vm, bigintFromInt64(vm, value, false));
}

std::string bigintText(const Value& v)
{
    return toUtf8(ecmascript::bigint::toString(static_cast<const ecmascript::BigIntCell*>(detail::Access::ptr(v)), 10));
}

Value makeObject(ContextImpl& ctx)
{
    VM& vm = ctx.vm();
    Locked lock(ctx);
    return adopt(vm, toJSValue(vm.newObject(vm.protos.object)));
}

Value makeArray(ContextImpl& ctx, std::size_t reserve)
{
    VM& vm = ctx.vm();
    Locked lock(ctx);
    return adopt(vm, toJSValue(vm.newArray(vm.protos.array, 0, std::uint32_t(std::min<std::size_t>(reserve, 1u << 20)))));
}

Value makeRecord(ContextImpl& ctx, const Value* keys, const Value* values, std::size_t count)
{
    VM& vm = ctx.vm();
    Locked lock(ctx);
    // A new plain object: each member is its own data property at once (no look up the prototypes for a setter).
    // Its slots are in the cell (as an object literal's are): no block of slots beside it.
    JSObject* o = vm.newObject(vm.protos.object, std::uint8_t(std::min<std::size_t>(count, 24)));
    Handle keep = Handle::adopt(toJSValue(o));
    for (std::size_t i = 0; i < count; ++i) {
        Handle name = Handle::adopt(fromValue(vm, keys[i]));
        Key k = toPropertyKey(vm, name.get());
        if (!k)
            raisePending(vm);
        o->putOwn(vm, k, fromValue(vm, values[i]), attr::kWritable | attr::kEnumerable | attr::kConfigurable);
        detail::decRef(k);
    }
    return toValue(vm, keep.get());
}

namespace {

constexpr std::size_t kMostInRecord = 24;  // makeRecord's slots in the cell

/// `like` as makeRecord left it, a plain object of exactly `count` properties, all in the cell; or null.
JSObject* recordModel(VM& vm, JSValue like, std::size_t count) noexcept
{
    if (!isObject(like) || count == 0 || count > kMostInRecord)
        return nullptr;
    JSObject* m = asObject(like);
    if (m->cls() != ObjClass::Plain || m->slots || m->h.aux != count || m->isDictionary(vm) || m->shapeOf(vm)->count != count)
        return nullptr;
    return m;
}

/// (The values are there first: nothing is made between the new cell and its last slot.)
JSObject* recordLike(VM& vm, const JSObject* m, const JSValue* values, std::size_t count)
{
    auto* o = static_cast<JSObject*>(vm.allocCell(JSObject::bytesFor(std::uint8_t(count)), Kind::Object, ObjClass::Plain, std::uint8_t(count)));
    o->h.shape = m->h.shape;
    o->slots = nullptr;
    for (std::size_t i = 0; i < count; ++i)
        o->inl()[i] = values[i];
    return o;
}

}  // namespace

Value makeRecordLike(ContextImpl& ctx, const Value& like, const Value* values, std::size_t count)
{
    VM& vm = ctx.vm();
    Locked lock(ctx);
    Handle model = Handle::adopt(fromValue(vm, like));
    const JSObject* const m = recordModel(vm, model.get(), count);
    if (!m)
        return Value::undefined();
    JSValue held[kMostInRecord];
    for (std::size_t i = 0; i < count; ++i)
        held[i] = fromValue(vm, values[i]);
    return adopt(vm, toJSValue(recordLike(vm, m, held, count)));
}

bool appendRow(ContextImpl& ctx, const Value& rows, const Value* like, const Context::RowCell* cells, std::size_t count)
{
    using Cell = Context::RowCell;
    VM& vm = ctx.vm();
    Locked lock(ctx);
    if (!isArray(rows))
        throw Error(ErrorCode::NotSupported, "appendRow needs an array");
    // (What is made here has no holder but this stack, which only the traced heap looks at.)
    if (!ctx.traced || count > kMostInRecord)
        return false;
    const JSObject* m = nullptr;
    if (like && !(m = recordModel(vm, fromValue(vm, *like), count)))
        return false;
    JSValue held[kMostInRecord];
    for (std::size_t i = 0; i < count; ++i) {
        const Cell& c = cells[i];
        switch (c.kind) {
            case Cell::Null: held[i] = JSValue::null(); break;
            case Cell::Number: held[i] = JSValue::boxNumber(c.number); break;
            case Cell::Text: held[i] = c.text.empty() ? fromValue(vm, ctx.str(StringView())) : JSValue::cell(ctx.newText(c.text)); break;
            case Cell::Held: held[i] = fromValue(vm, *c.held); break;
        }
    }
    JSObject* row = nullptr;
    if (m) {
        row = recordLike(vm, m, held, count);
    } else {
        JSArray* a = vm.newArray(vm.protos.array, 0, std::uint32_t(count));
        for (std::size_t i = 0; i < count; ++i)
            a->append(vm, held[i]);
        row = a;
    }
    static_cast<JSArray*>(asObject(JSValue::cell(detail::Access::ptr(rows))))->append(vm, toJSValue(row));
    return true;
}

bool elements(const Value& v, Value* out, std::uint32_t max, std::uint32_t* length, std::uint32_t from)
{
    VM& vm = vmFor(v);
    Locked lock(vm.ctx);
    Handle self = Handle::adopt(fromValue(vm, v));
    if (!isObject(self.get()) || asObject(self.get())->cls() != ObjClass::Array)
        return false;
    auto* a = static_cast<JSArray*>(asObject(self.get()));
    *length = a->length;
    for (std::uint32_t i = from, k = 0; i < a->length && k < max; ++i, ++k)
        out[k] = a->holeAt(i) ? Value::undefined() : toValue(vm, a->get(i));
    return true;
}

Value makeArray(ContextImpl& ctx, const Value* items, std::size_t count)
{
    VM& vm = ctx.vm();
    Locked lock(ctx);
    JSArray* a = vm.newArray(vm.protos.array, 0, std::uint32_t(count));
    Handle keep = Handle::adopt(toJSValue(a));
    for (std::size_t i = 0; i < count; ++i)
        a->append(vm, fromValue(vm, items[i]));
    return toValue(vm, keep.get());
}

Value makeArray(ContextImpl& ctx, const std::vector<Value>& items)
{
    VM& vm = ctx.vm();
    Locked lock(ctx);
    JSArray* a = vm.newArray(vm.protos.array, 0, std::uint32_t(items.size()));
    Handle keep = Handle::adopt(toJSValue(a));
    for (const Value& item : items)
        a->append(vm, fromValue(vm, item));
    return toValue(vm, keep.get());
}

Value makeFunction(ContextImpl& ctx, std::string_view name, NativeFunction fn, int arity)
{
    VM& vm = ctx.vm();
    Locked lock(ctx);
    return adopt(vm, toJSValue(newHostFunction(vm, name, std::move(fn), arity)));
}

Value makeNumberFunction(ContextImpl& ctx, std::string_view name, Context::NumberFunction fn, void* data, int arity,
                         bool returnsValue, void (*release)(void*), bool (*entry)(void*, Context::NumberEntry&))
{
    VM& vm = ctx.vm();
    Locked lock(ctx);
    auto holder = std::make_unique<NumberHost>();
    holder->fn = fn;
    holder->data = data;
    holder->release = release;
    holder->arity = std::uint32_t(arity < 0 ? 0 : arity);
    holder->returnsValue = returnsValue;
    if (entry)
        holder->entry.reset(new HostState::Entry{entry, data, {}});
    NumberHost* state = holder.get();
    Key key = vm.internKey(fromUtf8(name));
    JSFunction* f = vm.newNativeFunction(vm.protos.function, numberCall, state, key, state->arity);
    detail::decRef(key);
    f->rareOf(vm).ext = holder.release();
    return adopt(vm, toJSValue(f));
}

const Context::NumberEntry* numberEntry(JSFunction* f)
{
    const Rare* r = (f->flags & JSFunction::kNative) ? f->rare() : nullptr;
    HostState* state = !r ? nullptr
                       : r->native == numberCall ? static_cast<HostState*>(static_cast<NumberHost*>(r->nativeData))
                       : r->native == hostCall   ? static_cast<HostState*>(static_cast<HostFunction*>(r->nativeData))
                                                 : nullptr;
    if (!state || !state->entry)
        return nullptr;
    HostState::Entry& e = *state->entry;
    if (auto* make = std::exchange(e.make, nullptr))
        if (!make(e.data, e.entry))
            e.entry = {};
    return e.entry.call || e.entry.function ? &e.entry : nullptr;
}

void setNumberEntry(const Value& fn, void* data, bool (*entry)(void*, Context::NumberEntry&))
{
    const JSValue v = fn.isFunction() ? JSValue::cell(detail::Access::ptr(fn)) : JSValue::undefined();
    Rare* r = v.isCell() ? asObject(v)->rare() : nullptr;
    if (!r || r->native != hostCall)
        throw Error(ErrorCode::TypeError, "numberEntry needs a function the host made");
    static_cast<HostFunction*>(r->nativeData)->entry.reset(new HostState::Entry{entry, data, {}});
}

void setQuick(const Value& fn, DirectNative entry)
{
    const JSValue v = fn.isFunction() ? JSValue::cell(detail::Access::ptr(fn)) : JSValue::undefined();
    Rare* r = v.isCell() ? asObject(v)->rare() : nullptr;
    if (!r || r->native != hostCall)
        throw Error(ErrorCode::TypeError, "quick needs a function the host made");
    r->direct = entry;
}

Value makeException(ContextImpl& ctx, ErrorCode code, std::string_view message)
{
    VM& vm = ctx.vm();
    Locked lock(ctx);
    return adopt(vm, vm.makeError(code, message));
}

Value parseJson(ContextImpl& ctx, std::string_view text)
{
    VM& vm = ctx.vm();
    Locked lock(ctx);
    Key json = keyOf(vm, "JSON"), parse = keyOf(vm, "parse");
    JSValue object = getProperty(vm, toJSValue(vm.global), json);
    detail::decRef(json);
    if (object.isException())
        raisePending(vm);
    Handle objectKeep = Handle::adopt(object);
    JSValue fn = getProperty(vm, object, parse);
    detail::decRef(parse);
    if (fn.isException())
        raisePending(vm);
    Handle fnKeep = Handle::adopt(fn);
    if (bi::isJsonParse(fn)) {
        // The engine's own: read straight from the host's bytes, with no string made of the text.
        JSValue r = bi::parseJsonBytes(vm, reinterpret_cast<const std::uint8_t*>(text.data()), text.size(), true);
        return finish(vm, r);
    }
    Handle source = Handle::adopt(makeString(vm, std::string_view(text)));
    const JSValue arg0 = source.get();
    JSValue r = vm.call(fn, object, &arg0, 1);
    return finish(vm, r);
}

Value hostWrapper(ContextImpl& ctx, const void* typeKey, void* instance, Context::Finalizer finalizer, void* owner)
{
    VM& vm = ctx.vm();
    Locked lock(ctx);
    syncHostClasses(ctx);
    JSObject* proto = vm.protos.object;
    if (const HostClassInfo* info = ctx.hostClassForKey(typeKey)) {
        const auto it = vm.hostBindings.find(info);
        if (it != vm.hostBindings.end() && it->second.second)
            proto = it->second.second;
    }
    JSObject* o = vm.newObject(proto);
    Handle keep = Handle::adopt(toJSValue(o));
    auto state = std::make_unique<HostInstance>();
    state->typeKey = typeKey;
    state->data = instance;
    state->owner = owner;
    state->finalizer = finalizer;
    o->rareOf(vm).ext = state.release();
    return toValue(vm, keep.get());
}

namespace {

HostState* hostStateOf(const Value& v) noexcept
{
    const JSValue cell = v.isObject() || v.isFunction() ? JSValue::cell(detail::Access::ptr(v)) : JSValue::undefined();
    Rare* r = isObject(cell) ? asObject(cell)->rare() : nullptr;
    return r && r->ext && r->ext->hostKind() != NativeState::kNoHost ? static_cast<HostState*>(r->ext) : nullptr;
}

}  // namespace

void hold(ContextImpl& ctx, const Value& holder, const Value& value)
{
    VM& vm = ctx.vm();
    Locked lock(ctx);
    HostState* state = hostStateOf(holder);
    if (!state)
        throw Error(ErrorCode::TypeError, "hold needs an object the host made (function, numberFunction, native, attachNative)");
    Handle kept = Handle::adopt(fromValue(vm, value));
    if (kept.get().isCell())
        state->held.push_back(std::move(kept));
}

void unhold(ContextImpl& ctx, const Value& holder, const Value& value) noexcept
{
    HostState* state = hostStateOf(holder);
    const detail::GCObject* cell = detail::Access::ptr(value);
    if (!state || !cell)
        return;
    Locked lock(ctx);
    for (std::size_t i = state->held.size(); i-- > 0;) {
        if (state->held[i].get().isCell() && state->held[i].get().asCell() == cell) {
            Handle gone = std::move(state->held[i]);  // (let go of when the list is as it should be)
            if (i + 1 != state->held.size())
                state->held[i] = std::move(state->held.back());
            state->held.pop_back();
            return;
        }
    }
}

std::uint32_t holdAt(ContextImpl& ctx, const Value& holder, const Value& value)
{
    VM& vm = ctx.vm();
    Locked lock(ctx);
    HostState* state = hostStateOf(holder);
    if (!state)
        throw Error(ErrorCode::TypeError, "holdAt needs an object the host made (function, numberFunction, native, attachNative)");
    Handle kept = Handle::adopt(fromValue(vm, value));
    if (!kept.get().isCell())
        kept = Handle();
    if (!state->spare.empty()) {
        const std::uint32_t place = state->spare.back();
        state->spare.pop_back();
        state->places[place] = std::move(kept);
        return place;
    }
    state->spare.reserve(state->places.size() + 1);
    state->places.push_back(std::move(kept));
    return std::uint32_t(state->places.size() - 1);
}

void unholdAt(ContextImpl& ctx, const Value& holder, std::uint32_t place) noexcept
{
    HostState* state = hostStateOf(holder);
    if (!state || place >= state->places.size())
        return;
    Locked lock(ctx);
    Handle gone = std::move(state->places[place]);  // (let go of when the lists are as they should be)
    state->places[place] = Handle();
    state->spare.push_back(place);
}

void attachNative(ContextImpl& ctx, const Value& object, const void* typeKey, void* instance, Context::Finalizer finalizer, void* owner)
{
    VM& vm = ctx.vm();
    Locked lock(ctx);
    Handle self = Handle::adopt(fromValue(vm, object));
    if (!isObject(self.get()))
        throw Error(ErrorCode::TypeError, "attachNative needs a JavaScript object");
    Rare& rare = asObject(self.get())->rareOf(vm);
    if (rare.ext) {
        delete rare.ext;
        rare.ext = nullptr;
    }
    auto state = std::make_unique<HostInstance>();
    state->typeKey = typeKey;
    state->data = instance;
    state->owner = owner;
    state->finalizer = finalizer;
    rare.ext = state.release();
}

Value hostPrototype(ContextImpl& ctx, const void* typeKey)
{
    VM& vm = ctx.vm();
    Locked lock(ctx);
    syncHostClasses(ctx);
    const HostClassInfo* info = ctx.hostClassForKey(typeKey);
    const auto it = info ? vm.hostBindings.find(info) : vm.hostBindings.end();
    if (it == vm.hostBindings.end() || !it->second.second)
        throw Error(ErrorCode::TypeError, "this C++ type has no script class; bind it with Class<T> first");
    return toValue(vm, toJSValue(it->second.second));
}

Value hostConstructor(ContextImpl& ctx, const void* typeKey)
{
    VM& vm = ctx.vm();
    Locked lock(ctx);
    syncHostClasses(ctx);
    const HostClassInfo* info = ctx.hostClassForKey(typeKey);
    const auto it = info ? vm.hostBindings.find(info) : vm.hostBindings.end();
    if (it == vm.hostBindings.end())
        throw Error(ErrorCode::TypeError, "this C++ type has no script class; bind it with Class<T> first");
    return toValue(vm, toJSValue(it->second.first));
}

// ------------------------------------------------------------------- bytes ---

namespace {

JSObject* objectOf(const Value& v) noexcept
{
    const JSValue j = JSValue::cell(detail::Access::ptr(v));
    return isObject(j) ? asObject(j) : nullptr;
}

BufferState* bufferStateOf(JSObject* o) noexcept
{
    if (!o || o->cls() != ObjClass::ArrayBuffer)
        return nullptr;
    Rare* r = o->rare();
    return r ? static_cast<BufferState*>(r->ext) : nullptr;
}

/// `new Uint8Array(buffer, offset, length)` with the checks the constructor makes.
Value uint8View(VM& vm, JSObject* buffer, std::size_t offset, std::size_t length)
{
    BufferState* b = bufferStateOf(buffer);
    if (!b)
        throw Error(ErrorCode::TypeError, "newUint8Array needs an ArrayBuffer");
    if (b->detached)
        throw Error(ErrorCode::TypeError, "the ArrayBuffer is detached");
    if (offset > b->size || length > b->size - offset || length > 0xFFFFFFFFu)
        throw Error(ErrorCode::RangeError, "the view does not fit in the ArrayBuffer");
    JSObject* proto = vm.protos.typedArrays[std::size_t(ElemKind::Uint8)];
    return adopt(vm, toJSValue(vm.newTypedArray(proto, ElemKind::Uint8, buffer, std::uint32_t(offset), std::uint32_t(length))));
}

}  // namespace

bool isArrayBuffer(const Value& v) noexcept { return bufferStateOf(objectOf(v)) != nullptr; }

bool isTypedArray(const Value& v) noexcept
{
    const JSObject* o = objectOf(v);
    return o && o->cls() == ObjClass::TypedArray;
}

bool isDataView(const Value& v) noexcept
{
    const JSObject* o = objectOf(v);
    return o && o->cls() == ObjClass::DataView;
}

bool isProxy(const Value& v) noexcept
{
    JSObject* o = objectOf(v);
    return o && proxyOf(o) != nullptr;
}

namespace {
/// What frees the bytes `takeBytes` gave away from the payload pool: `owner` carries their size.
void releasePooled(void* data, void* owner) noexcept
{
    PoolAlloc<std::uint8_t>().deallocate(static_cast<std::uint8_t*>(data), reinterpret_cast<std::uintptr_t>(owner));
}
}  // namespace

int takeBytes(const Value& v, void** data, std::size_t* size, void (**release)(void*, void*), void** owner) noexcept
{
    JSObject* o = objectOf(v);
    BufferState* b = o ? bufferStateOf(o) : nullptr;
    if (!b)
        return 0;
    if (b->detached || b->shared || b->immutable)
        return -1;
    *size = b->size;
    if (b->release) {
        // Lent by a host: the bytes and whoever frees them go back as they came.
        b->vm->unchargeExternal(b->capacity);
        *data = std::exchange(b->data, nullptr);
        *release = std::exchange(b->release, nullptr);
        *owner = std::exchange(b->owner, nullptr);
    } else if (b->size == 0) {
        b->dropBytes();
        *data = nullptr;
        *release = nullptr;
        *owner = nullptr;
    } else {
        if (b->capacity <= TraceHeap::kMaxSmall) {
            // (In the traced heap: the host gets a copy.)
            void* copy;
            try {
                copy = PoolAlloc<std::uint8_t>().allocate(b->capacity);
            } catch (...) {
                return -1;
            }
            std::memcpy(copy, b->data, b->size);
            *data = copy;
            b->data = nullptr;
        } else {
            b->vm->disownPayload(b->capacity);
            *data = std::exchange(b->data, nullptr);
        }
        *release = &releasePooled;
        *owner = reinterpret_cast<void*>(std::uintptr_t(b->capacity));
    }
    b->size = 0;
    b->capacity = 0;
    b->detached = true;
    b->refreshViews();
    return 1;
}

bool bytes(const Value& v, std::uint8_t** data, std::size_t* size) noexcept
{
    JSObject* o = objectOf(v);
    return o && bytes(o, data, size);
}

bool bytes(JSObject* o, std::uint8_t** data, std::size_t* size) noexcept
{
    if (o->cls() == ObjClass::TypedArray) {
        auto* t = static_cast<JSTypedArray*>(o);
        *data = t->data;
        *size = std::size_t(t->length) * kElemSize[std::size_t(t->kind)];
        return true;
    }
    if (BufferState* b = bufferStateOf(o)) {
        *data = b->data;
        *size = b->detached ? 0 : b->size;
        return true;
    }
    if (o->cls() == ObjClass::DataView) {
        auto* view = static_cast<ViewState*>(o->rare()->ext);
        BufferState* b = bufferStateOf(isObject(view->buffer) ? asObject(view->buffer) : nullptr);
        if (!b || b->detached) {
            *data = nullptr;
            *size = 0;
            return true;
        }
        std::size_t length = view->length;
        if (view->tracking)
            length = view->offset <= b->size ? b->size - view->offset : 0;
        if (std::size_t(view->offset) + length > b->size)
            length = 0;
        *data = b->data + view->offset;
        *size = length;
        return true;
    }
    return false;
}

std::uint32_t elementBytes(const Value& v, Value::Bytes* out, std::uint32_t max, std::uint32_t from, std::uint32_t* length) noexcept
{
    *length = 0;
    JSObject* o = objectOf(v);
    if (!o || (o->cls() != ObjClass::Array && o->cls() != ObjClass::NumArray))
        return 0;
    const auto* a = static_cast<const JSArray*>(o);
    *length = a->length;
    if (a->nums())
        return 0;  // (an array of numbers has no view in it)
    std::uint32_t k = 0;
    for (std::uint32_t i = from; i < a->length && k < max; ++i, ++k) {
        const JSValue e = a->store[i];
        if (!isObject(e) || asObject(e)->cls() != ObjClass::TypedArray)
            break;
        const auto* t = static_cast<const JSTypedArray*>(asObject(e));
        if (t->kind != ElemKind::Uint8)
            break;
        out[k].data = t->data;
        out[k].size = t->length;
    }
    return k;
}

Value newArrayBuffer(ContextImpl& ctx, std::size_t size)
{
    VM& vm = ctx.vm();
    Locked lock(ctx);
    JSObject* o = vm.newArrayBuffer(size);
    if (!o)
        raisePending(vm);
    return adopt(vm, toJSValue(o));
}

Value newExternalArrayBuffer(ContextImpl& ctx, void* data, std::size_t size, void (*release)(void*, void*), void* owner)
{
    VM& vm = ctx.vm();
    Locked lock(ctx);
    return adopt(vm, toJSValue(vm.newExternalArrayBuffer(data, size, release, owner)));
}

namespace {
/// Bytes that SharedArrayBuffers of several contexts have: each buffer holds a `std::shared_ptr` to it as its owner.
struct SharedBlock
{
    std::uint8_t* data = nullptr;
    std::size_t size = 0;      ///< the byte length when it was shared
    std::size_t capacity = 0;
    void (*release)(void*, void*) = nullptr;  ///< of bytes that the host owns
    void* owner = nullptr;
    ~SharedBlock()
    {
        if (release)
            release(data, owner);
        else
            std::free(data);
    }
};

void releaseShared(void*, void* owner) noexcept { delete static_cast<std::shared_ptr<SharedBlock>*>(owner); }
}  // namespace

std::shared_ptr<void> shareBytes(const Value& v)
{
    BufferState* b = bufferStateOf(objectOf(v));
    if (!b || !b->shared)
        return nullptr;
    Locked lock(b->vm->ctx);
    if (b->release == &releaseShared)
        return *static_cast<std::shared_ptr<SharedBlock>*>(b->owner);
    // The bytes move out of this context's pool, to where no context owns them.
    auto block = std::make_shared<SharedBlock>();
    block->data = static_cast<std::uint8_t*>(std::calloc(b->capacity ? b->capacity : 1, 1));
    if (!block->data)
        throw std::bad_alloc();
    block->size = b->size;
    block->capacity = b->capacity;
    std::memcpy(block->data, b->data, b->size);
    b->vm->chargeExternal(b->capacity);
    b->dropBytes();
    b->data = block->data;
    b->release = &releaseShared;
    b->owner = new std::shared_ptr<SharedBlock>(block);
    b->refreshViews();
    return block;
}

Value newSharedArrayBuffer(ContextImpl& ctx, const std::shared_ptr<void>& memory)
{
    VM& vm = ctx.vm();
    Locked lock(ctx);
    const auto block = std::static_pointer_cast<SharedBlock>(memory);
    JSObject* o = vm.newExternalArrayBuffer(block->data, block->size, &releaseShared, new std::shared_ptr<SharedBlock>(block));
    o->setProto(vm, vm.protos.sharedArrayBuffer);
    bufferStateOf(o)->shared = true;
    return adopt(vm, toJSValue(o));
}

Value newExternalSharedArrayBuffer(ContextImpl& ctx, void* data, std::size_t size, void (*release)(void*, void*), void* owner)
{
    static const auto keep = [](void*, void*) {};
    const auto block = std::make_shared<SharedBlock>();
    block->data = static_cast<std::uint8_t*>(data);
    block->size = block->capacity = size;
    block->release = keep;  // (While this may throw, the bytes are the caller's.)
    Value v = newSharedArrayBuffer(ctx, block);
    block->release = release ? release : +keep;
    block->owner = owner;
    return v;
}

Value newHtmlDDA(ContextImpl& ctx)
{
    if (!ctx.options.htmlDDA)
        throw Error(ErrorCode::InvalidOperation, "newHtmlDDA needs Options::htmlDDA");
    VM& vm = ctx.vm();
    Locked lock(ctx);
    // (What test262 asks of the call: null with no argument or with the empty string. A browser's finds elements.)
    const FastNative call = [](VM&, JSValue, const JSValue*, std::uint32_t, void*) { return JSValue::null(); };
    JSFunction* f = vm.newNativeFunction(vm.protos.function, call, nullptr, vm.internKey(std::string_view("")), 0);
    f->flags |= JSFunction::kHtmlDDA;
    return adopt(vm, toJSValue(f));
}

std::vector<std::uint8_t> builtinImage(ContextImpl& ctx, std::string_view name)
{
    std::vector<std::uint8_t> out;
    VM& vm = ctx.vm();
    Locked lock(ctx);
    (void)vm;
#if SCRIPT_INTL
    if (name == "intl" && !bi::intlImage(vm, out))
        out.clear();
#endif
#if SCRIPT_TEMPORAL
    if (name == "temporal" && !bi::temporalImage(vm, out))
        out.clear();
#endif
#if SCRIPT_LANG_PYTHON
    if (name == "python" && !builtinProgramImage(vm, python::prelude(), "<python>", out))
        out.clear();
#endif
#if SCRIPT_LANG_LUA
    if (name == "lua" && !builtinProgramImage(vm, lua::prelude(), "<lua>", out))
        out.clear();
#endif
    return out;
}

void setBuiltinImage(std::string_view name, const void* data, std::size_t bytes)
{
    if (name == "intl")
        vm::setBuiltinImage(BuiltinText::Intl, static_cast<const std::uint8_t*>(data), bytes);
    else if (name == "temporal")
        vm::setBuiltinImage(BuiltinText::Temporal, static_cast<const std::uint8_t*>(data), bytes);
    else if (name == "python")
        vm::setBuiltinImage(BuiltinText::Python, static_cast<const std::uint8_t*>(data), bytes);
    else if (name == "lua")
        vm::setBuiltinImage(BuiltinText::Lua, static_cast<const std::uint8_t*>(data), bytes);
}

double settleAsyncWaits(ContextImpl& ctx, double waitMs)
{
    VM* vm = ctx.vmIfAny();
    if (!vm)
        return -1;
    Locked lock(ctx);
    return bi::settleAsyncWaits(*vm, waitMs);
}

Value newUint8Array(ContextImpl& ctx, const Value& buffer, std::size_t offset, std::size_t length)
{
    VM& vm = ctx.vm();
    Locked lock(ctx);
    return uint8View(vm, objectOf(buffer), offset, length);
}

Value newUint8Array(ContextImpl& ctx, std::size_t length, const Value* prototype, bool clear)
{
    VM& vm = ctx.vm();
    Locked lock(ctx);
    if (length > 0xFFFFFFFFu)
        throw Error(ErrorCode::RangeError, "Invalid typed array length: " + std::to_string(length));
    JSObject* proto = prototype ? objectOf(*prototype) : vm.protos.typedArrays[std::size_t(ElemKind::Uint8)];
    if (!proto)
        throw Error(ErrorCode::TypeError, "newUint8Array needs an object for the prototype");
    JSTypedArray* t = vm.newTypedArray(proto, ElemKind::Uint8, std::uint32_t(length), clear);
    if (!t)
        raisePending(vm);
    return adopt(vm, toJSValue(t));
}

// ------------------------------------------------------------- plain data ---

namespace {

/// The objects that more than one path may lead to, with their copies.
struct Cloned
{
    struct Pair
    {
        using HoldsCells = void;
        JSObject* from;
        JSObject* to;
    };
    static constexpr std::size_t kFew = 16;
    Pair few[kFew];            ///< the first pairs (most data has no more objects), then all of them are in `many`
    std::size_t count = 0;
    Vec<Pair> many;
    Vec<std::uint32_t> index;  ///< where a pair is, by its object, plus one (0: empty): from the 17th pair on
    Pair* pairs = few;
    std::uint32_t* asked = nullptr;  ///< the entry of the index that the last `placeOf` came to

    std::uint32_t& slot(const JSObject* from) noexcept
    {
        const std::size_t mask = index.size() - 1;
        std::size_t at = (reinterpret_cast<std::uintptr_t>(from) * base::kGoldenRatio64) >> 32 & mask;
        while (index[at] && pairs[index[at] - 1].from != from)
            at = (at + 1) & mask;
        return index[at];
    }
    JSObject* find(const JSObject* from) noexcept
    {
        const std::uint32_t at = placeOf(from);
        return at ? pairs[at - 1].to : nullptr;
    }
    /// Which of the pairs is that of `from`, counted from 1; 0: none.
    std::uint32_t placeOf(const JSObject* from) noexcept
    {
        if (!index.empty())
            return *(asked = &slot(from));
        for (std::size_t i = 0; i < count; ++i)
            if (pairs[i].from == from)
                return std::uint32_t(i + 1);
        return 0;
    }
    /// `from` is what `find` or `placeOf` was asked for last, and is not there.
    void add(JSObject* from, JSObject* to)
    {
        if (count < kFew) {
            few[count++] = Pair{from, to};
            return;
        }
        if (count == kFew)
            many.assign(few, few + kFew);
        many.push_back(Pair{from, to});
        pairs = many.data();
        ++count;
        if (count * 2 <= index.size()) {
            *asked = std::uint32_t(count);
            return;
        }
        index.assign(index.empty() ? 64 : index.size() * 4, 0);
        for (std::size_t i = 0; i < count; ++i)
            slot(pairs[i].from) = std::uint32_t(i + 1);
    }
};

/// A deep copy of `v`, owned, or a hole when something in it is not plain data (`Context::cloneData`).
JSValue cloneDataOf(VM& vm, JSValue v, Cloned& seen)
{
    if (!v.isCell())
        return v;
    if (isString(v) || isBigInt(v)) {
        retain(v);
        return v;
    }
    if (!isObject(v) || nativeStackLow())
        return JSValue::hole();
    JSObject* o = asObject(v);
    if (JSObject* made = seen.find(o))
        return toJSValue(made);
    Shape* shape = o->shapeOf(vm);
    if (shape->isDictionary())
        return JSValue::hole();
    if (o->cls() == ObjClass::Array) {
        // An array as it is made, with no property besides its elements, and no hole.
        auto* a = static_cast<JSArray*>(o);
        if (shape->count != 0 || shape->proto != vm.protos.array)
            return JSValue::hole();
        JSArray* out = vm.newArray(vm.protos.array, 0, a->length);
        Handle keep = Handle::adopt(toJSValue(out));
        seen.add(o, out);
        if (!a->boxed()) {
            // Numbers only: all at once.
            for (std::uint32_t i = 0; i < a->length; ++i)
                if (a->holeAt(i))
                    return JSValue::hole();
            out->appendRange(vm, a, 0, a->length);
            return keep.take();
        }
        // The elements that are copied as they are, then the rest one by one.
        std::uint32_t whole = 0;
        while (whole < a->length && !a->store[whole].isHole() && (!a->store[whole].isCell() || isString(a->store[whole])))
            ++whole;
        out->appendAll(vm, a->store, whole);
        for (std::uint32_t i = whole; i < a->length; ++i) {
            const JSValue element = a->get(i);
            if (element.isHole())
                return element;
            const JSValue copy = cloneDataOf(vm, element, seen);
            if (copy.isHole())
                return copy;
            out->append(vm, copy);
        }
        return keep.take();
    }
    if (o->cls() == ObjClass::RegExpCell || o->cls() == ObjClass::RegExp) {
        JSObject* out = asObject(bi::cloneRegExp(vm, o));
        Handle keep = Handle::adopt(toJSValue(out));
        seen.add(o, out);
        return keep.take();
    }
    if (o->cls() == ObjClass::ArrayBuffer) {
        const BufferState* b = bufferStateOf(o);
        if (!b || b->detached || b->resizable || b->shared || b->immutable)
            return JSValue::hole();
        JSObject* out = vm.newArrayBuffer(b->size);
        if (!out) {
            vm.clearException();
            return JSValue::hole();
        }
        Handle keep = Handle::adopt(toJSValue(out));
        std::memcpy(bufferStateOf(out)->data, b->data, b->size);
        seen.add(o, out);
        return keep.take();
    }
    if (o->cls() == ObjClass::TypedArray) {
        // The kind of the view, whatever its class is. The buffer goes with it, whole, if there is one.
        auto* t = static_cast<JSTypedArray*>(o);
        const Shape* root = vm.rootShapeFor(vm.protos.typedArrays[std::size_t(t->kind)], 0);
        if (t->tracking || !(t->ownsBytes() || isObject(t->buffer)))
            return JSValue::hole();
        JSTypedArray* out;
        if (t->ownsBytes()) {
            out = vm.newTypedArrayOfShape(root->id, t->kind, t->length, false);
            if (!out) {
                vm.clearException();
                return JSValue::hole();
            }
            std::memcpy(out->data, t->data, std::size_t(t->length) * kElemSize[std::size_t(t->kind)]);
        } else {
            const JSValue buffer = cloneDataOf(vm, t->buffer, seen);
            if (buffer.isHole())
                return buffer;
            Handle keep = Handle::adopt(buffer);
            out = vm.newTypedArrayOfShape(root->id, t->kind, asObject(buffer), t->byteOffset, t->length);
            seen.find(o);  // (`add` asks for it)
        }
        Handle keep = Handle::adopt(toJSValue(out));
        seen.add(o, out);
        return keep.take();
    }
    if (o->cls() == ObjClass::Date || o->cls() == ObjClass::Map || o->cls() == ObjClass::Set) {
        // One as it is made, with no property of its own.
        const bool date = o->cls() == ObjClass::Date, map = o->cls() == ObjClass::Map;
        if (shape->count != 0 || shape->proto != (date ? vm.protos.date : map ? vm.protos.map : vm.protos.set))
            return JSValue::hole();
        JSObject* out = date ? bi::cloneDate(vm, o) : bi::newMapOrSet(vm, map);
        Handle keep = Handle::adopt(toJSValue(out));
        seen.add(o, out);
        struct With
        {
            VM& vm;
            Cloned& seen;
        } with{vm, seen};
        const auto copy = [](void* w, JSValue x) { return cloneDataOf(static_cast<With*>(w)->vm, x, static_cast<With*>(w)->seen); };
        if (!date && !bi::cloneEntries(o, out, copy, &with))
            return JSValue::hole();
        return keep.take();
    }
    // A plain object whose properties are all ordinary data properties with names that are no index: the copy is of the
    // same shape, a slot at a time.
    constexpr std::uint32_t kMost = 64;
    const std::uint32_t count = shape->count;
    if (o->cls() != ObjClass::Plain || shape->proto != vm.protos.object || (shape->flags & Shape::kIndexNames) || count > kMost)
        return JSValue::hole();
    if (!(shape->marks & (Shape::kOrdinary | Shape::kNotOrdinary))) [[unlikely]] {
        Shape* s = shape;
        while (s->parent && s->attrs == attr::kDefault && s->key->kind == detail::CellKind::String)
            s = s->parent;
        shape->marks |= s->parent || (s->flags & Shape::kOwnRoot) ? Shape::kNotOrdinary : Shape::kOrdinary;
    }
    if (shape->marks & Shape::kNotOrdinary)
        return JSValue::hole();
    JSObject* out = vm.newObject(shape->root, o->h.aux);
    Handle keep = Handle::adopt(toJSValue(out));
    seen.add(o, out);
    if (count > o->h.aux)
        out->reserveSlot(vm, count - 1);
    // What is copied as it is, then the rest: the copy has all of its slots before the next object is made.
    std::uint64_t rest = 0;
    for (std::uint32_t i = 0; i < count; ++i) {
        const JSValue value = *o->slotAt(i);
        const bool whole = !value.isCell() || isString(value);
        rest |= std::uint64_t(!whole) << i;
        *out->slotAt(i) = whole ? value : JSValue::undefined();
    }
    out->h.shape = shape->id;
    for (; rest; rest &= rest - 1) {
        const auto i = std::uint32_t(__builtin_ctzll(rest));
        const JSValue copy = cloneDataOf(vm, *o->slotAt(i), seen);
        if (copy.isHole())
            return copy;
        *out->slotAt(i) = copy;
    }
    return keep.take();
}

}  // namespace

/// See `Context::cloneDataFunction`.
static JSValue cloneDataNative(VM& vm, const JSValue* args, std::uint32_t argc)
{
    if (!argc || !isObject(args[0]))
        return JSValue::undefined();
    Cloned seen;
    const JSValue made = cloneDataOf(vm, args[0], seen);
    return made.isHole() ? JSValue::undefined() : made;
}

static std::uint64_t SCRIPT_JIT_ABI cloneDataDirect(VM* vm, const JSValue* thisAndArgs, std::uint32_t argc) noexcept
{
    try {
        return cloneDataNative(*vm, thisAndArgs + 1, argc).bits;
    } catch (...) {
        return 0;  // (no memory: the native says so)
    }
}

Value cloneDataFunction(ContextImpl& ctx)
{
    VM& vm = ctx.vm();
    Locked lock(ctx);
    const FastNative native = [](VM& v, JSValue, const JSValue* args, unsigned argc, void*) -> JSValue { return cloneDataNative(v, args, argc); };
    JSFunction* f = vm.newNativeFunction(vm.protos.function, native, nullptr, vm.internKey(std::string_view("cloneData")), 1);
    f->rare()->direct = cloneDataDirect;
    return adopt(vm, toJSValue(f));
}

bool cloneData(ContextImpl& ctx, const Value& value, Value& copy)
{
    VM& vm = ctx.vm();
    Locked lock(ctx);
    JSObject* o = objectOf(value);
    if (!o)
        return false;
    Cloned seen;
    const JSValue made = cloneDataOf(vm, toJSValue(o), seen);
    if (made.isHole())
        return false;
    copy = adopt(vm, made);
    return true;
}

namespace {

/// The bytes of `packData`: a tag, then what it says. Every object has a number, in the order they begin.
enum class Pack : std::uint8_t
{
    Plain,      ///< 8 bytes: a value that is no cell
    Text8,      ///< a count, then the units as bytes
    Text16,     ///< a count, then the units
    Array,      ///< a count, then the elements
    Object,     ///< a count, then a name (a text) and a value for each property
    Again,      ///< the number of an object that began before
};
constexpr std::uint32_t kPackDepth = 1000;  ///< the thread that reads may have less stack than the one that writes
constexpr std::uint32_t kPackProperties = 64;

struct Packer
{
    VM& vm;
    std::string& out;
    Cloned seen;

    void head(Pack tag, std::uint32_t n)
    {
        char b[5] = {char(tag)};
        std::memcpy(b + 1, &n, 4);
        out.append(b, 5);
    }
    void text(StringCell* s)
    {
        if (const std::uint8_t* bytes = s->latin1()) {
            head(Pack::Text8, s->length);
            out.append(reinterpret_cast<const char*>(bytes), s->length);
            return;
        }
        const StringView units = s->text();
        Char all = 0;
        for (const Char c : units)
            all |= c;
        head(all < 256 ? Pack::Text8 : Pack::Text16, std::uint32_t(units.size()));
        if (all >= 256) {
            out.append(reinterpret_cast<const char*>(units.data()), units.size() * sizeof(Char));
            return;
        }
        const std::size_t at = out.size();
        out.resize(at + units.size());
        char* const to = &out[at];
        for (std::size_t i = 0; i < units.size(); ++i)
            to[i] = char(units[i]);
    }
    /// False for what is no plain data. (No code of the program runs here: a getter and a proxy are refused.)
    bool value(JSValue v, std::uint32_t depth)
    {
        if (!v.isCell()) {
            char b[9] = {char(Pack::Plain)};
            std::memcpy(b + 1, &v, 8);
            out.append(b, 9);
            return true;
        }
        if (isString(v))
            return text(asString(v)), true;
        if (!isObject(v) || depth == kPackDepth || nativeStackLow())
            return false;
        JSObject* o = asObject(v);
        if (const std::uint32_t at = seen.placeOf(o))
            return head(Pack::Again, at - 1), true;
        const Shape* shape = o->shapeOf(vm);
        if (shape->isDictionary())
            return false;
        if (o->cls() == ObjClass::Array) {
            auto* a = static_cast<JSArray*>(o);
            if (shape->count != 0 || shape->proto != vm.protos.array)
                return false;
            seen.add(o, nullptr);
            head(Pack::Array, a->length);
            for (std::uint32_t i = 0; i < a->length; ++i) {
                const JSValue element = a->get(i);
                if (element.isHole() || !value(element, depth + 1))
                    return false;
            }
            return true;
        }
        const std::uint32_t count = shape->count;
        if (o->cls() != ObjClass::Plain || shape->proto != vm.protos.object || (shape->flags & Shape::kIndexNames) || count > kPackProperties)
            return false;
        const Shape* steps[kPackProperties];
        const Shape* s = shape;
        for (std::uint32_t k = count; k > 0; --k, s = s->parent) {
            if (s->attrs != attr::kDefault || s->key->kind != detail::CellKind::String)
                return false;
            steps[k - 1] = s;
        }
        if (s->flags & Shape::kOwnRoot)
            return false;
        seen.add(o, nullptr);
        head(Pack::Object, count);
        for (std::uint32_t i = 0; i < count; ++i) {
            text(static_cast<StringCell*>(steps[i]->key));
            if (!value(*o->slotAt(i), depth + 1))
                return false;
        }
        return true;
    }
};

struct Unpacker
{
    VM& vm;
    const char* at;
    std::vector<JSObject*> made;  ///< (each is in one that this stack has)

    std::uint32_t count() noexcept
    {
        std::uint32_t n;
        std::memcpy(&n, at, 4);
        at += 4;
        return n;
    }
    /// A name, which the caller counts as the holder of.
    Key name()
    {
        const Pack tag = Pack(*at++);
        const std::uint32_t n = count();
        const char* const from = at;
        at += tag == Pack::Text8 ? n : std::size_t(n) * sizeof(Char);
        if (tag == Pack::Text8)
            return vm.internKey(std::string_view(from, n));
        std::u16string units(n, u'\0');
        std::memcpy(units.data(), from, std::size_t(n) * sizeof(Char));
        return vm.internKey(StringView(units));
    }
    JSValue value()
    {
        const Pack tag = Pack(*at++);
        if (tag == Pack::Plain) {
            JSValue v;
            std::memcpy(&v, at, 8);
            at += 8;
            return v;
        }
        const std::uint32_t n = count();
        switch (tag) {
            case Pack::Text8: {
                StringCell* s;
                if (n >= ContextImpl::kLatin1Length) {
                    s = vm.ctx.newStringLatin1(n);
                    std::memcpy(const_cast<std::uint8_t*>(s->latin1()), at, n);
                } else {
                    s = vm.ctx.newStringUnset(n);
                    for (std::uint32_t i = 0; i < n; ++i)
                        s->mutableChars()[i] = static_cast<unsigned char>(at[i]);
                }
                at += n;
                return JSValue::cell(s);
            }
            case Pack::Text16: {
                StringCell* s = vm.ctx.newStringUnset(n);
                std::memcpy(s->mutableChars(), at, std::size_t(n) * sizeof(Char));
                at += std::size_t(n) * sizeof(Char);
                return JSValue::cell(s);
            }
            case Pack::Array: {
                JSArray* a = vm.newArray(vm.protos.array, 0, n);
                Handle keep = Handle::adopt(toJSValue(a));
                made.push_back(a);
                for (std::uint32_t i = 0; i < n; ++i)
                    a->append(vm, value());
                return keep.take();
            }
            case Pack::Object: {
                JSObject* o = vm.newObject(vm.protos.object, std::uint8_t(std::min(n | 1, 31u)));
                Handle keep = Handle::adopt(toJSValue(o));
                made.push_back(o);
                for (std::uint32_t i = 0; i < n; ++i) {
                    const Key key = name();
                    o->addProperty(vm, key, value(), attr::kDefault);
                    detail::decRef(key);
                }
                return keep.take();
            }
            default: return toJSValue(made[n]);
        }
    }
};

}  // namespace

bool packData(ContextImpl& ctx, const Value& value, std::string& bytes)
{
    VM& vm = ctx.vm();
    Locked lock(ctx);
    const std::size_t before = bytes.size();
    Handle v = Handle::adopt(fromValue(vm, value));
    if (Packer{vm, bytes, {}}.value(v.get(), 0))
        return true;
    bytes.resize(before);
    return false;
}

Value unpackData(ContextImpl& ctx, std::string_view bytes)
{
    VM& vm = ctx.vm();
    Locked lock(ctx);
    return adopt(vm, Unpacker{vm, bytes.data(), {}}.value());
}

// ---------------------------------------------------------------- promises ---

Value newPromise(ContextImpl& ctx)
{
    VM& vm = ctx.vm();
    Locked lock(ctx);
    return adopt(vm, bi::hostNewPromise(vm));
}

void settlePromise(ContextImpl& ctx, const Value& promise, bool reject, const Value& value)
{
    VM& vm = ctx.vm();
    Locked lock(ctx);
    Handle p = Handle::adopt(fromValue(vm, promise));
    if (bi::promiseStateOf(p.get(), nullptr) < 0)
        throw Error(ErrorCode::TypeError, "not a promise");
    Handle v = Handle::adopt(fromValue(vm, value));
    bi::hostSettlePromise(vm, p.get(), reject, v.get());
}

void watchPromise(ContextImpl& ctx, const Value& promise, const Value& onFulfilled, const Value& onRejected)
{
    VM& vm = ctx.vm();
    Locked lock(ctx);
    Handle p = Handle::adopt(fromValue(vm, promise));
    if (bi::promiseStateOf(p.get(), nullptr) < 0)
        throw Error(ErrorCode::TypeError, "not a promise");
    Handle f = Handle::adopt(fromValue(vm, onFulfilled));
    Handle r = Handle::adopt(fromValue(vm, onRejected));
    bi::hostWatchPromise(vm, p.get(), f.get(), r.get());
}

int promiseState(const Value& promise, Value* result)
{
    VM& vm = vmFor(promise);
    Locked lock(vm.ctx);
    JSValue r;
    const int state = bi::promiseStateOf(JSValue::cell(detail::Access::ptr(promise)), &r);
    if (state > 0 && result)
        *result = toValue(vm, r);
    return state;
}

void enqueueMicrotask(ContextImpl& ctx, const Value& fn)
{
    VM& vm = ctx.vm();
    Locked lock(ctx);
    Handle f = Handle::adopt(fromValue(vm, fn));
    if (!isFunction(f.get()))
        throw Error(ErrorCode::TypeError, "enqueueMicrotask needs a function");
    vm.enqueueJob(3, f.get(), JSValue::undefined(), JSValue::undefined());
}

Value asyncContext(ContextImpl& ctx)
{
    VM& vm = ctx.vm();
    Locked lock(ctx);
    return toValue(vm, vm.asyncContext);
}

void setAsyncContext(ContextImpl& ctx, const Value& v)
{
    VM& vm = ctx.vm();
    Locked lock(ctx);
    vm.setAsyncContext(fromValue(vm, v));  // owned
}

/// The value there was goes over to the caller.
static JSValue swapAsyncContext(VM& vm, const JSValue* args, unsigned argc)
{
    const JSValue was = vm.asyncContext;
    retain(was);
    if (argc) {
        retain(args[0]);
        vm.setAsyncContext(args[0]);
    }
    return was;
}

static std::uint64_t SCRIPT_JIT_ABI swapAsyncContextDirect(VM* vm, const JSValue* thisAndArgs, std::uint32_t argc) noexcept
{
    if (!vm->deferred || (argc && !vm->asyncContextUsed))
        return 0;
    return swapAsyncContext(*vm, thisAndArgs + 1, argc).bits;
}

Value asyncContextFunction(ContextImpl& ctx)
{
    VM& vm = ctx.vm();
    Locked lock(ctx);
    const FastNative native = [](VM& v, JSValue, const JSValue* args, unsigned argc, void*) -> JSValue { return swapAsyncContext(v, args, argc); };
    JSFunction* f = vm.newNativeFunction(vm.protos.function, native, nullptr, vm.internKey(std::string_view("asyncContext")), 0);
    f->rare()->direct = swapAsyncContextDirect;
    return adopt(vm, toJSValue(f));
}

namespace {

/// The shapes of `shape`'s properties, first to last, when it is that of plain data: named by text, with no getter and
/// nothing hidden. 0xFFFFFFFF for any other, and for too many.
std::uint32_t plainSteps(const Shape* shape, const Shape** steps) noexcept
{
    const std::uint32_t count = shape->count;
    if (shape->isDictionary() || (shape->flags & Shape::kIndexNames) || count > kPackProperties)
        return ~0u;
    for (std::uint32_t k = count; k > 0; --k, shape = shape->parent) {
        if (shape->attrs != attr::kDefault || shape->key->kind != detail::CellKind::String)
            return ~0u;
        steps[k - 1] = shape;
    }
    return count;
}

/// See `Context::sameDataFunction`.
enum : std::uint8_t { kLooseData, kStrictData, kBareData };
std::uint8_t howOf(JSValue v) noexcept { return v == JSValue::boolean(true) ? kStrictData : v == JSValue::int32(2) ? kBareData : kLooseData; }
int sameData(VM& vm, JSValue a, JSValue b, std::uint8_t how, std::uint32_t depth)
{
    if (a.bits == b.bits)
        return 1;
    if (!isObject(a) || !isObject(b)) {
        const bool strict = how != kLooseData;
        if (sameValueZero(a, b) && !(strict && a.isNumber() && std::signbit(a.asNumber()) != std::signbit(b.asNumber()) && a.asNumber() == 0))
            return 1;
        return strict || (isString(a) && isString(b)) || (a.isNumber() && b.isNumber()) ? 0 : -1;
    }
    const int missing = how == kBareData ? -1 : 0;  // (a property that is undefined is as none)
    JSObject *x = asObject(a), *y = asObject(b);
    if (x->cls() != y->cls() || depth == kPackDepth || nativeStackLow())
        return -1;
    Shape *sx = x->shapeOf(vm), *sy = y->shapeOf(vm);
    if (x->cls() == ObjClass::Array) {
        const auto *p = static_cast<JSArray*>(x), *q = static_cast<JSArray*>(y);
        if (sx->count != 0 || sy->count != 0 || sx->proto != vm.protos.array || sy->proto != vm.protos.array || sx->isDictionary() ||
            sy->isDictionary() || p->length != q->length)
            return -1;
        for (std::uint32_t i = 0; i < p->length; ++i) {
            const JSValue e = p->get(i), f = q->get(i);
            if (e.isHole() || f.isHole())
                return -1;
            if (const int r = sameData(vm, e, f, how, depth + 1); r != 1)
                return r;
        }
        return 1;
    }
    if (sx->proto != sy->proto)
        return how == kStrictData && x->cls() == ObjClass::Plain ? 0 : -1;
    if (x->cls() != ObjClass::Plain) {
        if (sx->count != 0 || sy->count != 0 || sx->isDictionary() || sy->isDictionary())
            return -1;
        if (x->cls() == ObjClass::Date) {
            const double t = bi::dateTime(x), u = bi::dateTime(y);
            return t == u || (how == kStrictData && t != t && u != u);
        }
        if ((x->cls() == ObjClass::Map && sx->proto == vm.protos.map) || (x->cls() == ObjClass::Set && sx->proto == vm.protos.set))
            return bi::sameTables(vm, x, y, how, depth + 1, sameData);
        if (x->cls() == ObjClass::TypedArray) {
            const auto *p = static_cast<JSTypedArray*>(x), *q = static_cast<JSTypedArray*>(y);
            if (p->kind != q->kind || (how != kStrictData && (p->kind == ElemKind::Float32 || p->kind == ElemKind::Float64 || p->kind == ElemKind::Float16)))
                return -1;
            return p->length == q->length && (!p->length || !std::memcmp(p->data, q->data, std::size_t(p->length) * kElemSize[std::size_t(p->kind)]));
        }
        if (x->cls() == ObjClass::ArrayBuffer) {
            const auto *p = static_cast<BufferState*>(x->rare()->ext), *q = static_cast<BufferState*>(y->rare()->ext);
            if (p->shared || q->shared || p->detached || q->detached)
                return -1;
            return p->size == q->size && (!p->size || !std::memcmp(p->data, q->data, p->size));
        }
        return -1;
    }
    if (sx->proto != vm.protos.object)
        for (JSObject* p = sx->proto; p; p = p->shapeOf(vm)->proto)
            if (p->cls() == ObjClass::Proxy || p->findOwn(vm, vm.atoms.symToStringTag))
                return -1;  // an object that says what it is: a key, or one with fields that are not seen here
    const Shape* steps[kPackProperties];
    const std::uint32_t count = plainSteps(sx, steps);
    if (count == ~0u)
        return -1;
    if (sx != sy) {
        const Shape* others[kPackProperties];
        const std::uint32_t n = plainSteps(sy, others);
        if (n != count)
            return n == ~0u ? -1 : missing;
    }
    for (std::uint32_t i = 0; i < count; ++i) {
        std::int32_t at = std::int32_t(i);
        if (sx != sy) {
            at = sy->indexOf(steps[i]->key);
            if (at < 0)
                return missing;
        }
        if (const int r = sameData(vm, *x->slotAt(i), *y->slotAt(std::uint32_t(at)), how, depth + 1); r != 1)
            return r;
    }
    return 1;
}

std::uint64_t SCRIPT_JIT_ABI sameDataDirect(VM* vm, const JSValue* thisAndArgs, std::uint32_t argc) noexcept
{
    if (argc < 3)
        return 0;
    return JSValue::int32(sameData(*vm, thisAndArgs[1], thisAndArgs[2], howOf(thisAndArgs[3]), 0)).bits;
}

}  // namespace

Value sameDataFunction(ContextImpl& ctx)
{
    VM& vm = ctx.vm();
    Locked lock(ctx);
    const FastNative native = [](VM& v, JSValue, const JSValue* args, unsigned argc, void*) -> JSValue {
        const JSValue none = JSValue::undefined();
        return JSValue::int32(sameData(v, argc > 0 ? args[0] : none, argc > 1 ? args[1] : none, argc > 2 ? howOf(args[2]) : kLooseData, 0));
    };
    JSFunction* f = vm.newNativeFunction(vm.protos.function, native, nullptr, vm.internKey(std::string_view("sameData")), 3);
    f->rare()->direct = sameDataDirect;
    return adopt(vm, toJSValue(f));
}

Value bytesFunctions(ContextImpl& ctx)
{
    VM& vm = ctx.vm();
    Locked lock(ctx);
    return adopt(vm, newBytesFunctions(vm));
}

Value kindFunctions(ContextImpl& ctx)
{
    VM& vm = ctx.vm();
    Locked lock(ctx);
    return adopt(vm, newKindFunctions(vm));
}

bool hasPendingJobs(ContextImpl& ctx) noexcept
{
    VM* vm = ctx.vmIfAny();
    return vm && (!vm->jobs.empty() || !vm->rejectedUnhandled.empty());
}

bool isNative(const Value& v) noexcept
{
    return instanceOf(JSValue::cell(detail::Access::ptr(v))) != nullptr;
}

void* nativeHandle(const Value& v, const void* typeKey) noexcept
{
    const HostInstance* i = instanceOf(JSValue::cell(detail::Access::ptr(v)));
    return i && i->typeKey == typeKey ? i->data : nullptr;
}

}  // namespace host
}  // namespace vm
}  // namespace internal

namespace {
inline internal::vm::JSValue quickArgument(const std::uint64_t* args, std::uint32_t count, std::uint32_t i) noexcept
{
    return i < count ? internal::vm::JSValue{args[i]} : internal::vm::JSValue::undefined();
}
}  // namespace

bool Context::QuickCall::isUndefined(std::uint32_t i) const noexcept { return quickArgument(args_, count_, i).isUndefined(); }

bool Context::QuickCall::isTrue(std::uint32_t i) const noexcept { return quickArgument(args_, count_, i).bits == internal::vm::JSValue::boolean(true).bits; }

bool Context::QuickCall::number(std::uint32_t i, double& out) const noexcept
{
    const internal::vm::JSValue v = quickArgument(args_, count_, i);
    if (!v.isNumber())
        return false;
    out = v.asNumber();
    return true;
}

bool Context::QuickCall::bytes(std::uint32_t i, std::uint8_t*& data, std::size_t& size) const noexcept
{
    const internal::vm::JSValue v = quickArgument(args_, count_, i);
    return internal::vm::isObject(v) && internal::vm::host::bytes(internal::vm::asObject(v), &data, &size);
}

bool Context::QuickCall::text(std::uint32_t i, const char16_t*& units, const char*& latin1, std::size_t& size) const noexcept
{
    const internal::vm::JSValue v = quickArgument(args_, count_, i);
    if (!internal::vm::isString(v) || (internal::vm::asString(v)->bits & internal::StringCell::kRope))
        return false;
    const internal::StringCell* const s = internal::vm::asString(v);
    size = s->length;
    latin1 = reinterpret_cast<const char*>(s->latin1());
    units = latin1 ? nullptr : s->text().data();
    return true;
}

std::uint64_t Context::QuickCall::undefined() const noexcept { return internal::vm::JSValue::undefined().bits; }
std::uint64_t Context::QuickCall::boolean(bool b) const noexcept { return internal::vm::JSValue::boolean(b).bits; }
std::uint64_t Context::QuickCall::number(double d) const noexcept { return internal::vm::JSValue::boxNumber(d).bits; }
std::uint64_t Context::QuickCall::bigUint64(std::uint64_t v) const noexcept
{
    return internal::vm::bigintFromInt64(*static_cast<internal::vm::VM*>(engine_), std::int64_t(v), true).bits;
}
}  // namespace script
