## The files of `agentica check` over several files, checked together (issue #2348). The files of one project are
## linked into one program, so a module that many of them import is parsed, linked and checked once. A group only
## ever says that a file passes, or that it has only style problems and which one comes first. Every other file is left
## to the check of the file alone (Analysis.check_sharing), which gives the diagnostic. The group hands it the trees it
## parsed, and enters in the check cache the modules whose bodies passed, so those checks are cheap. It also says where
## it saw the first problem of a file when that is in a file it imports (`met`): once the check of one file alone gave
## that very problem, the later files that meet it first need no check of their own.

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
import Ast from "../syntax/ast"
import Source from "../syntax/source"
import SourceFile from "../syntax/source_file"
import Entries from "check_entries"
import Together from "linked_group"

## What a group gave: which of its files pass, the problem of those that have only style problems, the `place` of the
## first problem of those that surely meet it in a file they import, and the trees that the check of the others may
## take.
struct Answer
  passed: Set[String]
  refused: Map[String, Problems.Problem]
  met: Map[String, String]
  parses: Modules.Parses
end

## Where a problem in the file `key` is and which one it is: what tells two problems of a run apart.
def place(key: String, key_path: String, code: String, span: Source.Span) -> String
  "#{key}\n#{key_path}\n#{code}\n#{span.start.offset}"
end

## The places of the files of each project of `paths` (of each folder with none) that are read in the same way, as
## tests or not. The tests come last: what they import is then in the cache.
def projects(workspace: Workspace.Workspace, paths: List[String]) -> List[List[Int]]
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

  found.values.concat(tests.values)
end

## `places`, of one of the `projects` of `paths`, in batches to check together: each has at least one file and at most
## `room` bytes in them, or one file.
def batches(
  workspace: Workspace.Workspace,
  paths: List[String],
  places: List[Int],
  room: Int = ROOM,
) -> List[List[Int]]
  found: List[List[Int]] = []
  batch: List[Int] = []
  held = 0
  for at in places
    size = 0
    case workspace.read_text.call(paths[at])
      SourceFile.Read.Text(text) -> size = text.bytesize
      _ -> size = 0
    end

    if held + size > room and batch.size > 0
      found = found.push(batch)
      batch = []
      held = 0
    end

    batch = batch.push(at)
    held += size
  end

  return found if batch.empty?

  found.push(batch)
end

## Checks the files at `paths`, a batch, as one program.
def check(paths: List[String], given: Env.Settings) -> Answer
  settings = TestFiles.for_root(given, paths[0])
  read = Modules.load_group(paths, settings, true, Modules.no_parses())
  found: Optional[Verdicts] = none
  if !Entries.unvouched?(read.roots.loaded)
    found = passing(read.roots, settings)
  end

  # A stub was not enough: the group is read again from the whole texts, where `passing` always answers.
  if found.none?
    read = Modules.load_group(paths, settings, false, read.parses)
    found = passing(read.roots, settings)
  end

  verdicts = found.unwrap_or(NO_VERDICTS)
  failed = read.roots.entries.select do |entry: Modules.Entry|
    entry.failure.none? and !verdicts.passed.include?(entry.typed)
  end

  Entries.note(failed.map do |entry: Modules.Entry| entry.key end, read.roots.loaded, settings)
  Answer(passed: verdicts.passed, refused: verdicts.refused, met: verdicts.met, parses: read.parses)
end

private

# The most bytes of text that the files of a batch have. What they import comes on top, as for one file, and what an
# earlier batch checked comes from the check cache. Each MiB takes about 200 MB of memory.
ROOM = 1_048_576

# How many times a group is checked. A problem that is not in the body of a function ends the check, so the roots that
# reach it are left out for the next. Such a check costs little: it ends before the bodies. It names one problem, so a
# group with this many of them passes no file, and each file that `met` does not have is checked alone.
PASSES = 8

# How many roots with no problem in their declarations `met_declaring` checks for one problem of the group.
INNOCENT = 3

NO_KEYS: Set[String] = Set.new([])
NO_VERDICTS = Verdicts(passed: NO_KEYS, refused: {}, met: {})

# What a group says of its roots: those that pass, the problem of those whose only problems are of style, and the
# places of Answer.met.
struct Verdicts
  passed: Set[String]
  refused: Map[String, Problems.Problem]
  met: Map[String, String]
end

# What the group says of the files of `roots`, as they were typed; `none` when a problem is in a file read from a stub,
# which could come from the stub.
def passing(roots: Modules.Roots, settings: Env.Settings) -> Optional[Verdicts]
  programs = Linker.link_roots(roots, settings)
  met = met_linking(roots, programs.skipped)
  case Together.of(programs, 1)
    some(group) ->
      found = verdicts_by_key(group, roots.loaded, settings)
      return none if found.none?

      passed: Set[String] = NO_KEYS
      refused: Map[String, Problems.Problem] = {}
      for entry in roots.entries
        next if entry.failure.some?

        if found.unwrap!.passed.include?(entry.key)
          passed = passed.add(entry.typed)
        elsif found.unwrap!.refused.has_key?(entry.key)
          problem = found.unwrap!.refused[entry.key]
          # The check of a root alone names it as it was given, and any other file by its key.
          if problem.file == entry.key
            problem = problem.with(file: settings.workspace.resolve_path.call(entry.typed).unwrap_or(entry.typed))
          end

          refused = refused.put(entry.typed, problem)
        elsif found.unwrap!.met.has_key?(entry.key)
          met = met.put(entry.typed, found.unwrap!.met[entry.key])
        end
      end

      some(Verdicts(passed: passed, refused: refused, met: met))

    none -> some(NO_VERDICTS.with(met: met))
  end
end

# The places of the failures of the roots that did not load or link, which are those of each root alone
# (Linker.link_programs). Left out are a failure of the root itself, one in a file read from a stub, and any that may
# come from what the other roots left.
def met_linking(roots: Modules.Roots, skipped: List[Linker.Left]) -> Map[String, String]
  entries: Map[String, Modules.Entry] = {}
  for entry in roots.entries
    entries = entries.put(entry.typed, entry)
  end

  keys = keys_of(roots.loaded)
  met: Map[String, String] = {}
  for left in skipped
    entry = entries[left.root]
    file = left.failure.file
    # A file that did not load is named by its key, and one that did not link as the root it may be.
    if entry.failure.none?
      next if !roots.loaded.mixed.empty? or !keys.has_key?(file) or Entries.stand_in?(roots.loaded, file)

      file = keys[file]
    end

    if entry.alike and file != entry.key
      problem = left.failure.diagnostic
      met = met.put(left.root, place(file, left.failure.key_path, problem.code, problem.span))
    end
  end

  met
end

# The key of each file of `loaded` by its name, without the names that two files have.
def keys_of(loaded: Modules.Loaded) -> Map[String, String]
  keys: Map[String, String] = {}
  shared: Set[String] = NO_KEYS
  for key in loaded.order
    module = loaded.modules[key]
    next if module.block != ""

    if keys.has_key?(module.file)
      shared = shared.add(module.file)
    end

    keys = keys.put(module.file, key)
  end

  for file in shared.to_a
    keys = keys.delete(file)
  end

  keys
end

# What `group` says of its roots, by key, or `none` as for `passing`.
def verdicts_by_key(group: Together.Group, loaded: Modules.Loaded, settings: Env.Settings) -> Optional[Verdicts]
  clean = Entries.clean_of(loaded)
  left = fitting(group, loaded)
  met: Map[String, String] = {}
  for _ in 0...PASSES
    return some(NO_VERDICTS.with(met: met)) if left.empty?

    linked = Together.slice(group, left)
    recovering = Checker.check_recovering_taking(linked, settings, clean.keys, clean.constants)
    broken: Set[String] = NO_KEYS
    case recovering
      Checker.Recovering.Failed(problem) -> broken = Set.new([problem.file])
      Checker.Recovering.Done(found) -> broken = files_of(found.problems)
    end

    return none if broken.to_a.any? do |file: String| Entries.stand_in?(loaded, file) end

    return some(NO_VERDICTS.with(met: met)) if !known?(linked, broken)

    case recovering
      Checker.Recovering.Done(found) if !found.problems.any?(&over_budget?) ->
        styled = Entries.styled_modules(loaded)
        checked = Together.without(group, left, broken)
        refused = first_styles(group, checked, style_problems(linked, styled))
        passed = checked.select do |root: String| !refused.has_key?(root) end
        Entries.enter(sound(linked, loaded, found, passed), passed, loaded, found.checked, settings, styled)
        met = met_checking(group, linked, found, keys_of(loaded), met)
        return some(Verdicts(passed: Set.new(passed), refused: refused, met: met))
      # Only the root that declares a `main` has its problem.
      Checker.Recovering.Failed(problem) if problem.code != "CHECK-MAIN" ->
        met = met_declaring(group, left, broken, loaded, settings, met)
        left = Together.without(group, left, broken)
      _ -> left = Together.without(group, left, broken)
    end
  end

  some(NO_VERDICTS.with(met: met))
end

# `met` with the place of the first problem of each of `roots` that reaches a file of `broken`, when that is in a
# declaration of a file it imports. The declarations are checked again for each root, with only the files that it
# reaches, so the answer is the one of the root alone, and it is cheap: the check ends at the problem. A root that gets
# past its declarations costs the check of the bodies too, so the search ends after `INNOCENT` of them: the problem is
# then one of the group alone, though a later root could still have it.
def met_declaring(
  group: Together.Group,
  roots: List[String],
  broken: Set[String],
  loaded: Modules.Loaded,
  settings: Env.Settings,
  met: Map[String, String],
) -> Map[String, String]
  clean = Entries.clean_of(loaded)
  keys = keys_of(loaded)
  kept = Set.new(Together.without(group, roots, broken))
  found = met
  innocent = 0
  for root in roots
    return found if innocent == INNOCENT
    next if kept.include?(root) or broken.include?(group.modules[root].file)

    alone = Together.slice(group, [root])
    case Checker.check_recovering_taking(alone, settings, clean.keys, clean.constants)
      Checker.Recovering.Done(_) -> innocent += 1
      Checker.Recovering.Failed(problem) ->
        key = keys.get(problem.file, root)
        next if key == root or Entries.stand_in?(loaded, problem.file)

        found = found.put(root, place(key, problem.key_path, problem.code, problem.span))
    end
  end

  found
end

# `known` with the place of the first problem of each root of `linked` that has it in the body of a function of a file
# it imports. The declarations of all these files passed, and the check of a root alone goes on to the bodies in the
# order of `reached`, before the instances of the templates.
def met_checking(
  group: Together.Group,
  linked: Linker.Linked,
  found: Checker.Recovered,
  keys: Map[String, String],
  known: Map[String, String],
) -> Map[String, String]
  # The problems of the bodies come first in both lists, one for each name.
  problems: Map[String, Problems.Problem] = {}
  for at in 0...found.problems.size
    problems = problems.put(found.failed[at], found.problems[at])
  end

  places: Map[String, String] = {}
  for module in linked.modules
    first = functions_of(module).find do |name: String| problems.has_key?(name) end
    case first
      ok(name) ->
        problem = problems[name]
        spot = ""
        if problem.file == module.file and keys.has_key?(module.file)
          spot = place(keys[module.file], "", problem.code, problem.span)
        end

        places = places.put(module.key, spot)
      error(_) -> next
    end
  end

  met = known
  for root in linked.roots
    first = group.reached[root].find do |key: String| places.has_key?(key) end
    case first
      ok(key) if places[key] != "" and keys[group.modules[key].file] != root -> met = met.put(root, places[key])
      _ -> next
    end
  end

  met
end

# The first style problem of each file of `linked` that has one, by key, which is also the name of the file in it. The
# text of a module block is that of its file, which every root that reaches the block reaches first.
def style_problems(linked: Linker.Linked, styled: Set[String]) -> Map[String, Problems.Problem]
  found: Map[String, Problems.Problem] = {}
  for module in linked.modules
    next if module.block != ""

    case Style.first_problem(linked.with(modules: [module]), styled)
      some(problem) -> found = found.put(module.key, problem.with(file: module.key))
      none -> next
    end
  end

  found
end

# The problem of each root of `checked` that reaches a module of `styles`. These roots pass the type check, so the
# check of one alone goes on to the style rules, which read only the text and the manifest of each file, and gives the
# first in the order that `reached` has too.
def first_styles(
  group: Together.Group,
  checked: List[String],
  styles: Map[String, Problems.Problem],
) -> Map[String, Problems.Problem]
  found: Map[String, Problems.Problem] = {}
  for root in checked
    first = group.reached[root].find do |key: String| styles.has_key?(key) end
    case first
      ok(key) -> found = found.put(root, styles[key])
      error(_) -> next
    end
  end

  found
end

# The roots whose modules were all read as the check of the root alone reads them. A file that the group met in two
# ways (as a test file and as a module, or as a file of the project and of a package) was read in one of them only. Two
# files can have one name, when a root is given through a link and a `..`, and the checker finds a text by the name.
def fitting(group: Together.Group, loaded: Modules.Loaded) -> List[String]
  names: Set[String] = NO_KEYS
  shared: Set[String] = NO_KEYS
  for module in group.program.modules
    next if module.block != ""

    if names.include?(module.file)
      shared = shared.add(module.file)
    end

    names = names.add(module.file)
  end

  Together.without(group, group.program.roots, shared).select do |root: String|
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

# The modules that another one imports, and the roots of `passed`, that the cache may vouch for: those of the files
# whose every function was checked in full in this run and passed (Checker.Recovered.passed), wherever its problem
# would be reported. A body is checked against the interfaces of what it imports, so a problem in the body of an
# imported function is not one of the importer. An instance of a template that failed is a problem of whoever asked for
# it, so no module that reaches the template is among them.
def sound(
  linked: Linker.Linked,
  loaded: Modules.Loaded,
  found: Checker.Recovered,
  passed: List[String],
) -> List[String]
  unproven: Set[String] = NO_KEYS
  unfit: Set[String] = NO_KEYS
  for module in linked.modules
    names = functions_of(module)
    if !names.all? do |name: String| found.passed.include?(name) end
      unproven = unproven.add(module.file)
    end

    if names.any? do |name: String| found.unfit.include?(name) end
      unfit = unfit.add(module.file)
    end
  end

  tainted: Set[String] = NO_KEYS
  before = -1
  while tainted.size > before
    before = tainted.size
    for module in linked.modules
      below = loaded.modules[module.key].imports
      if unfit.include?(module.file) or below.any? do |key: String| tainted.include?(key) end
        tainted = tainted.add(module.key)
      end
    end
  end

  imported = Set.new(linked.modules.flat_map do |module: Linker.LinkedModule| loaded.modules[module.key].imports end)
  wanted = imported.union(Set.new(passed))
  proven = linked.modules.select do |module: Linker.LinkedModule|
    wanted.include?(module.key) and !unproven.include?(module.file) and !tainted.include?(module.key)
  end

  proven.map do |module: Linker.LinkedModule| module.key end
end

# The linked names of the functions that `module` declares.
def functions_of(module: Linker.LinkedModule) -> List[String]
  module.declarations.flat_map do |decl: Ast.Decl|
    case decl
      Ast.Decl.Function(node) -> [node.name]
      _ -> []
    end
  end
end
