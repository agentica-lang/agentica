## `agentica build --exe [--no-source] FILE.agc [-o OUT]`: one executable file with the program inside. It compiles
## the program, checks that it can travel (build_program.agc) and writes a copy of this binary that carries it
## (io/carried_write.agc). The options in front of `build` are fixed in the file and limit the program, not the build.

import Core from "../analysis/analysis"
import Front from "../analysis/front"
import CarriedFile from "../bytecode/carried_file"
import Writer from "../bytecode/bytecode_writer"
import Diag from "../diagnostics/diagnostic"
import Problems from "../diagnostics/problem"
import CarriedWrite from "../io/carried_write"
import Ir from "../lower/ir"
import Lowering from "../lower/lowering"
import Paths from "../modules/import_path"
import Env from "../modules/link_env"
import Linker from "../modules/linker"
import QueryOptions from "../query/query_options"
import BuildProgram from "build_program"
import CliRun from "cli_run"
import Options from "cli_options"
import Kernels from "kernels"

## What the words after `build` ask for. `style` is the last one written, there or in front of `build`. With `blank`
## (--no-source) the file has no source text.
struct Request
  source: String
  output: String
  style: String
  blank: Bool = false
end

enum Parsed
  Ready(Request)
  Refused(Problems.Problem)
end

## What a build gave: the text for stdout and the warnings, or the first problem and the exit status.
enum Answer
  Built(String, List[Problems.Problem])
  Refused(Problems.Problem, Int)
end

## Reads the words after `build`; `options` are the ones in front of it. On `windows` the file gets `.exe`.
def parse(words: List[String], options: Options.Options, windows: Bool) -> Parsed
  return refused("build does not take --coverage") if options.coverage != ""
  return refused("build does not take --dump or --dump-ir") if options.dump or options.dump_ir
  if options.native_build != "" or options.native_prebuilt_only != ""
    return refused("build takes no --native-build or --native-prebuilt-only: a built file holds no native module")
  end

  request = Request(source: "", output: "", style: options.style)
  executable = false
  at = 0
  while at < words.size
    word = words[at]
    if word == "--exe"
      executable = true
    elsif word == Options.NO_SOURCE
      request = request.with(blank: true)
    elsif word == "--json"
      request = request.with(style: "json")
    elsif word == "--ai"
      request = request.with(style: "ai")
    elsif word == "-o"
      at += 1
      if request.output != "" or at >= words.size or !QueryOptions.file_name?(words[at])
        return refused("-o needs one OUT, once")
      end

      request = request.with(output: words[at])
    elsif QueryOptions.option?(word)
      return refused("unknown option #{word} (the options of the program go before build)")
    elsif request.source != "" or word == ""
      return refused("build takes one FILE")
    else
      request = request.with(source: word)
    end

    at += 1
  end

  return refused("build needs --exe") if !executable
  return refused("build needs a FILE") if request.source == ""

  Parsed.Ready(request.with(output: output_name(request, windows)))
end

## Builds what `request` asks for with `options` fixed in the file.
def build(request: Request, options: Options.Options, settings: Env.Settings) -> Answer
  case Front.read_root(settings.workspace, request.source)
    Front.Root.Unreadable(_) -> return Answer.Refused(Core.unreadable(request.source), 2)
    Front.Root.Invalid(problem) -> return Answer.Refused(problem, 1)
    Front.Root.Readable -> request = request
  end

  building = BuildProgram.settings(settings)
  stamp = CarriedWrite.stamp(settings.self_path)
  case Front.check_file(request.source, building)
    Front.Outcome.Rejected(problem) -> Answer.Refused(problem, 1)
    Front.Outcome.Done(front) -> compiled(request, options, building, front, stamp)
  end
end

private

USAGE = "agentica [OPTIONS] build --exe [--no-source] FILE.agc [-o OUT]"
OUTPUT_HELP = "name another file with -o OUT"
# In any folder, so also the ones of a workspace or of a package beside the program.
PROJECT_FILES = ["agentica.toml", "agentica.lock"]
STAT_TIMEOUT_MS = 10_000
MEGABYTE = 1_000_000

# The JSON answer.
struct Built
  ok: Bool
  file: String
  size: Int
  agentica: String
  system_libraries: List[String]
end

def refused(message: String) -> Parsed = Parsed.Refused(QueryOptions.refusal(message, USAGE))

# OUT, or by default the name of the program without `.agc`, in the working folder.
def output_name(request: Request, windows: Bool) -> String
  output = request.output
  if output == ""
    output = Paths.last_part(request.source)
    if windows
      output = output.split("\\").last
    end

    if output.end_with?(".agc")
      output = output.slice(0, output.length - ".agc".length)
    end
  end

  return output if !windows or output.downcase.end_with?(".exe") or output.end_with?("/") or output.end_with?("\\")

  "#{output}.exe"
end

# A problem about a file as a whole.
def about(file: String, code: String, message: String, help: String) -> Problems.Problem
  QueryOptions.unplaced(QueryOptions.at_arguments(code, message, Diag.Help.Hint(help))).with(file: file)
end

# Why the build may not put its file at `output`, where `sources` are the files of the program.
def output_problem(output: String, settings: Env.Settings, sources: List[String]) -> Optional[Problems.Problem]
  found = File.stat(output, STAT_TIMEOUT_MS)
  return none if !found.ok?

  real = settings.workspace.real_path.call(output).unwrap_or(output)
  taken = ""
  if found.unwrap!.kind == "directory"
    taken = "a folder"
  elsif found.unwrap!.kind != "file"
    taken = "not a regular file"
  elsif Core.root?(real, settings.self_path, settings)
    taken = "the running agentica"
  elsif sources.any? { |source: String| Core.root?(real, source, settings) }
    taken = "a source file of the program"
  elsif PROJECT_FILES.include?(real.replace("\\", "/").split("/").last)
    taken = "the manifest or the lock of a project"
  end

  return none if taken == ""

  some(about(output, "BUILD-OUTPUT", "the output is #{taken}", OUTPUT_HELP))
end

def compiled(
  request: Request,
  options: Options.Options,
  settings: Env.Settings,
  front: Front.Checked,
  stamp: String,
) -> Answer
  problem = BuildProgram.import_problem(front.linked)
  return Answer.Refused(problem.unwrap!, 1) if problem.some?

  sources = front.linked.modules.map { |module: Linker.LinkedModule| module.file }
  taken = output_problem(request.output, settings, sources)
  return Answer.Refused(taken.unwrap!, 2) if taken.some?

  case Lowering.lower(front.linked, front.checked)
    Lowering.Lowered.Failed(failed) -> Answer.Refused(failed, 1)
    Lowering.Lowered.Done(program) ->
      case BuildProgram.review(front.linked, program, options.deny)
        BuildProgram.Reviewed.Refused(found) -> Answer.Refused(found, 1)
        BuildProgram.Reviewed.Passed(review) ->
          portable = BuildProgram.portable(program, front.linked)
          if request.blank
            portable = BuildProgram.without_source(portable)
          end

          case Writer.write(portable, settings.version)
            Writer.Written.Failed(failed) -> Answer.Refused(failed, 1)
            Writer.Written.Done(bytes) ->
              kernels = Kernels.image(front, program, bytes, options.aot == "off", options.deny, settings)
              written(request, options, settings, program, bytes, kernels, review, stamp)
          end
      end
  end
end

def written(
  request: Request,
  options: Options.Options,
  settings: Env.Settings,
  program: Ir.Program,
  bytecode: Bytes,
  kernels: Kernels.Image,
  review: BuildProgram.Review,
  stamp: String,
) -> Answer
  flags = CliRun.program_flags(options)
  warnings = review.warnings.concat(kernels.warnings)
  payload = CarriedFile.payload(flags, kernels.bytes, bytecode)
  if !payload.ok? and kernels.bytes.size > 0
    warnings = warnings.push(Kernels.left_out(program, "with their machine code #{payload.message}"))
    payload = CarriedFile.payload(flags, "".bytes, bytecode)
  end

  if !payload.ok?
    message = "the program does not fit in one file: #{payload.message}"
    return Answer.Refused(about(request.source, "BUILD-SIZE", message, "make the program smaller"), 1)
  end

  base = settings.self_path
  case CarriedWrite.write(base, stamp, request.output, payload.unwrap!, settings.env.os == "macos")
    CarriedWrite.Written.BadBase(why) ->
      message = "this agentica cannot be the base of a built program: #{why}"
      Answer.Refused(about(base, "BUILD-BASE", message, "build with the agentica of a release"), 2)
    CarriedWrite.Written.Changed ->
      Answer.Refused(about(base, "BUILD-BASE", "agentica changed during the build", "run the build again"), 2)
    CarriedWrite.Written.Failed(why) ->
      message = "cannot write the output: #{why}"
      Answer.Refused(about(request.output, "BUILD-OUTPUT", message, OUTPUT_HELP), 2)
    CarriedWrite.Written.Done(size) ->
      Answer.Built(answer_text(request, settings.version, size, review.libraries), warnings)
  end
end

def answer_text(request: Request, version: String, size: Int, libraries: List[String]) -> String
  if request.style == "json"
    built = Built(ok: true, file: request.output, size: size, agentica: version, system_libraries: libraries)
    return "#{JSON.encode(built)}\n"
  end

  tenths = (size * 10 + MEGABYTE / 2) / MEGABYTE
  "built #{request.output} (#{tenths / 10}.#{tenths % 10} MB)\n"
end
