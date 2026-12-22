## The files of `agentica check` over several files, checked together (issue #2348). The files of one project are
## linked into one program, so a module that many of them import is parsed, linked and checked once. A group only
## ever says that a file passes. Every other file is left to the check of the file alone (Analysis.check_sharing),
## which gives the diagnostic. The group hands it the trees it parsed, and enters in the check cache the modules
## whose bodies passed, so those checks are cheap.

import Checker from "../check/checker"
import Style from "../check/check_style"
import Problems from "../diagnostics/problem"
import Paths from "../modules/import_path"
import Env from "../modules/link_env"
import Linker from "../modules/linker"
import Modules from "../modules/modules"
import TestFiles from "../modules/test_files"
import Workspace from "../modules/workspace"
import Project from "../packages/project"
import SourceFile from "../syntax/source_file"
import Entries from "check_entries"
import Together from "linked_group"

## What a group gave: which of its files pass, and the trees that the check of the others may take.
struct Answer
  passed: Set[String]
  parses: Modules.Parses
end

## The places of `paths` in batches to check together: the files of one project (of one folder when they have
## none) that are read in the same way, as tests or not. The tests come last: what they import is then in the cache.
def batches(workspace: Workspace.Workspace, paths: List[String]) -> List[List[Int]]
  found: Map[String, List[Int]] = {}
  tests: Map[String, List[Int]] = {}
  for at in 0...paths.size
    path = paths[at]
    folder = Paths.directory_of(workspace.real_path.call(path).unwrap_or(path))
    project = Project.nearest_manifest(workspace, folder)
    if project == ""
      project = folder
    end

    if TestFiles.test_file?(path)
      tests = tests.put(project, tests.get(project, []).push(at))
    elsif TestFiles.steps_file?(path)
      tests = tests.put("#{project}\nsteps", tests.get("#{project}\nsteps", []).push(at))
    else
      found = found.put(project, found.get(project, []).push(at))
    end
  end

  found.values.concat(tests.values).flat_map do |places: List[Int]| within_room(workspace, paths, places) end
end

## Checks the files at `paths`, a batch, as one program.
def check(paths: List[String], given: Env.Settings) -> Answer
  settings = TestFiles.for_root(given, paths[0])
  read = Modules.load_group(paths, settings, true, Modules.no_parses())
  if Entries.unvouched?(read.roots.loaded)
    read = Modules.load_group(paths, settings, false, read.parses)
  end

  passed: Set[String] = Set.new([])
  case Together.of(Linker.link_roots(read.roots, settings))
    some(group) ->
      keys = passing(group, read.roots.loaded, settings)
      for entry in read.roots.entries
        if entry.failure.none? and keys.include?(entry.key)
          passed = passed.add(entry.typed)
        end
      end

    none -> passed = passed
  end

  Answer(passed: passed, parses: read.parses)
end

private

# The most bytes of text that the files of a batch have. What they import comes on top, as for one file, and what an
# earlier batch checked comes from the check cache. Each MiB takes about 200 MB of memory.
ROOM = 1_048_576

# How many times a group is checked. A problem that is not in the body of a function ends the check, so the roots that
# reach it are left out for the next. Such a check costs little: it ends before the bodies. It names one problem, so a
# group with this many of them passes no file, and each file is checked alone.
PASSES = 8

NO_KEYS: Set[String] = Set.new([])

# `places` in batches of at most ROOM bytes, each with at least one file.
def within_room(workspace: Workspace.Workspace, paths: List[String], places: List[Int]) -> List[List[Int]]
  batches: List[List[Int]] = []
  batch: List[Int] = []
  held = 0
  for at in places
    size = 0
    case workspace.read_text.call(paths[at])
      SourceFile.Read.Text(text) -> size = text.bytesize
      _ -> size = 0
    end

    if held + size > ROOM and batch.size > 0
      batches = batches.push(batch)
      batch = []
      held = 0
    end

    batch = batch.push(at)
    held += size
  end

  batches.push(batch)
end

# The keys of the roots of `group` that pass.
def passing(group: Together.Group, loaded: Modules.Loaded, settings: Env.Settings) -> Set[String]
  clean = Entries.clean_of(loaded)
  left = fitting(group, loaded)
  for _ in 0...PASSES
    return NO_KEYS if left.empty?

    linked = Together.slice(group, left)
    broken: Set[String] = NO_KEYS
    case Checker.check_recovering_taking(linked, settings, clean.keys, clean.constants)
      Checker.Recovering.Failed(problem) -> broken = Set.new([problem.file])
      Checker.Recovering.Done(found) if found.problems.any?(&over_budget?) -> broken = files_of(found.problems)
      Checker.Recovering.Done(found) ->
        broken = files_of(found.problems)
        return NO_KEYS if !known?(linked, broken)

        styled = Entries.styled_files(loaded)
        Entries.enter(sound(linked, loaded, found), loaded, found.checked, settings, styled)
        for module in linked.modules
          if Style.first_problem(linked.with(modules: [module]), styled).some?
            broken = broken.add(module.file)
          end
        end

        return Set.new(Together.without(group, left, broken))
    end

    return NO_KEYS if !known?(linked, broken)

    left = Together.without(group, left, broken)
  end

  NO_KEYS
end

# The roots whose modules were all read as the check of the root alone reads them. A file that the group met in
# two ways
# (as a test file and as a module, or as a file of the project and of a package) was read in one of them only.
def fitting(group: Together.Group, loaded: Modules.Loaded) -> List[String]
  group.program.roots.select do |root: String|
    !group.reached[root].any? do |key: String| loaded.mixed.include?(key) end
  end
end

# A function past its budget of copies is reported once, though the instance that went past it may be too much for
# another function too: the files that do not reach the problem are checked again without those that do.
def over_budget?(problem: Problems.Problem) -> Bool = problem.code == "CHECK-EXPANSION-LIMIT"

def files_of(problems: List[Problems.Problem]) -> Set[String]
  Set.new(problems.map do |problem: Problems.Problem| problem.file end)
end

# Whether every file of `files` is one of the program: a problem elsewhere names no root to leave out.
def known?(linked: Linker.Linked, files: Set[String]) -> Bool
  own = Set.new(linked.modules.map do |module: Linker.LinkedModule| module.file end)
  files.to_a.all? do |file: String| own.include?(file) end
end

# The modules that another one imports and that the cache may vouch for: those with no problem of their own. A body is
# checked against the declarations of what it imports, so a problem in the body of an imported function is not one of
# the importer. A problem in an instance of a template is one of whoever asked for it, so no module that reaches the
# file of such a problem is among them.
def sound(linked: Linker.Linked, loaded: Modules.Loaded, found: Checker.Recovered) -> List[String]
  own = files_of(found.problems)
  shared = files_of(found.problems.drop(found.in_bodies))
  imported = Set.new(linked.modules.flat_map do |module: Linker.LinkedModule| loaded.modules[module.key].imports end)
  tainted: Set[String] = NO_KEYS
  before = -1
  while tainted.size > before
    before = tainted.size
    for module in linked.modules
      below = loaded.modules[module.key].imports
      if shared.include?(module.file) or below.any? do |key: String| tainted.include?(key) end
        tainted = tainted.add(module.key)
      end
    end
  end

  keys = linked.modules.map do |module: Linker.LinkedModule| module.key end
  keys.select do |key: String|
    module = loaded.modules[key]
    imported.include?(key) and module.verified != module.tree and !own.include?(module.file) and !tainted.include?(key)
  end
end
