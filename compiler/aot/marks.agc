## Which functions the `@Native` marks of a checked program mean, and the parameters of every function, since a marked
## function may call one without a mark. The lowered program has neither.

import Checker from "../check/checker"
import NativeMarks from "../check/native_marks"
import Linker from "../modules/linker"
import Ast from "../syntax/ast"
import Types from "../syntax/types"

## A parameter as declared. The type is Unknown where the checker recorded none.
struct Param
  name: String
  type: Types.Type
end

## The linked names of the marked functions, and the parameters of the functions with a body by linked name: none when
## nothing is marked.
struct Marks
  marked: Set[String]
  params: Map[String, List[Param]]
end

def of(checked: Checker.Checked) -> Marks
  # A module block is a module of its own, and the mark is only in that of its file.
  whole_files: Set[String] = Set.new([])
  for module in checked.program
    if module.parsed.file_mark.some?
      whole_files = whole_files.add(Linker.home_key(module))
    end
  end

  marked: Set[String] = Set.new([])
  for module in checked.program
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

  return Marks(marked: marked, params: {}) if marked.empty?

  Marks(marked: marked, params: params_of(checked))
end

private

def params_of(checked: Checker.Checked) -> Map[String, List[Param]]
  found: Map[String, List[Param]] = {}
  for module in checked.program
    for decl in module.declarations
      case decl
        Ast.Decl.Function(node) ->
          next if node.native.some? or node.host.some?

          found = found.put(node.name, node.params.map do |param| typed(checked, param) end)
        _ -> next
      end
    end
  end

  found
end

def typed(checked: Checker.Checked, param: Ast.Param) -> Param
  types = checked.bound.get(param.id, [])
  return Param(name: param.name, type: Types.Type.Unknown) if types.empty?

  Param(name: param.name, type: types[0])
end
