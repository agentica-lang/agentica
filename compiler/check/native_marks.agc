## The `@Native` marks of the program (docs/grammar/06-semantics.md, "Compiled code"): `@Native(pure)` above a def and
## `@Native(pure, file)` as the first lines of a file, which the parser gives as Program.file_mark. A mark changes
## nothing else, so the checker only refuses one that says nothing. CHECK-NATIVE-MARK is for words that are not the
## mark's, a mark on `main`, on a template with a comptime form of its own or on a function of a derivation, and a file
## mark in a file with no function to mark; CHECK-DUPLICATE-ATTRIBUTE for a second mark of a function, a function of a
## marked file included. A struct takes none (derivations.agc), and a test function of a test file none
## (modules/test_main.agc).

import Linker from "../modules/linker"
import Ast from "../syntax/ast"
import Source from "../syntax/source"
import T from "../syntax/types"
import Derivations from "derivations"
import State from "check_state"
import Templates from "comptime_templates"

## The first mark that says nothing. The modules of `clean` passed before.
def check(cx: State.Cx, st: State.St, modules: List[Linker.LinkedModule], clean: Set[String]) -> Result[Bool]
  marked = Set.new(
    modules.select { |module: Linker.LinkedModule| module.parsed.file_mark.some? }
      .map { |module: Linker.LinkedModule| module.file },
  )

  for module in modules
    next if clean.include?(module.key)

    here = State.within(cx, module.file, module.prefix)
    case module.parsed.file_mark
      some(mark) -> try check_file(here, st, mark, module.parsed.declarations)
      none -> here = here
    end

    for decl in module.declarations
      case decl
        Ast.Decl.Function(node) -> try check_function(here, st, node, marked.include?(module.file))
        _ -> next
      end
    end
  end

  ok(true)
end

## Whether a mark means the function: its own, or that of its file (`file_marked`), which means every function with a
## body but `main` and the derivations.
def marked?(node: Ast.FunctionDecl, file_marked: Bool) -> Bool
  return covered?(node) if file_marked

  node.attributes.any? do |attribute: Ast.Attribute| attribute.name == Ast.NATIVE_MARK end
end

private

PURE = "pure"

SHAPE_HELP = "write @Native(pure) above a def, or @Native(pure, file) as the first lines of a file"

def check_file(cx: State.Cx, st: State.St, mark: Ast.Attribute, declarations: List[Ast.Decl]) -> Result[Bool]
  try check_words(cx, st, mark, [PURE, "file"])
  return ok(true) if markable?(declarations)

  message = "the mark of the file marks no function"
  help = "remove it, or add a function other than main"
  error(refusal(cx, st, message, mark.name_span, help))
end

# Whether a declaration of the file, or of one of its module blocks, is a function that the mark of the file can mean:
# one with a body, not main and not a derivation.
def markable?(declarations: List[Ast.Decl]) -> Bool
  declarations.any? do |decl: Ast.Decl|
    case decl
      Ast.Decl.Export(node) -> markable?([node.declaration])
      Ast.Decl.Module(node) -> markable?(node.declarations)
      Ast.Decl.Function(node) -> covered?(node)
      _ -> false
    end
  end
end

def covered?(node: Ast.FunctionDecl) -> Bool
  return false if node.native.some? or node.host.some?

  T.display_name(node.name) != "main" and !Derivations.derivation?(node)
end

def check_function(cx: State.Cx, st: State.St, node: Ast.FunctionDecl, file_marked: Bool) -> Result[Bool]
  marks = node.attributes.filter do |attribute: Ast.Attribute| attribute.name == Ast.NATIVE_MARK end
  return ok(true) if marks.empty?

  name = T.display_name(node.name)
  if file_marked or marks.size > 1
    mark = marks[marks.size - 1]
    message = "a second @Native on #{name}: the mark of its file covers it"
    if !file_marked
      message = "a second @Native on #{name}"
    end

    return error(State.fail_help(cx, st, "CHECK-DUPLICATE-ATTRIBUTE", message, mark.name_span, "remove this one"))
  end

  mark = marks[0]
  try check_words(cx, st, mark, [PURE])
  if name == "main"
    help = "move the work into a function and mark that"
    return error(refusal(cx, st, "main runs as bytecode, so it takes no @Native mark", mark.name_span, help))
  end

  # A template only for what it calls takes a mark: a change in another file could make it one.
  template = cx.templates.has_key?(node.name) and Templates.own_forms?(node, reads: false)
  return ok(true) if !template and !Derivations.derivation?(node)

  message = "#{name} is a template, which never runs as written, so it takes no @Native mark"
  error(refusal(cx, st, message, mark.name_span, "mark a function that calls it"))
end

# The words of a mark are `expected`, each once and in that order.
def check_words(cx: State.Cx, st: State.St, mark: Ast.Attribute, expected: List[String]) -> Result[Bool]
  seen: Set[String] = Set.new([])
  for index in 0...mark.args.size
    arg = mark.args[index]
    if seen.include?(arg.name)
      message = "#{arg.name} is written twice"
      return error(State.fail_help(cx, st, "CHECK-DUPLICATE-ATTRIBUTE", message, arg.span, "remove this one"))
    elsif index >= expected.size or arg.name != expected[index]
      message = "@Native takes (#{expected.join(", ")}) here, found #{arg.name}"
      return error(refusal(cx, st, message, arg.span, SHAPE_HELP))
    end

    seen = seen.add(arg.name)
  end

  ok(true)
end

def refusal(cx: State.Cx, st: State.St, message: String, span: Source.Span, help: String) -> String
  State.fail_help(cx, st, "CHECK-NATIVE-MARK", message, span, help)
end
