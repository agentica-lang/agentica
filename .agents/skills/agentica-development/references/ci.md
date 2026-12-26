# CI, release and the copy-paste check

Read this before changing `.github/workflows/`, the Makefile or `mk/*.mk`, or
before adding VM source files, test peers or fixtures. The build and the release
need only a C toolchain (they start from `bootstrap/stage0.agcb`). Each
`mk/*.mk` file starts with a comment saying what it owns; the targets carry
comments too.

## The checks of ci.yml, sweep.yml and the release are make targets

The steps of `ci.yml` and `sweep.yml`, and the test steps of `release.yml`, call
`make` targets, so they run locally with the same command. Only setup stays in
the YAML (checkout, toolchain, caches, the `changes` job, artifact steps, the
release's `zig` install and `strip`). A new check gets a target first (in
`.PHONY`, with a one-line comment), then a step that calls it.

- The bootstrap (`stage1` to `stage3`, `fixed-point`) is described in
  `mk/bootstrap.mk`. `dist/agentica` carries the files of `stdlib/CORE` as
  `internal/compiler/<path>`; a new import in that core needs a line in
  `stdlib/CORE` (`tests/test_stdlib_modules.py` checks it).
- `dist/agentica` is a real rule over every `.agc` under `compiler/`,
  `stdlib/*.agc`, `VERSION`, the VM objects and stage0, so a pull never leaves a
  stale binary. `cli`, `bdd-driver`, `exe` and `vm` stop with a message.
- The CLI's option and diagnostic forms are one golden of the whole output,
  messages included: `tests/fixtures/cli/forms.json` (`make goldens` rewrites
  it; the diff is the review).
- `test` and `test-slow` run one pytest process per module (`-O` needs GNU make
  4.0, so macOS jobs use `gmake`). `PY_ALONE` modules run only when named. A
  directory in `TESTS` adds only its own `test_*.py`; in the slow tier only
  those that mention `slow` or `hypothesis` (`SLOW_MODULE_PATTERN` of
  `mk/test.mk`), since the others would skip every case. A module named in
  `TESTS` always runs, and a directory that selects nothing fails.
  `tests/test_ci_tools.py` fails when a module outside the pattern has a slow
  case or uses `SLOW`, so such a module needs the word `slow` or `hypothesis`.
  `AGENTICA_RACE_REPEATS` and `AGENTICA_HEAVY_RACE_REPEATS` (default 3) set the
  slow-tier repeats of the multicore race cases; the weekly sweep runs them 20
  times. The slow tier draws 300 Hypothesis examples by default (the case
  differential 150, the poll property 200); `AGENTICA_HYPOTHESIS_SOAK=1`, set by
  the `properties` job of `sweep.yml`, restores 1000, 400 and 500.
- Test helpers are in `tests/agentica_test.py`. A missing tool or binary fails
  when `CI` is set, and skips locally.
- Property tests (Hypothesis): `references/property-tests.md`.
- Timeouts, three layers, all stretched by `AGENTICA_TEST_TIMEOUT_SCALE`
  (default 1; CI sets 4): one test (SIGALRM, 120 s, 900 s for `@slow`;
  `@timeout(seconds)` overrides; `faulthandler` kills the module 30 s later);
  one module (`MODULE_LIMIT` of `mk/test.mk`: 600 s, 1800 s slow); and the job's
  `timeout-minutes`, which must exceed the module limit times the scale. A
  deadline a correct run must beat uses `scaled(seconds)`. A deadline the test
  expects to fire, or a bound that measures the product (`LIMIT_MS` of
  `test_vm_latency.py`), stays unscaled. Step deadlines stay under the 30 s
  scenario deadline of `agentica test`.
- The two static checks of the tests job (`check-compiler` takes 55-90 s,
  `fmt-check` under 15 s) have their own `timeout-minutes` (10 and 5) and run
  under `tools/step_watch.py`: past `--after` (180 s and 60 s, well under
  the timeouts) it prints the process tree and the kernel wait of each thread
  to stderr (#2047), then keeps waiting.
- `make tests KIND=fast|files|slow|all` selects a group (`DOCKER=1`, `WINE=1`;
  `TESTS=` narrows only host fast and slow runs).
- The destructive filesystem group (`ISOLATED_PY_TESTS` of `mk/test.mk`) never
  runs on the host: locally only in Docker (`tools/docker-tests.sh`: read-only
  root, no network, bounded), in CI through `make test-remove-actions` on a
  GitHub-hosted runner. Wine runs of this group are compatibility checks, not
  proof of NTFS, ACL or reparse-point behavior.
- `vm-layers` compiles each `vm/*.h` alone and runs `vm/tools/check-layers.sh`
  (`docs/vm/15-layers.md` §15.5). A new `vm/*.c` file goes in one list of that
  script.
- `vm-sanitize-build`, `vm-sanitize-test` and `vm-diff-test` do not depend on
  `dist/agentica` on purpose: they test the binary an earlier step built.
  `AGENTICA_VM_BINARY=path` makes the Python tests use another binary.
  `AGENTICA_COMPILE_BINARY=path` makes only `compile_agc` use another one (the
  sanitizer and GC stress jobs compile with the release binary and run on the
  other build). Trade-off: ASan then runs the front end only in
  `make fixed-point` and in the tests that use `cli()`, not for every fixture.
- `VM_OS` is the target platform (`Windows_NT` for the cross build); `OS` stays
  the "is the host Windows" test.
- `windows-docker-check` runs the C tests and the Windows `platforms.yml`
  modules under Wine; no CI job calls it, and Wine is no substitute for native
  Windows (process creation, UTF-16 command lines and symlinks can differ).

### Refreshing stage0

`bootstrap/stage0.agcb` is a checked-in stage2, the only seed of the build (over
8 MB: refresh it only when needed). Refresh it after a change that the old
stage0 cannot compile or load (the `stage1` recipe says so), and before a
release.

- (a) The old stage0 still compiles `compiler/`: run `make fixed-point stage0`,
  check that the diff is only that file, run `make` again (it must build from
  the new file), and commit it.
- (b) It cannot (a syntax or builtin that `compiler/` itself uses, or a new
  bytecode format): split the change in two PRs. Stage0 also compiles the `std/`
  modules that `compiler/` imports and the prelude, so a new syntax needs the
  refresh before any of them uses it too (`compiler/io/native_artifact.agc`
  imports `std/http`, so a new builtin that `std/http` uses is case (b)). The
  first adds the feature without using it in `compiler/` and refreshes stage0;
  the second uses it. To rename a builtin that `compiler/` calls, the first PR
  keeps the old name as a catalog row whose key is the new one, plus the old C
  key for the base stage0; the second removes both. When that is not possible,
  compile `stage1` with another binary built from the parent commit, and say so
  in the PR: `make stage0 STAGE1_COMPILER="path/to/agentica"`. A new bytecode
  format needs the old VM to run the new compiler once by hand; the PR that
  changes the format writes the commands.

Before you call a change (b), look for a form of the `compiler/` code that both
the base stage0 and the new rules accept (check it with a binary built from
master); then it is (a). A rewrite script keyed on an old marker skips the
files without it, silently: count the files it changed.

A row whose **type** changes (`List[Int]` to `Bytes`), not only its name, cannot
keep the old name: no source compiles against both types. Keep the old C key for
the base stage0, and add the new catalog rows with new C keys in the first
commit. Run `make stage1` at that commit and copy `build/stage/stage1.agcb` to
`I.agcb`, the intermediate front end. Later commits change the call sites. Then
refresh stage0 with:

```sh
make stage0 STAGE1_COMPILER="build/vm/release/bootstrap/agentica --front-end I.agcb"
```

After the refresh, run `make fixed-point` and `make` as usual. A later PR
removes the old keys once no stage0 imports them.

A PR that changes stage0 runs `make stage0-check BASE_STAGE0=<base stage0>` in
the `checks` job (`mk/bootstrap.mk` says what it compares). It checks the merge
commit, so when another `compiler/` change lands first, merge master and refresh
again. The same holds after any `VERSION` change on master (a release, a patch
or its forward-port): the version is in the stage0 bytes. Case (b) cannot pass
it: say so in the PR, and the owner approves by hand.

## Windows console

`tests/test_windows_console_stop.py`, `test_vm_stop.py` (Ctrl+C through a pseudo
console, `run_on_console` of `tests/windows_console_support.py`),
`test_windows_handle_counts.py` and `test_windows_process_cleanup.py` need a
native Windows console; Wine skips them. A new process group turns Ctrl+C off (a
parent in one hands "ignore Ctrl+C" to every child), so the stop tests send
Ctrl+Break (exit 149, 128 + `SIGBREAK`); libuv reports both through one
`uv_signal_t`. Cleanup cases that run everywhere use a Python child, the
PowerShell process list, or a copy of `node.exe` on Windows, because the VM
starts only `.exe` and `.com` files there.

After changing Windows stdin handling, check on a native terminal (it does not
block CI): run a program that prints `waiting`, flushes and prints `IO.gets()`,
with `dist/agentica.exe` and stdin not redirected.

1. Type `hello` and Enter at `waiting`: `ok("hello")`, exit 0.
2. Press Ctrl+C at `waiting`: a prompt return, no read-error diagnostic, no
   surviving VM. libuv handles the signal on the loop even if `_read` stays
   blocked on the reader thread; retrying an interrupted `_read` must not be the
   signal handler.

## Pull requests (`.github/workflows/ci.yml`)

The job graph and the reason for each job are in the comments of the YAML and of
`.github/actions/use-build` (one `build` artifact, unpacked and re-dated so make
rebuilds nothing; the log line `no file of dist/ or build/ changed` is the
proof). These are the rules they do not show.

- Linux runners are pinned (`ubuntu-24.04`), never the floating `latest`
  label: it moved to 26.04, whose `apt-get update` lacked the Ubuntu archives
  (`libgc-dev` not found). Moving to a newer image is a deliberate change.
- Compile gate: `build` (the VM and the C tests, `-Werror`) is the first job;
  every job that compiles on its own (`sanitizer-build`, `tsan-build`, `lint`,
  `jit-arm64`) needs it, so one compile error fails one job. Keep
  `fail-fast: false` in matrices. An aggregator (`test`, `vm-sanitizers`,
  `conformance all-systems`) must fail, not pass as skipped, when the gate
  failed (`vm-sanitizers` needs `build` for that). A new job that compiles
  needs the gate.
- `build/vm/flags` is shared by all build modes, so after a job runs another
  mode (`make vm-tsan-run`, `make vm-gc-stress`) make links that mode's
  binaries again. A job must not build two modes in a row and then use the
  first: its binaries would be relinked, and through the first binary of the
  bootstrap the stages would run again (about 45 s in sanitizer mode).
- **TSan and native peers.** `make vm-tsan-native` runs the native-call,
  native-module and FFI modules on the TSan binary at the counts of
  `TSAN_NATIVE_SCHEDULERS`: the `tsan-native` job runs 4 (about 8 minutes) and
  `sweep.yml` runs 2. `vm-tsan-run` leaves those modules out, and also
  `tests/test_bdd.py` and `tests/test_cli_coverage.py`, which `sweep.yml` runs
  with `make vm-tsan-sweep`. When the VM under
  test is that binary, `shared_library` of `tests/test_vm_native.py` builds each
  peer with clang and `-fsanitize=thread`, so a race in a peer's C fails the
  run; the target sets `AGENTICA_TSAN_PEERS=1`, which makes the module fail
  at import if the peers would be built without TSan. A library that TSan itself
  loads, such as the finalization hook, passes `sanitize=False`. An intended
  race stays out of the peers that the run loads: behind a `Native.mutex()`
  (`peer_racy_add`) or in a program of its own (the TSan control
  `tsan_finalize_control.c`). A change under `tests/fixtures/native/` or to
  `examples/ffi/*.c` runs the C half.
- **Check names.** Code PRs need `ci.yml` green on the head: `test` (the
  Linux tests) and `vm-sanitizers` (the C half, which passes when C did not
  change). The shard jobs behind them (`fast tests (1/2)`, `build`) are not
  names to require. Site examples is needed too when the PR touches
  `site/content/`. Docs-only PRs skip `ci.yml` and `platforms.yml` and do not
  wait for CI. With `watch-ci`: `--sha <head>`, and when Platforms runs also
  `--require 'conformance (macos|windows)'` (a PR has no macOS Intel job: that
  pattern matches macOS ARM and Windows). A timing assertion of
  `vm/tests/loop_test.c` can flake on macOS: rerun once (`gh run rerun ID
  --failed`) and say so.
- **Shards.** `tools/shard_tests.py` splits the modules longest first with the
  seconds of `tests/shard_weights.txt` (a module that is not listed counts as 1
  s). The weights come from a CI run: when a module gets slow or a new one is
  big, copy its `... passed in Ns` time from the log into the file. Changing `N`
  in `ci.yml` needs no other change. `tests/test_vm_multicore.py` takes about
  140 s in the slow tier alone, so that tier cannot go below it without
  splitting the module.
- **Four schedulers.** A VM runs on one scheduler per core unless its test
  pins a count, and the Linux runners have four cores, so `make test` in the
  fast shards already runs the TCP, TLS, HTTP, process and BDD modules on four
  schedulers; the fast jobs fail when `nproc` is below four.
  `make test-multicore-modules` pins four on any machine (Platforms runs
  `test-multicore-modules-if-needed`, which skips it on a four-core runner,
  where the conformance areas already ran those modules at four),
  `make test-shared` pins one.
- **UI mode.** `make test-main-thread` runs the modules where the thread of the
  VM shows with every VM off the main thread; Platforms runs it on each system.
- The vendored check is the last build step of `checks`: it rebuilds
  `build/vm/release/obj` with other flags, so nothing that builds may run after
  it.
- `make layout-check` guards `plain_turn` (the `--jit off` loop): a 128-byte
  move with the same instructions made `arithmetic` 13% slower. An intended
  change gets the `layout-change` label (it accepts only exit code 4) and the
  pinned `--jit off` numbers in the PR body; the label does not start CI:
  re-run the job.
- `tests-shared` (`make test-shared`) runs when the PR changes C (the list
  below) or any file under `tests/` except those only the front-end, CLI, std
  and BDD tests use (`SHARED_EXCLUDED` of `tools/ci_changes.py`: `test_spec_*`
  but not `test_spec_type_at` and `test_spec_partial`, `test_frontend_*`,
  `test_cli_*`, `fixtures/frontend/` but not `fixtures/frontend/catalog/`,
  `fixtures/cli/`, `std/`, `bdd/`), so a new helper or fixture runs it by
  default. `tests/test_ci_tools.py` fails when a module of `VM_PY_TESTS`, a
  helper it imports (also `conftest.py`), or a path it reads falls in an
  exclusion. Not `stdlib/` or `compiler/`: only C
  breaks a lock (an owner-approved trade-off). The `test` job expects the job
  skipped when it does not run, and success otherwise.
- The C half runs only when the merge commit changes `vm/`, the Makefile,
  `mk/*.mk`, `.gitmodules`, `.clang-tidy`, `ci.yml` or `.github/actions/` (the
  `changes` job: `tools/ci_changes.py`, tested in `tests/test_ci_tools.py`);
  keep that list in step with new C folders. A new std module that `compiler/`
  imports leaves the light path by itself (the script reads the imports).
- **Light path.** A PR that changes only portable `std/` modules (not imported
  by `compiler/`, not the prelude, `std/test`, `std/bdd`, `std/analysis`,
  `std/logger`, `std/actor` or `std/eag`), their `tests/std/`,
  `tests/test_std_<name>.py` and `tests/fixtures/<name>/` files,
  `tests/test_unit_test.py` and docs, and no `stdlib/MODULES`, runs one fast
  shard: the test modules and goldens that use the changed modules, the
  `ALWAYS` modules and `make dup-check`. `test` stays the required check; the
  `changes` job prints the list (the `std_tests` line) or why the PR takes the
  full path.
- Every job that runs tests sets `AGENTICA_SWEEP=sampled` (seed from
  `GITHUB_SHA`; a failure prints `AGENTICA_SWEEP_SEED`). `RUNTIME-TEST-TIMEOUT`
  has coverage only in the slow tier.
- A new CI job counts against the runners the organization shares with
  `platforms.yml`: merge small steps into an existing job before adding one.
- The artifacts live one day: after 24 hours, re-run all jobs of a run, not only
  the failed ones, since a shard could not download the build.
- Peers: TCP needs Node; TLS needs Node and Python 3; the goldens need Python 3
  (`tests/fixtures/channel-run.py`; `channel-run.js` on Windows).
- PR jobs use the system libgc, OpenSSL and zlib (minimums: `GC_MIN`,
  `OSSL_MIN` and `ZLIB_MIN` in `mk/vm.mk`); `warm-third-party`,
  `sweep.yml` and the release use the vendored ones. Both modes share
  `build/vm/release/obj`; a mode change forces a full rebuild.

## cchecker (`make cchecker`)

[cchecker](https://github.com/agentica-lang/cchecker) checks `vm/` for the
project rules of C (a short path never blocks, a lock is released on every
path, ownership) and runs `gcc -fanalyzer` and clang-tidy, on a compile
database of its own (`make cchecker-db`: that of `make compile-commands`
without `vm/tests/`, so every run is a full run, which checks the names of the
settings and reports a stale ignore of the rules). It is an Agentica program:
`make cchecker` clones the tag pinned in `mk/vm-test.mk` (`CCHECKER_VERSION`,
checked against `CCHECKER_COMMIT`; the release has no binary) into
`build/cchecker/`, and needs gcc 10+, clang and clang-tidy; `dist/agentica`
runs it (`make` first). Its docs are in that clone (`docs/settings.md`,
`docs/suppressions.md`).

- `cchecker.toml` holds the settings (`[library]`, `[roots]`, `[assume]`);
  `cchecker-baseline.json` holds the accepted findings. It exits 1 on a
  finding the baseline lacks. A function that runs on the loop's thread but is
  only passed through a pointer (an `agc_loop_call` step) goes in `[roots]
  short`.
- The CI job `cchecker` runs when `vm/`, the build files, `.clang-tidy` or those
  two files change, and blocks: `test` needs it (skipped counts only when it
  did not run). A clone step tries the pinned tag three times, so a network
  failure shows there (a commit that is not the pinned one fails at once).
  The step fails when cchecker exits non-zero (the JSON says which: new
  findings, a stale ignore included, or a tool error), and the print step
  fails on an empty or invalid JSON. It prints the new findings, the tool
  errors and the files not checked, and uploads the JSON of `--json` as the
  artifact `cchecker-findings`, also on a failure.
- The job pins gcc 14 and clang and clang-tidy 19, which are the reference:
  the baseline matches by message and the analyzers reword between versions,
  so a local run with other versions may differ by a finding or an unused
  ignore (`CCHECKER_FLAGS="--gcc gcc-14 --clang clang-19 --clang-tidy
  clang-tidy-19"`). Fix what CI reports from the artifact.
- A new finding is accepted in the PR that brings it, in this order: fix the
  code; a false positive of one line gets `// cchecker: ignore CODE: reason`
  next to the code (or above the function, for a rule's finding); a function
  that makes many findings for the same reason gets an `[assume]` entry with
  its reason; only a finding that stays goes into the baseline, with `make
  cchecker-update-baseline` (the diff is the review, and the PR says why each
  new entry is accepted). Each reason is one line a reviewer can check.
- Marks: `vm/cchecker.h` is a copy of `include/cchecker.h` of the pinned
  release, and its header comment says what each macro means; they are empty in
  every build but cchecker's own AST dump (`CCHECKER_AST`). Settings first
  (`cchecker.toml`); a mark is for what they cannot say. A function that takes
  or drops a lock only on some paths (by a flag or a count) gets an ignore with
  the reason.
- To move to a new release, change `CCHECKER_VERSION` and `CCHECKER_COMMIT`
  (`git ls-remote https://github.com/agentica-lang/cchecker 'X^{}' X`), copy
  its `include/cchecker.h` over `vm/cchecker.h`, run
  `make cchecker-update-baseline` and review the diff.

## Conformance matrix (`platforms.yml`)

The header of `platforms.yml` says what it runs. It runs four systems (Linux
x86_64 and ARM64, Windows, macOS ARM) on a PR whose files need them (the VM, the
build, stage0, the release tooling, the workflow and the test code that differs
by system: `PLATFORM_PATHS` of `tools/ci_changes.py`; its `systems` job prints
why). macOS Intel (the slowest runner) never runs on a PR: it runs on every push
to master and by hand (`NOT_ON_PULL_REQUESTS` of `tools/ci_systems.py`; move the
name to `NOT_ON_PUSH` to make it manual only). A push to master runs a system
unless its tree already passed: each passing job uploads the artifact
`tested-<platform>-<tree id>`, and the `systems` job of the push looks for that
name (it holds only when master did not move between the PR's last run and the
merge; else the system runs again, as it does for a PR that did not need
Platforms; a failed lookup also runs it). `conformance all-systems` runs on a
PR (without macOS Intel) and on a push that ran all five, so a PR merged over a
failed `all-systems` is not checked across systems again on the push. When it
picked a system, `systems` also builds the VM and its C tests on Linux (the
compile gate) and `conformance` needs it, so a Linux compile error skips every
system and fails `all-systems`; a compile error of another system still fails
only that system's job. Branch protection does not require
`conformance macos-x86_64`. Other PRs run none:
merge when `test` is green; master's run catches the rare gap, fixed in a new
PR at once. `gh workflow run platforms.yml --ref BRANCH` forces a run of all
five (a manual run with `openssl: system` leaves no `tested-` artifact). No
step checks or regenerates the frozen `vm/unicode_data.c`. Not in the matrix:
the Docker and Wine groups, the slow tier, sanitizers, fuzz and gc-stress
(`ci.yml`, `fuzz.yml`). A new `tests/test_*.py` must be in an area of
`tools/conformance.py` or in `EXCLUDED` with a reason
(`tests/test_conformance.py`). Run one system by hand with `make conformance`.

Skip rules, checked by the report. Every skip reason starts with a stable code,
written by the helpers of `tests/agentica_test.py` (`host_only`, `known_issue`,
`skip_if(condition, code, reason)`, `skip(code, reason)`), never by hand; the
report reads only the code:

- `SKIP-HOST-ONLY` (`host_only(condition, reason)`): the system really
  lacks a capability (POSIX signals, FIFOs, mode bits on Windows; non-UTF-8
  names on macOS). The reason names the capability and
  any counterpart test, and the (module, system) pair must be in
  `HOST_ONLY_ALLOWED`. A harness limit or a product gap is not host-only. A
  golden named `-posix` or `-windows` is host-only on the other family, and
  `make goldens` leaves it alone there (refresh it by running it on that family:
  `python3 -m tests.vm_diff_support` with `AGENTICA_FIXTURES=name`); a golden
  that differs by system is split into a shared part and those parts.
- `SKIP-KNOWN-ISSUE #N` (`known_issue(condition, number, reason)`): the promise
  holds but its test is missing, or the product has a bug. The number is in
  `KNOWN_ISSUES`, and the report lists it under "Open gaps". Remove the skip,
  the entry and the issue together.
- `SKIP-TIER`: a case of the other test tier (`tests/conftest.py`, `TestCase`).
- `SKIP-BUILD`: a case that needs a special build (GC stress, a sanitizer,
  TSan, `TRACE=0`) or that one cannot run (`other_binary()`), and
  `SKIP-HARNESS`: a limit of the test harness (a missing tool, Wine, a root
  user). Both fail the report, as a skip with no known code does: the areas
  run the stock build, the workflow installs every tool, and a hosted-runner
  limit is said in the PR, not skipped silently.

The Windows jobs set up MSYS2 with `.github/actions/msys2`, not
`msys2/setup-msys2` directly: it runs that action up to three times (waiting
60 s and 180 s) because the MSYS2 servers answer 504 now and then, and each
attempt uses its own `location`, since the action refuses a folder that exists.

A flaky test on one system: probe it there first (`repeat`, below); else loop
the suspect command alone with the Probe's `target` or `program`, then
under load (several loops beside other test loops); causes often show only
under load. If it cannot be reproduced, make the failure message carry what the
next case needs (exit code, folder contents).

## Probe (`probe.yml`)

A manual run of a branch on chosen systems: one build per system (the
linkage, the restored caches and the test settings of Platforms), then `make
probe`, which runs the chosen tests, make target or program
(`tools/probe.py`). Use it instead of debug commits through Platforms. It
runs the branch's version of the file:

```sh
gh workflow run probe.yml --ref BRANCH -f systems=macos-arm64 -f tests="tests/test_vm_bits.py"
gh workflow run probe.yml --ref BRANCH -f systems=macos -f repeat=5 \
  -f tests="tests/test_process.py::test_name tests/test_vm_tcp.py" -f k="not slow_peer"
gh workflow run probe.yml --ref BRANCH -f systems=all -f target=vm-test -f program=examples/classify.agc
```

`systems` takes the platform names of `tools/ci_systems.py` (the table
Platforms uses) or `linux`, `windows`, `macos`, `all`; `repeat` stops at the
first round that fails; `schedulers` pins the VMs' scheduler count. Follow it
with `gh run list -w probe.yml -b BRANCH -L 1`, `gh run watch ID` and
`gh run view ID --log-failed`; a failed system uploads `build/probe/` (the JUnit
files and, on macOS, the crash reports) as `probe-<system>`. The same checks
run locally: `make probe TESTS=... [K=...] [TARGET=...] [PROGRAM=...]
[REPEAT=N] [SCHEDULERS=N]`.

## Caches and `master` pushes

- The vendored release-mode OpenSSL is cached with `actions/cache` (key:
  `make -s vm-openssl-key AGENTICA_OPENSSL=vendored`). `warm-third-party` saves
  it on `master`; the PR `checks` job only restores it (a PR can restore only
  caches of its merge ref or `master`). On a miss, the vendored check skips.
- The release sets `CCACHE=`, because PR jobs can write to a shared cache.
- Every job except `test` links the system OpenSSL, sanitizer and GC-stress
  builds included: a cold sanitizer OpenSSL build took an hour on the shared
  runner. `vendored-check` (`mk/vm-test.mk`) says what a vendored binary may
  not import.
- The third-party objects follow content stamps (`make -s
  vm-third-party-key`) and rebuild only when the key changes; CI does not cache
  them, since ccache rebuilds them in under a second.
- A `master` push runs no PR checks: only `dup-check`, `warm-third-party` and
  `coverage` (`make coverage`: the C tests and the goldens on a gcc coverage
  build; the LCOV and HTML report of `vm/` is the artifact `vm-coverage`). A
  branch runs `coverage` with `gh workflow run ci.yml --ref BRANCH`.

## Other workflows

`jit-soak.yml` and `platforms.yml` describe themselves in their headers;
`site-examples.yml` and `pages.yml`: `references/site.md`. What the workflows
do not say:

- `fuzz.yml` (by hand, an hour by default): `vm-libfuzz-run` runs each input in
  the interpreter, then on Linux x86-64 with the JIT, and compares the outputs.
  The link wraps `agc_jit_mem_reserve` so each input's code memory is unmapped
  (`vm/fuzz_libfuzzer.c`). Seeds: `tests/fixtures/vm/` and
  `tests/fixtures/fuzz/`. Then `vm-libfuzz-http-run` fuzzes the HTTP parsers
  for a tenth of the time (`vm/fuzz_http.c`, seeds in
  `tests/fixtures/fuzz/http/`).
- `sweep.yml` (weekly, and by hand) runs `make sweep-full`, `make sweep-jit`
  (the JIT sweep of three tasks with every limit; the fast tier takes a sample)
  and `vm-jit-self-compile` (the front end compiles itself under `--jit on` and
  `always`, through the test-only `AGENTICA_VM_TEST_FRONT_END_JIT`), and its
  `jit-stress` job (x86_64 and arm64) runs `make sweep-jit` and the JIT goldens
  on the GC stress and ASan binaries, then `make vm-sanitize-replay`: the
  golden replay on four schedulers on the ASan binary, which the fast and slow
  tiers skip (`tests/test_vm_multicore.py`). The GC stress golden runs
  that exercise per-value allocation explicitly use `AGENTICA_GC_YOUNG=off`.
  Its `young-check` job runs `make sweep-young-check` and
  `sweep-young-check-jit`: the VM test modules with `AGENTICA_GC_YOUNG=check`,
  and the same with `AGENTICA_JIT=always`.
  Its `tsan` job runs `make vm-tsan-sweep` and `make vm-tsan-native` on two
  schedulers, and its `libfuzz` job runs `make vm-libfuzz-run` for 60 s and
  `vm-libfuzz-http-run` for 20 s (pull requests ran them before). Read the
  Monday run: TSan findings in the BDD and coverage modules and in the
  two-scheduler native run, and libFuzzer findings, show up there, not on PRs.
- `jit-soak.yml` is the only daily schedule (`make test-jit-off`:
  `AGENTICA_JIT=off`). A canary in `tests/test_vm_jit.py` fails if the variable
  stops reaching the VMs. A test that needs one mode passes `--jit` itself (the
  flag wins).

## Release (`release.yml`)

The header of `release.yml` lists the five packages and how each is built from
stage0 (vendored libgc, OpenSSL and zlib; Linux: pinned `zig cc` against glibc
2.28; macOS: ad hoc `codesign`, no notarization). The steps are `mk/release.mk`
targets (`release-check`, `release-package`, `release-smoke`; run them locally
before a release tag); the Linux jobs also run the full golden sweep,
`test-distribution` and the examples.

- `make release-check` (`tools/release-check.sh`) checks the stripped binary:
  the architecture, no import of `libssl`, `libcrypto`, `libgc` or `libz`, the
  glibc floor (`objdump -T`, OpenSSL's symbols included) or the Mach-O `minos`
  (a link target, not proof that every API is safe on macOS 12), and the
  hardening. A change of a floor or of the allowed DLLs goes there.
- `ZIG_VERSION` and `ZIG_SHA256` pin the Linux compiler; macOS builds use
  `MACOSX_DEPLOYMENT_TARGET=12.0`; the two macOS jobs share the steps of
  `.github/actions/macos-package`. The `collect` job checks that exactly the
  five archives of `VERSION` exist and writes `SHA256SUMS`. One exception:
  `macos-arm64` is a job of its own whose first step uploads the artifact
  `started-macos-arm64`. When its result is `abandoned` (cancelled on the job
  page) and `collect` finds no marker, GitHub gave it no runner: `collect`
  accepts four archives, lists those four and writes the missing-archive
  note. `abandoned` is what `needs.<job>.result` reported on run 48102747251
  (2026-12-08); the contexts page does not list it. A `failure`, an
  `abandoned` or `cancelled` after the marker (a timeout: the docs say GitHub
  "cancels" such a job), no marker folder given, a result the script does not
  know (exit 1, naming it), or any other missing archive refuses.
- A `zig cc` link takes a helper it lacks from zig's `compiler_rt`, one object
  that also defines a stack protector with a constant canary, which then
  replaces glibc's. On Linux arm64 `__clear_cache` was such a helper, so
  `vm/jit/mem_posix.c` defines it; release-check fails when `__stack_chk_fail`
  is not glibc's.
- `tools/release.py package` writes the reproducible archive (the binary is
  not); a new third-party library adds its license to `LICENSE_FILES` there.
  `tools/release.py smoke` runs the extracted binary from a path with spaces
  and non-ASCII letters, with a system-only `PATH`. Last, on Linux and
  Windows, it builds a program with `build --exe` (also with `--no-source`),
  moves the package away and runs the files from another folder: `std/`,
  arguments, exit status, TLS on loopback, a limit on the added size and, with
  `VM_GLIBC`, `release-check.sh` on each file. On macOS it expects
  `BUILD-SYSTEM`. The signature of a built Windows file is tested in
  `tests/test_cli_build.py` (Platforms), not here.
- `publish` runs only for a tag push equal to `VERSION`, after `collect`
  passes, and creates the GitHub Release with empty notes, or with the
  missing-archive line when no runner took `macos-arm64`. `collect` and
  `publish` use `if: ${{ !cancelled() }}` so they run after a job that did not
  succeed; the script decides, not the YAML.

Before merging a change to `release.yml`, the packaging tools or the binary
format, dispatch a dry run: `gh workflow run release.yml --ref BRANCH` (it only
uploads; `agentica-release`).

`VERSION` (one line, no `v`) is the single source of the version: C gets it as
`AGC_VERSION`, the front end as `Settings.version` (`--version V`), and each
`.agcb` header carries it. Keep it equal to the Git tag. Cutting a release:
`.agents/skills/agentica-release/`.

## Copy-paste check (jscpd)

`make dup-check` runs jscpd over C in `vm/` and Python in `tests/`
(`.jscpd.json`). CI fails on any clone not in `.jscpd-baseline.json`. Remove the
copy instead of growing the baseline; a reviewer rejects a PR that grows it.
After removing old clones, refresh it with `make dup-baseline`.
