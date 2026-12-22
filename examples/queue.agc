import Queue from "std/queue"

def main() -> Void
  q: Queue.Queue[String] = Queue.new()
  q = Queue.push(q, "first")
  q = Queue.push(q, "second")
  while not Queue.empty?(q)
    item = Result.unwrap!(Queue.pop(q))
    puts(item.value)
    q = item.remaining
  end
end
