## Which modules of a program could keep what they give to it (Lowering.Part) for a later compile, and why the others
## cannot: part of what they lower to depends on code that their own part does not name.

import Checker from "../check/checker"
import Derivations from "../check/derivations"
import Marks from "../check/native_marks"
import Linker from "../modules/linker"
import Ast from "../syntax/ast"
import Walk from "../syntax/ast_walk"
import Names from "lower_names"
import State from "lower_state"
import {NATIVE_LAYOUTS} from "lower_tables"

## Why each module of the linked program cannot be kept, by its key; one that can has no entry. parts are those of
## the modules, in the same order (Lowering.parts).
def refused(linked: Linker.Linked, checked: Checker.Checked, parts: List[State.Part]) -> Map[String, String]
  found: Map[String, String] = {}
  templates = Set.new(checked.templates.map do |name: String| Linker.prefix_of(name) end)
  copied = checked.instance_at.keys.concat(checked.built.keys)
  whole_files: Set[String] = Set.new([])
  for module in linked.modules
    if module.parsed.file_mark.some?
      whole_files = whole_files.add(Linker.home_key(module))
    end
  end

  marked: List[String] = []
  for at in 0...linked.modules.size
    module = linked.modules[at]
    home = Linker.home_key(module)
    if module.block != ""
      found = found.put(module.key, "a module block").put(home, "a module block")
    elsif templates.include?(module.prefix)
      found = found.put(module.key, "a template")
    elsif copied.any? do |id: Int| id >= module.first_id and id < module.next_id end
      found = found.put(module.key, "a call of a template")
    elsif parts[at].units.any?(&layout?)
      found = found.put(module.key, "the layout of a C struct")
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

          if Marks.marked?(module, node, whole_files.include?(home))
            marked = marked.push(node.name)
          end

        _ -> next
      end
    end
  end

  with_kernels(found, linked, parts, marked)
end

private

# A kernel is compiled to C with the functions it calls, from their final bytecode.
def with_kernels(
  refused: Map[String, String],
  linked: Linker.Linked,
  parts: List[State.Part],
  marked: List[String],
) -> Map[String, String]
  return refused if marked.empty?

  bodies: Map[String, State.Body] = {}
  owners: Map[String, String] = {}
  for part in parts
    for body in part.functions
      bodies = bodies.put(body.name, body)
      owners = owners.put(body.name, part.key)
    end
  end

  names = Names.of(linked.modules, []).stable
  found = refused
  pending = marked.map do |name: String| names[name] end
  seen: Set[String] = Set.new([])
  at = 0
  while at < pending.size
    name = pending[at]
    at += 1
    next if seen.include?(name) or !bodies.has_key?(name)

    seen = seen.add(name)
    found = found.put(owners[name], "a native kernel")
    pending = pending.concat(bodies[name].calls)
  end

  found
end

def layout?(unit: State.Unit) -> Bool
  [unit.function]
    .concat(unit.blocks.values)
    .any? do |named: State.Named|
      named.function.body.any? do |instr| instr.op == "call-builtin" and NATIVE_LAYOUTS.include?(instr.name) end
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
