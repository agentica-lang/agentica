## The files that `agentica lint --aot` reads. The report needs types and the lowered program, so the files are linked,
## checked and lowered, those of one project together (as `check` does): a file that many import is read once, and a
## call from another file counts.

import CheckGroup from "../analysis/check_group"
import Front from "../analysis/front"
import Together from "../analysis/linked_group"
import Marks from "../aot/marks"
import Checker from "../check/checker"
import DiagnosticModel from "../diagnostics/diagnostic_model"
import Problems from "../diagnostics/problem"
import NativeFit from "../lint/native_fit"
import Lowering from "../lower/lowering"
import Env from "../modules/link_env"
import Linker from "../modules/linker"
import Modules from "../modules/modules"
import TestFiles from "../modules/test_files"
import SymbolPaths from "../query/symbol_paths"
import Ast from "../syntax/ast"
import CliLint from "cli_lint"

## The entry of each file of `roots`, in that order.
def entries(settings: Env.Settings, roots: List[SymbolPaths.Root]) -> List[CliLint.Entry]
  found: Map[String, CliLint.Entry] = {}
  readable: List[String] = []
  typed: Map[String, String] = {}
  for root in roots
    path = root.typed
    typed = typed.put(root.key, path)
    case Front.read_root(settings.workspace, path)
      Front.Root.Unreadable(_) -> found = found.put(path, CliLint.Entry.Unreadable(path))
      _ -> readable = readable.push(path)
    end
  end

  for places in CheckGroup.projects(settings.workspace, readable)
    for batch in CheckGroup.batches(settings.workspace, readable, places, ROOM)
      paths = batch.map do |at| readable[at] end
      found = settled(settings, paths, typed, Grouped(entries: found, parses: Modules.no_parses()))
    end
  end

  roots.map do |root| found[root.typed] end
end

private

# The most bytes of text in the files of one program: more than for `check`, as no batch takes anything from the one
# before it. Each MiB takes about 200 MB of memory.
ROOM = 4_194_304

# The entries so far, and the trees that the next program may take.
struct Grouped
  entries: Map[String, CliLint.Entry]
  parses: Modules.Parses
end

# What one program gave: the suggestions of all its files, or its problems. The second list has those in the body of
# a function as it is written, which each file that reaches it has. Any other may come from another file: an instance
# of a template is a problem of who asks for it.
enum Outcome
  Done(List[Problems.Problem])
  Failed(List[Problems.Problem], List[Problems.Problem])
end

# The entries of `before` and those of `paths`. The files that a group has no answer for are asked again in two halves,
# down to one file alone, so one file that breaks a template costs few programs.
def settled(
  given: Env.Settings,
  paths: List[String],
  typed: Map[String, String],
  before: Grouped,
) -> Map[String, CliLint.Entry]
  return before.entries.put(paths[0], alone(given, paths[0], typed, before.parses)) if paths.size == 1

  group = together(given, paths, typed, before)
  rest = paths.select do |path| !group.entries.has_key?(path) end
  return group.entries if rest.empty?
  return settled(given, rest, typed, group) if rest.size == 1

  half = rest.size / 2
  first = settled(given, rest.take(half), typed, group)
  settled(given, rest.drop(half), typed, group.with(entries: first))
end

# `before` with the entries of several files, without those of the files that a smaller program has to tell. `typed`
# has the name of each file of the run by its canonical path.
def together(given: Env.Settings, paths: List[String], typed: Map[String, String], before: Grouped) -> Grouped
  settings = TestFiles.for_root(given, paths[0])
  read = Modules.load_group(paths, settings, false, before.parses)
  entries = before.entries
  linked = Together.of(Linker.link_roots(read.roots, settings), 1)
  return Grouped(entries: entries, parses: read.parses) if linked.none?

  group = linked.unwrap!
  alike = read.roots.entries.all? do |entry: Modules.Entry| entry.alike end
  left = group.program.roots.select do |root|
    !group.reached[root].any? do |key| read.roots.loaded.mixed.include?(key) end
  end

  while !left.empty?
    case outcome(Together.slice(group, left), settings)
      Outcome.Done(suggestions) ->
        for root in left
          entries = entries.put(typed[root], answered(typed[root], group.modules[root].file, suggestions))
        end

        left = []
      Outcome.Failed(problems, known) ->
        passed = Together.without(group, left, files_of(problems))
        sure: List[Problems.Problem] = []
        for problem in problems
          if alike and known.include?(problem)
            sure = sure.push(problem)
            next
          end

          # What the file of the problem has alone, all that reach it have.
          own = left.find { |root| group.modules[root].file == problem.file }.unwrap_or("")
          next if own == ""

          if !entries.has_key?(typed[own])
            entries = entries.put(typed[own], alone(given, typed[own], typed, read.parses))
          end

          if failed_with?(entries[typed[own]], problem)
            sure = sure.push(problem)
          end
        end

        unsure = files_of(problems.select { |problem| !sure.include?(problem) })
        for root in Together.without(group, left, unsure)
          first = group.reached[root].find do |key| files_of(sure).include?(group.modules[key].file) end
          next if !first.ok?

          problem = sure.find { |problem| problem.file == group.modules[first.unwrap!].file }.unwrap!
          entries = entries.put(typed[root], rejected(typed, typed[root], problem))
        end

        # A problem in a file that no root reaches says nothing of any.
        break if passed.size == left.size

        left = passed
    end
  end

  Grouped(entries: entries, parses: read.parses)
end

# The entry of one file as a program of its own.
def alone(given: Env.Settings, path: String, typed: Map[String, String], parses: Modules.Parses) -> CliLint.Entry
  settings = TestFiles.for_root(given, path)
  programs = Linker.link_roots(Modules.load_roots([path], settings, parses), settings)
  return rejected(typed, path, Front.link_problem(programs.skipped[0].failure)) if programs.linked.none?

  linked = programs.linked.unwrap!
  case outcome(linked, settings)
    Outcome.Failed(problems, _) -> rejected(typed, path, problems[0])
    Outcome.Done(suggestions) -> answered(path, linked.modules[0].file, suggestions)
  end
end

def failed_with?(entry: CliLint.Entry, problem: Problems.Problem) -> Bool
  case entry
    CliLint.Entry.Unparsed(_, found) -> found.code == problem.code and found.span == problem.span
    _ -> false
  end
end

def files_of(problems: List[Problems.Problem]) -> Set[String] = Set.new(problems.map do |problem| problem.file end)

def outcome(linked: Linker.Linked, settings: Env.Settings) -> Outcome
  case Checker.check_recovering(linked, settings)
    Checker.Recovering.Failed(problem) -> Outcome.Failed([problem], [])
    Checker.Recovering.Done(found) ->
      return Outcome.Failed(found.problems, in_bodies(linked, found)) if !found.problems.empty?

      case Lowering.lower(linked, found.checked)
        Lowering.Lowered.Failed(problem) -> Outcome.Failed([problem], [])
        Lowering.Lowered.Done(program) ->
          Outcome.Done(NativeFit.suggestions(program, Marks.asked(linked, found.checked)))
      end
  end
end

def in_bodies(linked: Linker.Linked, found: Checker.Recovered) -> List[Problems.Problem]
  files: Map[String, String] = {}
  for module in linked.modules
    for decl in module.declarations
      case decl
        Ast.Decl.Function(node) -> files = files.put(node.name, module.file)
        _ -> next
      end
    end
  end

  places = (0...found.problems.size).to_a.select do |at| files.get(found.failed[at], "") == found.problems[at].file end

  places.map do |at| found.problems[at] end
end

def rejected(typed: Map[String, String], path: String, problem: Problems.Problem) -> CliLint.Entry
  CliLint.Entry.Unparsed(path, problem.with(file: typed.get(problem.file, problem.file)))
end

# `file` is the name of the file at `path` in its program.
def answered(path: String, file: String, suggestions: List[Problems.Problem]) -> CliLint.Entry
  found = suggestions.select do |problem| problem.file == file end
  return CliLint.Entry.Clean(path) if found.empty?

  CliLint.Entry.Suggested(path, found.map { |problem| DiagnosticModel.of_problem(problem.with(file: path)) })
end
