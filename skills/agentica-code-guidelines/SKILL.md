---
name: agentica-code-guidelines
description: >-
  Style and idiom for Agentica (.agc) code: naming, layout, modules, functions,
  pipes, case, Result/try, Optional, numbers, tasks, comments, and performance.
  Use when writing or reviewing Agentica code style; language correctness
  belongs to agentica-programming.
---

# Agentica code guidelines

Use on `.agc` that passes `agentica check`; fix syntax or type errors first
with `agentica-programming`. A diagnostic code in parentheses means the front
end refuses that form. `[test]` means a repo test enforces the rule. Unmarked
rules are review-only.

- `references/style.md`: bad/good examples for these rules.
- `references/performance.md`: bad/good code for speed; the costs are in
  agentica-programming `references/performance.md`.
- `site/content/style.md`: the short version for people, on the site; change
  it together with these rules.

`agentica lint` suggests the rules the syntax tree shows (`LINT-` codes; see
`site/content/style.md`); it never fails unless `--strict`. A new lint rule
needs its rule in `compiler/lint/`, a test and a row in `site/content/cli.md`.

Change style only in code you touch. Restyle untouched code separately.

## Layout

- Two spaces per indent; no tabs or trailing spaces; one newline at EOF.
- Lines max 119 characters, comments included (`[test]` in `compiler/` and
  `stdlib/`); use the same limit elsewhere.
- Separate top-level declarations with one blank line
  (`PARSE-MISSING-BLANK-LINE`); no double blank lines or blank lines right
  after `def` or before `end`.
- Put a blank line after a block's `end` before the next statement
  (`CHECK-BLANK-LINE-AFTER-END` with `blank_line_after_end = true` under
  `[style]`; see `site/content/tour/modules.md`).
- Break long calls/lists one item per line with a trailing comma; wrap long
  expressions in parentheses. Never continue an expression on a bare line.
- Put spaces around operators and after commas, not inside brackets or
  parentheses, or around `..` and `...`.

## Naming

- `snake_case` for functions, variables, fields and files; `CamelCase` for
  structs, enums and variants (only the first letter is enforced:
  `PARSE-UNEXPECTED-TOKEN`).
- Constants are `UPPER_SNAKE_CASE`, at least two characters
  (`PARSE-CONSTANT-NAME`). Name meaningful numbers; use `_` in large numbers.
- Bool-returning functions end in `?` and read as questions (no `is_`); Bool
  variables/fields are adjectives or `has_` names.
- `!` means a function halts instead of returning a `Result`; give your own
  function `!` only when it halts. Default to returning `Result`.
- Name by meaning, not type (`price`, not `int_value`). Avoid `do_x`/`x_impl`
  twins. State the positive case first, not `if !x ... else ...`.

## Modules and docs

- Declaration order is fixed (`CHECK-DECL-ORDER`): module doc/imports; the
  public part: constants (and re-exports), structs/enums/type aliases/module
  blocks (an `extern` block with a resource or a struct goes here, whole),
  `def`; then `private` on its own line, with a blank line before and after;
  then the private part in the same order. Sort imports by path; put callers
  before helpers within a group.
- The API goes above `private`. Keep public only the names used by other
  files. Keep one topic per file; split
  files that grow into several topics.
- A struct whose fields other modules must not touch (a socket, a counter
  that must stay in step) puts them after a `private` line in its body, with a
  blank line before and after, and gives functions that read or change them.
- A struct you declare that needs `to_map`, `key` or `from_map` gets
  `@Derive(...)` above it, and callers write `u.key` and `User.from_map(map)`.
  `Derive.key(u)` is for a type you do not declare (another package's struct)
  and for generic code over `T`.
- Use `import Alias from "path"` for many names or possible collisions;
  `import {a, B} from "path"` for one or two frequent names. Constants read
  through the alias too (`Mod.LIMIT`); import one by name only when used
  often.
- An import alias is the file's name in CamelCase: `import HashScan from
  "hashes/scan"`.
- Add a descriptive local type alias when a composite/qualified type recurs;
  don't alias a short, clear type.
- The first `##` block, then a blank line, is the module doc. Document as
  little as possible (KISS; implicit over explicit). Only public code gets
  `##`: a public `def`, `struct` or `enum` (every public `stdlib/` name needs
  one; `tests/test_stdlib_docs.py` checks it), saying what it returns or is,
  not how. A private `def` never gets `##` (one `#` comment when it needs a
  note). A field or variant gets a note only when its name does not say
  enough. No doc repeats the name or signature.
- `#` comments explain why (rule, order, limit, trick), not the next line.
  Put them in a function body or above a `##` block, never between it and its
  declaration (`PARSE-DETACHED-DOC`). Remove commented-out code.

## Functions

- One purpose per function; split when comments divide its paragraphs. Hot
  loops are an exception.
- Prefer four or fewer parameters; group more in a struct, and give its
  optional fields defaults so a caller names only what differs. Put options
  last with defaults (`CHECK-DEFAULT-ORDER`).
- A function whose body is one value is a one-line def
  (`def double(n: Int) -> Int = n * 2`); `agentica fmt` writes it so when it
  fits and holds no comment.
- End a function with its value, not `return value`; `return` is for early
  exits (`agentica fmt` drops a last `return`). Guard-return bad cases early,
  with a guard (`return error("empty") if text.empty?`,
  `next if line == ""`). Nest `if`, `for`, `while` and `case` at
  most three levels.
- Return a struct/enum, not parallel lists, fixed-key maps or magic codes.
- A Bool argument that picks a behavior, or a String with a fixed set of
  values, is an enum: `expire_ms(5, Unit.Seconds)`, not `expire_ms(5, true)`.
- Use `for` for totals/results, collection methods for transforms. Blocks
  cannot assign outer variables (`CHECK-CAPTURED-ASSIGNMENT`). Rebind only
  loop state; a new meaning gets a new name.
- A block passed to a call holds one short expression
  (`map do |x| x * 2 end`). A longer body, such as a route handler or several
  statements, is a named function passed with `&name`:
  `|> Bond.get("/users/:id", &show_user)`.
- Test Bools directly (`if done`), not against `true`/`false`. Use `and`,
  `or`, `not`, not `&&` or `||`; name long predicates with a `?` function.

## Pipes

- Use a pipe for two or more `|>` steps on one value; put one `|> f(args)` per
  line, each line starting with `|>`, with no parentheses. Start with the input
  value. One step is a regular call.
  A statement that takes several lines is followed by an empty line (`fmt`).
- Pipe into your own functions, or into a method by its name with lambdas:
  `xs |> map(->(x) { x * 2 }) |> sum()`. A method chain of three or more steps
  that passes lambdas is such a pipe (`LINT-LAMBDA-CHAIN`). A builtin is never
  piped with its type (`CHECK-PIPE-METHOD`): write `x.upcase`, not
  `x |> String.upcase()`.
  Replace three-deep nested calls with a pipe (`LINT-NESTED-CALL`).

## case and if

- Use `case` for enums, `Result` or at least three branches on one value; use
  `if`/`elsif` for yes/no. Prefer `case` over nested `if` on the same value.
- List every enum variant and omit `_` so new variants fail checking
  (`CHECK-NON-EXHAUSTIVE-CASE`). Use `_` only when every variant it leaves out
  gets the same result and a new variant should get it too (a few arms of a
  large enum).
- Put specific arms/guards first. A guarded or nested arm doesn't cover a
  variant; keep an unguarded fallback.
- Replace key-to-value `if` chains with a `Map` constant, membership chains
  with a `Set` constant.
- Do not write a `case` that maps each variant to its name, a parser from a
  name to a variant, or a `following_*` chain that lists the variants: use
  `value.name`, `Type.parse(text)` and `Type.values`, which a new variant
  updates by itself. Not in `compiler/` until `bootstrap/stage0.agcb` is
  refreshed, since stage0 does not know them.
- Use nested patterns when payload shape decides; add guards only for
  conditions patterns can't express.

## Errors

- Fallible functions return `Result[T]`; propagate with `try`. No exceptions.
  Non-fallible functions don't return `Result`. A value that may be missing,
  with no error to report, is an `Optional[T]` (`some`, `none`), not a `Result`.
- Use halting forms (`to_i!`, `unwrap!`) only when failure is a bug; explain
  why in a comment.
- Error text is lowercase, has no final period, and includes the bad value.
  Don't swallow errors with `unwrap_or` unless the default is right; explain it.
- Handle errors at the boundary (`main`, request handler) with `IO.warn`; an
  enum for caller-visible outcomes, `error(msg)` for human-readable failures.
- A parser returns `Result[T]`, not a struct with a `valid` or `refused`
  field.
- A failure a caller may branch on gets a kind (`error("...", kind:
  "db.constraint")`); the caller tests `e.is_a?("db")` or `e.code`, never the
  message text.
- A signature, field or alias of `Result[Result[T]]` or
  `Optional[Optional[T]]` has one layer too many (`LINT-NESTED-WRAPPER`): `try`
  the inner value, or give the inner failure its own error. Keep both only when
  the layers mean different things; a nesting a generic makes (`task.await` of a
  task that returns a `Result`) is fine.
- Read through an Optional with `&.` when `none` only means no answer
  (`user.address&.city.unwrap_or("?")`); use `case` when `none` needs work of
  its own, but not to make a list of it: `value.to_a` (`LINT-OPTIONAL-TO-A`).
  Write `&.` at each step of a chain (`a&.b&.c`). Do not let it hide a
  failure: a member that returns a `Result` gives `Optional[Result[T]]`, so make
  the Optional a `Result` first (`to_result`, `try`); a member that returns
  `Void` (`logger&.log("x")`) does nothing for `none`, which is right only for
  a part that is optional by design.

## Strings and collections

- Build text with interpolation, not `+` or `.to_s`. Use a heredoc or a few
  sentence-sized `+` pieces, never one per line.
- Use `List` for order, `Set` for membership, `Map` for keyed lookup, and a
  struct for a record with known fields.

## Numbers

- Use `Int` and `Float`. A sized type (`UInt8`, `Int32`, `UInt64`, `Float32`)
  only where its width is part of the data: a binary format (`std/binary`), a
  field with a fixed range, a native call. Compute in `Int`; convert once, at
  the edge.
- An `Int` from outside converts with `to_uint16` (a `Result`; `try` it).
  `to_uint16!` only where the range was just checked. Never `wrap_uint16` to
  make a value fit: it keeps the low bits (`70000` becomes `4464`).
- Operators on sized types stop on overflow; keep that. `wrapping_add`,
  `wrapping_sub`, `wrapping_mul` and `wrap_*` only when arithmetic modulo the
  width is the point (a hash, a checksum, a random generator), with a comment
  that says so.
- `Float32` only for a format or native type that stores binary32
  (`Binary.write_f32_le`); the rest is `Float`.

## Tasks

- `Task.spawn_link` for a helper whose crash should end its caller: both fail
  with the same diagnostic, so the caller does not wait for a dead helper.
- `Task.spawn` with `Task.await` or `Task.monitor` when the caller goes on
  after the crash (restart, report, clean up). A `Task.spawn` nobody awaits or
  monitors only prints the crash to stderr, and the run exits 1 when `main`
  returns, so the caller never reacts to it.
- A link does not end the other task when one of them returns or is cancelled;
  cancel a helper to stop it.

## Actors

An actor is a module named after it, with an exported `Ref` alias and a private
`Msg`, so callers never build a message. The shape, ordered top-down, and the
by-name variant for a single global actor: `agentica-programming`,
`references/actors.md`.

## Speed

Profile first and keep a change only when measurement improves; see
`references/performance.md`. Two things need no profile: do not search a list
inside a loop when both grow with the data, and do not redo work for unchanged
items that add nothing to the result.
