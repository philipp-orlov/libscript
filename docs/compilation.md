# Compilation and assembly images

Compiling and running are separate steps in every language, and the thing in
between is a first-class object:

```cpp
script::Assembly rules = ctx.compile(source, "rules.cs");
script::Value verdict = ctx.call(rules, "Rules.Evaluate", {script::Value(91.0)});

script::Assembly handler = ctx.compile(source, "handler.js");
ctx.run(handler);           // and again, without parsing again
ctx.run(handler);
```

`Assembly::language()` says what it holds; `name()`, `methods()`,
`entryPoint()` and `imageSize()` describe it. A `run` of a TypeScript or
JavaScript assembly executes the whole program in the global scope and returns
the completion value of its last statement; a `run` of a C# assembly calls its
entry point.

## C# images

A C# assembly also has a portable form:

```cpp
std::vector<std::uint8_t> image = rules.serialize();
// ... later, elsewhere, in another process ...
script::Assembly loaded = ctx.load(image.data(), image.size());
ctx.call(loaded, "Rules.Evaluate", {script::Value(91.0)});
```

Or from the command line:

```
$ libscript -c rules.sxa rules.cs      # compile to an image
$ libscript -r rules.sxa               # run one
$ libscript --dump rules.cs            # disassemble what it compiled to
```

## Modules read ahead

A host that knows which modules a program is about to load has them parsed on other threads.

```cpp
script::ParsedModule module(text, "lib.js", {"exports", "require"});  // on any thread, with no context
for (const std::string& specifier : module.needs()) { /* read these next */ }
// ... on the thread of the context:
script::Assembly assembly = ctx.compileModule(std::move(module), info);
```

1. A `ParsedModule` is false when the source has an error. Compile the source then, which tells the error.
2. `needs()` gives the specifiers of the imports, or the texts of the calls of `require` outside functions.

## JavaScript images

A JavaScript or TypeScript assembly on the vm core has an image of another
kind: its code blocks as bytes, for the same build of the library.

```cpp
script::ModuleInfo info;
script::Assembly module = ctx.compileModule(source, "lib.js", info, {"exports", "require"});
std::vector<std::uint8_t> image = module.serialize();            // at build time
// ... in another process, with the same source text:
script::Assembly loaded = other.loadImage(image.data(), image.size(), source, "lib.js");
if (!loaded)
    loaded = other.compileModule(source, "lib.js", info, {"exports", "require"});
```

1. `loadImage` does not parse and does not compile. A host with a library of
   its own modules makes their images when it is built and starts without the
   front end (pechka: a start of 8.9 ms became 4.8 ms).
2. The image holds each function's instructions, constants, names, handlers
   and positions. A function that the compiler left for its first call stays
   a stub: it reads its text from `source` then. Give `loadImage` the text the
   image was made from.
3. Pass `lazy` false to `compileModule` to compile every function at once.
   The image then holds the whole program, and nothing is parsed when it runs
   (pechka's `build --compile`: the TypeScript compiler, 9 MB, starts in 31 ms
   in place of 0.74 s). It costs a larger image.
4. Pass `bytesStay` true to `loadImage` when the bytes stay as they are for as
   long as the context lives (static data, a mapped file). Each function is
   then read from them at its first call: the functions that never run cost no
   time and no memory (the TypeScript compiler: 77 ms and 165 MB read at once,
   43 ms and 107 MB read at first calls, before the other changes of
   2026-11-30). Each block of the image is its header, then its body after the
   body's size (format 4), so the reader can leave a body where it is.
5. An image is trusted as the program's own code is. `loadImage` checks its
   structure, not the operands of each instruction.
6. An image is for the build that wrote it. `loadImage` returns an empty
   assembly for bytes of another build (the instruction set differs), for
   another source text (a hash of the text is in the image), and for bytes that
   are cut short or not an image. Compile the source then.
7. `serialize()` throws `Error(NotSupported)` for a program with a direct
   `eval`. A tagged template's
   strings are in the image.
8. A module's `ModuleInfo` is not in the image. Keep it with the image if the
   module has imports or exports.
9. Set `info.hostScope` before `compileModule` for a source of the host's own
   library. Its global names are then the properties of the global object. A
   `class Error` or a `let Map` at the top of a program's script does not
   change them. The image keeps this.
10. `SCRIPT_VM_IMAGE=1` (builds with `SCRIPT_JIT_ENV_OVERRIDE`) runs every
   program from an image written and read back at once, each function at its
   first call: the test suites and
   the fuzzers then run through `src/vm/image.cpp`.

### Images of the engine's own text

`Intl`, `Temporal`, and the start code of Python and Lua are JavaScript text in
the engine. The engine needs an image of each text to run it. A host can give
the engine an image. If it does not, the engine makes one at the first use and
keeps it for the process. That first use is slower than the next ones.

```cpp
// At build time, in a tool that links the library:
script::Context ctx;
std::vector<std::uint8_t> intl = ctx.builtinImage("intl");
std::vector<std::uint8_t> temporal = ctx.builtinImage("temporal");
// ... write the bytes into the host as static data. When the host starts:
script::setBuiltinImage("intl", kIntlImage, sizeof kIntlImage);
script::setBuiltinImage("temporal", kTemporalImage, sizeof kTemporalImage);
```

1. The image holds every function of the text, compiled. The engine reads each
   function from the bytes at its first call.
2. The bytes must stay as they are for the rest of the process.
3. An image is for the build that wrote it. The engine does not use an image
   of another build: it compiles its text.
4. The names of the texts are `intl`, `temporal`, `python`, and `lua`.
   `builtinImage` gives no bytes in a build without the text (for example
   `SCRIPT_INTL=OFF` or `SCRIPT_LANG_LUA=OFF`).
5. pechka (Linux arm64): a process that makes one `Intl.NumberFormat` takes
   4.2 ms with the image and 12.1 ms without it.
6. The `libscript` tool has these images in it. The build makes them with
   `tools/make_images.cpp`, but not when it compiles for another machine.

## What a C# assembly is

Everything the VM needs and nothing it does not:

* **types** -- kind, base, interfaces, field slots, the flattened vtable,
  properties, constants;
* **methods** -- signature, flags, frame size, local types, exception handler
  table, line table, and the bytecode;
* **reference tables** -- what the instruction operands index;
* **literals** -- the string constants;
* **statics** -- the backing store for every static field the assembly declares.

Every name in the program has already been resolved into one of those. There is
no symbol table at run time, because nothing looks anything up by name.

## The image format

```
magic   "CSIL"
version u32
strings count, then each as (u32 length, UTF-8 bytes)
body    u32 length, then:
          type count, method count      -- so a loader can pre-create both
          type definitions
          method definitions, bodies included
          the type and method reference tables
          literals, statics, entry point, static initializers, names
```

Little-endian throughout, flat, and pooled: a name shared by a hundred methods
is stored once and every use of it is four bytes. The rules demo in
`examples/csharp/compile.cpp` -- two classes, an enum, eight methods -- is
about two kilobytes.

A reference to something the assembly defines is an index into its own table. A
reference to anything else -- the core library, a host class, a `List<int>` --
is a name, resolved when the image is loaded. That is what makes an image
portable between processes without pinning it to one build of the engine:
`Context::load` reconstructs `List<int>` if this context has not needed one
yet, materializes the host classes the embedder has declared, and refuses the
image with `ErrorCode::BadImage` if something it needs is genuinely missing.

Loading does no lexing, no parsing, no type checking and no layout. It reads
the tables and fixes up references.

## What loading does not check

The loader validates structure -- magic, version, bounds, resolvable references
-- but it does not verify that the bytecode is type-correct. An image is
trusted input, like a shared library: compile it yourself, or receive it over a
channel you trust. Untrusted *source* is a different matter and is safe; see
the sandboxing sections of [embedding.md](embedding.md).

## Determinism

Two compilations of the same source produce byte-identical images
(`imageIsStable` in `tests/csharp/test_module.cpp`), which makes them cacheable
and comparable across a build.

## Compile options

```cpp
script::Context::Options options;
options.compile.checkedArithmetic = true;   // integer overflow throws instead of wrapping
options.compile.debugInfo = true;           // line numbers, so exceptions carry a stack
options.compile.optimize = true;            // fold constants before emitting
options.compile.native = true;              // also compile to machine code, at compile
options.check = script::CheckOptions::strict();   // TypeScript: how strictly it is checked
script::Context ctx(options);
```

`compile` is read by the C# front end, `check` by the TypeScript one. Turning
`debugInfo` off drops the line tables, which is most of what an image carries
beyond code. `check.enabled = false` skips type checking for a TypeScript
source that was already checked.

## More than one unit

A C# program does not have to be one string. Each `compile` call is a unit, and
the units see each other:

```cpp
script::Assembly model = ctx.compile(readFile("model.cs"), "model.cs");
script::Assembly rules = ctx.compile(readFile("rules.cs"), "rules.cs");
script::Assembly main  = ctx.compile(readFile("main.cs"),  "main.cs");
ctx.run(main);
```

The rules, which are the rules an image loader follows too:

* **Compile in dependency order.** A unit is checked against what is already in
  the context, so `rules.cs` can use `model.cs` but not the reverse. There is
  no forward reference across units, and no cycles.
* **Each type keeps its statics at home**, in the assembly that declared it,
  wherever they are read from.
* **Static initializers run before the first call into the context**, for every
  loaded unit -- not just the one being entered -- so a unit that only holds a
  table is initialized even if nothing has called into it yet.
* **Names are global across units.** Declaring the same class twice is a
  duplicate-definition error.
* **Each unit serializes separately**, and the images load in the same order
  the sources compiled in. A missing dependency is `ErrorCode::BadImage`.

[examples/csharp/modules.cpp](../examples/csharp/modules.cpp) does exactly
that, including the error you get for compiling out of order.

TypeScript and JavaScript have their own version of the same thing: every
program's top-level declarations land on the global object, so a sequence of
`eval`s builds up a shared scope, and `Context::declare` carries a TypeScript
type from one compile to the next.

## And then native code

An image is also what the code generator consumes: the unit of compilation is a
`MethodInfo` out of a loaded assembly, whether that assembly came from source
or from bytes. `options.compile.native = true` compiles every method the back
end supports as part of the compile or load; `ctx.compileNative(assembly)` is
the same thing, later. Either way the methods outside the supported subset keep
interpreting, and either call is a no-op for a TypeScript or JavaScript
assembly. See [jit.md](jit.md).
