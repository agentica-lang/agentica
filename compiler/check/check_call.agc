## Calls and constructions: a call of a builtin or of a
## function of the program, an enum variant, a struct construction and a struct update.

import Model from "../catalog/builtin_model"
import Builtins from "../catalog/builtins"
import {CALLABLE_NAMES, ENTRIES, METHOD_RECORDS, PRELUDE_ONLY, RECORDS} from "../catalog/builtins"
import Linker from "../modules/linker"
import Ast from "../syntax/ast"
import Source from "../syntax/source"
import T from "../syntax/types"
import Args from "check_args"
import Durations from "check_duration"
import Help from "check_help"
import Tables from "check_tables"
import Names from "check_names"
import Named from "check_named"
import Rules from "check_rules"
import State from "check_state"
import Stmt from "check_stmt"
import Templates from "comptime_templates"
import Types from "check_types"
import Defaults from "defaults"
import Derivations from "derivations"

## Checks a call written by name: a builtin (and, for a piped call, that its method form is not the better one) or a
## function of the program.
def check_call(cx: State.Cx, st: State.St, node: Ast.Call, expected: T.Type) -> Result[State.Out]
  entry = ENTRIES.get(node.name)
  return check_plain_call(cx, st, node, expected) if entry.none? or (PRELUDE_ONLY.include?(node.name) and !cx.prelude)

  try reader_given_value(cx, st, node)
  out = try Rules.check_builtin_call(cx, st, node, expected, entry.unwrap!)
  if node.piped
    try check_pipe_method(cx, out.st, node, entry.unwrap!)
  end

  ok(out)
end

## Checks the call of the function of a derivation of the type, `User.row_schema`: the struct's name binds its type
## parameter (`given`), which no argument and no expected type need to show.
def check_type_call(
  cx: State.Cx,
  st: State.St,
  node: Ast.Call,
  expected: T.Type,
  given: Map[String, T.Type],
) -> Result[State.Out]
  check_function_call(cx, st, node, expected, given)
end

## Checks Enum.Variant(args): the arguments against the payload types, with the enum's type arguments taken from the
## expected type or from the arguments. named is the arguments written with names, which a variant does not take.
def check_enum_constructor(
  cx: State.Cx,
  st: State.St,
  enum_name: String,
  variant_name: String,
  args: List[Ast.Expr],
  named: Int,
  span: Source.Span,
  expected: T.Type,
) -> Result[State.Out]
  definition = cx.enums.get(enum_name)
  if definition.none?
    if cx.aliases.has_key?(enum_name)
      underlying = try Types.alias_target_text(cx, st, enum_name)
      variant = "#{T.display_name(enum_name)}.#{variant_name}"
      return error(
        State.fail_help(
          cx,
          st,
          "CHECK-UNKNOWN-TYPE",
          "a type alias is not a declared enum",
          span,
          "#{variant} names #{underlying}.#{variant_name}; construct the underlying enum variant instead",
        ),
      )
    end

    return error(
      State.fail_maybe(
        cx,
        st,
        "CHECK-UNKNOWN-TYPE",
        "unknown enum \"#{enum_name}\"",
        span,
        unknown_enum_help(enum_name),
      ),
    )
  end

  found = definition.unwrap!
  payload = variant_payload(found, variant_name)
  if !payload.ok?
    return error(
      State.fail(
        cx,
        st,
        "CHECK-UNKNOWN-VARIANT",
        "enum \"#{T.written_type(enum_name)}\" has no variant \"#{variant_name}\"",
        span,
      ),
    )
  end

  count = args.size + named
  if count != payload.unwrap!.size
    variant = "#{T.written_type(enum_name)}.#{variant_name}"
    return error(
      State.fail(
        cx,
        st,
        "CHECK-ARITY",
        "variant #{variant} expects #{payload.unwrap!.size} argument(s), found #{count}",
        span,
      ),
    )
  end

  if named > 0
    return error(State.fail(cx, st, "CHECK-ENUM-POSITIONAL-ARGS", "enum variants use positional arguments", span))
  end

  substitutions = expected_substitutions("Enum", found.name, found.parameters, expected)
  inferred = try infer_arguments(cx, st, payload.unwrap!, args, substitutions)
  finish_constructor(cx, inferred.st, found, variant_name, inferred.substitutions, span, expected)
end

## Checks Type(name: value, ...): a struct, or Enum.Variant(name: value) written as a construction, which a variant
## does not take.
def check_construct(cx: State.Cx, st: State.St, node: Ast.Construct, expected: T.Type) -> Result[State.Out]
  # One way to build an Error: error(...), which also places it. An Error value comes from a pattern, and .with
  # changes one.
  if node.type_name == "Error"
    help = "build an error with error(\"text\", kind: ...)"
    message = "an Error is built with error(...), not Error(...)"
    return error(State.fail_help(cx, st, "CHECK-ERROR-CONSTRUCTOR", message, node.span, help))
  end

  parts = node.type_name.split(".")
  if parts.size == 2 and cx.enums.has_key?(parts[0])
    return check_enum_constructor(cx, st, parts[0], parts[1], [], node.args.size, node.span, expected)
  end

  check_struct_construct(cx, st, node, expected)
end

## Checks target.with(name: value, ...): the target is a struct, every name is one of its fields, given once, with a
## value of the field's type. A struct that its module keeps private cannot be updated from another module
## (CHECK-IMPORT-NAME).
def check_struct_update(cx: State.Cx, st: State.St, node: Ast.StructUpdate) -> Result[State.Out]
  target = try State.expr(cx, st, node.target, T.Type.Unknown)
  if !T.is?(target.type, "Struct")
    return error(
      State.fail_help(
        cx,
        target.st,
        "CHECK-UNKNOWN-METHOD",
        "#{T.to_text(target.type)} has no method \"with\"",
        node.span,
        "with copies a struct with some fields changed; the value before .with must be a struct",
      ),
    )
  end

  name = T.name(target.type)
  return error(State.not_constructible(cx, target.st, name, node.span)) if Builtins.SEALED.include?(name)

  if !updatable?(cx, node.visible, name)
    return error(
      State.fail_help(
        cx,
        target.st,
        "CHECK-IMPORT-NAME",
        "\"#{T.display_name(name)}\" is private to its module, so a value of it cannot be updated here",
        node.span,
        "make the struct public in its module, or add a function there that makes the change",
      ),
    )
  end

  fields = try check_named_fields(cx, target.st, name, Types.fields_of(cx, target.type), node.args, [], {})
  ok(State.Out(st: fields.st, type: target.type))
end

## The field of that name in the list, or an error.
def find_field(fields: List[Model.Named], name: String) -> Result[Model.Named]
  for field in fields
    return ok(field) if field.name == name
  end

  error("no such field")
end

## The text of the source between the start of an expression, including a piped receiver, and its end.
def extent_text(cx: State.Cx, node: Ast.Expr) -> String
  text = cx.texts.get(cx.file)
  return "" if text.none?

  start = extent_start(node)
  stop = Ast.expr_span(node).stop.offset
  text.unwrap!.slice(start, stop - start)
end

## Whether the method call is a step of a pipe, `x |> name()`, which the linker made a method call: it keeps the span
## of the call right of `|>`, which starts after its receiver, while `x.name()` starts with it.
def piped_method?(call: Ast.MethodCall) -> Bool = call.span.start.offset >= Ast.expr_span(call.target).stop.offset

## The receiver of a method form in a help: the source text, in parentheses unless it is a simple expression that is
## not a pipe, so `.name` binds to all of it (`(hs |> first()).run(...)`).
def receiver_text(cx: State.Cx, node: Ast.Expr) -> String
  return extent_text(cx, node) if simple_receiver?(node) and !piped?(node)

  "(#{extent_text(cx, node)})"
end

private

# What checking the arguments of a variant learned: the state and the type arguments found.
struct Inferred
  st: State.St
  substitutions: Map[String, T.Type]
end

# The names given in a construction or an update, the state after checking their values, and the type arguments of a
# generic struct that the values showed.
struct Fields
  st: State.St
  seen: Set[String]
  substitutions: Map[String, T.Type]
end

# The offset where an expression starts: a piped call starts where its receiver does, and so does a try of one.
def extent_start(node: Ast.Expr) -> Int
  case node
    Ast.Expr.Call(call) -> call_start(call)
    Ast.Expr.MethodCall(call) if piped_method?(call) -> extent_start(call.target)
    Ast.Expr.Try(attempt) -> try_start(attempt)
    _ -> Ast.expr_span(node).start.offset
  end
end

def call_start(call: Ast.Call) -> Int
  return extent_start(call.args[0]) if call.piped

  call.span.start.offset
end

def try_start(attempt: Ast.TryExpr) -> Int
  inner = extent_start(attempt.operand)
  return inner if inner < attempt.span.start.offset

  attempt.span.start.offset
end

def piped?(node: Ast.Expr) -> Bool
  case node
    Ast.Expr.Call(call) -> call.piped
    Ast.Expr.MethodCall(call) -> piped_method?(call)
    Ast.Expr.Try(attempt) -> piped?(attempt.operand)
    _ -> false
  end
end

# CHECK-PIPE-METHOD: a builtin that has a method form (x |> String.upcase()) is written as the method, x.upcase, or
# piped by the method name alone, x |> upcase().
def check_pipe_method(cx: State.Cx, st: State.St, node: Ast.Call, entry: Model.Builtin) -> Result[Bool]
  # The named arguments count as check_builtin_call counts them; error(...) keeps its own.
  count = node.args.size
  if node.name != "error"
    count += node.named.size
  end

  selected = Builtins.form_for(entry, count)
  if node.name != "error" and node.named.size > 0 and entry.alternatives.size == 0
    selected = ok(entry)
  end

  return ok(true) if !selected.ok? or selected.unwrap!.parameters.size == 0

  kind = Names.receiver_kind(selected.unwrap!.parameters[0].type)
  return ok(true) if kind == ""

  method = Names.pipe_method_name(cx, kind, entry.name)
  return ok(true) if method == ""

  error(
    State.fail_help(
      cx,
      st,
      "CHECK-PIPE-METHOD",
      "\"#{entry.name}\" has a method form for #{kind}, so it is written as the method",
      node.span,
      pipe_help(cx, node, method),
    ),
  )
end

# The two method forms of a piped call: receiver.method(arguments) do ... end, and the pipe step by the method name,
# receiver |> method(arguments) do ... end.
def pipe_help(cx: State.Cx, node: Ast.Call, method: String) -> String
  left = node.args[0]
  receiver = receiver_text(cx, left)

  plain: List[String] = []
  block = ""
  index = 1
  while index < node.args.size
    case node.args[index]
      Ast.Expr.BlockLit(found) if !found.lambda -> block = " do ... end"
      _ -> plain = plain.push(extent_text(cx, node.args[index]))
    end

    index += 1
  end

  arguments = "(#{plain.join(", ")})"
  dot = "#{receiver}.#{method}"
  if plain.size > 0
    dot = "#{dot}#{arguments}"
  end

  "write the method: #{dot}#{block} or #{extent_text(cx, left)} |> #{method}#{arguments}#{block}"
end

def simple_receiver?(node: Ast.Expr) -> Bool
  case node
    Ast.Expr.Name(_) -> true
    Ast.Expr.Literal(_) -> true
    Ast.Expr.Call(_) -> true
    Ast.Expr.MethodCall(_) -> true
    Ast.Expr.FieldAccess(_) -> true
    Ast.Expr.Index(_) -> true
    _ -> false
  end
end

# A function of the program: the arguments against the parameter types. A generic function infers its type arguments
# first (check_generic_call).
def check_plain_call(cx: State.Cx, st: State.St, written: Ast.Call, expected: T.Type) -> Result[State.Out]
  check_function_call(cx, st, written, expected, {})
end

# A function of the program with the type arguments `given` known before its arguments.
def check_function_call(
  cx: State.Cx,
  st: State.St,
  written: Ast.Call,
  expected: T.Type,
  given: Map[String, T.Type],
) -> Result[State.Out]
  node = written
  entry = cx.functions.get(node.name)
  if entry.none?
    return error(
      State.fail_maybe(
        cx,
        st,
        "CHECK-UNKNOWN-NAME",
        "unknown function \"#{T.display_name(node.name)}\"",
        node.span,
        unknown_function_help(cx, node.name),
      ),
    )
  end

  signature = entry.unwrap!
  shape = signature.shape
  current = st
  if written.named.size > 0
    bound = try Named.bind(cx, st, written, signature.names, shape, T.display_name(written.name), 0)
    node = bound.node
    current = bound.st
  end

  count = node.args.size
  return error(arity_failure(cx, current, node, signature)) if count < shape.required or count > shape.total

  if signature.type_parameters.size > 0
    out = try check_generic_call(cx, current, node, signature, expected, given)
    try Durations.check_std_durations(cx, out.st, node, signature)
    return ok(out)
  end

  index = 0
  while index < count
    param = Defaults.param_of(shape, node.slots, count, index)
    out = try State.expr(cx, current, node.args[index], signature.params[param])
    current = out.st
    index += 1
  end

  try Durations.check_std_durations(cx, current, node, signature)
  ok(State.Out(st: current, type: signature.result))
end

# A call of a generic function. Each call has its own type variables: the signature is a template, and the arguments
# bind its variables to types (which may hold the variables of the caller, and are never read again as template), after
# those that `given` holds (the struct of a derivation of the type). The order is:
#   1. the arguments that have a type of their own, from left to right, each against its parameter type as far as the
#      variables are known; a number literal whose parameter type has an open variable waits for step 2;
#   2. the expected type of the call, matched with the result type, for the variables still open; then those literals,
#      in order, against their parameter type (the sized type a variable has already) or alone (Int, Float) when it is
#      still open, which binds it;
#   3. the arguments that need an expected type ([], {}, error(...), Option.None, &f of a generic function ...),
#      against their parameter type, and they bind nothing;
#   4. the lambdas among the other arguments, from left to right, then the block: each may bind the variables its
#      annotated parameters and its result show.
# A step 3 argument whose parameter type is still open waits for the block, and is checked after it.
# A deferred literal that is out of its type is reported after the errors of the other arguments.
def check_generic_call(
  cx: State.Cx,
  st: State.St,
  node: Ast.Call,
  signature: State.Signature,
  expected: T.Type,
  given: Map[String, T.Type],
) -> Result[State.Out]
  count = node.args.size
  shape = signature.shape
  current = st
  found = given
  waiting: List[Int] = []
  blocks: List[Int] = []
  literals: List[Int] = []
  index = 0
  while index < count
    template = signature.params[Defaults.param_of(shape, node.slots, count, index)]
    arg = node.args[index]
    if block_literal?(arg) and T.is?(template, "Fn")
      blocks = blocks.push(index)
    elsif Args.literal_tree?(arg) and Types.open_variables?(template, found)
      literals = literals.push(index)
    elsif needs_expected?(cx, arg)
      waiting = waiting.push(index)
    else
      out = try State.expr(cx, current, arg, known_part(template, found))
      current = out.st
      found = try Types.unify(cx, current, template, out.type, found, Ast.expr_span(arg))
    end

    index += 1
  end

  found = Types.learn(signature.result, expected, found)
  for at in literals
    template = signature.params[Defaults.param_of(shape, node.slots, count, at)]
    if Types.open_variables?(template, found)
      out = try State.expr(cx, current, node.args[at], T.Type.Unknown)
      current = out.st
      found = try Types.unify(cx, current, template, out.type, found, Ast.expr_span(node.args[at]))
    else
      current = try check_closed_argument(cx, current, node.args[at], template, found)
    end
  end

  later: List[Int] = []
  for at in waiting
    template = signature.params[Defaults.param_of(shape, node.slots, count, at)]
    if Types.open_variables?(template, found)
      later = later.push(at)
    else
      current = try check_closed_argument(cx, current, node.args[at], template, found)
    end
  end

  for block in blocks
    template = signature.params[Defaults.param_of(shape, node.slots, count, block)]
    after = try check_generic_block(cx, current, node.args[block], template, found)
    current = after.st
    found = after.substitutions
  end

  for at in later
    template = signature.params[Defaults.param_of(shape, node.slots, count, at)]
    return error(uninferred_failure(cx, current, node, signature, found)) if Types.open_variables?(template, found)

    current = try check_closed_argument(cx, current, node.args[at], template, found)
  end

  unresolved = signature.type_parameters.filter do |name: String| !found.has_key?(name) end
  return error(uninferred_failure(cx, current, node, signature, found)) if unresolved.size > 0

  try check_void_arguments(cx, current, node, signature, found)
  templates: List[T.Type] = []
  for at in 0...count
    templates = templates.push(signature.params[Defaults.param_of(shape, node.slots, count, at)])
  end

  spans = node.args.map do |arg: Ast.Expr| Ast.expr_span(arg) end
  current = try Types.check_json_needs(cx, current, node.name, found, templates, spans, node.span)
  solved = signature.type_parameters.map do |name: String| found[name] end
  current = State.record_type_args(current, node.id, solved)
  if cx.templates.has_key?(node.name)
    current = try Templates.request(cx, current, node.id, node.name, found, templates, spans, node.span)
  end

  ok(State.Out(st: current, type: Types.substitute(signature.result, found)))
end

# The parameter type with the variables found so far put in, or Unknown while one is open: an argument is then checked
# for a type of its own.
def known_part(template: T.Type, found: Map[String, T.Type]) -> T.Type
  return T.Type.Unknown if Types.open_variables?(template, found)

  Types.substitute(template, found)
end

def block_literal?(node: Ast.Expr) -> Bool
  case node
    Ast.Expr.BlockLit(_) -> true
    _ -> false
  end
end

# An argument that has no type of its own, so it waits for the others: an empty list or map, error(...), none, Set.new
# of an empty list, a variant of a generic enum with no payload, a list or map literal that holds one of those, the
# reference of a generic function, and `Box.from_map(map)` or `Box.blank` on a generic struct written without type
# arguments.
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

# An argument checked against its parameter type, which has no open variable. It binds nothing.
def check_closed_argument(
  cx: State.Cx,
  st: State.St,
  arg: Ast.Expr,
  template: T.Type,
  found: Map[String, T.Type],
) -> Result[State.St]
  out = try State.expr(cx, st, arg, Types.substitute(template, found))
  try Types.unify(cx, out.st, template, out.type, found, Ast.expr_span(arg))
  ok(out.st)
end

# The block of a call, against the Fn parameter type. Its parameter types are the ones known; one still open comes from
# an annotation or from its uses in the body (Infer; CHECK-BLOCK-TYPE otherwise), and binds what it shows. The block's
# result binds what the Fn result leaves open: a Result or an Optional type is asked for as such, so that ok(...) and
# error(...), or some(...) and none, are read as the block's value.
def check_generic_block(
  cx: State.Cx,
  st: State.St,
  node: Ast.Expr,
  template: T.Type,
  found: Map[String, T.Type],
) -> Result[Inferred]
  params = T.params(template).map do |param: T.Type| known_part(param, found) end
  result = known_part(T.result(template), found)
  if T.unknown?(result) and T.is?(T.result(template), "Result")
    result = T.Type.Result(T.Type.Unknown)
  elsif T.unknown?(result) and T.is?(T.result(template), "Optional")
    result = T.Type.Optional(T.Type.Unknown)
  end

  case node
    Ast.Expr.BlockLit(block) ->
      required = !T.is?(T.result(template), "Var")
      out = try Stmt.check_block_in(cx, st, block, some(params), result, none, false, required)
      learned = try Types.unify(cx, out.st, template, out.type, found, block.span)
      ok(Inferred(st: out.st, substitutions: learned))
    _ -> error(State.fail(cx, st, "CHECK-INTERNAL", "a block argument is not a block", Ast.expr_span(node)))
  end
end

# CHECK-ENUM-TYPE-INFERENCE at the call, for the type parameters that the arguments and the expected type leave open.
def uninferred_failure(
  cx: State.Cx,
  st: State.St,
  node: Ast.Call,
  signature: State.Signature,
  found: Map[String, T.Type],
) -> String
  unset = signature.type_parameters.filter do |name: String| !found.has_key?(name) end
  if unset.size == 0
    unset = signature.type_parameters
  end

  help = (
    "give the call a type where it is used, such as a variable with a type annotation, or an argument that shows it"
  )

  if Derivations.type_template?(cx, node.name)
    name = T.display_name(node.name)
    help = "#{name} is a derivation of the type: call it on a struct that derives it, as in User.#{name}"
  end

  message = "cannot infer type parameter(s) #{unset.join(", ")} of #{T.display_name(node.name)}"
  State.fail_help(cx, st, "CHECK-ENUM-TYPE-INFERENCE", message, node.span, help)
end

# CHECK-VOID-TYPE at the call when a type argument is Void where a value is needed: in a parameter, a field or a list
# item. A result, the last type of an Fn and the item of a Result or a Task may be Void.
def check_void_arguments(
  cx: State.Cx,
  st: State.St,
  node: Ast.Call,
  signature: State.Signature,
  found: Map[String, T.Type],
) -> Result[Bool]
  misplaced = Types.misplaced_void?(Types.substitute(signature.result, found), true)
  for param in signature.params
    misplaced = misplaced or Types.misplaced_void?(Types.substitute(param, found), false)
  end

  if misplaced
    return error(
      State.fail(
        cx,
        st,
        "CHECK-VOID-TYPE",
        "a type argument of #{T.display_name(node.name)} is Void where a value is needed",
        node.span,
      ),
    )
  end

  ok(true)
end

# A function with defaults says the range of arguments it takes.
def arity_failure(cx: State.Cx, st: State.St, node: Ast.Call, signature: State.Signature) -> String
  name = T.display_name(node.name)
  shape = signature.shape
  wanted = "#{shape.total} argument(s)"
  if Defaults.has_defaults?(shape)
    wanted = "#{shape.required} to #{shape.total} arguments"
  end

  message = "\"#{name}\" expects #{wanted}, found #{node.args.size}"
  written = Linker.std_written(cx.modules, cx.file)
  params = signature.params.map do |type: T.Type| T.to_text_as(type, written) end
  callee = "#{name}(#{params.join(", ")}) -> #{T.to_text_as(signature.result, written)}"
  State.fail_callee(cx, st, "CHECK-ARITY", message, node.span, callee)
end

# The help of an unknown function: a name of another language, a module that needs an import, the help of a method of
# another language, or a close name.
def unknown_function_help(cx: State.Cx, name: String) -> String
  help = Help.foreign(cx.help, name)
  if help != ""
    return help
  elsif name.start_with?("Agent.")
    return (
      "return values from tasks and combine them with reduce, " +
      "or keep the state in one task that receives on a Channel"
    )
  elsif name.start_with?("BDD.")
    return "import BDD from \"std/bdd\""
  elsif name.start_with?("HTTP.")
    return "import HTTP from \"std/http\""
  end

  derived = type_method_help(cx, name)
  return derived if derived != ""

  # A method of another language called as a function (String.trim(s)) gets the help of the method.
  method_help = cx.help.kind_methods.get(name)
  return method_help.unwrap! if method_help.some?

  Help.near(name, cx.functions.keys, CALLABLE_NAMES)
end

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

# The help of Color.parse, Color.values or User.from_map written as another form than `Color.parse(text)`,
# `Color.values` and `User.from_map(map)`: a pipe, a reference or parentheses.
def type_method_help(cx: State.Cx, name: String) -> String
  parts = name.split(".")
  return "" if parts.size < 2

  member = parts[parts.size - 1]
  type = parts.take(parts.size - 1).join(".")
  derived = Derivations.type_method(cx, type, member)
  if derived.some?
    shown = Derivations.type_call_text(cx, T.display_name(type), member, derived.unwrap!)
    return "write #{shown}, not piped" if cx.functions[derived.unwrap!].names.empty?

    return "write #{shown}, called with parentheses and not piped"
  end

  return "" if !cx.enums.has_key?(type)

  shape = cx.enums[type]
  carrying = shape.variants.any? do |variant: Model.Variant| variant.payload.size > 0 end
  return "" if shape.parameters.size > 0 or carrying

  shown = T.display_name(type)
  return "write #{shown}.parse(text), called with parentheses and not piped" if member == "parse"
  return "write #{shown}.values, without parentheses" if member == "values"

  ""
end

def unknown_enum_help(name: String) -> String
  if name == "Result"
    return "Result has only Ok and Err: Result.Ok(value) or ok(value), Result.Err(\"message\") or error(\"message\")"
  elsif name == "Optional"
    return "an Optional is written some(value) or none"
  end

  ""
end

# The payload types of a variant of the enum, or an error when it has no such variant.
def variant_payload(definition: Model.EnumDef, name: String) -> Result[List[T.Type]]
  for variant in definition.variants
    return ok(variant.payload) if variant.name == name
  end

  error("no such variant")
end

# The type arguments the context already gives: an expected type of the same kind ("Enum" or "Struct") and name, with
# the same number of arguments as the type has parameters.
def expected_substitutions(
  kind: String,
  name: String,
  parameters: List[String],
  expected: T.Type,
) -> Map[String, T.Type]
  args = T.args(expected)
  if T.is?(expected, kind) and T.name(expected) == name and args.size == parameters.size
    return Types.bindings(parameters, args)
  end

  {}
end

# Each argument against its payload type with the type variables filled in as far as they are known; an empty
# collection cannot say what a variable is.
def infer_arguments(
  cx: State.Cx,
  st: State.St,
  payload: List[T.Type],
  args: List[Ast.Expr],
  substitutions: Map[String, T.Type],
) -> Result[Inferred]
  current = st
  found = substitutions
  index = 0
  while index < payload.size
    template = payload[index]
    context = Types.substitute(template, found)
    unset = Types.open_variables?(template, found)
    if unset and empty_collection?(args[index])
      return error(
        State.fail(
          cx,
          current,
          "CHECK-ENUM-TYPE-INFERENCE",
          "cannot infer enum type arguments from an empty collection payload",
          Ast.expr_span(args[index]),
        ),
      )
    end

    wanted = context
    if unset
      wanted = T.Type.Unknown
    end

    out = try State.expr(cx, current, args[index], wanted)
    current = out.st
    found = try Types.unify(cx, current, template, out.type, found, Ast.expr_span(args[index]))
    index += 1
  end

  ok(Inferred(st: current, substitutions: found))
end

def empty_collection?(node: Ast.Expr) -> Bool
  case node
    Ast.Expr.ListLit(list) -> list.elements.size == 0
    Ast.Expr.MapLit(map) -> map.entries.size == 0
    _ -> false
  end
end

# The enum type with its arguments, once every type parameter has been found.
def finish_constructor(
  cx: State.Cx,
  st: State.St,
  definition: Model.EnumDef,
  variant_name: String,
  substitutions: Map[String, T.Type],
  span: Source.Span,
  expected: T.Type,
) -> Result[State.Out]
  unresolved = definition.parameters.filter do |parameter: String| !substitutions.has_key?(parameter) end
  if unresolved.size > 0
    variant = "#{T.written_type(definition.name)}.#{variant_name}"
    return error(
      State.fail(
        cx,
        st,
        "CHECK-ENUM-TYPE-INFERENCE",
        "cannot infer enum type parameter(s) #{unresolved.join(", ")} for #{variant}",
        span,
      ),
    )
  end

  args = definition.parameters.map do |parameter: String| substitutions[parameter] end
  type = try State.ensure(cx, st, T.Type.Enum(definition.name, args), expected, span)
  ok(State.Out(st: st, type: type))
end

# Type(name: value, ...) for a struct. A generic struct takes its type arguments from the field values, left to right
# as they are written, and from the expected type.
def check_struct_construct(cx: State.Cx, st: State.St, node: Ast.Construct, expected: T.Type) -> Result[State.Out]
  name = node.type_name
  if cx.aliases.has_key?(name)
    target = try Types.alias_target_text(cx, st, name)
    return error(
      State.fail_help(
        cx,
        st,
        "CHECK-UNKNOWN-TYPE",
        "a type alias is not a declared struct",
        node.span,
        "#{T.display_name(name)} names #{target}; construct the underlying type instead",
      ),
    )
  end

  return error(State.not_constructible(cx, st, name, node.span)) if Builtins.SEALED.include?(name)

  fields = cx.structs.get(name)
  if fields.none?
    help = Help.foreign(cx.help, T.display_name(name))
    if help == ""
      help = Help.near(name, cx.structs.keys, [])
    end

    return error(
      State.fail_maybe(
        cx,
        st,
        "CHECK-UNKNOWN-TYPE",
        "\"#{T.written_type(name)}\" is not a declared struct",
        node.span,
        help,
      ),
    )
  end

  parameters = cx.struct_params.get(name, [])
  known = expected_substitutions("Struct", name, parameters, expected)
  checked = try check_named_fields(cx, st, name, fields.unwrap!, node.args, parameters, known)
  # A struct with a private field is built only in its module, even when every private field has a default.
  hidden = State.private_fields(cx, name)
  return error(State.private_field(cx, checked.st, name, hidden[0], type_name_span(cx, node))) if hidden.size > 0
  # A field with a default may be left out: the lowering fills it in at this construction.
  no_defaults: Set[String] = Set.new([])
  defaulted = cx.field_defaults.get(name, no_defaults)
  for field in fields.unwrap!
    if !checked.seen.include?(field.name) and !defaulted.include?(field.name)
      return error(
        State.fail_help(
          cx,
          checked.st,
          "CHECK-MISSING-FIELD",
          "constructor \"#{T.written_type(name)}\" is missing field \"#{field.name}\"",
          node.span,
          "add \"#{field.name}: ...\" with a value of type #{T.to_text(field.type)}",
        ),
      )
    end
  end

  return ok(State.Out(st: checked.st, type: T.Type.Struct(name, []))) if parameters.size == 0

  finish_struct(cx, checked, name, parameters, node.span, expected)
end

# The generic struct type with its arguments, once every type parameter has been found.
def finish_struct(
  cx: State.Cx,
  checked: Fields,
  name: String,
  parameters: List[String],
  span: Source.Span,
  expected: T.Type,
) -> Result[State.Out]
  unresolved = parameters.filter do |parameter: String| !checked.substitutions.has_key?(parameter) end
  if unresolved.size > 0
    return error(
      State.fail_help(
        cx,
        checked.st,
        "CHECK-ENUM-TYPE-INFERENCE",
        "cannot infer type parameter(s) #{unresolved.join(", ")} of struct #{T.display_name(name)}",
        span,
        "give the struct a type where it is used, such as a variable with a type annotation",
      ),
    )
  end

  args = parameters.map do |parameter: String| checked.substitutions[parameter] end
  type = try State.ensure(cx, checked.st, T.Type.Struct(name, args), expected, span)
  ok(State.Out(st: checked.st, type: type))
end

# The `name: value` pairs of a construction or an update: each name is a field of the struct, given once, with a value
# of the field's type. The values are checked in source order, which is also the order they run in. For a generic
# struct, parameters lists its type parameters and known the arguments that the expected type gives: each value is
# checked against the field type as far as it is known, and a value whose type has a type parameter in it binds that
# parameter. An empty collection cannot bind one (CHECK-ENUM-TYPE-INFERENCE), as in a variant.
def check_named_fields(
  cx: State.Cx,
  st: State.St,
  name: String,
  fields: List[Model.Named],
  args: List[Ast.NamedArg],
  parameters: List[String],
  known: Map[String, T.Type],
) -> Result[Fields]
  current = st
  found = known
  seen: Set[String] = Set.new([])
  hidden = State.private_fields(cx, name)
  for arg in args
    field = find_field(fields, arg.name)
    if !field.ok?
      return error(
        State.fail_help(
          cx,
          current,
          "CHECK-UNKNOWN-FIELD",
          "\"#{T.written_type(name)}\" has no field \"#{arg.name}\"",
          arg.span,
          Help.field_help(arg.name, State.shown_fields(cx, name, fields)),
        ),
      )
    end

    return error(State.private_field(cx, current, name, arg.name, name_span(arg))) if hidden.include?(arg.name)

    if seen.include?(arg.name)
      return error(State.fail(cx, current, "CHECK-DUPLICATE-FIELD", "field \"#{arg.name}\" is given twice", arg.span))
    end

    seen = seen.add(arg.name)
    template = field.unwrap!.type
    wanted = template
    if parameters.size > 0
      wanted = Types.substitute(template, found)
      unset = Types.open_variables?(template, found)
      if unset and empty_collection?(arg.value)
        return error(empty_field_failure(cx, current, name, Ast.expr_span(arg.value)))
      end

      if unset
        wanted = T.Type.Unknown
      end
    end

    out = try State.expr(cx, current, arg.value, wanted)
    current = out.st
    if parameters.size > 0
      found = try Types.unify(cx, current, template, out.type, found, Ast.expr_span(arg.value))
    end
  end

  ok(Fields(st: current, seen: seen, substitutions: found))
end

def empty_field_failure(cx: State.Cx, st: State.St, name: String, span: Source.Span) -> String
  State.fail_help(
    cx,
    st,
    "CHECK-ENUM-TYPE-INFERENCE",
    "cannot infer the type arguments of struct #{T.display_name(name)} from an empty collection",
    span,
    "give the struct a type where it is used, such as a variable with a type annotation",
  )
end

# A builtin record can always be updated; a struct of the program only when the file may build it. `none`: the program
# is not linked, every struct is visible.
def updatable?(cx: State.Cx, visible: Optional[List[String]], name: String) -> Bool
  # An instance of a template names the structs of its bound types.
  return true if cx.opened.include?(name)

  case visible
    some(names) -> RECORDS.has_key?(name) or names.any? do |item: String| item == name end
    none -> true
  end
end

# The span of the name of a `name: value` argument, which starts the argument.
def name_span(arg: Ast.NamedArg) -> Source.Span
  start = arg.span.start
  size = arg.name.length
  arg.span.with(stop: Source.Position(offset: start.offset + size, line: start.line, column: start.column + size))
end

# The span of the struct name that starts a construction, as written (`Conn` or `Net.Conn`): up to its `(`.
def type_name_span(cx: State.Cx, node: Ast.Construct) -> Source.Span
  start = node.span.start
  written = cx.texts.get(cx.file, "").slice(start.offset, node.span.stop.offset - start.offset)
  size = written.index_of("(").unwrap_or(written.length)
  node.span.with(stop: Source.Position(offset: start.offset + size, line: start.line, column: start.column + size))
end

# `Time.Date.iso8601(d)` with a Time.Date: the function of a record that reads one from text, given a value of it.
# The record's method of the same name writes the text (an alias, `d.iso8601`), so the help names that method instead
# of the mismatch with String.
def reader_given_value(cx: State.Cx, st: State.St, node: Ast.Call) -> Result[Bool]
  parts = node.name.split(".")
  return ok(true) if parts.size != 3 or node.args.size != 1 or !Tables.method_aliases().has_key?(node.name)

  record = "#{parts[0]}.#{parts[1]}"
  return ok(true) if !METHOD_RECORDS.include?(record)

  probe = State.expr(cx, st, node.args[0], T.Type.Unknown)
  return ok(true) if !probe.ok? or probe.unwrap!.type != T.Type.Struct(record, [])

  value = receiver_text(cx, node.args[0])
  error(
    State.fail_help(
      cx,
      st,
      "CHECK-TYPE-MISMATCH",
      "#{node.name}(text) reads a #{T.display_name(record)} from text",
      Ast.expr_span(node.args[0]),
      "write the text of the value with #{value}.#{parts[2]}",
    ),
  )
end
