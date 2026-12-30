## The first stages of every command that reads a program: read the root file, link it and check it, each giving the
## data of the next stage or the first problem. The command line (app/), the BDD driver and the queries (analysis.agc)
## all run it, so what one of them accepts, the others accept, except that the query functions do not refuse an unused
## import or variable in the root file when `settings.unused` is false.

import Checker from "../check/checker"
import Style from "../check/check_style"
import Diag from "../diagnostics/diagnostic"
import Problems from "../diagnostics/problem"
import Env from "../modules/link_env"
import Failure from "../modules/link_failure"
import Linker from "../modules/linker"
import Modules from "../modules/modules"
import Workspace from "../modules/workspace"
import SourceFile from "../syntax/source_file"
import Cache from "cache"
import Entries from "check_entries"

## What the root file is: it can be read as UTF-8, it cannot be read (the system's message), or it is not UTF-8
## (LEX-INVALID-UTF8, in that file).
enum Root
  Readable
  Unreadable(String)
  Invalid(Problems.Problem)
end

## A program that linked and checked: what lowering, `--dump` and the diagnostics' source text read.
struct Checked
  linked: Linker.Linked
  checked: Checker.Checked
end

## The result of linking and checking: the program, or the first problem.
enum Outcome
  Done(Checked)
  Rejected(Problems.Problem)
end

## The outcome of one root of several, and the parsed files that the check of the next root may take.
struct Shared
  outcome: Outcome
  parses: Modules.Parses
end

## Reads the root file once through `workspace`, so a file that cannot be read or decoded is told apart from a problem
## of the program. The linker reads it again; every problem names `path` as it was given.
def read_root(workspace: Workspace.Workspace, path: String) -> Root
  case workspace.read_text.call(path)
    SourceFile.Read.Unreadable(message) -> Root.Unreadable(message)
    SourceFile.Read.Invalid(at) -> Root.Invalid(stage_problem(path, SourceFile.invalid_utf8(at)))
    SourceFile.Read.Text(_) -> Root.Readable
  end
end

## The problem of a stage that has no file of its own (the lexer and the parser), put in `file`.
def stage_problem(file: String, problem: Diag.Diagnostic) -> Problems.Problem
  Problems.problem(file, "", problem.code, problem.message, problem.span, problem.help)
end

## The problem of a linker failure: the diagnostic in its file, or at a key of agentica.toml or agentica.lock.
def link_problem(failure: Failure.Failure) -> Problems.Problem
  stage_problem(failure.file, failure.diagnostic).with(key_path: failure.key_path)
end

## Links the file at `path` and checks it.
def check_file(path: String, settings: Env.Settings) -> Outcome = front(path, settings, true)

## Like `check_file` for one of several files: `parses` holds the trees that the ones before it left, and the result
## has those and the ones of the files that this one imports.
def check_sharing(path: String, settings: Env.Settings, parses: Modules.Parses) -> Shared
  case Modules.load_sharing(path, settings, parses)
    error(failure) ->
      Shared(outcome: Outcome.Rejected(link_problem(Failure.unpack_failure(failure.message))), parses: parses)
    ok(read) ->
      Shared(outcome: checked(Linker.link_loaded(read.loaded, settings), settings, true), parses: read.parses)
  end
end

## Links the file at `path` and checks it as `agentica check` and `agentica type-at` do: every rule of `check_file`
## except that the program declares a `main`, so a library file passes, and that an unused import or variable of the
## root file is not an error when `settings.unused` is false (the files it imports keep the rule). A `main` that is
## declared keeps its signature.
def query_file(path: String, settings: Env.Settings) -> Outcome = query_cached(Cache.empty(), path, settings)

## Like `query_file`, using the program that `cache` holds for the file when the modules it reads are the ones the
## program was made from. The modules are read and walked again either way, so the answer is the one `query_file`
## gives; `cache` only saves parsing the files that did not change and linking and checking a program that did not
## change.
def query_cached(cache: Cache.Cache, path: String, settings: Env.Settings) -> Outcome
  walked = Modules.load_with(path, settings, cache.parses)
  return Outcome.Rejected(link_problem(Failure.unpack_failure(walked.message))) if !walked.ok?

  case Cache.find(cache, walked.unwrap!)
    Cache.Found.Hit(root) ->
      return link_reusing(cache, walked.unwrap!, settings) if strict_failure?(root, settings)

      stored_outcome(root)
    Cache.Found.Miss -> link_reusing(cache, walked.unwrap!, settings)
  end
end

## Like `query_cached` for a question that only reads the types of the root file (`check`, `type-at`), using the cache
## of checked modules of the workspace (modules/check_cache.agc) when it is on and `cache` holds nothing. The modules
## whose tree the cache vouches for are loaded from their stubs and their function bodies are not checked, so the types
## of their nodes are Unknown; nothing but the root file's nodes may be read from the result. The answer, the first
## problem included, is the one `query_cached` gives: a problem is only given when it is in a file that was read in
## full, and a walk in which a stub is not vouched for is made again without stubs. After a program that checks, the
## modules that were checked in full are entered in the cache.
def query_checked(cache: Cache.Cache, path: String, settings: Env.Settings) -> Outcome
  if !settings.workspace.check_cache.on or cache.roots.size > 0 or cache.parses.kept.size > 0
    return query_cached(cache, path, settings)
  end

  query_sharing(Modules.no_parses(), path, settings).outcome
end

## Like `query_checked` for one of several roots: `parses` holds what the roots before it left, and the result has
## what the next one may take. They only save parsing again the files that several roots import, so the outcome is the
## same with any. With the check cache off they are the trees that a group left (check_group.agc), and none are added.
def query_sharing(parses: Modules.Parses, path: String, settings: Env.Settings) -> Shared
  cache = Cache.empty().with(parses: parses)
  return Shared(outcome: query_cached(cache, path, settings), parses: parses) if !settings.workspace.check_cache.on

  first = Modules.load_checked(path, settings, true, parses)
  return Shared(outcome: query_cached(cache, path, settings), parses: parses) if !first.ok?

  loaded = first.unwrap!.loaded
  left = first.unwrap!.parses
  if Entries.unvouched?(loaded)
    second = Modules.load_checked(path, settings, false, left)
    return Shared(outcome: query_cached(cache, path, settings), parses: left) if !second.ok?

    loaded = second.unwrap!.loaded
  end

  # The trees of the roots leave gaps in the ids, and the tables of the checker have a slot for each id.
  if Modules.crowded?(left)
    left = Modules.no_parses()
  end

  Shared(outcome: query_loaded(cache, path, settings, loaded), parses: left)
end

## `cache` with the program of the file at `path` linked and checked as `query_file` does, so the questions that follow
## find it. When the file cannot be loaded or linked, `cache` is returned as it was: the question will say why. A
## program that does not check is kept with its first problem. The cache is the one of the session that the caller
## refreshes; two refreshes of one cache give two caches, and the caller keeps one (stdlib/analysis.agc).
def refresh(cache: Cache.Cache, path: String, settings: Env.Settings) -> Cache.Cache
  walked = Modules.load_with(path, settings, cache.parses)
  return cache if !walked.ok?

  loaded = walked.unwrap!
  reaching = Cache.reaching(cache, loaded)
  if Cache.crowded?(reaching)
    again = Modules.load_with(path, settings, Modules.no_parses())
    return cache if !again.ok?

    loaded = again.unwrap!
    reaching = Cache.restart(cache, loaded)
  end

  case Cache.find(cache, loaded)
    Cache.Found.Hit(root) -> Cache.remember(reaching, root, loaded, false, 0)
    Cache.Found.Miss -> solve(cache, reaching, loaded, settings)
  end
end

## Checks `linked`, a program that `Linker.link_programs` made from several files, as `query_file` does: with
## `settings.unused` false, an unused import or variable is no error in a root.
def query_linked(linked: Linker.Linked, settings: Env.Settings) -> Outcome = check(linked, settings, false)

## Checks `linked`, a program that `Linker.link_programs` made from several files, as `check_file` does: each root
## needs a `main`.
def check_linked(linked: Linker.Linked, settings: Env.Settings) -> Outcome = check(linked, settings, true)

## The first style problem of a linked program: the files whose project asks for a rule that they break. `none` when
## none does. The style rules come after the type check, so a program that does not check reports that first.
def style_problem(linked: Linker.Linked) -> Optional[Problems.Problem] = Style.first_problem(linked, NO_STYLED)

## The outcome of a check of `linked` by another caller: a program that checked still has to follow the style rules.
## `styled` are the modules that are known to (Entries.styled_modules).
def outcome_of(linked: Linker.Linked, checking: Checker.Checking, styled: Set[String]) -> Outcome
  checked_outcome(linked, checking, styled)
end

private

# No module is known to follow the style rule: every file of a project that asks for it is looked at.
NO_STYLED: Set[String] = Set.new([])

def front(path: String, settings: Env.Settings, main_required: Bool) -> Outcome
  checked(Linker.link_file(path, settings), settings, main_required)
end

def checked(linking: Linker.Linking, settings: Env.Settings, main_required: Bool) -> Outcome
  case linking
    Linker.Linking.Failed(failure) -> Outcome.Rejected(link_problem(failure))
    Linker.Linking.Done(linked) -> check(linked, settings, main_required)
  end
end

# Links the modules of a walk and checks them as query_file does, taking from the last good program of the root in
# `cache` what its unchanged modules left (Cache.reusing).
def link_reusing(cache: Cache.Cache, loaded: Modules.Loaded, settings: Env.Settings) -> Outcome
  case Linker.link_loaded(loaded, settings)
    Linker.Linking.Failed(failure) -> Outcome.Rejected(link_problem(failure))
    Linker.Linking.Done(program) ->
      rechecked = check_reusing(Cache.reusing(cache, loaded), program, settings)
      checked_outcome(program, rechecked.checking, NO_STYLED)
  end
end

# The result of checking `program` as query_file does, taking what `reusing` says is unchanged from an earlier check,
# and the number of modules it took.
def check_reusing(
  reusing: Optional[Checker.Reusing],
  program: Linker.Linked,
  settings: Env.Settings,
) -> Checker.Rechecked
  case reusing
    some(found) -> Checker.check_query_reusing(program, settings, found)
    none -> Checker.Rechecked(checking: Checker.check_query(program, settings), taken: 0)
  end
end

# Links and checks the modules of a refresh, as query_file does, and keeps the result in `reaching`, which is `cache`
# with the parsed files of this walk. A program that does not link leaves `cache` as it was.
def solve(cache: Cache.Cache, reaching: Cache.Cache, loaded: Modules.Loaded, settings: Env.Settings) -> Cache.Cache
  case Linker.link_loaded(loaded, settings)
    Linker.Linking.Failed(_) -> cache
    Linker.Linking.Done(program) ->
      reusing = Cache.reusing(cache, loaded)
      rechecked = check_reusing(reusing, program, settings)
      style = style_after(rechecked.checking, program, NO_STYLED)
      root = Cache.solved(loaded, program, rechecked.checking, style, Cache.held(cache, loaded))
      Cache.remember(reaching, root, loaded, true, rechecked.taken)
  end
end

# Links and checks the modules of a walk of the check cache, or starts again without it when a problem is in a stub or
# the program does not link: the help may name a private function, which a stub leaves out.
def query_loaded(cache: Cache.Cache, path: String, settings: Env.Settings, loaded: Modules.Loaded) -> Outcome
  case Linker.link_loaded(loaded, settings)
    Linker.Linking.Failed(failure) ->
      return query_cached(cache, path, settings) if loaded.stubs > 0

      Outcome.Rejected(link_problem(failure))
    Linker.Linking.Done(program) -> skipped(cache, path, settings, loaded, program)
  end
end

# Checks a program that was linked from a walk of the check cache, and enters its modules in the cache when it checks.
def skipped(
  cache: Cache.Cache,
  path: String,
  settings: Env.Settings,
  loaded: Modules.Loaded,
  program: Linker.Linked,
) -> Outcome
  clean = Entries.clean_of(loaded)
  checking = Checker.check_query_taking(program, settings, clean.keys, clean.constants)
  case checking
    Checker.Checking.Failed(problem) ->
      return query_cached(cache, path, settings) if Entries.stand_in?(loaded, problem.file)

      Outcome.Rejected(problem)
    Checker.Checking.Done(checked) ->
      # A module read from its stub keeps its text, so the style rules see every file; one whose entry says its text
      # follows the rule is not lexed again.
      styled = Entries.styled_modules(loaded)
      outcome = checked_outcome(program, checking, styled)
      # A query forgives an unused name of the root, so what it accepts may still fail `check`. A file that imports
      # nothing is quick to check, and checking a script leaves no build folder beside it.
      passed = case outcome
        Outcome.Done(_) if settings.unused and loaded.order.size > 1 -> loaded.order.take(1)
        _ -> []
      end

      # The bodies of the root are not vouched for: it is not read from a stub.
      Entries.enter(loaded.order.drop(1), passed, loaded, checked, settings, styled)
      outcome
  end
end

def check(linked: Linker.Linked, settings: Env.Settings, main_required: Bool) -> Outcome
  return checked_outcome(linked, Checker.check(linked, settings), NO_STYLED) if main_required

  checked_outcome(linked, Checker.check_query(linked, settings), NO_STYLED)
end

# A program that checked still has to follow the style rules of its project (check_style.agc).
def checked_outcome(linked: Linker.Linked, checking: Checker.Checking, styled: Set[String]) -> Outcome
  finished(linked, checking, style_after(checking, linked, styled))
end

# The outcome for a root that the cache holds: its style problem was found when it was made, from the same texts and
# the same projects (Cache.find compares both), so the modules are not lexed again.
def stored_outcome(root: Cache.Root) -> Outcome = finished(root.linked, root.checking, root.style)

# The style problem of `linked`, looked for only when it checked: a type error is reported first.
def style_after(checking: Checker.Checking, linked: Linker.Linked, styled: Set[String]) -> Optional[Problems.Problem]
  case checking
    Checker.Checking.Failed(_) -> none
    Checker.Checking.Done(_) -> Style.first_problem(linked, styled)
  end
end

def finished(linked: Linker.Linked, checking: Checker.Checking, style: Optional[Problems.Problem]) -> Outcome
  case checking
    Checker.Checking.Failed(problem) -> Outcome.Rejected(problem)
    Checker.Checking.Done(checked) ->
      case style
        some(problem) -> Outcome.Rejected(problem)
        none -> Outcome.Done(Checked(linked: linked, checked: checked))
      end
  end
end

# A refresh checks as `check` does, so a root it kept may have failed on a name that nothing reads, which a query about
# its file (`settings.unused` false) does not refuse: the query checks again. Any other failure is the same either way,
# since the checker stops at the first problem and reports an unread name after the rest of its function.
def strict_failure?(root: Cache.Root, settings: Env.Settings) -> Bool
  case root.checking
    Checker.Checking.Failed(problem) -> !settings.unused and problem.code == "CHECK-UNUSED-VARIABLE"
    Checker.Checking.Done(_) -> false
  end
end
