# Derive (`std/derive`)

`import Derive from "std/derive"`. Templates over the fields of any struct,
written once in Agentica.

The usual form is the attribute, on the line directly above `struct` (after
its `##` doc):

```agentica
@Derive(to_map, key, from_map)
struct User
  name: String
  age: Int
end
```

`user.to_map` is `Derive.to_map(user)` and `user.key` is `Derive.key(user)`
(also `maybe&.key`, `user |> key()`). `User.from_map(map)` is
`Derive.from_map(map)` as a `Result[User]`: on the struct's name, with
parentheses, not piped (`P.User.from_map(map)` for an imported module); a
generic struct needs `Box[Int].from_map(map)` or an expected type. No import:
the attribute links `std/derive` (an import used only by it is
`CHECK-UNUSED-IMPORT`), and `Derive` is reserved (`CHECK-REDEFINED-NAME` for
`struct Derive` or another module imported as `Derive`). `Derive.key(u)` still
needs `import Derive from "std/derive"`.
Your own derivation, in the file of the struct: `@Derivation(group)` above
`def f[T](value: T)` (one type parameter, the value as its only parameter,
else `CHECK-DERIVATION-SHAPE`). Several functions may share one group;
`@Derive(group)` gives the struct a method for each, named as its function
(`value.f`). The group is not named `to_map`/`key`/`from_map`, and no
function is named `to_s`, `inspect`, `with`, `call` or `from_map`
(`CHECK-REDEFINED-NAME`). `Derivation` is reserved.

```agentica
@Derive(to_yaml)
struct User
  name: String
end

@Derivation(to_yaml)
def to_yaml[T](value: T) -> String
  lines: List[String] = []
  comptime for field in T.members
    lines = lines.push("#{field.name}: #{value[field]}")
  end

  lines.join("\n")
end
```

A function with `T` in no parameter is a derivation of the type, called on
the struct's name, which binds `T`. In group `row`,
`def row_schema[T]() -> String` gives `User.row_schema` (or
`User.row_schema()`), and `def from_row[T](row: Row) -> Result[T]` gives
`User.from_row(row)`. A derivation is a template, so it may read
`T.codec` and `JSON.schema(T)`: `def from_json[T](text: String) -> Result[T] =
T.codec.decode(text)` gives `User.from_json(text)`.
A generic struct: `Box[Int].row_schema`, or an expected type when the result
shows `T`. Called by name (`row_schema()`) it is
`CHECK-ENUM-TYPE-INFERENCE`. Not named `members`, `codec`, `values`, `parse`,
`build`, `to_map` or `key`. Any other `User.foo(...)` is
`CHECK-UNKNOWN-METHOD`.

A group of another module goes through its import alias:
`import Orm from "orm"` (or `"pkg/db/orm"`), then `@Derive(Orm.row)`; the
import counts as used. Only a public group (its functions above `private`,
all of them, else `CHECK-DERIVATION-SHAPE`); a private one is
`CHECK-IMPORT-NAME`, an unknown alias `CHECK-UNKNOWN-NAME`, an unknown group
`CHECK-UNKNOWN-DERIVATION`. std/derive's groups take no alias
(`@Derive(key)`), and a re-export does not pass a group.

Errors:
`CHECK-UNKNOWN-DERIVATION`, `CHECK-DUPLICATE-ATTRIBUTE` (a second `@Derive` or
a name twice), `CHECK-DERIVE-CLASH` (a field named `key` or `to_map`),
`CHECK-UNKNOWN-ATTRIBUTE` (also `@Derive` above a def), `PARSE-ATTRIBUTE-PLACE`
(not directly above `struct` or `def`). `u.key` without the attribute is
`CHECK-UNKNOWN-FIELD`, `User.from_map(map)` `CHECK-UNKNOWN-METHOD`, `u.key(1)`
`CHECK-ARITY`.

```text
Derive.to_map[T](value: T) -> Map[String, String]
Derive.from_map[T](map: Map[String, String]) -> Result[T]
Derive.key[T](value: T) -> String
```

- Fields: `String`, `Int`, `Float`, `Bool`, or an `Optional` of one. Any
  other field type is `CHECK-TYPE-MISMATCH` at the field's line in
  `std/derive`, with a note naming the field and a help naming the call.
- `to_map` writes each field as text (`to_s`); a `none` field is left out.
- `from_map` parses `Int`, `Float` and `Bool` (`true`/`false`); a missing
  `Optional` is `none`; a missing field or bad text is an `error` naming the
  field; extra keys are ignored. Give the type:
  `found: Result[User] = Derive.from_map(map)`, or derive it.
- `key` is equal for two values only when every field is equal (each field
  as `length:text`, `none` as `~`), so a struct can key a `Map` or `Set`. A
  NaN field gives the same key as any NaN. The key does not include the
  type, so use one Map or Set per struct type.
- A struct with private fields works only in its own module
  (`CHECK-PRIVATE-FIELD` at the argument elsewhere); a non-struct is
  `CHECK-COMPTIME-STRUCT`.
