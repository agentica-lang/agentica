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
import Fit from "fit"
import Marks from "marks"

private

# `agentica compiler/aot/aot.agc [--stdlib=DIR] ROOT...` prints, for each root file, `== ROOT`, what became of its
# marked functions, one line each (fit.agc), or the ERROR line of the first failure (those of lower.agc).
def main() -> Void
  stdlib = "stdlib"
  for argument in System.args()
    if argument.start_with?("--stdlib=")
      stdlib = argument.slice(9, argument.length - 9)
    else
      settings = Env.settings(NativeWorkspace.workspace(), stdlib, Host.process_env())
      puts("== #{argument}")
      puts(shown(argument, TestFiles.for_root(settings, argument)))
    end
  end
end

def shown(path: String, settings: Env.Settings) -> String
  case Linker.link_file(path, settings)
    Linker.Linking.Failed(failure) -> LinkText.root_failure_text(settings.workspace, path, failure)
    Linker.Linking.Done(linked) ->
      case Checker.check(linked, settings)
        Checker.Checking.Failed(problem) -> CheckText.problem_text(settings.workspace, linked.root_dir, problem)
        Checker.Checking.Done(checked) -> emitted(linked, checked, settings)
      end
  end
end

def emitted(linked: Linker.Linked, checked: Checker.Checked, settings: Env.Settings) -> String
  case Lowering.lower(linked, checked)
    Lowering.Lowered.Failed(problem) -> LowerText.problem_text(settings.workspace, linked.root_dir, problem)
    Lowering.Lowered.Done(program) -> fit_text(program, Fit.fit(program, Marks.of(checked)))
  end
end

def fit_text(program: Ir.Program, found: Fit.Fit) -> String
  fits = found.fits.map do |index|
    "fits fn#{index} #{Text.quote(Types.display_name(program.functions[index].name))}"
  end

  refused = found.refused.map do |refusal| refusal_text(program, refusal) end
  fits.concat(refused).join("\n")
end

def refusal_text(program: Ir.Program, refusal: Fit.Refusal) -> String
  place = "#{program.sources[refusal.file].name}:#{refusal.span.start.line}:#{refusal.span.start.column}"
  "refused fn#{refusal.function} #{Text.quote(refusal.name)} at #{place}: #{refusal.reason}"
end
