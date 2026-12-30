## The compile of a program for a run and for `compile`: with the entries that an earlier one kept on disk
## (io/kept_store.agc) for the files that did not change, and else whole, as the pipeline does (pipeline.agc). The
## bytes and the entry of the bytecode cache are the same either way.

import Front from "../analysis/front"
import Problems from "../diagnostics/problem"
import BytecodeCache from "../io/bytecode_cache"
import BytecodeStore from "../io/bytecode_store"
import CheckCache from "../io/check_cache"
import KeptStore from "../io/kept_store"
import Env from "../modules/link_env"
import Linker from "../modules/linker"
import Modules from "../modules/modules"
import Kept from "kept_build"
import Pipeline from "pipeline"

## The bytes of the program with the library of its kernels ("" without one), its modules and how many of them came
## from an entry, or the first problem.
enum Compiled
  Program(Bytes, String, List[Linker.LinkedModule], Int)
  Rejected(Problems.Problem)
end

## Compiles the file at `path` and keeps the program in the bytecode cache of `plan`. A plan that is off uses no entry.
def compile(path: String, settings: Env.Settings, plan: BytecodeCache.Plan) -> Compiled
  case plan
    BytecodeCache.Plan.Off -> whole(path, settings, plan, Modules.no_parses())
    BytecodeCache.Plan.On(_) ->
      opened = KeptStore.open(settings, path)
      return whole(path, settings, plan, Modules.no_parses()) if !opened.ok?

      with_entries(path, settings, plan, opened.unwrap!)
  end
end

private

def with_entries(path: String, settings: Env.Settings, plan: BytecodeCache.Plan, store: KeptStore.Store) -> Compiled
  entries = Kept.Entries(
    compiler: store.compiler,
    has: ->(key) { KeptStore.has?(store, key) },
    read: ->(key) { KeptStore.read(store, settings, key) },
  )

  case Kept.compile(path, CheckCache.using(settings, store.checked), entries)
    Kept.Compiled.Program(built) ->
      KeptStore.keep(store, built.entries, built.taken.concat(built.entries.keys))
      BytecodeStore.store(plan, settings, built.modules, built.bytes, BytecodeCache.Kernels.Unmarked)
      Compiled.Program(built.bytes, "", built.modules, built.taken.size)
    Kept.Compiled.Rejected(problem, _) -> Compiled.Rejected(problem)
    Kept.Compiled.Whole(_, suspects, parses) ->
      found = whole(path, settings, plan, parses)
      case found
        Compiled.Program(_, _, _, _) -> KeptStore.drop(store, suspects)
        Compiled.Rejected(_) -> found = found
      end

      found
  end
end

def whole(path: String, settings: Env.Settings, plan: BytecodeCache.Plan, parses: Modules.Parses) -> Compiled
  case Front.check_sharing(path, settings, parses).outcome
    Front.Outcome.Rejected(problem) -> Compiled.Rejected(problem)
    Front.Outcome.Done(front) ->
      case Pipeline.build_cached(front, settings, plan)
        Pipeline.Compiled.Rejected(problem) -> Compiled.Rejected(problem)
        Pipeline.Compiled.Bytes(bytes, kernels) -> Compiled.Program(bytes, kernels, front.linked.modules, 0)
      end
  end
end
