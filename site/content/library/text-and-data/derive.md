---
title: Derive (std)
weight: 16
description: The std/derive module, which turns any struct into a map of text and back, and into a key for a Map or a Set.
---

`std/derive` is written in Agentica as templates (generic functions with [comptime forms](/tour/structs/)): `import Derive from "std/derive"`. Each function is written once and works for any struct, with one copy per struct it is called with.

```ruby
Derive.to_map[T](value: T) -> Map[String, String]
Derive.from_map[T](map: Map[String, String]) -> Result[T]
Derive.key[T](value: T) -> String
```

A field may be a `String`, `Int`, `Float` or `Bool`, or an `Optional` of one of them.

- `to_map` gives each field by its name, as text: a `String` as it is, an `Int`, `Float` or `Bool` as `to_s` writes it. An `Optional` field that is `none` is left out.
- `from_map` builds the struct back. It parses an `Int`, `Float` or `Bool` (`true` or `false`), and gives `none` for a missing `Optional` field. A missing field, or text that does not parse, is an `error` that names the field. Keys that are not fields are ignored. Give the struct as the expected type: `found: Result[User] = Derive.from_map(map)`.
- `key` gives one `String` that two values share only when all their fields are equal, so a struct can stand as the key of a `Map` or an element of a `Set`. Each field is written as its length, a colon and its text; a `none` is `~`. Separators in the text cannot make two values collide. A NaN field gives the same key as any NaN. The key does not include the type, so use one Map or Set per struct type.

```agentica
import Derive from "std/derive"

struct User
  name: String
  age: Int
  nick: Optional[String]
end

def main() -> Void
  ann = User(name: "ann", age: 41, nick: none)
  puts(Derive.to_map(ann))
  back: Result[User] = Derive.from_map({"name": "bo", "age": "7", "nick": "b"})
  puts(back)
  wrong: Result[User] = Derive.from_map({"name": "bo", "age": "seven"})
  puts(wrong)
  puts(Derive.key(ann))
  seen: Set[String] = Set.new([Derive.key(ann)])
  puts(seen.include?(Derive.key(User(name: "ann", age: 41, nick: none))))
end
```

```output
{"name": "ann", "age": "41"}
ok(User(name: "bo", age: 7, nick: some("b")))
error("the field age: cannot convert \"seven\" to Int", kind: "number.parse")
3:ann2:41~
true
```

## The `@Derive` attribute

`@Derive(...)` above a struct gives it a method for each name it lists: `user.to_map` is `Derive.to_map(user)`, `user.key` is `Derive.key(user)`, and `User.from_map(map)` is `Derive.from_map(map)` with `Result[User]` as its type. It needs no import: the attribute brings in `std/derive` by itself, and `Derive` is a reserved name, so no declaration or other import may take it (`CHECK-REDEFINED-NAME`). `Derive.to_map(user)` still needs `import Derive from "std/derive"`.

```agentica
@Derive(to_map, key, from_map)
struct User
  name: String
  age: Int
end

def main() -> Void
  ann = User(name: "ann", age: 41)
  puts(ann.to_map)
  puts(ann.key)
  seen: Set[String] = Set.new([ann.key])
  puts(seen.include?(User(name: "ann", age: 41).key))
  puts(User.from_map(ann.to_map))
  puts(User.from_map({"name": "bo"}))
end
```

```output
{"name": "ann", "age": "41"}
3:ann2:41
true
ok(User(name: "ann", age: 41))
error("the field age is missing", kind: "argument")
```

`from_map` is called on the struct's name, with parentheses: `User.from_map(map)`, or `P.User.from_map(map)` for a struct of a module imported as `P`. A generic struct takes its type arguments from the name, `Box[Int].from_map(map)`, or from the type the call is given, `found: Result[Box[Int]] = Box.from_map(map)`; with neither it is `CHECK-ENUM-TYPE-INFERENCE`. A type alias of the struct has no `from_map` (`CHECK-UNKNOWN-METHOD`): call it on the struct.

The derivations of `std/derive` are `to_map`, `key` and `from_map`. Another name that the struct's module does not declare (below) is `CHECK-UNKNOWN-DERIVATION`, a name listed twice or a second `@Derive` is `CHECK-DUPLICATE-ATTRIBUTE`, and a field named `to_map` or `key` is `CHECK-DERIVE-CLASH`. A method the attribute does not list is `CHECK-UNKNOWN-FIELD` or `CHECK-UNKNOWN-METHOD`, with the attribute as help. The attribute goes on the line directly above `struct`, after its doc (`PARSE-ATTRIBUTE-PLACE` elsewhere). `Derive` and `Derivation` are reserved names.

## Your own derivations

`@Derivation(group)` above a generic function puts it in a derivation group, and `@Derive(group)` above a struct of the same file (or `@Derive(Alias.group)` in another file, below) gives the struct one method for each function of the group, named as the function and called with the value: `user.to_yaml` is `to_yaml(user)`.

```agentica
@Derive(to_yaml, key)
struct User
  name: String
  age: Int
end

## The fields as YAML lines.
@Derivation(to_yaml)
def to_yaml[T](value: T) -> String
  lines: List[String] = []
  comptime for field in T.members
    lines = lines.push("#{field.name}: #{value[field]}")
  end

  lines.join("\n")
end

def main() -> Void
  puts(User(name: "ann", age: 41).to_yaml)
end
```

```output
name: ann
age: 41
```

The function has one type parameter and takes a value of it as its only parameter, `def to_yaml[T](value: T)`, or has the type parameter in no parameter (below); another shape is `CHECK-DERIVATION-SHAPE`. Several functions may share one group, and `@Derive` with the group gives all their methods. A group may not be named `to_map`, `key` or `from_map`. A method of a value may not be named `to_s`, `inspect`, `with`, `call` or `from_map`, and a method of the type `members`, `codec`, `values`, `parse`, `build`, `to_map` or `key` (`CHECK-REDEFINED-NAME`). Two derivations of one struct that give the same method, or a field of that name, are `CHECK-DERIVE-CLASH`.

A function with the type parameter in no parameter gives a derivation of the type, called on the struct's name, as `from_map` is. The struct binds the type parameter, so the result need not show it, and a function without parameters is called with or without parentheses.

```agentica
@Derive(row)
struct Point
  x: Int
  y: Int
end

## The field names, comma separated.
@Derivation(row)
def row_schema[T]() -> String
  names: List[String] = []
  comptime for field in T.members
    names = names.push(field.name)
  end

  names.join(",")
end

def main() -> Void
  puts(Point.row_schema)
end
```

```output
x,y
```

A generic struct takes its type arguments from the name, `Box[Int].row_schema`, or from the expected type when the result of the function shows the type parameter; with neither it is `CHECK-ENUM-TYPE-INFERENCE`. Called by name, `row_schema()` cannot infer the type parameter either. Any other member of a struct's name, such as `Point.foo(1)`, is `CHECK-UNKNOWN-METHOD`.

A struct derives a group of another module through its import alias: `@Derive(Orm.row)` after `import Orm from "orm"`, a package module such as `"pkg/db/orm"`, a `module` block of the file, or a module block imported by name (`import {Rows} from "blocks"`, then `@Derive(Rows.row)`); `@Derive(Alias.Block.group)` is `PARSE-UNEXPECTED-TOKEN`. The import counts as used. Only a public group can be named this way, one whose functions are all above `private`; a private one is `CHECK-IMPORT-NAME`, and a group with both public and private functions is `CHECK-DERIVATION-SHAPE`. An unknown alias is `CHECK-UNKNOWN-NAME`, and a name that the module does not declare as a group is `CHECK-UNKNOWN-DERIVATION`, as is a group of `std/derive` with an alias: write `@Derive(key)`. A re-export passes a function, not its group, so the attribute names the module that declares the group.

## Errors

A field of any other type is an error when the program is checked, at the line of `std/derive` that the field reached. A note names the field, the message names its type, and the help says which call asked for it. A call with something that is not a struct is `CHECK-COMPTIME-STRUCT` at the argument. As for JSON, a struct with private fields works only in the module that declares it: elsewhere the call is `CHECK-PRIVATE-FIELD` at the argument.
