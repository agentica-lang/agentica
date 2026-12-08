## An actor from std/actor: a counter that one task owns. The module is the actor: `start` gives a `Counter.Ref`, its
## functions take the ref and wrap `cast`, `call` and `stop`, and `Msg` and the handler are private. Other tasks add to
## it and read it through those functions; they never build a message.

import Actor from "std/actor"

module Counter
  type Ref = Actor.Ref[Int, Msg]

  def start(initial: Int) -> Ref = Actor.start(Actor.Behaviour(init: -> { initial }, handle: &handle))

  def add(counter: Ref, n: Int) -> Result[Void] = Actor.cast(counter.address, Msg.Add(n))

  def get(counter: Ref) -> Result[Int] = Actor.call(counter.address, 1000) do |reply| Msg.Get(reply) end

  def stop(counter: Ref) -> Result[Void] = Actor.stop(counter, 1000)

  private

  enum Msg
    Add(Int)
    Get(Actor.Reply[Int])
  end

  def handle(count: Int, msg: Msg) -> Actor.Step[Int]
    case msg
      Msg.Add(n) -> Actor.continue(count + n)
      Msg.Get(reply) ->
        Actor.reply(reply, count)
        Actor.continue(count)
    end
  end
end

def main() -> Void
  counter = Counter.start(100)
  visitors = [1, 2, 3, 4].map do |n| Task.spawn do Counter.add(counter, n) end end
  for visitor in visitors
    _ = Task.await(visitor)
  end

  puts(Counter.get(counter))
  puts(Counter.stop(counter))
  puts(Counter.get(counter))
end
