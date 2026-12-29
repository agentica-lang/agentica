---
name: agentica-programming
description: >-
  Write, check, run and repair Agentica programs (`.agc` files, a Ruby-like
  language with static types): language rules, builtins, `std/` modules,
  `agentica.toml` packages, `agentica test` and BDD specs, and the `CHECK-`,
  `PARSE-`, `RUNTIME-` and `PKG-` diagnostics. Use whenever a task writes,
  edits, runs or debugs Agentica application code or fixes one of its
  diagnostics. Not for the interpreter, compiler, VM or its test suite (use
  agentica-development) or for style (use agentica-code-guidelines).
---

# Agentica programming

Ruby syntax, static types, immutable values. A form that is in no reference
does not exist; `agentica help NAME` prints a builtin's signature.

## Run and check

`agentica F.agc ARGS` checks, then runs (`def main() -> Void`); `agentica check
[PATH...]` only checks a file or a folder (use the path you are given if
`agentica` is not on PATH). Exit 0 and the output the request asks for mean
done. Exit 1 prints the first diagnostic (stable code, span, a `help` line): fix
it and rerun. Exit 2 is bad usage. A check does not test behavior: run all cases
in one command, `for f in cases/*.txt; do agentica p.agc < "$f" || break; done`.

## Rules agents break

- Ruby only: no braces around `if`, `while` or `def` bodies, no `let`, `match`,
  `where` (`PARSE-UNEXPECTED-TOKEN`), `;` (`LEX-UNEXPECTED-CHAR`) or `continue`
  (use `next`); guards are `pattern if cond ->`; strings are double-quoted.
- Nothing chains after a `do` block's `end` (`CHECK-CHAIN-AFTER-END`): pipe
  with lambdas, `xs |> map(->(x) { f(x) }) |> join(", ")`, write
  `xs.map { |x| f(x) }.join(", ")`, or bind the result first.
- Values never change: `xs = xs.push(4)`; a block cannot assign an outer
  variable (`reduce` for a total; a `for` loop, which can, to update several).
- No implicit Int/Float (`n.to_f`); `<` only on numbers (strings: `a.compare(b)
  < 0`); `==` on two values of one type: primitives, Bytes, ranges, and lists,
  maps, sets, Optionals, Results, structs and enums of those; never on Fn,
  Task, Channel, handles, JSON.Value or a generic `T` (`CHECK-TYPE-MISMATCH`).
- `try` only in a function that returns `Result[T]`, never in `main`;
  `"x".to_i` is a Result: `try s.to_i`, not `try s.to_i!`.
- A value that may be missing is `Optional[T]` (`some(x)`, `none`), not `nil`
  and not an enum of your own; a failure with a reason is a `Result`.
- An unused import alias or variable (`CHECK-UNUSED-IMPORT`,
  `CHECK-UNUSED-VARIABLE`, which also covers `|ctx, args|` in BDD steps and
  `for i in`) and a statement after `return`, `break` or `next`
  (`CHECK-UNREACHABLE-CODE`) are errors: delete them, or write `_` or `_name`.
  A dropped `Result` from any call (`File.close(f, 1000)`, `ch.send(x, 0)`) is
  `CHECK-UNUSED-RESULT`: `try` it, `case` it or write `_ = f(...)`. A missing
  `end` is `PARSE-UNCLOSED-BLOCK` at the end of the file, or
  `PARSE-UNEXPECTED-TOKEN` at the next `def`: count the `end`s.
- A method not in `references/` does not exist (`contains?` on a List, `value!`,
  `len`, `trim`, `to_int`): `CHECK-UNKNOWN-METHOD`.

## References

Read only what the task needs.

| File in `references/` | Covers |
|---|---|
| `language-running.md` | `agentica` flags, `compile` and `run` of bytecode, `build --exe` (one executable file), `@Native(pure)` compiled functions, the cache, `--sandbox` |
| `language-program-types.md` | file shape, constants, `def`, `struct`, `enum`, types, `Void`, defaults |
| `language-statements-expressions.md` | `case`, loops, assignment, literals, heredocs, operators, pipes, foreign forms |
| `language-blocks-results.md` | blocks and closures, `Fn` values, `Result`, `try`, `Optional`, design patterns |
| `builtins.md` | IO, Int/Float, String, List, Map, Set, Range, Result, Optional, System, Time, Random, GC, `to_s`; Ruby names |
| `time.md` | dates and times: `Time.Date`, `Time.TimeOfDay`, `Time.NaiveDateTime`, `Time.DateTime` |
| `examples.md` | complete programs to start from |
| `diagnostics.md` | meaning and fix of a diagnostic code, call stacks |
| `modules.md` | several files, `module` blocks, private struct fields, `std/`, `pkg/` search, `std/queue`, `std/heap` |
| `packages.md` | `agentica.toml`, `agentica.lock`, `deps/`, `add`/`install`/`update`, native tables, `[style]` |
| `json.md` | parse, encode, decode into structs |
| `files.md` | File, Dir, Path, locks |
| `bytes.md` | `Bytes`: `s.bytes`, slicing, joining, `Bytes.build`, keys |
| `compression.md` | Zlib bytes and Lazy byte streams (deflate, zlib, gzip) |
| `processes.md` | Process, `IO.read_bytes`, flush, `System.env/os/pid/program_name`, `Process.pid`, signals (`System.subscribe`, `Process.signal`, `System.signal`), `Terminal` (raw mode, size, resize), `std/code` (check and run Agentica code held as text) |
| `network.md` | TCP, UDP, TLS, DNS |
| `http.md` | `std/http`: client, server, streaming, WebSocket |
| `tasks.md` | Task, `Task.map`, Channel, ATS tables, timeouts, cancel, monitors, who owns state |
| `actors.md` | `std/actor` (an actor is a module: `Ref` alias, private `Msg`), `std/supervisor` |
| `lazy.md` | Lazy pipelines, endless sources, big files |
| `testing.md` | unit tests (`Test`, `*_test.agc`) |
| `bdd.md` | `.feature` specs and step programs |
| `performance.md` | slow code, `System.Profile`, step costs |
| `binary.md` | bit operations, `std/binary` (integers and floats in bytes, frames), `Term.encode` and `Term.decode` (CBOR), `String.from_bytes` |
| `crypto.md` | `OpenSSL` (`Digest`, `HMAC`, `Cipher`, `CMAC`, `KDF`, `RSA`, `Random`), `Base64`, hex |
| `regex.md` | `std/regex` and `/re/` literals |
| `logger.md` | `std/logger`: open it when writing a server, a worker, a package or any long-running program, which logs with it (levels, fields, no secrets) |
| `<name>.md` | `std/<name>`: `archive` (TAR/ZIP by allowlist), `cache` (string cache tasks share), `cookie`, `derive` (struct to and from `Map[String, String]`, keys, `@Derive`), `html`, `mime`, `option_parser` (command-line options), `toml`, `uri` (percent-encoding, query strings) |
| `eag.md` | `<<~EAG` templates and `std/eag` |
| `native.md` | C functions (`extern`, `compute def`, `C.Pointer`, memory reads, resources) |
| `native-modules.md` | C code written for Agentica (`extern module`, the types that cross) |
| `queries.md` | `outline`, `type-at`, `refs`, `symbol` |
| `analysis.md` | compiler answers in a program (`std/analysis`) |

## Dependencies

Before you write code against a dependency, read its Agent Skill when it ships
one: `agentica deps/skills/cli.agc` lists the direct dependencies and their
skills, `agentica deps/skills/cli.agc NAME` prints one (details in
`packages.md`).

Style: `agentica-code-guidelines`. Docs:
`https://www.agentica-lang.com/agentica/llms.txt`. Packages, the web framework
(Bond) and the database library (agentica-db):
`https://www.agentica-lang.com/llms.txt`.
