## Which modules of a program could keep what they give to it (Lowering.Part) for a later compile, and why the others
## cannot: part of what they lower to depends on code that their own part does not name.

import Checker from "../check/checker"
import Derivations from "../check/derivations"
import Linker from "../modules/linker"
import Ast from "../syntax/ast"
import Walk from "../syntax/ast_walk"
import Ir from "ir"
import State from "lower_state"
import {NATIVE_LAYOUTS} from "lower_tables"

## Why each module of the linked program cannot be kept, by its key; one that can has no entry. The files of the
## prelude are lowered in each compile. parts are those of the modules, in the same order (Lowering.parts).
def refused(linked: Linker.Linked, checked: Checker.Checked, parts: List[State.Part]) -> Map[String, String]
  found: Map[String, String] = {}
  templates = Set.new(checked.templates.map do |name: String| Linker.prefix_of(name) end)
  files = Linker.by_first(Linker.id_ranges(linked, checked.types.size))
  copying: Set[Int] = Set.new([])
  for id in checked.instance_at.keys.concat(checked.built.keys)
    copying = copying.add(Linker.file_of(files, id))
  end

  # The place of a node that is in no file.
  copying = copying.delete(-1)

  for at in 0...linked.modules.size
    module = linked.modules[at]
    home = Linker.home_key(module)
    if module.block != ""
      found = found.put(module.key, "a module block").put(home, "a module block")
    elsif templates.include?(module.prefix)
      found = found.put(module.key, "a template")
    elsif copying.include?(Linker.file_of(files, module.first_id))
      found = found.put(module.key, "a call of a template")
    elsif parts[at].units.any? { |unit: Ir.Unit| calls?(unit, NATIVE_LAYOUTS) }
      found = found.put(module.key, "the layout of a C struct")
    elsif parts[at].units.any? { |unit: Ir.Unit| calls?(unit, LOADS) }
      found = found.put(module.key, "a native library by its path")
    elsif parts[at].constants.concat(parts[at].regexes).any?(&unlowered?)
      found = found.put(module.key, "a constant that does not lower")
    end

    for decl in module.declarations
      case decl
        Ast.Decl.Function(node) ->
          if node.native.some?
            found = found.put(module.key, "an extern function")
          elsif Derivations.derivation?(node)
            found = found.put(module.key, "a derivation")
          elsif comptime?(node)
            found = found.put(module.key, "a comptime form")
          end

        _ -> next
      end
    end
  end

  for module in checked.prelude
    found = found.put(module.key, "a file of the prelude")
  end

  found
end

private

# The builtins whose library is a name of the manifest (modules/rewrite.agc): the file that it is changes with the
# flags and the C compiler of a run, which the key of an entry does not have.
LOADS = Set.new(["Native.load", "Native.load_declared", "Native.function?"])

def unlowered?(constant: State.Constant) -> Bool = constant.literal.none? and constant.unit.none?

def calls?(unit: Ir.Unit, builtins: Set[String]) -> Bool
  [unit.function]
    .concat(unit.blocks.values)
    .any? do |named: Ir.Named|
      named.function.body.any? do |instr| instr.op == "call-builtin" and builtins.include?(instr.name) end
    end
end

def comptime?(function: Ast.FunctionDecl) -> Bool
  work = function.body.map do |stmt: Ast.Stmt| Walk.Node.Stmt(stmt) end
  at = 0
  while at < work.size
    case work[at]
      Walk.Node.Stmt(Ast.Stmt.For(node)) -> return true if node.compile_time
      Walk.Node.Stmt(Ast.Stmt.If(node)) -> return true if node.compile_time
      _ -> at = at
    end

    work = work.concat(Walk.children(work[at]))
    at += 1
  end

  false
end
