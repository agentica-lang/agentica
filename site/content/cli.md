---
title: Command line
weight: 3
description: Every command, option and cache of the agentica program.
---

The `agentica` program runs, checks and queries Agentica programs. Each section below is one command or one group of options. For a first program, see [Getting started](/getting-started/). `agentica COMMAND --help` (or `-h`) prints the usage and the options of one command, and `agentica --help` the list of commands and the options that come before them.

## Run

`agentica FILE.agc` checks a program and runs it. Words after the file name reach the program through `System.args()`:

```agentica {mode="check"}
def main() -> Void
  for name in System.args()
    puts("Hello, #{name}!")
  end
end
```

```sh
agentica greet.agc Ana Bob    # prints one greeting per name
```

## Check and errors

`agentica check hello.agc` checks types without running and prints `check ok`. `agentica check src tests/util.agc` checks several files and folders at once (see below). Every run checks first, so a type error stops it before any output. `check` accepts a file without `main`; a run or `compile` needs `def main() -> Void`. The checker stops at the first error:

```agentica {expect="CHECK-TYPE-MISMATCH"}
def main() -> Void
  count = 1 # count is an Int
  count = "two" # error: a String does not fit
  puts(count)
end
```

```text
bad.agc:3:11 error[CHECK-TYPE-MISMATCH]
expected Int, found String

3 |   count = "two"
  |           ^^^^^
  = help: convert it with s.to_i!
```

- Exit code `1`: the program has an error. Exit code `2`: a bad command or an unreadable file.
- Codes start with `LEX-`, `PARSE-`, `CHECK-`, `RUNTIME-` or `LINT-` (the suggestions of [`lint`](#suggest-style-changes)). A runtime error also prints the call stack. See [Diagnostics](/reference/diagnostics/).
- `--ai` and `--json` print the same error for tools: `{"code":"CHECK-TYPE-MISMATCH","file":"bad.agc","range":{...},...}`. A warning, which is not an error (`PKG-NATIVE-UNBUILT`), is a JSON object with `"warning": true`, or an `--ai` block that starts with `warning`.
- One file path prints `check ok`, or its first diagnostic; with `--json`, `{"ok":true}` or the diagnostic. A folder, no path or several paths end with a count (`check ok: 3 files`, or `check failed: 1 of 3 files` and exit 1), and each failing file prints its first diagnostic (with `--ai`, under the file name). With `--json` the output is one object on stdout, `{ok, checked, failed, files}`, with `{file, ok, diagnostic}` for each file.
- A problem of an imported file is shown once, in the entry of that file when it is one of the paths, else in the first importer; the other importers are not counted as failed, and with `--json` their entry is `{file, ok: false, imports}`.
- A folder skips hidden folders, `agc_libs/`, `_build/`, the `deps/` of a project and symbolic links to files, as `symbol` does; `build/` is not skipped. A path that does not exist, or a folder with no `.agc` file, is `QUERY-USAGE` and exit 2, and no file is checked. A file that cannot be read is `QUERY-USAGE` in its entry and makes the exit code 2; the other files are still checked.

## Suggest style changes

```sh
agentica lint src    # PATH is a file or a folder, default .; --json prints one document; --strict exits 1 for any suggestion
```

```text
src/orders.agc:12:5 LINT-STRING-APPEND-IN-LOOP this loop grows a String with +, which copies the text on every pass
  help: push the pieces on a List and join them once after the loop: parts = parts.push(piece), parts.join("")
lint: 1 suggestion in 1 of 12 files
```

`lint` suggests changes from the [style guide](/style/). It only parses each file, so the imports need not exist and it reads no types. A suggestion is not an error: what is always a mistake (an unused import, unreachable code) stays an error of `check`. Each line is `file:line:column CODE message`, with the way to write it on the next line. Exit codes: `0` with or without suggestions, `1` with `--strict` and any suggestion (for CI) or when a file does not parse (its first diagnostic is printed, and the last line says `lint failed: 1 of 2 files could not be parsed`), `2` for a bad call or an unreadable file. `--json` prints one object: `ok`, `checked`, `suggestions` and `files`, an entry for each file with its `suggestions` (each has `code`, `message`, `help`, `file` and `range`, as a diagnostic does) or its `diagnostic`; the files that did not parse or read are those with a `diagnostic`. The rules, in the order of the guide:

| Code | Suggests |
|---|---|
| `LINT-PRIVATE-DOC` | no `##` doc on a private function, struct or enum |
| `LINT-REPEATED-QUALIFIED-NAME` | `import {Value} from "db"` for a name such as `Db.Value` that a file writes twenty times or more |
| `LINT-IF-CHAIN` | `case` for an `if` chain of three or more branches that test one variable against literals |
| `LINT-NEGATED-ELSE` | the positive case first, not `if not x` with an `else` |
| `LINT-BOOL-COMPARE` | `if done`, not `if done == true` |
| `LINT-SINGLE-PIPE` | a plain call, not `x \|> f()` with one step |
| `LINT-NESTED-CALL` | a pipe for three calls nested in first position, `h(g(f(x)))`, when the two outer ones are functions of the file, of a module block of it or of a module it imports, not builtins; a `try` stays on its step (`\|> try h()`) |
| `LINT-LAMBDA-CHAIN` | a pipe into methods, `xs \|> map(->(x) { ... }) \|> sum()`, for a method chain of three or more steps from the first one that passes a lambda; a name without arguments counts only as the last step |
| `LINT-TO-S-CONCAT` | interpolation, not `"n=" + n.to_s` |
| `LINT-STRING-APPEND-IN-LOOP` | `push` and one `join`, not `s = s + piece` in a `for` or `while` loop, which copies the text on every pass |
| `LINT-NESTED-WRAPPER` | one layer, not a `Result[Result[T]]` or an `Optional[Optional[T]]` that a function signature (parameters and result, also inside a `List` or another type), a struct field or a type alias writes; `try` on the inner value, or a distinct error, flattens it, and a nesting that comes from a generic (`task.await`, `list.first`) or from the type of a local is not marked; it does not follow an alias |
| `LINT-OPTIONAL-TO-A` | `value.to_a`, not a `case` with the arms `some(x) -> [x]` and `none -> []` |

It also marks a likely typo that `check` cannot call an error: `LINT-ERROR-KIND` is an `is_a?` or `kind_of?` text literal whose first part is a family of the builtins and `std/` (`io`, `net`, `http`, `archive`, ...) but that is neither that family nor one of its [kinds](/library/errors/error/), as `e.is_a?("io.notfound")`; the help names the nearest kind. A kind in a builtin family that the file does not create with `kind:` is marked, so a new kind such as `error("x", kind: "number.negative")` is known in its file. A family of your own (`db.constraint`) and a kind computed at run time are not marked.

### Functions worth a mark {#lint-aot}

`agentica lint --aot [PATH...]` prints, in place of the style suggestions, which functions with no mark could be [compiled functions](#compiled-functions):

```text
src/stats.agc:12:1 LINT-AOT-FITS checksum fits @Native(pure): mark it, measure, and keep the mark if it pays
src/stats.agc:30:14 LINT-AOT-NEARLY spread nearly fits @Native(pure), but it calls int.pow, which has no C
```

- `LINT-AOT-FITS`: the function fits and has a loop or a recursion, its own or in what it calls. A function that only listed or marked ones call is not listed, because the C of its caller includes it.
- `LINT-AOT-NEARLY`: the function has a loop or a recursion and one single reason against the mark, shown at its place. With two or more reasons it is not listed.

A fit is not always faster: a function that does little work in each call gains nothing, so mark it, measure, and keep the mark if it pays. Generic functions, `main`, tests, `std/` and fetched packages are left out. Each file has to check, as for `agentica check`; one that does not is reported and the others go on. It starts no C compiler and changes no file. `--strict` and `--json` work as above, and both codes count as suggestions.

## Look up a builtin

```sh
agentica help String.split    # `agentica help` alone lists commands and namespaces
```

```text
string.split(separator: String) -> List[String]
Split text; an empty separator gives characters.
```

A builtin type works too: `agentica help File.Info` prints its declaration, its description and its fields (or an enum's variants), as `help std/MODULE.NAME` prints a struct. `agentica help --json` prints every builtin and builtin type as one array, sorted by name; a type has a `kind` (`struct`, `enum` or `opaque`) and its `fields` or `variants`, and a function has no `kind`.

## Read a module's API

```sh
agentica doc std/queue    # a file path works too; --json prints one JSON object
```

It prints the exported declarations in source order, each with its signature and its `##` doc, and a struct's fields or an enum's variants. It only reads the file, so the module's imports need not exist. Private declarations (after `private`) are left out.

```sh
agentica doc . -o doc     # a Markdown page for each module of the folder, and doc/index.md
```

With a folder, `doc` writes a Markdown page for each module under it to the folder after `-o` (`doc/` without it), at the module's path with `.md` for `.agc`, and an `index.md`: the folder's `README.md` when there is one, then each module with the first paragraph of its doc. A page has the module doc, then each export under a heading with its name, its signature, its doc, its fields or variants, a "See:" line and a link to its source line. The "See:" line links the names that the signature writes: an export of the module, of a module of the folder that it imports, or of a `std/` module, to its page on this site. Test files (`*_test.agc`), the folders `test/`, `tests/`, `specs/` and `fixtures/`, the output folder, and what `check` of a folder skips (hidden folders, `_build/`, the `deps/` of a project) are left out. The pages are plain Markdown, readable on GitHub, or the content of a static site generator. A run writes over the pages of the same names, an `index.md` there included, and leaves the other files of the output folder alone, so the page of a removed module stays until you remove it; the README is copied as it is, so its relative links point from the output folder. A module that does not lex or parse is the answer (exit 1), and nothing is written. An output folder that holds modules of the folder, a module `index.agc` at its top, and a folder of tests only are refused (`QUERY-USAGE`, exit 2). With `--json` in front, `doc` prints `{"out": OUT, "pages": N}`.

To learn one module, `agentica help std/queue` lists its exports with the first sentence of each doc (at most about 100 characters), and `agentica help std/queue.pop` prints the signature and the whole doc of one export (a struct's fields or an enum's variants too). `--json` prints one JSON object, with the whole first paragraph as `summary`. A module or name that does not exist is `QUERY-NOT-FOUND` (exit 2); for a name it offers the closest export.

## Query the code

`outline`, `type-at`, `symbol` and `refs` answer questions about the code, for editors and agents. None of them runs the program. Each prints text, or one JSON object with `--json`. Exit codes: `0` answered, `1` the code has an error (its first diagnostic is the answer), `2` a bad question or an unreadable file. The `QUERY-` codes are `QUERY-USAGE` (bad arguments or file), `QUERY-NO-EXPRESSION` (no expression at the position), `QUERY-NOT-FOUND` and `QUERY-AMBIGUOUS-NAME`; see [Diagnostics](/reference/diagnostics/).

## List a file's declarations

```sh
agentica outline src/orders.agc    # --json prints one JSON object; std/queue works too
```

```text
src/orders.agc:3:1 struct Order
src/orders.agc:4:3 field Order.id: Int
src/orders.agc:8:1 def total(order: Order) -> Int
src/orders.agc:14:1 private def round_cents(value: Float) -> Int
```

`outline` parses its file, so the imports need not exist. A file that re-exports a name (`export Url.parse`) is also linked, so the original declaration is listed with its doc, and so is a file with `@Derive(...)` above a struct, so the struct lists its derived methods (`derived value Dot.to_row from Orm.row`; `derived` in `--json`, each with its `name`, `kind` `value` or `type`, `group` and `signature`); a file that does not link lists neither, and an import that the file does not use does not stop the link, while a module it imports that does not link (with an unused import of its own, say) does. Each line starts with `file:line:column`, like `rg`, private declarations are listed too, with `private` in front, and a re-export is written `export Alias.name`. `--json` adds the `##` doc, the signature, `exported`, the spans and the fields or variants; a module block (kind `module`) lists its declarations under `items`.

## Type at a position

```sh
agentica type-at src/orders.agc:22:14    # --json for one object; --stdin FILE:LINE:COL reads FILE from standard input
```

```text
src/orders.agc:22:9-22:19 user.email: String
src/models.agc:4:3 field email
```

Line and column count from 1, in code points (an emoji is one column). The first line is the type of the expression and its span; the next is its definition (for a builtin, its signature). `type-at` checks the file and what it imports, but needs no `main`. A type of another file is written through the import alias (`Models.User`), and one of a module block through the block's name (`Counter.State`, or `Agents.Counter.State` through an alias), except inside its own block. A local, a parameter or a loop variable has a type and a definition at its binding. A type name in an annotation or a type argument (`Models.User`) has `kind` `type` and the struct, enum or alias it names as its definition; a builtin type (`Int`, `List`) has none. A builtin (`split` in `xs.split(",")`) has no definition; with `--json` it has `kind` `builtin` and the object of `agentica help NAME --json` under `help`. A module alias (`Models` of `Models.make()`, or in its `import` line) has `kind` `module` and the imported file, at its start, as its definition.

## Find a name

```sh
agentica symbol Models.User.email src/    # PATH is a file or a folder, default .
```

```text
src/models.agc:4:3 field User.email: String
```

NAME is written as the code writes it: `total`, `User.email`, `Level.Info`, `Models.User` through the import alias of a file under PATH, `Counter.start` or `Agents.Counter.start` for an export of a module block, `std/queue.pop` or a builtin (`Map.get`). A bare name lists every module that declares it, private declarations too (a private name of a module block is found bare only). The files under PATH are linked together; one that does not link is listed under `skipped` and the others still answer. `--json` adds `kind`, `module`, `exported`, `signature`, `doc` and the spans to each match.

## Find references

```sh
agentica refs Models.User.email src/    # or: agentica refs src/models.agc:4:3 src/
```

```text
src/models.agc:4:3 definition field User.email: String
src/orders.agc:22:14 read in total
src/report.agc:31:5 construct in sample
```

The first line is the declaration. Each other line is a use, with its kind (`call`, `value`, `type`, `construct`, `read`, `pattern`, `binding`, `import` for its name in an import list, `export` for its name in a re-export (`export Models.make`), `argument` for the name of a named argument at a call, `verbose` of `check(gen, verbose: true)`, `attribute` for a derivation group in `@Derive(...)` or `@Derivation(...)` (a use of each function of the group, defined by the first), or `qualifier` for the name of a module block written before one of its names, `Counter` of `Counter.start(1)`) and the function it is in. The uses of an alias (`create(` after `import {make as create}`) are calls of `make`, while the name in the import list is `make`, not the alias, so a rename compares the span text with the old name and leaves alias uses alone. A derivation group named like one of its functions (`@Derivation(key)` above `def key`) has that name in its attributes, so a rename of the function through `refs` renames the group in every attribute too. The position can be on a use or on the declaration. Two fields with one name in two structs are never mixed. A name that several declarations answer to is `QUERY-AMBIGUOUS-NAME`; its help lists each one as `FILE:LINE:COL` for the position form. With `--json` the answer is one object, `{version, command, query, definition, builtin, references, skipped}`.

## Options

| Option | Does |
|---|---|
| `--max-steps N` | stops after `N` steps (`RUNTIME-STEP-LIMIT`). Each scheduler takes steps in batches, so the limit can trip a little late; `--schedulers 1` keeps the exact count |
| `--max-heap SIZE` | ends the run when the program's memory would grow past `SIZE`: bytes, or a number with `K`, `M` or `G` (`256M`), up to `1024G`. The run ends with one line that carries `RUNTIME-HEAP-LIMIT` (a JSON object with `code` and `message` under `--json`) and exit code 70; output still in a buffer is lost, as when memory runs out. The limit is on the collected heap of the whole process, which starts at 32M and holds what compiling the program used, so a smaller size only stops it from growing. The memory of `JSON.parse` counts, and so does that of the [`OpenSSL.KDF`](/library/text-and-data/crypto/#password-hashing) calls, but one of those that does not fit when it is made gives an error and the run goes on. An [owned buffer](/library/io-and-system/native/types/#owned-buffers-and-typed-memory) of `Native.memory_pointer` or `Native.from_string` counts until it is freed; one that does not fit stops its task with `RUNTIME-INVALID-COUNT`. Other buffers outside the heap (files, sockets, zlib) do not count |
| `--max-depth N` | lets calls nest `N` deep in each task, 1 to 1000000 (default 10000), before `RUNTIME-STACK-OVERFLOW`. A small function takes up to 200 bytes for each nested call. A task holds at most 16,777,216 values, so one of more than 16 registers can stop before a very large `N`, with the same error. A bad value exits with code 2. Callbacks that C calls keep [their own limit](/library/io-and-system/native/types/) |
| `--seed N` | makes `Random` repeat the same numbers |
| `--flush-timeout MS` | waits at most `MS` ms for file data, output, native frees and the write buffers of closed sockets at the end, then warns. Default 30000, most 86400000. Env `AGENTICA_FLUSH_TIMEOUT_MS` |
| `--schedulers N` | scheduler threads, 1 to 1024; default one per logical core. Env `AGENTICA_SCHEDULERS` (empty counts as unset). `--schedulers 1` runs one task at a time, in a fixed order. A bad value exits with code 2; `agentica test` takes only the env |
| `--jit MODE` | `off`, `on` (the default) or `always`: compiles supported operations to machine code on x86-64 (Linux, macOS and Windows) and arm64 (Linux and macOS); a call between compiled functions is a native call. Elsewhere every mode runs the interpreter; output and step counts do not change. The compiler itself runs with the JIT too on a long compile, unless this flag or the env is `off`. Env `AGENTICA_JIT`; `agentica test` takes only the env |
| `--aot=off` | neither builds nor loads the C of the functions marked `@Native(pure)` ([Compiled functions](#compiled-functions)). `--aot=on` is the default |
| `--coverage FILE` | writes the line coverage of the run to `FILE` as LCOV (`SF`, `FN`, `FNDA`, `DA` and their totals). It counts the program's files and the packages read in place (workspace members and `path` dependencies), not `std/` or fetched packages; a package's file is named as in diagnostics, such as `pkg/tools@path/tools.agc`. A line is one that starts a statement or an expression the program can step on; its count is the most times one of them ran (with `--max-steps`, the step that stops the run counts as run). The report is written when the run ends, a failed run too. A file that cannot be written fails the run (`RUNTIME-INTERNAL`), or, after a failure, adds a warning line. The JIT is off for the run. `agentica test` takes `--coverage` with no file instead ([Coverage](/library/testing/#coverage)) |
| `--deny-run` | makes `Process.spawn` and the other starts return an error that begins with `denied: --deny-run` |
| `--deny-net` | makes `TCP` and `TLS` connects and listens (so `std/http` too) return an error that begins with `denied: --deny-net` |
| `--deny-fs` | makes every `File`, `Dir` and `Path` call except `Path.join`, and `Lazy.write_lines` and `Lazy.write_bytes`, return an error that begins with `denied: --deny-fs` |
| `--deny-env` | makes `System.env` return an error that begins with `denied: --deny-env`; the locale of error texts still follows `LANG` |
| `--deny-native` | refuses a program that declares an `extern` block or calls a `Native.*` builtin before it runs (`RUNTIME-NATIVE-DENIED`, exit 2). Every `--deny-*` flag turns it on |
| `--sandbox` | all the `--deny-*` flags: use it to run code you do not trust. A program that can start processes escapes a single flag; use `--sandbox`, or add `--deny-run`. `agentica test` gives them to the test files, the step programs and the programs under test, not to its runner |
| `--native-build[=NAMES]` | builds the native modules `NAMES` (`a,b`; every module without `=`) from source and never uses their prebuilt files. Env `AGENTICA_NATIVE_BUILD` (`all` or `a,b`); both go before the manifest's `[native_policy]` (see [native modules](/library/io-and-system/native/modules/)) |
| `--native-prebuilt-only[=NAMES]` | uses only the prebuilt files of the native modules `NAMES` and never builds them; one with no file in the cache is `PKG-NATIVE-BUILD`. Env `AGENTICA_NATIVE_PREBUILT_ONLY`. A module in both flags, or in both variables, is a usage error (exit 2) |
| `--dump`, `--dump-ir` | print the checked tree or the lowered IR instead of running |
| `--no-cache` | compiles the program again and does not keep its bytecode (see [Bytecode cache](#bytecode-cache)); `check` and `type-at` neither read nor write the check cache (see [Check cache](#check-cache)) |

A flag wins over its environment variable.

Several variables have no flag. `AGENTICA_GC_HEAP` (default `32M`: bytes, or a number with `K`, `M` or `G`; `0` for the collector's own sizing, with no floor and no growth from the live data; a bad value exits with code 2) sets the heap the memory collector starts at: larger stops less often and uses more memory. The collector's own `GC_INITIAL_HEAP_SIZE` wins over it when set. `GC_FREE_SPACE_DIVISOR` (the VM uses 2; 3 uses less memory, 1 runs faster) sets how fast the heap grows. After each collection the VM also lets about twice the live data be allocated before the next one (at most 256 MiB, and less with a higher divisor), so a program that keeps a large live set collects less often, for a heap of about three times that data; `--max-heap` still bounds it. `AGENTICA_PERF_MAP=1` names compiled functions for Linux `perf` (see [Profile](/library/testing/profile/#linux-perf)).

`AGENTICA_JIT_GENERATOR=asmjit` (experimental) makes the JIT write its machine code with the AsmJit library instead of its own generator, in every mode of `--jit` that compiles. Output and step counts do not change. It works on Linux x86-64 and arm64 only; on another system, in a binary built without AsmJit, or with another value, the program does not start and the exit code is 2. Empty counts as unset.

After a memory peak, the collector returns unused heap pages to the system. It checks at each collection and releases pages in blocks left free for more than 6 collections. Set `AGENTICA_GC_UNMAP` to another number (1 to 65534) to change the wait: waiting longer saves the cost of mapping pages again if the program reuses them soon. `off` (or `0`) keeps the pages until the program ends or calls `GC.start`. `off` also avoids two failures that end the program: returning pages that it locked (`mlockall`), and mapping them again on a Windows host with little commit memory left. A bad value exits with code 2. `GC_UNMAP_THRESHOLD` takes precedence. A system libgc built without unmapping support ignores the setting.

`AGENTICA_GC_YOUNG` controls how tasks allocate memory. The default `all` applies when the variable is unset or empty in builds with libgc. Use `off` to disable per-task allocation in chunks. On Linux and macOS, `check` also detects access to released chunks. Builds without libgc default to `off`.

## Commands

| Command | Does |
|---|---|
| `check [PATH...]` | checks every `.agc` file of the files and folders named, or of the current folder with no PATH; see [Check and errors](#check-and-errors) |
| `check --stdin FILE` | checks the text on standard input as if `FILE` held it, for an editor buffer that is not saved. `FILE` need not exist, but its folder is where imports, `agentica.toml` and `agc_libs/` are found; other files come from the disk. With `--json`, the diagnostic names `FILE` |
| `lint [PATH...]` | suggests style changes; see [Suggest style changes](#suggest-style-changes). With `--aot`, lists the [functions worth a `@Native(pure)` mark](#lint-aot) |
| `fmt [PATH...]`, `fmt --check`, `fmt -`, `fmt --tree FILE` | formats files in place, lists the files it would change, formats standard input, or prints the parse tree; see [Format](#format) |
| `outline --stdin FILE` | lists the declarations of the text on standard input as if `FILE` held it, as `check --stdin FILE` does |
| `type-at --stdin FILE:LINE:COL`, `refs --stdin FILE:LINE:COL` | answer for the text on standard input, as if `FILE` held it |
| `symbol NAME --stdin FILE`, `refs NAME --stdin FILE` | search that text as one more file, the first |
| `type-at --partial`, `refs FILE:LINE:COL --partial` | answer although some functions do not check, from the ones that do and from the link: the JSON has `"partial": true` and `diagnostics`, and the exit code is 0. `refs` takes it for a position without PATH. `outline` takes the option and ignores it |
| `init [NAME]` | starts a project in the working folder: writes `agentica.toml` and, when absent, `main.agc`; see [Packages](/tour/modules/#packages) |
| `install`, `add NAME URL --tag TAG` (or `OWNER/REPO` for a GitHub URL, `--ref COMMIT`, `--version REQUIREMENT`, `--subdir DIR` or `--workspace`, `--group test`), `update [NAME]` | keep `deps/` and `agentica.lock`; see [Packages](/tour/modules/#packages) |
| `native source NAME` | prints the source key of the native module NAME of the project (its `build` table and the files of `native/`), the native API of the binary and the URL of each target of its `prebuilt` table; with `--json` an object with `source`, `api` and `urls` |
| `compile FILE -o OUT` | writes VM bytecode; to run it on another machine, distribute it with the [`release`](https://www.agentica-lang.com/packages/release/) package. A native library that the program names by its path in the package cache (a `build` or a prebuilt file) is the warning `PKG-NATIVE-STORED`: copy it beside OUT, where `run` looks first |
| `compile [FILE...]` | fills the [bytecode cache](#bytecode-cache) as a run with the same options would, so the next run starts at once, and prints `compiled FILE` or `fresh FILE` for each; with no FILE, every `main.agc` under the working folder outside `tests/` and `fixtures/` folders, searched as `check` searches it. With `--json` each file is a line `{"file":...,"state":"compiled"}` (or `"fresh"`). A program that does not compile or a folder that cannot be read is reported (with `--json`, as a diagnostic on stderr) and the others still compile; the exit code is then 1, or 2 for a file or folder that cannot be read |
| `build --exe [--no-source] FILE.agc [-o OUT]` | writes one executable file that runs the program without Agentica; see [Build an executable](#build-an-executable) |
| `run [OPTIONS] -- FILE.agcb [ARGS...]` | runs bytecode; `run` must be the first word. Options: the ones above except `--dump*`, plus `--source-root DIR`, `--ai`, `--json`, and `--program-name PATH` (what `System.program_name` gives; the file by default). A native library that the program names by its path (a `file` or `build` of `[native]`) is opened from the folder of the `.agcb` first, by its file name; if that file does not open, the stored path is tried. When `Native.load` cannot open one, the run ends with a warning that names it. Keep the `.agcb` in a folder only you can write: a library there loads before its stored path. `run --version` lists the linked libraries |
| `--version` | prints the version |

## Compiled functions

`agentica FILE.agc`, `agentica test`, `agentica compile` and [`agentica build --exe`](#build-an-executable) build the functions marked `@Native(pure)` ([which ones](/reference/semantics/#compiled-code)) as C with the system C compiler, found as for a [native module](/library/io-and-system/native/modules/) (`CC`), and the program runs the machine code. `agentica check` never starts the compiler. A program without marks builds nothing.

- **Cache.** The library is kept in the package cache, under `aot-build/`, and built again when the C, the compiler's words, version or flags, or the system change. The C depends only on the marked functions and on what they call, so an edit elsewhere seldom builds anything. A compiler replaced at the same path is seen when the program is compiled again. An entry that no compile has built or used for 30 days is removed.
- **`compile -o`.** `compile FILE.agc -o OUT.agcb` puts the library beside OUT, as `OUT.agcb.aot.so` (`.aot.dll` on Windows, `.aot.dylib` on macOS), and removes the one of an earlier compile. It prints how many marked functions it compiled. `run -- OUT.agcb` loads the library from there, when it is a regular file (not a link) of the user of `OUT.agcb`; Windows gives no owner, so only the kind is checked there. Copy the two together. The library runs on the system it was built on, with the same Agentica version; without it, or elsewhere, the program runs as bytecode. Keep them in a folder only you can write, as the library is native code.
- **Notices.** They are warnings on stderr (with `--json`, one object a line), printed when the program is compiled, so not on a run that reads it from the [bytecode cache](#bytecode-cache), and they do not change the exit code. `AOT-UNSUPPORTED`: a marked function does not fit, with its place and the reason. `AOT-UNBUILT`: there is no C compiler, it failed or took more than 60 seconds, or the library cannot be written; `AGENTICA_VM_TRACE=aot` shows what it said. After a failed build each run tries again, until it works or `--aot=off` stops it; with no compiler at all, the next runs are silent until one is there. `AOT-DENIED`: any `--deny-*` flag or `--sandbox`, which build and load nothing. `BUILD-AOT`: see [Build an executable](#build-an-executable). `test` prints a warning about no place in a file once. `AOT-DENIED` is not printed when the only marked functions are in `std/` or fetched packages, nor is `AOT-UNBUILT` when there is no C compiler; `BUILD-AOT` follows both rules.
- **What gains.** A long loop or a deep recursion over numbers, also those of a `List[Int]`, a `List[Float]` or a `Bytes` that it reads or parses. A tiny function that other code calls millions of times gains nothing from the mark. [`agentica lint --aot`](#lint-aot) lists the functions that fit. A long loop needs a `Task.pass` now and then, or other tasks wait for it.
- **Trace.** `AGENTICA_VM_TRACE=aot` writes what was built, whether the VM took the library and why not, and how many times it ran.

## Build an executable

```sh
agentica build --exe greet.agc                                          # writes greet (greet.exe on Windows)
agentica --max-heap 512M --deny-run build --exe app.agc -o dist/app     # with fixed options
./dist/app Ana --version                                                # every word goes to the program
```

`build --exe [--no-source] FILE.agc [-o OUT]` writes one file that runs the program on a machine without Agentica. It works on Linux, macOS and Windows and makes a file for the system it runs on. OUT is by default the name of FILE without `.agc`, in the current folder; on Windows `.exe` is added when it is missing. The command prints `built app (29.2 MB)`, or with `--json` an object with `ok`, `file`, `size`, `agentica` (the version) and `system_libraries`. The same binary, program and options give the same bytes; on macOS the name of OUT counts too, as the signature holds it. An OUT that exists is replaced, also a read-only one on Linux and macOS; a link as OUT is replaced itself, not the file it leads to.

- **Options.** The options before `build` that limit a program are fixed in the file: `--max-steps`, `--max-heap`, `--max-depth`, `--seed`, `--flush-timeout`, `--schedulers`, `--jit`, the `--deny-*` flags and `--sandbox`. They do not limit the build. A fixed option wins over its variable. The other variables of [Options](#options) act as in any run, and so do the ones of the collector (`GC_*`), `SSL_CERT_FILE` and `SSL_CERT_DIR`.
- **What is inside.** A copy of the `agentica` binary, the options, the bytecode of the program, its packages and `std/`, and the machine code of the compiled functions. The bytecode holds the source text, comments included, so an error shows its line, and anyone who has the file can read it. A source outside the folder of the program has the name that its import gives it. The program reads other files, such as templates and images, from the disk.
- **Compiled functions.** `build` compiles the functions marked `@Native(pure)` as [a run does](#compiled-functions) and puts their machine code in the file, so the computer that runs it needs no C compiler, and nothing is written to its disk. The code runs on every 64-bit processor of the same kind (Apple silicon from the M1): `-march=native` in `CC` has no effect here, but on Apple silicon it stays in effect, and with a processor newer than the M1 the file can have no machine code. With an option that adds instructions, such as `-mavx2`, no machine code goes in. Where the system does not let a program make executable memory, as with `MemoryDenyWriteExecute` of systemd, the functions run as bytecode, with the same results. With `--aot=off`, a `--deny-*` flag or `--sandbox` before `build`, no compiler starts and the file has only bytecode.
- **`--no-source`.** It takes the text of the program, its packages and `std/` out of the bytecode, comments included; an error keeps its code, file, line, column and stack, and shows no source line. It is not secrecy: the names of files, functions, fields and enum variants, the text of string constants and the length of each line stay in the file, and anyone can read them.
- **Where it runs.** A file built with a release binary runs on Linux with glibc 2.28 or later (not on Alpine), on macOS 12 or later with the same kind of processor (Intel or Apple silicon), or on Windows 10 or later. A file built with an `agentica` that you compiled needs the libraries that your binary links. TLS uses the certificates of the system.
- **Not supported.** `std/code` and `std/bdd` (`BUILD-CODE`), a native library that is a file of its own, from a `file`, `build`, `prebuilt` or download entry of `[native]` (`BUILD-NATIVE`), unless it is optional, native code with a fixed `--deny-*` flag or `--sandbox`, which refuse it (`BUILD-NATIVE-DENIED`), and a call of a `host module` (`BUILD-HOST`). `--native-build` and `--native-prebuilt-only` are a usage error here.
- **Optional native modules.** A module with `optional = true` is left out, with the warning `BUILD-OPTIONAL-NATIVE`, and is not compiled. In the built file `Native.load` of it gives an error on every machine, so the package takes its other way, as when the module cannot be built.
- **Warnings.** `BUILD-SYSTEM-LIBRARY` names a library of the system that the program opens: each machine that runs the file needs it. `BUILD-SELF` marks `System.executable()`, which gives the built file, not `agentica`. `BUILD-AOT`: the file has no machine code for the functions marked `@Native(pure)` and runs them as bytecode, with the reason: no C compiler, a build that failed (`AGENTICA_VM_TRACE=aot` shows what it said), options of `CC` for newer processors, a compiler whose code cannot go in a file (clang on Windows), a fixed `--deny-*` flag or `--sandbox`, or a file that would be too large. `AOT-UNSUPPORTED` names one function that does not fit; the others are compiled.
- **Other errors.** `BUILD-OUTPUT`: OUT is a folder, a source file of the program, an `agentica.toml` or `agentica.lock`, or the running `agentica`, or cannot be written; an old OUT then stays as it was. `BUILD-SIZE`: the program is larger than 256 MiB. `BUILD-BASE`: the running binary cannot be copied, or changed during the build. The exit code is 1 for a problem of the program and 2 for any other.
- **macOS.** The file is signed ad hoc, with no identity. macOS stops a program that people download with a browser unless it is notarized: each user must allow it by hand in the system settings, under Privacy & Security ([Apple's steps](https://support.apple.com/en-us/102445)). You can sign the file again with your own identity, `codesign --force --sign IDENTITY app`; this alone does not remove the block. Notarization of these files is not supported yet.
- **After the build.** Do not run `strip`, `objcopy` or `upx` on the file: on Linux `strip` removes the program, and the file then only prints an error. Sign a Windows file after the build. Windows may warn about an unsigned file that it does not know. Ship the `licenses/` folder of the Agentica archive with the file, and build again to get a security fix of a library inside, such as OpenSSL.

## Format

```sh
agentica fmt src         # format in place; PATH is a file or a folder, default .
agentica fmt --check .   # list the files fmt would change; exit 1 if there is one
agentica fmt - < a.agc   # format standard input to standard output
```

`fmt` formats every `.agc` file of the files and folders named, searched as `check` searches them (`agc_libs/` is skipped unless you name it); a file that is already formatted is not written. The layout is the one of the [style guide](/style/):

- One statement per line, two-space indents, and a call, list, map or `def` header on one line when it fits, else one item per line with a trailing comma. A statement that takes several lines is followed by an empty line, unless a comment that closes its block comes next.
- A pipe chain of two or more `|>` that is a whole statement, binding value or return value is one stage per line even when it fits, in parentheses closed by a lone `)`. A method chain in that place that the source writes with a `.` at the start of each line is joined when it fits, and else keeps that form.
- An `if` with no `elsif` or `else`, no comment and one `return`, `break` or `next` of one line is written as the guard it stands for (`return x if c`) when that fits on the line; a guard that does not fit or spans lines is written as the `if`.
- A `def` whose body is one value, with a result other than `Void` and no comment from its `def` line to its `end` line, is written as a one-line def (`def f() -> Int = value`) when that fits; a one-line def that does not fit, or whose value takes lines of its own, is written as a `def` with `end`, with an empty line on both sides. The empty lines around a def are kept as found.
- In a def whose result is not `Void` (nor a `Void` alias of the same file), a last `return value` (also the last of a branch of a last `if` with an `else`, or of an arm of a last `case`) is written as the bare value; a `try` or `case` value keeps its `return`.
- Comments keep their words and order; a `#` line wider than the width is wrapped. CRLF line ends become LF.

The `[style]` of the nearest `agentica.toml` above each file sets the width (`max_line_width`, 119 without it), and `blank_line_after_end = true` adds the empty line after every bare `end` that `check` asks for; a bad value is `PKG-MANIFEST-INVALID`. `fmt` never splits a name or a string, and keeps a trailing comment on the last line of a statement, so a line can stay too long (`CHECK-LINE-TOO-LONG`).

- A file that does not parse prints its diagnostic, is left as it is and makes the exit code 1; with `fmt -` nothing is printed on standard output. A file named on the command line is formatted whatever its extension; a name that starts with `-` is written `./-x.agc`. An unknown option, a path that does not exist or a folder with no `.agc` file is `FMT-USAGE` and exit 2, and no file is written.
- `fmt --check` writes nothing; a CRLF file counts as changed. `fmt -` uses the `[style]` of the working folder.
- `fmt --tree FILE` prints the parse tree without positions, without the guard mark of an `if`, the mark of a one-line `def` and the mark of a last expression that gives the value of its def, and the words of the comments, which formatting never changes.

## Bytecode cache

`agentica FILE.agc`, `agentica compile` and `agentica test` keep the compiled program of each root file in `_build/bytecode/` and read it back while the sources are the same.

- An entry holds the SHA-256 of every source file (`agentica.toml` and `agentica.lock` too), how each import was found, and the version and build of the binary. The entry of a program with a native module, or with marked functions that were built or had no compiler, also holds the C compiler that builds them (as `CC` and `PATH` find it) and the variables `CC`, `CPATH`, `C_INCLUDE_PATH`, `CPLUS_INCLUDE_PATH` and `LIBRARY_PATH`. Any change compiles the program again and replaces the entry.
- The three also keep the compiled form of each imported file there, one entry that they share, so after an edit they compile only the files that it changes: the one that was edited, and those that import it when it shows them something else (a signature, a type, a constant). The program is the same as one compiled whole. A file with a native module, a module block or a template, or that calls a template, is compiled each time. `build --exe` does not use these entries.
- The first compile of a project writes them all, so it takes somewhat longer, and so can an edit that changes what every file sees. A CI job that starts from an empty folder and compiles once gains nothing from them: use `--no-cache` there.
- `_build/` is in the project folder (the nearest `agentica.toml`) or, for a file outside a project, beside the file. A compile that writes entries of imported files also deletes those written over 30 days ago that its program does not use; nothing deletes the other old entries. Remove the folder when you like, and put `_build/` in your `.gitignore`.
- The entry is bytecode that runs with your rights, so it is used only when `_build/`, `_build/bytecode/` and the file are real folders and files (no links) owned by you, with no write bit for the group or others. The cache makes the folder with mode 0700. A folder that fails the checks is skipped with no message, so `/tmp` is a poor place for it. A folder you make yourself must pass `chmod go-w DIR`. On Windows only the link and file-kind checks apply.
- `agentica test` compiles the test files of a folder that miss the cache together, and keeps an entry for each: an edit of one test file compiles that file again, and an edit of a shared module writes again the program of every file that reads it. `--jobs` runs the files at once, but does not compile them at once.
- `AGENTICA_BUILD_DIR` names another folder in place of `_build/`. `--no-cache` neither reads nor writes the cache for one run. `--dump`, `--dump-ir`, `compile FILE -o OUT` with a `--deny-*` flag or `--sandbox`, and `run -- FILE.agcb` do not use it, and a program that does not compile, or whose [marked functions](#compiled-functions) failed to build, is not cached. A run's front end uses the cache even under `--deny-*`.
- If a run stops with `invalid bytecode` from a cached entry, remove `_build/bytecode/`.
- A `src/` folder made beside modules of an in-place package (a workspace member or a `path` dependency) that the cache already holds is not seen: remove `_build` once.
- When a run compiles its program and stderr is a terminal, it prints `Compiling FILE…` there first, and when it is built the number of modules, how many of them it compiled if the others came from the cache, and the time; not on a cache hit, not with `--ai` or `--json`, and not when stderr is a file or a pipe.

## Check cache

`agentica check` and `agentica type-at` keep what they learn about each file they check, and each one it imports, in `_build/check/`, and a compile that uses the [bytecode cache](#bytecode-cache) reads and writes it too. So an editor that runs them on every keystroke does not check the same imports again. A file is checked again when its text changes, or what the files under it show to it: signatures, types, constants, the bodies of generic functions, imports. An edit inside another body, or of a private function, checks only the file that was edited. The answer, diagnostics and spans included, is the one a run without the cache gives. A run over a folder or several files checks the files of a project together, so a module that many of them import is checked once, also with `--no-cache`.

- `check` also remembers each file that passed. While its text, what its imports show, the manifest, the lock and the packages are the same, and every file it imports passes too, `check` of several files answers `ok` for it after reading the files, and does not parse or check it. `check` of that file alone does the same when nothing under it changed; after an edit under it, it checks that file and the edited one. A file with a problem is checked again every time, and `type-at` always checks its file. A single file that imports nothing is not remembered.
- The folder has one entry for each file, which an edit replaces. The entries of deleted files, and of an earlier `agentica.toml` or `agentica.lock`, stay until you remove `_build/check/`.
- It follows the rules of the bytecode cache: the same folder choice, the same ownership checks, and `--no-cache` turns it off. A damaged entry is ignored. `outline`, `refs` and `symbol` do not use it.
- The first run after a change writes the entries; the next ones read them.

## Test

```sh
agentica test                                    # test/ and specs/
agentica test test/ports_test.agc --only port    # only tests whose name has "port"
agentica test --jobs 1                           # one scenario or test file at a time
agentica test --max-steps 5000000                # 5,000,000 steps for each test
agentica test --test-timeout-ms 120000           # 2 minutes for each test and each scenario
agentica test --format progress                  # a character for each test, then the failures
agentica test --timing                           # and the time of each file and the slowest scenarios
agentica test --coverage                         # and the line coverage in coverage/lcov.info
agentica test --isolate                          # each scenario in a process of its own
```

Runs `*_test.agc` files ([Test](/library/testing/test/)) and `.feature` specs ([BDD](/library/testing/bdd/)). `--jobs N` (1 to 1024; the default is the number of CPU cores, at most 4) runs up to `N` jobs at the same time: each scenario of a feature file (each row of a Scenario Outline) and each test file is one job. Each of the `N` slots runs its scenarios in one worker process while they pass; `--isolate` runs each scenario in a process of its own instead, which also runs the step program's `main` again for each ([BDD](/library/testing/bdd/)). The report keeps the order of the files and of the scenarios in each file. Scenarios or files that share a port, a path or a database need `--jobs 1`. Each slot has its own process and its own `--max-heap`, so `N` jobs may use `N` times the memory, and a high `N` makes per-test timeouts likelier under CPU load. `--max-steps N` (after `test`, once: a positive integer, or `unlimited`; above 1,000,000,000,000 it counts as that) is the step budget of each test of a test file and of each step of a scenario, plus `N` for the start of each file or scenario; the default is 1,000,000. A test that spends its budget fails with `RUNTIME-STEP-LIMIT`. A test file's tests share one budget (`N` times its tests plus one). `agentica --max-steps N test` applies the number too. `--max-heap SIZE` and `--max-depth N` (each after `test` or before it, once) set the memory limit and how deep calls nest in the test files, the step program and the programs under test, for each process ([Options](#options)). `--test-timeout-ms N` (after `test`, once, 1 to 86,400,000) gives each test of a test file and each scenario `N` milliseconds instead of 30,000; a test past it fails with `RUNTIME-TEST-TIMEOUT`, a scenario with `RUNTIME-BDD-TIMEOUT`. `--format NAME` (after `test`, once) picks the text report: `documentation`, the default, prints a line for each test and scenario (`PASS`, `FAIL` with the diagnostic and output, `SKIP`, `NOT RUN`); `progress` prints one character for each in report order (`.` passed, `F` failed, `S` skipped, `N` not run, `E` for a file that failed as a whole, before the marks of its tests), then the failures and the tests not run in full; `failures` prints only those. Both leave out the passes and the skips and their output; the totals line, the exit code, `--timing` and `--coverage` stay as they are, and `--json` ignores a valid `--format`. `--timing` adds, before the totals, the time of the run (wall time, less than the files add up to with `--jobs`), one line for each file with the sum of its scenarios' times and its scenario count, and the 5 slowest scenarios, in milliseconds; it changes nothing in `--json`. The `--json` report always has `duration_ms` (an additive field, whatever the flags): on the report the wall time of the run, on each file the sum of its scenarios' times, and on each scenario its own. `--coverage` writes the line coverage of the sources that the tests ran to `coverage/lcov.info` ([Coverage](/library/testing/#coverage)).

## Editor support

- [agc-tmlanguage](https://github.com/agentica-lang/agc-tmlanguage) is a TextMate grammar for `.agc` files, tested with vscode-textmate, the highlighter of VS Code and Shiki.
- [tree-sitter-agentica](https://github.com/agentica-lang/tree-sitter-agentica) is a tree-sitter grammar with highlight queries. The [Neovim setup](https://github.com/agentica-lang/agc-tmlanguage/blob/main/docs/neovim.md) uses it.
- [agc-lsp](https://github.com/agentica-lang/agc-lsp) is a language server with diagnostics, completion, hover, go to definition, references, rename, formatting and signature help. It has a [Neovim setup](https://github.com/agentica-lang/agc-lsp/blob/main/editors/nvim/agentica.lua) and a VS Code extension, Agentica LSP (`agentica-lang.agentica-lsp`).
