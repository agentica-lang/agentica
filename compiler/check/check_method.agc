## Methods and fields. A method call or a field
## access that is not a struct field names a builtin of the receiver's kind; it is checked as the call of that builtin
## with the receiver as first argument, and the resolution is recorded by node id for lowering.

import Model from "../catalog/builtin_model"
import Ast from "../syntax/ast"
import Source from "../syntax/source"
import T from "../syntax/types"
import Calls from "check_call"
import Help from "check_help"
import Names from "check_names"
import State from "check_state"
import Rules from "check_rules"
import Derivations from "derivations"
import RubyForm from "ruby_form"
import CheckTypes from "check_types"

## A member written on a struct's name, `User.from_map(map)` or `User.row_schema` (`plain`: without parentheses), which
## names a derivation of the type.
struct TypeCall
  id: Int
  member: String
  args: List[Ast.Expr]
  named: List[Ast.NamedArg]
  span: Source.Span
  plain: Bool
end

## Checks target.name(args).
def check_method(cx: State.Cx, st: State.St, node: Ast.MethodCall, expected: T.Type) -> Result[State.Out]
  try not_a_type(cx, st, node.target, node.safe)
  case node.target
    Ast.Expr.TypeName(type_name) ->
      piped = Calls.piped_method?(node)
      return check_parse(cx, st, node, type_name) if node.name == "parse" and !piped
      on_struct = struct_name?(cx, st, type_name.name) and !Derivations.TYPE_RESERVED.include?(node.name)
      type_call = (Derivations.type_level?(cx, node.name) or on_struct) and !piped
      if type_call
        call = TypeCall(
          id: node.id,
          member: node.name,
          args: node.args,
          named: node.named,
          span: node.span,
          plain: false,
        )

        return check_type_derivation(cx, st, call, type_name, expected)
      end

    _ -> st = st
  end

  target = try State.expr(cx, st, node.target, T.Type.Unknown)
  if node.name == "each" and foreach_call?(node.target)
    return error(
      State.fail_help(
        cx,
        target.st,
        "CHECK-LAZY-NO-STEP",
        "File.foreach(...).each with no step in between is File.each_line",
        node.span,
        "use File.each_line(path, buffer_bytes, timeout_ms) do |line| ... end; keep File.foreach for a chain " +
        "with a step, such as .filter do |line| ... end before .each",
      ),
    )
  end

  return check_safe_method(cx, target, node, expected) if node.safe.some?

  # A pipe step resolves only to methods: `h |> run(4)` on an Fn field `run` would drop `h`.
  piped = Calls.piped_method?(node)
  field = fn_field(cx, target.type, node.name)
  if field.some? and piped
    return error(unknown_piped(cx, target.st, target.type, node.target, node.name, node.span, ""))
  elsif field.some? and State.private_fields(cx, T.name(target.type)).include?(node.name)
    return error(State.private_field(cx, target.st, T.name(target.type), node.name, node.name_span))
  elsif field.some?
    return check_field_call(cx, target.st, node, field.unwrap!)
  end

  method_on(cx, target, node.id, node.target, node.name, node.args, node.named, node.span, piped, expected)
end

## The call of a function value of the given type: one argument for each parameter, each checked against its type, and
## the result type of the function. Shared by `f.call(args)` and a call of an Fn field (`s.name(args)`).
def apply_function(
  cx: State.Cx,
  st: State.St,
  type: T.Type,
  args: List[Ast.Expr],
  span: Source.Span,
) -> Result[State.Out]
  params = T.params(type)
  if params.size != args.size
    return error(State.fail(cx, st, "CHECK-ARITY", "wrong number of function arguments", span))
  end

  current = st
  index = 0
  while index < params.size
    out = try State.expr(cx, current, args[index], params[index])
    current = out.st
    index += 1
  end

  ok(State.Out(st: current, type: T.result(type)))
end

## Checks target.name: a struct field, or a method without arguments (to_s, size, ...).
def check_field_access(cx: State.Cx, st: State.St, node: Ast.FieldAccess, expected: T.Type) -> Result[State.Out]
  case node.target
    Ast.Expr.Name(name) ->
      field = cx.comptime_fields.get(name.name)
      return comptime_member(cx, st, node, field.unwrap!) if field.some?

    _ -> st = st
  end

  try not_a_type(cx, st, node.target, node.safe)
  case node.target
    Ast.Expr.TypeName(type_name) ->
      if node.name == "members"
        return check_members(cx, st, node, type_name)
      elsif node.name == "codec"
        return check_codec(cx, st, node, type_name)
      elsif node.name == "values"
        return check_values(cx, st, node, type_name)
      elsif struct_name?(cx, st, type_name.name)
        call = TypeCall(id: node.id, member: node.name, args: [], named: [], span: node.span, plain: true)
        return check_type_derivation(cx, st, call, type_name, expected)
      end

    _ -> st = st
  end

  target = try State.expr(cx, st, node.target, T.Type.Unknown)
  return check_safe_field(cx, target, node, expected) if node.safe.some?
  return check_struct_field(cx, target.st, node, target.type) if field_target?(cx, target.type, node.name)

  method_on(cx, target, node.id, node.target, node.name, [], [], node.span, false, expected)
end

## `value[field]` in a copy of a `comptime for` body: the field of that copy, read from a value of the struct the loop
## iterates (CHECK-TYPE-MISMATCH at the value otherwise), with the rules and the type of `value.name`.
def check_comptime_index(
  cx: State.Cx,
  st: State.St,
  node: Ast.IndexAccess,
  field: State.ComptimeField,
) -> Result[State.Out]
  target = try State.expr(cx, st, node.target, T.Type.Unknown)
  if !T.is?(target.type, "Struct") or T.name(target.type) != field.owner
    message = "value[field] reads a field of #{T.display_name(field.owner)}, found #{T.to_text(target.type)}"
    return error(State.fail(cx, target.st, "CHECK-TYPE-MISMATCH", message, Ast.expr_span(node.target)))
  end

  access = Ast.FieldAccess(
    id: node.id,
    target: node.target,
    name: field.name,
    name_span: Ast.expr_span(node.index),
    span: node.span,
  )

  out = try check_struct_field(cx, target.st, access, target.type)
  ok(State.Out(st: State.record_resolved(out.st, node.id, State.Resolved.Field(field.name)), type: out.type))
end

## The name of a `comptime for` used other than as `field.name` or the index of `value[field]`: CHECK-COMPTIME-FIELD.
def comptime_field_use(cx: State.Cx, st: State.St, span: Source.Span) -> String
  State.fail_help(
    cx,
    st,
    "CHECK-COMPTIME-FIELD",
    "a comptime field is not a value",
    span,
    "field.name is the name of the field, and value[field] its value in a struct",
  )
end

## target&.name(args): the method (or Fn field) of the value inside an Optional target, as `.` would take it on that
## value. The result is an Optional of what it gives, or that Optional itself when it is one already.
def check_safe_method(cx: State.Cx, target: State.Out, node: Ast.MethodCall, expected: T.Type) -> Result[State.Out]
  inner = try safe_receiver(cx, target, node.safe.unwrap!)
  at = Ast.expr_id(node.target)
  opened = State.Out(st: target.st, type: inner)
  field = fn_field(cx, inner, node.name)
  if field.some? and State.private_fields(cx, T.name(inner)).include?(node.name)
    return error(State.private_field(cx, target.st, T.name(inner), node.name, node.name_span))
  end

  return safe_result(try check_field_call(cx, target.st, node, field.unwrap!), node.id, target, at) if field.some?

  if node.name == "call" and T.is?(inner, "Fn")
    message = "&.call is not defined: a function value inside an Optional is called after a case"
    help = "write case f\n  some(g) -> g.call(...)\n  none -> ...\nend"
    return error(State.fail_help(cx, target.st, "CHECK-UNKNOWN-METHOD", message, node.span, help))
  end

  args = node.args
  want = safe_expected(expected)
  made = try method_on(cx, opened, node.id, node.target, node.name, args, node.named, node.span, false, want)
  safe_result(made, node.id, target, at)
end

## target&.name: the field or the method without arguments of the value inside an Optional target.
def check_safe_field(cx: State.Cx, target: State.Out, node: Ast.FieldAccess, expected: T.Type) -> Result[State.Out]
  inner = try safe_receiver(cx, target, node.safe.unwrap!)
  at = Ast.expr_id(node.target)
  opened = State.Out(st: target.st, type: inner)
  if field_target?(cx, inner, node.name)
    return safe_result(try check_struct_field(cx, target.st, node, inner), node.id, target, at)
  end

  made = try method_on(cx, opened, node.id, node.target, node.name, [], [], node.span, false, safe_expected(expected))
  safe_result(made, node.id, target, at)
end

private

# The Fn field a struct has under the name, if any. Such a field wins over a method of the same name (to_s, inspect):
# `s.name(args)` calls the function the field holds, as `s.name.call(args)` does. A field of another type is not
# callable (CHECK-UNKNOWN-METHOD). A field named `with` cannot hold a function (check_register), so `with(` stays the
# struct update.
def fn_field(cx: State.Cx, target: T.Type, name: String) -> Optional[Model.Named]
  return none if !T.is?(target, "Struct")

  found = Calls.find_field(CheckTypes.fields_of(cx, target), name)
  return some(found.unwrap!) if found.ok? and T.is?(found.unwrap!.type, "Fn")

  none
end

# target.name(args) where name is an Fn field: the arguments match the parameters of the function the field holds.
def check_field_call(cx: State.Cx, st: State.St, node: Ast.MethodCall, field: Model.Named) -> Result[State.Out]
  if node.named.size > 0
    arg = node.named[0]
    message = "the field \"#{node.name}\" holds a function value, which has no parameter names"
    help = "a function value takes positional arguments: #{node.name}(...) without names"
    return error(State.fail_help(cx, st, "CHECK-UNKNOWN-ARGUMENT", message, arg.span, help))
  end

  called = try apply_function(cx, st, field.type, node.args, node.span)
  ok(State.Out(st: State.record_resolved(called.st, node.id, State.Resolved.FieldCall), type: called.type))
end

# Type.members: the fields of a struct type, in declaration order, as a List[StructMember]. Lowering builds the list
# from the fields recorded here, so the program needs no runtime support. An alias is refused as a struct
# construction is (CHECK-UNKNOWN-TYPE); an enum or a resource has no members (CHECK-UNKNOWN-METHOD). Outside the module
# of a struct with private fields it is CHECK-PRIVATE-FIELD, as Type.codec is.
def check_members(cx: State.Cx, st: State.St, node: Ast.FieldAccess, type_name: Ast.TypeName) -> Result[State.Out]
  if type_name.args.size > 0
    return error(State.fail(cx, st, "CHECK-TYPE-MISMATCH", "members requires a struct name", type_name.span))
  end

  name = type_name.name
  bound = cx.bound_types.get(name)
  if bound.some? and T.tag(bound.unwrap!) == "Struct"
    name = T.name(bound.unwrap!)
  end

  display = T.display_name(name)
  fields = cx.structs.get(name)
  hidden = State.private_fields(cx, name)
  if fields.some? and !cx.aliases.has_key?(name) and hidden.size > 0
    return error(State.private_field(cx, st, name, hidden[0], type_name.span))
  elsif fields.some? and !cx.aliases.has_key?(name)
    resolved = State.record_resolved(st, node.id, State.Resolved.Members(fields.unwrap!))
    return ok(State.Out(st: resolved, type: T.Type.List(T.Type.Struct("StructMember", []))))
  end

  if cx.aliases.has_key?(name)
    target = try CheckTypes.alias_target_text(cx, st, name)
    return error(
      State.fail_help(
        cx,
        st,
        "CHECK-UNKNOWN-TYPE",
        "a type alias is not a declared struct",
        node.span,
        "#{display} names #{target}; use members on the underlying struct instead",
      ),
    )
  end

  error(
    State.fail_help(
      cx,
      st,
      "CHECK-UNKNOWN-METHOD",
      "#{display} has no method \"members\"",
      node.span,
      "members lists the fields of a struct type; #{display} is not a struct",
    ),
  )
end

# Type.values: the variants of an enum whose variants all have no payload, in declaration order, as a List of the enum.
# Lowering builds the list from the names recorded here. A struct, a resource or an enum with a payload variant has no
# values (CHECK-UNKNOWN-METHOD); an alias is refused as for Type.members (CHECK-UNKNOWN-TYPE).
def check_values(cx: State.Cx, st: State.St, node: Ast.FieldAccess, type_name: Ast.TypeName) -> Result[State.Out]
  name = try plain_enum(cx, st, node.span, type_name, "values")
  variants = cx.enums[name].variants.map do |variant: Model.Variant| variant.name end
  resolved = State.record_resolved(st, node.id, State.Resolved.Values(name, variants))
  ok(State.Out(st: resolved, type: T.Type.List(T.Type.Enum(name, []))))
end

# Type.parse(text): the variant of the enum that has that name, as a Result of the enum; the error lists the valid
# names. Only an enum that has values can be parsed, and the call takes one String, positional or as `text:`.
def check_parse(cx: State.Cx, st: State.St, node: Ast.MethodCall, type_name: Ast.TypeName) -> Result[State.Out]
  name = try plain_enum(cx, st, node.span, type_name, "parse")
  if node.args.size + node.named.size != 1
    return error(State.fail(cx, st, "CHECK-ARITY", "parse takes one argument, text", node.span))
  end

  argument = node.args.concat(node.named.map do |arg: Ast.NamedArg| arg.value end)[0]
  if node.named.size > 0 and node.named[0].name != "text"
    message = "parse has no parameter \"#{node.named[0].name}\""
    return error(
      State.fail_help(cx, st, "CHECK-UNKNOWN-ARGUMENT", message, node.named[0].span, "the parameter is text"),
    )
  end

  given = try State.expr(cx, st, argument, T.Type.String)
  first = cx.enums[name].variants[0].name
  resolved = State.record_resolved(given.st, node.id, State.Resolved.Parse(name, first))
  ok(State.Out(st: resolved, type: T.Type.Result(T.Type.Enum(name, []))))
end

# `User.from_map(map)` or `User.row_schema` on a struct that derives it, a derivation of the type: the call of the
# function of its derivation, with its type parameter bound to the struct. A generic struct takes its type arguments
# from the written name (`Box[Int]`) or the expected type. A member without parentheses (`plain`) is a call without
# arguments, which the function must allow.
def check_type_derivation(
  cx: State.Cx,
  st: State.St,
  node: TypeCall,
  type_name: Ast.TypeName,
  expected: T.Type,
) -> Result[State.Out]
  name = type_name.name
  member = node.member
  display = T.display_name(name)
  if cx.aliases.has_key?(name)
    target = try CheckTypes.alias_target_text(cx, st, name)
    help = "#{display} names #{target}; call #{member} on the struct itself"
    return error(State.fail_help(cx, st, "CHECK-UNKNOWN-METHOD", "a type alias has no #{member}", node.span, help))
  elsif !cx.structs.has_key?(name)
    message = "#{display} has no method \"#{member}\""
    help = "#{member} needs a struct name"
    return error(State.fail_help(cx, st, "CHECK-UNKNOWN-METHOD", message, node.span, help))
  end

  template = Derivations.type_method(cx, name, member)
  if template.none?
    message = "#{display} has no method \"#{member}\""
    help = Derivations.missing_help(cx, T.Type.Struct(name, []), member)
    if Derivations.value_method(cx, T.Type.Struct(name, []), member).some?
      help = "#{member} is a method of a value of #{display}: call it on one, as in value.#{member}"
    elsif help == ""
      help = "a struct has the methods that its @Derive(...) gives and no others"
    end

    return error(State.fail_help(cx, st, "CHECK-UNKNOWN-METHOD", message, node.span, help))
  end

  signature = cx.functions[template.unwrap!]
  if node.plain and signature.shape.required > 0
    shown = Derivations.type_call_text(cx, display, member, template.unwrap!)
    help = "write #{shown}, called with parentheses and not piped"
    message = "unknown function \"#{display}.#{member}\""
    return error(State.fail_help(cx, st, "CHECK-UNKNOWN-NAME", message, node.span, help))
  end

  type = try derived_type(cx, st, node, type_name, expected, template.unwrap!)
  call = Ast.Call(
    id: node.id,
    name: template.unwrap!,
    args: node.args,
    piped: false,
    parenthesized: true,
    span: node.span,
    named: node.named,
  )

  resolved = State.record_resolved(st, node.id, State.Resolved.TypeCall(template.unwrap!, type))
  Calls.check_type_call(cx, resolved, call, expected, {signature.type_parameters[0]: type})
end

# True when the type name is a struct or a type alias of one, on which a member names a derivation of the type.
def struct_name?(cx: State.Cx, st: State.St, name: String) -> Bool
  return true if cx.structs.has_key?(name)
  return false if !cx.aliases.has_key?(name)

  decl = cx.aliases[name]
  target = CheckTypes.resolve_type(CheckTypes.alias_scope(cx, decl), st, decl.target, true)
  target.ok? and T.is?(target.unwrap!, "Struct")
end

# The struct that `Name.member` binds, with `template` the function of the derivation: the written type, or for a
# generic struct written bare, the struct that the expected type gives through the result of the function (a Result of
# it, or the struct under `try`). Another expected type is CHECK-TYPE-MISMATCH, and none is CHECK-ENUM-TYPE-INFERENCE.
def derived_type(
  cx: State.Cx,
  st: State.St,
  node: TypeCall,
  type_name: Ast.TypeName,
  expected: T.Type,
  template: String,
) -> Result[T.Type]
  name = type_name.name
  if type_name.args.size > 0 or cx.struct_params.get(name, []).size == 0
    ref = Ast.TypeRef(id: type_name.id, name: name, args: type_name.args, span: type_name.span)
    return CheckTypes.resolve_type(cx, st, ref, false)
  end

  signature = cx.functions[template]
  parameter = signature.type_parameters[0]
  learned = CheckTypes.learn(signature.result, expected, {})
  case signature.result
    T.Type.Result(inner) if !learned.has_key?(parameter) -> learned = CheckTypes.learn(inner, expected, {})
    _ -> learned = learned
  end

  wanted = learned.get(parameter).unwrap_or(T.Type.Unknown)
  return ok(wanted) if T.is?(wanted, "Struct") and T.name(wanted) == name

  display = T.display_name(name)
  mentioned = CheckTypes.variable_names(signature.result).include?(parameter)
  if mentioned and !T.unknown?(expected)
    found = CheckTypes.substitute(signature.result, {parameter: T.Type.Struct("#{display}[...]", [])})
    message = "expected #{T.to_text(expected)}, found #{T.to_text(found)}"
    return error(State.fail(cx, st, "CHECK-TYPE-MISMATCH", message, node.span))
  end

  message = "cannot infer the type arguments of #{display} for #{node.member}"
  shown = Derivations.type_call_text(cx, "#{display}[Int]", node.member, template)
  help = "write them, as in #{shown}"
  if mentioned
    help += ", or give the call a type where it is used"
  end

  error(State.fail_help(cx, st, "CHECK-ENUM-TYPE-INFERENCE", message, node.span, help))
end

# The linked name of the enum that `type_name` names, for Type.values and Type.parse (`member`): an enum with no type
# parameters and no payload on any variant. Anything else is refused with the reason in `help`.
def plain_enum(
  cx: State.Cx,
  st: State.St,
  span: Source.Span,
  type_name: Ast.TypeName,
  member: String,
) -> Result[String]
  if type_name.args.size > 0
    return error(State.fail(cx, st, "CHECK-TYPE-MISMATCH", "#{member} requires an enum name", type_name.span))
  end

  name = type_name.name
  display = T.display_name(name)
  if cx.aliases.has_key?(name)
    target = try CheckTypes.alias_target_text(cx, st, name)
    help = "#{display} names #{target}; use #{member} on the enum itself"
    return error(State.fail_help(cx, st, "CHECK-UNKNOWN-TYPE", "a type alias is not a declared enum", span, help))
  end

  found = cx.enums.get(name)
  why = "#{member} works on an enum whose variants have no payload; #{display} is not an enum"
  if found.some?
    why = enum_refusal(display, member, found.unwrap!)
  end

  return ok(name) if why == ""

  error(State.fail_help(cx, st, "CHECK-UNKNOWN-METHOD", "#{display} has no method \"#{member}\"", span, why))
end

# Why an enum has no values: it has type parameters, or the variants that carry a payload. "" when it has values.
def enum_refusal(display: String, member: String, shape: Model.EnumDef) -> String
  return "#{member} does not work on the generic enum #{display}" if shape.parameters.size > 0

  carrying = shape.variants.filter do |variant: Model.Variant| variant.payload.size > 0 end
  return "" if carrying.size == 0

  names = carrying.map do |variant: Model.Variant| variant.name end
  "#{member} works on an enum whose variants have no payload; #{display} has a payload on #{names.join(", ")}"
end

# Type.codec: the codec of a struct or enum JSON.decode takes, a Codec[T]. Lowering builds the codec from the name and
# the fields recorded here (none for an enum): the members of the codec are the ones Type.members gives. A type that
# cannot be decoded is CHECK-NOT-DECODABLE, as for JSON.decode. A codec reads and writes every field, so a type that
# holds a struct with private fields is CHECK-PRIVATE-FIELD outside that struct's module. On a type parameter of a
# template it is the codec of the type each instance binds, and the check of the template's own body records nothing.
def check_codec(cx: State.Cx, st: State.St, node: Ast.FieldAccess, type_name: Ast.TypeName) -> Result[State.Out]
  if cx.type_params.include?(type_name.name) and !cx.template
    message = "unknown function \"#{type_name.name}.codec\""
    help = "T.codec works in a template, a derivation or a generic function with a comptime form; elsewhere take a "
    help += "Codec[T] argument, such as User.codec"
    return error(State.fail_help(cx, st, "CHECK-UNKNOWN-NAME", message, node.span, help))
  end

  type = try Rules.check_codec_of(cx, st, type_name)
  target = T.item(type)
  return ok(State.Out(st: st, type: type)) if T.tag(target) == "Var"

  fields = cx.structs.get(T.name(target))
  members: List[Model.Named] = []
  if fields.some?
    members = CheckTypes.instance_fields(cx, target, fields.unwrap!)
  end

  resolved = State.record_resolved(st, node.id, State.Resolved.Codec(T.json_name(target), members))
  ok(State.Out(st: resolved, type: type))
end

# A struct is read by field unless the name is to_s or inspect, or a method of a record with methods
# (RubyForm.method_record?), and the struct has no such field. A derived method is never a field (CHECK-DERIVE-CLASH).
def field_target?(cx: State.Cx, target: T.Type, name: String) -> Bool
  return false if !T.is?(target, "Struct") or Derivations.value_method(cx, target, name).some?

  method = RubyForm.method_record?(target) and Names.resolve_method(cx, T.name(target), name) != ""
  if name == "to_s" or name == "inspect" or method
    # A private field named to_s or inspect is not seen outside its module, so the name is the method there.
    owner = T.name(target)
    return Calls.find_field(cx.structs[owner], name).ok? and !State.private_fields(cx, owner).include?(name)
  end

  true
end

# `field.name` of a comptime field is its name; any other member is CHECK-COMPTIME-FIELD.
def comptime_member(cx: State.Cx, st: State.St, node: Ast.FieldAccess, field: State.ComptimeField) -> Result[State.Out]
  if node.name == "type" and node.safe.none?
    message = "field.type is known only in the condition of a comptime if"
    help = "test it in a comptime if: comptime if field.type == Int"
    return error(State.fail_help(cx, st, "CHECK-COMPTIME-FIELD", message, node.span, help))
  end

  return error(comptime_field_use(cx, st, node.span)) if node.name != "name" or node.safe.some?

  resolved = State.record_resolved(st, node.id, State.Resolved.FieldName(field.name))
  ok(State.Out(st: resolved, type: T.Type.String))
end

# The type of the field, CHECK-UNKNOWN-FIELD when the struct has none of that name.
def check_struct_field(cx: State.Cx, st: State.St, node: Ast.FieldAccess, target: T.Type) -> Result[State.Out]
  fields = CheckTypes.fields_of(cx, target)
  field = Calls.find_field(fields, node.name)
  if !field.ok?
    help = Help.field_help(node.name, State.shown_fields(cx, T.name(target), fields))
    if T.error?(target) and Names.resolve_method(cx, "String", node.name) != ""
      # e.size or e.strip on the payload of error(e), which was a String before it was an Error.
      help = "an Error is not a String: call #{node.name} on its text, e.message.#{node.name}"
    elsif RubyForm.method_record?(target)
      help = "#{help}; methods: #{method_names(cx, target, T.name(target)).sort.join(", ")}"
    elsif Derivations.derivable?(cx, node.name)
      help = Derivations.missing_help(cx, target, node.name)
    end

    return error(
      State.fail_help(
        cx,
        st,
        "CHECK-UNKNOWN-FIELD",
        "\"#{T.written_type(T.name(target))}\" has no field \"#{node.name}\"",
        node.span,
        help,
      ),
    )
  end

  if State.private_fields(cx, T.name(target)).include?(node.name)
    return error(State.private_field(cx, st, T.name(target), node.name, node.name_span))
  end

  ok(State.Out(st: st, type: field.unwrap!.type))
end

# What the member of `&.` is expected to give: the type inside the Optional that the whole expression is expected
# to be.
def safe_expected(expected: T.Type) -> T.Type
  return T.item(expected) if T.is?(expected, "Optional")

  T.Type.Unknown
end

# A type name before `&.` (`Point&.members`, `HTTP.Server&.wait(x)`) is not an Optional: CHECK-SAFE-NAV-RECEIVER.
def not_a_type(cx: State.Cx, st: State.St, target: Ast.Expr, safe: Optional[Source.Span]) -> Result[Void]
  return ok() if safe.none?

  case target
    Ast.Expr.TypeName(name) ->
      message = "&. needs an Optional, and #{name.name} is a type"
      error(State.fail_help(cx, st, "CHECK-SAFE-NAV-RECEIVER", message, safe.unwrap!, "write . for a type"))
    _ -> ok()
  end
end

# The type inside the Optional that `&.` is applied to; any other receiver is CHECK-SAFE-NAV-RECEIVER at the `&.`.
def safe_receiver(cx: State.Cx, target: State.Out, dot: Source.Span) -> Result[T.Type]
  case target.type
    T.Type.Optional(inner) -> ok(inner)
    _ ->
      message = "&. needs an Optional, and this is #{T.to_text(target.type)}"
      help = "write . for a value that is not an Optional"
      error(State.fail_help(cx, target.st, "CHECK-SAFE-NAV-RECEIVER", message, dot, help))
  end
end

# What `&.` gives: an Optional of the member's type, the member itself when it is an Optional (flat_safe tells the
# lowering which), and Void for a member that gives nothing (it runs for `some` and does nothing for `none`). Checking
# the member with the value inside recorded that type for the target, so the Optional the target has is recorded again.
def safe_result(member: State.Out, id: Int, target: State.Out, at: Int) -> Result[State.Out]
  st = State.record_type(member.st, at, target.type)
  return ok(State.Out(st: st, type: member.type)) if T.is?(member.type, "Void")
  if T.is?(member.type, "Optional")
    return ok(State.Out(st: st.with(flat_safe: st.flat_safe.add(id)), type: member.type))
  end

  ok(State.Out(st: st, type: T.Type.Optional(member.type)))
end

# What the method is: "self", "text" (to_s), "inspect" or, for `name` on an enum value, "variant_name" for a data
# value, the full name of a builtin, the std/derive function of a derived method of a struct, or "" when there is none.
def method_kind(cx: State.Cx, target: T.Type, kind: String, name: String) -> String
  if kind != ""
    found = Names.resolve_method(cx, kind, name)
    return found if found != ""
  end

  derived = Derivations.value_method(cx, target, name)
  return derived.unwrap! if derived.some?

  if name == "to_s" and CheckTypes.data?(cx, target)
    return "text"
  elsif name == "inspect" and CheckTypes.data?(cx, target)
    return "inspect"
  elsif name == "name" and T.is?(target, "Enum")
    return "variant_name"
  end

  ""
end

# The method on a receiver that is already checked. The resolution is recorded by the id of the node. `piped` is
# true for a pipe step (`x |> name()`), whose unknown name is CHECK-UNKNOWN-NAME.
def method_on(
  cx: State.Cx,
  target: State.Out,
  id: Int,
  target_node: Ast.Expr,
  name: String,
  args: List[Ast.Expr],
  named: List[Ast.NamedArg],
  span: Source.Span,
  piped: Bool,
  expected: T.Type,
) -> Result[State.Out]
  type = target.type
  kind = Names.receiver_kind(type)
  resolved = method_kind(cx, type, kind, name)
  if resolved == "" and piped
    help = unknown_method_help(cx, target.st, id, type, kind, name)
    return error(unknown_piped(cx, target.st, type, target_node, name, span, help))
  elsif resolved == ""
    return error(
      State.fail_maybe(
        cx,
        target.st,
        "CHECK-UNKNOWN-METHOD",
        "#{T.to_text(type)} has no method \"#{name}\"",
        span,
        unknown_method_help(cx, target.st, id, type, kind, name),
      ),
    )
  end

  if Derivations.value_method(cx, type, name).some? and args.size + named.size > 0
    return error(State.fail(cx, target.st, "CHECK-ARITY", "\"#{name}\" takes no arguments", span))
  end

  if resolved == "self" or resolved == "text" or resolved == "inspect" or resolved == "variant_name"
    return check_own_method(cx, target.st, id, resolved, type, name, args.size + named.size, span, expected)
  end

  typed = Ast.Expr.Typed(
    Ast.TypedTarget(id: Ast.expr_id(target_node), target: target_node, type: type, span: Ast.expr_span(target_node)),
  )

  call = Ast.Call(
    id: id,
    name: resolved,
    args: [typed].concat(args),
    piped: false,
    parenthesized: true,
    span: span,
    named: named,
  )

  st = State.record_resolved(target.st, id, State.Resolved.Call(resolved, type))
  Calls.check_call(cx, st, call, expected)
end

# to_s and inspect, and a to_s that is the receiver itself, and the name of the variant of an enum value: they take no
# arguments and give a String (or the receiver).
def check_own_method(
  cx: State.Cx,
  st: State.St,
  id: Int,
  resolved: String,
  type: T.Type,
  name: String,
  count: Int,
  span: Source.Span,
  expected: T.Type,
) -> Result[State.Out]
  return error(State.fail(cx, st, "CHECK-ARITY", "\"#{name}\" takes no arguments", span)) if count > 0

  result = T.Type.String
  how = State.Resolved.Text(type)
  if resolved == "self"
    result = type
    how = State.Resolved.Self(type)
  elsif resolved == "inspect"
    how = State.Resolved.Inspect(type)
  elsif resolved == "variant_name"
    how = State.Resolved.VariantName
  end

  checked = try State.ensure(cx, st, result, expected, span)
  ok(State.Out(st: State.record_resolved(st, id, how), type: checked))
end

# `x |> name()` that the linker made a method call, because no function of the program has the name, and whose
# receiver has no such method either: CHECK-UNKNOWN-NAME, as for an unknown function. A step names only methods, so a
# field of the receiver is read or called with `.`; a variable of that name is called with .call, a function with a
# close name is likely the one meant, and otherwise `help` names the methods of the receiver.
def unknown_piped(
  cx: State.Cx,
  st: State.St,
  type: T.Type,
  target: Ast.Expr,
  name: String,
  span: Source.Span,
  help: String,
) -> String
  hint = help
  near = Help.near(name, cx.functions.keys, [])
  fields: List[Model.Named] = []
  if T.is?(type, "Struct")
    fields = CheckTypes.fields_of(cx, type)
  end

  field = Calls.find_field(fields, name)
  receiver = Calls.receiver_text(cx, target)
  if receiver == "" or receiver == "()" or receiver.length > 40 or receiver.include?("\n")
    receiver = "value"
  end

  if field.ok? and T.is?(field.unwrap!.type, "Fn")
    hint = "#{name} is an Fn field, which a pipe does not call; call it with #{receiver}.#{name}(...)"
  elsif field.ok?
    hint = "#{name} is a field, which a pipe does not read; read it with #{receiver}.#{name}"
  elsif State.lookup(st, name).some?
    hint = "#{name} is a variable, not a function; call it with #{name}.call(...)"
  elsif near != ""
    hint = near
  end

  State.fail_maybe(cx, st, "CHECK-UNKNOWN-NAME", "unknown function or method \"#{name}\"", span, hint)
end

# The help of CHECK-UNKNOWN-METHOD: a range that needs parentheses, then what is special about the receiver.
def unknown_method_help(cx: State.Cx, st: State.St, id: Int, target: T.Type, kind: String, name: String) -> String
  if st.range_chain.any? do |link: Int| link == id end and Names.resolve_method(cx, "Range", name) != ""
    return "a method call on a range needs parentheses: (a..b).#{name}"
  elsif name == "to_s" or name == "inspect"
    return (
      "only data values have to_s and inspect: numbers, Bool, String, nil, JSON.Value, ranges, and lists, maps, " +
      "sets, Results, structs and enums of those"
    )
  elsif T.error?(target) and Names.resolve_method(cx, "String", name) != ""
    # A String method on the payload of error(e), which was a String before it was an Error.
    return "an Error is not a String: call #{name} on its text, e.message.#{name}"
  elsif T.error?(target) and kind != ""
    return kind_help(cx, target, kind, name)
  elsif T.is?(target, "Struct") and !RubyForm.method_record?(target)
    return struct_help(cx, target, name)
  elsif name == "with"
    return "with copies a struct with some fields changed; the value before .with must be a struct"
  elsif kind != ""
    return kind_help(cx, target, kind, name)
  elsif CheckTypes.data?(cx, target)
    return Help.near(name, own_methods(target), [])
  end

  ""
end

# A struct has no methods: the help says what the name could be instead.
def struct_help(cx: State.Cx, target: T.Type, name: String) -> String
  fields = State.shown_fields(cx, T.name(target), CheckTypes.fields_of(cx, target))
  field = Calls.find_field(fields, name)
  if field.ok?
    # A field that a function shares its name with is the likelier mistake, so it comes first.
    hint = "#{name} is a field of type #{T.to_text(field.unwrap!.type)}, not a function; call only an Fn field"
    return hint + "; or call #{name}(...) with the struct as an argument" if cx.functions.has_key?(name)

    return hint
  elsif cx.functions.has_key?(name)
    return "structs have no methods; call #{name}(...) with the struct as an argument"
  elsif Derivations.derivable?(cx, name)
    return Derivations.missing_help(cx, target, name)
  elsif name == "with"
    # No did-you-mean here: a field close to "with" is not a typo of it.
    return "with needs the fields to change, as in .with(field: value); #{Help.field_list(fields)}"
  end

  "structs have no methods; #{Help.field_help(name, fields)}"
end

# The help for a method another language has, a close name, or the methods the kind has.
def kind_help(cx: State.Cx, target: T.Type, kind: String, name: String) -> String
  foreign = Names.foreign_method_help(cx, kind, name)
  return foreign if foreign != ""

  names = method_names(cx, target, kind)
  guess = Help.near(name, names, [])
  return guess if guess != ""

  "#{T.to_text(target)} methods: #{names.sort.join(", ")}"
end

# The methods that a data value has besides the builtins of its kind: to_s and inspect, and name for an enum value.
def own_methods(target: T.Type) -> List[String]
  return ["to_s", "inspect", "name"] if T.is?(target, "Enum")

  ["to_s", "inspect"]
end

# The methods of the kind, with to_s and inspect for a data value.
def method_names(cx: State.Cx, target: T.Type, kind: String) -> List[String]
  names = Names.method_names(cx, kind)
  if CheckTypes.data?(cx, target)
    names = names.concat(
      own_methods(target).filter do |own: String| !names.any? do |known: String| known == own end end,
    )
  end

  names
end

# True for a File.foreach call written directly as the receiver: .each on it is the one job of File.each_line
# (docs/grammar/06b-builtins.md, `Lazy[T]`, one way per job). A Lazy held in a variable is not followed.
def foreach_call?(target: Ast.Expr) -> Bool
  case target
    Ast.Expr.Call(call) -> call.name == "File.foreach"
    _ -> false
  end
end
