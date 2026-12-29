# VM build, submodules, sanitizers and platforms

Make targets, the third-party submodules, sanitizers, fuzzing and portability.

Read first: `references/vm.md`.

## Commands

`make help` and the comments of `mk/*.mk` list every target. The ones that need
a note:

```sh
git submodule update --init          # bdwgc, yyjson, libuv, picohttpparser, openssl, libffi, asmjit
make                                 # dist/agentica from bootstrap/stage0.agcb (Linux: system libgc, OpenSSL 3, zlib via pkg-config; Debian: libgc-dev libssl-dev zlib1g-dev pkg-config)
make AGENTICA_GC=vendored            # libgc from the submodule, static (release, GC-stress, non-Linux hosts)
make AGENTICA_OPENSSL=vendored       # OpenSSL from the submodule, static, built once per mode (needs Perl; a few minutes the first time; the release)
make AGENTICA_ZLIB=vendored          # zlib from the submodule, static (release, non-Linux hosts)
make -s vm-openssl-key AGENTICA_OPENSSL=vendored   # OpenSSL build key; CI caches by its hash (vm-third-party-key: the others)
make AGENTICA_ASMJIT=off             # without AsmJit (auto: Linux x86-64 and arm64 with a C++20 $(CXX); on: fail when it cannot be built, the release)
make vm-asmjit-test                  # the JIT's tests and the goldens with AGENTICA_JIT_GENERATOR=asmjit
make SANITIZE=1 && make vm-test SANITIZE=1   # clang ASan+UBSan, no GC (calloc, never free)
AGENTICA_VM_TRACE=all AGENTICA_VM_TRACE_FILE=./t.trace dist/agentica run -- prog.agcb   # sched,io,proc,tls,loader,gc
AGENTICA_VM_TRACE=profile dist/agentica check compiler/front_end.agc   # step profile at the end; folded stacks and System.Profile.measure: agentica-programming, references/performance.md
make vm-libfuzz-run LIBFUZZ_TIME=300 LIBFUZZ_JOBS=2   # coverage-guided run; failures in build/vm/libfuzz/crashes/ (docs/vm/11-build-ci-supply-chain.md, Fuzzing)
make vm-libfuzz-http-run LIBFUZZ_TIME=300   # the HTTP head and body parsers (vm/fuzz_http.c); failures in build/vm/libfuzz/http/crashes/
make vm-gc-stress                    # GC_STRESS=1 (collect every 64 allocations), vm-test and the goldens
make coverage [COVERAGE_CC=clang]    # COVERAGE=1 build, vm-test and the goldens (COVERAGE_TESTS): build/coverage/lcov.info and html/ (genhtml), vm/ without third_party and tests
                                     # only a normal end of the VM writes its counters: a signal exit, abort() or _Exit loses that run's
make vm-tsan / vm-tsan-run / vm-tsan-native   # TSAN=1 build, no libgc: the threaded C tests / tests/test_vm_multicore.py / the native modules with TSan-built peers
make goldens FIXTURES="name ..."     # rewrite tests/fixtures/vm/**/*.expected (all, or only those fixtures; an unknown name exits 2); review the diff
make vm-golden-check FIXTURES="name ..."  # the CI golden check (3 formats, sweep, sidecars, stack files) for only those fixtures
make vm-lint CLANG_TIDY=path         # clang-tidy 19+ over vm/*.c and vm/tests/*.c; any warning fails
make compile-commands                # compile_commands.json (gitignored) with this mode's flags, for clangd and analyzers
```

- The `changes` job decides when the C half runs: `references/ci.md`.
- `agentica file.agc` (the front end compiles in memory and hands the bytes
  to a new runtime), `agentica run [FLAGS] -- file.agcb` (`dist/agentica run`
  alone lists the flags) and the hidden `--driver-pid` and `--embedded`:
  `docs/vm/08-loader-and-cli.md` §9 and `references/vm-core.md` ("Launch").
  `agentica test` runs the BDD driver (`references/bdd.md`). A new VM option
  goes in `agc_launch_parse` and in the pass-through list of the front end
  (`compiler/app/cli_options.agc` and the hand-off check in `vm/agentica.c`). A
  new builtin goes into `VM_BUILTINS` with its C implementation.
  `AGENTICA_VM_BINARY` is a test knob only (the Python tests run that build of
  the binary: the GC stress, the vendored link, a sanitizer build).
  `tests/test_vm_diff_8.py` checks the CLI against the goldens.

- Each mode compiles once into `$(VM_BUILD)/obj/` and links every binary from
  there, through ccache when it is there (`CCACHE=` turns it off when a ccache
  setup fails); the header of `mk/vm.mk` says how. A new `vm/*.c` file goes in
  `VM_SRC` only.
- Golden tests (`docs/vm/README.md` §1, `docs/vm/12-testing.md`
  §12.1): `tests/test_vm_diff_1.py` … `test_vm_diff_8.py` (unittest) run each
  fixture of `tests/fixtures/vm/` on the VM and compare exit code, stdout,
  program stderr and diagnostic code with its `<name>.expected`, plus a
  `--max-steps` sweep. Shared code is in `tests/vm_diff_support.py`; each
  shard takes a fixed share of the fixtures so `make test-py` runs them in
  parallel. The fixtures are compiled by the product CLI (`compile FILE -o
  OUT`), never in process. When behaviour changes on purpose, `make goldens`
  rewrites the expected files from the VM; commit them, and the PR diff shows
  the change for review.
- One fixture: `make vm-golden-check FIXTURES="list-sort-runs std-binary"` runs
  the shard code (`check_fixture`; `check_runaway` for `step-limited/` names,
  stack-trace sidecars included) for only those fixtures;
  `make goldens FIXTURES=...` rewrites only their `.expected` and `.stack.*`
  files. The list is space or comma separated, names without `.agc`, passed as
  `AGENTICA_FIXTURES`; a name that matches no fixture exits 2, and
  `vm-golden-check` without `FIXTURES` exits 2. Sidecars next to `<name>.agc`,
  read by `Fixture.of`:
  - `.stdin`: raw bytes fed to the program's stdin (`.gitattributes` marks them
    binary so CRLF survives); a file in the golden batch, a pipe in the step
    allowance run and the extras.
  - `.args`: a list of double-quoted strings (the harness reads them with a
    small regular expression) passed as program arguments; `"@tmp"` becomes a
    fresh empty directory per run, and that path is turned back into `@tmp` in
    the output before the comparison; `"@fixtures/x"` the path
    `tests/fixtures/x`. File fixtures (`files-*`) use `@tmp` and long
    timeouts, and never touch paths outside it.
  - `.env`: a list of `("NAME" . "value")` string pairs added to the environment
    of every VM run of the fixture (`system-env.env`); a program reads only the
    names it lists and never prints the whole environment.
  - `.channel`: the golden run goes through `tests/fixtures/channel-run.py`
    (`channel-run.js` with Node on Windows), which hands the VM a channel at
    fds 3 and 4 (`AGENTICA_CHANNEL=3,4`), sends the first line of the file and
    one more after each line the VM sends back, and prints the child's stdout as
    it is and each channel line as `channel> ` and the line. The `test-*`
    fixtures use it; a fixture of the `agentica test` modes (`--agentica-test
    run`) without a `.channel` file is the no-channel case (`test-no-channel`).
  - `spawn-denied` name prefix: runs with `--deny-run`. A `process-` fixture's
    children must be on every CI runner (`/bin/sh`, `cat`, `sleep`) and must
    end or be closed.
  - `HEAVY_FIXTURES` (in `tests/vm_diff_support.py`): fixtures pinned to a
    shard; the others rotate over shards 1 to 7 and shard 8 runs the extras. A
    new costly fixture may need an entry.
  - `step-limited/<name>.agc`: runaway loops, golden taken at
    `--max-steps 500`, checked at 1 to 5, 50 and 500, with no step count. The
    sweep cannot see an ignored limit: add a runaway program there for each new
    loop or call construct (it prints nothing after the loop).
  - `<name>.stack.plain`, `.stack.ai`, `.stack.json`: expected stderr of the
    stack-trace fixtures in the three formats, checked by the shard of the
    fixture (`STACK_FIXTURES` and `STACK_RUNAWAYS` in
    `tests/vm_diff_support.py`; `make goldens` rewrites them).
- The `tests/test_vm_diff_*.py` shards need a built VM (`make test` builds it;
  `make vm-diff-test` does not): a local run skips them when it is missing, and
  CI fails (`AGENTICA_REQUIRE_VM=1`). `AGENTICA_FIXTURES` filters only `make
  goldens` and `make vm-golden-check`. Each shard runs the fixture with `--json`
  and compares exit code, stdout, stderr without the final JSON diagnostic line,
  and the diagnostic code with the golden; one more run each in the plain and
  `--ai` formats must match exit code, stdout and program stderr and name the
  same code. Crash lines carry the fixture's path, so `unfixture` replaces
  `tests/fixtures/` with `@fixtures/` first.
- The `--max-steps` sweep, around the golden's step count T (the smallest limit
  that finished when `make goldens` searched for it): each limit must give the
  golden outcome, or exit 1 with `RUNTIME-STEP-LIMIT` and output that is a
  prefix of the golden's; once a limit finishes, larger ones must too
  (`check_sweep`). A run under `T + max(10, T / 10)` must finish
  (`check_step_allowance`, which catches over-charging). So a change that
  adds a few steps passes CI with the old count, and a later `make goldens`
  rewrites that count on an unrelated branch: keep it out of that PR. With
  `AGENTICA_SWEEP=sampled` (the `test` and ASan jobs and `make vm-gc-stress`)
  each fixture runs only some limits, drawn from `AGENTICA_SWEEP_SEED` (else
  `GITHUB_SHA`); a failed limit names the seed: rerun with it. Local `make
  test`, the release and the weekly `sweep.yml` keep the full sweep.
  `AGENTICA_SWEEP=ends` (`make test-shared`) runs only the ends, as do the
  fixtures of `ENDS_ONLY_FIXTURES` in every mode. A fixture whose steps change
  with the kernel is in `KERNEL_TIMED_FIXTURES`: no limit at `T` or `T - 1`, no
  step allowance, its last limit is `16 T`, and `make goldens` keeps the count
  its golden has (the reason is in `tests/vm_diff_support.py`). Make a fixture's step count
  independent of time first: wait on a channel, never loop with `Task.sleep`
  until something changes, read a known size with `read_line` (not a
  `recv_bytes` loop), and leave no producer with a timer running when `main`
  returns.
- A new fixture needs its golden: run `make goldens`, read the new `.expected`
  by hand, and commit it; a changed golden is a reviewed behaviour change. `make
  goldens` refuses a run that timed out, died by a signal or ends in
  `RUNTIME-INTERNAL`, and names `.expected` files with no `.agc` next to them.
  Every test program gets `LC_ALL=C.UTF-8` and `LANG=C.UTF-8` (`vm_environment`
  in `tests/agentica_test.py`), so OS error text is the untranslated C text.
  Sweep and runaway runs time out after 60 seconds (recorded as 124). Fixture
  stdin comes from a file; pipe stdin is covered by the extras of shard 8 and
  the CLI tests.
- `-Wall -Wextra -Werror` and the hardening flags apply to `vm/*.c` and
  `vm/jit/asmjit_emit.cc` only. The third-party objects (`gc.o`, `yyjson.o`,
  picohttpparser, libuv, AsmJit; flags in `mk/vm.mk`) follow only their own stamps (`build/vm/gc-flags`,
  `$(VM_BUILD)/third-party-flags`, the output of `make -s vm-third-party-key`),
  not `build/vm/flags`, the Makefile or the source mtimes, so `TRACE` does not
  rebuild them and a CI cache hit stays valid. Compile them only through the
  `YY_COMPILE`, `PICO_COMPILE` and `UV_COMPILE` variables, so a new flag changes
  the stamp. yyjson is built with `YY_DEFS` that turn off everything but the
  reader, and only `vm/json.c` includes `yyjson.h`.
- Platforms: `mk/vm.mk` picks Linux, macOS or Windows (MSYS2 UCRT64) in one
  block; every binary target ends in `$(EXE)`, and `vm/agentica.rc` (the
  `longPathAware` manifest) replaces MinGW's default on Windows. The
  `platforms.yml` matrix is in `references/ci.md`; platform code follows
  "Platform code" in `references/vm-c.md`.

## Submodules

Under `vm/third_party/` (`git submodule status` shows the pins). `openssl` is
built static per mode only with `AGENTICA_OPENSSL=vendored`
(`docs/vm/10-dependencies-and-platforms.md` §10.0); `yyjson` builds only its
reader; `picohttpparser` is included only by `vm/http_pico.c`.

To bump one (bdwgc, libuv, yyjson, picohttpparser, openssl): check out the new
tag inside `vm/third_party/<name>`, then `git add vm/third_party/<name>` (the
index keeps the old commit otherwise) and rebuild with the vendored mode. Then
rerun the sanitizer and diff tests, plus the area's own: the Linux source list
against `UV_NAMES` for libuv, `vm/tests/http_parse_test.c` and the HTTP goldens
for picohttpparser, the TLS tests for OpenSSL (a 3.5.x tag).

AsmJit has no tags: take a commit of its `master`, and read what changed in
`asmjit/core`, `asmjit/x86` and `asmjit/arm` since the pin. Then rerun
`make vm-test` and `make vm-asmjit-test`, look at the size of the binary, and
build once with the `zig cc` of the release and `AGENTICA_ASMJIT=on`.

A bdwgc pin change also compares the collector of the old pin and the new
one, both built with `AGENTICA_GC=vendored`: keep a copy of the old binary,
move the pin, rebuild, and run the comparison.

```sh
make AGENTICA_GC=vendored && cp dist/agentica /path/to/old-agentica
# move vm/third_party/bdwgc to the new pin and git add it
make AGENTICA_GC=vendored
make gc-compare OLD=/path/to/old-agentica    # NEW defaults to dist/agentica
```

Paste its table in the PR, and explain a rise the table flags (collections
above 1.25 times the old ones + 1) before the pin moves. The 0.45.2 entry of
`CHANGELOG.md` is the case that set this gate.

## Gotchas

- Checking out a branch without the submodule warns `unable to rmdir
  vm/third_party/bdwgc`; run `git submodule update --init` after switching
  back.
- Under ASan, Boehm is off (`-DAGC_NO_GC`); GC bugs need the GC-debug stress
  run (`make vm-gc-stress`), not ASan.
- Portability: keep driver platform code in `vm/launch.c` and the platform block
  of `mk/vm.mk`; VM platform code follows "Platform code" in
  `references/vm-c.md`. `#ifdef SIGPIPE`, not `#ifdef _WIN32`,
  guards the signal. `_Exit` is C11; mingw-w64 still provides `write`,
  `open`, `read`, `fstat` and `ssize_t` with `-std=c11`, but its `struct
  stat` has a 32-bit `st_size`, so Windows uses `_fstat64`. Windows opens
  files through libuv (`vm/file_io.c`, UTF-16 underneath), never through
  `open` (ANSI code page).
- Two libgc builds: Linux links the system libgc, macOS and Windows the
  vendored bdwgc (`AGENTICA_GC_DEFAULT` in `mk/vm.mk`), so a GC fault may show
  on one family only; build Linux with `AGENTICA_GC=vendored` to compare. The
  mode is not remembered: pass it to every make command or export it.
- libgc's `USE_MUNMAP` needs `USE_MMAP`, which it sets by itself on x86-64
  glibc but not on Linux arm64. After a change to the flags of `GC_COMPILE`,
  compile `vm/third_party/gc_build.c` for the other systems before the PR
  (`zig cc -target aarch64-linux-gnu`; macOS needs CI) (#2341).
- libgc without `NO_EXECUTE_PERMISSION` maps writable and executable pages, and
  macOS on arm64 aborts with `Cannot allocate executable pages` as soon as the
  heap grows (the loader test does).
- Windows has no `ucontext`: a test whose native module switches stacks is
  `host_only` there (`tests/test_spec_package_native_build.py`).
- libgc 8.2 records a blocked thread's stack start as the frame address of
  `GC_do_blocking`. Built by clang without `getcontext` (macOS), it inlines
  the save of the callee-saved registers below that address, so a value kept
  only in a register across `an_blocking` was collected (macOS x86_64).
  `agc_gc_blocking` saves the registers in a frame of its own first. Linux
  shows the bug with the vendored libgc built by clang with `-DNO_GETCONTEXT`
  added to `GC_COMPILE` (`mk/vm.mk`).
- `.gitattributes` keeps LF on checkout (GitHub's Windows runners set
  `core.autocrlf`). Git detects files with NUL bytes as binary; a binary
  fixture without them needs a `binary` line there.
- MSYS2 in CI has no `grep`; use `sed` or install the package.
