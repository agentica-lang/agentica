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
import Workspace from "../modules/workspace"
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
  workspace = unlinked(settings.workspace, [FILE, ROOT_FILE])
  windows = settings.env.windows
  guest = Overlay.buffer(workspace, windows, FILE, buffer.read)
  buffers = [guest]
  if !check_only
    buffers = [guest, Overlay.buffer(workspace, windows, ROOT_FILE, SourceFile.Read.Text(ROOT))]
  end

  held = reachable(workspace, deny, buffers)
  std_root = held.real_path.call(ROOT_FILE).unwrap_or("")
  ready = settings.with(workspace: held, std_root: std_root)
  case Front.read_root(held, FILE)
    Front.Root.Invalid(problem) -> return Answer.Rejected(short(problem, FILE))
    Front.Root.Unreadable(_) -> return Answer.Rejected(Core.unreadable(FILE))
    Front.Root.Readable -> nil
  end

  folder = Paths.directory_of(held.real_path.call(FILE).unwrap_or(""))
  case built(ready, check_only)
    Answer.Rejected(problem) -> Answer.Rejected(short(problem, Paths.stored_name(folder, problem.file)))
    Answer.Checked -> Answer.Checked
    Answer.Program(bytes) -> Answer.Program(bytes)
  end
end

## What the code of `buffers` can import under the --deny-* flags `deny`: with --deny-fs, std/ alone.
def reachable(workspace: Workspace.Workspace, deny: List[String], buffers: List[Overlay.Buffer]) -> Workspace.Workspace
  return Overlay.alone(workspace, buffers) if deny.include?("--deny-fs") or deny.include?("--sandbox")

  Overlay.over(workspace, buffers)
end

## `workspace` without what the disk may hold under the names `files` of the working folder, such as a link.
def unlinked(workspace: Workspace.Workspace, files: List[String]) -> Workspace.Workspace
  folder = workspace.real_path.call(".").unwrap_or(".")
  own = files.flat_map do |name|
    [name, workspace.resolve_path.call(name).unwrap_or(name), Paths.join(folder, name)]
  end

  workspace.with(
    real_path: ->(path) {
      return error("no such file") if own.include?(path)

      workspace.real_path.call(path)
    },
  )
end

## The start of a text that the parent reads: a type or a name can be longer than what it keeps of the output.
def cut(text: String) -> String
  return text if text.length <= TEXT_MOST

  text.slice(0, TEXT_MOST)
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

# The most characters of a message or a help.
TEXT_MOST = 4096

# What the parent reads of `problem`, with a bound: a type or a name can be longer than what it keeps of the output.
def short(problem: Problems.Problem, file: String) -> Problems.Problem
  help = problem.help
  case help
    Diag.Help.Hint(text) -> help = Diag.Help.Hint(cut(text))
    Diag.Help.NoHelp -> nil
  end

  Problems.problem(file, "", problem.code, cut(problem.message), problem.span, help)
end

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
    Pipeline.Compiled.Bytes(bytes, _) -> Answer.Program(bytes)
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
