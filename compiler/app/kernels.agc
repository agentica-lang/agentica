## The C of the marked functions of a compiled program (compiler/aot): built when `run`, `test`, `compile` or `build
## --exe` compiles it, with what the user is told about it, and put beside the .agcb that `compile -o` writes or in
## the file of `build --exe`. Marks in std/ and in fetched packages are their author's to fix, so what of them has no
## C is only in the `aot` trace.

import Emit from "../aot/emit"
import Marks from "../aot/marks"
import Front from "../analysis/front"
import Diag from "../diagnostics/diagnostic"
import Problems from "../diagnostics/problem"
import BytecodeCache from "../io/bytecode_cache"
import CacheFiles from "../io/cache_files"
import NativeBuild from "../io/native_build"
import SaveFile from "../io/save_file"
import Ir from "../lower/ir"
import Env from "../modules/link_env"
import Failure from "../modules/link_failure"
import PackageCache from "../packages/package_cache"
import {PRELUDE_PREFIX} from "../syntax/prelude_name"

## The machine code of the marked functions for a file that `build --exe` writes, empty without one, and what the user
## is told about the functions that it leaves out.
struct Image
  bytes: Bytes
  warnings: List[Problems.Problem]
end

## What `program`, whose .agcb file is `bytecode`, has of kernels, as `settings.aot` says. A program without marks is
## told apart first, and nothing else is done for it.
def build(front: Front.Checked, program: Ir.Program, bytecode: Bytes, settings: Env.Settings) -> BytecodeCache.Kernels
  marks = Marks.of(front.checked)
  return BytecodeCache.Kernels.Unmarked if marks.marked.empty?

  case settings.aot
    Env.Aot.Off -> BytecodeCache.Kernels.Unbuilt
    Env.Aot.Denied(_) -> not_built(program, marked(program, marks), program.sources[0].file, settings)
    Env.Aot.Build(warned, summed, memo) ->
      output = Emit.emit(program, marks, bytecode)
      made(program, output, marked(program, marks), settings, warned, summed, memo)
  end
end

## What a program with the functions `marked` has of kernels when no C is built, with the notice of a deny flag about
## `file`.
def not_built(
  program: Ir.Program,
  marked: List[Ir.Function],
  file: String,
  settings: Env.Settings,
) -> BytecodeCache.Kernels
  case settings.aot
    Env.Aot.Denied(warned) ->
      trace("denied")
      if own(program, marked).size > 0
        message = "native code is denied, so the functions marked @Native(pure) run as bytecode"
        warned.call(about(file, "AOT-DENIED", message))
      end

      BytecodeCache.Kernels.Unbuilt

    _ -> BytecodeCache.Kernels.Unbuilt
  end
end

## The image of `program`, whose .agcb file is `bytecode`. `off` says --aot=off, and `deny` has the --deny-* flags that
## the file fixes, with which it could run no native code.
def image(
  front: Front.Checked,
  program: Ir.Program,
  bytecode: Bytes,
  off: Bool,
  deny: List[String],
  settings: Env.Settings,
) -> Image
  empty = Image(bytes: "".bytes, warnings: [])
  marks = Marks.of(front.checked)
  return empty if off or marks.marked.empty?

  told = own(program, marked(program, marks)).size > 0
  if !deny.empty?
    return empty if !told

    return empty.with(warnings: [left_out(program, "#{deny[0]} refuses native code")])
  end

  output = Emit.emit(program, marks, bytecode)
  warnings = refusals(program, output)
  return empty.with(warnings: warnings) if output.c == ""

  os = settings.env.os
  library = NativeBuild.kernels(output.c, os, PackageCache.root(settings.env), ATS.new(), true) do |path: String|
    trace("built #{path}")
  end

  why = ""
  case library
    ok(path) ->
      trace("library #{path}")
      case FrontEnd.kernel_image(path)
        ok(bytes) -> return Image(bytes: bytes, warnings: warnings)
        error(reason) -> why = "the library that the C compiler made cannot go in a file: #{reason}"
      end

    error(reason) ->
      why = first_line("#{reason}")
      if "#{reason}".include?(NativeBuild.ABOVE_OLDEST)
        words = CacheFiles.compiler_words(os).join(" ")
        why = "CC (#{words}) asks for processor features that not every computer of this kind has"
      end
  end

  # As for a run: the lack of a compiler is not said for the marks of others.
  if told or CacheFiles.compiler_path(os) != ""
    warnings = warnings.push(left_out(program, why))
  end

  empty.with(warnings: warnings)
end

## The warning that a built file has no machine code for `program`, and why.
def left_out(program: Ir.Program, why: String) -> Problems.Problem
  message = "the functions marked @Native(pure) run as bytecode in the built file: #{why}"
  about(program.sources[0].file, "BUILD-AOT", message)
end

## The functions of `program` that are marked.
def marked(program: Ir.Program, marks: Marks.Marks) -> List[Ir.Function]
  program.functions.select do |function: Ir.Function| marks.marked.include?(function.name) end
end

## Those of `marked` that are the user's to fix, not of std/ or of a fetched package. Only they are worth a notice.
def own(program: Ir.Program, marked: List[Ir.Function]) -> List[Ir.Function]
  marked.select do |function: Ir.Function| !library_source?(program.sources[function.file].name) end
end

## Puts the library of kernels beside the .agcb file `bytecode`, where `agentica run` looks for it (vm/launch.c), in
## place of one of an earlier compile: the file of a link's target. With no library, the old one is only removed.
def place(library: String, bytecode: String, settings: Env.Settings) -> Result[Void]
  beside = "#{Path.real(bytecode).unwrap_or(bytecode)}.aot#{suffix(settings.env.os)}"
  CacheFiles.remove_file(beside)
  if library == ""
    old = File.lstat(beside, IO_TIMEOUT_MS)
    return error("cannot remove the library of an earlier compile") if old.ok? and old.unwrap!.kind == "file"

    return ok()
  end

  data = try settings.workspace.read_bytes.call(library)
  placed = SaveFile.replace(beside, data, false, IO_TIMEOUT_MS)
  return ok() if placed.ok?

  # Another `compile` to the same file put the same library there first.
  there = settings.workspace.read_bytes.call(beside)
  return ok() if there.ok? and there.unwrap! == data

  placed
end

private

IO_TIMEOUT_MS = 10_000

def made(
  program: Ir.Program,
  output: Emit.Output,
  marked: List[Ir.Function],
  settings: Env.Settings,
  warned: Fn[Problems.Problem, Void],
  summed: Optional[String],
  memo: ATS[String, String],
) -> BytecodeCache.Kernels
  for problem in refusals(program, output)
    warned.call(problem)
  end

  told = own(program, marked).size > 0
  compiled = marked.size - output.refused.size - output.idle.size
  kernels = BytecodeCache.Kernels.Missing
  if output.c != ""
    cache = PackageCache.root(settings.env)
    built = NativeBuild.kernels(output.c, settings.env.os, cache, memo, false) do |path: String|
      trace("built #{path}")
    end

    case built
      ok(path) ->
        trace("library #{path}")
        kernels = BytecodeCache.Kernels.Library(path)

      error(reason) ->
        compiled = 0
        # Only the lack of any compiler is kept: its appearance changes the `compiler` line of the entry. A compiler
        # that fails costs a build at each start, so that is said also for marks that are not the user's.
        failed = CacheFiles.compiler_path(settings.env.os) != ""
        if failed
          kernels = BytecodeCache.Kernels.Failed
        end

        unbuilt(program.sources[0].file, "#{reason}", told or failed, warned)
    end
  end

  trace("marked=#{marked.size} compiled=#{compiled} idle=#{output.idle.size} refused=#{output.refused.size}")
  if summed.some? and told
    name = summed.unwrap!
    if name != ""
      name = "#{name}: "
    end

    count = "native: #{name}#{compiled} of #{marked.size} marked functions compiled"
    if output.idle.size > 0
      count = "#{count} (#{output.idle.size} with no loop or recursion, where C would gain nothing)"
    end

    IO.warn(count)
  end

  kernels
end

# The notices about the marked functions that do not fit. The trace also has those of others and the idle ones.
def refusals(program: Ir.Program, output: Emit.Output) -> List[Problems.Problem]
  found: List[Problems.Problem] = []
  for refusal in output.refused
    source = program.sources[refusal.file]
    trace("refused #{source.name}:#{refusal.span.start.line} #{refusal.root}")
    next if library_source?(source.name)

    message = "not compiled to C: #{refusal.name} #{refusal.reason}"
    found = found.push(Problems.problem(source.file, "", "AOT-UNSUPPORTED", message, refusal.span, Diag.Help.NoHelp))
  end

  for index in output.idle
    trace("idle #{program.functions[index].name}: no loop or recursion, so C would gain nothing")
  end

  found
end

# One notice, when `told`, of why there is no library.
def unbuilt(file: String, reason: String, told: Bool, warned: Fn[Problems.Problem, Void]) -> Void
  why = first_line(reason)
  return if !told

  warned.call(about(file, "AOT-UNBUILT", "the functions marked @Native(pure) run as bytecode: #{why}"))
end

# The first line of why there is no library; the trace has the rest, what the compiler said.
def first_line(reason: String) -> String
  lines = reason.split("\n")
  for line in lines
    trace("unbuilt #{line}")
  end

  why = lines[0]
  return why if lines.size == 1

  if why.end_with?(":")
    why = why.slice(0, why.length - 1)
  end

  "#{why} (AGENTICA_VM_TRACE=aot shows what it said)"
end

# A problem of the program as a whole, with no line.
def about(file: String, code: String, message: String) -> Problems.Problem
  Front.link_problem(Failure.unpack_failure(Failure.fail_file(file, code, message, Diag.Help.NoHelp)))
end

# Whether a source, by the name the program has for it, is one of std/ or of a fetched package: the rule of
# `--coverage` (vm/loader.c, library_source).
def library_source?(name: String) -> Bool
  return true if name.start_with?("std/") or name.start_with?(PRELUDE_PREFIX)
  return false if !name.start_with?("pkg/")

  label = name.split("/")[1]
  !label.end_with?("@path") and !label.end_with?("@workspace")
end

# A line of the `aot` trace of the VM, which this program writes itself: to AGENTICA_VM_TRACE_FILE, else to stderr.
def trace(line: String) -> Void
  names = System.env("AGENTICA_VM_TRACE").unwrap_or("").split(",")
  return if !names.include?("aot") and !names.include?("all")

  text = "agc-trace aot #{line}"
  path = System.env("AGENTICA_VM_TRACE_FILE").unwrap_or("")
  return IO.warn(text) if path == ""

  out = File.open(path.replace("{pid}", System.pid().to_s), "append", IO_TIMEOUT_MS)
  return if !out.ok?

  _ = SaveFile.write_all(out.unwrap!, "#{text}\n".bytes, IO_TIMEOUT_MS)
  _ = File.close(out.unwrap!, IO_TIMEOUT_MS)
end

# The end of the name of a library on the system `os`.
def suffix(os: String) -> String
  return ".dll" if os == "windows"
  return ".dylib" if os == "macos"

  ".so"
end
