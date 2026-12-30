## Which functions the `@Native` marks of a checked program mean, and the parameters of every function, since a marked
## function may call one without a mark. The lowered program has neither.

import Checker from "../check/checker"
import NativeMarks from "../check/native_marks"
import Linker from "../modules/linker"
import Ast from "../syntax/ast"
import Types from "../syntax/types"

## A parameter as declared.
struct Param
  name: String
  type: Types.Type
end

## The linked names of the marked functions, and the parameters and results of the functions with a body by linked
## name: none when nothing is marked.
struct Marks
  marked: Set[String]
  params: Map[String, List[Param]]
  results: Map[String, Types.Type]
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

def of(checked: Checker.Checked) -> Marks
  marked = names(checked.program)
  return Marks(marked: marked, params: {}, results: {}) if marked.empty?

  params: Map[String, List[Param]] = {}
  results: Map[String, Types.Type] = {}
  for node in with_body(checked)
    own = node.params.map do |param| Param(name: param.name, type: bound(checked, param.id)) end
    params = params.put(node.name, own)
    results = results.put(node.name, bound(checked, node.result.id))
  end

  Marks(marked: marked, params: params, results: results)
end

private

def with_body(checked: Checker.Checked) -> List[Ast.FunctionDecl]
  found: List[Ast.FunctionDecl] = []
  for module in checked.program
    for decl in module.declarations
      case decl
        Ast.Decl.Function(node) ->
          next if node.native.some? or node.host.some?

          found = found.push(node)
        _ -> next
      end
    end
  end

  found
end

# The type of a parameter or a result, Unknown where the checker recorded none.
def bound(checked: Checker.Checked, id: Int) -> Types.Type = checked.bound.get(id, [Types.Type.Unknown])[0]
