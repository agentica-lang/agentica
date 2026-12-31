## Which functions the `@Native` marks of a checked program mean, and which signatures can have C, since a marked
## function may call one without a mark. The lowered program has neither.

import Entry from "../bytecode/module_entry"
import Checker from "../check/checker"
import NativeMarks from "../check/native_marks"
import Linker from "../modules/linker"
import Ast from "../syntax/ast"
import Types from "../syntax/types"

## The linked names of the marked functions, and by linked name why the parameters or the result of each function with
## a body keep it out of C, `none` when they do not: the end of a sentence that starts with the name. unfit is empty
## when nothing is marked.
struct Marks
  marked: Set[String]
  unfit: Map[String, Optional[String]]
end

## The linked names of the functions that the marks of `modules` mean.
def names(modules: List[Linker.LinkedModule]) -> Set[String]
  # A module block is a module of its own, and the mark is only in that of its file.
  whole_files: Set[String] = Set.new([])
  for module in modules
    if module.parsed.file_mark.some?
      whole_files = whole_files.add(Linker.home_key(module))
    end
  end

  marked: Set[String] = Set.new([])
  for module in modules
    whole = whole_files.include?(Linker.home_key(module))
    for decl in module.declarations
      case decl
        Ast.Decl.Function(node) ->
          if NativeMarks.marked?(module, node, whole)
            marked = marked.add(node.name)
          end

        _ -> next
      end
    end
  end

  marked
end

## `kept` has the functions of the modules that came from an entry, by linked name: the stub of a module lacks those
## that are private.
def of(checked: Checker.Checked, kept: List[Entry.Signature] = []) -> Marks
  marked = names(checked.program)
  for signature in kept
    if signature.marked
      marked = marked.add(signature.name)
    end
  end

  return Marks(marked: marked, unfit: {}) if marked.empty?

  unfit: Map[String, Optional[String]] = {}
  for module in checked.program
    for node in with_body(module)
      unfit = unfit.put(node.name, reason(checked, node))
    end
  end

  for signature in kept
    unfit = unfit.put(signature.name, signature.unfit)
  end

  Marks(marked: marked, unfit: unfit)
end

## The functions of a module with a body, for its entry. stable has their names there.
def signatures(
  checked: Checker.Checked,
  module: Linker.LinkedModule,
  stable: Map[String, String],
) -> List[Entry.Signature]
  marked = names([module])
  with_body(module).map do |node: Ast.FunctionDecl|
    Entry.Signature(name: stable[node.name], marked: marked.include?(node.name), unfit: reason(checked, node))
  end
end

private

NUMBERS = Set.new(["Int", "Float"])

SCALARS = Set.new(["Int", "Float", "Bool"])

TAKEN = "an Int, a Float, a Bool, a List[Int], a List[Float] or a Bytes"

def with_body(module: Linker.LinkedModule) -> List[Ast.FunctionDecl]
  found: List[Ast.FunctionDecl] = []
  for decl in module.declarations
    case decl
      Ast.Decl.Function(node) ->
        next if node.native.some? or node.host.some?

        found = found.push(node)
      _ -> next
    end
  end

  found
end

def reason(checked: Checker.Checked, node: Ast.FunctionDecl) -> Optional[String]
  for param in node.params
    return some("has a parameter that is not #{TAKEN}: #{param.name}") if !taken?(bound(checked, param.id))
  end

  # The VM takes a number, a Bool or nothing back.
  result = Types.tag(bound(checked, node.result.id))
  return some("returns a List") if result == "List"
  return some("returns a Bytes") if result == "Bytes"

  none
end

def taken?(type: Types.Type) -> Bool
  case type
    Types.Type.List(item) -> NUMBERS.include?(Types.tag(item))
    Types.Type.Bytes -> true
    _ -> SCALARS.include?(Types.tag(type))
  end
end

# The type of a parameter or a result, Unknown where the checker recorded none.
def bound(checked: Checker.Checked, id: Int) -> Types.Type = checked.bound.get(id, [Types.Type.Unknown])[0]
