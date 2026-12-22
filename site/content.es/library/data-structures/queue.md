---
title: Cola (std)
weight: 4
description: El módulo std/queue, una cola de primero en entrar, primero en salir, de cualquier tipo.
source_hash: "13ab68a667c1"
---

`std/queue` está escrito en Agentica: `import Queue from "std/queue"`.

Una cola es un valor inmutable `Queue.Queue[T]` que guarda valores de cualquier tipo. Cada función da una nueva cola; asígnala para conservarla, o continúa con `Popped.remaining`. `push` añade al final y `pop` quita el valor más antiguo; `pop` y `peek` en una cola vacía devuelven un Result de error de tipo `queue.empty`.

`push`, `pop`, `peek`, `size` y `empty?` cuestan más o menos lo mismo con cualquier tamaño, también sobre una cola antigua que vuelvas a usar. Un valor ya sacado puede seguir en memoria hasta que se saquen también los valores que se encolaron con él. Dos colas con los mismos valores pueden no ser iguales con `==`: compara sus `to_a`. Imprimir una cola muestra sus campos, incluidos los valores ya sacados: imprime su `to_a`. Para JSON usa `JSON.encode(Queue.to_a(q))`, y `Queue.from` para volver a crear la cola. No hay operaciones bloqueantes entre tareas; entre tareas usa un `Channel`.

## Queue.new {#queuenew}

```signature
Queue.new() -> Queue.Queue[T]
```

Devuelve una cola vacía. El tipo de sus valores sale de donde se usa, así que da un tipo a la variable. Un argumento a su lado no cuenta: en vez de `Queue.push(Queue.new(), "a")`, escribe `Queue.from(["a"])`.

```agentica
import Queue from "std/queue"

def main() -> Void
  q: Queue.Queue[String] = Queue.new()
  puts(Queue.size(q))
end
```

```output
0
```

## Queue.from {#queuefrom}

```signature
Queue.from(values: List[T]) -> Queue.Queue[T]
```

Devuelve una cola con los valores de la lista; el primero es el más antiguo.

```agentica
import Queue from "std/queue"

def main() -> Void
  q = Queue.from([1, 2, 3])
  puts(Queue.peek(q))
end
```

```output
ok(1)
```

## Queue.push {#queuepush}

```signature
Queue.push(queue: Queue.Queue[T], value: T) -> Queue.Queue[T]
```

Añade un valor al final.

```agentica
import Queue from "std/queue"

def main() -> Void
  q = Queue.push(Queue.from(["a"]), "b")
  puts(Queue.size(q))
end
```

```output
2
```

## Queue.pop {#queuepop}

```signature
Queue.pop(queue: Queue.Queue[T]) -> Result[Queue.Popped[T]]
```

Saca el valor más antiguo. Devuelve un `Popped` con `value` y la cola `remaining`, o un error cuando la cola está vacía.

```agentica
import Queue from "std/queue"

def main() -> Void
  q = Queue.from(["a", "b"])
  popped = Queue.pop(q).unwrap!
  puts(popped.value)
  puts(Queue.size(popped.remaining))
  puts(Queue.size(q))
end
```

```output
a
1
2
```

## Queue.peek {#queuepeek}

```signature
Queue.peek(queue: Queue.Queue[T]) -> Result[T]
```

Lee el valor más antiguo sin quitarlo.

```agentica
import Queue from "std/queue"

def main() -> Void
  q = Queue.from(["first"])
  puts(Queue.peek(q))
end
```

```output
ok("first")
```

## Queue.size y Queue.empty? {#queuesize-and-queueempty}

```signature
Queue.size(queue: Queue.Queue[T]) -> Int
Queue.empty?(queue: Queue.Queue[T]) -> Bool
```

```agentica
import Queue from "std/queue"

def main() -> Void
  q: Queue.Queue[String] = Queue.new()
  puts(Queue.empty?(q))
  q = Queue.push(q, "x")
  puts(Queue.empty?(q))
  puts(Queue.size(q))
end
```

```output
true
false
1
```

## Queue.to_a {#queueto_a}

```signature
Queue.to_a(queue: Queue.Queue[T]) -> List[T]
```

Devuelve los valores, del más antiguo al más nuevo.

```agentica
import Queue from "std/queue"

def main() -> Void
  q = Queue.push(Queue.from([1, 2]), 3)
  puts(Queue.to_a(q))
end
```

```output
[1, 2, 3]
```
