// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// libscript -- the engine instance: one heap, every language, one lock.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "script/diagnostic.hpp"
#include "script/language.hpp"
#include "script/value.hpp"

namespace script {

namespace internal {
struct ContextImpl;
struct CompiledUnit;
}  // namespace internal

class Context;

// ------------------------------------------------------------ call info ---

/// The arguments of a native (host) function call, whichever language made it.
class CallInfo
{
public:
    Context& context() const noexcept { return *ctx_; }
    /// The receiver of an instance method; null for a static one.
    const Value& thisValue() const noexcept { return *this_; }
    /// The arguments (C++17 has no `std::span`); valid for the length of the call, a vector made of them for longer.
    class Args
    {
    public:
        const Value* data() const noexcept { return data_; }
        std::size_t size() const noexcept { return size_; }
        bool empty() const noexcept { return size_ == 0; }
        const Value* begin() const noexcept { return data_; }
        const Value* end() const noexcept { return data_ + size_; }
        const Value& operator[](std::size_t i) const noexcept { return data_[i]; }
        operator std::vector<Value>() const { return std::vector<Value>(begin(), end()); }

    private:
        const Value* data_ = nullptr;
        std::size_t size_ = 0;
        friend struct detail::Access;
    };
    Args args() const noexcept { return args_; }
    std::size_t size() const noexcept { return args_.size(); }
    /// The arguments in one run of `size()` values; valid for the length of the call.
    const Value* argData() const noexcept { return args_.data(); }
    /// Out-of-range indices read as `undefined`, like a JavaScript call
    /// would see them. The C# compiler checks arity, so this only matters for
    /// calls made straight from C++.
    /// (The argument itself, good for the length of the call: no count is taken for a look at it.)
    const Value& arg(std::size_t i) const
    {
        return i < args_.size() ? args_[i] : missing();
    }
    /// True when invoked through `new`.
    bool isConstructorCall() const noexcept { return isNew_; }

    /// Convert argument `i`, raising an error naming the function if the
    /// value does not fit. Defined in binding.hpp.
    template <class T>
    T arg(std::size_t i) const;

    [[noreturn]] void fail(ErrorCode code, std::string_view message) const;

private:
    CallInfo() = default;
    static const Value& missing() noexcept;  ///< undefined, for an argument that was not passed
    Context* ctx_ = nullptr;
    const Value* this_ = nullptr;
    Args args_;
    bool isNew_ = false;
    friend struct detail::Access;
};

using NativeFunction = std::function<Value(CallInfo&)>;

// ------------------------------------------------------------- assembly ---

/// A compiled program, in whichever language it was written.
///
/// Compilation and execution are separate steps. `Context::compile` produces
/// an Assembly that is ready to run and `Context::run` runs it, as often as
/// wanted, without parsing or checking anything again. A C# assembly is
/// metadata plus typed bytecode with every name resolved and every call site
/// bound; `serialize` writes that state to bytes another process can
/// `Context::load`. A JavaScript assembly is the compiled program with its
/// closures; `serialize` writes its code for `Context::loadImage` of the
/// same build of the library.
///
/// An Assembly belongs to the Context that produced it.
class Assembly
{
public:
    Assembly();
    ~Assembly();
    Assembly(Assembly&&) noexcept;
    Assembly& operator=(Assembly&&) noexcept;
    Assembly(const Assembly&);
    Assembly& operator=(const Assembly&);

    explicit operator bool() const noexcept { return impl_ != nullptr; }
    const std::string& name() const noexcept;
    Language language() const noexcept;
    /// `Type.Method` for every method a C# assembly defines; the function
    /// names of a JavaScript program.
    std::vector<std::string> methods() const;
    /// The synthesized or declared entry point, or "" if there is none.
    std::string entryPoint() const;

    /// The portable image of a C# assembly: a header, the string and type
    /// tables, then one blob of bytecode per method. Stable across runs and
    /// machines. A JavaScript program on the vm core gives an image for
    /// `Context::loadImage`, good for the same build of the library; it
    /// throws `Error(NotSupported)` when the program has a direct `eval` or
    /// a tagged template. So do the other languages.
    std::vector<std::uint8_t> serialize() const;
    /// Bytes the compiled form occupies, excluding the heap it allocates.
    std::size_t imageSize() const noexcept;

    internal::CompiledUnit* impl() const noexcept { return impl_.get(); }

private:
    explicit Assembly(std::shared_ptr<internal::CompiledUnit> impl);
    std::shared_ptr<internal::CompiledUnit> impl_;
    friend class Context;
};

// --------------------------------------------------------------- module ---

/// Names of the global scope that a module's code reads as something else (`ModuleInfo::replace`).
struct SourceReplacements
{
    std::vector<std::pair<std::string, std::string>> defines;  ///< as `TranspileOptions::defines`
    std::vector<std::string> drop;                             ///< as `TranspileOptions::drop`
};

class ParsedModule;

/// What a JavaScript or TypeScript module needs from its host (`Context::compileModule`). The compiled program's value is a
/// function. A module (`isModule`) is called as `f(module, ns0, ns1, ...)`: `module` is an object of the host's, and each
/// `nsI` the namespace object of `requests[imports[I].request]`. The module first calls `module.export([name0, getter0,
/// name1, getter1, ...])` once with a getter for each export in `exports` whose request is `kLocal`, in that order; `import(x)`
/// calls `module.import(x)`, `import.meta` reads `module.meta`. An imported binding reads the property of its namespace
/// object each time (a live binding) and cannot be assigned.
struct ModuleInfo
{
    static constexpr std::uint32_t kLocal = 0xFFFFFFFFu;
    struct Request
    {
        std::string specifier;
        std::string type;  ///< `with { type: "json" }`, or empty
        /// "defer" for `import defer * as ns from` and "source" for `import source x from`, else empty. The import of
        /// such a request has the name "*": the host gives the deferred namespace, or the source of the module.
        std::string phase;
    };
    struct Import
    {
        std::uint32_t request = 0;
        std::string name;  ///< what the binding reads; "*" for `import * as x` (the parameter is the namespace itself)
    };
    struct Export
    {
        std::string name;
        std::uint32_t request = kLocal;  ///< a binding of another module (`export { x } from "y"`), or kLocal
        std::string importName;          ///< its name there; "*" for `export * as name from`
        /// A local binding that never changes once set (`const`, a function or class nothing assigns): its value may be
        /// copied once the module has run.
        bool fixed = false;
    };
    std::vector<Request> requests;
    std::vector<Import> imports;
    std::vector<Export> exports;
    std::vector<std::uint32_t> starExports;  ///< `export * from`: requests
    /// The source has `import`, `export` or a top-level `await`. When it has none, the function is the source as the body
    /// of a sloppy function that takes the host's `scriptParams` and then `module`: a CommonJS wrapper.
    bool isModule = false;
    bool isAsync = false;  ///< the function is async: the top level awaits
    /// Set by the host before the call, for a host that links a module before it runs it, as the language does. The
    /// function of a module (`isModule`) is then a generator function, an async one when `isAsync`. A call of it makes the
    /// module's function declarations, calls `module.export` and runs nothing else: a module that imports this one in a
    /// cycle can call its functions before this one has run. The first `next()` of the generator runs the module, to
    /// its end or, when `isAsync`, to its first `await` (the promise `next()` gave is settled at its end).
    bool twoStep = false;
    /// Set by the host before the call: what the code reads in place of some global names. The rest of the source, its
    /// lines and its columns stay as they are.
    const SourceReplacements* replace = nullptr;
    /// Set by the host before the call: read JSX, whatever the name of the source ends with.
    bool jsx = false;
    /// Set by the host before the call, for a source of its own: the global names of the code are the properties of the
    /// global object, never the `let`, `const` and `class` that a program's scripts declare. An image keeps it.
    bool hostScope = false;
};

// ------------------------------------------------------------------ jit ---

/// Native code generation for the statically typed languages. The arm64 and
/// x86-64 back ends report themselves unavailable on any other host, so
/// `Mode::Tiered` is always safe to ask for.
struct JitOptions
{
    enum class Mode
    {
        Off,      ///< interpret everything
        Tiered,   ///< interpret, then compile a method once it gets hot
        Eager,    ///< compile every method when its assembly is loaded
    };

    /// Tiered wherever there is a code generator: the interpreter's answer and native code's are the same, only faster.
    Mode mode = Mode::Tiered;
    /// Calls (or loop back-edges) before a method is handed to the back end.
    std::uint32_t threshold = 200;
    /// Cap on the code cache, in bytes; 0 means unbounded.
    std::size_t codeCacheLimit = 32u << 20;
    /// Write the generated code to the print handler, for debugging.
    bool dumpCode = false;
};

// ---------------------------------------------------------- host members ---

/// One member of a host class, as the binding layer describes it: the C++
/// signature spelled in each language's type system. Filled in by
/// binding.hpp; rarely written by hand.
struct HostMember
{
    enum Kind : std::uint8_t
    {
        Method,
        Constructor,
        Property,  ///< a getter, and a setter when one was given
        Constant,  ///< a static read-only value
    };

    Kind kind = Method;
    std::string name;
    bool isStatic = true;
    std::string csharpReturn = "void";
    std::vector<std::string> csharpParams;
    std::string typescriptReturn = "void";
    std::vector<std::string> typescriptParams;
};

// -------------------------------------------------------------- context ---

/// An isolated engine instance. Everything reachable from a Context -- values,
/// objects, types, assemblies, the JavaScript global object -- belongs to that
/// Context and must not be mixed with another one. One Context runs every
/// language this build contains, on one heap, so a value made by one language
/// can be handed to another through the host.
///
/// Every public entry point takes the Context's recursive lock, so a Context
/// may be shared between threads; calls are serialized. Contexts share no
/// global state, so the way to get parallelism is one Context per thread.
class Context
{
public:
    struct Options
    {
        std::size_t memoryLimit = 0;         ///< bytes; 0 means unbounded
        std::size_t stackLimit = 512;        ///< maximum call depth
        std::size_t gcThreshold = 16u << 20;  ///< heap growth between collections (C#: or a cell for each 64 bytes of it)
        std::size_t maxGcThreshold = 0;       ///< hard ceiling on auto-paced collection growth (0 means auto-paced)
        bool threadSafe = true;              ///< take the lock on every entry point
        /// The language of a source whose name has no telling extension.
        /// `Auto` means the first language this build contains, in the order
        /// C#, TypeScript, JavaScript.
        Language language = Language::Auto;
        CompileOptions compile;              ///< how the C# front end compiles
        CheckOptions check;                  ///< how strictly TypeScript is checked
        JitOptions jit;                      ///< native code generation
        /// `eval` and `new Function` compile and run strings a program makes. Off, the engine runs only the source its
        /// host hands it, and both are a TypeError.
        bool runtimeCode = false;
        /// JavaScript: a script may declare a `let`, `const` or `class` name that a script run before it declared. The new
        /// binding takes the place of the old one, so that a host can run one script many times in one context. Off, the
        /// second declaration is a SyntaxError, as the language has it.
        bool redeclare = true;
        /// JavaScript: `Atomics.wait` may block the thread that runs the context (the [[CanBlock]] of its agent). Off, it
        /// is a TypeError.
        bool canBlock = true;
        /// JavaScript: `newHtmlDDA` can make the object with the [[IsHTMLDDA]] slot (the `document.all` of a browser). A
        /// context with this on interprets everything: native code does not know that object.
        bool htmlDDA = false;
        /// JavaScript: an error has a `stack` property of its own, a data property that is writable and not enumerable,
        /// as in JavaScriptCore and V8, and `Error.prototype` has no `stack`. Off, `stack` is an accessor of
        /// `Error.prototype`, as the proposal has it, whose setter takes strings only: an error has no `stack` of its
        /// own until one is assigned.
        bool ownErrorStack = false;
        /// Runtime memory pacing profile for the traced heap (docs/memory.md).
        /// `Counted` selects the compact low-memory profile (2 MiB default growth threshold, 4 MiB ceiling, and tight
        /// nursery micro-sweeps); `Deferred` selects the throughput profile (16 MiB default base, auto-paced).
        enum class Memory : std::uint8_t
        {
            Counted,
            Deferred,
        };
        Memory memory = Memory::Deferred;
        /// Accepted, and without effect, for the same reason: letting go of a structure costs nothing.
        std::size_t freeBudget = 0;
        /// When garbage is collected. `Auto`: as the heap grows, and about once a second in a program that makes little.
        /// `Manual`: when the host calls `collectGarbage`. The vm core's values are collected without it only after four
        /// times `gcThreshold` of growth.
        enum class Cycles : std::uint8_t
        {
            Auto,
            Manual,
        };
        Cycles cycles = Cycles::Auto;
        /// Threads that may help this one with a collection of a large heap, which waits for them; one of them also
        /// makes the pages ready that compiled code will go to. They belong to the process and sleep between uses. 0: the
        /// engine starts no thread. (The vm core's values.)
        unsigned helperThreads = 4;
        /// Of the heap of the vm core's values, how many parts of 2 MiB get their pages as they are used. Those after them are
        /// made ready whole, which takes less time and more memory. 2 keep a program small that needs a little more than one.
        unsigned smallSegments = 2;
    };

    struct Stats
    {
        std::uint64_t liveObjects = 0;
        std::uint64_t liveStrings = 0;
        std::uint64_t heapBytes = 0;      ///< bytes charged to the heap right now
        std::uint64_t reservedBytes = 0;  ///< memory the cell pools hold, the vm core's among them
        std::uint64_t totalAllocated = 0;
        std::uint64_t gcRuns = 0;
        std::uint64_t gcFreed = 0;          ///< cells reclaimed by cycle collection
        std::uint64_t strings = 0;          ///< interned strings alive right now
        std::uint64_t assemblies = 0;       ///< C# assemblies loaded
        std::uint64_t methodsCompiled = 0;  ///< methods the jit turned into native code
        std::uint64_t nativeCodeBytes = 0;
        std::uint64_t pendingJobs = 0;      ///< queued promise reactions
        // For a process that runs for months: what must stay flat once the program's working set is reached.
        std::uint64_t shapesAlive = 0;      ///< vm core: shapes in use
        std::uint64_t shapeIdsUsed = 0;     ///< vm core: shape ids ever handed out (an id comes back to be used again)
        std::uint64_t shapeIdsRetired = 0;  ///< vm core: ids worn out and not to be used again
        std::uint64_t shapeIdsLimit = 0;    ///< vm core: ids there is room for
        std::uint64_t codeHoleBytes = 0;    ///< vm core: free bytes between compiled functions (pages given back)
        std::uint64_t codeLostBytes = 0;    ///< vm core: freed code space not remembered
        std::uint64_t codeRetiredBytes = 0; ///< vm core: optimized code no longer run and not yet freed
        std::uint64_t codeDroppedBytes = 0; ///< vm core: baseline code of functions gone cold, freed so far (in total)
        std::uint64_t valueStackBytes = 0;  ///< vm core: the registers' stack in use (filled), up to a deep recursion's until it ends
        std::uint64_t payloadMappedBytes = 0;    ///< out-of-line storage pool, process-wide: mapped
        std::uint64_t payloadRetainedBytes = 0;  ///< ... of which idle
        std::uint64_t tableBytes = 0;       ///< vm core: the collector's and scheduler's own tables (capacity, not use)
    };

    Context();
    explicit Context(const Options& options);
    ~Context();
    Context(Context&&) noexcept;
    Context& operator=(Context&&) noexcept;
    Context(const Context&) = delete;
    Context& operator=(const Context&) = delete;

    /// Hold the Context's lock across several operations so no other thread
    /// interleaves with them. Reentrant.
    class Lock
    {
    public:
        explicit Lock(Context& ctx);
        ~Lock();
        Lock(const Lock&) = delete;
        Lock& operator=(const Lock&) = delete;

    private:
        Context* ctx_;
    };

    // --------------------------------------------------------- compile ---

    /// Compile `source` into a ready-to-run assembly. The language is taken
    /// from `language`, else from the extension of `name`, else from the
    /// options. Throws `Error(SyntaxError)` when the source does not parse
    /// and `CompileError` carrying every diagnostic when it does not compile.
    Assembly compile(std::string_view source, std::string_view name = "<assembly>",
                     Language language = Language::Auto);
    Assembly compileFile(const std::string& path, Language language = Language::Auto);
    /// Compile `source` as an ES module, or as a script in a function (see `ModuleInfo`). JavaScript and TypeScript (not
    /// checked) on the vm core. Running the assembly gives the module's function. `lazy` false compiles every function
    /// now, not at its first call: for an image of the whole program (`Assembly::serialize`), which then starts with no
    /// parse at all.
    Assembly compileModule(std::string_view source, std::string_view name, ModuleInfo& info,
                           const std::vector<std::string>& scriptParams = {}, Language language = Language::Auto,
                           bool lazy = true);
    /// The same of a source that was parsed ahead, which is then used up.
    Assembly compileModule(ParsedModule&& module, ModuleInfo& info);
    /// Read back the image `Assembly::serialize` wrote of a JavaScript program or module function (vm core): no parse and
    /// no compile. `source` is the text the program was compiled from; a function left to compile reads it at its first
    /// call. An empty assembly when the bytes are not an image of this build of the library, or not of `source`: compile
    /// the source then. A module's `ModuleInfo` is not in the image. `bytesStay`: the bytes stay as they are for as long
    /// as the context lives (static data, a file mapped for the process), and so does `source`, which must be the text
    /// the image was made from (only its length is checked; it is not copied). Each function is then read from the bytes
    /// at its first call, and the functions never called cost no time and no memory.
    Assembly loadImage(const void* data, std::size_t bytes, std::string_view source, std::string_view name,
                       bool bytesStay = false);
    /// The image of one of the engine's own JavaScript texts, compiled now: `"intl"` (the text behind `Intl` and the
    /// locale methods), `"temporal"` (`Temporal`), `"python"` or `"lua"` (what runs before a program in that language). A
    /// host makes it when it is built and gives it to
    /// `script::setBuiltinImage` when it starts: the first use of `Intl` then does not parse and compile the text.
    /// Empty when this build has no such text. An image is for the build of the library that wrote it.
    std::vector<std::uint8_t> builtinImage(std::string_view name);
    /// Compile without throwing on diagnostics. An empty result means the
    /// program is good and `out`, if given, holds the assembly. A syntax
    /// error still throws, because there is no program to report on.
    std::vector<Diagnostic> diagnose(std::string_view source, std::string_view name = "<check>",
                                     Assembly* out = nullptr, Language language = Language::Auto);
    /// Read back an image written by `Assembly::serialize`. Throws
    /// `Error(BadImage)` if the bytes are not an image of this version.
    Assembly load(const void* data, std::size_t bytes);
    /// Compile every method of `assembly` the code generator handles, and
    /// return how many that was. `CompileOptions::native` does this for you;
    /// this is the form to call when the decision comes later.
    std::size_t compileNative(const Assembly& assembly);

    // ------------------------------------------------------------- run ---

    /// Compile and run in one step, returning what the program returned: the
    /// value of `Main`, or the completion value of the last statement.
    Value eval(std::string_view source, std::string_view name = "<eval>",
               Language language = Language::Auto);
    Value evalFile(const std::string& path, Language language = Language::Auto);
    /// Run an assembly's entry point.
    Value run(const Assembly& assembly, const std::vector<Value>& args = {});
    Value run(const Assembly& assembly, const Value* args, std::size_t count);
    /// Call `Type.Method(args...)` in a C# assembly. The overload is picked
    /// from the arguments.
    Value call(const Assembly& assembly, std::string_view qualifiedMethod,
               const std::vector<Value>& args = {});
    Value call(const Assembly& assembly, std::string_view qualifiedMethod, const Value* args, std::size_t count);
    /// Add ambient TypeScript declarations -- `declare function`,
    /// `interface`, `type` -- that every later TypeScript compile starts
    /// with. Declarations accumulate. Bindings made through `Class<T>` and
    /// `hostClass` declare themselves.
    void declare(std::string_view declarations);
    /// The JavaScript global object. Top-level declarations of every
    /// TypeScript and JavaScript program land here.
    Value global() const;
    /// Copies the global variables for the code of the host (`ModuleInfo::hostScope`), once it has made them all: that code
    /// reads the copies from now on, and what a program does to a global is not its business.
    void keepHostGlobals();
    /// Gives that code another value for the global variable `name`: for one that an accessor makes on first use.
    void setHostGlobal(std::string_view name, const Value& value);

    // ---------------------------------------------------------- realms ---

    /// A realm of JavaScript: a global object with built-in objects of its own (`Object`, `Array`, ...). A context has
    /// one (number 0) and can have more. All realms of a context share its heap, so an object of one realm is an
    /// ordinary object in every other. A function runs in the realm it was made in, whichever realm calls it.
    using Realm = std::uint32_t;
    /// A new realm. Returns 0 when the context has no room for one more: it has room for 255 besides the first. The number of
    /// a realm that was let go of is used again once none of its functions is left.
    Realm createRealm();
    /// The realm that runs now: in a native function, the realm that function was made in.
    Realm realm() const;
    /// Lets go of what `realm` has, once nothing runs in it. Objects of the realm live on while something holds them.
    /// A call of a function of the realm throws a TypeError from then on.
    void releaseRealm(Realm realm);
    /// While it lives, the context works in `realm`: `global`, `eval`, `run`, `function` and the class bindings are
    /// that realm's. Throws a TypeError for a realm that is gone.
    class RealmScope
    {
    public:
        RealmScope(Context& ctx, Realm realm);
        ~RealmScope();
        RealmScope(const RealmScope&) = delete;
        RealmScope& operator=(const RealmScope&) = delete;

    private:
        Context* ctx_;
        Realm back_;
        bool entered_ = false;
    };

    // ------------------------------------------------------- factories ---

    Value str(std::string_view utf8);
    /// As `str`, for text that is data (a cell of a database row, a field of a record), not a name: a short one is
    /// not entered in the table of names, where `str` looks it up and leaves it to be swept. Use `str` for property
    /// names and for text that repeats.
    Value text(std::string_view utf8);
    /// A string of `length` UTF-16 units that `fill(units, state)` writes in place: a long text the caller produces
    /// (base64, hex, latin1) goes into the string without a copy on the way. `fill` must write every unit and must not
    /// call back into the context.
    Value strFill(std::size_t length, void (*fill)(char16_t* units, void* state), void* state);
    /// A string of `length` characters below 256 (ASCII or Latin-1 text), which `fill` writes as one byte each. A long
    /// one is kept as bytes, half the memory of its UTF-16 units, until a program reads its characters: for a text
    /// that is mostly passed along (base64, hex, a file's text). `Value::latin1` reads the bytes back with no copy.
    Value strFill8(std::size_t length, void (*fill)(std::uint8_t* bytes, void* state), void* state);
    template <class F>
    Value strFill8(std::size_t length, F&& fill)
    {
        return strFill8(length, [](std::uint8_t* bytes, void* f) { (*static_cast<F*>(f))(bytes); }, &fill);
    }
    template <class F>
    Value strFill(std::size_t length, F&& fill)
    {
        return strFill(length, [](char16_t* units, void* f) { (*static_cast<F*>(f))(units); }, &fill);
    }
    Value symbol(std::string_view description);
    /// A JavaScript bigint of an unsigned 64-bit value (a hash, a file offset), made without arithmetic in script.
    Value bigUint64(std::uint64_t value);
    /// The same of a signed value (a database's integer).
    Value bigInt64(std::int64_t value);
    /// A fresh JavaScript object or array.
    Value object();
    Value array(std::size_t reserve = 0);
    Value array(const std::vector<Value>& items);
    /// An array of `count` values, and an object with the properties `keys[i]` (strings): `values[i]`, each made in
    /// one call, for a native that makes many rows.
    Value array(const Value* items, std::size_t count);
    Value object(const Value* keys, const Value* values, std::size_t count);
    /// A new object with the property names of `like` and these values, in the order `like` got its names: `like`
    /// is an object from the call above with `count` names, kept by the caller (one for all rows of a result). The
    /// names are not looked at again. Returns undefined when `like` is no such object: make the row the other way.
    Value objectLike(const Value& like, const Value* values, std::size_t count);
    /// One value of a row. `Text`: UTF-8 data, as `text` takes it; `Held`: a value the caller made.
    struct RowCell
    {
        enum Kind : std::uint8_t { Null, Number, Text, Held } kind = Null;
        double number = 0;
        std::string_view text;
        const Value* held = nullptr;
    };
    /// `rows.push(objectLike(like, …))`, or with no `like` a push of an array of the cells, with no `Value` for the cells
    /// and the row: for results of very many rows. Returns false, and pushes nothing, where `objectLike` gives undefined.
    bool appendRow(const Value& rows, const Value* like, const RowCell* cells, std::size_t count);
    /// A JavaScript function that runs C++.
    Value function(std::string_view name, NativeFunction fn, int arity = 0);
    /// A JavaScript function of numbers that runs C++, for a function a program calls very often (an export of a
    /// WebAssembly module): `fn(data, args, count)` gets every argument as a number, converted as `Number(x)` does,
    /// and returns the result; no `Value` is made on the way. `count` is at least `arity`: a missing argument is NaN.
    /// `fn` may throw what a `NativeFunction` may. `returnsValue` false: the function gives `undefined`.
    /// `release(data)` is called when the function is collected.
    using NumberFunction = double (*)(void* data, const double* args, std::size_t count);
    /// A second way into such a function, for compiled code: `call(target, slots)` with each argument in a slot of 8 bytes
    /// as its kind says (an int32 in the low half, a float in the low half, a double), and the result in the first slot.
    /// It runs no script, makes no value and throws nothing. Not 0: it failed; the engine then calls `fn`, which throws
    /// what ended this call and does not run the function again.
    struct NumberEntry
    {
        static constexpr std::size_t kMost = 8;
        /// Bool: only a result, 0 or 1 in the low half. Address: only a parameter of `function`, a pointer.
        enum Kind : std::uint8_t { None, Int32, Float, Double, Bool, Address };
        int (*call)(void* target, std::uint64_t* slots) = nullptr;
        void* target = nullptr;
        /// In place of `call`: a C function with these parameters (at most `kMostWhole` that are no floating-point
        /// numbers) and this result, called as it is while the int at `busy` is 0 (always, when `busy` is null). It must not
        /// call back into the engine. The int at `failed`, when that is given, is not 0 after a call that failed, as above.
        static constexpr std::size_t kMostWhole = 6;
        void* function = nullptr;
        const int* busy = nullptr;
        const int* failed = nullptr;
        std::uint8_t count = 0;
        Kind params[kMost] = {};
        Kind result = None;
    };
    /// `entry(data, out)`, when given, fills in the second way or returns false when there is none: asked once, for a
    /// function that is called often.
    Value numberFunction(std::string_view name, NumberFunction fn, void* data, int arity, bool returnsValue = true,
                         void (*release)(void* data) = nullptr, bool (*entry)(void* data, NumberEntry& out) = nullptr);
    /// Gives a function made with `function` such a second way. Compiled code takes it when every argument is a number.
    /// Its `call` may also return not 0 without having done anything: the function is then called the ordinary way.
    void numberEntry(const Value& fn, void* data, bool (*entry)(void* data, NumberEntry& out));
    /// The arguments of a quick way into a function (`quick`), good for the call, and its answers. Each reader is false for
    /// an argument of another kind, or a missing one.
    class QuickCall
    {
    public:
        QuickCall(void* engine, const std::uint64_t* args, std::uint32_t count) noexcept : engine_(engine), args_(args), count_(count) {}
        std::uint32_t size() const noexcept { return count_; }
        bool isUndefined(std::uint32_t i) const noexcept;
        bool isTrue(std::uint32_t i) const noexcept;
        bool number(std::uint32_t i, double& out) const noexcept;
        /// The bytes of a view or a buffer; none of a detached one.
        bool bytes(std::uint32_t i, std::uint8_t*& data, std::size_t& size) const noexcept;
        /// The characters of a string that is in one piece: `units`, or `latin1` with `units` null.
        bool text(std::uint32_t i, const char16_t*& units, const char*& latin1, std::size_t& size) const noexcept;

        std::uint64_t undefined() const noexcept;
        std::uint64_t boolean(bool b) const noexcept;
        std::uint64_t number(double d) const noexcept;
        std::uint64_t bigUint64(std::uint64_t v) const noexcept;
        std::uint64_t argument(std::uint32_t i) const noexcept { return args_[i]; }

    private:
        void* engine_;
        const std::uint64_t* args_;
        std::uint32_t count_;
    };
    /// The usual case of a function: its answer, or 0 for a case that is another one, and then nothing has happened. It runs
    /// no script, calls nothing of the engine but its `QuickCall` and throws nothing.
    using QuickFunction = std::uint64_t (*)(const QuickCall& call);
    /// Gives a function made with `function` a quick way: compiled code calls `F` with nothing around it, and the function
    /// itself where `F` gives 0.
    template <QuickFunction F>
    void quick(const Value& fn)
    {
        setQuick(fn, quickEntry<F>);
    }
    /// Wrap any C++ callable as a JavaScript function, converting arguments
    /// and results automatically. Defined in binding.hpp.
    template <class F>
    Value fn(std::string_view name, F&& f);
    /// `new TypeName(args...)` for a type a C# assembly declares.
    Value newObject(const Assembly& assembly, std::string_view typeName,
                    const std::vector<Value>& args = {});
    /// A fresh C# array of `length` elements, zero/null initialized. The
    /// element type is a tag for the primitives, or spelled the way C# spells
    /// it: "int", "string", "Geometry.Point", "int[]".
    Value newArray(Type elementType, std::int32_t length);
    Value newArray(std::string_view elementType, std::int32_t length);

    /// Convert any bound C++ type to a Value. Defined in binding.hpp.
    template <class T>
    Value value(T&& v);
    /// Convert a Value back to C++. Defined in binding.hpp.
    template <class T>
    T as(const Value& v);

    /// An exception object of the kind the error code names, in the language
    /// currently running -- or, outside any script, the one used last.
    Value makeException(ErrorCode kind, std::string_view message);
    [[noreturn]] void fail(ErrorCode kind, std::string_view message);

    Value parseJson(std::string_view text);

    // ----------------------------------------------------------- bytes ---
    // JavaScript only (the vm core); the others throw `Error(NotSupported)`.

    /// A zero-filled `ArrayBuffer` of `size` bytes, owned by the engine.
    Value newArrayBuffer(std::size_t size);
    /// Called with the bytes and `owner` once no buffer refers to them.
    using ReleaseBytes = void (*)(void* data, void* owner);
    /// An `ArrayBuffer` over `size` bytes the host owns, with no copy. The engine calls `release(data, owner)` once, when
    /// the buffer is collected or detached (`transfer`). The bytes count toward `memoryLimit`. If this throws, the
    /// bytes stay the caller's.
    Value newArrayBuffer(void* data, std::size_t size, ReleaseBytes release, void* owner = nullptr);
    /// A string over `length` units the host owns, with no copy: bytes that are each a unit below 256 (`Latin1`), or
    /// UTF-16. The engine calls `release(data, owner)` once, when neither the string nor a part of it reads them any more.
    /// The bytes count toward `memoryLimit`; they must not change. If this throws, they stay the caller's.
    Value newExternalLatin1(const void* data, std::size_t length, ReleaseBytes release, void* owner = nullptr);
    Value newExternalString(const char16_t* data, std::size_t length, ReleaseBytes release, void* owner = nullptr);
    /// A `SharedArrayBuffer` on memory that a SharedArrayBuffer of another context has (`Value::shareBytes`): the two
    /// buffers are one block of bytes. Each context runs on a thread of its own; `Atomics.wait` in one blocks its thread
    /// until `Atomics.notify` in another wakes it.
    Value newSharedArrayBuffer(const std::shared_ptr<void>& memory);
    /// A `SharedArrayBuffer` over `size` bytes the host owns, with no copy. `release(data, owner)` is called once, when no
    /// buffer of any context has them and no `Value::shareBytes` names them, on the thread that lets go last. If this
    /// throws, the bytes stay the caller's.
    Value newSharedArrayBuffer(void* data, std::size_t size, ReleaseBytes release, void* owner = nullptr);
    /// An object with the [[IsHTMLDDA]] slot of the language's Annex B: `typeof` calls it `undefined`, it is false as a
    /// boolean, and `== null` is true of it. Called with no argument or with `""` it returns null. Needs
    /// `Options::htmlDDA`.
    Value newHtmlDDA();
    /// `Atomics.waitAsync`: settle the promises of the waits of this context that `Atomics.notify` woke (in any context,
    /// on any thread) or that ran out of time; their reactions run in `runJobs`. With none ready, wait up to `waitMs`
    /// milliseconds for the first. Returns the milliseconds until the next wait that is left runs out of time: infinity
    /// when none of them has a timeout, a negative number when no wait is left. An event loop calls it between its turns.
    double settleAsyncWaits(double waitMs = 0);
    /// A deep copy of the object `value` into `copy`, when it is plain data all the way down: plain objects (the usual
    /// prototype, enumerable data properties with names that are no index and no symbol), arrays as they are made (no
    /// hole, no property besides the elements), Dates, Maps and Sets with no property of their own, RegExps, ArrayBuffers of a
    /// fixed size and typed arrays (their class and their own properties are not copied), strings, numbers, booleans, null,
    /// undefined and BigInts. An object reached twice is copied once. False, with nothing copied, for anything else: the
    /// host copies that its own way (`structuredClone`).
    bool cloneData(const Value& value, Value& copy);
    /// It as a function of the engine: `f(value)` is the copy, or undefined.
    Value cloneDataFunction();
    /// The same in two halves, for a copy into a context of another thread: `packData` appends to `bytes` a value that is
    /// plain objects and arrays as `cloneData` has them, strings, numbers, booleans, null and undefined all the way down,
    /// and `unpackData` makes the copy. False, with `bytes` as it was, for anything else. The form of the bytes is this
    /// library's own: they are for a context of the same process, not for a file.
    bool packData(const Value& value, std::string& bytes);
    Value unpackData(std::string_view bytes);
    /// A `Uint8Array` over `length` bytes of `buffer` from `offset`.
    Value newUint8Array(const Value& buffer, std::size_t offset, std::size_t length);
    /// A `Uint8Array` over a new zero-filled buffer of `length` bytes: the common case.
    Value newUint8Array(std::size_t length);
    /// The same with `prototype`, the prototype object of a class over `Uint8Array` (Node's `Buffer`), as its prototype.
    Value newUint8Array(std::size_t length, const Value& prototype);
    /// A `Uint8Array` of `length` bytes that are not cleared, for a host that writes every one of them before a script
    /// sees the array (a decoder's result, pieces joined). `prototype`: as above, or a value that is no object for
    /// `Uint8Array`'s own.
    Value newUint8ArrayUncleared(std::size_t length, const Value& prototype = Value());

    // -------------------------------------------------------- promises ---

    /// A pending promise, settled with `resolvePromise` or `rejectPromise`. No resolving functions are made.
    Value newPromise();
    /// Resolve as the resolve function would: a thenable is followed. A promise settled already does not change.
    void resolvePromise(const Value& promise, const Value& value);
    void rejectPromise(const Value& promise, const Value& reason);
    /// Calls one of the functions when the promise settles, as its `then` would, but a rejection that nothing else handles
    /// is still reported as unhandled. Throws `Error(TypeError)` for a value that is not a promise.
    void watchPromise(const Value& promise, const Value& onFulfilled, const Value& onRejected);
    /// `Promise.resolve(value)` for a value that is not a promise, and `Promise.reject(reason)`.
    Value resolvedPromise(const Value& value);
    Value rejectedPromise(const Value& reason);
    /// `queueMicrotask(fn)`: `fn` runs with the promise jobs, in the order they were queued.
    void enqueueMicrotask(const Value& fn);
    /// Whether `runJobs` has work: queued jobs, or rejections still to report.
    bool hasPendingJobs() const;
    /// A value of the host's that follows the program through promise jobs, for `AsyncLocalStorage`: a promise job
    /// (a `then` callback, the code after an `await`, a queued microtask) runs with the value that was current when it
    /// was queued, or when the `then` or `await` it continues was made. Undefined at first. The host saves it with the
    /// callbacks it queues itself (timers, I/O) and sets it again when it calls them.
    Value asyncContext();
    void setAsyncContext(const Value& value);
    /// Both as one function of the engine: `f()` gives the value; `f(value)` makes `value` current and gives the one before.
    Value asyncContextFunction();
    /// A function of the engine that compares data: `f(a, b, how)` is 1 when the two are the same value or have the same
    /// elements, entries, bytes and properties all the way down, 0 when they have not, and -1 when it cannot tell and the caller
    /// has to look: at a getter, a hole, a name that is a symbol, an object that has a `Symbol.toStringTag` of its own or is a
    /// key of a Map. `how`: `true`, where prototypes and `Object.is` count; `false`, -1 at two primitives of different types; 2,
    /// where a property that is undefined is as none and `Object.is` counts. No code of the program runs in it.
    Value sameDataFunction();
    /// An object of functions of the engine for text and bytes, for a host's `Buffer`, `TextEncoder` and the like. Each does
    /// the usual case and gives undefined, with nothing done, for any other: text that is not ASCII or longer than 64 K
    /// characters, a value of another type, a place out of range. Places and lengths are whole numbers.
    ///  - `make(length, prototype)`: a `Uint8Array` of zeros with that prototype object, to 64 KB;
    ///  - `view(bytes, start, length, prototype)`: that part of a `Uint8Array`, over the same buffer, or of an `ArrayBuffer`;
    ///  - `encode(text, prototype)`: its bytes; `size(text)`: the count of them, of text with no surrogates;
    ///  - `write(text, bytes, at, room)`: the text put at `at`, `room` bytes at most; its length;
    ///  - `text(bytes, start, end)`: the text of ASCII bytes, and `latin1` the same of any bytes;
    ///  - `find(bytes, text, from)`: where `text`, of 256 characters at most, begins in up to 1 KB of bytes, or -1;
    ///  - `copy(target, at, source, start, count)`: `count` bytes of one put into the other, or into the same one; `count`;
    ///  - `hex(text, bytes, at, room)`: the bytes of up to 128 pairs of hex digits put at `at`, to a pair that is none; their count;
    ///  - `load(bytes, at, unsigned, swapped)`: the BigInt of the 8 bytes at `at`, in the machine's order or the other;
    ///  - `store(bytes, at, value, unsigned, swapped)`: a BigInt that fits put there; the place after it;
    ///  - `order(a, b)`: -1, 0 or 1, by the first byte that differs, then the length; `same(a, b)`: whether two arrays of one
    ///    length are the same, in a time that does not say where they differ;
    ///  - `swap(bytes, size)`: the bytes of each number of 2, 4 or 8 bytes turned round; true;
    ///  - `fill(bytes, from, to, text)`: that part filled with `text`, of 256 characters at most, again and again; true.
    Value bytesFunctions();
    /// An object of functions of the engine that tell what a value is, for a host's `inspect` and `util.types`. No code of the
    /// program runs in them, and a changed prototype or `Symbol.toStringTag` does not show.
    ///  - `kind(value)`: a number. 0 a primitive or an ordinary object, 1 array, 2 function, 3 error, 4 Boolean, 5 Number,
    ///    6 String, 7 Symbol, 8 BigInt (objects of these), 9 Date, 10 RegExp, 11 Map, 12 Set, 13 WeakMap, 14 WeakSet, 15 Promise,
    ///    16 ArrayBuffer, 17 typed array, 18 DataView, 19 proxy, 20 another iterator of the engine, 21 arguments,
    ///    22 generator, 23 SharedArrayBuffer, 24 iterator of a Map, 25 iterator of a Set;
    ///  - `rest(iterator)`: what such an iterator still gives, in an array, with the iterator left where it is (a pair is two
    ///    elements, and then `rest.pairs` is true);
    ///  - `settled(value)`: what a promise was fulfilled or rejected with; any other value, and a pending promise, itself;
    ///  - `target(proxy)`: its target, null when it is revoked, undefined for another value; `handler(proxy)`: the same;
    ///  - `names(value, hidden, bare)`: its own names and symbols in the language's order, those that are not enumerable too with
    ///    `hidden`; with `bare` none that is an index, which costs nothing for an array however long. Undefined for a proxy.
    /// And `callable(class)`: from then on the class can be called without `new`, as an old constructor function: `Class.call(this)`
    /// sets up an object that inherits from it, with its fields, and any other call makes a new one.
    Value kindFunctions();

    // --------------------------------------------------------- bindings ---

    class HostClass;
    /// Declare a static class every language can call into. The signature of
    /// every member is derived from its C++ signature, so the C# compiler and
    /// the TypeScript checker type-check host calls like any other.
    ///
    ///     ctx.hostClass("Env").method("Now", []{ return now(); });
    ///     ctx.eval("return Env.Now();", "<eval>", Language::CSharp);
    ///     ctx.eval("Env.Now()", "<eval>", Language::JavaScript);
    HostClass hostClass(std::string_view name);

    /// Add one member to a host class. The binding layer derives the member's
    /// description from the C++ signature, so this is rarely called directly.
    /// `setter` is only read for a `Property`. Members are recorded once and
    /// installed into each engine the first time that engine needs them.
    void declareHostMember(void* hostType, const HostMember& member, NativeFunction fn,
                           NativeFunction setter = nullptr);

    /// Called with `owner` when the wrapper object is collected.
    using Finalizer = void (*)(void* owner);
    /// Wrap `instance` as an object of the host type `typeKey`. `finalizer`
    /// runs when the wrapper is collected and receives `owner`, which defaults
    /// to `instance`; pass a null finalizer for a non-owning reference. Every
    /// language reads the wrapper. Used by `Class<T>`; rarely called directly.
    Value native(const void* typeKey, void* instance, Finalizer finalizer, void* owner = nullptr);
    /// Install wrapper state on a JavaScript object that already exists --
    /// what a `new`-called native constructor does with its `this`.
    void attachNative(const Value& object, const void* typeKey, void* instance,
                      Finalizer finalizer, void* owner = nullptr);
    /// `holder` -- an object the host made with `function`, `numberFunction`, `native` or `attachNative` -- holds
    /// `value` from now on, once more for each call: `value` lives while `holder` does, and the collector walks the
    /// reference. That is the difference to a `Value` in the host's own data (a closure's capture, a member of the
    /// C++ instance), which is a root: when what it holds reaches `holder` again, neither is ever collected. The host
    /// keeps the `identity()` of such a value instead, and has the object that stands for its data hold it.
    /// TypeError for any other `holder`. The VM core only.
    void hold(const Value& holder, const Value& value);
    /// Takes one `hold` back; nothing when `holder` does not hold `value`.
    void unhold(const Value& holder, const Value& value) noexcept;
    /// As `hold`, at a place of the holder's that is given back, for a holder of many values that come and go:
    /// `unholdAt(holder, place)` lets go in constant time, where `unhold` looks through what the holder holds. A
    /// place that was given back is given out again; one that was not given out is ignored.
    std::uint32_t holdAt(const Value& holder, const Value& value);
    void unholdAt(const Value& holder, std::uint32_t place) noexcept;
    /// The JavaScript prototype and constructor `Class<T>` installed for a
    /// C++ type.
    Value classPrototype(const void* typeKey);
    Value classConstructor(const void* typeKey);
    /// Tie a host class to the C++ type it stands for, so a wrapper made with
    /// `native` reports that class as its C# runtime type. Called by `Class<T>`.
    void bindClassKey(void* hostType, const void* typeKey);
    bool isClassRegistered(const void* typeKey) const;

    // ------------------------------------------------------ housekeeping ---

    /// Run queued promise reactions until the queue drains. Returns the number
    /// of jobs executed. Call this after `eval` if a script uses promises.
    std::size_t runJobs();
    /// Free what nothing refers to. Values of the dynamic languages wait for a collection, this one or one that the
    /// growth of the heap brings; a C# object goes at its last release, and only a cycle waits.
    void collectGarbage();
    /// `cells`: with the counts of live cells, for which the whole heap is looked at.
    Stats stats(bool cells = true) const;
    /// The active code generator, e.g. "interpreter" or "arm64".
    const char* jitBackend() const noexcept;

    /// Called periodically while a program runs; return true to abort with
    /// `ErrorCode::Interrupted`. Use it for timeouts and cancellation. It runs in the middle of the program, so it may read
    /// `stats()` and otherwise leave the context alone: entering it for anything else also stops the program with
    /// `Interrupted`, whatever the handler returns.
    void setInterruptHandler(std::function<bool()> handler);
    /// `Options::runtimeCode`, changed while the context lives: a host can start with it on, or allow it for one call.
    void setRuntimeCode(bool on);
    bool runtimeCode() const noexcept;
    /// The program of this process begins now, and what the host ran before it was the host's own start. The engine starts no
    /// thread for small work in the first two milliseconds. Without this call they count from the first context.
    static void programBegins() noexcept;
    /// Where `Console.Write`, `console.log` and friends go. Defaults to
    /// stdout/stderr.
    void setPrintHandler(std::function<void(std::string_view text, bool isError)> handler);
    /// Feeds `Console.ReadLine`. Return false at end of input.
    void setReadLineHandler(std::function<bool(std::string&)> handler);
    /// Reports a rejected promise that nothing ever handled.
    void setUnhandledRejectionHandler(std::function<void(const Value&)> handler);
    /// The same, with the promise too.
    void setUnhandledRejectionHandler(std::function<void(const Value& reason, const Value& promise)> handler);
    /// Receives what a queued plain job (`queueMicrotask`, `enqueueMicrotask`) threw. Without a handler the exception is
    /// dropped. What the handler throws is dropped too, as is what an unhandled-rejection handler throws.
    void setJobErrorHandler(std::function<void(const Value&)> handler);
    /// JavaScript: called with an error at the first read of its `stack` while `Error` has a property `prepareStackTrace` of
    /// its own, after the error has its text: the host can put another in its place. What the handler throws, the read
    /// throws. (Without `Options::ownErrorStack`: when a program makes an error with `new Error` or one of its kind, and
    /// the constructor throws.)
    void setPrepareStackHandler(std::function<void(const Value& error)> handler);
    /// JavaScript: called for each realm that `new ShadowRealm` makes, while that realm runs: `global`, `eval` and
    /// `function` are that realm's. A shadow realm has the built-in objects of the language and nothing of the host. The
    /// handler adds what such a realm gets from the host; each property it adds to the global object must be
    /// configurable. `ShadowRealm.prototype.importValue` calls `%module.import(specifier)` of that global object, as
    /// `import(specifier)` in a script does: without a `%module` there, its promise is rejected. What the handler throws,
    /// `new ShadowRealm` throws. The engine lets go of a shadow realm itself: do not pass it to `releaseRealm`.
    void setShadowRealmHandler(std::function<void(Realm)> handler);

    internal::ContextImpl* impl() const noexcept { return impl_.get(); }

private:
#if defined(_WIN32) && defined(__x86_64__) && defined(__clang__)
#define SCRIPT_QUICK_ABI __attribute__((sysv_abi))  // (as SCRIPT_JIT_ABI)
#else
#define SCRIPT_QUICK_ABI
#endif
    using QuickEntry = std::uint64_t(SCRIPT_QUICK_ABI*)(void* engine, const std::uint64_t* thisAndArgs, std::uint32_t count) noexcept;
    template <QuickFunction F>
    static std::uint64_t SCRIPT_QUICK_ABI quickEntry(void* engine, const std::uint64_t* thisAndArgs, std::uint32_t count) noexcept
    {
        return F(QuickCall(engine, thisAndArgs + 1, count));
    }
#undef SCRIPT_QUICK_ABI
    void setQuick(const Value& fn, QuickEntry entry);

    std::unique_ptr<internal::ContextImpl> impl_;
};

/// Library version, e.g. "0.1.0".
const char* version() noexcept;

/// The calling thread runs on a stack of the host's from now on (`makecontext`), `bytes` from `low`: how deep it may go is
/// told by that, not by the stack the system gave the thread. Before the thread's first use of a context.
void setThreadStack(void* low, std::size_t bytes) noexcept;

/// Give every context of the process the image `Context::builtinImage(name)` made, from now on. The bytes stay as
/// they are for the rest of the process (static data). An image of another build of the library is not used: the
/// engine compiles its text then, as it does with no image.
void setBuiltinImage(std::string_view name, const void* data, std::size_t bytes);

}  // namespace script
