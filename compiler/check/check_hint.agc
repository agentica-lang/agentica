## What an expression needs from its context: whether it has a type of its own, and whether it holds a block.

import Ast from "../syntax/ast"
import AstWalk from "../syntax/ast_walk"
import T from "../syntax/types"
import Args from "check_args"
import Flow from "check_flow"
import State from "check_state"
import Derivations from "derivations"

## An argument that has no type of its own, so it waits for the others: an empty list or map, error(...), none, Set.new
## of an empty list, a variant of a generic enum with no payload, a list or map literal that holds one of those, the
## reference of a generic function, and `Box.from_map(map)` or `Box.blank` on a generic struct written without type
## arguments.
def needs_expected?(cx: State.Cx, node: Ast.Expr) -> Bool
  case node
    Ast.Expr.ListLit(list) ->
      list.elements.size == 0 or list.elements.any? do |item: Ast.Expr| needs_expected?(cx, item) end
    Ast.Expr.MapLit(map) ->
      map.entries.size == 0 or map.entries.any? do |entry: Ast.MapEntry| needs_expected?(cx, entry.value) end
    Ast.Expr.Call(call) ->
      set_of_empty = call.name == "Set.new" and call.args.size == 1 and needs_expected?(cx, call.args[0])
      call.name == "error" or call.name == "none" or set_of_empty
    Ast.Expr.EnumConstructor(variant) ->
      definition = cx.enums.get(variant.enum_name)
      variant.args.size == 0 and definition.some? and definition.unwrap!.parameters.size > 0
    Ast.Expr.FunctionRef(ref) ->
      signature = cx.functions.get(ref.name)
      signature.some? and signature.unwrap!.type_parameters.size > 0
    Ast.Expr.MethodCall(call) -> bare_type_call?(cx, call.target, call.name)
    Ast.Expr.FieldAccess(access) -> bare_type_call?(cx, access.target, access.name)

    _ -> false
  end
end

## Whether a value that holds a block takes its type, or that of a part, from the type `hint`: one with no type of its
## own (needs_expected?), a block with a parameter that has no type, a number that fits a sized type of `hint`, a
## constructor that holds one of those, a list or map that starts with one, or a call whose block gives only those. A
## call with any other block has its own type, and the hint must not reach that block.
def takes_hint?(cx: State.Cx, node: Ast.Expr, hint: T.Type) -> Bool = wants?(cx, node, sized_types(hint))

## Whether the expression holds a block or a lambda.
def holds_block?(value: Ast.Expr) -> Bool
  work = [AstWalk.Node.Expr(value)]
  at = 0
  while at < work.size
    case work[at]
      AstWalk.Node.Expr(Ast.Expr.BlockLit(_)) -> return true
      _ -> at = at
    end

    for child in AstWalk.children(work[at])
      work = work.push(child)
    end

    at += 1
  end

  false
end

private

# The calls whose arguments are parts of the value they give.
CONSTRUCTORS = Set.new(["some", "ok", "Set.new"])

# A derivation of the type on a generic struct written without type arguments (`Box.from_map(map)`, `Box.blank`),
# which takes them from the expected type.
def bare_type_call?(cx: State.Cx, target: Ast.Expr, member: String) -> Bool
  case target
    Ast.Expr.TypeName(name) ->
      bare_generic = name.args.size == 0 and cx.struct_params.get(name.name, []).size > 0
      bare_generic and Derivations.type_level?(cx, member)
    _ -> false
  end
end

def wants?(cx: State.Cx, node: Ast.Expr, sized: List[T.Type]) -> Bool
  case node
    Ast.Expr.BlockLit(block) ->
      block.params.any? { |param: Ast.BlockParam| param.type.none? } or block_wants?(cx, block, sized)
    Ast.Expr.ListLit(list) -> list.elements.empty? or wants?(cx, list.elements[0], sized)
    Ast.Expr.MapLit(map) ->
      return true if map.entries.empty?

      any_wants?(cx, [map.entries[0].key, map.entries[0].value], sized)
    Ast.Expr.Construct(made) -> any_wants?(cx, made.args.map { |arg: Ast.NamedArg| arg.value }, sized)
    Ast.Expr.EnumConstructor(variant) if !variant.args.empty? -> any_wants?(cx, variant.args, sized)
    Ast.Expr.Call(call) if CONSTRUCTORS.include?(call.name) -> any_wants?(cx, call.args, sized)
    Ast.Expr.Call(call) -> needs_expected?(cx, node) or call_wants?(cx, call.args, sized)
    Ast.Expr.MethodCall(call) -> needs_expected?(cx, node) or call_wants?(cx, call.args, sized)
    _ -> needs_expected?(cx, node) or (Args.literal_tree?(node) and fits?(node, sized, false))
  end
end

def any_wants?(cx: State.Cx, nodes: List[Ast.Expr], sized: List[T.Type]) -> Bool
  nodes.any? do |node: Ast.Expr| wants?(cx, node, sized) end
end

# Whether the block of a call gives only values that take their type from the call.
def call_wants?(cx: State.Cx, args: List[Ast.Expr], sized: List[T.Type]) -> Bool
  args.any? do |arg: Ast.Expr|
    case arg
      Ast.Expr.BlockLit(block) -> block_wants?(cx, block, sized)
      _ -> false
    end
  end
end

def block_wants?(cx: State.Cx, block: Ast.BlockLit, sized: List[T.Type]) -> Bool
  values = Flow.last_values(block.body)
  !values.empty? and values.all? { |value: Ast.Expr| wants?(cx, value, sized) }
end

# Whether each number of a tree of literals, negated or not, fits one of the types.
def fits?(node: Ast.Expr, sized: List[T.Type], negated: Bool) -> Bool
  case node
    Ast.Expr.Unary(found) -> fits?(found.operand, sized, !negated)
    Ast.Expr.Binary(found) -> fits?(found.left, sized, negated) and fits?(found.right, sized, negated)
    Ast.Expr.Literal(found) -> sized.any? do |type: T.Type| literal_fits?(found.value, type, negated) end
    _ -> false
  end
end

def literal_fits?(value: Ast.LitValue, type: T.Type, negated: Bool) -> Bool
  case value
    Ast.LitValue.Real(_, _) -> T.is?(type, "Float32")
    Ast.LitValue.Huge(_) -> T.uint64?(type) and !negated
    Ast.LitValue.Whole(n) ->
      signed = n
      if negated
        signed = 0 - n
      end

      T.sized_int?(type) and T.narrow_fits?(type, signed)
    _ -> false
  end
end

# The types in `type`, itself included, that a number literal takes from its context.
def sized_types(type: T.Type) -> List[T.Type]
  return [type] if T.sized_int?(type) or T.is?(type, "Float32")

  parts = T.args(type).concat([T.item(type), T.key(type), T.value(type), T.result(type)])
  parts.select { |part: T.Type| !T.unknown?(part) }.flat_map(&sized_types)
end
