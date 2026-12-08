## An actor made by `Actor.state`: a counter that one task owns. Other tasks change and read it with blocks, so the
## module has no message enum and no handler. `next_id` reads the count and changes it in one step.

import Actor from "std/actor"

module Counter
  def start(initial: Int) -> Actor.Ref[Int, Actor.Block[Int]] = Actor.start(Actor.state { initial })

  def add(counter: Actor.Ref[Int, Actor.Block[Int]], n: Int) -> Result[Void]
    Actor.update(counter.address) do |count| count + n end
  end

  def get(counter: Actor.Ref[Int, Actor.Block[Int]]) -> Result[Int]
    Actor.get(counter.address) do |count| count end
  end

  def next_id(counter: Actor.Ref[Int, Actor.Block[Int]]) -> Result[Int]
    Actor.get_and_update(counter.address) do |count| Actor.Pair(reply: count, state: count + 1) end
  end
end

def main() -> Void
  counter = Counter.start(100)
  visitors = [1, 2, 3, 4].map do |n| Task.spawn do Counter.add(counter, n) end end
  for visitor in visitors
    _ = Task.await(visitor)
  end

  puts(Counter.get(counter))
  puts(Counter.next_id(counter))
  puts(Counter.next_id(counter))
  puts(Counter.get(counter))
  puts(Actor.stop(counter, 1000))
  puts(Counter.get(counter))
end
