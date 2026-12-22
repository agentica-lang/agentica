## Which files of `agentica check` need no check, because they passed as roots and nothing that their check depends on
## has changed (issue #2348). The entry of such a file in the check cache (modules/check_cache.agc) holds the digest at
## which it passed. This makes that digest again, with no parse: the text of each file is read, its imports come from
## the entry that is for that text, and each one is resolved as the loader does (Modules.root_build,
## Resolve.resolve_import), so a file that appeared, went away or moved is seen. Whatever is not the same, or cannot be
## told here (a file with no entry, a file that is met in two ways, a cycle), is left to the check.

import CheckCache from "../modules/check_cache"
import Env from "../modules/link_env"
import Failure from "../modules/link_failure"
import Modules from "../modules/modules"
import Paths from "../modules/import_path"
import Resolve from "../modules/resolve_import"
import TestFiles from "../modules/test_files"
import Workspace from "../modules/workspace"
import NativeBuild from "../packages/native_build"
import NativeLibrary from "../packages/native_library"
import Packages from "../packages/package_import"
import Source from "../syntax/source"
import SourceFile from "../syntax/source_file"

## The files of `paths` that pass. They are of one project (of one folder when they have none) and are read in the same
## way, as tests or not (CheckGroup.projects).
def unchanged(paths: List[String], given: Env.Settings) -> Set[String]
  found: Set[String] = Set.new([])
  return found if !given.workspace.check_cache.on

  settings = TestFiles.for_root(given, paths[0])
  walk: Optional[Walk] = none
  for path in paths
    case root_of(settings, path)
      some(root) ->
        if walk.none?
          build = Modules.root_build(settings, Paths.directory_of(root.key))
          return found if !build.ok?

          walk = some(Walk(settings: settings, build: build.unwrap!, trees: {}, libraries: {}, stack: []))
        end

        after = proved(walk.unwrap!, root.key, Packages.project_origin(walk.unwrap!.build.scope))
        walk = some(after.walk)
        if after.tree != "" and CheckCache.root_digest(settings.test_file, after.tree) == root.digest
          found = found.add(path)
        end

      none -> next
    end
  end

  found
end

private

# A file that passed as a root when it had the text it has now, and the digest of that check.
struct Root
  key: String
  digest: String
end

# A file whose imports are being followed: the digest of its text, the files its imports name and what they reach.
struct Frame
  name: String
  shape: String
  digest: String
  reached: List[Reached]
end

# The text that a file has now, its digest, and the entry of the file, which is for that text.
struct Known
  text: String
  digest: String
  entry: CheckCache.Entry
end

struct Reached
  name: String
  key: String
  origin: Packages.Origin
end

# `trees` has the tree digest of each file met, by the name `named` gives it, or "" for one that is on the stack or
# cannot be proved. `libraries` says of each library with a `build` table looked at whether its sources are there.
struct Walk
  settings: Env.Settings
  build: Resolve.Build
  trees: Map[String, String]
  libraries: Map[String, Bool]
  stack: List[Frame]
end

struct Proved
  walk: Walk
  tree: String
end

def root_of(settings: Env.Settings, path: String) -> Optional[Root]
  key = settings.workspace.real_path.call(path)
  return none if !key.ok?

  case text_entry(settings, key.unwrap!)
    some(found) if found.entry.root != "" -> some(Root(key: key.unwrap!, digest: found.entry.root))
    _ -> none
  end
end

# `none` when the file `key` has no entry for its text.
def text_entry(settings: Env.Settings, key: String) -> Optional[Known]
  case Resolve.read_source(settings, key)
    SourceFile.Read.Text(text) ->
      digest = CheckCache.text_digest(text)
      case CheckCache.find(settings.workspace.check_cache, key, digest)
        some(entry) -> some(Known(text: text, digest: digest, entry: entry))
        none -> none
      end

    _ -> none
  end
end

# A file as one of `origin`: the walk of a group can meet it as another one too.
def named(key: String, origin: Packages.Origin) -> String = CheckCache.piece(key) + Modules.origin_text(origin)

# The tree digest of the file `key` as one of `origin`, "" when it cannot be proved. A loop over a stack, so a long
# chain of imports uses no call depth.
def proved(start: Walk, key: String, origin: Packages.Origin) -> Proved
  name = named(key, origin)
  return Proved(walk: start, tree: start.trees[name]) if start.trees.has_key?(name)

  walk = open(start.with(stack: []), Reached(name: name, key: key, origin: origin))
  while walk.stack.size > 0
    frame = walk.stack[walk.stack.size - 1]
    waiting = frame.reached.find do |file: Reached| !walk.trees.has_key?(file.name) end
    case waiting
      ok(file) -> walk = open(walk, file)
      error(_) ->
        below = frame.reached.map do |file: Reached| walk.trees[file.name] end
        return Proved(walk: walk, tree: "") if below.include?("")

        tree = CheckCache.tree_digest(frame.shape, frame.digest, below)
        walk = walk.with(trees: walk.trees.put(frame.name, tree), stack: walk.stack.take(walk.stack.size - 1))
    end
  end

  Proved(walk: walk, tree: walk.trees[name])
end

# `walk` with `file` on the stack and its imports resolved. A file that has no entry, that uses a library which cannot
# be built or whose imports do not resolve is not put there, and its tree is "".
def open(walk: Walk, file: Reached) -> Walk
  marked = walk.with(trees: walk.trees.put(file.name, ""))
  known = text_entry(walk.settings, file.key)
  return marked if known.none?

  looked = with_libraries(marked, known.unwrap!.text, file.origin)
  return looked if !buildable?(looked, known.unwrap!.text, file.origin)

  framed(looked, file, known.unwrap!).unwrap_or(looked)
end

def framed(walk: Walk, file: Reached, known: Known) -> Result[Walk]
  start = Source.position(0, 1, 0)
  site = Failure.Site(file: file.key, span: Source.Span(start: start, stop: start))
  importer = Resolve.Importer(key: file.key, origin: file.origin)
  build = walk.build
  reached: List[Reached] = []
  for name in known.entry.imports
    found = try Resolve.resolve_import(walk.settings, build, importer, name, site)
    build = build.with(scope: found.scope)
    reached = reached.push(Reached(name: named(found.key, found.origin), key: found.key, origin: found.origin))
  end

  keys = reached.map do |imported: Reached| imported.key end
  frame = Frame(
    name: file.name,
    shape: Modules.shape_of(file.key, file.origin, known.entry.imports, keys),
    digest: known.digest,
    reached: reached,
  )

  ok(walk.with(build: build, stack: walk.stack.push(frame)))
end

# The libraries with a `build` table that a file with `text` may use: its text has the name, or an escape that could
# write it.
def built_libraries(text: String, origin: Packages.Origin) -> List[Workspace.BuildRequest]
  found: List[Workspace.BuildRequest] = []
  for name in origin.natives.keys
    case origin.natives[name]
      NativeLibrary.Target.Build(request) if text.include?(name) or text.include?("\\") -> found = found.push(request)
      _ -> next
    end
  end

  found
end

def library_name(request: Workspace.BuildRequest) -> String = CheckCache.piece(request.root) + request.library

# `walk` with the libraries of a file looked at, each once in a run. The sources of a library may be gone, or not be
# the locked ones, and a check says so when a file uses it (NativeLibrary.build_target).
def with_libraries(walk: Walk, text: String, origin: Packages.Origin) -> Walk
  libraries = walk.libraries
  for request in built_libraries(text, origin)
    name = library_name(request)
    if !libraries.has_key?(name)
      libraries = libraries.put(name, NativeBuild.listed(walk.settings.workspace, request).ok?)
    end
  end

  walk.with(libraries: libraries)
end

def buildable?(walk: Walk, text: String, origin: Packages.Origin) -> Bool
  built_libraries(text, origin).all? do |request: Workspace.BuildRequest| walk.libraries[library_name(request)] end
end
