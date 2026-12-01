## A literal duration the VM would refuse (#2075): a timeout or a sleep written as a number, or as a constant whose
## value is one, below what its builtin takes is CHECK-INVALID-DURATION at the argument, where the run would halt with
## RUNTIME-INVALID-DURATION. Any other expression keeps the runtime check.

import Ast from "../syntax/ast"
import State from "check_state"
import Defaults from "defaults"
import Builtins from "../catalog/builtins"

## The duration parameter of each builtin that checks one, and the least value it takes: a timed await and the
## timeout of an item of Task.map wait at least 1 ms (an await with 0 would be a poll, which the language leaves out:
## call it once with the whole time you can spare), and the others take 0, which tries once or yields.
DURATIONS = {
  "Task.await": "timeout_ms",
  "Task.map": "timeout_ms",
  "Task.sleep": "milliseconds",
  "Channel.recv": "timeout_ms",
  "Channel.send": "timeout_ms",
  "Channel.lazy": "timeout_ms",
  "Address.send": "timeout_ms",
}

POSITIVE = Set.new(["Task.await", "Task.map"])

MAX_DEPTH = 16

## CHECK-INVALID-DURATION when the duration argument of the call is a literal below the least value of its builtin.
def check_durations(cx: State.Cx, st: State.St, site: State.Site) -> Result[Bool]
  name = site.selected.name
  wanted = DURATIONS.get(name)
  return ok(true) if wanted.none?

  form = site.selected
  count = site.args.size
  shape = Defaults.Shape(required: count, total: count, fn_last: false)
  if Builtins.defaulted?(form)
    shape = Defaults.builtin_shape(form)
  end

  for index in 0...count
    param = Defaults.param_of(shape, site.node.slots, count, index)
    if param < form.parameters.size and form.parameters[param].name == wanted.unwrap!
      try check_one(cx, st, name, site.args[index])
    end
  end

  ok(true)
end

private

def check_one(cx: State.Cx, st: State.St, name: String, arg: Ast.Expr) -> Result[Bool]
  sign = sign_of(cx, arg, 0)
  return ok(true) if sign.none?

  positive = POSITIVE.include?(name)
  return ok(true) if sign.unwrap! > 0 or (sign.unwrap! == 0 and !positive)

  if positive
    return error(
      State.fail_help(
        cx,
        st,
        "CHECK-INVALID-DURATION",
        "#{name} takes a timeout of 1 ms or more",
        Ast.expr_span(arg),
        "give the whole time you can spare, once; there is no poll with 0",
      ),
    )
  end

  error(
    State.fail_help(
      cx,
      st,
      "CHECK-INVALID-DURATION",
      "#{name} takes 0 ms or more",
      Ast.expr_span(arg),
      "use 0 to try once without waiting, or a positive number of milliseconds",
    ),
  )
end

# -1, 0 or 1 for an Int literal, a negated one, or a constant whose value is one of those; none for anything else.
def sign_of(cx: State.Cx, expr: Ast.Expr, depth: Int) -> Optional[Int]
  return none if depth > MAX_DEPTH

  case expr
    Ast.Expr.Literal(node) -> literal_sign(node.value)
    Ast.Expr.Unary(node) ->
      return none if node.op != "minus"

      sign_of(cx, node.operand, depth + 1).map do |sign| 0 - sign end

    Ast.Expr.ConstRef(node) ->
      site = cx.const_sites.get(node.name)
      return none if site.none? or site.unwrap!.blanked

      sign_of(cx, site.unwrap!.value, depth + 1)

    _ -> none
  end
end

# A Huge literal is 9223372036854775808, which only stands under a minus.
def literal_sign(value: Ast.LitValue) -> Optional[Int]
  case value
    Ast.LitValue.Whole(n) ->
      return some(1) if n > 0

      return some(-1) if n < 0

      some(0)

    Ast.LitValue.Huge(_) -> some(1)
    _ -> none
  end
end
