## The help texts of the checker: the tables of check_tables.agc loaded into Maps once, and the helps
## that depend only on types or names. A help is a String, and "" means there is none.

import Model from "../catalog/builtin_model"
import RubyForm from "ruby_form"
import Suggest from "../syntax/suggest"
import Types from "../syntax/types"
import Data from "check_tables"

## The help for positional options where the spawns take Process.Options (a type mismatch or, past three arguments, an
## arity error).
PROCESS_OPTIONS_HELP = "the options go in a record: Process.Options(timeout_ms: 5000, chdir: \"dir\")"

## The help for an Error where a String goes: the payload of error(e) was a String before it was an Error.
ERROR_TEXT_HELP = "an Error is not a String: its text is its message field, e.message"

## The tables of check_tables.agc, built once per run. A key is the receiver kind and the name, `String.size`.
struct Tables
  modules: Map[String, String]
  aliases: Map[String, String]
  foreign_names: Map[String, String]
  foreign_methods: Map[String, List[String]]
  kind_methods: Map[String, String]
end

## The tables of this run.
def tables() -> Tables
  Tables(
    modules: Data.method_modules(),
    aliases: Data.method_aliases(),
    foreign_names: Data.foreign_names(),
    foreign_methods: Data.foreign_methods(),
    kind_methods: Data.foreign_kind_methods(),
  )
end

## The help of a type mismatch: how to convert the actual type into the expected one (conversion-help).
def conversion(expected: Types.Type, actual: Types.Type) -> String
  return ERROR_TEXT_HELP if Types.same?(expected, Types.Type.String) and Types.error?(actual)
  return ERROR_TEXT_HELP if Types.error?(expected) and Types.same?(actual, Types.Type.String)

  if Types.is?(actual, "Result") and Types.same?(Types.item(actual), expected)
    return (
      "this is #{Types.to_text(actual)}; unwrap it with a ! form (#{unwrap_form(expected)}), " +
      "with r.unwrap!, or with try inside a function that returns Result"
    )
  end

  # try and a Result-typed place take a Result: an Optional becomes one through to_result.
  if Types.is?(expected, "Result") and Types.is?(actual, "Optional")
    return "this is #{Types.to_text(actual)}; turn it into a Result with .to_result(\"message\")"
  end

  # A value where an Optional of its type goes (HTTP.ClientOptions(tls: context)).
  if Types.is?(expected, "Optional") and Types.same?(Types.item(expected), actual)
    return "this is #{Types.to_text(actual)}; wrap it with some(...) for #{Types.to_text(expected)}"
  end

  # The builtin Ref and a struct or enum named Ref print alike: the root file's own type, or a module's.
  if Types.to_text(expected) == "Ref" and Types.to_text(actual) == "Ref"
    declared = expected
    if Types.is?(expected, "Opaque")
      declared = actual
    end

    if Types.name(declared) == "Ref"
      return "the Ref of Ref.new is the builtin token; in this file, Ref names the file's own type Ref"
    end

    return "two types print as Ref: the builtin token of Ref.new and a struct or enum named Ref of another module"
  end

  # A PEM path where a context goes, as in the TLS forms before contexts (19a): a client or a server one.
  context = Types.Type.Opaque("TLS.Context")
  if Types.same?(expected, context) and Types.same?(actual, Types.Type.String)
    return (
      "a TLS.Context holds the PEM files: build one with TLS.client_context(...) to connect " +
      "or TLS.server_context(...) to listen"
    )
  end

  # A PEM path where an optional context goes (HTTP.ClientOptions(tls: "ca.pem"), the ca_file before contexts).
  optional_context = Types.is?(expected, "Optional") and Types.same?(Types.item(expected), context)
  if optional_context and Types.same?(actual, Types.Type.String)
    return (
      "a TLS.Context holds the PEM files: pass some(context), with the context from " +
      "TLS.client_context(...) or TLS.server_context(...)"
    )
  end

  # A positional option where the options record goes, as in the spawns before Process.Options.
  options = Types.Type.Struct("Process.Options", [])
  return PROCESS_OPTIONS_HELP if Types.same?(expected, options) and !Types.is?(actual, "Struct")

  return void_block_help(actual) if void_block?(expected, actual)

  convert_help(expected, actual)
end

## The help for a name another language has but Agentica does not, or "".
def foreign(tables: Tables, name: String) -> String = tables.foreign_names.get(name, "")

## The "did you mean" help for the closest of the candidates and the shared names, or "". A builtin that has a Ruby
## method form is offered in it (`list.select`, not `List.filter`).
def near(name: String, candidates: List[String], shared: List[String]) -> String
  case Suggest.closest_among(name, candidates, shared)
    some(found) -> "did you mean \"#{RubyForm.shown(found)}\"?"
    none -> ""
  end
end

## The field names alone, as "fields: a, b".
def field_list(fields: List[Model.Named]) -> String
  names = fields.map do |field: Model.Named| field.name end
  "fields: #{names.join(", ")}"
end

## The help of a missing or unknown field: a guess if one is close, then the field names.
def field_help(name: String, fields: List[Model.Named]) -> String
  names = fields.map do |field: Model.Named| field.name end
  all = field_list(fields)
  guess = near(name, names, [])
  return all if guess == ""

  "#{guess} #{all}"
end

private

# Whether a Task or a function that gives nothing is expected where the other one gives a value.
def void_block?(expected: Types.Type, actual: Types.Type) -> Bool
  return Types.is?(Types.item(expected), "Void") if Types.is?(expected, "Task") and Types.is?(actual, "Task")

  return false if !Types.is?(expected, "Fn") or !Types.is?(actual, "Fn")

  Types.same?(expected, Types.Type.Fn(Types.params(actual), Types.Type.Void))
end

# How to give nothing: a block gives its last value, also that of each branch of a last `if` or `case`.
def void_block_help(actual: Types.Type) -> String
  change = "or change the type to #{Types.to_text(actual)}"
  if Types.is?(actual, "Fn")
    return "the function gives a value; to give none, use a block that ends with _ = value, #{change}"
  end

  "a block gives its last value, also from a last if or case; to give none, end it with _ = value, #{change}"
end

# What a failed unwrap suggests, by the type that was expected.
def unwrap_form(expected: Types.Type) -> String
  if Types.is?(expected, "Int")
    return "s.to_i!"
  elsif Types.is?(expected, "Float")
    return "s.to_f!"
  elsif Types.is?(expected, "String")
    return "gets!"
  end

  "such as s.to_i!"
end

def convert_help(expected: Types.Type, actual: Types.Type) -> String
  if Types.is?(expected, "String") and Types.is?(actual, "Int")
    return "convert it with n.to_s"
  elsif Types.is?(expected, "String") and Types.is?(actual, "Float")
    return "convert it with x.to_s"
  elsif Types.is?(expected, "Int") and Types.is?(actual, "String")
    return "convert it with s.to_i!"
  elsif Types.is?(expected, "Float") and Types.is?(actual, "String")
    return "convert it with s.to_f!"
  elsif Types.is?(expected, "Float") and Types.is?(actual, "Int")
    return "convert it with n.to_f"
  elsif Types.is?(expected, "Result") and !Types.is?(actual, "Result")
    return "give a Result with ok() or error(\"message\")" if Types.is?(Types.item(expected), "Void")

    return "give a Result with ok(...) or error(\"message\")"
  elsif Types.is?(expected, "Int") and Types.is?(actual, "Float")
    return "convert it with x.to_i!, which truncates"
  elsif Types.is?(expected, "Float32") and Types.is?(actual, "Float")
    return "convert it with x.to_float32, which rounds"
  elsif Types.is?(expected, "Float") and Types.is?(actual, "Float32")
    return "convert it with x.to_f"
  end

  ""
end
