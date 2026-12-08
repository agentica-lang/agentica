## An actor from std/actor: a counter that one task owns, reached by name through a constant table of addresses. The
## module is the actor: its functions start it and talk to it, and its Msg and handler are private. Other tasks add to
## it and read it through those functions; `stop` ends it, so a holder of the name can stop it too.

import Actor from "std/actor"

module Counter
  def start(name: String, initial: Int) -> Result[Void]
    actor = Actor.start(Actor.Behaviour(init: -> { initial }, handle: &handle))
    return ok() if NAMES.put_new(name, actor.address)

    _ = Actor.stop(actor, 1000)
    error("counter: #{name} is taken")
  end

  def add(name: String, n: Int) -> Result[Void]
    address = try NAMES.get(name)
    Actor.cast(address, Msg.Add(n))
  end

  def get(name: String) -> Result[Int]
    address = try NAMES.get(name)
    Actor.call(address, 1000) do |reply| Msg.Get(reply) end
  end

  def stop(name: String) -> Result[Void]
    address = try NAMES.get(name)
    NAMES.delete(name)
    Actor.cast(address, Msg.Stop)
  end

  private

  NAMES: ATS[String, Address[Msg]] = ATS.new()

  enum Msg
    Add(Int)
    Get(Actor.Reply[Int])
    Stop
  end

  def handle(count: Int, msg: Msg) -> Actor.Step[Int]
    case msg
      Msg.Add(n) -> Actor.continue(count + n)
      Msg.Get(reply) ->
        Actor.reply(reply, count)
        Actor.continue(count)
      Msg.Stop -> Actor.done(count)
    end
  end
end

def visit(n: Int) -> Result[Void] = Counter.add("visits", n)

def main() -> Void
  puts(Counter.start("visits", 100))
  puts(Counter.start("visits", 0))

  visitors = [1, 2, 3, 4].map do |n| Task.spawn(&visit, n) end
  for visitor in visitors
    _ = Task.await(visitor)
  end

  puts(Counter.get("visits"))
  puts(Counter.stop("visits"))
  puts(Counter.get("visits"))
end
