---
title: Queue (std)
weight: 4
description: The std/queue module, a first-in, first-out queue of any type.
---

`std/queue` is written in Agentica: `import Queue from "std/queue"`.

A queue is an immutable `Queue.Queue[T]` value that holds values of any type. Every function gives a new queue; assign it to keep it, or continue with `Popped.remaining`. `push` adds at the back and `pop` removes the oldest value; `pop` and `peek` on an empty queue return an error Result of kind `queue.empty`.

`push`, `pop`, `peek`, `size` and `empty?` cost about the same at any size, also on an old queue that you use again. A value that was taken can stay in memory until the values that were queued with it are taken too. Two queues with the same values may not be equal with `==`: compare their `to_a`. Printing a queue shows its fields, values already taken included: print its `to_a`. For JSON use `JSON.encode(Queue.to_a(q))`, and `Queue.from` to build the queue again. There are no blocking cross-task operations; use a `Channel` between tasks.

## Queue.new

```signature
Queue.new() -> Queue.Queue[T]
```

Returns an empty queue. The type of its values comes from where it is used, so give the variable a type. An argument beside it does not count: instead of `Queue.push(Queue.new(), "a")`, write `Queue.from(["a"])`.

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

## Queue.from

```signature
Queue.from(values: List[T]) -> Queue.Queue[T]
```

Returns a queue with the values of the list; the first one is the oldest.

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

## Queue.push

```signature
Queue.push(queue: Queue.Queue[T], value: T) -> Queue.Queue[T]
```

Adds a value at the back.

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

## Queue.pop

```signature
Queue.pop(queue: Queue.Queue[T]) -> Result[Queue.Popped[T]]
```

Takes the oldest value. It gives a `Popped` with `value` and the `remaining` queue, or an error when the queue is empty.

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

## Queue.peek

```signature
Queue.peek(queue: Queue.Queue[T]) -> Result[T]
```

Reads the oldest value without removing it.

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

## Queue.size and Queue.empty?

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

## Queue.to_a

```signature
Queue.to_a(queue: Queue.Queue[T]) -> List[T]
```

Returns the values, oldest first.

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
