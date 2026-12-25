<p align="center">
  <img src="docs/assets/banner.svg" alt="libscript: one embeddable engine, seven languages, zero malloc in steady state" width="100%">
</p>

<p align="center">
  <a href="https://github.com/philipp-orlov/libscript/actions/workflows/ci.yml"><img src="https://github.com/philipp-orlov/libscript/actions/workflows/ci.yml/badge.svg" alt="CI"></a>
  <a href="LICENSE"><img src="https://img.shields.io/badge/license-Apache--2.0-3b82f6" alt="License: Apache-2.0"></a>
  <img src="https://img.shields.io/badge/C%2B%2B-17-a855f7" alt="C++17">
  <img src="https://img.shields.io/badge/first%20run-1.7%C3%97%20faster%20than%20JSC-22c55e" alt="First run: 1.7x faster than JavaScriptCore">
  <img src="https://img.shields.io/badge/memory-5.5%C3%97%20less%20than%20JSC-14b8a6" alt="Memory: 5.5x less than JavaScriptCore">
  <img src="https://img.shields.io/badge/steady--state%20malloc-0-f472b6" alt="Steady-state malloc: 0">
  <img src="https://img.shields.io/badge/binary-5.5%20MB%2C%20six%20languages-f59e0b" alt="Binary: 5.5 MB with six languages">
</p>

<p align="center">
  <a href="#-against-javascriptcore"><b>vs JavaScriptCore</b></a> ·
  <a href="#-see-it-run"><b>See it run</b></a> ·
  <a href="#-seven-languages-one-context"><b>Languages</b></a> ·
  <a href="#-why-it-holds-up"><b>Architecture</b></a> ·
  <a href="#-build-it"><b>Build it</b></a> ·
  <a href="#-documentation"><b>Docs</b></a>
</p>

<h3 align="center">Script your C++ application in the language your users already know.</h3>

<p align="center">
Bind a class once. <b>C#, TypeScript, JavaScript, Python, Lua, C and C++</b> can all call it:<br>
type-checked where the language has types, sandboxed in all of them, JIT-compiled,<br>
on a heap that looks the same after months of uptime. No .NET, no Node, no CPython, no liblua.
</p>

<table>
<tr>
<td align="center" width="25%"><h2>1.7× faster</h2><b>to the first result</b><br>than JavaScriptCore.<br><sub>No warm-up tax: ahead on 37 of 41 workloads.</sub></td>
<td align="center" width="25%"><h2>5.5× less memory</h2><b>than JavaScriptCore</b>, at peak.<br><sub>Below it on all 41 workloads,<br>and no growth over 1,000 iterations.</sub></td>
<td align="center" width="25%"><h2>0 mallocs</h2><b>in steady state</b>, in any language.<br><sub>Nothing to fragment.<br>A test holds it at exactly zero.</sub></td>
<td align="center" width="25%"><h2>5.5 MB</h2><b>the whole runner</b>, six languages.<br>Lua adds 0.2 MB.<br><sub>JavaScriptCore: 31 MB,<br>plus 37 MB of ICU.</sub></td>
</tr>
</table>

<sub>JetStream 3, the 41 JavaScript workloads that run in a plain shell, against JavaScriptCore 2.52.6 with all its tiers,
on arm64. Numbers and method are <a href="#-against-javascriptcore">below</a>.</sub>

## 🏁 Against JavaScriptCore

JavaScriptCore is the engine of Apple's Safari and of Bun, Anthropic's JavaScript runtime: four tiers, a concurrent
compiler, twenty years of tuning. libscript is a library you link into your application. On [JetStream 3](https://github.com/WebKit/JetStream):

| | libscript vs JSC | What it means |
| --- | :-: | --- |
| **First iteration** | **0.58×** the time | Scripts are fast from the first call. Ahead on 37 of 41 workloads. |
| **Later iterations** | 1.12× the time | Within an eighth of JSC's top tier, and ahead on 12 of 41. The gap closes with every release. |
| **Peak memory** | **0.18×** the size | Less than a fifth of JSC's memory, as a geometric mean. Below JSC on all 41 workloads. |
| **Binary size** | **0.18×** the size | A 5.5 MB executable against a 30.9 MB library. With the ICU libraries that JSC loads: 0.08×. |

The 5.5 MB is the complete `libscript` runner, stripped: six language front ends, the interpreter, the JIT compilers
and the regular-expression compiler, linked statically. It needs only the C and C++ runtime libraries. The Lua front
end, added after this measurement, adds 0.23 MB to the stripped runner on arm64 macOS. The retired dynamic engine, also
in that measurement, took 1.4 MB of it: on arm64 macOS the same build is 7.0 MB with it and 5.6 MB without it.

Memory is where the two designs part ways. JSC trades memory for speed and lets garbage wait for a collection.
libscript frees an object the moment it dies, so a script's footprint is what it holds and little more:

| Workload | libscript | JavaScriptCore | |
| --- | --: | --: | --: |
| `raytrace` | **12 MiB** | 314 MiB | 26× less |
| `js-tokens` | **9 MiB** | 200 MiB | 21× less |
| `ML` | **18 MiB** | 329 MiB | 18× less |
| `cdjs` | **18 MiB** | 239 MiB | 13× less |
| `regexp-octane` | **26 MiB** | 178 MiB | 7× less |
| `pdfjs` | **59 MiB** | 379 MiB | 6× less |
| `pdfjs`, 1,000 iterations | **396 MiB** | 1,246 MiB | 3× less |

Since this measurement a small heap waits longer for a collection (`Options::gcThreshold`, 16 MiB). A program that makes
many cycles of objects has a higher peak: `cdjs` and `pdfjs` take 16 MiB
more, `regexp-octane` 1.5 MiB more, `raytrace`, `js-tokens` and `ML` the same.

And it stays there: over 300 and 1,000 iterations of every workload, the resident size after warm-up grows only where
the program itself keeps data.

Some workloads already run faster than in JSC at full speed: `json-stringify-inspector` 0.62×,
`json-parse-inspector` 0.67×, `Basic` 0.68×, `proxy-mobx` 0.76×, `crypto` 0.79×, `navier-stokes` 0.81×, `gbemu` 0.84×,
`doxbee-promise` 0.84×, `stanford-crypto-aes` 0.87×, `pdfjs` 0.88×.

<sub>Measured on one core of a 20-core arm64 Linux machine (Cortex-X925), best of two interleaved rounds. The build is Release
with profile-guided optimization, trained only on the programs in <a href="bench/kernels">bench/kernels</a> and
<a href="bench/train">bench/train</a>, none of them a JetStream workload (a plain Release build is 2% to 3% slower and 7.2 MB);
ratios are libscript's time or peak resident size over JSC's. Later iterations are the mean of iterations 2 to 15, so
they include JSC's own warm-up. The scripts are in <a href="tools/perf">tools/perf</a>; the full table and where the
time goes are in <a href="docs/vm-core.md">vm-core.md</a>.</sub>

## ⚡ See it run

```cpp
script::Context ctx;

// Bound once. Every language sees it, and the typed ones check calls against these C++ signatures.
ctx.hostClass("Host")
    .method("Count", [&] { return int(words.size()); })
    .method("Word", [&](int i) { return words.at(std::size_t(i)); })
    .method("Report", [](std::string who, std::string word, int n) { /* ... */ });

ctx.eval(R"(var seen = new Dictionary<string, int>(); /* ... */ Host.Report("C#", top, n);)", "top.cs");
ctx.eval(R"(const seen = new Map<string, number>();    /* ... */ Host.Report("TypeScript", w, n);)", "top.ts");
ctx.eval(R"(top = max(words, key=words.count);          # ...    Host.Report("Python", top, n))", "top.py");

// A wrong call never runs.
ctx.diagnose("Host.Report(\"x\", 42, 1);", "bad.ts");
// bad.ts(1): error: argument 2 type mismatch: '42' is not assignable to 'string'
```

One host API, one job, six languages, wrong calls rejected before they run. The complete program is
[examples/polyglot/word_count.cpp](examples/polyglot/word_count.cpp), built and runnable as it stands.

## 🌐 Seven languages, one context

| Language | Runs on | What you get | Reference |
| --- | --- | --- | --- |
| **C#** | typed engine + JIT | static checking, reified generics, records, patterns, tuples, ranges | [csharp.md](docs/languages/csharp.md) |
| **TypeScript** | vm core + JIT | a structural type checker, then erased; generics, narrowing, `strict` mode | [typescript.md](docs/languages/typescript.md) |
| **JavaScript** | vm core + JIT | ES2024 and more: classes, generators, async, regular expressions, `BigInt`, typed arrays, `Proxy`, `WeakMap`, `Intl`, `Temporal`, `ShadowRealm`; 99.9% of test262 | [javascript.md](docs/languages/javascript.md) |
| **Python** | vm core + JIT | the everyday core of Python 3: functions, classes, dicts, lambdas | [python.md](docs/languages/python.md) |
| **Lua** | vm core + JIT | Lua 5.4: metatables, closures, multiple results, `goto`, Lua patterns; numbers are doubles, no coroutines | [lua.md](docs/languages/lua.md) |
| **C** | typed engine + JIT | a sandboxed C with a `libc` of natives; no ambient file or OS access | [c.md](docs/languages/c.md) |
| **C++** | typed engine + JIT | classes, virtual dispatch, exceptions, the standard containers | [cpp.md](docs/languages/cpp.md) |

Every language is a CMake option. Turn off what you do not ship, and its front end, tests and examples go with it.

## ✅ JavaScript conformance

[test262](https://github.com/tc39/test262) is the conformance suite of the language. The results on arm64
(test262 at `e4a5a93b`, on macOS with ICU 79, 2026-12-18; Linux with ICU 74 gave the same numbers for `test/intl402`
and `test/staging` on 2026-12-15):

| Folders | Pass | Of | Share | What fails |
| --- | --: | --: | --: | --- |
| `test/built-ins`, `test/language`, `test/annexB` | 48,974 | 48,974 | 100% | Nothing. |
| `test/intl402` | 3,394 | 3,421 | 99.2% | 10 need an `Intl` prototype of a second realm, 8 are `Temporal` dates in calendars of ICU, 9 are single tests of locale data. |
| `test/staging` | 1,466 | 1,487 | 98.6% | 12 need `caller` and `arguments` of a function, 9 are single tests. |
| All | 53,834 | 53,882 | 99.9% | |

The known limits of the JavaScript engine:

- **At most 256 realms in a context.** A context can have more than one realm (`Context::createRealm`,
  `new ShadowRealm`): each has a global object and built-ins of its own, and all share the heap. A shadow realm that
  nothing holds is let go of, so a program can make any number of them over time. `ShadowRealm.prototype.evaluate`
  needs `Context::Options::runtimeCode`, as `eval` does, and `importValue` needs a host that loads modules
  (`Context::setShadowRealmHandler`).
- **No threads in a program.** A context has one thread. A host shares the bytes of a `SharedArrayBuffer` between
  contexts and runs each context on a thread of its own. (The engine itself uses a few threads for a full collection of a
  large heap and to make memory ready for compiled code: `Options::helperThreads`.)
- **Sparse arrays are correct but slow.** An index or a `length` more than 2^24 past the end makes the array sparse.
  A sparse array keeps its elements by name, never becomes dense again, and is an object to `Value::isArray`.
- **`document.all`** (the `[[IsHTMLDDA]]` object of Annex B) works only in a context made with
  `Context::Options::htmlDDA`. Such a context interprets everything.
- **`caller` and `arguments` of a function** give `undefined`. The engine keeps no record of the caller.
- **Tail calls** are made by the interpreter only.
- **`Intl` needs the ICU library of the system.** Without it `Intl` is `undefined`.
- **`eval` and `new Function`** are off by default. A host turns them on with `Context::Options::runtimeCode`.
- **Modules need a host.** The engine compiles a module; the host finds the files and links them. The command-line
  tool is such a host.

The full list, with the smaller limits, is in [javascript.md](docs/languages/javascript.md#what-is-not-there-yet). The
causes of the failing tests are in [vm-core.md](docs/vm-core.md#test262).

## ✨ Why it holds up

The numbers above come from the design, not from tuning one benchmark.

<table>
<tr>
<td width="50%" valign="top">

### 🧠 Memory that stays put
Objects are counted, so most garbage is freed the moment it dies, not at the next collection. Short-lived objects
skip even the counting: they are born young and swept in bulk. Nothing ever moves, so C++ can hold a pointer to any
object. A cycle collector handles the rest. Once warm, a program **makes no call to `malloc`**, and
[a test](tests/core/test_steady_state.cpp) holds that at zero. [More](docs/memory.md)

</td>
<td width="50%" valign="top">

### 🏎️ Three tiers, no waiting
An interpreter that starts at once, a baseline compiler after 200 calls, and an optimizing compiler with an SSA graph,
type speculation, inlining and a register allocator. Each tier hands a running function to the next in the middle of
a loop. That is why the first iteration beats JSC: there is no slow start to pay for. [More](docs/vm-core.md)

</td>
</tr>
<tr>
<td valign="top">

### 🔗 One binding layer
`hostClass` and `Class<T>` declare a member once. The C# compiler and the TypeScript checker check calls against the
C++ signature, and the dynamic languages see the same functions on the same objects. `script::Value` is the same
16-byte value whichever language made it. [More](docs/embedding.md)

</td>
<td valign="top">

### 🛡️ A sandbox by construction
No file system, no network, no reflection, and no `eval` unless the host turns it on. A script reaches exactly what
the host hands it. `memoryLimit`, `stackLimit` and an interrupt hook bound what it can spend, across every language
in the context at once.

</td>
</tr>
<tr>
<td valign="top">

### 📦 Compile once, run anywhere
`compile` produces an `Assembly` that runs as often as you like without parsing again. A C# assembly serializes to a
portable image that another process loads without lexing, parsing or checking. [More](docs/compilation.md)

</td>
<td valign="top">

### 🧪 Tested as if it had to last
62 test suites in 21 engine configurations, AddressSanitizer, UndefinedBehaviorSanitizer and ThreadSanitizer, test262,
differential fuzzers that hold compiled code to the interpreter, and soak tests that watch the resident size. Known
gaps are written down in [limitations.md](docs/limitations.md).

</td>
</tr>
</table>

Built for months of uptime: four contexts on four threads churning objects in JavaScript, Python and C#, and compiling
new programs in every language throughout, for 25 minutes and 15.2 million iterations. Resident size: 67.2 MiB in the
middle third of the run, 68.8 MiB in the last, with a fitted trend that points slightly down.

## 🔬 Under the hood

<p align="center">
  <img src="docs/assets/architecture.svg" alt="Your C++ application drives two engines: a typed bytecode VM with an arm64 and x86-64 JIT that runs C#, C and C++, and a dynamic bytecode VM that runs TypeScript, JavaScript, Python and Lua. Both share one heap with reference counts and a cycle collector." width="100%">
</p>

Two engines share one heap. C#, C and C++ compile to typed bytecode with arm64 and x86-64 back ends. TypeScript,
JavaScript, Python and Lua run on the vm core: NaN-boxed values, shapes and inline caches, a register interpreter and two
compilers. The optimizing tier is tuned on arm64 Linux and runs on arm64 macOS too; x86-64 runs the same tiers, on
Linux and on Windows, with fewer registers for values, and other platforms interpret. The one dependency is [libcore](https://github.com/philipp-orlov/libcore).

## 🔧 Build it

libcore is a git submodule in `deps/`. To build against another checkout of it, set `SCRIPT_LIBCORE_DIR`.

```bash
git clone https://github.com/philipp-orlov/libscript
git -C libscript submodule update --init
cmake -S libscript -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
```

For the last few percent, build with profile data from the training programs in the repository:

```bash
cmake -S libscript -B build -DCMAKE_BUILD_TYPE=Release -DSCRIPT_PGO=generate && cmake --build build -j
libscript/tools/pgo-train.sh build/tools/libscript
cmake -S libscript -B build -DSCRIPT_PGO=use && cmake --build build -j
```

Use it from your own project, with its submodule checked out:

```cmake
add_subdirectory(libscript)
target_link_libraries(my_app PRIVATE script::script)
```

Or install both and use `find_package(script REQUIRED)`.

On Windows, build with clang-cl (`-DCMAKE_CXX_COMPILER=clang-cl`): MSVC's own compiler has no computed goto and no
`__int128`. The code the JIT writes keeps the System V calling convention there, so it is the code of Linux x64. All
six languages and both JITs run on Windows x64, and all tests pass there (2026-12-03). The C runtime of Windows knows
no named time zone (`America/New_York`), so a host can give `Date` its local time zone with `script::setLocalZone`
(`script/zone.hpp`): a function for the offset at a time and one for the zone's name. `script::icuZoneName` is such a
name function: the zone's long name from the system's ICU ("Pacific Standard Time"). pechka uses it, and gives the
offsets from the system's ICU on Windows.

On macOS arm64, build with Apple clang; all tests pass there (2026-12-18). The JIT maps its code region two times, one
view to write and one to run, which the hardened runtime refuses. It leaves the register x18 to the system.

<details>
<summary><b>All build options</b></summary>

| Option | Default | Effect |
| --- | --- | --- |
| `SCRIPT_LANG_CSHARP` | ON | the C# front end and the typed engine |
| `SCRIPT_LANG_TYPESCRIPT` | ON | the TypeScript front end and the vm core |
| `SCRIPT_LANG_JAVASCRIPT` | ON | the JavaScript front end and the vm core |
| `SCRIPT_LANG_PYTHON` | ON | the Python front end and the vm core |
| `SCRIPT_LANG_C` | ON | the C front end and the typed engine |
| `SCRIPT_LANG_CPP` | ON | the C++ dialect of the C front end and the typed engine |
| `SCRIPT_LANG_LUA` | ON | the Lua front end and the vm core |
| `SCRIPT_ENABLE_JIT` | ON | the arm64 and x86-64 code generators of the typed engine |
| `SCRIPT_VM_TIERS` | 2 | the highest tier the vm core runs: 0 the interpreter only, 1 adds the baseline compiler, 2 adds the optimizing tier. With 0 the compilers and the regular-expression compiler are not built, so the vm core makes no machine code at run time and the binary is 1.2 MB to 1.5 MB smaller |
| `SCRIPT_TYPECHECK` | ON | the type checker for TypeScript projects (`libscript typecheck`, `script/typecheck.hpp`), with TypeScript's library files: 4 MB of data. Needs `SCRIPT_LANG_TYPESCRIPT` |
| `SCRIPT_UNICODE_PROPERTIES` | ON (OFF in Compact) | the 43 KB of tables behind `\p{...}` in regular expressions |
| `SCRIPT_BUILD_TESTS` | ON | the test suites, one executable per suite |
| `SCRIPT_BUILD_EXAMPLES` | ON | the examples |
| `SCRIPT_BUILD_TOOLS` | ON | the `libscript` command line |
| `SCRIPT_BUILD_BENCHMARKS` | OFF | `bench/`: cost per round, and the long soak |
| `SCRIPT_LIBCORE_DIR` | `deps/libcore` | a libcore checkout; empty: `find_package(libcore)` |
| `SCRIPT_BUILD_SHARED` | OFF | a shared library instead of a static one |
| `SCRIPT_ENABLE_ASAN` | OFF | address and undefined-behaviour sanitizers |
| `SCRIPT_WARNINGS_AS_ERRORS` | OFF | `-Werror` / `/WX` |

An engine is built only when a language needs it: turning off C#, C and C++ drops the typed engine and its JIT, turning
off TypeScript, JavaScript, Python and Lua drops the vm core. C and C++ share one front end, so either brings it. At
least one language must stay on. The generated `script/config.hpp` tells the embedder what the build contains, and
`script::supported(Language)` says the same at run time.

</details>

## 💻 The command line

```
$ libscript program.cs                  # run a file; the extension picks the language (.cs .ts .js .py .lua .c .cpp)
$ libscript rules.ts --strict           # TypeScript with strictNullChecks and noImplicitAny
$ libscript typecheck                   # type check the TypeScript project of the nearest tsconfig.json, as tsc 7.1 does
$ libscript --lang js -e '6 * 7'        # run a snippet
$ libscript main.mjs                    # an ES module (--module for another extension); it imports from the file system
$ libscript --lang py                   # a REPL for js, ts, py or lua
$ libscript --check program.cs          # compile only, report diagnostics
$ libscript -c program.sxa program.cs   # compile C#, C or C++ to an assembly image; -r runs one
$ libscript --stats program.js          # heap and code statistics when it ends
$ libscript --stack 256 --memory 64 program.js
```

A JavaScript program run by the tool also gets what a shell such as `jsc` or `d8` offers (`print`, `read`, `load`,
`setTimeout`, `gc` and the like). Those belong to the tool: an embedding gives a script only what its host binds.

## 🎯 Examples

Every example is one file and one executable. Start with
[polyglot/shared_host.cpp](examples/polyglot/shared_host.cpp), or the `quickstart` of your language.

<details>
<summary><b>All examples</b></summary>

| File | What it shows |
| --- | --- |
| [examples/csharp/quickstart.cpp](examples/csharp/quickstart.cpp) | evaluate, compile, call, and read the errors |
| [examples/csharp/bindings.cpp](examples/csharp/bindings.cpp) | host functions, a wrapped C++ class, delegates in both directions |
| [examples/csharp/sandbox.cpp](examples/csharp/sandbox.cpp) | limits, timeouts, and what untrusted code cannot reach |
| [examples/csharp/compile.cpp](examples/csharp/compile.cpp) | compile on the build machine, ship the image, load on the device |
| [examples/csharp/plugin.cpp](examples/csharp/plugin.cpp) | a plugin system around a C# interface |
| [examples/csharp/modules.cpp](examples/csharp/modules.cpp) | a program split across source files, compiled as separate units |
| [examples/csharp/native.cpp](examples/csharp/native.cpp) | interpreted against compiled, measured, on the same programs |
| [examples/csharp/longrun.cpp](examples/csharp/longrun.cpp) | thousands of allocation-heavy rounds, and a heap that does not grow |
| [examples/csharp/modern.cpp](examples/csharp/modern.cpp) | records, patterns, tuples, ranges and the rest of the syntax after C# 6 |
| [examples/typescript/quickstart.cpp](examples/typescript/quickstart.cpp) | run a script, read a result, expose a function |
| [examples/typescript/bindings.cpp](examples/typescript/bindings.cpp) | classes, instances, ownership, callbacks |
| [examples/typescript/sandbox.cpp](examples/typescript/sandbox.cpp) | no host access, a memory ceiling, a time limit |
| [examples/typescript/config.cpp](examples/typescript/config.cpp) | TypeScript as a configuration language, checked before it runs |
| [examples/typescript/plugin.cpp](examples/typescript/plugin.cpp) | scripts register handlers, the application dispatches events |
| [examples/javascript/quickstart.cpp](examples/javascript/quickstart.cpp) | run a script, read a result, expose a function |
| [examples/javascript/bindings.cpp](examples/javascript/bindings.cpp) | classes, instances, ownership, callbacks |
| [examples/javascript/sandbox.cpp](examples/javascript/sandbox.cpp) | no host access, a memory ceiling, a time limit |
| [examples/javascript/config.cpp](examples/javascript/config.cpp) | JavaScript as a configuration language |
| [examples/javascript/plugin.cpp](examples/javascript/plugin.cpp) | scripts register handlers, the application dispatches events |
| [examples/python/quickstart.cpp](examples/python/quickstart.cpp) | run a script, read a result, expose a function and a class, call back |
| [examples/python/bindings.cpp](examples/python/bindings.cpp) | classes, instances, a borrowed host service, exceptions both ways |
| [examples/python/sandbox.cpp](examples/python/sandbox.cpp) | no host access, a memory ceiling, a time limit, cancellation |
| [examples/python/config.cpp](examples/python/config.cpp) | Python as a configuration language, read back into C++ structs |
| [examples/python/plugin.cpp](examples/python/plugin.cpp) | scripts register handlers, the application dispatches events |
| [examples/lua/quickstart.cpp](examples/lua/quickstart.cpp) | run a chunk, read a result, expose a function and a class, call back |
| [examples/lua/config.cpp](examples/lua/config.cpp) | Lua as a configuration language, read back into C++ structs |
| [examples/c/quickstart.cpp](examples/c/quickstart.cpp) | run a program, a host class, compile once and run many |
| [examples/c/bindings.cpp](examples/c/bindings.cpp) | host functions and a wrapped C++ class seen from C, arrays across the boundary |
| [examples/c/sandbox.cpp](examples/c/sandbox.cpp) | what a C program cannot reach, and the limits that stop it |
| [examples/c/compile.cpp](examples/c/compile.cpp) | compile C on the build machine, ship the image, load and run it elsewhere |
| [examples/cpp/quickstart.cpp](examples/cpp/quickstart.cpp) | classes, containers, streams and exceptions in five minutes |
| [examples/cpp/classes.cpp](examples/cpp/classes.cpp) | a class hierarchy with virtual dispatch, scripted against a host contract |
| [examples/cpp/bindings.cpp](examples/cpp/bindings.cpp) | a wrapped C++ class, a borrowed host service, `std::vector` both ways |
| [examples/cpp/sandbox.cpp](examples/cpp/sandbox.cpp) | limits, timeouts, exceptions crossing the boundary, no ambient authority |
| [examples/polyglot/word_count.cpp](examples/polyglot/word_count.cpp) | the example at the top of this page: one host API, one job in all six languages, wrong calls rejected at compile time |
| [examples/polyglot/shared_host.cpp](examples/polyglot/shared_host.cpp) | one Context, six languages, one set of host bindings; type errors caught in the typed languages; one C++ instance shared by all |
| [examples/polyglot/rules_engine.cpp](examples/polyglot/rules_engine.cpp) | rules in six languages compiled once and run 120,000 times against host events, with a heap that stays put |

The `polyglot/` examples are built only when C#, TypeScript, JavaScript, Python, C and C++ are on.

</details>

## 📚 Documentation

| Read this | For |
| --- | --- |
| [design.md](docs/design.md) | the core, the engines, the front ends, and why the split is where it is |
| [vm-core.md](docs/vm-core.md) | the vm core: its tiers, its heap, and its standing against JavaScriptCore |
| [embedding.md](docs/embedding.md) | the C++ API |
| [languages/](docs/languages/) | what each language and its library support |
| [compilation.md](docs/compilation.md) | assemblies, units and the image format |
| [jit.md](docs/jit.md) | the typed engine's arm64 and x86-64 back ends |
| [memory.md](docs/memory.md) | the heap, the collector, and what a long run costs |
| [limitations.md](docs/limitations.md) | what is not there, stated plainly |
| [adding-a-language.md](docs/adding-a-language.md) | the hook a new front end plugs into |

## 📄 License

[Apache License 2.0](LICENSE). Copyright (c) 2026 Philipp Orlov. See [NOTICE](NOTICE).
