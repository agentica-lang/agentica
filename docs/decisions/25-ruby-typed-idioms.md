## 25. Ruby typed idioms

Decisions behind the Ruby forms of the language. Built forms live in the
grammar and the programming skill; planned ones live in their issue.

The principles (Ruby with types, one way, no warnings, the method test) are in
`docs/grammar/01-overview.md` §2.

### 25.13 Decided against (Part C)

Each of these is decided; it gets a `help` that names the Agentica form where
one exists.

- **Runtime metaprogramming:** `define_method`, `class_eval`, `instance_eval`,
  `method_missing`, `send`/`public_send`: the checker must know every call; use
  a `Map[String, Fn[...]]` to dispatch by name.
- **`respond_to?`, reflection and structural interfaces** (Go-style: a type fits
  because it has the right methods): user types have no user-written methods
  (only the derived ones of `@Derive`), and the checker knows every field and
  method of a value, so the answer is constant; a run-time check would only
  hide a type error. Run-time reflection
  (`instance_variable_get`, building a value from a type name, calling a
  function by a name in a string) breaks static checking and makes the VM keep
  names and types at run time; use `JSON.from` to see a value's fields.
  Listing the fields of a struct type is `Type.members`
  (`docs/grammar/06-semantics.md`).
- **`eval` and `binding`:** no code from strings inside the running program:
  the checker must know every name and type. Code that arrives as text runs in a
  process of its own with `std/code`, and only text comes back.
- **An interactive command** (`irb`, `agentica repl`, which 0.34 to 0.48 had):
  it is not comfortable with static types, where every declaration needs its
  types and a new version of a struct leaves the old values behind, and every
  language feature had to work there too. To try something, write a file and run
  it. A program that needs names to live on between entries uses a session of
  `std/code` (`site/content/library/io-and-system/code.md`).
- **Monkey patching and refinements:** builtin types and modules are fixed;
  write a function.
- **Hooks** (`included`, `inherited`, `method_added`), **mixins** (`include`,
  `extend`, `Comparable`), metatable-style methods and **duck typing:** there
  are no classes or user-written methods. A struct of `Fn` fields is the
  interface, checked by name, and wrapper functions compose behavior (below).
  For chaining user functions, use `|>`.
- **Symbols:** `String` keys and enums cover them. **`freeze` and `dup`:** every
  value is already immutable.
- **`yield`:** the block is a named `Fn` parameter, called with `.call`.
- **Generators and fibers** (`Enumerator.new`, `Fiber`): see
  `27-iteration-and-concurrency.md`; a producer task that sends into a
  `Channel` is the generator.
- **`loop do ... end`:** `while true ... end` already does it, and `break`
  cannot leave a block, so it would be a statement that looks like a block.
- **`unless` and modifiers on other statements** (`puts(x) if v`,
  `x += 1 if c`): second ways to write `if`. The parser gives
  `PARSE-UNEXPECTED-TOKEN`. Only `return`, `break` and `next` take an `if`
  guard.
- **New method aliases** (`select`, `collect`, `detect`, `inject`) and **second
  ways** (`reject`, the `Range` Enumerable methods, the block form of
  `each_slice`): each gets `CHECK-UNKNOWN-METHOD` (or `CHECK-BLOCK-TARGET`) with
  the canonical form.
- **`*args` and `**opts` splats:** a `List` or a struct parameter, and
  defaults. **`%w[...]`:** a list literal.
- **`raise`/`rescue`/`ensure`:** errors are `Result` values with `try`;
  `File.open` with a block covers `ensure`.
- **User operator overloading, and overloading by argument type or by arity:**
  it breaks the inference of blocks and of empty literals (`[]`, `{}`) from the
  expected parameter type, makes diagnostics worse, and needs name mangling in
  the VM and the linker; defaults cover arity. Struct equality is provided by
  the compiler, not by the user.
- **A second type parameter for errors** (`Result[T, E]`): a second way to fail;
  a library's closed enum could not be extended from outside, and `try` between
  libraries would need conversions. `kind`, `code` and `details` of `Error` say
  what failed.
- **Inferred return types** (`def f(x: Int) = x + 1`): about 1% fewer tokens in
  the files measured, a signature that says less, and an `agentica fmt` that
  would have to check types to keep one form.
- **Structural unions** (`Int | String`): they need flow-sensitive narrowing and
  duplicate the exhaustiveness work of enums; sum types come from enums.
- **General and procedural macros:** agents write worse code in custom DSLs,
  diagnostics land in expanded code, and they need a new stage. By the four
  token measures (`01-overview.md` §2), they cost reading, repair and
  specification tokens. A closed set of typed compile-time forms that the
  checker expands and checks per copy is judged by the same measures.
- **Checks that are not diagnostics:** dead stores (they need a flow analysis),
  unused function parameters (signatures are fixed by callers and adapters),
  unused private functions, types, fields and variants (a whole-file analysis; a
  library may keep a helper on purpose), a rule on a dropped `Task[Result[...]]`
  (it would reject fire-and-forget), and style lints in the checker (naming,
  line length, layout; `agentica lint` is the home of suggestions).
- **Tooling and library:** rename and refactor commands (agents edit files well;
  `refs` gives the places); a package registry, private registries, publishing
  commands, signatures, branches, and semver beyond `version` requirements
  over tags (05b-modules.md: one name has one repository and folder, a pin or
  requirements that one tag satisfies, and two majors use two names); a
  template read at run time (it needs `eval`); raw string literals for regex;
  an Elixir-style `@doc` attribute and YARD-style `@param` tags.
- **A musl (Alpine) build and the VM as a shared library:** the musl build stays
  apart from the glibc release, and loading the VM as a shared library through
  the FFI was rejected (two garbage collectors, clashes over `exit` and stdio).

**Composition instead of inheritance.** To "inherit" behavior:

1. The interface is a struct of `Fn` fields, for example `Storage` with `get`
   and `put`; `s.put(a, b)` calls a field.
2. A wrapper (decorator) function takes a base value and returns a new one with
   some fields replaced, keeping the others: `def logged(base: Storage) ->
   Storage` returns `base.with(get: ...)`, where the new `get` logs and then
   calls `base.get`.
3. A facade module passes on names from other modules with re-exports
   (`docs/grammar/05b-modules.md`), like Elixir's `defdelegate`.

An adapter or facade that builds a path from a name must check it with an
allow-list first: not empty, only ASCII letters, digits, `-` and `_`.
