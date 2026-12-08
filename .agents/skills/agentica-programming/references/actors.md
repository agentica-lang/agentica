# Actors and supervisors

Tasks, channels and `Address`: `tasks.md`.

## Actors (`std/actor`)

```text
import Actor from "std/actor"
Actor.start(b: Actor.Behaviour[S, M], options: Actor.Options = Actor.Options()) -> Actor.Ref[S, M]
Actor.Behaviour(init: Fn[S], handle: Fn[S, M, Actor.Step[S]],
  terminate: Optional[Fn[S, Void]] = none, timeout: Optional[Actor.Timeout[S]] = none)
Actor.Timeout(after_ms: Fn[S, Optional[Int]], handle: Fn[S, Actor.Step[S]],
  kind: Actor.TimeoutKind = Actor.TimeoutKind.Idle)  # Idle | Deadline
Actor.Options(capacity: Int = 1024)
Actor.continue(state: S) -> Actor.Step[S]
Actor.done(state: S) -> Actor.Step[S]
Actor.cast(address: Address[M], message: M, timeout_ms: Int = 5000) -> Result[Void]
Actor.call(address: Address[M], timeout_ms: Int, make: Fn[Actor.Reply[R], M]) -> Result[R]
Actor.send(address: Address[M], make: Fn[Actor.Reply[R], M], timeout_ms: Int = 5000)
  -> Result[Actor.Request[R]]
Actor.await(request: Actor.Request[R], timeout_ms: Int) -> Result[R]
Actor.poll(request: Actor.Request[R], timeout_ms: Int) -> Result[Optional[R]]
Actor.give_up(request: Actor.Request[R]) -> Result[R]
Actor.reply(to: Actor.Reply[R], value: R) -> Bool
Actor.stop(actor: Actor.Ref[S, M], timeout_ms: Int) -> Result[Void]
Actor.inbox() -> Channel[M]
```

An actor is a task that owns its state `S` and handles the messages `M` (your
enum) of one inbox, one at a time. The handler ends with
`Actor.continue(state)`, or `Actor.done(state)` to end the actor (then
`terminate` runs). A `Ref` has `address` (the `Address[M]` to send to),
`inbox` (only for `Task.monitor(task, actor.inbox) do |d| Msg.Down(d) end`;
never `recv` from it) and `task`. `cast` and `call` take the address, `stop`
the `Ref`; there are no methods.

- `inbox: Channel[Msg] = Actor.inbox` is the running actor's own inbox (as
  Erlang's `self()`), for `init` or a handler to `Task.monitor` into or to
  give out `inbox.address`. `M` is not checked: annotate the actor's message
  type (a wrong one crashes the handler with `RUNTIME-INTERNAL`). Outside
  the actor's task (also in a task it spawned) it crashes
  (`RUNTIME-UNWRAP-ERROR`).
- `call` builds the message around a new `Actor.Reply[R]` (the reply channel
  and the calling task, as Erlang's `From`; the message variant holds
  `Actor.Reply[Int]`, not a `Channel[Int]`) and waits:
  `Actor.call(addr, 1000) do |reply| Msg.Get(reply) end`; the handler answers
  with `Actor.reply(reply, value)`. The answer type comes from the expected
  type (the function's `Result[Int]`), or else from the variant the block
  builds (`Msg.Get(Actor.Reply[Int])`), so the call works in `puts` too.
- `send` and `await` are the two halves of `call`, for requests to several
  actors at once: `send` to each first
  (`try Actor.send(addr) do |reply| Msg.Get(reply) end`), then `await` each
  answer in order, so the waits overlap. `await` keeps the guarantees of
  `call` (on give-up it closes the channel); a second `await` of one request
  after its answer was taken gives `actor: timeout` at once. A caller with its own wait loop (it also
  watches something) waits in slices with `Actor.poll(request, ms)`: it gives
  `ok(some(value))` for the answer (the request is finished) and `ok(none)`
  when the slice ran out, with the request still open and `reply` still
  `true`; 0 does not wait. It ends the loop with `Actor.give_up(request)`,
  never by closing the channel: it closes, then takes an answer that landed
  at the deadline. A poll of an actor that ended stays `ok(none)`: bound the
  loop. After a `give_up` (also an `await` that timed out), `await`, `poll`
  and `give_up` give `actor: given up` (kind `actor.given_up`), not
  `actor: timeout`. A request belongs to the task that sent it: that task
  polls and gives up, and it is not shared between tasks.
- `reply` gives whether the caller gets the value and closes the channel
  (one answer per call; a second gives `false`). It gives `false` when the
  call gave up (it closed its channel) or the caller has ended (returned,
  crashed or was cancelled while it waited), and the value stays with the
  actor: release a resource that the answer would have handed over (a lent
  worker, a channel id). A caller cancelled but still unwinding counts as
  alive until it has ended. The caller is the task that ran `send` or `call`:
  a request handed to another task cannot be answered once its sender ends.
  An answer is never lost (the call returns it, or `reply` gives `false`);
  the one window is a caller that ends after `reply` gave `true`. A `Reply`
  cannot be built by hand: test a handler through a live actor.
- `timeout: some(Actor.Timeout(after_ms: &wait, handle: &tick))`: after
  `init` and each message, `after_ms(state)` gives the wait (`some(ms)`;
  0 or less takes only a message already waiting, as Erlang's `after 0`;
  `none`: no limit); with no message in that time, `handle(state)` gives the
  next step. A message starts the wait again, so a steady flow of messages
  (even ones that do no work) keeps the timeout from running: a heartbeat, a
  lease or a retry needs `kind: Actor.TimeoutKind.Deadline`, where `after_ms`
  is a period from the last run (or `init`), messages do not move the
  deadline (a shorter period moves it up, `none` clears it: `none` then
  `some(ms)` pushes it out, as a lease a message renews), and a due one
  runs once before the next message, also before the messages `stop` leaves
  (0 or less counts as 1 ms). No timer task.
- Errors: `error("actor: timeout")` (inbox full or no answer in time) and
  `error("address: gone")` (the actor ended). A call whose actor crashes, a
  call to its own address from a handler, and two actors calling each other
  end with the timeout.
- `stop` closes the inbox, lets the actor handle what is in it, run
  `terminate` and end, and waits at most `timeout_ms`; then it cancels the
  actor and gives `actor: timeout`. A crashed actor gives its `task crashed:
  ...` error. Only the `Ref` holder can stop: to stop by address, add a `Stop`
  variant whose handler gives `Actor.done(state)`.
- A crash in a handler ends the actor (its diagnostic prints, `terminate` does
  not run, queued messages are lost). A crash nothing observes fails the run
  when `main` returns: observe it with `Actor.stop`, `Task.await(ref.task)` or
  `Task.monitor(ref.task, ...)`. A monitor notice into a full inbox still goes
  in, past its capacity.
- The actor is a child of the task that calls `start`: a crash or cancel of
  that task cancels it. Start long-lived actors from `main` or a supervisor.
- `timeout_ms` of `stop` must be above 0, and of `cast`, `send` and `call` 0
  or more (`RUNTIME-INVALID-DURATION`; `CHECK-INVALID-DURATION` for a literal
  or a constant of one); give `call` one above 0: `call(addr, 0)` still
  enqueues the message, then usually gives `actor: timeout`.
- Names: a module keeps `NAMES: ATS[String, Address[Msg]] = ATS.new()` (a
  constant goes before the enum in a module block) and wraps `cast` and `call`
  in its own functions, so callers never see `Msg`.
- `init: -> { initial }` is a lambda, or use a named `&init`. Annotate
  `b: Actor.Behaviour[Int, Msg] = ...` when lambdas take parameters.

## State that one task owns (`Actor.state`)

```text
Actor.state(init: Fn[S]) -> Actor.Behaviour[S, Actor.Block[S]]
Actor.update(address: Address[Actor.Block[S]], timeout_ms: Int = 5000,
  block: Fn[S, S]) -> Result[Void]
Actor.get(address: Address[Actor.Block[S]], timeout_ms: Int = 5000,
  block: Fn[S, R]) -> Result[R]
Actor.get_and_update(address: Address[Actor.Block[S]], timeout_ms: Int = 5000,
  block: Fn[S, Actor.Pair[R, S]]) -> Result[R]
Actor.Pair(reply: R, state: S)
type Actor.Block[S] = Fn[S, S]
```

State that one task owns, when its operations only read the state or replace
it, is an actor made by `Actor.state` by default: its messages are blocks of
the state, so there is no `enum Msg`, no `handle` and no `case`. Use an actor
with its own `enum Msg` (above) when it needs a call that is answered later or
a message that ends it. The block comes last, after the optional `timeout_ms`:
`Actor.start(Actor.state { 0 })`, `Actor.get(address) do |n| n end`,
`Actor.get(address, 100) do |n| n end`. The ref is the ordinary
`Actor.Ref[S, Actor.Block[S]]`: send through `ref.address`, stop with
`Actor.stop(ref, timeout_ms)`.

```ruby
import Actor from "std/actor"

module Counter
  def start(initial: Int) -> Actor.Ref[Int, Actor.Block[Int]] =
    Actor.start(Actor.state { initial })

  def add(c: Actor.Ref[Int, Actor.Block[Int]], n: Int) -> Result[Void]
    Actor.update(c.address) do |count| count + n end
  end

  def next_id(c: Actor.Ref[Int, Actor.Block[Int]]) -> Result[Int]
    Actor.get_and_update(c.address) do |count|
      Actor.Pair(reply: count, state: count + 1)
    end
  end
end
```

- `update` replaces the state and returns once the block is in the inbox (a
  `cast`); `get` runs a block on the state and gives its value, of any type
  (a `call`); `get_and_update` does both in one step. Agentica has no
  tuples: its block gives an `Actor.Pair`.
- The blocks run in the actor's task, one at a time, in the order they came.
  Keep them short: the actor handles nothing else meanwhile. A block gives a
  new state, it does not change the old one. A block that crashes ends the
  actor.
- Errors are the actor's: `actor: timeout`, `address: gone`; `stop` gives the
  `task crashed: ...` error of a crashed actor. A `get_and_update` that gave
  up still runs later and keeps its new state; only the `reply` is lost.
- The behaviour is an ordinary `Behaviour`: `Actor.state { 0 }.with(terminate:
  some(...))` adds a `terminate`, and `Supervisor.child` starts it.

## Supervisors (`std/supervisor`)

```text
import Supervisor from "std/supervisor"
Supervisor.child(name: String, b: Actor.Behaviour[S, M], register: Fn[Address[M], Void]) -> Supervisor.Child
Supervisor.start(children: List[Supervisor.Child], options: Supervisor.Options = Supervisor.Options()) -> Supervisor.Ref
Supervisor.Options(max_restarts: Int = 3, within_ms: Int = 5000)
Supervisor.stop(supervisor: Supervisor.Ref, timeout_ms: Int) -> Result[Void]
```

A supervisor starts its children (actors) in list order and starts again one
that crashes (one for one); `start` returns once each started once. The
register block gets the address of each new actor, in a task of its own:
`do |address| names.put("visits", address) end` (required; a child nobody
reaches by name gives `do |_address| nil end`). After a restart the name holds
the new address; an old address gives `address: gone`, so look the name up on
each call.

- Only a crash restarts; a child that gives `Actor.done` stays down. A failed
  start (crash in `init`, or a register block that crashes or runs over 5 s)
  counts as a crash. `max_restarts` >= 0 and `within_ms` > 0, else `start`
  halts (`RUNTIME-UNWRAP-ERROR`).
- The limit is per child: more than `max_restarts` crashes within `within_ms`,
  or more than `max_restarts` failed starts in a row (no time window), and the
  supervisor stops the others in reverse order and crashes:
  `RUNTIME-UNWRAP-ERROR`, message `supervisor: NAME crashed N times in M ms`
  (`1 time` for one), or `supervisor: NAME failed to start N times in a row`.
  Unobserved (no `stop`, `Task.await(sup.task)` or monitor), it fails the run.
- `stop` stops the children in reverse order within `timeout_ms` (above 0)
  and gives the first child's stop error; after a give-up it gives the give-up
  error, and out of time `supervisor: timeout` (and cancels). Once the time is
  used up, the children left are cancelled without `terminate`.
- The supervisor is a child of the task that calls `start`: start it from
  `main`.
