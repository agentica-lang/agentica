import Actor from "std/actor"

enum Msg
  Add(Int)
  Get(Actor.Reply[Int])
  Divide(Int)
  Nap(Int, Actor.Reply[Int])
  Down(TaskDown)
  Quit
  AskSelf(Actor.Reply[String])
  # Naps, then answers and counts in the probe whether the caller got the answer (key 2) or not (key 3).
  Offer(Int, Actor.Reply[Int])
  # Answers 1, then 2 after 30 ms, and counts each as Offer does.
  Twice(Actor.Reply[Int])
  # Counts in the probe (key 4) that it started, waits until `go` closes, then answers 1 and counts it as Offer does.
  Hold(Channel[Bool], Actor.Reply[Int])
  # For the actors with a receive timeout: the wait from now on, and the ticks and messages seen.
  Wait(Optional[Int])
  # Takes `ms` to handle and does nothing else.
  Busy(Int)
  Ticks(Actor.Reply[Timed])
  # Drops the reply without answering.
  Ignore(Actor.Reply[Int])
end

# The state of an actor with a receive timeout: how long it waits, or the deadline it waits for (0: none), how often
# its timeout ran, how many messages came, how many had come when the timeout last ran, when its slow tick ended and
# the shortest time from the end of a slow tick to the start of the next.
struct Timed
  after: Optional[Int]
  deadline: Int
  ticks: Int
  messages: Int
  at_tick: Int
  ended: Int
  min_gap: Int
end

struct Probe
  # Counts what terminate saw: key 0 is how often it ran, key 1 the last state.
  seen: ATS[Int, Int]
  # The address of the actor, for a handler that calls its own actor.
  me: ATS[Int, Address[Msg]]
end

def probe() -> Probe
  seen: ATS[Int, Int] = ATS.new()
  me: ATS[Int, Address[Msg]] = ATS.new()
  Probe(seen: seen, me: me)
end

def counter(p: Probe, options: Actor.Options) -> Actor.Ref[Int, Msg]
  behaviour: Actor.Behaviour[Int, Msg] = Actor.Behaviour(
    init: -> { 0 },
    handle: ->(count, msg) { handle(p, count, msg) },
    terminate: some(->(count) { finish(p, count) }),
  )

  actor = Actor.start(behaviour, options)
  p.me.put(0, actor.address)
  actor
end

def handle(p: Probe, count: Int, msg: Msg) -> Actor.Step[Int]
  case msg
    Msg.Add(n) -> Actor.continue(count + n)
    Msg.Get(reply) ->
      Actor.reply(reply, count)
      Actor.continue(count)
    Msg.Divide(by) -> Actor.continue(count / by)
    # A nap answers its length, not the count, so a late answer that reached a later call would show.
    Msg.Nap(ms, reply) ->
      Task.sleep(ms)
      Actor.reply(reply, ms)
      Actor.continue(count)
    Msg.Busy(ms) ->
      Task.sleep(ms)
      Actor.continue(count)
    Msg.Down(_) -> Actor.continue(count + 1)
    Msg.Quit -> Actor.done(count)
    Msg.AskSelf(reply) ->
      Actor.reply(reply, get(p.me.get(0).unwrap!, 100).to_s)
      Actor.continue(count)
    Msg.Offer(ms, reply) ->
      if ms > 0
        Task.sleep(ms)
      end

      count_reply(p, Actor.reply(reply, ms))
      Actor.continue(count)
    Msg.Twice(reply) ->
      count_reply(p, Actor.reply(reply, 1))
      Task.sleep(30)
      count_reply(p, Actor.reply(reply, 2))
      Actor.continue(count)
    Msg.Hold(go, reply) ->
      p.seen.add(4, 1)
      _ = go.recv(5000)
      count_reply(p, Actor.reply(reply, 1))
      Actor.continue(count)
    _ -> Actor.continue(count)
  end
end

def count_reply(p: Probe, delivered: Bool) -> Void
  if delivered
    p.seen.add(2, 1)
  else
    p.seen.add(3, 1)
  end
end

def timed(after: Optional[Int]) -> Actor.Ref[Timed, Msg] = start_timed(after, 0)

def start_timed(after: Optional[Int], deadline_in: Int) -> Actor.Ref[Timed, Msg]
  start_kind(Actor.Timeout(after_ms: &wait, handle: &tick), after, deadline_in)
end

# A timeout of the deadline kind: `after_ms` gives the period held in the state.
def deadline_timed(after: Optional[Int]) -> Actor.Ref[Timed, Msg]
  timeout = Actor.Timeout(after_ms: &period, handle: &tick, kind: Actor.TimeoutKind.Deadline)
  start_kind(timeout, after, 0)
end

def start_kind(timeout: Actor.Timeout[Timed], after: Optional[Int], deadline_in: Int) -> Actor.Ref[Timed, Msg]
  behaviour: Actor.Behaviour[Timed, Msg] = Actor.Behaviour(
    init: -> { fresh(after, deadline_at(deadline_in), 1_000_000_000) },
    handle: &handle_timed,
    timeout: some(timeout),
  )

  Actor.start(behaviour)
end

def period(state: Timed) -> Optional[Int] = state.after

# A tick that takes 80 ms and keeps the time from its end to the start of the next one.
def slow_tick(state: Timed) -> Actor.Step[Timed]
  started = Time.monotonic_ms
  gap = state.min_gap
  if state.ended > 0
    gap = [gap, started - state.ended].min.unwrap!
  end

  Task.sleep(80)
  Actor.continue(state.with(ticks: state.ticks + 1, ended: Time.monotonic_ms, min_gap: gap))
end

# A deadline actor that leaves what its terminate saw in the probe: key 0 how often it ran, 1 the ticks, 5 the messages
# at the last tick, 6 the messages.
def stoppable(p: Probe, after: Int) -> Actor.Ref[Timed, Msg]
  timeout = Actor.Timeout(after_ms: &period, handle: &tick, kind: Actor.TimeoutKind.Deadline)
  behaviour: Actor.Behaviour[Timed, Msg] = Actor.Behaviour(
    init: -> { fresh(some(after), 0, 0) },
    handle: &handle_timed,
    terminate: some(->(state) { left(p, state) }),
    timeout: some(timeout),
  )

  Actor.start(behaviour)
end

def left(p: Probe, state: Timed) -> Void
  p.seen.add(0, 1)
  p.seen.put(1, state.ticks)
  p.seen.put(5, state.at_tick)
  p.seen.put(6, state.messages)
end

def fresh(after: Optional[Int], deadline: Int, min_gap: Int) -> Timed
  Timed(after: after, deadline: deadline, ticks: 0, messages: 0, at_tick: 0, ended: 0, min_gap: min_gap)
end

def deadline_at(ms: Int) -> Int
  return 0 if ms == 0

  Time.monotonic_ms + ms
end

def wait(state: Timed) -> Optional[Int]
  return some(state.deadline - Time.monotonic_ms) if state.deadline > 0

  state.after
end

# A deadline fires once, and so does a wait of 0 or less, which would run the timeout again at once.
def tick(state: Timed) -> Actor.Step[Timed]
  ticked = state.with(ticks: state.ticks + 1, deadline: 0, at_tick: state.messages)
  case state.after
    some(ms) if ms <= 0 -> Actor.continue(ticked.with(after: none))
    _ -> Actor.continue(ticked)
  end
end

def handle_timed(state: Timed, msg: Msg) -> Actor.Step[Timed]
  seen = state.with(messages: state.messages + 1)
  case msg
    Msg.Wait(after) -> Actor.continue(seen.with(after: after))
    Msg.Ticks(reply) ->
      Actor.reply(reply, state)
      Actor.continue(state)
    Msg.Divide(by) -> Actor.continue(seen.with(ticks: state.ticks / by))
    Msg.Nap(ms, reply) ->
      Task.sleep(ms)
      Actor.reply(reply, ms)
      Actor.continue(seen)
    Msg.Busy(ms) ->
      Task.sleep(ms)
      Actor.continue(seen)
    Msg.Quit -> Actor.done(seen)
    _ -> Actor.continue(seen)
  end
end

def ticks(address: Address[Msg]) -> Result[Timed] = Actor.call(address, 5000) do |reply| Msg.Ticks(reply) end

# Asks until the actor has ticked at least `n` times. Each question is a message, which starts the wait of the timeout
# again, so the questions are further apart than the waits of these tests (at most 20 ms).
def ticked(address: Address[Msg], n: Int) -> Result[Timed]
  for _ in 1..100
    state = try ticks(address)
    return ok(state) if state.ticks >= n

    Task.sleep(50)
  end

  ticks(address)
end

def finish(p: Probe, count: Int) -> Void
  p.seen.add(0, 1)
  p.seen.put(1, count)
end

def get(address: Address[Msg], timeout_ms: Int) -> Result[Int]
  Actor.call(address, timeout_ms) do |reply| Msg.Get(reply) end
end

# The notices of a monitor come from tasks of their own, so they may arrive after the await: read until they are in.
def count_at_least(address: Address[Msg], n: Int) -> Result[Int]
  for _ in 1..500
    count = try get(address, 5000)
    return ok(count) if count >= n

    Task.sleep(10)
  end

  get(address, 5000)
end

def test_casts_change_the_state_that_a_call_reads() -> Result[Void]
  actor = counter(probe(), Actor.Options())
  for n in 1..10
    try Actor.cast(actor.address, Msg.Add(n))
  end

  try Test.eq(get(actor.address, 5000), ok(55))
  Test.eq(Actor.stop(actor, 5000), ok())
end

def test_a_flood_of_casts_waits_for_room_in_a_small_inbox() -> Result[Void]
  actor = counter(probe(), Actor.Options(capacity: 4))
  for _ in 1..3000
    try Actor.cast(actor.address, Msg.Add(1))
  end

  try Test.eq(get(actor.address, 5000), ok(3000))
  Test.eq(Actor.stop(actor, 5000), ok())
end

def test_a_call_times_out_and_the_next_call_gets_its_own_answer() -> Result[Void]
  actor = counter(probe(), Actor.Options())
  try Actor.cast(actor.address, Msg.Add(7))
  late: Result[Int] = Actor.call(actor.address, 50) do |reply| Msg.Nap(1000, reply) end
  try Test.eq(late, error("actor: timeout", kind: "channel.timeout"))
  try Test.eq(get(actor.address, 5000), ok(7))
  Test.eq(Actor.stop(actor, 5000), ok())
end

def test_stop_handles_the_inbox_runs_terminate_and_the_address_is_gone() -> Result[Void]
  p = probe()
  actor = counter(p, Actor.Options())
  for _ in 1..5
    try Actor.cast(actor.address, Msg.Add(2))
  end

  try Test.eq(Actor.stop(actor, 5000), ok())
  try Test.eq(p.seen.to_map, {0: 1, 1: 10})
  try Test.eq(get(actor.address, 1000), error("address: gone", kind: "channel.gone"))
  try Test.eq(Actor.cast(actor.address, Msg.Add(1)), error("address: gone", kind: "channel.gone"))
  Test.eq(Actor.stop(actor, 1000), ok())
end

def test_a_handler_that_gives_done_ends_the_actor() -> Result[Void]
  p = probe()
  actor = counter(p, Actor.Options())
  try Actor.cast(actor.address, Msg.Add(3))
  try Actor.cast(actor.address, Msg.Quit)
  try Test.eq(Actor.stop(actor, 5000), ok())
  try Test.eq(p.seen.to_map, {0: 1, 1: 3})
  Test.eq(get(actor.address, 1000), error("address: gone", kind: "channel.gone"))
end

def test_a_crash_in_a_handler_ends_the_actor_and_stop_reports_it() -> Result[Void]
  p = probe()
  actor = counter(p, Actor.Options())
  try Actor.cast(actor.address, Msg.Divide(0))
  stopped = Actor.stop(actor, 5000)
  try Test.assert(stopped.to_s.include?("task crashed: RUNTIME-DIVISION-BY-ZERO"), stopped.to_s)
  try Test.eq(p.seen.to_map, {})
  Test.eq(get(actor.address, 1000), error("address: gone", kind: "channel.gone"))
end

def test_stop_cancels_an_actor_that_does_not_end_in_time() -> Result[Void]
  p = probe()
  actor = counter(p, Actor.Options())
  try Actor.cast(actor.address, Msg.Busy(10_000))
  try Test.eq(Actor.stop(actor, 50), error("actor: timeout", kind: "task.timeout"))
  try Test.eq(p.seen.to_map, {})
  Test.eq(get(actor.address, 1000), error("address: gone", kind: "channel.gone"))
end

def test_a_monitor_sends_its_notice_into_the_inbox() -> Result[Void]
  actor = counter(probe(), Actor.Options())
  for _ in 1..3
    worker = Task.spawn do 1 end
    Task.monitor(worker, actor.inbox) do |down| Msg.Down(down) end
    _ = Task.await(worker)
  end

  try Test.eq(count_at_least(actor.address, 3), ok(3))
  Test.eq(Actor.stop(actor, 5000), ok())
end

def test_init_monitors_tasks_into_its_own_inbox() -> Result[Void]
  behaviour: Actor.Behaviour[Int, Msg] = Actor.Behaviour(
    init: -> { watch_workers(3) },
    handle: ->(count, msg) { handle(probe(), count, msg) },
  )

  actor = Actor.start(behaviour)
  try Test.eq(count_at_least(actor.address, 3), ok(3))
  Test.eq(Actor.stop(actor, 5000), ok())
end

def watch_workers(n: Int) -> Int
  inbox: Channel[Msg] = Actor.inbox
  for _ in 1..n
    worker = Task.spawn do 1 end
    Task.monitor(worker, inbox) do |down| Msg.Down(down) end
  end

  0
end

def test_a_task_that_the_actor_spawns_has_no_inbox() -> Result[Void]
  seen: ATS[Int, String] = ATS.new()
  behaviour: Actor.Behaviour[Int, Msg] = Actor.Behaviour(
    init: -> { inbox_in_a_child(seen) },
    handle: ->(count, msg) { handle(probe(), count, msg) },
  )

  actor = Actor.start(behaviour)
  try Test.eq(get(actor.address, 5000), ok(0))
  child = seen.get(0).unwrap_or("")
  try Test.assert(child.include?("task crashed: RUNTIME-UNWRAP-ERROR"), child)
  Test.eq(Actor.stop(actor, 5000), ok())
end

def inbox_in_a_child(seen: ATS[Int, String]) -> Int
  child: Task[Result[Bool]] = Task.spawn do
    inbox: Channel[Msg] = Actor.inbox
    ok(inbox.closed?)
  end

  seen.put(0, Task.await(child).to_s)
  0
end

def test_an_actor_that_calls_itself_times_out_and_keeps_running() -> Result[Void]
  actor = counter(probe(), Actor.Options())
  try Actor.cast(actor.address, Msg.Add(1))
  answer: Result[String] = Actor.call(actor.address, 5000) do |reply| Msg.AskSelf(reply) end
  try Test.eq(answer, ok("error(\"actor: timeout\", kind: \"channel.timeout\")"))
  try Test.eq(get(actor.address, 5000), ok(1))
  Test.eq(Actor.stop(actor, 5000), ok())
end

def test_an_answer_is_taken_or_its_reply_gives_false_never_lost() -> Result[Void]
  p = probe()
  actor = counter(p, Actor.Options())
  taken = 0
  # Answers that come at about the time the call gives up: each one is taken by the call or refused to the actor. With
  # the coarse timers of Windows nearly every answer is refused there.
  for i in 1..200
    answer: Result[Int] = Actor.call(actor.address, 2) do |reply| Msg.Offer(1 + i % 3, reply) end
    if answer.ok?
      taken += 1
    else
      try Test.eq(answer, error("actor: timeout", kind: "channel.timeout"))
    end
  end

  try get(actor.address, 5000)
  try Test.eq(p.seen.get(2).unwrap_or(0), taken)
  try Test.eq(p.seen.get(2).unwrap_or(0) + p.seen.get(3).unwrap_or(0), 200)
  Test.eq(Actor.stop(actor, 5000), ok())
end

def test_a_reply_to_a_caller_that_ended_gives_false() -> Result[Void]
  p = probe()
  actor = counter(p, Actor.Options())
  caller = Task.spawn do
    answer: Result[Int] = Actor.call(actor.address, 50) do |reply| Msg.Offer(300, reply) end
    answer
  end

  try Test.eq(Task.await(caller), error("actor: timeout", kind: "channel.timeout"))
  try get(actor.address, 5000)
  try Test.eq(p.seen.to_map, {3: 1})
  Test.eq(Actor.stop(actor, 5000), ok())
end

# The handler is in `Hold` before the caller ends, and answers after: the caller is gone when it replies.
def test_a_reply_to_a_caller_that_was_cancelled_while_it_waited_gives_false() -> Result[Void]
  p = probe()
  actor = counter(p, Actor.Options())
  go: Channel[Bool] = Channel.new(1)
  caller = Task.spawn do
    answer: Result[Int] = Actor.call(actor.address, 60_000) do |reply| Msg.Hold(go, reply) end
    answer
  end

  try Test.assert(held(p, 1), "the handler did not start")
  Task.cancel(caller)
  _ = Task.await(caller)
  go.close
  try get(actor.address, 5000)
  try Test.eq(p.seen.to_map, {3: 1, 4: 1})
  Test.eq(Actor.stop(actor, 5000), ok())
end

def test_a_reply_to_a_caller_that_returned_without_awaiting_gives_false() -> Result[Void]
  p = probe()
  actor = counter(p, Actor.Options())
  go: Channel[Bool] = Channel.new(1)
  caller = Task.spawn do
    sent = Actor.send(actor.address) do |reply| Msg.Hold(go, reply) end
    sent.ok?
  end

  try Test.eq(Task.await(caller), true)
  try Test.assert(held(p, 1), "the handler did not start")
  go.close
  try get(actor.address, 5000)
  try Test.eq(p.seen.to_map, {3: 1, 4: 1})
  Test.eq(Actor.stop(actor, 5000), ok())
end

# The caller of a request is the task that sent it: a request handed to its parent is not answered once the
# sender ended.
def test_a_request_handed_to_another_task_gets_no_answer_once_its_sender_ended() -> Result[Void]
  p = probe()
  actor = counter(p, Actor.Options())
  go: Channel[Bool] = Channel.new(1)
  sender = Task.spawn do Actor.send(actor.address) do |reply| Msg.Hold(go, reply) end end

  request = try Task.await(sender)
  try Test.assert(held(p, 1), "the handler did not start")
  go.close
  try get(actor.address, 5000)
  try Test.eq(Actor.await(request, 100), error("actor: timeout", kind: "channel.timeout"))
  try Test.eq(p.seen.to_map, {3: 1, 4: 1})
  Test.eq(Actor.stop(actor, 5000), ok())
end

def test_a_second_reply_after_the_first_was_taken_gives_false() -> Result[Void]
  p = probe()
  actor = counter(p, Actor.Options())
  first: Result[Int] = Actor.call(actor.address, 5000) do |reply| Msg.Twice(reply) end
  try Test.eq(first, ok(1))
  try get(actor.address, 5000)
  try Test.eq(p.seen.to_map, {2: 1, 3: 1})
  Test.eq(Actor.stop(actor, 5000), ok())
end

def test_requests_sent_to_two_actors_first_are_handled_at_the_same_time() -> Result[Void]
  p = probe()
  actors = [counter(p, Actor.Options()), counter(p, Actor.Options())]
  go: Channel[Bool] = Channel.new(1)
  requests: List[Actor.Request[Int]] = []
  for actor in actors
    request = try Actor.send(actor.address) do |reply| Msg.Hold(go, reply) end
    requests = requests.push(request)
  end

  # Both handlers run before either answers: calls one by one would wait for an answer that needs `go` first.
  try Test.assert(held(p, 2), "the handlers did not both start")
  go.close
  for request in requests
    try Test.eq(Actor.await(request, 5000), ok(1))
  end

  for actor in actors
    try Actor.stop(actor, 5000)
  end

  ok()
end

def held(p: Probe, handlers: Int) -> Bool
  for _ in 1..500
    return true if p.seen.get(4).unwrap_or(0) == handlers

    Task.sleep(10)
  end

  false
end

def test_an_await_past_its_deadline_closes_the_channel_and_the_reply_gives_false() -> Result[Void]
  p = probe()
  actor = counter(p, Actor.Options())
  request = try Actor.send(actor.address) do |reply| Msg.Offer(300, reply) end
  try Test.eq(Actor.await(request, 50), error("actor: timeout", kind: "channel.timeout"))
  try get(actor.address, 5000)
  try Test.eq(p.seen.to_map, {3: 1})
  Test.eq(Actor.stop(actor, 5000), ok())
end

def test_a_second_await_of_one_request_gives_a_timeout_at_once() -> Result[Void]
  actor = counter(probe(), Actor.Options())
  try Actor.cast(actor.address, Msg.Add(4))
  replied = try Actor.send(actor.address) do |reply| Msg.Get(reply) end
  try await_twice(replied, 4)
  Test.eq(Actor.stop(actor, 5000), ok())
end

def await_twice(request: Actor.Request[Int], answer: Int) -> Result[Void]
  try Test.eq(Actor.await(request, 5000), ok(answer))
  started = Time.monotonic_ms
  try Test.eq(Actor.await(request, 5000), error("actor: timeout", kind: "channel.timeout"))
  Test.assert(Time.monotonic_ms - started < 1000, "the second await waited")
end

def test_a_send_to_a_stopped_actor_gives_gone() -> Result[Void]
  actor = counter(probe(), Actor.Options())
  try Actor.stop(actor, 5000)
  request: Result[Actor.Request[Int]] = Actor.send(actor.address) do |reply| Msg.Get(reply) end
  case request
    ok(_) -> Test.assert(false, "sent to a stopped actor")
    error(e) -> Test.eq(e.kind, "channel.gone")
  end
end

def test_the_timeout_runs_again_and_again_while_no_message_comes() -> Result[Void]
  actor = timed(some(10))
  state = try ticked(actor.address, 2)
  try Test.eq(state.messages, 0)
  Test.eq(Actor.stop(actor, 5000), ok())
end

def test_messages_at_the_time_of_the_timeout_are_all_handled_and_the_timeout_still_runs() -> Result[Void]
  actor = timed(some(5))
  for _ in 1..50
    try Actor.cast(actor.address, Msg.Add(1))
    Task.sleep(5)
  end

  state = try ticked(actor.address, 1)
  try Test.eq(state.messages, 50)
  try Test.assert(state.ticks >= 1, "no tick")
  Test.eq(Actor.stop(actor, 5000), ok())
end

def test_each_message_can_change_the_timeout() -> Result[Void]
  actor = timed(none)
  Task.sleep(50)
  try Test.eq((try ticks(actor.address)).ticks, 0)
  try Actor.cast(actor.address, Msg.Wait(some(10)))
  try ticked(actor.address, 2)
  try Actor.cast(actor.address, Msg.Wait(none))
  # A tick may still come before the message: read the count once it has settled.
  Task.sleep(30)
  before = try ticks(actor.address)
  Task.sleep(60)
  try Test.eq((try ticks(actor.address)).ticks, before.ticks)
  Test.eq(Actor.stop(actor, 5000), ok())
end

def test_a_timeout_of_zero_or_less_runs_the_timeout_at_once() -> Result[Void]
  for after in [0, -5]
    actor = timed(some(after))
    state = try ticked(actor.address, 1)
    try Test.eq(state.ticks, 1)
    try Test.eq(state.after, none)
    try Test.eq(Actor.stop(actor, 5000), ok())
  end

  ok()
end

def test_a_deadline_that_passed_while_a_message_was_handled_runs_the_timeout() -> Result[Void]
  actor = start_timed(none, 10)
  nap: Result[Int] = Actor.call(actor.address, 5000) do |reply| Msg.Nap(30, reply) end
  try Test.eq(nap, ok(30))
  state = try ticked(actor.address, 1)
  try Test.eq(state.ticks, 1)
  Test.eq(Actor.stop(actor, 5000), ok())
end

def test_stop_and_crash_with_a_timeout_pending_leave_no_task() -> Result[Void]
  base = Task.pending_count()
  stopped = timed(some(10_000))
  try Test.eq(Task.pending_count(), base + 1)
  try Test.eq(Actor.stop(stopped, 5000), ok())
  crashed = timed(some(10_000))
  try Actor.cast(crashed.address, Msg.Divide(0))
  result = Actor.stop(crashed, 5000)
  try Test.assert(result.to_s.include?("RUNTIME-DIVISION-BY-ZERO"), result.to_s)
  Test.eq(Task.pending_count(), base)
end

def test_a_thousand_actors_with_timeouts_need_no_more_tasks() -> Result[Void]
  base = Task.pending_count()
  actors: List[Actor.Ref[Timed, Msg]] = []
  for _ in 1..1000
    actors = actors.push(timed(some(200)))
  end

  try Test.eq(Task.pending_count(), base + 1000)
  Task.sleep(400)
  for actor in actors
    state = try ticks(actor.address)
    try Test.assert(state.ticks >= 1, "no tick")
  end

  try Test.eq(Task.pending_count(), base + 1000)
  for actor in actors
    try Actor.stop(actor, 5000)
  end

  Test.eq(Task.pending_count(), base)
end

# Fills the inbox of `address` with `n` messages that take 1 ms each: the inbox stays busy for about `n` ms.
def flood(address: Address[Msg], n: Int) -> Result[Void]
  for _ in 1..n
    try Actor.cast(address, Msg.Busy(1))
  end

  ok()
end

def test_a_deadline_timeout_runs_while_a_flood_of_messages_keeps_the_inbox_busy() -> Result[Void]
  started = Time.monotonic_ms
  actor = deadline_timed(some(20))
  try flood(actor.address, 300)
  state = try ticks(actor.address)
  elapsed = Time.monotonic_ms - started
  try Test.eq(state.messages, 300)
  try Test.assert(state.ticks >= 3, "starved: #{state.ticks} ticks in #{elapsed} ms")
  # At most one run per period, not a loop.
  try Test.assert(state.ticks <= elapsed / 20 + 1, "a busy loop: #{state.ticks} ticks in #{elapsed} ms")
  Test.eq(Actor.stop(actor, 5000), ok())
end

def test_an_idle_timeout_does_not_run_while_the_same_flood_lasts() -> Result[Void]
  actor = timed(some(100))
  try flood(actor.address, 300)
  state = try ticks(actor.address)
  try Test.eq(state.ticks, 0)
  Test.eq(Actor.stop(actor, 5000), ok())
end

def test_a_due_deadline_runs_before_the_messages_that_wait() -> Result[Void]
  actor = deadline_timed(some(100))
  nap = try Actor.send(actor.address) do |reply| Msg.Nap(400, reply) end
  for _ in 1..3
    try Actor.cast(actor.address, Msg.Add(1))
  end

  try Test.eq(Actor.await(nap, 5000), ok(400))
  state = try ticked(actor.address, 1)
  # The nap was the one message handled when the deadline passed: the three after it came later.
  try Test.eq(state.at_tick, 1)
  try Test.eq(state.messages, 4)
  Test.eq(Actor.stop(actor, 5000), ok())
end

def test_messages_do_not_move_a_deadline() -> Result[Void]
  actor = deadline_timed(some(100))
  # Messages every 20 ms: an idle timeout of 100 ms would never run.
  for _ in 1..15
    try Actor.cast(actor.address, Msg.Add(1))
    Task.sleep(20)
  end

  state = try ticks(actor.address)
  try Test.assert(state.ticks >= 2, "moved by messages: #{state.ticks} ticks")
  Test.eq(Actor.stop(actor, 5000), ok())
end

def test_a_deadline_of_zero_or_less_runs_once_and_the_messages_still_come() -> Result[Void]
  for after in [0, -5]
    actor = deadline_timed(some(after))
    for _ in 1..100
      try Actor.cast(actor.address, Msg.Add(1))
    end

    state = try ticked(actor.address, 1)
    # The timeout of this test leaves no wait after its first run: it runs once, as a loop would not.
    try Test.eq(state.ticks, 1)
    try Test.assert(state.messages >= 100, "messages starved")
    try Test.eq(Actor.stop(actor, 5000), ok())
  end

  ok()
end

def zero_period(_state: Timed) -> Optional[Int] = some(0)

def count_tick(state: Timed) -> Actor.Step[Timed] = Actor.continue(state.with(ticks: state.ticks + 1))

def test_a_deadline_period_that_stays_at_zero_still_lets_the_messages_through() -> Result[Void]
  timeout = Actor.Timeout(after_ms: &zero_period, handle: &count_tick, kind: Actor.TimeoutKind.Deadline)
  actor = start_kind(timeout, none, 0)
  for _ in 1..20
    try Actor.cast(actor.address, Msg.Add(1))
  end

  state = try ticked(actor.address, 3)
  try Test.eq(state.messages, 20)
  Test.eq(Actor.stop(actor, 5000), ok())
end

def test_a_deadline_that_gives_none_is_dropped() -> Result[Void]
  actor = deadline_timed(some(100))
  try Actor.cast(actor.address, Msg.Wait(none))
  Task.sleep(400)
  try Test.eq((try ticks(actor.address)).ticks, 0)
  try Actor.cast(actor.address, Msg.Wait(some(20)))
  try ticked(actor.address, 2)
  Test.eq(Actor.stop(actor, 5000), ok())
end

def test_none_and_then_a_longer_period_push_the_pending_deadline_out() -> Result[Void]
  actor = deadline_timed(some(300))
  try Actor.cast(actor.address, Msg.Wait(none))
  try Actor.cast(actor.address, Msg.Wait(some(60_000)))
  Task.sleep(600)
  try Test.eq((try ticks(actor.address)).ticks, 0)
  Test.eq(Actor.stop(actor, 5000), ok())
end

def test_a_period_of_the_largest_int_does_not_crash_the_actor() -> Result[Void]
  actor = deadline_timed(some(9_223_372_036_854_775_807))
  try Actor.cast(actor.address, Msg.Add(1))
  state = try ticks(actor.address)
  try Test.eq([state.ticks, state.messages], [0, 1])
  Test.eq(Actor.stop(actor, 5000), ok())
end

def test_a_quiet_deadline_actor_runs_its_timeout_once_a_period() -> Result[Void]
  started = Time.monotonic_ms
  actor = deadline_timed(some(100))
  Task.sleep(450)
  state = try ticks(actor.address)
  elapsed = Time.monotonic_ms - started
  try Test.assert(state.ticks >= 2, "#{state.ticks} ticks in #{elapsed} ms")
  try Test.assert(state.ticks <= elapsed / 100 + 1, "#{state.ticks} ticks in #{elapsed} ms")
  Test.eq(Actor.stop(actor, 5000), ok())
end

def test_the_deadline_counts_from_the_end_of_the_timeout() -> Result[Void]
  timeout = Actor.Timeout(after_ms: &period, handle: &slow_tick, kind: Actor.TimeoutKind.Deadline)
  actor = start_kind(timeout, some(100), 0)
  state = try ticked(actor.address, 3)
  try Test.assert(state.min_gap >= 90, "the next tick came #{state.min_gap} ms after the end of the last")
  Test.eq(Actor.stop(actor, 5000), ok())
end

def test_a_shorter_period_moves_the_pending_deadline_up_and_a_longer_one_waits_for_it() -> Result[Void]
  shorter = deadline_timed(some(60_000))
  try Actor.cast(shorter.address, Msg.Wait(some(50)))
  try Test.assert((try ticked(shorter.address, 1)).ticks >= 1, "the long deadline was kept")
  try Test.eq(Actor.stop(shorter, 5000), ok())
  longer = deadline_timed(some(100))
  try Actor.cast(longer.address, Msg.Wait(some(60_000)))
  try ticked(longer.address, 1)
  Task.sleep(300)
  try Test.eq((try ticks(longer.address)).ticks, 1)
  Test.eq(Actor.stop(longer, 5000), ok())
end

# The first deadline passes while a 300 ms nap runs, and the actor is stopped during the nap.
def test_a_stopped_actor_runs_a_due_timeout_before_the_messages_left_and_none_when_there_are_no_more() -> Result[Void]
  queued = probe()
  actor = stoppable(queued, 100)
  try Actor.cast(actor.address, Msg.Busy(300))
  for _ in 1..3
    try Actor.cast(actor.address, Msg.Add(1))
  end

  Task.sleep(150)
  try Test.eq(Actor.stop(actor, 5000), ok())
  try Test.eq(queued.seen.to_map, {0: 1, 1: 1, 5: 1, 6: 4})
  empty = probe()
  last = stoppable(empty, 100)
  try Actor.cast(last.address, Msg.Busy(300))
  Task.sleep(150)
  try Test.eq(Actor.stop(last, 5000), ok())
  Test.eq(empty.seen.to_map, {0: 1, 1: 0, 5: 0, 6: 1})
end

def test_an_await_of_zero_returns_an_answer_that_is_already_there() -> Result[Void]
  actor = counter(probe(), Actor.Options())
  try Actor.cast(actor.address, Msg.Add(3))
  request = try Actor.send(actor.address) do |reply| Msg.Get(reply) end
  Task.sleep(50)
  try Test.eq(Actor.await(request, 0), ok(3))
  Test.eq(Actor.stop(actor, 5000), ok())
end

def test_give_up_returns_an_answer_that_is_already_there() -> Result[Void]
  actor = counter(probe(), Actor.Options())
  try Actor.cast(actor.address, Msg.Add(7))
  request = try Actor.send(actor.address) do |reply| Msg.Get(reply) end
  Task.sleep(50)
  try Test.eq(Actor.give_up(request), ok(7))
  try Test.eq(Actor.give_up(request), error("actor: timeout", kind: "channel.timeout"))
  Test.eq(Actor.stop(actor, 5000), ok())
end

def test_give_up_before_the_answer_makes_the_reply_give_false() -> Result[Void]
  p = probe()
  actor = counter(p, Actor.Options())
  request = try Actor.send(actor.address) do |reply| Msg.Offer(200, reply) end
  try Test.eq(Actor.give_up(request), error("actor: timeout", kind: "channel.timeout"))
  try get(actor.address, 5000)
  try Test.eq(p.seen.to_map, {3: 1})
  Test.eq(Actor.stop(actor, 5000), ok())
end

# The answer lands about when the caller gives up: each time the caller gets it, or the actor's reply gives false.
def test_a_give_up_as_the_answer_lands_never_loses_it() -> Result[Void]
  p = probe()
  actor = counter(p, Actor.Options())
  answered = 0
  for round in 1..60
    ms = round % 4
    request = try Actor.send(actor.address) do |reply| Msg.Offer(ms, reply) end
    Task.sleep(ms)
    case Actor.give_up(request)
      ok(value) ->
        try Test.eq(value, ms)
        answered += 1
      error(_) -> nil
    end
  end

  try get(actor.address, 5000)
  try Test.eq(p.seen.get(2).unwrap_or(0), answered)
  try Test.eq(p.seen.get(3).unwrap_or(0), 60 - answered)
  Test.eq(Actor.stop(actor, 5000), ok())
end

def given_up_error() -> Result[Int] = error("actor: given up", kind: "actor.given_up")

def timeout_error() -> Result[Int] = error("actor: timeout", kind: "channel.timeout")

def test_a_poll_gives_the_answer_and_finishes_the_request() -> Result[Void]
  actor = counter(probe(), Actor.Options())
  try Actor.cast(actor.address, Msg.Add(3))
  request = try Actor.send(actor.address) do |reply| Msg.Get(reply) end
  try Test.eq(Actor.poll(request, 5000), ok(some(3)))
  # A request has one answer: a poll, an await and a give_up after it all give the timeout of a finished request.
  polled: Result[Optional[Int]] = Actor.poll(request, 5000)
  try Test.eq(polled, error("actor: timeout", kind: "channel.timeout"))
  try Test.eq(Actor.await(request, 5000), timeout_error())
  try Test.eq(Actor.give_up(request), timeout_error())
  Test.eq(Actor.stop(actor, 5000), ok())
end

def test_a_poll_that_times_out_keeps_the_request_open_and_the_reply_gives_true() -> Result[Void]
  p = probe()
  actor = counter(p, Actor.Options())
  go: Channel[Bool] = Channel.new(1)
  request = try Actor.send(actor.address) do |reply| Msg.Hold(go, reply) end
  try Test.assert(held(p, 1), "the handler did not start")
  try Test.eq(Actor.poll(request, 20), ok(none))
  try Test.eq(Actor.poll(request, 20), ok(none))
  go.close
  try Test.eq(Actor.poll(request, 5000), ok(some(1)))
  try get(actor.address, 5000)
  try Test.eq(p.seen.to_map, {2: 1, 4: 1})
  Test.eq(Actor.stop(actor, 5000), ok())
end

def test_a_poll_of_zero_or_less_does_not_wait_and_takes_an_answer_that_is_there() -> Result[Void]
  p = probe()
  actor = counter(p, Actor.Options())
  go: Channel[Bool] = Channel.new(1)
  request = try Actor.send(actor.address) do |reply| Msg.Hold(go, reply) end
  try Test.assert(held(p, 1), "the handler did not start")
  # The handler holds for up to 5 s: a poll that waited would take longer than the bound.
  started = Time.monotonic_ms
  try Test.eq(Actor.poll(request, 0), ok(none))
  try Test.eq(Actor.poll(request, -5), ok(none))
  try Test.assert(Time.monotonic_ms - started < 1000, "the poll waited")
  go.close
  try get(actor.address, 5000)
  try Test.eq(Actor.poll(request, 0), ok(some(1)))
  Test.eq(Actor.stop(actor, 5000), ok())
end

def test_an_await_after_a_poll_that_timed_out_gets_the_answer() -> Result[Void]
  p = probe()
  actor = counter(p, Actor.Options())
  go: Channel[Bool] = Channel.new(1)
  request = try Actor.send(actor.address) do |reply| Msg.Hold(go, reply) end
  try Test.assert(held(p, 1), "the handler did not start")
  try Test.eq(Actor.poll(request, 20), ok(none))
  go.close
  try Test.eq(Actor.await(request, 5000), ok(1))
  Test.eq(Actor.stop(actor, 5000), ok())
end

def test_a_wait_after_a_give_up_gives_the_given_up_error_and_the_reply_gives_false() -> Result[Void]
  p = probe()
  actor = counter(p, Actor.Options())
  go: Channel[Bool] = Channel.new(1)
  request = try Actor.send(actor.address) do |reply| Msg.Hold(go, reply) end
  try Test.assert(held(p, 1), "the handler did not start")
  try Test.eq(Actor.give_up(request), timeout_error())
  polled: Result[Optional[Int]] = Actor.poll(request, 5000)
  try Test.eq(polled, error("actor: given up", kind: "actor.given_up"))
  try Test.eq(Actor.await(request, 5000), given_up_error())
  try Test.eq(Actor.give_up(request), given_up_error())
  go.close
  try get(actor.address, 5000)
  try Test.eq(p.seen.to_map, {3: 1, 4: 1})
  Test.eq(Actor.stop(actor, 5000), ok())
end

# An await that timed out gave up too, so the next wait is told from the timeout the await itself gave.
def test_an_await_that_timed_out_is_a_timeout_and_the_next_wait_is_given_up() -> Result[Void]
  p = probe()
  actor = counter(p, Actor.Options())
  go: Channel[Bool] = Channel.new(1)
  request = try Actor.send(actor.address) do |reply| Msg.Hold(go, reply) end
  try Test.assert(held(p, 1), "the handler did not start")
  try Test.eq(Actor.await(request, 20), timeout_error())
  try Test.eq(Actor.await(request, 20), given_up_error())
  go.close
  try get(actor.address, 5000)
  try Test.eq(p.seen.to_map, {3: 1, 4: 1})
  Test.eq(Actor.stop(actor, 5000), ok())
end

# Polls in slices while a flag decides whether to go on: the shape of a caller that watches something else.
def test_a_caller_that_polls_in_slices_gets_the_answer_after_several_timeouts() -> Result[Void]
  p = probe()
  actor = counter(p, Actor.Options())
  go: Channel[Bool] = Channel.new(1)
  request = try Actor.send(actor.address) do |reply| Msg.Hold(go, reply) end
  try Test.assert(held(p, 1), "the handler did not start")
  slices = 0
  answer = 0
  for _ in 1..500
    case try Actor.poll(request, 10)
      some(value) ->
        answer = value
        break
      none ->
        slices += 1
        if slices == 3
          go.close
        end
    end
  end

  try Test.eq(answer, 1)
  try Test.assert(slices >= 3, "the poll did not time out before the answer")
  Test.eq(Actor.stop(actor, 5000), ok())
end

def gone_error() -> Result[Int] = error("actor: gone", kind: "actor.gone")

# A request whose actor ends without answering ends at once with actor: gone, whether it crashed, was cancelled or
# stopped with done.
def test_a_call_and_await_end_at_once_with_actor_gone_on_crash_cancel_or_done() -> Result[Void]
  # Crash with an unread message in the inbox.
  p1 = probe()
  a1 = counter(p1, Actor.Options())
  go1: Channel[Bool] = Channel.new(1)
  r1 = try Actor.send(a1.address) do |reply| Msg.Hold(go1, reply) end
  try Test.assert(held(p1, 1), "the handler did not start")
  try Actor.cast(a1.address, Msg.Divide(0))
  r1_unread = try Actor.send(a1.address) do |reply| Msg.Get(reply) end
  go1.close
  try Test.eq(Actor.await(r1, 5000), ok(1))
  started1 = Time.monotonic_ms
  try Test.eq(Actor.await(r1_unread, 5000), gone_error())
  try Test.assert(Time.monotonic_ms - started1 < 1000, "the await waited for its timeout")
  _ = Task.await(a1.task)

  # Cancel with a held request and an unread message in the inbox.
  p2 = probe()
  a2 = counter(p2, Actor.Options())
  go2: Channel[Bool] = Channel.new(1)
  r2_held = try Actor.send(a2.address) do |reply| Msg.Hold(go2, reply) end
  try Test.assert(held(p2, 1), "the handler did not start")
  r2_unread = try Actor.send(a2.address) do |reply| Msg.Get(reply) end
  Task.cancel(a2.task)
  started2 = Time.monotonic_ms
  try Test.eq(Actor.await(r2_held, 5000), gone_error())
  try Test.eq(Actor.await(r2_unread, 5000), gone_error())
  try Test.assert(Time.monotonic_ms - started2 < 1000, "the cancel await waited for its timeout")
  go2.close
  _ = Task.await(a2.task)

  # Actor.done with an unread message in the inbox.
  p3 = probe()
  a3 = counter(p3, Actor.Options())
  go3: Channel[Bool] = Channel.new(1)
  r3_held = try Actor.send(a3.address) do |reply| Msg.Hold(go3, reply) end
  try Test.assert(held(p3, 1), "the handler did not start")
  try Actor.cast(a3.address, Msg.Quit)
  r3_unread = try Actor.send(a3.address) do |reply| Msg.Get(reply) end
  go3.close
  try Test.eq(Actor.await(r3_held, 5000), ok(1))
  started3 = Time.monotonic_ms
  try Test.eq(Actor.await(r3_unread, 5000), gone_error())
  try Test.assert(Time.monotonic_ms - started3 < 1000, "the done await waited for its timeout")
  Test.eq(Task.await(a3.task), ok())
end

def test_an_answer_sent_just_before_the_actor_crashes_is_delivered() -> Result[Void]
  actor = counter(probe(), Actor.Options())
  try Actor.cast(actor.address, Msg.Add(7))
  request = try Actor.send(actor.address) do |reply| Msg.Get(reply) end
  try Actor.cast(actor.address, Msg.Divide(0))
  _ = Task.await(actor.task)
  try Test.eq(Actor.await(request, 5000), ok(7))
  Test.eq(Actor.await(request, 5000), timeout_error())
end

def test_actor_stop_still_delivers_answers_for_messages_in_the_inbox() -> Result[Void]
  p = probe()
  actor = counter(p, Actor.Options())
  go: Channel[Bool] = Channel.new(1)
  r1 = try Actor.send(actor.address) do |reply| Msg.Hold(go, reply) end
  try Test.assert(held(p, 1), "the handler did not start")
  r2 = try Actor.send(actor.address) do |reply| Msg.Get(reply) end
  stopping = Task.spawn do Actor.stop(actor, 5000) end
  while !actor.inbox.closed?
    Task.sleep(0)
  end

  go.close
  try Test.eq(Actor.await(r1, 5000), ok(1))
  try Test.eq(Actor.await(r2, 5000), ok(0))
  Test.eq(Task.await(stopping), ok())
end

def test_actor_ending_between_send_and_await_gives_actor_gone_and_after_end_gives_address_gone() -> Result[Void]
  p = probe()
  actor = counter(p, Actor.Options())
  go: Channel[Bool] = Channel.new(1)
  r1 = try Actor.send(actor.address) do |reply| Msg.Hold(go, reply) end
  try Test.assert(held(p, 1), "the handler did not start")
  r2 = try Actor.send(actor.address) do |reply| Msg.Get(reply) end
  r3 = try Actor.send(actor.address) do |reply| Msg.Get(reply) end
  r4 = try Actor.send(actor.address) do |reply| Msg.Get(reply) end
  Task.cancel(actor.task)
  _ = Task.await(actor.task)
  go.close
  try Test.eq(Actor.await(r1, 5000), gone_error())
  polled: Result[Optional[Int]] = Actor.poll(r2, 5000)
  try Test.eq(polled, error("actor: gone", kind: "actor.gone"))
  try Test.eq(Actor.give_up(r3), gone_error())
  try Test.eq(Actor.await(r4, 0), gone_error())
  try Test.eq(
    Actor.call(actor.address, 5000) do |reply| Msg.Get(reply) end,
    error("address: gone", kind: "channel.gone"),
  )

  ok()
end

def test_many_calls_and_abandoned_requests_leave_nothing_in_a_long_lived_actor() -> Result[Void]
  actor = counter(probe(), Actor.Options())
  for _ in 1..200
    try Test.eq(Actor.call(actor.address, 5000) do |reply| Msg.Get(reply) end, ok(0))
  end

  p = probe()
  go_actor = counter(p, Actor.Options())
  go: Channel[Bool] = Channel.new(1)
  _ = try Actor.send(go_actor.address) do |reply| Msg.Hold(go, reply) end
  try Test.assert(held(p, 1), "the handler did not start")
  for _ in 1..50
    req_t = try Actor.send(go_actor.address) do |reply| Msg.Get(reply) end
    try Test.eq(Actor.await(req_t, 1), timeout_error())
    req_g = try Actor.send(go_actor.address) do |reply| Msg.Get(reply) end
    try Test.eq(Actor.give_up(req_g), timeout_error())
  end

  go.close
  try Test.eq(Actor.stop(go_actor, 5000), ok())

  # Callers that end without waiting and whose messages are never answered.
  tasks: List[Task[Result[Void]]] = []
  for _ in 1..200
    t: Task[Result[Void]] = Task.spawn do
      _ = Actor.send(actor.address) do |reply| Msg.Ignore(reply) end
      ok()
    end

    tasks = tasks.push(t)
  end

  for t in tasks
    _ = Task.await(t)
  end

  try Test.eq(Actor.call(actor.address, 5000) do |reply| Msg.Get(reply) end, ok(0))
  Test.eq(Actor.stop(actor, 5000), ok())
end

def test_later_waits_after_actor_gone_and_finished_or_given_up_requests() -> Result[Void]
  p = probe()
  actor = counter(p, Actor.Options())
  r_answered = try Actor.send(actor.address) do |reply| Msg.Get(reply) end
  try Test.eq(Actor.await(r_answered, 5000), ok(0))

  go: Channel[Bool] = Channel.new(1)
  r_given_up = try Actor.send(actor.address) do |reply| Msg.Hold(go, reply) end
  try Test.assert(held(p, 1), "the handler did not start")
  try Test.eq(Actor.give_up(r_given_up), timeout_error())

  r_gone = try Actor.send(actor.address) do |reply| Msg.Get(reply) end
  Task.cancel(actor.task)
  _ = Task.await(actor.task)
  go.close

  # Answered request keeps timeout_error() after actor ends.
  try Test.eq(Actor.await(r_answered, 5000), timeout_error())
  p_ans: Result[Optional[Int]] = Actor.poll(r_answered, 5000)
  try Test.eq(p_ans, error("actor: timeout", kind: "channel.timeout"))
  try Test.eq(Actor.give_up(r_answered), timeout_error())

  # Given-up request keeps given_up_error() after actor ends.
  try Test.eq(Actor.await(r_given_up, 5000), given_up_error())
  p_gu: Result[Optional[Int]] = Actor.poll(r_given_up, 5000)
  try Test.eq(p_gu, error("actor: given up", kind: "actor.given_up"))
  try Test.eq(Actor.give_up(r_given_up), given_up_error())

  # Gone request keeps giving gone_error() on later await, poll and give_up.
  try Test.eq(Actor.await(r_gone, 5000), gone_error())
  try Test.eq(Actor.await(r_gone, 5000), gone_error())
  p_gone: Result[Optional[Int]] = Actor.poll(r_gone, 5000)
  try Test.eq(p_gone, error("actor: gone", kind: "actor.gone"))
  Test.eq(Actor.give_up(r_gone), gone_error())
end

def test_actor_inbox_address_and_plain_channel_address() -> Result[Void]
  p = probe()
  got_addr: Channel[Address[Msg]] = Channel.new(1)
  go: Channel[Bool] = Channel.new(1)
  actor = Actor.start(
    Actor.Behaviour(
      init: -> {
        inbox: Channel[Msg] = Actor.inbox
        _ = got_addr.send(inbox.address, 0)
        0
      },
      handle: ->(count, msg) { handle(p, count, msg) },
    ),
  )

  addr = try got_addr.recv(5000)
  _ = try Actor.send(addr) do |reply| Msg.Hold(go, reply) end
  try Test.assert(held(p, 1), "the handler did not start")
  req = try Actor.send(addr) do |reply| Msg.Get(reply) end
  Task.cancel(actor.task)
  _ = Task.await(actor.task)
  go.close
  try Test.eq(Actor.await(req, 5000), gone_error())

  # Plain channel owned by a task that ends: not an actor's inbox, behaves as today.
  plain: Channel[Msg] = Channel.new(4)
  owner = Task.spawn_owning(
    ->(c: Channel[Msg]) {
      _ = c.recv(5000)
      ok()
    },
    plain,
  )

  plain_req = try Actor.send(plain.address) do |reply| Msg.Get(reply) end
  Task.cancel(owner)
  _ = Task.await(owner)
  Test.eq(Actor.await(plain_req, 20), timeout_error())
end

def test_actor_stop_timeout_closes_reply_even_after_inbox_closed() -> Result[Void]
  gate: Channel[Bool] = Channel.new(1)
  actor = Actor.start(
    Actor.Behaviour(
      init: -> {
        _ = gate.recv(5000)
        0
      },
      handle: ->(count, msg) { handle(probe(), count, msg) },
    ),
  )

  req = try Actor.send(actor.address) do |reply| Msg.Get(reply) end
  try Test.eq(Actor.stop(actor, 10), error("actor: timeout", kind: "task.timeout"))
  started = Time.monotonic_ms
  try Test.eq(Actor.await(req, 3000), gone_error())
  try Test.assert(Time.monotonic_ms - started < 1000, "the await waited for its timeout")
  gate.close
  ok()
end

def test_actor_parent_cancelled_before_first_turn_gives_actor_gone() -> Result[Void]
  gate: Channel[Bool] = Channel.new(1)
  sent: Channel[Actor.Request[Int]] = Channel.new(1)
  parent = Task.spawn do
    actor = Actor.start(
      Actor.Behaviour(
        init: -> {
          _ = gate.recv(5000)
          0
        },
        handle: ->(count, msg) { handle(probe(), count, msg) },
      ),
    )

    case Actor.send(actor.address, ->(reply) { Msg.Get(reply) })
      ok(req) -> _ = sent.send(req, 0)
      error(_) -> nil
    end

    Task.sleep(5000)
    ok()
  end

  req = try sent.recv(5000)
  Task.cancel(parent)
  started = Time.monotonic_ms
  try Test.eq(Actor.await(req, 3000), gone_error())
  try Test.assert(Time.monotonic_ms - started < 1000, "the await waited for its timeout")
  _ = Task.await(parent)
  gate.close
  ok()
end

def test_worker_reply_before_actor_ends_keeps_answer_and_timeout_on_next_wait() -> Result[Void]
  tokens: Channel[Actor.Reply[Int]] = Channel.new(1)
  actor = Actor.start(
    Actor.Behaviour(
      init: -> { 0 },
      handle: ->(count: Int, reply: Actor.Reply[Int]) {
        _ = tokens.send(reply, 0)
        Actor.continue(count)
      },
    ),
  )

  req = try Actor.send(actor.address, ->(reply: Actor.Reply[Int]) { reply })
  token = try tokens.recv(5000)
  try Test.assert(Actor.reply(token, 42), "worker reply should succeed")
  try Actor.stop(actor, 5000)
  try Test.eq(Actor.await(req, 5000), ok(42))
  try Test.eq(Actor.await(req, 0), error("actor: timeout", kind: "channel.timeout"))
  try Test.eq(Actor.poll(req, 0), error("actor: timeout", kind: "channel.timeout"))
  try Test.eq(Actor.give_up(req), error("actor: timeout", kind: "channel.timeout"))
  ok()
end

def test_cancelled_caller_polling_given_up_request_keeps_given_up() -> Result[Void]
  gate: Channel[Bool] = Channel.new(1)
  actor = Actor.start(
    Actor.Behaviour(
      init: -> { 0 },
      handle: ->(count, msg) { handle(probe(), count, msg) },
    ),
  )

  req = try Actor.send(actor.address, ->(reply) { Msg.Hold(gate, reply) })
  try Test.eq(Actor.give_up(req), error("actor: timeout", kind: "channel.timeout"))
  down: Channel[TaskDown] = Channel.new(1)
  checked = Task.spawn do
    Task.cancel(Task.current)
    expected_poll: Result[Optional[Int]] = error("actor: given up", kind: "actor.given_up")
    expected: Result[Int] = error("actor: given up", kind: "actor.given_up")
    if Actor.poll(req, 0) != expected_poll or Actor.await(req, 0) != expected or Actor.give_up(req) != expected
      _ = 1 / 0
    end
  end

  _ = Task.monitor(checked, down, ->(d: TaskDown) { d })
  notice = try down.recv(5000)
  try Test.eq(notice.reason, TaskExit.Cancelled)
  gate.close
  try Actor.stop(actor, 5000)
  ok()
end
