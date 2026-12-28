## The derivations of `@Derive(...)` (docs/grammar/06-semantics.md, "Derived methods" and "Derivations"): the groups
## that `@Derivation(name)` above the functions of a module declares (State.Cx.groups), the methods that the
## attributes of one struct give it (State.Cx.derived), and the lookups and helps of a derived method.

import {ATTRIBUTE_NAMES} from "../catalog/builtins"
import Declarations from "../modules/declarations"
import Linker from "../modules/linker"
import Ast from "../syntax/ast"
import Source from "../syntax/source"
import T from "../syntax/types"
import Help from "check_help"
import State from "check_state"

## The names that a method of a value may not have: the builtins of every struct value (`to_s`, `inspect`), the struct
## update (`with`) and the call of a function value (`.call`).
VALUE_RESERVED = ["to_s", "inspect", "with", "call"]

## The names that a method called on the struct's name may not have: the members and calls of every type.
TYPE_RESERVED = ["members", "codec", "values", "parse", "build"]

## The groups of the program by linked name (the prefix of the module and the name in `@Derivation(name)`), each with
## the methods of its functions by name. The attribute of a function is one `@Derivation` (CHECK-UNKNOWN-ATTRIBUTE,
## CHECK-DUPLICATE-ATTRIBUTE) with one name, written without an alias; the function has one type parameter `T` and
## `value: T` as its only parameter, or `T` in no parameter: a derivation of the type; the functions of one group are
## all public or all private (CHECK-DERIVATION-SHAPE). The method may not have a
## reserved name, nor the name of a method of another group that is called on the other receiver, and no module but
## std/derive may declare a group of std/derive (CHECK-REDEFINED-NAME). So each method name is called on one receiver
## in the whole program; the methods of std/derive come first, so a clash with one is reported at the other.
def register(cx: State.Cx, modules: List[Linker.LinkedModule]) -> Result[State.Cx]
  st = State.fresh()
  builtin = derive_functions(modules)
  builtin_names = Set.new(builtin.map do |node: Ast.FunctionDecl| node.attributes[0].args[0].name end)
  kinds: Map[String, State.DerivedOn] = {}
  owners: Map[String, String] = {}
  for node in builtin
    kinds = kinds.put(T.display_name(node.name), shape_of(node))
    owners = owners.put(T.display_name(node.name), node.attributes[0].args[0].name)
  end

  groups = cx.groups
  for module in modules
    here = State.within(cx, module.file, module.prefix)
    public = public_functions(module.parsed.declarations)
    visible: Map[String, Bool] = {}
    for decl in module.declarations
      case decl
        Ast.Decl.Function(node) ->
          found = try of_function(here, st, node)
          if found.some?
            arg = found.unwrap!
            method = T.display_name(node.name)
            on = shape_of(node)
            if visible.get(arg.name, public.include?(method)) != public.include?(method)
              message = "the functions of the derivation #{arg.name} are public and private"
              help = "move every function of #{arg.name} above private, or every one below it"
              return error(shape_failure(here, st, message, node.name_span, help))
            end

            visible = visible.put(arg.name, public.include?(method))
            if module.key != Declarations.DERIVE_KEY
              if builtin_names.include?(arg.name)
                message = "#{arg.name} is a derivation of std/derive"
                help = "choose another name for the derivation"
                return error(State.fail_help(here, st, "CHECK-REDEFINED-NAME", message, arg.span, help))
              elsif kinds.get(method, on) != on
                message = "#{method} of the derivation #{owners[method]} is called on #{receiver(kinds[method])}, "
                message += "so a method called on #{receiver(on)} cannot be named #{method}"
                return error(State.fail_help(here, st, "CHECK-REDEFINED-NAME", message, node.name_span, RENAME))
              end

              kinds = kinds.put(method, on)
              owners = owners.put(method, T.display_name(arg.name))
            end

            key = module.prefix + arg.name
            derived = State.Derived(template: node.name, on: on)
            groups = groups.put(key, groups.get(key, {}).put(method, derived))
          end

        _ -> next
      end
    end
  end

  ok(cx.with(groups: groups))
end

## Whether the function declares a derivation.
def derivation?(node: Ast.FunctionDecl) -> Bool
  node.attributes.any? do |attribute: Ast.Attribute| attribute.name == "Derivation" end
end

## The methods that the attributes of a struct derive, by name, from the groups that its `@Derive(...)` names: a known
## attribute (CHECK-UNKNOWN-ATTRIBUTE), once (CHECK-DUPLICATE-ATTRIBUTE, as for a derivation named twice), a known
## group (CHECK-UNKNOWN-DERIVATION), and no method that a field (for a method of a value) or another derivation of the
## struct already gives (CHECK-DERIVE-CLASH).
def of_struct(cx: State.Cx, st: State.St, node: Ast.StructDecl) -> Result[Map[String, State.Derived]]
  found: Map[String, State.Derived] = {}
  given_by: Map[String, String] = {}
  seen: Set[String] = Set.new([])
  for attribute in node.attributes
    try known_attribute(cx, st, attribute, "Derive", "a struct")
    if seen.include?(attribute.name)
      message = "a second @#{attribute.name} on struct #{T.display_name(node.name)}"
      help = "list every derivation in one @#{attribute.name}(...)"
      return error(State.fail_help(cx, st, "CHECK-DUPLICATE-ATTRIBUTE", message, attribute.name_span, help))
    end

    seen = seen.add(attribute.name)
    named: Set[String] = Set.new([])
    for arg in attribute.args
      if !cx.groups.has_key?(arg.linked)
        return error(unknown_derivation(cx, st, arg))
      elsif named.include?(arg.linked)
        message = "#{arg.name} is derived twice"
        return error(State.fail_help(cx, st, "CHECK-DUPLICATE-ATTRIBUTE", message, arg.span, "remove this one"))
      end

      named = named.add(arg.linked)
      group = cx.groups[arg.linked]
      for method in group.keys
        if given_by.has_key?(method)
          message = "#{method} is derived by both #{given_by[method]} and #{arg.name}"
          return error(State.fail_help(cx, st, "CHECK-DERIVE-CLASH", message, arg.span, "derive only one of them"))
        elsif group[method].on == State.DerivedOn.Value and field?(node, method)
          message = "struct #{T.display_name(node.name)} has a field \"#{method}\", so it cannot derive #{method}"
          help = "rename the field, or call #{call_form(cx, arg)}#{method}(value) instead"
          return error(State.fail_help(cx, st, "CHECK-DERIVE-CLASH", message, arg.span, help))
        end

        given_by = given_by.put(method, arg.name)
        found = found.put(method, group[method])
      end
    end
  end

  ok(found)
end

## The function of the method `name` that the struct `target` derives for a value; none for any other type, name or
## derivation of the type (from_map, called on the struct's name).
def value_method(cx: State.Cx, target: T.Type, name: String) -> Optional[String]
  return none if !T.is?(target, "Struct")

  case cx.derived.get(T.name(target), {}).get(name)
    some(found) if found.on == State.DerivedOn.Value -> some(found.template)
    _ -> none
  end
end

## The function of the derivation `name` that the struct with the linked name `type` derives and that is called on its
## name; none for any other.
def type_method(cx: State.Cx, type: String, name: String) -> Optional[String]
  case cx.derived.get(type, {}).get(name)
    some(found) if found.on == State.DerivedOn.Type -> some(found.template)
    _ -> none
  end
end

## True when a group of the program gives a method `name` that is called on the struct's name, or std/derive does in a
## program that does not link it.
def type_level?(cx: State.Cx, name: String) -> Bool
  case methods(cx.groups).get(name)
    some(State.DerivedOn.Type) -> true
    _ -> cx.groups.empty? and UNLINKED_TYPE_CALLS.include?(name)
  end
end

## What each method that a generic struct derives is called on, by the prefix of each module whose generic functions
## may call it: the module of the struct and the modules that import it, directly or through others, as only those can
## name the struct or get one from a function. So a derivation of the program makes no function of std/ a template.
## The templates are found (comptime_templates.agc) from the attributes, before the structs are registered.
def derived_by(
  groups: Map[String, Map[String, State.Derived]],
  modules: List[Linker.LinkedModule],
) -> Map[String, Map[String, State.DerivedOn]]
  importers = importers_of(modules)
  out: Map[String, Map[String, State.DerivedOn]] = {}
  for module in modules
    kinds = methods(generic_groups(groups, module))
    next if kinds.empty?

    for prefix in reaching(importers, module.prefix)
      seen = out.get(prefix, {})
      for method in kinds.keys
        seen = seen.put(method, kinds[method])
      end

      out = out.put(prefix, seen)
    end
  end

  out
end

## The call of a derivation of the type as written, with the parameter names of its function: `User.from_map(map)`,
## or `User.row_schema` for a function without parameters.
def type_call_text(cx: State.Cx, shown: String, name: String, template: String) -> String
  # The template of a derivation is a function of the program (Cx.groups): a missing one is a bug, so the index halts.
  names = cx.functions[template].names
  return "#{shown}.#{name}" if names.empty?

  "#{shown}.#{name}(#{names.join(", ")})"
end

## True when the function `template` is a derivation of the type, whose `T` only the struct's name binds.
def type_template?(cx: State.Cx, template: String) -> Bool
  cx.groups.values.any? do |group: Map[String, State.Derived]|
    group.values.any? do |found: State.Derived| found.template == template and found.on == State.DerivedOn.Type end
  end
end

## True when a group that the module of the call can name gives the method `name`, or std/derive does in a program
## that does not link it.
def derivable?(cx: State.Cx, name: String) -> Bool = group_giving(cx, cx.prefix, name) != ""

## A derivation that the struct does not have: the attribute that gives it, or the group to add to the one it has, ""
## when no group gives `name`. A derivation of the type (from_map) on a value is called on the struct's name instead.
def missing_help(cx: State.Cx, target: T.Type, name: String) -> String
  shown = T.display_name(T.name(target))
  template = type_method(cx, T.name(target), name)
  if template.some?
    return "#{name} is called on the struct, as in #{type_call_text(cx, shown, name, template.unwrap!)}"
  end

  group = group_giving(cx, home_of(cx, T.name(target)), name)
  return "" if group == ""

  return "add #{group} to the @Derive(...) of struct #{shown}" if cx.derived.has_key?(T.name(target))

  "add @Derive(#{group}) above struct #{shown}"
end

private

## The derivations of std/derive, which the help names in a program that does not link std/derive, so has no group of
## it, and those of them called on the struct's name.
UNLINKED_HELP = ["to_map", "key", "from_map"]
UNLINKED_TYPE_CALLS = ["from_map"]

RENAME = "rename the function"

# The `@Derivation` argument of a function, or none for a function without one. `@Native` marks are not its matter
# (native_marks.agc).
def of_function(cx: State.Cx, st: State.St, node: Ast.FunctionDecl) -> Result[Optional[Ast.AttributeArg]]
  attributes = node.attributes.filter do |attribute: Ast.Attribute| attribute.name != Ast.NATIVE_MARK end
  return ok(none) if attributes.empty?

  for attribute in attributes
    try known_attribute(cx, st, attribute, "Derivation", "a def")
  end

  if attributes.size > 1
    message = "a second @Derivation on #{T.display_name(node.name)}"
    help = "a function belongs to one derivation"
    return error(State.fail_help(cx, st, "CHECK-DUPLICATE-ATTRIBUTE", message, attributes[1].name_span, help))
  end

  args = attributes[0].args
  if args.size > 1
    help = "a function belongs to one derivation; remove this name"
    return error(shape_failure(cx, st, "@Derivation takes one name, the derivation", args[1].span, help))
  elsif args[0].name.include?(".")
    help = "a derivation is declared in its own module: write @Derivation(#{args[0].name.split(".")[1]})"
    return error(shape_failure(cx, st, "@Derivation takes a name without an alias", args[0].span, help))
  end

  try check_shape(cx, st, node)
  try check_reserved(cx, st, node)
  ok(some(args[0]))
end

# CHECK-UNKNOWN-ATTRIBUTE for an attribute other than `expected`, the one attribute above `place`.
def known_attribute(
  cx: State.Cx,
  st: State.St,
  attribute: Ast.Attribute,
  expected: String,
  place: String,
) -> Result[Bool]
  return ok(true) if attribute.name == expected

  message = "unknown attribute \"#{attribute.name}\""
  marks: List[String] = []
  if place == "a def"
    marks = [Ast.NATIVE_MARK]
  end

  help = Help.near(attribute.name, [expected].concat(marks), [])
  if ATTRIBUTE_NAMES.include?(attribute.name) or attribute.name == Ast.NATIVE_MARK
    message = "@#{attribute.name} does not go above #{place}"
    help = "above #{place}, the attribute is @#{expected}(...)"
  end

  error(State.fail_help(cx, st, "CHECK-UNKNOWN-ATTRIBUTE", message, attribute.name_span, help))
end

# One type parameter, and a value of it as the only parameter or the type parameter in no parameter.
def check_shape(cx: State.Cx, st: State.St, node: Ast.FunctionDecl) -> Result[Bool]
  name = T.display_name(node.name)
  if node.type_parameters.size != 1
    at = node.name_span
    if node.type_parameters.size > 1
      at = node.type_parameter_spans[1]
    end

    help = "write def #{name}[T](value: T)"
    return error(shape_failure(cx, st, "a derivation has one type parameter, the struct", at, help))
  end

  parameter = node.type_parameters[0]
  return ok(true) if value_shape?(node) or type_shape?(node)

  at = node.name_span
  holding = node.params.find do |param: Ast.Param| mentions?(param.type, parameter) end
  if node.params.size > 1 and value_parameter?(node.params[0], parameter)
    at = node.params[1].span
  elsif holding.ok?
    at = holding.unwrap!.span
  end

  message = "a derivation takes the value it is derived for as its only parameter, or no value of #{parameter}"
  help = "write def #{name}[#{parameter}](value: #{parameter}), or leave #{parameter} out of the parameters"
  error(shape_failure(cx, st, message, at, help))
end

# CHECK-REDEFINED-NAME for a method name that every struct value, or every type, already has.
def check_reserved(cx: State.Cx, st: State.St, node: Ast.FunctionDecl) -> Result[Bool]
  name = T.display_name(node.name)
  reserved = VALUE_RESERVED
  receiver = "value"
  if shape_of(node) == State.DerivedOn.Type
    reserved = TYPE_RESERVED
    receiver = "Type"
  end

  return ok(true) if !reserved.include?(name)

  message = "#{receiver}.#{name} is a builtin, so a derivation cannot be named #{name}"
  error(State.fail_help(cx, st, "CHECK-REDEFINED-NAME", message, node.name_span, RENAME))
end

def shape_failure(cx: State.Cx, st: State.St, message: String, span: Source.Span, help: String) -> String
  State.fail_help(cx, st, "CHECK-DERIVATION-SHAPE", message, span, help)
end

# A derivation of a value takes the value as its only parameter; one of the type (check_shape) is called on the
# struct's name.
def shape_of(node: Ast.FunctionDecl) -> State.DerivedOn
  return State.DerivedOn.Value if value_shape?(node)

  State.DerivedOn.Type
end

# A derivation of the type has `T` in no parameter: the struct's name binds it.
def type_shape?(node: Ast.FunctionDecl) -> Bool
  parameter = node.type_parameters[0]
  !node.params.any? do |param: Ast.Param| mentions?(param.type, parameter) end
end

def value_shape?(node: Ast.FunctionDecl) -> Bool
  return false if node.params.size != 1 or node.type_parameters.size != 1

  value_parameter?(node.params[0], node.type_parameters[0])
end

def value_parameter?(param: Ast.Param, parameter: String) -> Bool
  param.type.name == parameter and param.type.args.empty?
end

def mentions?(type: Ast.TypeRef, parameter: String) -> Bool
  type.name == parameter or type.args.any? do |arg: Ast.TypeRef| mentions?(arg, parameter) end
end

# The names of the public functions of the declarations of a module.
def public_functions(declarations: List[Ast.Decl]) -> Set[String]
  names: List[String] = []
  for decl in declarations
    case decl
      Ast.Decl.Export(node) -> names = names.push(Declarations.name_of(node.declaration))
      _ -> next
    end
  end

  Set.new(names)
end

# The functions of std/derive that declare a derivation.
def derive_functions(modules: List[Linker.LinkedModule]) -> List[Ast.FunctionDecl]
  found: List[Ast.FunctionDecl] = []
  for module in modules
    next if module.key != Declarations.DERIVE_KEY

    for decl in module.declarations
      case decl
        Ast.Decl.Function(node) if derivation?(node) and !node.attributes[0].args.empty? -> found = found.push(node)
        _ -> next
      end
    end
  end

  found
end

def receiver(on: State.DerivedOn) -> String
  case on
    State.DerivedOn.Value -> "a value"
    State.DerivedOn.Type -> "the struct's name"
  end
end

# The groups that the generic structs of a module derive.
def generic_groups(
  groups: Map[String, Map[String, State.Derived]],
  module: Linker.LinkedModule,
) -> Map[String, Map[String, State.Derived]]
  named: Map[String, Map[String, State.Derived]] = {}
  for decl in module.declarations
    case decl
      Ast.Decl.Struct(node) if node.type_parameters.size > 0 ->
        for attribute in node.attributes
          for arg in attribute.args
            if groups.has_key?(arg.linked)
              named = named.put(arg.linked, groups[arg.linked])
            end
          end
        end

      _ -> next
    end
  end

  named
end

# The prefixes of the modules that import each module, by its prefix: through an alias or by name. A name without a
# prefix names no imported module.
def importers_of(modules: List[Linker.LinkedModule]) -> Map[String, List[String]]
  prefixes: Map[String, String] = {}
  for module in modules
    prefixes = prefixes.put(module.key, module.prefix)
  end

  out: Map[String, List[String]] = {}
  for module in modules
    imported = module.named.values.map do |name: String| Linker.prefix_of(name) end
    for key in module.aliases.values
      if prefixes.has_key?(key)
        imported = imported.push(prefixes[key])
      end
    end

    for prefix in Set.new(imported.filter do |prefix: String| prefix != "" end).to_a
      out = out.put(prefix, out.get(prefix, []).push(module.prefix))
    end
  end

  out
end

# The module `prefix` and every module that imports it, directly or through others.
def reaching(importers: Map[String, List[String]], prefix: String) -> List[String]
  found = [prefix]
  seen = Set.new([prefix])
  at = 0
  while at < found.size
    for importer in importers.get(found[at], [])
      if !seen.include?(importer)
        seen = seen.add(importer)
        found = found.push(importer)
      end
    end

    at += 1
  end

  found
end

# What each method of the groups is called on (one receiver for each name, as `register` checks).
def methods(groups: Map[String, Map[String, State.Derived]]) -> Map[String, State.DerivedOn]
  out: Map[String, State.DerivedOn] = {}
  for key in groups.keys
    for method in groups[key].keys
      if !out.has_key?(method)
        out = out.put(method, groups[key][method].on)
      end
    end
  end

  out
end

# The group that gives the method `name`, as the module with `prefix` writes it in `@Derive(...)` (nameable), else
# the derivations of std/derive for a program with no group (UNLINKED_HELP); "" when none does.
def group_giving(cx: State.Cx, prefix: String, name: String) -> String
  groups = nameable(cx, prefix)
  for written in groups.keys.sort
    return written if cx.groups[groups[written]].has_key?(name)
  end

  return name if cx.groups.empty? and UNLINKED_HELP.include?(name)

  ""
end

# The groups that the module with `prefix` may name in `@Derive(...)`, by the name it writes for each: its own and
# those of std/derive bare, and the public groups of each module it imports through an alias as `Alias.group`.
def nameable(cx: State.Cx, prefix: String) -> Map[String, String]
  by_key: Map[String, Linker.LinkedModule] = {}
  derive_prefix = ""
  for module in cx.modules
    by_key = by_key.put(module.key, module)
    if module.key == Declarations.DERIVE_KEY
      derive_prefix = module.prefix
    end
  end

  out: Map[String, String] = {}
  for key in cx.groups.keys
    owner = Linker.prefix_of(key)
    if owner == prefix or owner == derive_prefix
      out = out.put(T.display_name(key), key)
    end
  end

  for module in cx.modules
    next if module.prefix != prefix

    for alias in module.aliases.keys
      if by_key.has_key?(module.aliases[alias]) and module.aliases[alias] != Declarations.DERIVE_KEY
        target = by_key[module.aliases[alias]]
        for group in Declarations.public_derivation_groups(target.parsed.declarations).to_a
          if cx.groups.has_key?(target.prefix + group)
            out = out.put("#{alias}.#{group}", target.prefix + group)
          end
        end
      end
    end
  end

  out
end

# The prefix of the module that declares the struct with the linked name `type`, or the module of the call when no
# module has that prefix.
def home_of(cx: State.Cx, type: String) -> String
  prefix = Linker.prefix_of(type)
  return prefix if cx.modules.any? do |module: Linker.LinkedModule| module.prefix == prefix end

  cx.prefix
end

# CHECK-UNKNOWN-DERIVATION, with the groups that the struct's module may name as help: a group of an imported module
# of that name in its alias form, else the closest name, else the list.
def unknown_derivation(cx: State.Cx, st: State.St, arg: Ast.AttributeArg) -> String
  known = nameable(cx, cx.prefix).keys.sort
  guess = Help.near(arg.name, known, [])
  qualified = known.find do |written: String| written.end_with?(".#{arg.name}") end
  if qualified.ok?
    guess = "did you mean \"#{qualified.unwrap!}\"?"
  end

  help = "the derivations are #{known.join(", ")}"
  if guess != ""
    help = guess
  end

  State.fail_help(cx, st, "CHECK-UNKNOWN-DERIVATION", "unknown derivation \"#{arg.name}\"", arg.span, help)
end

# How the function of a derivation is called by name: bare in the module that declares it, through the alias of
# `@Derive(Alias.group)` for one of another module, through `Derive.` for one of std/derive.
def call_form(cx: State.Cx, arg: Ast.AttributeArg) -> String
  return "" if arg.linked == cx.prefix + arg.name
  return arg.name.split(".")[0] + "." if arg.name.include?(".")

  "Derive."
end

def field?(node: Ast.StructDecl, name: String) -> Bool
  node.fields.any? do |field: Ast.FieldDecl| field.name == name end
end
