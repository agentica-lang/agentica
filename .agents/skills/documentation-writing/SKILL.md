---
name: documentation-writing
description: >-
  Decide whether a change needs documentation at all and, when it does, write
  the smallest correct edit in the right place. Use whenever about to write or
  update docs/, site/content/, a skill, a README, a CHANGELOG entry, a doc
  comment or a PR body in the Agentica repository, or when reviewing such an
  edit. Not for shrinking or consolidating docs that already exist.
---

# Documentation writing

**Document only when strictly necessary.** The default is no doc change.
Change docs only when a reader would otherwise be wrong or blocked.

A translation into Spanish (site/content.es/): `.agents/skills/docs-i18n/`.

## 1. Is a doc change needed?

Ask what changed and who reads about it:

- **User-visible behavior** (syntax, builtin, CLI): for the language, the
  grammar, the site page and the programming skill together; for a builtin or
  a `std/` module, its `site/content/library/` page and the programming skill
  (the AGENTS.md rule); plus a CHANGELOG entry.
- **A design decision or contract:** the design doc (built: `docs/vm/`;
  planned: the GitHub issue). Write the decision and its reason, not
  the recipe.
- **An implementation detail:** a code comment where the code is not obvious,
  or nothing.
- **Progress or evidence:** the PR body or the CHANGELOG.
- **Anything else:** nothing.

Do not restate what code, tests or CLI help already say. If you are unsure,
leave it out and mention the gap in the PR body.

## 2. One home per topic

Each fact lives in one file. Edit that file in place; other places hold only
a pointer. Do not create files under `docs/` unless the user asks for one
(AGENTS.md). The homes:

- `docs/grammar/`: the language contract (the site renders it).
- `site/content/library/`: the only home of the builtin and `std/` reference.
- `docs/vm/`: the VM design. `docs/bdd.md`: the contract for BDD.
- GitHub issues: pending work and the designs of planned features.
  `docs/decisions/` holds what was decided against for ideas with no open
  issue; a planned feature's rejected options stay in its issue (AGENTS.md).
- `CHANGELOG.md` and the merged PR: shipped work.

## 3. Provable claims

- Every claim maps to code, a test or a CI run you can name.
- No "always", "every", "never" or "all" until you checked each case
  (`rg` the sites and count them).
- Put the conditions in the sentence, not a bare absolute.
- Keep built and planned apart. Describe a rule in the grammar or the site
  only once the code that enforces it has merged.
- No numbers (speed, size, counts) without a source the reader can rerun: the
  command, the benchmark file and the machine. No "faster" without a
  measurement.

## 4. Minimal diff

- Change only the sentences that became wrong; keep the rest byte for byte.
- No history in docs: no "now", "previously", "new", "this PR". Docs
  describe the current state; git keeps the history. Only the CHANGELOG and
  the PR body may say "new" or "added".
- No per-PR progress logs in design docs. An "As built" or status section
  that every PR rewrites causes merge conflicts; progress goes in the PR body
  and the issue.
- A CHANGELOG entry is one line about what users see, not how it was done.
- A PR body says what changed, why, and how it was checked. It is the place
  for evidence, so docs do not need it.

## 5. Verify

- `rg` the old names, removed symbols and changed numbers across `docs/`,
  `.agents/`, `site/` and `CHANGELOG.md`; fix every stale hit. Old printed
  text (a type name a value prints, `help` output) is an old name too, and
  the release smoke of `tools/release.py` reads `help` output.
- When you move or delete a section, `rg` its path, its heading and its
  section number, and fix every pointer in the same change.
- Prose wrap (AGENTS.md): 80 columns in `docs/` and `.agents/skills/`; one
  line per paragraph in `site/content/`. Run `git diff --check`.
- Run `make site` only when `site/content/` changed.
- Reread each new sentence against §3 before committing.
