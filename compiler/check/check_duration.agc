## A literal duration the VM would refuse (#2075): a timeout or a sleep written as a number, or as a constant whose
## value is one, below what its builtin takes is CHECK-INVALID-DURATION at the argument, where the run would halt with
## RUNTIME-INVALID-DURATION. Any other expression keeps the runtime check.

import Ast from "../syntax/ast"
import State from "check_state"
import Defaults from "defaults"
import RubyForm from "ruby_form"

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
  shape = Defaults.builtin_shape(form)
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
  sign = try sign_of(cx, st, arg, 0)
  return ok(true) if sign.none?

  positive = POSITIVE.include?(name)
  return ok(true) if sign.unwrap! > 0 or (sign.unwrap! == 0 and !positive)

  least = "0 ms"
  help = "use 0 to try once without waiting, or a positive number of milliseconds"
  if name == "Task.sleep"
    help = "use 0 to let the other tasks run, or a positive number of milliseconds"
  elsif name == "Task.await"
    least = "1 ms"
    help = "give the whole time you can spare, once; there is no poll with 0"
  elsif positive
    least = "1 ms"
    help = "give each item at least 1 ms to run"
  end

  error(
    State.fail_help(
      cx,
      st,
      "CHECK-INVALID-DURATION",
      "#{RubyForm.shown(name)} takes #{least} or more",
      Ast.expr_span(arg),
      help,
    ),
  )
end

# -1, 0 or 1 for an Int literal, a negated one, or a constant whose value is one of those; none for anything else.
def sign_of(cx: State.Cx, st: State.St, expr: Ast.Expr, depth: Int) -> Result[Optional[Int]]
  return ok(none) if depth > MAX_DEPTH

  case expr
    Ast.Expr.Literal(node) -> ok(literal_sign(node.value))
    Ast.Expr.Unary(node) ->
      return ok(none) if node.op != "minus"

      inner = try sign_of(cx, st, node.operand, depth + 1)
      ok(inner.map do |sign| 0 - sign end)

    Ast.Expr.ConstRef(node) ->
      site = cx.const_sites.get(node.name)
      return ok(none) if site.none?

      return error(State.blanked_failure(cx, st, site.unwrap!, "CHECK-INVALID-DURATION")) if site.unwrap!.blanked

      sign_of(cx, st, site.unwrap!.value, depth + 1)

    _ -> ok(none)
  end
end

# Under a minus the checker has already limited Huge to the digits of the least Int, so it is a positive magnitude.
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
