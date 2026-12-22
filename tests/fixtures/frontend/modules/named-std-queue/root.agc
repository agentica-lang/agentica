import {Queue, new, push, pop as take} from "std/queue"

def main() -> Void
  q: Queue[String] = new()
  _ = take(push(q, "a"))
end
