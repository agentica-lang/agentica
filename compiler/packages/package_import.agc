## Imports of packages (docs/grammar/05b-modules.md). `pkg/<name>/<module>` is a package import when <name> is declared
## by the manifest of the importing file: the manifest of the project for a file of the project, the manifest of the
## package for a file of a package. The files come only from `deps/<name>/` beside the manifest of the project, where
## `agentica install` wrote them (io/package_deps.agc); the global package cache is a download cache and a build never
## reads it. The first time a build loads a package, the hash of its .agc files must be the hash in the lock; a folder
## that differs is an error. A package that the lock marks as a member of the workspace of the project (members.agc) or
## as a `path` is the exception: its files are read from its folder, with no hash, so an edit there is seen at once.
## Before any file is loaded, the manifests of the locked packages that are in deps/ are checked against the lock
## (check_manifests). A name that the importing manifest does not declare is a library of the pkg/ roots
## (resolve_import.agc) for a file of the project; a file of a package may import only what its own manifest declares.

import Diag from "../diagnostics/diagnostic"
import Paths from "../modules/import_path"
import Failure from "../modules/link_failure"
import Workspace from "../modules/workspace"
import Lock from "lock"
import Manifest from "manifest"
import Members from "members"
import NativeLibrary from "native_library"
import NativePrebuilt from "native_prebuilt"
import PackageHash from "package_hash"
import Project from "project"

## The package a file belongs to. package is its local name, root the real folder of its files in deps/ and label
## `name@version`, which names each of its files in the program (`pkg/name@version/path`). All are "" for the files of
## the project. natives says what each `extern "name"` of the files means (native_library.agc) and watched lists the
## files that the bytecode cache must watch because of it, and probed the paths whose presence decided a choice there.
## blank_line_after_end is true for a file of a project whose manifest turns on `[style] blank_line_after_end`, and
## max_line_width is the `[style] max_line_width` of that project (0 for no limit); no other file has either.
## library is true for a file of a std/ or pkg/ library and for what such a file imports by a relative path: those
## files keep the style answer of their origin.
struct Origin
  package: String
  root: String
  label: String
  natives: Map[String, NativeLibrary.Target]
  watched: List[String]
  probed: List[String]
  blank_line_after_end: Bool
  max_line_width: Int
  library: Bool
end

## The names a manifest declares: those a program may import, and its test group (`group = "test"`), which only its
## own tests import. siblings maps the local name of each dependency on a folder of the package's own workspace (a
## package of a workspace dependency) to its lock name.
struct Names
  program: List[String]
  tests: List[String]
  siblings: Map[String, String]
end

## A package that the build has loaded and hashed: the same fields as its Origin, the names its own manifest declares,
## which its files may import, and its test group, which they may not. siblings is the one of `Names`.
struct Opened
  root: String
  label: String
  names: List[String]
  tests: List[String]
  siblings: Map[String, String]
  natives: Map[String, NativeLibrary.Target]
  watched: List[String]
  probed: List[String]
end

## What a build knows when it resolves an import: the deps/ folder of the project ("" when it has no manifest), the
## names the project declares, the system the build runs on (`os`, for the native libraries), the lock, the workspace
## of the project (none when it is in no workspace), the names that the manifests of the locked packages declare (by
## package name; check_manifests reads them before any file is loaded), the packages loaded so far (by name), and
## `native_root`, the package cache root the downloaded native artifacts are verified from ("" when none), and
## `style_dir`, the folder of the manifest when it asks for a `[style]` rule ("" when it does not, or when there is
## no manifest), with the rules it asks for: `blank_line_after_end` and `max_line_width` (0 for no limit).
## `agentica` is the running Agentica version, which the `agentica` key of each package's manifest is checked against
## ("" checks nothing). `tests` are the names of the project's test group (`group = "test"`) that this build may not
## import: all of them, until `with_tests` says the build is a test. `policy` is the project's `[native_policy]`, which
## the native modules of every package follow.
struct Scope
  deps: String
  os: String
  natives: Map[String, NativeLibrary.Target]
  watched: List[String]
  probed: List[String]
  direct: List[String]
  tests: List[String]
  lock: Lock.Lock
  members: Members.Members
  declared: Map[String, Names]
  opened: Map[String, Opened]
  native_root: String
  style_dir: String
  blank_line_after_end: Bool
  max_line_width: Int
  agentica: String
  policy: NativePrebuilt.Policy
end

## How a `pkg/` import reads: a library of the pkg/ roots, or a package and the module inside it (a path with `.agc`).
enum Match
  Library
  Package(String, String)
end

## A package file that was found. name is the stored name of the file.
struct Located
  file: String
  origin: Origin
  name: String
  opened: Map[String, Opened]
end

## The scope of a build of this project, before any package is loaded.
def scope_of(project: Project.Project) -> Scope
  case project
    Project.Project.Bare ->
      Scope(
        deps: "",
        os: "",
        natives: {},
        watched: [],
        probed: [],
        direct: [],
        tests: [],
        lock: Lock.Lock(file: "", packages: [], artifacts: []),
        members: Members.empty(),
        declared: {},
        opened: {},
        native_root: "",
        style_dir: "",
        blank_line_after_end: false,
        max_line_width: 0,
        agentica: "",
        policy: NativePrebuilt.no_policy(),
      )
    Project.Project.Declared(found) ->
      Scope(
        deps: Paths.join(found.dir, DEPS_FOLDER),
        os: "",
        natives: {},
        watched: [],
        probed: [],
        direct: Project.direct_names(project),
        tests: Project.test_names(project),
        lock: found.lock,
        members: found.members,
        declared: {},
        opened: {},
        native_root: "",
        style_dir: style_folder(found),
        blank_line_after_end: found.manifest.blank_line_after_end,
        max_line_width: found.manifest.max_line_width,
        agentica: "",
        policy: found.manifest.policy,
      )
  end
end

## The scope of a test build (a `*_test.agc` file, the step program of `agentica test`): the files of the project may
## import the test group too.
def with_tests(scope: Scope) -> Scope = scope.with(direct: scope.direct.concat(scope.tests), tests: [])

## The scope with the native libraries of the project's own manifest ([native], for this system). Its files are the
## project's own, so they are not hashed; the files of its native/ folder are watched by the bytecode cache.
## Downloaded rows are verified from `scope.native_root` against `scope.lock` (the lock key "" is the project).
def with_project_natives(workspace: Workspace.Workspace, scope: Scope, project: Project.Project) -> Scope
  case project
    Project.Project.Bare -> scope
    Project.Project.Declared(found) ->
      native = NativeLibrary.resolve(
        workspace,
        found.manifest,
        found.dir,
        scope.os,
        false,
        false,
        "",
        "",
        scope.lock,
        scope.native_root,
        scope.policy,
      )

      scope.with(natives: native.targets, watched: native.watched, probed: native.probed)
  end
end

## The origin of the root file of the project: its folder's native libraries are the scope's. The root file is in the
## folder of the manifest or below it, with no nearer manifest, so it has the style rule when the manifest asks for it.
def project_origin(scope: Scope) -> Origin
  Origin(
    package: "",
    root: "",
    label: "",
    natives: scope.natives,
    watched: scope.watched,
    probed: scope.probed,
    blank_line_after_end: scope.blank_line_after_end,
    max_line_width: scope.max_line_width,
    library: false,
  )
end

## The origin of the file `key` that a file with origin `importer` imports by a relative path: the same, except for the
## style rule. A file has it only when the manifest of the root asks for it and the file is below the folder of that
## manifest with no agentica.toml of its own nearer (the manifest of a folder inside is another project, and its keys
## are not read), so a file outside that folder never has it, whoever imports it. A library file is not a file of the
## project, wherever its folder is: what it imports keeps its origin.
def file_origin(workspace: Workspace.Workspace, scope: Scope, importer: Origin, key: String) -> Origin
  return importer if importer.library

  if Project.styled?(workspace, scope.style_dir, key)
    return importer.with(blank_line_after_end: scope.blank_line_after_end, max_line_width: scope.max_line_width)
  end

  importer.with(blank_line_after_end: false, max_line_width: 0)
end

## The origin of a std/ or pkg/ library, which belongs to no package and has no native library of its own.
def library_origin() -> Origin
  Origin(
    package: "",
    root: "",
    label: "",
    natives: {},
    watched: [],
    probed: [],
    blank_line_after_end: false,
    max_line_width: 0,
    library: true,
  )
end

## Tells how the `pkg/` import path file (ending in .agc, a valid library path) reads. A declared name is a package,
## and it shadows the library roots for that name. The name a file of a workspace dependency (a package that has a
## namespace) gives to a sibling is the sibling's lock name, and `pkg/finn/core/module` of a workspace dependency
## `finn` is the member `finn/core` and its module (a member that is not there is CHECK-IMPORT-PACKAGE, and a member
## with no module CHECK-IMPORT-PATH). An undeclared name is a library for a file of the project, and
## CHECK-IMPORT-PACKAGE for a file of a package, which reaches nothing its manifest does not declare. `pkg/name` alone,
## naming no module, is CHECK-IMPORT-PATH when `name` is declared. A name of the project's test group is
## CHECK-IMPORT-PACKAGE for a file of the project in a build that is not a test.
def match_import(scope: Scope, origin: Origin, file: String, site: Failure.Site) -> Result[Match]
  names = allowed_names(scope, origin)
  parts = file.split("/")
  if origin.package == "" and parts.size > 2 and declared?(scope.tests, parts[1])
    message = "#{parts[1]} is in the test group of agentica.toml, so only the tests import it"
    help = "import it from a *_test.agc file or the step program, or leave group = \"test\" out of agentica.toml"
    return error(missing(site, message, help))
  end

  if parts.size == 2
    stem = parts[1].slice(0, parts[1].length - 4)
    if declared?(names, stem)
      return error(refuse(site, "a package is imported by a module of it", "write pkg/#{stem}/ and a module name"))
    end
  elsif declared?(names, parts[1])
    return package_match(scope, origin, parts[1], parts.drop(2).join("/"), site)
  end

  if origin.package != "" and declared?(package_tests(scope, origin), parts[1])
    message = "#{parts[1]} is in the test group of the agentica.toml of #{origin.package}"
    help = "only the tests of #{origin.package} import it; a project that depends on the package does not fetch it"
    return error(missing(site, message, help))
  elsif origin.package != ""
    message = "a file of a package imports only the packages its agentica.toml declares"
    return error(missing(site, message, "declare #{parts[1]} in the agentica.toml of #{origin.package}"))
  end

  ok(Match.Library)
end

## Finds the module rest of the package name in its folder of deps/, hashed (and its manifest read) the first time it
## is used.
def open_package(
  workspace: Workspace.Workspace,
  scope: Scope,
  name: String,
  rest: String,
  site: Failure.Site,
) -> Result[Located]
  opened = scope.opened
  if !opened.has_key?(name)
    locked = Lock.find(scope.lock, name)
    return error(missing(site, "#{name} is not in the lock", "the lock must list #{name}")) if !locked.ok?

    loaded = try load(workspace, scope, locked.unwrap!, site)
    opened = opened.put(name, loaded)
  end

  package = opened[name]
  base = Paths.join(package.root, SOURCE_FOLDER)
  has_source = workspace.directory_exists.call(base)
  if !has_source
    base = package.root
  end

  target = workspace.real_path.call(Paths.join(base, rest))
  if !target.ok? or !workspace.file_exists.call(target.unwrap!)
    help = Diag.Help.NoHelp
    if has_source and workspace.file_exists.call(Paths.join(package.root, rest))
      help = Failure.hint("this package keeps its modules in src/: move #{rest} into src/")
    end

    return error(Failure.fail_at(site, "CHECK-IMPORT-IO", "cannot find package module", help))
  end

  # A package with a src/ folder keeps its modules there and only there: one at the root as well is not guessed at.
  if has_source
    root_file = workspace.real_path.call(Paths.join(package.root, rest))
    if root_file.ok? and workspace.file_exists.call(root_file.unwrap!)
      message = "#{rest} is both in src/ and at the root of #{name}"
      return error(refuse(site, message, "keep the module in src/ and remove the one at the root"))
    end
  end

  inner = try confined(package.root, target.unwrap!, site)
  ok(
    Located(
      file: target.unwrap!,
      origin: Origin(
        package: name,
        root: package.root,
        label: package.label,
        natives: package.natives,
        watched: package.watched,
        probed: package.probed,
        blank_line_after_end: false,
        max_line_width: 0,
        library: false,
      ),
      name: stored_name(package.label, inner),
      opened: opened,
    ),
  )
end

## Checks that a file found by a relative import in a package stays in the package, and gives its stored name.
def stay_inside(origin: Origin, file: String, site: Failure.Site) -> Result[String]
  inner = try confined(origin.root, file, site)
  ok(stored_name(origin.label, inner))
end

## Checks the manifest of every package of the lock that is in deps/ (or, for a member, in its folder) against the
## lock, before any file is loaded, so one name with two sources anywhere in the tree (PKG-SOURCE-CONFLICT), or a name
## the lock lacks (PKG-LOCK-STALE), is reported whether or not an import reaches that package. What cannot be looked at
## safely is left for the import that loads it: a package that is not in deps/, a folder that cannot be listed and a
## manifest that is not a regular file report their own diagnostic there (and nothing is read from them here). It gives
## the scope with the names that the manifests declare, so that loading a package does not list its folder again.
def check_manifests(workspace: Workspace.Workspace, scope: Scope) -> Result[Scope]
  folders: Map[String, String] = {}
  for locked in scope.lock.packages
    if !Lock.root?(locked)
      folders = folders.put(locked.name, folder_of(scope, locked))
    end
  end

  check_folders(workspace, scope, folders)
end

## The same check over other folders: `folders` maps a package name to the folder that holds its files, such as its
## folder of the package cache (`agentica install` checks the manifests there before it writes deps/). A locked
## package with no entry is left out.
def check_folders(workspace: Workspace.Workspace, scope: Scope, folders: Map[String, String]) -> Result[Scope]
  declared = scope.declared
  for locked in scope.lock.packages
    next if !folders.has_key?(locked.name) or folders[locked.name] == ""

    real = workspace.real_path.call(folders[locked.name])
    if real.ok? and workspace.directory_exists.call(real.unwrap!)
      case shape_of(workspace, real.unwrap!)
        Shape.Absent -> declared = declared.put(locked.name, Names(program: [], tests: [], siblings: {}))
        Shape.Regular ->
          names = try read_names(workspace, scope, locked.name, real.unwrap!)
          declared = declared.put(locked.name, names)
        Shape.Unsafe(_) -> next
        Shape.Unlisted(_) -> next
      end
    end
  end

  ok(scope.with(declared: declared))
end

## The folder of a locked package, `deps/<name>` beside the manifest of the project, or the folder of the workspace
## member or of the `path` (scope.deps is beside the manifest, so its folder is the project's).
def folder_of(scope: Scope, locked: Lock.Locked) -> String
  return Project.folder_of(Paths.directory_of(scope.deps), scope.members, locked) if Lock.in_place?(locked)

  Paths.join(scope.deps, locked.name)
end

## The hash that pins the content of a fetched package, which its folder must have before it builds a native module
## (NativeBuild.listed checks it again): the locked hash, "" for a package read in place.
def pinned_hash(locked: Lock.Locked) -> String
  return "" if Lock.in_place?(locked)

  locked.hash
end

private

# The manifest of a package, in the folder that holds its files.
MANIFEST_FILE = "agentica.toml"

# The folder beside the manifest of the project that holds the files of the locked packages, one folder for each.
DEPS_FOLDER = "deps"

# The folder of a package that holds its modules when it has one: `pkg/name/x` is then src/x.agc of the package.
SOURCE_FOLDER = "src"

# What a package folder holds under the name of the manifest.
enum Shape
  Absent
  Regular
  Unsafe(String)
  Unlisted(String)
end

# The name of a package file in the program and in the .agcb: it does not depend on the cache folder of the machine.
def stored_name(label: String, inner: String) -> String = "pkg/#{label}/#{inner}"

# The path of file from root, which is in it and in no folder the hash leaves out (hidden, _build/, agc_libs/, deps/:
# not hashed, so not importable). A file that is outside is CHECK-IMPORT-PATH.
def confined(root: String, file: String, site: Failure.Site) -> Result[String]
  if !Paths.inside?(root, file)
    return error(refuse(site, "an import cannot leave its package", "keep the path inside the package"))
  end

  below = Paths.path_parts(file).drop(Paths.path_parts(root).size)
  folders = below.take(below.size - 1)
  hidden = folders.any? do |part| PackageHash.skipped_folder?(part, false) end
  if hidden or (folders.size > 0 and PackageHash.skipped_folder?(folders[0], true))
    message = "a hidden folder, _build, agc_libs or deps of a package cannot be imported"
    return error(refuse(site, message, "move the module"))
  end

  ok(below.join("/"))
end

# The package from its folder of deps/, with its hash checked against the lock and its manifest read.
def load(workspace: Workspace.Workspace, scope: Scope, locked: Lock.Locked, site: Failure.Site) -> Result[Opened]
  if locked.member and !Members.member?(scope.members, locked.source)
    message = "#{locked.name} is a workspace member, but this project is not in that workspace"
    return error(missing(site, message, "run agentica update to lock #{locked.name} as a fetched package"))
  end

  folder = folder_of(scope, locked)
  real = workspace.real_path.call(folder)
  if !real.ok? or !workspace.directory_exists.call(real.unwrap!)
    if Lock.in_place?(locked)
      return error(missing(site, "the folder #{folder} of #{locked.name} does not exist", "restore the folder"))
    end

    message = "#{locked.name} is not in #{scope.deps}"
    return error(missing(site, message, "run agentica install to write the packages of the lock to #{scope.deps}"))
  end

  # The hash check pins a fetched package: only then may it build its native modules (pinned_hash).
  if !Lock.in_place?(locked)
    try verify(workspace, locked, real.unwrap!, folder, site)
  end

  names = try names_of(workspace, scope, locked, real.unwrap!, site)
  native = try natives_of(workspace, scope, real.unwrap!, locked)
  # The bytecode cache watches the package's manifest, which the hash leaves out unless the package is native: an edit
  # of its `agentica` key must be checked again. names_of has refused a manifest that is not a regular file.
  watched = native.watched
  manifest = Paths.join(real.unwrap!, MANIFEST_FILE)
  if workspace.file_exists.call(manifest)
    watched = watched.push(manifest)
  end

  ok(
    Opened(
      root: real.unwrap!,
      label: Lock.label(locked),
      names: names.program,
      tests: names.tests,
      siblings: names.siblings,
      natives: native.targets,
      watched: watched,
      probed: native.probed,
    ),
  )
end

def verify(
  workspace: Workspace.Workspace,
  locked: Lock.Locked,
  real: String,
  folder: String,
  site: Failure.Site,
) -> Result[Void]
  case PackageHash.hash_folder(workspace, real)
    PackageHash.Hashed.Link(path) ->
      error(Failure.fail_at(site, "PKG-SYMLINK", "#{locked.name} has a symbolic link named #{path}", Diag.Help.NoHelp))
    PackageHash.Hashed.Unreadable(message) ->
      error(Failure.fail_at(site, "CHECK-IMPORT-IO", "cannot read the package: #{message}", Diag.Help.NoHelp))
    PackageHash.Hashed.Hash(hash) ->
      if hash != locked.hash
        message = "the files of #{locked.name} in #{folder} are not the ones the lock names"
        help = "run agentica install to put the locked files back"
        return error(Failure.fail_at(site, "PKG-HASH-MISMATCH", message, Failure.hint(help)))
      end

      ok()
  end
end

# Looks at the folder itself, without following links, before the manifest is opened: the manifest must be a regular
# file of the package. A link, a folder or a pipe under that name (in any case, for a case-insensitive file system)
# would let the build read a file outside the cache folder, or block on a device.
def shape_of(workspace: Workspace.Workspace, root: String) -> Shape
  entries = workspace.list_folder.call(root)
  return Shape.Unlisted(entries.message) if !entries.ok?

  for entry in entries.unwrap!
    return Shape.Unsafe(entry.name) if PackageHash.fold(entry.name) == MANIFEST_FILE and !regular?(entry.kind)
  end

  return Shape.Regular if workspace.file_exists.call(Paths.join(root, MANIFEST_FILE))

  Shape.Absent
end

def regular?(kind: Workspace.EntryKind) -> Bool
  case kind
    Workspace.EntryKind.File -> true
    Workspace.EntryKind.Directory -> false
    Workspace.EntryKind.Link -> false
    Workspace.EntryKind.Other -> false
  end
end

# The names the manifest of the package declares: those check_manifests read, else the manifest is looked at now.
def names_of(
  workspace: Workspace.Workspace,
  scope: Scope,
  locked: Lock.Locked,
  root: String,
  site: Failure.Site,
) -> Result[Names]
  return ok(scope.declared[locked.name]) if scope.declared.has_key?(locked.name)

  declared_names(workspace, scope, locked.name, root, site)
end

# The names the manifest of the package declares, none when it has no manifest. Each must be in the lock with the same
# source (PKG-LOCK-STALE for a missing one, PKG-SOURCE-CONFLICT for another source). The manifest is part of the hash
# only for a package with a native file that is not .agc or a [native] table (package_hash.agc); for any other package
# it can do no more than this check: pick among the names of the lock and not change one. A manifest that is not a
# regular file is PKG-SYMLINK at the import, as a link among the .agc files is.
def declared_names(
  workspace: Workspace.Workspace,
  scope: Scope,
  package: String,
  root: String,
  site: Failure.Site,
) -> Result[Names]
  case shape_of(workspace, root)
    Shape.Absent -> ok(Names(program: [], tests: [], siblings: {}))
    Shape.Regular -> read_names(workspace, scope, package, root)
    Shape.Unsafe(name) ->
      message = "#{name} in the package is not a regular file"
      error(Failure.fail_at(site, "PKG-SYMLINK", message, Failure.hint("a manifest is a file of the package")))
    Shape.Unlisted(message) ->
      error(Failure.fail_at(site, "CHECK-IMPORT-IO", "cannot read the package: #{message}", Diag.Help.NoHelp))
  end
end

# What the `[native]` table of the manifest of the package means on this system. A package with no manifest has none.
# Downloaded rows are verified from `scope.native_root` against `scope.lock` (the lock key is the package's name). The
# folder of a fetched package was checked against its locked hash, so it builds what has a `build` table.
def natives_of(
  workspace: Workspace.Workspace,
  scope: Scope,
  root: String,
  locked: Lock.Locked,
) -> Result[NativeLibrary.Found]
  case shape_of(workspace, root)
    Shape.Regular ->
      manifest = try Manifest.read(workspace, Paths.join(root, MANIFEST_FILE))
      found = NativeLibrary.resolve(
        workspace,
        manifest,
        root,
        scope.os,
        true,
        Lock.in_place?(locked),
        pinned_hash(locked),
        locked.name,
        scope.lock,
        scope.native_root,
        scope.policy,
      )

      ok(found)
    _ -> ok(NativeLibrary.Found(targets: {}, watched: [], probed: []))
  end
end

# The lock name of each dependency of the manifest that is a sibling of the package `name` (Lock.sibling), by
# local name.
def siblings_of(lock: Lock.Lock, name: String, manifest: Manifest.Manifest) -> Map[String, String]
  found: Map[String, String] = {}
  for dependency in Manifest.needed(manifest)
    key = Lock.sibling(lock, name, dependency.source)
    if key != ""
      found = found.put(dependency.name, key)
    end
  end

  found
end

# What `pkg/name/rest` means for a file of `origin`: the package of a sibling, a member of a workspace dependency
# (the longest member folder that `rest` starts with) or the package `name` itself.
def package_match(scope: Scope, origin: Origin, name: String, rest: String, site: Failure.Site) -> Result[Match]
  if origin.package != "" and scope.opened.has_key?(origin.package)
    siblings = scope.opened[origin.package].siblings
    return ok(Match.Package(siblings[name], rest)) if siblings.has_key?(name)
  end

  found = Lock.find(scope.lock, name)
  return ok(Match.Package(name, rest)) if !found.ok? or !Lock.root?(found.unwrap!)

  folders = Lock.members_of(scope.lock, name)
  inside = folders.select do |folder: String| rest.start_with?("#{folder}/") end
  if inside.size == 0
    named = folders.select do |folder: String| "#{folder}.agc" == rest end
    if named.size > 0
      help = "write pkg/#{name}/#{named[0]}/ and a module name"
      return error(refuse(site, "a member is imported by a module of it", help))
    end

    message = "#{name} has no member for #{rest}"
    return error(missing(site, message, "its members are #{folders.join(", ")}"))
  end

  longest = inside.sort_by do |folder: String| 0 - folder.length end
  member = longest[0]
  ok(Match.Package("#{name}/#{member}", rest.slice(member.length + 1, rest.length - member.length - 1)))
end

# The names the manifest of the package `name` declares, after its checks: the running Agentica version first
# (PKG-AGENTICA-TOO-OLD), then the lock.
def read_names(workspace: Workspace.Workspace, scope: Scope, name: String, root: String) -> Result[Names]
  manifest = try Manifest.read_checked(workspace, Paths.join(root, MANIFEST_FILE), name, scope.agentica)
  try Project.check_dependencies(scope.lock, manifest, scope.members, name)
  ok(
    Names(
      program: Manifest.program_names(manifest),
      tests: Manifest.test_names(manifest),
      siblings: siblings_of(scope.lock, name, manifest),
    ),
  )
end

def declared?(names: List[String], name: String) -> Bool = names.any? do |declared| declared == name end

def missing(site: Failure.Site, message: String, help: String) -> String
  Failure.fail_at(site, "CHECK-IMPORT-PACKAGE", message, Failure.hint(help))
end

def refuse(site: Failure.Site, message: String, help: String) -> String
  Failure.fail_at(site, "CHECK-IMPORT-PATH", message, Failure.hint(help))
end

# The project's own names for a file of the project, else those of the manifest of the package it belongs to.
def allowed_names(scope: Scope, origin: Origin) -> List[String]
  if origin.package == ""
    return scope.direct
  elsif !scope.opened.has_key?(origin.package)
    return []
  end

  scope.opened[origin.package].names
end

# The test group of the package a file belongs to, which its files may not import.
def package_tests(scope: Scope, origin: Origin) -> List[String]
  return [] if !scope.opened.has_key?(origin.package)

  scope.opened[origin.package].tests
end

# The folder of the manifest when it asks for a style rule, else "".
def style_folder(found: Project.Found) -> String
  return found.dir if found.manifest.blank_line_after_end or found.manifest.max_line_width > 0

  ""
end
