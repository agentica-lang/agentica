## `agentica --guest`, which only std/code starts: the program comes on the standard input, so no file holds it, and
## runs under std/internal/code_host.agc, which tells the parent how it ended. With --deny-fs the program can import
## std/ alone; without it, its imports start from the working folder.

import Cache from "../analysis/cache"
import Core from "../analysis/analysis"
import Front from "../analysis/front"
import Diag from "../diagnostics/diagnostic"
import Problems from "../diagnostics/problem"
import BytecodeCache from "../io/bytecode_cache"
import StdinBuffer from "../io/stdin_buffer"
import Paths from "../modules/import_path"
import Env from "../modules/link_env"
import Overlay from "../modules/overlay"
import Source from "../syntax/source"
import SourceFile from "../syntax/source_file"
import Pipeline from "pipeline"

## The name of the program in the working folder, which its diagnostics show.
FILE = "code.agc"

## What became of the program.
enum Answer
  Checked
  Program(Bytes)
  Rejected(Problems.Problem)
end

## Checks the program of `buffer`, and compiles it unless `check_only`. `deny` is the --deny-* flags of the run.
def answer(settings: Env.Settings, deny: List[String], buffer: StdinBuffer.Buffer, check_only: Bool) -> Answer
  workspace = settings.workspace
  windows = settings.env.windows
  guest = Overlay.buffer(workspace, windows, FILE, buffer.read)
  buffers = [guest]
  if !check_only
    buffers = [guest, Overlay.buffer(workspace, windows, ROOT_FILE, SourceFile.Read.Text(ROOT))]
  end

  held = Overlay.over(workspace, buffers)
  if deny.include?("--deny-fs") or deny.include?("--sandbox")
    held = Overlay.alone(workspace, buffers)
  end

  std_root = held.real_path.call(ROOT_FILE).unwrap_or("")
  ready = settings.with(workspace: held, std_root: std_root)
  case Front.read_root(held, FILE)
    Front.Root.Invalid(problem) -> return Answer.Rejected(problem)
    Front.Root.Unreadable(_) -> return Answer.Rejected(Core.unreadable(FILE))
    Front.Root.Readable -> nil
  end

  folder = Paths.directory_of(held.real_path.call(FILE).unwrap_or(""))
  case built(ready, check_only)
    Answer.Rejected(problem) -> Answer.Rejected(problem.with(file: Paths.stored_name(folder, problem.file)))
    Answer.Checked -> Answer.Checked
    Answer.Program(bytes) -> Answer.Program(bytes)
  end
end

private

# No import can name it: the file of an import ends in .agc.
ROOT_FILE = "code_root"
ROOT = <<~AGC
  import Guest from "code"
  import Host from "std/internal/code_host"

  def main() -> Void
    Host.run(&Guest.main)
  end
AGC

def built(ready: Env.Settings, check_only: Bool) -> Answer
  return checked(ready) if check_only

  case Front.check_file(ROOT_FILE, ready)
    Front.Outcome.Done(front) -> compiled(ready, front)
    Front.Outcome.Rejected(problem) ->
      return without_main(ready) if Core.root?(problem.file, ROOT_FILE, ready)

      Answer.Rejected(problem)
  end
end

def checked(settings: Env.Settings) -> Answer
  case Core.check(Cache.empty(), settings, FILE)
    Core.Verdict.Passed -> Answer.Checked
    Core.Verdict.Rejected(problem) -> Answer.Rejected(problem)
    Core.Verdict.Unreadable -> Answer.Rejected(Core.unreadable(FILE))
  end
end

def compiled(settings: Env.Settings, front: Front.Checked) -> Answer
  case Pipeline.build_cached(front, settings, BytecodeCache.Plan.Off)
    Pipeline.Compiled.Bytes(bytes) -> Answer.Program(bytes)
    Pipeline.Compiled.Rejected(problem) -> Answer.Rejected(problem)
  end
end

# The root could not call the `main` of the program: the program has no good one, which its own check says, or it is
# private.
def without_main(settings: Env.Settings) -> Answer
  case Front.check_file(FILE, settings)
    Front.Outcome.Rejected(problem) -> Answer.Rejected(problem)
    Front.Outcome.Done(_) ->
      start = Source.Position(offset: 0, line: 1, column: 1)
      span = Source.Span(start: start, stop: start)
      help = Diag.Help.Hint("move it above `private`")
      Answer.Rejected(Problems.problem(FILE, "", "CHECK-MAIN", "the main of the program is private", span, help))
  end
end
