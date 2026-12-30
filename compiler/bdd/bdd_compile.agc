## Compiling a program for the BDD driver: the Agentica front end from a file to the bytes of its .agcb (pipeline.agc),
## with the first problem of any stage as one Problem.

import Front from "../analysis/front"
import KeptPipeline from "../app/kept_pipeline"
import Pipeline from "../app/pipeline"
import Problems from "../diagnostics/problem"
import BytecodeCache from "../io/bytecode_cache"
import Env from "../modules/link_env"
import Modules from "../modules/modules"
import Report from "bdd_report"

## The program of one file of several, and the trees that the next one may take.
struct Shared
  compiled: Pipeline.Compiled
  parses: Modules.Parses
end

## Compiles the file at `path`, with `settings.version` in the header. A file that cannot be read is RUNTIME-BDD-INFRA
## with the message `unreadable`; a file that is not UTF-8 is LEX-INVALID-UTF8, in that file. Every problem names
## `path` as it was given for the root file, and the canonical path for the files it imports. `cached` is false for a
## file of the driver's own (the runner and the default steps), true for the user's: the bytecode cache of
## io/bytecode_cache.agc then gives the bytes of a file that did not change, and one that did is compiled with the
## entries of the files that it imports (app/kept_pipeline.agc) and kept.
def file(path: String, settings: Env.Settings, unreadable: String, cached: Bool) -> Pipeline.Compiled
  plan = BytecodeCache.plan(settings, path, cached)
  case BytecodeCache.lookup(plan, settings)
    BytecodeCache.Lookup.Hit(bytes, _, kernels) -> Pipeline.Compiled.Bytes(bytes, BytecodeCache.library_of(kernels))
    BytecodeCache.Lookup.Miss(read) -> missed(path, settings, unreadable, read, Modules.no_parses()).compiled
  end
end

## `file` after its lookup missed, with the plan of the miss, taking and giving back the trees of the run.
def missed(
  path: String,
  settings: Env.Settings,
  unreadable: String,
  plan: BytecodeCache.Plan,
  parses: Modules.Parses,
) -> Shared
  case Front.read_root(settings.workspace, path)
    Front.Root.Unreadable(_) -> rejected(Report.located(path, "RUNTIME-BDD-INFRA", unreadable), parses)
    Front.Root.Invalid(problem) -> rejected(problem, parses)
    Front.Root.Readable ->
      found = KeptPipeline.compile(path, settings, plan, parses)
      case found.compiled
        KeptPipeline.Compiled.Rejected(problem) -> rejected(problem, found.parses)
        KeptPipeline.Compiled.Program(bytes, kernels, _, _) ->
          Shared(compiled: Pipeline.Compiled.Bytes(bytes, kernels), parses: found.parses)
      end
  end
end

private

def rejected(problem: Problems.Problem, parses: Modules.Parses) -> Shared
  Shared(compiled: Pipeline.Compiled.Rejected(problem), parses: parses)
end
