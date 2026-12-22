## An immutable first-in, first-out queue of any type.
##
## Every function returns a new queue and leaves the one you pass in unchanged. It is two lists, the front to read and
## the back to push: `push`, `pop`, `peek`, `size` and `empty?` cost about the same at any size, also on an old queue
## used again. Values already taken stay in memory until the front list they are in is used up.

## A queue. Build one with `new` or `from`. Compare two queues by their `to_a`, not with `==`.
struct Queue[T]
  private

  # Empty only when the queue is, so `peek` never looks at `back`.
  front: List[T]
  head: Int
  back: List[T]
end

## What `pop` returns: the oldest value and the queue without it.
struct Popped[T]
  ## The oldest value.
  value: T
  ## The queue after the value was removed.
  remaining: Queue[T]
end

## Returns an empty queue.
def new[T]() -> Queue[T] = Queue(front: [], head: 0, back: [])

## Returns a queue with the values of `values`, the first one the oldest.
def from[T](values: List[T]) -> Queue[T] = Queue(front: values, head: 0, back: [])

## Returns a queue with `value` added at the back.
def push[T](queue: Queue[T], value: T) -> Queue[T]
  return queue.with(front: [value]) if queue.front.empty?

  queue.with(back: queue.back.push(value))
end

## Takes the oldest value. Returns it with the rest of the queue, or an error when the queue is empty.
def pop[T](queue: Queue[T]) -> Result[Popped[T]]
  value = try peek(queue)
  ok(Popped(value: value, remaining: advance(queue)))
end

## Returns the oldest value without removing it, or an error when the queue is empty.
def peek[T](queue: Queue[T]) -> Result[T]
  return error("queue is empty", kind: "queue.empty") if empty?(queue)

  ok(queue.front[queue.head])
end

## Returns how many values are in the queue.
def size[T](queue: Queue[T]) -> Int = queue.front.size - queue.head + queue.back.size

## Returns true when the queue has no values.
def empty?[T](queue: Queue[T]) -> Bool = queue.front.empty?

## Returns the values in the order `pop` gives them, in O(n).
def to_a[T](queue: Queue[T]) -> List[T] = queue.front.drop(queue.head).concat(queue.back)

private

def advance[T](queue: Queue[T]) -> Queue[T]
  head = queue.head + 1
  return queue.with(head: head) if head < queue.front.size

  from(queue.back)
end
