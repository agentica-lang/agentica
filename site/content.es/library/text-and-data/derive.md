---
title: Derive (std)
weight: 16
description: El módulo std/derive, que convierte cualquier estructura en un mapa de texto y de vuelta, y en una clave para un Map o un Set.
source_hash: "05a68b6a04dc"
---

`std/derive` está escrito en Agentica como plantillas (funciones genéricas con [formas comptime](/tour/structs/)): `import Derive from "std/derive"`. Cada función se escribe una vez y sirve para cualquier estructura, con una copia por cada estructura con la que se llama.

```ruby
Derive.to_map[T](value: T) -> Map[String, String]
Derive.from_map[T](map: Map[String, String]) -> Result[T]
Derive.key[T](value: T) -> String
```

Un campo puede ser `String`, `Int`, `Float` o `Bool`, o un `Optional` de uno de ellos.

- `to_map` da cada campo por su nombre, como texto: un `String` tal cual, un `Int`, `Float` o `Bool` como lo escribe `to_s`. Un campo `Optional` que es `none` se omite.
- `from_map` construye de vuelta la estructura. Analiza un `Int`, `Float` o `Bool` (`true` o `false`), y da `none` para un campo `Optional` que falta. Un campo que falta, o un texto que no se puede analizar, es un `error` que nombra el campo. Las claves que no son campos se ignoran. Da la estructura como tipo esperado: `found: Result[User] = Derive.from_map(map)`.
- `key` da un `String` que dos valores comparten solo cuando todos sus campos son iguales, así que una estructura puede servir como clave de un `Map` o como elemento de un `Set`. Cada campo se escribe como su longitud, dos puntos y su texto; un `none` es `~`. Los separadores en el texto no pueden hacer que dos valores coincidan. Un campo NaN da la misma clave que cualquier NaN. La clave no incluye el tipo, así que usa un Map o un Set por cada tipo de estructura.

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

## El atributo `@Derive` {#the-derive-attribute}

`@Derive(...)` sobre una estructura le da un método por cada nombre de la lista: `user.to_map` es `Derive.to_map(user)` y `user.key` es `Derive.key(user)`. No necesita import: el atributo trae `std/derive` por sí mismo, y `Derive` es un nombre reservado, así que ninguna declaración ni otro import puede usarlo (`CHECK-REDEFINED-NAME`). `Derive.to_map(user)` sigue necesitando `import Derive from "std/derive"`.

```agentica
@Derive(to_map, key)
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
end
```

```output
{"name": "ann", "age": "41"}
3:ann2:41
true
```

Las derivaciones son `to_map` y `key`; `from_map` sigue siendo la llamada de arriba. Otro nombre es `CHECK-UNKNOWN-DERIVATION`, un nombre repetido o un segundo `@Derive` es `CHECK-DUPLICATE-ATTRIBUTE`, y un campo con el nombre de una derivación es `CHECK-DERIVE-CLASH`. El atributo va en la línea justo encima de `struct`, después de su documentación (`PARSE-ATTRIBUTE-PLACE` en otro lugar).

## Errores {#errors}

Un campo de cualquier otro tipo es un error cuando se comprueba el programa, en la línea de `std/derive` a la que llegó el campo. Una nota nombra el campo, el mensaje nombra su tipo y la ayuda dice qué llamada lo pidió. Una llamada con algo que no es una estructura es `CHECK-COMPTIME-STRUCT` en el argumento. Como en JSON, una estructura con campos privados solo funciona en el módulo que la declara: en otro lugar la llamada es `CHECK-PRIVATE-FIELD` en el argumento.
