## The derivations of `@Derive(...)` (docs/grammar/06-semantics.md, "Derived methods"): the names a struct may derive
## and what each is called on, the methods that the attributes of one struct give it (State.Cx.derived), and the
## lookups and helps of a derived method.

import Ast from "../syntax/ast"
import T from "../syntax/types"
import Help from "check_help"
import State from "check_state"

## The attributes that may stand above a struct (docs/grammar/05-syntax.md).
ATTRIBUTES = ["Derive"]

## The derivations of std/derive, in the order the help lists them, each with what it is called on: a value, as a
## method without arguments (`user.key`), or the struct's name, with the std/derive function's arguments
## (`User.from_map(map)`).
KNOWN = {"to_map": State.DerivedOn.Value, "key": State.DerivedOn.Value, "from_map": State.DerivedOn.Type}

## The names that `@Derive(...)` takes.
def names() -> List[String] = KNOWN.keys

## True for a derivation called on the struct's name.
def type_level?(name: String) -> Bool
  case KNOWN.get(name)
    some(State.DerivedOn.Type) -> true
    _ -> false
  end
end

## The methods that the attributes of a struct derive, by name: a known attribute (CHECK-UNKNOWN-ATTRIBUTE), once
## (CHECK-DUPLICATE-ATTRIBUTE, as for a derivation named twice), a known derivation (CHECK-UNKNOWN-DERIVATION), and no
## field of the same name (CHECK-DERIVE-CLASH) for a method of a value.
def of_struct(cx: State.Cx, st: State.St, node: Ast.StructDecl) -> Result[Map[String, State.Derived]]
  found: Map[String, State.Derived] = {}
  seen: Set[String] = Set.new([])
  for attribute in node.attributes
    if !ATTRIBUTES.include?(attribute.name)
      help = Help.near(attribute.name, ATTRIBUTES, [])
      message = "unknown attribute \"#{attribute.name}\""
      return error(State.fail_help(cx, st, "CHECK-UNKNOWN-ATTRIBUTE", message, attribute.name_span, help))
    elsif seen.include?(attribute.name)
      message = "a second @#{attribute.name} on struct #{T.display_name(node.name)}"
      help = "list every derivation in one @#{attribute.name}(...)"
      return error(State.fail_help(cx, st, "CHECK-DUPLICATE-ATTRIBUTE", message, attribute.name_span, help))
    end

    seen = seen.add(attribute.name)
    for arg in attribute.args
      if !KNOWN.has_key?(arg.name)
        guess = Help.near(arg.name, KNOWN.keys, [])
        help = "the derivations are #{KNOWN.keys.join(", ")}"
        if guess != ""
          help = guess
        end

        message = "unknown derivation \"#{arg.name}\""
        return error(State.fail_help(cx, st, "CHECK-UNKNOWN-DERIVATION", message, arg.span, help))
      elsif found.has_key?(arg.name)
        message = "#{arg.name} is derived twice"
        return error(State.fail_help(cx, st, "CHECK-DUPLICATE-ATTRIBUTE", message, arg.span, "remove this one"))
      elsif clash?(node, arg.name)
        message = "struct #{T.display_name(node.name)} has a field \"#{arg.name}\", so it cannot derive #{arg.name}"
        help = "rename the field, or call Derive.#{arg.name}(value) instead"
        return error(State.fail_help(cx, st, "CHECK-DERIVE-CLASH", message, arg.span, help))
      end

      found = found.put(arg.name, State.Derived(template: arg.linked, on: KNOWN[arg.name]))
    end
  end

  ok(found)
end

## The std/derive function of the method `name` that the struct `target` derives for a value; none for any other
## type, name or derivation of the type (from_map, called on the struct's name).
def value_method(cx: State.Cx, target: T.Type, name: String) -> Optional[String]
  return none if !T.is?(target, "Struct")

  case cx.derived.get(T.name(target), {}).get(name)
    some(found) if found.on == State.DerivedOn.Value -> some(found.template)
    _ -> none
  end
end

## The std/derive function of the derivation `name` that the struct with the linked name `type` derives and that is
## called on its name; none for any other.
def type_method(cx: State.Cx, type: String, name: String) -> Optional[String]
  case cx.derived.get(type, {}).get(name)
    some(found) if found.on == State.DerivedOn.Type -> some(found.template)
    _ -> none
  end
end

## The call of a derivation of the type as written, with the parameter names of its std/derive function:
## `User.from_map(map)`.
def type_call_text(cx: State.Cx, shown: String, name: String, template: String) -> String
  # The template of a derivation is a function of the program: of_struct takes only the names of std/derive, which
  # the attribute links in. A missing one is a bug, so the index halts.
  "#{shown}.#{name}(#{cx.functions[template].names.join(", ")})"
end

## A derivation that the struct does not have: the attribute that gives it, or the name to add to the one it has. A
## derivation of the type (from_map) on a value is called on the struct's name instead.
def missing_help(cx: State.Cx, target: T.Type, name: String) -> String
  shown = T.display_name(T.name(target))
  template = type_method(cx, T.name(target), name)
  if template.some?
    return "#{name} is called on the struct, as in #{type_call_text(cx, shown, name, template.unwrap!)}"
  end

  return "add #{name} to the @Derive(...) of struct #{shown}" if cx.derived.has_key?(T.name(target))

  "add @Derive(#{name}) above struct #{shown}"
end

private

# A field with the name of a derivation of a value, which `value.name` could not tell apart.
def clash?(node: Ast.StructDecl, name: String) -> Bool
  !type_level?(name) and node.fields.any? do |field: Ast.FieldDecl| field.name == name end
end
