---
title: Derive (std)
weight: 16
description: El módulo std/derive, que convierte cualquier estructura en un mapa de texto y de vuelta, y en una clave para un Map o un Set.
source_hash: "c4abe8b537cb"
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

`@Derive(...)` sobre una estructura le da un método por cada nombre de la lista: `user.to_map` es `Derive.to_map(user)`, `user.key` es `Derive.key(user)`, y `User.from_map(map)` es `Derive.from_map(map)` con `Result[User]` como tipo. No necesita import: el atributo trae `std/derive` por sí mismo. `Derive` es un nombre reservado, así que ninguna declaración ni otro import puede usarlo. `Derive.to_map(user)` sigue necesitando `import Derive from "std/derive"`.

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

`from_map` se llama sobre el nombre de la estructura, con paréntesis: `User.from_map(map)`, o `P.User.from_map(map)` para una estructura de un módulo importado como `P`. Una estructura genérica toma sus argumentos de tipo del nombre, `Box[Int].from_map(map)`, o del tipo que se da a la llamada, `found: Result[Box[Int]] = Box.from_map(map)`; sin ninguno de los dos es un error. Un alias de tipo de la estructura no tiene `from_map`: llámalo sobre la estructura.

Las derivaciones de `std/derive` son `to_map`, `key` y `from_map`. Un nombre que el módulo de la estructura no declara, un nombre repetido, un segundo `@Derive` y un campo llamado `to_map` o `key` son errores, y también lo es un método que el atributo no lista. El atributo va en la línea justo encima de `struct`, después de su documentación. `Derive` y `Derivation` son nombres reservados.

## Tus propias derivaciones {#your-own-derivations}

`@Derivation(group)` encima de una función genérica la pone en un grupo de derivación, y `@Derive(group)` encima de una estructura del mismo archivo (o `@Derive(Alias.group)` en otro archivo, más abajo) le da a la estructura un método por cada función del grupo, con el nombre de la función y llamado con el valor: `user.to_yaml` es `to_yaml(user)`.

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

La función tiene un parámetro de tipo y recibe un valor de ese tipo como único parámetro, `def to_yaml[T](value: T)`, o no tiene el parámetro de tipo en ningún parámetro (abajo); otra forma es un error. Varias funciones pueden compartir un grupo, y `@Derive` con ese grupo da todos sus métodos. Un grupo no puede llamarse `to_map`, `key` ni `from_map`. Un método de un valor no puede llamarse `to_s`, `inspect`, `with`, `call` ni `from_map`, y un método del tipo no puede llamarse `members`, `codec`, `values`, `parse`, `build`, `to_map` ni `key`. Dos derivaciones de una estructura que dan el mismo método, o un campo con ese nombre, chocan.

Una función que no tiene el parámetro de tipo en ningún parámetro da una derivación del tipo, que se llama sobre el nombre de la estructura, como `from_map`. La estructura fija el parámetro de tipo, así que el resultado no tiene que mostrarlo, y una función sin parámetros se llama con paréntesis o sin ellos.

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

Una estructura genérica toma sus argumentos de tipo del nombre, `Box[Int].row_schema`, o del tipo esperado cuando el resultado de la función muestra el parámetro de tipo; sin ninguno de los dos es un error. Llamada por su nombre, `row_schema()` tampoco puede inferir el parámetro de tipo. Cualquier otro miembro del nombre de una estructura, como `Point.foo(1)`, es un error.

Una función de un grupo también puede leer el [códec](/library/text-and-data/json/#tcodec) y el esquema de su parámetro de tipo, que se comprueban para cada estructura que la llama: `def from_json[T](text: String) -> Result[T] = T.codec.decode(text)` da `User.from_json(text)`, y `JSON.schema(T)` el esquema de cada estructura que la deriva. Una función auxiliar que no es una derivación ni una plantilla no puede leer `T.codec`, así que léelo en la derivación y pasa el códec a la función auxiliar.

Una estructura deriva un grupo de otro módulo a través de su alias de importación: `@Derive(Orm.row)` después de `import Orm from "orm"`, un módulo de paquete como `"pkg/db/orm"`, un bloque `module` del archivo o un bloque de módulo importado por nombre (`import {Rows} from "blocks"`, y luego `@Derive(Rows.row)`). La importación cuenta como usada. Solo un grupo público se puede nombrar así, uno cuyas funciones están todas encima de `private`. Un grupo privado, un alias desconocido, un nombre que no es grupo del módulo y un grupo de `std/derive` escrito con alias son errores. Una reexportación pasa una función, no su grupo, así que el atributo nombra el módulo que declara el grupo.

## Errores {#errors}

Un campo de cualquier otro tipo es un error cuando se comprueba el programa, en la línea de `std/derive` a la que llegó el campo. Una nota nombra el campo, el mensaje nombra su tipo y la ayuda dice qué llamada lo pidió. Una llamada con algo que no es una estructura es un error en el argumento. Como en JSON, una estructura con campos privados solo funciona en el módulo que la declara. Los códigos de estos errores están en la [referencia de diagnósticos](/reference/diagnostics/), y sus reglas en [Métodos derivados](/reference/semantics/#derived-methods).
