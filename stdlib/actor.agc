## Actors: a task that owns its state and handles the messages of one inbox, one at a time.
##
## A `Behaviour` is a struct of functions, the contract of an actor, since Agentica has no traits: `init` makes the
## first state, `handle` takes the state and a message and gives the next step. `start` runs it in a task of its own
## and gives a `Ref`; its `address` is the `Address[M]` of the inbox, which is data, so a table of names can hold it.
## `cast` sends a message, `call` sends one that carries a `Reply` and waits for the answer, and `stop` ends the
## actor after the messages already in its inbox. `send` and `await` are the two halves of `call`, so a caller can send
## to several actors first and then wait for each answer, and `give_up` ends a request that the caller stops waiting
## for. A `Timeout` wakes the actor when no message came in time, or, in deadline mode, when its deadline came.

## The contract of an actor with state `S` and messages `M`.
struct Behaviour[S, M]
  ## Makes the first state, in the actor's task.
  init: Fn[S]
  handle: Fn[S, M, Step[S]]
  ## Runs with the last state when the actor stops, not when it crashes or is cancelled.
  terminate: Optional[Fn[S, Void]] = none
  ## The receive timeout, if any.
  timeout: Optional[Timeout[S]] = none
end

## A receive timeout. After `init` and after each message, `after_ms` gives how long the actor waits for the next
## one in that state (0 or less: only a message already waiting; none: no limit). When none comes in that time,
## `handle` runs with the state, in place of a message. The actor's own loop waits: there is no timer task.
## With `kind: TimeoutKind.Deadline` `after_ms` is a period instead, and 0 or less counts as 1 ms: see `TimeoutKind`.
struct Timeout[S]
  after_ms: Fn[S, Optional[Int]]
  handle: Fn[S, Step[S]]
  kind: TimeoutKind = TimeoutKind.Idle
end

## What `after_ms` measures.
enum TimeoutKind
  ## From the last message: each message starts the wait again, so a steady flow of messages keeps `handle` from
  ## running.
  Idle
  ## From when the deadline was set, and messages do not move it. It is set after `init`, and after each run of
  ## `handle`, at `after_ms` from then (at least 1 ms). `after_ms` is asked after each message too: `none` clears the
  ## deadline, and a period that ends before the pending deadline moves it up. Once due, `handle` runs before the next
  ## message, even when messages wait, and once: the next deadline comes from `after_ms` after that. A stopped actor
  ## runs a due `handle` before the messages left in its inbox, and none when the inbox is empty.
  Deadline
end

## What `start` takes besides the behaviour.
struct Options
  ## How many messages the inbox holds before `cast` and `call` wait for room (1 to 1048576).
  capacity: Int = 1024
end

## What a handler gives: the next state, or the last one.
enum Step[S]
  Continue(S)
  Done(S)
end

## A running actor. Send through `address`; `inbox` is only the channel for `Task.monitor`: never receive from it.
struct Ref[S, M]
  address: Address[M]
  inbox: Channel[M]
  task: Task[Result[Void]]
end

## What a handler answers a request with, as Erlang's `From`: the reply channel and the task that sent. `send` and
## `call` build the message around it, and `reply` answers it.
struct Reply[R]
  private

  answer: Channel[R]
  caller: TaskRef
end

## A request that `send` made: `await` gives its answer, and `poll` looks for it in slices.
struct Request[R]
  private

  answer: Channel[R]
  # Closed when the request is given up, so a later wait tells it from an answer already taken.
  given_up: Channel[Bool]
end

## A message of an actor made by `state`: a function that gives the next state from the current one.
type Block[S] = Fn[S, S]

## What the block of `get_and_update` gives: the answer for the caller and the next state.
struct Pair[R, S]
  reply: R
  state: S
end

## Starts the actor in a task of its own, which owns the inbox: the inbox closes when the actor ends in any way.
def start[S, M](behaviour: Behaviour[S, M], options: Options = Options()) -> Ref[S, M]
  inbox: Channel[M] = Channel.new(options.capacity)
  body: Fn[Setup[S, M], Result[Void]] = &run
  task = Task.spawn_owning(body, Setup(behaviour: behaviour, inbox: inbox))
  Ref(address: inbox.address, inbox: inbox, task: task)
end

## The step that keeps the actor running with `state`.
def continue[S](state: S) -> Step[S] = Step.Continue(state)

## The step that ends the actor with `state`: it runs `terminate` and handles no more messages.
def done[S](state: S) -> Step[S] = Step.Done(state)

## Answers a `call` and says whether the caller gets the value. It never waits, and it closes the channel: a call
## has one answer. It gives false, and the value is still the actor's, when the caller has ended (it returned, crashed
## or was cancelled, so nobody will read the answer), gave up (it closed the channel) or was answered already. A caller
## that ends after `reply` gave true leaves the value unread: that window is the caller's own code, not the actor's.
## A closed channel still gives its caller the answer it holds.
def reply[R](to: Reply[R], value: R) -> Bool
  sent = to.caller.alive? and to.answer.send(value, 0).ok?
  to.answer.close
  sent
end

## Sends a message, waiting at most `timeout_ms` for room in the inbox. Errors: `actor: timeout` when the inbox stays
## full, `address: gone` when the actor has ended.
def cast[M](address: Address[M], message: M, timeout_ms: Int = 5000) -> Result[Void]
  case address.send(message, timeout_ms)
    ok(_) -> ok()
    error(e) -> gone_or_timeout(e)
  end
end

## Sends the message that `make` builds around a new reply channel and returns the answer, all within `timeout_ms`:
## `await(send(...))`. Errors as `send` and `await`.
def call[M, R](address: Address[M], timeout_ms: Int, make: Fn[Reply[R], M]) -> Result[R]
  started = Time.monotonic_ms
  request = try send(address, make, timeout_ms)
  await(request, timeout_ms - (Time.monotonic_ms - started))
end

## Sends the message that `make` builds around a new reply channel, waiting at most `timeout_ms` for room in the inbox,
## and gives the request whose answer `await` takes. Errors as `cast`.
def send[M, R](address: Address[M], make: Fn[Reply[R], M], timeout_ms: Int = 5000) -> Result[Request[R]]
  answer: Channel[R] = Channel.new(1)
  try cast(address, make.call(Reply(answer: answer, caller: Task.current)), timeout_ms)
  ok(Request(answer: answer, given_up: Channel.new(1)))
end

## Stops waiting for a request and gives what its actor answered until now: the reply channel is closed first, so the
## actor's `reply` gives false afterwards, and an answer that is already there is returned, never lost. Without one it
## gives `actor: timeout`, and the request is given up: every later `give_up`, `await` or `poll` of it gives
## `actor: given up` (kind `actor.given_up`). A request whose answer was taken gives `actor: timeout`. For a caller
## that waits with its own loop, for example one that also watches a liveness signal. A request belongs to the task
## that sent it and waits on it: it is not shared between tasks, as `give_up` reads two channels one after the other.
def give_up[R](request: Request[R]) -> Result[R]
  case phase(request)
    Phase.GivenUp -> given_up_error()
    Phase.Finished -> timeout_error()
    Phase.Open ->
      request.answer.close
      case request.answer.recv(0)
        ok(value) -> ok(value)
        error(_) ->
          request.given_up.close
          timeout_error()
      end
  end
end

## Waits at most `timeout_ms` for the answer of a request. A request whose actor ends or crashes before it answers
## ends with `actor: timeout`. An await that gives up closes the reply channel, so a later `reply` gives false; an
## answer that came just before is returned. A request has one answer: a second await gives `actor: timeout` at once,
## and the await of a request given up gives `actor: given up`.
def await[R](request: Request[R], timeout_ms: Int) -> Result[R]
  return give_up(request) if timeout_ms <= 0

  case request.answer.recv(timeout_ms)
    ok(value) ->
      # Closed before the actor's own close lands, so a second await gives up at once.
      request.answer.close
      ok(value)
    error(_) -> give_up(request)
  end
end

## Waits at most `timeout_ms` for the answer of a request, 0 or less taking only an answer that is already there, and
## keeps the request open when the time runs out: a later `poll`, `await` or `give_up` still works, and the actor's
## `reply` still gives true. It gives `ok(some(value))` for the answer, and the request is finished then: a later
## `poll` or `await` gives `actor: timeout`, as after an `await` that answered. It gives `ok(none)` when the time ran
## out, also for an actor that ended without answering: end such a wait with `give_up` or `await`. A request given up
## gives the error `actor: given up` (kind `actor.given_up`), not a timeout. For a caller that waits in slices, doing
## other work between them, in the task that sent the request.
def poll[R](request: Request[R], timeout_ms: Int) -> Result[Optional[R]]
  case request.answer.recv([timeout_ms, 0].max.unwrap!)
    ok(value) ->
      request.answer.close
      ok(some(value))
    error(_) -> nothing_came(request)
  end
end

## The inbox of the running actor, as Erlang's `self()`: `init`, a handler, `terminate` or a timeout can monitor a task
## into it (`Task.monitor`) or give out its `address`. Never receive from it. `M` comes from the expected type and is
## not checked: it must be the actor's message type, or a value sent through it crashes the actor's handler
## (`RUNTIME-INTERNAL`). Called outside an actor's task (also in a task the actor spawned), it crashes the caller.
def inbox[M]() -> Channel[M]
  own: Optional[Channel[M]] = ActorInbox.get
  own.to_result("actor: not in an actor").unwrap!
end

## Stops the actor: it handles the messages already in its inbox, runs `terminate` and ends, and `stop` waits for that
## at most `timeout_ms`. An actor still running then is cancelled and `stop` gives `actor: timeout`; an actor that
## crashed gives its `task crashed: ...` error. Stopping an ended actor gives how it ended.
def stop[S, M](actor: Ref[S, M], timeout_ms: Int) -> Result[Void]
  actor.inbox.close
  case Task.await(actor.task, timeout_ms)
    Await.Done(result) -> result
    Await.TimedOut ->
      Task.cancel(actor.task)
      error("actor: timeout", kind: "task.timeout")
  end
end

## The behaviour of an actor whose messages are blocks: `init` makes the state and each message, a `Block`, gives the
## next one. Each operation is written once, with no message enum and no `handle`, and `update`, `get` and
## `get_and_update` take its address. The blocks run in the actor's task, one at a time, in the order they came. As
## any behaviour it can take a `terminate` and a `timeout` (`.with(terminate: some(...))`), and a supervisor can start
## it.
def state[S](init: Fn[S]) -> Behaviour[S, Block[S]] = Behaviour(init: init, handle: &apply)

## Sends a block that replaces the state with what it gives for it, and returns once the block is in the inbox, waiting
## at most `timeout_ms` for room: a `cast`, with its errors.
def update[S](address: Address[Block[S]], timeout_ms: Int = 5000, block: Fn[S, S]) -> Result[Void]
  cast(address, block, timeout_ms)
end

## Runs `block` on the state and gives its answer, all within `timeout_ms`. The state does not change. Errors as
## `call`.
def get[S, R](address: Address[Block[S]], timeout_ms: Int = 5000, block: Fn[S, R]) -> Result[R]
  get_and_update(address, timeout_ms) do |current| Pair(reply: block.call(current), state: current) end
end

## Runs `block` on the state, gives its `reply` and keeps its `state`, all within `timeout_ms`. Errors as `call`.
def get_and_update[S, R](address: Address[Block[S]], timeout_ms: Int = 5000, block: Fn[S, Pair[R, S]]) -> Result[R]
  call(address, timeout_ms) do |reply| ->(current: S) { respond(reply, block, current) } end
end

private

# How long the loop waits for a message before it waits again: a receive always has a timeout.
IDLE_MS = 60_000

# The longest period of a deadline, about 31 years.
MAX_PERIOD_MS = 1_000_000_000_000

struct Setup[S, M]
  behaviour: Behaviour[S, M]
  inbox: Channel[M]
end

# Where a request stands, read from its two channels, the one home of that state. A request is open until its answer
# is taken (finished) or its caller gives up; an answer that landed and is not taken yet is still open.
enum Phase
  Open
  Finished
  GivenUp
end

def phase[R](request: Request[R]) -> Phase
  return Phase.GivenUp if request.given_up.closed?
  # `closed?` goes first: an answer can land between an `empty?` and a `closed?` after it.
  return Phase.Finished if request.answer.closed? and request.answer.empty?

  Phase.Open
end

def timeout_error[R]() -> Result[R] = error("actor: timeout", kind: "channel.timeout")

def given_up_error[R]() -> Result[R] = error("actor: given up", kind: "actor.given_up")

# A poll that got no value: a request still open is a timeout of the slice, one that ended gives its error.
def nothing_came[R](request: Request[R]) -> Result[Optional[R]]
  case phase(request)
    Phase.Open -> ok(none)
    Phase.Finished -> timeout_error()
    Phase.GivenUp -> given_up_error()
  end
end

# A closed inbox and a collected one both mean that the actor has ended: `channel.gone`.
def gone_or_timeout(e: Error) -> Result[Void]
  return error(e.with(message: "actor: timeout")) if e.is_a?("channel.timeout")

  error("address: gone", kind: "channel.gone")
end

def run[S, M](setup: Setup[S, M]) -> Result[Void]
  behaviour = setup.behaviour
  inbox = setup.inbox
  ActorInbox.set(inbox)
  state = behaviour.init.call()
  clocked = deadline_timeout(behaviour.timeout)
  deadline: Optional[Int] = none
  while true
    wait: Optional[Int] = none
    due = false
    case clocked
      some(timeout) ->
        now = Time.monotonic_ms
        deadline = next_deadline(timeout, state, deadline, now)
        case deadline
          some(at) ->
            due = at <= now
            wait = some(at - now)
          none -> nil
        end
      none -> wait = waiting(behaviour.timeout, state)
    end

    step = Step.Continue(state)
    if due
      break if inbox.closed? and inbox.empty?

      step = run_timeout(clocked.unwrap!, state)
      deadline = none
    else
      case inbox.recv(wait.unwrap_or(IDLE_MS))
        ok(message) -> step = behaviour.handle.call(state, message)
        error(_) ->
          break if inbox.closed? and inbox.empty?

          # A wait without a timeout only ends to wait again.
          case behaviour.timeout
            some(timeout) if wait.some? ->
              step = timeout.handle.call(state)
              deadline = none
            _ -> nil
          end
      end
    end

    case step
      Step.Continue(next_state) -> state = next_state
      Step.Done(last) ->
        state = last
        break
    end
  end

  # Closed now, not when the task ends after terminate: a send in between would wait for an answer that never comes.
  inbox.close
  case behaviour.terminate
    some(finish) -> finish.call(state)
    none -> nil
  end
  ok()
end

# The timeout when it is of the deadline kind: the loop of any other actor never looks at a deadline.
def deadline_timeout[S](timeout: Optional[Timeout[S]]) -> Optional[Timeout[S]]
  case timeout
    some(t) ->
      case t.kind
        TimeoutKind.Deadline -> timeout
        TimeoutKind.Idle -> none
      end
    none -> none
  end
end

# The step of the timeout's `handle`, for a deadline that is due.
def run_timeout[S](timeout: Timeout[S], state: S) -> Step[S] = timeout.handle.call(state)

# The pending deadline of a `Deadline` timeout at `now`: none when `after_ms` gives none, else the earlier of the
# pending deadline and `now` plus the period, or that alone when none is pending. A period counts at least 1 ms, so
# that the messages get their turn after a timeout, and at most MAX_PERIOD_MS, so that the sum does not overflow.
def next_deadline[S](timeout: Timeout[S], state: S, deadline: Optional[Int], now: Int) -> Optional[Int]
  case timeout.after_ms.call(state)
    some(ms) ->
      due_at = now + clamp_period(ms)
      case deadline
        some(pending) if pending <= due_at -> deadline
        _ -> some(due_at)
      end
    none -> none
  end
end

def clamp_period(ms: Int) -> Int
  return 1 if ms < 1
  return MAX_PERIOD_MS if ms > MAX_PERIOD_MS

  ms
end

# How long the actor waits for a message in `state`: none without a timeout. A wait of 0 or less takes only a message
# that is already waiting (`recv(0)`), as Erlang's `after 0`: a deadline kept in the state may have passed.
def waiting[S](timeout: Optional[Timeout[S]], state: S) -> Optional[Int]
  case timeout
    some(t) ->
      case t.after_ms.call(state)
        some(ms) -> some([ms, 0].max.unwrap!)
        none -> none
      end
    none -> none
  end
end

def apply[S](current: S, change: Block[S]) -> Step[S] = continue(change.call(current))

def respond[S, R](to: Reply[R], block: Fn[S, Pair[R, S]], current: S) -> S
  pair = block.call(current)
  reply(to, pair.reply)
  pair.state
end
