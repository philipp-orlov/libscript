# Memory

The engine is built for processes that run for weeks. That rules out two
things: a pause that grows with the age of the process, and an allocator whose
free list slowly shreds.

Two kinds of memory management live here:

- A context whose languages run on the vm core (JavaScript, TypeScript, Python,
  Lua) has a **traced heap**. A collector finds what is in use, and the rest is
  free. References between cells are not counted.
- A context that runs only C# has a **counted heap**, with a cycle collector.

A context that runs both has both. The first use of the vm core makes the traced
heap. From then on its strings, BigInts and symbols are in the traced heap too.

## The traced heap

`TraceHeap` (`src/core/trace_heap.cpp`) holds the cells. The collector is in
`src/vm/collect.cpp`.

**Blocks.** Segments of 2 MiB are cut into blocks of 64 KiB. The first block holds
the mark bits and the records of the other 31. A block serves one
size of slot and one kind of content: cells of the vm core, cells that refer to
nothing (flat strings, BigInts), cells of the core that refer to others (ropes,
slices, symbols), and buffers. A cell never moves. Segments after the first two ask
for huge pages. While there are no more than two, a new block is handed out by
parts, 8 KiB first and then as much as before it, and the pages of a part are
asked for in one call (`TraceHeap::firstPart`).

**Allocation.** The free slots between two cells in use are a run. An allocation
takes the start of the run: a load, a compare and a store, which compiled code
does itself. Only a used-up run calls C++, and only there can a collection start.

**Buffers.** Property slots, array elements, the tables of Maps and Sets and the
characters of built strings are in the traced heap up to 8 KiB. The collector marks them from their owner,
and nobody frees them. Larger ones come from the payload pool. The collector
gives them back when it finds the owner dead.

**What a collection starts from:**

1. Traced cells that something outside holds: a `script::Value`, a C# object, a
   state of the runtime in C++. Only these holders count (`rc`), and a cell that
   gets its first count goes on a list (`ContextImpl::held`). Cells whose count
   went back to 0 leave the list when it is full, and at a collection.
2. The fields and tables of the VM and its realms, and the queue of jobs.
3. The registers of all frames.
4. The machine stack and the saved registers. A word there that points into a
   slot in use keeps that slot, whatever the word is. This is why C++ code of the
   engine needs no handles.
5. Code that something other than code holds.

**A collection** marks from there. Then it finalizes the dead cells that own
something outside the heap (a native state, a large buffer), and drops dead names
from the string table. It finds these names by a second bitmap beside the marks,
64 cells at a time, not by a walk of the table (`TraceHeap::takeDeadAtoms`). It
does not touch the other dead cells: the marks say where the free runs are. So its cost follows what is alive, not what is dead.

**Weak holders.** `WeakRef`, `WeakMap`, `WeakSet` and `FinalizationRegistry` do
not mark their targets. A value in a weak table is marked when its key is in use.

**Garbage waits.** An object goes at the first collection that finds it dead, not
at its last release. A word on the machine stack, or a register that a frame has
not written again, can keep a dead object for one more collection.
`Context::collectGarbage()` with no script running does not look at the machine
stack, so nothing stale keeps an object then.

### Sticky mark-bitmap nursery micro-sweeps

Cells do not move, and old mark bits stay set across minor collections:

- **Old vs young without copying.** After any collection finishes, every surviving cell's bit in `Block::marks` remains `1` (`StickyOld`) and its `kLogged` header flag (`CellHeader::gc & kLoggedGc`, `StringCell::gcFlags & kLogged`) is cleared. Every newly allocated cell starts unmarked (`marks == 0`) with `kLogged` pre-set at birth, and its 64 KiB `Block` is linked once onto `TraceHeap::dirtyBlocks_`.
- **Write barrier.** Storing a reference into `dst` tests `kLogged` on `dst`. Because every young cell is born with `kLogged` set, young-to-young stores never take the slow path. Only the first store into an old container logs `dst` into `VM::remBump` (`VM::remembered_`) and sets `kLogged` so repeat stores into the same old container stay O(1) with a single byte test. In the graph tier (`GraphEmit`), SSA type facts omit the barrier altogether whenever the stored value cannot be a heap cell (`!(type & ty::Cell)`).
- **Minor trace and sweep.** A nursery micro-sweep (`ContextImpl::collectNursery` / `VM::collectMinor`) keeps all existing mark bits intact, traces roots, `VM::remembered_` old containers, dirty code blocks (`dirtyCodeUids_`), young shapes (`youngShapes_`), and conservative stack pointers (`slotAt`), and naturally stops wherever `mark()` encounters an already-marked `StickyOld` cell. Sweeping visits only `dirtyBlocks_`, dead young atoms (`takeDeadAtomsMinor`), and the young suffixes of `largeTraced_`, `owners_`, `largeAtoms_`, and `finalizable_`.

### Immediate buffer reclamation

Two common high-water patterns free their out-of-line `payload_cache` slabs immediately without waiting for any collection:

- Truncating an owning `JSArray` to empty (`arr.length = 0`, `arr.splice(0)`, or emptying via `shift()` / `pop()`) releases its out-of-line element storage back to `payload_cache` at once in `Options::Memory::Counted` and whenever the array was already mostly idle (`used * 4 <= capacity`, so a queue filled and cleared round after round in `Options::Memory::Deferred` reuses its buffer until a short round ends the burst; `JSArray::shrinkIfIdle`).
- `Map.prototype.clear()` and `Set.prototype.clear()` release their hash buckets and entry vector storage back to `payload_cache` at once (`TableState::removeAll`), while preserving live active iterators.

### When a collection runs

Collections run on two budgets inside allocation slow paths:

- **Nursery micro-sweeps (`nurseryBudget_`).** In `Options::Cycles::Auto`, a sticky nursery micro-sweep runs every 512 KiB–1 MiB of allocation in `Options::Memory::Counted` (1–4 MiB base in `Options::Memory::Deferred`), scaling adaptively up (up to `8x`, capped at 16 MiB) when most young cells survive (such as tree-building workloads like `splay`) and scaling back down when young mortality exceeds 50%.
- **Full collections (`Options::gcThreshold` and `Options::maxGcThreshold`).** A full mark-sweep clears all sticky marks and collects unreachable old cycles when the live heap crosses `nextGcBytes`:
  - `Options::Memory::Deferred` (default) starts from `Options::gcThreshold` (16 MiB by default) and auto-paces upward when full collections exceed 5% of run time, backing off when collections fall below 1/80th of run time or cache locality drops.
  - `Options::Memory::Counted` selects the compact low-memory profile: when `gcThreshold` is left at its 16 MiB default, it uses a 2 MiB base growth threshold and a 4 MiB ceiling.
  - `Options::maxGcThreshold` (when non-zero) puts a hard cap on auto-paced full-collection growth (`paceBudget`, `largeBudget`, and `armBudgets`) for embedded hosts with strict RSS envelopes.
- A second has passed since the last collection, and the last collection took
  less than a thirty-second part of that time. So a program that makes little
  still lets go of its garbage.
- The heap is over `Options::memoryLimit`.

New compiled code brings the next collection nearer, because dead code goes at a
collection too.

### Helper threads

The thread of the context marks alone until it has looked at about 2,000 cells.
When more is left, threads that belong to the process (`runWithHelpers`) mark next
to it, at most `Options::helperThreads` (4 by default; 0 starts none). They sleep
between collections and take no signal. The program waits while they mark.

Which code blocks are in use is found out by one collection in eight, and by each
that the host asks for. For the others all blocks are in use: what they hold is
then read in the order of `VM::codeByUid_`. A program with 3,000 blocks or more
has its helpers begin with that at once, while its own thread reads the roots.

### What goes back to the system

At most once a second, and whenever the host calls `collectGarbage`, a collection
gives idle blocks back. It keeps the largest of these: 1 MiB, a quarter of the
blocks in use, and, when the growth of the heap brought the collection, as many
blocks as the program filled since the last one.

### Generations without moving cells

Copying generations were not built because conservative machine-stack roots and direct C++ pointers require non-moving cells. Instead, the traced heap uses sticky mark-bitmap nursery micro-sweeps (above): `Block::marks` keeps old marks set (`1`) across minor runs, `dirtyBlocks_` tracks the 64 KiB blocks touched since the last collection, and young cells are born with `kLogged` set so only old-to-young mutations enter `VM::remembered_`. When survival is high (as in `splay`), `nurseryShift_` widens the nursery budget automatically so minor sweeps step out of the way.

### The way back to counts

Decision of the owner, 2026-12-29: tracing stays for now. The two options below stay open, and a later release may take one.

The reason: the vm core now has much the same design as JavaScriptCore. It has a traced heap, helper threads and an optimizing
compiler on top. That was not the aim. The aim was an engine that frees an object when it dies and stays small for months.

Until `16efbe20` (2026-12-25) the vm core counted its cells. `a4445e33` is the last measured engine with counts.

The mean peak memory of 48 programs of JetStream 3 (2026-12-29, Linux arm64), against the JavaScriptCore in Bun 1.5.0:

| | Peak | Against JSC | CPU time |
|---|--:|--:|--:|
| Counts (`a4445e33`) | 48 MiB | 0.63 | 1.65 s |
| Tracing, at most 64 MiB between collections (now) | 80 MiB | 1.07 | 0.59 s |
| Tracing, at most 4 MiB | 53 MiB | 0.71 | 0.67 s |
| Tracing, at most 2 MiB | 49 MiB | 0.65 | 0.72 s |

The CPU time of the first row is not the price of counts alone: that engine did not have the graph tier.

**Option 2: count young cells, trace old ones.** A cell has a count until it has lived through a collection. After that, only the
collector frees it.

- Gain: most garbage goes when it dies. The peak is probably near that of the first row. This was not measured.
- Cost: each store of a reference into a cell changes counts, in the interpreter and in the code of each tier.
- Work: the graph tier is written for cells without counts. Each store, copy, call and way out needs its counts
  again. So does each built-in function in C++. An error there frees a cell in use.
- First step: count the cells that die young in real programs, and measure one tier with counts on a branch.

**Option 3: counts everywhere, as before `16efbe20`.**

- Gain: each cell is freed when it dies. A collection is necessary only for cycles.
- Cost: with counts, `splay`, `earley-boyer` and `cdjs` took 2.49, 2.13 and 2.07 times the time of JSC. With the first traced heap
  they took 1.14, 1.24 and 1.52 times.
- Work: a return to the old commit loses the graph tier and almost all that came after it. To put counts into the engine of today is
  the work of option 2, and more.

What speaks for a return: a host that needs each object freed at its last use, a server that does not stay flat for weeks, or a
memory limit that no budget between collections can meet. Before that, measure limits of 8, 16 and 32 MiB (`kMostBudget` in
`src/core/heap.cpp`).

## The counted heap of C#

Every cell -- a C# instance or array, a string, a box that a closure captured --
carries a count, and `script::Value` maintains it on copy and destruction. When
the last holder goes away the cell is freed immediately.

Releasing a long chain would recurse as deep as the chain, so it does not: a
cell whose count hits zero while another is being destroyed is threaded onto a
pending list and freed by the loop that is already running. Dropping a
300,000-node chain is a loop and costs no extra memory.

Object graphs have cycles -- a parent pointing at a child pointing back, a
delegate holding the object that holds the delegate -- and counts cannot see
them. `ContextImpl::collectCycles` does, with trial deletion:

1. copy each cell's count, then subtract every reference the heap itself
   holds;
2. anything with a count left over is reachable from outside -- a `Value` on
   the C++ stack, a live frame, an assembly's literals; mark from there;
3. what is unmarked is a cycle nothing can reach -- pin it, cut its edges, and
   let the counts finish the job;
4. sweep the string table, then let the engine trim its frame pool;
5. return pool arenas that no longer hold a live cell.

It runs when a budget is crossed: `Options::gcThreshold` bytes of growth, or a
cell count, whichever comes first. Both budgets are set again from what survived.
The cell budget leaves room for one cell for each 64 bytes of `gcThreshold`:
262,144 by default.

Most collections are **minor**: they look only at the cells made since the last
collection. Trial deletion is sound on any subset of the heap, because a
reference from outside the subset counts as one from outside. A full collection
runs when the heap has doubled since the last one and has grown by four times
`gcThreshold`, when it is over `memoryLimit`, and whenever the host asks.

## The blocks of the counted heap

A context allocates its counted cells from one `mem::LocalHeap` (libcore). Mappings
of 2 MiB are cut into 64 KiB blocks, a block serves one size class -- 16-byte
steps up to 512 bytes, four steps per doubling up to 8 KiB -- and the block a
cell belongs to is a mask away. Each block has its own free list and a class
fills one block at a time, so allocation concentrates on blocks already in use
while the rest drain. A block that drains goes back at once, for any size class
to take. That is the property a free list threaded across blocks cannot have,
and it is why a burst of which a little survives does not shred the heap.

Vm-core cells and strings above 8 KiB are in it too.

Freeing never makes a system call. After a collection `LocalHeap::trim` hands
memory to the OS: mappings with nothing live in them go, and idle blocks past a
reserve of sixteen blocks (or an eighth of the blocks in use, if more) give
their pages back while keeping the address range. It costs the number of partly
free mappings, not the number of objects.

The consequence is the one that matters: a process that allocates and frees
millions of cells reaches a steady state, whatever mix of languages made them.
The soak suites (`tests/csharp/test_soak.cpp`, `tests/typescript/test_soak.cpp`,
`tests/javascript/test_soak.cpp`) assert exactly that: after a warm-up they
repeat a mixed workload hundreds of times and check that the object count, byte
count, string count, heap reservation and the process's own resident size end
where they started.

## Buffers stay out of the process heap

Everything variable-length that is not in the traced heap -- a large property
table or array, a `List<T>`'s items, a `Map`'s index, a frame's stack, a
collector's worklist, a temporary `String` -- comes from `internal::payloadPool`,
through `Vec<T>` and `String`: a `mem::SizeClassPool` of slabs per size class,
with a cache per thread, shared by the contexts of a process. Those buffers are
single contiguous blocks: property tables, `Dictionary<K,V>` and `Map`/`Set`
indexes are flat, open-addressed arrays whose tombstones are compacted once they
outnumber the living, so a table used as a queue does not grow for ever.
An array of numbers takes 8 bytes an element. An array made for up to 58 elements
has them in its own cell, and gets a buffer when it grows past them.
Containers that shrink well below their capacity hand it back. Buffers above
128 KiB, and cells above 8 KiB, are mappings of their own whose idle pages go back
to the OS; a collection ages them out.

The first 1.5 MiB of small buffers of a context, up to 16 KiB each, come from
regions of 1 MiB instead (`payload_cache::startArena`): in the pool each of forty
sizes takes a slab of its own, with pages of its own. A region goes back to the
system when its last buffer is freed.

The bytes of an `ArrayBuffer` come from the same pool and count as heap bytes
(`VM::newArrayBuffer`), so a program that drops large typed arrays reaches the
next collection by them. Only the bytes in use are zeroed; a resize
zeroes what it adds.

A native function reads its arguments as a `std::vector`, because that is the
public API. A vector per call would be the hottest allocation there is, so
`ContextImpl::ArgBuffer` keeps one per nesting level and reuses it.

So in steady state the engine makes **no call to the general allocator at all**,
in any language, interpreted or compiled: `tests/core/test_steady_state.cpp`
counts `operator new` over a mixed workload and requires zero. A general allocator
that is never called in steady state cannot fragment in steady state.

Compiling is the exception, and deliberately so: tokens and tree nodes own
`std::vector`s, and what a compilation leaves behind (metadata, bytecode) lives
as long as its assembly. A host that compiles new programs for ever does call
`malloc`, in proportion to what it compiles and returning it all; see
[limitations.md](limitations.md).

## Growth accounting

Cells are charged when they are allocated, and a container that keeps growing
afterwards -- an array being pushed to in a loop, a property table filling up,
a `StringBuilder` -- charges the difference as it reallocates
(`GCObject::chargeGrowth`), so a loop that only ever grows one object still
reaches the collector and the memory limit. The accounting is recomputed
exactly during each collection, so it cannot drift. The traced heap charges a
whole run of slots when an allocation takes it.

## Strings

Strings are UTF-16, immutable, and one allocation: the characters follow the
header in the cell. The typed engine interns short ones (32 characters or fewer),
which is most names and most keys; the vm core interns property names and
leaves other strings uninterned, because it compares them by content. Both use
the one table, a flat open-addressed array of cell pointers looked up by content
without building a key, with no node per entry and no tombstones. A collection
drops the strings that nothing else names, and sizes the table down. That is what
stops a program building strings or property names at run time from growing the
table for the life of the process.

Joining two strings writes the result straight into its cell (`ContextImpl::concat`).
A hash is computed the first time something asks, so a string that is only ever
built and printed never pays for one.

## Frames

Both interpreters keep one reusable frame per call depth and reuse the buffers
the previous call at that depth left behind, so a call allocates nothing in
steady state. The call depth itself is one counter in the context, shared by
both engines, and `Options::stackLimit` bounds it; a spike in depth is trimmed
back at the next collection.

## The compilers' memory

The JavaScript parser's nodes are carved from 128 KiB blocks of a pool of their
own (`compilePool`, `src/core/payload.cpp`): mappings, not memory of the general
allocator. The tree of a large program goes back whole, the pool keeps at most
16 MiB of idle mappings for the next compile, and the rest go back to the
system. (Blocks from `malloc` left the freed tree inside the allocator for
good: 100 to 170 MiB after the largest JetStream programs.)


The C# parser and checker, and the C and C++ front ends, allocate tree nodes from
a `mem::ObjectArena`, drawing 64 KiB chunks from libcore's process-wide pool: no
node is ever released on its own, destructors run newest first when the
compilation ends, and the chunks go back in one go. The TypeScript checker's type
arena works the same way. Compiling touches the object heap only to intern the
literals the program contains and, for the dynamic languages, to build the
`FunctionCode` the program's closures will share, which is released with the last
closure over it. Checking a million programs frees every one of them in a million
bulk releases.

## What a compilation leaves behind

A dynamic program's code goes with its last closure. A typed unit is different:
names are global across units, so a unit that declares a type stays for as long
as the context does, the same way a top-level JavaScript declaration stays on the
global object. Generating new class names for ever therefore grows for ever, and
that is what the language says it should do.

A unit that is only top-level code declares nothing a later unit could name, so
it goes once nothing refers to it: no `Assembly` handle, no live delegate or
instance, no other unit. `Runtime::unloadUnusedUnits` checks during a collection,
and compiling starts a collection every few hundred such units, because evaluating
top-level code in a loop allocates too little to start one otherwise. So
`ctx.eval("return Env.Now();")` can run in a loop for as long as the process lives.

## Engine runtimes

An engine's runtime -- the `System.*` type table for C#, the intrinsic
prototypes and the global object for the ECMAScript languages -- is created
the first time a language that needs it is used, and only then. A context that
runs one language pays for one engine. The first evaluation in a language
therefore shows a one-time step in `liveObjects` (about 230 objects for the
JavaScript intrinsics); measure after it.

## Layout

A C# object is one allocation: `CSInstance` carries its field slots after its
header, and the slot index was decided at compile time. Arrays of primitives
store raw elements, not `Value`s: `int[1000000]` costs four megabytes, not
sixteen. A JavaScript object is its header, a flat property vector and, past
eight properties, a flat index. A host wrapper (`NativeCell`) is one small
cell whichever language reads it.

## Budgets

```cpp
script::Context::Options options;
options.memoryLimit = 64u << 20;   // bytes; 0 means unbounded
options.stackLimit  = 512;         // maximum call depth, across every language
options.gcThreshold = 16u << 20;   // heap growth between collections
script::Context ctx(options);
```

`memoryLimit` is checked on allocation. Crossing it triggers a collection
first; if the heap is still over budget, the allocation raises
`ErrorCode::OutOfMemory`. `stackLimit` raises `ErrorCode::StackOverflow`.
Neither can be caught by a program -- a `catch` around a runaway loop would
otherwise swallow the very thing trying to stop it -- so both unwind straight
to the host.

`gcThreshold` is also the least growth of the traced heap between two
collections (see "When a collection runs").

## Memory modes

```cpp
options.cycles = script::Context::Options::Cycles::Manual;   // or Auto (the default)
```

`Auto` collects as described above. With `Manual` the host collects, at a moment it
chooses, with `collectGarbage`. A traced heap must not grow for ever, so an
allocation still starts a collection after four times `gcThreshold` of growth
(64 MiB by default), and never because of time.

`Options::memory` and `Options::freeBudget` belong to the time when the vm core
counted references. They are accepted and change nothing.

## What to expect

| Operation | Cost |
| --- | --- |
| C# field read/write | one indexed load/store |
| C# virtual call | one vtable indirection |
| C# interface call | a cached lookup on (concrete type, interface method) |
| JavaScript property read | a pointer-compared scan of a small table, or one hash probe, per prototype level |
| `new` | the next slot of a run (vm core) or a free-list pop (C#), plus writing the slots |
| garbage of the vm core | nothing for each dead cell; one walk of the live set for each 16 MiB made |
| garbage of C# | freed at the last release; a cycle at a collection |
| a call, either engine | no allocation in steady state |

## Native code

Compiled C# methods are a separate budget from the object heap: 64 KiB
mappings that hold several methods each, capped by `JitOptions::codeCacheLimit`
and reported as `Stats::nativeCodeBytes`. Generated code does not allocate and
does not touch a reference count, so turning the JIT on changes nothing about
the numbers above.

## Over a long run

Some budgets of the engine are counted, not sized, and `stats()` reports them so
that a host can watch them over months:

- **Shape ids** (`shapeIdsUsed`, `shapeIdsRetired`, `shapeIdsLimit`,
  `shapesAlive`). An id is 23 bits of index and 9 of generation; a freed id
  comes back with its generation raised, and an index that has used all 512
  generations is retired. Dictionary objects (after a `delete`, past 512
  properties) share one shape per prototype and spend no id; only a
  dictionary that is read often enough to be cached (`cacheDictionary`) gets
  one, and at most 16,384 of those are alive at once. Free ids are taken in
  the order they came back, so wear is spread over all indexes. A program
  that makes a new class or a new property name forever still spends ids:
  `shapeIdsRetired` climbing steadily is the sign.
- **Compiled code** (`nativeCodeBytes`, `codeHoleBytes`, `codeLostBytes`,
  `codeRetiredBytes`). Optimized code that was replaced is freed the next time
  the host is entered with no script frame live; a hole in the code region
  that covers whole pages gives them back to the system.
- **Pools and tables** (`payloadMappedBytes`, `payloadRetainedBytes`,
  `tableBytes`): what the buffer pool holds and what it keeps idle, and the
  capacity of the collector's and the scheduler's own tables.

`tests/core/test_churn.cpp` makes something new every round (names, classes,
code, regular expressions, symbols, sizes) and checks that all of the above
stay flat once the program has warmed up.

`bench/soak_mixed.cpp` is the long run itself (`-DSCRIPT_BUILD_BENCHMARKS=ON`,
`SCRIPT_SOAK_SECONDS=86400`): one context per thread in each language, bursts,
programs compiled from source all along, with the resident size sampled and
fitted. `bench/bench_longrun.cpp` reports time and heap calls per round.

[examples/csharp/longrun.cpp](../examples/csharp/longrun.cpp) runs a mixed
C# workload for thousands of rounds while the heap, the pool and the process's
resident set are sampled, and shows the heap oscillating between collections
and returning to the same band every time. `tests/core/test_polyglot.cpp`
checks the same property with both engines allocating into the one heap: after
a C# program and a JavaScript program each build and drop a thousand objects,
a collection leaves the object count where it started.

If a context does grow without bound, the usual causes are host-side: a
`Value` member that is never reassigned, a handler table a script keeps
appending to, top-level JavaScript declarations that live on the global object
by design, or promises that are created but never drained with `runJobs`.
`stats()` distinguishes them -- `liveObjects` climbing with `pendingJobs` at
zero points at retained values, the other way round at an undrained queue.
