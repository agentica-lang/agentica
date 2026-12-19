---
title: Actor (std)
weight: 5
description: The std/actor module, a task that owns its state and handles the messages of one inbox, with cast, call, send, await, poll and give_up, stop and a receive timeout.
---

`std/actor` is written in Agentica, on top of [Task](/library/concurrency/task/) and [Channel](/library/concurrency/channel/): `import Actor from "std/actor"`. An actor is a task that owns its state and handles the messages of one inbox, one at a time, so its state needs no lock and no `ATS` table.

- An `Actor.Behaviour[S, M]` is a struct of functions, the contract of an actor, since Agentica has no traits: `init` makes the first state and `handle` takes the state and a message and gives the next step. `S` is the state and `M` the message type, an enum of your own.
- `Actor.start` runs it in a task of its own and gives an `Actor.Ref[S, M]`. Its `address` is the `Address[M]` of the inbox: data that a table, a message or a struct can hold. `cast`, `call` and `send` take that address; `stop` takes the `Ref`.
- An actor is a module named after it: `start` gives its `Ref` as an exported alias, and its functions take the `Ref` and wrap `Actor.cast`, `Actor.call` and `Actor.stop`, so the message enum stays private and callers never build a message, as the [style guide](/style/#actors) shows. A single global actor can instead keep its address by name in a constant table ([Names and addresses](#names-and-addresses)). There is no registry inside the library.
- There are no methods: call `Actor.cast(address, message)`.

## Actor.start

```signature
Actor.start(behaviour: Actor.Behaviour[S, M], options: Actor.Options = Actor.Options()) -> Actor.Ref[S, M]
Actor.Behaviour(init: Fn[S], handle: Fn[S, M, Actor.Step[S]], terminate: Optional[Fn[S, Void]] = none, timeout: Optional[Actor.Timeout[S]] = none)
Actor.Options(capacity: Int = 1024)
Actor.continue(state: S) -> Actor.Step[S]
Actor.done(state: S) -> Actor.Step[S]
```

Starts the actor in a task of its own. The task runs `init`, then takes the messages of the inbox in the order they came and gives each to `handle` with the state. The handler ends with `Actor.continue(state)` to keep going with that state, or `Actor.done(state)` to end the actor: it then handles no more messages and runs `terminate` with the last state. `capacity` is how many messages the inbox holds before `cast` and `call` wait for room (1 to 1048576, else `RUNTIME-INVALID-COUNT`).

The task owns the inbox, so the inbox closes when the actor ends in any way: it stopped, gave `done`, crashed or was cancelled. A runtime error in a handler is a crash of the actor's task (see [Task](/library/concurrency/task/)): its diagnostic prints at once, `terminate` does not run, and the messages left in the inbox are lost. A crash that nothing observes fails the run when `main` returns (`1 task crash was not observed`); `Actor.stop`, `Task.await(actor.task)` or a `Task.monitor` of `actor.task` observes it.

The actor's task is a child of the task that calls `start`: a crash or cancel of that task cancels the actor too. Start a long-lived actor from `main` or a [supervisor](/library/concurrency/supervisor/).

A `Ref` has three fields: `address`, `inbox` (the `Channel[M]`) and `task`. Send through `address`. The `inbox` is there only for `Task.monitor`: never receive from it, which would take a message from the actor.

## Actor.inbox

```signature
Actor.inbox() -> Channel[M]
```

The inbox of the running actor, as Erlang's `self()`: `init`, a handler, `terminate` or a timeout can monitor a task into it, `Task.monitor(task, inbox) do |down| Msg.Down(down) end`, or give out `inbox.address`. Never receive from it. `M` comes from the expected type, `inbox: Channel[Msg] = Actor.inbox`, and is not checked: it must be the actor's message type, or a value sent through it crashes the actor's handler with `RUNTIME-INTERNAL`. Called outside an actor's task, also in a task the actor spawned, it is `RUNTIME-UNWRAP-ERROR` (`actor: not in an actor`).

## Actor.cast and Actor.call

```signature
Actor.cast(address: Address[M], message: M, timeout_ms: Int = 5000) -> Result[Void]
Actor.call(address: Address[M], timeout_ms: Int, make: Fn[Actor.Reply[R], M]) -> Result[R]
Actor.reply(to: Actor.Reply[R], value: R) -> Bool
```

`cast` puts a message in the inbox and returns; it waits at most `timeout_ms` for room when the inbox is full. `call` makes an `Actor.Reply[R]`, builds the message around it with the block, sends it and waits for the answer, all within `timeout_ms`. A `Reply` holds the reply channel and the task that called, as Erlang's `From` does, and it goes in the message where a channel would; only `send` and `call` make one, and `reply` is all a handler does with it. The handler answers with `Actor.reply(reply, value)`, which never waits, gives whether the caller gets the value and closes the channel: a call has one answer, so a second one gives `false`. A call that gives up closes its reply channel, so a later `reply` gives `false` and the value is still the actor's to keep (a pool puts the worker back); an answer that came just before the call gave up is returned by the call. A caller that has ended (it returned, crashed or was cancelled while it waited) cannot read the answer, so `reply` gives `false` for it too, and a resource handed over in the answer, such as a connection or a channel id, stays with the actor, which can release it. So an answer is never lost: either the call returns it, or `reply` gives `false`. A caller still counts as alive while it is cancelled but unwinding, until it has ended and closed what it owns. The caller is the task that ran `send` or `call`, so a request handed to another task can no longer be answered once its sender ends. The one window left is a caller that ends after `reply` gave `true`: that is the caller's own code, and the actor cannot see it. A `Reply` cannot be built by hand, so test a handler through a live actor. Each call has its own reply channel, so an answer never reaches a later call. A `timeout_ms` of 0 tries once: `cast` sends only when there is room, and `call(address, 0)` still puts the message in the inbox, then usually gives `actor: timeout`. Give `call` a timeout above 0. A negative `timeout_ms` of `cast`, `send` or `call` is `RUNTIME-INVALID-DURATION`, and `CHECK-INVALID-DURATION` when it is written as a number (or a constant of one).

Errors: `actor: timeout` (kind `channel.timeout`) when the inbox stays full or the answer does not come in time, `actor: gone` (kind `actor.gone`) when the actor ends without answering after the message was delivered, and `address: gone` (kind `channel.gone`) when the inbox is closed or no longer reachable. A call to the actor's own address from its handler, or two actors that call each other, wait for their timeouts, since an actor handles one message at a time; send the work to another task instead.

The type of the answer comes from the expected type (the result type of the function that returns the call, or an annotation), or else from the block: in `Msg.Get(reply)` the variant's payload makes `reply` an `Actor.Reply[Int]`, so `puts(Actor.call(address, 1000) do |reply| Msg.Get(reply) end)` works too.

The example below calls `cast` and `call` from `main` to show the API; a real actor wraps them in a module, as the [style guide](/style/#actors) shows.

```agentica
import Actor from "std/actor"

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

def zero() -> Int = 0

def total(address: Address[Msg]) -> Result[Int] = Actor.call(address, 1000) do |reply| Msg.Get(reply) end

def main() -> Void
  actor = Actor.start(Actor.Behaviour(init: &zero, handle: &handle))
  for n in 1..4
    _ = Actor.cast(actor.address, Msg.Add(n))
  end

  puts(total(actor.address))
  puts(Actor.stop(actor, 1000))
  puts(total(actor.address))
end
```

```output
ok(10)
ok()
error("address: gone", kind: "channel.gone")
```

## Actor.send and Actor.await

```signature
Actor.send(address: Address[M], make: Fn[Actor.Reply[R], M], timeout_ms: Int = 5000) -> Result[Actor.Request[R]]
Actor.await(request: Actor.Request[R], timeout_ms: Int) -> Result[R]
```

The two halves of `call`, for requests to several actors at once: `send` each request first, then `await` the answers in order, so the waits overlap. `send` makes an `Actor.Reply[R]`, builds the message around it with the block, waits at most `timeout_ms` for room in the inbox and gives an `Actor.Request[R]`; its errors are those of `cast`. `await` waits at most `timeout_ms` for the answer and keeps the guarantees of `call`: if the actor ends without answering, `await` ends at once with `actor: gone` (kind `actor.gone`); an await that gives up closes the reply channel, so a later `reply` gives `false`, and an answer that came just before is returned. A request has one answer: a second `await` gives `actor: timeout` at once, a later `await` after `actor: gone` gives `actor: gone`, and the `await` of a request that was given up gives `actor: given up` (kind `actor.given_up`), which a timeout never does. `call(address, timeout_ms) do ... end` is a `send` and an `await` within one `timeout_ms`. `send` takes `make` before `timeout_ms`, so with the block form pass the timeout by name: `Actor.send(address, timeout_ms: 100) do |reply| Msg.Get(reply) end`.

```agentica
import Actor from "std/actor"

enum Msg
  Work(Int, Actor.Reply[Int])
end

def handle(state: Int, msg: Msg) -> Actor.Step[Int]
  case msg
    Msg.Work(n, reply) ->
      Task.sleep(300)
      Actor.reply(reply, n * 10)
      Actor.continue(state)
  end
end

def main() -> Void
  behaviour: Actor.Behaviour[Int, Msg] = Actor.Behaviour(init: -> { 0 }, handle: &handle)
  shards = [Actor.start(behaviour), Actor.start(behaviour)]
  started = Time.monotonic_ms
  first = Actor.send(shards[0].address) do |reply| Msg.Work(1, reply) end
  second = Actor.send(shards[1].address) do |reply| Msg.Work(2, reply) end
  puts(Actor.await(first.unwrap!, 1000))
  puts(Actor.await(second.unwrap!, 1000))
  # Two calls one by one take at least 600 ms.
  puts(Time.monotonic_ms - started < 600)
  for shard in shards
    _ = Actor.stop(shard, 1000)
  end
end
```

```output
ok(10)
ok(20)
true
```

## Actor.poll

```signature
Actor.poll(request: Actor.Request[R], timeout_ms: Int) -> Result[Optional[R]]
```

Waits at most `timeout_ms` for the answer of a request and keeps the request open when the time runs out, for a caller that waits in slices and does other work or reads other state between them (`await` gives up at its deadline and closes the reply channel). `0` or less does not wait: it takes an answer that is already there. It gives `ok(some(value))` for the answer, and the request is finished then: a later `poll` or `await` gives `actor: timeout`, as after an `await` that answered. It gives `ok(none)` when the time ran out: the actor's `reply` still gives `true` and a later `poll`, `await` or `give_up` still works. A request is polled by the task that sent it, and that task is alive while it polls, so an answer that comes between two polls is kept for the next one. A request belongs to the one task that sent it and waits on it: it is not shared between tasks, because `give_up` and `poll` read two channels one after the other. If the actor ends without answering, `poll` ends at once with `actor: gone` (kind `actor.gone`), and later waits give `actor: gone` too. A request that was given up gives the error `actor: given up` (kind `actor.given_up`) at once, so it is not taken for a timeout.

```agentica
import Actor from "std/actor"

enum Msg
  Work(Int, Actor.Reply[Int])
end

def handle(state: Int, msg: Msg) -> Actor.Step[Int]
  case msg
    Msg.Work(n, reply) ->
      Task.sleep(100)
      Actor.reply(reply, n * 10)
      Actor.continue(state)
  end
end

def main() -> Void
  actor = Actor.start(Actor.Behaviour(init: -> { 0 }, handle: &handle))
  sent = Actor.send(actor.address) do |reply| Msg.Work(4, reply) end
  request = sent.unwrap!
  tries = 0
  answer = Actor.poll(request, 0)
  # An actor that ended without answering closes the request with actor: gone, so the loop ends at once.
  while answer == ok(none) and tries < 50
    tries += 1
    answer = Actor.poll(request, 20)
  end

  puts(answer)
  puts(tries > 0)
  puts(Actor.poll(request, 0))
  other = Actor.send(actor.address) do |reply| Msg.Work(5, reply) end
  _ = Actor.give_up(other.unwrap!)
  puts(Actor.poll(other.unwrap!, 0))
  puts(Actor.stop(actor, 1000))
end
```

```output
ok(some(40))
true
error("actor: timeout", kind: "channel.timeout")
error("actor: given up", kind: "actor.given_up")
ok()
```

## Actor.give_up

```signature
Actor.give_up(request: Actor.Request[R]) -> Result[R]
```

Stops waiting for a request and gives what its actor answered until now, for a caller that waits with its own loop, for example one that also watches a liveness signal, instead of with `await`. It closes the reply channel first, so the actor's `reply` gives `false` from then on, and then takes the answer that is already there: an answer that landed just before is returned, never lost. Without one it gives `actor: gone` (kind `actor.gone`) when the actor ended without answering, else `actor: timeout` (kind `channel.timeout`); only on `actor: timeout` is the request given up (so a later `give_up`, `await` or `poll` of it gives `actor: given up`, kind `actor.given_up`, whereas after `actor: gone` later waits keep giving `actor: gone`). A request whose answer was taken gives `actor: timeout`. `await` gives up the same way when its time is up: its own error is the timeout, and the next wait gives `actor: given up`. Closing the reply channel by hand without that last take loses an answer that arrived at the deadline.

```agentica
import Actor from "std/actor"

enum Msg
  Get(Actor.Reply[Int])
end

def handle(count: Int, msg: Msg) -> Actor.Step[Int]
  case msg
    Msg.Get(reply) ->
      Actor.reply(reply, count)
      Actor.continue(count)
  end
end

def main() -> Void
  actor = Actor.start(Actor.Behaviour(init: -> { 7 }, handle: &handle))
  request = Actor.send(actor.address) do |reply| Msg.Get(reply) end
  Task.sleep(50)
  puts(Actor.give_up(request.unwrap!))
  puts(Actor.give_up(request.unwrap!))
  puts(Actor.stop(actor, 1000))
end
```

```output
ok(7)
error("actor: timeout", kind: "channel.timeout")
ok()
```

## Actor.stop

```signature
Actor.stop(actor: Actor.Ref[S, M], timeout_ms: Int) -> Result[Void]
```

Closes the inbox and waits at most `timeout_ms` for the actor to end: it handles the messages already in its inbox (so a call that is waiting there gets its answer), runs `terminate` and ends. A `cast`, `call` or `send` after the close gives `error("address: gone")`. An actor still running after `timeout_ms` is cancelled and `stop` gives `actor: timeout` (kind `task.timeout`). An actor that crashed gives its `task crashed: ...` error, and stopping it observes the crash. Stopping an actor that has ended gives how it ended. `timeout_ms` must be above 0, else `RUNTIME-INVALID-DURATION`, or `CHECK-INVALID-DURATION` when it is written as a number (or a constant of one).

Only the holder of the `Ref` can stop the actor. To stop it through an address, give the message enum a `Stop` variant whose handler gives `Actor.done(state)`.

## Names and addresses

The standard shape hands the caller a `Ref` (see the [style guide](/style/#actors)). To reach an actor by name instead, for example a global one, a module keeps the addresses of its actors in a constant `ATS` table and wraps the messages in its own functions, so callers never see the enum. A caller that looks the name up on each call reaches the actor that holds the name now.

```agentica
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

def main() -> Void
  _ = Counter.start("visits", 100)
  puts(Counter.start("visits", 0))
  _ = Counter.add("visits", 5)
  puts(Counter.get("visits"))
  puts(Counter.stop("visits"))
  puts(Counter.get("visits").ok?)
end
```

```output
error("counter: visits is taken")
ok(105)
ok()
false
```

## Actor.Timeout

```signature
Actor.Timeout(after_ms: Fn[S, Optional[Int]], handle: Fn[S, Actor.Step[S]], kind: Actor.TimeoutKind = Actor.TimeoutKind.Idle)
```

A receive timeout wakes the actor when no message came in time, with no timer task. After `init` and after each message (or timeout), the actor calls `after_ms` with its state: `some(ms)` waits at most that long for the next message, and `none` waits without a limit. When no message comes in that time, `handle` runs with the state, in place of a message, and gives the next step as a message handler does. A message starts the wait again, as a `receive ... after` does in Erlang. For a deadline that messages must not push back, give the timeout `kind: Actor.TimeoutKind.Deadline` (below), or keep the deadline in the state and give what is left of it: `some(deadline - Time.monotonic_ms)`. A wait of 0 or less takes only a message that is already in the inbox, as Erlang's `after 0` does: with none there, `handle` runs at once. So a deadline that passed while a message was handled runs the timeout next. An `after_ms` that always gives 0 or less keeps the actor busy, as a loop that never waits does. A stop or a crash with a wait pending leaves nothing behind, and an actor that a [supervisor](/library/concurrency/supervisor/) starts again waits from its new `init`.

```agentica
import Actor from "std/actor"

enum Msg
  Get(Actor.Reply[Int])
end

def handle(ticks: Int, msg: Msg) -> Actor.Step[Int]
  case msg
    Msg.Get(reply) ->
      Actor.reply(reply, ticks)
      Actor.continue(ticks)
  end
end

# Three ticks, 10 ms apart when no message comes, then no more.
def after_ms(ticks: Int) -> Optional[Int]
  return none if ticks == 3

  some(10)
end

def tick(ticks: Int) -> Actor.Step[Int] = Actor.continue(ticks + 1)

def main() -> Void
  timeout = Actor.Timeout(after_ms: &after_ms, handle: &tick)
  actor = Actor.start(Actor.Behaviour(init: -> { 0 }, handle: &handle, timeout: some(timeout)))
  Task.sleep(100)
  puts(Actor.call(actor.address, 1000) do |reply| Msg.Get(reply) end)
  puts(Actor.stop(actor, 1000))
end
```

```output
ok(3)
ok()
```

The kind is `Actor.TimeoutKind.Idle` (the default) or `Actor.TimeoutKind.Deadline`. `Idle` measures `after_ms` from the last message, so an actor whose inbox is never empty never sees its timeout: a heartbeat, a lease or a retry then does not run while messages keep coming, even messages that do no work. With `Deadline`, `after_ms` is a period: the deadline is set at `after_ms` from `init`, and again from the end of each run of `handle`, and messages do not move it. Once it is due, `handle` runs before the next message, even when messages are waiting, and it runs once: the next deadline comes from `after_ms` after that. A period of 0 or less counts as 1 ms (in `Idle`, 0 takes only a message already waiting), so the messages still get their turn, and the largest period is about 31 years. `after_ms` is asked after each message too: `none` clears the pending deadline, a period that ends before the pending deadline moves it up (a heartbeat negotiated after the start takes effect at once), and a longer one applies only after the pending deadline has passed. To push a deadline out, such as a lease that a message renews, make `after_ms` give `none` and then `some(ms)` (two messages, or one message and the timeout): the `none` clears the pending deadline and the next `some` sets a new one; or let the handler check its state and ignore an early tick. A message handler that runs past the deadline delays the timeout, which runs right after it. `Actor.stop` closes the inbox and the actor handles the messages left in it: a due deadline runs once before them, and none runs when the inbox is already empty.

```agentica
import Actor from "std/actor"

enum Msg
  Busy(Int)
  Get(Actor.Reply[Int])
end

def handle(beats: Int, msg: Msg) -> Actor.Step[Int]
  case msg
    Msg.Busy(ms) ->
      Task.sleep(ms)
      Actor.continue(beats)
    Msg.Get(reply) ->
      Actor.reply(reply, beats)
      Actor.continue(beats)
  end
end

def every_20_ms(_beats: Int) -> Optional[Int] = some(20)

def beat(beats: Int) -> Actor.Step[Int] = Actor.continue(beats + 1)

def beats(address: Address[Msg]) -> Result[Int] = Actor.call(address, 5000) do |reply| Msg.Get(reply) end

def main() -> Void
  timeout = Actor.Timeout(after_ms: &every_20_ms, handle: &beat, kind: Actor.TimeoutKind.Deadline)
  actor = Actor.start(Actor.Behaviour(init: -> { 0 }, handle: &handle, timeout: some(timeout)))
  # 300 messages of 1 ms each keep the inbox busy for 300 ms or more.
  for _ in 1..300
    _ = Actor.cast(actor.address, Msg.Busy(1))
  end

  puts(beats(actor.address).unwrap! >= 3)
  puts(Actor.stop(actor, 1000))
end
```

```output
true
ok()
```

## Monitors and timers

There is no `select`: whatever an actor waits for comes in as a variant of its message enum. `Task.monitor(task, actor.inbox) do |down| Msg.Down(down) end` sends a notice into the inbox when the task ends; a notice that finds the inbox full still goes in, past its capacity. To wake when no message came, give the behaviour an [`Actor.Timeout`](#actortimeout); a timer that sends a message of its own is a task that sleeps, then casts to the address.

```agentica
import Actor from "std/actor"

enum Msg
  Down(TaskDown)
  Tick
  Seen(Actor.Reply[Int])
end

def handle(seen: Int, msg: Msg) -> Actor.Step[Int]
  case msg
    Msg.Down(_) -> Actor.continue(seen + 1)
    Msg.Tick -> Actor.continue(seen + 10)
    Msg.Seen(reply) ->
      Actor.reply(reply, seen)
      Actor.continue(seen)
  end
end

def zero() -> Int = 0

def tick(address: Address[Msg]) -> Result[Void]
  Task.sleep(10)
  Actor.cast(address, Msg.Tick)
end

# The notice and the tick come from tasks of their own: ask until both are in.
def seen(address: Address[Msg]) -> Result[Int]
  for _ in 1..100
    count: Int = try Actor.call(address, 1000) do |reply| Msg.Seen(reply) end
    return ok(count) if count == 11

    Task.sleep(10)
  end

  error("not seen")
end

def main() -> Void
  actor = Actor.start(Actor.Behaviour(init: &zero, handle: &handle))
  worker = Task.spawn do 42 end
  Task.monitor(worker, actor.inbox) do |down| Msg.Down(down) end
  timer = Task.spawn(&tick, actor.address)
  _ = Task.await(worker)
  _ = Task.await(timer)
  puts(seen(actor.address))
  puts(Actor.stop(actor, 1000))
end
```

```output
ok(11)
ok()
```
