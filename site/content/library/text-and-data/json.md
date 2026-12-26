---
title: JSON
weight: 3
description: Encode values as JSON, decode JSON into structs, and read dynamic JSON.
---

Two ways to work with JSON:

- For a known shape, declare a struct, or an [enum](#enums) for a choice between shapes. `JSON.encode` writes it and `JSON.decode` reads it back, with type checks.
- For data whose shape changes, use the `JSON.Value` type and the `JSON` functions to build and read it.

`JSON` is a reserved name; `JSON.Value` and `JSON.Field` are its members. A `JSON.Value` has no constructor, fields or indexing. `a == b` is true when the two are the same JSON, as Ruby's `Hash#==` is: objects with the same keys and equal values in any key order (a repeated key counts once, with its last value), arrays with equal items in order, and numbers by value, so `1 == 1.0`, `1e2 == 100` and `-0.0 == 0.0` (an integer beyond `Int` compares exactly, with no rounding); `!=` is its negation, and a list, struct or map that holds a `JSON.Value` compares it the same way. `==` costs the size of both values. It prints as JSON text with `puts`, `to_s`, interpolation and `JSON.encode`; `inspect` and `IO.inspect` show `<JSON.Value>`, also inside a list. Every object keeps its key order, as Ruby's `to_json` and `JSON.parse` do: a struct writes its fields in declaration order, a map in insertion order, and a parsed object in the order of its text (see `JSON.parse`). `JSON.from`, `JSON.object` and `JSON.decode` keep the same orders, so a list of structs and one struct show their keys alike. Functions whose first parameter is a `JSON.Value` are also methods: `JSON.get(j, "a")` is `j.get("a")`.

## JSON.encode

```signature
JSON.encode(value: T) -> String
```

Writes compact JSON. It takes numbers, `Bool`, `String`, `nil`, `JSON.Value`, lists, maps with `String` keys, structs, [enums](#enums) and [Optionals](#optional-values) of those. Struct fields keep their declaration order and map entries their insertion order. An instance of a generic struct or enum counts by its fields or payloads after substitution (`Box[List[Int]]`). `Result` values, builtin enums such as `TaskExit` and maps whose keys are not `String` are `CHECK-NOT-ENCODABLE`, and an untyped empty container needs an annotation. A non-finite `Float` stops the program with `RUNTIME-JSON-ENCODE`; it is never written as `null`. A [`Float32`](/library/text-and-data/numbers/#float32) is written as its shortest text (`0.1`), and `JSON.from` widens it to a `Float`. A `JSON.Field` field (see [optional and nullable fields](#optional-and-nullable-fields)) writes nothing when it is `Absent`.

`JSON.encode` of a `JSON.Value` writes each object's keys in the order the value holds them, so `JSON.encode(JSON.parse(x))` keeps the key order of `x`: it is not a canonical form, and two texts that differ only in key order give two texts. Compare the parsed values with `==` instead.

```agentica
struct User
  name: String
  age: Int
  tags: List[String]
end

def main() -> Void
  puts(JSON.encode(User(name: "Ana", age: 25, tags: ["admin"])))
  puts(JSON.encode({"a": 1, "b": 2}))
  puts(JSON.encode([nil, nil]))
end
```

```output
{"name":"Ana","age":25,"tags":["admin"]}
{"a":1,"b":2}
[null,null]
```

## JSON.decode

```signature
JSON.decode(text: String, type: T) -> Result[T]
JSON.decode(json: JSON.Value, type: T) -> Result[T]
JSON.decode(text: String, type: T, strict: Bool) -> Result[T]
JSON.decode(json: JSON.Value, type: T, strict: Bool) -> Result[T]
```

Reads JSON into a struct or an [enum](#enums), or into a `List[T]` or `Map[String, T]` of such a type. The first argument is JSON text or a `JSON.Value`, the second the type: a named struct or enum type, an instance of a generic struct (`Box[Int]`), or `List[T]` or `Map[String, T]` written as a type, not a value. A bare type is valid only for `decode`, `schema` and `codec`, and `schema` and `codec` take only a named type. Fields may be `Int`, the [narrow integer types](/library/text-and-data/numbers/#int8-int16-int32-uint8-uint16-and-uint32) (`UInt8` and the like), `UInt64`, `Float`, [`Float32`](/library/text-and-data/numbers/#float32) (the nearest to the number's text, rounded once), `Bool`, `String`, lists, `String`-keyed maps, nested or recursive structs and enums, generic struct instances whose fields are such types for their arguments (`Box[List[Int]]`, `Tree[String]`), and `Optional` and `JSON.Field` of those; any other nested type, a generic enum instance included, is `CHECK-NOT-DECODABLE`, and so is an instance whose arguments nest more than 32 levels deep, as a struct makes whose field passes itself a bigger argument. A missing key of a field with a default (`wire: String = ""`) gives the default, so a newer struct still reads what an older writer wrote; `null` is still an error for such a field unless it is an `Optional`. Malformed JSON, missing fields, wrong types, `Int` overflow, an integer outside its narrow type (`r: expected UInt8 from 0 to 255`), a number past the largest `Float32` in a `Float32` field and non-finite numbers give an error Result with a field or index path. Extra keys are ignored, unless `strict: true` (below). A JSON integer may decode as a `Float`; a decimal or an exponent never decodes as an `Int`. A decoded map keeps the key order of the object. A `JSON.Value` value is read as it is, with the same rules and errors as its text, so there is no need to write it out with `JSON.encode` first.

```agentica
struct User
  name: String
  age: Int
end

def main() -> Void
  good = JSON.decode("{\"name\": \"Ana\", \"age\": 25, \"extra\": true}", User)
  case good
    ok(user) -> puts("#{user.name} is #{user.age}")
    error(message) -> puts(message)
  end

  bad = JSON.decode("{\"name\": \"Bob\"}", User)
  puts(bad.ok?)
end
```

```output
Ana is 25
false
```

```agentica
struct Point
  x: Int
  y: Int
end

def main() -> Void
  data = JSON.parse("{\"points\": [{\"x\": 1, \"y\": 2}, {\"x\": 3}]}").unwrap!
  for item in data.get("points").unwrap!.list.unwrap!
    puts(JSON.decode(item, Point))
  end
end
```

```output
ok(Point(x: 1, y: 2))
error("y: expected required field", kind: "json.decode")
```

A top-level JSON array or object of items decodes in one call. An error path starts at the index or key:

```agentica
struct Point
  x: Int
  y: Int
end

def main() -> Void
  points = JSON.decode("[{\"x\": 1, \"y\": 2}, {\"x\": 3, \"y\": 4}]", List[Point]).unwrap!
  puts(points)
  puts(JSON.decode("{\"a\": {\"x\": 5}}", Map[String, Point]))
end
```

```output
[Point(x: 1, y: 2), Point(x: 3, y: 4)]
error("[\"a\"].y: expected required field", kind: "json.decode")
```

With `strict: true`, an object read as a struct may have only the struct's keys, and an enum object only `tag` and `values`. The first other key is the error `path.key: unknown key` (`path["key"]` for a key that is not a plain name or is longer than 64 bytes, with at most 64 bytes of it), so a misspelt key in a config is an error, not a silent default. The rule holds at every level: nested structs, list items, `Optional` fields and map values. A `Map[String, T]` field still takes any key. `strict: false` is the default.

```agentica
struct Server
  host: String
  timeout_ms: Int = 1000
end

struct Config
  server: Server
  replicas: List[Server] = []
end

def main() -> Void
  text = "{\"server\": {\"host\": \"a\", \"timout_ms\": 5}}"
  puts(JSON.decode(text, Config).ok?)
  puts(JSON.decode(text, Config, strict: true))
  listed = "{\"server\": {\"host\": \"a\"}, \"replicas\": [{\"host\": \"b\", \"port\": 1}]}"
  puts(JSON.decode(listed, Config, strict: true))
end
```

```output
true
error("server.timout_ms: unknown key", kind: "json.decode")
error("replicas[0].port: unknown key", kind: "json.decode")
```

## JSON.schema

```signature
JSON.schema(type: T) -> JSON.Value
```

Describes a struct as a JSON Schema: an object schema with `properties` and `required`. An enum is described by a `oneOf`, or by a string `enum` for a nullary enum (see [enums](#enums)). `required` lists every field that is not a `JSON.Field` or an `Optional` and has no default, and is left out when no field is required (an empty struct too). `Int` bounds are signed 64-bit and a narrow integer type has its own `minimum` and `maximum`, lists use `items`, `String`-keyed maps use `additionalProperties`, and nested and recursive structs and enums use `$defs` and `$ref`; a generic struct instance has a `$defs` entry of its own, named with its arguments (`Box[Int]`), which its `$ref` percent-encodes as a URI fragment (`#/$defs/Box%5BInt%5D`). A type has its declared name in `$defs`, also when it comes from another file; when a document has two types of one name, the second that the fields reach is `Leaf-2`. Extra keys stay allowed.

```agentica
struct Point
  x: Int
  y: Int
end

def main() -> Void
  schema = JSON.schema(Point)
  puts(schema.get("required").unwrap!)
end
```

```output
["x","y"]
```

## T.codec

`User.codec` (on the type, without parentheses, as `User.members`) is the `Codec[User]` of a struct or enum that `JSON.decode` takes.

```signature
codec.decode(text: String) -> Result[T]
codec.decode(json: JSON.Value) -> Result[T]
codec.decode(text: String, strict: Bool) -> Result[T]
codec.decode(json: JSON.Value, strict: Bool) -> Result[T]
codec.encode(value: T) -> String
codec.from(value: T) -> JSON.Value
codec.members() -> List[StructMember]
codec.schema() -> JSON.Value
```

A generic function may call `JSON.encode` and `JSON.from` on a value of its type parameter `T` (or of `List[T]`, `Map[String, T]`, `Optional[T]`, or a generic struct or enum of `T`): each call of the function then checks that the type it binds to `T` can be written as JSON, and a call with an `Fn`, a `Bytes` or a `Task` is `CHECK-NOT-ENCODABLE` at that argument. A generic function that passes its `T` on carries the same check to its own callers.

```agentica
def to_json[T](value: T) -> String = JSON.encode(value)

def main() -> Void
  puts(to_json([1, 2]))
  puts(to_json({"ok": true}))
end
```

```output
[1,2]
{"ok":true}
```

`JSON.decode` needs the type at run time, so a generic function cannot call it on `T`. It takes a `Codec[T]` instead, and the caller passes `User.codec`, on the struct and enum names that `JSON.decode` takes. `decode`, `encode` and `from` work as `JSON.decode`, `JSON.encode` and `JSON.from` do for that type: `codec.encode(x)` and `codec.from(x)` take an `x` of type `T`. `codec.members` is the list that [`User.members`](/tour/structs/#list-the-fields) gives, empty for an enum, so generic code that needs the fields of a type needs no JSON.

```agentica
struct User
  name: String
  age: Int
end

def body_as[T](body: String, codec: Codec[T]) -> Result[T] = codec.decode(body)

def show[T](codec: Codec[T], value: T) -> String = codec.encode(value)

def main() -> Void
  user = body_as("{\"name\": \"Ana\", \"age\": 25}", User.codec).unwrap!
  puts(show(User.codec, user))
end
```

```output
{"name":"Ana","age":25}
```

`codec.schema` is the document that [`JSON.schema`](#jsonschema) gives for the type of the codec. A generic function that needs the schema of a type takes only its codec. The schema is built at each call, not with the codec.

```agentica
enum Mode
  Fast
  Slow
end

def schema_text[T](codec: Codec[T]) -> String = codec.schema.to_s

def main() -> Void
  puts(schema_text(Mode.codec))
end
```

```output
{"type":"string","enum":["Fast","Slow"]}
```

In a function of a [`@Derivation`](/library/text-and-data/derive/#your-own-derivations) group, or another [template](/reference/semantics/#compile-time-field-loops), `T.codec` and `JSON.schema(T)` work on the type parameter `T`: each call that binds `T` checks them for its type, as for `User.codec` and `JSON.schema(User)`, with the same errors. A type that cannot be decoded is reported at `T` in the function, with the call that bound it in the help. In any other generic function, `T.codec` is `CHECK-UNKNOWN-NAME` and `JSON.schema(T)` is `CHECK-NOT-DECODABLE`. `JSON.decode(text, T)` works only inside a comptime form; elsewhere it is `CHECK-NOT-DECODABLE`, so write `T.codec.decode(text)`.

```agentica
@Derive(json)
struct User
  name: String
  age: Int
end

@Derivation(json)
def from_json[T](text: String) -> Result[T] = T.codec.decode(text)

@Derivation(json)
def schema_text[T]() -> String = JSON.schema(T).to_s

def main() -> Void
  puts(User.from_json("{\"name\": \"Ana\", \"age\": 25}"))
  puts(User.schema_text == JSON.schema(User).to_s)
end
```

```output
ok(User(name: "Ana", age: 25))
true
```

A codec can be a parameter, a struct field or a list item, as a function value can. Like a function value, it cannot be printed or compared, and it cannot be a constant or an `ATS` value. `IO.inspect` refuses a value that holds a codec (`CHECK-TYPE-MISMATCH`; in a generic body, `IO.inspect(x)` of a `T` that is a codec prints the record of its name and members). `Codec` is reserved, as a type name and as an import alias (`import Codec from "..."` is `CHECK-REDEFINED-NAME`; pick another alias).

## Optional values

An [`Optional[T]`](/library/data-structures/optional/) is JSON's `null` or a `T`: `none` writes `null` and `some(x)` writes `x`. `JSON.decode` reads `null` as `none`, and a missing key of an `Optional` field too; any other value is decoded as `T` and gives `some(...)`, with the error texts of `JSON.Field` (`age: expected signed 64-bit Int or null`, `tags[0]: expected String or null`). It works for a field, a list item, a map value, an `Optional` item and the whole value of `JSON.encode` and `JSON.from`; `JSON.decode`, `JSON.schema` and `T.codec` take a struct name, so a top-level `Optional` is decoded as a field of a struct. A `none` field keeps its key when encoded. `JSON.schema` writes an `Optional` field as `{"anyOf": [<schema of T>, {"type": "null"}]}`. `JSON.schema` leaves an `Optional` field out of `required` and allows `null`.

```agentica
struct Server
  host: String
  port: Optional[Int] = none
  tags: List[Optional[String]]
end

def main() -> Void
  server = JSON.decode("{\"host\": \"a\", \"tags\": [\"x\", null]}", Server).unwrap!
  puts(server)
  puts(JSON.encode(server))
  puts(JSON.encode(server.with(port: some(8080))))
end
```

```output
Server(host: "a", port: none, tags: [some("x"), none])
{"host":"a","port":null,"tags":["x",null]}
{"host":"a","port":8080,"tags":["x",null]}
```

What `JSON.decode` gives encodes back to the same JSON, except that a missing key comes back as `null`. JSON has one `null`, so in an `Optional[Optional[T]]` the value `some(none)` writes `null` and reads back as `none`. Use `JSON.Field` (below) when a missing key and `null` mean different things. `Optional[Nil]`, `Optional[JSON.Field[T]]` and `JSON.Field[Optional[T]]` are rejected by the checker (see the [builtins reference](/reference/builtins/)).

## Optional and nullable fields

Some APIs (tool calls, PATCH bodies, config files) tell three states of a key apart: the key is absent, it is `null`, or it has a value. A struct field of type `JSON.Field[T]` keeps them apart. It is a builtin enum with the variants `JSON.Field.Absent`, `JSON.Field.Null` and `JSON.Field.Value(x)`.

- `JSON.decode` gives `Absent` for a missing key, `Null` for `null`, and `Value(...)` for any other value, decoded as `T`. `Value` adds no step to an error path, so an error inside the value keeps its path and text (`address.zip: expected String`, `tags[0]: expected String`). Only when the value itself has the wrong kind does the message add "or null": `age: expected signed 64-bit Int or null`, `address: expected object or null`. A missing field that is not a `JSON.Field` is still "required field".
- `JSON.encode` and `JSON.from` leave out an `Absent` key, write `null` for `Null`, and write the value of `Value`.
- `JSON.schema` leaves the field out of `required` and allows `null`: `{"anyOf": [<schema of T>, {"type": "null"}]}`, with no `$defs` entry of its own.
- An object with only the struct's declared keys, with values in the form `encode` writes, decodes and encodes back to the same object, up to key order: an absent key stays absent and a `null` stays `null`. Extra keys are dropped, and an integer in a `Float` field comes back as `1.0`.

```agentica
struct UpdateUser
  name: JSON.Field[String]
  age: JSON.Field[Int]
end

def describe_age(age: JSON.Field[Int]) -> String
  text = ""
  case age
    JSON.Field.Absent -> text = "age: keep"
    JSON.Field.Null -> text = "age: clear"
    JSON.Field.Value(n) -> text = "age: set to #{n}"
  end

  text
end

def show(text: String) -> Result[Void]
  update = try JSON.decode(text, UpdateUser)
  puts(describe_age(update.age))
  name = ""
  case update.name
    JSON.Field.Value(n) -> name = "set to #{n}"
    _ -> name = "keep" # this API treats null like absent
  end

  puts("name: #{name}")
  puts(JSON.encode(update))
  ok()
end

def main() -> Void
  for text in ["{}", "{\"age\": null}", "{\"name\": \"Ana\", \"age\": 30}"]
    Result.unwrap!(show(text))
  end

  reply = UpdateUser(name: JSON.Field.Value("Bo"), age: JSON.Field.Null)
  puts(JSON.encode(reply))
end
```

```output
age: keep
name: keep
{}
age: clear
name: keep
{"age":null}
age: set to 30
name: set to Ana
{"name":"Ana","age":30}
{"name":"Bo","age":null}
```

The variants are always qualified (`JSON.Field.Value(x)`), and `Absent` and `Null` need an expected type, which a struct field gives. A `case` needs the three arms or a `_` arm, which is how a program treats absent and null alike. `JSON.Field` may only be the direct type of a struct field in a JSON type; anywhere else in one is `CHECK-JSON-FIELD-PLACE`. The checker rules for `JSON.Field` and the other reserved names are in the [builtins reference](/reference/builtins/).

## Enums

A user enum with a payload in any variant is written as an object with the variant's name under `tag` and its payload items, in order, under `values`:

```agentica
enum Shape
  Circle(Float)
  Rect(Float, Float)
  Empty
end

struct Drawing
  shapes: List[Shape]
end

def main() -> Void
  drawing = Drawing(shapes: [Shape.Circle(2.0), Shape.Rect(1.0, 3.0), Shape.Empty])
  text = JSON.encode(drawing)
  puts(text)
  puts(JSON.decode(text, Drawing).unwrap! == drawing)
end
```

```output
{"shapes":[{"tag":"Circle","values":[2.0]},{"tag":"Rect","values":[1.0,3.0]},{"tag":"Empty","values":[]}]}
true
```

- `JSON.encode` and `JSON.from` write both keys, `tag` first in the text; a variant with no payload writes `"values":[]`. They take any user enum whose payloads can be written, generic instances such as `Maybe[Int]` included.
- `JSON.decode(text, Shape)` and a struct field of type `Shape` read the same form. `values` may be left out for a variant with no payload, and extra keys are ignored, as for structs, unless `strict: true`. Only a non-generic enum can be decoded, and only when its payloads can: an enum with a payload that `decode` refuses is `CHECK-NOT-DECODABLE`, as a generic instance such as `Maybe[Int]` anywhere in the target.
- An error gives the path as for a struct, with `values[i]` for a payload item, for an unknown or missing `tag`, a missing or wrong `values`, a wrong number of items or a wrong item.
- `JSON.schema(Shape)` gives a `oneOf` with an object for each variant: `tag` is `{"enum": ["Rect"]}`, and `values` is an array with `minItems` and `maxItems` set to the number of payload items and `prefixItems` with one schema each. A variant with no payload gets `"maxItems": 0` and only `tag` is required. An enum reached from a struct goes in `$defs`.
- A `JSON.Field` in a payload is `CHECK-JSON-FIELD-PLACE`: it belongs to a struct field.

```agentica
enum Shape
  Circle(Float)
  Rect(Float, Float)
  Empty
end

def main() -> Void
  puts(JSON.decode("{\"tag\": \"Empty\"}", Shape))
  puts(JSON.decode("{\"tag\": \"Rect\", \"values\": [1.0]}", Shape))
  puts(JSON.decode("{\"tag\": \"Oval\"}", Shape))
end
```

```output
ok(Shape.Empty)
error("values: expected array of 2 items", kind: "json.decode")
error("tag: expected one of Circle, Rect, Empty", kind: "json.decode")
```

A nullary enum, where no variant has a payload, is written as its variant name, a JSON string:

```agentica
enum Mode
  Fast
  Slow
end

struct Settings
  mode: Mode
end

def main() -> Void
  puts(JSON.encode(Settings(mode: Mode.Slow)))
  puts(JSON.decode("{\"mode\":\"Fast\"}", Settings))
  puts(JSON.decode("{\"mode\":{\"tag\":\"Fast\"}}", Settings))
  puts(JSON.schema(Mode))
end
```

```output
{"mode":"Slow"}
ok(Settings(mode: Mode.Fast))
ok(Settings(mode: Mode.Fast))
{"type":"string","enum":["Fast","Slow"]}
```

- `JSON.decode` also reads the object form `{"tag": "Fast"}` that older versions wrote, so stored data keeps reading. Another name is the error `expected one of Fast, Slow`, and a value that is neither a string nor an object `expected String`.
- `JSON.schema` gives a string with the variant names as its `enum`.
- The schema lists only the names, so a validator outside Agentica refuses the older object form that `decode` still reads.

## JSON.parse

```signature
JSON.parse(text: String) -> Result[JSON.Value]
```

Reads exactly one JSON value of any shape, with optional surrounding whitespace (space, tab, CR, LF). Bad JSON gives an error Result: empty input, trailing content, invalid escapes, raw control characters and non-finite numbers are all errors. A decimal or exponent number keeps its sign, so `-0.0` and `-0e5` read as `-0.0` and every finite `Float` that `JSON.encode` writes reads back with the same bits. `-0` is the integer 0, so it decodes into a `Float` as `0.0`, as in Python.

```agentica
def main() -> Void
  data = JSON.parse("{\"items\": [1, 2, 3]}").unwrap!
  puts(data)
  puts(JSON.parse("{oops").ok?)
end
```

```output
{"items":[1,2,3]}
false
```

A parsed object keeps its keys in the order of the text. A repeated key is kept once, at its first place, with its last value, as Ruby's `JSON.parse` does. Arrays keep their order, and `1` stays an integer and `1.0` a float, though `==` finds them equal. `==` and `Test.eq` compare two `JSON.Value`s in any key order.

```agentica
def main() -> Void
  puts(JSON.parse("{\"b\": [2, 1], \"a\": 1, \"a\": 3}").unwrap!)
end
```

```output
{"b":[2,1],"a":3}
```

## JSON.get and JSON.at

```signature
JSON.get(json: JSON.Value, key: String) -> Result[JSON.Value]
JSON.at(json: JSON.Value, index: Int) -> Result[JSON.Value]
```

`get` reads a member of an object; `at` reads an element of an array. A missing key, a bad index or the wrong kind gives an error Result. JSON `false` and `null` are present values.

```agentica
def main() -> Void
  data = JSON.parse("{\"items\": [10, 20]}").unwrap!
  items = data.get("items").unwrap!
  puts(items.at(1).unwrap!)
  puts(data.get("nope").ok?)
end
```

```output
20
false
```

## JSON.string, JSON.int, JSON.float and JSON.bool

```signature
JSON.string(json: JSON.Value) -> Result[String]
JSON.int(json: JSON.Value) -> Result[Int]
JSON.float(json: JSON.Value) -> Result[Float]
JSON.bool(json: JSON.Value) -> Result[Bool]
```

Take a plain value out of a `JSON.Value`. The wrong kind gives an error Result. `JSON.int` needs an integer within 64-bit bounds, so `1.0` is not an `Int`; `JSON.float` rounds to a finite binary64, and overflow is an error. Parsed integers may exceed `Int` until extracted. JSON `null` stays a `JSON.Value`.

```agentica
def main() -> Void
  data = JSON.parse("{\"name\": \"Ana\", \"age\": 25, \"score\": 9.5, \"admin\": false}").unwrap!
  puts(data.get("name").unwrap!.string)
  puts(data.get("age").unwrap!.int)
  puts(data.get("score").unwrap!.float)
  puts(data.get("admin").unwrap!.bool)
  puts(data.get("name").unwrap!.int.ok?)
end
```

```output
ok("Ana")
ok(25)
ok(9.5)
ok(false)
false
```

With `try`, reading nested JSON stays short:

```agentica
def city(text: String) -> Result[String]
  root = try JSON.parse(text)
  address = try root.get("address")
  name = try address.get("city")
  name.string
end

def main() -> Void
  puts(city("{\"address\": {\"city\": \"Lima\"}}"))
  puts(city("{}").ok?)
end
```

```output
ok("Lima")
false
```

## JSON.list

```signature
JSON.list(json: JSON.Value) -> Result[List[JSON.Value]]
```

Turns a JSON array into a list of `JSON.Value` values.

```agentica
def main() -> Void
  data = JSON.parse("[1, \"two\", null]").unwrap!
  for item in data.list.unwrap!
    puts(item)
  end
end
```

```output
1
"two"
null
```

## JSON.kind

```signature
JSON.kind(value: JSON.Value) -> String
```

Names the kind of a `JSON.Value`: `"null"`, `"bool"`, `"int"`, `"float"`, `"string"`, `"array"` or `"object"`. It never fails. A number written without a fraction or exponent, or built from an Int, is `"int"`, even outside 64-bit bounds (then `JSON.int` still errors); any other number is `"float"`.

```agentica
def main() -> Void
  data = JSON.parse("[1, 1.0, 1e2, \"x\", null, {}]").unwrap!
  puts(data.list.unwrap!.map do |item| item.kind end)
end
```

```output
["int", "float", "float", "string", "null", "object"]
```

## JSON.node

```signature
JSON.node(value: JSON.Value) -> JSON.Node
```

Opens one level of a `JSON.Value` for a `case`, to walk JSON whose shape is not known in advance. It never fails. `JSON.Node` is a builtin enum with the variants `Null`, `Bool(Bool)`, `Int(Int)`, `BigInt(String)`, `Float(Float)`, `String(String)`, `Array(List[JSON.Value])` and `Object(Map[String, JSON.Value])`, written `JSON.Node.Int(n)` in a `case`. `Int` holds a number that `JSON.int` takes; `BigInt` holds any other integer as its exact decimal text; `Float` holds what `JSON.float` gives, so `1.0` and `1e2` are `Float`. The keys of `Object` keep the order of the object, as `JSON.decode` into a `Map` does. A `JSON.Node` cannot be encoded or decoded (`CHECK-NOT-ENCODABLE`, `CHECK-NOT-DECODABLE`). Prefer `JSON.decode` into a struct when the shape is known.

```agentica
def count(value: JSON.Value) -> Int
  case value.node
    JSON.Node.Array(items) -> items.map { |item| count(item) }.sum
    JSON.Node.Object(members) -> members.values.map { |item| count(item) }.sum
    _ -> 1
  end
end

def main() -> Void
  puts(count(JSON.parse("{\"a\": [1, 2.5, null], \"b\": {\"c\": \"x\"}}").unwrap!))
  puts(JSON.parse("[123456789012345678901]").unwrap!.at(0).unwrap!.node)
end
```

```output
4
JSON.Node.BigInt("123456789012345678901")
```

## JSON.null and JSON.null?

```signature
JSON.null() -> JSON.Value
JSON.null?(value: JSON.Value) -> Bool
```

```agentica
def main() -> Void
  n = JSON.null()
  puts(n)
  puts(JSON.null?(n))
  puts(JSON.null?(JSON.from(0)))
end
```

```output
null
true
false
```

## JSON.from

```signature
JSON.from(value: T) -> JSON.Value
```

Turns a value that `JSON.encode` accepts into a `JSON.Value`, with the same rules and errors (a non-finite `Float` stops the program with `RUNTIME-JSON-ENCODE`). `null` and `false` stay distinct, and so do empty objects and empty arrays.

```agentica
def main() -> Void
  j = JSON.from({"ok": true})
  puts(j)
  puts(j.get("ok").unwrap!.bool)
end
```

```output
{"ok":true}
ok(true)
```

## JSON.object and JSON.array

```signature
JSON.object(fields: Map[String, JSON.Value]) -> JSON.Value
JSON.array(items: List[JSON.Value]) -> JSON.Value
```

Build objects and arrays whose values have different types: `object` takes a `Map[String, JSON.Value]` and `array` a `List[JSON.Value]`.

```agentica
def main() -> Void
  person = JSON.object({"name": JSON.from("Ana")})
  mixed = JSON.array([JSON.from(1), JSON.from("two"), JSON.null()])
  puts(person)
  puts(mixed)
end
```

```output
{"name":"Ana"}
[1,"two",null]
```
