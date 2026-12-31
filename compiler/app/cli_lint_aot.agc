## The files that `agentica lint --aot` reads. The report needs types and the lowered program, so the files are linked,
## checked and lowered, those of one project together: a file that many import is read once, and a call from another
## file counts. When that fails, the check of `agentica check` says which files do not check.

import CheckGroup from "../analysis/check_group"
import Front from "../analysis/front"
import Marks from "../aot/marks"
import DiagnosticModel from "../diagnostics/diagnostic_model"
import Problems from "../diagnostics/problem"
import NativeFit from "../lint/native_fit"
import Lowering from "../lower/lowering"
import Env from "../modules/link_env"
import Linker from "../modules/linker"
import Modules from "../modules/modules"
import TestFiles from "../modules/test_files"
import Workspace from "../modules/workspace"
import SymbolPaths from "../query/symbol_paths"
import CliCheck from "cli_check"
import CliLint from "cli_lint"

## The entry of each file of `roots`, in that order. `check` gives those of `agentica check`.
def entries(
  settings: Env.Settings,
  roots: List[SymbolPaths.Root],
  check: Fn[List[SymbolPaths.Root], List[CliCheck.Entry]],
) -> List[CliLint.Entry]
  paths = roots.map do |root| root.typed end
  # A problem in a file of the run gets the name that was typed, also in the entries of the files that import it.
  typed: Map[String, String] = {}
  for root in roots
    typed = typed.put(root.key, root.typed)
    typed = typed.put(settings.workspace.resolve_path.call(root.typed).unwrap_or(root.key), root.typed)
  end

  found: Map[String, CliLint.Entry] = {}
  for places in CheckGroup.projects(settings.workspace, paths)
    for batch in CheckGroup.batches(settings.workspace, paths, places, ROOM)
      files = batch.map do |at| paths[at] end
      whole = together(settings, files)
      if whole.ok?
        found = answered(found, files, whole.unwrap!)
        next
      end

      passed: List[String] = []
      for entry in check.call(batch.map do |at| roots[at] end)
        case entry
          CliCheck.Entry.Failed(file, problem) -> found = found.put(file, unparsed(file, problem, typed))
          CliCheck.Entry.Unreadable(file) -> found = found.put(file, CliLint.Entry.Unreadable(file))
          CliCheck.Entry.Passed(file) -> passed = passed.push(file)
          CliCheck.Entry.Skipped(file, _) -> passed = passed.push(file)
        end
      end

      found = halved(settings, passed, typed, found)
    end
  end

  paths.map do |path| found[path] end
end

## A check cache for one run, so that nothing is written.
def in_memory() -> Workspace.CheckCache
  kept: ATS[String, String] = ATS.new()
  Workspace.CheckCache(
    on: true,
    read: ->(key) { kept.get(key) },
    write: ->(key, entry) {
      kept.put(key, entry)
      true
    },
  )
end

private

# The most bytes of text in the files of one program: more than for `check`, as no batch takes anything from the one
# before it. Each MiB takes about 200 MB of memory.
ROOM = 4_194_304

# `found` with the entries of files that check. What stops them as one program (host modules with one name, the budget
# that the copies of the templates share) does not stop a smaller one.
def halved(
  settings: Env.Settings,
  paths: List[String],
  typed: Map[String, String],
  found: Map[String, CliLint.Entry],
) -> Map[String, CliLint.Entry]
  return found if paths.empty?

  whole = together(settings, paths)
  return answered(found, paths, whole.unwrap!) if whole.ok?
  return found.put(paths[0], unparsed(paths[0], Problems.unpack(whole.message), typed)) if paths.size == 1

  half = paths.size / 2
  halved(settings, paths.drop(half), typed, halved(settings, paths.take(half), typed, found))
end

def unparsed(path: String, problem: Problems.Problem, typed: Map[String, String]) -> CliLint.Entry
  CliLint.Entry.Unparsed(path, problem.with(file: typed.get(problem.file, problem.file)))
end

# The suggestions of several files as one program, or the packed problem that stops it.
def together(given: Env.Settings, paths: List[String]) -> Result[Map[String, List[Problems.Problem]]]
  settings = TestFiles.for_root(given, paths[0])
  roots = Modules.load_group(paths, settings, false, Modules.no_parses()).roots
  programs = Linker.link_roots(roots, settings)
  return error(Problems.pack(Front.link_problem(programs.skipped[0].failure))) if !programs.skipped.empty?
  # A file met as a test and as a module was read as one of them.
  return error("two readings of a file") if paths.size > 1 and !roots.loaded.mixed.empty?

  case Front.query_linked(programs.linked.unwrap!, settings)
    Front.Outcome.Rejected(problem) -> error(Problems.pack(problem))
    Front.Outcome.Done(front) ->
      case Lowering.lower(front.linked, front.checked)
        Lowering.Lowered.Failed(problem) -> error(Problems.pack(problem))
        Lowering.Lowered.Done(program) ->
          told = NativeFit.suggestions(program, Marks.asked(front.linked, front.checked))
          by_file = told.group_by do |problem| problem.file end
          found: Map[String, List[Problems.Problem]] = {}
          for entry in roots.entries
            found = found.put(entry.typed, by_file.get(roots.loaded.modules[entry.key].file, []))
          end

          ok(found)
      end
  end
end

def answered(
  found: Map[String, CliLint.Entry],
  paths: List[String],
  told: Map[String, List[Problems.Problem]],
) -> Map[String, CliLint.Entry]
  entries = found
  for path in paths
    entry = CliLint.Entry.Clean(path)
    if !told[path].empty?
      named = told[path].map do |problem| DiagnosticModel.of_problem(problem.with(file: path)) end
      entry = CliLint.Entry.Suggested(path, named)
    end

    entries = entries.put(path, entry)
  end

  entries
end
