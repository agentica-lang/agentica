# Running

Rules of the command line that `agentica --help` does not spell out; run it for
the list of commands and flags, and `agentica COMMAND --help` for one command.

- `agentica FILE.agc ARGS` checks, then runs; `System.args()` returns ARGS (the
  words after the file are the program's). Exit 0 is success, 1 a diagnostic,
  2 bad usage or an unreadable file.
- `agentica check [PATH...]` only checks. One file prints `check ok` (with
  `--json` `{"ok":true}`, or the diagnostic). A folder, no path or several
  paths check every `.agc` file, print each failing file's first diagnostic and
  a count line, and exit 1 (2 if a file is unreadable); `--json` prints one
  object `{ok, checked, failed, files}`. A problem of an imported file shows
  once, not once per importer. A folder skips hidden folders,
  `agc_libs/`, `_build/`, the `deps/` of a project and symbolic links to files,
  as `symbol` does; `build/` is not skipped.
- `agentica fmt` formats in place; a file that does not parse is left as it is
  (exit 1). `[style]` of the nearest `agentica.toml` sets the width (default
  119) and `blank_line_after_end`. `agentica lint` suggests style changes
  (`LINT-` codes, never errors); it only parses, so run `check` for
  correctness. For CI, `fmt --check` and `lint --strict` exit 1 on a change.
- `--ai` prints a diagnostic as compact text, `--json` as one object (the last
  stderr line, after the program's own stderr). Put them before the file.
- `agentica help NAME` prints a builtin's signature, or a builtin type's
  fields or variants (`File.Info`) (unknown name: exit 2);
  `agentica doc PATH` the exported API of a file or `std/` module
  (`agentica doc DIR -o OUT`: a Markdown page per module and an index);
  `agentica help std/MODULE[.NAME]` the exports of a module or one export with
  its doc.
- `--deny-run`, `--deny-net`, `--deny-fs`, `--deny-env` and `--deny-native` make
  the blocked calls fail with `denied: --deny-X`; `--sandbox` sets all of them,
  for untrusted code. A program can start a process past one flag, so use
  `--sandbox` or add `--deny-run`.
- `--max-steps N` bounds expression and statement entries across all tasks
  (`RUNTIME-STEP-LIMIT`); it is not an I/O timeout.
- `--max-heap SIZE` (`256M`; bytes, or `K`, `M`, `G`) ends a run whose memory
  would grow past it: one stderr line with `RUNTIME-HEAP-LIMIT`, exit code 70.
  The heap starts at 32M, so a smaller size only stops it from growing. An
  `OpenSSL.KDF` call whose memory does not fit gives an error instead, and a
  buffer of `Native.memory_pointer` fails its task (`RUNTIME-INVALID-COUNT`).
  `agentica test` takes it too, as it does `--max-depth`.
- `--max-depth N` (1 to 1000000, default 10000) is how deep calls nest in each
  task before `RUNTIME-STACK-OVERFLOW` (a function of more than 16 registers can
  stop before a very large N); `agentica test` takes it too, for the tests, the
  step program and the programs under test.
- `--coverage FILE` writes the line coverage of the run as LCOV (the program's
  files, not `std/` or fetched packages), a failed run too; the JIT is off for
  that run. `agentica test --coverage` (no file) writes the coverage of the
  sources a test run ran to `coverage/lcov.info` (`bdd.md`).
- `@Native(pure)` above a `def` (or `@Native(pure, file)` as the first lines of
  a file) has a run, `test` and `compile` build it as C with the system C
  compiler (`CC`); `check` does not. Results and errors are the same, only
  faster. Mark long loops and deep recursions whose parameters are `Int`,
  `Float`, `Bool`, `List[Int]`, `List[Float]` or `Bytes`, and that use only
  those, control flow, `Int.to_f`, `Task.pass` and functions that fit too (none
  that calls `Task.pass`; one that does recurses only as its last thing). Lists
  and `Bytes` are only read (`for`, `xs[i]`, `at`, `size`, `length`, and
  `data.index(10, at).unwrap!` and `data.to_i(at, n).unwrap!` with the `unwrap!`
  right there), never built or returned; no String, Map, struct, enum, Result,
  closure or other builtin (`xs.sum`, `xs.first`). One that does not fit warns
  `AOT-UNSUPPORTED` with the reason and runs as bytecode. A tiny function that
  other code calls millions of times gains nothing. `agentica lint --aot PATH`
  lists the functions that fit and those with one reason against it: mark,
  measure, keep it if it pays.
- A long marked loop keeps its scheduler, and when every scheduler is in such a
  loop, timeouts, cancels and the end of `main` wait: count turns and pass,
  `Task.pass() if i % 10000 == 0`.
- `compile -o OUT.agcb` puts the library beside as `OUT.agcb.aot.so` (`.aot.dll`,
  `.aot.dylib`); copy the two together. No C compiler is the warning
  `AOT-UNBUILT`, and the program runs as bytecode; a failed build is tried again
  on each run. `--aot=off` turns all of it off; every `--deny-*` flag and
  `--sandbox` too. `build --exe` puts the machine code in the file, for any
  processor of the same kind, or warns `BUILD-AOT` with the reason and keeps
  bytecode (no C compiler, `-mavx2` in `CC`, a `--deny-*` flag).
- `agentica compile FILE.agc -o OUT.agcb` writes bytecode;
  `agentica run [FLAGS] -- OUT.agcb [ARGS...]` runs it, on the same Agentica
  version only. Flags go before `--` (`--max-steps`, `--max-heap`,
  `--max-depth N`, `--seed`, `--schedulers N`, `--jit MODE`, `--deny-*`,
  `--sandbox`, `--source-root DIR`, `--coverage FILE`, `--ai`, `--json`).
  `agentica compile [FILE...]` (no `-o`) fills the bytecode cache for the files,
  or for every `main.agc` under `.` outside `tests/` and `fixtures/`, and prints
  `compiled F` or `fresh F` for each (exit 1 if one fails).
- `agentica [OPTIONS] build --exe [--no-source] FILE.agc [-o OUT]` writes one
  executable (about the size of `agentica`) that runs the program where Agentica
  is not installed, on the same system and processor (Linux, macOS or Windows;
  macOS stops a downloaded one until the user allows it). The limits and
  `--deny-*` flags before `build` are fixed in it; all its arguments go to the
  program. The source text is inside (`--no-source` takes it out; names and
  string constants stay); templates and other files are not. Refused:
  `std/code`, `std/bdd` (`BUILD-CODE`), a native library that is a file
  (`BUILD-NATIVE`), native code with `--deny-*` (`BUILD-NATIVE-DENIED`), a
  `host module` call (`BUILD-HOST`).
  An `optional = true` native module is left out with a warning: its
  `Native.load` gives an error there. Never `strip` the file.
- `agentica F.agc`, `agentica compile` and `agentica test` keep the compiled
  program of each root file in `_build/bytecode/`, in the folder of the nearest
  `agentica.toml` (else beside F), and read it while F, its imports,
  `agentica.toml`, `agentica.lock` and the places the `pkg/` search looked at
  are the same (a hit has no front-end diagnostics). A folder or entry that is a
  link, not yours, or writable by others is not used (`chmod go-w` a folder you
  made). `--no-cache` skips it for one run; `AGENTICA_BUILD_DIR=DIR` replaces
  `_build/`; an unwritable folder runs without it. `--dump*`, `run` and a
  `compile` under `--deny-*` never use it. The three also share an
  entry of each compiled import there, so an edit compiles only the files that
  it changes. The first compile takes longer for it: use `--no-cache` in a CI
  job that compiles once. These, `check` and `type-at` keep checked imports in
  `_build/check/` under the same rules; the answers are the same without it.
- Scheduler threads (`--schedulers N`): `tasks.md`.
