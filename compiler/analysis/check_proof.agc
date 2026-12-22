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
import NativeBuild from "../packages/native_build"
import NativeLibrary from "../packages/native_library"
import Packages from "../packages/package_import"
import Source from "../syntax/source"
import SourceFile from "../syntax/source_file"

## The files of `paths` that pass. They are of one project (of one folder when they have none) and are read in the same
## way, as tests or not (CheckGroup.projects).
def unchanged(paths: List[String], given: Env.Settings) -> Set[String]
  found: Set[String] = Set.new([])
  settings = TestFiles.for_root(given, paths[0])
  walk: Optional[Walk] = none
  for path in paths
    case root_of(settings, path)
      some(root) ->
        if walk.none?
          build = Modules.root_build(settings, Paths.directory_of(root.key))
          return found if !build.ok?

          walk = some(Walk(settings: settings, build: build.unwrap!, trees: {}, stack: []))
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

# The digest of the text that a file has now, and its entry, which is for that text.
struct Known
  digest: String
  entry: CheckCache.Entry
end

struct Reached
  name: String
  key: String
  origin: Packages.Origin
end

# `trees` has the tree digest of each file met, by the name `named` gives it, or "" for one that is on the stack or
# cannot be proved.
struct Walk
  settings: Env.Settings
  build: Resolve.Build
  trees: Map[String, String]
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
        some(entry) -> some(Known(digest: digest, entry: entry))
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

  opened = open(start.with(stack: []), Reached(name: name, key: key, origin: origin))
  return Proved(walk: start.with(trees: start.trees.put(name, "")), tree: "") if !opened.ok?

  walk = opened.unwrap!
  while walk.stack.size > 0
    frame = walk.stack[walk.stack.size - 1]
    waiting = frame.reached.find do |file: Reached| !walk.trees.has_key?(file.name) end
    case waiting
      ok(file) ->
        following = open(walk, file)
        return Proved(walk: walk.with(trees: walk.trees.put(file.name, "")), tree: "") if !following.ok?

        walk = following.unwrap!
      error(_) ->
        below = frame.reached.map do |file: Reached| walk.trees[file.name] end
        return Proved(walk: walk, tree: "") if below.include?("")

        tree = CheckCache.tree_digest(frame.shape, frame.digest, below)
        walk = walk.with(trees: walk.trees.put(frame.name, tree), stack: walk.stack.take(walk.stack.size - 1))
    end
  end

  Proved(walk: walk, tree: walk.trees[name])
end

# `walk` with `file` on the stack and its imports resolved, or an error when it has no entry or one does not resolve.
def open(walk: Walk, file: Reached) -> Result[Walk]
  known = text_entry(walk.settings, file.key)
  return error("#{file.key} has no entry") if known.none?

  try buildable(walk.settings, file.origin)
  start = Source.position(0, 1, 0)
  site = Failure.Site(file: file.key, span: Source.Span(start: start, stop: start))
  importer = Resolve.Importer(key: file.key, origin: file.origin)
  build = walk.build
  reached: List[Reached] = []
  for name in known.unwrap!.entry.imports
    found = try Resolve.resolve_import(walk.settings, build, importer, name, site)
    build = build.with(scope: found.scope)
    reached = reached.push(Reached(name: named(found.key, found.origin), key: found.key, origin: found.origin))
  end

  keys = reached.map do |imported: Reached| imported.key end
  frame = Frame(
    name: file.name,
    shape: Modules.shape_of(file.key, file.origin, known.unwrap!.entry.imports, keys),
    digest: known.unwrap!.digest,
    reached: reached,
  )

  ok(walk.with(build: build, trees: walk.trees.put(file.name, ""), stack: walk.stack.push(frame)))
end

# The sources of a library with a `build` table are looked at when a file uses it (NativeLibrary.build_target), and
# may be gone or not the locked ones.
def buildable(settings: Env.Settings, origin: Packages.Origin) -> Result[Void]
  for target in origin.natives.values
    case target
      NativeLibrary.Target.Build(request) -> _ = try NativeBuild.listed(settings.workspace, request)
      _ -> next
    end
  end

  ok()
end
