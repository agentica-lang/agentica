## What a program must be to travel in one file (`agentica build --exe`, cli_build.agc): what it may not use, what
## works only on some machines, and how the file names its sources.

import Marks from "../aot/marks"
import Checker from "../check/checker"
import Diag from "../diagnostics/diagnostic"
import Problems from "../diagnostics/problem"
import Ir from "../lower/ir"
import Declarations from "../modules/declarations"
import Paths from "../modules/import_path"
import Env from "../modules/link_env"
import Failure from "../modules/link_failure"
import Linker from "../modules/linker"
import Workspace from "../modules/workspace"
import Ast from "../syntax/ast"
import Source from "../syntax/source"

## What a program that can be built needs from the machine that runs it: the libraries of the system it opens, and the
## warnings about it.
struct Review
  libraries: List[String]
  warnings: List[Problems.Problem]
end

enum Reviewed
  Passed(Review)
  Refused(Problems.Problem)
end

## The settings that link the program: a native library that the manifest builds or downloads is refused, but an
## optional one is left out, and nothing is compiled or read from the package cache.
def settings(settings: Env.Settings) -> Env.Settings
  settings.with(
    workspace: settings.workspace.with(
      native_build: &unbuilt,
      native_artifact: ->(request) { error(no_library(request.library, request.file, request.key)) },
    ),
  )
end

## The first import that a program in one file cannot use, if any.
def import_problem(linked: Linker.Linked) -> Optional[Problems.Problem]
  for module in linked.modules
    next if module.key.start_with?(STD)

    for decl in Declarations.imports_of(module.parsed.declarations)
      if NEEDS_AGENTICA.has_key?(decl.path)
        help = "run this program with agentica, or remove the import"
        use = Use(builtin: "", library: "", file: module.file, span: decl.span)
        return some(at_use("BUILD-CODE", NEEDS_AGENTICA[decl.path], use, help))
      end
    end
  end

  none
end

## The program as the file names it: a source outside the folder of the program by the import that names it, not by the
## path to it, which may follow links and hold folders of this machine.
def portable(program: Ir.Program, linked: Linker.Linked) -> Ir.Program
  names = outside_names(linked.modules)
  program.with(
    sources: program.sources.map { |source: Ir.SourceFile| source.with(name: names.get(source.file, source.name)) },
  )
end

## The program with a space for each character of its source texts, line breaks apart: the lines and columns of the
## spans stay valid, which the loader checks.
def without_source(program: Ir.Program) -> Ir.Program
  program.with(sources: program.sources.map { |source: Ir.SourceFile| source.with(text: blank(source.text)) })
end

## The notice of a program with marked functions, at the first one: a built file carries bytecode alone.
def uncompiled(checked: Checker.Checked, program: Ir.Program) -> List[Problems.Problem]
  marks = Marks.of(checked)
  marked = program.functions.select do |function: Ir.Function| marks.marked.include?(function.name) end
  return [] if marked.empty?

  message = "a built file carries only bytecode, so the functions marked @Native(pure) are not compiled"
  file = program.sources[marked[0].file].file
  [Problems.problem(file, "", "BUILD-AOT", message, marked[0].span, Diag.Help.NoHelp)]
end

## What `linked`, lowered to `program`, needs and warns about, or its first problem as a file with the flags `deny`.
def review(linked: Linker.Linked, program: Ir.Program, deny: List[String]) -> Reviewed
  hosts = Set.new(linked.modules.filter { |module| module.host }.map { |module| module.block })
  uses = extern_uses(linked).concat(call_uses(program, hosts))
  files = Set.new(linked.modules.flat_map { |module: Linker.LinkedModule| module.native_files })
  for use in uses
    next if use.builtin == OWN_PATH

    if use.host
      message = "#{use.builtin} is a function of a host module, which only a host program gives"
      return Reviewed.Refused(at_use("BUILD-HOST", message, use, "run this program in its host, or remove the call"))
    elsif files.include?(use.library)
      return Reviewed.Refused(at_use("BUILD-NATIVE", carried(Paths.last_part(use.library)), use, NATIVE_HELP))
    elsif !deny.empty?
      message = "the program uses native code, which #{deny[0]} refuses, so it could not start"
      return Reviewed.Refused(at_use("BUILD-NATIVE-DENIED", message, use, "build it without #{deny[0]}"))
    end
  end

  Reviewed.Passed(needs(uses, linked.modules))
end

private

STD = "std/"
# The modules that work only under `agentica`, and why.
NEEDS_AGENTICA = {
  "std/code": "std/code starts agentica again, which a built program cannot do",
  "std/bdd": "std/bdd runs only under agentica test",
}
OWN_PATH = "System.executable"
# The builtins whose first argument is a library, always a literal (CHECK-NATIVE-LOAD).
LOADS = ["Native.load", "Native.load_declared", "Native.function?"]
# The calls that lowering writes for an extern function, which extern_uses gives.
EXTERN_CALLS = ["Native.call", "Native.call_main"]
# `/left-out-of-the-build/NAME/` stands for an optional module that the file does not have. It names nothing of this
# machine, and the VM opens no library by a path that ends in `/`.
LEFT_OUT = "/left-out-of-the-build/"
NATIVE_HELP = "run this program with agentica; a built file holds no native library yet"

# A use of native code, with the library that it names or "", or a call of OWN_PATH or of a host module.
struct Use
  builtin: String
  library: String
  file: String
  span: Source.Span
  host: Bool = false
end

def unbuilt(request: Workspace.BuildRequest) -> Workspace.Built
  return Workspace.Built.Library("#{LEFT_OUT}#{request.library}/") if request.optional

  Workspace.Built.Failed(no_library(request.library, request.file, request.key))
end

def no_library(library: String, file: String, key: String) -> String
  Failure.fail_key(file, key, "BUILD-NATIVE", carried(library), Failure.hint(NATIVE_HELP))
end

def carried(library: String) -> String
  "the native library #{library} is a file of its own, which a built program cannot carry"
end

def at_use(code: String, message: String, use: Use, help: String) -> Problems.Problem
  Problems.problem(use.file, "", code, message, use.span, Diag.Help.Hint(help))
end

def extern_uses(linked: Linker.Linked) -> List[Use]
  found: List[Use] = []
  for module in linked.modules
    for decl in module.declarations
      case decl
        Ast.Decl.Function(node) if node.native.some? ->
          library = node.native.unwrap!.library
          found = found.push(Use(builtin: "", library: library, file: module.file, span: node.span))
        _ -> next
      end
    end
  end

  found
end

def call_uses(program: Ir.Program, hosts: Set[String]) -> List[Use]
  found: List[Use] = []
  for function in program.functions
    for at in 0...function.body.size
      instr = function.body[at]
      next if instr.op != "call-builtin"

      host = hosts.include?(instr.name.split(".")[0])
      next if !host and !relevant?(instr.name)

      library = ""
      if LOADS.include?(instr.name)
        library = loaded_library(function.body, at)
      end

      file = program.sources[instr.file].file
      # The std/ module that asks for its own path is refused at its import.
      if instr.name != OWN_PATH or !file.start_with?(STD)
        found = found.push(Use(builtin: instr.name, library: library, file: file, span: instr.spans[0], host: host))
      end
    end
  end

  found
end

def relevant?(name: String) -> Bool
  name == OWN_PATH or (name.start_with?("Native.") and !EXTERN_CALLS.include?(name))
end

# The library of the call at `at` of `body`: the text put last in the register of its first argument.
def loaded_library(body: List[Ir.Instr], at: Int) -> String
  register = body[at].args[0]
  for back in 1..at
    instr = body[at - back]
    if instr.op == "const" and instr.args[0] == register
      return case instr.imm
        Ir.Imm.Text(library) -> library
        _ -> ""
      end
    end
  end

  ""
end

def needs(uses: List[Use], modules: List[Linker.LinkedModule]) -> Review
  packages: Map[String, String] = {}
  for module in modules
    packages = packages.put(module.file, module.package)
  end

  left: List[String] = []
  libraries: List[String] = []
  warnings: List[Problems.Problem] = []
  for use in uses
    next if use.library == "" or libraries.include?(use.library)

    if use.library.start_with?(LEFT_OUT)
      package = packages.get(use.file, "")
      next if left.include?("#{package}#{use.library}")

      left = left.push("#{package}#{use.library}")
      warnings = warnings.push(left_out(use, package))
      next
    end

    libraries = libraries.push(use.library)
    message = "the program needs the library #{use.library} on each machine that runs it"
    help = "a built file does not hold the libraries of the system"
    warnings = warnings.push(at_use("BUILD-SYSTEM-LIBRARY", message, use, help))
  end

  case uses.find { |use: Use| use.builtin == OWN_PATH }
    ok(use) ->
      message = "System.executable() gives the built program itself, not agentica"
      warnings = warnings.push(at_use("BUILD-SELF", message, use, "to run agentica, start it by its name"))
    error(_) -> warnings = warnings
  end

  Review(libraries: libraries, warnings: warnings)
end

def blank(text: String) -> String = text.split("\n").map(&blank_line).join("\n")

def blank_line(line: String) -> String
  return "#{" " * (line.length - 1)}\r" if line.end_with?("\r")

  " " * line.length
end

def left_out(use: Use, package: String) -> Problems.Problem
  owner = "the program"
  if package != ""
    owner = "the package #{package}"
  end

  library = use.library.slice(LEFT_OUT.length, use.library.length - LEFT_OUT.length - 1)
  message = "#{owner} runs without its optional native module #{library}, which a built file does not hold"
  at_use("BUILD-OPTIONAL-NATIVE", message, use, "the built program takes the way for when Native.load gives an error")
end

# The name of each file outside the folder of the program, by its key. The first import of a file comes before the
# file, so an importer has its own name by then.
def outside_names(modules: List[Linker.LinkedModule]) -> Map[String, String]
  outside = Set.new(modules.filter { |module| module.name.start_with?("../") }.map { |module| module.key })
  names: Map[String, String] = {}
  for module in modules
    decls = Declarations.imports_of(module.parsed.declarations)
    for at in 0...decls.size.clamp(0, module.imports.size)
      key = module.imports[at]
      if outside.include?(key) and !names.has_key?(key)
        names = names.put(key, imported_name(names.get(module.key, module.name), "#{decls[at].path}.agc"))
      end
    end
  end

  names
end

# The name of the file that the file `importer` imports as `path`.
def imported_name(importer: String, path: String) -> String
  return path if path.start_with?("pkg/")

  kept: List[String] = []
  for part in "#{importer}/../#{path}".split("/")
    if part == ".." and !kept.empty? and kept.last != ".."
      kept = kept.take(kept.size - 1)
    elsif part != "." and part != ""
      kept = kept.push(part)
    end
  end

  name = kept.join("/")
  return "./#{name}" if name.start_with?(STD)

  name
end
