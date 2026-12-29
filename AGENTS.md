# Agentica

Interpreter for the Agentica language. One binary, `dist/agentica`: a C VM that
runs every program, with the front end (written in Agentica, compiled to
bytecode) and the `std/` sources inside. The build starts from the checked-in
`bootstrap/stage0.agcb` and needs only a C toolchain (and the `std/` sources);
with a C++20 compiler, a Linux x86-64 or arm64 build also has AsmJit.

## Map

```text
VERSION             the version, one line (read by the Makefile)
compiler/           the front end in Agentica, one folder per context
                    (`ls compiler/`; map: references/repo-map.md of the
                    development skill); front_end.agc is the program the
                    binary carries
Makefile, mk/       the build (`help` in the root); one mk/*.mk per area,
                    included in a fixed order
bootstrap/          stage0.agcb: a checked-in front end that the build starts from
vm/                 C11 VM: values, interpreter, loader, GC, tasks, I/O, HTTP, JSON;
                    agentica.c is the main of the binary (`run`, front end, hand-off)
stdlib/             std/ modules written in Agentica; CORE lists the compiler/
                    files that std/analysis embeds
tests/              pytest: test_<area>.py; test_spec_<area>.py are the language
                    rules through the CLI; fixtures/ (goldens, Node/Python peers)
examples/           small programs per feature (README.md lists them)
docs/               grammar/ (the language definition, index: docs/grammar.md),
                    vm/ (VM design), decisions/ (what was decided against, and
                    why), bdd.md (the BDD contract), vm-benchmarks.md; the
                    agent evaluation lives in agentica-lang/evals
site/               Hugo documentation site: content/, content.es/ (Spanish
                    pages), versions/ and the layouts/ overrides; the look
                    and the layouts come from themes/docs-theme (a submodule)
benchmarks/         make bench: the VM programs, with their .expected goldens
skills/             agent skills for people who use Agentica (programming, style)
.agents/skills/     agent skills for work on this repository, with links to skills/
```

`docs/grammar.md` indexes `docs/grammar/`, and `docs/vm/` and `docs/decisions/`
have a `README.md` index; files keep their section numbers (`§10.4`), so gaps
stay.

## Commands

- `poetry install --only test --no-root`: the pytest environment.
- `make`: build `dist/agentica` (`git submodule update --init` first). Linux
  uses system libgc, OpenSSL and zlib (`pkg-config`);
  `make AGENTICA_GC=vendored AGENTICA_OPENSSL=vendored AGENTICA_ZLIB=vendored` links them
  statically. `make fixed-point` checks the bootstrap once more;
  `make stage0` refreshes the seed (`references/ci.md` of the development
  skill).
- `make test TESTS="tests/test_vm_bits.py tests/test_spec_checker.py"`: a
  subset. `make test` alone runs everything (`JOBS=8` sets the workers).
- `make vm-test`: the C tests. `make test-cli`: the command line tests.
  `make site` before merging a site change.
- `dist/agentica file.agc` runs a program; `... check file.agc` checks;
  `dist/agentica run -- file.agcb` runs compiled bytecode.
- `make test-slow`: the `@slow` cases (sets `AGENTICA_TEST_SLOW=1`); CI only.
- `make vm-tsan`: the C tests of the code that threads share under
  ThreadSanitizer, in a build without libgc. `make test-shared`: the binary
  test modules with every lock and held check of the shared state on. Run
  both for shared-state C changes.
- `make tests KIND=files` (the destructive filesystem cases) runs only in the
  Docker sandbox or an ephemeral CI runner, never on the host
  (`references/ci.md` of the development skill).
- `make goldens` rewrites the VM goldens, `tests/fixtures/cli/forms.json` and
  the fast-tier front-end goldens; commit them. The slow-tier manifests of
  `tests/fixtures/frontend/frozen/` need the full `python3 tools/refreeze.py`.
- The steps of `ci.yml`, `sweep.yml` and the tests of `release.yml` are
  make targets; run them locally the same way.

## Tests: what tests what

`make test` runs each `tests/test_*.py` module in its own process (pytest).
Every kind below starts from one of those modules or from a make target, so a
broken VM or test runner cannot make its own tests pass.

| What | Where | Run by |
|---|---|---|
| language rules, diagnostics | `tests/test_spec_<area>.py` (`--json check`, code and span) | `make test` |
| front-end stages | `tests/test_frontend_*.py`, goldens in `tests/fixtures/frontend/` | `make test` |
| VM behavior | `tests/fixtures/vm/*.agc` + `.expected`, Node/Python peers | `make test`, `make vm-golden-check` |
| VM C code | `vm/tests/*_test.c` | `make vm-test`; shared state: `make vm-tsan`, `make test-shared` |
| CLI | `tests/test_cli_*.py`, `tests/fixtures/cli/forms.json` | `make test-cli` |
| `std/` modules | `tests/std/*_test.agc` (`agentica test`) | `tests/test_unit_test.py`, `tests/test_std_<module>.py` |
| `agentica test`, `std/bdd` | `tests/test_unit_test.py`, `tests/test_bdd*.py`, `tests/bdd/specs` | `make test` |
| slow tier, sanitizers, fuzz | `@slow` / `pytest.mark.slow` cases | `make test-slow`, CI only |

- Tests written in Agentica are for the behavior of `std/` modules. The
  language, the VM and the test runner are tested from outside: pytest through
  the CLI, goldens, or an independent peer.
- A pytest module that runs `.agc` tests asserts how many passed, so a run
  that tests nothing fails.
- An algorithm with a known model (a heap, a codec, a parser) also gets a
  differential test against a Python or Node peer.
- When: while working, the modules of the area you change
  (`make test TESTS=...`) and the make target of the layer (`vm-test`,
  `vm-tsan`, `test-cli`); `make goldens` after an output change, committed.
  CI runs the rest on every PR.

## Where to read

| Task | Read |
|---|---|
| any change to compiler/, vm/, tests/, CI, `site/` or `benchmarks/` | `.agents/skills/agentica-development/SKILL.md`, then only the references it names |
| a C VM PR review | `.agents/skills/vm-c-critic/` |
| a PR from branch to merge (reviews, fixes, CI, merge) | the `dev-workflow` skill, then "Pull requests" in `.agents/skills/agentica-development/SKILL.md` |
| a release or beta (version bump, tag, notes, Pages) | `.agents/skills/agentica-release/` |
| docs, a site page, a skill, a CHANGELOG entry, a doc comment or a PR body | `.agents/skills/documentation-writing/` |
| translating a page of `site/content` into Spanish, or reviewing such a translation | `.agents/skills/docs-i18n/` |
| an audit of builtin or std/ signatures (defaults, simpler APIs) | `.agents/skills/api-simplification-audit/` |
| language rules | `docs/grammar/` |
| builtin functions and `std/` modules | `site/content/library/` |
| writing `.agc` programs | `skills/agentica-programming/` |
| writing or reviewing `.agc` style | `skills/agentica-code-guidelines/` (`site/content/style.md` is its page for people) |
| what is planned or in progress | GitHub issues: `gh issue list -R agentica-lang/agentica -l area:std -m <version>` (labels `area:*`, kind, platform; a milestone per release) |
| what shipped | `CHANGELOG.md` and the merged PR |

## Rules

- Stages: each takes the previous stage's output and returns data or exactly
  one `diagnostic`; it stops at the first error, never prints, and never lets
  a runtime error of the front end escape: a failure is a diagnostic.
- Pure core: every folder of `compiler/` except `io/`, `app/`, `bdd/` and
  `embedded/` never calls `File`, `Dir`, `Path` (except `Path.join`),
  `System`, `Process`, `FrontEnd`, `IO`, `TCP`, `TLS`, `HttpWire`, `Time`,
  `Random`, `Task`, `Channel`, `GC`, `Profile`, `LogRegistry` or `puts`, and never
  imports `io/`, `app/`, `bdd/` or an impure `std/` module. They reach the
  machine through the `Workspace` record (`modules/workspace.agc`), which
  `io/host.agc` builds and `app/` passes in. `app/`, `bdd/` and `io/` may do
  I/O. `tests/test_style_core_purity.py` enforces it.
- Diagnostic codes are stable, prefixed by stage (`LEX-`, `PARSE-`, `CHECK-`,
  `RUNTIME-`, `LOWER-`, `BYTECODE-`) or by area (`BUILD-`: what `build --exe`
  refuses or warns about; `PKG-`: the manifest, the lock
  and the package cache; `QUERY-`: the query commands, exit 2; `LINT-`: the
  suggestions of `agentica lint`, which are not errors; `SESSION-`: the
  entries of a session of `std/code`; `AOT-`: what `run`, `test` and `compile`
  warn about the C of marked functions), and carry a source span. A `PKG-` error
  about `agentica.toml` or `agentica.lock` carries the file and the key path
  instead (`key_path` in `--json`; a missing or unreadable file has the file
  alone). Tests assert the code (and the span, or
  the file and key path, when it matters), never message text.
- `compiler/` is the front end: every language change (syntax, checker rule,
  builtin row, builtin record or enum entry, message text) goes there, with its
  golden. The files `builtins_data.agc`, `builtins_<module>.agc`, `check_tables.agc` and
  `unicode_table.agc` are edited by hand. `vm/unicode_data.c` is frozen
  checked-in data (see its header). These rules are defaults, which a PR may
  relax when following them costs more than it saves; the PR says which rule it
  relaxes and why.
- One way per thing, and it is the Ruby form (name, method form, syntax). A
  non-Ruby internal name has the Ruby name as alias, and every user-facing
  text shows only the Ruby form (rule and exception: the development skill).
- Core grammar only (sections 4–6): user enums, structs, functions and type
  aliases (all may be generic), `case`, file modules with explicit
  imports/exports, builtin `List[T]`, `Map[K, V]`, `Result[T]`, and `try`.
  Planned syntax is described in its GitHub issue until it lands. No
  placeholder files or nodes for later phases.
- New features are VM-only, tested with golden outputs and independent
  Node/Python peers.
- Python tests use pytest, pytest-xdist and Hypothesis (test-only Poetry
  dependencies); `unittest.TestCase` modules (from
  `tests.agentica_test.TestCase`) are collected too. Node and Python peers
  (curl included) use the standard library only. Dependencies: the C submodules
  and AsmJit (C++) in `vm/third_party`, the pinned jscpd in `tools/jscpd` and
  the docs theme (with the site highlighter) in `site/themes/docs-theme`;
  nothing else.
- The VM is C11. The one exception is AsmJit, the optional second code generator
  of the JIT: its library and `vm/jit/asmjit_emit.cc` are C++, without
  exceptions or RTTI and without linking the C++ library, behind the C interface
  of `vm/jit/asmjit_emit.h`. No other C++, and the VM must build without it.
- Network and process tests are hermetic: localhost, port 0, no external
  services, everything cleaned up. TCP/HTTP interop uses an independent
  protocol implementation as the peer. Fixtures go in `tests/fixtures/`.
  CI installs the tools and fails if one is missing; local runs may skip.
- Two test tiers: fast is the default; slow cases (frozen corpus, generated
  inputs, stress) use `@slow` (unittest) or `pytest.mark.slow` and run only
  in CI. Sanitizers, gc-stress, fuzz and full sweeps are slow by nature.
- Planned and pending work lives in GitHub issues of `agentica-lang/agentica`
  (kind label, `area:*` label, a milestone per release). A PR that finishes one
  says `Closes #N` and updates the development skill when it changes how to
  work. Plans and designs of planned features live in their GitHub issue;
  shipped work lives in `CHANGELOG.md` and the merged PR. `docs/decisions/`
  holds what was decided against for ideas with no open issue; a planned
  feature's rejected options stay in its issue. A PR that lands a feature
  moves its rules to the grammar, `docs/vm/` or the site.
- When the language changes, update `docs/grammar/`, the site page and the
  programming skill together. When a builtin or a `std/` module changes,
  update its page in `site/content/library/`, the only home of the library
  reference, and the programming skill. Keep
  `skills/agentica-programming/SKILL.md` as short as possible (the
  table of references and what nearly every task needs): language rules go in
  its `references/language-*.md`, library detail in `references/<area>.md`.
  The skill is self-contained and does not read the grammar.
- A user-visible change adds an entry under `## [Unreleased]` in
  `CHANGELOG.md`: one short line per change, for users (details belong in the
  PR and docs); mark a breaking change `**Breaking:**`.
- Do not create new files under `docs/` (outside Hugo's `site/content/`)
  unless the user asks for one or accepts your suggestion. Progress and
  evidence go in the PR or the CHANGELOG. Change docs only when strictly
  necessary (`.agents/skills/documentation-writing/`).
- Prose wrapping: `site/content/` keeps one line per paragraph or list item.
  Markdown prose in `docs/`, `skills/` and `.agents/skills/` wraps at 80
  characters; code blocks keep their line breaks.

## Working style

- Think briefly. If something is unclear, try it, see what fails, then fix it.
- Use simple words.
