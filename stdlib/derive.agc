## Functions over the fields of any struct, written once as templates: `to_map` gives each field as text, `from_map`
## builds a struct back from that text, and `key` gives one String that tells two values apart.
##
## A field is a String, Int, Float or Bool, or an Optional of one; any other field type is an error at the field when
## the program is checked. As for JSON, a struct with private fields works only in its own module. Each function is
## a derivation: `@Derive(to_map, key, from_map)` above a struct gives it `user.to_map`, `user.key` and
## `User.from_map(map)`.

## Each field of `value` by its name, as text: a String as it is, an Int, Float or Bool as `to_s` writes it. An
## Optional field that is `none` is left out.
@Derivation(to_map)
def to_map[T](value: T) -> Map[String, String]
  out: Map[String, String] = {}
  comptime for field in T.members
    comptime if field.type == String
      out = out.put(field.name, value[field])
    elsif field.type == Int or field.type == Float or field.type == Bool
      out = out.put(field.name, value[field].to_s)
    elsif field.type == Optional[String]
      if value[field].some?
        out = out.put(field.name, value[field].unwrap!)
      end
    elsif field.type == Optional[Int] or field.type == Optional[Float] or field.type == Optional[Bool]
      if value[field].some?
        out = out.put(field.name, value[field].unwrap!.to_s)
      end
    else
      out = out.put(field.name, field_type_not_supported(value[field]))
    end
  end

  out
end

## Builds a `T` from the text of each field, as `to_map` writes it: an Int, Float or Bool is parsed (`true` or
## `false`), and an Optional field that is missing is `none`. A missing field, or text that does not parse, is an
## error that names the field. Keys that are not fields are ignored.
@Derivation(from_map)
def from_map[T](map: Map[String, String]) -> Result[T]
  T.build do |field|
    comptime if field.type == String
      required(map, field.name)
    elsif field.type == Int
      int_field(map, field.name)
    elsif field.type == Float
      float_field(map, field.name)
    elsif field.type == Bool
      bool_field(map, field.name)
    elsif field.type == Optional[String]
      ok(map.get(field.name))
    elsif field.type == Optional[Int]
      optional_int(map, field.name)
    elsif field.type == Optional[Float]
      optional_float(map, field.name)
    elsif field.type == Optional[Bool]
      optional_bool(map, field.name)
    else
      field_type_not_supported_here()
    end
  end
end

## One String for `value` that two values share only when every field is equal, so a struct can stand as the key of
## a Map or the element of a Set. Each field is written as `to_map` writes it, after its length and a colon, in the
## order the struct declares them; a `none` is `~`. A separator in a field cannot make two values collide. A NaN
## field gives the same key as any NaN. The key does not include the type, so use one Map or Set per struct type.
@Derivation(key)
def key[T](value: T) -> String
  parts: List[String] = []
  comptime for field in T.members
    comptime if field.type == String
      parts = parts.push(framed(value[field]))
    elsif field.type == Int or field.type == Bool
      parts = parts.push(framed(value[field].to_s))
    elsif field.type == Float
      parts = parts.push(framed(float_text(value[field])))
    elsif field.type == Optional[String]
      parts = parts.push(framed_optional(value[field]))
    elsif field.type == Optional[Int] or field.type == Optional[Bool]
      parts = parts.push(framed_optional(value[field].map { |found| found.to_s }))
    elsif field.type == Optional[Float]
      parts = parts.push(framed_optional(value[field].map { |found| float_text(found) }))
    else
      parts = parts.push(field_type_not_supported(value[field]))
    end
  end

  parts.join("")
end

private

# The type of no value: a field of a type that this module does not support is checked against it, so the error
# names the field's type.
struct FieldTypeNotSupported
  never: Int
end

def field_type_not_supported(value: FieldTypeNotSupported) -> String = value.never.to_s

def field_type_not_supported_here() -> FieldTypeNotSupported = FieldTypeNotSupported(never: 0)

def framed(text: String) -> String = "#{text.size}:#{text}"

# -0.0 == 0.0, so both are written as 0.0.
def float_text(value: Float) -> String = (value + 0.0).to_s

def framed_optional(text: Optional[String]) -> String
  return "~" if text.none?

  framed(text.unwrap!)
end

def required(map: Map[String, String], name: String) -> Result[String]
  return error("the field #{name} is missing", kind: "argument") if !map.has_key?(name)

  ok(map[name])
end

def int_field(map: Map[String, String], name: String) -> Result[Int] = parse_int(name, try required(map, name))

def float_field(map: Map[String, String], name: String) -> Result[Float] = parse_float(name, try required(map, name))

def bool_field(map: Map[String, String], name: String) -> Result[Bool] = parse_bool(name, try required(map, name))

# A number that does not parse keeps the kind of its error: number.parse, or number.range for an Int.
def parse_int(name: String, text: String) -> Result[Int]
  case text.to_i
    ok(found) -> ok(found)
    error(problem) -> error("the field #{name}: #{problem.message}", kind: problem.kind)
  end
end

def parse_float(name: String, text: String) -> Result[Float]
  case text.to_f
    ok(found) -> ok(found)
    error(problem) -> error("the field #{name}: #{problem.message}", kind: problem.kind)
  end
end

def parse_bool(name: String, text: String) -> Result[Bool]
  return ok(true) if text == "true"
  return ok(false) if text == "false"

  error("the field #{name}: cannot convert \"#{text}\" to Bool", kind: "argument")
end

def optional_int(map: Map[String, String], name: String) -> Result[Optional[Int]]
  return ok(none) if !map.has_key?(name)

  ok(some(try parse_int(name, map[name])))
end

def optional_float(map: Map[String, String], name: String) -> Result[Optional[Float]]
  return ok(none) if !map.has_key?(name)

  ok(some(try parse_float(name, map[name])))
end

def optional_bool(map: Map[String, String], name: String) -> Result[Optional[Bool]]
  return ok(none) if !map.has_key?(name)

  ok(some(try parse_bool(name, map[name])))
end
