# Benchmarks

Read before running or changing `benchmarks/`, `make bench`, or before
measuring a speed change. Comparisons with other languages and the agent
evaluation live in
[agentica-lang/evals](https://github.com/agentica-lang/evals).

## Benchmarks

`make bench` (options: `BENCH_ARGS="--runs 3 --size 2"`; `python3
benchmarks/run.py --help` lists the rest) times `benchmarks/programs/*.agc` on
each runner (`exe` is `agentica FILE.agc`, `vm` is `agentica run` on bytecode),
checks that every output equals the program's `.expected` (at `--size 1`; a
mismatch exits 1), and times start-up and the front end of `dist/agentica`
apart. It is outside `make test` and CI; `tests/test_benchmarks.py` runs each
program once for the goldens. The job is the A/B check of a VM change: build
the old binary apart, run both, compare. `AGENTICA_JIT=off` in the environment
sets the JIT mode of every run (`on` by default); new numbers go in the PR
body. For where the time goes, `AGENTICA_VM_TRACE=profile`
(`references/vm-build.md`).

Guards for a change near their paths (compare against a VM built from master,
alternating the runs, and time loop-bound programs under more than one link
layout before blaming list code):

- `list-build` is the gate of the list representation, in both JIT modes:
  160,000 pushes (`--size 8`) take under 1 s, doubling n costs less than 2.5
  times the time, and no other benchmark slows by more than 2%.
- `small-values` guards the shared small values
  (`docs/vm/05-values-execution-builtins.md` §5.4); `list-bulk` guards bulk
  builds, which must stay within 1.3 times the flat array.
- `channel-pingpong` and `print-lines` guard the cost of the shared-state locks;
  run them again with `AGENTICA_VM_TEST_SHARED=1` to see the cost with the locks
  on. `deadline-pingpong` and `sleepers` time the timed parks (`--size 8`).

`benchmarks/gc/` holds GC reproducers outside `make bench`; `make gc-compare`
(`references/vm-build.md`, Submodules) runs them on two builds.

`make bench-native` (`benchmarks/native/run.py`) times one native call, a
short call of a native module against an extern `def`, a `compute def` and a
plain call, and 1000 structs from one module call against 1000 extern calls, in
ns per call with the loop included; it builds
`tests/fixtures/native/module_demo.c` with the system compiler.

`make gc-survival` (`benchmarks/gc_survival.py`) runs the `gc_survival` trace
(`docs/vm/08-loader-and-cli.md`) over these programs, the self-check, the
self-compile and `examples/http_server.agc`: the share of small objects still
live at each window end, which a nursery would promote (#1695).

A new program needs `def scale() -> Int` returning 1 (the script rewrites it for
`--size`), a deterministic checksum line, an entry in `NAMES` of `run.py` and
its `.expected` (`python3 benchmarks/run.py --update-goldens --only NAME`; `make
goldens` rewrites them all).

A test or a summary that wraps a runner script asserts that every row has
the success status, not only that the rows exist (a missing runner printed
`missing` rows and exited 0): the script fails on a runner it was asked for and
lacks, and the test gives it the same binary override. A summary also checks
that every number is finite and every quality metric is inside its tolerance,
and a crashed run fails the pipeline (`set -o pipefail`; `| tee` hides exit
codes).

## Speed work

- A performance PR has a test that fails on the base binary: a cost test with a
  threshold that master also passes proves nothing. It writes `Closes #N` only
  after measuring every input kind the issue names (bindings and declarations,
  not one of them); when one layer is fixed, `Part of #N`.
- Profile before timing. `AGENTICA_VM_TRACE=profile` prints the report when a
  run ends; its rows, options and the costs in steps are in
  `agentica-programming` `references/performance.md`. The `events`, `op` and
  `pair` rows at its end (`docs/vm/08-loader-and-cli.md` §9) say what to fuse
  or open-code.
- Profile CPU time with `perf` when the steps do not explain the wall time:
  `System.Profile` and the step report do not count time inside builtins. Use a
  local `make` build of `dist/agentica`, since release archives are stripped.
  Common entries:
  - `GC_malloc_kind` and other libgc symbols: allocation.
  - `__tls_get_addr`: libgc linked as a shared library (thread-local lookups).
  - `__snprintf_chk`: number to text.
  - `caught`, `__sigsetjmp`: a `setjmp` per builtin call.
- A change misses the 2% rule: ask the coordinator for a freeze first, then
  compare `perf stat -e instructions:u,cycles:u` (or callgrind) of base and
  head. Flat instructions with moving time is layout: run the link-layout
  padding sweep and document a layout exception. Rising instructions: `perf
  record` the function. Do not explain a miss as "inherent" with wall time
  alone.
- Steps are exact and repeat from run to run, so they are the main evidence.
  Wall time is supporting: a profiled run is slower (up to 15 times on cheap
  builtin calls, each of which it times), so time without the profile, by the
  method of `docs/vm-benchmarks.md` (A B A B, median of the round medians, the
  load average).
- To compare with a release, build like `release.yml`:
  `AGENTICA_GC=vendored AGENTICA_OPENSSL=vendored AGENTICA_ZLIB=vendored`. A
  system-libgc build was about 30% slower at 8 tasks and made master look
  slower than 0.42.2.
- Start-up: a hello check is bound by memory it touches. Build
  like the release (`AGENTICA_GC=vendored AGENTICA_OPENSSL=vendored`), because
  the default links the system libgc and OpenSSL as shared libraries, and the
  start-up numbers differ. `AGENTICA_VM_TRACE=loader` prints `loader done us=`;
  `/usr/bin/time -v` prints the minor faults; a throw-away `clock_gettime`
  between the sections of `load` shows where a phase goes. Time with the
  front end's own steps unchanged (`profile` prints the same `steps=`).
- Find the structural cost before editing call sites: in the lexer, moving the
  per-token work (tables built once, one lookup for a keyword, a block opener
  or `end`, no closure per character) beat inlining one call
  (`docs/vm-benchmarks.md`, "Tried and dropped", "The lexer").
- A change that must keep the output: `make fixed-point`, `make goldens` (it
  must leave `git status` clean), and for a front-end stage the differential
  run against master in `references/frontend.md`.
