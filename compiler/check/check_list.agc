## The checking rules of the List builtins. A rule
## takes the call (State.Site) and returns the new state with the type of the call.

import Model from "../catalog/builtin_model"
import Ast from "../syntax/ast"
import Source from "../syntax/source"
import T from "../syntax/types"
import Args from "check_args"
import State from "check_state"
import Stmt from "check_stmt"
import CheckTypes from "check_types"

## Checks a call of a List builtin by its rule. Any other rule is the caller's.
def check_list_rule(cx: State.Cx, st: State.St, site: State.Site, rule: Model.Rule) -> Result[State.Out]
  case rule
    Model.Rule.ListSize ->
      out = try Args.list_argument(cx, st, site, T.Type.Unknown)
      ok(State.Out(st: out.st, type: T.Type.Int))
    Model.Rule.ListReverse -> Args.list_argument(cx, st, site, T.only_list(site.expected))
    Model.Rule.ListSort -> check_sort(cx, st, site)
    Model.Rule.ListSortBy -> check_sort_by(cx, st, site)
    Model.Rule.ListConcat -> check_concat(cx, st, site)
    Model.Rule.ListCount -> check_count(cx, st, site, false)
    Model.Rule.ListAt -> check_count(cx, st, site, true)
    Model.Rule.ListAppend -> check_append(cx, st, site, false)
    Model.Rule.ListSet -> check_append(cx, st, site, true)
    Model.Rule.ListRepeat -> check_repeat(cx, st, site)
    _ -> check_callback_rule(cx, st, site, rule)
  end
end

## The type written on parameter number index of a block, or Unknown when it has none.
def annotated_parameter(cx: State.Cx, st: State.St, block: Ast.BlockLit, index: Int) -> Result[T.Type]
  return ok(T.Type.Unknown) if block.params.size <= index

  case block.params[index].type
    some(annotation) -> CheckTypes.resolve_type(cx, st, annotation, false)
    none -> ok(T.Type.Unknown)
  end
end

private

# List.sort: a list of Int, Float, String or Ref.
def check_sort(cx: State.Cx, st: State.St, site: State.Site) -> Result[State.Out]
  target = try Args.list_argument(cx, st, site, T.only_list(site.expected))
  if !sort_key?(T.item(target.type))
    return error(
      State.fail(
        cx,
        target.st,
        "CHECK-TYPE-MISMATCH",
        "List.sort needs a List of Int, a sized integer type, Float, String or Ref, found #{T.to_text(target.type)}",
        Ast.expr_span(site.args[0]),
      ),
    )
  end

  ok(target)
end

# List.sort_by: the key function is a block (which gives the element type of the list) or a function value.
def check_sort_by(cx: State.Cx, st: State.St, site: State.Site) -> Result[State.Out]
  callback = site.args[1]
  case callback
    Ast.Expr.BlockLit(block) -> sort_by_block(cx, st, site, block)
    _ -> sort_by_function(cx, st, site, callback)
  end
end

def sort_by_block(cx: State.Cx, st: State.St, site: State.Site, block: Ast.BlockLit) -> Result[State.Out]
  annotated = try annotated_parameter(cx, st, block, 0)
  target = try Args.list_argument(cx, st, site, T.list_of(annotated))
  key = try Stmt.check_block_body(cx, target.st, block, some([T.item(target.type)]), T.Type.Unknown, none)
  try check_sort_key(cx, key.st, key.type, block.span)
  ok(State.Out(st: key.st, type: target.type))
end

def sort_by_function(cx: State.Cx, st: State.St, site: State.Site, callback: Ast.Expr) -> Result[State.Out]
  key = try State.expr(cx, st, callback, T.Type.Unknown)
  try check_sort_key(cx, key.st, key.type, Ast.expr_span(callback))
  Args.list_argument(cx, key.st, site, T.Type.List(T.params(key.type)[0]))
end

# The key function takes one parameter and gives an Int, a sized integer type, a Float, a String or a Ref.
def check_sort_key(cx: State.Cx, st: State.St, callback: T.Type, span: Source.Span) -> Result[Bool]
  if !T.is?(callback, "Fn") or T.params(callback).size != 1
    return error(State.fail(cx, st, "CHECK-TYPE-MISMATCH", "sort_by requires a key function with one parameter", span))
  end

  if !sort_key?(T.result(callback))
    return error(
      State.fail(
        cx,
        st,
        "CHECK-TYPE-MISMATCH",
        "sort_by keys must be Int, a sized integer type, Float, String or Ref",
        span,
      ),
    )
  end

  ok(true)
end

# True for the types that sort and sort_by order: Int, the narrow integer types, UInt64, Float, String and Ref (in the
# order the Refs were made).
def sort_key?(type: T.Type) -> Bool
  numbers = T.is?(type, "Int") or T.is?(type, "Float") or T.sized_int?(type)
  numbers or T.is?(type, "String") or CheckTypes.ref?(type)
end

# List.concat: both lists have one type; an empty literal takes the type of the other side.
def check_concat(cx: State.Cx, st: State.St, site: State.Site) -> Result[State.Out]
  context = T.only_list(site.expected)
  current = st
  if T.unknown?(context) and Args.empty_list?(site.args[0])
    other = try State.expr(cx, current, site.args[1], T.Type.Unknown)
    current = other.st
    context = other.type
  end

  target = try Args.list_argument(cx, current, site, context)
  second = try State.expr(cx, target.st, site.args[1], target.type)
  ok(State.Out(st: second.st, type: target.type))
end

# List.take, List.drop and List.at: a list and an Int; at gives the element.
def check_count(cx: State.Cx, st: State.St, site: State.Site, at: Bool) -> Result[State.Out]
  context = T.only_list(site.expected)
  if at
    context = T.list_of(site.expected)
  end

  target = try Args.list_argument(cx, st, site, context)
  count = try State.expr(cx, target.st, site.args[1], T.Type.Int)
  return ok(State.Out(st: count.st, type: T.item(target.type))) if at

  ok(State.Out(st: count.st, type: target.type))
end

# List.append and List.set: the value has the element type; an empty literal takes it from the value.
def check_append(cx: State.Cx, st: State.St, site: State.Site, set: Bool) -> Result[State.Out]
  value = site.args[site.args.size - 1]
  context = T.only_list(site.expected)
  current = st
  if T.unknown?(context) and Args.empty_list?(site.args[0])
    first = try State.expr(cx, current, value, T.Type.Unknown)
    current = first.st
    context = T.Type.List(first.type)
  end

  target = try Args.list_argument(cx, current, site, context)
  current = target.st
  if set
    index = try State.expr(cx, current, site.args[1], T.Type.Int)
    current = index.st
  end

  checked = try State.expr(cx, current, value, T.item(target.type))
  ok(State.Out(st: checked.st, type: target.type))
end

def check_repeat(cx: State.Cx, st: State.St, site: State.Site) -> Result[State.Out]
  context = T.Type.Unknown
  if T.is?(site.expected, "List")
    context = T.item(site.expected)
  end

  element = try State.expr(cx, st, site.args[0], context)
  count = try State.expr(cx, element.st, site.args[1], T.Type.Int)
  ok(State.Out(st: count.st, type: T.Type.List(element.type)))
end

# List.map, filter, reduce, each, any? and all?: the callback is a block (which gets the element type) or a function
# value.
def check_callback_rule(cx: State.Cx, st: State.St, site: State.Site, rule: Model.Rule) -> Result[State.Out]
  callback = site.args[site.args.size - 1]
  checked = State.Out(st: st, type: T.Type.Unknown)
  case callback
    Ast.Expr.BlockLit(block) -> checked = try block_callback(cx, st, site, rule, block)
    _ -> checked = try callback_value(cx, st, site, rule, callback)
  end

  arity = 1
  if reduces?(rule)
    arity = 2
  end

  if !T.is?(checked.type, "Fn") or T.params(checked.type).size != arity
    return error(
      State.fail(cx, checked.st, "CHECK-TYPE-MISMATCH", "wrong collection callback type", Ast.expr_span(callback)),
    )
  end

  callback_result(cx, checked.st, site, rule, callback, checked.type)
end

# A callback that is not a block. The reference of a generic function (filter(&yes)) is a value only where the Fn type
# is known, so it gets it when the rule fixes the result (filter, any?, all?, each): the element type from the list and
# the result from the rule. Any other callback is checked as it is, and the rule judges its type.
def callback_value(
  cx: State.Cx,
  st: State.St,
  site: State.Site,
  rule: Model.Rule,
  callback: Ast.Expr,
) -> Result[State.Out]
  result = block_result(rule, T.Type.Unknown)
  if reduces?(rule) or T.unknown?(result) or !generic_reference?(cx, callback)
    return State.expr(cx, st, callback, T.Type.Unknown)
  end

  list = try Args.list_argument(cx, st, site, T.Type.Unknown)
  State.expr(cx, list.st, callback, T.Type.Fn([T.item(list.type)], result))
end

def generic_reference?(cx: State.Cx, node: Ast.Expr) -> Bool
  case node
    Ast.Expr.FunctionRef(ref) ->
      signature = cx.functions.get(ref.name)
      signature.some? and signature.unwrap!.type_parameters.size > 0
    _ -> false
  end
end

# The callback of a block: the list gives the element type, and the rule gives the parameters and result the block must
# have.
def block_callback(
  cx: State.Cx,
  st: State.St,
  site: State.Site,
  rule: Model.Rule,
  block: Ast.BlockLit,
) -> Result[State.Out]
  position = 0
  if reduces?(rule)
    position = 1
  end

  annotated = try annotated_parameter(cx, st, block, position)
  list = try Args.list_argument(cx, st, site, T.list_of(annotated))
  element = T.item(list.type)
  receiver: Optional[Ast.Expr] = none
  if each?(rule)
    receiver = some(site.args[0])
  end

  return reduce_block(cx, list.st, site, block, element) if reduces?(rule)

  Stmt.check_block_body(cx, list.st, block, some([element]), block_result(rule, site.expected), receiver)
end

def reduce_block(
  cx: State.Cx,
  st: State.St,
  site: State.Site,
  block: Ast.BlockLit,
  element: T.Type,
) -> Result[State.Out]
  start = site.expected
  if T.unknown?(start)
    start = try annotated_parameter(cx, st, block, 0)
  end

  accumulator = try State.expr(cx, st, site.args[1], start)
  Stmt.check_block_body(cx, accumulator.st, block, some([accumulator.type, element]), accumulator.type, none)
end

# The result a block of the rule must give: Bool for filter, any? and all?, Void for each, none known for map, except
# the item of the expected list, which lets `none` in the block take its type.
def block_result(rule: Model.Rule, expected: T.Type) -> T.Type
  case rule
    Model.Rule.ListMap -> expected_item(expected)
    Model.Rule.ListFilter -> T.Type.Bool
    Model.Rule.ListAny -> T.Type.Bool
    Model.Rule.ListAll -> T.Type.Bool
    Model.Rule.ListEach -> T.Type.Void
    _ -> T.Type.Unknown
  end
end

def expected_item(expected: T.Type) -> T.Type
  return T.Type.Unknown if !T.is?(expected, "List")

  T.item(expected)
end

def reduces?(rule: Model.Rule) -> Bool
  case rule
    Model.Rule.ListReduce -> true
    _ -> false
  end
end

def each?(rule: Model.Rule) -> Bool
  case rule
    Model.Rule.ListEach -> true
    _ -> false
  end
end

# The type of the call once the callback is checked: the list is checked against the element type of a function value,
# then the result follows from the rule.
def callback_result(
  cx: State.Cx,
  st: State.St,
  site: State.Site,
  rule: Model.Rule,
  callback: Ast.Expr,
  type: T.Type,
) -> Result[State.Out]
  span = Ast.expr_span(callback)
  params = T.params(type)
  result = T.result(type)
  element = params[0]
  if reduces?(rule)
    element = params[1]
  end

  current = st
  if !block?(callback)
    list = try Args.list_argument(cx, current, site, T.Type.List(element))
    current = list.st
  end

  return reduce_result(cx, current, site, callback, params[0], result) if reduces?(rule)

  plain_result(cx, current, rule, span, element, result)
end

def reduce_result(
  cx: State.Cx,
  st: State.St,
  site: State.Site,
  callback: Ast.Expr,
  accumulator: T.Type,
  result: T.Type,
) -> Result[State.Out]
  span = Ast.expr_span(callback)
  return error(State.mismatch(cx, st, accumulator, result, span)) if !T.same?(accumulator, result)

  current = st
  if !block?(callback)
    initial = try State.expr(cx, current, site.args[1], result)
    current = initial.st
  end

  ok(State.Out(st: current, type: result))
end

def plain_result(
  cx: State.Cx,
  st: State.St,
  rule: Model.Rule,
  span: Source.Span,
  element: T.Type,
  result: T.Type,
) -> Result[State.Out]
  case rule
    Model.Rule.ListFilter ->
      try require_type(cx, st, T.Type.Bool, result, span)
      ok(State.Out(st: st, type: T.Type.List(element)))
    Model.Rule.ListAny ->
      try require_type(cx, st, T.Type.Bool, result, span)
      ok(State.Out(st: st, type: T.Type.Bool))
    Model.Rule.ListAll ->
      try require_type(cx, st, T.Type.Bool, result, span)
      ok(State.Out(st: st, type: T.Type.Bool))
    Model.Rule.ListEach ->
      try require_type(cx, st, T.Type.Void, result, span)
      ok(State.Out(st: st, type: T.Type.Void))
    _ -> map_result(cx, st, span, result)
  end
end

def map_result(cx: State.Cx, st: State.St, span: Source.Span, result: T.Type) -> Result[State.Out]
  if T.is?(result, "Void")
    help = "end the block with a value; a last if gives one when it has an else and every branch ends with a value"
    return error(State.fail_help(cx, st, "CHECK-VOID-VALUE", "map callbacks must return data", span, help))
  end

  ok(State.Out(st: st, type: T.Type.List(result)))
end

def require_type(cx: State.Cx, st: State.St, expected: T.Type, actual: T.Type, span: Source.Span) -> Result[Bool]
  return error(State.mismatch(cx, st, expected, actual, span)) if !T.same?(expected, actual)

  ok(true)
end

def block?(node: Ast.Expr) -> Bool
  case node
    Ast.Expr.BlockLit(_) -> true
    _ -> false
  end
end
