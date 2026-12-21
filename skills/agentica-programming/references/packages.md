# Packages (`agentica.toml`)

`agentica init [NAME]` starts a project in the working folder: it writes
`agentica.toml` (`name` is NAME, else the folder name; `agentica` is the running
version) and, when absent, a hello world `main.agc`. An existing `agentica.toml`
is `PKG-MANIFEST-EXISTS`, a bad name `PKG-MANIFEST-INVALID`; nothing is written.

A project with an `agentica.toml` in the folder of the root file (or above it)
can import the packages it declares. A build never downloads and never writes
`agentica.lock`: `agentica add NAME URL --tag TAG` (or `--ref COMMIT`, the whole
id, `--version REQ` for a requirement over the tags; `--subdir DIR` for a folder
of the repository, `--workspace` for the whole workspace) adds a dependency and
writes the lock, `agentica update [NAME]` moves tag pins and `version`
requirements, and `agentica install`
writes every locked package into `deps/<name>/` beside `agentica.toml` (through
a download cache). A build reads packages only from `deps/`; a declared package
missing there is `CHECK-IMPORT-PACKAGE`.

- `add` takes `OWNER/REPO` for `https://github.com/OWNER/REPO` (the files
  store the full URL); a source that is neither is `PKG-SOURCE-INVALID`. A tag
  `NAME-X.Y.Z` with no `--subdir` takes the folder NAME when the package is
  there and not at the root:
  `agentica add jobs agentica-lang/packages --tag jobs-0.1.0`.

```toml
name = "notes"

[dependencies]
sqlite = { git = "https://github.com/owner/sqlite-ac", tag = "v1.2.0" }
json5 = { git = "https://gitlab.com/someone/json5", ref = "3f2a9c1" }
```

```ruby
import Sqlite from "pkg/sqlite/db"
```

- A dependency is a local name and a table with `git`
  (`https://host/owner/repo`) and exactly one of `tag`, `ref` (a commit) or
  `version`. A name starts with a lowercase letter, then lowercase letters,
  digits, `_` and `-`, at most 64 characters. A branch is
  `PKG-MANIFEST-INVALID`.
- `version = "~> 0.8"` is a RubyGems-style requirement (terms joined by `,`:
  `~>`, `>=`, `>`, `<=`, `<`, `==`; `~> 0.8` is `>= 0.8.0, < 1.0.0`) over the
  tags `X.Y.Z` or `vX.Y.Z` (`NAME-X.Y.Z` with a `subdir`); `add` and `update`
  lock the highest one (`tag` and `version` in the lock). Not with `tag`, `ref`,
  `path` or `workspace`. The requirements of the whole tree, and a `tag` that is
  a version (exact), must meet in one tag; none is `PKG-VERSION-UNSATISFIED`
  (the message says who asked for what).
- `[style] max_line_width = N` makes a line of more than N characters (comments
  too) `CHECK-LINE-TOO-LONG`; `agentica fmt` lays out in N columns (default
  119). `[style] blank_line_after_end = true` (default false) makes a line with
  only `end` need an empty line after it (`CHECK-BLANK-LINE-AFTER-END`). Both
  apply to the files below the manifest's folder that have no manifest nearer,
  not to `std/`, packages, `agc_libs/` or `pkg/` libraries. After `end` the next
  line may start with `end`, `else`, `elsif`, `)`, `]`, `}` or `.name`.
- `agentica = "0.31.0"` is the oldest Agentica the project or package needs
  (one SemVer version, a minimum; pre-releases sort before their release).
  When the project, a locked package or the workspace root of a member needs a
  newer one, `install`, `check`, `run` and `test` fail with
  `PKG-AGENTICA-TOO-OLD` at `agentica`; a range or any other value is
  `PKG-MANIFEST-INVALID`.
- `[tool.NAME]` tables are for other tools and Agentica reads nothing inside
  them; `tool` or `tool.NAME` that is not a table is `PKG-MANIFEST-INVALID`.
- `subdir = "postgres"` makes the package a folder of the repository (several
  packages in one repository, prefixed tags such as `postgres-0.1.0`): plain
  folder names joined by `/`, no `..`, no leading `/`, no hidden folder, no
  `agc_libs`, else `PKG-MANIFEST-INVALID`. The folder holds the package's
  `agentica.toml`; relative imports cannot leave it; the hash covers only that
  folder.
- `workspace = true` (with `git` and a pin, no `subdir`, no `path`) makes the
  dependency a whole workspace repository under its one name:
  `finn = { git = "...", tag = "finn-1", workspace = true }`, imported as
  `pkg/finn/<member>/<module>`. Every member is locked as `finn/<member>`
  (and the workspace as `finn`, with `repository` and no hash), and installed to
  `deps/finn/<member>/`. A dependency of a member on its own workspace (the
  `repository` and a member as `subdir`) is that member at the pin of the
  workspace, whatever pin it writes; any other dependency of a member stays flat
  and shared. A repository with no good `[workspace]` table at the pin is
  `PKG-FETCH` at `dependencies.NAME.workspace`; `workspace` with `subdir` or
  `path` is `PKG-MANIFEST-INVALID`. `agentica add NAME URL --tag TAG
  --workspace` writes it (not with `--subdir`).
- A repository of packages can be a workspace: its root `agentica.toml` has
  `[workspace]` with `repository = "<git URL>"` and `members = ["sqlite",
  "postgres"]` (folders written like a `subdir`, each with its own
  `agentica.toml`). A project that is the root or a member reads a dependency
  whose `git` is the `repository` and whose `subdir` is a member from that
  member's folder: no fetch, no copy to `deps/`, no hash, so an edit is seen at
  once. Its manifest entry stays normal, and its `tag`, `ref` or `version` is
  not checked; its lock entry has `workspace = true` and no `commit` or `hash`.
  Elsewhere the table is ignored. A lock that disagrees with the workspace is
  `PKG-LOCK-STALE`.
- Only the root `agentica.toml` may write `path = "../sqlite"` (a folder with
  an `agentica.toml`, relative to the manifest or absolute; no git keys with it)
  and `override = true` (this source wins for the name over every package that
  asks for another; with a `path` too). A `path` is read in place like a
  workspace member: no fetch, no `deps/`, no hash; its lock entry has `name` and
  `path`. An override is `override = true` in the lock entry. In a package's
  manifest either key is `PKG-ROOT-ONLY`. Without `override`, a name with two
  sources in the tree is `PKG-SOURCE-CONFLICT`. `install`, `add` and `update`
  print one `overridden NAME@VERSION` line for each overridden package.
- `group = "test"` on a dependency (`agentica add ... --group test`) is a
  test-only dependency: locked and installed for the project, but only its
  `*_test.agc` files and its step program (and what they import) may import
  it; any other program is `CHECK-IMPORT-PACKAGE` at the import. A project
  that depends on the package never fetches or locks it.
- `pkg/<name>/<module path>` (no `.agc`) imports a module of a declared package.
  A declared name comes before the `pkg/` library folders; an undeclared name is
  the library search of `modules.md`. The files of a package come only from
  `deps/<name>/` beside `agentica.toml`, never from the cache. A package file
  imports only the names of its own `agentica.toml`, and its own modules by
  relative paths. A package may keep its modules in `src/` (next to `test/`):
  the import is the same, and `pkg/<name>/x` is then `src/x.agc` only; the same
  path in `src/` and at the root is `CHECK-IMPORT-PATH`. A relative import is
  not limited to `src/`; a test in `test/` writes `import Db from "../src/db"`.
- A manifest with dependencies needs `agentica.lock` beside it. Only the
  project's lock is read. It lists every package of the build, direct or not,
  once per name:

  ```toml
  version = 1

  [[package]]
  name = "sqlite"
  git = "https://github.com/owner/sqlite-ac"
  tag = "v1.2.0"
  commit = "<40 or 64 lowercase hex digits>"
  hash = "sha256:<64 lowercase hex digits>"
  ```

  `tag` or `ref` is copied from the manifest. A missing lock is
  `PKG-LOCK-MISSING`; a dependency the lock lacks, or with another repository or
  pin, is `PKG-LOCK-STALE` (`PKG-SOURCE-CONFLICT` in a package manifest); a bad
  lock or manifest is `PKG-LOCK-INVALID` or `PKG-MANIFEST-INVALID`, naming a
  file and a key path.
- `agentica install` fills a download cache with the system `git`, writes
  `deps/` from it and never writes the lock. A package already cached with the
  locked hash is not fetched, so a full cache needs no git and no network.
  Failures are the `PKG-` codes of `diagnostics.md`, each with the lock entry's
  key path (`package[0].tag`).
- `add` and `update` run `git` as `install` does and write `agentica.lock`
  (every package of the build, sorted by name). `add` puts one line in
  `[dependencies]` and changes no other byte of `agentica.toml`. `update` with
  no name fetches every tag again and reads `version` requirements against the
  tags; with a name, that dependency only; it also
  makes a missing or stale lock right. A commit pin never moves. A bad name,
  URL, tag or commit on the command line is a usage error (exit 2). Nothing is
  written when a step before the lock fails; if only the manifest write fails,
  run `agentica update`. Both then refresh `deps/`.
- `deps/<name>/` holds the `.agc` files and the `agentica.toml` of each locked
  package that is not a workspace member (`deps/<name>/<member>/` for a member
  of a workspace dependency). `install` replaces a folder whose `.agc` files
  differ from the lock and leaves every other entry of `deps/` alone. The tool
  writes no `.gitignore` there: commit `deps/` or ignore it. `test`, `check`,
  `fmt` and `symbol` walks skip the `deps/` of a project and `_build/`;
  `agc_libs/` stays for local libraries.
- The package hash leaves out hidden folders and `_build/` (any depth) and
  `agc_libs/` and `deps/` at its root; a package cannot import a file there.
- A build hashes a package (its `deps/` folder) the first time an import loads
  it; a difference is `PKG-HASH-MISMATCH`, and a symbolic link named `*.agc`,
  `native` or in `native/` is `PKG-SYMLINK`.
- A package declares native libraries in its own `agentica.toml`, one table
  `[native.NAME]` each, with an inline table for each of `linux`, `macos` and
  `windows` that has exactly one of `file = "native/path"` (shipped in the
  package, at most 1 MiB, hashed with it), `system = "libname"` (a name the
  system loader looks up, or an absolute path; a list gives candidates, the
  first existing absolute path wins, else the first name), or `{ url, sha256,
  member }` (a pinned TAR or ZIP download):

  ```toml
  [native.sqlite3]
  linux = { system = "libsqlite3.so.0" }
  windows = { file = "native/windows/sqlite3.dll" }
  ```

  In the package's files, `extern "sqlite3"` then means the entry of the
  running system. A bad table is `PKG-MANIFEST-INVALID`; no entry for the system
  is `PKG-NATIVE-PLATFORM` and a missing file `PKG-NATIVE-MISSING`.
  `--deny-native` and `--sandbox` refuse such a program. The project's own
  `[native]` works for its own files (paths relative to the project, no hash).
  `agentica compile` bakes the absolute library path into the `.agcb`;
  `agentica run -- x.agcb` opens the file of that name in the folder of the
  `.agcb` first, and `compile` warns `PKG-NATIVE-STORED` for a path in the
  package cache. A
  `build` key builds a native module from C sources instead
  (`native-modules.md`).

## Skills of dependencies

A package may ship Agent Skills in `skills/<name>/SKILL.md`, with Markdown
references beside it; `deps/` never gets them. The `skills` package reads them
at the locked commit:

```sh
agentica add skills agentica-lang/packages --tag skills-0.1.0 --group test
agentica deps/skills/cli.agc                      # dependencies and their skills
agentica deps/skills/cli.agc db                   # the SKILL.md of db
agentica deps/skills/cli.agc db references/orm.md # one of its references
```

A dependency with no skill shows `(no skill)`: read its docs with
`agentica doc` instead.
