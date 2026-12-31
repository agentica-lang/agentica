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
      found = together(settings, batch.map { |at| readable[at] }, typed, found)
    end
  end

  roots.map do |root| found[root.typed] end
end

private

# The most bytes of text in the files of one program: more than for `check`, as no batch takes anything from the one
# before it. Each MiB takes about 200 MB of memory.
ROOM = 4_194_304

# What one program gave: the suggestions of all its files, or its problems.
enum Outcome
  Done(List[Problems.Problem])
  Failed(List[Problems.Problem])
end

# The entries of files that are one program. The files that reach a problem get it and are left out, and the others are
# tried again. `typed` has the name of each file of the run by its canonical path, and `before` the entries so far.
def together(
  given: Env.Settings,
  paths: List[String],
  typed: Map[String, String],
  before: Map[String, CliLint.Entry],
) -> Map[String, CliLint.Entry]
  settings = TestFiles.for_root(given, paths[0])
  roots = Modules.load_roots(paths, settings, Modules.no_parses())
  programs = Linker.link_roots(roots, settings)
  entries = before
  for left in programs.skipped
    entries = entries.put(left.root, rejected(typed, left.root, Front.link_problem(left.failure)))
  end

  linked = Together.of(programs, 1)
  return entries if linked.none?

  group = linked.unwrap!
  left = group.program.roots
  while !left.empty?
    case outcome(Together.slice(group, left), settings)
      Outcome.Done(suggestions) ->
        for root in left
          own = suggestions.select do |problem| problem.file == group.modules[root].file end
          entries = entries.put(typed[root], answered(typed[root], own))
        end

        left = []
      Outcome.Failed(problems) ->
        # The copies of the templates of all the files share one budget.
        if left.size > 1 and problems[0].code == "CHECK-EXPANSION-LIMIT"
          names = left.map do |root| typed[root] end
          half = names.size / 2
          entries = together(given, names.take(half), typed, entries)
          return together(given, names.drop(half), typed, entries)
        end

        passed = Together.without(group, left, Set.new(problems.map do |problem| problem.file end))
        if passed.size == left.size
          passed = []
        end

        for root in left
          next if passed.include?(root)

          files = Set.new(group.reached[root].map do |key| group.modules[key].file end)
          problem = problems.find { |problem| files.include?(problem.file) }.unwrap_or(problems[0])
          entries = entries.put(typed[root], rejected(typed, typed[root], problem))
        end

        left = passed
    end
  end

  entries
end

def outcome(linked: Linker.Linked, settings: Env.Settings) -> Outcome
  case Checker.check_recovering(linked, settings)
    Checker.Recovering.Failed(problem) -> Outcome.Failed([problem])
    Checker.Recovering.Done(found) ->
      return Outcome.Failed(found.problems) if !found.problems.empty?

      case Lowering.lower(linked, found.checked)
        Lowering.Lowered.Failed(problem) -> Outcome.Failed([problem])
        Lowering.Lowered.Done(program) ->
          Outcome.Done(NativeFit.suggestions(program, Marks.asked(linked, found.checked)))
      end
  end
end

def rejected(typed: Map[String, String], path: String, problem: Problems.Problem) -> CliLint.Entry
  CliLint.Entry.Unparsed(path, problem.with(file: typed.get(problem.file, problem.file)))
end

def answered(path: String, found: List[Problems.Problem]) -> CliLint.Entry
  return CliLint.Entry.Clean(path) if found.empty?

  CliLint.Entry.Suggested(path, found.map { |problem| DiagnosticModel.of_problem(problem.with(file: path)) })
end
