# The vm core

The execution core for JavaScript, TypeScript, Python and Lua (`src/vm`). This page says what is here and how fast it is.

## Tiers

| Tier | Where | When | What it is |
|---|---|---|---|
| Interpreter | `interp.cpp` | always | computed-goto dispatch over register bytecode; writes the profiles (inline caches, `elemProf`, `callProf`, arithmetic) |
| Baseline (tier 1) | `baseline_x64.cpp` | after 200 calls, or about 1,000 loop rounds | one template per instruction, on the interpreter's frame; generators and async functions too |
| Graph tier | `graph_*.cpp`, `graph_*.inc` | arm64, after 2,000 more calls or loop rounds | the top tier: typed nodes, guards with ways out, compiled on helper threads |
| SSA tier | `ssa_build.cpp`, `ssa_emit.inc` | what the graph tier refuses | a value graph with representations and a linear-scan allocator |
| Tier 2 | `opt_analysis.cpp`, `opt_emit.inc` | what the SSA tier refuses or leaves (`ssa::preferTier2`) | templates over int32 and double "webs" in registers |
| Regexp compiler | `regexp_jit.cpp` | arm64 and x86-64 | native matchers for regular expressions |

Two bytecode-level inliners feed the compilers: merge inlining (`merge_inline.cpp`) and recursion in place
(`self_inline.cpp`). A function of a large program (64 KB) or of a module is compiled to bytecode at its first call (`CodeBlock::kLazy`):
until then it is a stub that knows its header and the variables it captures. The parser drops the tree of such a function
when it has read it. A summary stands for it (`FunctionSummary`: place, name, parameters, the names it mentions). All
stubs of one program share its summaries, so a stub that is parsed at its first call steps over the functions inside it.

`PreParser` reads such a function with no tree at all. What it says goes by the text of the function alone. So helper
threads read the functions of a source of 512 KB or more too, from its end toward its start (`SkimAhead`). They only guess
where a function starts. The parser takes the summary of a function when it comes to one that a helper has read.

A large script often comes again with small changes. `FunctionTexts` keeps the summaries and the text of the last few large
scripts. When the next one begins, it lists their functions by the start of the text. The parser then compares the text and steps
over it (`NodeExtra::known` is its summary), with no tokens and no tree. A function that has to be compiled at once after all is parsed then
(`Compiler::whole`). Once functions came again, smaller ones are left to compile too (`ProgramFunctions::least`). Only an indirect `eval` and `VM::evalSource` use it, and a script is forgotten after four large
scripts that had nothing of it.

## Using it

```sh
cmake -S . -B build/vm-dev -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DSCRIPT_JIT_ENV_OVERRIDE=ON
build/vm-dev/tools/libscript program.js                     # run on the vm core
SCRIPT_VM_DUMP=1 build/vm-dev/tools/libscript program.js    # print the bytecode first
```

The vm core is built when one of its languages is on. TypeScript goes through the shared parser, checker and type eraser
and then the vm compiler (`src/vm/language.cpp`). Python runs its prelude on the vm core's natives (`src/vm/python.cpp`),
and Lua its own prelude (`src/vm/lua.cpp`).

## Layout

| Path | What |
|---|---|
| `include/script/internal/vm/value.hpp` | `JSValue`, eight bytes, NaN-boxed; `Handle` |
| `cell.hpp`, `shape.hpp`, `object.hpp` | cell header, shapes (the prototype is in the shape), objects, arrays, functions, boxes |
| `bytecode.hpp`, `opcodes.def` | register bytecode, code blocks, inline-cache records |
| `vm.hpp` | the runtime: heap, shape table, call stack, validity cells, errors |
| `operators.hpp`, `convert.hpp`, `host.hpp` | the language's operators; `Value` conversion; what the public `Value` API does with a new-core object |
| `src/vm/compiler.cpp` | AST to bytecode |
| `src/vm/interp.cpp` | the interpreter: computed-goto dispatch, calls without C++ recursion, inline caches |
| `src/vm/jit/`, `include/script/internal/vm/jit.hpp` | the compilers (x86-64 and arm64, Linux): `asm_x64.hpp` and `asm_a64.hpp` (two macro assemblers with one interface), `code_region.cpp` (dual-mapped code memory), `baseline_x64.cpp` (templates, calls, entry stubs, written once for both), `graph.hpp`, `graph_front.cpp`, `graph_lower.inc`, `graph_opt.cpp`, `graph_alloc.cpp`, `graph_emit.inc` (the graph tier), `ssa.hpp`, `ssa_build.cpp`, `ssa_emit.inc` (the SSA tier), `opt_*` (tier 2), `merge_inline.cpp`, `self_inline.cpp` (the inliners), `regexp_jit.cpp` (regular expressions) |
| `src/vm/builtins.cpp`, `builtins_*.cpp` | the built-in objects: Object/Function/Array/String/Number/Math/Error/JSON (`builtins.cpp`), Symbol, iterator families and generator prototypes (`_symbol`), the rest of Object, Reflect, Array/String/Number/Math and BigInt (`_more`), the Array methods that call back (`_array`), Map/Set/Weak\*/WeakRef/FinalizationRegistry (`_collections`), RegExp (`_regexp`: the spec's `exec`/species paths, a fast path for an untouched RegExp, the legacy `RegExp.$1` statics, `RegExp.escape`), Promise with capabilities and the combinators, async functions and generators (`_promise`), Date (`_date`), ArrayBuffer (resizable, shared), typed arrays and DataView (`_typed`, `_typedarray`), Atomics, iterator helpers, Proxy (`_proxy`: callable proxies) |
| `src/vm/bigint_fast.cpp`, `limbs.hpp` | what compiled code calls for the operators on BigInts, and the arithmetic on runs of 64-bit limbs |
| `src/vm/json_fast.inc` | the short way of `JSON.parse` and `JSON.stringify` |
| `src/vm/intl/`, `src/vm/builtins_intl.cpp` | Intl on the system's ICU: `intl.js` on natives; `relative.cpp` formats most numbers of a RelativeTimeFormat itself, from text and rules that ICU gives once |
| `src/vm/objmodel.cpp` | the internal methods of an object -- [[GetOwnProperty]], [[DefineOwnProperty]], [[Set]], [[GetPrototypeOf]], [[OwnPropertyKeys]] and the rest -- for ordinary objects and proxies, with every invariant check a proxy's traps are held to; `Object` and `Reflect` are built on them |
| `src/vm/python.cpp`, `src/vm/language.cpp` | Python and TypeScript on the vm core |
| `tests/vm`, `tests/vm/snippets.inc` | unit tests; programs with the value each must give, interpreted and compiled |
| `tools/vm_fuzz.py`, `bench/micro` | differential fuzzer (compiled code against the interpreter); micro-benchmarks that also run under JSC and node |
| `tools/perf/` | the scripts that build, gate and time the vm core against JetStream 3 (`tools/perf/README.md`) |

## The baseline compiler

A function that has been called `jit.threshold` times (200 by default; 1 when `jit.mode` is `Eager`; `SCRIPT_VM_TIER1=n`
overrides it in builds with `SCRIPT_JIT_ENV_OVERRIDE`), or whose loop has gone round about a thousand times, is translated one
bytecode instruction at a time into machine code on the same frame the interpreter uses, so the two can hand a frame to one
another at any instruction: the interpreter enters compiled code at a loop's back edge (`LOOP_TICK`), compiled code runs
any instruction it has no template for in the interpreter (`stepInstruction`: one instruction of the top frame, which
includes what it calls), and an exception handler is entered by looking its label up (`scriptVmJitTarget`).

- Templates: moves and constants, int32 and double arithmetic and comparisons with the interpreter's fast paths (anything
  else, and every overflow, goes to an out-of-line stub that calls the same code the interpreter runs), jumps with the
  interrupt tick on back edges, strict equality, global reads from a fixed slot (guarded by `VM::globalEpoch`), property
  reads and writes and `InitProp` against the inline cache as it was at compile time (prototype hits hold the validity cell
  with a count of their own), `length`, array and typed-array elements, boxes and up-values, `Ret` (including constructors),
  and calls: a compiled script callee gets its frame pushed in line and is called directly; natives and the rest go through
  `scriptVmJitCall`; one-argument `Math` natives are called without any of that.
- A rest parameter that is only passed on (`function f(x, ...r) { g(x, ...r) }`) has no array (`CodeBlock::kRestRegs`). Its
  first four arguments arrive in registers, as parameters do. The call of `g` is an ordinary `Call` with the count that the
  calls of `f` were seen to pass (`learnRest`). `JNotRest` guards it. Another count, or an array iterator of the program's
  own, takes the long way (`RestList`). A call with more than four makes the array, in the register after them.
  The same holds for `arguments` in a function with no parameter that uses it only in `f.apply(that, arguments)`: `f` is
  called with the registers (`Compiler::applyInPlace`). `JNotBuiltin` guards `apply`, and the long way makes the object.
  A caller that runs such a function in place (`merge_inline.cpp`) knows the count: its copy has no `JNotRest`.
- A rest parameter that is only read, in branches and in no loop, has the same registers (`onlyInBranches`). The first read that
  runs makes the array (`RestList` with `kRestItself`), so a call that takes none of these branches makes none.
- A function that uses `arguments` only for `arguments.length` and `arguments[2]` (a number as written, below 16) makes no
  arguments object (`CodeBlock::kArgCount`). `nparams` counts the registers of the arguments past its parameters too. A
  parameter that is read in this way must keep its argument (`onlyArgumentsRead`). Where the call gave no such argument, an
  empty arguments object is read, because a program can put a name like `2` on `Object.prototype`.
- Helpers (`jitGetProp` and the rest, in `interp.cpp`) are what the interpreter does for one instruction without the
  dispatch; stubs and templates without a fast path use them.
- Generators, async functions and async generators are compiled too. A `yield` or an `await` writes the state into the
  generator's cell; a resumption enters the compiled code at the instruction after it. Each register that is live at some
  stop has one slot of its own in the generator (`GenPlan`, made by `planSuspends`).
- Not compiled: functions of more than 20,000 instructions, and functions past `jit.codeCacheLimit` (tried again later).
- A C++ exception cannot cross compiled frames (they carry no unwind information), so it is parked in a thread-local and the
  compiled frames leave as for a script exception; `enterTier1` throws it again.
- Code goes to addresses that have held none while the freed ranges add up to less than 1 MiB (`kFresh`, Linux). The branch predictor of a
  Cortex-X925 did not learn code written over older code: the same instructions took up to twice the time.
- Code lives in one dual-mapped region (`memfd`, a read-write view for the compiler and a read-execute view for running);
  where that is not available the function stays interpreted. `SCRIPT_VM_STEPS=1` counts what compiled code still runs in the
  interpreter, `=2` adds the sites.
- Tests: `everySnippetAgreesInCompiledCode` runs every snippet and `snippets_jit.inc` Eager and Tiered; `FUZZ_TIER1=1
  tools/vm_fuzz.py` fuzzes compiled code; the suites run with `SCRIPT_VM_TIER1=1`.

## `new Promise` in place

The compiler (`Compiler::promiseInPlace`) compiles `new Promise(executor)` with the executor's body in the function around
it, when the executor is an arrow function that is not async, has at most two simple parameters, and declares nothing for
the whole function (no `var`, no function declaration, no direct `eval`, no `"use strict"` of its own in sloppy code):

1. `JNotPromise` tests that `Promise` is %Promise%. Another `Promise` (a subclass, a polyfill) takes the closure and
   `new`, as before.
2. `PromiseNew` makes the promise and the functions the body needs: a parameter that is only called is no function. A
   call of it is `PromiseSettle`, which does what the constructor's resolve or reject function does.
3. The body runs as a block. Its `return` ends the block. What it throws rejects the promise unless it was settled
   before: a catch handler covers the body, except a body that only settles with literals and initialized variables.

`Promise.withResolvers()` is compiled the same way (`withResolversInPlace`): `JNotBuiltin` tests the method, and the
object is made as the literal `{promise, resolve, reject}` is. The baseline code makes the promise and its functions
in line (`promiseNew`, from the heap's current block) and fulfills a promise that
nothing waits on with a value that is not an object in line. On arm64 (Cortex-X925): `new Promise` 60 to
17 ns, with `r(i)` in the body 89 to 15 ns, `withResolvers` 58 to 31 ns (JSC 13, 13, 11 ns). A stack trace of an error
thrown in such a body has no frame for the executor and the constructor. A loop's fresh binding of a captured variable
(`CopyBox`) is made in line too: a closure made in a loop 22 to 13 ns.

**Shared code of the baseline sites** (`site_stubs.inc`). Calls, `new`, element accesses, property reads and stores, global
reads, `typeof`, `instanceof`, comparisons, arithmetic on doubles and the helpers of the runtime are written once for all
functions (`Site`, `VM::siteCode`). A place in a function has its common case in line at most (one shape, two int32s, a
boolean) and a call of 24 to 40 bytes. Before, a call was 1.1 KB and an element access 1.5 KB. This is why:

- Most places run a few times only, and the time of a baseline compile follows the bytes that it writes. Its share of the
  first iterations of four large programs fell from 17.4% to 5.1%.
- The first iteration takes 7% less time over 48 programs, and all iterations take 4% less.

The rules of this code:

- It is of no one VM and of no one function: it reads the VM through r12, the block through the frame, and the
  instruction by the index in rsi.
- The site loads the operands into registers and writes the result to its register. When the shared code decoded the
  register and wrote it, the first iteration of mandreel was 25% slower.
- The answer is in rdx: 0 done, 1 thrown, 2 the frame goes on elsewhere (`left_`).
- The end of a function is shared too: `Tail`, `Ret` and `RetNew` are jumped to. A function has a jump for each.
- The code region is 128 MiB, so one branch instruction reaches the shared code. `linkSites` writes the distances when the
  place of the function's code is known.
- The code that the graph tier takes from the general templates does not use it: its later iterations became 5% slower.

## What a compile costs

Measured on 48 JetStream programs (2026-12-25), as a share of the time of an iteration:

| Compiler | First iteration | Later ones |
| --- | --- | --- |
| Baseline | 13.4% | 1.2% |
| Optimizing | 19.5% | 2.9% |

- **The pages of new code.** The system clears a page at its first touch and maps it twice. This was a quarter of the
  baseline compiler's time. A helper thread touches the pages before the code gets there (`prepareCode`): as much again
  as the region holds, from 64 KiB to 512 KiB. `Options::helperThreads` = 0 turns this off.
- **The time follows the bytes.** The baseline compiler writes 24 to 32 bytes for an instruction. The instruction cache is
  told of each line of 64 bytes, which costs 30 ns for a line on a Cortex-X925.
- **Which registers a function may read before it writes them** is found in one pass over the code in its order
  (`entryUndefs`). A liveness analysis took 8% of the compile. The same pass finds whether the function reads `this`.
  Merging uses it too, for the registers that the copy must set and the instructions that no path reaches (`readBeforeWritten`).
- **The assembler's buffer** (`CodeBuffer`) does not fill the bytes that it adds.
- **The graph keeps the effects of each instruction** (`ssa::Graph::eff`).
- **Short lists** (`opt::SmallList`) hold register sets and register lists in place.
- **A helper thread writes the code of the graph tier** (`GraphEmit::write`), after the main thread has lowered the function
  and has put what that code needs of the VM into `GraphSeen` (`GraphEmit::look`). The code of a node reads no cell, no
  cache and no field of the VM: it takes them from `seen`, or it is put off to the main thread (`last`). The main thread
  adds the general templates and the exits, and installs the code (`GraphEmit::finish`).
- **A loop that one frame only entered gets no code again** when the function is compiled anew (`noteLoopEntered`).

Two ways to compile on more threads were simulated:

- **At one stop, helpers also compile the functions that are nearly hot.** Slower: the total rose 1.6% to 2.2%, and
  raytrace-private-class-fields took 50% longer. The profiles of those functions are not complete, so their code is worse.
- **The program goes on while a helper compiles.** With one helper, first iterations took 15% less time, the worst four
  5% less, later ones 1.6% less and the whole run 4% less. The compilers read caches, shapes, prototypes and profiles
  as they emit, and take counts that are not atomic, so this needs a copy of all they read. The graph tier works this way.

One more was written and taken out (2026-12-27):

- **Copies of small loops (`unroll`) in a second compile, after many rounds.** Without the copies a helper compiles a quarter
  less, and the first iteration of navier-stokes took 16% less time. But the worst four took up to 7% more, because the copies
  came late, and gaussian-blur lost 6% of its first iteration to the second compile. The score of the eight programs with the
  most such loops rose by less than 1%.

**A helper thread writes the baseline code before it is due** (`BaseJob`, `base_job.inc`):

1. At an eighth of the calls or loop rounds after which a block is due (`CodeBlock::callsNear`), the main thread reads what the
   templates take of the running program: profiles, the shapes and places of property sites, shapes of new objects
   (`Baseline::lookAt`, `CodeLook`). It gives the job to a helper.
2. The helper writes the code (`Baseline::write`). It reads the bytecode, `CodeLook`, and addresses that do not change. It reads
   no cell and no cache.
3. Each later call of the block looks for the code, and takes it as soon as it is there (`BaseJob::settles`).
4. Before it takes the code, the main thread reads again what `wordsOf` and `realmOf` gave the helper (`Baseline::stillSo`). When
   something has changed, for example `Array.prototype[Symbol.iterator]`, it drops the code and compiles the block itself. Shapes and
   places of property sites are not read again: the code compares them each time it runs.
5. If no helper has begun when the block is due, the main thread takes the job back and compiles the block itself.

In the first two milliseconds of a program no thread is started for this (`helperTakes`, `programBegins`). A program that prints one
line ends by then, and three helpers cost it 0.4 ms of 2.3 and 0.6 MB.

A template that reads the program must ask `propAt` or `wordsAt`, which have the answers on both threads. An instruction that
is not in the list of `lookAt` keeps its block on the main thread. So does a block of less than 24 instructions. `dropBaseJobs`
ends the jobs of a block that goes, of a VM that goes, and all of them before shape ids are given again. While a helper has a block
with a rest parameter in registers, `learnRest` does not change its instructions.

Helpers also write the blocks that are made for generators and async functions (`stepOf`, `startBlock`). Such a block runs in the
interpreter until its code is there, for at most an eighth of the calls after which a block is due.

Helpers first wrote no getters, regular expressions, iterators, private names, generators, rest parameters or BigInts. Since they do
(2026-12-27), first iterations on two processors take 1.0% less time over 49 programs: raytrace-private-class-fields 15%,
OfflineAssembler 10%, regexp-octane 9%. Slower: pdfjs 4%. There the one helper has work all the time, and the graph tier's code comes
later.

A helper also writes the baseline code of a copy that `mergeInline` or `mergeAgain` made (`copyLater`). The block goes on in its own
code and looks every 40 calls or rounds whether the copy is ready. After eight looks the main thread makes the code itself. The inliner takes the copy for the
block from the start (`copyOf`). Over 48 programs, first iterations take 0.9% less time: cdjs 8%, gbemu 7%.

A copy of more than 200 instructions is optimized after 400 calls and rounds (`copyWait`), not after another 2,000: its source was hot
already. The raytrace programs have first iterations 11% to 13% shorter. Slower: regexp-octane 5%.

The early start is what makes this pay (2026-12-27). A helper wakes in 10 to 120 microseconds and compiles for 20 to 100. When it was
given the block at the due call, the function stayed in the interpreter for all that time: first iterations took up to 7% longer.
Now the baseline compiler takes 1.7% of the main thread's time where it took 4.5%. Over 48 programs, first iterations take 1.4% less
time: crypto 17%, Box2D 8%, mandreel 6%. Slower: cdjs 7%, because calls in one more function are then run in place, and
stanford-crypto-pbkdf2 5%.

Helpers do not write blocks of more than 10,000 instructions either. Air calls four functions of 14,900 to 28,100 instructions once
in each iteration. With baseline code for them it ran 7.5% fewer instructions, but later iterations took 14% longer: a megabyte
of code that runs once in an iteration is in no cache. With code for the two that have less than 20,000, they took 5% longer.

## arm64

Both compilers are written against the interface of `asm_x64.hpp`. On arm64 the same templates are assembled by
`asm_a64.hpp`, which has that interface operation for operation:

- A register name of the interface stands for a fixed arm64 register (the table is at the top of the file). The
  argument registers of the two calling conventions line up, so a call into the runtime needs no moves before it;
  `callC` moves the result into place after it, and `jmpC` is the form for a stub that ends in the runtime's function.
- An operation with a memory operand is a load, the operation and a store. Addresses the instruction cannot encode go
  through a scratch register.
- A conditional jump is encoded from the condition and from what set the flags last (a subtraction, an addition, a
  logical operation, a multiplication, a floating-point comparison): the carry after a subtraction is the other way
  round, and an unordered comparison reads as equal on x86-64. Operations that set flags there and not here (`or`, `xor`,
  shifts) are followed by a test only when the next thing emitted reads the flags. A jump on flags that nothing left
  fails the compile, and the function stays where it was.
- The templates push single 8-byte values, which arm64's stack pointer does not allow. The stack they see is `x28`;
  `sp` moves with it, so nothing below it is live when a signal arrives, and is never the base of an access. A call
  keeps the caller's return address in the slot where x86-64 has the callee's, so the layout and the alignment at each
  call are the ones the templates were written for.
- `cvttsd2si` gives the smallest integer for a NaN or a value out of range, as x86-64 does: guards compare with it.
- A conditional branch reaches one megabyte: a function whose code is larger is compiled again with each such branch
  as a branch over a jump.
- `commitCode` copies code into the region and tells the instruction cache.
- A register move is taken back when the operation after it reads and overwrites the move's destination: the operation
  is emitted on the move's source (the interface's two operands become three). The assembler also knows which
  registers are zero-extended, so boxing an int32 is one instruction.
- arm64 has registers the interface does not: seven integer ones (`r16`-`r22`) and seven for doubles (`xmm16`-`22`).
  The optimizing compiler's int32 variables have three of them besides `r8`-`r11`; a loop's promoted slots (below)
  live in the others instead of stack slots, which also lets a loop promote int32 slots, each in an integer register.
  Its int32 arithmetic goes from the operands' registers into the result's (`kThreeOperand`).

## The optimizing compiler

Tier 2 (`opt_analysis.cpp`, `opt_emit.inc`, `opt_inline.inc`) recompiles a function that stays hot in tier 1. It keeps int32 and
double values ("webs") in registers, and the rest of the frame as tier 1 does; a guard that fails leaves for the interpreter at
that instruction (an "exit"), and the next compile does not guess there. What it does besides arithmetic:

- Property reads and writes against the inline cache with the slot address fixed at compile time (one to five shapes);
  array and typed-array elements of the one kind a site has seen (`CodeBlock::elemProf`); `ToInt32` wrapping of `(a + b) | 0`
  without an overflow check.
- Inlining: a call, a getter read or `new` of a small function runs its body in place (`opt_inline.inc`). Bodies are
  straight-line (property reads, arithmetic, up-values, `super.x`, nested calls two deep, stores into a fresh `this` for
  constructors); every guard comes before the body's first side effect, so a failed one runs the call again in the
  interpreter. Callees come from a constant (`f` a global) or the call site's profile (`CodeBlock::callProf`, by `uid`).
- The `get` trap of a proxy runs in place too, as a call of the trap does (`merge_inline.cpp`, `Site::trap`). `ProxyPart`
  reads the trap, the handler and the target. `TrapResult` checks the answer against the target's own property.
  Where the handlers of one shape have `get`, `set` and `has` is in a `TrapSet` (`VM::trapSets`) that the proxy points to;
  a shape says whether one of its properties limits an answer (`Shape::kPinned`).
- Any other trap in script, of a `get`, `set` or `has` with a property key, is called by a routine all optimized code shares
  (`trapStub`). It finds the trap in the `TrapSet` and pushes the frame, as a call of a getter does. The runtime checks the
  answer (`trapAnswered`) unless the target is known to limit none (`VM::openTargets`).
  Optimized code does both checks in place: the trap it knows (`Op::PxPart`) and the target of the answer (`Op::PxOpen`).
  A place in the graph tier that has run one trap only (`noteTrap`) calls that trap itself (`Baseline::trapDirect`). `VM::trapPlaces`
  says where a handler had a trap last. Another handler or trap goes to the routine.
- The array methods that call back have loops in JavaScript for a proxy too (`kArrayCallbacks` from `kOfProxy`): `k in this`
  and `this[k]` in the order of the language, so that `trapStub` calls the traps.
- The methods of typed arrays that call back have such loops too (`kArrayCallbacks` from `kOfTyped`, `typedInScript`). They read `this[k]`
  up to the length at the start (`sized`). A species that may run script and a value for `this` take the way in C++. `from` with a function
  has one over an array of numbers (`typedFromInScript`). `forEach` of a Set and of a Map are two more (`tableInScript`): each walks its
  table while that iterates as made. The array that such a walk of a Map gives for an entry is not made where only its elements are read
  (`Pass::literals`). `indexOf`, `lastIndexOf` and `includes` of a number compare the elements as they lie in the buffer (`placeOf`).
- A Date is a number at once (`+date`, `a - b`, `a < b`) while its prototype turns it into one as made (`dateNumber`). The parts of the local
  times asked for last stay in `VM::dateParts` (eight places), each made by one split of the time (`localParts`). A getter in the graph tier reads them there while the time value, the zone and the count of
  uses are the same (`GraphEmit::dateQuick`). `new Date` of up to 3 numbers is one C call (`scriptVmGraphNewDate`), by any name of the function.
- `includes` and `indexOf` of an array of 32 elements at most go to a shared routine (`GraphStubs::among`), which compares without a call.
- The natives these loops call (is it an array, an array for the results, cut to length) run no script (`arrayHelperOf`).
  Optimized code tests the class in place and calls the others as C functions. `Array.isArray` is a test in place too (`IsArray`).
  The rounds of such a loop count for its caller too (`countRounds`): the caller's optimized code runs the loop in place.
  The test `v !== undefined || k in this` after a read of `this[k]` looks at the element again (`GraphLower::inObject`), so it
  adds nothing. The array that `filled` makes is a new one (`CCallee::made`): a store into it leaves what is known of the source.
- A method of strings or numbers that runs no script for values that are no objects (`JSFunction::kTame`: `toLowerCase`, `slice`,
  `trim`, `toFixed`) reads nothing a program can change. Optimized code calls it from a node with no effect (`Op::PureC`): two
  calls with the same values are one, and a call whose values a loop does not change goes before the loop.
- `slice`, `substring` and `substr` with whole numbers go to one C function (`bi::sliceOf`). `s.slice(i, j) === "text"` compares
  the units where they are (`GraphLower::partIs`) and makes no string.
- `Object.keys(o).length` of a plain object, where nothing else reads the array, is a call that gives the number (`graphKeyCount`).
- A read or a store by a symbol (`this[kState] += 1`), or by a name that is a constant, uses what the place learned
  (`ElemCache`, `GraphLower::keyedSite`): a check of the shape, then the slot, as for `o.name`. A place that has met several
  shapes goes by the megamorphic table, arrays among the objects too (`LdPoly` with `kArrays`).
- `{ ...o }` is a call that copies the slots (`graphSpread`, `JSObject::takeAllFrom`). A name after it that `o` has goes by the
  table of stores.
- `const { id, ...rest } = o` copies the slots of the other names in one go (`takeAllFrom` with the names to leave out).
- `{ [k]: v }` with a name is a store by the table of stores (`GraphLower::initElem`), for an object that the code made itself: one
  of a class may have a property that a definition changes and a store does not. A name is its own key (`ToKey`).
- The `groups` object of a match takes the shape that the pattern's last one had (`VM::groupsShapes`, `addGroups`).
- `VM::taken` keeps the shapes that `takeAllFrom` made last, 64 of them by the source's shape and the prototype's.
- `Object.create(p)` makes an object with the slots that objects of that prototype had use for (`VM::createObject`).
- `length` of what is a number, a text, a list or an object in turn is one read by the megamorphic table (`manyLengths`).
- `Array.from({ length: n }, f)` has its loop in JavaScript, which runs in place in the caller when the object is written there
  (`arrayLoopAt`). `plainLike` says whether the object is one for the loop; else the native does it (`scriptFromSlow`).
- The array that the loops of `map`, `filter` and `Array.from` fill is made in place, full of zeros, in the graph tier
  (`ArrayHelper::zeros`, `arrayOfZeros` past the size that has its elements in the cell). `filter` cuts it at the end.
- `i in list` for a whole number compares `i` with the length and looks for the mark of a hole. Where it has met a hole, or arrays
  of several classes, `LdElemAny` gives the mark (`cond` 3) while no prototype has an index.
- `for (const c of text)` along a string keeps the index in a register (`GraphLower::alongString`). A character of two units leaves.
- `x ** k` for a constant whole `k` from 3 to 16 is products in line (`smallPower`). They are what `power` answers while the
  result is below 2^53: exact for a whole `x`, and products there too for others. Else the code calls `power`.
- A function run in place keeps its own mode, strict or not: `CodeBlock::strictAt` asks the innermost `InlineSite`.
- Code of the host and code of the program do not run in one copy when the callee reads a global: the two may mean
  different things by one name (`CodeBlock::kHostScope`, `sameGlobals`).
- A cell in native code: test byte 7 (`isVmCell`) before `GCObject::kind`. An object has values of its own at that place.
- Direct calls of global functions: the callee is checked at the call and its frame pushed from constants; the registers
  that held the callee and `this` are never written.
- Registers that only carry a value to its one reader are not written: read chains (`os[i & 3].x`), the window of an
  inlined call, `Math.sqrt` and its kin. A failed guard in such a stretch runs it again from its start, which has no effects.
- `Math` one-argument functions in line (`sqrtsd`), `charCodeAt`, `push` and `pop`, string `length` and String.prototype
  methods (also in tier 1).
- A guard that fails three times in one place retires the code; code made before parts of the function had run makes way
  for a new compile after those parts have run a while (exit kind 2), up to four times, each given longer.
- Facts about frame registers, kept through straight-line code: an object's shape, its inline slot count (exact, or a
  lower bound), one of a few shapes, an array, a function of a known code, a slot that holds a number (so a store over it
  has nothing to release), a validity cell already checked.
- Loops (`planLoopFacts`): a register the loop never writes holds the same value all through it. The functions it calls
  through such registers are checked once before the loop (their code cannot change). When nothing in the loop calls out
  (no helper, no generic template, no direct call: `sideDoors_`), the loop also has checked before it the shapes of the
  objects in those registers, the chains its prototype reads rely on, the arrays it indexes, the number slots it stores to,
  the globals that head its read chains and its `Math` functions, and it reads once, before the loop, a number property
  that no store in it writes. Should a loop planned that way turn out to call out, the function is compiled again without
  that for it (`hoistBroken_`). The checks run where the loop is entered: falling into its header, OSR, and the tick stub
  of its back edge.
- Calls: the callee's registers come in `rdi` with its frame; a returned number is boxed in `rax` without a count; the
  caller takes a number result from `rax`; a call saves only the variables live after it. `VM::frameTop` points one past
  the top frame, so a push or a pop is one store.
- Recursion in place (`self_inline.cpp`): a small function that calls itself by its own name gets, when it turns hot, a
  copy of its block in which each such call is a guard (`JNotCallee`: the callee is the running function), the function's
  own instructions with their registers where the call's frame would have put them, and the call the long way; two levels
  deep, three for a function of at most 20 instructions (`fib`). The copy is ordinary bytecode (the interpreter and tier 1 run it too) and starts cold so the interpreter profiles
  it; stack traces show each call run in place (`CodeBlock::inlineSites`). Tier 2 skips the global read before such a
  guard and checks the global's slot and the frame's function, leaving the code when either differs; a guard (or a direct
  call of the same function) after one with nothing between that may run script does not look again. The name is a
  global, a variable of an enclosing function whose box holds the function when it turns hot (a module's or a CommonJS
  wrapper's), or the name of a function expression (`LoadCallee`, a copy in the copied body).
- Which frame registers may hold a cell where (`findCells`, flow-sensitive): returns and call windows store over the
  others without a look, and a `LoadUndef` over no cell that nothing reads is dropped. A returned register the frame clears
  gives its count to the result; `Mov a, b` followed by `LoadUndef b` (or the return) moves the value with its count.
- A number read of a property that the block read before from the same register, with nothing between that may change it,
  takes the first read's value from its home slot (`planReadReuse`).
- Double arithmetic takes three operands with AVX (`vaddsd` and kin); a 32-bit load of the stack slot just stored from the
  same register is only a zero-extension.
- Number reads: a double falls straight through (one subtraction of the offset tests that it is a number), an int32
  converts out of line; the number test is left out where the slot is known to hold one. A double web that can only hold
  the NaNs arithmetic makes from boxed numbers (`planTame`: not one read from a typed array or returned by a native) is
  boxed without the NaN test, since neither the canonical NaN nor the processor's default one runs into the tags. An int32
  counter is stepped in its own register, and stepped back out of line when it overflows.
- An inner loop leaves out the checks an enclosing loop made before it (`guardsCovered`); a way in that did not come
  through them (OSR, the return from an interrupt) goes through `preLoopFull_`, which makes them first. A number slot that a
  hoisted read checks is not checked again, and two reads of one slot share one hoisted value.
- Borrowed registers (`planBorrows`; not in use since registers hold no counts): in such a loop, a register set only to elements of arrays the loop does not change,
  and read only as the object of a property, holds them without a count: the arrays keep them. It is let go of and set to
  undefined before the loop (it is dead there), counted again after the loop's last jump, on every exit to the interpreter
  (exits are kept apart by what they own), and before an interrupt throws; a loop inside one gets no OSR entry. This saves
  two count updates per element, and the stall a decrement of the last element causes when the processor runs it ahead
  of the increment of the same cell.
- The object a property read or a number store leaves in rax serves the next access of the same register while only code
  known to leave rax alone has been emitted (`raxObj_`).
- Optimized code runs calls only: a frame `new` made enters the baseline code (the interpreter, `scriptVmJitCall`, the
  baseline `New` sequence and OSR into tier 2 all see to it), so a return has no `this` to look for.
- Returns clear less (`planDirty`): a register no path to the return has written is undefined still. A forward `Jmp` to a
  `Ret` (or to `Mov a, b; Ret a`) makes a return of its own, which clears only what its path wrote, so the early return of
  `n < 2 ? n : ...` stores one register. A parameter given no argument is cleared only if the function writes it.
- Moves join the variables they connect when one ends where the other begins (`opt_analysis.cpp`): the two share a register
  or a slot and the `Mov` emits nothing. The peephole sees across instruction boundaries nothing jumps to
  (`bindFallthrough`), so a variable stored to its slot by one instruction is not loaded again by the next.
- `new` of a small constructor in place: when the callee, `this` and the arguments come from instructions without effects
  (`new T(null, null)`), their registers are not written (`planWindows`, `newCallee_`): the code reads the global itself,
  and the long way fills them first. An argument whose register dies there gives its count to the object.
- `x = o.p; y = null; if (x !== y)` with both registers dead after the jump: the jump reads the property itself and
  compares bits (`planTestReads`); neither register is written, and a return does not clear them.
- Slow paths of inlined `new` and direct calls are emitted after the function's code (`deferCold`), each with the
  variables' state at the point it is entered from.
- Global slots are addressed directly: the global object's slot storage moves only with `VM::globalEpoch`
  (`JSObject::growSlots` bumps it), which every global access checks first. A direct call writes the frame's `new.target`
  and generator only for a callee that reads them, and leaves alone the registers of its window no path to it has written.
- Loop slot promotion (`LoopPromo`): a number property of an object a loop holds in a register it never writes, read and
  stored in the loop through that register only, lives in a stack slot as a double; it is loaded before the loop and
  written back at the loop's exits, its exit stubs and its tick stub. An element read in the loop that yields the same
  object leaves the code (`promoGuards_`).
- Pure functions (`planNewChecked`: only typed arithmetic, data reads, calls of itself and `new` made in place): a call of
  itself cannot change a global, so only the first guard on each path checks the global and the frame's function, and an
  inlined `new` checks its constructor (global slot, shape, prototype, validity) only at the first such `new` on a path.
- Recursion that holds what it reads without counts (`planFnBorrows`, `scriptVmBorrowGate`; not in use, as above): in a pure function that never
  writes its parameters, a register that only ever holds a parameter, a global, or a property read from one of those (or
  no cell at all) holds it without a count for the whole call, and passes it so to its calls of itself, which set
  `Frame::kArgsBorrowed` on the callee's frame. What could run other code there -- a failed guard, a slow path -- first
  calls the gate, which counts what that frame and every frame up the chain of borrowed arguments hold and marks them
  `kOwned`; each marked frame leaves its code right after its call returns (`exitOwnedAfter`). Such a function calls its
  own entry while the code is still the function's entry (`BorrowInfo::retired`), and makes the stack ready and takes the
  interrupt check without leaving. A call of itself that comes back unmarked ran nothing else: what is known of the
  frame's objects stays known across it, and the global read of a `new`'s constructor before the arguments is left out
  (`calleeReads_`: an exit between makes it first; the `new`'s long way reads it and clears it after).
- Facts carry into a block that only one forward jump reaches (`planSinglePreds`, `snapFacts`): `t.l === null ? ... : f(t.l)`
  reads `t.l` the second time without a guard.
- A counter stepped by one where every way to the step found it below an int32 (`planBoundedSteps`) has no overflow test.
- An object guard that also fixes the inline slot count tests the kind and the count with one 16-bit compare; a double
  read from a field is told from an int32 on its own bits and the offset taken off in place; `Math.sqrt` is `vsqrtsd` and
  `cvtsi2sd` zeroes its register first, so neither waits on what the register held before.
- Returns clear less: a `LoadUndef` that makes a register undefined takes it off what a return must clear, and the long
  way of a `new` made in place clears the window registers it writes.

`SCRIPT_VM_CODEDUMP=dir` writes each function's code (`t2-N-name@address.bin`, for `objdump -b binary -mi386:x86-64`);
`T2DBG`, `T2EXITS`, `T2INL`, `T2CHAIN`, `T2WIN`, `T2MATH`, `T2HOIST` (also the registers held without counts), `T2CELLS`,
`T2UNDEF`, `T2DIRTY` print what the compiler decided and where code leaves, `T2CODE` the bytecode it compiles (self-inlined
copies included) and `T2NOFNBORROW` turns the recursion gate off; `SCRIPT_VM_SELFINLINE=n` sets how deep recursion runs in
place (0: not at all).

Elsewhere for speed: `&&`, `||` and `!` in a test are jumps, not values; arrays keep their first four elements in the
cell; array literals of up to four elements are made in compiled code; `s += t` appends in place into a string only its
register holds; `JSON.parse` and `JSON.stringify` have a short way (`json_fast.inc`) that runs no script: the reader
follows known shape transitions and keeps the strings of a text once, the writer makes bytes with the quoted names of a
shape kept (`Shape::jsonKeys`) and marks a string that has nothing to escape (`StringCell::kPlainJson`), and what either does not take it leaves to the long way as a whole; decimals are read and written without the
library when they are of usual size (`decimal.hpp`); a cycle collection that finds little to free
waits until the cells have grown fourfold; `String.fromCharCode`, `Array.prototype.map`/`filter`/`forEach` and short
decimals in `Number.prototype.toString` have fast paths; `MulI` wraps when its result only reaches `ToInt32`.

## The graph tier

On arm64 the graph tier compiles a hot function first. The SSA tier compiles what it refuses. x86-64 does not have it.
Set `SCRIPT_VM_GRAPH=0` to turn it off in a build with `SCRIPT_JIT_ENV_OVERRIDE`.

| Step | Where | What it does | Thread |
|---|---|---|---|
| Merge | `merge_inline.cpp` | makes a copy of the bytecode with calls in place | main |
| Front | `graph_front.cpp` | SSA names over the bytecode, from one root: the entry, or the head of one loop | main |
| Lowering | `graph_lower.inc` | typed nodes, with what the profile says as guards | main |
| Passes | `graph_opt.cpp`, `graph_sums.cpp`, `graph_address.cpp` | see below | helper |
| Registers | `graph_alloc.cpp` | a linear scan that splits intervals | helper |
| Code | `graph_emit.inc`, `GraphEmit::write` | machine code | helper |
| End | `GraphEmit::finish` | the pieces that look at the VM, and the installation | main |

**Nodes.** `Node` has an operation (`NOp`), a form (`Rep`), and a set of types (`ty`). The forms are a boxed value, an int32, a
double, an address, a whole number in a double, and `Rep::Raw`. `Raw` is a value less the offset of doubles, in a register of
doubles. A load of a number goes to the double registers directly in this form.

**Ways out.** A guard has a `State`: the instruction at which the baseline code continues, and the value of each live register.
Nothing is in the frame unless a node puts it there. An object that no code reads is not made (`Pass::objects`): the way out
makes it. When a loop leaves the code, the baseline code comes back to it after 60 rounds (`kBackAfter`).

An array literal goes the same way (`Pass::literals`): `[a, b] = [b, a]`, a pair that a merged function gives back,
`f.apply(null, [a, b])`. After the pass the array is a node `Lit`, which lists the elements it has at that place and which only
states name. The way out makes it once, for all registers that name it (`graphLiteral`). A read past the end, a hole, a phi, a
call or a store of the array leaves it as it was. Where a loop with several copies is left, a `Lit` of the joined elements
stands for the `Lit` of each copy (`afterLoop`).
The box of a variable goes the same way (`Pass::boxes`) while only loads, stores and ways out name it: the variable is a plain
value, with a phi where stores meet. A function that captures it and that only ways out name is a `Lit` too. The way out
makes the boxes first and then the functions that hold them (`graphBox`). `literals` runs again after `objects`, for arrays
that were in an object that is not made now.
An object that a way out makes gets its shape at once, so all slots of that shape need a value. The list of a way out leaves out
undefined slots at the end, and `scriptVmGraphExit` fills those: `allocCell` does not clear memory.
`Unmade::first` counts from the first register of its state. A copy of a state, with all its registers, then needs no change of
the objects it makes. An absolute place made objects from the slots of another state.

A literal of constants only (`['a', 'b'].includes(x)`, `[1, 2, 4][i]`) that is only read or searched
(`CCallee::reads`) is one array for all rounds. The lowering makes that array when it meets the last element
(`Literal::values`), and the last `StLit` holds it. A way out still names a `Lit`, so baseline code gets an array of its own.
A loop along such an array (`for (const x of rest)`, `for (i = 0; i < rest.length; i++)`) has a known number of rounds: `endOf`
finds it, and `unrollOne` makes up to 8 rounds one after the other. Each then reads at a place that is known, and there is no array.
A handler reads registers from the frame. A `StFrame` before each call writes those (`Facts::held`), and it counts as a use
of an object like any other, so these passes also take functions with handlers.
A `StFrame` with `cond` is there for the scan of a collection only. It is no use of the object, and it goes away with it: the
values of the object are in the state of the call, so they stay in saved registers or spill slots, which the scan reads.

**What a way out teaches.** `scriptVmGraphExit` writes a note for the instruction (`Tier1Code::graphNotes`): not an int32, not a
number, another shape, never ran, overflow, or miss. The next compile does not make that guess again. A note at one read of a
variable counts for its other reads. A copy of the bytecode takes the notes with it. A new compile starts after `n / 8` ways out
with news, for a function of `n` instructions, or after `n / 16` where a path had never run.
Less made the first iteration 4% to 5% slower, because each compile then learned too little.

**When new code is asked for.** After a number of ways out, by the length of the function, or when they have cost more than a
compile does: the time from one to the next, at most 50 µs of each, adds up to 1 µs for each instruction (`GraphExits::lost`).
One way out can send a whole turn of a long loop to the baseline code. The code in use stays until the new code is ready
(`replaceTier2`).

### Passes

They run in this order. A letter in `GRAPH_OFF` turns a pass off in a build with `SCRIPT_JIT_ENV_OVERRIDE`.

| Letter | Pass | What it does |
|---|---|---|
| | `builders` | `s += c` on a variable in a box adds to the string in place |
| v | `values` | value numbering, constant folding, and types from the checks and branches passed |
| A | `boxes` | the box of a variable that only loads, stores and ways out name is not made |
| p | `literals`, `arrays` | a short array literal that only reads at constant places and ways out want is not made: its elements are used as they are, and a way out makes it |
| k | `kinds` | shapes known by the way taken; one test in place of many |
| m | `memory` | loads and checks that are known already; a store takes away only the places it can change |
| j | `shortcuts` | a way that decides the next branch itself, by what it stored in an object or chose for a phi, goes on behind that branch |
| O | `joinedObjects` | an object made on each way to a join is made behind the join, from the slots of those: one made anew in each round of a loop is not made |
| z | `lateObjects` | an object that is filled and then wanted on some ways only is made on those |
| g | `storesOver` | a store over an element of a plain array writes the element only, where the loop reads that array too: its length, class and room stay known |
| w | `wholeSums` | sums of doubles of which only 32 bits are wanted become sums of int32s |
| t | `lowSums` | sums of int32s of which only 32 bits are wanted, at most 8 deep, are made without an overflow check |
| x | `nearIndexes` | `H[p + 12 >> 2]` is `H[(p >> 2) + 3]`: the fields of a record in a typed array of a known length are one index and numbers |
| r | `narrow` | ranges of int32s: no overflow checks and no bound checks where the range proves them; one bound check for indexes of a block that are near each other |
| n | `unrollWhole` | a small loop with a known, small number of rounds is written out round by round, with no test and no way back |
| h | `hoist` | guards and loads before the loop; a bound check also from a block that not each round comes to |
| y | `carry` | a variable in a box, a slot or an element that a loop reads and writes is read once before it, and `memory` hands it from round to round |
| u | `unswitch` | one loop for each answer to a question that does not change in the loop, and one for an array that is one of doubles |
| n | `unroll` | two or more rounds for each way back, in small loops without calls that put no values of any kind into an array |
| e | `births` | a new object is made where it is first seen, with the shape and the slots it has there |
| f | `frame` | stores to the frame only where a call or a scan reads them |
| o | `objects`, `closures` | objects and closures that only a way out wants are made there |
| a | `holes` | one check for the holes among the doubles that a value is made from; what leaves the code between goes back to the first read |
| d | `doublesAround` | whole numbers that a loop only uses as doubles stay doubles |
| d | `wordsAround` | a double that goes round a loop, of which something wants only the low 32 bits, has those beside it as an int32 |
| C | `choices` | `c ? x : y` of int32s, at most one operation away, is no branch: both are made and one is taken. The place of the least element so far stays a branch |
| x | `addresses` | elements a known number apart, two sums or more, share the address of one |
| q | `orderSums` | in a loop, the part of a sum that waits for the round before is added last |
| t | `lateSums` | in a loop, a sum that only a way out wants is made there |
| | `sliceAppends` | `s += t.slice(a, b)` writes the units at the end of `s`, and makes no string of the slice |
| | `holeTests` | a test for a hole and the test of the kind that follows it become one: the test of the kind, at the first place |
| i | `combine` | two operations that are one instruction |
| c | `recurrences` | a double that a loop makes from the last one stays in its register |
| s | `switches` | many tests of one value become one table |
| l | `floats` | doubles go between memory and the double registers without the others |

- `storesOver` in a loop over rows (`r[i][j] += a[i][k] * b[k][j]`): the array written must not be one of those that hold the
  rows. `CkOther` checks that two arrays are not one, for at most 4 arrays, and the store (`StElemN`) lists them. `hoist` and
  `memory` then keep what was read from those arrays (`Pass::apart`). A place with another constant added to the same index, and an
  array of the other kind (values, doubles), are also apart.
- A `Proof` with `aux` stands for a range check of `narrow` that rests on other checks (its inputs). `hoist` may move it.
- `orderSums` moves only the checks of the sum it changes. A way out that has a part sum in a register makes it from the parts
  (`NOp::Sum`, `kGraphSum`). A check of a new order that fails writes the note `Other`: the next compile keeps the old order.
  This made crypto 3.5% faster.
- `carry` made UniPoker 4% faster: its random numbers are in a variable of a closure.
- `nearIndexes` and `addresses` made mandreel 2% faster, with 4% fewer instructions. A sum lost at 32 bits is no index of an array
  below 2^30 bytes, so the checks of the index hold for the new form too.
- `unswitch` also gives a loop its own version for an array of doubles that it puts numbers into. All elements that the loop
  puts through the general node must go into that one array, so nothing in the loop changes its class or its length. A hole, or
  an index past the end, leaves the code before the store. This made navier-stokes 4% faster.
- `Pass::dominates` compares two numbers of each block (`GBlock::domAt`, `domSize`). `shape()` sets them.
- `Pass::settle` finds the node that stands for each replaced node through a table. The states name thousands of nodes.
- `Pass::compact` numbers the nodes again after the first round. No pass may keep a node number over it.

### Calls

- **In place.** `mergeInline` puts callees of up to 80 instructions in place, in three levels. A callee may have loops,
  `for...of`, array patterns and handlers, but then it has 120 instructions at most, with those
  that never ran: the copy has its handlers before those of the caller. Later rounds (`mergeAgain`) take
  calls that turned hot after the first compile. A generator's step may have 200 instructions.
- **A function made in a callee.** Its `Closure` names in `c` where the callee's registers start in the copy. When it takes
  variables of the callee's own function, `c` has `kClosureOfFn`, and the register before those holds that function (`closureFn`).
- **Who gets the room.** All callees that count against the 600 instructions and 8 sites are collected first. Those in the
  deepest loops go first, and of those of one depth the smallest. The loop of an array method counts as one more level. In the order of the code, a constructor took the room of a
  callback in postcss, whose function was then made at each call: 7% slower.
- **Callees of 81 to 130 instructions stay calls.** In place, they made the worst four iterations of
  stanford-crypto-pbkdf2 18% slower, and those of UniPoker and Box2D 11%. The mean did not change.
- **Direct.** A call of a known function goes to its code. The stack pointer, `x25`, `x26` and `x29` keep their values over it.
- **One call in 4,096 goes the long way** (`VM::ticks`), so that `noteHotCallee` can find a callee that turned hot. A new way to
  call must keep this.
- **The code of a function is known by `CodeBlock::rootUid`**, which a merged copy keeps. `JSFunction::root` holds it too, so a test
  of the callee reads one field.
- **The variables of a known function are constants.** `fnBox` knows the function of a call from a constant or from a `CkBits`
  that dominates. Its boxes are then constants too (`holdValue` keeps them alive). A read of a member of an ES module, such as
  `Token.TokenType.X`, needs this: the export is a getter that reads one variable. parse5: a late round 1.63 -> 1.32 ms.
- **A bound function in a variable** is run in place, with its own `this` and arguments: 6.4 -> 0.7 ns.
- **The address of a callee comes last.** A constant argument goes to its register through `kT3`, so `CallF1` loads the address
  into `kT3` after the argument.
- **`Math.pow`, `Math.atan2` and `Math.hypot`** of two numbers are C functions of two doubles. They run no script.

### Walks of arrays without an iterator

`for...of` over `a.keys()`, `a.values()` or `a.entries()` of a plain array makes no iterator in the graph tier (`GraphLower::walkMade`,
`arrayWalk`). The register of the iterator holds the array, and the next register holds the index.

- `State::walks` names these registers for a way out. `scriptVmGraphExit` makes the real iterator there
  (`bi::arrayIteratorAt`), because all other tiers expect one.
- The table of ways out (`GraphExits`) lives longer than the job. It must not hold a `graph::List`, whose memory goes with the job.
- All pieces of one function share one table. `Graph::walksAt` says where the walks of a piece begin in it.
- The walk rests on the iterator prototypes. It needs no `return` on them (`bi::nothingCloses`).
- A throw to a handler passes no way out, so no iterator is made there. `arrayWalk` refuses a loop when a handler can come back to
  its step.
- `arrayWalk` also refuses a loop when other compiled code than the step and the end of the loop reads one of the two registers.
  Example: a generator or an async function that stops in the loop keeps the register in its cell (`GenPut`, `AsyncStop`), and
  other code may take the next step.

### Script forms of array methods

`kArrayCallbacks` (`builtins_array.cpp`) holds script text for the methods with a callback. The text runs in place of the native
where a call is hot. Obey these rules in it:

1. Test the type of an argument before you calculate with it. `index | 0` runs the `valueOf` of an object, and the native then
   runs it again.
2. Read the length before the first element.
3. Give all other cases to the native before the first effect.

A getter that takes away its own element and gives undefined is the one known difference: the text skips that element.

`o[k] += v` makes the key of an object `k` once. `VM::keyPairs` names the read and the store for each block. A copy of the
bytecode must take the pairs with it (`copyKeyPairs`): a merged function, a function in place of its own call, and a generator's step.
A function that is compiled at its first call takes them from the block it was compiled in (`Compiler::resume`). An image does
not keep the pairs, so code from an image makes the key twice.

### Registers

- The scan evicts the value whose next use is furthest. A use in a loop counts as near for all of the loop.
- A value that a loop makes for its next round counts as wanted at the end of the round. Thus a value that the loop only reads
  loses its register first. This made mandreel 2.5% faster.
- A phi and its inputs ask for the same register, so that the way back needs no move.

### Compiles on helper threads

1. The main thread runs the front and the lowering. It puts what the code needs of the VM into `GraphSeen` (`GraphEmit::look`).
2. A helper runs `GraphJob::run`. It reads no cell, no cache, and no field of the VM.
3. The helper sets the counter of the block to 1 (`GraphJob::callFor`). The next entry or loop round of the baseline code then
   comes for the code.
4. The main thread runs `GraphEmit::finish`.

- A compile that a loop asked for makes two graphs or three: one from the entry, and one from each loop with a way in. The
  helper gives the passes over all but the first to other helpers (`GraphJob::passes`), and takes back what none has begun.
  crypto: 1.6 -> 0.9 ms for one such compile. Over 48 programs, first iterations take 1.5% less time: gaussian-blur 17%.
- While a block is compiled again, its loops go on in the optimized code they have (`scriptVmJitTier2`). Before, one way out
  left the loop in the baseline code until the new code was there. richards: first iteration 10% shorter.
- If no helper begins within 500 microseconds and 1 microsecond for each instruction, the main thread takes the job back
  (`graphJobHere`). If a helper is at other given work, it waits 12 times as long.
- The code that a compile rests on names what it assumed (`VM::restOn`). `VM::epochMoved` stops only that code.
  Without a key it stops all optimized code, so no operation that a program repeats may call it. A buffer that is detached or
  resized stops only the code that holds the address of its bytes (`VM::restOnBytes`).
- Each write to a slot that exists tells the code that took its value for a constant (`VM::slotReplaced`), or goes by a cache
  of a shape that has no such code. This holds for a property that is not enumerable too.
- A context that ends waits for its jobs.
- All memory of a compile is in an `Arena` of large pages. Nothing in it is destroyed. `graph::List` and `graph::Map` use it.

### Debugging

These variables work in a build with `SCRIPT_JIT_ENV_OVERRIDE`:

| Variable | Effect |
|---|---|
| `GRAPH_SYNC=1` | compiles on the main thread, at once |
| `GRAPH_DUMP=1` | prints each graph before the passes, and again when it is ready |
| `GRAPH_CHECK=1` | checks each graph after each pass, and stops at a fault |
| `GRAPH_ONLY=f` | compiles only the function `f` |
| `GRAPH_EXITS=1` | prints each way out and each end of optimized code, with the time |
| `GRAPH_TIMES=1` | prints the times of each job |
| `GRAPH_COUNT=1` | counts the nodes that call the general templates |
| `GRAPH_REFUSED=1` | prints what the tier refuses, and why |
| `T2INL=1` | prints what merges put in place |

## The SSA tier

On arm64 the SSA tier (`ssa.hpp`, `ssa_build.cpp`, `ssa_emit.inc`) compiles the hot functions that the graph tier refuses. Tier 2
compiles the functions that the SSA tier refuses (`with` scopes).

**Generators and async functions.** A `yield` or an `await` writes the frame and goes on in the baseline code at that
instruction (exit kind 3), which makes the stop. The instruction after a stop starts a block of its own (`Block::resume`)
that the baseline code enters: a stub for each stop reads the address from `Tier1Code::resumes`, and goes on in the baseline
code when it is null. A way in reads every value from the frame, so no register, fact or loaded value is kept across a
stop. The frame may come from a handler, which this code does not have. So a register that a handler writes, or that a `try`
writes and its handler finds, gets a phi of its own at each way in (`outside` in `ssa::build`). A stop is a barrier for every loop analysis. A function whose way in would need a register that the stop does not
keep is refused. `Tier1Code::starts` holds the addresses a resumption jumps to. An exit goes to the plain address of its
instruction, so a guard that fails right after a way in cannot come back to the same way in. A merged copy of a generator
does not serve the generators that began before it: each goes on in the block it stopped in (`GenState::resumeCode`).
The graph tier compiles the loops of such a function in which nothing stops, neither in them nor in a loop around them. Its
code has ways in at these loops only. It leaves for the baseline code where the generator stops (`Facts::stops`), which
counts as no failure. For other loops the SSA tier makes the code.

**Steps of a generator.** After 200 resumptions `stepBlock` (gen_step.cpp) makes one step of a generator into an ordinary
function of the generator and the value sent (`GenPlan::step`). It begins with a search for the stop, reads the live slots,
and ends at the next `yield`, whose slots it writes back. Each loop with a `yield` in it is copied for the ways in, so that
every loop keeps one head. `next()`, `for...of` and `yield*` call the step from compiled code (`genStep`), and `mergeInline`
runs it in place behind a guard (`JNotGen`) in a loop that steps one generator. A handler around the copy ends the generator
when the step throws. The generator's own code does what a step does not: the first run up to `GenStart`, `throw(e)`,
`return(v)`, and all that follows a `return(v)` whose `finally` block yields (`GenState::Returning`).

Async functions and async generators have steps too: an `await` is a stop. Before the stop, `JNotAwaited` asks whether the
frame may go on at once: it is the job's frame, no other job waits, and the value awaited is there. Then `AwaitVal` reads the
value and the step goes on. `VM::runAwaits` runs the jobs that resume an async function: it calls the step from the host level
with one frame, and a step that awaits a plain value puts its own next job in the queue.

`VM::runThens` is the same loop for the reactions of `then`: a compiled handler is called with no layer between, and its
result goes into the promise. Both loops prefetch the cells of a job a few turns away: when many functions wait at once,
those cells have left the caches. In optimized code `p.then(f, r)`, `p.catch(r)` and `Promise.resolve(v)` are one
C call (`ssaPromiseCall`), which answers only while nothing the program changed could be seen (`promisePristine`).

A promise is a cell of 48 bytes (`JSPromise`): its state is in the header, and its result, once it is settled, is where its
first reaction was. More reactions are on the side (`PromiseMore`). Once a host sets an async context, a reaction keeps it in
a pair with the promise that `then` made.

**Starts of generators and async functions.** The call of a generator or an async function that is hot runs an ordinary
function that `startBlock` (gen_step.cpp) makes, and its function objects have that block (`GenPlan::start`; `kindFlags` tells
what kind of function it is). For a generator it runs the parameters and makes the generator (`GenNew`). For an async function
it runs the body in the frame of the call. At the first `await` that does not go on at once, `AsyncStop` makes the generator
that waits, from the registers that are live there, and gives the promise; from there the steps go on. `AsyncRet` gives the
promise of a result, or the result itself where the caller awaits it next. A handler around the body makes a rejected promise
(`AsyncFail`). `mergeInline` runs a start in place as any other function: an async function that never waits, called and
awaited in a loop, costs no promise, no generator and no job. `AsyncEnter` and `AsyncLeave` make the frame of a call the job's
frame when the job's frame awaits its result.

`SCRIPT_VM_SSA` sets the mode: 0 off (tier 2 only), 1 every instruction through the baseline templates, 2 (the
default) with its own fast paths. On x86-64, whose code is not patched (`Asm::kPatches`), what arm64 writes over with a
jump is checked against the VM's epoch, which moves instead (`VM::functionMade`).

**What code rests on.** Optimized code takes a global, a variable of a closure or a method for a constant while it stays as
it is. Each such thing it used is in `Tier2Code::rests` (`VM::restOn`: the watch byte of a global's slot, a `Box`, the
`Rare` of a prototype). When a watched thing changes, `VM::epochMoved` writes the jumps into the code that rests on it, and
other code goes on. A change that is not of one such thing (a global deleted, a buffer detached) names none, and all code
leaves. On x86-64 and in tier 2 the code compares the epoch, so it leaves for any change.
A variable of a closure is such a constant only while its block has one function (`CodeBlock::only`). A generator's function
runs another block (`GenPlan::start`), so its body finds the function through that block. When a second function with the same
body is made, `VM::functionMade` moves the epoch for the body, and the code of the body and of its step leaves.
Functions of a block that are made anew all the time can have one box too: that of a variable around the function that makes them,
when that one was made once. What a module declares or imports is such a variable in all functions within its functions.
`VM::sharedBox` finds it along `CodeBlock::parent`. `tries.born` and `bornMore` of the block above count what `VM::newFunction`
made of it and of its copies. When a second function of that block is made, the epoch moves for it.

An object that methods are taken from gets a shape tree of its own (`VM::watchMethod`), so that no store cached before writes
to it unseen. Of the objects on the way to it only the names matter. A class often has data beside its methods. A write of
a slot with data that no code took for a constant (`Rare::fields`) is no change, and a site may cache it
(`Rare::storedFields`). Code takes neither such a slot nor null or undefined for a constant.
When such a slot holds a method later, the object gets new shapes, which no store has cached, before it is watched on.
A store of the constant that a prototype holds already (`C.prototype.isC = true` in a constructor) is a check of its shape and no store (`putSame`).

What a constant object holds is a constant too (`util.foo` of a module, a member of an enum), with no shapes of its own. `Shape::replaced`
has a bit for each of the first 64 slots. The bit is set when an object of the shape gets another value there, or when a cache is
made that may give it one (`VM::slotReplaced`). `VM::constantSlot` says whether code may take such a value. The code then
rests on the slot of the shape (`VM::slotKey`) and checks the object's shape. While no shape goes on from the object's shape, the code
rests on that (`VM::endKey`) and on the object, and needs no check. When the object gets shapes of its own (`VM::ownTree`), the code
rests on those from then on (`VM::restsFollow`). An object that leaves its shape other than by gaining a property
may come back with other values. `VM::shapeLeft` marks the shapes it leaves (`Shape::kLeft`), and no code takes a slot of them.
Each new way to write a slot, or to change a shape, must call one of these before compiled code runs again.
The merger finds the callee of a call through such constants too (`calleesNow`), where the call has met many functions.

**When code is made again.** An exit teaches its site what it did not know, and the code is retired to be compiled with that
(`scriptVmOptExit`). A large function has many such sites, and a compile for each would cost more than the exits do. So a
function may leave some times first (`exitsAllowed`, by its length), and one compile then knows all of the sites that left.
A site whose inline cache is full is read as a cold read from the first compile (`fullReadShapes`), and a callee test that
failed in the baseline code keeps its long way (`ssa::guardExits`).

**The graph.** One value per instruction and register it writes, per register at the entry, and per phi. A `Mov` is a second
name for a value. A loop head has a phi for each register the loop writes; phis that join one value only are removed.

**The planner** (`ssaPlan`) gives each value a representation: int32, double or boxed. An arithmetic site takes it from its
profile. A site with an empty profile (code that only tier 1 has run: only the interpreter writes profiles) takes it from its
operands. A double operand widens an int32-profiled site to a double, and once an add or product of a function has failed, its
other int32 sites are decided by their operands; without these rules, each site would leave in turn, with a compile each. An
int32 add whose every use truncates to int32 has no overflow check.

**Registers.** A linear scan gives each value one register or one slot. A value across an instruction that the code does not do
in place (a template: it clobbers registers) lives in a slot. When no register is free, the value needed longest gives up its
register. A loop that clobbers nothing keeps the values it reads from before it in registers (the loop register cache).
The value a back edge gives a phi takes the phi's register when the phi is needed no more where that value is made
(`i = i + 1`, `s += x`), so the way round the loop has no move for it; until then that register goes only to a value
that is done before, or to one that finds no other.

**Frame slots.** `ssaSync` writes the live values to their frame slots before a call that may read the frame. The collector
does not need that (see "What the collector sees"). An exit writes the live values into the frame and goes on in the baseline
code at that instruction.

**In place:** int32 and double arithmetic and comparisons, property reads (one shape or several, own or on a prototype), property
writes and adds, element reads and writes of arrays (holes as well, when `plainHoleGuard` holds) and of typed arrays, private
field reads, `typeof`, strict and loose equality, globals, upvalues, `let`/`const` checks. A plain constructor's `new` (stores of
its arguments, constants and static fields into new properties, class field initializers too) makes its object in place. A call
whose site has called one code is made directly, with its frame pushed from constants. Checks on the way into a loop (an array
it reads, a boxed loop variable) hold in all of it.

**A class field initialized from a private static field** (`color = Light.#defaultColor`) is part of the constructor
made in place, as one initialized from a public static field is: the slot in the class is read when the field is
stored.

**Methods that name private fields** (`#x`) are merged into their callers like other small methods: the copy has the
`PrivateCache` of each instruction it takes over.

**It inlines nothing itself.** With the SSA tier, merge inlining (`mergeInline`) also takes a callee of up to 12 instructions at
up to 64 sites. Tier 2 compiles a function where it uses what the SSA tier lacks (`ssa::preferTier2`): a self-inlined recursion
(borrowed frames; `SSA_PREFER` bit 1, on where calls cost more: x86-64), a loop that calls a tiny closure that writes an upvalue or reads through a tiny getter (run in place), and a
small loop that reads and writes three or more properties of objects it does not change (kept in registers).

**A callee's size is the part of it that runs.** The limit of 80 instructions for a callee merged at a call applies to
what its profile has seen run: with the SSA tier, a callee of up to four times that whose value-making instructions have
run in a share that scales its size to 80 or fewer is taken (`runSize`); the copy holds the whole callee, cold parts
included, and the caller's budget (600 instructions, 8 sites) counts all of it. A check-then-common-case function of
160 instructions called in a loop: 5.3 -> 3.0 ns per call (Node 3.3). `T2INL=1` names each callee refused for its size
once, with the share run (`refused: NAME line L size N > 80, ran R of M`).

**A callee found hot later is merged later, and so is a loop.** The profile of a site names its first four callees. A site that has met more
gives `mergeInline` none to choose, and a callee that comes later was not there to choose. So one call in 4096 that compiled
code makes at a call or a `for...of` step (when `VM::ticks` runs out) goes to `noteHot`. It counts the callee that most of
these calls run. At 12 more than all others, `mergeAgain` makes a new copy of the block with that callee in place, at most
three times. The copy may be made from a copy: `CodeBlock::rootUid` names the first block, and a guard compares it, so
that a guard made for a function takes each copy of it. `filter(fn)(data)` after six other functions and generators:
14.3 -> 7.6 ns per element (Bun 6.0).

Some callees come in this way only (`comesLater`): those that have the body of a getter, a setter or a constructor in place
themselves. They make copies long, and a program waits in its first rounds for the code of these copies. `mergeInline` marks the call (`CallTargets::later`), and its samples count from then on.

Two more kinds of call wait for longer (`kMuchLater`): one sample for each 8 instructions of the caller and the callee, at
least 12 and at most 250, because all of them are compiled again for one call. The first kind calls a small function that its own calls in place have made too
large. The caller then takes in the older block of that function (`smallerBody`), and its calls one by one as far as
there is room. A function that loops, or has more than 320 instructions, is left as it is: next to its work the call is nothing. The second kind is a call that one more level would take in
(`mergeLevels`). To take in either kind at once made first rounds up to 40% slower.
A small callee waits as long where the caller has more than 1000 instructions (`kMergeLarge`): after 12 samples it is too little for a
copy of so much, after one for each 8 instructions it is not.

A caller of these two kinds goes on in its own code until the copy's optimized code is there. `noteHotCallee` makes the copy and its
baseline code, and a helper compiles it with the profile it has from its parts. The copy waits in `Tier1Code::copyAhead`, and a later
sample puts it in place. richards: 2.35 -> 1.87 ms per round, with its first round as before.

A loop may turn hot after its block was looked at for another loop, or before its calls had run. So before the code for a
loop is made, `mergeAgain` looks once more for calls to take in, when the block has no copy yet. It takes only those between
the head of the loop and its last back edge that are in no function run in place already. These copies count to the same three;
a look that finds nothing does not. The frame goes on in the copy at the same loop (`enterCopiedLoop`): `CodeBlock::loopHeads`
of a copy names each loop by where its head is in the first block.

The step of an async function turns hot in its first section, while the sections after it have not run: thousands of calls may
wait at the first `await`. So when a step is to be optimized again from its start, `mergeAgain` looks at all of the block that
is in no function run in place already, at most 12 times for one step (`kMergeSteps`). A look that finds nothing makes no copy.

**What keeps a copy, a step and a start.** Each is a block made from another block. It holds a count of that block
(`mergedFrom`; `GenPlan::of` and `starts` in the plan of a step and of a start). The other block names it (`mergedCopy`,
`GenPlan::step`, `GenPlan::start`) and holds no count, but the collector marks it from there. So it lives as long as the block
it was made from, and outlives closures that are made for one call; both go in the collection that finds neither.
`VM::dropCopies` takes a copy that went cold off its block, at the host level after a full collection: the copy then lives only
while a function, a frame or a generator runs it, and the block makes another when it turns hot again.

Audit (pechka's test suite and libscript's `bench/`, x86-64): 114 refused callees before the weighting, 47 after. What
is left, and why it stays a call:

- Over 320 instructions (31: tokenizers and parsers `tok`, `run`, `startTag`, `feed`, `walk`, `value`, `object`,
  `highlight`, `incorporate`, `block`, `width`, `lLex`, `keyPart`, `fNext`, and Buffer's `copy` at 438): the copy would
  pass the caller's budget by itself; most run 120 to 500 instructions a call, against a call of about 3 ns.
- Up to 320 instructions with more than 80 run a call (15: `blake2b256`/`blakeHalf`, `fName`/`fNumber`/`fString`,
  `cValue`, `scanTag`, `finishStart`, `script`, `endTextNode`, `elementDecl`, `attlistDecl`, `entityDecl`, `quoted`,
  `listItem`, `parsePattern`, Buffer `from` at 110 run): the call is under a tenth of the work.
- `normalizeEncoding` (85, nothing seen run): its profile is empty where it was looked at, so its size counts whole.
- libscript's `bench/`: `adv` of nbody (a loop of 125 instructions over the bodies, once a step) and the recursive `mk` and
  `chk` of tree_gc (recursion in place is `self_inline.cpp`'s, not merging's).

**Also in place:** `Math.sqrt` and the other one-double natives, `s.charCodeAt(i)`, `String.prototype` methods of a string,
`.length` of strings and arrays, `ModI` (a multiply by a magic number), and a global read that a loop which clobbers nothing
reads once on the way in. Values known never to be below zero (`nonNeg_`) need no sign or -0 checks; a sum or a product
that may wrap (`wrapOk_`) is not one of them.
A product has no -0 check when no use tells a negative zero from zero (`zeroOk_`): int32 sums with a value that is no
such product, an int32 difference it is taken from, relations, and uses that truncate.

**`next()` of an async generator** whose result is awaited at once (`for await`, `await g.next()`, a step of `yield*`) resumes
the generator in the call (`bi::asyncGenNextAwaited`). A native knows such a call by the frame's `pc` and by where its
arguments lie (`resultAwaited`). The result is the iterator result itself; a promise is made only when the generator has to
wait. The `await` of either takes one job, so the order of jobs does not change. Called from the job's frame, the generator's
own awaits go on in place (`awaitInPlace`) while no other job waits.

An async generator is one cell, as a generator is (`ObjClass::AsyncGenerator`). Its requests (`bi::AsyncGenRequests`) are made
only when one has to wait. `for await` steps it with `AsyncGenNext`: in the job's frame, while no other job waits, the value
goes into the loop's register with no result object. Everything else is left to the call of `next` that follows. Compiled
code calls the generator's step itself (`genStep`); `asyncGenSteppedHere` does the rest when the step threw, ended, or stopped
at an `await`. A step of `for await` took 57 ns and takes 8 ns.

**`a.pop()` of a cell** takes the cell out in place. A push and a pop of an object took 20.2 ns and take 3.9 ns.

**Direct calls.** A call between functions of SSA code checks the stack (frames, registers, `stackInit`) once, at the
function's entry and at its OSR entries, for the largest window any of its direct calls needs (`limitNeed_`). It does not
check `this` when the value is known to be an object. The tick (the interrupt check) stays at each call: a recursion with
no loop asks the host only there.

A direct call also passes `this` and the first two arguments in registers (rax, rcx, rdx), beside
their frame slots. The callee's SSA code has a second way in for that (`CodeBlock::argsEntry`): a read of the slot would
wait for the caller's store. Baseline code has the same address for both ways in and ignores the registers. The result
comes back in rax and in the caller's frame slot, and the caller goes on from rax. One call and return is about 90
instructions; most of them write the frame record and check the callee.

**A property read with more shapes than its cache.** A read whose code has left for a shape the cache does not hold
is not given up to the template: the shapes of the cache are tested in place and anything else calls the runtime out
of line (`ssaColdRead`). The misses are counted (in `CodeBlock::callProf`, which holds nothing else for a read); at
256 the code makes way for a compile that takes the template there, which calls the runtime with less around the
call. delta-blue's `c.execute()` over constraints of many shapes is the case that gains.

**A property store under several shapes.** A store of a number whose cache holds writes to own data properties of
up to five shapes compares the shapes in turn and stores into the slot of the one it finds (`ssaPutProp`); before,
only a store with one shape was done in place. Load reuse forgets the slot of each of the shapes. A value that may be
a cell still runs as the template there: in place it needs every live value owned first.

**An element of an array literal** (`ArrayPush`) is stored in place behind the last while the array has room; a
literal is made with room for its elements. A spread that needs more leaves the code.

**Arithmetic that had not run.** A function is often compiled while it runs its first loop. A sum, difference,
product or quotient further on that has no profile yet, and whose operands say nothing, runs as the template and
counts down (`ssaImmature`, as a property read with an empty cache does); then the code makes way for a compile that
knows it. Before, such code stayed with the template for good (the second loop of navier-stokes' `project`).

**Sums whose uses truncate.** An int32 add or subtract whose every use truncates (`| 0`, `&`, a shift, another such
add) wraps with no overflow check (`wrapOk_`). This also holds for a sum that the profile made a double (its place
has made a number past int32) when its operands are int32s or such sums: `(a + b + c) | 0` is three int32 adds, where
it was three double adds with a conversion for each term.
A sum or a product `v` wraps for the sum `v + o` only when `o` is a whole number on every way (`goesWith`): an `Exit` between the
two hands on the wrapped `v`, and the baseline code then makes the sum. So `o` must be a constant, a value made and tested
before `v`, or the result of an operation that gives whole numbers only. `h * 31 + s.charCodeAt(i) | 0` wraps.
`h * 31 + o.x | 0` does not: `o.x` may be 0.5 in the next round.

**A remainder of numbers.** `a % b` whose place has made a double (`n % 0` is NaN), or whose int32 code has left once,
is done in place: the integer remainder for two int32s (the first not below zero, the second above it), else the
remainder of two doubles (in place on arm64, `Asm::modsd`; a call of `remainderOf` on x86-64).
The optimized code takes the remainder of an int32 by a constant with a multiplication, not a division (`NOp::ModIO`).
`!x` in place takes doubles too (zero and NaN are false).

**`x >>> 0`.** Where it has made numbers past int32, it is done in place: ToInt32 of the operand, read as unsigned,
into a double. Before, it ran as the template and called the runtime.

**Strict equality against a constant symbol or object.** A jump on `x === K` where `K` is a constant symbol or object
compares bits. A `switch` over such constants (Air's opcodes, 321 cases) is then two instructions and a constant for
each case, where the general comparison was 412 bytes of code for each.

**An element access that meets arrays and other objects.** A place that has met arrays of values and also other
objects (a typed array of a kind the template does not do in place, a string, any object) reads and stores the array
in place and calls the runtime out of line for the rest (`ssaElemMixed`). Before, such a place ran as the template.
Not with typed arrays of doubles, int32s or bytes, which the template does in place.

**`instanceof` in place.** `a instanceof F` with `F` a constant ordinary constructor whose `prototype` is an object in
its usual slot is a walk up the prototypes of `a` by their shapes (`ssaInstanceOf`). The code checks that `F` has the
shape and the `prototype` it was found with. It relies on no object having a `Symbol.hasInstance` and no proxy being a
prototype: the first of either makes all optimized code leave. A left operand that is a proxy or a function leaves the code.
`F` may be one of the runtime's constructors (`Uint8Array`, `Array`, `Error`, `Map`): their `prototype` is in slot 2 as
well (`Shape::kProtoAt2`). The template's cache (`VM::instanceCache`) takes them too, by the shape's flag where the
function is no constructor of the program; before, each such test called the runtime (about 28 ns, now 4 to 8). A
function made by `bind` (`JSFunction::kBound`) asks what it is bound to, in the runtime.
The graph tier asks a table by the shape and the number of the prototype (`VM::instances`, `VM::instanceNumber`), so that the
answer takes no walk. The table is emptied when a prototype gets another one (`JSObject::setProto`) and at each collection.

**A loop entered with a value of another kind.** An entry stub in the middle of a loop (OSR) checks each value against
what the code was made for. One that fails names the register it could not take (`VM::entryBlame`) and calls
`scriptVmOptLoopEntryFail` with the loop's header: the instructions of the loop that write that register (through `Mov`s,
up to four deep) get the kind in their profile (`blameWriters`), and the code is made again. Before, nothing was learned:
an int32 sum through a call that turned into a double stayed with the template for good (9.4 ns a round, now 2.6).
Baseline code notes the kind of a call's result in the profile as the interpreter does. A tier-2 block that was retired
says so (`Tier2Code::retired`), so a block with a merged copy is made again too.

**A loop entered from a way that the code does not have.** The graph of the SSA tier leaves out the ways that a constant or the
profile rules out. The baseline code may have run such a way before: `if (o === null) x = 2;`, where `o` is a constant by the time
the code is made. So the way in also tests what the code takes from how a value is made: a constant, two registers of one
value, a boolean, an object, the code of a closure, a name that `typeof` gives, a character (`ssaMadeAs`). A value that fails
teaches the profile nothing. It counts as an exit, and the frame goes on in the baseline code.

**Calls run in place that keep leaving.** A call whose inlined body has left three times at its first instruction gets
a strike (`Tier1Code::inlineLeft`); with two, the call is not run in place any more and `ssa::preferTier2` does not
count it.

**A call's result that only `ToInt32` sees.** A variable whose every use is a bitwise operator (`f(x) | 0`,
`Plan::truncWeb`) is an int32 in tier 2 although the call makes doubles: the double is truncated as it is delivered
(`truncInt32`: `cvttsd2si` to 64 bits on x86-64; what is past that leaves). An int32 sum in a body run in place wraps
when a bitwise operator, or such a variable, takes it. A sum does not wrap when a sum that keeps its fraction takes it
(`noWrap` in `opt::plan`): `((s + s) + f()) | 0` with a fraction from `f` adds the exact sum.

**The interrupt check in loops.** A back edge of SSA code looks at the host's flag only when the code was made while the
host had an interrupt handler. Code made without one has no check there: each back edge is a poll site
(`Tier2Code::pollSites`). When the host sets a handler, `VM::interruptArmed` writes a jump over the instruction at each
site; the loop then leaves for the baseline code at its head (exit kind 7), which counts down to the handler, and the
next compile makes code that looks. A direct call is such a site too: it counts no ticks down while the host has
no handler. This takes four instructions and two loads out of each round of a loop. Code
that cannot be patched (x86-64) always looks.

**A value across calls.** Every instruction the SSA tier does through a template or a call clobbers its registers, so
a value needed across one lives in a stack slot. The exception is R21 (arm64 x25): R21 and R22 come back from every
call, helper and template as they went in (SSA code that uses them saves them where it is entered and puts them back on
each way out; no other code writes them). `ssaPlan` gives R21 to the values needed across such instructions that loops
read most, one at a time. Only one of the two registers is used this way: a callee saves and puts back both as a pair,
so a value in one waits for the value in the other across each call.

**A merged callee whose result is tested.** When the caller tests the result of a call at once (`if (o.m())`), each
return of the merged callee gets its own copy of the test (`mergeInline`), and a return reached from a test of the same
register (`return a || b`) jumps straight to where the caller's test would go. In the SSA code a compare whose boolean
only the jump at the end of its block reads makes no boolean (`ssaFusedJump`).

**Load reuse.** `ssaLoadElim` gives a second read of the same slot, box, upvalue or array element (plain or typed, the
same index value) the value of the first, while nothing between can have written it.

**The new back end (in progress).** `lir.hpp` is a lowered IR under the SSA graph: one block per SSA block, nodes in
SSA form with effects as heap regions, and the node that makes each SSA value. `lir_build.inc` builds it after the
representation plan (`SSA_LIR=dump` prints it, `SSA_LIR=off` turns its passes off). An element access in place is
lowered to its checks (`CheckBounds`, `CheckHole`) and a `LoadElem` or `StoreElem`; `ToNumeric` of a number is the
number itself; every other instruction is one `Generic` node, which writes the region `kWorld` when it can reach the
runtime. The emitter still makes the code one bytecode instruction at a time, and reads what the passes found.

*Check elimination* (`lir::checkElim`, lir_opt.cpp) is a forward data flow over the blocks: a check of an array and an
index holds after a node that made it, on every way, until a node writes `kWorld`. The head of a loop the baseline
code can enter starts with nothing. What the emitter does with the result:

- A store into a plain array, of an element that a read before it found (`a[i] = a[i] + x`, `w[j++] = l` after a read of
  `w[j]`): an int32 into an array of int32s, or a number into an array of doubles, is stored with no bounds check, no
  hole check and no path to the runtime. Such a store writes no `kWorld`, so load reuse and shape facts hold across
  it. A NaN or an array of another kind leaves the code.
- A typed array access after an access of the same element: no bounds check.
- A plain element read that a later access relies on leaves the code on a miss also when its result is boxed
  (`lirChecked_`).

Not done yet: property access and arithmetic as nodes, loop-invariant motion, range analysis, code from the LIR.

**What leaves for the runtime.** An instruction the code does not do in place runs as the baseline template, or as one
step of the interpreter (`scriptVmJitStep`, counted by `SCRIPT_VM_STEPS`). A relational or truth jump whose site failed is
decided by `ssaStepJump`: two strings by `compareStrings`, any other value by `truth`, with the live registers saved.
The baseline code orders two strings, and values that are numbers without a string being read, by `siteOrder`; the graph
tier does so with `graphStringOrder` and `graphPlainNumber` where a comparison has met something that is no number.
A long part cut out of a long rope joins nothing (`cutRope`): it is a piece of one part, or a rope of what it takes of each
part, once for a rope. `charCodeAt` and `codePointAt` of a rope join it by a call (`scriptVmSsaFlatten`). In the graph tier `charAt` is `text[i]` until it
has met an index that has no character: a comparison with a constant of one unit makes no string. `+` of two strings calls
`scriptVmJitConcat` from the template directly.

**Built-ins called straight** (`ssaLeafCall`, `ssaNewArray`): no call sequence, the live registers saved around one C call.
They are `parseInt`, `re.test`, `charAt`, `indexOf` and its family of strings, `includes` and `indexOf` of arrays, `getTime`,
`new Date` and `new` of a typed array. The C function answers only where no script can run. It gives 0 for the rest, and
the instruction runs again in the interpreter.

**Objects that are never made** (`ssaPlanVirtual`). A literal or a `new` whose object is read in place only, and is dead
before the way through the code parts, is not made. An exit that finds it alive makes it. Two things help this:

- `ssaDecide` decides a test of an object made here against undefined and null when the code is made. The other way is not
  compiled, so `function f({ c = 3 } = {})` makes no object for the default.
- A read of a name that a literal made here does not have is the constant undefined (`ssaAbsentConst`), while the
  prototype chain is as it was.

The graph tier does so for objects (`Pass::objects`). A closure moves to the place where all its uses begin, when not every
way goes there (`Pass::closures`); an exit before that place makes it. A closure of up to 59 variables is made in place.

**Strings built piece by piece.** `Op::Append` writes into the cell that its register owns (`StringCell::kSole`), up to the
end of the cell's size class. In the graph tier, a character that is appended by its code needs no string of its own
(`GraphEmit::appendUnit`).
A variable that closures share is in a box, so no register owns its string. In the graph tier `Pass::builders` finds
`s += c` of such a variable with a character. It follows a flag through the code: 1 after such a store, 0 after anything that
may read the box. While the flag is 1, the slice in the box grows in place; else the addition makes a new slice.

**Patterns and iterators as plain instructions.** The compiler writes these in steps the optimizer knows:

- `[a, b] = [x, y]` moves the values (`Compiler::bindLiteral`). `JNotArrayIter` before it jumps to the general way when a
  program has changed how arrays iterate.
- `for...of` calls the `next` of a program's iterator itself, as `for await` does: `JNotScriptFn`, `Call`, `CheckObject`,
  then reads of `done` and `value`. The call can run in place. The register of `next` is undefined during these steps, so
  an error there does not close the iterator. A built-in iterator goes the general way (`IterNext`).
- Along an array, a string or a typed array that iterates as made there is no iterator: the two registers hold the sequence and
  the next index (`arrayIterationIntact`, `stringIterationIntact`, `typedIterationIntact`). The graph tier steps along a string
  with `NextChar` (past the end a pattern gets undefined, a loop the hole). Along a typed array of one kind (`GraphLower::alongTyped`) it compares the index with the length, and reads
  the element on the way into the body only (`stepTest`, `stepValue`): it needs no value for the end.
- The start and the early end of an iteration are the same: `iterBegin` calls the `Symbol.iterator` method of an ordinary object
  or a proxy (`JNotPlainIter`), and `iterEnd` calls `return`. An error in the body closes the iterator by `IterClose`.
  `[...a]` and `yield*` take the same steps (`genStepOp`: a value, no result object). `Array.from` does so in a loop in JavaScript (`given`).
- A call `f(a, b, ...list)` with one spread, the last, makes no array: `CallSpread` finds `a`, `b` and the list in the registers
  after `this` (its count is odd: 1, and 2 for each argument before the list). A plain array goes over the registers as it is;
  of anything else the runtime makes an array first. Other spread calls collect their arguments in an array (count 0).
  Compiled code of every tier copies up to 14 elements itself and goes on as a call does (`Site::CallSpread`). The site notes
  the lengths it meets (`elemProf`); a callee is run in place for one or two of them, behind a test of the length (`JNotArgs`).

**The walk of a Map or a Set** (`bi::tableWalk`): `IterInit` of one that iterates as made makes no iterator. (It may have properties
of its own, but no `Symbol.iterator`.) The two registers
hold the table and, as a number, the sequence of the entry given last. The sequences of a table's entries have no gaps until
entries move up over deleted ones, so compiled code finds the next entry by a subtraction and checks its number; past a deleted
entry the runtime searches. A table with gaps gets the iterator, which knows its place. `IterClose` of a walk makes the iterator
only when something gave its prototypes a `return`, and leaves the table in its register: compiled code may write that once, before a loop.
In the graph tier `for (const k of m.keys())` makes no iterator either, nor do `m.values()`, `m.entries()` and those of a Set, where
nothing else reads what the call gives (`walkMade`, `walkCall`). The call then begins the walk. The state of a walk of keys or of values
is negative: `walk::kKeys` or `walk::kValues` over the number of the entry. The runtime gives a pair, a key or a value by it, so a way
out in such a loop needs nothing more. `JNotPairs` lets no such walk go the way of the pairs. Another use of an iterator of the
runtime costs `IterInit` a check of its shape and of `VM::nativeIterEpoch`, and no search for `Symbol.iterator` and `next`
(`bi::nativeIterates`, `elemprof::kNativeIter`). The end of a walk before its last entry closes nothing in the graph tier while the
prototypes of these iterators have no `return` (`bi::nothingCloses`); otherwise the runtime does it.

**A built-in iterator walked by `for...of`** (`a.values()`, `m.entries()`): one shared routine of the process does its step
(`iterStubs`, baseline_x64.cpp), for `IterNext` and for `IterPair`. The templates of the baseline and of the tiers above call it.
It knows the values and the pairs of a plain array and of a table (`IteratorState::How`), and compares `next` with the one the
iterator was made with. It leaves a hole, another array, a deleted entry and a table whose entries moved to the runtime, and has
changed nothing then. The first step at a place is the runtime's, which notes what the place walks.
The entries of a plain array (`for (const [i, x] of a.entries())`) the graph tier steps itself (`alongEntries`): it reads the
array and the index from the iterator, takes the element, and writes the index back. No pair is made.

**`Map`, `Set` and the weak ones** (`ssaTableCall`): `get` and `has` with an int32, an object or an atom look in the table in
compiled code. Another key, or an entry whose key could be equal with other bits, goes to `scriptVmSsaTableFind`. `set`, `add`
and `delete` are plain C calls (`scriptVmSsaTablePut`), with the registers kept.
The graph tier splits a lookup in two nodes. `TabFind` gives the end of the entry, or 0; `TabVal` reads the value. `has` is a
comparison of the first with 0, so `has(k)` and a `get(k)` after it search once, as long as nothing between them can change a
table (`mm::Glob` in `readsOf` and `writesOf`). An int32 or an object is looked for in place. So is a key that a check before
has found to be an int32 (`kFIntKey`): the code tests its tag again, so a pass may move the node. Other keys go to a shared routine
(`GraphStubs::find`), which also compares the texts of strings that are no atoms. What that leaves goes to `scriptVmTableEntry`.
`set` and `add` go to `GraphStubs::put` first. It finds the entry of an int32, an object or a short atom and writes the value, or
adds an entry where the entries and the index have room. The first entry of a table, one that needs more room, and any other key
are `scriptVmTablePut`'s. A table takes room for 4 entries and an index of 8 slots at its first one (`TableState::kFirst`).
`TableState::front` is the first entry that may be live. `remove` moves it on, so a table used as a queue does not look at its deleted
entries again at each step. An entry that was added last and is removed leaves nothing behind (a search tries a value and takes it
back), and its number is given again. This ends with the first walk of the table (`TableState::walked`): a walk knows its place by
the number.

The first key of a table makes one block for 2 entries and 8 places of the index (`TableState::takeFirst`). The table keeps this
block as long as it lives. A table that stays empty has no block, so a walk over many such tables reads less memory. `new Map` and `new Set` without a value to copy from are one C call (`scriptVmGraphNewTable`).
`new Map(map)` and `new Set(set)` copy the entries and the index as they are (`TableState::copy`), while such a table iterates as made.

**Calls in the graph tier.** `callJs` calls a function in JavaScript straight. These forms are special:

- `f.call(that, ...)` is the call of `f`, with a window that starts one register later (`shiftedCall`, `kShifted`). So is
  `f.apply(that)` without a list. Where `f` is a native, the code is what a call of `f` itself is made into, on the window that
  starts one register later (`nativeVia`).
- A call of a function that `bind` made without arguments (`const has = Function.prototype.call.bind(o.hasOwnProperty)`) is a
  call of what it is bound to, on the object that it is bound to (`bareCall`). The code compares the function first. While the
  instruction is lowered, `told_` has the two registers of the window. An exit finds the registers as the program left them.
- A place with more functions than the profile keeps, or with none that is likely, calls whichever it finds (`callAny`).
- A getter on a prototype that only reads (`return this.reader.index`, where `index` may be such a getter too) is read in place in the graph
  tier, with one way through it (`readByGetter`). The checks leave for the place of the first read, which then calls the getter.
- An element of a `Uint32Array` is an int32 in the graph tier while the place has met no other (`smallWords`); an exit takes the rest.
- A native with a direct form (`Rare::direct`) is a C call (`directCall`). The direct form runs no script and throws nothing. It
  answers 0 when the case is not its own. It must have changed nothing then, because the call is made again outside.

**Iteration in the graph tier.** An array has the shape that arrays start with, or that of a match with its three properties (`noteWalk`
says which): `const [, name] = s.match(re)` reads the elements in place.
`IterInit` of a Map or a Set (`TabWalk`) and of a generator that iterates as made (`CkGenIter`),
and each step along a Map or a Set (`TabStep`, with the number of the entry from `TabSeq`), use shared routines of `GraphStubs`.
A step looks in place first at the entry whose number is one more: it is at that number less the number of the first entry while no
entry before it was dropped. `TabSeq` guesses the same number, so that no round of a loop waits for a read of the round before.
A table with missing numbers goes to the runtime (`scriptVmTableWalk`, `scriptVmTableStep`). The profile says what an `IterInit`
has met (`elemprof::kTableIter`, `kGenIter`). It also says whether an array was one of int32s or doubles (`noteWalk`). Where none
was, the walk checks the class once and reads elements as an index loop does (`walksValues`, `walked`). An array of another kind,
a hole, or in a pattern the end, leaves the code with the note `Ran`, and the next compile takes any kind.
An entry of a Map that the loop takes as one value (`elemprof::kMapIter`) is an array of two, made in place where the loop goes
on (`pairOf`).
`JNotArrayIter` is a check of the epoch, which costs no instruction (`CkEpoch`).
A `for...in` over a plain object whose names are all its own gets them from one call (`graphOwnNames`). `ForInHas` is then a
comparison of the shape id (`LdShape`) with that of the start, which costs nothing in a loop that writes no shape. `o[k]` of the
name the loop is at reads the slot with the number of the name (`LdNth`), where the shape is marked `Shape::kListed`.

**Templates.** A string and a number make a `Join`: its routine takes the name of a small number (`VM::smallIndexKeys`), once a
program has written 256 of them, and leaves the others to C. A template (`StrCat`) of more pieces is one of `ropeStubs`, which
takes such names too, and an empty piece. Of short strings and int32s `joinShort` writes the characters in one step.
Short pieces that are all names make a name, as `x + y` of two names does: pair by pair from `VM::joinsSeen`, or in one step where a pair
is new. So a key like `type + '-' + name` is not looked up in the table of names again.
`ropeStubs` and `TextStubs::appendAll` write the text of a small number over the number in the frame. So `callFrame` names the
pieces as written: a later argument with the same number must be stored again.

**Spread.** `[...a, x]` adds `x` to the end of the new list with `PushLit`. `Math.max(...list)` reads the list in one C call
(`spreadCall`).

**Numbers.** `x ** 2`, `x ** 0.5` and `Math.clz32` are done in place.

**Switches** (builds with `SCRIPT_JIT_ENV_OVERRIDE`): `SSA_DUMP` (bytecode and graph), `SSA_REPS` (representations),
`SSA_REFUSED`, `SSA_GENERIC` (each instruction compiled through a template, with its cache state), `SSA_SYNCALL`,
`SSA_NOREGS`, `SSA_NOEVICT`, `SSA_NONEW`, `SSA_NOPREFER` (no function left to tier 2), `SSA_PREFER=<mask>` (which rules),
`CALLDBG` (calls that reach `callPrepare`, per site), `WINDBG` (the call windows), `RETDBG` (what a return clears).
`T2EXITS` names the exits of both tiers, with the opcode and, for element exits, the caller.

## Memory in the core and in compiled code

The core's cells live in a traced heap ([memory.md](memory.md), "The traced heap"). These are the contracts that C++ code and
each compiler tier keep. A reference in a register, a slot, a box or an element holds no count. Only a holder that the
collector does not see counts, with `hold` and `unhold` (`script::Value` does it for the host).

### Allocating a cell

`Baseline::allocCellHere(bytes, header, slow, shapeInR8)` is the only place in compiled code that knows how a cell of the vm core
is made. The routines that join strings (text_stubs.inc) make string cells in the same way, with the words that
`ContextImpl::newTraced` writes. The graph tier finds the size of `new Array(n)` with 7 to 58 elements when the code runs
(`GraphEmit::newArr`). The routine of the megamorphic store makes the first buffer for properties outside an object. C++ code
uses `VM::allocCell`. Compiled code does this:

1. Load `bump` of the `TraceHeap::Room` for the size (`TraceHeap::room(Space::Cells, bytes)`). Its address is a constant for
   as long as the context lives.
2. If `bump` is equal to `end`, go to `slow`: the runtime makes the cell there, and it may collect.
3. Store `bump + usableSize(bytes)` in `bump`. A run is a whole number of slots, so there is no other limit to compare.
4. Write the 16 bytes of the header, each of its two words with one store. The count and the `gc` word are 0. Code that reads the
   whole word soon after three smaller stores waits for them (`VM::allocCell`).

The rules:

- The runtime's way must allocate the same size class as the short way. If not, the room for this size stays full, and each
  allocation goes the long way.
- The memory is not cleared. Write each field that the collector reads, and each slot below the inline slot count, before
  the next instruction that can collect.
- The short way never collects and changes no counter of the heap. The heap charged the whole run when it took it.
- Any allocation in C++ can collect. A cell never moves, so its address stays right.
- A cell is at most 8 KiB (`TraceHeap::kMaxSmall`). Property slots and elements come from `VM::allocStorage(owner, bytes)`,
  which never collects. Put the result in its owner before the next allocation.
- A cell that owns something that the traced heap does not free calls `VM::needsFinalizer`. `finalize` then runs once the
  cell is dead. It must not read other cells of the traced heap: they may be dead too.

### Storing a reference

A store of a reference is a plain store. The old value needs nothing, and there is no write barrier. If a barrier becomes
necessary, it goes here:

- `storeSlot()`: a property slot of the object in `rax`.
- `storeBox()`: the value of a box.
- `retain(reg)` and `release(reg)`: they make no code. They stand at the other stores of a reference, in the baseline, tier 2
  and SSA code. A new tier does not need to call them.
- C++: `retain(JSValue)` and `release(JSValue)` do nothing. `Handle` and `JSValue` are the same to the collector.

### What the collector sees

A collection starts in an allocation in C++, on the machine stack of the program. It sees these places:

- the registers of each frame, up to `stackTop`, or to the end of the top frame when that is higher (`VM::liveTop`);
- the machine stack, all of it, with spill slots and saved registers, and the registers that a call keeps;
- the fields of `VM` and `RealmState`, cells, held cells, and code that a frame or a cell holds.

So **a live cell across a call** needs no owner and no write to a frame slot. It is enough that the cell's address is in a
register that the callee saves, or in a spill slot. The address may be the cell itself, a NaN-boxed value (for a cell the same
bits) or a pointer into the cell. A frame slot is written for the interpreter's sake: before an exit, and before a call that
reads the frame. The rules:

- Do not keep the only reference to a cell in a changed form (shifted, compressed, or as an offset) across a call.
- A pointer into a buffer (slots, elements) keeps the buffer and what the buffer refers to. It does not keep the owner.
- Memory from `malloc` or the payload pool is not looked at. A vector of values that is a local of C++ code is a
  `vm::Vec`: its allocator (`LocalAlloc`) puts the storage on a list for the collector. Code that cannot do so takes a
  `VM::NoCollect` scope.
- A heap cell that a cell of C++ (a native state) holds is found through `NativeState::values`.
- The part of the machine stack below the frames in use is not looked at, but C++ code leaves old addresses there, and a later
  frame can cover them without a write. When a call of the API that allocated more than 1 MB ends, `ContextImpl::clearDeadStack`
  writes zeros over the part that it used. One old word had kept a list of 180 MB.
- Code keeps the cells it names as constants through `CodeBlock` and its tiers. Compiled code that embeds the address of a
  cell must have the cell in one of these lists, or in a cache that a collection clears.

### Registers of frames

1. A frame sits on whatever the stack holds. The interpreter makes its registers undefined. Compiled code makes undefined
   those it may read before it writes them (`entryUndefs`). A caller makes undefined the parameters it has no argument for. No
   return and no call clears registers.
2. A stale register can keep a dead cell until something writes the register. It never names a cell that is gone: a
   collection writes undefined in the registers above `liveTop()`, up to `stackInit`. So nothing is cleared between two jobs
   (`VM::afterJob`): the next job sits on what the last one left.
   Optimized code keeps values in registers of the machine, so it may never write a register that older code wrote. Each call
   has its frame at the same address: one old node there keeps all nodes linked after it. So the graph tier's code makes the registers
   that hold nothing undefined (`GraphEmit::forgetDead`): at its way in from a loop, and else before each outermost loop, there only
   the first time after a collection (`GraphExits::forgotAt`). It does the same with its own places on the machine's stack, and
   writes zeros to the 2 KB below them: C++ functions that allocate have holes in their frames, which they never write. Code without
   a loop does not do it. The way from C++ into compiled code writes the words that only align its frames (`hostEnter`). The C++
   frame of the interpreter can keep an old node in the same way; nothing clears that.
3. Code that hands registers above the frame to C++ covers them with `stackTop` first.
4. Compiled code does not write `Frame::newTarget` and `Frame::gen` for a function that reads neither. They may be of a frame
   that is gone, so the collector takes them for words, not for values.
5. A string is appended to in place only when it has `StringCell::kSole`: one register holds it, and nothing else. The
   bytecode compiler emits `Append` for `s += t` and `s = s + t`, where `s` is a local that the text gives strings
   (`appendedNames`). It emits `Unshare`, which clears the bit, before each instruction that copies `s`. Any other sum into
   its own left operand grows a buffer that only slices show (`appendShared`).

### Code that goes

Compiled code and code blocks still count: a closure, a frame and other code hold them. The counts between code blocks are
taken away before a collection chooses its roots, so the code of a dead program does not keep itself. Code that a collection
finds dead goes at once (`freeOrphanCode`), unless a frame runs it. Optimized code that is replaced waits until no frame is in
it (`retiredCode_`). A collection takes optimized code out of use when a value that the code took for constant has changed
and no frame is in its block (`ageCode`). The next collection frees that code before it marks, and so the old value too. (On
x86-64 the code stays until it runs again.) While such code is on its way out through `scriptVmOptExit`, it does not go (`Tier2Code::leaving`).

### Testing

`SCRIPT_GC_STRESS=n` collects at each n-th slow allocation, and fills what is free with `0xDB`. It works in a build with
`SCRIPT_JIT_ENV_OVERRIDE`. With 1, a program runs very slowly and finds nearly every missing root. Run
`tools/vm_fuzz.py` with it after each change to an emitter.

## Arrays of numbers

An array of values knows how many of its first elements are numbers (`JSArray::packed`: no hole and no cell below it).
It is a lower bound that every writer of `store` and `length` keeps (`noteStore`, `repack`), zero is always right, and it
is zero in a frozen array. The field fits in the eight bytes the heap's slot for an array had to spare.

- The optimizing compiler stores a number over a packed element with one compare and the store: the old value is not
  read (it is no hole, so nothing can intercept the store, and no cell, so there is nothing to let go of). A loop that
  strides through a large array then waits on no load.
- A number stored right after the packed ones adds to them, in the interpreter and in both compilers, so an array made
  with `new Array(n)` and filled in order is packed when the fill ends.
- Freeing an array, and the cycle collector's walk over one, skip the packed elements.

An element read that had not run when optimized code was made (the first loop of a function entered at a back edge
comes before the others) has that code make way for a new compile once it has run a while, so what it yields can be a
typed variable.

## Arrays of int32s and of doubles

An array that a program makes with nothing in it (`[]`, `new Array(n)`) stores its elements for what they are. The kind
is the class byte of the header (`ObjClass::IntArray`, `ObjClass::NumArray`). `JSObject::cls` says `Array` for each
kind, so a program sees no difference.

| Kind | A place holds | A hole is |
|---|---|---|
| of int32s | an int32 value | the hole value |
| of doubles | a double as it is | one NaN that no store leaves there (`JSArray::kNumHole`) |
| of values | any value | the hole value |

- An array of int32s becomes one of doubles at the first number with a fraction (also a NaN, an infinity, the negative
  zero).
- An array of int32s or of doubles becomes one of values at the first store of anything else. A whole number past int32
  is such a store into an array of int32s: an array of words for bit operations reads fastest as values.
- An array of values stays one. Compiled code that has seen an `Array` of values does not look again.
- Each kind has eight bytes for an element. A change of kind is made in place: no memory is asked for, no cell moves.
- A whole number read from an array of doubles is an int32 again (`JSArray::get`).
- An array of int32s or of doubles holds no cell. Freeing one, and the collector's walk, skip its elements.
- A number that keeps the kind does not change the class. The graph tier then looks at the class once in a loop.
- Such an array is never frozen and always extensible: `Object.freeze`, `seal` and `preventExtensions` make values of
  it first.
- Runtime code that knows values only asks for them (`JSArray::vals`), and the array is one of values from then on.
  Only code that goes by the kind reads `JSArray::store` itself.

### Sparse arrays

An index or a `length` further past the end than `JSArray::kMaxDenseGap` (2^24) makes the array sparse (`makeSparse`).
The cell stays where it is and gets the class `SparseArray`. Its elements and its `length` become properties by name,
as those of `SlowArguments` are. `length` keeps the rules of an array (`setSparseLength`, `sparseGrows`).

- Runtime code that asks for an `Array` (`isArray`, `hasElems`) does not get a sparse one, and takes the steps the
  language has for any object. `isArrayExotic` and `isArrayValue` answer what the language calls IsArray.
- A read of an index that is no name in any table makes no name (`readAbsentIndex`), so a walk over the gaps is cheap.
  When no shape of the chain has an index name (`Shape::kIndexNames`), it does not look in the string table.
- Compiled code takes the class `Array` for one that an object keeps, and does not look at it again. So `makeSparse`
  leaves the cell with no element, no room and no packed number: every read, store, `push` and `in` of compiled code
  finds the index past the end and goes to the runtime. A hole or an index past the end is `undefined` in place only
  for an array of a shape with no index name (`plainHoleGuard`), which a sparse array never has. The read of `length`
  with a class already known is the one place that looks at the class again.
- A walk by index that began on the array (`for-of`, a spread) reads the rest as any object's (`sparseStep`).

The place that makes an array learns from it. An array has the number of its place (`JSArray::site`, in the four bytes
its cell had to spare; `VM::arraySites_`, at most 65,536). When what a program stores changes the kind, the place notes
it (`VM::noteKindChange`) and makes its next arrays of that kind from the start. So an array of objects is one of values
from its first element, and a row of a matrix is one of doubles before its first number.

Compiled code:

- The element profile (`CodeBlock::elemProf`) has a bit for each kind a place has met.
- Baseline code reads and stores an element of an array of int32s in place. An array of doubles, and `push` and `pop`
  of both kinds, go to four stubs that all functions share (`KindStubs`): a place costs about ten instructions of code.
- The SSA tier makes code for the kinds the place has met. A read of an array of doubles for a double result is the
  length test, the load and a NaN test (a NaN is a hole or a number; which, is found out of line).
- A loop whose instructions are all made by the SSA tier checks the kind once on the way in (`LoopGuards::kinds`), for an
  array that the loop does not replace and whose places met one kind only. Only the runtime changes a kind, and such a
  loop reaches the runtime by cold paths only. Each cold path checks the kinds again after its call, and leaves the
  code after the instruction when one has changed (exit kind 8).
- Another kind than the code was made for is no failure of the place: the profile gets the bit, and the code is made
  again (exit kinds 7 and 8, and kind 0 at an element access).

`SCRIPT_VM_KINDS=0` makes every array one of values, in a build with `SCRIPT_JIT_ENV_OVERRIDE`.

## Property read caches

A read site has one inline cache (own property, prototype property with a validity cell, in the word after the instruction) and,
when it sees more, a `PolyCache` of four entries reached through `InlineCache::pad`: own and inherited data properties and
getters. The interpreter and the helper `jitGetProp` probe it; tier 1 compiles a guard chain over the entries it has at compile
time (data entries only). An accessor of the object itself, in JavaScript, runs in place in optimized code: the entry holds
the id of its code (`PolyEntry::next`), and the call is guarded by that code. Other getters go to the helper, which calls them.
A place that had not run when tier 1 made its code reads through its inline cache, in a routine that all sites share (`GetPropAt`).

`delete` of a property gives a plain object of up to 16 properties the shape that has the others (`shapeWithout`), so its reads
stay cached. A program that makes more than 512 new shapes in this way gets dictionaries (`VM::cutShapes`), as larger
objects do.

A plain object becomes a dictionary at more than 512 properties (`kMaxFastProperties`), a prototype at more than 4,096
(`kMaxPrototypeProperties`): a class may have many methods, and code reads those by the shapes. A dictionary that becomes a
prototype gets a shape again if it never lost a property (`JSObject::leaveDictionary`).

`{ a, ...o }` and `Object.assign(t, o)` of plain objects of up to 256 plain properties find the place of each first, then copy the values
(`takeAllFrom` onto an empty object, `mergeFrom` onto another).

`text.split(separator)` of a text and a separator (a string, or the number of a RegExp's pattern) that came before gives a copy of the pieces kept then (`VM::splitHits`, 512 places, two for a hash, 256 pieces at
most). A collection takes out what was not asked for since the one before.

A name made at run time makes at most 128 children of one shape, and 8 once the program has 65,536 shapes. The next one makes the
object a dictionary (`Shape::after`). `VM::forInNames` keeps the names of 128 shapes for `for...in`.

`Object.freeze`, `Object.seal` and a change of attributes keep a plain object and a function out of dictionary mode too: it gets the shape that has
the same names in the same slots with the new attributes (`shapeWithAttrs`, under the same limit). `VM::hardened` keeps the last 16
pairs of a shape and its frozen or sealed one (`JSObject::harden`).

**Whole numbers as names.** A plain object of 16 properties that gains one more whole number for a name becomes a dictionary.
One with four names or more, all whole numbers, does so at the next store by a number from compiled code (`tableOfInts`).
With fewer names, `VM::plainIndexPuts` has the slot and the next shape by the shape and the number (`keepIndexPut`), while no
prototype has a whole number for a name.
A smaller one that is asked for whole numbers the long way 32 times does so too (`askInts`).
A dictionary that is read or written by such numbers a few times gets `Dictionary::ints`: for each number, the slot that has
the property, or 0. It has at most 64 places and 8 for each such name, and must reach at least half of the names. An
object has it only while it inherits from `Object.prototype` or nothing, and all its properties so named are plain data.
`Dictionary::add` and `erase` keep it, and a change of an attribute or of the prototype drops it. A store of a number that is not
there adds the property to both at once (`Dictionary::addInt`), and `ints` grows from what it has (`gainInt`). The runtime asks
`JSObject::intSlot` first. The graph tier reads and writes the slot in place (`LdDict`, `LdInt`, `StInt`). Where
`Object.prototype` has no number for a name (`VM::holeStoreCell`), it takes a number that is not there for undefined.
`n in o` is the same read with a hole for what is not there (`LdInt` with 2 in `aux`, `scriptVmJitHasIndex`).
The names of larger numbers, which an object keyed by hashes has, are kept for the last 1,024 of them (`VM::numberNames`).
`Object.keys`, `Object.values`, `Object.entries` and `ownKeys` read `ints` where it has every property of the object (`JSObject::numbered`): it is in the
order of the numbers already.

A site that sees more shapes than that is marked megamorphic (`InlineCache::flags`) and reads through one table for the VM
(4,096 entries, `VM::kMegaBits`), keyed by shape and name. An entry says where the value is: a slot of the object, a slot of
an object it inherits from, or nowhere. It also answers for an inherited getter that returns one field or one constant
(`plainGetter`): `MegaEntry::getter` marks it, because the answer is not the same for another receiver
(`Reflect.get(o, k, receiver)`, `megaByGetter`). An entry with a validity cell holds while the cell is valid. A new getter
on a prototype ends the validity of its chain. The cell keeps a list of its entries (`VM::megaLink`), and its end clears them
(`VM::endValidity`), so a read that hits asks no cell.
Compiled code reads the first part of the table only (`MegaPlace`, 16 bytes an entry). `tag` has the shape and 32 bits of the
name's address, and the other bits of the address are in the place of the entry: one comparison tells both. `where` says
where the value is: an offset in the object, an offset in its slots out of line, or an address (a slot of a prototype, or the
value in the entry). A hit takes 13 to 17 instructions, which the graph tier has in place.
The table learns a read that needs a validity cell when it misses for the second time (`MegaEntry::missed`): the shapes of a
class made for one object are read once and get no entry. The first miss is answered by a lookup (`megaReadPlain`). A data
property of the object itself needs no cell, and is learned at once. A read that the table cannot hold is not tried again
until another read has missed in its place. Stores are learned at the second miss too (`MegaStore::missed`).
Where other accessors are is kept apart (`VM::accessors`, `accessorOf`): for `Reflect.get`, `Reflect.has`, and the getters that
a marked site calls. When all objects at a site have the same getter, optimized code runs it in place, also for several shapes
(`getterAt`, `JNotGetter`), also in a function that itself runs in place. `super()` that reaches a constructor with nothing to do gives `this` with no call
(`doesNothing`, `VM::emptySupers`). In the graph tier, `super(n)` of a class of arrays makes the array in place, with the
shape of the class (`superCall`). Classes with no constructor of their own can be between the two. `new` of a function in script
that is not taken in makes `this` in place and calls the code directly (`GraphLower::construct`). A call of
`Reflect.get` that a getter in script answers, or of `f.apply(that, list)`, becomes the call of that function: the runtime puts
it into the window of the native (`scriptVmJitCallThrough`), and compiled code enters it with no C++ frame below it.
In the graph tier, `f.apply(that, list)` with up to 14 elements goes to `Site::CallApply`, which does the same with no call of the
runtime. It is made only for a call whose profile has seen an `apply` already (`noteApplied`).
In optimized code, a read (`LdPoly`) or a store (`StPoly`) of more shapes than its cases goes on in the tables. A marked site
goes to the table at once (`kFMega`). `o[k]` under names uses the same nodes, with the key from a register.
Stores one after another that give an object new names are one step (`megaPutRun`).
`Reflect.get(o, k)` is such a read too (`kReflects`). It takes no answer that a getter gave for the object itself, and it leaves
the code where a getter answers. Where a function is copied for calls in place, `mergeInline` puts `ReflectRead` before such a call:
it gives a hole where a getter answers, and the call follows only then. A name read on numbers, strings and truth values goes
to the table with the object they inherit from (`kAnyValue`).
Of index names and `length`, the table learns only that a plain object with slots in place lacks them. An object that has elements
has no slots in place. A store of `length` to a plain object is one of a name like others to the table of stores. A String object that does not inherit from `String.prototype` directly is a dictionary, so that no plain
object has its shape. For names that the table does not hold, `hasOwnProperty` of a plain object asks `VM::ownNames`, by shape
and name. `Reflect.get`, `Reflect.has` and `a[name]` of an array by one digit or `length` use a shared routine
(`GraphStubs::named`).
Every other `LdPoly` never answers for elements or the length of an array, because it does not say that it reads them. Sites that see
arrays and other objects under names call `graphReadKeyed`, which the optimizer does not move. When the names there are symbols,
they ask the table first (`kArrays`).
A store site is marked in the same way and stores through a table of its own (`VM::megaStores`): a write to an own slot, or
an add with the shape after it and the validity cell of the chain. Compiled code calls one routine for it (`storeStub`),
which leaves the last count of an old value to the runtime. A constructor that many classes extend is such a site.

An object has room in its cell for an odd number of slots, from 3 to 61 (`slotsFor`, `kMostInPlace`): a cell is a multiple of 16 bytes,
and 61 slots take 512. The first eight objects of a class are made with 25 slots, or as many as the code of its constructors and
fields names, in a tree of shapes of their own, which shows how many slots
the class takes (`VM::newThis`, `settleSlots`). The first shape of the prototype knows the root for that number (`Shape::auxIds`), and the
baseline code of `new` makes an object of any of these sizes (`allocForHint`). When 128 objects have outgrown that number, the next objects get more, in a new
tree (`JSObject::wantsRoom`). One object is not enough for that: a program may make a pool of objects before it fills them, and
two trees for one class cost each site that reads them. A class or function made again from the same code takes the slots of the one
made first (`VM::slotsOfKin`, `CodeHead::kin`) and has no such tree. A class made again also gives its constructor the shape
with `length`, `name` and `prototype` at once (`makeClass`, `CodeBlock::classShape`). `NewClass`, `DefMethod`, `DefGetter` and
`DefSetter` have helpers of their own for compiled code. A method keeps its home object only when its code reads it (`usesHome`).
Up to 4,096 blocks of shapes that are gone are kept for the next shapes (`VM::ShapeBlocks`).

`o[k]` with a key that is no index has an element cache of four ways (`ElemCache`): key, shape, slot, holder, validity
cell, and whether the slot is an accessor. A getter entry calls the getter (`jitGetElem` through `VM::callHook`).

An object literal has room in its cell for the names that the code after it gives it too (`const o = {}; o.a = 1;`), up to 61,
or 7 behind a branch (`roomForLater`, when the bytecode is complete).

A literal `InitProp` (`{a: 1, b: 2}`) in baseline code whose cache was empty at compile time reads the cache when it runs
(shape before, slot index and shape after), for inline slots. A field of a class, which is an `InitProp` too, goes by
`VM::megaStores` in the graph tier where it meets many shapes. A field needs an object that is extensible: a base constructor may
give back another one than the `new` made.

## Strings

- UTF-16 cells: flat, rope, slice or an appendable buffer. Strings of up to 32 units that `ContextImpl::str` makes are
  interned. A string used as a property name is made an atom then (`toPropertyKey`). So is each string literal, of any
  length: equal literals are one cell (`Compiler::loadString`).
- A string kept as bytes (`StringCell::kLatin1`): a host makes one with `Context::strFill8` for a text of 1,024
  characters or more that are all below 256 (base64, hex, ASCII). It takes one byte a character. Its length, the
  host's `Value::latin1` and `Value::toString` read the bytes. The first read of its UTF-16 units
  (`StringCell::text`: any string operation of a program) widens it once into a buffer of units and frees the bytes;
  it is a flattened string from then on. Compiled code that reads characters in place (`stringChars`) sends it to the
  slow path, which widens it. No engine operation makes such a string, so a program that uses none sees no change.
- `String.prototype.repeat` writes the result once into its own cell (the text, then what is written so far again).
- `String(i)` of an integer in [0, 65536) gives the existing atom of that index, when one exists.
- A sum of strings in one expression (`concatAll`) of 33 to 255 units is a rope that has all its parts (`StringCell::parts`).
  The first look at the characters of such a rope tells the place that made it (`VM::noteSite`), which copies from then on.
  Compiled code makes such a rope of 2 to 5 strings in a routine that all sites share (`ropeStubs`).
- `localeCompare` asks ICU only where the first unit that differs does not settle the order (`compareLetters`). The
  optimized code compares in a routine of its own (`TextStubs::locale`), which gives up at the same places.
- In optimized code, two strings of the same length are compared for `===` by a routine that all sites share
  (`GraphStubs::texts`). `text[i] === "x"` compares the units and makes no string.
- `s += t` on a local that only strings reach appends in place (`Append`, `Unshare`; "Registers of frames", rule 5).
- `s += a + b + c` with a string among the pieces is one instruction (`AppendAll`): it writes the pieces at the end of
  `s`, and makes no string of them first. A piece of `kLinkedLength` units or more is not copied, nor is an `s` as long that
  came from elsewhere: `s` becomes a rope that has `kSole`, and what comes next goes to the end of its last piece
  (`roomAtEnd`, `TextStubs::append` and `appendAll`, with cells of the same sizes). So text that is built in levels, as
  markup is, is copied once. The same is so for the start of a buffer in which another string has gone on: a copy would
  be made at each append to it. A chain of `+` keeps its numbers as numbers until the text is written
  (`ToConcat`, `concatAll`), from the value before its first literal on. `s = s + '<' + x` is an `AppendAll` too
  (`Compiler::growsAt`).
- An atom cannot be appended in place, so a change that interns more strings must leave out strings that will grow.
- `sort` with a comparison is a merge sort of the runs that are there (`mergeSort`: powersort, with galloping). The
  comparison is called through `VM::callRepeated`, which keeps what its checks found. A comparison that is only
  `a - b` or `b - a` is not called; many numbers are then sorted by their digits (`sortWords`), as typed arrays are.
- A comparison that only compares one part of each side (`a.x - b.x`, `a.name < b.name ? -1 : 1`), or a second one when
  the first are the same, is not called either (`sort_keys.cpp`). Its bytecode is run on imagined pairs, one for each
  order of the parts, and the sort compares the parts, read once. An item without that part as a plain property of its
  own makes the sort call it. What the last such comparison does is kept (`VM::comparison`), so a sort of few items by
  the same one again does not run its bytecode again.
- When a comparison must be called for more than `kScriptSort` elements, and the program has sorted enough before
  (`worthScript`), `mergeInScript` runs the same merge sort in JavaScript. It asks for the same comparisons in the same
  order, so an array sorts the same way before and after. The first
  comparison of the program that comes there keeps this sort (`VM::mergedCompare`), as it then runs in place (`mergeOnce`):
  1,000 strings by `localeCompare` take 17 ns an element, not 30. The others are called by the sort in C++: with a call for
  each comparison, the sort in JavaScript was 6% to 11% slower.

## BigInts

A BigInt keeps its limbs in its cell. Where an operator has met BigInts (`kProfBig` in `CodeBlock::prof`), compiled code
calls an entry of the runtime for that operator (`bigEntry`) with the two values and the address of the result's register. The
entry runs nothing, throws nothing and collects nothing: for another type, a large value or a collection that is due it answers 0, and `jitArith` does the
operation. Comparisons look at the sign, the number of limbs and the top limb in line (`bigOrder`, `bigEqual`).

A program that computes in a field takes remainders by the same few moduli. The second time a modulus is met, `BigModuli`
keeps what makes the next remainders quick:

- `NearPower`: 2^(64 n) is less than 2^64 more than a multiple of the modulus: the upper limbs are multiplied by the difference.
- `Fold`, for 2 to 10 limbs: the remainders of 2^(64 (n + i)) are kept, and each upper limb is multiplied by its own. The
  products of a row stay in registers, and the last two quotients are estimated from the first 64 bits.
- `Reciprocal`, for 11 to 32 limbs: Barrett's method with the upper half and the lower half of a product.
- One limb: the reciprocal of the divisor (`BigModuli::One`).

## Regular expressions

- Programs come from the shared regular-expression compiler (`ecmascript::regex::Program`); `regex::exec` runs them by backtracking.
- A program that has run hot gets a native matcher (`regexp_jit.cpp`): after `kHot` runs and one more for every two of its
  instructions, a long input counting as more runs (`kFar`). C++ calls it directly (`NativeMatcher::run`), in the frame
  that the `Matcher` keeps between matches (`NativeFrame`). On arm64 it uses only registers that a call does not keep, so
  it saves nothing on entry.
- The Splits that follow each other are one chain (`Chain`): a table by the next unit has a bit for each way that can
  begin with it. Ways of code points with one lead surrogate have a table by the trail. The matcher goes to the first way
  and keeps a choice only when a later way can begin too. A greedy loop followed by what its own units cannot begin keeps
  no choice.
- `planClean` finds places reached with only the first entry on the stack. A write to a register there has no undo entry,
  and a failure there goes on at the next start position.
- When every match has the same text at a known distance from its start, the search looks for the whole text
  (`textAhead`, `findUnits`), and the matcher runs only where the text is.
- A search that can match only where it starts tests the first unit before it calls the matcher (`Program::refuses`).
  The graph tier does this test in line for `exec` and `test` (`GraphEmit::refuses`, `RegExpPlaces`).
- The graph tier calls `exec`, `match`, and `replace` with a text, as C functions that run no script (`WholeCall`,
  `regexpCallOf`). Such a function answers 0 for any other call, and the instruction then runs in baseline code.
- The RegExps that `new RegExp` makes of the same pattern and flags share what a literal's share (`VM::madeRegExps`), for
  the 64 patterns given last.
- A literal whose site has its one RegExp (below) is a constant in the graph tier (`literalRegExp`, `regexpOfSite`). The code
  then rests on `RegExp.prototype` as made, and a call looks only at the text (`refusesSite`).
- The groups that `RegExp.$1` and its kin report are found when a program reads them (`settleLegacy`). A match notes only the
  RegExp, the text and where it began to look.
- A program knows two-unit pieces that each match has (`NeededPairs`, `findNeeded`). When many RegExps are tried on one text, the
  pairs of units in the text are read once (`TextPairs`, `VM::tried`). A RegExp whose pieces are not there is not run
  (`textLacks`).
- The array of a match has its first four properties in its own cell (`matchArrayPlain`, `SlotsHeader::pad` 2). More of them, or
  a `Rare`, get storage of their own (`growSlots`, `leafRareOf`). This made js-tokens 4% faster, and it needs no more memory.
- A short text that a match cuts out is an atom only when it was cut out a little while ago too (`textOnce`). Until then it
  is a string of its own.
- When every match begins with a unit of a set, or at the start or the end of the input (`^\s+|\s+$`), the search goes
  from one such place to the next (`Program::edges`, `edgeSet`).
- `s.replace(re, text)` with no `$` in the text makes no match object (`replaceMade`), while the RegExp is as it was made.
- `VM::replaceHits` keeps what such calls gave, by the two strings and the number of the pattern (`RegExpText::id`), which all
  RegExps of one literal have. The first call from optimized code makes the table. A collection takes out the entries with a
  cell that goes. A result that was asked for again since the last collection stays for one more. Texts of 256 units and more
  have half of the table for themselves.
- A lookaround whose inside only tests runs in place, with a position register of its own (`peekEnd`).
- With `SCRIPT_JIT_ENV_OVERRIDE`, `SCRIPT_VM_REGEXDUMP=<dir>` writes the code of each matcher to a file.
- Start search: the first unit by a SIMD scan; without one, a unit that every match has at a fixed distance from its
  start is looked for first.
- Each regular-expression literal site keeps its compiled program in a table of 512 entries (`VM::regexpLiterals`), in its own place
  or in one of the seven next to it. With one place for each, which two of regexp-octane's literals shared one went by their
  addresses: in half of the runs, later iterations took 12% longer, because `VM::replaceHits` goes by the literal. A literal
  `RegExp` that the program did not change reads its `lastIndex` by its shape (`VM::regexpLiteralShape`).
- A literal without `g` and `y` that is only the receiver of `test` or `exec` (`/^b/.test(s)`) is one object for its site
  (`Op::SharedRegExp`, `sharedRegExpLiteral`), while `RegExp.prototype` has its original methods. Such a call neither changes
  the object nor hands it to the program. `regexpTest` lets go of all shared objects before a replaced `exec` gets one as
  `this`, so the program sees such an object once only.

## Realms

A context starts with one realm and can have 255 more (`Context::createRealm`). Each realm has a global object and
built-in objects of its own. All realms share the heap, the shapes, the stack and the job queue, so an object of one
realm is an ordinary object in every other.

- The VM holds the state of the realm that runs: `RealmState`, a base of `VM`. This is the global object, the
  built-in prototypes, and what the VM has learned about them. Code reads this state from the VM, so a context with
  one realm runs the same instructions as it did before there were realms.
- The state of each other realm waits in `VM::realms_`. `VM::enterRealm` changes the two over.
- A function has the number of its realm in the top 8 bits of `JSFunction::flags`, next to the native bit. Compiled
  code of the first realm tests both with one instruction. A function of another realm goes through
  `VM::callAcross`: it enters the realm, makes the call and comes back. A generator goes on in its realm likewise.
- Code blocks, inline caches and compiled code belong to one realm. The optimizing tiers take no function of another
  realm for a callee, and the call profile records none. A program (`Assembly`) runs in one realm only.
- `globalEpoch` is one counter for all realms: a change of a watched object of any realm moves it. The code that leaves is
  the code that rests on the object (`Tier2Code::rests`).
- A write to the global object of a realm that does not run goes through the runtime (`VM::protoWritten`), which
  keeps that realm's record of its slots (`globalWatch`).
- A new target of another realm with no `prototype` gives the object the prototype of its own realm
  (`VM::protoInRealmOf`: the built-in prototypes have the same place in every realm).
- `Context::releaseRealm` lets go of the state once nothing runs in the realm. A call of a function of that realm
  then throws a TypeError. The number is used again when no function of the realm is left (`VM::freeRealmNumber`).

`new ShadowRealm` makes a realm in the same way (`builtins_shadowrealm.cpp`). A wrapped function is a native function of
the realm of its caller that keeps its target; it wraps the arguments in the realm of the target and the result in
its own.

- Nothing lets go of a shadow realm by name, so the VM does (`VM::releaseIdleShadowRealms`, when a realm is made and
  after the jobs have run). Each ShadowRealm object and each wrapped function is a hold of its target's realm, counted
  by the realm of the holder (`RealmSlot::heldBy`). A shadow realm lives when it runs, when a job of its own waits
  (`MicroJob::realm`, `RealmSlot::jobs`), or when a realm that lives holds it. Two shadow realms that hold only each
  other both go.
- The objects of a realm that was let go of are cycles: a cycle collection frees them, and then the number is free.
  `new ShadowRealm` runs a collection when no number is free.
- A hold has the stamp of its realm (`RealmSlot::stamp`): the end of a hold of an earlier realm of the same number
  changes nothing.

What it costs, on arm64: a realm takes about 0.5 MB and 0.13 ms to make (a context takes about 4.4 MB). A call into
another realm takes about 140 ns. A context with one realm pays nothing: `bench/micro` gives a geometric mean of
1.00 against the build before realms, and an empty context takes the same memory.

## Rules the code keeps

- A test for a repair must fail without the repair. Run it on the engine from before, in the modes of `tests/vm/snippets_jit.inc`.
- A new way in the graph tier that takes a property, a prototype or a method for given must rest on it (`VM::restOn`,
  `VM::watchMethod`). Its test changes that object after the code is hot.
- A collection clears the registers past `stackTop`. Code that allocates while arguments sit past the caller's registers (a rest
  array of a bound call, `scriptVmJitCaptureArgs`) moves `stackTop` over them first.
- The window of a call that `unwrapBound` may shift starts at the callee's own register: the target goes there.
- `Shape::keyBits` is a filter. It can say that a name is not there, and never that it is there.
- Tracing, not counts ("Memory in the core and in compiled code"). A cell of the core has a 16-byte header, with the count
  of its holders outside the heap at offset 8. Byte 7 has its high bit set, which is how the public API tells the
  families apart.
- A cell is at most 8 KiB (larger storage is out of line), so its block, and from there the context, is a mask away.
- The collector's own vectors come from the payload pool, so a steady-state workload makes no call to the general allocator
  (`core.steady_state`).
- Storage out of line of more than 8 KiB (array elements, typed-array bytes, long strings) comes from the payload pool (`payloadPool`,
  libmem `SizeClassPool`). A block of 2 MiB or more asks the kernel for transparent huge pages (`hugeLargeBytes`): its
  first writes take one page fault for each 2 MiB, and it can hold up to 2 MiB resident past what was written. A freed
  block stays mapped for the next one of its size (64 MiB of them at most), and its pages go back after 250 ms. A
  limit on the size of a block kept so (`retainBlockMaxBytes`, 8 MiB) was tried and taken out: json-stringify-inspector
  makes and frees larger strings in every iteration, and ran 10% slower.
- A proxy is an object in dictionary mode whose class is `Proxy` (or a function, for a callable target): no inline cache
  can match it, so every read and write of one reaches its traps. A proxy that is no function is a cell of 48 bytes
  with its target and handler in it (`JSProxy`); until it has a property of its own it shares an empty `Rare` with the others. The caches also refuse a prototype chain with a proxy in it.
- Cells are below 2^47. The first heap of the process asks libcore (`sys::vmSetAddressCeiling`) to map below that limit
  (LC-1), from a window the kernel's own placement leaves alone, so it holds on aarch64 Linux too. If the window is full
  the kernel chooses and a cell above the limit aborts with a message.
- Property instructions carry their inline cache in the word after them: own property, prototype property (with a validity
  cell that any change to the chain clears), add-a-property (shape before and after), global.

## What runs

Everything the JavaScript, TypeScript, Python and Lua suites ask of it: classes
(fields, private names, static blocks, accessors, `super`), generators, async functions and generators (including `yield*` in
both), `for await`, destructuring, spread and rest, tagged templates, regular expressions (named groups, lookbehind, `d`, `v`),
BigInt, Symbol, Map/Set/WeakMap/WeakSet/WeakRef/FinalizationRegistry, Promise (the host drains the queue with
`Context::runJobs`), Proxy and Reflect, typed arrays (resizable buffers, `Float16Array`), DataView, Atomics, SharedArrayBuffer,
Date, JSON, iterator helpers, `eval` and `new Function` when the host allows run-time code (the program of a text that `new Function`
gets again is kept, with its compiled code: `VM::keptFunctions`), Annex B (function-in-block
hoisting, `__proto__`, `__defineGetter__` and kin, the legacy RegExp statics).

Direct `eval`: a sloppy function that has one gets a hidden object (`%evalenv#N`, made at entry, held in a box so closures
and nested `eval` reach it); the `var`s and functions its `eval` code declares go there, and a name that nothing declares is
looked up on those objects (innermost first) before the global object. Global code's `eval` declares on the global object
with configurable properties; global code's own `var`s and functions are not configurable. A name that is declared somewhere
(a local, an outer function's variable) is always that variable: an `eval` `var` that shadows an outer function's variable
from inside a nested function is not seen by name lookups that were resolved statically.

The host API (`Value`, `Context`, `Object`, `call`, `construct`, wrappers, `declare`, the cycle collector, `Interrupted`,
`StackOverflow`, memory limits) works on it; `javascript.*`, `typescript.*`, `python.*`, `lua.*`, `core.*` and `vm.*` pass.

Generators keep their registers in a copy and resume through a nested `run`; an async function is a generator that a promise
drives; a generator's `return(v)` throws a marker (a box of `v`) that `finally` blocks see and `catch` blocks do not. A loop
that ends early closes a generator as made with no frame when no `finally` is around its stop: `closeGenerator` ends it, and
closes the iterator of the one `for...of` around the stop.

## test262

`tools/run_test262.py`: 48,974 of 48,974 pass on arm64 (test262 at `e4a5a93b`, the default folders `test/built-ins`,
`test/language` and `test/annexB`; macOS, 2026-12-18). Two things of realms were the last: the error of a derived
constructor that returns no object, or that did not call `super()`, is of the realm that called `new`
(`VM::throwDerivedReturn`: `callAcross` records the frame it enters and the realm it came from), and a RegExp records
the realm that made it, so `RegExp.prototype.compile` of another realm refuses it.

`test/intl402`: 3,394 of 3,421 pass, with ICU 74 on Linux and with ICU 79 on macOS. Of the 27 that fail on Linux, 10 need the `Intl` prototype of a second realm
(a new target of another realm with no `prototype`), 8 need the data of
the Chinese calendar that `Temporal` reads, and 6 need locale data that ICU 74 has not (the `gara` digits, the time
zone alias `est`, the default numbering system of `ar`, the compact form of `en-IN`, the eras of `islamic-civil`).
The canonical form of a language tag follows UTS 35 Annex C with the alias data of ICU.

`test/staging`: 1,466 of 1,487 pass. Of the 21 that fail, 12 are the `caller` and
`arguments` properties of a function (tests of SpiderMonkey, which has them; two of them want `null` where the main
folders accept `undefined`), and the others are tests of
SpiderMonkey for behavior that the language does not ask for or that a test of the main folders contradicts, and the
limits that `docs/languages/javascript.md` lists.

`tools/hot_test262.py` runs each test 30 times in one realm, compiled at once, and compares the ends with the interpreter's. It
takes 9 minutes on 14 cores. Run it after each change to an optimizing tier, also with `GRAPH_MAX=0` (the SSA tier) and with
`T1=1 T2=3`. Its first runs, on 2026-12-28, found nine faults that the fuzzers and the suites had missed: two crashes, an
array made with a wrong length, `x++` of a text, a key made twice, and others. These differences stay: 34 `tco`
tests (compiled code makes no tail calls), and `reduceRight/15.4.4.22-9-9` of `Array`.

The runner passes `--test262` to the tool, which makes `$262` (`evalScript`, `detachArrayBuffer`, `gc`, `agent`) and
turns `Context::Options::redeclare` off. For a test that names `IsHTMLDDA` it also passes `--htmldda`: the tool then
makes `$262.IsHTMLDDA` (`Context::newHtmlDDA`) in a context with `Context::Options::htmlDDA`, which makes no native
code. No other test runs that way. A realm that `new ShadowRealm` makes gets the tool's module loader and nothing
else (`Context::setShadowRealmHandler`).

## Speed against JavaScriptCore

State on 2026-12-29 (`2c4cbc4c`), Linux arm64 (Cortex-X925, three free cores, two programs at a time), against the JavaScriptCore in Bun 1.5.0. The programs are
the 48 JavaScript programs of JetStream 3 that run in a plain shell, with the number of iterations that JetStream gives them.
Each program ran five times in each engine, in turn, and the medians count. A figure is libscript's time over JSC's time: below 1.00
libscript is faster.

- *First* is the first iteration.
- *Late* is the median of the last quarter of the iterations.
- *Mean* is the mean of all iterations after the first.
- *Worst four* is the mean of the four slowest iterations after the first.
- *Score* is the geometric mean of first, mean and worst four, as JetStream computes it.

| | Score | First | Mean | Worst four | Late | Peak memory |
|---|--:|--:|--:|--:|--:|--:|
| Geometric mean of 48 | 0.80 | 0.88 | 0.81 | 0.70 | 0.85 | 1.08 |
| Programs behind JSC | 3 | 15 | 2 | 3 | 6 | 27 |

JetStream's WSL is not in the table: its first iteration takes 0.86 times that of JSC, a later one 0.88 times. The figures of one program move by about 5% between runs of the same binary, and by up
to 10% in the first iteration.

| Program | Score | First | Mean | Worst four | Late | Late, ms | Peak, MiB |
|---|--:|--:|--:|--:|--:|--:|--:|
| proxy-mobx | 1.05 | 0.88 | 1.06 | 1.24 | 1.00 | 1.00 | 64 |
| octane-code-load | 1.04 | 1.15 | 0.90 | 1.09 | 0.94 | 1.86 | 139 |
| FlightPlanner | 1.03 | 1.48 | 0.94 | 0.78 | 0.93 | 1.20 | 362 |
| Box2D | 0.98 | 1.07 | 0.93 | 0.94 | 0.99 | 2.23 | 55 |
| mandreel | 0.97 | 1.01 | 1.02 | 0.88 | 1.05 | 13.14 | 135 |
| proxy-vue | 0.97 | 0.90 | 0.88 | 1.14 | 0.86 | 1.39 | 67 |
| Air | 0.94 | 1.03 | 0.87 | 0.92 | 0.98 | 1.33 | 78 |
| ai-astar | 0.93 | 1.02 | 0.93 | 0.86 | 0.95 | 2.41 | 143 |
| Sunspider | 0.93 | 1.10 | 0.85 | 0.87 | 0.80 | 5.41 | 58 |
| cdjs | 0.93 | 0.94 | 0.89 | 0.97 | 0.94 | 7.70 | 62 |
| pdfjs | 0.93 | 1.23 | 0.84 | 0.78 | 0.91 | 6.51 | 186 |
| gbemu | 0.92 | 1.03 | 0.89 | 0.86 | 0.93 | 6.01 | 89 |
| bigint-noble-ed25519 | 0.92 | 1.01 | 0.90 | 0.86 | 0.89 | 13.49 | 107 |
| threejs | 0.90 | 0.93 | 0.82 | 0.96 | 0.82 | 13.29 | 298 |
| validatorjs | 0.90 | 0.84 | 0.90 | 0.95 | 0.84 | 2.54 | 90 |
| doxbee-promise | 0.89 | 0.95 | 0.86 | 0.86 | 0.73 | 4.00 | 112 |
| crypto | 0.89 | 0.93 | 0.97 | 0.77 | 1.01 | 1.13 | 36 |
| json-stringify-inspector | 0.88 | 1.01 | 0.99 | 0.69 | 1.17 | 1.58 | 185 |
| UniPoker | 0.87 | 1.08 | 0.88 | 0.70 | 0.90 | 2.44 | 39 |
| ML | 0.86 | 0.77 | 0.93 | 0.90 | 0.89 | 16.39 | 63 |
| bigint-noble-secp256k1 | 0.85 | 0.94 | 0.81 | 0.82 | 0.80 | 10.16 | 107 |
| OfflineAssembler | 0.85 | 0.98 | 0.70 | 0.90 | 0.69 | 4.72 | 123 |
| hash-map | 0.84 | 0.92 | 0.86 | 0.75 | 0.85 | 2.12 | 100 |
| richards | 0.84 | 0.80 | 0.86 | 0.85 | 0.85 | 1.84 | 34 |
| bigint-bigdenary | 0.83 | 0.88 | 0.83 | 0.77 | 0.83 | 5.67 | 52 |
| navier-stokes | 0.82 | 0.81 | 0.99 | 0.68 | 1.01 | 2.56 | 24 |
| bigint-paillier | 0.81 | 0.82 | 0.78 | 0.83 | 0.77 | 101.72 | 62 |
| gaussian-blur | 0.81 | 0.63 | 0.99 | 0.85 | 1.00 | 3.50 | 39 |
| delta-blue | 0.81 | 1.05 | 0.70 | 0.72 | 0.73 | 1.00 | 40 |
| json-parse-inspector | 0.80 | 0.68 | 0.99 | 0.75 | 1.00 | 2.68 | 186 |
| regexp-octane | 0.79 | 0.95 | 0.77 | 0.68 | 0.75 | 3.19 | 76 |
| doxbee-async | 0.79 | 0.83 | 0.83 | 0.71 | 0.86 | 1.88 | 63 |
| typescript-octane | 0.78 | 0.93 | 0.72 | 0.70 | 0.74 | 59.69 | 739 |
| earley-boyer | 0.77 | 0.79 | 0.75 | 0.78 | 0.71 | 2.01 | 98 |
| Basic | 0.76 | 0.87 | 0.72 | 0.70 | 0.69 | 1.20 | 60 |
| splay | 0.75 | 1.12 | 0.88 | 0.43 | 1.38 | 6.44 | 258 |
| bigint-noble-bls12-381 | 0.74 | 0.86 | 0.71 | 0.67 | 0.70 | 125.20 | 115 |
| stanford-crypto-aes | 0.74 | 0.59 | 0.91 | 0.74 | 0.81 | 4.20 | 66 |
| sync-fs | 0.72 | 0.70 | 0.80 | 0.68 | 0.85 | 3.30 | 99 |
| js-tokens | 0.71 | 0.65 | 0.92 | 0.60 | 0.96 | 4.00 | 53 |
| raytrace-public-class-fields | 0.65 | 0.79 | 0.84 | 0.42 | 0.91 | 2.63 | 53 |
| raytrace | 0.65 | 0.79 | 0.83 | 0.42 | 0.91 | 2.54 | 55 |
| raytrace-private-class-fields | 0.65 | 0.85 | 0.87 | 0.37 | 1.01 | 2.96 | 56 |
| async-fs | 0.55 | 0.57 | 0.49 | 0.59 | 0.48 | 2.46 | 66 |
| lazy-collections | 0.54 | 0.47 | 0.71 | 0.46 | 0.73 | 3.58 | 37 |
| intl | 0.48 | 1.01 | 0.32 | 0.35 | 0.30 | 3.25 | 50 |
| stanford-crypto-pbkdf2 | 0.45 | 0.82 | 0.63 | 0.18 | 0.89 | 1.77 | 46 |
| stanford-crypto-sha256 | 0.41 | 0.86 | 0.28 | 0.29 | 0.74 | 1.61 | 37 |

### Where the time goes

1. First iterations: about a fifth of the time is compiling on the main thread (bytecode, baseline code, and the graph
   tier's front). The machine code of the graph tier is made on helper threads.
2. Later iterations: most programs spend 80% or more in code of the graph tier. Programs that use proxies, `Map`, short
   strings and `Function.prototype.bind` spend a third to a half in the runtime, over many functions of 1% to 4% each.
3. Slowest iterations: a full collection, or a function that leaves its optimized code and is compiled again. A guess that
   fails costs about 1 ms for each place, once.
4. A program that is behind in later iterations runs more instructions than in JSC in most cases. Exceptions are long chains
   of floating-point operations (Box2D, navier-stokes), where the latency of the chain sets the time in both engines.

### What held across the work

1. Measure the premise before building. Several designs failed on a counter or a bound: a traced old generation
   (marking cost more than freeing), Latin-1 strings, allocation removal for raytrace (the time was an FP stall), double
   fields without boxes (doubles are NaN-boxed already, as in JSC).
2. Count instructions to tell work from placement. A change of 1-4% on a workload that the change cannot touch is
   often placement: `perf stat -e instructions:u,cycles:u` shows the same instructions and more cycles.
3. Generic library paths in hot code paid well when replaced: `__udivti3`, `typeid ==`, `u16string_view ==`, names
   interned from C strings, function-local static guards.
4. Caches keyed by ids that are never used twice (shape ids carry a generation) need no counts. Caches keyed by cell
   addresses hold counts, or only steer a policy whose wrong answer is still correct.
5. Prefetching never helped in this allocator: reusing the slot freed last, still in cache, wins.
6. Heuristics that depend on timing make results fragile. proxy-mobx moved 7-8% with when a compile landed relative to
   a closure's creation (fixed by invalidating only the code that assumed one function per code).
7. JSC's own later times move 1-15% between runs on some workloads (richards, js-tokens, splay). Compare inside one run.

`tools/perf/README.md` has the method: builds, the gate, A/B timing, profiles.

## Known limits

- Tier 1 (the baseline compiler) compiles a function after 200 calls; the optimizing tier (the graph tier on arm64, the SSA tier
  and tier 2 for what it refuses, and on x86-64) takes over after 2,000 more calls or loop iterations (`SCRIPT_VM_TIER1`, `SCRIPT_VM_TIER2` override in
  builds with `SCRIPT_JIT_ENV_OVERRIDE`; 0 turns a tier off). Tier 1 and tier 2 run on x86-64 and on arm64 (Linux).
- Speed: see "Speed against JavaScriptCore" above.
- x86-64 runs every tier arm64 does. Its code is not patched: the SSA tier checks the epoch where
  arm64 has a place to write a jump over, and checks the host's interrupt flag on back edges and calls. What arm64's SSA
  code does in place it does too, on a processor with SSE4.1 (`Asm::fpMath`; any since 2008): `Math.floor`, `ceil`,
  `trunc`, `round` and `abs`, `Math.min` and `Math.max` of two numbers (a NaN and the two zeros as the language has
  them, which `minsd` alone does not), `Math.imul`, the reads and writes of a DataView in both byte orders, and the
  getters of typed arrays, DataViews, ArrayBuffers, Maps and Sets. Its baseline code reads, stores, pushes and pops
  arrays of int32s and of doubles through the code all functions share (`KindStubs`, called through rdx). Measured on
  a Xeon at 2.1 GHz (2026-12-06, ns a call before and now): `Math.max(a, b)` 12.7 and 1.1, `dv.getUint32` 20.5 and
  4.8, `Math.floor` 4.1 and 2.4, `Math.round` 5.7 and 3.1; `bench/micro/array_push.js` 138 ms and 58 ms. It has fewer
  registers for values than arm64 (r8 to r11 in SSA code), and no `fjcvtzs`.
- Calls are counted, not measured in stack: a call deeper than `Options::stackLimit` frames (512 by default) is a
  `RangeError`. Recursion run in place can take one frame for up to three levels.
- Not compiled by tier 1: functions of more than 20,000 instructions.
- A sparse array (see "Sparse arrays") never becomes dense again, and every read and store of it goes the long way.
- A key or a target that only a `WeakMap`, `WeakSet`, `WeakRef` or `FinalizationRegistry` holds goes at the next collection. A
  `WeakRef`'s target stays for the job that made the reference or read it (`VM::keptEpoch`); a registry's callbacks run as a
  job in the queue the host drains.
- A parameter list with a default has no separate environment for the body's `var`s (a closure in a default sees a body
  `var` of the same name).
- Direct `eval` `var`s do not reach a name that was resolved to an outer function's variable (see above); `eval` code does not
  check its `var`s against the lexical bindings between it and the variable scope.
