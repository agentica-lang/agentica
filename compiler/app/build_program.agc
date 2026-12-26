## What a program must be to travel in one file (`agentica build --exe`, cli_build.agc): what it may not use, what
## works only on some machines, and how the file names its sources.

import Diag from "../diagnostics/diagnostic"
import Problems from "../diagnostics/problem"
import Ir from "../lower/ir"
import Declarations from "../modules/declarations"
import Paths from "../modules/import_path"
import Env from "../modules/link_env"
import Failure from "../modules/link_failure"
import Linker from "../modules/linker"
import Resolve from "../modules/resolve_import"
import Workspace from "../modules/workspace"
import PackageHash from "../packages/package_hash"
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

## The settings that link the program: a native library that the manifest builds or downloads is refused, and nothing
## is compiled or read from the package cache.
def settings(settings: Env.Settings) -> Env.Settings
  settings.with(
    workspace: settings.workspace.with(
      native_build: ->(request) { Workspace.Built.Failed(no_library(request.library, request.file, request.key)) },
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

## The program as the file names it: a library of the machine (`pkg/NAME` outside the project) by its import path, not
## by the path from the program to it.
def portable(program: Ir.Program, root_dir: String, settings: Env.Settings) -> Ir.Program
  # The first folder is the one of the project.
  roots = Resolve.search_roots(settings, root_dir)
    .unwrap_or([""])
    .drop(1)
    .map do |root: String| settings.workspace.real_path.call(root).unwrap_or(root) end

  program.with(sources: program.sources.map { |source: Ir.SourceFile| named(source, roots) })
end

## What `linked`, lowered to `program`, needs and warns about, or its first problem as a file with the flags `deny`.
def review(linked: Linker.Linked, program: Ir.Program, deny: List[String]) -> Reviewed
  uses = extern_uses(linked).concat(call_uses(program))
  watched = Set.new(linked.modules.flat_map { |module: Linker.LinkedModule| module.watched }.map(&PackageHash.fold))
  for use in uses
    next if use.builtin == OWN_PATH

    if watched.include?(PackageHash.fold(use.library))
      return Reviewed.Refused(at_use("BUILD-NATIVE", carried(Paths.last_part(use.library)), use, NATIVE_HELP))
    elsif !deny.empty?
      message = "the program uses native code, which #{deny[0]} refuses, so it could not start"
      return Reviewed.Refused(at_use("BUILD-NATIVE-DENIED", message, use, "build it without #{deny[0]}"))
    end
  end

  Reviewed.Passed(needs(uses))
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
NATIVE_HELP = "run this program with agentica; a built file holds no native library yet"

# A use of native code, with the library that it names or "", or a call of OWN_PATH.
struct Use
  builtin: String
  library: String
  file: String
  span: Source.Span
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

def call_uses(program: Ir.Program) -> List[Use]
  found: List[Use] = []
  for function in program.functions
    for at in 0...function.body.size
      instr = function.body[at]
      next if instr.op != "call-builtin" or !relevant?(instr.name)

      library = ""
      if LOADS.include?(instr.name)
        library = loaded_library(function.body, at)
      end

      file = program.sources[instr.file].file
      # The std/ module that asks for its own path is refused at its import.
      if instr.name != OWN_PATH or !file.start_with?(STD)
        found = found.push(Use(builtin: instr.name, library: library, file: file, span: instr.spans[0]))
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

def needs(uses: List[Use]) -> Review
  libraries: List[String] = []
  warnings: List[Problems.Problem] = []
  for use in uses
    next if use.library == "" or libraries.include?(use.library)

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

def named(source: Ir.SourceFile, roots: List[String]) -> Ir.SourceFile
  for root in roots
    if source.name.start_with?("../") and source.file.start_with?("#{root}/")
      return source.with(name: "pkg#{source.file.slice(root.length, source.file.length - root.length)}")
    end
  end

  source
end
