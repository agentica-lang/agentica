## Statements, loops, case and functions Expressions are lowered through lower_expr.agc. A block literal becomes a
## function through lower_block_function, which Cx.block points to.

import Builtins from "../catalog/builtins"
import Paths from "../modules/import_path"
import Ast from "../syntax/ast"
import Source from "../syntax/source"
import Types from "../syntax/types"
import Ir from "ir"
import Expr from "lower_expr"
import Lowering from "lower_state"
import {INT_MIN, INT_MIN_DIGITS, TABLE_ARMS} from "lower_tables"

## A lowered function, and the state after it: the block functions made inside it and the number of the next, for
## its unit to collect.
struct Built
  function: Lowering.Named
  fx: Lowering.Fx
end

## Lowers a function. fx is fresh (Lowering.fresh) for the file of the function; the parameters take the first
## registers and the captured names of a block the ones after them. A block gives its last expression statement as its
## value, or its last case or if when the checker made it a value (it recorded a type for it); any other function ends
## with a Void return.
def lower_function(
  cx: Lowering.Cx,
  fx: Lowering.Fx,
  name: String,
  params: List[String],
  captures: List[String],
  statements: List[Ast.Stmt],
  span: Source.Span,
  block: Bool,
) -> Result[Built]
  for param in params
    fx = Lowering.alloc(fx)
    if param != "_"
      fx = fx.with(vars: fx.vars.put(param, fx.next - 1))
    end
  end

  count = fx.next
  for capture in captures
    fx = Lowering.alloc(fx)
    fx = fx.with(vars: fx.vars.put(capture, fx.next - 1))
  end

  last = statements.size - 1
  valued = final_case(cx, statements)
  if block and last >= 0 and final_expression?(statements[last])
    fx = try lower_block(cx, fx, statements.take(last))
    final = final_value(statements[last])
    final_span = statement_span(statements[last])
    fx = Lowering.step(fx, final_span)
    out = try Expr.lower_expression(cx, fx, final, -1, true, false)
    fx = Lowering.emit_at(out.fx, "return", [out.slot], final_span)
  elsif block and last >= 0 and valued.some?
    fx = try lower_block(cx, fx, statements.take(last))
    final_span = statement_span(statements[last])
    fx = Lowering.step(fx, final_span)
    out = try lower_case_value(cx, fx, valued.unwrap!, -1)
    fx = Lowering.emit_at(out.fx, "return", [out.slot], final_span)
  else
    if block and valued_branches?(cx, statements)
      statements = Ast.tail_returns(statements, true)
    end

    fx = try lower_block(cx, fx, statements)
    fx = Lowering.alloc(fx)
    slot = fx.next - 1
    fx = Lowering.emit_const(fx, slot, Ir.Imm.Void, span)
    fx = Lowering.emit_at(fx, "return", [slot], span)
  end

  made = Ir.Function(
    name: name,
    params: count,
    captures: captures.size,
    slots: fx.high,
    body: fx.code.concat(fx.traps),
    file: fx.file,
    span: span,
  )

  ok(Built(function: Lowering.Named(function: made, files: fx.files, callees: fx.callees, reads: fx.reads), fx: fx))
end

## Lowers a block literal as a function of the table (Cx.block), named block@FILE:LINE:COL (lambda@ for a lambda,
## which a stack line shows). The block takes the next number of the unit before its body is lowered, so the blocks
## inside it come after it. The state it gives back is the caller's, with the blocks and the index count updated.
def lower_block_function(
  cx: Lowering.Cx,
  fx: Lowering.Fx,
  node: Ast.BlockLit,
  captured: List[String],
) -> Result[Lowering.Fx]
  index = fx.block_count
  kind = "block"
  if node.lambda
    kind = "lambda"
  end

  name = "#{kind}@#{Paths.last_part(cx.file)}:#{node.span.start.line}:#{node.span.start.column}"
  params = node.params.map do |param: Ast.BlockParam| param.name end
  inner = Lowering.fresh(fx.names, cx.file, fx.blocks, index + 1)
  built = try lower_function(cx, inner, name, params, captured, node.body, node.span, true)
  ok(fx.with(blocks: built.fx.blocks.put(index, built.function), block_count: built.fx.block_count))
end

## Lowers a case that gives a value (Cx.case_value): each arm computes its last expression into the register `want`, or
## into a new one when want is -1. The checker made the case exhaustive, so some arm always runs and sets the register;
## if none does, the case ends in `no-match`.
def lower_case_value(cx: Lowering.Cx, fx: Lowering.Fx, node: Ast.CaseStmt, want: Int) -> Result[Lowering.Out]
  target = Lowering.target(fx, want)
  fx = target.fx
  entry = fx.next
  done = try lower_arms(cx, fx, node, target.slot)
  ok(Lowering.Out(fx: done.with(next: entry), slot: target.slot))
end

## Lowers a `T.build` (Cx.build_value): each copy of the block computes its field into the register of the field's
## position, in a scope of its own. A copy that gives a Result goes on with its value when it is `ok` and otherwise
## ends the build with that error; the struct is made from the registers and wrapped in `ok`.
def lower_build(cx: Lowering.Cx, fx: Lowering.Fx, node: Ast.MethodCall, want: Int) -> Result[Lowering.Out]
  span = node.span
  built = cx.built[node.id]
  info = cx.structs[built.owner]
  fx = Lowering.step(fx, span)
  saved = fx.next
  made = Lowering.target(fx, want)
  fx = Lowering.new_label(made.fx)
  done_label = fx.labels - 1
  dst = made.slot
  start = fx.next
  for _ in info.fields
    fx = Lowering.alloc(fx)
  end

  after = fx.next
  for field in built.fields
    slot = start + info.positions[field.name]
    before = fx
    fx = try lower_arm_body(cx, fx, field.body, slot)
    fx = leave(fx, before).with(next: after)
    if field.result
      fx = Lowering.new_label(Lowering.alloc(fx))
      good = fx.labels - 1
      test = fx.next - 1
      fx = Lowering.emit_at(fx, "is-ok", [test, slot], span)
      fx = Lowering.emit_at(fx, "jump-if-true", [test, good], span)
      fx = Lowering.emit_at(fx, "move", [dst, slot], span)
      fx = Lowering.emit_at(fx, "jump", [done_label], span)
      fx = Lowering.place(fx, good)
      fx = Lowering.emit_at(fx, "result-value", [slot, slot], span).with(next: after)
    end
  end

  fx = Lowering.emit_named(fx, "struct", [dst, start, 0], built.owner, [span])
  fx = Lowering.emit_builtin(fx, dst, "ok", 1, [span, span])
  fx = Lowering.place(fx, done_label)
  ok(Lowering.Out(fx: Lowering.release(fx, saved, want, dst), slot: dst))
end

private

# The statements in order.
def lower_block(cx: Lowering.Cx, fx: Lowering.Fx, statements: List[Ast.Stmt]) -> Result[Lowering.Fx]
  for statement in statements
    fx = try lower_statement(cx, fx, statement)
  end

  ok(fx)
end

# A statement: its `step`, the instructions the loop above it asked for after the step, then its own code.
def lower_statement(cx: Lowering.Cx, fx: Lowering.Fx, statement: Ast.Stmt) -> Result[Lowering.Fx]
  span = statement_span(statement)
  saved = fx.next
  fx = Lowering.step(fx, span)
  if fx.pending.size > 0
    for item in fx.pending
      fx = fx.with(code: fx.code.push(item))
    end

    fx = fx.with(pending: [])
  end

  case statement
    Ast.Stmt.Binding(node) -> lower_binding(cx, fx, node, saved)
    Ast.Stmt.Return(node) -> lower_return(cx, fx, node, saved)
    Ast.Stmt.Expression(node) ->
      out = try Expr.lower_expression(cx, fx, node.value, -1, true, false)
      ok(out.fx.with(next: saved))
    Ast.Stmt.If(node) -> lower_if(cx, fx, node, saved, -1)
    Ast.Stmt.While(node) -> lower_while(cx, fx, node, saved)
    Ast.Stmt.Control(node) -> lower_control(cx, fx, node)
    Ast.Stmt.For(node) -> lower_for(cx, fx, node, saved)
    Ast.Stmt.Case(node) -> lower_case(cx, fx, node, saved)
  end
end

# A new name takes the register its value is computed in; an assignment to a name in scope computes the value anywhere
# and moves it.
def lower_binding(cx: Lowering.Cx, fx: Lowering.Fx, node: Ast.Binding, saved: Int) -> Result[Lowering.Fx]
  if node.name == "_"
    # A discard keeps no register: the value is computed for its effects and the registers are free again.
    out = try Expr.lower_expression(cx, fx, node.value, -1, false, false)
    return ok(out.fx.with(next: saved))
  end

  existing = Lowering.lookup(fx, node.name)
  if existing >= 0
    out = try Expr.lower_expression(cx, fx, node.value, -1, false, false)
    fx = out.fx
    if out.slot != existing
      fx = Lowering.move_value(fx, existing, out.slot, out.slot >= saved, node.span)
    end

    return ok(fx.with(next: saved))
  end

  fx = Lowering.alloc(fx)
  slot = fx.next - 1
  out = try Expr.lower_expression(cx, fx, node.value, slot, false, false)
  ok(out.fx.with(vars: out.fx.vars.put(node.name, slot)))
end

# A return of a call of a function of the program is a tail call, which returns by itself.
def lower_return(cx: Lowering.Cx, fx: Lowering.Fx, node: Ast.Return, saved: Int) -> Result[Lowering.Fx]
  case node.value
    some(value) ->
      # The last expression of a def whose result is an alias of Void (check_stmt.agc, implicit_return): a statement,
      # after which the def ends with its Void return, as a def written `Void` does. A call of a Void function of the
      # program is the tail call that `return g()` gives there: `fmt` writes that `return` as the bare call when it
      # does not see the alias (one imported from another file), and the recursion must not grow the stack.
      if node.implicit and Types.is?(cx.types[node.id], "Void")
        case tail_call(cx, value)
          some(found) ->
            if Types.is?(Lowering.type_of(cx, value), "Void")
              out = try Expr.lower_call(cx, fx, found, -1, true, false, true)
              return ok(out.fx.with(next: saved))
            end

          none -> fx = fx
        end

        out = try Expr.lower_expression(cx, fx, value, -1, true, false)
        return ok(out.fx.with(next: saved))
      end

      call = tail_call(cx, value)
      case call
        some(found) ->
          out = try Expr.lower_call(cx, fx, found, -1, true, false, true)
          return ok(out.fx.with(next: saved))
        none -> fx = fx
      end

      out = try Expr.lower_expression(cx, fx, value, -1, true, false)
      fx = Lowering.emit_at(out.fx, "return", [out.slot], node.span)
    none ->
      fx = Lowering.alloc(fx)
      slot = fx.next - 1
      fx = Lowering.emit_const(fx, slot, Ir.Imm.Void, node.span)
      fx = Lowering.emit_at(fx, "return", [slot], node.span)
  end

  ok(fx.with(next: saved))
end

# The call when an expression is a call of a function of the program (not a builtin).
def tail_call(cx: Lowering.Cx, value: Ast.Expr) -> Optional[Ast.Call]
  case value
    Ast.Expr.Call(node) ->
      # The named arguments of error(...) are the fields of its Error, not arguments.
      count = node.args.size
      if node.name != "error"
        count += node.named.size
      end

      return none if Builtins.ref(node.name, count).ok?

      some(node)
    _ -> none
  end
end

# An if; with a target register (an if with else at the end of a `T.build` copy), each branch computes its value there.
def lower_if(cx: Lowering.Cx, fx: Lowering.Fx, node: Ast.IfStmt, saved: Int, target: Int) -> Result[Lowering.Fx]
  return error(Lowering.internal(cx, "a comptime if is lowered as its checked branch", node.span)) if node.compile_time

  fx = Lowering.new_label(fx)
  end_label = fx.labels - 1
  has_else = false
  case node.else_body
    some(_) -> has_else = true
    none -> has_else = false
  end

  index = 1
  for branch in node.branches
    fx = Lowering.new_label(fx)
    skip = fx.labels - 1
    fx = try Expr.lower_jump(cx, fx, branch.condition, skip, false)
    fx = fx.with(next: saved)
    fx = try scoped_value(cx, fx, branch.body, target)
    if has_else or index < node.branches.size
      fx = Lowering.emit_at(fx, "jump", [end_label], node.span)
    end

    fx = Lowering.place(fx, skip)
    index += 1
  end

  case node.else_body
    some(body) -> fx = try scoped_value(cx, fx, body, target)
    none -> fx = fx
  end

  ok(Lowering.place(fx, end_label))
end

def lower_while(cx: Lowering.Cx, fx: Lowering.Fx, node: Ast.WhileStmt, saved: Int) -> Result[Lowering.Fx]
  fx = Lowering.new_label(Lowering.new_label(fx))
  head = fx.labels - 2
  exit = fx.labels - 1
  fx = Lowering.place(fx, head)
  fx = try Expr.lower_jump(cx, fx, node.condition, exit, false)
  fx = fx.with(next: saved)
  outer_next = fx.loop_next
  outer_exit = fx.loop_exit
  fx = fx.with(loop_next: head, loop_exit: exit)
  fx = try scoped(cx, fx, node.body)
  fx = fx.with(loop_next: outer_next, loop_exit: outer_exit)
  fx = Lowering.emit_at(fx, "jump", [head], node.span)
  ok(Lowering.place(fx, exit))
end

# break and next jump to the labels of the innermost loop.
def lower_control(cx: Lowering.Cx, fx: Lowering.Fx, node: Ast.LoopControl) -> Result[Lowering.Fx]
  return error(Lowering.unsupported(cx, "this statement", node.span)) if fx.loop_next < 0

  label = fx.loop_next
  if node.kind == "break"
    label = fx.loop_exit
  end

  ok(Lowering.emit_at(fx, "jump", [label], node.span))
end

# The variable of a range loop names the register of its counter, except `_`: a discard must not alias that register,
# which a later `_ = value` would otherwise overwrite.
def bind_variable(fx: Lowering.Fx, name: String, slot: Int) -> Lowering.Fx
  return fx if name == "_"

  fx.with(vars: fx.vars.put(name, slot))
end

# A for over a list, a set or a Bytes (a set is read as a list in first-insertion order): the length is read once, an
# index counts up, and each pass starts by reading the element, in the instructions put after the body's first
# `step`. A Bytes has no list instructions: its length and its element are the builtins Bytes.length and Bytes.at.
def lower_for(cx: Lowering.Cx, fx: Lowering.Fx, node: Ast.ForStmt, saved: Int) -> Result[Lowering.Fx]
  span = node.span
  return error(Lowering.internal(cx, "a comptime for is lowered as its checked copies", span)) if node.compile_time

  type = Lowering.static_type(cx, node.iterable)
  if Types.is?(type, "Range")
    fx = try lower_range_for(cx, fx, node, span)
    return ok(fx.with(next: saved))
  end

  fx = Lowering.alloc(fx)
  items = fx.next - 1
  out = try Expr.lower_expression(cx, fx, node.iterable, items, false, false)
  fx = out.fx
  if Types.is?(type, "Set")
    fx = Lowering.emit_builtin(fx, items, "Set.to_a", 1, [span, span])
  end

  bytes = Types.is?(type, "Bytes")
  if node.body.size > 0
    fx = Lowering.alloc(Lowering.alloc(Lowering.alloc(Lowering.alloc(fx))))
    index = fx.next - 4
    count = fx.next - 3
    temp = fx.next - 2
    one = fx.next - 1
    fx = Lowering.new_label(Lowering.new_label(Lowering.new_label(Lowering.new_label(fx))))
    top = fx.labels - 4
    increment = fx.labels - 3
    test = fx.labels - 2
    exit = fx.labels - 1
    fx = Lowering.emit_const(fx, index, Ir.Imm.Int(0), span)
    if bytes
      fx = Lowering.emit_at(fx, "move", [count, items], span)
      fx = Lowering.emit_builtin(fx, count, "Bytes.length", 1, [span, span])
    else
      fx = Lowering.emit_at(fx, "list-len", [count, items], span)
    end

    fx = Lowering.emit_const(fx, one, Ir.Imm.Int(1), span)
    fx = Lowering.emit_at(fx, "jump", [test], span)
    outer_next = fx.loop_next
    outer_exit = fx.loop_exit
    fx = fx.with(loop_next: increment, loop_exit: exit)
    before = fx
    fx = Lowering.place(fx, top)
    if node.variable != "_"
      fx = Lowering.alloc(fx)
      element = fx.next - 1
      fx = fx.with(vars: fx.vars.put(node.variable, element))
      reads = [Ir.instr("list-get", [element, items, index], fx.file, [span])]
      if bytes
        # The call takes its arguments in the register of the result and the next one.
        fx = Lowering.alloc(fx)
        reads = bytes_reads(fx, element, items, index, span)
      end

      fx = fx.with(pending: reads)
    end

    fx = try lower_block(cx, fx, node.body)
    fx = leave(fx, before)
    fx = fx.with(loop_next: outer_next, loop_exit: outer_exit)
    fx = Lowering.place(fx, increment)
    fx = Lowering.emit_at(fx, "add-i", [index, index, one], span)
    fx = Lowering.place(fx, test)
    fx = Lowering.emit_at(fx, "lt-i", [temp, index, count], span)
    fx = Lowering.emit_at(fx, "jump-if-true", [temp, top], span)
    fx = Lowering.place(fx, exit)
  end

  ok(fx.with(next: saved))
end

# The instructions that read the Bytes at index into element: the Bytes and the index are copied to element and the
# register after it, and Bytes.at leaves the byte in element.
def bytes_reads(fx: Lowering.Fx, element: Int, items: Int, index: Int, span: Source.Span) -> List[Ir.Instr]
  call = Ir.Instr(
    op: "call-builtin",
    args: [element, 2],
    imm: Ir.Imm.Void,
    name: "Bytes.at",
    file: fx.file,
    spans: [span, span, span],
  )

  [Ir.instr("move", [element, items], fx.file, [span]), Ir.instr("move", [element + 1, index], fx.file, [span]), call]
end

# A for over a range counts its bounds in registers; a literal range a..b or a...b is not built, and the body runs
# while the counter has not reached the last value.
def lower_range_for(cx: Lowering.Cx, fx: Lowering.Fx, node: Ast.ForStmt, span: Source.Span) -> Result[Lowering.Fx]
  fx = Lowering.alloc(Lowering.alloc(Lowering.alloc(fx)))
  bounds = fx.next - 3
  last_slot = fx.next - 2
  nonempty = fx.next - 1
  literal = false
  exclusive = false
  case node.iterable
    Ast.Expr.Binary(range) ->
      if range.op == "dot-dot" or range.op == "dot-dot-dot"
        literal = true
        exclusive = range.op == "dot-dot-dot"
        fx = Lowering.step(fx, range.span)
        left = try Expr.lower_expression(cx, fx, range.left, bounds, false, false)
        right = try Expr.lower_expression(cx, left.fx, range.right, last_slot, false, false)
        compare = "le-i"
        if exclusive
          compare = "lt-i"
        end

        fx = Lowering.emit_at(right.fx, compare, [nonempty, bounds, last_slot], span)
      end

    _ -> literal = false
  end

  if !literal
    source = try Expr.lower_expression(cx, fx, node.iterable, -1, false, false)
    fx = Lowering.emit_at(source.fx, "range-bounds", [bounds, source.slot], span)
  end

  fx = Lowering.new_label(Lowering.new_label(Lowering.new_label(fx)))
  exit = fx.labels - 3
  top = fx.labels - 2
  increment = fx.labels - 1
  fx = Lowering.alloc(Lowering.alloc(fx))
  one = fx.next - 2
  temp = fx.next - 1
  fx = Lowering.emit_at(fx, "jump-if-false", [nonempty, exit], span)
  fx = Lowering.emit_const(fx, one, Ir.Imm.Int(1), span)
  if exclusive
    fx = Lowering.emit_at(fx, "sub-i", [last_slot, last_slot, one], span)
  end

  outer_next = fx.loop_next
  outer_exit = fx.loop_exit
  fx = fx.with(loop_next: increment, loop_exit: exit)
  before = fx
  fx = bind_variable(fx, node.variable, bounds)
  fx = Lowering.place(fx, top)
  fx = Lowering.step(fx, span)
  fx = try lower_block(cx, fx, node.body)
  fx = leave(fx, before)
  fx = fx.with(loop_next: outer_next, loop_exit: outer_exit)
  fx = Lowering.place(fx, increment)
  fx = Lowering.emit_at(fx, "eq", [temp, bounds, last_slot], span)
  fx = Lowering.emit_at(fx, "jump-if-true", [temp, exit], span)
  fx = Lowering.emit_at(fx, "add-i", [bounds, bounds, one], span)
  fx = Lowering.emit_at(fx, "jump", [top], span)
  ok(Lowering.place(fx, exit))
end

# A case: each arm tests the scrutinee, jumps to the next arm when it does not match, binds the payload names in a
# scope of its own, jumps to the next arm when its guard is false, and jumps to the end after its body (except the last
# arm).
def lower_case(cx: Lowering.Cx, fx: Lowering.Fx, node: Ast.CaseStmt, saved: Int) -> Result[Lowering.Fx]
  done = try lower_arms(cx, fx, node, -1)
  ok(done.with(next: saved))
end

# The arms of a case. target is the register that holds the case's value, or -1 for a case that is a statement. The
# registers are not released: the caller sets `next`.
def lower_arms(cx: Lowering.Cx, fx: Lowering.Fx, node: Ast.CaseStmt, target: Int) -> Result[Lowering.Fx]
  scrutinee = try Expr.lower_expression(cx, fx, node.value, -1, false, false)
  sets = node.arms.map do |arm: Ast.CaseArm| arm_variants(cx, arm.pattern) end
  tested = sets.count do |ids: List[Int]| ids.size > 0 end
  return lower_table_arms(cx, scrutinee, node, target, sets) if tested >= TABLE_ARMS

  fx = Lowering.new_label(scrutinee.fx)
  end_label = fx.labels - 1
  value = scrutinee.slot
  trap = may_fall_through?(node)
  index = 1
  for arm in node.arms
    fx = Lowering.new_label(fx)
    skip = fx.labels - 1
    test_slot = fx.next
    fx = try lower_test(cx, fx, arm.pattern, value, skip)
    fx = fx.with(next: test_slot)
    before = fx
    fx = try bind_payload(cx, fx, arm.pattern, value)
    fx = try lower_guard(cx, fx, arm.guard, skip)
    fx = try lower_arm_body(cx, fx, arm.body, target)
    fx = leave(fx, before)
    if index < node.arms.size
      fx = Lowering.emit_at(fx, "jump", [end_label], node.span)
      fx = Lowering.place(fx, skip)
    elsif trap
      fx = Lowering.trap(fx, skip, value, node.span)
    else
      fx = Lowering.place(fx, skip)
    end

    index += 1
  end

  ok(Lowering.place(fx, end_label))
end

# A case with TABLE_ARMS or more variant arms: `jump-variant` goes by the scrutinee's variant straight to the first arm
# that can match it, past that arm's tag test, and other variants go to the first arm that can match any value. An arm
# past its tag test knows the variant, so a failed nested pattern or guard goes straight to the next arm that can match
# it. An arm that is not a single variant pattern (`_`, a literal, a Result pattern, any or-pattern, even of plain
# variants) fails to the next arm in order, so every variant arm after it keeps its tag test, which goes to the next
# arm when it fails. Arm k starts at label first + k, its code after the tag test at first + count + k, no arm matched
# at first + 2 * count (the end, or an out-of-line `no-match`), and the case ends at the label after it.
def lower_table_arms(
  cx: Lowering.Cx,
  scrutinee: Lowering.Out,
  node: Ast.CaseStmt,
  target: Int,
  sets: List[List[Int]],
) -> Result[Lowering.Fx]
  value = scrutinee.slot
  count = node.arms.size
  first = scrutinee.fx.labels
  missed = first + 2 * count
  end_label = missed + 1
  fx = scrutinee.fx.with(labels: end_label + 1)
  ids = sets.flat_map do |found: List[Int]| found end
  low = ids.min.unwrap!
  high = ids.max.unwrap!
  span = Ast.expr_span(node.value)
  # The table starts so many variants from the first one tested, whose name stands for the enum.
  from = low - ids[0]
  tested = node.arms[sets.find_index { |found: List[Int]| found.size > 0 }.unwrap!]
  fx = Lowering.emit_named(fx, "jump-variant", [value, from, high - low + 1], first_variant(tested.pattern), [span])
  for id in low..high
    fx = Lowering.emit_at(fx, "jump", [arm_label(node, sets, first, 0, id)], span)
  end

  other = arm_label(node, sets, first, 0, -1)
  if other != first
    fx = Lowering.emit_at(fx, "jump", [other], span)
  end

  index = 0
  chained = false
  for arm in node.arms
    fx = Lowering.place(fx, first + index)
    next_arm = missed
    if index + 1 < count
      next_arm = first + index + 1
    end

    test_slot = fx.next
    skip = next_arm
    case arm.pattern
      Ast.Pattern.Variant(pattern) if direct?(arm.pattern) ->
        id = sets[index][0]
        if chained
          fx = tag_test(fx, variant_name(pattern), value, next_arm, Ast.pattern_span(arm.pattern))
        end

        fx = Lowering.place(fx, first + count + index)
        skip = arm_label(node, sets, first, index + 1, id)
        fx = try test_nested(cx, fx, pattern, value, skip)
      _ ->
        fx = try lower_test(cx, fx, arm.pattern, value, skip)
        chained = true
    end

    fx = fx.with(next: test_slot)
    before = fx
    fx = try bind_payload(cx, fx, arm.pattern, value)
    fx = try lower_guard(cx, fx, arm.guard, skip)
    fx = try lower_arm_body(cx, fx, arm.body, target)
    fx = leave(fx, before)
    if index + 1 < count
      fx = Lowering.emit_at(fx, "jump", [end_label], node.span)
    end

    index += 1
  end

  if may_fall_through?(node)
    fx = Lowering.trap(fx, missed, value, node.span)
  else
    fx = Lowering.place(fx, missed)
  end

  ok(Lowering.place(fx, end_label))
end

# Whether no arm may run: the checker made the case exhaustive, but unless the last arm is `_` with no guard, a failed
# test of the last arm goes to an out-of-line `no-match` (Lowering.trap), so a checker bug fails with
# RUNTIME-CASE-NO-MATCH instead of going on with a wrong value.
def may_fall_through?(node: Ast.CaseStmt) -> Bool
  last = node.arms[node.arms.size - 1]
  case last.pattern
    Ast.Pattern.Wildcard(_) -> last.guard.some?
    _ -> true
  end
end

# The variant ids the top of a pattern can match, or [] when it may match any value: a wildcard, a literal, a Result
# pattern, or an or-pattern with such a part.
def arm_variants(cx: Lowering.Cx, pattern: Ast.Pattern) -> List[Int]
  case pattern
    Ast.Pattern.Variant(node) ->
      return [] if node.enum_name == "Result"

      [cx.variants[variant_name(node)]]
    Ast.Pattern.Or(node) ->
      ids: List[Int] = []
      for part in node.patterns
        found = arm_variants(cx, part)
        return [] if found.size == 0

        ids = ids.concat(found)
      end

      ids
    _ -> []
  end
end

# The linked name of the variant a pattern tests.
def variant_name(node: Ast.VariantPattern) -> String = "#{node.enum_name}.#{node.variant_name}"

# The name of the variant whose id arm_variants gives first.
def first_variant(pattern: Ast.Pattern) -> String
  case pattern
    Ast.Pattern.Variant(node) -> variant_name(node)
    Ast.Pattern.Or(node) -> first_variant(node.patterns[0])
    _ -> ""
  end
end

# A variant pattern of an enum, whose tag test a table can jump past.
def direct?(pattern: Ast.Pattern) -> Bool
  case pattern
    Ast.Pattern.Variant(node) -> node.enum_name != "Result"
    _ -> false
  end
end

# The label of the first arm from `from` on that can match variant `id` (-1: a variant no arm names): past the tag
# test of a variant pattern of that id, else the start of the arm; the end of the case when no arm can.
def arm_label(node: Ast.CaseStmt, sets: List[List[Int]], first: Int, from: Int, id: Int) -> Int
  count = sets.size
  at = from
  while at < count
    ids = sets[at]
    return first + at if ids.size == 0

    if ids.include?(id)
      return first + count + at if direct?(node.arms[at].pattern)

      return first + at
    end

    at += 1
  end

  first + 2 * count
end

# The body of an arm. In a case that gives a value (target is a register) the last statement is an expression, which
# is computed into the target.
def lower_arm_body(cx: Lowering.Cx, fx: Lowering.Fx, body: List[Ast.Stmt], target: Int) -> Result[Lowering.Fx]
  return lower_block(cx, fx, body) if target < 0

  last = body.size - 1
  fx = try lower_block(cx, fx, body.take(last))
  span = statement_span(body[last])
  fx = Lowering.step(fx, span)
  case body[last]
    Ast.Stmt.Case(node) ->
      done = try lower_arms(cx, fx, node, target)
      return ok(done.with(next: fx.next))
    Ast.Stmt.If(node) -> return lower_if(cx, fx, node, fx.next, target)
    _ -> fx = fx
  end

  out = try Expr.lower_expression(cx, fx, final_value(body[last]), target, true, false)
  fx = out.fx
  if out.slot != target
    fx = Lowering.emit_at(fx, "move", [target, out.slot], span)
  end

  ok(fx)
end

# The instructions that jump to skip when the value in the register does not match the pattern: the tag of a variant,
# then each nested pattern on the payload position it sits at, in order. A Result is `ok` or `error` by its own
# instructions, and the checker has made sure that a pattern of enum "Result" is matched against a Result.
def lower_test(cx: Lowering.Cx, fx: Lowering.Fx, pattern: Ast.Pattern, value: Int, skip: Int) -> Result[Lowering.Fx]
  span = Ast.pattern_span(pattern)
  case pattern
    Ast.Pattern.Wildcard(_) -> ok(fx)
    Ast.Pattern.Literal(node) -> lower_literal_test(cx, fx, node, value, skip)
    Ast.Pattern.Or(node) -> lower_or_test(cx, fx, node, value, skip)
    Ast.Pattern.Variant(node) ->
      if node.enum_name == "Result"
        fx = Lowering.alloc(fx)
        slot = fx.next - 1
        fx = Lowering.emit_at(fx, "is-ok", [slot, value], span)
        jump = "jump-if-true"
        if node.variant_name == "Ok"
          jump = "jump-if-false"
        end

        fx = Lowering.emit_at(fx, jump, [slot, skip], span)
        return test_nested(cx, fx, node, value, skip)
      end

      fx = tag_test(fx, variant_name(node), value, skip, span)
      test_nested(cx, fx, node, value, skip)
  end
end

# The test of the variant of the value in a register: a jump to skip when it is not that variant.
def tag_test(fx: Lowering.Fx, variant: String, value: Int, skip: Int, span: Source.Span) -> Lowering.Fx
  fx = Lowering.alloc(fx)
  slot = fx.next - 1
  fx = Lowering.emit_named(fx, "is-variant", [slot, value, 0], variant, [span])
  Lowering.emit_at(fx, "jump-if-false", [slot, skip], span)
end

# An or-pattern tries its patterns in order: a pattern that fails jumps to the next one, the last to skip, and one that
# matches jumps past the rest. Each pattern reuses the registers of the one before, since none binds a name.
def lower_or_test(cx: Lowering.Cx, fx: Lowering.Fx, node: Ast.OrPattern, value: Int, skip: Int) -> Result[Lowering.Fx]
  fx = Lowering.new_label(fx)
  matched = fx.labels - 1
  free = fx.next
  last = node.patterns.size - 1
  for pattern in node.patterns.take(last)
    fx = Lowering.new_label(fx)
    next_pattern = fx.labels - 1
    fx = try lower_test(cx, fx, pattern, value, next_pattern)
    fx = Lowering.emit_at(fx.with(next: free), "jump", [matched], Ast.pattern_span(pattern))
    fx = Lowering.place(fx, next_pattern)
  end

  fx = try lower_test(cx, fx, node.patterns[last], value, skip)
  ok(Lowering.place(fx.with(next: free), matched))
end

# Tests the nested patterns of a variant: each is read from its payload position into a register and tested there. The
# registers stay in use until the arm is done with its tests.
def test_nested(
  cx: Lowering.Cx,
  fx: Lowering.Fx,
  node: Ast.VariantPattern,
  value: Int,
  skip: Int,
) -> Result[Lowering.Fx]
  item = 0
  for slot in node.slots
    case slot
      Ast.Slot.Nested(inner) ->
        fx = Lowering.alloc(fx)
        part = fx.next - 1
        fx = read_payload(fx, node, part, value, item)
        fx = try lower_test(cx, fx, inner, part, skip)
      _ -> fx = fx
    end

    item += 1
  end

  ok(fx)
end

# Reads the payload position `item` of the variant in `value` into the register `target`.
def read_payload(fx: Lowering.Fx, node: Ast.VariantPattern, target: Int, value: Int, item: Int) -> Lowering.Fx
  return Lowering.emit_at(fx, "result-value", [target, value], node.span) if node.enum_name == "Result"

  Lowering.emit_at(fx, "payload", [target, value, item], node.span)
end

# A literal pattern compares with `same`. An integer that is not an Int never matches, so its arm is skipped at once.
def lower_literal_test(
  cx: Lowering.Cx,
  fx: Lowering.Fx,
  node: Ast.LiteralPattern,
  value: Int,
  skip: Int,
) -> Result[Lowering.Fx]
  imm = Ir.Imm.Nil
  uint64 = Types.uint64?(cx.types[node.id])
  case node.value
    Ast.LitValue.Whole(number) ->
      imm = Ir.Imm.Int(number)
      if uint64
        imm = Ir.Imm.UInt64(number)
      end

    Ast.LitValue.Real(number, text) -> imm = Ir.real(number, text, cx.types[node.id])
    Ast.LitValue.Text(text) -> imm = Ir.Imm.Text(text)
    Ast.LitValue.Flag(flag) -> imm = Ir.Imm.Bool(flag)
    Ast.LitValue.Nothing -> imm = Ir.Imm.Nil
    Ast.LitValue.Huge(digits) ->
      if uint64 and Types.uint64_digits_fit?(digits)
        imm = Ir.Imm.UInt64(Types.uint64_bits(digits))
      elsif digits == "-#{INT_MIN_DIGITS}" and !uint64
        imm = Ir.Imm.Int(INT_MIN)
      else
        return ok(Lowering.emit_at(fx, "jump", [skip], node.span))
      end
  end

  fx = Lowering.alloc(fx)
  slot = fx.next - 1
  fx = Lowering.emit_const(fx, slot, imm, node.span)
  fx = Lowering.emit_at(fx, "same", [slot, value, slot], node.span)
  ok(Lowering.emit_at(fx, "jump-if-false", [slot, skip], node.span))
end

# The names of a variant pattern get a register each, filled from the payload of the scrutinee (a `_` takes none). A
# nested pattern that binds names is read into a register of its own first, and its names come from that register.
def bind_payload(cx: Lowering.Cx, fx: Lowering.Fx, pattern: Ast.Pattern, value: Int) -> Result[Lowering.Fx]
  case pattern
    Ast.Pattern.Variant(node) ->
      item = 0
      for slot in node.slots
        case slot
          Ast.Slot.Bind(name, _) ->
            fx = Lowering.alloc(fx)
            target = fx.next - 1
            fx = fx.with(vars: fx.vars.put(name, target))
            fx = read_payload(fx, node, target, value, item)
          Ast.Slot.Nested(inner) ->
            if Ast.binds?(inner)
              fx = Lowering.alloc(fx)
              part = fx.next - 1
              fx = read_payload(fx, node, part, value, item)
              fx = try bind_payload(cx, fx, inner, part)
            end

          Ast.Slot.Skip -> fx = fx
        end

        item += 1
      end

    _ -> fx = fx
  end

  ok(fx)
end

# The guard of an arm, after its names are bound: the next arm is tried when it is false. Its registers are free after
# the jump, but the names stay.
def lower_guard(cx: Lowering.Cx, fx: Lowering.Fx, guard: Optional[Ast.Expr], skip: Int) -> Result[Lowering.Fx]
  case guard
    some(condition) -> Expr.lower_jump(cx, fx, condition, skip, false)
    none -> ok(fx)
  end
end

# A block of statements in a scope of its own: the names it makes and the registers it takes are gone after it.
def scoped(cx: Lowering.Cx, fx: Lowering.Fx, statements: List[Ast.Stmt]) -> Result[Lowering.Fx]
  inner = try lower_block(cx, fx, statements)
  ok(leave(inner, fx))
end

def scoped_value(cx: Lowering.Cx, fx: Lowering.Fx, statements: List[Ast.Stmt], target: Int) -> Result[Lowering.Fx]
  inner = try lower_arm_body(cx, fx, statements, target)
  ok(leave(inner, fx))
end

# Closes a scope: the names and the register count go back to what they were when it opened.
def leave(fx: Lowering.Fx, before: Lowering.Fx) -> Lowering.Fx = fx.with(vars: before.vars, next: before.next)

def final_expression?(statement: Ast.Stmt) -> Bool
  case statement
    Ast.Stmt.Expression(_) -> true
    _ -> false
  end
end

# The case on the last line of a block when the checker made it a value: it recorded the type of the case.
def final_case(cx: Lowering.Cx, statements: List[Ast.Stmt]) -> Optional[Ast.CaseStmt]
  return none if statements.size == 0

  case statements[statements.size - 1]
    Ast.Stmt.Case(node) if Ast.arms_end_with_values?(node) ->
      return none if Types.unknown?(cx.types[node.id])

      some(node)
    _ -> none
  end
end

# Whether the last statement of a block is an if, or a case that final_case leaves, that the checker made a value: each
# branch then returns its value, as at the end of a def.
def valued_branches?(cx: Lowering.Cx, statements: List[Ast.Stmt]) -> Bool
  return false if statements.empty?

  case statements[statements.size - 1]
    Ast.Stmt.If(node) -> !Types.unknown?(cx.types[node.id])
    Ast.Stmt.Case(node) -> !Types.unknown?(cx.types[node.id])
    _ -> false
  end
end

def final_value(statement: Ast.Stmt) -> Ast.Expr
  case statement
    Ast.Stmt.Expression(node) -> node.value
    _ -> Ast.Expr.Literal(Ast.Literal(id: 0, value: Ast.LitValue.Nothing, span: statement_span(statement)))
  end
end

# The span of a statement node.
def statement_span(statement: Ast.Stmt) -> Source.Span
  case statement
    Ast.Stmt.Binding(node) -> node.span
    Ast.Stmt.Return(node) -> node.span
    Ast.Stmt.Expression(node) -> node.span
    Ast.Stmt.If(node) -> node.span
    Ast.Stmt.While(node) -> node.span
    Ast.Stmt.For(node) -> node.span
    Ast.Stmt.Control(node) -> node.span
    Ast.Stmt.Case(node) -> node.span
  end
end
