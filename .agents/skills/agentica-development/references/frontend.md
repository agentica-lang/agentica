# Front-end recipes and gotchas

Read before editing `compiler/`.

## The front end in Agentica

### Stages and files

`compiler/` has one folder per context (`references/repo-map.md` lists the
files); a new file goes in the folder of its context. An import inside a folder
is the bare name (`"lexer"`); across folders it is relative
(`"../syntax/types"`). Each stage returns its typed outcome, data or one
diagnostic: `Lexer.lex` returns `Diag.Outcome`, and other stages may use
`Result` with a packed `Problem` (`references/stages.md`).

- `modules/link_env.agc` (`Env` and `Settings`): `stdlib/` and the environment
  are passed in, never read inside. A new environment variable gets a `--name=V`
  flag in `link.agc`, `check.agc`, `lower.agc` and `bytecode.agc`, and a value
  in the hermetic test environment.
- Packages (`packages/`): rules in `docs/grammar/05b-modules.md`. Docs
  (`docs/`): `agentica doc` links a module only when it has re-exports.
- Query (`query/`): `type-at` and `refs` link and check
  (`analysis/front.agc` `query_file`; a missing `main` is not `CHECK-MAIN`);
  `symbol` links only. A local comes from `locals.agc` and `Checked.bound`, kept
  apart from `Checked.types` so lowering never sees it. The tree has no span for
  a name inside a call or a pattern, so `written` reads the dotted name from the
  text. Test a query by name and by position (`FILE:LINE:COL`): editors use
  the position, which resolves through other code (a re-exported builtin type).
- Formatter (`format/`): a syntax change updates the printer in the same PR. A
  node without a layout rule makes `fmt` refuse the file (`FMT-INTERNAL`); it
  never guesses. Heredocs are printed byte for byte and force a broken call.
  Goldens: `tests/fixtures/frontend/format/`.
- Analysis (`analysis/`, `std/analysis`): `analysis.agc` is the one
  implementation of `check`, `outline`, `type-at`, `symbol`, `refs` and `lint`,
  called by `app/` and `stdlib/analysis.agc`. It returns the plain structs of
  `model.agc` (no enum; `""` and empty lists for absent values), which `query/`
  prints. `stdlib/analysis.agc` compiles `stdlib/CORE` as
  `std/internal/compiler/`, so anything the library needs must be there.
  - Session cache (`cache.agc`): node ids have gaps and are not in walk
    order, so nothing reads a node id except through a node it holds. A cached
    root is used only when `Cache.find` sees the same fingerprint and texts
    (`test_std_analysis.py` compares cached and uncached answers).
    `Analysis.entry` and `adopt` move a root between sessions with
    `Cache.alone`, never merged, since two caches' ids can overlap.
  - Check cache (`modules/check_cache.agc`, `io/check_cache.agc`; `check`,
    `type-at` and the compile of a run or `compile`): one file per imported
    source in `_build/check/`, holding digests and a same-length stub (bodies
    and private functions blanked, except
    one-line functions, templates and generic functions with JSON or field
    needs, and what the generic ones call). A module whose tree digest the entry
    vouches for is `clean`: its bodies are not checked, and it is parsed from
    the stub (`json_needs` still reads the kept bodies). A walk with a stubbed
    module that is not clean is redone without stubs, so the answer is always
    the cold one. Anything the core or the CLI adds to `Modules` or `Checker`
    that new entries depend on must be in the tree digest (`Modules.shape_of`).
    `test_check_cache.py` compares cold, warm and `--no-cache` runs.
  - Entries of compiled modules (`app/kept_pipeline.agc`, `kept_build.agc`,
    `io/kept_store.agc`): one `.mod` file per imported source in
    `_build/bytecode/`. The code of a file may depend only on its key
    (`key_of`: the compiler, the tree digest, the places of the defaults); a
    file whose code depends on more is refused (`Keep.refused`). Any doubt
    compiles the program whole. `test_kept_build.py` (in memory, with counts)
    and `test_kept_on_disk.py` (new processes) compare both after edits, and
    `test_kept_tests.py` does so for the groups of `agentica test`.
  - What an importer sees (`modules/interface.agc`): the tree digest holds the
    interfaces of the imports, not their texts, so an edit of a body leaves
    the importers alone. A new thing that the check of a file reads of another
    one must be in `Interface.of_text`, with an edit in `EDITS` of
    `test_check_interface.py` that fails without it.
  - Several files (`check_group.agc`; `check_batches` in `app/cli.agc`): the
    files of a project are linked and checked as one program, which only ever
    says that a file passes, or that it passes the type check and which style
    problem it meets first. Every other file is checked alone, which gives its
    diagnostic, with the trees that the group parsed (`Front.query_sharing`).
    The group enters in the check cache the modules whose every function is in
    `Checker.Recovered.passed`, also beside a broken one, so those checks are
    cheap. `test_check_groups.py` compares both, also over random edits, and
    says which files a group takes.
  - An error in a shared module (`Answer.met`, `Known.stopped`; `check_left`
    in `app/cli.agc`): the group, or the proof below when one file alone keeps
    a root from passing, says where a file meets its first problem. The first
    file with that place is checked alone; when it gives that very problem,
    the later ones take it. Any doubt (a file met in two ways, a host module, a
    problem of a declaration or an instance) leaves the place out, and the
    file is checked alone. `Parses.broken` keeps the imported files whose own
    text does not load, so no root lexes them again.
  - Files that passed (`check_proof.agc`): an entry also holds the digest at
    which its file passed as a root and the files its imports name. The next
    `check` makes that digest from the texts and the entries, with no parse,
    and resolves every import again; the same digest is `ok` when each file
    below passed with its present text. A file that only waits for one below
    is looked at again after the changed files were checked. So whatever can
    change the verdict of a root must be in the text, in the tree digest
    (`Modules.shape_of`, `origin_text`), in `CheckCache.root_digest`, in the
    head of the entry (`io/cache_files.agc`), or be looked at again by
    `check_proof.agc`. Only a new input that no text shows needs work: add it
    to one of these, with a case in `test_check_groups.py`.

### Pure core, one port

The pure folders (AGENTS.md) may import only the `std/` modules on
`PURE_STD_MODULES` of the test. `Workspace` travels in
`Env.Settings.workspace`; a test can build one over an in-memory tree. A new
need of the machine is a new `Workspace` field, built in `io/host.agc`.

The entry programs (`syntax/lex.agc`, `syntax/parse.agc`, `modules/link.agc`,
`check/check.agc`, `lower/lower.agc`, `bytecode/bytecode.agc`,
`catalog/catalog.agc`, `aot/aot.agc`) may call `System.args`, print with `puts`
and import the `io/` adapters. A new entry program needs a line in
`ENTRY_PROGRAMS`.
`tests/test_style_core_purity.py` fails on a call or an import. The linker
(`modules/`, `packages/`) imports no later stage. `catalog/` imports only
`syntax/` and itself, so every later stage reads it.

Code style follows the speed rules: build lists with `push`, strings with
`join`, and loops rather than recursion over the input.

## Text forms and runners

Each stage has a text form that the goldens compare.

```sh
dist/agentica compiler/syntax/lex.agc file.agc        # lexer tokens: `== path`, then one line per token or ERROR
dist/agentica compiler/syntax/parse.agc file.agc      # parser tree, one node per line
dist/agentica compiler/modules/link.agc --stdlib=$PWD/stdlib dir/root.agc   # --ids: id ranges per module
dist/agentica compiler/check/check.agc --stdlib=$PWD/stdlib file.agc      # types and resolutions
dist/agentica compiler/lower/lower.agc --stdlib=$PWD/stdlib file.agc      # IR; --burn=N starts N calls deeper
dist/agentica compiler/bytecode/bytecode.agc --stdlib=$PWD/stdlib file.agc -o out.agcb  # several `FILE -o OUT` pairs allowed
dist/agentica compiler/aot/aot.agc --stdlib=$PWD/stdlib file.agc          # what fits C and what is refused; --c: the C
```

Goldens: `tests/fixtures/frontend/<stage>/` (`ls` shows the file kinds). They
hold message and help text on purpose: a deliberate exception to "tests assert
codes, not messages". Module fixtures are folders in `modules/`: `root.agc`, an
optional `fixture.env` (`AGENTICA_PATH=`, `XDG_DATA_HOME=`, where `@/` is the
fixture folder), and `fixture.links` (`LINK TARGET`, made as symlinks in a
copy).

## Rules for the code

- Spans and positions: `references/stages.md` ("Conventions"). Node ids follow
  post-order; the writer and lowering rely on the order of the function table,
  registers and first-named sources. Keep them.
- Code that changes at run time (a session of `std/code`): a lookup by name (a
  type, a JSON name, a function) can find both the old and the new definition,
  so key it by table index, and test a task started before the redefinition. A
  module is its resolved path, not its spelling.
- A per-item helper that rescans a shared input (every item of an
  entry walking the whole token list) makes a linear pass quadratic: collect
  what the items need in one pass and hand each its slice. When a change
  touches per-item code of `compiler/session/`, time an entry of 1,000 to 4,000
  lines against the base binary. A re-parse of a lexer rule (a heredoc end line)
  uses the lexer's exact rule, or reuses the token's own end.
- A type rule that reuses the walk of JSON (encodable, decodable) checks that
  the walk's stand-ins for a type parameter (`Int`, `Nil`) keep the traits the
  new rule reads (Optional-ness, the key kind of a `Map`). Add spec cases
  through generic structs and enums (`Box[Optional[Int]]`, `Index[UInt64]`).
- A check that guards security or consistency (`native/` sources force a
  build, an integrity check) gets a test on the users' path that fails when the
  check is mutated: install, run, change the input, run again. An
  always-passing stub must turn a test red. A cache-hit path (the bytecode
  cache) runs the integrity checks of the cold run, or no doc says "checked
  once a run".
- Key a per-type table by `Types.json_name`, never `Types.to_text` (it drops
  the `@N::` module); test two modules that declare the same type name.
- Parser tables are module constants (`NESTING_LIMIT`, `LEVELS`,
  `COMPOUND_OPERATORS`, `LITERAL_KINDS`, `GRAPHIC_RANGES`); do not rebuild them
  in zero-argument functions.
- Lexer: text is a `List[String]` of characters (`text.split("")`) followed by
  three `""` sentinels, so scans need no bounds test. Every stop set includes
  `""`. Keep cached `top` and `depth` in sync with `delimiters`, and recompute
  `column_base` whenever `line_start` changes. Calls cost more than assignments
  on the VM: measure before restyling hot functions (a tail-recursive
  `state.with(...)` measured 3-6% slower).
- Depth limits: the parser and the checker stop at 1,000 levels
  (`references/stages.md`); lowering uses at most 3 VM frames per level; the
  writer recurses only on JSON field types (1 frame per level, at most 1,024).
  The VM call limit is 10,000 frames, so recurse on the tree only with a bounded
  depth, or use an explicit stack and loops. The linker's rewrite is about one
  VM call per level.
- The checker's `Cx` is immutable; state is a threaded `St`; scopes are one
  persistent `Map` that a scope snapshots and restores. `Checked.types` is a
  `List[Type]` indexed by node id (a `Map` measured 50% slower). A builtin
  method call is checked as a call with the receiver as an `Ast.Expr.Typed`
  first argument, added by the checker, never by the parser.
- Module constants: `NAME.x` parses as a module call; only the linker makes
  `ConstRef`, turning a receiver one into a `FieldAccess` when the call has no
  parentheses and no arguments. `check_const.agc` runs after `main`, in
  `Checked.constants` order.
- Default parameters: `Param.default`, rewritten by the linker with the
  declaring module's names. `check_defaults.agc` checks order and shape;
  `defaults.agc` is shared by the checker and `lower_argument`. A default may be
  the name of a constant (`ConstRef`) whose value is a constant form: the
  lowering writes the value in place (`Const.in_place`), so a call reads no
  global. Compiler code must not use defaults until `bootstrap/stage0.agcb` can
  compile them (the two-step refresh in `references/ci.md`).
- Named arguments: the parser keeps them in `Call.named` and
  `MethodCall.named`. The checker binds them (`check_named.agc`,
  `Defaults.bind`) to a call whose `args` are in source order and whose
  `slots` give each argument's parameter, recorded by call id
  (`Checked.slots`). `param_of` and `argument_for` read the slots; a builtin
  rule other than Plain or Prelude gets the arguments in parameter order.
  `lower_call` binds the call again from `Cx.slots` and runs the arguments in
  source order into their parameter registers. `error(...)` keeps its own
  named arguments (the fields of its Error).
- Builtin defaults: a catalog parameter may have
  `default: Model.Default.Whole(0)` (`Model.Named`; also `Real`, `Text`, `Flag`,
  `Nothing`, `EmptyList`, `EmptyMap`, `EmptyBytes`, `Variant("TaskExit.Ok")`).
  `lower_call` fills the omitted arguments (`lower_builtin_default`) and emits
  `call-builtin` with the full count, so the VM never sees a short call. A
  default is only for a Plain or Prelude row with no alternatives
  (`Builtins.default_problem`, checked by `test_frontend_catalog.py`).
- Import forms and the linker's `named` table: `references/stages.md` (Linker).
- Type aliases: `check_register.agc` registers them before signatures;
  `check_types.agc` expands them (`CHECK-TYPE-ALIAS-CYCLE`): the arguments
  first, then the target with only the alias's own parameters in scope, then the
  arguments put in as a plain substitution (a name in the target is never an
  enum parameter of the use).
- A builtin generic type name that is not in `RESERVED_TYPE_NAMES` must mean
  the same to the checker (`CheckTypes.resolve_type`: aliases first, so a user
  `type Name[T]` wins in the checked file) and to the linker
  (`compiler/modules/resolve.agc`, for the modules a file imports). If they
  differ, a module's signature means two things to two importers ("expected
  Address[Int], found Address[Int]"). So a new
  builtin type name has one resolution order that both use, or refuses user
  declarations of the name (`CHECK-REDEFINED-NAME`).
- When a builtin name becomes reserved or unreserved, or a builtin type is
  added, add spec cases (`tests/test_spec_<area>.py`) for a root-file user
  `enum`, `struct` and alias of that name next to a `std/` module that uses the
  builtin, and for the root file building the builtin record itself. The linker
  gives both forms one dotted name, so a check by file cannot tell them apart.
- A name the VM matches as a builtin (`agc_error_struct`, a compatibility
  fallback in `vm/loader.c` kept for stage0) stays in `RESERVED_TYPE_NAMES`,
  with a `CHECK-REDEFINED-NAME` spec case, until the PR that removes the VM
  match: free a name there, not before. Match field types, not only names.
- When `std/` re-exports a builtin type, check that `agentica help` and `doc`
  list it, not only the checker.
- A rule about "inside the module" (private fields, `private` declarations)
  is tested both ways between a file and a module block in it: the block is a
  module of its own (an `@N::` prefix) whose scope is lexical.

## Common tasks

Run the stage's tests after each change:
`make test TESTS="tests/test_frontend_<stage>.py"`, then refreeze the goldens
the change touches on purpose, and read the diff.

### Add a keyword or operator

Edit the `compiler/syntax/lexer.agc` tables: keywords go in `WORD_ACTIONS` (1 or
2 for block openers, 3 for `end`); operators go in `OPERATOR_KINDS` and
`SINGLE_LEXEMES` or `PAIR_LEXEMES`, with characters in `CLASSES` (and
`PAIR_SECONDS` for a new second character). If the parser acts on it, handle it
in `parser.agc` or `parse_base.agc`. Add a golden in
`tests/fixtures/frontend/lexer/`, and a spec case in `tests/test_spec_<area>.py`
if syntax changes.

### Add an AST node

Add a struct to `ast.agc` with `id` first and `span` last, plus a variant in
`Expr`, `Stmt` or `Decl`. Construct it in `parser.agc` with the span from the
first to the last consumed token (`Base.span_from`) and the next free id. Update
every walker: `rewrite.agc`, `ast_walk.agc`, `ast_copy.agc` (both `ids_*`
and `fresh_*`), `modules/import_use.agc`, the checker, lowering,
`parse_text.agc`. Parser golden: `tests/fixtures/frontend/parser/NAME.input`.

### A new AST field, or a rewrite into an existing node kind

The program still checks and runs, so only this list finds the bug:

- A new field: `rg` the node's struct and list every place that builds,
  rebuilds, rewrites or reads it: the parser (`piped_call`, `pipe_node`,
  block attach), `rewrite.agc`, `ast_walk.agc`, `ast_copy.agc` (a field
  that holds nodes, in both `ids_*` and `fresh_*`), `fmt` and its comment
  placement, inference, `check_pipe_method`, the bodies of calls, `lint/`, the
  queries. Carry the field through each, or say in the PR why it cannot
  matter. A rebuild that drops it loses source silently.
- A rewrite into a node kind that exists (`x |> f(a)` into a `MethodCall`):
  every way the checker resolves that kind (field calls, `Fn` fields,
  constants, methods) now applies to the rewritten form. Decide each one; a
  form that may only mean a method is an error on the others.
- Hard inputs cross the new form with a pipe, a trailing block, named
  arguments, an alias and an imported module, and a callee with and without
  defaults and with `Fn` last or not.

### Add syntax

Add tokens first if needed, then the node, then a parse function called from the
right place (statement, primary or program parser). Add a valid test and a
rejection test that asserts the code, in `tests/test_spec_<area>.py`. The syntax
is Ruby's when Ruby has one; another habit gets a diagnostic with a `help:`.

### Syntax change checklist

Required for a lexer, parser, checker-rule or `fmt` change, before review: fixes
made only for the reported input kept missing the cases next to it.

- Generate programs from contexts × block forms × chain kinds (such as 12 × 8
  × 17). For each program that `check` accepts, `fmt` succeeds, its output
  checks, a second `fmt` gives the same text, and `fmt --tree` prints the same
  for the input and the output.
- A lexer frame change: put each block opener of `WORD_ACTIONS` (action 2)
  both last in its block and followed by another statement, inside `[]`, `()`,
  `{}` and nested `do` blocks: `if`, `while`, `for`, `case` and `do`. `def`,
  `struct` and `enum` are top-level declarations, so they get only the first
  two cases. A construct that is last in its block hides a frame imbalance.
- Frozen corpus: rewrite the valid programs that now fail so they check again,
  refreeze every tier (no `--fast-only`), and compare the first diagnostic of
  every corpus program with a binary built from `origin/master`; the main
  checkout's `dist/agentica` may be stale. Manifest sizes hide a negative
  program whose first diagnostic changed.
- The design draft checks `std/` and the frozen corpus for name clashes, what
  every loader path (old seeds, hand-written bytecode) does without a new
  builtin, and that catalog alternatives are chosen by arity.

### Add a diagnostic code

Raise it with the stage helper (`Base.bail`, `Failure.problem`) and a span.
Test the code and the location (`start`, `covers` from `--json check`), as in
`tests/test_spec_checker_rest.py`. A table of programs is checked by one
`check` call: a module fixture passes them all to `check_many`
(`tests/spec_support.py`), and each case looks its diagnostic up, so it keeps
its own test id. When a test builds its program from the row, `Batch.table`
replaces `pytest.mark.parametrize` and takes the builder (as in
`tests/test_spec_extern.py`).

The message never indexes a list that can be empty (`types[0]`). A rule that
computes candidates gets a typo spec case (`x.lenght`).

A checker rule that relaxes a type (`JSON.Value` gets `==`) can break a spec
test that used that type as its negative example: `rg` the tests for it.

### Add a builtin rule

Add a `Rule` variant in `builtin_model.agc`, an arm in `check_rule`
(`check_rules.agc`), and an arm in `rule_name` or `later_rule_name`
(`catalog_text.agc`; otherwise the text prints `?`). Add a calling fixture (a
fast test requires one), and edit `frozen/check/builtin-rules.expected` by hand.

A trailing option of a Plain row is a default, not a second row:
`Model.Named(name: "seed", type: Types.Type.Int, default: ...Whole(0))` (see
"Builtin defaults" above). Use an alternative form only for another rule or
another result type (`Map.get`).

### Add an opcode or a pipeline stage

See "Where new code goes" in SKILL.md; for an opcode, "Refreeze" has the stage
order. A new stage also needs an entry program that prints its text form (like
`check.agc`). Many small spec cases go in
`tests/fixtures/spec/checker-rest.json`.

### Speed change to a stage (differential run against master)

Keep every token, span, diagnostic and byte. Compare master's stage with the
branch's on the same binary:

```sh
mkdir -p /tmp/master-src && git archive origin/master compiler | tar -x -C /tmp/master-src
dist/agentica compiler/syntax/lex.agc $(git ls-files '*.agc') > /tmp/new.out
dist/agentica /tmp/master-src/compiler/syntax/lex.agc $(git ls-files '*.agc') > /tmp/old.out
cmp /tmp/old.out /tmp/new.out
```

Add generated inputs (CRLF, bare CR, non-ASCII, bad escapes, unclosed brackets,
interpolation), and every prefix of one construct-rich text, which covers each
end-of-text position. Finish with `make fixed-point` and `make goldens`, which
must leave `git status` clean. Put the result in the PR body.

## Refreeze: `tools/refreeze.py`

`poetry run python tools/refreeze.py` reruns the pytest modules
`tests.test_frontend_<stage>` with `AGENTICA_REFREEZE=1`: a golden mismatch
rewrites the golden and logs the change. Run it in the Poetry test environment.
Flags: `--fast-only` (skip the slow tier), `--stage lower` or `--stage
lexer,parser`, `--jobs N`. It prints what changed (manifest entries, or a
unified diff for a text golden) and freezes whatever the stage prints, so read
`git diff` and judge each change. Other assertions still fail. A manifest keeps
only hashes; to see an output, run the stage by hand.

- Default stage order: lexer, parser, modules, check, lower, catalog, bytecode,
  aot.
  With a new opcode, run refreeze twice, or run `bytecode` first (`--stage
  bytecode`); `lower` reads the frozen opcode table. Use `--jobs 1` so stages
  run in dependency order. The second run must print `nothing changed` for every
  stage.
- A stage whose tests are all skipped (a missing tool) freezes nothing: the tool
  exits 1.
- Two goldens have no Agentica source, so refreeze never changes them. Edit them
  by hand in the same PR as the code or builtin that adds a line:
  `frozen/check/codes.expected` and `frozen/check/builtin-rules.expected`.

### Frozen comparisons

The slow tiers compare the stages with the frozen outputs in
`tests/fixtures/frontend/frozen/` (`tests/test_frontend_<stage>.py`, through the
product CLI); helpers in `tests/frontend_support.py` and `frontend_cases.py`.

- `frozen/corpus/*.json` is a fixed set of inputs (a new `stdlib/` file is not
  in it); its texts still change when the language does ("Syntax change
  checklist").
- Manifests `frozen/<stage>/<set>.sha256` hold the output's and the input's
  SHA-256 and size. `.agcb` files hash without the length and the version text,
  so a release does not change the freeze. `stdlib-registry.expected` (a new
  `stdlib/` file is one line) and `check/tables.expected` (a copy of
  `check_tables.agc`) are the other lists.
- Every input has a golden and no golden is left over.
- Fixtures that Python reads live are frozen with derived results
  (`modules/<name>/`, `limits/limits.agc`, which imports the live `compiler/`,
  `parser/synthetic.input`, `bytecode/*.agc`): editing one, or a `compiler/`
  file `limits.agc` imports, changes a frozen hash. Refreeze and inspect the
  diff.

## Inputs that found real bugs

Run the ones your change touches before the PR.

- **Lowering that matches a shape of instructions** (`move_value`): list every
  place that emits the opcode (`rg '"field"' compiler/lower`). A codec's
  `.members` gives `field t t i` after a call, like a chain `a.b.c` (#2419).
  `make fixed-point` proves only the forms that `compiler/` uses.
- **Syntax before a declaration**: `fmt` with comments beside it, an entry of a
  `std/code` session, `definition` and `type-at`, with and without a `##`
  block before it.
- **Instantiation caches**: the key holds all that the result depends on, the
  privacy of the caller included. Test two modules in both orders and a nested
  type (`Box[Secret]`).
- **A test on types** refuses or binds a type parameter on every side. A limit
  bounds size (width, copies of a body), not only depth.
- **A pass that skips a region** still collects the facts that other checks
  need from it: test each construct inside and outside the region.
- **Check cache**: a module enters as passed only when all its bodies were
  checked in full, and sets are keyed by module key, never by file name. Test
  with only the importers on the command line, so the edited modules are stubs.
- **Sessions** (`session/`): declare a type alias again, write a type over
  several lines, use a type through a file that the session does not import,
  and time a failing entry with 100 annotated names (#2410).

## Agentica gotcha

- `==` follows IEEE 754 on Floats (`nan != nan`, `0.0 == -0.0`). Compare types
  with `Types.same?`; `compiler/` does not compare enums, structs or lists with
  `==` until `bootstrap/stage0.agcb` lowers them (`Value.equal`).

## Lexer gotcha: stray NL tokens

The lexer emits one `NL` per LF or CRLF outside `()`, `[]`, `{}`, including
blank and comment lines, so several `NL` can appear between statements. The
parser skips stray `NL` at top level and between statements; keep that skip when
adding statement forms.

The leading-dot and leading-`|>` rule of `docs/grammar/04-lexical.md` is
`continuation_follows?` (in the `CharClass.Newline` arm of `lex_from`), with
`ENDS_EXPRESSION`, `ends_in_type?` and `head_at` (the block head that never
joins); any other leading dot or `|>` stays and the parser rejects it.

A `##` block is one `DOC` followed by the NL of its last line, not a blank line.
Inline test programs end their top-level `end` with `end\n\n`
(`PARSE-MISSING-BLANK-LINE`).

## Comments and style

Style and comments follow `skills/agentica-code-guidelines/`: a `##`
block on each `def`, `struct` or `enum` you add or touch in `compiler/**/*.agc`.
`make check-compiler` enforces the 119-column limit (`CHECK-LINE-TOO-LONG`,
`[style]` of `compiler/agentica.toml`).

## The command line in Agentica

`Cli.run` (`references/stages.md`, "Command line") runs a command through
`pipeline.agc`, which the BDD driver shares. A command never prints: it returns
a `Reply` (code, stdout, stderr), and `cli.agc` writes it. `cli_text.agc` keeps
the help texts as data. `tools/release.py smoke` matches some `help`, `--help`
and `--version` output, which no PR check runs: a change of that output
searches `tools/release.py` for the old text (`rg`).

To run a `compiler/` change without the build chain:
`dist/agentica run -- build/stage/stage2.agcb --version V --stdlib stdlib --self PATH -- WORDS`
(`tests.agentica_test.front_end_command` builds it).
