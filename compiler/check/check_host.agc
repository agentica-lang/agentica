## Host module signature checks (#2241): parameter and return types of `host module` functions must be
## host-crossable, otherwise CHECK-HOST-TYPE at the type in the signature.

import Linker from "../modules/linker"
import Ast from "../syntax/ast"
import T from "../syntax/types"
import Natives from "check_native"
import State from "check_state"
import Types from "check_types"

## Checks every host module function in `modules` not in `clean`, returning the updated state or CHECK-HOST-TYPE.
def check_all(cx: State.Cx, st: State.St, modules: List[Linker.LinkedModule], clean: Set[String]) -> Result[State.St]
  written = Natives.written_types(modules)
  current = st
  for module in modules
    next if clean.include?(module.key)

    here = State.within(cx, module.file, module.prefix)
    for decl in module.declarations
      case decl
        Ast.Decl.Function(node) if node.host.some? -> current = try check_function(here, current, node, written)
        _ -> next
      end
    end
  end

  ok(current)
end

private

PLAIN = Set.new([
  "Int",
  "Float",
  "Float32",
  "UInt64",
  "Int8",
  "Int16",
  "Int32",
  "UInt8",
  "UInt16",
  "UInt32",
  "Bool",
  "String",
  "Bytes",
  "Void",
])

KEYS = Set.new(["Int", "String", "Bytes"])
WRAPPERS = Set.new(["List", "Optional", "Result"])

HOST_TYPE_HELP = (
  "a host module takes and returns Int, Float, Float32, Int8..32, UInt8..64, Bool, String, Bytes, Void as the " +
  "result, a List, Optional or Result of them, a Map with Int, String or Bytes keys, non-generic structs and enums " +
  "of those types, and host module resources"
)

def check_function(
  cx: State.Cx,
  st: State.St,
  node: Ast.FunctionDecl,
  written: Map[String, Natives.Written],
) -> Result[State.St]
  current = st
  for param in node.params
    current = try check_ref(cx, current, param.type, false, written)
  end

  check_ref(cx, current, node.result, true, written)
end

def check_ref(
  cx: State.Cx,
  st: State.St,
  ref: Ast.TypeRef,
  result: Bool,
  written: Map[String, Natives.Written],
) -> Result[State.St]
  type = try Types.resolve_type(cx, st, ref, result)
  current = State.record_type(st, ref.id, type)
  pending = [type]
  seen: Set[String] = Set.new([])
  at = 0
  while at < pending.size
    item = pending[at]
    at += 1
    tag = T.tag(item)
    next if PLAIN.include?(tag)

    if tag == "Opaque" and cx.host_resources.has_key?(T.name(item))
      next
    elsif WRAPPERS.include?(tag)
      pending = pending.push(T.item(item))
    elsif tag == "Map" and KEYS.include?(T.tag(T.key(item)))
      pending = pending.push(T.value(item))
    elsif Natives.user_type?(cx, item)
      name = T.name(item)
      next if seen.include?(name)

      seen = seen.add(name)
      declared = written[name]
      for field in declared.refs
        field_type = try Types.resolve_type(cx.with(file: declared.file), current, field, false)
        current = State.record_type(current, field.id, field_type)
        pending = pending.push(field_type)
      end
    else
      where = ""
      if item != type
        where = " (in #{T.to_text(type)})"
      end

      return error(
        State.fail_help(
          cx,
          current,
          "CHECK-HOST-TYPE",
          "#{T.to_text(item)} does not cross to a host module#{where}",
          ref.span,
          HOST_TYPE_HELP,
        ),
      )
    end
  end

  ok(current)
end
