import Writer from "../bytecode/bytecode_writer"
import Checker from "../check/checker"
import CheckText from "../check/check_text"
import Host from "../io/host"
import NativeWorkspace from "../io/native_workspace"
import Ir from "../lower/ir"
import LowerText from "../lower/lower_text"
import Lowering from "../lower/lowering"
import Env from "../modules/link_env"
import LinkText from "../modules/link_text"
import Linker from "../modules/linker"
import TestFiles from "../modules/test_files"
import Text from "../syntax/text"
import Types from "../syntax/types"
import Emit from "emit"
import Fit from "fit"
import Marks from "marks"

private

# `agentica compiler/aot/aot.agc [--stdlib=DIR] [--c --version=X] ROOT...` prints, for each root file, `== ROOT`, what
# became of
# its marked functions, one line each (fit.agc), or the ERROR line of the first failure (those of bytecode.agc). With
# --c, the functions that bytecode enters, those with nothing to save, and the C (emit.agc).
def main() -> Void
  stdlib = "stdlib"
  c = false
  version = ""
  for argument in System.args()
    if argument.start_with?("--stdlib=")
      stdlib = argument.slice(9, argument.length - 9)
    elsif argument.start_with?("--version=")
      version = argument.slice(10, argument.length - 10)
    elsif argument == "--c"
      c = true
    else
      settings = Env.settings(NativeWorkspace.workspace(), stdlib, Host.process_env()).with(version: version)
      puts("== #{argument}")
      puts(shown(argument, TestFiles.for_root(settings, argument), c))
    end
  end
end

def shown(path: String, settings: Env.Settings, c: Bool) -> String
  case Linker.link_file(path, settings)
    Linker.Linking.Failed(failure) -> LinkText.root_failure_text(settings.workspace, path, failure)
    Linker.Linking.Done(linked) ->
      case Checker.check(linked, settings)
        Checker.Checking.Failed(problem) -> CheckText.problem_text(settings.workspace, linked.root_dir, problem)
        Checker.Checking.Done(checked) -> emitted(linked, checked, settings, c)
      end
  end
end

def emitted(linked: Linker.Linked, checked: Checker.Checked, settings: Env.Settings, c: Bool) -> String
  case Lowering.lower(linked, checked)
    Lowering.Lowered.Failed(problem) -> LowerText.problem_text(settings.workspace, linked.root_dir, problem)
    Lowering.Lowered.Done(program) ->
      marks = Marks.of(checked)
      return fit_text(program, Fit.fit(program, marks)) if !c

      case Writer.write(program, settings.version)
        Writer.Written.Failed(problem) -> LowerText.problem_text(settings.workspace, linked.root_dir, problem)
        Writer.Written.Done(bytecode) -> c_text(program, Emit.emit(program, marks, bytecode))
      end
  end
end

def fit_text(program: Ir.Program, found: Fit.Fit) -> String
  fits = function_lines(program, "fits", found.fits)
  refused = found.refused.map do |refusal| refusal_text(program, refusal) end
  fits.concat(refused).join("\n")
end

def c_text(program: Ir.Program, output: Emit.Output) -> String
  lines = function_lines(program, "entered", output.entered)
  lines.concat(function_lines(program, "idle", output.idle)).push(output.c).join("\n")
end

def function_lines(program: Ir.Program, kind: String, indexes: List[Int]) -> List[String]
  indexes.map do |index| "#{kind} fn#{index} #{Text.quote(Types.display_name(program.functions[index].name))}" end
end

def refusal_text(program: Ir.Program, refusal: Fit.Refusal) -> String
  place = "#{program.sources[refusal.file].name}:#{refusal.span.start.line}:#{refusal.span.start.column}"
  "refused fn#{refusal.function} #{Text.quote(refusal.name)} at #{place}: #{refusal.reason}"
end
