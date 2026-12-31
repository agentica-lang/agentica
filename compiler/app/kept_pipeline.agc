## The compile of a program for a run, for `compile` and for `agentica test`: with the entries that an earlier one kept
## on disk (io/kept_store.agc) for the files that did not change, and else whole, as the pipeline does (pipeline.agc).
## The bytes and the entry of the bytecode cache are the same either way.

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
import Kernels from "kernels"
import Pipeline from "pipeline"

## The bytes of the program with the library of its kernels ("" without one), its modules and how many of them came
## from an entry, or the first problem.
enum Compiled
  Program(Bytes, String, List[Linker.LinkedModule], Int)
  Rejected(Problems.Problem)
end

## A compile, and the trees that the next one may take.
struct Shared
  compiled: Compiled
  parses: Modules.Parses
end

## Where a compile finds and keeps entries, and its settings, with the check cache of the same folder. No store: there
## are no entries.
struct Source
  settings: Env.Settings
  entries: Kept.Entries
  store: Optional[KeptStore.Store]
end

## Compiles the file at `path`, taking the trees of `parses`, and keeps the program in the bytecode cache of `plan`. A
## plan that is off uses no entry.
def compile(path: String, settings: Env.Settings, plan: BytecodeCache.Plan, parses: Modules.Parses) -> Shared
  source = source_of(path, settings, plan)
  return whole(path, settings, plan, parses) if source.store.none?

  found = Kept.compile(path, source.settings, source.entries, parses)
  case found.compiled
    Kept.Compiled.Program(built) ->
      keep(source, built.entries, built.taken)
      kernels = Kernels.build(built.marks, built.program, settings)
      BytecodeStore.store(plan, settings, built.modules, built.bytes, kernels)
      library = BytecodeCache.library_of(kernels)
      compiled = Compiled.Program(built.bytes, library, built.modules, built.taken.size)
      Shared(compiled: compiled, parses: found.parses)
    Kept.Compiled.Rejected(problem, _) -> Shared(compiled: Compiled.Rejected(problem), parses: found.parses)
    Kept.Compiled.Whole(_, suspects) ->
      again = whole(path, settings, plan, found.parses)
      case again.compiled
        Compiled.Program(_, _, _, _) -> drop(source, suspects)
        Compiled.Rejected(_) -> again = again
      end

      again
  end
end

## The entries for the program at `path`, as they are now.
def source_of(path: String, settings: Env.Settings, plan: BytecodeCache.Plan) -> Source
  case plan
    BytecodeCache.Plan.Off -> without_entries(settings)
    BytecodeCache.Plan.On(_) ->
      opened = KeptStore.open(settings, path)
      return without_entries(settings) if !opened.ok?

      store = opened.unwrap!
      entries = Kept.Entries(
        compiler: store.compiler,
        has: ->(key) { KeptStore.has?(store, key) },
        read: ->(key) { KeptStore.read(store, settings, key) },
      )

      Source(settings: CheckCache.using(settings, store.checked), entries: entries, store: some(store))
  end
end

def without_entries(settings: Env.Settings) -> Source
  entries = Kept.Entries(compiler: "", has: ->(_) { false }, read: ->(_) { error("there are no entries") })
  Source(settings: settings, entries: entries, store: none)
end

## Keeps the entries that a compile made. taken are the files that it took from others.
def keep(source: Source, made: Map[String, Bytes], taken: List[String]) -> Void
  case source.store
    some(store) -> KeptStore.keep(store, made, taken.concat(made.keys))
    none -> source = source
  end
end

## Removes the entries of `suspects`: with one of them a program did not compile, and without them it did.
def drop(source: Source, suspects: List[String]) -> Void
  case source.store
    some(store) -> KeptStore.drop(store, suspects)
    none -> source = source
  end
end

private

def whole(path: String, settings: Env.Settings, plan: BytecodeCache.Plan, parses: Modules.Parses) -> Shared
  found = Front.check_sharing(path, settings, parses)
  case found.outcome
    Front.Outcome.Rejected(problem) -> Shared(compiled: Compiled.Rejected(problem), parses: found.parses)
    Front.Outcome.Done(front) -> Shared(compiled: built(front, settings, plan), parses: found.parses)
  end
end

def built(front: Front.Checked, settings: Env.Settings, plan: BytecodeCache.Plan) -> Compiled
  case Pipeline.build_cached(front, settings, plan)
    Pipeline.Compiled.Rejected(problem) -> Compiled.Rejected(problem)
    Pipeline.Compiled.Bytes(bytes, kernels) -> Compiled.Program(bytes, kernels, front.linked.modules, 0)
  end
end
