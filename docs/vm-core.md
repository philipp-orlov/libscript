# The vm core

The execution core for JavaScript, TypeScript, Python and Lua (`src/vm`). This page says what is here and how fast it is.

## Tiers

| Tier | Where | When | What it is |
|---|---|---|---|
| Interpreter | `interp.cpp` | always | computed-goto dispatch over register bytecode; writes the profiles (inline caches, `elemProf`, `callProf`, arithmetic) |
| Baseline (tier 1) | `baseline_x64.cpp` | after 200 calls, or about 1,000 loop rounds | one template per instruction, on the interpreter's frame; generators and async functions too |
| SSA tier | `ssa_build.cpp`, `ssa_emit.inc` | after 2,000 more calls or loop rounds | the default optimizing tier; a value graph with representations and a linear-scan allocator |
| Tier 2 | `opt_analysis.cpp`, `opt_emit.inc` | what the SSA tier refuses or leaves (`ssa::preferTier2`) | templates over int32 and double "webs" in registers |
| Regexp compiler | `regexp_jit.cpp` | arm64 and x86-64 | native matchers for regular expressions |

Two bytecode-level inliners feed the compilers: merge inlining (`merge_inline.cpp`) and recursion in place
(`self_inline.cpp`). A function of a large program is compiled to bytecode at its first call (`CodeBlock::kLazy`, below).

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
| `src/vm/jit/`, `include/script/internal/vm/jit.hpp` | the compilers (x86-64 and arm64, Linux): `asm_x64.hpp` and `asm_a64.hpp` (two macro assemblers with one interface), `code_region.cpp` (dual-mapped code memory), `baseline_x64.cpp` (templates, calls, entry stubs, written once for both), `ssa.hpp`, `ssa_build.cpp`, `ssa_emit.inc` (the SSA tier), `opt_*` (tier 2), `merge_inline.cpp`, `self_inline.cpp` (the inliners), `regexp_jit.cpp` (regular expressions) |
| `src/vm/builtins.cpp`, `builtins_*.cpp` | the built-in objects: Object/Function/Array/String/Number/Math/Error/JSON (`builtins.cpp`), Symbol, iterator families and generator prototypes (`_symbol`), the rest of Object, Reflect, Array/String/Number/Math and BigInt (`_more`), the Array methods that call back (`_array`), Map/Set/Weak\*/WeakRef/FinalizationRegistry (`_collections`), RegExp (`_regexp`: the spec's `exec`/species paths, a fast path for an untouched RegExp, the legacy `RegExp.$1` statics, `RegExp.escape`), Promise with capabilities and the combinators, async functions and generators (`_promise`), Date (`_date`), ArrayBuffer (resizable, shared), typed arrays and DataView (`_typed`, `_typedarray`), Atomics, iterator helpers, Proxy (`_proxy`: callable proxies) |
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
in line (`promiseNew`: the heap's current block, the state's words written as constants) and fulfills a promise that
nothing waits on with a value that is not an object in line. `destroyFrom` frees a promise with no reaction and a
resolve or reject function without the destructor and the size switch. On arm64 (Cortex-X925): `new Promise` 60 to
17 ns, with `r(i)` in the body 89 to 15 ns, `withResolvers` 58 to 31 ns (JSC 13, 13, 11 ns). A stack trace of an error
thrown in such a body has no frame for the executor and the constructor. A loop's fresh binding of a captured variable
(`CopyBox`) is made in line too: a closure made in a loop 22 to 13 ns.

## What a compile costs

Measured on 48 JetStream programs (2026-12-25), as a share of the time of an iteration:

| Compiler | First iteration | Later ones |
| --- | --- | --- |
| Baseline | 13.4% | 1.2% |
| Optimizing | 19.5% | 2.9% |

- **The pages of new code.** The system clears a page at its first touch and maps it twice. This was a quarter of the
  baseline compiler's time. A helper thread touches the pages before the code gets there (`prepareCode`): as much again
  as the region holds, from 64 KiB to 512 KiB. `Options::helperThreads` = 0 turns this off.
- **The assembler's buffer** (`CodeBuffer`) does not fill the bytes that it adds.
- **The graph keeps the effects of each instruction** (`ssa::Graph::eff`).
- **Short lists** (`opt::SmallList`) hold register sets and register lists in place.

Two ways to compile on more threads were simulated:

- **At one stop, helpers also compile the functions that are nearly hot.** Slower: the total rose 1.6% to 2.2%, and
  raytrace-private-class-fields took 50% longer. The profiles of those functions are not complete, so their code is worse.
- **The program goes on while a helper compiles.** With one helper, first iterations took 15% less time, the worst four
  5% less, later ones 1.6% less and the whole run 4% less. The compilers read caches, shapes, prototypes and profiles
  as they emit, and take counts that are not atomic, so this needs a copy of all they read. It is not built.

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
  a shape says whether one of its properties limits an answer (`Shape::pinned`).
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
- Borrowed registers (`planBorrows`): in such a loop, a register set only to elements of arrays the loop does not change,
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
- Recursion that holds what it reads without counts (`planFnBorrows`, `scriptVmBorrowGate`): in a pure function that never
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
register holds; `JSON.parse` follows known shape transitions and reads short decimals without the library, and
`JSON.stringify` keeps the quoted names of a shape while no script runs; a cycle collection that finds little to free
waits until the cells have grown fourfold; `String.fromCharCode`, `Array.prototype.map`/`filter`/`forEach` and short
decimals in `Number.prototype.toString` have fast paths; `MulI` wraps when its result only reaches `ToInt32`.

## The SSA tier

On arm64 the SSA tier (`ssa.hpp`, `ssa_build.cpp`, `ssa_emit.inc`) compiles a hot function first. Tier 2 compiles the functions
it refuses (`with` scopes).

**Generators and async functions.** A `yield` or an `await` writes the frame and goes on in the baseline code at that
instruction (exit kind 3), which makes the stop. The instruction after a stop starts a block of its own (`Block::resume`)
that the baseline code enters: a stub for each stop reads the address from `Tier1Code::resumes`, and goes on in the baseline
code when it is null. A way in reads every value from the frame, so no register, fact or loaded value is kept across a
stop. A stop is a barrier for every loop analysis. A function whose way in would need a register that the stop does not
keep is refused. `Tier1Code::starts` holds the addresses a resumption jumps to. An exit goes to the plain address of its
instruction, so a guard that fails right after a way in cannot come back to the same way in. A merged copy of a generator
does not serve the generators that began before it: each goes on in the block it stopped in (`GenState::resumeCode`).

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
result goes into the promise with its count. Both loops prefetch the cells of
a job a few turns away: when many functions wait at once, those cells have left the caches. In optimized code `p.then(f, r)`, `p.catch(r)` and `Promise.resolve(v)` are one
C call (`ssaPromiseCall`), which answers only while nothing the program changed could be seen (`promisePristine`).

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

**Ownership.** Each frame slot owns one count of what it holds. A value no slot owns is borrowed, and stays valid until an event
(a call, a release, an exit); `ssaSync` gives every live value an owner before one. An exit writes the live values into the frame
and goes on in the baseline code at that instruction.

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

**A callee found hot later is merged later.** The profile of a site names its first four callees. A site that has met more
gives `mergeInline` none to choose, and a callee that comes later was not there to choose. So one call in 4096 that compiled
code makes at a call or a `for...of` step (when `VM::ticks` runs out) goes to `noteHot`. It counts the callee that most of
these calls run. At 12 more than all others, `mergeAgain` makes a new copy of the block with that callee in place, at most
three times. The copy may be made from a copy: `CodeBlock::rootUid` names the first block, and a guard compares it, so
that a guard made for a function takes each copy of it. A block holds the copy made from it (`mergedCopy`), so the
copy outlives closures that are made for one call. `VM::dropCopies` cuts the two at the host level after a full collection:
when no function runs any of them, or when the copy went cold. `filter(fn)(data)` after six other functions and generators:
14.3 -> 7.6 ns per element (Bun 6.0).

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

**`a.pop()` of a cell** takes the cell out in place in a deferred frame: the cell loses the array's count, and at zero it goes
into the zero-count table. The native does it in a counted frame, when the table is full, and for a string that nothing
else holds. A push and a pop of an object took 20.2 ns and take 3.9 ns.

**Direct calls.** A call between functions of SSA code checks the stack (frames, registers, `stackInit`) once, at the
function's entry and at its OSR entries, for the largest window any of its direct calls needs (`limitNeed_`). It does not
check `this` when the value is known to be an object. The tick (the interrupt check) stays at each call: a recursion with
no loop asks the host only there.

In a deferred frame a direct call also passes `this` and the first two arguments in registers (rax, rcx, rdx), beside
their frame slots. The callee's SSA code has a second way in for that (`Tier1Code::argsEntry`): a read of the slot would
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

**A remainder of numbers.** `a % b` whose place has made a double (`n % 0` is NaN), or whose int32 code has left once,
is done in place: the integer remainder for two int32s (the first not below zero, the second above it), else the
remainder of two doubles (in place on arm64, `Asm::modsd`; a call of `remainderOf` on x86-64).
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
prototype: the first of either moves the epoch. A left operand that is a proxy or a function leaves the code.
`F` may be one of the runtime's constructors (`Uint8Array`, `Array`, `Error`, `Map`): their `prototype` is in slot 2 as
well (`Shape::kProtoAt2`). The template's cache (`VM::instanceCache`) takes them too, by the shape's flag where the
function is no constructor of the program; before, each such test called the runtime (about 28 ns, now 4 to 8). A
function made by `bind` (`JSFunction::kBound`) asks what it is bound to, in the runtime.

**A loop entered with a value of another kind.** An entry stub in the middle of a loop (OSR) checks each value against
what the code was made for. One that fails names the register it could not take (`VM::entryBlame`) and calls
`scriptVmOptLoopEntryFail` with the loop's header: the instructions of the loop that write that register (through `Mov`s,
up to four deep) get the kind in their profile (`blameWriters`), and the code is made again. Before, nothing was learned:
an int32 sum through a call that turned into a double stayed with the template for good (9.4 ns a round, now 2.6).
Baseline code notes the kind of a call's result in the profile as the interpreter does. A tier-2 block that was retired
says so (`Tier2Code::retired`), so a block with a merged copy is made again too.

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
`charCodeAt` and `codePointAt` of a rope join it by a call (`scriptVmSsaFlatten`). `+` of two strings calls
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

**Patterns and iterators as plain instructions.** The compiler writes these in steps the optimizer knows:

- `[a, b] = [x, y]` moves the values (`Compiler::bindLiteral`). `JNotArrayIter` before it jumps to the general way when a
  program has changed how arrays iterate.
- `for...of` calls the `next` of a program's iterator itself, as `for await` does: `JNotScriptFn`, `Call`, `CheckObject`,
  then reads of `done` and `value`. The call can run in place. The register of `next` is undefined during these steps, so
  an error there does not close the iterator. A built-in iterator goes the general way (`IterNext`).

**The walk of a Map or a Set** (`bi::tableWalk`): `IterInit` of one that iterates as made makes no iterator. The two registers
hold the table and, as a number, the sequence of the entry given last. The sequences of a table's entries have no gaps until
entries move up over deleted ones, so compiled code finds the next entry by a subtraction and checks its number; past a deleted
entry the runtime searches. A table with gaps gets the iterator, which knows its place. `IterClose` of a walk makes the iterator
only when something gave its prototypes a `return`.

**`Map`, `Set` and the weak ones** (`ssaTableCall`): `get` and `has` with an int32, an object or an atom look in the table in
compiled code. Another key, or an entry whose key could be equal with other bits, goes to `scriptVmSsaTableFind`. `set`, `add`
and `delete` are plain C calls (`scriptVmSsaTablePut`), with the registers kept.

**Numbers.** `x ** 2`, `x ** 0.5` and `Math.clz32` are done in place.

**Switches** (builds with `SCRIPT_JIT_ENV_OVERRIDE`): `SSA_DUMP` (bytecode and graph), `SSA_REPS` (representations),
`SSA_REFUSED`, `SSA_GENERIC` (each instruction compiled through a template, with its cache state), `SSA_SYNCALL`,
`SSA_NOREGS`, `SSA_NOEVICT`, `SSA_NONEW`, `SSA_NOPREFER` (no function left to tier 2), `SSA_PREFER=<mask>` (which rules),
`CALLDBG` (calls that reach `callPrepare`, per site), `WINDBG` (the call windows), `RETDBG` (what a return clears).
`T2EXITS` names the exits of both tiers, with the opcode and, for element exits, the caller.

## Deferred frames

`Context::Options::memory` picks how frames hold values (`VM::deferred`; docs/memory.md has the host's view). A counted frame
owns a count of each value in its registers. A deferred frame owns none. These rules keep a deferred frame sound:

1. Only cells, handles and the runtime's own variables hold counts. A count that reaches zero puts the cell in the zero-count
   table (`zctBase_`..`zctTop_`, marked by `gc == kInZct`; strings, symbols and bigints in `zctOld_`, marked by `inZct`).
2. The live registers hold counts through a shadow (`shadow_`): a copy of the registers as the last scan saw them, each cell
   in it holding one count until the next scan. `scanZct` first brings the shadow up to date (`syncShadow`): a register that
   changed counts its new cell, and its old cell loses the shadow's count (back to the table at zero). Then it frees what is
   still at zero. A deep stack that stays costs one compare a register, not a count a cell. Live registers are those of every
   frame, and those below `stackTop`. The scan writes undefined in the registers above them.
3. A collection brings the shadow up to date first (`rootsBegin`), and the table is empty while it runs.
4. A string with `StringCell::kSole` (rule 8) stays out of the shadow: it is counted for the scan only (`transient_`), so that
   no count stops it being appended to in place. When no frame is left, the shadow lets go of its counts (`scanAtHost`).
   When the shadow cannot grow, the scan counts the registers and takes the counts away again (`countRoots`).
5. A scan starts only in C++: an allocation, a budget, a collection, the return of a call from the host. Compiled code stores
   each live cell in a frame slot before it calls C++.
6. Compiled code owns no counts. It counts what it stores into cells. A value from C++ has lost its count (`handOver`), and
   nothing runs before that value is in a frame slot. A compiled `Ret` returns its result without a count, and `enterTier1`
   takes one for C++.
7. C++ code that puts an owned value in a register uses `setReg` or `setRegister`. Code that copies a value there uses `copyReg`
   or `copyRegister`. Code that hands a register to a native covers it with `stackTop`.
8. A count of 1 does not mean one holder. A string is appended to in place only when it has `StringCell::kSole`: one register
   holds it, and nothing else. The bytecode compiler emits `Append` for `s += t` and `s = s + t`, where `s` is a local that the
   text gives strings (`appendedNames`). It emits `Unshare`, which clears the bit, before each instruction that copies `s`.
   Any other sum into its own left operand grows a buffer that only slices show (`appendShared`).
9. A deferred frame sits on whatever the stack holds. The interpreter makes its registers undefined. Compiled code makes undefined
   those it may read before it writes them (`entryUndefs`). A caller makes undefined the parameters it has no argument for. No
   return and no call clears registers. A stale register never names a cell that is gone: only a scan frees, and it clears what
   is above the frames first. When no frame is left a free is immediate, and `stackInit` goes down to `stackTop`.

Tests run in both modes: `SCRIPT_VM_DEFERRED=0` and `=1` set the mode in a build with `SCRIPT_JIT_ENV_OVERRIDE`.
`SCRIPT_VM_AUDIT=1` checks every count at each scan. `SCRIPT_VM_ZCT=n` sets the table's least limit (0: every allocation scans).

## Young cells

With deferred frames, a new plain object, closure or box can be young (`VM::young`). Most of them die before the next scan. A
young cell is freed without a look at what it holds, and a store into it counts nothing. A cycle of young cells that nothing
holds (a closure and the box of the variable that holds it) goes at the next scan, with no cycle collection. These rules keep
it sound:

1. A young cell has the bit `VM::kYoungGc` in its `gc` word, its allocation site above bit 8, and is in the young list
   (`youngBase_`..`youngTop_`). A young cell is a plain object or a closure without `Rare`, a box, or an array. Compiled
   code makes young cells (`allocObject`, `allocArray`, and the `Closure` and `NewBox` templates through `allocCellHere`),
   as do `scriptVmJitNewThis` and `scriptVmSsaNewObject` for it. The runtime makes old ones.
   A young array is young in its properties only: it counts its elements as any array does (no element store looks at
   the `gc` word), so a scan that finds it dead lets go of its elements (into the zero-count table) and frees its element
   store, and `makeOld` and the mark count only its properties.
2. A young cell holds no count of what its slots hold. Its own count is what old cells, handles and the runtime hold. A count
   of a young cell that reaches zero does nothing: the cell does not go into the zero-count table.
3. A store into a slot of a young object, or into a young box, neither counts the new value nor lets go of the old one. The
   interpreter's caches (`storeSlot`, `storeNewSlot`), its `PutBox` and `PutUpval`, and compiled code (`storeSlotCounted`,
   `storeBoxCounted`, `retainInto`, `ifYoung`) test for this. A young closure holds no count of its boxes. It does hold a
   count of its code, which the scan lets go of when the closure is dead.
4. Any other path makes the object old first (`VM::makeOld`): `findOwn`, `addProperty`, `deleteOwn`, `setAttrs`, `rareOf`,
   and a prototype change. An old cell takes a count of each cell its slots hold. A cell held by nothing then goes into the
   zero-count table.
5. A scan first marks the young cells that a live register holds or that have a count, and what they reach among the young
   (`forEachYoungValue`: properties, a closure's boxes, a box's value). It makes the marked cells old and frees the others
   (`mem::LocalHeap::FreeRun`: one update of a block for a row of dead cells in it). Then it counts the frames' cells and
   frees the table as before.
6. While a young cell exists, no free is immediate: a young cell may hold a cell without a count. A collection and the
   context's end see no young cell (`rootsBegin`, `releaseRoots`). The runtime takes a cell
   for young only while the list holds any (`VM::youngHeader`).
7. The list has room for `VM::kYoungCells` cells. When it is full, compiled code makes old cells (into the zero-count table)
   until the next scan.
8. Between jobs, with no frame, the young cells are collected without a scan of the table (`collectYoungAtHost`): what no
   frame holds is freed at once again. A free that frees what a cell holds leaves a cell that is in the table there; the
   next scan frees it.
9. Each allocation site (`VM::allocSiteFor`, one per instruction) learns how many of its cells a scan found alive, from one
   cell in seven of the list. When seven of eight lived in a window of `VM::kSiteWindow` cells, the site makes old cells from
   then on (`AllocSite::old`): making a cell old costs more than counting its values while they are stored.
10. A young cell is not in the live-cell counts and does not compare the cell budgets when it is made (`uncountYoung`).
   It is counted when it lives on (`makeOld`, or a survivor of `collectYoung`). A dead young cell was never counted.
   `Context::stats()` adds the young cells that are still in the list (`VM::youngLive`).
11. An old cell and a young array count the young cells they hold. When such a holder is garbage, rule 5 alone would keep what
   it holds, and that would become an old cycle: `this.items = new Array(6)` whose items refer back to `this`. So a scan can
   first take back the counts of each cell that nothing counts (`trial_` in `collectYoung`). It gives them back when the
   marking finds that cell. What stays on trial is dead. The scan looks at no more than four places for each of its cells.
   This runs only after a scan that kept seven in eight of many young cells, because it costs up to 8% elsewhere. When it
   frees few, the next 64 scans do without. Without it, such a program turns its allocation sites old (rule 9) and stays slow:
   60 iterations of richards take 14% less time with it, and the last ones 20% less.

What young cells do not cover yet: arrays the runtime makes, typed array views, iterators, strings, generator and promise cells, and every cell that the runtime makes
(closures and boxes of the interpreter too). Those are counted from birth, go into the zero-count table at zero, and are
freed one at a time (`destroyFrom`). An old cell that dies holds counts of young cells until the scan frees it, so those
young cells live one scan longer.

A scan also runs when the zero-count table is full, which in a program that makes many arrays is long before the young list
is (cdjs: a scan for each 235 young cells before closures and boxes were young).

Young cells are on with deferred frames. `SCRIPT_VM_YOUNG=0` turns them off in a build with `SCRIPT_JIT_ENV_OVERRIDE`.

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

`delete` of a property gives a plain object of up to 16 properties the shape that has the others (`shapeWithout`), so its reads
stay cached. A program that makes more than 512 new shapes in this way gets dictionaries (`VM::cutShapes`), as larger
objects do.

A site that sees more shapes than that is marked megamorphic (`InlineCache::flags`) and reads through one table for the VM
(2,048 entries, `VM::kMegaBits`), keyed by shape and name. Only marked sites use the table.

`o[k]` with a key that is no index has an element cache of four ways (`ElemCache`): key, shape, slot, holder, validity
cell, and whether the slot is an accessor. A getter entry calls the getter (`jitGetElem` through `VM::callHook`).

A literal `InitProp` (`{a: 1, b: 2}`) in baseline code whose cache was empty at compile time reads the cache when it runs
(shape before, slot index and shape after), for inline slots.

## Strings

- UTF-16 cells: flat, rope, slice or an appendable buffer. Strings of up to 32 units that `ContextImpl::str` makes are
  interned. A string used as a property name is made an atom then (`toPropertyKey`).
- A string kept as bytes (`StringCell::kLatin1`): a host makes one with `Context::strFill8` for a text of 1,024
  characters or more that are all below 256 (base64, hex, ASCII). It takes one byte a character. Its length, the
  host's `Value::latin1` and `Value::toString` read the bytes. The first read of its UTF-16 units
  (`StringCell::text`: any string operation of a program) widens it once into a buffer of units and frees the bytes;
  it is a flattened string from then on. Compiled code that reads characters in place (`stringChars`) sends it to the
  slow path, which widens it. No engine operation makes such a string, so a program that uses none sees no change.
- `String.prototype.repeat` writes the result once into its own cell (the text, then what is written so far again).
- `String(i)` of an integer in [0, 65536) gives the existing atom of that index, when one exists.
- `s += t` on a local that only strings reach appends in place (`Append`, `Unshare`; deferred frames, rule 8).
- An atom cannot be appended in place, so a change that interns more strings must leave out strings that will grow.

## Regular expressions

- Programs come from the shared regular-expression compiler (`ecmascript::regex::Program`); `regex::exec` runs them by backtracking.
- On arm64 a program that has run hot (`kHot`, weighted by the input's length) gets a native matcher (`regexp_jit.cpp`).
  It pushes no choice that cannot succeed: a choice whose first branch cannot begin with the next unit, a `^` past the
  start, a greedy loop followed by what its own units cannot begin.
- `planClean` finds places reached with only the next-start entry on the stack. A `Save` there writes with no undo
  entry, and a failure there goes on at the next start position. Only for programs of plain instructions.
- Start search: the first unit by a SIMD scan; without one, a unit that every match has at a fixed distance from its
  start is looked for first.
- Each regular-expression literal site keeps its compiled program in a table of 512 entries (`VM::regexpLiterals`). A literal
  `RegExp` that the program did not change reads its `lastIndex` by its shape (`VM::regexpLiteralShape`).
- A literal without `g` and `y` that is only the receiver of `test` or `exec` (`/^b/.test(s)`) is one object for its site
  (`Op::SharedRegExp`, `sharedRegExpLiteral`), while `RegExp.prototype` has its original methods. Such a call neither changes
  the object nor hands it to the program. `regexpTest` lets go of all shared objects before a replaced `exec` gets one as
  `this`, so the program sees such an object once only.
- Not done: a dispatch on the code point for Unicode alternations whose branches all begin with the same lead surrogate.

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
- `globalEpoch` is one counter for all realms: a change of a watched object of any realm moves it.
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

- A scan clears the registers past `stackTop`. Code that allocates while arguments sit past the caller's registers (a rest
  array of a bound call, `scriptVmJitCaptureArgs`) moves `stackTop` over them first.
- The window of a call that `unwrapBound` may shift starts at the callee's own register: the target goes there.
- `Shape::keyBits` is a filter. It can say that a name is not there, and never that it is there.
- Counts, not a tracing collector. A cell of the new family has a 16-byte header with the count at offset 8; byte 7 has
  its high bit set, which is how `detail::destroyUnreferenced` and the public API tell the families apart. Every register of
  a live frame owns its value, but for a borrowed register inside its loop (above), which the arrays it reads keep alive,
  and the registers a pure recursive function holds without counts until the gate counts them (above). The cycle
  collector counts only references from cells, so a register held without a count changes nothing for it.
- A cell is at most 8 KiB (larger storage is out of line), so `LocalHeap::ownerOf` finds the VM from any cell.
- A chain of frees does not recurse (`VM::destroy`): a plain object whose values are all in its cell is freed in the
  loop itself, the counters summed and set once, and the first value it frees is freed next; the rest wait in `pending_`.
  The cycle collector reads such an object's values in place too.
- Cycles are found by a collector that runs when the context's heap budget is passed, and also when the cells alive pass
  a budget of their own (`VM::cellBudget_`: 131,072 to begin with, then what survived plus at least one cell for each 64
  bytes of `Options::gcThreshold`, or four times as many when the collection found little), because the heap budget does not
  see the buffers of arrays and strings. Each collection sets both budgets again (`ContextImpl::armBudgets`). A minor
  collection looks at the young cells. A whole one costs as much as what is alive, so it runs only when the heap has doubled
  since the last and has grown by four times `gcThreshold`. The collector's own vectors come from the payload pool, so a
  steady-state workload makes no call to the general allocator (`core.steady_state`).
- Storage out of line (array elements, typed-array bytes, long strings) comes from the payload pool (`payloadPool`,
  libmem `SizeClassPool`). A block of 2 MiB or more asks the kernel for transparent huge pages (`hugeLargeBytes`): its
  first writes take one page fault for each 2 MiB, and it can hold up to 2 MiB resident past what was written. A freed
  block stays mapped for the next one of its size (64 MiB of them at most), and its pages go back after 250 ms. A
  limit on the size of a block kept so (`retainBlockMaxBytes`, 8 MiB) was tried and taken out: json-stringify-inspector
  makes and frees larger strings in every iteration, and ran 10% slower.
- A proxy is an object in dictionary mode whose class is `Proxy` (or a function, for a callable target): no inline cache
  can match it, so every read and write of one reaches its traps. The caches also refuse a prototype chain with a proxy in it.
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
Date, JSON, iterator helpers, `eval` and `new Function` when the host allows run-time code, Annex B (function-in-block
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

The runner passes `--test262` to the tool, which makes `$262` (`evalScript`, `detachArrayBuffer`, `gc`, `agent`) and
turns `Context::Options::redeclare` off. For a test that names `IsHTMLDDA` it also passes `--htmldda`: the tool then
makes `$262.IsHTMLDDA` (`Context::newHtmlDDA`) in a context with `Context::Options::htmlDDA`, which makes no native
code. No other test runs that way. A realm that `new ShadowRealm` makes gets the tool's module loader and nothing
else (`Context::setShadowRealmHandler`).

## Speed against JavaScriptCore

State on 2026-12-23, macOS (Apple silicon), against the JavaScriptCore in Bun 1.5.0, no core pinned: 51 programs of
JetStream 3, best of three rounds. libscript's time over JSC's: later iterations 3.01x, first iteration 2.24x, whole run
2.74x. In later iterations libscript is ahead in none of the 51, in the first iteration in two.

The table below says 1.30x. That run pinned both engines to one core. JSC compiles on other threads, so on one core its
compiler takes time from the program, and on a computer with free cores it does not. This is the probable cause of most of
the difference; it was not measured apart. The machine, the version of JSC and the number of programs differ too. Use the
figures above for a computer with free cores.

State on 2026-11-26 (`92b4f1b`). JetStream 3, the 41 JavaScript workloads that `tools/probes/jetstream.py` writes, release
build, arm64 (Cortex-X925, core 16), JavaScriptCore 2.52.6, best of two interleaved rounds. The ratio is libscript's time
over JSC's time; below 1.00 libscript is faster.

| | Later iterations | First iteration | Peak resident size |
|---|--:|--:|--:|
| Geometric mean of 41 | 1.30x | 0.70x | 0.21x |

- Furthest behind (later iterations): splay 2.58x, Sunspider 2.19x, threejs 1.98x, ML 1.94x, octane-code-load 1.90x, js-tokens 1.87x, OfflineAssembler 1.83x, sync-fs 1.80x, doxbee-async 1.73x, UniPoker 1.62x, WSL 1.61x, async-fs 1.60x.
- Ahead or level: crypto 0.84x, proxy-mobx 0.86x, stanford-crypto-aes 0.87x, navier-stokes 0.88x, gbemu 0.92x, mandreel 0.98x, pdfjs 0.98x, Basic 1.00x, lazy-collections 1.00x, raytrace-private-class-fields 1.01x, stanford-crypto-pbkdf2 1.01x.
- JSC's own times move between runs on some workloads (threejs 21.9 ms to 26.8 ms, richards 3.3 ms to 4.2 ms, hash-map
  6.1 ms to 7.8 ms in runs of the same binary), so one workload's ratio is good to about a tenth, and the mean moved
  between 1.29x and 1.30x in three runs. libscript's own change is measured with `binab.sh`: from `329a69f` to
  `3cd948f` the later iterations are 4.0% faster in the geometric mean and the first iterations 0.6%.
- Memory (`tools/perf/rss.sh`, `tools/perf/soak.sh`): no workload is above JSC's peak by more than 3%
  (json-stringify-inspector 1.00x to 1.03x). Over 300 iterations octane-code-load, pdfjs and proxy-vue grow, which
  keep data per iteration (JSC grows more on each of them); Box2D grows 6%, gbemu 7% and hash-map 39% in resident size
  between iterations 50 and 299, all three also before the arrays of int32s and doubles.
- First iterations are ahead on most workloads. Behind: json-stringify-inspector 2.58x, octane-code-load 2.08x, regexp-octane 2.06x, threejs 1.36x, WSL 1.22x, OfflineAssembler 1.12x, Box2D 1.08x.

### Where the time goes

(The table and the list below are from `4be6b64`, when the mean was 1.44x. Since then: closures and boxes are young
cells, the young sweep costs less, array buffers and the parser's nodes left the general allocator, and in SSA code a
direct call keeps its result and its first arguments in registers and one value stays in a register across calls.)

The breakdown of 2026-11-25 (`4be6b64`): each workload profiled once by cycles and once by instructions, samples sorted
into categories by symbol and by the perf map of compiled code. The bound is the geometric mean if a category took no time.

| Category | Mean share | Geomean if it took no time | Geomean if it took half |
|---|--:|--:|--:|
| Compiled code (SSA 39%, baseline 5%, stubs and matchers 2%) | 46% | 0.65x | 1.09x |
| Memory management (allocation 9%, freeing 6%, scans 2%, cycles 2%) | 19% | 1.17x | 1.30x |
| Runtime glue (property misses, calls, interpreter, arrays, numbers, JSON, other built-ins) | 17% | 1.18x | 1.31x |
| Strings and regular expressions in C++ | 9% | 1.30x | 1.37x |
| Generators, promises and their baseline code | 8% | 1.30x | 1.38x |
| Parser, bytecode compiler, machine-code compilers | 5% | 1.36x | 1.40x |

Against JSC, whole runs counted by `perf stat` on one core (JSC's compiler threads included):

| Geometric mean over 41 | libscript / JSC |
|---|--:|
| Instructions | 1.87x |
| Cycles | 1.42x |
| Branch misses | 0.65x |
| L1 data misses | 1.22x |

libscript runs more instructions per cycle than JSC on all 41 workloads (IPC 3.3-8.3 against 2.7-6.4).

Per later iteration in steady state (a run of 45 iterations less a run of 15, 40 workloads), libscript runs 2.94x JSC's
instructions and 2.60x its cycles. The JetStream later-iteration mean (1.43x) is lower because JSC's iterations 2-15 still
include its own tier-up compiles. JSC's top-tier code is about 2.6x faster than libscript's SSA code.

What SSA code spends its instructions on (instruction samples, arm64 skid included): spill loads and stores (gaussian-blur
16%, hash-map 18%, raytrace 10%), register moves (crypto 42%), tagging of doubles (navier-stokes 51%, raytrace 19%, ML 12%),
and guards. Seen in the hot loops: a value read twice is read and checked twice (`this_array[i]` in crypto's `am3`); a typed
array's length and data pointer are loaded again at each access; loop-invariant values live in spill slots, because the
SSA tier allocated from 9 general registers on arm64 (12 since x18, x25 and x26 were added) and keeps any value live across a runtime call in a slot for its whole
life; products keep their -0 checks when every use truncates.

What this means for the design:

1. The gap is path length: libscript runs about twice JSC's instructions for the same work, and not more slowly per
   instruction. The share of instructions in each category is the same as its share of cycles.
2. No one category closes the gap. 1.00x needs about 30% less time on the typical workload, for example: SSA code a
   third shorter, memory management and runtime glue each half as long.
3. SSA code leads on most compute workloads (gaussian-blur 95%, navier-stokes 91%, richards 87%, hash-map 83%, crypto 77%,
   stanford-crypto-aes 74%, raytrace 71%, gbemu 66%, ML 63%, delta-blue 61%).
4. Memory management is in almost every profile: frees one cell at a time (`destroyFrom`), the zero-count table's scans,
   and the cycle collector (all memory management: splay 47%, cdjs 33%). The young generation covers only plain objects that compiled code makes.
5. Compiled code calls the runtime through generic helpers that read the instruction and the frame again.
6. A resumed generator or async function runs baseline code (lazy-collections 35%, js-tokens 28%, Basic 26%).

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

- Tier 1 (the baseline compiler) compiles a function after 200 calls; the optimizing tier (the SSA tier on arm64, tier 2 for what
  it refuses and on x86-64) takes over after 2,000 more calls or loop iterations (`SCRIPT_VM_TIER1`, `SCRIPT_VM_TIER2` override in
  builds with `SCRIPT_JIT_ENV_OVERRIDE`; 0 turns a tier off). Tier 1 and tier 2 run on x86-64 and on arm64 (Linux).
- Speed: see "Speed against JavaScriptCore" above.
- x86-64 runs every tier arm64 does, with `Deferred` frames. Its code is not patched: the SSA tier checks the epoch where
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
- `WeakMap`, `WeakSet`, `WeakRef` and `FinalizationRegistry` count their keys and targets like any reference, and the
  cycle collector leaves those counts out (`NativeState::ephemeron`): a key or a target that only they hold goes at the
  next collection that looks at it, not at once. A `WeakRef`'s target stays for the job that made the reference or
  read it (`VM::keptEpoch`); a registry's callbacks run as a job in the queue the host drains.
- A parameter list with a default has no separate environment for the body's `var`s (a closure in a default sees a body
  `var` of the same name).
- Direct `eval` `var`s do not reach a name that was resolved to an outer function's variable (see above); `eval` code does not
  check its `var`s against the lexical bindings between it and the variable scope.
