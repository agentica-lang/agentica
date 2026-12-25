---
name: agentica-development
description: >-
  Develops the Agentica interpreter: the front end written in Agentica
  (compiler/) and the C11 bytecode VM (vm/), with their tests, build, CI, site
  and benchmarks. Use when working in the agentica repository on compiler/,
  vm/, tests/, site/, the Makefile or CI. Don't use for writing Agentica
  programs (agentica-programming), for the grammar documents alone, or for
  other C projects.
---

# Agentica development

This file says how to work and which reference to read; the tree is in
`AGENTS.md`. Load only the references your change needs.

- Read the GitHub issue of the work first
  (`gh issue view N -R agentica-lang/agentica`) and build only what it asks;
  the design of a planned feature is in its issue. What was decided against:
  `docs/decisions/`.
- One way per thing, and it is the Ruby form (name, method form, syntax). A
  builtin row has the Ruby name (`String.strip`, `Int.to_s`, `List.join`); a
  few keep an older Agentica name with the Ruby name as its alias
  (`List.filter` and `select`; `method_aliases` in `check_tables.agc`). Every
  user-facing text (help, diagnostics, docs, site, skills) shows only the
  Ruby form (`list.select`, not `List.filter`). A habit from another
  language (`trim`, `len`) gets a `help:` hint (`foreign_kind_methods`,
  `foreign_names`), not a second accepted form; an old Agentica name gets no
  hint, it is an unknown name with the usual did-you-mean. The VM keys
  (`implementation`) keep the old names: stage0 and compiled bytecode import
  them. Exception: Ruby's own synonyms are all accepted (`length`/`size`,
  `collect`, `inject`, `detect`, `member?`; `ruby_synonyms`), and texts show
  only the most common one.
- A language proposal (an issue or a PR that adds syntax or a rule) states
  its four token costs: generation, reading, repair and specification
  (`docs/grammar/01-overview.md` §2).

## Finding code

- gmem tools when listed (`find_symbol`, `code_outline`, `code_imports`,
  `code_diff`); they index top-level definitions only.
- `rg` for text, call sites and references.
- `.agc` structure:
  `ast-grep run --lang ruby -p 'File.open($$$)' stdlib/ tests/`
  (Agentica is Ruby-like, not Ruby: check each hit).
- Ownership: `references/repo-map.md`; inside `vm/`, the "Read next" table of
  `references/vm.md`.

## Commands while you work

`AGENTS.md` ("Commands") and `make help` list the build and test commands.
Beyond them:

```sh
AGENTICA_VM_TRACE=profile dist/agentica check FILE   # step profile (references/vm-build.md)
make build/vm/release/<name>-test     # one C test (vm/tests/<name>_test.c)
make vm-golden-check FIXTURES="a b"   # only those fixtures; make goldens FIXTURES=... rewrites them
make dup-check                        # jscpd: a new copy fails CI; share a helper
```

Run what the change touches and the affected example with `dist/agentica`.
One pytest process runs per module, so keep xdist off.

## Stage contract

`AGENTS.md` ("Stages"); entry points in `references/stages.md`. Thread spans
through; an impossible state is a `*-INTERNAL` diagnostic.

## Where new code goes

Recipes: `references/frontend.md` ("Common tasks"). Homes:

- Keyword, operator, AST node, syntax: `compiler/syntax/` (lexer tables,
  `ast.agc`, the parser), with a golden. Prefer the Ruby syntax.
- Diagnostic code: where the problem is found, with its stage prefix (`LEX-`,
  `PARSE-`, `CHECK-`, `RUNTIME-`, `LOWER-`, `BYTECODE-`, `stages.md`), or
  `PKG-` (`Failure.fail_key` for a key path in `agentica.toml` or
  `agentica.lock`). Its `help:` names the Ruby form.
- Builtin: catalog row in `compiler/catalog/builtins_<module>.agc` (golden in
  `tests/fixtures/frontend/catalog/`), checker rule, `VM_BUILTINS` in
  `compiler/lower/lower_tables.agc` (`tests/test_frontend_catalog.py` checks
  every key), C in `vm/`, a golden (`references/vm-builtins.md`). Name it as
  Ruby does; if the name differs, add the Ruby alias (`help` and the
  diagnostics then show the Ruby form).
- VM form or opcode: `compiler/lower/lower_*.agc`; `OPCODES` in
  `compiler/bytecode/bytecode_tables.agc` mirrors `agc_opcode` in
  `vm/value.h` (same order); `vm/loader.c`, `vm/interp.c`; a golden
  (`references/vm-lowering.md`).
- Pipeline stage: `compiler/<context>/<stage>.agc`, wired in
  `compiler/app/pipeline.agc`, with `tests/test_spec_<area>.py` and
  `tests/test_frontend_<stage>.py`.
- A new `compiler/` file that a file of `stdlib/CORE` imports: its line in
  `stdlib/CORE`, else `std/analysis` fails; run `tests/test_stdlib_modules.py`
  and `tests/test_std_analysis.py`.
- Prelude method (List, Map, Lazy): a `Rule.Prelude` row in
  `builtins_<module>.agc`, an entry in `compiler/catalog/prelude_data.agc`, and a
  body in `stdlib/prelude/` (`references/stages.md`, "Compiler prelude").
- `std/` module: `stdlib/<name>.agc`, listed in `stdlib/MODULES`, with a doc on
  the module and each export (`references/library-notes.md`).
- Test: `tests/test_<area>.py`; a language rule in
  `tests/test_spec_<area>.py` (`AGENTS.md`); VM behavior: a fixture in
  `tests/fixtures/vm/` with its `.expected`. A new module goes into an area of
  `tools/conformance.py`. A skip goes through the helpers of
  `tests/agentica_test.py` (`host_only`, `known_issue`, `skip_if`, `skip`),
  whose reason starts with a `SKIP-` code (`references/ci.md`, "Conformance
  matrix"). A new module with a `host_only` skip also goes in the set of its
  system there (`_NEEDS_POSIX` for Windows): Linux runs do not catch it.
- `.agc` style: `agentica-code-guidelines`.

## VM rules in short

- Goldens are the contract; every `.agcb` is untrusted (`references/vm.md`).
- A change to the VM core (scheduler, loop, I/O, end of run) is checked against
  `docs/vm/14-core-invariants.md` (wait, timeout, cancel, end, handle owner) and
  the thread model of `docs/vm/16-architecture.md`. No new `vm/` subsystem
  without a demonstrated use case (§14.6).
- Details: `references/vm.md`, then the file its "Read next" table names.

## Pull requests

The loop (review passes, minors, merge) is the dev-workflow skill's. What it
needs from Agentica:

- Worktree: `git worktree add -b <branch> ../agentica-<topic> origin/master`,
  then `git submodule update --init` (a patch release starts from
  `origin/release/X.Y.x`: `agentica-release` §7). Untracked folders
  (`tools/jscpd/node_modules`, `.venv`, build output) are per worktree; never
  symlink them from the main checkout (`npm ci` empties the target, and the
  Makefile refuses one). A new worktree has no pytest environment: run `make
  test` with `VIRTUAL_ENV=<main>/.venv PATH=<main>/.venv/bin:$PATH`. Run
  `dist/agentica --version` before using a binary built elsewhere.
- Run only what the change touches (`make`, `make vm-test`, `make vm-layers`,
  `make vm-lint`, `make dup-check`, `make fixed-point`, `make test
  TESTS="..."`, `make site`), under a memory cap (`systemd-run --user --scope
  -q -p MemoryMax=<2G..8G> -p MemorySwapMax=0 -- <cmd>`; 6G-8G for VM builds).
  Never `make test` without `TESTS`, nor the slow tier, sanitizer sweeps, fuzz
  or gc-stress (CI runs them); `KIND=files` only in Docker.
- A pre-commit hook (untracked) may run the style tests, `make dup-check` and
  `make fmt-check`; never bypass it.
- A test that fails on one system, or only sometimes: run it alone there with
  the Probe workflow (`probe.yml`; the commands are in `references/ci.md`,
  "Probe"), before you rerun a job or push a try, and again on the branch that
  fixes it. It is not a check of the PR.
- Docs-only PRs skip `ci.yml` and `platforms.yml`. CI checks and Platforms:
  `references/ci.md`.
- VM C code or concurrency: the author reads `vm-c-critic` first, and the
  first review is a `vm-c-critic` critic in parallel with, or in place of, the
  normal one. Before the first push, run the new concurrency test binaries
  about 8 at once under one cap, so order-dependent cases fail locally. Only
  the author measures speed (`references/bench.md`), and only for the
  interpreter or scheduler hot path.
- CHANGELOG lines go only under `## [Unreleased]`; `git diff origin/master --
  CHANGELOG.md` must show only yours. A conflict there: merge `origin/master`
  (the union driver keeps both sides; check the order).
- Merge with `gh pr merge N --merge`, then merge `origin/master` into any
  open PR that now conflicts. After a `VERSION` change, every open PR that
  refreshes stage0 refreshes it again (`references/ci.md`).
- Cleanup: no unpushed commits, `git worktree remove --force`, retarget PRs
  based on the branch before deleting it. A follow-up is a GitHub issue
  (`AGENTS.md`) in the "Agentica Roadmap" project (Todo); the PR that
  finishes it says `Closes #N`.
- Stop a hung process by its exact PID; never `pgrep -f` or `pkill -f`: they
  match other agents' runs and the self-hosted runners.
- Agents share the scratchpad: write the PR body to `pr-body-<branch>.md`, and
  pass the PR number to every `gh pr edit` and `gh pr view`.

## When to read a reference

| `references/` | When |
|---|---|
| `repo-map.md` | which file in `compiler/`, `vm/`, `tests/` or `stdlib/` owns something |
| `frontend.md` | compiler edit recipes, the stage and golden contract, gotchas, refreeze; differential checks for speed changes |
| `stages.md` | token kinds, diagnostic codes, AST nodes, per-stage notes, the command line |
| `language-notes.md` | core language rules: Result and `try`, collections, ranges, modules, methods, interpolation, blocks, hints, enums |
| `library-notes.md` | a library area (stdio, JSON, tasks, TCP/TLS/HTTP, logging, files, processes, bits, std/binary, std/toml) or `stdlib/` style |
| `bdd.md` | `agentica test`: the driver, `std/bdd`, `stdlib/test/`, step programs |
| `vm.md` | any VM work: pipeline, layers, rules, index of `vm-*.md` |
| `ci.md` | `.github/workflows/`, Makefile and `mk/`, new VM files, peers, fixtures, jscpd, releases, stage0, the CI and Platforms checks of a PR, a flaky test or one that fails on one system (Probe) |
| `property-tests.md` | when to add a Hypothesis property test, and how |
| `site.md` | `site/`, or a language rule or builtin shown on a site page |
| `bench.md` | `benchmarks/`, `make bench` (the old binary against the new), measuring speed |
