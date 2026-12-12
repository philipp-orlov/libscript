# Adding a language

A language is a front end: it turns source into the input form of one of the
two engines and registers itself through one `LanguageInfo`. Nothing else in
the library names a language. This page is the recipe, using two
front ends -- a hypothetical BASIC on the typed engine, and Lua on the vm core,
which has been written this way -- and it points at the real ones to copy
from: `src/lang/csharp/csharp.cpp` and `src/lang/c/c.cpp` on the typed
engine, `src/vm/lua.cpp` and `src/vm/python.cpp` on the vm core. A dialect of an existing language -- C++ over C,
TypeScript over JavaScript -- is cheaper still: one flag in the shared
parser and a registration of its own (`src/lang/cpp/cpp.cpp`).

## 1. Pick the engine

| If the language is | Use | Its input form | Copy from |
| --- | --- | --- | --- |
| statically typed, with classes, fields and methods resolved before it runs (BASIC with `Dim x As Integer`, a Java or Go subset) | the **typed engine**, `src/typed/` | the resolved AST in `include/script/internal/typed/ast.hpp`: every `TypeRef` bound to a `TypeInfo`, every local given a slot, every call bound to a `MethodInfo`, every conversion chosen -- the shape the C# checker leaves behind | `src/lang/csharp/` |
| dynamically typed, with objects as property bags and closures (Python, Lua, Ruby, a Lisp) | the **vm core**, `src/vm/` | the ECMAScript AST in `include/script/internal/ecmascript/ast.hpp`: one `Node` kind per construct, no type nodes | `src/lang/lua/`, `src/vm/lua.cpp` |

The typed engine gives you typed bytecode, an interpreter with no dynamic
lookups, arm64 and x86-64 code generation, and portable images; the price is a
front end that resolves everything, which for C# is the 4,400-line checker.
The vm core gives you prototypes, closures, `typeof`-style dynamism, a
compiler you call as one function and two x86-64 compilers above its
interpreter; the price is that your language's object model has to fit
JavaScript's, which for Python's classes, dicts and lists it largely does. A
language reaches the vm core through its registration in `src/vm/`: TypeScript
and JavaScript share `src/vm/language.cpp`; Python and Lua have natives and a
prelude of their own (`src/vm/python.cpp`, `src/vm/lua.cpp`).

A typed language whose declarations map onto classes, arrays and static
members has a shortcut the C front end takes: build the *unresolved* C#-shaped
tree (`TypeDecl`, `MethodDecl`, `NameExpr` with names, `TypeRef` with paths)
and hand it to the C# `Checker`, which resolves names, lays out types and
picks overloads for you. The price is writing your language's implicit
conversions out explicitly, since the checker applies C#'s rules; the C
parser tracks a small type of its own for exactly that.

A language whose semantics fit neither -- a stack language, a logic language
-- needs a third engine, which is a larger project than a front end and out of
scope here.

## 2. Write the front end

```
src/lang/basic/
    lexer.cpp        # source -> tokens
    parser.cpp       # tokens -> your own syntax tree
    lower.cpp        # your tree -> the engine's input form
    basic.cpp        # the LanguageInfo
include/script/internal/basic/   # its headers, if it has any worth sharing
```

Everything up to `lower.cpp` is yours. For the vm core, lowering means
building `ecmascript::Node`s: a Python `def` becomes an `NK::FunctionDecl` holding an
`NK::FunctionExpr`, a `class` an `NK::ClassDecl`, a list literal an
`NK::ArrayLit`, a dict an `NK::ObjectLit`, and so on; whatever has no
JavaScript spelling (`with` blocks, comprehensions, `yield`) is either
rewritten into what does, or refused with a `SyntaxError`. For the typed
engine, lowering is a checker: it produces `typed::CompilationUnit`,
`TypeDecl`, `MethodDecl` and the expression nodes with their `type`, `slot`
and `method` fields filled in, registers its types with the `TypeTable`
(`rt.types->adopt`) and its methods with the `AssemblyImpl`, exactly as
`Checker` does for C#. Read `src/lang/csharp/checker.cpp` before deciding on
the typed engine.

The engines' vocabulary is available to you: `Runtime::str`, `intern`,
`newCell`; the `TypeTable`'s `find`, `arrayOf`, `listOf`, `funcOf`,
`implicitlyConverts`; `vm::compileProgram`; `typed::Emitter`. Host classes
the embedder bound are materialized by `rt.syncHostClasses()` on the typed
engine and `vm::host::syncHostClasses(ctx)` on the vm core -- call it
before resolving names, as the existing front ends do -- and appear as
`typed::Runtime::hostTypes` or on the vm core's global object, with
`hostDeclarationsOf` in `src/vm/language.cpp` describing them if your checker
wants to read a declaration rather than a `TypeInfo`.

## 3. The registration

The skeleton of a vm-core front end, which is `src/vm/lua.cpp` without its
natives and prelude:

```cpp
// src/vm/lua.cpp
#include "script/internal/lua/parser.hpp"   // yours
#include "script/internal/vm/compiler.hpp"
#include "script/internal/vm/convert.hpp"
#include "script/internal/vm/host.hpp"
#include "script/internal/vm/vm.hpp"

namespace script {
namespace internal {
namespace vm {

namespace {

// A compiled program: the code block, kept alive as a root of the VM.
struct Program : CompiledUnit
{
    CodeBlock* code = nullptr;
    VM* vm = nullptr;

    ~Program() override
    {
        if (!vm || alive.expired())
            return;
        vm->removeCodeRoot(&code);
        if (code)
            vm->releaseCode(code);
    }
};

std::shared_ptr<CompiledUnit> compileLua(ContextImpl& ctx, std::string_view source, std::string_view name,
                                         std::vector<Diagnostic>& diagnostics)
{
    VM& vm = ctx.vm();
    host::syncHostClasses(ctx);
    // Your parser and lowering: source -> ecmascript::Node. Throws Error(SyntaxError).
    ecmascript::NodePtr tree = lua::compile(source, std::string(name));
    // A front end with a checker reports here and returns null:
    //   diagnostics = lua::check(*tree, ...); if (!diagnostics.empty()) return nullptr;
    auto unit = std::make_shared<Program>();
    unit->language = Language::Lua;
    unit->name = std::string(name);
    unit->context = &ctx;
    unit->alive = ctx.alive;
    unit->vm = &vm;
    unit->code = compileProgram(vm, *tree, name, ownSource(source));
    vm.addCodeRoot(&unit->code);
    return unit;
}

Value runLua(ContextImpl& ctx, CompiledUnit& unit, const std::vector<Value>&)
{
    VM& vm = ctx.vm();
    auto& program = static_cast<Program&>(unit);
    if (!program.code)
        throw Error(ErrorCode::InvalidOperation, "the program's context has ended");
    ContextImpl::ActiveEngine active(ctx, EngineKind::Vm);
    host::syncHostClasses(ctx);
    JSFunction* main = vm.newFunction(vm.protos.function, program.code, nullptr, 0);
    Handle keep = Handle::adopt(toJSValue(main));
    JSValue result = vm.call(keep.get(), toJSValue(vm.global), nullptr, 0);
    if (result.isException())
        host::raisePending(vm);
    Value out = toValue(vm, result);
    release(result);
    return out;
}

}  // namespace

const LanguageInfo& luaLanguage() noexcept
{
    static const char* const extensions[] = {".lua", nullptr};
    static const LanguageInfo info = [] {
        LanguageInfo l;
        l.id = Language::Lua;
        l.name = "lua";
        l.extensions = extensions;
        l.engine = EngineKind::Vm;
        l.compile = &compileLua;
        l.run = &runLua;
        l.declare = nullptr;   // or a hook that takes ambient declarations, as TypeScript has
        return l;
    }();
    return info;
}

}  // namespace vm
}  // namespace internal
}  // namespace script
```

A language whose built-ins are not JavaScript's installs them before the
first compile: Lua puts a `__lua` object of natives on the global object and
runs its prelude, JavaScript that builds the standard library on top
(`installPrelude` in `src/vm/lua.cpp`).

The three function pointers are the whole contract, declared in
`include/script/internal/language.hpp`:

| Hook | Contract |
| --- | --- |
| `compile` | Parse, check, lower, compile. Return the `CompiledUnit`; or fill `diagnostics` (each with `language` set) and return null when the program does not compile; or throw `Error(SyntaxError)` when it does not parse at all. Set `unit->language` and `unit->name`. |
| `run` | Run a unit this language compiled. A vm-core language calls its program's code as a function in the global scope, as `runLua` does; a typed language does what `runCSharp` in `csharp.cpp` does -- `ensureInitialized`, then `invoke` the entry point. |
| `declare` | Optional. `Context::declare(text)` calls it on every language that has one; TypeScript appends the text to its ambient declarations. Leave null if the language has no such notion. |

A typed-engine front end returns a `typed::AssemblyImpl` (which is a
`CompiledUnit`) from `compile`, pushes it on `rt.assemblies`, and hands it to
`rt.jit->compileAll` when `options.compile.native` asks, as `compileCSharp`
does. An `AssemblyImpl` then serializes, loads and compiles to native code
with no further work from the front end.

## 4. Wire it in

Five edits, each a few lines:

1. **`include/script/language.hpp`** -- add the enumerator:
   ```cpp
   enum class Language : std::uint8_t { Auto = 0, CSharp, TypeScript, JavaScript, Python, C, Cpp, Lua };
   ```
   and the name in `toString`, `languageNamed` and the extension table
   (`kExtensions`) in `src/core/language.cpp`. The enum's order is `Auto`'s
   preference order; new languages go at the end.

2. **`src/core/language.cpp`** -- one block in the table:
   ```cpp
   #if SCRIPT_LANG_LUA
   namespace vm { const LanguageInfo& luaLanguage() noexcept; }
   #endif
   ...
   #if SCRIPT_LANG_LUA
           &vm::luaLanguage(),
   #endif
   ```

3. **`CMakeLists.txt`** -- one `script_language` call next to the others, and
   the option above them:
   ```cmake
   option(SCRIPT_LANG_LUA "Lua: on the vm core" ON)
   script_language(NAME lua OPTION SCRIPT_LANG_LUA ENGINE DYNAMIC
       SOURCES
           src/lang/lua/lexer.cpp
           src/lang/lua/parser.cpp
           src/lang/lua/lower.cpp
           src/lang/lua/prelude.cpp
           src/vm/lua.cpp)
   ```
   `ENGINE TYPED` or `ENGINE DYNAMIC` (the vm core) is what pulls the engine's sources in
   when the option is on (`cmake/ScriptLanguage.cmake`). Add the flag to the
   `foreach` that generates `config.hpp` and a `#define SCRIPT_LANG_LUA
   @SCRIPT_LANG_LUA_01@` line to `include/script/config.hpp.in`, so the
   embedder can ask at compile time.

4. **`tests/CMakeLists.txt`** -- `script_test_suites(lua parser language builtins binding)`
   under `if(SCRIPT_LANG_LUA)`, with the suites in `tests/lua/`. Copy
   `tests/javascript/lang.hpp` as `tests/lua/lang.hpp` so every snippet in
   the directory runs as Lua, and add the language to
   `tests/core/test_languages.cpp`, which walks `supportedLanguages()` and
   expects a `6 * 7` in each.

5. **`examples/CMakeLists.txt`** -- `script_examples(lua)` under the same
   `if`; any `.cpp` dropped into `examples/lua/` becomes an executable.

Then the docs: a `docs/languages/lua.md` page, a row in the README's
options table, and the language's section in `docs/limitations.md`.

## 5. What you get for free

Once the `LanguageInfo` is in the table: `Context::eval`, `compile`,
`diagnose`, `run` and `evalFile` with the new `Language` or extension; the
`libscript` tool (`--lang lua`, `.lua` files, the REPL for a dynamic language);
`supported(Language::Lua)`; every host binding the embedder declared, in
the shape your engine gives them; the heap, the limits, the interrupt hook and
the lock; `Assembly` for compile-once-run-many; and, on the typed engine,
images and native code.

## What the hook does not give you

* **A third engine.** The hook plugs a front end into an existing machine.
* **Cross-language calls.** Languages meet through the host, as they do today.
* **Automatic TypeScript-style declarations for your language.** The binding
  layer records each host member's C++ signature spelled for C# and for
  TypeScript (`HostMember::csharpReturn`, `typescriptReturn` and the parameter
  lists). A new typed language reads the C# spellings through
  `typed::Runtime::hostTypes`; a new checked dynamic language can render its
  own declarations from the same `HostMember` records the way
  `hostDeclarationsOf` in `src/vm/language.cpp` does, or add a third spelling if the
  existing two do not fit.
