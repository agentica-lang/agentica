## The builtin functions and tables the linker, checker, and lowering read. The tables are module constants derived
## from builtins_data.agc, the builtins_<module>.agc rows and prelude_data.agc.

import {prelude_name} from "../syntax/prelude_name"
import Text from "../syntax/text"
import Types from "../syntax/types"
import Model from "builtin_model"
import {
  ENUMS as DATA_ENUMS,
  ERROR_KINDS as DATA_ERROR_KINDS,
  FAMILIES as DATA_FAMILIES,
  HANDLE_TYPES,
  OPAQUE_TYPES as DATA_OPAQUE_TYPES,
  RECORDS as DATA_RECORDS,
  RESERVED_TYPE_NAMES,
  SEALED_RECORDS,
  STD_ONLY_IMPORTS,
  TYPE_DESCRIPTIONS as DATA_TYPE_DESCRIPTIONS,
} from "builtins_data"
import {BUILTIN_ROWS} from "builtins_rows"
import {PRELUDE_ONLY as DATA_PRELUDE_ONLY, ROWS as PRELUDE_ROWS} from "prelude_data"

FUNCTION_ALIASES = {"GC.collect": "GC.start"}
ENTRIES: Map[String, Model.Builtin] = BUILTIN_ROWS.reduce(EMPTY_BUILTINS) do |found, row| found.put(row.name, row) end

RECORDS: Map[String, List[Model.Named]] = DATA_RECORDS.reduce(EMPTY_RECORDS) do |found, record|
  found.put(record.name, record.fields)
end

ENUMS: Map[String, Model.EnumDef] = DATA_ENUMS.reduce(EMPTY_ENUMS) do |found, definition|
  found.put(definition.name, definition)
end

OPAQUE_TYPES = Set.new(DATA_OPAQUE_TYPES)

## The builtin records that only their builtins build (Time.Date): no construction, .with or JSON.
SEALED = Set.new(SEALED_RECORDS)

## The builtin type of a family that is a type of its own in the checker, not a record, enum or opaque type: JSON.Value
## is Types.Type.Json.
JSON_VALUE = "JSON.Value"

## Every builtin type: the records, enums and opaque types, and JSON.Value.
TYPE_NAMES = RECORDS.keys.concat(ENUMS.keys).concat(DATA_OPAQUE_TYPES).concat([JSON_VALUE])

TYPE_DESCRIPTIONS = DATA_TYPE_DESCRIPTIONS

FAMILY_TYPES = Set.new(FAMILY_TYPE_NAMES)

HANDLES = Set.new(HANDLE_TYPES)
RESERVED = Set.new(RESERVED_TYPE_NAMES)

## The names of the attributes: `@Derive` above a struct and `@Derivation` above a def. No declaration, import alias or
## imported name may take one, except the alias of std/derive itself, `import Derive from "std/derive"`.
ATTRIBUTE_NAMES = Set.new(["Derive", "Derivation"])

## Every builtin module or type prefix (reserved types, std-only modules, builtin types, catalog rows, and internal
## VM-only prefixes) that a `host module` cannot take.
TYPE_PREFIXES = Set.new(TYPE_NAMES.map do |name: String| name.split(".")[0] end)
ROW_PREFIXES = Set.new(
  BUILTIN_ROWS.flat_map do |row: Model.Builtin| [row.name.split(".")[0], row.implementation.split(".")[0]] end,
)
BUILTIN_MODULES = (
  RESERVED.union(Set.new(STD_ONLY_IMPORTS.keys))
    .union(TYPE_PREFIXES)
    .union(ROW_PREFIXES)
    .union(Set.new(["Enum", "Format", "Value"]))
)

STD_ONLY = STD_ONLY_IMPORTS

## The kinds of the errors that the builtins and std/ build.
ERROR_KINDS = DATA_ERROR_KINDS

PRELUDE: Map[String, Model.PreludeRow] = PRELUDE_ROWS.reduce(EMPTY_PRELUDE) do |found, row|
  found.put(row.name, row)
end

PRELUDE_ONLY = Set.new(DATA_PRELUDE_ONLY)

## Builtins that a program writes as an operator: `xs + ys` is List.concat. The name still checks, because the
## compiler's own source calls it and stage0 must compile that source, but no user text (help, did-you-mean) shows it.
OPERATOR_ONLY = Set.new(["List.concat"])

PUBLIC_NAMES = ENTRIES.keys.filter do |name|
  !STD_ONLY.has_key?(name.split(".")[0]) and !PRELUDE_ONLY.include?(name) and !OPERATOR_ONLY.include?(name)
end

## The builtin families (builtins_data.agc, builtins_<module>.agc), each with its members: Family.Member is a group of
## functions, the rows named Family.Member.fn, or a builtin type of that name. Members are sorted by name.
FAMILY_MEMBERS: Map[String, List[String]] = DATA_FAMILIES.reduce(EMPTY_FAMILIES) do |found, family|
  functions = ENTRIES.keys.filter do |name: String| name.start_with?("#{family}.") and name.split(".").size == 3 end
  types = FAMILY_TYPE_NAMES.filter do |name: String| name.start_with?("#{family}.") end
  members = functions.concat(types).map do |name: String| name.split(".")[1] end
  found.put(family, members.uniq.sort)
end

## The rows that are methods of a record of a family: Family.Record.fn whose first parameter is that record
## (Time.DateTime.to_i). A program writes them only on a value of the record, `t.to_i`.
RECORD_METHODS = Set.new(
  PUBLIC_NAMES.filter do |name|
    parts = name.split(".")
    parameters = ENTRIES[name].parameters
    parts.size == 3 and parameters.size > 0 and parameters[0].type == Types.Type.Struct("#{parts[0]}.#{parts[1]}", [])
  end,
)

## The records of a family that have methods: the receiver kinds of RECORD_METHODS, whose kind is the record's name and
## whose methods are the rows under it.
METHOD_RECORDS = Set.new(
  RECORD_METHODS.to_a.map do |name|
    parts = name.split(".")
    "#{parts[0]}.#{parts[1]}"
  end,
)

## The rows that are methods of an opaque type of a family: Family.Type.fn whose first parameter is that opaque type
## (OpenSSL.PKey.sign). A program writes them on a value of the handle, `key.sign(data)`.
OPAQUE_METHODS = Set.new(
  PUBLIC_NAMES.filter do |name|
    parts = name.split(".")
    parameters = ENTRIES[name].parameters
    (
      parts.size == 3 and
      FAMILY_MEMBERS.has_key?(parts[0]) and
      parameters.size > 0 and
      parameters[0].type == Types.Type.Opaque("#{parts[0]}.#{parts[1]}")
    )
  end,
)

## The opaque types of a family that have methods: the receiver kinds of OPAQUE_METHODS.
METHOD_OPAQUES = Set.new(
  OPAQUE_METHODS.to_a.map do |name|
    parts = name.split(".")
    "#{parts[0]}.#{parts[1]}"
  end,
)

## The public builtins a call can name, for the did-you-mean of an unknown name. Any other name with two dots
## (Native.Mutex.synchronize) is a method of a builtin type, written only on a value of it, so it is left out; a
## function of a family member (OpenSSL.Digest.sha256) stays, and so does one of a family type that takes no value of
## it first (Time.Date.new, OpenSSL.PKey.read).
CALLABLE_NAMES = PUBLIC_NAMES.filter do |name|
  parts = name.split(".")
  (
    parts.size < 3 or
    (FAMILY_MEMBERS.has_key?(parts[0]) and !RECORD_METHODS.include?(name) and !OPAQUE_METHODS.include?(name))
  )
end

BARE_NAMES = Set.new(ENTRIES.keys.filter do |name| !name.include?(".") end)

## Whether a program may not declare an enum of this name: a std-only family with a record of its own
## (LogRegistry.Event). After linking, a construction of that record and of a variant Event of the program's enum would
## be the same text, so the enum stays reserved; a struct or a type alias of the name is free.
def record_family?(name: String) -> Bool
  STD_ONLY.has_key?(name) and RECORDS.keys.any? do |record| record.start_with?("#{name}.") end
end

## Whether a builtin record, enum or opaque type has this name (HttpWire.Request, LogRegistry.Level, HttpWire.Server).
def type_named?(name: String) -> Bool = RECORDS.has_key?(name) or ENUMS.has_key?(name) or OPAQUE_TYPES.include?(name)

## Whether a builtin enum has no type parameters and no payload on any variant (System.Signal), so that `Type.values`
## and `Type.parse` take it.
def plain_enum?(name: String) -> Bool
  found = ENUMS.get(name)
  return false if found.none?

  (
    found.unwrap!.parameters.size == 0 and
    found.unwrap!.variants.all? do |variant: Model.Variant| variant.payload.size == 0 end
  )
end

## The enum and the variant of a default written "Enum.Variant": the variant is after the last dot, so the enum may
## be a member of a family (LogRegistry.Level.Info).
def default_variant(name: String) -> List[String]
  parts = name.split(".")
  variant = parts[parts.size - 1]
  [name.slice(0, name.length - variant.length - 1), variant]
end

## True when the name is Family.Member.fn, a function of a member of a builtin family.
def member_function?(name: String) -> Bool
  parts = name.split(".")
  parts.size == 3 and member?(parts[0], parts[1])
end

## True when the family has the member: Family.Member names a group of functions or a builtin type.
def member?(family: String, member: String) -> Bool
  found = FAMILY_MEMBERS.get(family)
  found.some? and found.unwrap!.include?(member)
end

## True when Family.Member names a builtin type (a record, an enum or an opaque type) rather than a group of functions.
def member_type?(family: String, member: String) -> Bool = FAMILY_TYPES.include?("#{family}.#{member}")

def function_name(name: String) -> String = FUNCTION_ALIASES.get(name, name)

## The builtin of that name, or none when there is none (builtin-ref without an arity).
def lookup(name: String) -> Optional[Model.Builtin] = ENTRIES.get(name)

## The builtin that the VM knows as `implementation`, or none for one that only the lowering writes. Several may share
## one (`Int.bit_and`, also that of Int8): the one of the same name is first.
def by_implementation(implementation: String) -> Optional[Model.Builtin]
  same = lookup(implementation)
  return same if same.some?

  for row in BUILTIN_ROWS
    for form in [row].concat(row.alternatives)
      return some(row) if form.implementation == implementation
    end
  end

  none
end

## The builtin whose body is the prelude function with this name in the lowered program (prelude_name), or none for a
## helper of the prelude.
def by_prelude_function(function: String) -> Optional[String]
  for row in PRELUDE_ROWS
    return some(row.name) if row.bodies.values.any? do |body| prelude_name("#{row.module}::#{body}") == function end
  end

  none
end

## The form of a builtin that takes that many arguments, or an error when none does. A form with defaults takes every
## count from its required parameters to all of them; a form that takes exactly that many wins.
def form_for(entry: Model.Builtin, arity: Int) -> Result[Model.Builtin]
  form_among([entry].concat(entry.alternatives), arity)
end

## The form for a call: block is true when its last argument is a block (do ... end). A block call takes the block form
## of a builtin that also has a form without a block (File.open), whatever the count; otherwise it is form_for.
def form_for_call(entry: Model.Builtin, arity: Int, block: Bool) -> Result[Model.Builtin]
  forms = [entry].concat(entry.alternatives)
  if block and block_form?(entry)
    return form_among(forms.filter do |form: Model.Builtin| takes_block?(form) end, arity)
  end

  form_for(entry, arity)
end

## The form for a call of that many arguments with no block: the entry alone for a builtin with a block form
## (File.open), since its block form takes the block as its last argument, so it is not a form without one.
def form_without_block(entry: Model.Builtin, arity: Int) -> Result[Model.Builtin]
  return form_among([entry], arity) if block_form?(entry)

  form_for(entry, arity)
end

## The form of the builtin name for a call with that many arguments, the last a block when block is true.
def call_ref(name: String, arity: Int, block: Bool) -> Result[Model.Builtin]
  entry = try lookup(name).to_result("unknown builtin")
  form_for_call(entry, arity, block)
end

## True for a form whose body is a function of the prelude (Rule.Prelude), such as the block form of File.open.
def prelude_form?(form: Model.Builtin) -> Bool
  case form.rule
    Model.Rule.Prelude -> true
    _ -> false
  end
end

## The builtin that `target[index]` runs for a target of that type: `Bytes.at`, or "" for a List or Map, which the VM
## indexes with an instruction of its own. The lowering and `Analysis.bodies` both ask here.
def index_builtin(target: Types.Type) -> String
  return "Bytes.at" if Types.is?(target, "Bytes")

  ""
end

## True when some parameter of the form has a default.
def defaulted?(form: Model.Builtin) -> Bool = first_default(form) < form.parameters.size

## True when the last parameter of a form with defaults has none: it is an Fn, and the last argument (or the block)
## always goes to it, as in a function of the program (check/defaults.agc).
def fn_last?(form: Model.Builtin) -> Bool
  defaulted?(form) and !default_present?(form.parameters[form.parameters.size - 1].default)
end

## The fewest arguments a call of the form takes: the parameters before the first default, and the last Fn after them.
def required_count(form: Model.Builtin) -> Int
  first = first_default(form)
  return first + 1 if fn_last?(form)

  first
end

## What a call of the form expects: `2`, or `1 to 2` when the form has defaults. skipped leaves out the receiver of a
## call written as a method.
def arity_text(form: Model.Builtin, skipped: Int) -> String
  total = form.parameters.size - skipped
  return total.to_s if !defaulted?(form)

  "#{required_count(form) - skipped} to #{total}"
end

## The form of the builtin name that takes that many arguments (builtin-ref with an arity).
def ref(name: String, arity: Int) -> Result[Model.Builtin]
  entry = try lookup(name).to_result("unknown builtin")
  form_for(entry, arity)
end

## True for a name inside a std-only module, such as HttpWire.accept.
def std_only_name?(name: String) -> Bool = STD_ONLY.has_key?(module_of(name))

## The signature of every form of a builtin, one per line: name(param: Type, ...) -> Result.
def signature(entry: Model.Builtin) -> String
  forms = [entry].concat(entry.alternatives)
  forms.map(&form_signature).join("\n")
end

## The signature of one form. A form of a std-only module (HttpWire, LogRegistry) names its types as the VM does
## (`HttpWire.Request`), as its shape does; the others as a program writes them (`HTTP.Request`).
def form_signature(form: Model.Builtin) -> String
  internal = std_only_name?(form.name)
  parameters = form.parameters.map do |parameter: Model.Named| parameter_written(parameter, internal) end
  "#{form.name}(#{parameters.join(", ")}) -> #{type_written(form.result, internal)}"
end

## A parameter as a signature writes it: `level: Int = 6`.
def parameter_text(parameter: Model.Named) -> String = parameter_written(parameter, false)

## A default as the source writes it: 6, 0.5, "x", true, nil, [], {}, "".bytes, none, Enum.Variant or Record(); ""
## for no default.
def default_text(value: Model.Default) -> String
  case value
    Model.Default.Absent -> ""
    Model.Default.Whole(number) -> number.to_s
    Model.Default.Real(number) -> number.to_s
    Model.Default.Text(text) -> Text.quote(text)
    Model.Default.Flag(flag) -> flag.to_s
    Model.Default.Nothing -> "nil"
    Model.Default.EmptyList -> "[]"
    Model.Default.EmptyMap -> "{}"
    Model.Default.EmptyBytes -> "\"\".bytes"
    Model.Default.None -> "none"
    Model.Default.Variant(name) -> name
    Model.Default.Fields(name) -> "#{name}()"
  end
end

## True for a default (not Absent).
def default_present?(value: Model.Default) -> Bool
  case value
    Model.Default.Absent -> false
    _ -> true
  end
end

## The fields of each builtin record that have a default (Model.Named.default): a constructor may leave them out, as
## the fields of a struct with a default, and the lowering fills them in (lower_data.agc, lower_struct).
def record_defaults() -> Map[String, Set[String]]
  found: Map[String, Set[String]] = {}
  for record in DATA_RECORDS
    defaulted = record.fields.filter do |field: Model.Named| default_present?(field.default) end
    found = found.put(record.name, Set.new(defaulted.map do |field: Model.Named| field.name end))
  end

  found
end

## The builtin records with a field whose default is `none`: a program that builds one needs the Optional enum in its
## tables, since a constructor that leaves the field out builds `none` with no expression that names Optional. Only
## record fields count: a builtin parameter with a `none` default would need the same, and no builtin has one.
def none_default_records() -> Set[String]
  names: List[String] = []
  for record in DATA_RECORDS
    if record.fields.any? do |field: Model.Named| none_default?(field.default) end
      names = names.push(record.name)
    end
  end

  Set.new(names)
end

## The problem with the defaults of a record field, or "" when its default fits its type (default_fits?).
def record_default_problem(record: String, field: Model.Named) -> String
  return "" if default_fits?(field)

  written = Types.to_text(field.type)
  "the default of #{record}.#{field.name} is not #{article(written)} #{written}"
end

## The problem with the defaults of a builtin, or "" when it has none. A default is for a Plain or Prelude builtin with
## a single form, or with a block form as its one alternative (the other rules read the arguments by position, and a
## form picked by the number of arguments would be ambiguous; a block form is picked by the block), a parameter after a
## default has one too unless it is the last and an Fn, and each default has the type of its parameter (a variant is
## one of its enum, with no payload). The catalog text prints a problem, and a test fails on it.
def default_problem(entry: Model.Builtin) -> String
  forms = [entry].concat(entry.alternatives)
  return "" if !forms.any? do |form: Model.Builtin| defaulted?(form) end

  if !forms.all? do |form: Model.Builtin| takes_defaults?(form.rule) end
    return "a default needs a Plain or Prelude builtin with no alternative form"
  end

  if entry.alternatives.size > 0 and !block_form?(entry)
    return "a builtin with defaults takes no alternative form but its block form"
  end

  # The block form repeats the parameters of the entry, so its own last Fn is the only parameter left to check.
  form_default_problem(forms[forms.size - 1])
end

## The builtin enums that some builtin gives a default variant of: the lowering keeps them in the tables of every
## program, because a call that leaves the argument out builds the variant with no expression that names the enum. A
## function, not a constant: a constant cannot call variant_enum.
def default_enums() -> Set[String]
  names: List[String] = []
  for row in BUILTIN_ROWS
    for parameter in row.parameters
      name = variant_enum(parameter.default)
      if name != ""
        names = names.push(name)
      end
    end
  end

  Set.new(names)
end

## The builtin records that a call of the builtin named `name` may build from a Fields default (Process.Options for
## Process.spawn), or none: the lowering keeps them in the tables of a program that calls it, because a call that
## leaves the argument out builds the record with no expression that names it.
def default_records(name: String) -> List[String]
  return [] if !ENTRIES.has_key?(name)

  found: List[String] = []
  for parameter in ENTRIES[name].parameters
    case parameter.default
      Model.Default.Fields(record) -> found = found.push(record)
      _ -> found = found
    end
  end

  found
end

private

EMPTY_BUILTINS: Map[String, Model.Builtin] = {}
EMPTY_RECORDS: Map[String, List[Model.Named]] = {}
EMPTY_ENUMS: Map[String, Model.EnumDef] = {}
EMPTY_PRELUDE: Map[String, Model.PreludeRow] = {}
EMPTY_FAMILIES: Map[String, List[String]] = {}

## The builtin types of a family (Family.Member): the types of TYPE_NAMES whose name starts with a family.
FAMILY_TYPE_NAMES = TYPE_NAMES.filter do |name: String|
  name.include?(".") and DATA_FAMILIES.include?(name.split(".")[0])
end

# True for the `none` default.
def none_default?(value: Model.Default) -> Bool
  case value
    Model.Default.None -> true
    _ -> false
  end
end

# The problem with the defaults of one form, or "".
def form_default_problem(entry: Model.Builtin) -> String
  last = entry.parameters.size - 1
  at = first_default(entry)
  while at < entry.parameters.size
    parameter = entry.parameters[at]
    if !default_present?(parameter.default) and !(at == last and Types.is?(parameter.type, "Fn"))
      return "parameter #{parameter.name} has no default but follows one"
    end

    if default_present?(parameter.default) and !default_fits?(parameter)
      written = Types.to_text(parameter.type)
      return "the default of #{parameter.name} is not #{article(written)} #{written}"
    end

    at += 1
  end

  ""
end

# The first form that takes exactly that many arguments, else the first whose defaults let it take that many.
def form_among(forms: List[Model.Builtin], arity: Int) -> Result[Model.Builtin]
  for form in forms
    return ok(form) if form.parameters.size == arity
  end

  for form in forms
    return ok(form) if arity >= required_count(form) and arity < form.parameters.size
  end

  error("no form with that arity")
end

# True when the last parameter of the form is a function, which a block fills.
def takes_block?(form: Model.Builtin) -> Bool
  form.parameters.size > 0 and Types.is?(form.parameters[form.parameters.size - 1].type, "Fn")
end

# True for a builtin whose one alternative is its block form: the same parameters and defaults with a last Fn after
# them (File.open with a block). Its forms are told apart by the block, not by the count of arguments.
def block_form?(entry: Model.Builtin) -> Bool
  return false if entry.alternatives.size != 1 or takes_block?(entry)

  alternative = entry.alternatives[0]
  return false if !takes_block?(alternative) or alternative.parameters.size != entry.parameters.size + 1

  index = 0
  while index < entry.parameters.size
    return false if parameter_text(entry.parameters[index]) != parameter_text(alternative.parameters[index])

    index += 1
  end

  true
end

# The index of the first parameter with a default, or the number of parameters when none has one.
def first_default(form: Model.Builtin) -> Int
  at = 0
  while at < form.parameters.size
    return at if default_present?(form.parameters[at].default)

    at += 1
  end

  at
end

# True for the Plain and Prelude rules: the arguments are checked against the parameters, one each.
def takes_defaults?(rule: Model.Rule) -> Bool
  case rule
    Model.Rule.Plain -> true
    Model.Rule.Prelude -> true
    _ -> false
  end
end

# True when the default has the type of its parameter.
def default_fits?(parameter: Model.Named) -> Bool
  type = parameter.type
  case parameter.default
    Model.Default.Absent -> true
    Model.Default.Whole(_) -> Types.is?(type, "Int")
    Model.Default.Real(_) -> Types.is?(type, "Float")
    Model.Default.Text(_) -> Types.is?(type, "String")
    Model.Default.Flag(_) -> Types.is?(type, "Bool")
    Model.Default.Nothing -> Types.is?(type, "Nil")
    Model.Default.EmptyList -> Types.is?(type, "List")
    Model.Default.EmptyMap -> Types.is?(type, "Map")
    Model.Default.EmptyBytes -> Types.is?(type, "Bytes")
    Model.Default.None -> Types.is?(type, "Optional")
    Model.Default.Variant(name) -> variant_fits?(type, name)
    Model.Default.Fields(name) -> fields_fit?(type, name)
  end
end

# True for "Enum.Variant" when the type is that builtin enum and the variant exists with no payload.
def variant_fits?(type: Types.Type, name: String) -> Bool
  parts = default_variant(name)
  if !name.include?(".") or !Types.is?(type, "Enum") or Types.name(type) != parts[0] or !ENUMS.has_key?(parts[0])
    return false
  end

  ENUMS[parts[0]].variants.any? do |variant: Model.Variant| variant.name == parts[1] and variant.payload.size == 0 end
end

# True when the type is the builtin record of that name and each of its fields has a default.
def fields_fit?(type: Types.Type, name: String) -> Bool
  return false if !Types.is?(type, "Struct") or Types.name(type) != name or !RECORDS.has_key?(name)

  RECORDS[name].all? do |field: Model.Named| default_present?(field.default) end
end

# "an" before a vowel, else "a".
def article(word: String) -> String
  return "an" if "AEIOU".include?(word.slice(0, 1))

  "a"
end

# The enum of a default variant, or "".
def variant_enum(value: Model.Default) -> String
  case value
    Model.Default.Variant(name) -> default_variant(name)[0]
    _ -> ""
  end
end

def module_of(name: String) -> String
  dot = name.index_of(".")
  return name.slice(0, dot.unwrap!) if dot.some?

  ""
end

def parameter_written(parameter: Model.Named, internal: Bool) -> String
  typed = "#{parameter.name}: #{type_written(parameter.type, internal)}"
  return typed if !default_present?(parameter.default)

  "#{typed} = #{default_text(parameter.default)}"
end

def type_written(type: Types.Type, internal: Bool) -> String
  return Types.builtin_text(type) if internal

  Types.to_text(type)
end
