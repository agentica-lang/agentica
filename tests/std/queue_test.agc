import Queue from "std/queue"

def main() -> Void
  Test.run([
    Test.test("a new queue is empty") do
      q: Queue.Queue[Int] = Queue.new()
      try Test.eq(Queue.size(q), 0)
      try Test.assert(Queue.empty?(q), "a new queue is empty")
      try Test.eq(Queue.peek(q), error("queue is empty", kind: "queue.empty"))
      Test.error?(Queue.pop(q))
    end,
    Test.test("values leave in the order they came") do
      q = Queue.push(Queue.from([["a"], ["b"]]), ["c"])
      try Test.eq(Queue.size(q), 3)
      try Test.eq(Queue.peek(q), ok(["a"]))
      first = try Queue.pop(q)
      try Test.eq(first.value, ["a"])
      Test.eq(Queue.to_a(first.remaining), [["b"], ["c"]])
    end,
    Test.test("push and pop leave the old queue unchanged") do
      q = Queue.from([1])
      longer = Queue.push(q, 2)
      popped = try Queue.pop(longer)
      try Test.eq(Queue.to_a(q), [1])
      try Test.eq(Queue.to_a(longer), [1, 2])
      Test.eq(Queue.to_a(popped.remaining), [2])
    end,
  ])
end
