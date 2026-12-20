# VM tests: C tests, peers and goldens

Where VM tests live, what they cannot see, and the timing rules.

Read first: `references/vm.md`.

## Files

Each C test starts with a header comment on what it tests, and each Python
module with a docstring, so list them instead of keeping a copy here:

```sh
for f in vm/tests/*_test.c; do echo "== $f"; sed -n 1,5p "$f"; done
for f in tests/test_vm_*.py tests/test_process*.py; do echo "== $f"; head -3 "$f"; done
```

What the files cannot see, or how they must run:

- `vm/tests/job_test.c` holds the pool work with a semaphore, so the test
  orders the events. Not caught: the task recorded after the START post (a
  window of a few instructions, no hook) and `agc_io_finish` without its
  EXPIRED settle (same result on one thread).
- `vm/tests/inbox_test.c` catches a lost wake, not the order of publish and
  send (which holds by construction).
- `vm/tests/test_support.h`: `agc_test_deadline(seconds)` (an alarm, so a
  broken park path fails a test instead of hanging `make vm-test`; none on
  Windows).
- `vm/tests/text_test.c` and `map_test.c` build 1,000,000-deep values that
  overflow an 8 MB C stack if a printer recurses.
- `vm/tests/tree_test.c`: every real removal runs in a scratch directory that
  is also the working directory; the refused names are asked only of
  `agc_tree_refused`, never of a removal.
- `tests/test_vm_tcp.py` runs `dist/agentica run`, so `AGENTICA_VM_BINARY`
  picks the sanitizer or GC-stress binary. `test_vm_task_map.py` and
  `test_vm_latency.py` skip when it names another binary, and run alone
  (`PY_ALONE`).
- `tests/test_vm_stdout.py` runs on Linux, macOS and Windows; the merged-pipe
  order case is skipped under Wine, which does not tell the two descriptors of
  one pipe apart.
- The `<name>.stack.*` sidecars are checked by the shard of their fixture
  (`STACK_FIXTURES` in `tests/vm_diff_support.py`); `make goldens` rewrites
  them, read the diff by hand.
- The golden shards: `references/vm-build.md`. Shard 8 runs the VM command
  line, the product CLI and the cases that need more than a fixture (process
  trees, signals, a FIFO, raw bytes in a path or an argument). Modules that
  fixtures import live in `tests/fixtures/vm/lib/` or, for `pkg/`, in
  `tests/fixtures/vm/agc_libs/`.

## Gotchas

- The bounded streaming test in `tests/test_vm_file_lines.py` and the
  monitor allocation test in `tests/test_vm_trace.py` set
  `AGENTICA_GC_YOUNG=off` to measure the collector's per-value allocation.
  The VM normally defaults to `all`.
- A store of a value where another task reads it, or in a collector object
  that no evacuation follows, needs `agc_escape`
  (`docs/vm/05-values-execution-builtins.md` §5.3). To find a missed one, run
  the program or the test module with `AGENTICA_GC_YOUNG=check` (best on the
  GC stress binary, `AGENTICA_VM_BINARY=build/vm/gcstress/agentica`): it
  faults with a line that names the owner task and a backtrace
  (`addr2line -f -e BINARY OFFSET`). `vm/tests/nursery_test.c` checks that
  the mode catches one. With `all` a missed one reads another task's values:
  a chunk let go is taken again (the scheduler's pool). A line that ends in
  `(a stale root)` is a root that an evacuation met and that points into a
  chunk let go.
- With `all`, a loop that makes small values gets its own chunks back and
  causes few collections (3 or 4 where `off` has hundreds; on macOS the first
  sample of the heap in use may be 0). A test that reads the `gc collect`
  lines of the trace after such a loop makes values of 4 KiB or more, which
  go to libgc.

- The `VM_PY_TESTS` modules also run on the ASan (`-DAGC_NO_GC`) and TSan
  binaries. A test that needs libgc skips like its neighbours
  (`tests/test_vm_trace.py`): `if b"sanitizer build" in version:` then
  `pytest.skip(...)` (#2199).
- The bytecode cache key includes the binary, so a test that compiles with one
  binary and runs another (`AGENTICA_COMPILE_BINARY`) always misses the cache
  (#2203).
- The tests that send `SIGHUP` or `SIGINT` (`tests/test_vm_stop.py`) start the
  VM through the `launch default` mode of `tests/fixtures/stop-peer.py`, so
  the result does not depend on how the test run was started.
- Each sweep limit is one VM start, and the start costs more than the run:
  the diff test runs every limit only up to 200 steps; above that it runs 1
  to 100, limits spaced steps / 50 apart, the steps minus 1 and the steps
  (`sweep_limits` in `tests/vm_diff_support.py`). Under ASan a start costs
  about 20 ms, so the sanitizer and GC-stress runs sample the sweep
  (`AGENTICA_SWEEP=sampled`).
- The collector is conservative: one old pointer on a stack can keep a whole
  dropped list, and whether it does depends on the scheduler count, the data
  size and the layout of the binary. Run a memory test with
  `AGENTICA_SCHEDULERS` 1, 2, 3, 4, 5 and 8 and with several sizes, and read
  the `In-use heap` lines of `GC_PRINT_STATS=1` next to the resident memory.
  Drop the data in many separate groups, so that one pointer keeps only one
  (#2341).
- A fairness test proves that the other task made progress before the loop
  ended (`tests/fixtures/vm/gc-yield.agc`); "both tasks finish" also passes
  without fairness (#2342).
- A race test proves that the race happens. It reads `Time.monotonic_ms()` in
  the program and retries when the margins do not hold: the hand-off case of
  `tests/test_vm_task_map.py` needs the send before the deadline and the sort's
  end after it, by 30 ms each, and runs up to three times.
- To hold the CPU past a deadline, use a builtin that does not yield, such as a
  plain `List.sort` of a big list (turn cost n·⌈log2 n⌉). `sort_by` with a block
  is resumable and can be switched out between its block calls
  (`docs/vm/10-io-scheduler.md` §10.2.1, "Builtins"), so it cannot hold a
  deadline.
- `socketserver` (and so `ThreadingHTTPServer`) listens with
  `request_queue_size = 5`. A test that opens more concurrent connections sets
  `request_queue_size = 32` on its server class (`tests/test_vm_task_map.py`).
- Timing margins go through `scaled()` (`tests/agentica_test.py`): it multiplies
  a value in seconds or milliseconds by `AGENTICA_TEST_TIMEOUT_SCALE`, so a slow
  runner widens every margin together.
- Never put a system-trust context build inside a timed deadline: it reads the
  macOS keychain and can take seconds on a slow runner. Wait for the event it
  leads to (the ClientHello in `vm/tests/net_test.c`) instead. A test that
  holds the build on a FIFO opens the writer end without blocking
  (`BlockingFile.write`): the VM can end with the build still in its open, and
  a blocking open then waits for ever.
- A heavy fixture (tens of millions of steps, a limits case) stays out of
  `tests/fixtures/vm/`: every file there gets the `--max-steps` sweep,
  gc-stress and ASan. Give it its own folder and its own test module.
- A golden or test that guards a fix must fail on the code before the fix. Build
  the parent commit's binary (a worktree of the parent, then `make`) and run the
  test with `AGENTICA_VM_BINARY=/absolute/path/dist/agentica`: the product CLI
  compiles with `dist/agentica` and the programs run on that binary. Modules
  that skip under `AGENTICA_VM_BINARY` (`tests/test_vm_task_map.py`) are checked
  by removing the fix, rebuilding and running them once.
- A test of a system's own path must reach it on that system: UCRT's `fflush`
  returns at once on an empty buffer, so a Windows flush test fills the buffer
  first (`vm/tests/stdio_flush_test.c`). Read the Windows job's output before
  calling such a test done.
