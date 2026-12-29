## Which files of `agentica check` need no check, because they passed as roots and nothing that their check depends on
## has changed (issue #2348). The entry of such a file in the check cache (modules/check_cache.agc) holds the digest at
## which it passed, made of its text and of the interfaces of what it imports. This makes that digest again, with no
## parse: the text of each file is read, its imports come from the entry that is for that text, and each one is
## resolved as the loader does (Modules.root_build, Resolve.resolve_import), so a file that appeared, went away or
## moved is seen. A root passes when its digest is the same and each file it reaches has passed with the text it has
## now: its entry vouches for its bodies, and it follows the style rules of its project. Whatever cannot be told here
## (a file with no entry, a file that is met in two ways, a cycle) is left to the check.
##
## The same digest also says where a root fails when all it reaches has passed but one file, which has a problem of its
## own (`Known.stopped`): the root passed with a file that showed it the same, so that problem is the first it meets.

import Style from "../check/check_style"
import CheckCache from "../modules/check_cache"
import Env from "../modules/link_env"
import Failure from "../modules/link_failure"
import Interface from "../modules/interface"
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

## What the entries say of some files: those that pass, and those that may pass once the files that they reach are
## checked (their text did not change, but a file under them has no entry for its text, or one that does not vouch).
## `stopped` has the key of the one file under a waiting one that keeps it from passing, when there is only one.
struct Known
  passed: Set[String]
  waiting: Set[String]
  stopped: Map[String, String]
end

## What is known of `paths`. They are of one project (of one folder when they have none) and are read in the same
## way, as tests or not (CheckGroup.projects). `unparsed` has the keys of the files whose text was found not to lex or
## parse. The load of a root ends there, before it reads anything else of the file, so what the file showed before
## stands for it: the root then got as far as the file.
def known(paths: List[String], given: Env.Settings, unparsed: Set[String]) -> Known
  found = Known(passed: Set.new([]), waiting: Set.new([]), stopped: {})
  return found if !given.workspace.check_cache.on

  settings = TestFiles.for_root(given, paths[0])
  walk: Optional[Walk] = none
  for path in paths
    case root_of(settings, path)
      some(root) ->
        if walk.none?
          build = Modules.root_build(settings, Paths.directory_of(root.key))
          return found if !build.ok?

          walk = some(
            Walk(settings: settings, build: build.unwrap!, unparsed: unparsed, files: {}, libraries: {}, stack: []),
          )
        end

        after = proved(walk.unwrap!, root.key, Packages.project_origin(walk.unwrap!.build.scope))
        walk = some(after.walk)
        file = after.file
        next if file.tree != "" and CheckCache.root_digest(settings.test_file, file.tree) != root.digest

        if file.tree != "" and file.below == ""
          found = found.with(passed: found.passed.add(path))
          next
        end

        found = found.with(waiting: found.waiting.add(path))
        if file.tree != "" and file.below != SEVERAL
          found = found.with(stopped: found.stopped.put(path, file.below))
        end

      none -> next
    end
  end

  found
end

private

# What stands for the key of the file that does not pass when there are several, or it is not known.
SEVERAL = "?"
UNKNOWN = Reading(tree: "", interface: "", below: SEVERAL, stop: SEVERAL)

# A file that passed as a root when it had the text it has now, and the digest of that check.
struct Root
  key: String
  digest: String
end

# A file whose imports are being followed: its text, the files its imports name and what they reach.
struct Frame
  name: String
  key: String
  shape: String
  known: Text
  origin: Packages.Origin
  reached: List[Reached]
end

# The text that a file has now, its digest, and the entry of the file, which is for that text. An `unparsed` file has
# the entry of an earlier text, and no text.
struct Text
  text: String
  digest: String
  entry: CheckCache.Entry
  unparsed: Bool = false
end

struct Reached
  name: String
  key: String
  origin: Packages.Origin
end

# What the walk found of a file: its tree digest and its interface digest, "" for a file that is on the stack or whose
# imports cannot be followed, the key of the file that does not pass among those it imports at any depth (`below`), and
# among those and itself (`stop`): "" when all pass.
struct Reading
  tree: String
  interface: String
  below: String
  stop: String
end

# `files` has each file met, by the name `named` gives it. `libraries` says of each library with a `build` table looked
# at whether its sources are there.
struct Walk
  settings: Env.Settings
  build: Resolve.Build
  unparsed: Set[String]
  files: Map[String, Reading]
  libraries: Map[String, Bool]
  stack: List[Frame]
end

struct Proved
  walk: Walk
  file: Reading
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
def text_entry(settings: Env.Settings, key: String) -> Optional[Text]
  case Resolve.read_source(settings, key)
    SourceFile.Read.Text(text) ->
      digest = CheckCache.text_digest(text)
      case CheckCache.find(settings.workspace.check_cache, key, digest)
        some(entry) -> some(Text(text: text, digest: digest, entry: entry))
        none -> none
      end

    _ -> none
  end
end

# The entry that an unparsed file had for an earlier text.
def earlier_entry(settings: Env.Settings, key: String) -> Optional[Text]
  case CheckCache.last(settings.workspace.check_cache, key)
    some(entry) -> some(Text(text: "", digest: "", entry: entry, unparsed: true))
    none -> none
  end
end

# A file as one of `origin`: the walk of a group can meet it as another one too.
def named(key: String, origin: Packages.Origin) -> String = CheckCache.piece(key) + Modules.origin_text(origin)

# What there is to say of the file `key` as one of `origin`. A loop over a stack, so a long chain of imports uses
# no call depth.
def proved(start: Walk, key: String, origin: Packages.Origin) -> Proved
  name = named(key, origin)
  return Proved(walk: start, file: start.files[name]) if start.files.has_key?(name)

  walk = open(start, Reached(name: name, key: key, origin: origin))
  while walk.stack.size > 0
    frame = walk.stack[walk.stack.size - 1]
    waiting = frame.reached.find do |file: Reached| !walk.files.has_key?(file.name) end
    case waiting
      ok(file) -> walk = open(walk, file)
      error(_) ->
        below = frame.reached.map do |file: Reached| walk.files[file.name] end
        owned = frame.origin == Packages.project_origin(walk.build.scope)
        walk = walk.with(
          files: walk.files.put(frame.name, closed(frame, below, owned)),
          stack: walk.stack.take(walk.stack.size - 1),
        )
    end
  end

  Proved(walk: walk, file: walk.files[name])
end

# The file of `frame`, whose imports are `below`. Only a file of the project itself (`owned`) is named as the one that
# does not pass: its check as a root says what its problem is, and a file of a library or a package has other rules.
def closed(frame: Frame, below: List[Reading], owned: Bool) -> Reading
  return UNKNOWN if below.any? do |file: Reading| file.interface == "" end

  interfaces = below.map do |file: Reading| file.interface end
  tree = CheckCache.tree_digest(frame.shape, frame.known.digest, interfaces)
  stops = Set.new(below.map do |file: Reading| file.stop end).delete("").to_a
  under = stops.join("")
  if stops.size > 1
    under = SEVERAL
  end

  stop = under
  if frame.known.unparsed or frame.known.entry.tree != tree or !styled?(frame.known, frame.origin)
    stop = SEVERAL
    if owned and under == ""
      stop = frame.key
    end
  end

  Reading(
    tree: tree,
    interface: Interface.digest(frame.shape, frame.known.entry.interface, interfaces),
    below: under,
    stop: stop,
  )
end

# Whether a file follows the style rules of its project (Style.first_problem), as far as its entry says.
def styled?(known: Text, origin: Packages.Origin) -> Bool
  return false if origin.blank_line_after_end and !known.entry.styled

  origin.max_line_width == 0 or Style.line_too_long("", known.text, origin.max_line_width).none?
end

# `walk` with `file` on the stack and its imports resolved. A file that has no entry, that uses a library which cannot
# be built or whose imports do not resolve is not put there, and nothing is known of it.
def open(walk: Walk, file: Reached) -> Walk
  marked = walk.with(files: walk.files.put(file.name, UNKNOWN))
  known = text_entry(walk.settings, file.key)
  if walk.unparsed.include?(file.key)
    known = earlier_entry(walk.settings, file.key)
  end

  return marked if known.none?

  looked = with_libraries(marked, known.unwrap!.text, file.origin)
  return looked if !buildable?(looked, known.unwrap!.text, file.origin)

  framed(looked, file, known.unwrap!).unwrap_or(looked)
end

def framed(walk: Walk, file: Reached, known: Text) -> Result[Walk]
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
    key: file.key,
    shape: Modules.shape_of(file.key, file.origin, known.entry.imports, keys),
    known: known,
    origin: file.origin,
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
