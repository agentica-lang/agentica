# Derive (`std/derive`)

`import Derive from "std/derive"`. Templates over the fields of any struct,
written once in Agentica.

The usual form is the attribute, on the line directly above `struct` (after
its `##` doc):

```agentica
@Derive(to_map, key)
struct User
  name: String
  age: Int
end
```

`user.to_map` is `Derive.to_map(user)` and `user.key` is `Derive.key(user)`
(also `maybe&.key`, `user |> key()`). Only `to_map` and `key` derive;
`from_map` stays a call. No import: the attribute links `std/derive` (an
import used only by it is `CHECK-UNUSED-IMPORT`), and `Derive` is reserved
(`CHECK-REDEFINED-NAME` for `struct Derive` or another module imported as
`Derive`). `Derive.key(u)` still needs `import Derive from "std/derive"`.
Errors:
`CHECK-UNKNOWN-DERIVATION`, `CHECK-DUPLICATE-ATTRIBUTE` (a second `@Derive` or
a name twice), `CHECK-DERIVE-CLASH` (a field named `key` or `to_map`),
`CHECK-UNKNOWN-ATTRIBUTE`, `PARSE-ATTRIBUTE-PLACE` (not directly above
`struct`). `u.key` without the attribute is `CHECK-UNKNOWN-FIELD`, `u.key(1)`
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
  `found: Result[User] = Derive.from_map(map)`.
- `key` is equal for two values only when every field is equal (each field
  as `length:text`, `none` as `~`), so a struct can key a `Map` or `Set`. A
  NaN field gives the same key as any NaN. The key does not include the
  type, so use one Map or Set per struct type.
- A struct with private fields works only in its own module
  (`CHECK-PRIVATE-FIELD` at the argument elsewhere); a non-struct is
  `CHECK-COMPTIME-STRUCT`.
