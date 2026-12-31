## The stages of the front end from a file to the bytes of its .agcb: link, check (analysis/front.agc), lower and
## write, each giving the data of the next stage or the first problem. The BDD driver and the command line (cli.agc)
## both run it.

import Front from "../analysis/front"
import Marks from "../aot/marks"
import Kernels from "kernels"
import BytecodeCache from "../io/bytecode_cache"
import BytecodeStore from "../io/bytecode_store"
import Writer from "../bytecode/bytecode_writer"
import Problems from "../diagnostics/problem"
import Lowering from "../lower/lowering"
import Env from "../modules/link_env"

## The result of compiling: the bytes of the program with the library of its kernels ("" without one), or the first
## problem.
enum Compiled
  Bytes(Bytes, String)
  Rejected(Problems.Problem)
end

## Lowers a checked program and writes its bytes. The header names `settings.version`. No C is built.
def build(front: Front.Checked, settings: Env.Settings) -> Compiled
  case Lowering.lower_for_writer(front.linked, front.checked)
    Lowering.Lowered.Failed(problem) -> Compiled.Rejected(problem)
    Lowering.Lowered.Done(program) -> written(Writer.write(program, settings.version))
  end
end

## Like `build`, builds the C of the marked functions as `settings.aot` says (kernels.agc), and keeps both in the
## bytecode cache of `plan` (io/bytecode_cache.agc). Neither the C nor the cache fails a compile: a plan that is off,
## or an entry that cannot be written, changes nothing.
def build_cached(front: Front.Checked, settings: Env.Settings, plan: BytecodeCache.Plan) -> Compiled
  case lowered(front)
    Lowering.Lowered.Failed(problem) -> Compiled.Rejected(problem)
    Lowering.Lowered.Done(program) ->
      case Writer.write(program, settings.version)
        Writer.Written.Failed(problem) -> Compiled.Rejected(problem)
        Writer.Written.Done(bytes) ->
          kernels = Kernels.build(Marks.of(front.checked), program, settings)
          BytecodeStore.store(plan, settings, front.linked.modules, bytes, kernels)
          Compiled.Bytes(bytes, BytecodeCache.library_of(kernels))
      end
  end
end

## Compiles the file at `path` to the bytes of its .agcb.
def compile(path: String, settings: Env.Settings) -> Compiled
  case Front.check_file(path, settings)
    Front.Outcome.Rejected(problem) -> Compiled.Rejected(problem)
    Front.Outcome.Done(front) -> build(front, settings)
  end
end

private

# The C of marked functions is made from the joined ones.
def lowered(front: Front.Checked) -> Lowering.Lowered
  return Lowering.lower_for_writer(front.linked, front.checked) if Marks.of(front.checked).marked.empty?

  Lowering.lower(front.linked, front.checked)
end

def written(result: Writer.Written) -> Compiled
  case result
    Writer.Written.Failed(problem) -> Compiled.Rejected(problem)
    Writer.Written.Done(bytes) -> Compiled.Bytes(bytes, "")
  end
end
