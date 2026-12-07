# Performance scripts

Scripts to build, gate and time the vm core against JetStream 3 workloads.
Each script reads its paths from these environment variables:

| Variable | Meaning | Default |
|---|---|---|
| `VMB` | build directory with `SCRIPT_JIT_ENV_OVERRIDE=ON` | `/tmp/b/vm` |
| `WL` | directory of the workload files (`*.js`) | `/tmp/wl/js3` |
| `JSC` | the `jsc` binary | `../build/jsc-compare/jsc-pkg/root/usr/bin/jsc` beside the checkout |
| `CPU` | the core for timing | `16` |

Make the workloads with `tools/probes/jetstream.py`.

| Script | Use |
|---|---|
| `mk.sh` | Build `$VMB`. Fails if the build fails. |
| `gate2.sh` | ctest in 21 configurations (memory modes and tier modes). |
| `fz.sh SEED [N]` | Both fuzzers, both memory modes, two tier settings. |
| `binab.sh BIN_A BIN_B ROUNDS OUT [names]` | A/B of two binaries, interleaved, best of ROUNDS. |
| `envab.sh "ENV_A" "ENV_B" ROUNDS names` | One binary (`BIN`), two environments. |
| `absum.py OUT` | Summary of a `binab.sh` output file. |
| `vsjsc3.sh OUT [names]` | JSC, the release build (`REL`) and the `$VMB` build, two rounds. |
| `vsjsc.py OUT [l\|d]` | Ratios against JSC from a `vsjsc3.sh` output file. |
| `cat.py DIR` | Sort flat `perf report` text files in DIR into categories. |
| `t2prof.py` | Time of compiled code by tier and by instruction (see the script). |
| `breakdown.sh OUTDIR [EVENT]`, `breakdown.py OUTDIR SUMFILE` | Time of every workload by category, and the geometric mean if a category took no time. |
| `pcprof.sh OUTDIR [names]`, `pcprof.py flat\|callers\|jit\|cats FILE` | A sampling profile with no `perf` (a signal timer, 10 kHz): symbols, callers, and compiled code by function and instruction. `BIN` selects the binary. |
| `rss.sh OUT [names]` | Peak resident size of each workload, the release build against JSC. Not a timing. |
| `soak.sh NAME [ITERATIONS]` | Memory per iteration (`memoryReport()` of the command line tool): resident size, heap, cells, the general allocator. Not a timing. |

Time only on one fast core with nothing else running.

## Builds

- `$VMB`: `cmake -S libscript -B /tmp/b/vm -DCMAKE_BUILD_TYPE=RelWithDebInfo -DSCRIPT_JS_CORE=both -DSCRIPT_JIT_ENV_OVERRIDE=ON -DSCRIPT_ENABLE_LTO=OFF`.
  Build all targets (`mk.sh`): a partial target does not link the library again.
- `REL`: a Release build (`-O3 -DNDEBUG`) without the environment switches, target `script_cli`. Use it only for the
  comparison with JSC.

## Gate for each commit

1. Build, then run `gate2.sh` (about 25 minutes, all cores). Expect 21 lines of "100% tests passed".
2. Run `fz.sh SEED` with at least three seeds not used before (about 6,000 programs each). Expect "0 disagreements" six times for each. One seed has missed defects that another seed showed.
   Run the seeds one after the other, 2,000 apart: runs in parallel time out, and seeds closer than that share programs.
   Two known differences are no defect of a change: "arrays are dense; this index would leave too large a gap" (the
   dyn core), and a program that times out while it grows a long string. Run that program with the binary of before
   and of after to be sure.
3. For each change of behavior, add a program to `tests/vm/snippets_jit.inc` and compare its output with node.

WARNING: Do not build while a gate or a timing runs. The gate reads the binaries while it runs.

- A snippet cannot use `new Function`: the test harness turns run-time code off.
- A recursion in a snippet must stay below the interpreter's frame limit (`SCRIPT_VM_TIER1=0` runs it there).

## Timing

1. Time on one fast core (15-19 on this machine) with nothing else running.
2. Compare two binaries with `binab.sh`, interleaved. Two rounds over the 41 workloads take about 35 minutes.
3. Read results with the noise in mind. Most workloads repeat within 0.5%. cdjs moves about 5% (use five rounds).
   json-stringify-inspector, richards and ML move 2-3% with code placement alone.
4. Before you blame a change for a rise, count instructions on both binaries:
   `perf stat -e instructions:u,cycles:u`. The same count with more cycles is placement.
5. Keep a change only when it moves a workload past its noise.

## Profiles

- `perf record -e cycles:u --call-graph fp` unwinds through compiled code; `--call-graph dwarf` does not.
- `SCRIPT_VM_PERFMAP=1` names compiled code for perf. `T1MAP` and `T2MAP` name it by function, bytecode index and kind
  (n: in place, g: generic, e: eliminated); `t2prof.sh NAME DIR` uses them.
- `SCRIPT_VM_CODEDUMP=DIR` writes each compiled function (`t1-*` baseline, `t2-*` optimized).
- On arm64, `perf annotate` puts a load's miss on the next instruction.
- `pcprof.py` reads the names from the binary as it is now. Report before you build again, or the names of the runtime's
  functions are wrong.
- To find how often something happens, add a temporary counter that prints at exit, and remove it before the commit.
  `SCRIPT_CENSUS=1` prints the counters that are in the tree (why code enters the runtime; collections, scans, young cells
  made and kept, cells that `allocCell` made).

## Exact instruction counts

Samples gather where the processor waits (after a load that misses, at a loop's back edge). They do not tell how many
instructions a bytecode runs. `sstep` runs a part of the program one instruction at a time and lists each pc.

1. Build the tool: `cc -O2 -o /tmp/sstep tools/perf/sstep.c`.
2. Time the workload, and take 70% of the time as the delay (the later iterations).
3. Trace: `SCRIPT_CORE=vm T2MAP=DIR/t2map SCRIPT_VM_CODEDUMP=DIR /tmp/sstep DELAY_MS 3000000 DIR/pcs.txt taskset -c 16
   $VMB/tools/libscript NAME.js`. Three million instructions take about 20 seconds.
4. Rank the bytecodes: `tools/perf/sstep.py rows DIR/t2map DIR/pcs.txt`. Look for a row with many instructions for each
   execution (a `typeof` in a `switch` ran 27, a `DataView` read runs 35).
5. Read the code of a row with the count of each instruction: `sstep.py code`. `sstep.py mix` gives the kinds of
   instructions that ran (checks, loads from the frame, copies).

The map names code by the address it had in that run, so trace and map must come from one run.

## Memory

1. Run `rss.sh` after a change to the heap, a pool, a cache or a table. Expect no workload above JSC's peak but
   json-stringify-inspector (1.04x).
2. Run `soak.sh NAME 300` for the workloads the change touches. Expect no growth after iteration 50, except in
   octane-code-load, pdfjs and proxy-vue: those programs keep data per iteration, and JSC grows more on them.
3. Run `SCRIPT_VM_AUDIT=1 ctest -E "soak|steady"` in the default mode and with `SCRIPT_VM_TIER1=1 SCRIPT_VM_TIER2=2` (the
   counts of every cell at each scan). The audit itself uses the general allocator, so the soak and steady-state tests do
   not hold under it.
4. Before a release, run the mixed soak (`bench_soak_mixed`: four contexts, JavaScript, Python, C# and repeated
   compiles) for a day, with a report every 5 minutes:
   `SCRIPT_SOAK_SECONDS=86400 SCRIPT_SOAK_REPORT=300 bench_soak_mixed > soak.log`. Each `REPORT` line has the resident
   size (`statm`, pages) or one context's gauges (heap, code, retired code, shapes, payload, tables, collections). A run
   of half an hour or more fails when a line through the resident size of its second half rises by more than 1 MiB an
   hour. `SCRIPT_SOAK_LEAK=1` adds a leak of 4 KiB a second; a run of an hour with it must fail, or the check is blind.

## Where the time of later iterations goes

A profile of a whole run mixes the first iteration with the others (threejs: 634 ms of 1,236 ms is the first).

1. Record with a call graph: `SCRIPT_CORE=vm taskset -c 16 perf record -F 12000 -g -o OUT $VMB/tools/libscript NAME.js`.
2. Report the second half only: `perf report -i OUT --stdio --no-children -g none --time 50%-96%`.
3. For the share of compiled code against the runtime, add `--sort dso`.
4. For the instructions of one function, record the Release build and run `perf annotate --stdio`. The build with debug
   information takes minutes to annotate.

`perf` needs `kernel.perf_event_paranoid` at 1 or below. `pcprof.sh` needs nothing.
