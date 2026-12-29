## Expressions and calls. Every function takes the register to compute into (want, or -1 for a new one) and returns the
## register that holds the value. The registers above it are free again, except the one returned when none was asked
## for.
##
## A method call or a field access that names a builtin is not rewritten in compiler/: the lowering reads its Resolved
## and lowers the synthetic node it describes.

import Model from "../catalog/builtin_model"
import Builtins from "../catalog/builtins"
import State from "../check/check_state"
import Defaults from "../check/defaults"
import Formats from "../check/check_format"
import Spec from "../check/format_spec"
import Ast from "../syntax/ast"
import AstWalk from "../syntax/ast_walk"
import Names from "../syntax/prelude_name"
import Source from "../syntax/source"
import Types from "../syntax/types"
import Ir from "ir"
import Data from "lower_data"
import Program from "lower_program"
import Scans from "lower_scan"
import Lowering from "lower_state"
import {
  CODEC_BUILTINS, CODEC_MEMBERS, CODEC_NAME, CONCAT_PARTS, ENUM_NAME, ENUM_PARSE, FLOAT_OPS, INTERPOLATED_PARTS,
  INT_MIN, INT_MIN_DIGITS, INT_OPS, NATIVE_LAYOUTS, STRING_OPS, UINT64_OPS, VM_BUILTINS,
} from "lower_tables"

## Lowers an expression into the register want (-1: any). void allows a Void value (a statement, a completion); known
## skips the type check of an item whose list or map, or payload whose some(...) or ok(...), was checked as a whole.
def lower_expression(
  cx: Lowering.Cx,
  fx: Lowering.Fx,
  expr: Ast.Expr,
  want: Int,
  void: Bool,
  known: Bool,
) -> Result[Lowering.Out]
  case expr
    Ast.Expr.Call(node) ->
      return lower_optional(cx, fx, node, want, void, true, false) if known and optional_call?(node)

      lower_call(cx, fx, node, want, void, known and ok_call?(node), false)
    Ast.Expr.Binary(node) ->
      try typed(cx, expr, known)
      lower_binary(cx, fx, node, want)
    Ast.Expr.Name(node) ->
      try typed(cx, expr, known)
      lower_name(fx, node, want)
    Ast.Expr.Literal(node) ->
      try typed(cx, expr, known)
      lower_literal(cx, fx, node, want)
    Ast.Expr.ConstRef(node) ->
      try typed(cx, expr, known)
      lower_const_read(cx, fx, node, want)
    Ast.Expr.RegexLit(node) ->
      # A literal in a function body is a constant that lowering.agc made for it; in a constant it is its call.
      hoisted = Scans.regex_constant(node)
      if cx.reads.has_key?(hoisted)
        return lower_const_read(cx, fx, Ast.ConstRef(id: node.id, name: hoisted, span: node.span), want)
      end

      lower_expression(cx, fx, node.call, want, false, known)
    Ast.Expr.EagLit(node) -> lower_expression(cx, fx, node.call, want, false, known)
    Ast.Expr.Unary(node) -> lower_unary_checked(cx, fx, expr, node, want, known)
    Ast.Expr.FieldAccess(node) -> lower_field_checked(cx, fx, expr, node, want, void, known)
    Ast.Expr.MethodCall(node) if cx.built.has_key?(node.id) -> cx.build_value.call(cx, fx, node, want)
    Ast.Expr.MethodCall(node) -> lower_method_checked(cx, fx, expr, node, want, void, known)
    Ast.Expr.Typed(node) ->
      try Lowering.require_type(cx, node.target, false, node.type)
      lower_expression(cx, fx, node.target, want, false, false)
    Ast.Expr.TypeName(node) -> lower_type_name(cx, fx, node, want)
    Ast.Expr.Interpolation(node) -> lower_interpolation(cx, fx, node, want)
    Ast.Expr.Try(node) ->
      try Lowering.require_type(cx, expr, void, Lowering.type_of(cx, expr))
      lower_try(cx, fx, node, want)
    Ast.Expr.Invoke(node) ->
      try Lowering.require_type(cx, expr, void, Lowering.type_of(cx, expr))
      lower_invoke(cx, fx, node, want)
    Ast.Expr.ListLit(node) ->
      try typed(cx, expr, known)
      Data.lower_list(cx, fx, node, want)
    Ast.Expr.MapLit(node) ->
      try typed(cx, expr, known)
      Data.lower_map(cx, fx, node, want)
    Ast.Expr.EnumConstructor(node) ->
      try typed(cx, expr, known)
      Data.lower_enum(cx, fx, node.enum_name, node.variant_name, node.args, node.span, want, false)
    Ast.Expr.Construct(node) ->
      try typed(cx, expr, known)
      Data.lower_struct(cx, fx, node, want)
    Ast.Expr.Update(node) ->
      try typed(cx, expr, known)
      Data.lower_update(cx, fx, node, want)
    Ast.Expr.Index(node) ->
      try typed(cx, expr, known)
      lower_index(cx, fx, node, want)
    Ast.Expr.FunctionRef(node) ->
      try typed(cx, expr, known)
      lower_function_ref(cx, fx, node, want)
    Ast.Expr.BlockLit(node) ->
      try typed(cx, expr, known)
      lower_block_lit(cx, fx, node, want)
    Ast.Expr.Case(node) ->
      try typed(cx, expr, known)
      cx.case_value.call(cx, fx, node, want)
  end
end

## Lowers a call of a function or builtin by name. checked is set for the call made from a resolved method call, whose
## type check was the method call's own; tail makes it a `tail-call` (a return of a call of a function of the program).
def lower_call(
  cx: Lowering.Cx,
  fx: Lowering.Fx,
  written: Ast.Call,
  want: Int,
  void: Bool,
  checked: Bool,
  tail: Bool,
) -> Result[Lowering.Out]
  node = written
  case cx.slots.get(written.id)
    some(slots) -> node = Defaults.bound(written, slots)
    none ->
      # Only error(...) keeps its named arguments, the fields of its Error; any other call has its slots.
      if written.named.size > 0 and written.name != "error"
        return error(Lowering.internal(cx, "lower: a call with named arguments has no slots", written.span))
      end
  end

  if node.name == "format"
    out = try lower_format(cx, fx, node, want)
    return ok(out.with(fx: Lowering.emit_at(out.fx, "return", [out.slot], node.span))) if tail

    return ok(out)
  end

  span = node.span
  count = node.args.size
  form = Builtins.call_ref(node.name, count, Ast.block_call?(node))
  key = ""
  target = cx.instance_at.get(node.id, node.name)
  prelude = form.ok? and Builtins.prelude_form?(form.unwrap!)
  if prelude
    # A builtin written in the prelude is an ordinary call of its function (the checker chose which), and never a tail
    # call: the VM reports a runtime error of the callee at the frame of this call.
    target = Names.prelude_name(cx.bodies[node.id])
  elsif form.ok?
    key = form.unwrap!.implementation
  elsif cx.host_functions.has_key?(target)
    key = cx.host_functions[target]
  end

  if key == "Task.await"
    key = try await_key(cx, node, checked, count)
  elsif key == "Native.load" and node.entry
    key = "Native.load_declared"
  elsif key == "Task.monitor" and task_ref?(Lowering.type_of(cx, node.args[0]))
    # A monitor through a TaskRef (Task.current) does not observe a crash: only the holder of the Task[R] can await it.
    key = "Task.monitor_ref"
  elsif form.ok? and CODEC_BUILTINS.include?(node.name)
    return lower_codec(cx, fx, node, key, want, void, checked, tail)
  elsif optional_call?(node)
    return lower_optional(cx, fx, Defaults.in_parameter_order(node), want, void, checked, tail)
  end

  host = cx.host_functions.has_key?(target)
  builtin = host or (key != "" and VM_BUILTINS.include?(key))
  return error(Lowering.unsupported(cx, "the builtin #{node.name}", span)) if form.ok? and !builtin and !prelude

  if !builtin and !cx.functions.has_key?(target)
    return error(Lowering.unsupported(cx, "the call to #{node.name}", span))
  end

  if !checked
    expr = Ast.Expr.Call(node)
    try Lowering.require_type(cx, expr, void, Lowering.type_of(cx, expr))
  end

  listed = concat_literal(key, node)
  if listed.some?
    list = listed.unwrap!
    try typed(cx, node.args[0], false)
    spans = [span].concat(list.elements.map do |part: Ast.Expr| Ast.expr_span(part) end)
    out = try lower_bytes_parts(cx, fx, [span, list.span], list.elements, spans, want)
    return ok(out.with(fx: Lowering.emit_at(out.fx, "return", [out.slot], span))) if tail

    return ok(out)
  end

  fx = Lowering.step(fx, span)
  saved = fx.next
  made = Lowering.window(fx, want)
  fx = made.fx
  base = made.slot
  fill = cx.fills.get(cx.instance_at.get(node.id, node.name))
  shape = Defaults.Shape(required: count, total: count, fn_last: false)
  # A builtin or prelude form with defaults; `builtin` and `prelude` are true only when the form exists.
  defaulted = form.ok? and (builtin or prelude) and Builtins.defaulted?(form.unwrap!)
  if fill.some?
    shape = fill.unwrap!.shape
  elsif defaulted
    shape = Defaults.builtin_shape(form.unwrap!)
  end

  total = shape.total
  # The struct builtins of Native and Native.callback take a type name as its layout code or signature (no defaults:
  # one argument per parameter).
  laid_out = builtin and NATIVE_LAYOUTS.include?(key)
  if laid_out
    node = Defaults.in_parameter_order(node)
  end

  index = 0
  if node.slots.size > 0
    fx = try lower_bound_arguments(cx, fx, node, fill, form, defaulted, shape, base)
    index = total
  end

  while index < total
    fx = Lowering.alloc(fx.with(next: base + index))
    if laid_out and type_name?(node.args[index])
      arg = node.args[index]
      fx = try emit_layout(cx, fx, Lowering.type_of(cx, arg), Ast.expr_span(arg))
    elsif node.named.size > 0
      # error(message, kind: ...): the Error record, which the builtin error then places.
      out = try Data.lower_error_record(cx, fx, node, fx.next - 1)
      fx = out.fx
    elsif ok_call?(node)
      # The check of Result[T], this call's or that of the value holding it, covers T: a check at each level of nested
      # ok(...) walks the whole type below it, quadratic in the depth.
      out = try lower_expression(cx, fx, node.args[0], fx.next - 1, false, true)
      fx = out.fx
    elsif defaulted
      out = try lower_builtin_argument(cx, fx, node, form.unwrap!, shape, index)
      fx = out.fx
    else
      out = try lower_argument(cx, fx, node, fill, shape, index)
      fx = out.fx
    end

    index += 1
  end

  spans = builtin_spans(node, shape)
  if laid_out and key == "Native.put_struct"
    # The VM gets the layout of the value's struct as a fourth argument, with the span of the value.
    fx = Lowering.alloc(fx.with(next: base + total))
    value_span = Ast.expr_span(node.args[2])
    fx = try emit_layout(cx, fx, Lowering.type_of(cx, node.args[2]), value_span)
    spans = spans.push(value_span)
    total += 1
  end

  if builtin
    fx = Lowering.emit_builtin(fx, base, key, total, spans)
    if tail
      fx = Lowering.emit_at(fx, "return", [base], span)
    end
  elsif prelude
    # The span of each argument follows the span of the call, so the VM can name the argument a prelude function
    # rejects (docs/vm/03-ir-and-bytecode.md).
    fx = Lowering.emit_named(fx, "call", [base, 0], target, builtin_spans(node, shape))
  else
    op = "call"
    if tail
      op = "tail-call"
    end

    fx = Lowering.emit_named(fx, op, [base, 0], target, [span])
  end

  if want >= 0
    if base != want
      fx = Lowering.emit_at(fx, "move", [want, base], span)
    end

    return ok(Lowering.Out(fx: fx.with(next: saved), slot: want))
  end

  ok(Lowering.Out(fx: fx.with(next: base + 1), slot: base))
end

## The state with a jump to label when the Bool condition is `on`. An `and`, `or` or `not` jumps from each of
## its operands instead of making its Bool first; it charges the same steps. The registers it takes are free after.
def lower_jump(cx: Lowering.Cx, fx: Lowering.Fx, condition: Ast.Expr, label: Int, on: Bool) -> Result[Lowering.Fx]
  case condition
    Ast.Expr.Binary(node) ->
      if node.op == "and" or node.op == "or"
        try typed(cx, condition, false)
        fx = Lowering.step(fx, node.span)
        if (node.op == "and") == on
          fx = Lowering.new_label(fx)
          past = fx.labels - 1
          fx = try lower_jump(cx, fx, node.left, past, !on)
          fx = try lower_jump(cx, fx, node.right, label, on)
          return ok(Lowering.place(fx, past))
        end

        fx = try lower_jump(cx, fx, node.left, label, on)
        return lower_jump(cx, fx, node.right, label, on)
      end

    Ast.Expr.Unary(node) ->
      if node.op == "not"
        try typed(cx, condition, false)
        return lower_jump(cx, Lowering.step(fx, node.span), node.operand, label, !on)
      end

    _ -> fx = fx
  end

  kept = fx.next
  value = try lower_expression(cx, fx, condition, -1, false, false)
  op = "jump-if-false"
  if on
    op = "jump-if-true"
  end

  ok(Lowering.emit_at(value.fx, op, [value.slot, label], Ast.expr_span(condition)).with(next: kept))
end

private

# The methods of a codec. A codec is a Codec.Info record at run time (Type.codec, Data.lower_codec): its name is the
# type argument of JSON.decode and its members are what Type.members gives. decode is JSON.decode of the source and
# the name, schema is JSON.schema of the name, encode and from are their JSON builtin of the value alone (the struct of
# a value names itself), and members is the field of the record. The receiver is computed first, as the first argument
# of any call is, into the register after the one the builtin takes first.
def lower_codec(
  cx: Lowering.Cx,
  fx: Lowering.Fx,
  node: Ast.Call,
  key: String,
  want: Int,
  void: Bool,
  checked: Bool,
  tail: Bool,
) -> Result[Lowering.Out]
  if !checked
    expr = Ast.Expr.Call(node)
    try Lowering.require_type(cx, expr, void, Lowering.type_of(cx, expr))
  end

  span = node.span
  saved = fx.next
  out = try codec_value(cx, fx, node, key)
  fx = out.fx
  base = out.slot
  if tail
    fx = Lowering.emit_at(fx, "return", [base], span)
  end

  if want >= 0
    if base != want
      fx = Lowering.emit_at(fx, "move", [want, base], span)
    end

    return ok(Lowering.Out(fx: fx.with(next: saved), slot: want))
  end

  ok(Lowering.Out(fx: fx.with(next: base + 1), slot: base))
end

# A call of the builtin some or none.
def optional_call?(node: Ast.Call) -> Bool
  (node.name == "some" or node.name == "none") and Builtins.ref(node.name, node.args.size).ok?
end

# A call of the builtin ok with a value.
def ok_call?(node: Ast.Call) -> Bool = node.name == "ok" and node.args.size == 1 and Builtins.ref("ok", 1).ok?

# some(x) and none: a value of the builtin enum Optional (Program.OPTIONAL), made by an `enum` instruction. The check
# of Optional[T] covers T, so the payload is lowered as known: a check at each level of nested some(...) walks the
# whole type below it, quadratic in the depth.
def lower_optional(
  cx: Lowering.Cx,
  fx: Lowering.Fx,
  node: Ast.Call,
  want: Int,
  void: Bool,
  checked: Bool,
  tail: Bool,
) -> Result[Lowering.Out]
  if !checked
    expr = Ast.Expr.Call(node)
    try Lowering.require_type(cx, expr, void, Lowering.type_of(cx, expr))
  end

  variant = "None"
  if node.name == "some"
    variant = "Some"
  end

  out = try Data.lower_enum(cx, fx, "Optional", variant, node.args, node.span, want, true)
  return ok(out.with(fx: Lowering.emit_at(out.fx, "return", [out.slot], node.span))) if tail

  ok(out)
end

# format(...): its text parts and one conversion per argument, joined with `concat` as an interpolation is. A %s or
# %d with no width and no flag is the text of the value; any other conversion is a call of a Format builtin.
def lower_format(cx: Lowering.Cx, fx: Lowering.Fx, node: Ast.Call, want: Int) -> Result[Lowering.Out]
  span = node.span
  fx = Lowering.step(fx, span)
  saved = fx.next
  made = Lowering.target(fx, want)
  fx = made.fx
  dst = made.slot
  pieces = Formats.pieces_of(node)
  arg = 1
  index = 0
  while index < pieces.size
    slot = dst
    if index > 0
      fx = Lowering.alloc(fx)
      slot = fx.next - 1
    end

    case pieces[index]
      Spec.Piece.Text(text) -> fx = Lowering.emit_const(fx, slot, Ir.Imm.Text(text), span)
      Spec.Piece.Convert(conversion) ->
        fx = try lower_conversion(cx, fx, conversion, node.args[arg], slot)
        arg += 1
    end

    if index > 0
      fx = Lowering.emit_at(fx, "concat", [dst, dst, slot], span)
      fx = fx.with(next: slot)
    end

    index += 1
  end

  ok(Lowering.Out(fx: Lowering.release(fx, saved, want, dst), slot: dst))
end

# One conversion of format into slot: the value of the argument in a new register, then its text, or the call of
# Format.int, Format.float or Format.text with the numbers of the conversion after it (the precision of a %f, the
# width, and the flags: 1 for `-`, 2 for `0`, 4 for hex).
def lower_conversion(
  cx: Lowering.Cx,
  fx: Lowering.Fx,
  conversion: Spec.Conversion,
  arg: Ast.Expr,
  slot: Int,
) -> Result[Lowering.Fx]
  span = Ast.expr_span(arg)
  saved = fx.next
  fx = Lowering.alloc(fx)
  base = fx.next - 1
  out = try lower_expression(cx, fx, arg, base, false, false)
  fx = out.fx
  kind = conversion.kind
  if kind == "s" or Spec.bare?(conversion)
    fx = try text_of(fx, Lowering.static_type(cx, arg), base, span)
  end

  if !Spec.bare?(conversion) and !(kind == "s" and conversion.width == 0)
    flags = 0
    if conversion.left
      flags += 1
    end

    if conversion.zero
      flags += 2
    end

    numbers = [conversion.width, flags]
    key = "Format.text"
    if kind == "f"
      key = "Format.float"
      precision = conversion.precision
      if precision < 0
        precision = 6
      end

      numbers = [precision, conversion.width, flags]
    elsif kind == "d" or kind == "x"
      key = "Format.int"
      if kind == "x"
        numbers = [conversion.width, flags + 4]
      end
    end

    spans = [span, span]
    for number in numbers
      fx = Lowering.alloc(fx)
      fx = Lowering.emit_const(fx, fx.next - 1, Ir.Imm.Int(number), span)
      spans = spans.push(span)
    end

    fx = Lowering.emit_builtin(fx, base, key, numbers.size + 1, spans)
  end

  if base != slot
    fx = Lowering.emit_at(fx, "move", [slot, base], span)
  end

  ok(fx.with(next: saved))
end

# The value of a lower_codec call, in a new register: a method of a codec, whose receiver is the first argument.
def codec_value(cx: Lowering.Cx, fx: Lowering.Fx, node: Ast.Call, key: String) -> Result[Lowering.Out]
  if node.name == "Codec.members" or node.name == "Codec.schema"
    fx = Lowering.alloc(Lowering.step(fx, node.span))
    base = fx.next - 1
    codec = try lower_expression(cx, fx, node.args[0], base, false, false)
    if node.name == "Codec.members"
      fx = Lowering.emit_at(codec.fx, "field", [base, base, CODEC_MEMBERS], node.span)
    else
      fx = Lowering.emit_at(codec.fx, "field", [base, base, CODEC_NAME], node.span)
      fx = Lowering.emit_builtin(fx, base, key, 1, [node.span, Ast.expr_span(node.args[0])])
    end

    return ok(Lowering.Out(fx: fx, slot: base))
  end

  # codec.decode(source, strict: flag) takes a third register for the flag: JSON.decode(source, name, flag). The
  # arguments run in source order (node.slots gives the parameter of each), each into the register of its parameter.
  ordered = Defaults.in_parameter_order(node)
  fx = Lowering.alloc(Lowering.alloc(Lowering.step(fx, node.span)))
  if node.args.size == 3
    fx = Lowering.alloc(fx)
  end

  base = fx.next - node.args.size
  registers = [base + 1, base, base + 2]
  for index in 0...node.args.size
    param = index
    if node.slots.size > 0
      param = node.slots[index]
    end

    out = try lower_expression(cx, fx, node.args[index], registers[param], false, false)
    fx = out.fx
  end

  spans = [node.span, Ast.expr_span(ordered.args[1])]
  count = 1
  if key == "JSON.decode"
    spans = spans.push(Ast.expr_span(ordered.args[0]))
    count = node.args.size
    fx = Lowering.emit_at(fx, "field", [base + 1, base + 1, CODEC_NAME], node.span)
  end

  if node.args.size == 3
    spans = spans.push(Ast.expr_span(ordered.args[2]))
  end

  ok(Lowering.Out(fx: Lowering.emit_builtin(fx, base, key, count, spans), slot: base))
end

# The arguments of a call with named arguments (Ast.Call.slots), which run in source order: the registers of all the
# parameters are taken first, then the defaults of the parameters left out are put in (constants, so their order does
# not matter), each with its scratch registers above its own, then each argument goes to the register of its parameter
# with its scratch registers above the window, so no argument overwrites one put in before it.
def lower_bound_arguments(
  cx: Lowering.Cx,
  fx: Lowering.Fx,
  node: Ast.Call,
  fill: Optional[Lowering.Fill],
  form: Result[Model.Builtin],
  defaulted: Bool,
  shape: Defaults.Shape,
  base: Int,
) -> Result[Lowering.Fx]
  total = shape.total
  current = fx
  for param in 0...total
    current = Lowering.alloc(current.with(next: base + param))
  end

  for param in 0...total
    next if Defaults.argument_for(shape, node.slots, node.args.size, param) >= 0

    here = current.with(next: base + param + 1)
    if defaulted
      out = try lower_builtin_default(cx, here, node, form.unwrap!.parameters[param].default)
      current = out.fx
    else
      out = try lower_default(cx, here, node, fill.unwrap!, param)
      current = out.fx
    end
  end

  top = base + total
  for index in 0...node.args.size
    out = try lower_expression(cx, current.with(next: top), node.args[index], base + node.slots[index], false, false)
    current = out.fx
  end

  ok(current.with(next: top))
end

# The value of parameter param of a call: the argument that fills it, or its default value. A function with defaults
# gets all its arguments at the call site, so the bytecode and the VM know nothing about defaults.
def lower_argument(
  cx: Lowering.Cx,
  fx: Lowering.Fx,
  node: Ast.Call,
  fill: Optional[Lowering.Fill],
  shape: Defaults.Shape,
  param: Int,
) -> Result[Lowering.Out]
  source = Defaults.argument_for(shape, node.slots, node.args.size, param)
  return lower_expression(cx, fx, node.args[source], fx.next - 1, false, false) if source >= 0

  lower_default(cx, fx, node, fill.unwrap!, param)
end

# The same for a builtin form with defaults: the default is the one of the parameter in its catalog row.
def lower_builtin_argument(
  cx: Lowering.Cx,
  fx: Lowering.Fx,
  node: Ast.Call,
  form: Model.Builtin,
  shape: Defaults.Shape,
  param: Int,
) -> Result[Lowering.Out]
  source = Defaults.argument_for(shape, node.slots, node.args.size, param)
  return lower_expression(cx, fx, node.args[source], fx.next - 1, false, false) if source >= 0

  lower_builtin_default(cx, fx, node, form.parameters[param].default)
end

# The spans of a builtin call for the VM: the call's, then each argument's, in the order of the parameters; a default
# has the span of the call.
def builtin_spans(node: Ast.Call, shape: Defaults.Shape) -> List[Source.Span]
  return [node.span].concat(node.args.map do |arg: Ast.Expr| Ast.expr_span(arg) end) if shape.total == node.args.size

  spans = [node.span]
  param = 0
  while param < shape.total
    source = Defaults.argument_for(shape, node.slots, node.args.size, param)
    if source >= 0
      spans = spans.push(Ast.expr_span(node.args[source]))
    else
      spans = spans.push(node.span)
    end

    param += 1
  end

  spans
end

# The default of a builtin parameter, a constant built the way its literal is (an empty Bytes as `"".bytes`).
def lower_builtin_default(
  cx: Lowering.Cx,
  fx: Lowering.Fx,
  node: Ast.Call,
  value: Model.Default,
) -> Result[Lowering.Out]
  Data.lower_catalog_default(cx, fx, value, node.id, node.span, fx.next - 1)
end

# A default is an expression of the file that declares the function, so it is lowered with that file's index (the
# spans of its instructions point into that file) and the file of the call comes back after it.
def lower_default(
  cx: Lowering.Cx,
  fx: Lowering.Fx,
  node: Ast.Call,
  fill: Lowering.Fill,
  param: Int,
) -> Result[Lowering.Out]
  case fill.params[param].default
    some(value) ->
      here = cx.with(file: fill.file)
      out = try lower_expression(here, Lowering.in_file(fx, fill.file), value, fx.next - 1, false, false)
      ok(Lowering.Out(fx: out.fx.with(file: fx.file), slot: out.slot))
    none -> error(Lowering.internal(cx, "lower: a missing argument has no default", node.span))
  end
end

# The type of an expression must be one the VM holds, unless the item was checked with its list.
def typed(cx: Lowering.Cx, expr: Ast.Expr, known: Bool) -> Result[Bool]
  return ok(true) if known

  Lowering.require_type(cx, expr, false, Lowering.type_of(cx, expr))
end

def type_name?(expr: Ast.Expr) -> Bool
  case expr
    Ast.Expr.TypeName(_) -> true
    _ -> false
  end
end

# The layout code ("{N:CODES}") of the C struct TYPE as a constant in the last register taken. TYPE is the struct that
# the checker resolved (for a type name, an alias gives the struct it names), and the checker lets only a C struct of
# an extern block through, so a missing layout is LOWER-INTERNAL.
def emit_layout(cx: Lowering.Cx, fx: Lowering.Fx, type: Types.Type, span: Source.Span) -> Result[Lowering.Fx]
  layout = ""
  if Types.is?(type, "Struct") or Types.is?(type, "Opaque")
    layout = cx.layouts.get(Types.name(type), "")
  end

  if layout == ""
    return error(Lowering.internal(cx, "lower: no C struct layout or callback for #{Types.to_text(type)}", span))
  end

  ok(Lowering.emit_const(fx, fx.next - 1, Ir.Imm.Text(layout), span))
end

# The key of a Task.await: Task.await_result when the task's result is a Result, because the VM turns a crash into an
# error value then. A call made from a method call has no type of its own.
def await_key(cx: Lowering.Cx, node: Ast.Call, checked: Bool, count: Int) -> Result[String]
  type = Lowering.type_of(cx, Ast.Expr.Call(node))
  if checked or Types.unknown?(type)
    return error(Lowering.internal(cx, "lower: Task.await has no checked type", node.span))
  end

  if count == 2
    type = Types.args(type)[0]
  end

  return ok("Task.await_result") if Types.is?(type, "Result")

  ok("Task.await")
end

def task_ref?(type: Types.Type) -> Bool = Types.is?(type, "Opaque") and Types.name(type) == "TaskRef"

def lower_name(fx: Lowering.Fx, node: Ast.NameRef, want: Int) -> Result[Lowering.Out]
  fx = Lowering.step(fx, node.span)
  slot = Lowering.lookup(fx, node.name)
  if want >= 0
    fx = Lowering.emit_at(fx, "move", [want, slot], node.span)
    return ok(Lowering.Out(fx: fx, slot: want))
  end

  ok(Lowering.Out(fx: fx, slot: slot))
end

def lower_literal(cx: Lowering.Cx, fx: Lowering.Fx, node: Ast.Literal, want: Int) -> Result[Lowering.Out]
  value = Ir.Imm.Nil
  uint64 = Types.uint64?(cx.types[node.id])
  case node.value
    Ast.LitValue.Whole(number) ->
      value = Ir.Imm.Int(number)
      if uint64
        value = Ir.Imm.UInt64(number)
      end

    Ast.LitValue.Real(number, text) -> value = Ir.real(number, text, cx.types[node.id])
    Ast.LitValue.Text(text) -> value = Ir.Imm.Text(text)
    Ast.LitValue.Flag(flag) -> value = Ir.Imm.Bool(flag)
    Ast.LitValue.Nothing -> value = Ir.Imm.Nil
    Ast.LitValue.Huge(digits) ->
      return error(Lowering.internal(cx, "lower: integer literal out of range", node.span)) if !uint64

      value = Ir.Imm.UInt64(Types.uint64_bits(digits))
  end

  fx = Lowering.step(fx, node.span)
  made = Lowering.target(fx, want)
  ok(Lowering.Out(fx: Lowering.emit_const(made.fx, made.slot, value, node.span), slot: made.slot))
end

# A read of a module constant: the literal itself, or the slot of the Globals table the entry filled.
def lower_const_read(cx: Lowering.Cx, fx: Lowering.Fx, node: Ast.ConstRef, want: Int) -> Result[Lowering.Out]
  fx = Lowering.step(fx, node.span)
  made = Lowering.target(fx, want)
  read = cx.reads.get(node.name)
  return error(Lowering.internal(cx, "lower: constant #{node.name} has no slot", node.span)) if read.none?

  case read.unwrap!
    Lowering.Read.Literal(value) -> fx = Lowering.emit_const(made.fx, made.slot, value, node.span)
    Lowering.Read.Slot -> fx = Lowering.emit_named(made.fx, "global", [made.slot, 0], node.name, [node.span])
  end

  ok(Lowering.Out(fx: fx, slot: made.slot))
end

# A type name as a value (JSON.decode(Person, text)): the name as a string, for a struct the VM can decode. The type
# the checker recorded there names it: an alias gives the struct or enum it names, and a List or Map type the struct
# that stands for it (Program.json_list_name).
def lower_type_name(cx: Lowering.Cx, fx: Lowering.Fx, node: Ast.TypeName, want: Int) -> Result[Lowering.Out]
  name = node.name
  type = Lowering.type_of(cx, Ast.Expr.TypeName(node))
  if Types.is?(type, "List") or Types.is?(type, "Map") or (Types.is?(type, "Struct") and Types.args(type).size > 0)
    name = Program.json_list_name(type)
  elsif Types.is?(type, "Struct") or Types.is?(type, "Enum")
    name = Types.name(type)
  end

  if !cx.json_types.include?(name)
    return error(Lowering.unsupported(cx, "the type #{Types.display_name(name)}", node.span))
  end

  fx = Lowering.step(fx, node.span)
  made = Lowering.target(fx, want)
  fx = Lowering.emit_const(made.fx, made.slot, json_imm(cx, type, name), node.span)
  ok(Lowering.Out(fx: fx, slot: made.slot))
end

# What the VM finds the JSON type `type` by: its name, or its entry in the type table where a name may stand for
# several types (typed_json).
def json_imm(cx: Lowering.Cx, type: Types.Type, name: String) -> Ir.Imm
  return Ir.Imm.Text(name) if !cx.typed_json

  Ir.Imm.Type(json_target(type, name))
end

# The type of a JSON.decode target as the type table names it: a List or Map target by the struct that stands for it.
def json_target(type: Types.Type, name: String) -> Types.Type
  return Types.Type.Struct(name, []) if Types.is?(type, "List") or Types.is?(type, "Map")

  type
end

# -9223372036854775808 is the only negative literal whose positive part does not fit an Int, so it is one `const`.
def lower_unary_checked(
  cx: Lowering.Cx,
  fx: Lowering.Fx,
  expr: Ast.Expr,
  node: Ast.Unary,
  want: Int,
  known: Bool,
) -> Result[Lowering.Out]
  case node.operand
    Ast.Expr.Literal(literal) ->
      case literal.value
        Ast.LitValue.Huge(digits) ->
          return lower_min_int(fx, node, literal, want) if node.op == "minus" and digits == INT_MIN_DIGITS

        Ast.LitValue.Whole(number) ->
          # -0 where a UInt64 is expected: the checker folded the minus into the literal.
          zero = node.op == "minus" and number == 0
          return lower_zero_uint64(fx, node, literal, want) if zero and Types.uint64?(Lowering.type_of(cx, expr))

        _ -> fx = fx
      end

    _ -> fx = fx
  end

  try typed(cx, expr, known)
  lower_unary(cx, fx, node, want)
end

def lower_zero_uint64(fx: Lowering.Fx, node: Ast.Unary, literal: Ast.Literal, want: Int) -> Result[Lowering.Out]
  fx = Lowering.step(Lowering.step(fx, node.span), literal.span)
  made = Lowering.target(fx, want)
  ok(Lowering.Out(fx: Lowering.emit_const(made.fx, made.slot, Ir.Imm.UInt64(0), node.span), slot: made.slot))
end

def lower_min_int(fx: Lowering.Fx, node: Ast.Unary, literal: Ast.Literal, want: Int) -> Result[Lowering.Out]
  fx = Lowering.step(Lowering.step(fx, node.span), literal.span)
  made = Lowering.target(fx, want)
  ok(Lowering.Out(fx: Lowering.emit_const(made.fx, made.slot, Ir.Imm.Int(INT_MIN), node.span), slot: made.slot))
end

def lower_unary(cx: Lowering.Cx, fx: Lowering.Fx, node: Ast.Unary, want: Int) -> Result[Lowering.Out]
  fx = Lowering.step(fx, node.span)
  saved = fx.next
  made = Lowering.target(fx, want)
  fx = made.fx
  operand = try lower_expression(cx, fx, node.operand, -1, false, false)
  type = Lowering.type_of(cx, node.operand)
  op = "neg-i"
  if node.op == "not"
    op = "not"
  elsif Types.is?(type, "Float") or Types.is?(type, "Float32")
    op = "neg-f"
  end

  fx = Lowering.emit_at(operand.fx, op, [made.slot, operand.slot], node.op_span)
  fx = narrowed(fx, made.slot, type, node.op_span)
  ok(Lowering.Out(fx: Lowering.release(fx, saved, want, made.slot), slot: made.slot))
end

# After an operation on a narrow integer type, which the VM runs on Ints: the result goes through the type's
# to_<type>!, which halts with RUNTIME-INTEGER-OVERFLOW at the operator when the type does not hold it. A remainder
# always fits.
def narrowed(fx: Lowering.Fx, slot: Int, type: Types.Type, span: Source.Span) -> Lowering.Fx
  return fx if !Types.narrow_int?(type)

  Lowering.emit_builtin(fx, slot, "Int.to_#{Types.tag(type).downcase}!", 1, [span, span])
end

def lower_binary(cx: Lowering.Cx, fx: Lowering.Fx, node: Ast.Binary, want: Int) -> Result[Lowering.Out]
  fx = Lowering.step(fx, node.span)
  saved = fx.next
  made = Lowering.target(fx, want)
  fx = made.fx
  dst = made.slot
  op = node.op
  if op == "dot-dot" or op == "dot-dot-dot"
    fx = Lowering.alloc(fx)
    window = fx.next - 1
    left = try lower_expression(cx, fx, node.left, window, false, false)
    right_at = Lowering.alloc(left.fx)
    right = try lower_expression(cx, right_at, node.right, right_at.next - 1, false, false)
    exclusive = 0
    if op == "dot-dot-dot"
      exclusive = 1
    end

    fx = Lowering.emit_at(right.fx, "range", [dst, window, exclusive], node.op_span)
  elsif op == "and" or op == "or"
    fx = Lowering.new_label(fx)
    end_label = fx.labels - 1
    left = try lower_expression(cx, fx, node.left, dst, false, false)
    jump = "jump-if-false"
    if op == "or"
      jump = "jump-if-true"
    end

    fx = Lowering.emit_at(left.fx, jump, [dst, end_label], node.op_span)
    right = try lower_expression(cx, fx, node.right, dst, false, false)
    fx = Lowering.place(right.fx, end_label)
  elsif Types.is?(Lowering.type_of(cx, node.left), "Bytes")
    fx = try lower_bytes_operator(cx, fx, node, dst)
  elsif op == "plus" and Types.is?(Lowering.type_of(cx, node.left), "List")
    # xs + ys is List.concat: a new list, both operands unchanged.
    window = try bytes_call(cx, fx, "List.concat", node.left, node.right, node.op_span)
    fx = Lowering.emit_at(window.fx, "move", [dst, window.slot], node.op_span)
  elsif op == "multiply" and Types.is?(Lowering.type_of(cx, node.left), "String")
    # String * Int is a call: the VM checks the count and the size of the result (String.multiply, vm/strings.c).
    window = try bytes_call(cx, fx, "String.multiply", node.left, node.right, node.op_span)
    fx = Lowering.emit_at(window.fx, "move", [dst, window.slot], node.op_span)
  elsif Types.is?(Lowering.type_of(cx, node.left), "Optional")
    fx = try lower_deep_equality(cx, fx, node, dst, "Optional.equal")
  elsif (op == "equal" or op == "not-equal") and deep_equality?(Lowering.type_of(cx, node.left))
    fx = try lower_deep_equality(cx, fx, node, dst, "Value.equal")
  else
    ops = INT_OPS
    side = Lowering.type_of(cx, node.left)
    if Types.is?(side, "Float") or Types.is?(side, "Float32")
      # A Float32 runs the Float opcodes: the VM rounds the result of two Float32s to binary32 (vm/interp.c).
      ops = FLOAT_OPS
    elsif Types.uint64?(side)
      ops = UINT64_OPS
    elsif Types.is?(side, "String")
      ops = STRING_OPS
    end

    left = try lower_expression(cx, fx, node.left, -1, false, false)
    right = try lower_expression(cx, left.fx, node.right, -1, false, false)
    fx = right.fx
    if op == "equal"
      fx = Lowering.emit_at(fx, "eq", [dst, left.slot, right.slot], node.op_span)
    elsif op == "not-equal"
      fx = Lowering.emit_at(fx, "ne", [dst, left.slot, right.slot], node.op_span)
    elsif op == "greater" or op == "greater-equal"
      fx = Lowering.emit_at(fx, ops[op], [dst, right.slot, left.slot], node.op_span)
    else
      fx = Lowering.emit_at(fx, ops[op], [dst, left.slot, right.slot], node.op_span)
      if ["plus", "minus", "multiply", "divide"].include?(op)
        fx = narrowed(fx, dst, side, node.op_span)
      end
    end
  end

  ok(Lowering.Out(fx: Lowering.release(fx, saved, want, dst), slot: dst))
end

# An operator on two Bytes is a call of a builtin: the VM's `eq`, `ne` and `concat` do not take a Bytes (the value
# is outside equal_values, which the interpreter keeps small). `+` is Bytes.plus, `==` Bytes.equal and `!=` its
# negation. The operands go to two new registers, where the call reads them and leaves its result in the first.
def lower_bytes_operator(cx: Lowering.Cx, fx: Lowering.Fx, node: Ast.Binary, dst: Int) -> Result[Lowering.Fx]
  chain = plus_chain(cx, node)
  if chain.size > 1
    # a + b + c: the inner `+` nodes keep their steps, and one Bytes.concat.parts joins the operands.
    parts = [chain.last.left].concat(chain.reverse.map do |plus: Ast.Binary| plus.right end)
    spans = [node.op_span].concat(parts.map do |part: Ast.Expr| Ast.expr_span(part) end)
    steps = chain.drop(1).map do |plus: Ast.Binary| plus.span end
    out = try lower_bytes_parts(cx, fx, steps, parts, spans, -1)
    return ok(Lowering.emit_at(out.fx, "move", [dst, out.slot], node.op_span))
  end

  key = "Bytes.plus"
  if node.op == "equal" or node.op == "not-equal"
    key = "Bytes.equal"
  end

  window = try bytes_call(cx, fx, key, node.left, node.right, node.op_span)
  return ok(Lowering.emit_at(window.fx, "not", [dst, window.slot], node.op_span)) if node.op == "not-equal"

  ok(Lowering.emit_at(window.fx, "move", [dst, window.slot], node.op_span))
end

# The `+` nodes of a left-nested a + b + c on Bytes, outermost first, at most CONCAT_PARTS - 1 of them; a longer chain
# leaves the rest as the left operand of the last node.
def plus_chain(cx: Lowering.Cx, node: Ast.Binary) -> List[Ast.Binary]
  return [] if node.op != "plus"

  chain = [node]
  while chain.size < CONCAT_PARTS - 1
    case chain.last.left
      Ast.Expr.Binary(inner) ->
        return chain if inner.op != "plus" or !Types.is?(Lowering.type_of(cx, inner.left), "Bytes")

        chain = chain.push(inner)
      _ -> return chain
    end
  end

  chain
end

# True for a type whose == is the deep equality of the VM: anything but a primitive or a Range, which `eq` compares
# (Bytes and Optional have their own builtins). The checker lets only types with equality reach here.
def deep_equality?(type: Types.Type) -> Bool
  for flat in ["Int", "Float", "Float32", "Bool", "String", "Nil", "Range"]
    return false if Types.is?(type, flat)
  end

  return false if Types.sized_int?(type)

  true
end

# == and != on two values that `eq` does not take call a builtin of the deep equality of the VM: Optional.equal for
# two Optionals (it answers `x == none` without a walk), Value.equal for lists, maps, sets, Results, structs and
# enums. != is the negation of the call.
def lower_deep_equality(
  cx: Lowering.Cx,
  fx: Lowering.Fx,
  node: Ast.Binary,
  dst: Int,
  key: String,
) -> Result[Lowering.Fx]
  window = try bytes_call(cx, fx, key, node.left, node.right, node.op_span)
  op = "move"
  if node.op == "not-equal"
    op = "not"
  end

  ok(Lowering.emit_at(window.fx, op, [dst, window.slot], node.op_span))
end

# The call of a builtin on two operands: both are lowered into consecutive new registers, and the call leaves its
# result in the first, which is the slot of the Out. span is the span of the call.
def bytes_call(
  cx: Lowering.Cx,
  fx: Lowering.Fx,
  key: String,
  first: Ast.Expr,
  second: Ast.Expr,
  span: Source.Span,
) -> Result[Lowering.Out]
  fx = Lowering.alloc(fx)
  window = fx.next - 1
  left = try lower_expression(cx, fx, first, window, false, false)
  right_at = Lowering.alloc(left.fx)
  right = try lower_expression(cx, right_at, second, right_at.next - 1, false, false)
  spans = [span, Ast.expr_span(first), Ast.expr_span(second)]
  ok(Lowering.Out(fx: Lowering.emit_builtin(right.fx, window, key, 2, spans), slot: window))
end

def lower_field(cx: Lowering.Cx, fx: Lowering.Fx, node: Ast.FieldAccess, want: Int) -> Result[Lowering.Out]
  fx = Lowering.step(fx, node.span)
  saved = fx.next
  made = Lowering.target(fx, want)
  fx = try lower_field_read(cx, made.fx, node.target, node.name, made.slot, node.span)
  ok(Lowering.Out(fx: Lowering.release(fx, saved, want, made.slot), slot: made.slot))
end

# Reads a field of target into dst. In a chain (a.b.c) the struct in the middle goes to dst too: the next read
# overwrites it, which shows a VM that nobody reads it again.
def lower_field_read(
  cx: Lowering.Cx,
  fx: Lowering.Fx,
  target: Ast.Expr,
  name: String,
  dst: Int,
  span: Source.Span,
) -> Result[Lowering.Fx]
  want = -1
  if field_read?(cx, target)
    want = dst
  end

  source = try lower_expression(cx, fx, target, want, false, false)
  info = cx.structs[Types.name(Lowering.static_type(cx, target))]
  ok(Lowering.emit_at(source.fx, "field", [dst, source.slot, info.positions[name]], span))
end

# True for an expression that lower_field lowers. Any other target could write dst before it has read the variable
# that dst is.
def field_read?(cx: Lowering.Cx, expr: Ast.Expr) -> Bool
  case expr
    Ast.Expr.FieldAccess(node) -> node.safe.none? and cx.resolved.get(node.id).none?
    Ast.Expr.Index(node) ->
      case cx.resolved.get(node.id)
        some(State.Resolved.Field(_)) -> true
        _ -> false
      end

    _ -> false
  end
end

def lower_index(cx: Lowering.Cx, fx: Lowering.Fx, node: Ast.IndexAccess, want: Int) -> Result[Lowering.Out]
  case cx.resolved.get(node.id)
    some(State.Resolved.Field(name)) ->
      access = Ast.FieldAccess(
        id: node.id,
        target: node.target,
        name: name,
        name_span: Ast.expr_span(node.index),
        span: node.span,
      )

      return lower_field(cx, fx, access, want)
    _ -> fx = fx
  end

  fx = Lowering.step(fx, node.span)
  saved = fx.next
  made = Lowering.target(fx, want)
  builtin = Builtins.index_builtin(Lowering.static_type(cx, node.target))
  if builtin != ""
    # Bytes.at halts at the index argument, as list-get does.
    window = try bytes_call(cx, made.fx, builtin, node.target, node.index, node.span)
    fx = Lowering.emit_at(window.fx, "move", [made.slot, window.slot], node.span)
    return ok(Lowering.Out(fx: Lowering.release(fx, saved, want, made.slot), slot: made.slot))
  end

  items = try lower_expression(cx, made.fx, node.target, -1, false, false)
  index = try lower_expression(cx, items.fx, node.index, -1, false, false)
  op = "list-get"
  if Types.is?(Lowering.static_type(cx, node.target), "Map")
    op = "map-get"
  end

  fx = Lowering.emit_at(index.fx, op, [made.slot, items.slot, index.slot], Ast.expr_span(node.index))
  ok(Lowering.Out(fx: Lowering.release(fx, saved, want, made.slot), slot: made.slot))
end

def lower_try(cx: Lowering.Cx, fx: Lowering.Fx, node: Ast.TryExpr, want: Int) -> Result[Lowering.Out]
  fx = Lowering.step(fx, node.span)
  saved = fx.next
  made = Lowering.target(fx, want)
  operand = try lower_expression(cx, made.fx, node.operand, -1, false, false)
  # A try in the block of a Lazy method returns its error to the terminal, which ends the pipeline with it.
  op = "try"
  if cx.step_tries.include?(node.id)
    op = "try-step"
  end

  fx = Lowering.emit_at(operand.fx, op, [made.slot, operand.slot], node.span)
  ok(Lowering.Out(fx: Lowering.release(fx, saved, want, made.slot), slot: made.slot))
end

# A string with #{...} parts: the first part goes to the result register, each later one to a new register that is
# joined on with `concat`. A part that is not a String is converted with `to-text`.
def lower_interpolation(cx: Lowering.Cx, fx: Lowering.Fx, node: Ast.Interpolation, want: Int) -> Result[Lowering.Out]
  span = node.span
  fx = Lowering.step(fx, span)
  saved = fx.next
  made = Lowering.target(fx, want)
  fx = made.fx
  dst = made.slot
  if node.parts.size == 0
    fx = Lowering.emit_const(fx, dst, Ir.Imm.Text(""), span)
  else
    fx = try lower_part(cx, fx, node.parts[0], dst, span)
    index = 1
    while index < node.parts.size
      fx = Lowering.alloc(fx)
      slot = fx.next - 1
      fx = try lower_part(cx, fx, node.parts[index], slot, span)
      fx = Lowering.emit_at(fx, "concat", [dst, dst, slot], span)
      fx = fx.with(next: slot)
      index += 1
    end
  end

  ok(Lowering.Out(fx: Lowering.release(fx, saved, want, dst), slot: dst))
end

def lower_part(cx: Lowering.Cx, fx: Lowering.Fx, part: Ast.Part, slot: Int, span: Source.Span) -> Result[Lowering.Fx]
  case part
    Ast.Part.Text(text) -> ok(Lowering.emit_const(fx, slot, Ir.Imm.Text(text), span))
    Ast.Part.Code(code) ->
      out = try lower_expression(cx, fx, code, slot, false, false)
      text_of(out.fx, Lowering.static_type(cx, code), slot, span)
  end
end

# The conversion of a value in slot to its text, unless it is a String already.
def text_of(fx: Lowering.Fx, type: Types.Type, slot: Int, span: Source.Span) -> Result[Lowering.Fx]
  return ok(fx) if Types.is?(type, "String")

  ok(Lowering.emit_at(fx, "to-text", [slot, slot], span))
end

# &name, or &Time.now_ms: a builtin is the prelude function that calls it, which the checker chose by the id of the
# reference.
def lower_function_ref(cx: Lowering.Cx, fx: Lowering.Fx, node: Ast.FunctionRef, want: Int) -> Result[Lowering.Out]
  fx = Lowering.step(fx, node.span)
  name = cx.instance_at.get(node.id, node.name)
  if cx.bodies.has_key?(node.id)
    name = Names.prelude_name(cx.bodies[node.id])
  end

  if cx.host_functions.has_key?(name)
    what = "a function reference to host module function \"#{cx.host_functions[name]}\""
    return error(Lowering.unsupported(cx, what, node.span))
  end

  ok(lower_closure(fx, name, 0, [], node.span, want))
end

# A block: the names it reads that are in scope here are copied into the registers just before a `closure` instruction,
# which makes the function value from them; the block itself becomes a function of the table (cx.block).
def lower_block_lit(cx: Lowering.Cx, fx: Lowering.Fx, node: Ast.BlockLit, want: Int) -> Result[Lowering.Out]
  fx = Lowering.step(fx, node.span)
  captured: List[String] = []
  for name in referenced_names(node.body)
    if Lowering.lookup(fx, name) >= 0
      captured = captured.push(name)
    end
  end

  index = fx.block_count
  fx = try cx.block.call(cx, fx, node, captured)
  slots = captured.map do |name: String| Lowering.lookup(fx, name) end
  ok(lower_closure(fx, Lowering.BLOCK_NAME, index, slots, node.span, want))
end

def lower_invoke(cx: Lowering.Cx, fx: Lowering.Fx, node: Ast.Invoke, want: Int) -> Result[Lowering.Out]
  fx = Lowering.step(fx, node.span)
  saved = fx.next
  made = Lowering.window(fx, want)
  fx = made.fx
  base = made.slot
  target = try lower_expression(cx, fx, node.target, base, false, false)
  finish_invoke(cx, target.fx, node.args, node.span, saved, base, want)
end

# `s.name(args)` for an Fn field: the field is read into the callee register, then called as `.call(args)` is.
def lower_field_call(cx: Lowering.Cx, fx: Lowering.Fx, node: Ast.MethodCall, want: Int) -> Result[Lowering.Out]
  fx = Lowering.step(fx, node.span)
  saved = fx.next
  made = Lowering.window(fx, want)
  fx = made.fx
  base = made.slot
  fx = try lower_field_read(cx, fx, node.target, node.name, base, node.name_span)
  finish_invoke(cx, fx.with(next: base + 1), node.args, node.span, saved, base, want)
end

def field_call?(resolved: State.Resolved) -> Bool
  case resolved
    State.Resolved.FieldCall -> true
    _ -> false
  end
end

# The arguments go in the registers after the callee at base, then call-value; the result is moved to want, or stays
# in base.
def finish_invoke(
  cx: Lowering.Cx,
  fx: Lowering.Fx,
  args: List[Ast.Expr],
  span: Source.Span,
  saved: Int,
  base: Int,
  want: Int,
) -> Result[Lowering.Out]
  index = 1
  while index <= args.size
    fx = Lowering.alloc(fx.with(next: base + index))
    out = try lower_expression(cx, fx, args[index - 1], fx.next - 1, false, false)
    fx = out.fx
    index += 1
  end

  fx = Lowering.emit_at(fx, "call-value", [base, args.size], span)
  if want >= 0
    if base != want
      fx = Lowering.emit_at(fx, "move", [want, base], span)
    end

    return ok(Lowering.Out(fx: fx.with(next: saved), slot: want))
  end

  ok(Lowering.Out(fx: fx.with(next: base + 1), slot: base))
end

# A closure with at most one captured register is built in the result register itself; otherwise the registers are
# copied to a window first. index is the number of the block in the unit, or 0 for a named function.
def lower_closure(
  fx: Lowering.Fx,
  name: String,
  index: Int,
  slots: List[Int],
  span: Source.Span,
  want: Int,
) -> Lowering.Out
  if want >= 0 and slots.size <= 1
    for slot in slots
      fx = Lowering.emit_at(fx, "move", [want, slot], span)
    end

    return Lowering.Out(fx: Lowering.emit_named(fx, "closure", [want, index], name, [span]), slot: want)
  end

  saved = fx.next
  fx = Lowering.alloc(fx)
  base = fx.next - 1
  at = 0
  while at < slots.size
    to = base
    if at > 0
      fx = Lowering.alloc(fx)
      to = fx.next - 1
    end

    fx = Lowering.emit_at(fx, "move", [to, slots[at]], span)
    at += 1
  end

  fx = Lowering.emit_named(fx, "closure", [base, index], name, [span])
  if want >= 0
    fx = Lowering.emit_at(fx, "move", [want, base], span)
    return Lowering.Out(fx: fx.with(next: saved), slot: want)
  end

  Lowering.Out(fx: fx.with(next: base + 1), slot: base)
end

# The resolution of a method call, or of a field access that names a builtin: it takes the type check of the call
# itself.
def lower_method_checked(
  cx: Lowering.Cx,
  fx: Lowering.Fx,
  expr: Ast.Expr,
  node: Ast.MethodCall,
  want: Int,
  void: Bool,
  known: Bool,
) -> Result[Lowering.Out]
  if node.safe.some?
    member = Ast.Expr.MethodCall(node.with(target: safe_target(cx, node.id, node.target), safe: none))
    return lower_safe(cx, fx, node.id, node.target, member, node.span, want)
  end

  resolved = cx.resolved.get(node.id)
  if resolved.some?
    try Lowering.require_type(cx, expr, void, Lowering.type_of(cx, expr))
    return lower_field_call(cx, fx, node, want) if field_call?(resolved.unwrap!)

    named = node.named
    return lower_resolved(cx, fx, node.target, node.args, named, node.span, node.id, resolved.unwrap!, want, void)
  end

  try typed(cx, expr, known)
  error(Lowering.unsupported(cx, "this expression", node.span))
end

def lower_field_checked(
  cx: Lowering.Cx,
  fx: Lowering.Fx,
  expr: Ast.Expr,
  node: Ast.FieldAccess,
  want: Int,
  void: Bool,
  known: Bool,
) -> Result[Lowering.Out]
  if node.safe.some?
    member = Ast.Expr.FieldAccess(node.with(target: safe_target(cx, node.id, node.target), safe: none))
    return lower_safe(cx, fx, node.id, node.target, member, node.span, want)
  end

  resolved = cx.resolved.get(node.id)
  if resolved.some?
    try Lowering.require_type(cx, expr, void, Lowering.type_of(cx, expr))
    return lower_resolved(cx, fx, node.target, [], [], node.span, node.id, resolved.unwrap!, want, void)
  end

  try typed(cx, expr, known)
  lower_field(cx, fx, node, want)
end

# The name that the value inside the Optional of `target&.member` has while the member is lowered.
def safe_name(id: Int) -> String = "&.#{id}"

# The receiver of the member of `target&.member`: the value inside the Optional, a register of its own that safe_name
# names.
def safe_target(cx: Lowering.Cx, id: Int, target: Ast.Expr) -> Ast.Expr
  target_id = Ast.expr_id(target)
  span = Ast.expr_span(target)
  name = Ast.Expr.Name(Ast.NameRef(id: target_id, name: safe_name(id), span: span))
  inner = Types.item(Lowering.type_of(cx, target))
  Ast.Expr.Typed(Ast.TypedTarget(id: target_id, target: name, type: inner, span: span))
end

# target&.member: the target is lowered once; with `some(v)` the member (which reads v) is lowered into the result, as
# `some` of it unless it is an Optional itself (flat_safe), and with `none` the result is `none` and the member's
# arguments are not run.
def lower_safe(
  cx: Lowering.Cx,
  fx: Lowering.Fx,
  id: Int,
  target: Ast.Expr,
  member: Ast.Expr,
  span: Source.Span,
  want: Int,
) -> Result[Lowering.Out]
  fx = Lowering.step(fx, span)
  saved = fx.next
  made = Lowering.target(fx, want)
  dst = made.slot
  source = try lower_expression(cx, made.fx, target, -1, false, false)
  fx = Lowering.new_label(source.fx)
  absent = fx.labels - 1
  fx = Lowering.new_label(fx)
  done = fx.labels - 1
  fx = Lowering.alloc(fx)
  test = fx.next - 1
  fx = Lowering.emit_named(fx, "is-variant", [test, source.slot, 0], "Optional.Some", [span])
  fx = Lowering.emit_at(fx, "jump-if-false", [test, absent], span)
  if Types.is?(Lowering.type_of(cx, member), "Void")
    return lower_safe_void(cx, fx, id, source.slot, member, span, absent, test, dst, want, saved)
  end

  inside = test
  fx = Lowering.emit_at(fx, "payload", [inside, source.slot, 0], span)
  names = fx.vars
  fx = fx.with(vars: names.put(safe_name(id), inside))
  if cx.flat_safe.include?(id)
    out = try lower_expression(cx, fx, member, dst, false, false)
    fx = out.fx
  else
    fx = Lowering.alloc(fx)
    value = fx.next - 1
    out = try lower_expression(cx, fx, member, value, false, false)
    fx = Lowering.emit_named(out.fx, "enum", [dst, value, 0], "Optional.Some", [span])
  end

  fx = Lowering.emit_at(fx.with(vars: names), "jump", [done], span)
  fx = Lowering.place(fx, absent)
  fx = Lowering.emit_named(fx, "enum", [dst, dst, 0], "Optional.None", [span])
  fx = Lowering.place(fx, done)
  ok(Lowering.Out(fx: Lowering.release(fx, saved, want, dst), slot: dst))
end

# The `some` branch of a member that gives nothing: it runs, and the result is Void on both branches.
def lower_safe_void(
  cx: Lowering.Cx,
  fx: Lowering.Fx,
  id: Int,
  source: Int,
  member: Ast.Expr,
  span: Source.Span,
  absent: Int,
  inside: Int,
  dst: Int,
  want: Int,
  saved: Int,
) -> Result[Lowering.Out]
  fx = Lowering.emit_at(fx, "payload", [inside, source, 0], span)
  names = fx.vars
  fx = fx.with(vars: names.put(safe_name(id), inside))
  out = try lower_expression(cx, fx, member, -1, true, false)
  fx = Lowering.place(out.fx.with(vars: names), absent)
  fx = Lowering.emit_const(fx, dst, Ir.Imm.Void, span)
  ok(Lowering.Out(fx: Lowering.release(fx, saved, want, dst), slot: dst))
end

# What the synthetic node of the checker becomes. The receiver is checked already, with the type the resolution
# carries.
def lower_resolved(
  cx: Lowering.Cx,
  fx: Lowering.Fx,
  receiver: Ast.Expr,
  args: List[Ast.Expr],
  named: List[Ast.NamedArg],
  span: Source.Span,
  id: Int,
  resolved: State.Resolved,
  want: Int,
  void: Bool,
) -> Result[Lowering.Out]
  case resolved
    State.Resolved.Self(type) ->
      try Lowering.require_type(cx, receiver, false, type)
      lower_expression(cx, fx, receiver, want, false, false)
    State.Resolved.Text(type) -> lower_text(cx, fx, receiver, type, span, want)
    State.Resolved.Inspect(type) -> lower_inspect(cx, fx, receiver, type, span, want)
    State.Resolved.Members(fields) -> Data.lower_members(cx, fx, fields, span, want)
    State.Resolved.Codec(name, fields) ->
      Data.lower_codec(cx, fx, json_imm(cx, Types.item(cx.types[id]), name), fields, span, want)
    State.Resolved.Values(name, variants) -> Data.lower_values(cx, fx, name, variants, span, want)
    State.Resolved.FieldName(name) ->
      made = Lowering.target(Lowering.step(fx, span), want)
      ok(Lowering.Out(fx: Lowering.emit_const(made.fx, made.slot, Ir.Imm.Text(name), span), slot: made.slot))
    State.Resolved.Field(_) -> error(Lowering.internal(cx, "a comptime field is lowered with its index access", span))
    State.Resolved.VariantName -> lower_variant_name(cx, fx, receiver, span, want)
    State.Resolved.Parse(name, first) -> lower_parse(cx, fx, name, first, args.concat(named_values(named)), span, want)
    State.Resolved.FieldCall -> error(Lowering.internal(cx, "a field call is lowered with its method call", span))
    State.Resolved.Call(name, type) ->
      literal = literal_text(receiver)
      if name == "String.bytes" and args.empty? and literal.some?
        return lower_literal_bytes(fx, span, literal.unwrap!, want)
      end

      if name == "String.bytes" and args.empty?
        case receiver
          Ast.Expr.Interpolation(node) ->
            if node.parts.size > 0 and node.parts.size <= INTERPOLATED_PARTS
              return lower_interpolated_bytes(cx, fx, span, node, want)
            end

          _ -> nil
        end
      end

      target = Ast.TypedTarget(id: Ast.expr_id(receiver), target: receiver, type: type, span: Ast.expr_span(receiver))
      call = Ast.Call(
        id: id,
        name: name,
        args: [Ast.Expr.Typed(target)].concat(args),
        piped: false,
        parenthesized: false,
        span: span,
        named: named,
      )

      lower_call(cx, fx, call, want, void, true, false)
    State.Resolved.TypeCall(name, _) ->
      call = Ast.Call(id: id, name: name, args: args, piped: false, parenthesized: false, span: span, named: named)
      lower_call(cx, fx, call, want, void, true, false)
  end
end

# `value.name` on an enum value: the name of its variant, which Enum.name reads off the value.
def lower_variant_name(
  cx: Lowering.Cx,
  fx: Lowering.Fx,
  receiver: Ast.Expr,
  span: Source.Span,
  want: Int,
) -> Result[Lowering.Out]
  fx = Lowering.step(fx, span)
  saved = fx.next
  made = Lowering.window(fx, want)
  base = made.slot
  fx = Lowering.alloc(made.fx.with(next: base))
  value = try lower_expression(cx, fx, receiver, base, false, false)
  fx = Lowering.emit_builtin(value.fx, base, ENUM_NAME, 1, [span, Ast.expr_span(receiver)])
  ok(window_result(fx, saved, base, want, span))
end

# `Type.parse(text)`: Enum.parse takes the id of a variant of the enum (which tells the variants), the written name of
# the enum for the message, and the text.
def lower_parse(
  cx: Lowering.Cx,
  fx: Lowering.Fx,
  enum_name: String,
  first: String,
  args: List[Ast.Expr],
  span: Source.Span,
  want: Int,
) -> Result[Lowering.Out]
  fx = Lowering.step(fx, span)
  saved = fx.next
  made = Lowering.window(fx, want)
  base = made.slot
  fx = Lowering.alloc(Lowering.alloc(Lowering.alloc(made.fx.with(next: base))))
  fx = Lowering.emit_variant_const(fx, base, "#{enum_name}.#{first}", span)
  fx = Lowering.emit_const(fx, base + 1, Ir.Imm.Text(Types.display_name(enum_name)), span)
  text = try lower_expression(cx, fx, args[0], base + 2, false, false)
  spans = [span, span, span, Ast.expr_span(args[0])]
  ok(window_result(Lowering.emit_builtin(text.fx, base, ENUM_PARSE, 3, spans), saved, base, want, span))
end

# The values of the named arguments, in the order written.
def named_values(named: List[Ast.NamedArg]) -> List[Ast.Expr] = named.map do |arg: Ast.NamedArg| arg.value end

# The result of a builtin called in a window of registers that starts at base: in want when the caller gave a register,
# else in base.
def window_result(fx: Lowering.Fx, saved: Int, base: Int, want: Int, span: Source.Span) -> Lowering.Out
  if want >= 0
    if base != want
      fx = Lowering.emit_at(fx, "move", [want, base], span)
    end

    return Lowering.Out(fx: fx.with(next: saved), slot: want)
  end

  Lowering.Out(fx: fx.with(next: base + 1), slot: base)
end

# The literal node when the expression is a string literal with no interpolation, whose text lowering knows.
def literal_text(expr: Ast.Expr) -> Optional[Ast.Literal]
  case expr
    Ast.Expr.Literal(node) ->
      case node.value
        Ast.LitValue.Text(_) -> some(node)
        _ -> none
      end

    _ -> none
  end
end

# `"text".bytes` on a literal: one Bytes constant, which the VM makes once when it loads the program, in place of a
# String constant and a String.bytes call that copies it on each run. The call and the literal keep their steps.
def lower_literal_bytes(fx: Lowering.Fx, span: Source.Span, literal: Ast.Literal, want: Int) -> Result[Lowering.Out]
  text = ""
  case literal.value
    Ast.LitValue.Text(value) -> text = value
    _ -> text = ""
  end

  fx = Lowering.step(Lowering.step(fx, span), literal.span)
  made = Lowering.target(fx, want)
  ok(Lowering.Out(fx: Lowering.emit_const(made.fx, made.slot, Ir.Imm.Bytes(text), span), slot: made.slot))
end

# `"a#{b}c".bytes` with at most INTERPOLATED_PARTS parts: the parts go to a window of registers as they are, and one
# builtin writes their text into the Bytes, so no String is made for a part or for the whole. The call and the
# interpolation keep their steps.
def lower_interpolated_bytes(
  cx: Lowering.Cx,
  fx: Lowering.Fx,
  span: Source.Span,
  node: Ast.Interpolation,
  want: Int,
) -> Result[Lowering.Out]
  fx = Lowering.step(Lowering.step(fx, span), node.span)
  saved = fx.next
  base = fx.next
  spans = [span]
  index = 0
  for part in node.parts
    fx = Lowering.alloc(fx.with(next: base + index))
    slot = fx.next - 1
    case part
      Ast.Part.Text(text) -> fx = Lowering.emit_const(fx, slot, Ir.Imm.Text(text), node.span)
      Ast.Part.Code(code) ->
        out = try lower_expression(cx, fx, code, slot, false, false)
        fx = out.fx
    end

    spans = spans.push(node.span)
    index += 1
  end

  fx = Lowering.emit_builtin(fx, base, "String.interpolated.bytes", node.parts.size, spans)
  if want >= 0
    fx = Lowering.emit_at(fx, "move", [want, base], span)
    return ok(Lowering.Out(fx: fx.with(next: saved), slot: want))
  end

  ok(Lowering.Out(fx: fx.with(next: base + 1), slot: base))
end

# The list literal of `Bytes.concat([a, b])` when it has 1 to CONCAT_PARTS items.
def concat_literal(key: String, node: Ast.Call) -> Optional[Ast.ListLit]
  return none if key != "Bytes.concat" or node.args.size != 1

  case node.args[0]
    Ast.Expr.ListLit(list) -> return some(list) if list.elements.size > 0 and list.elements.size <= CONCAT_PARTS
    _ -> nil
  end

  none
end

# Bytes joined from a few parts by one Bytes.concat.parts, which reads them from a window of registers: no List of the
# parts and no Bytes in between. steps are the steps of the nodes that the call stands for; spans is the span of the
# call and then each part's.
def lower_bytes_parts(
  cx: Lowering.Cx,
  fx: Lowering.Fx,
  steps: List[Source.Span],
  parts: List[Ast.Expr],
  spans: List[Source.Span],
  want: Int,
) -> Result[Lowering.Out]
  for at in steps
    fx = Lowering.step(fx, at)
  end

  saved = fx.next
  base = fx.next
  index = 0
  for part in parts
    fx = Lowering.alloc(fx.with(next: base + index))
    out = try lower_expression(cx, fx, part, fx.next - 1, false, false)
    fx = out.fx
    index += 1
  end

  fx = Lowering.emit_builtin(fx, base, "Bytes.concat.parts", parts.size, spans)
  if want >= 0
    fx = Lowering.emit_at(fx, "move", [want, base], spans[0])
    return ok(Lowering.Out(fx: fx.with(next: saved), slot: want))
  end

  ok(Lowering.Out(fx: fx.with(next: base + 1), slot: base))
end

# to_s on a value: the interpolation of one part.
def lower_text(
  cx: Lowering.Cx,
  fx: Lowering.Fx,
  receiver: Ast.Expr,
  type: Types.Type,
  span: Source.Span,
  want: Int,
) -> Result[Lowering.Out]
  fx = Lowering.step(fx, span)
  saved = fx.next
  made = Lowering.target(fx, want)
  try Lowering.require_type(cx, receiver, false, type)
  out = try lower_expression(cx, made.fx, receiver, made.slot, false, false)
  fx = try text_of(out.fx, type, made.slot, span)
  ok(Lowering.Out(fx: Lowering.release(fx, saved, want, made.slot), slot: made.slot))
end

def lower_inspect(
  cx: Lowering.Cx,
  fx: Lowering.Fx,
  receiver: Ast.Expr,
  type: Types.Type,
  span: Source.Span,
  want: Int,
) -> Result[Lowering.Out]
  fx = Lowering.step(fx, span)
  saved = fx.next
  made = Lowering.target(fx, want)
  try Lowering.require_type(cx, receiver, false, type)
  operand = try lower_expression(cx, made.fx, receiver, -1, false, false)
  fx = Lowering.emit_at(operand.fx, "inspect", [made.slot, operand.slot], span)
  ok(Lowering.Out(fx: Lowering.release(fx, saved, want, made.slot), slot: made.slot))
end

# The names a block's body reads, in the order of their first read: the walk collects every name and sorts them by
# where they start in the source, which is the order the lowering finds them in.
def referenced_names(body: List[Ast.Stmt]) -> List[String]
  work: List[AstWalk.Node] = body.map do |stmt: Ast.Stmt| AstWalk.Node.Stmt(stmt) end
  reads: List[Ast.NameRef] = []
  at = 0
  while at < work.size
    node = work[at]
    at += 1
    case node
      AstWalk.Node.Expr(expr) -> reads = push_name(reads, expr)
      AstWalk.Node.Stmt(_) -> reads = reads
    end

    work = work.concat(AstWalk.children(node))
  end

  ordered = reads.sort_by do |read: Ast.NameRef| read.span.start.offset end
  seen: Set[String] = Set.new([])
  names: List[String] = []
  for read in ordered
    if !seen.include?(read.name)
      seen = seen.add(read.name)
      names = names.push(read.name)
    end
  end

  names
end

def push_name(reads: List[Ast.NameRef], expr: Ast.Expr) -> List[Ast.NameRef]
  case expr
    Ast.Expr.Name(read) -> reads.push(read)
    _ -> reads
  end
end
